#include "include/native.h"
#include <stdio.h>      // snprintf（"不支持的转义"错误消息要用，见 re_report_invalid）
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <ctype.h>

// 前向声明：字符串对象创建函数
extern ObjString* str_new(const char* chars, int len);
extern ObjString* str_copy(const char* chars, int len);
extern ObjString* str_alloc(int len);

// 前向声明：数组操作
extern ObjArray* arr_new(int capacity);
extern int arr_grow(ObjArray* arr);

// 前向声明：字典操作
extern ObjDict* dict_new(int capacity);
extern void dict_set(ObjDict* dict, Value key, Value value);

// 辅助函数：向数组添加元素
static void arr_push_custom(ObjArray* arr, Value value) {
    if (arr->count >= arr->capacity) {
        arr_grow(arr);
    }
    arr->elements[arr->count++] = value;
    gc_write_barrier((Object*)arr, value);
}

// ==================== 简单正则表达式引擎 ====================
// 支持：. ^ $ * + ? {n} {n,} {n,m} [] () |

typedef enum {
    RE_CHAR,         // 普通 ASCII 字符（单字节）
    RE_CHAR_UTF8,    // 字面量里的**非 ASCII 字符**（按整字符匹配；见 parse_factor 的说明）
    RE_ANY,          // .
    RE_START,        // ^
    RE_END,          // $
    RE_CLASS,        // [...]
    RE_CLASS_NEG,    // [^...]
    RE_GROUP_START,  // ( 的起点标记（携带组号，零宽）
    RE_GROUP_END,    // ) 的终点标记（携带组号，零宽）
    RE_OR,           // |
    RE_STAR,         // *
    RE_PLUS,         // +
    RE_QUESTION,     // ?
    RE_REPEAT,       // {n} / {n,} / {n,m}（2026-11-19 起支持；下界/上界在 rmin/rmax ✓）
    RE_EMPTY,        // 空表达式（`()` / `a|` 这类）—— **零宽成功**
    RE_BOUNDARY,     // \b —— 词边界（零宽断言 ✓）
    RE_NBOUNDARY,    // \B —— 非词边界（零宽断言 ✓）
    RE_END_PATTERN   // 结束标记
} ReOp;

// 捕获组上限（内存池按节点算：一组占 2 个标记节点 ⇒ 16 组足够，超出在解析期报错 ✓）
#define RE_MAX_GROUPS 16

typedef struct ReNode {
    ReOp op;
    char ch;            // RE_CHAR 用（单字节）
    // RE_CHAR_UTF8 用：一个字面量字符的完整 UTF-8 字节序列（1~4 字节，无 NUL）。
    //   ★ 2026-12-05：字面量里的非 ASCII 字符必须**整字符**占一个节点，否则量词只绑到
    //     最后一个字节上 —— `中+` 曾编译成 `E4 B8 AD+`，只会多吃一个 AD 字节，
    //     `extract("中中","中+")` 静默给 "中"、`extract("中中中","中{2}")` 静默给 null ✗。
    char u8[4];
    int u8len;
    // RE_CLASS/RE_CLASS_NEG 用：**码点区间**数组，每项 2 个 int（lo, hi）。
    //   ★ 2026-11-30：字符类由"字节集合"改成"码点区间集合"——按**字符**匹配（与 `.` 同口径）。
    //     旧的字节集合会把 `[^,]` 用在中文上切成**半个汉字**（extract 返回非法 UTF-8、
    //     find_all 的 start/last 前后颠倒），且 `[一-龥]` 只能靠"字节范围恰好覆盖"撞对。
    //   存区间而不是展开：`[一-龥]` 是 2 万个码点，展开要 80KB，区间只要 8 字节 ✓
    int* class_ranges;
    int class_nranges;
    int class_cap;      // 区间数组容量（可放多少"项"，每项 2 个 int）
    int group;             // RE_GROUP_START / RE_GROUP_END 用（组号从 1 起）
    int rmin;              // RE_REPEAT 用：最少重复次数（`{n}` / `{n,}` / `{n,m}` 的 n）
    int rmax;              // RE_REPEAT 用：最多重复次数（`{n,}` 为 RE_INF）
    struct ReNode* left;   // 左子节点（OR / 量词指向被重复的子链）
    struct ReNode* right;  // 右子节点（OR）
    struct ReNode* next;   // 下一个节点
} ReNode;

// 捕获日志单条：记下"某组被改写前的旧值"，回溯时按水位撤销 ✓
typedef struct { int gi; int is_end; int old; } ReCapLog;

// 捕获日志上限（满了就**不再记**：匹配照常进行，只是极端回溯下捕获可能不准 —— 记注释不静默 ✓）
#define RE_CAP_LOG_MAX 256

// 递归深度保护：防病态 pattern（如 `(a*)*`）把栈吃光 ⇒ 超限直接判失败 ✓
#define RE_DEPTH_MAX 4096

// 一次匹配的上下文（**放栈上、随参数传递** ⇒ 不用全局状态，多路匹配/递归组互不干扰 ✓）
typedef struct {
    const char* str;                        // 主机串（算偏移用）
    int gstart[RE_MAX_GROUPS + 1];          // 各组起点偏移（-1 = 未参与本次匹配）
    int gend[RE_MAX_GROUPS + 1];            // 各组终点偏移（不含）
    int ngroup;                             // 本次 pattern 的组数
    int mstart;                             // 本次**整体匹配**的区间（`$0` 展开要用 ✓）
    int mend;
    ReCapLog log[RE_CAP_LOG_MAX];           // 捕获改写日志（回溯回滚用 ✓）
    int nlog;
    int depth;                              // 当前递归深度
} ReCtx;

static void re_ctx_reset(ReCtx* ctx, const char* str, int ngroup) {
    ctx->str = str;
    ctx->ngroup = ngroup;
    ctx->mstart = -1;
    ctx->mend = -1;
    ctx->nlog = 0;
    ctx->depth = 0;
    for (int i = 0; i <= RE_MAX_GROUPS; i++) {
        ctx->gstart[i] = -1;
        ctx->gend[i] = -1;
    }
}

// 记一条捕获改写（日志满 ⇒ 丢弃，不报错 ✓）
static void re_cap_push(ReCtx* ctx, int gi, int is_end, int old) {
    if (ctx->nlog < RE_CAP_LOG_MAX) {
        ctx->log[ctx->nlog].gi = gi;
        ctx->log[ctx->nlog].is_end = is_end;
        ctx->log[ctx->nlog].old = old;
        ctx->nlog++;
    }
}

// 回滚到某个水位（回溯时把捕获恢复到该点 ✓）
static void re_cap_rollback(ReCtx* ctx, int mark) {
    while (ctx->nlog > mark) {
        ctx->nlog--;
        ReCapLog* L = &ctx->log[ctx->nlog];
        if (L->is_end) ctx->gend[L->gi] = L->old;
        else           ctx->gstart[L->gi] = L->old;
    }
}

// 简单的内存池
//   ★ 2026-11-15：**必须是线程局部**（`_Thread_local`，与 io.c / value.c 的缓冲区同口径）。
//   此前是普通 static：两个线程同时调 regexs ⇒ 共用同一个池与下标，A 线程 `re_free_all`
//   会把 B 线程正在用的节点的字符类区间数组 free 掉 ⇒ 实测 4 线程各 500 次 match **直接
//   0xC0000005 崩溃**（不是偶发错值，是崩）。改成每线程一份后互不干扰 ✓。
//   ⚠ 同一线程内的**重入**仍不支持（一次 API 调用内是原子的；本模块没有回调进 Leno 的路径）。
#define RE_POOL_SIZE 256
static _Thread_local ReNode re_pool[RE_POOL_SIZE];
static _Thread_local int re_pool_idx = 0;

static ReNode* re_alloc_node(void) {
    if (re_pool_idx >= RE_POOL_SIZE) return NULL;
    ReNode* node = &re_pool[re_pool_idx++];
    memset(node, 0, sizeof(ReNode));
    return node;
}

static void re_free_all(void) {
    for (int i = 0; i < re_pool_idx; i++) {
        if (re_pool[i].class_ranges) {
            free(re_pool[i].class_ranges);
        }
    }
    re_pool_idx = 0;
}

// 解析期的组号计数器（**只在一次 parse 会话内有效**：入口置 0、解析完立刻读走 ✓）。
//   ★ 2026-11-15：同样是 `_Thread_local` —— 与上面的内存池一起，本模块现在**可以多线程用**了
//     （原来是普通 static：两个线程同时解析会互相把组号清零 ⇒ 捕获错乱/越界崩溃）。
static _Thread_local int re_group_counter = 0;

// 可转义的字符 —— **元字符 + `-` + `/`**。其余（`\d` `\w` `\s` `\b` `\t` … 字母数字类）一律算
// "不支持的转义"，编译期就失败 ⇒ 上层报错。
//   为什么必须报错、不能当字面量：`\d` 现在被当**字面字母 d** ⇒ `regexs.match("123", "\\d+")`
//   返回 false、`match("d", "\\d")` 返回 true（2026-10-01 实测）—— 而 Python 的 `r"\d+"`
//   照抄过来正是这个下场，**且编译器不给任何警告**（只有写错成单反斜杠 `"\d"` 才有
//   `[无效转义]` 提示）⇒ 这是最难查的一类"静默失配"。宁可响亮失败 ✓
//   写法：数字类用 `[0-9]`、字母类用 `[A-Za-z]`、单词类用 `[A-Za-z0-9_]`、空白用 `[ ]` ✓
static bool re_is_escapable(char c) {
    return strchr(".^$*+?()[]{}|\\/-", c) != NULL;
}

// 词字符判定（与 `\w` 同一 ASCII 口径：0-9 A-Z _ a-z）—— `\b` / `\B` 的边界判定用它 ✓
static bool re_is_word_char(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z')
        || (c >= 'a' && c <= 'z') || c == '_';
}

// 转义简写（shorthand）字符集：`\d` `\w` `\s`（2026-10-01 起**支持** —— 此前它们是报错"不支持的转义"）
//   大写 = 取反（由调用方决定用 RE_CLASS_NEG ✓）；不是简写 ⇒ 返回 NULL ✓
//   `\w` = 63 个字符：0-9 + A-Z + `_` + a-z（本引擎是 ASCII 口径，与 Python 的 `\w` 在 ASCII 上一致 ✓）
static const char* re_shorthand_chars(char c, int* out_len) {
    switch (c) {
        case 'd': case 'D':
            *out_len = 10;
            return "0123456789";
        case 's': case 'S':
            *out_len = 6;
            return " \t\r\n\v\f";
        case 'w': case 'W':
            *out_len = 63;
            return "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ_abcdefghijklmnopqrstuvwxyz";
        default:
            return NULL;
    }
}

