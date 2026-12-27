#ifndef LENO_PACKAGE_H
#define LENO_PACKAGE_H

#include <stdint.h>
#include <stddef.h>   /* size_t */

/* ============================================================================
 * 平台标识
 * ============================================================================ */
typedef enum {
    PLATFORM_WINDOWS_X64,
    PLATFORM_WINDOWS_X86,
    PLATFORM_LINUX_X64,
    PLATFORM_LINUX_ARM64,
    PLATFORM_MACOS_X64,
    PLATFORM_MACOS_ARM64,
    PLATFORM_UNKNOWN
} PlatformType;

/* ============================================================================
 * 依赖版本约束
 * ============================================================================ */
typedef enum {
    VER_EXACT,     /* =1.2.3  */
    VER_COMPAT,    /*  ~1.2.3 → >=1.2.3 <1.3.0 */
    VER_RANGE,     /* >=1.0 <2.0 */
    VER_GTE,       /* >=1.2.3  */
    VER_ANY,       /* *  */
    VER_INVALID    /* 无法解析的约束（如 `^1.2` / 拼写错误）——
                      必须显式报错，绝不能退化成 0.0.0 参与比较 ✗ */
} VersionConstraint;

/* 语义化版本 */
typedef struct {
    int major;
    int minor;
    int patch;
    char* prerelease;  /* -alpha, -beta.1, NULL */
    char* build;       /* +build001, NULL */
} SemVer;

/* 版本约束条目 */
typedef struct {
    VersionConstraint type;
    SemVer version;        /* 用于 EXACT, COMPAT, GTE */
    SemVer version_upper;  /* 用于 RANGE 的上界 */
    int version_upper_inclusive;  /* RANGE 的上界是否含端点（`<=x` 为 1，`<x` 为 0）——
                                     原来不区分 ⇒ `<=1.2.0` 被当成 `<1.2.0` 静默算错 ✗ */
} VersionReq;

/* ============================================================================
 * 原生库映射
 * ============================================================================ */
typedef struct {
    char* lib_name;      /* 别名: "sqlite3" */
    char* win_path;      /* native/sqlite3.dll */
    char* linux_path;    /* native/libsqlite3.so */
    char* mac_path;      /* native/libsqlite3.dylib */
    /* optional = true：**默认不随打包分发**，只有应用的 resource.toml 在
     * `[pack] native = ["<别名>", ...]` 里点名时才带（2026-10-21）。
     * 用途：模块提供"可选能力"的原生依赖（如 LenoSDL3 的 libwebp —— 不用 WebP 的应用
     * 不该为它多背 500KB）。声明粒度是**包**，所以只能由模块自己标、应用决定启用。 */
    int optional;
} NativeLib;

/* ============================================================================
 * 包配置（对应 leno.toml）
 * ============================================================================ */
#define MAX_DEPENDENCIES 64
#define MAX_NATIVE_LIBS  32
#define MAX_PACK_RESOURCES 32

typedef struct {
    /* [package] */
    char* name;
    char* version;        /* 原始字符串 "1.2.0" */
    char* description;
    char* authors;
    char* license;
    char* leno_version;   /* 要求的 Leno 编译器版本 */

    /* [dependencies] */
    int dep_count;
    struct {
        char* name;
        char* version_str;  /* 原始版本约束字符串 */
        VersionReq req;     /* 解析后的约束 */
        char* source;       /* git 源 URL（如 gitee:user/repo） */
    } dependencies[MAX_DEPENDENCIES];

    /* [dev-dependencies] */
    int dev_dep_count;
    struct {
        char* name;
        char* version_str;
        VersionReq req;
        char* source;       /* git 源 URL */
    } dev_dependencies[MAX_DEPENDENCIES];

    /* [requires] —— 对**运行时模块包**的版本要求（不是可安装依赖）
     *   由 LenoLang 发行包 / 全局缓存提供（如 LenoSDL3、LenoHTTP）；
     *   只在 import 解析到该包的模块时校验，不参与包安装（lenopm）✓ */
    int require_count;
    struct {
        char* name;
        char* version_str;
        VersionReq req;
    } requires[MAX_DEPENDENCIES];

    /* [native-libs] */
    int native_count;
    NativeLib native_libs[MAX_NATIVE_LIBS];

    /* [modules] */
    char* module_root;    /* 自定义模块加载根目录 */

    /* 元数据 */
    char* file_path;      /* leno.toml 的完整路径 */
} PackageConfig;

