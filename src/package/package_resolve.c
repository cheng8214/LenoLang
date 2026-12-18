/**
 * package_resolve.c - 模块搜索路径管理与模块文件查找
 *
 * 核心功能：
 * 1. 从源文件向上查找 leno.toml，确定项目根目录
 * 2. 管理模块搜索路径列表（项目 lib/ + 全局缓存）
 * 3. 在搜索路径中查找模块文件
 */

#include "../include/leno_package.h"
#include "../include/native.h"   /* native_is_builtin_module（内置模块名保留，见下面 import 解析） */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#ifndef MAX_PATH_LEN
#define MAX_PATH_LEN 1024
#endif
#else
#include <unistd.h>
#ifndef MAX_PATH_LEN
#define MAX_PATH_LEN 1024
#endif
#endif

/* ============================================================================
 * 搜索路径列表
 * ============================================================================ */

/* ★ 2026-12-03：固定数组改成**动态扩容**。
 *   之前 MAX_SEARCH_PATHS=32，内置模块到 31 个就快触顶；新建的 LenoZlib 直接被静默丢弃，
 *   症状是 `import "Zlib"` 报「未知的原生模块 'Zlib'」—— 和"模块没装"完全一样，排查极贵。
 *   现在：按需翻倍；同一路径只登记一次；保留一个 4096 的硬上限防跑飞（真触到会打印警告）。 */
static char (*search_paths)[MAX_PATH_LEN] = NULL;
static int search_path_count = 0;
static int search_path_cap = 0;

#define SEARCH_PATH_HARD_CAP 4096

/* T19 选项 2：**当前导入方所在目录**（含结尾分隔符）。裸文件名 import **先**查这里。
 * 为什么需要：搜索路径按包名字母序枚举 ⇒ 包 A 内部的 import "x.leno" 会被字母序靠前的
 * 包 B 的同名文件顶掉（LenoHack 顶掉 LenoWin32 那次，连后者自己的 import 都被顶）。
 * "包内 import 先拿自己的 sibling"才是对的 —— 与 C 的 #include "..." 同款语义。 */
static char importer_dir[MAX_PATH_LEN] = "";

// ★ 2026-12-18：路径归一化必须连**盘符大小写**一起统一。
//   实测：内置模块搜索路径来自 GetModuleFileNameW（大写 D:\），而入口脚本路径来自
//   IDE 传下来的小写 d:\ ⇒ 同一个 sdl_font.leno 被当成两个模块各加载一次，
//   运行期报「跨模块同名 struct 'Font'」（84 个错误）。Windows 路径大小写不敏感，
//   但模块缓存键是字符串比较 ⇒ 必须在这里先规范化，别让调用方各写各的。
static void normalize_path_seps_and_drive(char* p) {
    if (!p) return;
    for (char* q = p; *q; ++q) {
#ifdef _WIN32
        if (*q == '/') *q = '\\';
#endif
    }
#ifdef _WIN32
    if (p[0] >= 'a' && p[0] <= 'z' && p[1] == ':') p[0] = (char)(p[0] - 'a' + 'A');
#endif
}

void package_set_importer_dir(const char* file_path) {
    importer_dir[0] = '\0';
    if (!file_path || !file_path[0]) return;

    size_t len = strlen(file_path);
    if (len >= (size_t)MAX_PATH_LEN) return;
    memcpy(importer_dir, file_path, len + 1);

    /* 统一分隔符 + 盘符大小写，再截到最后一个分隔符（保留它） */
    normalize_path_seps_and_drive(importer_dir);
#ifdef _WIN32
    char* last = strrchr(importer_dir, '\\');
#else
    char* last = strrchr(importer_dir, '/');
#endif
    if (last) *(last + 1) = '\0';
    else importer_dir[0] = '\0';   /* 纯文件名（没有目录部分）⇒ 无"所在目录"可言 */
}