// 字符类**内部**只认小写简写（`[\d]` ✓）：`[\D]` 这种"类内再取反"语义含糊 ⇒ 不认（⇒ 报错 ✓）
static const char* re_shorthand_lower(char c, int* out_len) {
    if (c == 'd' || c == 's' || c == 'w') return re_shorthand_chars(c, out_len);
    return NULL;
}

// ==================== `{n}` / `{n,}` / `{n,m}` 量词（2026-11-19 新增）====================
// 背景：本引擎此前**完全没有**花括号量词（文档曾误写"支持"，实测 `a{2}` 匹配 "aa" 是 false、
//   匹配字面 "a{2}" 是 true ⇒ 静默错 ✗）；2026-10-01 改为"遇到 `{` `}` 就报错"挡住。
//   但定长语义（电话 / 日期 / UUID / `#rrggbb` / 定长工号）没有它只能写
//   `[0-9][0-9][0-9][0-9]`，改位数得数括号 ⇒ 现在补上真正的实现 ✓。
//
// 上限选 1000 而不是"随便多大"：`a{100000}` 会让 m_repeat 数 10 万次、还有 O(cnt²) 的贪婪回退，
//   手滑写个大数字就变成"卡死"；这类写法 99% 是写错，编译期报错比运行期磨着强 ✓。
#define RE_REPEAT_MAX 1000
#define RE_INF        0x7fffffff        // `{n,}` 的上界 = 不限（与 `*` `+` 同口径）

// 解析 `{n}` / `{n,}` / `{n,m}`：p 指向 '{'，成功返回 '}' **之后**的位置并写出 min/max；
//   写法不合法（`{}` `{x}` `{2,1}` `{1001}` `{2` …）一律返回 NULL ⇒ 上层给具体报错 ✓
static const char* re_parse_brace(const char* p, int* mn, int* mx) {
    if (*p != '{') return NULL;
    const char* q = p + 1;
    if (*q < '0' || *q > '9') return NULL;      // `{}` / `{,3}` / `{x}` 都不认（下界必须显式写）
    int lo = 0;
    while (*q >= '0' && *q <= '9') {
        lo = lo * 10 + (*q - '0');
        if (lo > RE_REPEAT_MAX) return NULL;
        q++;
    }
    int hi = lo;                                // `{n}` ⇒ 恰好 n 次
    if (*q == ',') {
        q++;
        if (*q >= '0' && *q <= '9') {
            hi = 0;
            while (*q >= '0' && *q <= '9') {
                hi = hi * 10 + (*q - '0');
                if (hi > RE_REPEAT_MAX) return NULL;
                q++;
            }
            if (hi < lo) return NULL;           // `{3,2}` 是写反了 ⇒ 报错，不悄悄改成 `{3}`
        } else {
            hi = RE_INF;                        // `{n,}` ⇒ 至少 n 次，上不封顶
        }
    }
    if (*q != '}') return NULL;                 // `{2` / `{2x}` 都算不合法
    *mn = lo;
    *mx = hi;
    return q + 1;
}

// 编译失败时给出**具体**消息（指出第一个不支持的转义）。
//   为什么不设全局错误缓冲：那是静态可写状态，多线程下（threads 模块）会互相踩 ✗；
//   这里改为把 pattern 再扫一遍 —— 无状态、可重入 ✓
static void re_report_invalid(const char* pattern) {
    for (const char* q = pattern; *q; q++) {
        if (*q == '\\' && *(q + 1)) {
            int slen = 0;
            if (re_shorthand_chars(*(q + 1), &slen) == NULL
                && *(q + 1) != 'b' && *(q + 1) != 'B'      // 词边界（零宽断言 ✓）
                && strchr("tnrfv", *(q + 1)) == NULL       // 控制字符 ✓
                && !re_is_escapable(*(q + 1))) {
                char msg[192];
                snprintf(msg, sizeof(msg),
                         "无效的正则表达式：不支持的转义 \"\\%c\"（本引擎支持元字符转义、"
                         "\\d \\w \\s 及取反、\\b \\B、以及 \\t \\n \\r \\f \\v）",
                         *(q + 1));
                native_throw_error(msg);
                return;
            }
            q++;
            continue;
        }
        // （花括号量词的校验在下面的"量词位置"那一遍里做 —— 那里有 prev / in_class 状态，
        //   才能区分 `a{2}`（合法）与 `{2}`（前面没有可重复的元素）✓ 2026-11-19）
        // POSIX 字符类写法（`[:digit:]` 等）
        if (*q == '[' && *(q + 1) == ':') {
            native_throw_error("无效的正则表达式：不支持 POSIX 字符类 [:...:]"
                               "（数字写 [0-9]、字母写 [A-Za-z]、空白写 [ ]）");
            return;
        }
    }
    // ★ 2026-11-15：括号是否配平（此前 `(unclosed` 被**静默**当成字面量/可匹配的组 ⇒
    //   永远匹配不上，`find` 给 -1、`match` 给 false，看不出模式写错了 ✗）
    {
        int depth = 0;
        int stray = 0;
        for (const char* q = pattern; *q; q++) {
            if (*q == '\\' && *(q + 1)) { q++; continue; }      // 转义的括号不算
            if (*q == '(') depth++;
            else if (*q == ')') {
                if (depth == 0) stray = 1;
                else depth--;
            }
        }
        if (depth > 0) {
            native_throw_error("无效的正则表达式：括号没有闭合（缺 ')'）");
            return;
        }
        if (stray) {
            native_throw_error("无效的正则表达式：多了一个 ')'（要匹配字面括号请写 \\)）");
            return;
        }
    }
    // ★ 2026-11-15：再补三条**具体**诊断 —— 此前它们一律落到最后那句笼统的
    //   「无效的正则表达式」，用户看不出到底是哪个符号写错了（实测踩过：`(unclosed` 修好之后，
    //   `[abc` / `a**` / 17 个括号都只得到同一句"无效的正则表达式"✗）。
    {
        int in_class = 0;
        for (const char* q = pattern; *q; q++) {
            if (*q == '\\' && *(q + 1)) { q++; continue; }
            if (!in_class && *q == '[') in_class = 1;
            else if (in_class && *q == ']') in_class = 0;
        }
        if (in_class) {
            native_throw_error("无效的正则表达式：字符类没有闭合（缺 ']'；要匹配字面 '[' 请写 \\[）");
            return;
        }
    }
    {
        int groups = 0;
        int in_class = 0;
        for (const char* q = pattern; *q; q++) {
            if (*q == '\\' && *(q + 1)) { q++; continue; }
            if (in_class) { if (*q == ']') in_class = 0; continue; }
            if (*q == '[') { in_class = 1; continue; }
            if (*q == '(') groups++;
        }
        if (groups > RE_MAX_GROUPS) {
            char msg[160];
            snprintf(msg, sizeof(msg),
                     "无效的正则表达式：捕获组太多（%d 个，本引擎上限 %d 个）—— 请合并或去掉括号",
                     groups, RE_MAX_GROUPS);
            native_throw_error(msg);
            return;
        }
    }
    // ★ 2026-11-16：两条"语法没实现、但报错指错了真因"的诊断。
    //   此前 `(?i)ABC` 与 `a+?` 都落到下面那句「量词 '?' 前面没有可重复的元素」——
    //   用户照着这句去找量词，而真因是"不支持内联标志 / 不支持非贪婪"（文档的
    //   「不支持清单」里写着，但报错没说）。文案要指真因，别让人猜。
    {
        int in_class = 0;
        for (const char* q = pattern; *q; q++) {
            if (*q == '\\' && *(q + 1)) { q++; continue; }
            if (in_class) {
                if (*q == ']') in_class = 0;
                continue;
            }
            if (*q == '[') { in_class = 1; continue; }
            // 非贪婪：`*?` / `+?` / `??`
            if ((*q == '*' || *q == '+' || *q == '?') && *(q + 1) == '?') {
                char msg[240];
                snprintf(msg, sizeof(msg),
                         "无效的正则表达式：不支持非贪婪量词 '%c?' —— 本引擎的量词**一律贪婪**"
                         "（`*` `+` `?`，不支持 `*?` / `+?` / `??`）。"
                         "要取最短匹配区间请先用 find 定位、再用 strings.slice 截取",
                         *q);
                native_throw_error(msg);
                return;
            }
            // `(?P<name>...)` 命名组：本引擎**没有实现**（文档也没承诺）⇒ 明确说，
            //   否则它会落到下面那句「量词 '?' 前面没有可重复的元素」⇒ 真因完全看不出来。
            if (*q == '(' && *(q + 1) == '?' && *(q + 2) == 'P') {
                native_throw_error("无效的正则表达式：不支持命名组 `(?P<name>...)` —— "
                                   "请改用普通捕获组 `(...)`，再用 groups() 按**序号**取值");
                return;
            }
            // 内联标志：`(?i)` `(?m)` 等
            if (*q == '(' && *(q + 1) == '?' && *(q + 2) != '\0') {
                native_throw_error("无效的正则表达式：不支持内联标志 `(?...)` —— 本引擎没有 flags。"
                                   "忽略大小写请**两侧**先 `strings.to_lower` 再匹配；"
                                   "多行匹配请自己按 `strings.lines` 分行处理");
                return;
            }
        }
    }
    {
        char prev = 0;                       // 上一个"有效"字符（跳过转义；字符类内不计）
        int in_class = 0;
        for (const char* q = pattern; *q; q++) {
            if (*q == '\\' && *(q + 1)) { prev = 'x'; q++; continue; }
            if (in_class) {
                if (*q == ']') { in_class = 0; prev = 'x'; }
                continue;
            }
            if (*q == '[') { in_class = 1; continue; }
            // ★ 2026-11-19：花括号量词的三类诊断（写法错 / 前面没元素 / 非贪婪）。
            //   此前这里一律报"不支持量词 {}"；现在支持了，但写错时仍要**指名**是哪种错 ✓
            if (*q == '{') {
                int mn = 0, mx = 0;
                const char* after = re_parse_brace(q, &mn, &mx);
                if (!after) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "无效的量词 '%.10s' —— 写法只有 {n} / {n,} / {n,m}"
                             "（n、m 是 0~%d 的整数）。要匹配字面花括号请转义 \\{ \\}",
                             q, RE_REPEAT_MAX);
                    native_throw_error(msg);
                    return;
                }
                if (prev == 0 || prev == '(' || prev == '|' ||
                    prev == '*' || prev == '+' || prev == '?') {
                    char msg[192];
                    snprintf(msg, sizeof(msg),
                             "无效的正则表达式：量词 '%.10s' 前面没有可重复的元素"
                             "（要匹配字面花括号请写 \\{ \\}）", q);
                    native_throw_error(msg);
                    return;
                }
                if (*after == '?') {
                    native_throw_error("无效的正则表达式：不支持非贪婪量词 '{n}?' —— "
                                       "本引擎的量词**一律贪婪**（`*` `+` `?` `{n,m}` 都没有非贪婪写法）");
                    return;
                }
                prev = '*';          // 视作"刚出现过量词"⇒ 紧跟另一个量词会被下面的检查挡住 ✓
                q = after - 1;       // for 末尾还会 ++ ⇒ 正好停在 '}' 之后 ✓
                continue;
            }
            if (*q == '}') {
                native_throw_error("无效的正则表达式：多了一个 '}'（要匹配字面花括号请写 \\}）");
                return;
            }
            if (*q == '*' || *q == '+' || *q == '?') {
                if (prev == 0 || prev == '(' || prev == '|' ||
                    prev == '*' || prev == '+' || prev == '?') {
                    char msg[160];
                    snprintf(msg, sizeof(msg),
                             "无效的正则表达式：量词 '%c' 前面没有可重复的元素"
                             "（`a**` / `*a` / `(|*)` 这类写法都非法；要匹配字面量词请写 \\%c）",
                             *q, *q);
                    native_throw_error(msg);
                    return;
                }
            }
            prev = *q;
        }
    }
    native_throw_error("无效的正则表达式");
}