/* ============================================================================
 * 打包资源配置（对应 resource.toml，与 leno.toml 同在包根）
 * ============================================================================ */
typedef struct {
    /* [pack] */
    int onefile;                          /* onefile = true → -p 默认单文件模式 */
    int resource_count;
    char* resources[MAX_PACK_RESOURCES];  /* 资源通配模式，语法见 package_install.c */
    /* native = ["libwebp", ...]：启用**模块声明的 optional 原生库**（按别名点名）。
     * 不写 ⇒ optional 库一律不带（默认最小体积）。2026-10-21 加。 */
    int native_count;
    char* native[MAX_PACK_RESOURCES];
    char* icon;                           /* icon = "app.ico" → 打包产物换成这个图标
                                           * （相对包根；绝对路径也认）。NULL = 用 VM 自带图标。 */
    char* app_id;                         /* app_id = "LenoMusic" → Linux 桌面入口身份（2026-12-27）。
                                           * 生成的 .desktop 文件名/Name/Icon/StartupWMClass 都用它；
                                           * 必须与应用代码 SDL3.setAppId() 的值一致（打包器看不到代码，
                                           * 一致性由应用保证 ✓）。未声明 ⇒ 回落二进制名（= SDL 默认
                                           * app_id，旧行为不变 ✓）。 */

    /* 元数据 */
    char* file_path;      /* resource.toml 的完整路径 */
} PackConfig;

/* ============================================================================
 * 平台检测
 * ============================================================================ */

/** 返回当前平台类型 */
PlatformType package_get_platform(void);

/** 返回平台名称字符串 */
const char* package_platform_name(PlatformType platform);

/** 返回平台原生库后缀 */
const char* package_platform_dylib_ext(void);

/* ============================================================================
 * ★ 2026-12-26：交叉打包目标平台抽象（`leno -p --pack-target=<平台>`）
 * ----------------------------------------------------------------------------
 * 打包本质上只是「把目标平台的 VM 基底 + 资源段 + 字节码按固定格式追加到文件尾」，
 * 与宿主平台无关。这里把「目标平台」从「编译期宿主平台」里拆出来：
 *   · Windows / Linux 现在即可互打（只要编译器旁有目标 VM 文件）；
 *   · macOS 等其它平台**预留同一套接口**：提供对应 VM 文件名即可接入，不用再改调用点。
 * ============================================================================ */

/** 解析打包目标描述：windows / linux / macos，可带 -x64 / -arm64（默认 x64）。
 *  返回 0 成功，-1 不认识的写法。 */
int package_parse_platform(const char* spec, PlatformType* out);
/** 平台在 leno.toml [native-libs] 中的键："win" / "linux" / "mac"；未知返回 NULL */
const char* package_platform_lib_key(PlatformType platform);
/** 平台 OS 家族名："windows" / "linux" / "macos"；未知返回 "" */
const char* package_platform_os_name(PlatformType platform);
/** 打包产物扩展名：Windows=".exe"，其它=""（Linux/macOS 可执行文件无扩展名） */
const char* package_pack_target_ext(PlatformType platform);
/** 目标是否是 Windows（PE 图标替换等 Windows 专属步骤用） */
int package_platform_is_windows(PlatformType platform);

/* ============================================================================
 * TOML 解析
 * ============================================================================ */

/** 解析 leno.toml 文件 */
PackageConfig* package_config_parse(const char* file_path);

/** 释放包配置 */
void package_config_free(PackageConfig* config);