int package_search_path_add(const char* path) {
    if (!path || !path[0]) return -1;

    size_t len = strlen(path);
    if (len >= MAX_PATH_LEN) len = MAX_PATH_LEN - 1;

    char normalized[MAX_PATH_LEN];
    memcpy(normalized, path, len);
    normalized[len] = '\0';
    normalize_path_seps_and_drive(normalized);

    /* 去重：内置目录与缓存目录经常重叠，重复登记只会拖慢查找 */
    for (int i = 0; i < search_path_count; i++) {
        if (strcmp(search_paths[i], normalized) == 0) return 0;
    }

    if (search_path_count >= SEARCH_PATH_HARD_CAP) {
        fprintf(stderr, "[warn] 模块搜索路径超过硬上限（%d），忽略：%s\n",
                SEARCH_PATH_HARD_CAP, normalized);
        return -1;
    }

    if (search_path_count == search_path_cap) {
        int newcap = search_path_cap > 0 ? search_path_cap * 2 : 16;
        char (*grown)[MAX_PATH_LEN] =
            (char(*)[MAX_PATH_LEN])realloc(search_paths, (size_t)newcap * MAX_PATH_LEN);
        if (!grown) {
            fprintf(stderr, "[warn] 模块搜索路径扩容失败（%d -> %d）：%s\n",
                    search_path_cap, newcap, normalized);
            return -1;
        }
        search_paths = grown;
        search_path_cap = newcap;
    }

    memcpy(search_paths[search_path_count], normalized, strlen(normalized) + 1);
    search_path_count++;
    return 0;
}

void package_search_path_clear(void) {
    search_path_count = 0;
    importer_dir[0] = '\0';   /* 新的一轮编译：别把上一轮的导入方留下来 */
}

int package_search_path_count(void) {
    return search_path_count;
}

const char* package_search_path_get(int index) {
    if (index < 0 || index >= search_path_count) return NULL;
    return search_paths[index];
}

/* ============================================================================
 * 项目根目录查找
 * ============================================================================ */

/**
 * 检查文件是否存在
 */
static int file_exists_internal(const char* path) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    if (wlen <= 0) return 0;
    wchar_t* wpath = (wchar_t*)malloc(wlen * sizeof(wchar_t));
    if (!wpath) return 0;
    MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, wlen);
    DWORD attr = GetFileAttributesW(wpath);
    free(wpath);
    return (attr != INVALID_FILE_ATTRIBUTES);
#else
    FILE* fp = fopen(path, "r");
    if (fp) {
        fclose(fp);
        return 1;
    }
    return 0;
#endif
}

char* package_find_project_root(const char* source_file) {
    if (!source_file || source_file[0] == '\0') return NULL;

    char current[MAX_PATH_LEN];
    strncpy(current, source_file, MAX_PATH_LEN - 1);
    current[MAX_PATH_LEN - 1] = '\0';

#ifdef _WIN32
    for (int i = 0; current[i]; i++)
        if (current[i] == '/') current[i] = '\\';
    const char sep = '\\';
#else
    const char sep = '/';
#endif

    /* 从文件目录开始向上查找 leno.toml */
    char* last_sep = strrchr(current, sep);
    if (last_sep) *last_sep = '\0';  /* 去掉文件名 */

    /* 防止无限循环：最多向上查找 32 层 */
    for (int depth = 0; depth < 32; depth++) {
        char toml_path[MAX_PATH_LEN];
        /* 确保不会超出缓冲区: current + sep + "leno.toml" */
        size_t clen = strlen(current);
        if (clen + 10 >= (size_t)MAX_PATH_LEN) return NULL;
        snprintf(toml_path, sizeof(toml_path), "%s%cleno.toml", current, sep);

        if (file_exists_internal(toml_path)) {
            /* 找到了，返回项目根目录（带结尾分隔符） */
            char* result = (char*)malloc(strlen(current) + 2);
            if (result) {
                strcpy(result, current);
                size_t rlen = strlen(result);
                result[rlen] = sep;
                result[rlen + 1] = '\0';
            }
            return result;
        }

        /* 向上一层 */
        last_sep = strrchr(current, sep);
        if (!last_sep) break;
        *last_sep = '\0';
    }

    return NULL;
}

/* ============================================================================
 * 模块文件查找
 * ============================================================================ */

int package_resolve_module_file(const char* module_name, char* out_path, int out_len) {
    if (!module_name || !out_path || out_len <= 0) return -1;

    char candidate[MAX_PATH_LEN];

    /* i = -1 是"虚拟第 0 条"：**导入方自己的目录**（T19 选项 2）。它不占搜索路径名额、
     * 也不进撞名扫描的路径列表 —— 语义只是"包内 import 先看自己的 sibling"。 */
    for (int i = -1; i < search_path_count; i++) {
        const char* dir = (i < 0) ? importer_dir : search_paths[i];
        if (!dir || !dir[0]) continue;
        size_t plen = strlen(dir);
        size_t mlen = strlen(module_name);
        if (plen + mlen + 6 >= (size_t)MAX_PATH_LEN) continue;
        // 写法里已经带 .leno 时**不再追加**（否则 "SDL3.leno" 会被找成 "SDL3.leno.leno" ✗）。
        // 这是给「裸文件名 + .leno」兜底用的：import "SDL3.leno" 也应能在模块目录里找到 ✓
        const char* suffix = ".leno";
        if (mlen >= 5 && strcmp(module_name + mlen - 5, ".leno") == 0) suffix = "";
        snprintf(candidate, sizeof(candidate), "%.*s%.*s%s",
                 (int)plen, dir, (int)mlen, module_name, suffix);

        if (file_exists_internal(candidate)) {
            strncpy(out_path, candidate, out_len - 1);
            out_path[out_len - 1] = '\0';
            return 1;
        }
    }

    return -1;
}

