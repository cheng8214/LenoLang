#include "include/lenolang.h"
// ★ 2026-10-11：无控制台发布版的错误可见性要用到平台层（exe 路径 / 宽字符转换 / mkdir ✓）
//   platform.h 两侧都兜住了：Windows 给 utf16_to_utf8（内联 ✓）、POSIX 声明
//   platform_self_exe_path ✓
#include "include/platform.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
// ★ 2026-10-14：报错/警告文案统一入口要用 vsnprintf（见 error_add_fmt 一族 ✓）
#include <stdarg.h>
// ★ signal / raise / SIGSEGV / SIGABRT / SIGBUS / SIGFPE / SIGILL / SIG_DFL 全在这里 ✓
//   ⚠ 2026-10-11 补：Windows 侧被 <windows.h> **间接**带进来了 ⇒ Linux 首编当场报
//     “‘SIGSEGV’ undeclared / implicit declaration of ‘signal’” ✗（实测 ✓）。
//   ⇒ 标准头一律**显式**写，别靠别人间接带 ✓（这条教训适用于本仓所有 C 文件 ✓）
#include <signal.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <wchar.h>      // ★ 2026-10-16：wcsncpy（提前备好宽字符路径给崩溃兜底用 ✓）
#else
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>      // ★ 2026-10-16：open(O_CREAT|O_APPEND) —— 崩溃兜底里现建日志用 ✓
#endif

// 全局错误收集器
ErrorCollector errors = {0};
// 全局警告收集器（"担心系统"）
WarningCollector warnings = {0};

// 当前文件名（用于错误报告）
static char current_filename[BUFFER_SMALL] = "";
// 当前列号（词法分析时更新，-1 表示未知）
static int current_column = -1;

void error_set_filename(const char* filename) {
    if (!filename) {
        current_filename[0] = '\0';
        return;
    }
    // ⚠ 不能直接 strncpy(current_filename, filename, ...)：filename 经常就是
    //   error_get_filename() 返回的 current_filename 本身（例如 runtime_error
    //   重新设置当前文件）⇒ 源/目标完全相同是**未定义行为**（ASAN 实测报
    //   strncpy-param-overlap）⇒ 先拷到局部再写回，任意重叠都安全。
    char copy[sizeof(current_filename)];
    size_t n = strlen(filename);
    if (n >= sizeof(copy)) n = sizeof(copy) - 1;
    memcpy(copy, filename, n);
    copy[n] = '\0';
    memcpy(current_filename, copy, n + 1);
}

void error_set_column(int column) {
    current_column = column;
}

int error_get_column(void) {
    return current_column;
}

const char* error_get_filename(void) {
    return current_filename[0] ? current_filename : NULL;
}

// ============================================================================
// 静默段（error_silence_begin / error_silence_end）
// ----------------------------------------------------------------------------
// 用途：符号表扫描器在**扫描别人的模块**时要借真解析器求值一段表达式（见 docs 的 Phase 1）。
// 那段解析若失败，诊断绝不能进当前编译的错误列表：一是归因错（错的不是当前文件），
// 二是扫描器对求值失败本来就是宽松处理（当作"无显式值"），该报的错留给模块自身编译时。
// 进入静默段后 error_add / warning_add 一律丢弃并计数；error_silence_end 返回**被丢弃的
// 错误条数**，调用方据此判断"这段解析是否干净"（>0 ⇒ 结果不可信）。支持嵌套，最外层归零。
// ============================================================================
static int silence_depth = 0;
static int silenced_errors = 0;
static int silenced_warnings = 0;
// ★ 2026-11-09：因超过 MAX_ERRORS / MAX_WARNINGS 而**没被记录**的条数。
//   为什么需要：列表只有 256 条，超了会被丢掉 —— 但报告里"发现 256 个错误"
//   看不出"其实还有多少没显示"，用户会以为改完这 256 个就干净了。
//   这里计数，"发现 N 个错误"报的是 **N + dropped**（真实总数），并附一行说明。
static int dropped_errors = 0;
static int dropped_warnings = 0;

// ★ 2026-11-03：**嵌套静默段**必须各自记账。
//   原来 end() 返回的是"累计值"，嵌套时内层被吞的错误会算到外层头上 ⇒
//   外层（例如箭头的 `(参数) => 体` 投机解析）明明自己没出错，却被判"不干净"而整体回退，
//   表现为「期望表达式」+「期望 ')'」这类指不到真因的错。
//   实测现场：`var g = (int x) => (conf["k"] + x)` —— 体里那个 `(conf[...])` 的内层
//   投机失败（`conf` 被当类型名）吞掉 1 条错误，外层就跟着失败。
//   现在 begin() 记快照、end() 只报**本层新增**的条数。
#define SILENCE_MAX_DEPTH 8
static int silence_mark[SILENCE_MAX_DEPTH];

int error_silence_begin(void) {
    if (silence_depth < SILENCE_MAX_DEPTH) silence_mark[silence_depth] = silenced_errors;
    silence_depth++;
    return 0;
}

int error_silence_end(void) {
    int silenced = 0;
    if (silence_depth > 0) {
        silence_depth--;
        silenced = (silence_depth < SILENCE_MAX_DEPTH)
                       ? (silenced_errors - silence_mark[silence_depth])
                       : silenced_errors;
        if (silenced < 0) silenced = 0;
        // ★ 关键：把**本层已消费**的条数从累计里扣掉。
        //   内层返回的条数代表"内层自己处理掉了"，不能再算到外层头上 ——
        //   否则外层会因为"自己内部调用过一次内层投机解析"而误判成"我这层不干净"，
        //   把明明解析成功的结果丢回退（实测：`(int n) => (y["k"])` 整条箭头被回退，
        //   最后报「期望表达式」，指向 `int`）。
        silenced_errors -= silenced;
        if (silenced_errors < 0) silenced_errors = 0;
        if (silence_depth == 0) {
            silenced_errors = 0;
            silenced_warnings = 0;
        }
    }
    return silenced;
}

// ★ 2026-10-15：**收为文件内部实现**（对外只剩 `error_add_fmt` 一族 ✓）。
//   为什么能收：全仓（含运行期）调用点已 100% 迁到 `_fmt` 入口 ⇒ 本文件之外**再没有调用者** ✗
//   ⇒ 从 leno_error.h 删掉声明后，别人想写"自开缓冲 + 传 msg"会在**编译期**就撞墙 ✓
//   （这四个仍是"入库"的唯一实现：去重 / 上限 / 计数都在这儿 ✓ 统一入口内部调它们 ✓）
static void error_add(ErrorType type, int line, const char* msg) {
    if (silence_depth > 0) { silenced_errors++; return; }
    // 检查是否与最后一条错误相同（同类型、同文件、同行、同消息），相同则合并
    if (errors.count > 0) {
        Error* last = &errors.list[errors.count - 1];
        if (last->type == type && last->line == line &&
            strcmp(last->msg, msg) == 0 && last->filename[0] != '\0') {
            // 比较文件名
            const char* fname = current_filename[0] ? current_filename : "";
            if (strcmp(last->filename, fname) == 0) {
                last->repeat_count++;
                return;
            }
        }
    }

    if (errors.count >= MAX_ERRORS) {
        // ★ 2026-11-09：原来**每丢一条就打一行** stderr —— 实测 600 个错误刷了 44 行，
        //   把真正的错误明细淹掉。改成只提示一次；"到底还有多少没显示"由
        //   error_print_all 在标题行里汇总（见那里的 dropped_errors）。
        if (dropped_errors == 0) {
            fprintf(stderr, "\n[注意] 错误数已超过上限 %d，后续错误不再逐条记录\n", MAX_ERRORS);
        }
        dropped_errors++;
        return;
    }
    
    Error* err = &errors.list[errors.count++];
    err->type = type;
    err->line = line;
    err->column = current_column;
    err->repeat_count = 1;
    err->printed = 0;
    strncpy(err->msg, msg, sizeof(err->msg) - 1);
    err->msg[sizeof(err->msg) - 1] = '\0';
    
    // 保存当前文件名
    if (current_filename[0]) {
        size_t len = strlen(current_filename);
        if (len > sizeof(err->filename) - 1) {
            len = sizeof(err->filename) - 1;
        }
        memcpy(err->filename, current_filename, len);
        err->filename[len] = '\0';
    } else {
        err->filename[0] = '\0';
    }
}

static void error_add_at(ErrorType type, int line, int column, const char* msg) {
    int saved_column = current_column;
    current_column = column;
    error_add(type, line, msg);
    current_column = saved_column;
}

// ============================================================================
// ★ 2026-10-14：报错 / 警告文案的**统一入口**（单一原则 —— 改长度只改这里 ✓）
// ----------------------------------------------------------------------------
// 完整动机见 leno_error.h 的说明。要点：
//   · 内部用 `BUFFER_MSG`(1024)：文案"说清原因 + 给怎么办"要长度，中文 3 字节/字 ✓
//   · **截断要安全**：`vsnprintf` 在 cap 处**硬切**，可能切在 UTF-8 多字节序列中间
//     ⇒ 尾部留下孤立首字节 ⇒ 终端打出乱码 ✗（实测切中文必现 ✓）
//   · 最终仍调**既有**的 error_add_at / warning_add_at ⇒ 去重、上限、入库不另起一份 ✓
// ============================================================================

// 前置声明：下面那四个 `_fmt` 入口要调 `warning_add` / `warning_add_at`，而它们的**定义在
//   本文件靠后**（原来靠头文件里的非 static 声明兜着，收成 static 后就没了 ⇒ 补一句 ✓）
//   （`error_add` / `error_add_at` 的定义在这之前，不需要 ✓）
static void warning_add(WarnType type, int line, const char* msg);
static void warning_add_at(WarnType type, int line, int column, const char* msg);