/**
 * 解析打包资源配置文件 resource.toml（与 leno.toml 同在包根，可选）。
 * 目前识别 [pack] 段（onefile / resources）；后续打包相关的配置
 * （如图标 icon 等）也放这个文件。
 * 文件不存在 ⇒ 返回 NULL（不算错误，单文件打包全靠 --onefile 也能用）。
 */
PackConfig* package_pack_config_parse(const char* file_path);

/** 释放打包资源配置 */
void package_pack_config_free(PackConfig* config);

/** 解析语义化版本字符串 */
int semver_parse(const char* str, SemVer* out);

/** 解析版本约束字符串 */
int version_req_parse(const char* str, VersionReq* out);

/** 检查版本是否满足约束 */
int version_satisfies(SemVer* version, VersionReq* req);

/* ============================================================================
 * [requires]：运行时模块版本要求
 * ----------------------------------------------------------------------------
 * 与 [dependencies] 的区别：后者是可安装的 git 包；这边的包由运行时
 * （leno_module/ 或全局缓存）提供，只做版本校验、不触发安装 ✓
 * ============================================================================ */

/** 设置当前项目的运行时模块要求（cfg 为 NULL = 清空）。拷贝条目，调用方可随后 free cfg。 */
void package_requirements_set(PackageConfig* cfg);

// ★ 2026-11-18：记下**项目自己那份 leno.toml** 的路径（main 启动时调一次）。
//   用途：`[requires]` 的版本校验要能认出"这个被 import 的模块其实就是项目自己"——
//   项目名与模块包同名时（LenoMusic 项目 vs LenoMusic 模块）否则会拿项目自己的版本
//   去比模块的要求 ⇒ 误报版本不满足（实测项目永远编不过）。
void package_set_self_toml(const char* toml_path);

/** 清空当前项目的运行时模块要求 */
void package_requirements_clear(void);

/**
 * 校验一个已解析到的模块文件所属包的版本是否满足当前项目 [requires]。
 * 从 resolved_path 向上找最近的 leno.toml，取其 [package] name/version；
 * 名称未被要求 ⇒ 通过；版本缺失/不满足 ⇒ 返回 0 并写 out_msg。
 * @return 1 通过/无需校验；0 不满足（out_msg 为完整错误文案）
 */
int package_check_module_version(const char* resolved_path, char* out_msg, int out_len);

/* 项目自己在 leno.toml 里声明的最低编译器版本（[package] leno_version）。
 * 返回 1 = 通过（含未声明 / 没有 leno.toml），0 = 不满足（out_msg 已填好可执行的提示）。
 * ★ 2026-11-17（F5）：此前该字段只解析不校验 ⇒ 旧编译器编新代码时报"已修掉的假错"。 */
int package_check_leno_version(const char* source_file, const char* current_version,
                               char* out_msg, int out_len);

/* ============================================================================
 * init 命令
 * ============================================================================ */

/** 在当前目录创建 leno.toml + 项目骨架 */
int package_init(const char* dir_path, const char* package_name);

/* ============================================================================
 * 锁文件
 * ============================================================================ */

#define MAX_LOCK_PACKAGES 256

typedef struct {
    char* name;
    SemVer version;
    char* source;     /* git URL */
    char* commit;     /* git commit hash */
    char* sha256;     /* 校验和 */
} LockEntry;

typedef struct {
    char* leno_version;
    int package_count;
    LockEntry packages[MAX_LOCK_PACKAGES];
} PkgLockFile;

/** 解析 leno.lock */
PkgLockFile* lockfile_parse(const char* file_path);

/** 写入 leno.lock */
int lockfile_write(const char* file_path, PkgLockFile* lock);

/** 释放锁文件 */
void lockfile_free(PkgLockFile* lock);

/* ============================================================================
 * 模块搜索路径
 * ============================================================================ */

/* 2026-12-03：搜索路径存储改为**动态扩容**（见 package_resolve.c），不再有固定条数上限。
 *   固定 32 条时，内置模块到 31 个就触顶，新建包会被静默丢弃（症状像"模块没装"）。
 *   这里保留一个仅作参考的软上限常量，实际逻辑用 SEARCH_PATH_HARD_CAP = 4096。 */