/* ============================================================================
 * "什么算包名写法" —— 唯一实现（S9 收敛）
 * ----------------------------------------------------------------------------
 * 规则：写法里**不含 ".leno"** 才按包名处理（在各搜索路径下找 <写法>.leno）；
 *       含 ".leno" 的一律返回 -1（那是文件路径写法，交给调用方按相对/绝对路径解析）。
 *
 * 为什么需要这个包装：这条"包名 vs 文件路径"的判断此前在**多处各写一遍**
 * （parser_module.c 两处、module_symbol_table 的 resolve_module_full_path 一处；
 * 加载器 load_module_file 只做"相对路径拼当前目录 + normalize"，不做包搜索）。
 * 任一处漏改或写歪，就是"同一个 import 在不同阶段解析到不同文件"——S9 那类
 * 静默降级（裸名导入时跨模块字段类型变 any）正是这么来的。现在两边都只调这里。
 * ============================================================================ */
int package_resolve_import_spec(const char* spec, char* out_path, int out_len) {
    if (!spec || !out_path || out_len <= 0) return -1;

    /* ★ 2026-11-18：**内置模块名优先**，裸名不许被同名 .leno 抢走。
     *   症状（实测，Android 示例目录里放了一个测试文件 ffi.leno）：
     *     `import ffi` 先在本目录命中 ./ffi.leno ⇒ 这个 "ffi" 变成那个脚本模块，
     *     于是 `ffi.load(...)` 编译成「取成员 + 调用」的通用路径，运行期在**那一行**
     *     报「函数未定义」—— 位置与真实原因（内置模块被同名文件替换）毫无关系 ✗，
     *     而且桌面/设备表现一致、只跟目录里有没有那个文件有关，排查代价极高 ✗
     *   判据与 `import … as 内置名` 的禁用规则同一口径（native_is_builtin_module），
     *   即内置模块名是**保留名**；要用本地同名文件必须写带扩展名的
     *   `import "ffi.leno"`（含 ".leno" ⇒ 走下面的文件路径规则 ✓）。
     *   提示由调用方（parser_module.c）报出被忽略的具体文件 —— 这里只做判定，
     *   免得解析器的每个调用点各写一份规则（S9 那类静默分叉就是这么来的）。 */
    if (strchr(spec, '/') == NULL && strchr(spec, '\\') == NULL &&
        strstr(spec, ".leno") == NULL && native_is_builtin_module(spec)) {
        return -1;
    }

    if (strstr(spec, ".leno") != NULL) {
        /* 含 ".leno" 的写法按「文件路径」处理 ⇒ 带路径的一律交回调用方（相对/绝对解析）。
         * 但**裸文件名**（不含路径分隔符）要再搜一遍模块搜索路径 ✓：
         *   import "SDL3.leno" 与 import "SDL3" 指向同一份文件，此前前者被判成
         *   <当前文件目录>/SDL3.leno ⇒ 找不到 ⇒ 报「找不到模块文件」，
         *   而后者（裸名走搜索路径）却正常 ⇒ 同一文件两种写法语义不同、互不兜底 ✗
         *   ⚠ 这一点必须收在这里：解析器（parser_module.c）与扫描器
         *     （module_symbol_table 的 resolve_module_full_path）**共用这一处**，
         *     否则又会出现"同一 import 在不同阶段解析到不同文件"（S9 那类静默降级 ✗）
         * 带路径的写法（../lib/x.leno、绝对路径）行为完全不变 ✓ */
        if (strchr(spec, '/') != NULL || strchr(spec, '\\') != NULL) return -1;
        return package_resolve_module_file(spec, out_path, out_len);
    }
    return package_resolve_module_file(spec, out_path, out_len);
}