// 解码 p 处的一个 UTF-8 码点，写回占用字节数；非法/截断的序列按单字节返回（不越界）。
static int re_decode_cp(const char* p, int* out_len) {
    unsigned char c = (unsigned char)*p;
    if (c < 0x80) { *out_len = 1; return c; }
    int n, cp;
    if ((c & 0xE0) == 0xC0)      { n = 2; cp = c & 0x1F; }
    else if ((c & 0xF0) == 0xE0) { n = 3; cp = c & 0x0F; }
    else if ((c & 0xF8) == 0xF0) { n = 4; cp = c & 0x07; }
    else                         { *out_len = 1; return c; }
    for (int i = 1; i < n; i++) {
        unsigned char cc = (unsigned char)p[i];
        if ((cc & 0xC0) != 0x80) { *out_len = 1; return c; }   // 非法 / 截断
        cp = (cp << 6) | (cc & 0x3F);
    }
    *out_len = n;
    return cp;
}

// 往字符类里加一个码点区间 [lo, hi]（含）。失败（OOM）返回 false ⇒ 上层按"解析失败"报错。
static bool class_add_range(ReNode* node, int lo, int hi) {
    if (node->class_nranges >= node->class_cap) {
        int ncap = node->class_cap ? node->class_cap * 2 : 8;
        int* grown = (int*)realloc(node->class_ranges, (size_t)ncap * 2 * sizeof(int));
        if (!grown) return false;
        node->class_ranges = grown;
        node->class_cap = ncap;
    }
    node->class_ranges[node->class_nranges * 2]     = lo;
    node->class_ranges[node->class_nranges * 2 + 1] = hi;
    node->class_nranges++;
    return true;
}

// 解析字符类 [abc] 或 [^abc]
//   ★ 2026-11-30：按**码点**收集（不再按字节）—— `[一-龥]` 是真正的码点区间，
//     `[^,]` 对 "中文" 匹配 2 个字符而不是 6 个字节（不再切出半个汉字）。
static const char* parse_class(const char* p, ReNode* node) {
    bool negated = false;
    if (*p == '^') {
        negated = true;
        p++;
    }

    node->op = negated ? RE_CLASS_NEG : RE_CLASS;

    while (*p && *p != ']') {
        // POSIX 字符类 `[:digit:]` 这类 **不支持**（文档曾承诺、实现从来没有）⇒ 编译失败、响亮报错 ✓
        if (*p == '[' && *(p+1) == ':') return NULL;

        int lo = 0, n = 0;
        if (*p == '\\' && *(p+1)) {
            // 类内的简写：`[\d]` `[\w]` `[\s]` ⇒ 展开进字符类
            //   （**只认小写** ✓ —— `[\D]` 这种"类内再取反"语义含糊 ⇒ 不认 ⇒ 报错 ✓）
            int slen = 0;
            const char* sc = re_shorthand_lower(*(p+1), &slen);
            if (sc) {
                for (int k = 0; k < slen; k++) {
                    int c = (unsigned char)sc[k];
                    if (!class_add_range(node, c, c)) return NULL;
                }
                p += 2;
                continue;
            }
            // 类内的元字符转义（`\-` 在允许集合里 —— 它是"阻止范围解释"的正当写法 ✓）
            if (!re_is_escapable(*(p+1))) return NULL;
            p++;
            lo = (unsigned char)*p++;
            n = 1;
        } else {
            lo = re_decode_cp(p, &n);
            if (n <= 0) return NULL;
            p += n;
        }

        // 范围 `lo-hi`（`-` 后面紧跟 `]` 或串尾时是字面减号 ✓）
        if (*p == '-' && *(p+1) && *(p+1) != ']') {
            p++;
            int hi = 0, n2 = 0;
            if (*p == '\\' && *(p+1)) {
                if (!re_is_escapable(*(p+1))) return NULL;
                p++;
                hi = (unsigned char)*p++;
            } else {
                hi = re_decode_cp(p, &n2);
                if (n2 <= 0) return NULL;
                p += n2;
            }
            // `[z-a]` 写反了 ⇒ 报错；旧实现静默"这个范围一个字符都不加" ✗
            if (hi < lo) return NULL;
            if (!class_add_range(node, lo, hi)) return NULL;
            continue;
        }
        if (!class_add_range(node, lo, lo)) return NULL;
    }

    // 未闭合的字符类（如 `[invalid` / 单个 `[`）⇒ **编译失败、响亮报错** ✓
    //   （以前会一路吃到串尾当"字符类到此为止"⇒ 静默按错的内容匹配 ✗，与"不静默"的方针相冲）
    if (*p != ']') return NULL;
    p++;

    return p;
}

// 解析正则表达式
static ReNode* parse_regex(const char** pp);
static ReNode* parse_term(const char** pp);
static ReNode* parse_factor(const char** pp);

static ReNode* parse_regex(const char** pp) {
    ReNode* left = parse_term(pp);
    if (!left) return NULL;
    
    while (**pp == '|') {
        (*pp)++;
        ReNode* right = parse_term(pp);
        if (!right) return right;
        
        ReNode* or_node = re_alloc_node();
        if (!or_node) return NULL;
        or_node->op = RE_OR;
        or_node->left = left;
        or_node->right = right;
        left = or_node;
    }
    
    return left;
}

static ReNode* parse_term(const char** pp) {
    ReNode* first = NULL;
    ReNode* last = NULL;
    
    while (**pp && **pp != ')' && **pp != '|') {
        ReNode* node = parse_factor(pp);
        if (!node) return NULL;

        // ⚠ 串联必须串到**链的真尾**，而不是"刚解析出来的那个节点"：
        //   组的产物是 `START → 子链 → END` **一条链**（parse_factor 返回链头 START）⇒
        //   若把 START 直接当尾去接下一个元素，就会把 `START->next`（子链）**覆盖掉** ✗
        //   （2026-10-01 实测：`([0-9]+)-([0-9]+)` 这类带组的 pattern 因此永远匹配不上 ✓）
        ReNode* tail = node;
        while (tail->next) tail = tail->next;
        if (!first) {
            first = last = node;
        } else {
            last->next = node;
        }
        last = tail;
    }
    
    if (first) return first;
    // 空表达式（`()` / `a|`）：给一个**零宽成功**节点。
    //   ⚠ 以前这里直接返回 `re_alloc_node()`（op 字段是 memset 出来的 0 ⇒ 恰好等于 RE_CHAR、
    //     ch=0）⇒ 匹配器把它当"匹配 NUL 字符"，成功时还把位置前推 1 字节 —— 在串尾就是**越界读** ✗
    //     （2026-10-01 随匹配器重写一并修正 ✓）
    ReNode* empty = re_alloc_node();
    if (!empty) return NULL;
    empty->op = RE_EMPTY;
    return empty;
}