#define MAX_SEARCH_PATHS 4096

/**
 * 根据源文件路径向上查找 leno.toml，返回项目根目录的绝对路径。
 * 返回的字符串由调用者 free()。
 * @param source_file  当前编译的 .leno 文件绝对路径
 * @return 项目根目录（含结尾分隔符），未找到则返回 NULL
 */
char* package_find_project_root(const char* source_file);

/**
 * 向搜索路径列表尾部追加一个路径。
 * @return 0 成功，-1 路径列表已满
 */
int package_search_path_add(const char* path);

/* T19 选项 2：声明"当前导入方文件" —— 裸文件名 import 会**先**在它的所在目录里找，命中即用
 * （包内互相 import 天然取同目录 sibling，不再被字母序靠前的同名副本顶掉，见 package_resolve.c）。
 * 传 NULL 或从不调用 ⇒ 维持旧行为（只按搜索路径顺序）。
 * 两个调用点：parser_module.c（解析器）、sym_table_entry.inc（扫描器/符号表），
 * 都在"解析 import"那一刻传当前文件 —— 此时错误系统的"当前文件名"就是导入方
 * （module_loader 加载模块时存/还原文件名，已确证）。 */
void package_set_importer_dir(const char* file_path);

/** 清空所有搜索路径 */
void package_search_path_clear(void);

/** 获取当前搜索路径数量 */
int package_search_path_count(void);

/** 获取第 i 条搜索路径 */
const char* package_search_path_get(int index);

/**
 * 在搜索路径中查找模块文件。
 * 尝试在每个搜索路径下查找 <module_name>.leno
 * @param module_name  模块名（如 "test_pkg"）
 * @param out_path     输出缓冲区，成功时写入找到的完整路径（相对或绝对均可）
 * @param out_len      输出缓冲区大小
 * @return 1 找到，-1 未找到
 */
/* ============================================================================
 * T19：裸文件名 import 的"撞名"扫描（歧义诊断）
 * ----------------------------------------------------------------------------
 * `import "x.leno"`（裸文件名）由 package_resolve_module_file 顺序扫搜索路径、**首个命中即返回**；
 * 两个包各提供一份同名文件时**静默选错**，而且报错点离病因很远（表现为"模块 'x' 中没有方法 y"）。
 * 本函数在编译/分析开始前扫一遍全部搜索路径：同一个裸名在**多处**命中、且内容**不相同**
 * ⇒ 通过回调逐条上报。**只报"内容不同"**：内容一致的陈旧副本本身无害，一旦有人只更新其中
 * 一份就会漂移 —— 那正是要拦住的时刻（LenoHack/LenoWin32 那次就是给后者加了 export、前者还是旧的）。
 * 回调：ctx 透传；name 是裸名（不含 .leno）；winner 是**实际生效**那份（搜索路径靠前者）；
 * shadowed 是被遮蔽那份。返回上报条数（0 = 无歧义）。
 * **包层不依赖诊断系统** ⇒ 用回调把"怎么报"交给调用方（编译器报 warning、LSP 报 diagnostic）。
 * ============================================================================ */
typedef void (*PackageShadowFn)(void* ctx, const char* name, const char* winner, const char* shadowed);
int package_scan_shadowed_modules(PackageShadowFn fn, void* ctx);

int package_resolve_module_file(const char* module_name, char* out_path, int out_len);