// 截断收尾：把"被 vsnprintf 硬切"的尾巴修成"完整字符 + …"
//   want：vsnprintf 的返回值（<0 = 编码出错；<cap = 没截断）⇒ 只有真截断才动手 ✓
//   为什么补 "…"：静默丢字符会让读者以为"文案就这么长" ✗；一个省略号明确表示"还有内容"
static void error_tidy_truncated(char* buf, size_t cap, int want) {
    if (!buf || cap == 0) return;
    if (want < 0 || (size_t)want < cap) return;       // 没截断（或编码出错）⇒ 原样 ✓
    size_t n = strlen(buf);
    // ① 退掉尾部的**续字节**（UTF-8 续字节形如 0b10xxxxxx）
    while (n > 0 && ((unsigned char)buf[n - 1] & 0xC0) == 0x80) n--;
    // ② 退掉那个**孤立的首字节**（0b11xxxxxx —— 它的续字节在切点之后，已经没了）
    if (n > 0 && ((unsigned char)buf[n - 1] & 0xC0) == 0xC0) n--;
    // ③ 用 "…"（U+2026，3 字节）收尾；放不下就只做截断（不强塞）
    if (n + 4 <= cap) {
        memcpy(buf + n, "\xE2\x80\xA6", 3);
        buf[n + 3] = '\0';
    } else {
        buf[n] = '\0';
    }
}

// 四个入口共用的样板：展开 va_list 进 buf 并做截断收尾 ✓
static void error_format_v(char* buf, size_t cap, const char* fmt, va_list ap) {
    int want = vsnprintf(buf, cap, fmt, ap);
    error_tidy_truncated(buf, cap, want);
}