static ReNode* parse_factor(const char** pp) {
    const char* p = *pp;
    ReNode* node = NULL;
    
    if (*p == '(') {
        p++;
        // 组 = `START 标记 → 子链 → END 标记`（三段都挂在序列上）。
        //   为什么展平、而不是"一个 GROUP 节点包住子链"：展平后匹配器只要按普通序列走，
        //   起点/终点各记一次 ⇒ **不必给组写专门的匹配与续延代码**，回溯回滚也统一 ✓
        int gi = ++re_group_counter;
        if (gi > RE_MAX_GROUPS) return NULL;      // 超上限 ⇒ 编译失败（上层报到错误 ✓）
        ReNode* start = re_alloc_node();
        if (!start) return NULL;
        start->op = RE_GROUP_START;
        start->group = gi;
        ReNode* sub = parse_regex(&p);
        // ⚠ 子表达式失败（如组内写了 `(\d)`）必须**向上传播 NULL**：否则会带着 NULL 继续解析
        //   ⇒ 既不报错、又静默按"空表达式"匹配 ✗（2026-10-01 补）
        if (!sub) return NULL;
        ReNode* tail = sub;
        while (tail->next) tail = tail->next;
        ReNode* endn = re_alloc_node();
        if (!endn) return NULL;
        endn->op = RE_GROUP_END;
        endn->group = gi;
        tail->next = endn;                        // 子链尾接 END
        start->next = sub;                        // START 接子链
        node = start;
        // ★ 2026-11-15：这里必须**要求**遇到 ')' —— 原来写成 `if (*p == ')') p++;`，
        //   于是 `(unclosed` 被静默接受（组一直延伸到串尾），匹配永远失败却不报错 ✗
        if (*p != ')') return NULL;
        p++;
    } else if (*p == '.') {
        p++;
        node = re_alloc_node();
        if (!node) return NULL;
        node->op = RE_ANY;
    } else if (*p == '^') {
        p++;
        node = re_alloc_node();
        if (!node) return NULL;
        node->op = RE_START;
    } else if (*p == '$') {
        p++;
        node = re_alloc_node();
        if (!node) return NULL;
        node->op = RE_END;
    } else if (*p == '[') {
        p++;
        node = re_alloc_node();
        if (!node) return NULL;
        p = parse_class(p, node);
        // ⚠ 字符类解析失败返回 NULL ⇒ **必须在这里拦住**：原来直接 `p = parse_class(...)`，
        //   接着就用 NULL 指针做 `*p` ⇒ 段错误（2026-10-01 实测 `[\d]` 崩溃 0xC0000005）✗
        if (!p) return NULL;
    } else if (*p == '\\' && *(p+1)) {
        // ① 先看是不是简写（`\d` `\w` `\s`，取反 `\D` `\W` `\S`）⇒ **展开成等价字符类** ✓
        //    （2026-10-01 起支持；更早是"当字面字母 d"⇒ 静默失配 ✗，上一版是报错挡住 ✓）
        int slen = 0;
        const char* sc = re_shorthand_chars(*(p+1), &slen);
        if (sc) {
            node = re_alloc_node();
            if (!node) return NULL;
            node->op = (*(p+1) >= 'A' && *(p+1) <= 'Z') ? RE_CLASS_NEG : RE_CLASS;
            // 简写展开成 ASCII 码点区间（每个字符一项；`\d` 也可写成 [48,57]，这里保持逐字符 ✓）
            for (int k = 0; k < slen; k++) {
                int c = (unsigned char)sc[k];
                if (!class_add_range(node, c, c)) return NULL;
            }
            p += 2;                                  // 跳过 `\` 与简写字母 ✓
        } else if (*(p+1) == 'b' || *(p+1) == 'B') {
            // 词边界断言（**零宽** ✓，2026-10-01 起支持）：`\b` = 词/非词交界、`\B` = 非交界 ✓
            node = re_alloc_node();
            if (!node) return NULL;
            node->op = (*(p+1) == 'b') ? RE_BOUNDARY : RE_NBOUNDARY;
            p += 2;
        } else if (strchr("tnrfv", *(p+1)) != NULL) {
            // 控制字符转义（2026-10-01 起支持）：`\t` `\n` `\r` `\f` `\v` ⇒ 展开成**真字符** ✓
            static const char RE_CTRL[] = { '\t', '\n', '\r', '\f', '\v' };
            const char* cidx = strchr("tnrfv", *(p+1));
            node = re_alloc_node();
            if (!node) return NULL;
            node->op = RE_CHAR;
            node->ch = RE_CTRL[cidx - "tnrfv"];
            p += 2;
        } else if (!re_is_escapable(*(p+1))) {
            return NULL;                             // 其余未知转义 ⇒ 编译失败、响亮报错 ✓
        } else {
            p++;
            node = re_alloc_node();
            if (!node) return NULL;
            node->op = RE_CHAR;
            node->ch = *p++;
        }
    } else if (*p == '{' || *p == '}') {
        // 走到这里说明花括号**不是**跟在某个元素后面（`{2}` / `a**{2}` / 单独 `}`）⇒ 非法。
        //   具体文案由 re_report_invalid 的"量词位置"那一遍给（这里只负责让编译失败 ✓）
        return NULL;
    } else if (*p && strchr("*+?|)", *p) == NULL) {
        node = re_alloc_node();
        if (!node) return NULL;
        // ★ 2026-12-05：非 ASCII 字面量必须按**整字符**做一个节点（否则量词只绑到末字节）——
        //   读完整 UTF-8 序列存进 u8；非法/截断序列退回原来的"单字节 RE_CHAR"口径 ✓
        if ((unsigned char)*p >= 0x80) {
            int n = 0;
            re_decode_cp(p, &n);              // 校验续字节；非法/截断时给 n = 1
            if (n > 1 && n <= 4) {
                node->op = RE_CHAR_UTF8;
                node->u8len = n;
                for (int k = 0; k < n; k++) node->u8[k] = p[k];
                p += n;
            } else {
                node->op = RE_CHAR;
                node->ch = *p++;
            }
        } else {
            node->op = RE_CHAR;
            node->ch = *p++;
        }
    } else {
        return NULL;
    }
    
    // 处理量词
    if (*p == '*' || *p == '+' || *p == '?') {
        ReNode* quant = re_alloc_node();
        if (!quant) return NULL;
        quant->left = node;
        if (*p == '*') quant->op = RE_STAR;
        else if (*p == '+') quant->op = RE_PLUS;
        else quant->op = RE_QUESTION;
        p++;
        node = quant;
    } else if (*p == '{') {
        // `{n}` / `{n,}` / `{n,m}`（2026-11-19 起真支持 ✓）
        //   下界/上界直接存进节点，匹配器统一按 (min, max) 走 —— `*` 就是 (0,∞)、`+` 是 (1,∞)，
        //   所以 m_repeat 里没有第二套逻辑 ✓。`{n,}` 的上界记作 RE_INF。
        int mn = 0, mx = 0;
        const char* after = re_parse_brace(p, &mn, &mx);
        if (!after) return NULL;                 // 写法错 ⇒ 交给 re_report_invalid 报具体原因 ✓
        ReNode* quant = re_alloc_node();
        if (!quant) return NULL;
        quant->op = RE_REPEAT;
        quant->rmin = mn;
        quant->rmax = mx;
        quant->left = node;
        p = after;
        node = quant;
    }
    
    *pp = p;
    return node;
}

// 解析入口：把 pattern 编成节点链，并**带出组数**（组号 1..ngroup ✓）
//   ⚠ 必须整体成功才可用：中途失败（不支持的语法 / 节点池耗尽）⇒ 返回 NULL ⇒ 上层报错 ✓
static ReNode* re_parse(const char* pattern, int* out_ngroup) {
    re_group_counter = 0;
    const char* p = pattern;
    ReNode* n = parse_regex(&p);
    *out_ngroup = re_group_counter;
    // ★ 2026-11-15：整条模式必须被**完整消费**。
    //   顶层遇到多余的 ')' 时 parse_term 会停下（它把 ')' 当"组结束"），parse_regex 却
    //   照样返回一条合法链 ⇒ `abc)` 被静默当成 `abc`、"看着匹配上了" ✗
    //   这里判"有剩余 ⇒ 失败"，让 re_report_invalid 的"多了一个 ')'"文案真正生效 ✓
    if (n && *p != '\0') return NULL;
    return n;
}

// 匹配字符类（cp 是**码点**，不是字节 —— 见 parse_class 的说明）
static bool match_class(ReNode* node, int cp) {
    bool found = false;
    for (int i = 0; i < node->class_nranges; i++) {
        if (cp >= node->class_ranges[i * 2] && cp <= node->class_ranges[i * 2 + 1]) {
            found = true;
            break;
        }
    }
    return (node->op == RE_CLASS) ? found : !found;
}

// （旧的 `执行匹配` 入口 match_node / match_regex 已于 2026-10-01 重写为 m_chain / m_repeat ✓）

// ==================== 匹配：递归回溯 + 捕获（2026-10-01 重写）====================
// 旧实现是"顺序走链、节点匹配完把位置往下传" ⇒ 量词只**贪婪吃满、从不回退**
//   ⇒ `[a-z.]+\.[a-z]+` 这类"贪婪段后接字面量"的写法永远匹配不上（静默 false ✗）。
// 新结构：`m_chain(node, pos)` = "把 node 这条链从 pos 匹配完，成功给出结束位置"；
//   每个节点**递归匹配自己的 next** ⇒ 量词可以把"剩余链"当续延、逐位回退再试 ✓
//   · 量词：先贪婪吃满，再从**最长往短**回退尝试（经典回溯 ✓，贪吃但会吐）
//   · OR：先左后右，任一支成功即成功 ✓
//   · 捕获：`(` `)` 在解析期已展平成 GROUP_START / GROUP_END 零宽标记 ⇒ 匹配到就记位置；
//     回溯必须**回滚** ⇒ 用"捕获日志"按水位撤销 ✓
//   ⚠ 已知限制（有意保留，避免复杂度失控）：量词**单元内部**只取"首个可行解"
//     （如 `(a|ab)+` 不会为单元尝试第二种切分）；深度超 RE_DEPTH_MAX 判失败 ✓

static bool m_chain(ReNode* node, const char* pos, ReCtx* ctx, const char** out);

// 把 unit 从 pos 起重复匹配 k 次（迭代、不回滚捕获 ⇒ 用来"重放"修正捕获 ✓）
static bool m_replay(ReNode* unit, const char* pos, int k, ReCtx* ctx, const char** out) {
    const char* p = pos;
    for (int i = 0; i < k; i++) {
        const char* nx;
        if (!m_chain(unit, p, ctx, &nx) || nx == p) return false;
        p = nx;
    }
    *out = p;
    return true;
}

// 量词（* / + / {n,m}）：贪婪吃满 ⇒ 从最长往短回退，每次都用"剩余链"当续延再试 ✓
//   `*` ⇒ (0, ∞)、`+` ⇒ (1, ∞)、`{n,m}` ⇒ 节点里的 rmin/rmax（`{n,}` 的 rmax = RE_INF）。
//   三种量词共用这一套：上界只影响"最多数几次"，下界只影响"回退能退到哪" ✓
static bool m_repeat(ReNode* node, const char* pos, ReCtx* ctx, const char** out) {
    int min = (node->op == RE_PLUS) ? 1 : 0;
    int max = RE_INF;
    if (node->op == RE_REPEAT) { min = node->rmin; max = node->rmax; }
    int mark = ctx->nlog;

    // ① 先数出"最多能吃几次"（只计数：回退时用重放定位，省一个历史数组 ✓）
    int cnt = 0;
    {
        const char* p = pos;
        while (cnt < max) {                     // `{n,m}` ⇒ 吃满 m 次就停（`{n,}` 的 m 是 RE_INF ✓）
            const char* nx;
            if (!m_chain(node->left, p, ctx, &nx)) break;
            if (nx == p) break;                 // 零宽单元 ⇒ 立刻停（防死循环 ✓）
            p = nx;
            cnt++;
        }
    }

    // ② 贪婪回退：k 从 cnt 递减到 min
    //   ⚠ 最坏 O(cnt²)（每次回退都要重放定位）—— 这是正则引擎常见的"灾难回溯"成本，
    //     病态 pattern（如 `(a+)+b` 匹配一长串 a 无 b）会慢但不会错/不会崩 ✓
    for (int k = cnt; k >= min; k--) {
        re_cap_rollback(ctx, mark);             // 每次回到"进入量词时"的捕获状态 ✓
        const char* at = pos;
        if (k > 0 && !m_replay(node->left, pos, k, ctx, &at)) continue;
        if (m_chain(node->next, at, ctx, out)) {
            if (k > 0) {
                // 成功路径确定后**重放一次**，把重复单元里的捕获修正成最终路径的值 ✓
                //   （重放只写捕获、不改位置：位置已由 out 决定 ✓）
                const char* dummy;
                m_replay(node->left, pos, k, ctx, &dummy);
            }
            return true;
        }
    }
    re_cap_rollback(ctx, mark);
    return false;
}