/**
 * 把 import 的**写法**解析为搜索路径中的文件 —— "什么算包名写法"的**唯一实现**。
 *
 * 规则：
 *   ① 写法**不含 ".leno"** ⇒ 按包名处理：在各搜索路径下找 <写法>.leno；
 *   ② 写法含 ".leno" 且**是裸文件名**（无 / 与 \）⇒ 同样搜一遍各搜索路径（找 <写法>）；
 *      —— 否则 import "SDL3.leno" 会被判成相对路径而找不到，`import "SDL3"` 却能找到，
 *         同一份文件两种写法语义不同、互不兜底；
 *   ③ 写法含 ".leno" 且**带路径**（../lib/x.leno、绝对路径）⇒ 返回 -1，
 *      交给调用方按相对/绝对路径解析（行为与历史一致）。
 *
 * 调用方：`parser/parser_module.c`（把 AST 里的模块名换成真路径）、
 *         `module_symbol_table/inc/sym_table_entry.inc`（扫描器解析 import 依赖）。
 * 加载器 `load_module_file` 不做包搜索（它拿到的是已解析的路径，只拼当前目录 + normalize）。
 *
 * @param spec       import 语句里的原始写法（如 "SDL3" / "lib/m.leno" / 绝对路径）
 * @param out_path   成功时写入找到的完整路径
 * @param out_len    out_path 大小
 * @return 1 找到；-1 未找到或不是包名写法
 */
int package_resolve_import_spec(const char* spec, char* out_path, int out_len);

/* ============================================================================
 * 全局包缓存
 * ============================================================================ */

/**
 * 获取全局包缓存目录。
 * Windows: %USERPROFILE%\.leno\pkgs\
 * 其他:    ~/.leno/pkgs/
 * 返回静态缓冲区，不需要释放。
 */
const char* package_cache_dir(void);

/**
 * 将缓存目录（及其下各包的 lib/ 子目录）添加到模块搜索路径。
 * 这样 import "包名" 就能直接在缓存中查找。
 */
void package_cache_add_to_search_paths(void);

/**
 * 将内置模块目录（exe_dir/leno_module/<包名>/lib/）添加到模块搜索路径。
 * 结构与全局缓存一致，便于随 exe 分发内置包模块（如 LenoSDL3）。
 * 使用 GetModuleFileName / readlink 获取当前进程 exe 所在目录。
 */
void package_builtin_add_to_search_paths(void);

/**
 * 将指定目录下的 leno_module/<包名>/lib/ 添加到模块搜索路径。
 * 用于 LSP 等场景：LSP 进程与 leno.exe 不在同一目录，
 * 需要通过 leno.exe 的路径来定位内置模块。
 * @param leno_exe_path  leno.exe 的完整路径或其所在目录
 */
void package_builtin_add_to_search_paths_from(const char* leno_exe_path);

/* ============================================================================
 * 包安装（2026-12-20 起已迁到独立项目 lenopm，Leno 实现、注册表式）
 * ----------------------------------------------------------------------------
 * 旧的 package_install_from_dir / package_install_deps / package_install_from_git /
 * package_parse_git_source（Git 仓库 + 本地目录复制）已删除；C 层不再负责下载
 * 或写入 ~/.leno/pkgs，只保留缓存目录搜索路径登记（package_cache_dir 等）。
 * ============================================================================ */

/* ============================================================================
 * 打包（-p）：原生库收集与复制
 * ============================================================================
 * leno.toml 的 [native-libs.<名>]（win/linux/mac 三键）在打包侧的**唯一消费者**。
 * 清单来自"本次编译**实际加载过**的模块所属包"，不是让应用手抄一遍：
 * 原生库是包的属性（LenoSDL3 带 SDL3.dll/SDL3_image.dll/SDL3_ttf.dll），
 * 手抄必漏。应用自己的 leno.toml 同样在枚举范围内，可用来声明零散第三方库。
 */

/* 收集结果里的一条原生库 */
typedef struct {
    char* src_path;   /* 源文件绝对路径 */
    char* file_name;  /* 落到输出目录里的文件名 */
    char* from_pkg;   /* 声明方（包名；应用自身声明的记为 "<应用>"） */
} PackLib;