void error_add_fmt(ErrorType type, int line, const char* fmt, ...) {
    if (!fmt) return;
    char buf[BUFFER_MSG];
    va_list ap;
    va_start(ap, fmt);
    error_format_v(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    error_add(type, line, buf);
}

void error_add_at_fmt(ErrorType type, int line, int column, const char* fmt, ...) {
    if (!fmt) return;
    char buf[BUFFER_MSG];
    va_list ap;
    va_start(ap, fmt);
    error_format_v(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    error_add_at(type, line, column, buf);
}

void warning_add_fmt(WarnType type, int line, const char* fmt, ...) {
    if (!fmt) return;
    char buf[BUFFER_MSG];
    va_list ap;
    va_start(ap, fmt);
    error_format_v(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    warning_add(type, line, buf);
}

void warning_add_at_fmt(WarnType type, int line, int column, const char* fmt, ...) {
    if (!fmt) return;
    char buf[BUFFER_MSG];
    va_list ap;
    va_start(ap, fmt);
    error_format_v(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    warning_add_at(type, line, column, buf);
}

// ★ 2026-10-15：**带去重**的统一入口 —— 格式化 → 问一句"这句话在该行该列报过没" → 再入库。
//   为什么需要它（把最后两处"自开缓冲"也收进统一入口）：语义层有**两条路径命中同一处**
//   （裸字段名的成员访问走索引路 ✗ + 访问器那条 ✓，见 semantic_type.c 的 AST_INDEX 分支），
//   必须先拿**拼好的那句话**去问 `error_has_at` 才能避免同一句话报两遍
//   （实测：不去重会显示 "(重复 2 次)" ✗ —— 那只是计数、不是折叠 ✓）。
//   原来只能四步走（自开 msg 缓冲 → snprintf → error_has_at → error_add_at）✗，现在一行 ✓；
//   尺寸仍是 `BUFFER_MSG`、截断仍走同一份安全收尾（error_format_v ✓）⇒ **改长度只改一处** ✓。
void error_add_at_fmt_dedup(ErrorType type, int line, int column, const char* fmt, ...) {
    if (!fmt) return;
    char buf[BUFFER_MSG];
    va_list ap;
    va_start(ap, fmt);
    error_format_v(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (error_has_at(line, column, buf)) return;   // 同一处、同一句话 ⇒ 不重复入库 ✓
    error_add_at(type, line, column, buf);
}

int error_has_any(void) {
    return errors.count > 0;
}

// ★ 2026-11-03：截断回快照（配合"探测式解析"回滚，见 leno_error.h 的说明）。
//   Error 的 msg 是**定长数组**、list 是静态数组 ⇒ 只改 count 即可，无需释放任何东西。
void error_truncate_to(int mark) {
    if (mark < 0) return;
    if (mark < errors.count) errors.count = mark;
}

int error_count(void) {
    return errors.count;
}

/* 同一处（行、列）是否已报过一字不差的这句话 —— 见 leno_error.h 的说明 ✓
 * ⚠ 不比文件名：调用它的两处检查都在**同一次编译**里、同一文件 ✓（跨模块也由 error_get_filename
 *   统一成"当前文件" ✓），所以按 (行, 列, 文案) 判定就够 ✓ */
int error_has_at(int line, int column, const char* msg) {
    if (!msg) return 0;
    for (int i = 0; i < errors.count; i++) {
        Error* e = &errors.list[i];
        if (e->line == line && e->column == column && strcmp(e->msg, msg) == 0) {
            return 1;
        }
    }
    return 0;
}

void error_clear(void) {
    errors.count = 0;
}

/* T20：同"类"判定 —— 类型 + 文件名 + 消息全同 ⇒ 同一根因在不同行的复现。
 * 与 error_add 的即时合并（error.c:64-75）相比只少了"同行号"这一条：
 * 行号一换就不再算重复，所以级联时报出的条数 ≈ 根因数 × 行数。
 * 归并只发生在**打印层**（收集器语义、error_count() 契约都不动）。 */
static int error_same_kind(const Error* a, const Error* b) {
    return a->type == b->type
        && a->filename[0] != '\0'
        && strcmp(a->filename, b->filename) == 0
        && strcmp(a->msg, b->msg) == 0;
}

void error_print_all(void) {
    if (errors.count == 0) return;

    // 计算实际错误总数（含重复）；已即时打印过的运行期错误不重复展示（S2）
    int total = 0;
    for (int i = 0; i < errors.count; i++) {
        if (!errors.list[i].printed) {
            total += errors.list[i].repeat_count;
        }
    }
    if (total == 0) return;

    // 展示条数 = 归并后的"类"数（T20：同一根因跨行的复现算一类）
    int shown_kinds = 0;
    for (int i = 0; i < errors.count; i++) {
        if (errors.list[i].printed) continue;
        int is_head = 1;
        for (int j = 0; j < i; j++) {
            if (errors.list[j].printed) continue;
            if (error_same_kind(&errors.list[j], &errors.list[i])) { is_head = 0; break; }
        }
        if (is_head) shown_kinds++;
    }

    // ★ 2026-11-09：把"超限丢掉的"也算进总数 —— 否则用户看到"256 个"会以为
    //   改完这些就干净了（实际还有几十条没记录）。
    fprintf(stderr, "\n=== 发现 %d 个错误", total + dropped_errors);
    if (total > shown_kinds) {
        fprintf(stderr, "（%d 种，已合并重复）", shown_kinds);
    }
    fprintf(stderr, " ===\n");
    if (dropped_errors > 0) {
        fprintf(stderr, "（其中 %d 个超出上限未记录详情 —— 修掉上面这些后重新编译会继续报）\n",
                dropped_errors);
    }

    for (int i = 0; i < errors.count; i++) {
        Error* err = &errors.list[i];
        if (err->printed) continue;

        /* T20：同一根因只在**首次出现处**打完整信息，其余位置收进下面那行「同类另有 N 处」。
         * 只看未打印的条目 —— S2 已即时打印过的运行期错误不参与归并。 */
        int is_head = 1;
        for (int j = 0; j < i; j++) {
            if (errors.list[j].printed) continue;
            if (error_same_kind(&errors.list[j], err)) { is_head = 0; break; }
        }
        if (!is_head) continue;

        const char* type_str = "未知";
        
        switch (err->type) {
            case ERR_SYNTAX:        type_str = "语法错误"; break;
            case ERR_SEMANTIC:      type_str = "语义错误"; break;
            case ERR_UNDEFINED_VAR: type_str = "未定义变量"; break;
            case ERR_UNDEFINED_FUNC:type_str = "未定义函数"; break;
            case ERR_DUPLICATE_VAR: type_str = "重复定义"; break;
            case ERR_RUNTIME:       type_str = "运行时错误"; break;
            case ERR_TYPE_MISMATCH: type_str = "类型不匹配"; break;
            default: break;
        }
        
        // 输出格式兼容 VSCode/GCC 终端链接（ctrl+点击跳转）
        // 标准格式: filename(line,column): error: message
        // 无列号时: filename(line): error: message
        // 无文件名时退化为简单格式
        if (err->filename[0] && err->column > 0) {
            fprintf(stderr, "%s(%d,%d): error: [%s] %s",
                    err->filename, err->line, err->column, type_str, err->msg);
        } else if (err->filename[0]) {
            fprintf(stderr, "%s(%d): error: [%s] %s",
                    err->filename, err->line, type_str, err->msg);
        } else if (err->column > 0) {
            fprintf(stderr, "<stdin>:%d:%d: error: [%s] %s",
                    err->line, err->column, type_str, err->msg);
        } else {
            fprintf(stderr, "<stdin>:%d: error: [%s] %s", err->line, type_str, err->msg);
        }
        
        // 如果有重复，显示重复次数
        if (err->repeat_count > 1) {
            fprintf(stderr, " (重复 %d 次)", err->repeat_count);
        }
        fprintf(stderr, "\n");

        /* T20：同类其余位置并成一行（每行最多 12 个，超了续行）——
         * 级联从"根因数 × 行数"条压到 2 行，且位置一个不丢。 */
        int others = 0;
        for (int j = i + 1; j < errors.count; j++) {
            if (!errors.list[j].printed && error_same_kind(err, &errors.list[j])) others++;
        }
        if (others > 0) {
            int col = 0;
            int sep = 0;
            fprintf(stderr, "    同类另有 %d 处：", others);
            for (int j = i + 1; j < errors.count; j++) {
                const Error* other = &errors.list[j];
                if (other->printed || !error_same_kind(err, other)) continue;
                if (col == 12) {
                    fprintf(stderr, "\n        ");
                    col = 0;
                    sep = 0;
                }
                if (other->repeat_count > 1) {
                    fprintf(stderr, "%s行 %d×%d", sep ? "、" : "", other->line, other->repeat_count);
                } else {
                    fprintf(stderr, "%s行 %d", sep ? "、" : "", other->line);
                }
                sep = 1;
                col++;
            }
            fprintf(stderr, "\n");
        }
    }
    
    fprintf(stderr, "===================\n\n");
}

// ============================================================================
// 警告系统（"担心系统"）
// ============================================================================

static void warning_add(WarnType type, int line, const char* msg) {
    if (silence_depth > 0) { silenced_warnings++; return; }
    // 合并相同警告（同类型、同文件、同行、同消息）
    if (warnings.count > 0) {
        Warning* last = &warnings.list[warnings.count - 1];
        if (last->type == type && last->line == line &&
            strcmp(last->msg, msg) == 0 && last->filename[0] != '\0') {
            const char* fname = current_filename[0] ? current_filename : "";
            if (strcmp(last->filename, fname) == 0) {
                last->repeat_count++;
                return;
            }
        }
    }

    if (warnings.count >= MAX_WARNINGS) {
        // ★ 2026-11-09：原来**完全静默**（连一句提示都没有）⇒ 用户以为只有 256 条警告。
        //   和错误那条一样：只提示一次，总数在报告处汇总。
        if (dropped_warnings == 0) {
            fprintf(stderr, "\n[注意] 警告数已超过上限 %d，后续警告不再逐条记录\n", MAX_WARNINGS);
        }
        dropped_warnings++;
        return;
    }

    Warning* w = &warnings.list[warnings.count++];
    w->type = type;
    w->line = line;
    w->column = current_column;
    w->repeat_count = 1;
    strncpy(w->msg, msg, sizeof(w->msg) - 1);
    w->msg[sizeof(w->msg) - 1] = '\0';

    if (current_filename[0]) {
        size_t len = strlen(current_filename);
        if (len > sizeof(w->filename) - 1) {
            len = sizeof(w->filename) - 1;
        }
        memcpy(w->filename, current_filename, len);
        w->filename[len] = '\0';
    } else {
        w->filename[0] = '\0';
    }
}

static void warning_add_at(WarnType type, int line, int column, const char* msg) {
    int saved_column = current_column;
    current_column = column;
    warning_add(type, line, msg);
    current_column = saved_column;
}

int warning_has_any(void) {
    return warnings.count > 0;
}

void warning_clear(void) {
    warnings.count = 0;
}

/* 警告版的同"类"判定（与 error_same_kind 同款；警告没有 printed 边界，全部参与归并） */
static int warning_same_kind(const Warning* a, const Warning* b) {
    return a->type == b->type
        && a->filename[0] != '\0'
        && strcmp(a->filename, b->filename) == 0
        && strcmp(a->msg, b->msg) == 0;
}

void warning_print_all(void) {
    if (warnings.count == 0) return;

    // ★ 2026-12-07：**警告也要落盘**（无控制台的发布版 / `LENO_LOG` 显式要日志时）。
    //   仍然是**延迟创建**：只在真有警告时才建文件 ⇒ 干净的成功运行不会留下 logs 目录 ✓
    //   （错误 / 崩溃本来就会建；缺的只是"只有警告、没有错误"那一类场景 ✓）
    leno_log_ensure_open();

    int total = 0;
    for (int i = 0; i < warnings.count; i++) {
        total += warnings.list[i].repeat_count;
    }

    // 展示条数 = 归并后的"类"数（同 error_print_all：同一根因跨行的复现算一类）
    int shown_kinds = 0;
    for (int i = 0; i < warnings.count; i++) {
        int is_head = 1;
        for (int j = 0; j < i; j++) {
            if (warning_same_kind(&warnings.list[j], &warnings.list[i])) { is_head = 0; break; }
        }
        if (is_head) shown_kinds++;
    }

    // 与 error_print_all 同口径：把超限丢掉的也算进总数 ✓
    fprintf(stderr, "\n=== 发现 %d 个警告", total + dropped_warnings);
    if (total > shown_kinds) {
        fprintf(stderr, "（%d 种，已合并重复）", shown_kinds);
    }
    fprintf(stderr, " ===\n");
    if (dropped_warnings > 0) {
        fprintf(stderr, "（其中 %d 个超出上限未记录详情 —— 修掉上面这些后重新编译会继续报）\n",
                dropped_warnings);
    }

    for (int i = 0; i < warnings.count; i++) {
        Warning* w = &warnings.list[i];

        /* 同 error_print_all：同一根因只在**首次出现处**打完整信息，其余位置收进「同类另有 N 处」 */
        int is_head = 1;
        for (int j = 0; j < i; j++) {
            if (warning_same_kind(&warnings.list[j], w)) { is_head = 0; break; }
        }
        if (!is_head) continue;

        const char* type_str = "警告";

        switch (w->type) {
            case WARN_FOR_EMPTY_RANGE: type_str = "空循环"; break;
            case WARN_UNUSED_VAR:      type_str = "未使用变量"; break;
            case WARN_SHADOW_VAR:      type_str = "变量遮蔽"; break;
            case WARN_DEPRECATED:      type_str = "弃用"; break;
            case WARN_BAD_ESCAPE:      type_str = "无效转义"; break;
            case WARN_IMPLICIT_TRUNC:  type_str = "隐式截断"; break;
            case WARN_UNREACHABLE:     type_str = "不可达代码"; break;
            case WARN_NULL_FIELD_CHAIN: type_str = "空值链式访问"; break;
            case WARN_OR_TYPE_GUARD:   type_str = "or类型守卫"; break;
            case WARN_GENERIC_NO_CONSTRAINT: type_str = "泛型无约束"; break;
            case WARN_NULLABLE_ARITH:  type_str = "可空类型运算"; break;
            case WARN_EMPTY_SOURCE:    type_str = "空源文件"; break;
            case WARN_ASSIGN_IN_COND:  type_str = "条件中的赋值"; break;
            case WARN_FOR_IN_COND:     type_str = "for头成员测试"; break;
            case WARN_IF_BRANCH_TYPE_MISMATCH: type_str = "分支类型不一致"; break;
            case WARN_PARTIAL_DECL_INIT: type_str = "部分初值声明"; break;
            case WARN_FIELD_NO_INIT:   type_str = "字段未初始化"; break;
            case WARN_AMBIGUOUS_MODULE: type_str = "模块名歧义"; break;
            case WARN_BUILTIN_MODULE_SHADOWED: type_str = "内置模块名被遮蔽（同名文件/变量）"; break;
            case WARN_NATIVE_TYPE_NAME_CLASH: type_str = "与native类型同名"; break;
            case WARN_SYMTAB_INCOMPLETE: type_str = "符号表可能不完整"; break;
            case WARN_FIELD_SHADOW_ASSIGN: type_str = "遮蔽字段的赋值"; break;
            case WARN_SELF_FORWARD:          type_str = "疑似无限递归"; break;
            case WARN_METHOD_NAME_AMBIGUOUS: type_str = "同名歧义（可能走错目标）"; break;
            case WARN_MISSING_RETURN:  type_str = "漏写 return"; break;
            case WARN_PRINTF_NO_FORMAT: type_str = "printf不做格式化"; break;
            case WARN_NOT_PRECEDENCE: type_str = "not的优先级陷阱"; break;
            case WARN_MODULE_ALIAS_SHADOWED: type_str = "模块别名被遮蔽"; break;
            case WARN_STRUCT_NAME_CLASH:     type_str = "struct跨模块撞名"; break;
            case WARN_DEFAULT_VAR_SNAPSHOT:  type_str = "默认值快照"; break;
            case WARN_SWITCH_CASE_TYPE:      type_str = "case类型不可达"; break;
            case WARN_SLICE_NEG_END:         type_str = "切片负终点"; break;
            case WARN_DUPLICATE_CASE:        type_str = "重复case值"; break;
            case WARN_OVERLAP_CASE:          type_str = "区间重叠"; break;
            case WARN_DIV_ZERO:              type_str = "字面量除零"; break;
            case WARN_NEG_SHIFT:             type_str = "负数移位"; break;
            case WARN_VOID_CALL_VALUE:       type_str = "void调用结果"; break;
            case WARN_MULTI_RET_DEGRADE:     type_str = "多返回值被截断"; break;
            case WARN_NULLABLE_FLOW:         type_str = "可空值流入非可空"; break;
            case WARN_GENERIC_CONCRETE_VALUE: type_str = "具体值流入类型形参"; break;
            case WARN_GENERIC_TO_CONCRETE:    type_str = "泛型值流入具体类型"; break;
            case WARN_BITFIELD_OVERRANGE:    type_str = "位域截断"; break;
            case WARN_CALLBACK_EXTRA_PARAM:  type_str = "回调多余形参"; break;
            case WARN_PAYLOAD_ENUM_TAG_CASE: type_str = "载荷enum数字case"; break;
            case WARN_IS_ALWAYS_FALSE:       type_str = "is恒为false"; break;
            // ★ 2026-11-14：补齐下面这批"有枚举、有调用点、却没有类别名"的警告 ——
            //   原来它们打印成 `warning: [] ...`（类别名静默为空），排查时少一半信息。
            case WARN_EMPTY_ENUM:            type_str = "空enum"; break;
            case WARN_SWITCH_NOT_EXHAUSTIVE: type_str = "switch未盖全"; break;
            case WARN_REG_PRESSURE:          type_str = "寄存器压力"; break;
            case WARN_CLIB_CSTRUCT_AS_PTR:   type_str = "clib裸cstruct"; break;
            case WARN_DEFER_LATE_WRITE:      type_str = "defer后改值"; break;
            case WARN_DUP_ENUM_VALUE:        type_str = "enum值重复"; break;
            case WARN_FORMAT_SPEC:           type_str = "格式串与实参不匹配"; break;
            case WARN_ITER_MUTATE:           type_str = "遍历中修改容器"; break;
            case WARN_CROSS_TYPE_EQ:         type_str = "跨类型比较恒假"; break;
            // （原 WARN_EMPTY_CATCH / WARN_IMPOSSIBLE_CAST 已升为错误 ⇒ 类别名移入消息前缀 ✓）
            default: break;
        }

        // 输出格式兼容 VSCode/GCC 终端链接（ctrl+点击跳转）
        // 标准格式: filename(line,column): warning: message
        if (w->filename[0] && w->column > 0) {
            fprintf(stderr, "%s(%d,%d): warning: [%s] %s",
                    w->filename, w->line, w->column, type_str, w->msg);
        } else if (w->filename[0]) {
            fprintf(stderr, "%s(%d): warning: [%s] %s",
                    w->filename, w->line, type_str, w->msg);
        } else if (w->column > 0) {
            fprintf(stderr, "<stdin>:%d:%d: warning: [%s] %s",
                    w->line, w->column, type_str, w->msg);
        } else {
            fprintf(stderr, "<stdin>:%d: warning: [%s] %s", w->line, type_str, w->msg);
        }

        if (w->repeat_count > 1) {
            fprintf(stderr, " (重复 %d 次)", w->repeat_count);
        }
        fprintf(stderr, "\n");

        /* 同类其余位置并成一行（每行最多 12 个，超了续行）—— 与 error_print_all 同款 */
        int others = 0;
        for (int j = i + 1; j < warnings.count; j++) {
            if (warning_same_kind(w, &warnings.list[j])) others++;
        }
        if (others > 0) {
            int col = 0;
            int sep = 0;
            fprintf(stderr, "    同类另有 %d 处：", others);
            for (int j = i + 1; j < warnings.count; j++) {
                const Warning* other = &warnings.list[j];
                if (!warning_same_kind(w, other)) continue;
                if (col == 12) {
                    fprintf(stderr, "\n        ");
                    col = 0;
                    sep = 0;
                }
                if (other->repeat_count > 1) {
                    fprintf(stderr, "%s行 %d×%d", sep ? "、" : "", other->line, other->repeat_count);
                } else {
                    fprintf(stderr, "%s行 %d", sep ? "、" : "", other->line);
                }
                sep = 1;
                col++;
            }
            fprintf(stderr, "\n");
        }
    }

    fprintf(stderr, "=====================\n\n");
}

// ============================================================================
// T19：把包层扫出来的"模块名歧义"报成编译期警告
// ----------------------------------------------------------------------------
// 实现放在这里而不是各调用方：编译器（main.c）与 LSP（leno_lsp/leno_compiler_lib.c）
// 都要用，而这两处不共享同一个源文件 —— 只有 error.c 两边都链。
// 位置挂在**实际生效**（搜索路径靠前）那份文件上：终端里可 ctrl+点击直接跳过去，
// 比原来那句"模块 'x' 中没有方法 y"好定位得多。
// ⚠ 调用方必须把它放在 error_clear() / warning_clear() **之后**（否则警告当场被清掉）。
// ============================================================================
void error_report_shadowed_module(void* ctx, const char* name, const char* winner, const char* shadowed) {
    (void)ctx;
    (void)name;
    char msg[BUFFER_MEDIUM];
    snprintf(msg, sizeof(msg),
             "被同名模块遮蔽：%s（内容不同）；消解：改用包入口名或 ./ 相对路径，别用裸文件名",
             shadowed);
    /* error_get_filename() 返回的是内部缓冲区 ⇒ 先拷出来再改，否则会被覆盖 */
    char saved[BUFFER_LARGE];
    saved[0] = '\0';
    const char* cur = error_get_filename();
    if (cur) {
        strncpy(saved, cur, sizeof(saved) - 1);
        saved[sizeof(saved) - 1] = '\0';
    }
    error_set_filename(winner);
    warning_add_at(WARN_AMBIGUOUS_MODULE, 1, 1, msg);
    error_set_filename(saved[0] ? saved : NULL);
}

// ============================================================================
// ★ 2026-10-11：无控制台发布版的**错误可见性**（唯一实现；说明见 include/leno_error.h）
// ----------------------------------------------------------------------------
// 症状（用户实录 ✓）：GUI 打包产物（`_console(false)` ⇒ 无控制台版 VM）**双击**运行 ⇒
//   Windows GUI 子系统进程没有控制台 ⇒ 所有 `fprintf(stderr, …)`（含已带位置的调用栈）
//   **全部消失** ✗ ⇒ 用户只看到"闪一下就没了"，作者一行线索都拿不到 ✓。
//   （Linux 从 .desktop 启动、macOS 从 Finder 启动同理 ✓）
//
// 分层对策：
//   ① 有父控制台 ⇒ **接回去**（Windows AttachConsole(ATTACH_PARENT_PROCESS) + 重开 CONOUT$）
//      ⇒ 在终端里跑打包产物也能看到全部输出 ✓
//   ② 真·双击（无控制台 ✓）⇒ **stdout/stderr 一起接到日志文件** ⇒ 现有所有 fprintf/print
//      一行不改就全落盘 ✓（含调用栈 ✓）；路径三级回退：LENO_LOG → exe 同目录 logs\ → 用户目录
//   ③ stderr 若**已被捕获**（管道/文件/CI/`_exec` 子进程/无头用例 ✓）⇒ **什么都不动** ✓
//      —— 动了会把别人的捕获搞坏 ✗，也会让套件假失败 ✗（这条是"只认真·双击"的判据 ✓）
//   ④ 崩溃兜底与弹窗见下方两个小节 ✓
// ============================================================================

static char g_leno_log_path[MAX_PATH_LEN] = "";   // 日志绝对路径（空 = 没开日志 ✓）
static int  g_leno_log_fd = -1;                   // 崩溃兜底要用的**异步安全** fd（见 ④ ✓）
static int  g_leno_err_inited = 0;                // 幂等（多个入口调用只生效一次 ✓）
static int  g_leno_logging_active = 0;            // 输出是否已被日志接管（= 允许弹框的唯一前提 ✓）
// ★ 2026-10-16（用户实测两轮）：**日志文件与 logs 目录都不该"先建出来"** ✗
//   第一版是"启动就建、成功再删"—— 用户一眼就看出来了（"文件夹还是出现了，关闭后才自动删除，
//   感觉很奇葩" ✗✗）。正解是**延迟创建**：路径先算好放这儿，**等真要写那一刻**才建 ✓
//   ⇒ 成功运行全程**连目录都不出现** ✓；出错 / 有警告 / 崩溃时那一刻才建（那才是要留证据的时候 ✓）
static int  g_leno_log_pending = 0;               // 路径已定、但**还没建**（1 = 待建 ✓）
static char g_leno_log_dir[MAX_PATH_LEN] = "";    // 日志所在目录（崩溃兜底里要它来 mkdir ✓）
#ifdef _WIN32
static wchar_t g_leno_log_path_w[MAX_PATH_LEN] = L"";   // 宽字符路径：崩溃兜底里 CreateFileW 用
static wchar_t g_leno_log_dir_w[MAX_PATH_LEN] = L"";    //   （崩溃上下文**不能** snprintf/转码 ✗ ⇒ 提前算好 ✓）
#endif

static void leno_install_crash_handlers(void);    // ④ 的实现在本节之后 ✓
static void leno_crash_write(const char* kind, unsigned long code);   // 同上（自检钩子要用 ✓）

const char* leno_error_log_path(void) {
    return g_leno_log_path[0] ? g_leno_log_path : NULL;
}

// stderr 现在**有没有人接**（= 输出不会白丢 ✓）。
// 判据（保守方向 ✓：拿不准就当"有人接" ⇒ 我们不动 ✓ —— 少写一份日志没关系，
// 但绝不能把别人的捕获搞坏 ✗，也绝不能把本该显示的输出抢走 ✗）：
//   ① 管道 / 普通文件 ⇒ **有人接** ✓（终端重定向、CI、`_exec` 子进程、无头用例 ✓）
//   ② 真控制台 ⇒ 有人接 ✓（人看得见 ✓）
//   ③ 其余（句柄无效 / NUL / POSIX 上非 tty 非管道非文件 ✓）⇒ **没人接** ⇒ 才落日志 ✓
//      —— Windows 双击 GUI 打包产物就是 ③ ✓
static int leno_one_fd_has_reader(int which) {
#ifdef _WIN32
    // which: 1 = stdout ✓ 2 = stderr ✓
    // ★ 判据只认**"句柄真的没有"**（NULL / INVALID / FILE_TYPE_UNKNOWN ✓）⇒ 才认为"没人接" ✓。
    //   \u26a0 为什么不再用"CHAR + 没有控制台窗口"当判据（实测教训 ✗）：
    //     打包产物（`leno_vm_gui.exe` ✓）在**重定向到文件**时 `GetFileType` 也报 **CHAR(0x2)** ✗
    //     （同条件下普通 GUI 探针报 DISK(0x1) ✓ ⇒ 两者在句柄层就分不开 ✗），而 `GetConsoleWindow()`
    //     在 IDE / 无控制台环境里恒为 NULL ✗ ⇒ 旧判据会把"**文件重定向**"也当成没人接 ✗
    //     ⇒ 接管后把用户的重定向冲掉、文件 0 行 ✗✗（实测：`app.exe > out.txt` 空文件、exit=0 ✓）。
    //   ⇒ 取**保守方向**：宁可少接管一次（输出照旧打屏/进管道 ✓），也绝不动别人接好的输出 ✓。
    //   ⇒ 想要日志的场合用**显式**开关 `LENO_LOG=<路径>`（见 leno_error_init ✓ 它强制接管 ✓）。
    HANDLE h = GetStdHandle(which == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
    if (h == NULL || h == INVALID_HANDLE_VALUE) return 0;
    return GetFileType(h) != FILE_TYPE_UNKNOWN ? 1 : 0;
#else
    int fd = (which == 1) ? 1 : 2;
    struct stat st;
    if (fstat(fd, &st) != 0) return 0;          // fd 无效 ⇒ 没人接 ✓
    return 1;                                   // tty / 管道 / 文件 / /dev/null 一律当"有去处" ✓
#endif
}

// ★ 2026-10-11（实测抓到的真 bug ✗）：**stdout 与 stderr 要分别判** ✓。
//   只判 stderr 会漏掉最常见的一类用法 —— `app.exe | grep x` / PowerShell 的
//   `& app.exe 2>&1 | Out-String` / CI 里只接 stdout ⇒ **stdout 是管道、stderr 不是** ✗
//   ⇒ 旧代码把 stdout 也一起抢进日志 ✗ ⇒ **被捕获的那一路反而什么都收不到** ✗✗
//   （实测：无头跑游戏，屏幕上 0 行输出 ✓ 就是它 ✓）。
//   判据改成"**两路都有去处才算有人接**" ✓：任一路没人接 ⇒ 不接管 ✓（绝不抢 ✓）；
//   两路都没人接（真·双击 ✓）⇒ 才接管 ✓。
static int leno_output_has_reader(void) {
    return leno_one_fd_has_reader(1) && leno_one_fd_has_reader(2);
}

#ifdef _WIN32
// 这一路（1 = stdout ✓ 2 = stderr ✓）现在**能不能用**（句柄有效、有去处 ✓）。
// 与 has_reader 的区别：usable 只问"句柄有效吗"（管道 / 文件 / 控制台都算能用 ✓），
//   它专门用来决定"AttachConsole 之后要不要把它重开成 CONOUT$" ✓ ——
//   **已经能用的绝不碰** ✓（碰了就把用户的重定向冲掉 ✗ 见 leno_error_init 里的实测说明 ✓）
static int leno_one_fd_usable(int which) {
    HANDLE h = GetStdHandle(which == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
    if (h == NULL || h == INVALID_HANDLE_VALUE) return 0;
    return GetFileType(h) != FILE_TYPE_UNKNOWN ? 1 : 0;
}
#endif

// 给日志文件建父目录（只建一层 ✓ —— logs\ 不存在是唯一现实情况 ✓）
static void leno_ensure_parent_dir(const char* file) {
    char dir[MAX_PATH_LEN];
    snprintf(dir, sizeof(dir), "%s", file);
    char* slash = strrchr(dir, '/');
    char* bslash = strrchr(dir, '\\');
    char* cut = (bslash && (!slash || bslash > slash)) ? bslash : slash;
    if (!cut || cut == dir) return;
    *cut = '\0';
#ifdef _WIN32
    _mkdir(dir);
#else
    mkdir(dir, 0755);
#endif
}

// 取"本进程 exe 的绝对路径"（取不到返回 0 ✓）
static int leno_self_exe_path(char* out, size_t n) {
    out[0] = '\0';
#ifdef _WIN32
    // W 版 + utf16_to_utf8：路径里有中文（本仓的发布目录就是中文名 ✓）也不乱码 ✓
    wchar_t wbuf[MAX_PATH_LEN];
    DWORD len = GetModuleFileNameW(NULL, wbuf, (DWORD)(sizeof(wbuf) / sizeof(wbuf[0])));
    if (len == 0 || len >= (DWORD)(sizeof(wbuf) / sizeof(wbuf[0]))) return 0;
    wbuf[len] = L'\0';
    char* u8 = utf16_to_utf8(wbuf);
    if (!u8) return 0;
    snprintf(out, n, "%s", u8);
    free(u8);
    return out[0] != '\0';
#else
    return platform_self_exe_path(out, n);
#endif
}

// 取"本 exe 所在目录"（取不到返回 0 ✓ —— 调用方降级到用户目录 ✓）
static int leno_exe_dir(char* out, size_t n) {
    if (!leno_self_exe_path(out, n)) return 0;
    char* slash = strrchr(out, '/');
    char* bslash = strrchr(out, '\\');
    char* cut = (bslash && (!slash || bslash > slash)) ? bslash : slash;
    if (!cut) { out[0] = '\0'; return 0; }
    *cut = '\0';
    return out[0] != '\0';
}

#ifdef _WIN32
// ★ 2026-10-11：本二进制是 **GUI 子系统** 还是 **控制台子系统**（读自身 PE 头 ✓ 不改构建脚本 ✓）。
//   为什么必须分：Windows 上"没有控制台窗口"有两种情形 ——
//     ① **GUI 子系统**（`leno_vm_gui.exe` / 打包产物 ✓）被双击 ⇒ 输出真的没人接 ⇒ **该接管** ✓；
//     ② **控制台子系统**（`leno.exe` / `leno_vm.exe` ✓）在一个"没有可见窗口"的环境里被启动
//        （IDE 里的 PowerShell ✓ 实测就是 `GetConsoleWindow()==NULL` ✗）⇒ 用户**其实看得见**
//        输出（终端在 ✓）⇒ 接管的唯一效果是**在 `build\logs\` 里攒垃圾日志** ✗（实测撞到 ✓）。
//   ⇒ 判据：只有 GUI 子系统才做这次接管 ✓；控制台子系统永不接管 ✓。
//   PE 头：e_lfanew(0x3C) → PE 签名 4 字节 → COFF 头 20 字节 → OptionalHeader 里的
//   Subsystem 字段（PE32/PE32+ 都在 OptionalHeader 偏移 68 ✓）= 2 表示 IMAGE_SUBSYSTEM_WINDOWS_GUI ✓
static int leno_is_gui_subsystem(void) {
    char exe[MAX_PATH_LEN];
    if (!leno_self_exe_path(exe, sizeof(exe))) return 0;
    FILE* f = fopen(exe, "rb");
    if (!f) return 0;
    unsigned char dos[64];
    if (fread(dos, 1, sizeof(dos), f) != sizeof(dos) || dos[0] != 'M' || dos[1] != 'Z') {
        fclose(f); return 0;
    }
    long pe_off = (long)dos[0x3C] | ((long)dos[0x3D] << 8) | ((long)dos[0x3E] << 16) | ((long)dos[0x3F] << 24);
    if (pe_off <= 0 || fseek(f, pe_off, SEEK_SET) != 0) { fclose(f); return 0; }
    // ⚠ 缓冲要覆盖到 OptionalHeader 偏移 68+2 处（= 相对 pe_off 的 92/93 字节 ✓）：
    //   PE 签名 4 + COFF 20 + OptionalHeader 里 Subsystem 的偏移 68 ⇒ 至少 94 字节 ✓
    //   （第一版给了 72 ✗ ⇒ gcc `-Warray-bounds` 当场抓住 ✓ 这就是"构建 0 警告"的用处 ✓）
    unsigned char hdr[96];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) { fclose(f); return 0; }
    fclose(f);
    if (hdr[0] != 'P' || hdr[1] != 'E' || hdr[2] != 0 || hdr[3] != 0) return 0;
    unsigned subsystem = hdr[24 + 68] | ((unsigned)hdr[24 + 69] << 8);
    return subsystem == 2 ? 1 : 0;   // IMAGE_SUBSYSTEM_WINDOWS_GUI
}
#endif

// 选日志路径（三级回退 ✓）：① LENO_LOG ② exe 同目录 logs\ ③ 用户目录
static void leno_pick_log_path(char* out, size_t n) {
    const char* env = getenv("LENO_LOG");
    if (env && env[0]) { snprintf(out, n, "%s", env); return; }

    char dir[MAX_PATH_LEN];
    if (leno_exe_dir(dir, sizeof(dir))) {
#ifdef _WIN32
        snprintf(out, n, "%s\\logs\\leno_error.log", dir);
#else
        snprintf(out, n, "%s/logs/leno_error.log", dir);
#endif
        return;
    }
#ifdef _WIN32
    const char* base = getenv("LOCALAPPDATA");
    if (!base || !base[0]) base = getenv("TEMP");
    if (!base || !base[0]) base = ".";
    snprintf(out, n, "%s\\Leno\\logs\\leno_error.log", base);
#else
    const char* base = getenv("XDG_STATE_HOME");
    if (base && base[0]) {
        snprintf(out, n, "%s/leno/logs/leno_error.log", base);
    } else {
        const char* home = getenv("HOME");
        if (!home || !home[0]) home = ".";
        snprintf(out, n, "%s/.local/state/leno/logs/leno_error.log", home);
    }
#endif
}

void leno_error_init(void) {
    if (g_leno_err_inited) return;
    g_leno_err_inited = 1;

#ifdef _WIN32
    // ① 终端里跑（父进程有控制台 ✓）：接回去，这样 GUI 打包产物在 cmd/PowerShell 里
    //    也能看到全部输出 ✓（双击时这句返回 FALSE ⇒ 落到 ② ✓）
    // ⚠ 实测抓到的真 bug ✗：**只把"当前不可用"的那一路接回来** ✓ —— 无条件 freopen("CONOUT$")
    //   会把用户已有的**重定向**（`app.exe > out.txt` / `app.exe | grep x` ✓）直接冲掉 ✗✗
    //   ⇒ 表现是"输出既不在文件里也不在屏上"（实测：重定向文件 0 行 ✓ 而 exit=0 ✓）。
    //   AttachConsole 只是"让控制台存在" ✓，**不该顺手改掉已经能用的标准流** ✓。
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* f;
        if (!leno_one_fd_usable(1)) { f = freopen("CONOUT$", "w", stdout); (void)f; }
        if (!leno_one_fd_usable(2)) { f = freopen("CONOUT$", "w", stderr); (void)f; }
        {
            HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
            if (h == NULL || h == INVALID_HANDLE_VALUE || GetFileType(h) == FILE_TYPE_UNKNOWN) {
                f = freopen("CONIN$", "r", stdin); (void)f;
            }
        }
        // 接回来的控制台也要 UTF-8（VM 侧本来没有这句 ✓ 顺手补上，中文错误信息才不乱码 ✓）
        SetConsoleOutputCP(CP_UTF8);
        SetConsoleCP(CP_UTF8);
    }
#endif

    // ★★ 2026-10-25 修（用户反馈："出现了野指针居然 leno 崩溃而不是报错"）★★
    //   崩溃兜底**必须在这里就装** —— 原来它装在本函数末尾，而末尾之前有两条 `return`：
    //     ① 输出有人接（终端 / 管道 / 重定向文件）⇒ return ✗
    //     ② 非 GUI 子系统（`leno.exe` / `leno_vm.exe` 都是控制台子系统）⇒ return ✗
    //   两条加起来 = **终端里跑永远没有崩溃处理器** ⇒ 野指针（访问违例）只留下一个
    //   exit code 0xC0000005，一个字都不报（实测：cstruct use-after-free / `Ptr` 写非法地址）✗✗
    //   ⇒ 现在紧接"接回父控制台"之后安装（此时 stderr 可用 ✓），下面那些"要不要接管日志"
    //     的判据只影响**往哪儿写**，不该影响"装不装" ✓
    leno_install_crash_handlers();

    // 自检钩子（保留）：`LENO_CRASH_SELFTEST=1` ⇒ 启动时**故意**走一遍崩溃报告路径。
    //   为什么留：这条链路平时没法验证（总不能天天人为崩一次），而它恰恰最容易"悄悄失效"
    //   —— 实测就踩到过"处理器压根没装（被前面的 return 跳过）⇒ 崩溃一个字都不报" ✓
    {
        const char* st = getenv("LENO_CRASH_SELFTEST");
        if (st && st[0]) {
            leno_crash_write("自检（LENO_CRASH_SELFTEST）", 0xC0000005UL);
        }
    }

    // 输出有人接（管道 / 文件 / 控制台 / 甚至是"说不清但句柄有效" ✓）⇒ 绝不插手 ✓
    // ★ `LENO_LOG=<路径>` 是**显式要求**日志 ⇒ 跳过这条判据强制接管 ✓（但**仍**只对 GUI 子系统 ✓）
    {
        const char* envLog = getenv("LENO_LOG");
        int forced = (envLog && envLog[0]) ? 1 : 0;
        if (!forced && leno_output_has_reader()) return;
    }
#ifdef _WIN32
    // ★ 只有 **GUI 子系统**的二进制才做这次接管 ✓（判据见 leno_is_gui_subsystem 的说明）：
    //   控制台子系统（leno.exe / leno_vm.exe ✓）的 stdout/stderr 永远有去处（终端/父进程 ✓），
    //   接管的唯一效果是在 `build\logs\` 攒垃圾日志 ✗ ⇒ 直接返回 ✓
    //   ⚠ 例外：`LENO_LOG=<路径>` 是**显式要求**（自检 / 排查）⇒ 控制台二进制也允许接管 ✓
    //     （与 Linux 侧口径一致：那边只看 has_reader，没有"GUI 子系统"这一层 ✓）
    if (!leno_is_gui_subsystem()) {
        const char* envLog = getenv("LENO_LOG");
        if (!(envLog && envLog[0])) return;
    }
#endif

    // ② 真·双击（无控制台）：**先把路径算好，但什么都不建** ✓
    //   ★★ 2026-10-16（用户实测两轮）★★
    //     第一版：启动就建日志 + 成功跑完再删 —— 用户一眼看出来了："文件夹还是出现了，
    //       只是关闭软件后就自动删除，感觉很奇葩" ✗✗（"先脏一下再擦"本来就不该做 ✓）
    //     现在：**路径算好挂着（g_leno_log_pending），等真要写的那一刻才建** ✓
    //       · 成功运行 ⇒ 全程**连目录都不出现** ✓✓
    //       · 运行时出错 ⇒ 错误打印前那一刻建（`leno_log_ensure_open` ✓）
    //       · 崩溃 ⇒ 崩溃兜底里建（见 ④ ✓）
    //   ⚠ 唯一例外是 `LENO_LOG=<路径>`：那是用户**显式要**日志 ⇒ 立刻接管（要的是全程捕获 ✓）
    char path[MAX_PATH_LEN];
    leno_pick_log_path(path, sizeof(path));
    if (!path[0]) return;
    snprintf(g_leno_log_path, sizeof(g_leno_log_path), "%s", path);
    // 目录也先算出来（崩溃兜底要拿它 mkdir；崩溃上下文里不能再 snprintf/转码 ✗）
    {
        snprintf(g_leno_log_dir, sizeof(g_leno_log_dir), "%s", path);
        char* sep1 = strrchr(g_leno_log_dir, '\\');
        char* sep2 = strrchr(g_leno_log_dir, '/');
        char* sep = (sep1 && (!sep2 || sep1 > sep2)) ? sep1 : sep2;
        if (sep && sep != g_leno_log_dir) *(sep) = '\0';
    }
#ifdef _WIN32
    {
        wchar_t* wp = utf8_to_utf16(g_leno_log_path);
        wchar_t* wd = utf8_to_utf16(g_leno_log_dir);
        if (wp) { wcsncpy(g_leno_log_path_w, wp, MAX_PATH_LEN - 1); free(wp); }
        if (wd) { wcsncpy(g_leno_log_dir_w, wd, MAX_PATH_LEN - 1); free(wd); }
    }
#endif
    g_leno_log_pending = 1;

    // （崩溃兜底已在函数开头安装 —— 见上面那段说明 ✓；它自己会在崩溃那一刻把日志建出来 ✓）

    // 显式指定路径 ⇒ 立刻接管（用户要的就是"从头到尾都在" ✓）；否则**什么都不做** ✓
    {
        const char* envLog = getenv("LENO_LOG");
        if (envLog && envLog[0]) leno_log_ensure_open();
    }
}

// ============================================================================
// ③b **延迟创建**日志（2026-10-16）：真要写的那一刻才建文件（含 logs 目录）
// ----------------------------------------------------------------------------
// 调用点：
//   · 运行期错误打印之前（vm_exception.inc）—— 错误信息与调用栈要落盘 ✓
//   · `leno_error_report_exit`（非零退出时）—— 拿到那一刻才建的兜底 ✓
//   · `LENO_LOG=<路径>`（init 里）—— 用户显式要日志 ⇒ 立刻接管 ✓
// 为什么"建文件"这一步**必须**推迟到这里（而不是启动就建）：
//   用户实测两轮 —— 启动就建 + 成功再删 ⇒ "文件夹还是出现了" ✗（先脏后擦一样难看 ✓）
//   ⇒ 只有**真要有内容**时才建 ⇒ 成功运行全程连目录都不出现 ✓✓
// ⚠ 幂等：已开 ⇒ 直接返回 ✓；建不出来（只读目录 / 无权限）⇒ 放弃并清 pending（不再重试 ✓，
//   下次仍按"没日志"处理 ⇒ 弹框也会照旧被 `g_leno_logging_active` 挡住 ✓）
// ⚠ **追加**语义 + 超 256KB 重开一份（见下面的说明 ✓）
// ============================================================================
void leno_log_ensure_open(void) {
    if (g_leno_logging_active) return;                        // 已经开着 ✓
    if (!g_leno_log_pending || g_leno_log_path[0] == '\0') return;

    leno_ensure_parent_dir(g_leno_log_path);                  // ★ 到这一刻才建目录 ✓

    // ⚠ 日志是**追加**的 ✓ ⇒ 不加约束会无上限长大 ✗（同一程序反复启动会一段段堆头 ✓）：
    //   · 只在**空文件**（或刚重开 ✓）时写那段说明头 ✓；
    //   · 超过 256KB 就**重开一份** ✓（上次的错已经没意义了 ✓ 本次的错误一定在后面 ✓）
    long old_size = 0;
    {
        FILE* probe = fopen(g_leno_log_path, "rb");
        if (probe) {
            if (fseek(probe, 0, SEEK_END) == 0) old_size = ftell(probe);
            fclose(probe);
        }
    }
    int fresh = (old_size <= 0);
    if (old_size > 256 * 1024) {
        remove(g_leno_log_path);
        fresh = 1;
    }

    FILE* f = freopen(g_leno_log_path, "a", stdout);
    if (!f) {                                                 // 建不出来 ⇒ 放弃（不再重试 ✓）
        g_leno_log_pending = 0;
        return;
    }
    // ★ 让 stderr **共用 stdout 那个文件位置** ✓ —— 直接再 freopen(stderr) 同一路径会得到
    //   两个**独立**位置 ⇒ 两路输出在日志里互相插队、一行被另一行劈成两半 ✗
    //   （实测撞到过：print 的整行被 [崩溃] 行从中间切开 ✓）
    //
    // ★★ 2026-10-16 修（用户实测：**弹了错误框、日志却是空的** ✗✗）★★
    //   真因：**无控制台的 GUI 进程里 `stderr` 根本没关联到任何 fd**（`_fileno(stderr)` 是 -2，
    //     不是 2 ✓）⇒ 单独一句 `_dup2(_fileno(stdout), 2)` 必然失败（EBADF）⇒ 此后所有
    //     `fprintf(stderr, …)` 全部**静默丢弃** ✗ —— 而错误信息、带位置的调用栈、
    //     日志头部**全走 stderr** ⇒ 日志里只剩 stdout 的 `print`（用户那个程序出错前没打过
    //     任何 stdout 输出 ⇒ 文件就是 **0 字节** ✓ 与现象完全对上 ✓）。
    //   `stdout` 没这个问题：它是靠上面那句 `freopen` 才**真正关联**上的 ✓
    //   ⇒ 修法：**先 freopen 把 stderr 也关联上**（此时两路的文件位置暂时独立 ✗），
    //     **再 dup2** 把 stderr 的 fd 重定向到 stdout 的 fd ⇒ 位置统一、不插队 ✓✓
    //   （顺序不能反：先 dup2 的话，在"stderr 未关联"的场合它会直接失败 ✗）
#ifdef _WIN32
    {
        FILE* fe = freopen(g_leno_log_path, "a", stderr);   // ① 关联（这步是关键，缺了就整段丢 ✗）
        if (fe) {
            _dup2(_fileno(stdout), _fileno(stderr));        // ② 统一到 stdout 的文件位置 ✓
        }
    }
#else
    dup2(fileno(stdout), fileno(stderr));
#endif
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    g_leno_log_fd = fileno(stdout);

    if (fresh) {
        fprintf(stderr,
                "\n===== Leno 运行时日志（本文件是无控制台发布版的**唯一**输出通道 ✓）=====\n"
                "本文件**只在本程序出错/有警告时才生成**（正常运行不会建它 ✓）；出错时会带上位置与调用栈 ✓\n"
                "提示：把本文件整个发给作者即可定位 ✓（路径：%s）\n\n", g_leno_log_path);
    } else {
        // 追加场景：只留一行分隔，别再堆一遍说明头 ✗（同一程序反复启动会把日志堆满 ✓）
        fprintf(stderr, "\n--- 新的启动 ---\n");
    }
    fflush(stderr);

    g_leno_logging_active = 1;   // 弹窗判据：只有"接管了输出"时才允许弹 ✓（见下 ✓）
}

// ============================================================================
// ④ 崩溃兜底（`SetUnhandledExceptionFilter` / POSIX `signal`）
// ----------------------------------------------------------------------------
// 受控错误（Leno 的 throw / 运行时错误）走的是 ③ 的日志路径 ✓；但**真正的崩溃**
//   （访问违例 / 除零 / abort ✓）根本不经过 Leno 代码 ✗ —— 不挂这个钩子，用户看到的
//   只有系统的"程序已停止工作"（一个字不提 Leno ✓，也不指日志 ✓）。
// ⚠ 这种上下文里只有**异步信号安全**的调用能用 ✗ ⇒ 不能 fprintf / snprintf / malloc ✗
//   ⇒ 这里手写十六进制拼接 ✓ 只用 write(2) ✓（否则会在崩溃时二次死掉 ✓）
// ============================================================================
// ★ 2026-10-25：崩溃定位提供者（VM 初始化时注册 `vm_crash_location`）。
//   为什么加：**野指针**（cstruct/ffi 用错、free 后继续用）在 C 层就是访问违例，
//   原来只报一句"未处理的系统异常，异常码 0xC0000005" —— 用户不知道是**哪一行 Leno
//   代码**引出来的（反馈原话："出现了野指针居然 leno 崩溃而不是报错"）✗
//   现在崩溃行带上 `@ 函数 foo / file.leno:123（当前指令 OP_XXX）` + 野指针排查提示 ✓
//   ⚠ 没有 VM 的场合（纯编译器路径）保持 NULL ⇒ 只少那一段，不影响原有行为 ✓
static void (*g_crash_loc_fn)(char* buf, int bufsz, int* out_len) = NULL;

void leno_set_crash_location_provider(void (*fn)(char* buf, int bufsz, int* out_len)) {
    g_crash_loc_fn = fn;
}

static void leno_crash_write(const char* kind, unsigned long code) {
    char buf[768];
    int n = 0;
    const char* p = "\n[崩溃] ";
    while (*p && n < 700) buf[n++] = *p++;
    p = kind;
    while (*p && n < 700) buf[n++] = *p++;
    p = "，异常码 0x";
    while (*p && n < 700) buf[n++] = *p++;
    {
        static const char hexd[] = "0123456789ABCDEF";
        int shift;
        for (shift = 28; shift >= 0; shift -= 4) {
            unsigned long d = (code >> shift) & 0xFUL;
            buf[n++] = hexd[d];
        }
    }
    // 访问违例 = 野指针/空指针（0xC0000005）；顺带把那类崩溃的常见来源点出来，
    // 免得用户只看到"程序崩了"却不知道去查哪儿 ✓
    if (code == 0xC0000005UL) {
        p = "（访问违例 = 野指针 / 空指针）";
        while (*p && n < 700) buf[n++] = *p++;
    }
    buf[n++] = '\n';
    // 当前执行点（VM 提供；没有 VM 或崩溃在 VM 初始化之前 ⇒ 这一段为空 ✓）
    if (g_crash_loc_fn != NULL) {
        int loc_len = 0;
        char loc[320];
        loc[0] = '\0';
        g_crash_loc_fn(loc, (int)sizeof(loc), &loc_len);
        if (loc_len > 0) {
            int i = 0;
            while (i < loc_len && n < 720) buf[n++] = loc[i++];
            if (n == 0 || buf[n - 1] != '\n') buf[n++] = '\n';
        }
        if (loc_len > 0) {
            p = "  提示：这类崩溃**不受控**（不进 try/catch），常见来源 ——\n"
                "    ① cstruct / ffi 的 Ptr 在 free() 之后继续用\n"
                "    ② from_ptr(p).to_ptr() 这种指针往返（cstruct 不保证原样往返）\n"
                "    ③ write_at / read_at 越过 malloc 的长度\n";
            while (*p && n < 720) buf[n++] = *p++;
        }
    }
    buf[n++] = '\0';
#ifdef _WIN32
    {
        HANDLE h = INVALID_HANDLE_VALUE;
        int opened_here = 0;
        static const char hdr[] =
            "\n===== Leno 运行时日志（崩溃兜底新建）=====\n"
            "本文件**只在本程序出错/崩溃时才生成**（正常运行不会建它 ✓）\n\n";
        if (g_leno_logging_active && g_leno_log_fd >= 0) {
            h = (HANDLE)_get_osfhandle(g_leno_log_fd);       // 日志已经开着 ⇒ 写它 ✓
        } else if (g_leno_log_pending && g_leno_log_path_w[0] != L'\0') {
            // ★ 2026-10-16：日志是**延迟创建**的 ⇒ 崩溃这一刻它通常还不存在（成功运行不建 ✓）
            //   ⇒ 在这里**现建**（这是唯一还能留下证据的机会 ✗）：目录 + 文件，再写崩溃行 ✓
            //   ⚠ 崩溃上下文**只能**用内核 API：路径已在 init 里转成宽字符备好（不能 snprintf/转码 ✗）
            //   ⚠⚠ 判据**必须**是"日志有没有开着"，**绝不能**拿"fd 2 像不像有效"来猜 ✗✗ ——
            //     真·双击时 fd 2 很可能是**从资源管理器继承来的 NUL 设备句柄**（`_get_osfhandle(2)`
            //     看着有效 ✗）⇒ 按老写法会**跳过建文件**、把崩溃行写进 NUL ⇒ 一点证据都不剩 ✗
            //     （本轮实测就是这么漏的：显式 LENO_LOG 那次有 `[崩溃]` 行，双击那次什么都没有 ✓）
            CreateDirectoryW(g_leno_log_dir_w, NULL);        // 已存在 ⇒ 失败也无妨 ✓
            h = CreateFileW(g_leno_log_path_w, FILE_APPEND_DATA,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (h != INVALID_HANDLE_VALUE) {
                opened_here = 1;
                DWORD w0 = 0;
                WriteFile(h, hdr, (DWORD)(sizeof(hdr) - 1), &w0, NULL);
            }
        }
        DWORD wrote = 0;
        if (h != INVALID_HANDLE_VALUE && h != NULL) {
            WriteFile(h, buf, (DWORD)(n - 1), &wrote, NULL);
            if (opened_here) CloseHandle(h);
        }
        // 终端里跑（有真控制台）时，fprintf 那一路仍然要看得见 ✓ —— 与日志无关，各写各的 ✓
        if (!g_leno_logging_active) {
            HANDLE h2 = (HANDLE)_get_osfhandle(2);
            if (h2 != INVALID_HANDLE_VALUE && h2 != NULL) {
                DWORD w2 = 0;
                WriteFile(h2, buf, (DWORD)(n - 1), &w2, NULL);
            }
        }
    }
#else
    {
        // 同上：判据是"日志有没有开着"（不是猜 fd 2 ✓）
        static const char hdr[] =
            "\n===== Leno 运行时日志（崩溃兜底新建）=====\n"
            "本文件**只在本程序出错/崩溃时才生成**（正常运行不会建它 ✓）\n\n";
        int fd = -1;
        int opened_here = 0;
        if (g_leno_logging_active && g_leno_log_fd >= 0) {
            fd = g_leno_log_fd;
        } else if (g_leno_log_pending && g_leno_log_path[0]) {
            mkdir(g_leno_log_dir, 0700);                     // 已存在 ⇒ 失败无妨 ✓
            fd = open(g_leno_log_path, O_CREAT | O_WRONLY | O_APPEND, 0600);
            if (fd >= 0) {
                opened_here = 1;
                ssize_t r0 = write(fd, hdr, sizeof(hdr) - 1);
                (void)r0;
            }
        }
        if (fd >= 0) {
            ssize_t r = write(fd, buf, (size_t)(n - 1));
            (void)r;
            if (opened_here) close(fd);
        }
        if (!g_leno_logging_active) {
            ssize_t r2 = write(2, buf, (size_t)(n - 1));
            (void)r2;
        }
    }
#endif
}

#ifdef _WIN32
// ★ 2026-10-25：**向量化异常处理器**（VEH）—— 在 SEH 之前被调用，**调试器下也会命中** ✓
//   为什么必须再加一层：`SetUnhandledExceptionFilter` 在有调试器/JIT 调试环境时**根本不触发**
//   （Windows 直接把异常交给调试器）⇒ 实测"野指针崩溃一行提示都没有"✗。
//   VEH 里只做两件事：① 打一次崩溃报告（`g_crash_reported` 去重）②
//   **返回 EXCEPTION_CONTINUE_SEARCH** —— 绝不吞掉异常，系统/调试器照原样收尾 ✓
static LONG g_crash_reported = 0;

static LONG WINAPI leno_vectored_handler(EXCEPTION_POINTERS* info) {
    unsigned long code = 0;
    if (info && info->ExceptionRecord) code = (unsigned long)info->ExceptionRecord->ExceptionCode;
    // 只认"致命"的那几类（别把 C++ 异常/断点之类拦下水搅浑 ✓）
    if (code == 0xC0000005UL ||   // 访问违例（野指针 / 空指针）
        code == 0xC000001DUL ||   // 非法指令
        code == 0xC0000094UL ||   // 整数除零
        code == 0xC00000FDUL) {   // 栈溢出
        if (g_crash_reported == 0) {
            g_crash_reported = 1;
            leno_crash_write("未处理的系统异常", code);
            // ★ 2026-11-25：`LENO_GC_FREELOG=1` 时，用 fault addr 反查"这块内存是谁放的"
            //   —— 直接区分"读已释放对象"和"读越界地址"，不必再猜。
            if (code == 0xC0000005UL && info && info->ExceptionRecord) {
                extern int gc_freelog_lookup(void* addr, size_t* size_out, int* kind_out);
                extern const char* gc_freelog_kind_name(int kind);
                void* fa = (void*)info->ExceptionRecord->ExceptionInformation[1];
                size_t fsz = 0;
                int fk = 0;
                if (gc_freelog_lookup(fa, &fsz, &fk)) {
                    fprintf(stderr, "  [FREELOG] fault addr %p 落在**已释放**的 %s（块大小 %llu 字节）\n",
                            fa, gc_freelog_kind_name(fk), (unsigned long long)fsz);
                } else {
                    fprintf(stderr, "  [FREELOG] fault addr %p 不在任何已记录的空闲块里"
                                    "（%s，%s）\n", fa,
                            info->ExceptionRecord->ExceptionInformation[0] ? "写" : "读",
                            "可能是越界/未初始化的指针");
                }
                fflush(stderr);
                {
                    extern void vm_dump_crash_locals(void);
                    vm_dump_crash_locals();
                }
                // C 栈回溯（`LENO_GC_FREELOG=1` 时）。地址是**模块内偏移**（减去 exe 基址），
                //   配 `-g` 编译的二进制用 `addr2line -e build\leno.exe -f -C 0x...` 即可定位
                //   到具体 C 函数/行号 —— 这是"崩在哪个 native 里"最直接的证据。
                {
                    void* frames[40];
                    USHORT nf = CaptureStackBackTrace(0, 40, frames, NULL);
                    char* base = (char*)GetModuleHandleA(NULL);
                    fprintf(stderr, "  [BACKTRACE] %u 帧（exe 基址偏移）:\n", (unsigned)nf);
                    for (USHORT bi = 0; bi < nf; bi++) {
                        fprintf(stderr, "    #%u 0x%llx\n", (unsigned)bi,
                                (unsigned long long)((char*)frames[bi] - base));
                    }
                    fflush(stderr);
                }
            }
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static LONG WINAPI leno_unhandled_filter(EXCEPTION_POINTERS* info) {
    unsigned long code = 0;
    if (info && info->ExceptionRecord) code = (unsigned long)info->ExceptionRecord->ExceptionCode;
    if (g_crash_reported == 0) {          // VEH 已经报过就不重复刷屏 ✓
        g_crash_reported = 1;
        leno_crash_write("未处理的系统异常", code);
    }
    return EXCEPTION_EXECUTE_HANDLER;   // 交给系统收尾（**不拦** ✓ 别冒充"已处理" ✗）
}
#else
static void leno_signal_handler(int sig) {
    leno_crash_write("收到信号", (unsigned long)sig);
    // 复原默认处理再重发 ⇒ 保留标准行为（core dump ✓）同时日志里已经留下痕迹 ✓
    signal(sig, SIG_DFL);
    raise(sig);
}
#endif

static void leno_install_crash_handlers(void) {
#ifdef _WIN32
    // ① VEH 先装（调试器下也命中，见上面的说明）；② 再装 SEH 兜底（无调试器时走这条）
    AddVectoredExceptionHandler(1, leno_vectored_handler);
    SetUnhandledExceptionFilter(leno_unhandled_filter);
#else
    signal(SIGSEGV, leno_signal_handler);
    signal(SIGABRT, leno_signal_handler);
    signal(SIGBUS,  leno_signal_handler);
    signal(SIGFPE,  leno_signal_handler);
    signal(SIGILL,  leno_signal_handler);
#endif
}

// ============================================================================
// ⑤ 致命错误弹窗（只在 **真·双击** 时弹 ✓ —— 即"输出已经被日志接管"那种场合 ✓）
// ----------------------------------------------------------------------------
// 判据用 `g_leno_logging_active`：管道/文件/真控制台 ⇒ 从没置位 ⇒ **永不弹框** ✓
//   ⇒ CI、无头用例、终端里跑，都不会被弹框卡住 ✗✓（这是本设计最要紧的一条 ✓）
// 内容用**日志尾部**当摘要（不依赖任何内部错误结构 ✓ 信息和日志完全一致 ✓）；
// Windows 加一个"是否打开日志"（`explorer /select` ✓ 用户一步就能把文件发出来 ✓）。
// `LENO_NO_DIALOG=1` 可强制关掉（无人值守 ✓）。
// ============================================================================
static void leno_read_log_tail(char* out, size_t n) {
    out[0] = '\0';
    if (!g_leno_log_path[0]) return;
    FILE* f = fopen(g_leno_log_path, "rb");
    if (!f) return;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return; }
    long size = ftell(f);
    if (size <= 0) { fclose(f); return; }
    long want = (long)(n - 1);
    long from = size > want ? size - want : 0;
    if (fseek(f, from, SEEK_SET) != 0) { fclose(f); return; }
    size_t got = fread(out, 1, (size_t)want, f);
    out[got] = '\0';
    fclose(f);
    // 用二进制方式读，行尾可能是 \r\n ✓ 显示无妨 ✓；截断处可能切到多字节字符 ⇒ 允许 ✓
}

void leno_error_report_exit(int exit_code) {
    // ★ 2026-10-16：**成功（退出码 0）⇒ 什么都不做** ✓ —— 延迟创建的意义正在于此：
    //   这一路从来没建过文件/目录 ⇒ 成功运行全程连 `logs\` 都不会出现 ✓✓
    //   （上一版是"启动就建、成功再删"，用户实测一眼就看出来了 ✗）
    if (exit_code == 0) return;

    // 非零退出 ⇒ 这一刻才建日志（若还没建：运行时错误已经在打印前建过了 ✓）
    //   建完补一行说明 ⇒ 文件不会是空的（不然"弹了框、日志却是空的"又会重演 ✗）
    int was_active = g_leno_logging_active;
    leno_log_ensure_open();
    if (g_leno_logging_active && !was_active) {
        fprintf(stderr, "[提示] 程序以非零退出码结束（%d），但没有打印更多错误信息\n", exit_code);
        fflush(stderr);
    }

    if (!g_leno_logging_active) return;              // 输出有人接 / 建不出来 ⇒ 绝不弹框 ✓
    if (!g_leno_log_path[0]) return;
    const char* noDlg = getenv("LENO_NO_DIALOG");
    if (noDlg && noDlg[0] && strcmp(noDlg, "0") != 0) {
        fprintf(stderr, "[提示] 已按 LENO_NO_DIALOG 跳过错误提示框 ✓\n");
        fflush(stderr);
        return;
    }

    // ★ 2026-10-16：弹框内容是从**日志文件**里回读的 ⇒ 先把所有流刷干净 ✓
    //   （否则"盘上还没落、框里就是空的"—— 本次那个 bug 的表现之一就是这个 ✓）
    //   正常路径下面都是无缓冲（_IONBF）直接就落盘，这一句是纯粹的兜底 ✓
    fflush(NULL);

    char tail[1800];
    leno_read_log_tail(tail, sizeof(tail));

    // ⚠ 缓冲必须容得下**最坏情况**（否则 Linux 侧 gcc 会报 -Wformat-truncation ✗ 实测 ✓）：
    //   tail ≤ 1799 ✓ + g_leno_log_path ≤ MAX_PATH_LEN-1 ✓ —— Linux 上 MAX_PATH_LEN 是 **4096**
    //   （Windows 只有 260 ✓ 所以我本地 gcc 15 一直没报 ✗）⇒ 原来给 2400 是不够的 ✗
    //   ⇒ 取 8192（1800 + 4096 + 字面量 ≈ 6.1KB ✓ 留足余量 ✓）
    char body[8192];
    /* 手写拼接（避免在可能的异常上下文里依赖 snprintf 的长度语义 ✓ 这里其实安全 ✓） */
    snprintf(body, sizeof(body),
             "程序出错了（退出码 %d）\n\n"
             "最近日志：\n%s\n\n"
             "完整日志（含调用栈）在：\n%s\n\n"
             "把这个文件发给作者即可定位 ✓（Ctrl+C 可复制本框）",
             exit_code, tail, g_leno_log_path);

#ifdef _WIN32
    {
        wchar_t wbody[2400];
        if (MultiByteToWideChar(CP_UTF8, 0, body, -1, wbody, 2400) > 0) {
            // 是/否 = "是否打开日志所在文件夹" ✓（用户下一步就是把文件发出去 ✓）
            int r = MessageBoxW(NULL, wbody, L"Leno 程序出错",
                                MB_YESNO | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
            fprintf(stderr, "[提示] 已弹出错误提示框（MessageBoxW ✓）\n");
            fflush(stderr);
            if (r == IDYES) {
                // 用 explorer /select 打开并选中日志 ✓（走 system 免去额外链接 shell32 ✓）
                char cmd[MAX_PATH_LEN + 32];
                snprintf(cmd, sizeof(cmd), "explorer /select,\"%s\"", g_leno_log_path);
                int rc = system(cmd);
                (void)rc;
            }
        }
    }
#else
    {
        /* Linux/macOS：优先 zenity（能显示长文本 ✓），退 xmessage ✓；
           都没有就只剩日志文件 ✓（绝不死等 ✗） */
        // 这条格式串里出现**两次** g_leno_log_path ⇒ 最坏 2 × (MAX_PATH_LEN-1) + 字面量 ✓
        // （Linux 的 MAX_PATH_LEN = 4096 ⇒ 原来的 +256 明显不够 ✗ 实测被 -Wformat-truncation 抓住 ✓）
        char cmd[MAX_PATH_LEN * 2 + 512];
        snprintf(cmd, sizeof(cmd),
                 "if command -v zenity >/dev/null 2>&1; then "
                 "zenity --error --no-wrap --title='Leno 程序出错' --text='日志文件：%s'; "
                 "elif command -v xmessage >/dev/null 2>&1; then "
                 "xmessage -title 'Leno 程序出错' '日志文件：%s'; fi",
                 g_leno_log_path, g_leno_log_path);
        int rc = system(cmd);
        (void)rc;
        fprintf(stderr, "[提示] 已尝试弹出错误提示（zenity / xmessage ✓）\n");
        fflush(stderr);
    }
#endif
}