// 当前位置那个 UTF-8 字符占几个**字节**（`.` 前进用）。
// 与"按字节"的字符类不同，`.` 必须整字符前进：否则返回的是半个汉字（非法 UTF-8）。
static int re_utf8_char_len_at(const char* p) {
    unsigned char c = (unsigned char)*p;
    int n = 1;
    if (c >= 0xF0 && c <= 0xF4) n = 4;
    else if (c >= 0xE0) n = 3;
    else if (c >= 0xC0) n = 2;
    // 截断保护：串尾不足一整字符时（非法/截断的 UTF-8）只走到字符串结尾
    for (int i = 1; i < n; i++) {
        if (p[i] == '\0') return i;
    }
    return n;
}

// 链匹配：node 为 NULL ⇒ 整条链走完 ⇒ 成功（*out = pos）✓
static bool m_chain(ReNode* node, const char* pos, ReCtx* ctx, const char** out) {
    if (!node) { *out = pos; return true; }
    if (ctx->depth >= RE_DEPTH_MAX) return false;   // 病态 pattern 的深度保护 ✓

    ctx->depth++;
    bool ok = false;

    switch (node->op) {
        case RE_CHAR:
            if (*pos && *pos == node->ch) ok = m_chain(node->next, pos + 1, ctx, out);
            break;
        case RE_CHAR_UTF8:
            // 整字符比较：strncmp 碰到 '\0' 即停 ⇒ 串尾不足一整字符时失败、不会越界 ✓
            if (*pos && strncmp(pos, node->u8, (size_t)node->u8len) == 0) {
                ok = m_chain(node->next, pos + node->u8len, ctx, out);
            }
            break;
        case RE_ANY:
            // ★ 2026-11-11：`.` 按**字符**走（吃掉一整个 UTF-8 序列），不再按字节。
            //   文档写的是"匹配任意单个字符"，而按字节前进会让 `extract("中文", ".")`
            //   返回**半个汉字**（0xE4，非法 UTF-8，打印成 `�`）—— 静默错值 ✗。
            //   ★ 2026-11-30：字符类（`[...]` / `\w` / `\d`）也改成**按字符（码点）**匹配，
            //   与 `.` 同一口径 —— 此前按字节会让 `extract("中文", "[^,]")` 返回半个汉字。
            if (*pos) {
                int clen = re_utf8_char_len_at(pos);
                ok = m_chain(node->next, pos + clen, ctx, out);
            }
            break;
        case RE_CLASS:
        case RE_CLASS_NEG:
            if (*pos) {
                // ★ 2026-11-30：按**字符**匹配（与 `.` 同口径），不再逐字节推进。
                int clen = 0;
                int cp = re_decode_cp(pos, &clen);
                if (clen > 0 && match_class(node, cp)) ok = m_chain(node->next, pos + clen, ctx, out);
            }
            break;
        case RE_EMPTY:
            ok = m_chain(node->next, pos, ctx, out);
            break;
        case RE_BOUNDARY:
        case RE_NBOUNDARY: {
            // 词边界（**零宽** ✓）：看"前一个字符"与"当前字符"是否分属词/非词
            //   串首的"前一个字符"按非词算 ⇒ `\bfoo` 在 "foo" 开头能命中（与 Python 一致 ✓）
            bool prev_w = (pos > ctx->str) && re_is_word_char((unsigned char)*(pos - 1));
            bool cur_w  = (*pos != '\0') && re_is_word_char((unsigned char)*pos);
            bool at_boundary = (prev_w != cur_w);
            if (at_boundary == (node->op == RE_BOUNDARY)) {
                ok = m_chain(node->next, pos, ctx, out);
            }
            break;
        }
        case RE_START:
            // 本引擎只按**整串**开头算行首（没有多行模式 ⇒ `^` 恒等于"位置 0" ✓）
            if (pos == ctx->str) ok = m_chain(node->next, pos, ctx, out);
            break;
        case RE_END:
            if (*pos == '\0') ok = m_chain(node->next, pos, ctx, out);
            break;
        case RE_GROUP_START: {
            int gi = node->group;
            re_cap_push(ctx, gi, 0, ctx->gstart[gi]);
            ctx->gstart[gi] = (int)(pos - ctx->str);
            ok = m_chain(node->next, pos, ctx, out);
            break;
        }
        case RE_GROUP_END: {
            int gi = node->group;
            re_cap_push(ctx, gi, 1, ctx->gend[gi]);
            ctx->gend[gi] = (int)(pos - ctx->str);
            ok = m_chain(node->next, pos, ctx, out);
            break;
        }
        case RE_STAR:
        case RE_PLUS:
        case RE_REPEAT:
            ok = m_repeat(node, pos, ctx, out);
            break;
        case RE_QUESTION: {
            int mark = ctx->nlog;
            const char* at = NULL;
            // ★ 2026-12-01：可选单元匹配成功后**必须接着匹配后续链**。
            //   原来直接 `ok = true` 返回 ⇒ `a?b` 被当成 `a?` 用：实测
            //   `match("abc","^a?b$")` 曾为 **true**、`extract("ab","a?b")` 给 **"a"**、
            //   `(a?)(b)` 只捕获到 "a"（组 2 反而空）。与 `*` / `+` / `{n,m}`（m_repeat 里
            //   匹配完单元再 `m_chain(node->next, ...)`）保持同一套"单元 + 续延"语义。
            if (m_chain(node->left, pos, ctx, &at) && m_chain(node->next, at, ctx, out)) {
                ok = true;
                break;
            }
            re_cap_rollback(ctx, mark);                                     // 失败 ⇒ 撤销
            ok = m_chain(node->next, pos, ctx, out);                        // 再试"跳过"
            break;
        }
        case RE_OR: {
            int mark = ctx->nlog;
            const char* at = NULL;
            // 左分支：先匹配分支子链，成功后再接着匹配"OR 之后的链" ✓
            if (m_chain(node->left, pos, ctx, &at) && m_chain(node->next, at, ctx, out)) {
                ok = true;
                break;
            }
            re_cap_rollback(ctx, mark);                                     // 回滚左分支的副作用 ✓
            if (m_chain(node->right, pos, ctx, &at) && m_chain(node->next, at, ctx, out)) {
                ok = true;
                break;
            }
            re_cap_rollback(ctx, mark);
            break;
        }
        default:
            break;
    }

    ctx->depth--;
    return ok;
}

// （旧的 match_node 已随 2026-10-01 的匹配器重写删除：它顺序走链、量词只贪吃不会吐 ⇒
//   静默失配；新逻辑在 m_chain / m_repeat。删掉而不是留着，免得两套匹配语义并存 ✓）

// 查找第一个匹配：从每个起点逐一试（**含串尾** —— 空 pattern / `$` 也要能在末尾命中 ✓）
//   ⚠ `base` 与 `from` **必须分开**：`base` 是整个原串起点（**捕获偏移的基准**，也是 `^` 的判定基准），
//     `from` 只是"从哪儿开始找"。replace_all 会在**同一原串上分段落**继续搜索 ——
//     若拿分段起点当偏移基准，捕获偏移就变成"相对那一段"的 ⇒ 展开替换串时取到错的内容 ✗
//     （2026-10-01 实测：`replace_all("a1b2", "([a-z])([0-9])", "$1")` 曾得到 "aa" ✗）
static const char* find_match(ReNode* pattern, const char* base, const char* from, int ngroup, ReCtx* ctx,
                              const char** start, const char** end) {
    const char* pos = from;
    for (;;) {
        re_ctx_reset(ctx, base, ngroup);         // 每个起点都从干净状态试 ✓（基准恒为 base ✓）
        const char* e = NULL;
        if (m_chain(pattern, pos, ctx, &e)) {
            *start = pos;
            *end = e;
            ctx->mstart = (int)(pos - base);     // 整体匹配区间（`$0` 展开用 ✓）
            ctx->mend = (int)(e - base);
            return e;
        }
        if (*pos == '\0') break;                 // 串尾也试过了 ⇒ 结束
        // ★ 2026-12-01：起点按**字符**前进（原来 pos++ 是 1 字节）。
        //   从 UTF-8 续字节起试会匹配出"半个汉字"：实测 `find("中","..")` 返回 1、
        //   `find_all("中","..")` 给出 2 字节非法 UTF-8 且 start/last 前后颠倒。
        //   所有正常匹配都结束在字符边界 ⇒ 起点也只该落在边界 ✓
        pos += re_utf8_char_len_at(pos);
    }
    return NULL;
}

// ==================== 核心方法实现 ====================

// 展开替换串里的反向引用（2026-10-01 真支持，此前是"报错挡住" ✓）：
//   `$0` = 整体匹配，`$1`..`$9` = 第 N 个捕获组（**只认单个数字**：`$10` = `$1` + "0"），
//   `$$` = 字面 `$`；其余 `$x`（后面不是数字/$）按字面 `$x` 原样保留 ✓；
//   **组存在但本次未参与匹配**（可选组）⇒ 展开成空串 ✓。
//   ★ 2026-11-15：**引用不存在的组**（如模式只有 2 组却写 `$5`）改为**报错**（返回 -1）——
//     此前静默展开成空串，实测 `regexs.replace("cost: b", "b", "$100")` 得到 `"cost: 00"`
//     （想写字面 `$100` 却被当成 `$1` + `"00"`，数据被静默吃掉 ✗）。字面 `$` 请写 `$$`。
//   dst 传 NULL 时只算长度（`replace_all` 需要先知道总长 ✓）—— 一个函数两用，避免长度/填充两套逻辑漂移 ✓
static int re_expand_replacement(const char* repl, ObjString* str, ReCtx* ctx, char* dst) {
    int n = 0;
    for (int i = 0; repl[i]; i++) {
        if (repl[i] == '$' && repl[i + 1] == '$') {
            if (dst) dst[n] = '$';
            n++;
            i++;
            continue;
        }
        if (repl[i] == '$' && repl[i + 1] >= '0' && repl[i + 1] <= '9') {
            int gi = repl[i + 1] - '0';
            int s = -1;
            int e = -1;
            if (gi == 0) {
                s = ctx->mstart;           // $0 = 整体匹配 ✓
                e = ctx->mend;
            } else if (gi <= ctx->ngroup) {
                s = ctx->gstart[gi];       // 未参与的组 ⇒ -1 ⇒ 展开成空串 ✓
                e = ctx->gend[gi];
            } else {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "替换串里的 $%d 引用了不存在的捕获组（模式只有 %d 个组）；"
                         "要输出字面的 '$' 请写 $$（例如 $$%d）",
                         gi, ctx->ngroup, gi);
                native_throw_error(msg);
                return -1;
            }
            if (s >= 0 && e >= s) {
                if (dst) memcpy(dst + n, str->chars + s, (size_t)(e - s));
                n += (e - s);
            }
            i++;
            continue;
        }
        if (dst) dst[n] = repl[i];
        n++;
    }
    return n;
}