/**
 * 按当前平台收集需要随 exe 分发的原生库。
 * 平台键：Windows→win、Linux→linux、macOS→mac；某包未声明该平台则跳过。
 * 同目标文件名的库只保留第一个（同名视为同一个库）。
 * 声明的精确路径不存在、或通配匹配不到任何文件 ⇒ 视为打包错误，返回 -1。
 *
 * **optional 处理（2026-10-21）**：声明为 `optional = true` 的库默认**跳过**；
 *   只有别名出现在 `want_native` 里才收集。`want_native` 来自应用 resource.toml 的
 *   `[pack] native = [...]`。点了名但没有任何模块提供 ⇒ 报错（拼写错误要能发现）。
 *
 * @param entry_file  入口 .leno 的**绝对路径**（用于定位应用自身的包根）
 * @param target      打包目标平台（决定取 [native-libs] 的 win/linux/mac 键；
 *                    交叉打包时与宿主不同，不传宿主）
 * @param want_native 应用要启用的 optional 库别名数组（可为 NULL）
 * @param want_count  want_native 的条数
 * @param out         成功时写回收集结果数组（需用 package_pack_libs_free 释放）
 * @param out_count   结果条数
 * @return 0 成功；-1 有声明落空（错误已打印到 stderr）
 */
int package_collect_pack_libs(const char* entry_file, PlatformType target,
                              const char** want_native, int want_count,
                              PackLib** out, int* out_count);

/** 释放 package_collect_pack_libs 返回的结果 */
void package_pack_libs_free(PackLib* libs, int count);

/* --- 单文件打包（-p --onefile）：内嵌资源收集 --- */

/* 内嵌资源的一条：rel_path 决定解包到 exe 目录时还原成什么路径 */
typedef struct {
    char* src_path;   /* 源文件绝对路径 */
    char* rel_path;   /* 相对包根的路径（'/' 分隔，保持目录结构） */
} PackRes;

/**
 * 按 resource.toml [pack] resources 的通配模式（相对包根）收集要内嵌的资源文件。
 * 模式语法：段内 `*` = 任意长、`?` = 单字符；单独一段写两个星号 = 跨任意层目录。
 * 例："images" 目录递归全部（images 加两个星号）、"fonts" 目录下的 ttf（fonts
 * 加单星号加 .ttf）。
 * 自动跳过 .lenocache/ dist/ 等产物与隐藏目录。
 * 模式匹配不到任何文件 ⇒ 打印警告并跳过该模式（资源缺失不该拦住打包）。
 *
 * @param entry_file  入口 .leno 的绝对路径（用于定位包根；无 leno.toml 时退回其所在目录）
 * @param out         成功时写回收集结果（用 package_pack_res_free 释放）
 * @param out_count   结果条数
 * @return 0 成功；-1 参数错误
 */
int package_collect_pack_resources(const char* entry_file, PackRes** out, int* out_count);

/** 释放 package_collect_pack_resources 返回的结果 */
void package_pack_res_free(PackRes* res, int count);

/* --- 打包：把产物的应用图标换成应用指定的 .ico（resource.toml [pack] icon） --- */

/**
 * 把 exe_img（一个**完整的 PE 映像**）里的应用图标换成 ico_path 指定的图标。
 *
 * ⚠ 传的是"完整 PE 映像"，不是最终产物路径：最终 exe 尾部还挂着资源段与 lenb，
 *   而 EndUpdateResource 会按 PE 结构重写整个文件 ⇒ 会丢掉尾部数据。调用方必须在
 *   **prepend 之前**、拿干净的 VM 映像来调本函数。
 *
 * @param exe_img   完整 PE 映像字节
 * @param exe_size  字节数
 * @param ico_path  .ico 路径（UTF-8，中文路径安全）；相对路径由调用方先解析成绝对
 * @param out       成功时写回**新分配**的映像（调用方 free；失败时保持 NULL）
 * @param out_size  新映像字节数
 * @param err       失败原因（可传 NULL）
 * @return 0 成功；-1 失败；-2 本平台不支持（非 Windows，调用方提示后忽略）
 */
int package_icon_replace(const unsigned char* exe_img, size_t exe_size,
                         const char* ico_path,
                         unsigned char** out, size_t* out_size,
                         char* err, size_t err_size);

/**
 * 复制单个文件（Windows 走 CopyFileW，UTF-8/中文路径安全）。目标已存在则覆盖。
 * @return 0 成功，-1 失败
 */
int package_copy_file(const char* src, const char* dst);

#endif /* LENO_PACKAGE_H */