// 1. 检查字符串是否匹配正则表达式
static Value regex_match(int argc, Value* args) {
    (void)argc;
    ObjString* str = (ObjString*)val_as_obj(args[0]);
    ObjString* pattern_str = (ObjString*)val_as_obj(args[1]);
    
    re_pool_idx = 0;
    memset(re_pool, 0, sizeof(re_pool));

    ReCtx ctx;                                  // 捕获状态（栈上，几 KB ✓）
    int ngroup = 0;
    ReNode* pattern = re_parse(pattern_str->chars, &ngroup);
    
    if (!pattern) {
        re_free_all();
        re_report_invalid(pattern_str->chars);   // 具体到"哪个转义不支持"（原来只有一句笼统话 ✓）
        return val_null();
    }
    
    re_ctx_reset(&ctx, str->chars, ngroup);
    const char* e = NULL;
    bool matched = m_chain(pattern, str->chars, &ctx, &e);   // match = 从头部**锚定**（等价 `^pattern` ✓）
    
    re_free_all();
    return val_bool(matched);
}

// 2. 查找第一个匹配位置
static Value regex_find(int argc, Value* args) {
    (void)argc;
    ObjString* str = (ObjString*)val_as_obj(args[0]);
    ObjString* pattern_str = (ObjString*)val_as_obj(args[1]);
    
    re_pool_idx = 0;
    memset(re_pool, 0, sizeof(re_pool));

    ReCtx ctx;                                  // 捕获状态（栈上，几 KB ✓）
    int ngroup = 0;
    ReNode* pattern = re_parse(pattern_str->chars, &ngroup);
    
    if (!pattern) {
        re_free_all();
        re_report_invalid(pattern_str->chars);   // 具体到"哪个转义不支持"（原来只有一句笼统话 ✓）
        return val_null();
    }
    
    const char* start = NULL;
    const char* end = NULL;
    find_match(pattern, str->chars, str->chars, ngroup, &ctx, &start, &end);
    
    re_free_all();
    
    if (start) {
        // ★ 2026-10-10（A 组第 5 条）：返回 **0 基字符下标**（与切片 / `.len()` /
        //   `strings.find` 同口径 ✓）—— 原先是**字节**偏移 ✗。
        //   ⚠ 速查那句"find 返回**字符**索引"实测**是错的** ✗：它举的例子
        //     `"abc中文def"` 前三个字符是 ASCII ⇒ 字节 == 字符 ✗ **区分不出来** ✓
        //     （重新实测：`"中文字abc"` 找 `"abc"` ⇒ 旧值 **9** ✗ / 字符应是 **3** ✓）
        //   ⇒ 两处一起改成字符口径 ✓（`find` 与 `find_all` 本来就一致，都是字节 ✗）
        int b_off = (int)(start - str->chars);
        int c_idx = utf8_char_index(str->chars, str->len, b_off);
        return val_int(c_idx >= 0 ? c_idx : b_off);   // 非法偏移退回字节（不返回 -1 ✗ 那会变成"没找到"）
    }
    return val_int(-1);
}

// ==================== RegexMatch 的类型规格（find_all 的返回元素，v3.2.7） ====================
// 为什么不用 Dict（这是全仓**最后一个**返回裸 Dict 的地方）：
//   三个键**类型不齐** —— `start` / `end` 是 int、`text` 是 string ⇒ 同质的 `Dict[K,V]`
//   表达不了"这个键 int、那个键 string"；退一步用裸 `Dict` 则让调用点拿到 any
//   （`m["text"]` 是 any，还得手动收窄）。
// 改结构体后字段类型**编译期已知**、零收窄 —— 与 `DirEntry`（dirs.walk）/ `DirInfo`（dirs.stat）
//   同一套做法：**编译期字段表 + 运行期 ObjStructDef 是同一份声明** ⇒ 字段顺序不可能漂。
// 字段名与旧的字典键**逐字相同**（start / end / text）⇒ 只是取值方式从 `m["x"]` 变成 `m.x`。
// 顺带：不再每次匹配都 `str_copy` 三个键名（那是 3 次分配 → 0 次）。
static const NativeTypeSpec S_RX_STRING          = { NTYPE_STRING, NULL, NULL, NULL, 0, -1 };
static const NativeTypeSpec S_RX_INT             = { NTYPE_INT,    NULL, NULL, NULL, 0, -1 };
static const NativeTypeSpec S_REGEXMATCH_SPEC    = { NTYPE_STRUCT, "RegexMatch", NULL, NULL, 0, -1 };
static const NativeTypeSpec S_REGEXMATCH_ARR_SPEC = { NTYPE_ARRAY, NULL, &S_REGEXMATCH_SPEC, NULL, 0, -1 };

// ★ 2026-11-20：**下标口径统一成闭区间** —— 字段从 `{ start, end, text }` 改成 `{ start, last, text }`。
//   为什么删 `end` 而不是把它的语义改成"含"：
//     · 改成"含"不会报错，存量代码 `s[m.start : m.end - 1]` 会**静默少取最后 1 个字符**、
//       `m.end - m.start` 算长度会静默差 1 ✗ —— 正是本项目最不能接受的那类错。
//     · 删掉 ⇒ 旧代码在**编译期**就报「struct 'RegexMatch' 没有字段 'end'」，并给出改名提示
//       （见 semantic 的 visit_field_access.inc）⇒ 迁移是响亮的 ✓
//   `last` = 闭区间末位（0-based 字符，**含**）。空匹配时 `last = start - 1`
//   （`s[m.start : m.last]` 得空串，与 VM 的"end < start ⇒ 空"一致 ✓）。
//   「不含末尾」的旧值要的话写 `m.last + 1`（显式算术，一眼看得出边界）✓
//   ⚠ 字段顺序保持 `start` 在 0、`text` 在 2 ⇒ 只有 1 号位的含义变了；旧 `.lenb` / `.lenomc`
//     里编进指令的字段号会读错，所以 LENO_BIN_VERSION / LENO_MODCACHE_VERSION 同步 bump ✓
static const char* REGEXMATCH_FIELD_NAMES[] = { "start", "last", "text" };
static const NativeTypeSpec* REGEXMATCH_FIELD_TYPES[] = { &S_RX_INT, &S_RX_INT, &S_RX_STRING };
static const NativeStructSpec REGEXMATCH_STRUCT_SPEC = {
    "regexs", "RegexMatch", 3, REGEXMATCH_FIELD_NAMES, REGEXMATCH_FIELD_TYPES
};

// 3. 查找所有匹配位置（返回 `Array[RegexMatch]`，v3.2.7 起）
static Value regex_find_all(int argc, Value* args) {
    (void)argc;
    ObjString* str = (ObjString*)val_as_obj(args[0]);
    ObjString* pattern_str = (ObjString*)val_as_obj(args[1]);
    
    re_pool_idx = 0;
    memset(re_pool, 0, sizeof(re_pool));

    ReCtx ctx;                                  // 捕获状态（栈上，几 KB ✓）
    int ngroup = 0;
    ReNode* pattern = re_parse(pattern_str->chars, &ngroup);
    
    if (!pattern) {
        re_free_all();
        re_report_invalid(pattern_str->chars);   // 具体到"哪个转义不支持"（原来只有一句笼统话 ✓）
        return val_null();
    }
    
    ObjArray* result = arr_new(8);
    if (!result) {
        re_free_all();
        return val_null();
    }

    // ★ result 自己也要 root：循环里每次 `native_struct_new` / `str_copy` 都会 gc_alloc
    //   ⇒ 它是还没交出去的中间对象（同 dirs.walk 的说明）。
    Value result_val = val_obj((Object*)result);
    gc_push_root(&result_val);
    
    const char* pos = str->chars;
    for (;;) {
        const char* start = NULL;
        const char* end = NULL;
        find_match(pattern, str->chars, pos, ngroup, &ctx, &start, &end);
        
        if (!start) break;
        
        // 创建 `RegexMatch{ start, end, text }`（字段顺序 = REGEXMATCH_STRUCT_SPEC 的声明顺序）
        ObjStruct* m = native_struct_new("RegexMatch");
        if (!m) break;
        Value m_val = val_obj((Object*)m);
        gc_push_root(&m_val);   // 填字段期间它还没进 result ⇒ 必须自己护住

        // ★ 2026-10-10（A 组第 5 条）：`start` / `end` 由**字节**改为**字符**下标 ✓
        //   注意 `end` 仍是**不含**（开区间尾巴 ✓）—— 而 Leno 切片是**闭区间** ✓
        //   ⇒ 正确用法是 `s[m.start : m.end - 1]` ✓（实测过 ✓ 见速查 §三 ㉔）
        int b_start = (int)(start - str->chars);
        int b_end   = (int)(end   - str->chars);
        int c_start = utf8_char_index(str->chars, str->len, b_start);
        int c_end   = utf8_char_index(str->chars, str->len, b_end);
        int f_start = (c_start >= 0 ? c_start : b_start);
        int f_end   = (c_end   >= 0 ? c_end   : b_end);   // 内部量：**不含**末尾（= 闭区间末位 + 1）
        native_struct_set(m, "start", val_int(f_start));  // 0-based 字符
        native_struct_set(m, "last",  val_int(f_end - 1)); // 0-based 字符，**含**（空匹配 ⇒ start - 1）
        native_struct_set(m, "text",  val_obj((Object*)str_copy(start, (int)(end - start))));

        arr_push_custom(result, m_val);
        gc_pop_root();   // m_val
        
        if (end > start) {
            pos = end;
            continue;
        }
        // ★ 2026-12-01：零宽匹配从**匹配位置**按**字符**推进（原来 pos++ 是 1 字节）——
        //   ① 串尾零宽（`$` / 空模式）会被反复命中：`find_all("ab","$")` 曾返回 2 个；
        //   ② 1 字节推进会把后续起点挪进汉字中间 ⇒ start/last 错乱、切片取到半个字。
        //   串尾的零宽匹配只算一次 ⇒ 直接结束（与 Python 的 findall 口径一致）。
        if (*end == '\0') break;
        pos = end + re_utf8_char_len_at(end);
    }
    
    gc_pop_root();   // result_val
    re_free_all();
    return val_obj((Object*)result);
}

// 4. 提取匹配的子串
static Value regex_extract(int argc, Value* args) {
    (void)argc;
    ObjString* str = (ObjString*)val_as_obj(args[0]);
    ObjString* pattern_str = (ObjString*)val_as_obj(args[1]);
    
    re_pool_idx = 0;
    memset(re_pool, 0, sizeof(re_pool));

    ReCtx ctx;                                  // 捕获状态（栈上，几 KB ✓）
    int ngroup = 0;
    ReNode* pattern = re_parse(pattern_str->chars, &ngroup);
    
    if (!pattern) {
        re_free_all();
        re_report_invalid(pattern_str->chars);   // 具体到"哪个转义不支持"（原来只有一句笼统话 ✓）
        return val_null();
    }
    
    const char* start = NULL;
    const char* end = NULL;
    find_match(pattern, str->chars, str->chars, ngroup, &ctx, &start, &end);
    
    re_free_all();
    
    if (start) {
        int match_len = (int)(end - start);
        ObjString* result = str_copy(start, match_len);
        return val_obj((Object*)result);
    }
    return val_null();
}

// 5. 提取所有匹配的子串
static Value regex_extract_all(int argc, Value* args) {
    (void)argc;
    ObjString* str = (ObjString*)val_as_obj(args[0]);
    ObjString* pattern_str = (ObjString*)val_as_obj(args[1]);
    
    re_pool_idx = 0;
    memset(re_pool, 0, sizeof(re_pool));

    ReCtx ctx;                                  // 捕获状态（栈上，几 KB ✓）
    int ngroup = 0;
    ReNode* pattern = re_parse(pattern_str->chars, &ngroup);
    
    if (!pattern) {
        re_free_all();
        re_report_invalid(pattern_str->chars);   // 具体到"哪个转义不支持"（原来只有一句笼统话 ✓）
        return val_null();
    }
    
    ObjArray* result = arr_new(8);
    if (!result) {
        re_free_all();
        return val_null();
    }
    // ★ 2026-12-01：循环里 `str_copy` 会 gc_alloc ⇒ result 还没交出去，必须自己 root
    //   （同 find_all / dirs.walk 的说明；缺了它 GC 一跑就可能把数组收回 ⇒ 写已释放内存）
    Value result_val = val_obj((Object*)result);
    gc_push_root(&result_val);
    
    const char* pos = str->chars;
    for (;;) {
        const char* start = NULL;
        const char* end = NULL;
        find_match(pattern, str->chars, pos, ngroup, &ctx, &start, &end);
        
        if (!start) break;
        
        int match_len = (int)(end - start);
        ObjString* matched_str = str_copy(start, match_len);
        arr_push_custom(result, val_obj((Object*)matched_str));
        
        // 零宽匹配按**字符**推进（1 字节会挪进汉字中间 / 反复命中串尾，见 find_all 的说明）
        if (end > start) {
            pos = end;
            continue;
        }
        if (*end == '\0') break;
        pos = end + re_utf8_char_len_at(end);
    }
    
    re_free_all();
    gc_pop_root();
    return result_val;
}

// 5b. 取所有 `open … close` 之间的内容（**不含**两端标记）
//   ★ 2026-11-23：为什么需要它 —— 本引擎的**量词一律贪婪**、不支持 `*?`，
//     于是"截取一对标记之间的全部内容"（Markdown 代码块、HTML 标签、模板占位符…）
//     这个最常见的需求**用正则写不出来**；报错虽然提示"先用 find 定位再 slice"，
//     但那要手写十来回合并处理越界 ⇒ 每个调用点都得抄一遍。
//   语义刻意单一：
//     · 按出现顺序、**不重叠**（配对后从 close 之后继续找）；
//     · 有 open 但找不到 close ⇒ **停在那里**（不返回半截，也不抛错）；
//     · open / close 为空串 ⇒ 返回空数组（避免原地死循环）。
//   与 `extract_all` 的区别：那个返回"整个匹配"，这个返回"标记之间的内容"。
static Value regex_find_between(int argc, Value* args) {
    (void)argc;
    ObjString* str = (ObjString*)val_as_obj(args[0]);
    ObjString* open = (ObjString*)val_as_obj(args[1]);
    ObjString* close = (ObjString*)val_as_obj(args[2]);
    ObjArray* result = arr_new(4);
    if (!result) return val_null();
    if (!str || !open || !close || open->len == 0 || close->len == 0) {
        return val_obj((Object*)result);
    }
    // 循环里 str_copy 会 gc_alloc ⇒ 未交出去的数组要自己 root（同 extract_all）
    Value result_val = val_obj((Object*)result);
    gc_push_root(&result_val);
    const char* p = str->chars;
    const char* end_all = str->chars + str->len;
    while (p < end_all) {
        const char* o = strstr(p, open->chars);
        if (!o) break;
        const char* body = o + open->len;
        const char* c = strstr(body, close->chars);
        if (!c) break;                      // 缺配对 ⇒ 停（不返回半截）
        arr_push_custom(result, val_obj((Object*)str_copy(body, (int)(c - body))));
        p = c + close->len;
    }
    gc_pop_root();
    return result_val;
}

// 6. 替换第一个匹配
static Value regex_replace(int argc, Value* args) {
    (void)argc;
    ObjString* str = (ObjString*)val_as_obj(args[0]);
    ObjString* pattern_str = (ObjString*)val_as_obj(args[1]);
    ObjString* replacement = (ObjString*)val_as_obj(args[2]);
    // ★ 反向引用（`$1`）自 2026-10-01 起**真支持**（按本次匹配的捕获展开，见 re_expand_replacement ✓）
    
    re_pool_idx = 0;
    memset(re_pool, 0, sizeof(re_pool));

    ReCtx ctx;                                  // 捕获状态（栈上，几 KB ✓）
    int ngroup = 0;
    ReNode* pattern = re_parse(pattern_str->chars, &ngroup);
    
    if (!pattern) {
        re_free_all();
        re_report_invalid(pattern_str->chars);   // 具体到"哪个转义不支持"（原来只有一句笼统话 ✓）
        return val_null();
    }
    
    const char* start = NULL;
    const char* end = NULL;
    find_match(pattern, str->chars, str->chars, ngroup, &ctx, &start, &end);
    
    re_free_all();
    
    if (!start) {
        return val_obj((Object*)str);  // 未找到，返回原字符串
    }
    
    // 计算新字符串长度（替换串里的 `$1` 要**按本次匹配的捕获展开**后再算 ✓）
    int before_len = (int)(start - str->chars);
    int match_len = (int)(end - start);
    int after_len = str->len - before_len - match_len;
    int repl_len = re_expand_replacement(replacement->chars, str, &ctx, NULL);
    if (repl_len < 0) return val_null();      // 引用了不存在的捕获组（已登记异常）
    int new_len = before_len + repl_len + after_len;

    char* result = (char*)malloc(new_len + 1);
    if (!result) {
        native_throw_error("内存分配失败");
        return val_null();
    }

    memcpy(result, str->chars, before_len);
    re_expand_replacement(replacement->chars, str, &ctx, result + before_len);   // 展开后填进去 ✓
    memcpy(result + before_len + repl_len, end, after_len);
    result[new_len] = '\0';
    
    ObjString* result_str = str_new(result, new_len);
    free(result);
    
    if (!result_str) return val_null();
    return val_obj((Object*)result_str);
}

// 7. 替换所有匹配
static Value regex_replace_all(int argc, Value* args) {
    (void)argc;
    ObjString* str = (ObjString*)val_as_obj(args[0]);
    ObjString* pattern_str = (ObjString*)val_as_obj(args[1]);
    ObjString* replacement = (ObjString*)val_as_obj(args[2]);
    // ★ 反向引用（`$1`）自 2026-10-01 起**真支持**（按本次匹配的捕获展开，见 re_expand_replacement ✓）
    
    re_pool_idx = 0;
    memset(re_pool, 0, sizeof(re_pool));

    ReCtx ctx;                                  // 捕获状态（栈上，几 KB ✓）
    int ngroup = 0;
    ReNode* pattern = re_parse(pattern_str->chars, &ngroup);
    
    if (!pattern) {
        re_free_all();
        re_report_invalid(pattern_str->chars);   // 具体到"哪个转义不支持"（原来只有一句笼统话 ✓）
        return val_null();
    }
    
    // 计算结果长度
    //   ⚠ 替换串里的 `$1` 每次都要**按那一次匹配的捕获**展开 ⇒ 长度不能按 `replacement->len` 估 ✗
    const char* pos = str->chars;
    int match_count = 0;
    int total_match_len = 0;
    int total_repl_len = 0;

    while (1) {
        const char* start = NULL;
        const char* end = NULL;
        find_match(pattern, str->chars, pos, ngroup, &ctx, &start, &end);
        if (!start) break;
        match_count++;
        total_match_len += (int)(end - start);
        int rl = re_expand_replacement(replacement->chars, str, &ctx, NULL);
        if (rl < 0) { re_free_all(); return val_null(); }   // 不存在的捕获组（已登记异常）
        total_repl_len += rl;
        if (end > start) {
            pos = end;
            continue;
        }
        // 零宽匹配按**字符**推进（同 find_all）；串尾零宽只算一次
        if (*end == '\0') break;
        pos = end + re_utf8_char_len_at(end);
    }

    if (match_count == 0) {
        re_free_all();
        return val_obj((Object*)str);
    }

    int new_len = str->len - total_match_len + total_repl_len;
    char* result = (char*)malloc(new_len + 1);
    if (!result) {
        re_free_all();
        native_throw_error("内存分配失败");
        return val_null();
    }
    
    // 构建结果字符串
    pos = str->chars;
    char* dst = result;
    
    while (1) {
        const char* start = NULL;
        const char* end = NULL;
        find_match(pattern, str->chars, pos, ngroup, &ctx, &start, &end);
        if (!start) break;

        // 复制匹配前的内容
        int before = (int)(start - pos);
        memcpy(dst, pos, before);
        dst += before;
        
        // 复制替换内容（同样按**本次**捕获展开 `$1` ✓）
        dst += re_expand_replacement(replacement->chars, str, &ctx, dst);
        
        pos = end;
        if (end > start) continue;
        // ★ 2026-12-01：零宽匹配点那一整个**字符**原样保留 —— 原来 `*dst++ = *pos++` 按字节复制，
        //   ① 会把汉字拆开（`replace_all("中文","","-")` ⇒ 6 个 '-' 夹在字节之间 ⇒ 非法 UTF-8）；
        //   ② 串尾零宽时会复制并越过 '\0'（实测 `replace_all("ab","$","X")` 输出尾部多一个 NUL）。
        if (*end == '\0') break;
        int clen = re_utf8_char_len_at(pos);
        memcpy(dst, pos, clen);
        dst += clen;
        pos += clen;
    }
    
    // 复制剩余内容
    strcpy(dst, pos);
    
    re_free_all();
    
    ObjString* result_str = str_new(result, new_len);
    free(result);
    
    if (!result_str) return val_null();
    return val_obj((Object*)result_str);
}

// 8. 分割字符串
static Value regex_split(int argc, Value* args) {
    (void)argc;
    ObjString* str = (ObjString*)val_as_obj(args[0]);
    ObjString* pattern_str = (ObjString*)val_as_obj(args[1]);
    
    // 限制分割次数（可选）
    // ★ 2026-11-30：limit 用 int64（原 int）。Leno int 是 int48，limit=2^32 收进 int
    //   会截成 0 ⇒ `count < limit-1` 立即为假 ⇒ **一个都不切**（实测 split(...,",",2^32)
    //   返回整串 1 段，而预期是"实际上限 = 全切"）。参数是 TYPE_ANY ⇒ 顺带正确处理
    //   bigint / float，避免 val_as_int 收到非 int 时取到垃圾。
    int64_t limit = -1;
    if (argc >= 3) {
        if (val_is_int(args[2])) {
            limit = val_as_int(args[2]);
        } else if (val_is_bigint(args[2])) {
            limit = bigint_to_int64(val_as_bigint(args[2]));
        } else if (val_is_num(args[2])) {
            limit = (int64_t)val_as_num(args[2]);
        }
    }
    
    re_pool_idx = 0;
    memset(re_pool, 0, sizeof(re_pool));

    ReCtx ctx;                                  // 捕获状态（栈上，几 KB ✓）
    int ngroup = 0;
    ReNode* pattern = re_parse(pattern_str->chars, &ngroup);
    
    if (!pattern) {
        re_free_all();
        re_report_invalid(pattern_str->chars);   // 具体到"哪个转义不支持"（原来只有一句笼统话 ✓）
        return val_null();
    }
    
    ObjArray* result = arr_new(8);
    if (!result) {
        re_free_all();
        return val_null();
    }
    // 循环里 str_copy 会 gc_alloc ⇒ 未交出去的数组要自己 root（同 find_all / extract_all）
    Value result_val = val_obj((Object*)result);
    gc_push_root(&result_val);
    
    const char* pos = str->chars;
    const char* last_pos = pos;
    int count = 0;
    
    while (*pos && (limit < 0 || count < limit - 1)) {
        const char* start = NULL;
        const char* end = NULL;
        find_match(pattern, str->chars, pos, ngroup, &ctx, &start, &end);
        if (!start) break;

        // ★ 2026-11-15：**零宽匹配**（空模式 / `\b` 这类）不能当分隔符。
        //   原来 `pos = end` 原地不动 ⇒ 无限追空串，数组涨到内存耗尽后写空指针
        //   —— 实测 `regexs.split("ab", "")` 直接 **0xC0000005 崩溃**（不是慢，是崩）✗
        //   这里从**匹配位置**跳过**一个字符**（不是 1 字节，否则会挪进汉字中间），
        //   `last_pos` 不动（被跳过的内容仍属于下一段，输出里不会丢字）。
        if (end == start) {
            if (*end == '\0') break;
            pos = end + re_utf8_char_len_at(end);
            continue;
        }

        int part_len = (int)(start - last_pos);
        ObjString* part = str_copy(last_pos, part_len);
        arr_push_custom(result, val_obj((Object*)part));
        
        pos = end;
        last_pos = pos;
        count++;
    }
    
    // 添加最后一部分
    // ★ 2026-11-15：**保留尾部空段** —— 与 `strings.split` 以及本模块文档的示例一致
    //   （doc：`split("a1b2c3","[0-9]")` ⇒ `["a","b","c",""]`）。旧判据
    //   `*last_pos || result->count == 0` 会把 "a,b," 末尾那个空段**静默丢掉** ✗
    //   （同一份文本 `strings.split` 给 3 段、`regexs.split` 给 2 段 —— 两种 split 打架）。
    //   空输入仍给空数组（与 `strings.split("", ",")` ⇒ `[]` 同口径）。
    if (str->len > 0) {
        ObjString* part = str_copy(last_pos, (int)strlen(last_pos));
        arr_push_custom(result, val_obj((Object*)part));
    }
    
    re_free_all();
    gc_pop_root();
    return result_val;
}

// 9. groups(str, pattern) —— 返回 `[整体匹配, 组1, 组2, ...]`
//   ★ 2026-10-01 起**真的含捕获组**（此前只回 1 个元素，名不副实 —— 匹配器那时不记录组 ✓）
//   未参与本次匹配的组（如 `(a)|(b)` 命中 "b" 时的组 1）⇒ 给**空串**（数组元素类型是 string ✓）
static Value regex_groups(int argc, Value* args) {
    (void)argc;
    ObjString* str = (ObjString*)val_as_obj(args[0]);
    ObjString* pattern_str = (ObjString*)val_as_obj(args[1]);

    re_pool_idx = 0;
    memset(re_pool, 0, sizeof(re_pool));

    ReCtx ctx;                                  // 捕获状态（栈上，几 KB ✓）
    int ngroup = 0;
    ReNode* pattern = re_parse(pattern_str->chars, &ngroup);

    if (!pattern) {
        re_free_all();
        re_report_invalid(pattern_str->chars);
        return val_null();
    }

    const char* start = NULL;
    const char* end = NULL;
    find_match(pattern, str->chars, str->chars, ngroup, &ctx, &start, &end);

    re_free_all();     // 节点池可以放；捕获是"相对 str 的整数偏移"⇒ 不受影响 ✓

    if (!start) {
        return val_null();
    }

    ObjArray* result = arr_new(ngroup + 2);
    if (!result) return val_null();
    Value result_val = val_obj((Object*)result);
    gc_push_root(&result_val);                  // arr 还没交出去 ⇒ 得 root（同 find_all ✓）

    // 第 0 个元素：整体匹配 ✓
    arr_push_custom(result, val_obj((Object*)str_copy(start, (int)(end - start))));
    // 第 1..ngroup 个：各捕获组（未参与 ⇒ 空串）
    for (int gi = 1; gi <= ngroup; gi++) {
        if (ctx.gstart[gi] >= 0 && ctx.gend[gi] >= ctx.gstart[gi]) {
            arr_push_custom(result, val_obj((Object*)str_copy(str->chars + ctx.gstart[gi],
                                                              ctx.gend[gi] - ctx.gstart[gi])));
        } else {
            arr_push_custom(result, val_obj((Object*)str_copy("", 0)));
        }
    }

    gc_pop_root();
    return result_val;
}

// 10. 转义正则特殊字符
static Value regex_escape(int argc, Value* args) {
    (void)argc;
    ObjString* str = (ObjString*)val_as_obj(args[0]);
    
    // 正则特殊字符：. ^ $ * + ? { } [ ] \ | ( )
    const char* special = ".^$*+?{}[]\\|()";
    
    // 计算转义后的长度
    int new_len = 0;
    for (int i = 0; i < str->len; i++) {
        if (strchr(special, str->chars[i])) {
            new_len += 2;
        } else {
            new_len += 1;
        }
    }
    
    char* result = (char*)malloc(new_len + 1);
    if (!result) {
        native_throw_error("内存分配失败");
        return val_null();
    }
    
    int j = 0;
    for (int i = 0; i < str->len; i++) {
        if (strchr(special, str->chars[i])) {
            result[j++] = '\\';
        }
        result[j++] = str->chars[i];
    }
    result[j] = '\0';
    
    ObjString* result_str = str_new(result, j);
    free(result);
    
    if (!result_str) return val_null();
    return val_obj((Object*)result_str);
}

// ==================== 初始化 ====================

void regexs_init_module(void) {
    // 注册正则模块方法
    TypeKind str_params[] = {TYPE_STRING, TYPE_STRING};
    TypeKind str3_params[] = {TYPE_STRING, TYPE_STRING, TYPE_STRING};

    native_register_module_method("regexs", "match", regex_match, &NATIVE_T_BOOL, NATIVE_FIXED(str_params));
    native_register_module_method("regexs", "find", regex_find, &NATIVE_T_INT, NATIVE_FIXED(str_params));
    native_register_module_method("regexs", "extract", regex_extract, &NATIVE_T_STRING, NATIVE_FIXED(str_params));
    native_register_module_method("regexs", "replace", regex_replace, &NATIVE_T_STRING, NATIVE_FIXED(str3_params));
    native_register_module_method("regexs", "split", regex_split, &NATIVE_T_ARR_STRING, NATIVE_VARARG(2, 3, 2, str_params, TYPE_ANY));
    // split(str, pattern[, limit])：前两位必须是 string（v3.2.7 显式声明可变参数的前缀类型 ——
    //   此前 `arity == -1` ⇒ param_types 被整份忽略，`regexs.split(1, 2)` 编译期不报错 ✗）
    // (2026-10-02) 原先这里还有一行 `native_set_method_vararg_params("regexs","split",2,str_params,TYPE_ANY)`
    //   —— "两步式"的第二步。现已并入上面的 `native_register_module_method_vararg(...)`（一次说全）✓
    native_register_module_method("regexs", "groups", regex_groups, &NATIVE_T_ARR_STRING, NATIVE_FIXED(str_params));

    // 返回数组的方法
    // find_all：返回 `Array[RegexMatch]`（**字段类型编译期已知**，v3.2.7）——
    //   原来是 `Array[Dict]`（裸 Dict）⇒ `m["text"]` 是 any、取值要手动收窄；
    //   改结构体后 `m.text` 直接是 string、`m.start` 直接是 int ✓
    native_register_struct_spec(&REGEXMATCH_STRUCT_SPEC);
    native_register_module_method("regexs", "find_all", regex_find_all, &S_REGEXMATCH_ARR_SPEC, NATIVE_FIXED(str_params));
    native_register_module_method("regexs", "extract_all", regex_extract_all, &NATIVE_T_ARR_STRING, NATIVE_FIXED(str_params));
    // ★ 2026-11-23：截「一对标记之间的内容」（懒量词的典型用途，见 regex_find_between 的说明）
    {
        TypeKind fb_params[] = {TYPE_STRING, TYPE_STRING, TYPE_STRING};
        native_register_module_method("regexs", "find_between", regex_find_between,
                                      &NATIVE_T_ARR_STRING, NATIVE_FIXED(fb_params));
    }
    native_register_module_method("regexs", "replace_all", regex_replace_all, &NATIVE_T_STRING, NATIVE_FIXED(str3_params));

    // 单参数方法
    TypeKind single_str_params[] = {TYPE_STRING};
    native_register_module_method("regexs", "escape", regex_escape, &NATIVE_T_STRING, NATIVE_FIXED(single_str_params));
}
