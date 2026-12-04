/* parser AST → 模块符号表（compiler-only）
 *
 * 见 include/module_ast_exports.h 的说明：导出名提供者 + AST 符号填充器。
 * 本文件刻意**不**参与 sources_core.txt —— VM-only 构建里没有 parser ✓
 */
#include "include/lenolang.h"
#include "include/leno_ast.h"
#include "include/leno_parser.h"
#include "include/module_symbol_table.h"       // module_symbol_table_get_shared / _export_names
#include "include/module_loader.h"             // module_set_export_names_provider / MAX_EXPORT_NAME_LEN
#include "include/module_ast_exports.h"
#include "include/leno_serialize.h"            // serialize_source_hash：导出名缓存的失效判据 ✓
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// 符号表侧的源码读取器（定义在 module_symbol_table 内，非 static ⇒ 直接复用）：
//   复用它而不是自己 fopen —— 它已处理 UTF-8/中文路径与 BOM ✓
extern char* read_module_file(const char* file_path, const char* current_file);

// ============================================================================
// 「当前文件」上下文：解析**被扫描模块**的源码时必须切成它自己
// ----------------------------------------------------------------------------
// 为什么必须（2026-10-03 实测的假循环依赖）：
//   parser_module.c 用 error_get_filename() 当**裸文件名 import 的"导入方目录"提示**
//   （T19 选项 2：`import "x.leno"` 先查导入方自己的目录）⇒ 本文件里 parser_parse()
//   解析的若是"别人的源码"，而 error_get_filename() 还停在外层编译单元上，包内
//   `import "x.leno"` 就会被解析到**外层目录里的同名文件**上 ✗
//   实测现场：examples/应用示例/app_demo.leno 编译时扫 lib/Music.leno 的符号表，
//     Music.leno 的 `import "music_player.leno"` 被解析成
//     examples/应用示例/music_player.leno（示例自己）⇒ 示例又 import "Music"
//     ⇒ 报**假**的"检测到循环依赖: Music.leno <- music_player.leno <- Music.leno"，
//     接着 Music 的符号表作废 ⇒ Sound 类型/方法全部报"未定义"（35 个错一连串）。
//   把同名示例文件挪到别的目录（或改名）就一切正常 ⇒ 与语言/库无关，纯编译器解析口径 bug。
// 报错归属也顺带修正：这两个 provider 里 parse 出的语法错此前会被记到**外层文件**名下。
// ============================================================================
typedef struct {
    char saved[BUFFER_SMALL];
    int has_saved;
} AstFileCtx;

static void ast_file_ctx_enter(const char* module_file, AstFileCtx* ctx) {
    if (!ctx) return;
    const char* cur = error_get_filename();
    ctx->has_saved = (cur && cur[0]) ? 1 : 0;
    if (ctx->has_saved) {
        strncpy(ctx->saved, cur, sizeof(ctx->saved) - 1);
        ctx->saved[sizeof(ctx->saved) - 1] = '\0';
    } else {
        ctx->saved[0] = '\0';
    }
    // module_file 为空时不动：宁可维持旧行为，也不要把上下文清成空串
    if (module_file && module_file[0]) error_set_filename(module_file);
}

static void ast_file_ctx_leave(const AstFileCtx* ctx) {
    if (!ctx) return;
    error_set_filename(ctx->has_saved ? ctx->saved : NULL);
}

// ============================================================================
// 内部：可增长的名字清单（空名/重名忽略 ⇒ 同一名字重复导出只算一次 ✓）
// ============================================================================

static void ast_exports_push(AstExportList* list, const char* name) {
    if (!list || !name || !name[0]) return;
    for (int i = 0; i < list->count; i++) {
        if (strcmp(list->names[i], name) == 0) return;
    }
    if (list->count >= list->capacity) {
        int new_cap = list->capacity == 0 ? 16 : list->capacity * 2;
        char** gn = (char**)realloc(list->names, sizeof(char*) * new_cap);
        if (!gn) return;                 // 内存不足：跳过该名字
        list->names = gn;
        list->capacity = new_cap;
    }
    char* s = strdup(name);
    if (!s) return;
    list->names[list->count++] = s;
}

// 单条声明 ⇒ 贡献哪些导出名。
//   ★ 口径 = **顶层 `export` 声明**贡献自己的名字；解构贡献**每个**名字 ✓
static void ast_exports_collect_decl(Ast* decl, AstExportList* out) {
    if (!decl) return;
    switch (decl->kind) {
        case AST_FUNC_DEF:
            ast_exports_push(out, decl->u.func.name);
            break;
        case AST_VAR_DECL:
            ast_exports_push(out, decl->u.var_decl.name);
            break;
        case AST_DESTRUCT_DECL:
            // export var[int,int,int](a,b,c) ⇒ 三个名字各自进表（不是整体一个 ✓）
            for (int i = 0; i < decl->u.destruct_decl.slot_count; i++) {
                ast_exports_push(out, decl->u.destruct_decl.names[i]);
            }
            break;
        case AST_STRUCT_DEF:
            ast_exports_push(out, decl->u.struct_def.name);
            break;
        case AST_FACE_DEF:
            ast_exports_push(out, decl->u.face_def.name);
            break;
        case AST_ENUM_DEF:
            ast_exports_push(out, decl->u.enum_def.name);
            break;
        case AST_CSTRUCT_DEF:
            ast_exports_push(out, decl->u.cstruct_def.name);
            break;
        case AST_ALIAS:
            ast_exports_push(out, decl->u.alias.name);
            break;
        case AST_CFUNC_DECL:
            ast_exports_push(out, decl->u.cfunc_decl.name);
            break;
        // ⚠ AST_CLIB_DEF 故意**不收**：`clib xxx { }` 不是"顶层 export 声明" ✓
        default:
            break;
    }
}

int module_ast_collect_exports(const char* src, AstExportList* out) {
    if (!out) return -1;
    out->names = NULL;
    out->count = 0;
    out->capacity = 0;
    if (!src) return -1;

    Parser parser;
    parser_init(&parser, src);
    if (parser_parse(&parser) < 0) {
        ast_free(parser.root);
        parser_free(&parser);
        return -1;      // 语法错误：两边都读不出，不参与比较
    }

    Ast* root = parser.root;
    if (root && root->kind == AST_BLOCK) {
        for (int i = 0; i < root->u.block.count; i++) {
            Ast* stmt = root->u.block.items[i];
            if (!stmt) continue;
            // "顶层 export" 在 AST 上就是 AST_EXPORT 包一层（与扫描链的顶层 export 闸门等价 ✓）
            if (stmt->kind == AST_EXPORT && stmt->u.export.decl) {
                ast_exports_collect_decl(stmt->u.export.decl, out);
            }
        }
    }

    ast_free(parser.root);   // 名字已 strdup 出来 ⇒ 先收集后释放才安全 ✓
    parser_free(&parser);
    return 0;
}

void module_ast_exports_free(AstExportList* list) {
    if (!list) return;
    if (list->names) {
        for (int i = 0; i < list->count; i++) free(list->names[i]);
        free(list->names);
    }
    list->names = NULL;
    list->count = 0;
    list->capacity = 0;
}

// ============================================================================
// 基于 parser AST 的导出名提供者（编译期由 main.c 注册）
// ============================================================================

// 缓存：路径 → 名字清单。
//   为什么必须有：`module_has_method` 在语义分析里会被**反复**调用，每次 parse 一遍模块
//   （几十 ms/次）⇒ 秒级开销，不可接受 ✗（扫描链侧本来就有等价的进程内记忆化 ✓）
//   键用 file_path 原样：调用点传的形式不同（相对/绝对）只会多缓存一份，不影响正确性 ✓
//
//   ★ 2026-10-14 修：**补内容哈希失效判据**（此前只按路径命中、**永不失效** ✗）。
//     为什么必须（实测根因）：本缓存对 CLI 无害 —— 一次性进程，同一轮编译内文件不可能变；
//     但 **LSP 是长驻进程** ⇒ 用户改了被 import 的模块（保存）之后，语义分析仍拿
//     **第一次读到的**那份导出名清单 ⇒ 波浪线不更新 ✗
//     （现场：`模块 'A' 中没有方法 'X'` —— X 明明刚加上 ✓，IDE 却一直报；
//       同一份代码用 CLI 编译就是对的 ⇒ 典型的"宿主进程内缓存漏了失效"✓）。
//     判据用**内容哈希**（`serialize_source_hash`：文本模式读入 + FNV-1a，与
//     `module_source_snapshot_now` 同族 ✓）而**不是** mtime/size：Windows 的 st_mtime
//     只到**秒** ⇒ 同一秒内改文件会漏 ✗（哈希没这个问题 ✓）。
#define AST_EXPORT_CACHE_MAX 512
typedef struct {
    char* key;
    char** names;
    int count;
    uint64_t src_hash;    // 写入这份清单时源文件的**内容哈希**（0 = 取不到 ⇒ 永不命中）
} AstExportCacheEntry;

static AstExportCacheEntry g_ast_export_cache[AST_EXPORT_CACHE_MAX];
static int g_ast_export_cache_count = 0;

// 按「路径 + 内容哈希」查缓存。哈希不符 ⇒ 判未命中，并**当场丢弃**旧条目
//   （它已无价值，留着只会继续占坑；丢弃后调用方会重新 parse 并写入新条目 ✓）
static const AstExportCacheEntry* ast_export_cache_lookup(const char* key, uint64_t src_hash) {
    if (src_hash == 0) return NULL;      // 哈希取不到 ⇒ 不信任缓存（fail-closed ✓）
    for (int i = 0; i < g_ast_export_cache_count; i++) {
        if (strcmp(g_ast_export_cache[i].key, key) != 0) continue;
        if (g_ast_export_cache[i].src_hash == src_hash) return &g_ast_export_cache[i];
        for (int k = 0; k < g_ast_export_cache[i].count; k++) free(g_ast_export_cache[i].names[k]);
        free(g_ast_export_cache[i].names);
        free(g_ast_export_cache[i].key);
        g_ast_export_cache[i] = g_ast_export_cache[g_ast_export_cache_count - 1];  // 末尾补洞
        g_ast_export_cache_count--;
        return NULL;
    }
    return NULL;
}

static void ast_export_cache_store(const char* key, char** names, int count, uint64_t src_hash) {
    if (!key || src_hash == 0) return;   // 哈希未知 ⇒ 不缓存（宁可不缓存，也不要永不过期的旧值 ✗）
    if (g_ast_export_cache_count >= AST_EXPORT_CACHE_MAX) return;   // 满了不再缓存（正确性不受影响 ✓）
    AstExportCacheEntry* e = &g_ast_export_cache[g_ast_export_cache_count];
    e->key = strdup(key);
    if (!e->key) return;
    e->names = (char**)malloc(sizeof(char*) * (count > 0 ? (size_t)count : 1));
    if (!e->names) {
        free(e->key);
        return;
    }
    for (int i = 0; i < count; i++) e->names[i] = strdup(names[i]);
    e->count = count;
    e->src_hash = src_hash;
    g_ast_export_cache_count++;
}

// ★ 2026-10-14 新增：清空导出名缓存（连同名字串一起释放）。
//   给**常驻宿主**（LSP）用 —— 与 `module_symbol_table_reset_memo()` **同一个调用时机**
//   （每次分析/编译前），让"编译期进程内缓存"在宿主侧有一个统一的收口 ✓
void module_ast_exports_cache_clear(void) {
    for (int i = 0; i < g_ast_export_cache_count; i++) {
        if (g_ast_export_cache[i].names) {
            for (int k = 0; k < g_ast_export_cache[i].count; k++) free(g_ast_export_cache[i].names[k]);
            free(g_ast_export_cache[i].names);
        }
        free(g_ast_export_cache[i].key);
        g_ast_export_cache[i].key = NULL;
        g_ast_export_cache[i].names = NULL;
        g_ast_export_cache[i].count = 0;
        g_ast_export_cache[i].src_hash = 0;
    }
    g_ast_export_cache_count = 0;
}

// 提供者：签名与 module_loader 的 copy_module_export_names 同形（固定二维缓冲 ✓）
//   返回 ≥0 = 名字数（可能是 0）；<0 = 本路径读不了/语法错 ⇒ 调用方**回退扫描链** ✓
static int ast_export_names_provider(const char* file_path, const char* current_file,
                                     char (*out)[MAX_EXPORT_NAME_LEN], int max_names) {
    if (!file_path || !out || max_names <= 0) return -1;

    // ⚠ 顺序（2026-10-14 调整）：**先读源码**再查缓存 —— 失效判据要用它的内容哈希。
    //   未命中时**直接用这份 src** 去 parse ⇒ 不重复读文件 ✓；
    //   命中时多付"读一次文件 + 一次 FNV"（微秒级），换掉"永不失效"完全值得 ✓
    char* src = read_module_file(file_path, current_file);
    if (!src) return -1;      // 读不了 ⇒ 回退（由回退路径按原样报错 ✓）
    uint64_t src_hash = serialize_source_hash(src, strlen(src));

    const AstExportCacheEntry* hit = ast_export_cache_lookup(file_path, src_hash);
    if (hit) {
        int n = hit->count < max_names ? hit->count : max_names;
        for (int i = 0; i < n; i++) {
            strncpy(out[i], hit->names[i], MAX_EXPORT_NAME_LEN - 1);
            out[i][MAX_EXPORT_NAME_LEN - 1] = '\0';
        }
        free(src);
        return n;
    }

    AstExportList list;
    // ⚠ 解析的是**这个模块**的源码 ⇒ 当前文件必须切成它（否则包内裸文件名 import 会被
    //   解析到外层目录的同名文件上，见 AstFileCtx 的说明）
    AstFileCtx ctx;
    ast_file_ctx_enter(file_path, &ctx);
    int ok = module_ast_collect_exports(src, &list);
    ast_file_ctx_leave(&ctx);
    free(src);
    if (ok != 0) {
        module_ast_exports_free(&list);
        return -1;            // 语法错 ⇒ 回退（编译本来就会在 parse 阶段报错 ✓）
    }

    // 诊断（可选）：`LENO_DEBUG_EXPORTS=1` 时打印"这条导出名是 AST 给的"。
    //   为什么要它：provider 与扫描链**刻意语义等价**（对拍 0 差异）⇒ 光看程序输出
    //   分不出走的是哪条路 ✗；这个开关让"迁移真的生效"这件事可被直接观测 ✓
    {
        static int ast_dbg = -1;
        if (ast_dbg < 0) {
            const char* e = getenv("LENO_DEBUG_EXPORTS");
            ast_dbg = (e && e[0] && e[0] != '0') ? 1 : 0;
        }
        if (ast_dbg) {
            fprintf(stderr, "[export-names] 走 parser AST: %s (%d 个导出名)\n", file_path, list.count);
        }
    }

    ast_export_cache_store(file_path, list.names, list.count, src_hash);
    int n = list.count < max_names ? list.count : max_names;
    for (int i = 0; i < n; i++) {
        strncpy(out[i], list.names[i], MAX_EXPORT_NAME_LEN - 1);
        out[i][MAX_EXPORT_NAME_LEN - 1] = '\0';
    }
    module_ast_exports_free(&list);
    return n;
}

void module_ast_exports_register(void) {
    const char* e = getenv("LENO_DEBUG_EXPORTS");
    if (e && e[0] && e[0] != '0') {
        fprintf(stderr, "[export-names] 已注册 AST 提供者\n");
    }
    module_set_export_names_provider(ast_export_names_provider);
}

// ============================================================================
// S10 迁移：AST 符号填充器 —— 逐类把扫描链的活接过来
// ============================================================================
// 为什么用"原地覆盖"而不是"重新建条目"：
//   扫描链的建表入口（add_func）是**追加**语义，重加会造出重复条目 ✗；
//   而 find_func 返回的是可写结构体指针 ⇒ 直接覆盖字段即可，零重复风险 ✓
// 本轮接管：**func**（顶层 `func`，含 `export` 包裹与本地非导出两种）。
// 覆盖字段只取 AST 侧**现成且更准**的：返回类型用 parser 解析好的 TypeInfo
//   （扫描链走的是自己那套"文本→类型"，那是第三份类型解析）；参数个数/默认值个数/
//   泛型参数个数/async 同样直接来自 AST ✓
// param_text：AST 里形参是"类型 + 名字"（不是文本），但**可据此重建**（见 ast_func_param_text）——
//   它的消费者是 LSP 的悬停/参数提示（原来判成"零消费者"漏掉了）⇒ 现在也由本文件补齐 ✓
// param_default_texts：仍由扫描链的文本形态承担（AST 侧是表达式）✓

// 前向声明：聚合类型修正（定义见下；func 的返回类型也要用它 ✓）
static void ast_fix_agg_kind(ModuleSymbolTable* table, TypeInfo* t);
// 前向声明：泛型形参名判定（定义见下；**func 的参数组**也要用它 ⇒ 必须先声明 ✓）
static const char* ast_type_param_name(Ast* sd, Ast* fn, TypeInfo* ti);
// 前向声明：字面量 → 值文本（定义见下；**func 的默认值**也要用它 ✓）
static char* ast_const_value_text(Ast* v);

// 前向声明：默认参数表达式 → 字面量文本（常量折叠；定义见下）
static char* ast_default_text(Ast* v);

// 别名展开：把 `export alias Color = int` 这类名字解析到**最底层**的 kind ✓
//   为什么必须有它（2026-10-01 实测）：parser 不认识别名（那是模块符号表的知识）⇒
//   对 `setColor(Color color)` 里的 `Color` 一律给 TYPE_STRUCT + struct_name="Color" ✗；
//   而扫描链是靠"use 传导别名进表 + 本地别名表"把 `Color` 解析成 int 的
//   （sym_table_import_alias.inc:139 / scan_pass2_init.inc:482 / scan_alias.inc:56）✓
//   少了它：跨模块调用报「setColor 第 1 个参数类型不匹配: 期望 struct Color, 实际 int」
//   —— plane_war 一次 23 个此类错误 ✓
// 非聚合 kind ⇒ 原样返回（只对"名字型"kind 才需要查别名）；depth 防别名环 ✓
static TypeKind ast_alias_unwrap(ModuleSymbolTable* table, TypeKind kind, const char* name, int depth) {
    if (!table || !name || depth > 8) return kind;
    if (kind != TYPE_STRUCT && kind != TYPE_FACE && kind != TYPE_CSTRUCT && kind != TYPE_CLIB) return kind;
    ModuleAliasSymbol* a = module_symbol_table_find_alias(table, name);
    if (!a || !a->type_info) return kind;
    return ast_alias_unwrap(table, a->type_info->kind, a->type_info->struct_name, depth + 1);
}

// 名字型类型的**完整解析副本**：别名**整体展开**（而不是只换 kind）+ 聚合 kind 修正 ✓
//   为什么不能只换 kind（2026-10-01 实测 test_alias_use_generic）：`alias SizeF = Dict[string, float]`
//   若只取 kind=TYPE_DICT，**键值类型就丢了** ⇒ 消费方 `ts.w` 取不到 float ⇒
//   「变量 'w' 声明类型与初始化值类型不匹配」✗。同理 `alias Node = TreeNode` 也要带出底层聚合名 ✓
//   返回的副本归调用方所有（需要 type_free / 交给会 type_copy 的 add_* ✓）
static TypeInfo* ast_resolved_copy(ModuleSymbolTable* table, TypeInfo* ti, int depth) {
    if (!ti) return NULL;
    if (ti->kind == TYPE_STRUCT && ti->struct_name && depth < 8) {
        ModuleAliasSymbol* a = module_symbol_table_find_alias(table, ti->struct_name);
        if (a && a->type_info) return ast_resolved_copy(table, a->type_info, depth + 1);
    }
    TypeInfo* cp = type_copy(ti);
    if (cp) ast_fix_agg_kind(table, cp);
    return cp;
}

// ast_resolved_copy 的**递归**版：Array / Dict / Ptr / Thread / func 的元素、键值、
//   参数、返回、泛型实参也逐个解析（别名展开 + 聚合 kind 修正）。
//   为什么必须递归（2026-12-02，M15 v51，两个实测误报）：
//     · `Array[EventHandler]`（`alias EventHandler = func(Event):bool`）—— 元素别名不展开
//       就变成 `Array[struct EventHandler]` ⇒ 合法调用被判「期望 Array[struct EventHandler],
//       实际 Array[func(struct Event):bool]」✗（test_arr_alias）
//     · `func(Widget, Ptr[u8], int, int):void` —— 函数类型的参数里 Widget 是 face，
//       AST 侧 parser 只给 TYPE_STRUCT ⇒ 不递归修正就与实参的 `func(face Widget, ...)`
//       永不相等 ✗（test_plane_war_headless / test_popup_capture / test_sdl_capture）
static TypeInfo* ast_resolved_copy_deep(ModuleSymbolTable* table, TypeInfo* ti, int depth) {
    if (!ti) return NULL;
    if (depth > 8) return type_copy(ti);
    switch (ti->kind) {
        case TYPE_ARRAY:
        case TYPE_PTR_GENERIC:
        case TYPE_THREAD:
        case TYPE_CHANNEL:
        case TYPE_FUTURE: {
            TypeInfo* cp = type_copy(ti);
            if (!cp) return NULL;
            TypeInfo* e = ast_resolved_copy_deep(table, ti->element_type, depth + 1);
            if (cp->element_type) type_free(cp->element_type);
            cp->element_type = e;
            return cp;
        }
        case TYPE_DICT: {
            TypeInfo* cp = type_copy(ti);
            if (!cp) return NULL;
            TypeInfo* k = ast_resolved_copy_deep(table, ti->key_type, depth + 1);
            TypeInfo* v = ast_resolved_copy_deep(table, ti->value_type, depth + 1);
            if (cp->key_type) type_free(cp->key_type);
            if (cp->value_type) type_free(cp->value_type);
            cp->key_type = k;
            cp->value_type = v;
            return cp;
        }
        case TYPE_FUNCTION:
        case TYPE_MULTI_RET: {
            TypeInfo* cp = type_copy(ti);
            if (!cp) return NULL;
            TypeInfo* rt = ast_resolved_copy_deep(table, ti->return_type, depth + 1);
            if (cp->return_type) type_free(cp->return_type);
            cp->return_type = rt;
            for (int i = 0; i < cp->param_count && i < ti->param_count; i++) {
                TypeInfo* p = ast_resolved_copy_deep(table, ti->param_types[i], depth + 1);
                if (cp->param_types[i]) type_free(cp->param_types[i]);
                cp->param_types[i] = p;
            }
            return cp;
        }
        default:
            break;
    }
    // 名字型（struct/face/cstruct/clib、含别名）走既有实现；其余基本类型
    //   只需把**泛型实参**递归解析（`Box[Widget]` 的 Widget 也可能要修正 ✓）
    if (ti->kind == TYPE_STRUCT || ti->kind == TYPE_FACE ||
        ti->kind == TYPE_CSTRUCT || ti->kind == TYPE_CLIB) {
        return ast_resolved_copy(table, ti, depth);
    }
    TypeInfo* cp = type_copy(ti);
    if (!cp) return NULL;
    for (int i = 0; i < cp->generic_count && i < ti->generic_count; i++) {
        if (!ti->generic_args || !ti->generic_args[i]) continue;
        TypeInfo* g = ast_resolved_copy_deep(table, ti->generic_args[i], depth + 1);
        if (cp->generic_args[i]) type_free(cp->generic_args[i]);
        cp->generic_args[i] = g;
    }
    return cp;
}

// 这个名字是不是**带载荷**的 enum（`enum Msg { progress(int a) }`）？
//   ★ 2026-12-03（压测发现）：载荷 enum 在运行期是**同名 struct**（成员降级成字段），
//   与"纯 int 枚举（成员 = int 常量）"的类型口径不同：
//     · 纯 int enum  ⇒ TYPE_ENUM，`Array[Color]` 接受 `Array[int]`（1206 的"枚举 = int"）
//     · 载荷 enum    ⇒ 必须当 TYPE_STRUCT 看，否则 `Array[Msg]` 会错误放行 `Array[int]`
//       而实参侧是 `struct Msg` ⇒ 冷编译报错、热编译/跨模块不报（口径两副面孔）
//   判据 = 符号表里该 enum 任一成员有载荷参数（member_param_count > 0）✓
//   查不到符号（外部/未知）⇒ 0（按普通 enum，宁漏不误报）
static int ast_enum_is_payload(ModuleSymbolTable* table, const char* name) {
    if (!table || !name) return 0;
    ModuleEnumSymbol* es = module_symbol_table_find_enum(table, name);
    if (!es || !es->member_param_counts) return 0;
    for (int i = 0; i < es->member_count; i++) {
        if (es->member_param_counts[i] > 0) return 1;
    }
    return 0;
}

// 取"按本模块声明修正后"的 TypeKind（不改动入参 ✓）
//   为什么要它：TypeInfo 是 AST 的（不能改，也不该改 —— 同一份 AST 可能被多次读）；
//   而符号表要的是修正后的 kind ⇒ 只读地算一个出来 ✓（逻辑与 ast_fix_agg_kind 同源 ✓）
static TypeKind ast_kind_of(ModuleSymbolTable* table, TypeInfo* ti) {
    if (!ti) return TYPE_ANY;
    if (ti->kind == TYPE_STRUCT && ti->struct_name) {
        if (module_symbol_table_find_clib(table, ti->struct_name)) return TYPE_CLIB;
        if (module_symbol_table_find_face(table, ti->struct_name)) return TYPE_FACE;
        if (module_symbol_table_find_enum(table, ti->struct_name)) {
            // ★ 载荷 enum ⇒ 当 struct 看（见 ast_enum_is_payload 的说明）
            if (ast_enum_is_payload(table, ti->struct_name)) return TYPE_STRUCT;
            return TYPE_ENUM;   // ★ 纯 int 枚举名
        }
        ModuleStructSymbol* s = module_symbol_table_find_struct(table, ti->struct_name);
        if (s && s->is_cstruct) return TYPE_CSTRUCT;
        return ast_alias_unwrap(table, ti->kind, ti->struct_name, 0);   // ★ 别名展开
    }
    return ti->kind;
}

// ---- 悬停口径的类型渲染（递归）----
//   与 type.c 的 build_generic_type_string（**诊断**口径）刻意不同的一点：
//     · "名字型" kind（struct/face/cstruct/clib/cfunc/enum/泛型形参）⇒ **裸名字**
//       （`Widget`、`TitleBar`、`T`）——这是用户在源码里写的形态，也是悬停想看到的；
//       诊断那套要加 `struct `/`face ` 前缀（"期望 struct Color" 是既有文案，不便改）✓
//     · 参数化 kind 递归展开 ⇒ `Array[Button]`、`Ptr[u8]`、`Dict[string, int]`、
//       `Array[Array[string]]`（元素类型只有 AST 侧有 —— 这正是 `param_types`
//       + `param_struct_names` 表达不了、必须存 param_text 的原因 ✓）
//     · 其余按 type_kind_to_string；可空后缀 `?`（与 type.c 同口径 ✓）
static void ast_buf_append(char* buf, size_t cap, size_t* off, const char* s) {
    if (!buf || !s) return;
    while (*s && *off + 1 < cap) buf[(*off)++] = *s++;
    buf[*off] = '\0';
}

static void ast_type_text_append(TypeInfo* ti, char* buf, size_t cap, size_t* off) {
    if (!ti) {
        ast_buf_append(buf, cap, off, "any");
        return;
    }
    switch (ti->kind) {
        case TYPE_ARRAY:
        case TYPE_PTR_GENERIC:
        case TYPE_THREAD: {
            const char* base = (ti->kind == TYPE_ARRAY) ? "Array"
                               : (ti->kind == TYPE_THREAD) ? "Thread" : "Ptr";
            ast_buf_append(buf, cap, off, base);
            if (ti->element_type) {
                ast_buf_append(buf, cap, off, "[");
                ast_type_text_append(ti->element_type, buf, cap, off);
                ast_buf_append(buf, cap, off, "]");
            }
            break;
        }
        case TYPE_DICT: {
            ast_buf_append(buf, cap, off, "Dict");
            if (ti->key_type || ti->value_type) {
                ast_buf_append(buf, cap, off, "[");
                ast_type_text_append(ti->key_type, buf, cap, off);
                ast_buf_append(buf, cap, off, ", ");
                ast_type_text_append(ti->value_type, buf, cap, off);
                ast_buf_append(buf, cap, off, "]");
            }
            break;
        }
        case TYPE_STRUCT:
        case TYPE_FACE:
        case TYPE_CSTRUCT:
        case TYPE_CLIB:
        case TYPE_CFUNC:
        case TYPE_ENUM:
            if (ti->struct_name) {
                ast_buf_append(buf, cap, off, ti->struct_name);
                if (ti->generic_count > 0 && ti->generic_args) {
                    ast_buf_append(buf, cap, off, "[");
                    for (int i = 0; i < ti->generic_count; i++) {
                        if (i > 0) ast_buf_append(buf, cap, off, ", ");
                        ast_type_text_append(ti->generic_args[i], buf, cap, off);
                    }
                    ast_buf_append(buf, cap, off, "]");
                }
            } else {
                ast_buf_append(buf, cap, off, type_kind_to_string(ti->kind));
            }
            break;
        case TYPE_GENERIC_PARAM:
            ast_buf_append(buf, cap, off,
                           ti->type_param_name ? ti->type_param_name : "T");
            break;
        default:
            ast_buf_append(buf, cap, off, type_kind_to_string(ti->kind));
            break;
    }
    if (ti->nullable) ast_buf_append(buf, cap, off, "?");
}

// 供 LSP 用：把 TypeInfo 渲染成**悬停口径**的类型文本（裸名字，见 ast_type_text_append）✓
//   写成"填缓冲"而不是返回 malloc 串：调用点全是 snprintf 的实参，省掉 malloc/free 与泄漏风险 ✓
void module_ast_type_text_into(void* ti_v, char* buf, int cap) {
    if (!buf || cap <= 0) return;
    buf[0] = '\0';
    size_t off = 0;
    ast_type_text_append((TypeInfo*)ti_v, buf, (size_t)cap, &off);
}

// 由 AST 重建"参数列表文本"（`Dict opts, Ptr[u8] buf`）——**给 LSP 用**（悬停 / 参数提示）。
//   为什么需要它：符号表里没有形参**名**，而悬停要显示 `func createTitleBar(Dict opts): TitleBar`
//   ⇒ 只有这份文本能给出"类型 + 名字"，而且**带元素/泛型信息**（`Ptr[u8] buf`、
//   `Array[Button] buttons`）—— `param_types`(Kind) + `param_struct_names` 只能给裸 `Ptr`/`Array` ✗
//   （建表路径原先传 NULL，理由是"param_text 已无消费者"——那个判断漏了 LSP：
//     lsp_hover.c 的模块函数/struct 方法悬停与 lsp_signature.c 都读它 ⇒ 参数整段消失 ✗）
static char* ast_func_param_text(Ast* fn) {
    if (!fn || !fn->u.func.params || fn->u.func.pcnt <= 0) return NULL;
    const int pc = fn->u.func.pcnt;
    char* out = (char*)calloc((size_t)pc * 384 + 1, 1);
    if (!out) return NULL;
    size_t off = 0;
    for (int i = 0; i < pc; i++) {
        char one[384];
        size_t oo = 0;
        one[0] = '\0';
        if (i > 0) ast_buf_append(one, sizeof(one), &oo, ", ");
        ast_type_text_append(fn->u.func.param_types ? fn->u.func.param_types[i] : NULL,
                             one, sizeof(one), &oo);
        const char* pname = fn->u.func.params[i];
        if (pname && pname[0]) {
            ast_buf_append(one, sizeof(one), &oo, " ");
            ast_buf_append(one, sizeof(one), &oo, pname);
        }
        // 默认值文本（`int kind = 2`）——与符号表里 param_default_texts 同一套还原函数 ✓
        if (fn->u.func.param_defaults && fn->u.func.param_defaults[i]) {
            char* dtext = ast_const_value_text(fn->u.func.param_defaults[i]);
            if (dtext) {
                ast_buf_append(one, sizeof(one), &oo, " = ");
                ast_buf_append(one, sizeof(one), &oo, dtext);
                free(dtext);
            }
        }
        size_t n = strlen(one);
        memcpy(out + off, one, n);
        off += n;
        out[off] = '\0';
    }
    return out;
}

static void ast_fill_one_func(ModuleSymbolTable* table, Ast* fn) {
    if (!fn || !fn->u.func.name) return;
    ModuleFuncSymbol* sym = module_symbol_table_find_func(table, fn->u.func.name);
    if (!sym) {
        // ★ 建表路径（scan_func.inc 退役的前提）：AST 直接建条目 ✓
        //   param_text 这里仍传 NULL —— 由函数末尾按 AST **统一补**（见 ast_func_param_text：
        //     语义侧 ⑱ 转正后确实不再读它，但 **LSP 的悬停/参数提示要读** ⇒ 不能缺）；
        //   param_default_texts 传下面重建的文本：
        //     defaults —— 消费者只用 default_count（算"必需参数个数"）；文本数组是
        //       "参数表→类型"那份重复实现的残留 ⇒ 随扫描链一起退役 ✓
        //   缓存序列化对两者都 NULL 安全（sym_cache_write_string 有 NULL 标记、defaults 有 has 位 ✓）
        TypeInfo* rti = ast_resolved_copy(table, fn->u.func.return_type, 0);
        // ⚠ 默认值**必须给文本**（此前的判断是错的）：调用点在**另一个模块**里，拿不到被调函数
        //   的 AST ⇒ 只能从符号表读 param_default_texts 来补默认值（assert/xmod_defaults.leno
        //   的注释写得很明白）⇒ 传 NULL 会让默认值变 null ⇒「加法运算: null 不能参与运算」✗
        //   （实测 test_cross_module_default_args；文本由 ast_const_value_text 从字面量还原 ✓）
        char** dtexts = NULL;
        if (fn->u.func.pcnt > 0) {
            dtexts = (char**)calloc((size_t)fn->u.func.pcnt, sizeof(char*));
            if (dtexts && fn->u.func.param_defaults) {
                for (int i = 0; i < fn->u.func.pcnt; i++) {
                    if (fn->u.func.param_defaults[i]) {
                        // 常量折叠（不是只认字面量）：`= INFO` / `= Flags.X` / `= 10+20`
                        //   都要能在跨模块调用点还原成值，否则实参静默变 null
                        dtexts[i] = ast_default_text(fn->u.func.param_defaults[i]);
                    }
                }
            }
        }
        module_symbol_table_add_func(table, fn->u.func.name,
                                     rti ? rti->kind : TYPE_ANY,
                                     (rti && rti->struct_name) ? rti->struct_name : NULL,
                                     fn->u.func.type_param_count, rti,
                                     NULL, fn->u.func.pcnt, fn->u.func.default_count, dtexts,
                                     fn->u.func.is_async);
        if (dtexts) {
            for (int i = 0; i < fn->u.func.pcnt; i++) free(dtexts[i]);
            free(dtexts);
        }
        if (rti) type_free(rti);   // add_func 内部 type_copy（见 sym_table_add.inc:17）✓
        sym = module_symbol_table_find_func(table, fn->u.func.name);
        if (!sym) return;
        // ★ 2026-12-03（v56）：泛型约束名 —— 跨模块 `m.show(new Rock())`（show[T: Named]）
        //   的调用点要靠符号表校验实参是否实现该 face（此前函数侧没存 ⇒ 静默放过）。
        if (fn->u.func.type_param_count > 0 && fn->u.func.type_param_constraints) {
            module_symbol_table_set_func_constraints(table, fn->u.func.name,
                fn->u.func.type_param_count, fn->u.func.type_param_constraints);
        }
        // ---- 注解 @optkeys（2026-10-31）：拼成逗号串写进符号表 ----
        //   为什么在这里做：跨模块调用（`SDL3.createHBox({...})`）时**调用方拿不到这份 AST**
        //   ⇒ 只有符号表能把"这个构造函数接受哪些键"带过去 ✓（模块内调用走 AST 的 annos，不查这儿）
        //   语义与 semantic_annotations.c 一致：同名取并集；`@optkeys("*")` ⇒ 存 "*"（不检查）
        if (fn->anno_count > 0 && fn->annos) {
            char keys[2048];
            keys[0] = '\0';
            int has_anno = 0, wildcard = 0;
            for (int i = 0; i < fn->anno_count && !wildcard; i++) {
                AstAnno* a = &fn->annos[i];
                if (!a->name || strcmp(a->name, "optkeys") != 0) continue;
                has_anno = 1;
                // 通配：整条放弃检查
                if (a->arg_kind == 1 && a->arg_str && strcmp(a->arg_str, "*") == 0) { wildcard = 1; break; }
                if (a->arg_kind != 5) continue;     // 非数组参数（写错了）⇒ 忽略，语义层会另报
                for (int k = 0; k < a->arg_list_len; k++) {
                    const char* key = a->arg_list[k];
                    if (!key || !key[0]) continue;
                    size_t used = strlen(keys);
                    if (used + strlen(key) + 2 >= sizeof(keys)) break;   // 超长截断：宁少报不误报 ✓
                    if (used) strcat(keys, ",");
                    strcat(keys, key);
                }
            }
            if (wildcard) {
                module_symbol_table_set_func_optkeys(table, fn->u.func.name, "*");
            } else if (has_anno && keys[0]) {
                module_symbol_table_set_func_optkeys(table, fn->u.func.name, keys);
            }
        }
        // add_func 把 type_param_names / param_types 等**显式置空**（扩容槽位是垃圾值）
        // ⇒ 泛型形参名必须由这里补填，否则泛型函数的形参名整批丢失 ✗
        if (fn->u.func.type_param_count > 0 && fn->u.func.type_params) {
            int tpc = fn->u.func.type_param_count;
            char** tpn = (char**)calloc((size_t)tpc, sizeof(char*));
            if (tpn) {
                for (int i = 0; i < tpc; i++) {
                    tpn[i] = fn->u.func.type_params[i] ? strdup(fn->u.func.type_params[i]) : NULL;
                }
                // 多轮填充：旧的形参名数组必须先释放
                if (sym->type_param_names) {
                    for (int i = 0; i < sym->type_param_count; i++) free(sym->type_param_names[i]);
                    free(sym->type_param_names);
                }
                sym->type_param_names = tpn;
                sym->type_param_count = tpc;
            }
        }
    }

    // ---- 返回类型组：return_type / return_type_info / return_struct_name 必须一起换 ----
    //   实测：只换前两个、把 return_struct_name 留在扫描链 ⇒ 365/41 ✗；
    //   补齐后 395/11（parser 对未知名统一给 TYPE_STRUCT，不知道它是 clib）⇒ 加修正；
    //   修正后仍剩 4 个，是**依赖模块**的 clib（本表查不到）⇒ AST 把扫描链判定的
    //   TYPE_CLIB **降级**了 ⇒ 再加"退化放弃"保护 ✓
    //   规则：**同源字段组整组换；两套来源冲突时只允许更精确的替换** ✓
    if (fn->u.func.return_type) {
        TypeInfo* rt = type_copy(fn->u.func.return_type);
        if (rt) {
            ast_fix_agg_kind(table, rt);
            int degrade = (rt->kind == TYPE_STRUCT && sym->return_type_info &&
                           sym->return_type_info->kind != TYPE_STRUCT);
            if (degrade) {
                type_free(rt);
            } else {
                sym->return_type = rt->kind;
                // 多轮填充：旧副本先释放，避免每次重填漏一份
                if (sym->return_type_info) type_free(sym->return_type_info);
                free(sym->return_struct_name);
                sym->return_type_info = rt;
                sym->return_struct_name = rt->struct_name ? strdup(rt->struct_name) : NULL;
            }
        }
    }

    // ---- 参数组：param_count / param_types / param_struct_names 必须一起换 ----
    //   AST 侧是并行数组：param_types[i]（TypeInfo*）同时给出 kind 与聚合名，
    //   所以这一组**天然同源**，可以整组搬 ✓
    //   ⚠ param_text / param_default_texts 仍是**文本**、且按下标/default_count 索引 ⇒ 本轮不动 ✓
    //      （它们与 param_count 不同源，所以更不能只换 param_count ✓）
    //   ⚠ **带泛型形参的函数先跳过**：泛型形参（如 `T`）在符号表里有专门表示（见
    //     ModuleFuncSymbol::type_param_names 那套），与 AST 的 TypeInfo 口径尚未对齐
    //     （实测整组换后 400/6：generic_constraint_cross / generic_nullable_param /
    //      generic_pair_import / widget_deep / plane_war_headless / sdl_capture）⇒
    //     先只接管**无泛型形参**的函数，泛型那批等形参表示对齐后再开 ✓
    //   ★ 泛型形参也一并接管（此前为了"形参口径未对齐"整类跳过 ⇒ 现在对齐了）：
    //     func 侧符号表**没有** param_generic_names 字段（见 module_symbol_table.h:19-30）
    //     ⇒ 泛型形参名由 type_param_names 承担、param_types 记 TYPE_GENERIC_PARAM ✓
    if (fn->u.func.param_types && fn->u.func.pcnt > 0) {
        int pc = fn->u.func.pcnt;
        TypeKind* pts = (TypeKind*)malloc(sizeof(TypeKind) * pc);
        char** psn = (char**)malloc(sizeof(char*) * pc);
        // ★ 2026-12-02（M15，v51）：完整参数类型（元素/键值类型都带上）
        //   `Array[SongRow]` 的 kind+名字表达不了元素 ⇒ 跨模块调用点只能整类跳过 ✗
        TypeInfo** pinfos = (TypeInfo**)calloc((size_t)pc, sizeof(TypeInfo*));
        if (pts && psn && pinfos) {
            int degrade = 0;
            for (int i = 0; i < pc; i++) {
                TypeInfo* ti = fn->u.func.param_types[i];
                if (ast_type_param_name(NULL, fn, ti) != NULL) {
                    pts[i] = TYPE_GENERIC_PARAM;
                    psn[i] = NULL;
                    pinfos[i] = NULL;   // 泛型形参：消费方跳过该位（宁漏不误报 ✓）
                    continue;
                }
                pts[i] = ast_kind_of(table, ti);
                psn[i] = (ti && ti->struct_name) ? strdup(ti->struct_name) : NULL;
                pinfos[i] = ast_resolved_copy_deep(table, ti, 0);
                // 与返回组同一条规则：AST 判成 TYPE_STRUCT，而扫描链在那个位置已有更精确的
                //   结论（如 TYPE_CLIB）⇒ 说明该名字来自**依赖模块**、本表里查不到
                //   （实测 test_plane_war_headless / test_sdl_capture / test_widget_deep）
                //   ⇒ **整组放弃**（部分换会让数量与数组不同源 ✗）
                if (pts[i] == TYPE_STRUCT && sym->param_types && i < sym->param_count &&
                    sym->param_types[i] != TYPE_STRUCT) {
                    degrade = 1;
                }
            }
            if (degrade) {
                for (int i = 0; i < pc; i++) free(psn[i]);
                free(pts);
                free(psn);
                for (int i = 0; i < pc; i++) {
                    if (pinfos[i]) type_free(pinfos[i]);
                }
                free(pinfos);
            } else {
                // 旧数组不释放会随多轮填充重复泄漏 ⇒ 先整组释放旧副本
                int old_pc = sym->param_count;
                if (sym->param_struct_names) {
                    for (int i = 0; i < old_pc; i++) free(sym->param_struct_names[i]);
                    free(sym->param_struct_names);
                }
                if (sym->param_type_infos) {
                    for (int i = 0; i < old_pc; i++) {
                        if (sym->param_type_infos[i]) type_free(sym->param_type_infos[i]);
                    }
                    free(sym->param_type_infos);
                }
                free(sym->param_types);
                sym->param_count = pc;
                sym->param_types = pts;
                sym->param_struct_names = psn;
                sym->param_type_infos = pinfos;
            }
        } else {
            free(pts);
            free(psn);
            if (pinfos) {
                for (int i = 0; i < pc; i++) {
                    if (pinfos[i]) type_free(pinfos[i]);
                }
                free(pinfos);
            }
        }
    }

    // ---- 参数文本（悬停 / 参数提示用；LSP 消费）----
    //   建表路径原先显式传 NULL，理由是"param_text 已无消费者" ⇒ 漏了 LSP（见 ast_func_param_text
    //   的注释）⇒ 只在**缺失**时按 AST 重建（已有文本来自缓存/旧路径时保持不动，不更差 ✓）
    if (!sym->param_text && fn->u.func.pcnt > 0) {
        sym->param_text = ast_func_param_text(fn);
    }

    sym->is_async = fn->u.func.is_async;
}

// ---- 聚合类型修正 ----
//   为什么要修正：parser 对"未知名"统一给 TYPE_STRUCT（它不知道那个名字是 face/cstruct/clib，
//   那些是模块符号表的知识）⇒ AST 侧拿到 TypeInfo 后必须按**本模块声明**改对，
//   否则 `test_clib_cross*` 那类用例全红（实测 395/11 ✗）。
//   实现直接用符号表的 find_* 查（不需要自己再收集一遍名字集合 —— 表本来就是现成的 ✓）
static void ast_fix_agg_kind(ModuleSymbolTable* table, TypeInfo* t) {
    if (!table || !t || t->kind != TYPE_STRUCT || !t->struct_name) return;
    if (module_symbol_table_find_clib(table, t->struct_name)) {
        t->kind = TYPE_CLIB;
    } else if (module_symbol_table_find_face(table, t->struct_name)) {
        t->kind = TYPE_FACE;
    } else if (module_symbol_table_find_enum(table, t->struct_name)) {
        // ★ 2026-12-03：**载荷 enum 保持 TYPE_STRUCT**（运行期就是同名 struct）。
        //   改成 TYPE_ENUM 会让"枚举 = int"的兼容规则放行 `Array[int]` ⇒ 实参
        //   `Array[struct Msg]` 与它判不同形状（冷编译报、跨模块不报，口径两副面孔）✗
        //   —— 纯 int 枚举仍归一成 TYPE_ENUM（与 ast_kind_of 同源）✓
        if (!ast_enum_is_payload(table, t->struct_name)) {
            t->kind = TYPE_ENUM;
        }
    } else if (module_symbol_table_find_struct(table, t->struct_name) &&
               module_symbol_table_find_struct(table, t->struct_name)->is_cstruct) {
        t->kind = TYPE_CSTRUCT;
    } else {
        // ★ 别名（`export alias Color = int`）：解析到最底层 kind
        //   若底层**不是**聚合类型 ⇒ 名字必须清掉 —— 否则消费者看到「kind=INT 却带聚合名」
        //   这种自相矛盾的组合（struct_name 不释放：本副本随 ast_fix 调用方释放，量小 ✓）
        TypeKind k = ast_alias_unwrap(table, t->kind, t->struct_name, 0);
        if (k != TYPE_STRUCT && k != TYPE_FACE && k != TYPE_CSTRUCT && k != TYPE_CLIB) {
            t->struct_name = NULL;
        }
        t->kind = k;
    }
}

// ---- alias 类接管 ----
//   这一类最能体现"AST 提供更多信息"：扫描链要把类型**拼回字符串**再
//   `parse_type_from_string` 反解（第三份类型解析），AST 侧 `u.alias.type` 已经
//   是 parser 解析好的 TypeInfo ⇒ 直接 type_copy 进表 ✓
static void ast_fill_one_alias(ModuleSymbolTable* table, Ast* al, int is_exported) {
    if (!al || !al->u.alias.name || !al->u.alias.type) return;
    ModuleAliasSymbol* sym = module_symbol_table_find_alias(table, al->u.alias.name);
    TypeInfo* t = type_copy(al->u.alias.type);   // ⚠ 必须拷：AST 随后会被 ast_free，直接放指针会悬垂 ✗
    if (!t) return;
    ast_fix_agg_kind(table, t);
    if (!sym) {
        // ★ 建表路径（S10 删除老解析的前置）：scan_alias.inc 整段退役后由这里建条目 ✓
        //   add_alias 内部**复制**类型（扫描链随后 type_free 临时值 ⇒ 同一约定 ✓）✓
        // ★ 2026-11-25：泛型形参名一起导出（`export alias Stack[T] = ct.Stack[T]`）——
        //   不导出的话消费端 `use m.Stack` 拿到的别名没有类型参数，`new Stack[int]()` 直接报
        //   「struct 'Stack' 不是泛型类型，不能写类型参数」✗
        module_symbol_table_add_alias(table, al->u.alias.name, t,
                                      (const char**)al->u.alias.type_params,
                                      al->u.alias.type_param_count, is_exported);
        type_free(t);
        return;
    }
    // 已有条目：整份替换 type_info（多轮填充会重复覆盖 ⇒ 旧副本必须先释放）
    if (sym->type_info) type_free(sym->type_info);
    sym->type_info = t;
    sym->is_exported = is_exported;   // ★ 2026-11-28：多轮填充时同样刷新可见性
    // 形参名同样整份替换（多轮填充同理）
    if (sym->type_params) {
        for (int tpi = 0; tpi < sym->type_param_count; tpi++) free(sym->type_params[tpi]);
        free(sym->type_params);
        sym->type_params = NULL;
        sym->type_param_count = 0;
    }
    if (al->u.alias.type_params && al->u.alias.type_param_count > 0) {
        sym->type_param_count = al->u.alias.type_param_count;
        sym->type_params = (char**)calloc((size_t)sym->type_param_count, sizeof(char*));
        for (int tpi = 0; tpi < sym->type_param_count; tpi++) {
            sym->type_params[tpi] = al->u.alias.type_params[tpi] ? strdup(al->u.alias.type_params[tpi]) : NULL;
        }
    }
}

// ---- var 类接管 ----
//   `ModuleVarSymbol` 四个值字段（type / struct_name / type_info / is_const）**全部**来自
//   AST 的同一个 TypeInfo 与同一个节点 ⇒ 天然同源，整类一起换 ✓
//   扫描链为了拿这些要自己解析"类型在前/带泛型"的文本（scan_var.inc 那一大段），
//   AST 侧 u.var_decl.type 已经是 parser 的结果 ⇒ 这正是"AST 提供更多信息"的直接体现 ✓
// ============================================================================
// 依赖表获取（**带环保护**）
// ============================================================================
// 为什么必须防环：填充期间"取依赖模块的表"会触发对方也扫表+填充；而 get_shared 的记忆化
//   要等**本表填完**才生效 ⇒ `A use B` + `B use A` 会让 A 被当成"没见过"再建一张新表，
//   如此往复 ⇒ **无限递归** ✗（文本扫描链时代不会有这事：那时取依赖表发生在
//   scan_depth 内部，`scan_stack` 还在栈上，环会被当场判成"检测到循环依赖" ✓）
// 两道保险：① 路径已在"解析中"集合里 ⇒ 直接不取（真环）；② 深度上限（兜底，防路径口径不一致）✓
static const char* g_ast_dep_active[16];
static int g_ast_dep_n = 0;

static ModuleSymbolTable* ast_dep_table(ModuleSymbolTable* table, const char* path) {
    if (!table || !path || !path[0]) return NULL;
    if (g_ast_dep_n >= 16) return NULL;                 // ② 兜底：过深就停
    for (int i = 0; i < g_ast_dep_n; i++) {             // ① 真环：同一个依赖正在解析中
        if (g_ast_dep_active[i] && strcmp(g_ast_dep_active[i], path) == 0) return NULL;
    }
    g_ast_dep_active[g_ast_dep_n++] = path;
    ModuleSymbolTable* dep = module_symbol_table_get_shared(path, table->module_path);
    g_ast_dep_n--;
    return dep;
}

// ---- 本模块的 import 别名表（供 `export const X = base.Y` 这类初始值递归解析）----
//   为什么需要它：跨模块常量的类型必须**穿过中间模块**传播（test_export_const_type 整条用例
//   就是这个：B 里 `export const RE_INT = base.INT_VAL`，C 访问 B.RE_INT 时类型要是 int 不是 any ✓）
//   AST 侧 module_access 只记了别名（"base"）⇒ 得先用本模块的 import 语句把它解析成路径 ✓
// ⚠ 可重入：解析依赖模块会触发对方也跑填充器 ⇒ 必须 save/restore（见 provider 里的用法 ✓）
typedef struct {
    char* key;    // 别名（import "…" as X 的 X；裸包名 import 时就是包名 ✓）
    char* path;   // 待解析的路径/包名（交给 module_symbol_table_get_shared 解析 ✓）
} AstImportRef;
static AstImportRef* g_ast_imports = NULL;
static int g_ast_import_count = 0;

static void ast_imports_free(AstImportRef* arr, int n) {
    if (!arr) return;
    for (int i = 0; i < n; i++) {
        free(arr[i].key);
        free(arr[i].path);
    }
    free(arr);
}

static void ast_imports_build(Ast* root, AstImportRef** out, int* out_n) {
    *out = NULL;
    *out_n = 0;
    if (!root || root->kind != AST_BLOCK) return;
    AstImportRef* arr = NULL;
    int n = 0;
    for (int i = 0; i < root->u.block.count; i++) {
        Ast* st = root->u.block.items[i];
        if (!st || st->kind != AST_IMPORT) continue;
        // key = 该 import 在 `use` 语句里出现的模块名：别名优先 → 裸包名 → **从路径取基名**
        //   ⚠ 最后那条必须有：`import Win32` 这类裸名 import 在 AST 上可能只剩 file_path
        //     （alias / module_name 为空）⇒ 少了它 `use Win32.RegValueInfo` 就找不到依赖 ✗
        //     （实测 test_lenosys / test_native_module_resolve 的 sys_win.leno:18）
        const char* key = (st->u.import.alias && st->u.import.alias[0])
                              ? st->u.import.alias
                              : ((st->u.import.module_name && st->u.import.module_name[0])
                                     ? st->u.import.module_name : NULL);
        char keybuf[128];
        keybuf[0] = '\0';
        if (!key && st->u.import.file_path) {
            const char* fp = st->u.import.file_path;
            const char* b = fp;
            for (const char* q = fp; *q; q++) {
                if (*q == '/' || *q == '\\') b = q + 1;
            }
            const char* dot = strrchr(b, '.');
            size_t nlen = (dot && dot > b) ? (size_t)(dot - b) : strlen(b);
            if (nlen >= sizeof(keybuf)) nlen = sizeof(keybuf) - 1;
            memcpy(keybuf, b, nlen);
            keybuf[nlen] = '\0';
            if (keybuf[0]) key = keybuf;
        }
        const char* path = st->u.import.file_path ? st->u.import.file_path : st->u.import.module_name;
        if (!key || !path) continue;
        AstImportRef* grown = (AstImportRef*)realloc(arr, sizeof(AstImportRef) * (size_t)(n + 1));
        if (!grown) break;
        arr = grown;
        arr[n].key = strdup(key);
        arr[n].path = strdup(path);
        n++;
    }
    *out = arr;
    *out_n = n;
}

// `mod.MEMBER` 的类型：查**依赖模块**的符号表（与 scan_var.inc:297-336 同口径）：
//   变量 → enum 成员(可作常量 ⇒ int) → struct/face/cstruct/clib → 函数返回类型 ✓
//   解析不出 ⇒ NULL（调用方按 TYPE_ANY 处理，不比原来更差 ✓）
static TypeInfo* ast_infer_module_access(ModuleSymbolTable* table, Ast* init) {
    if (!table || !init) return NULL;
    const char* mname = init->u.module_access.module_name;
    const char* member = init->u.module_access.member_name;
    if (!mname || !member) return NULL;
    const char* path = NULL;
    for (int i = 0; i < g_ast_import_count; i++) {
        if (g_ast_imports[i].key && strcmp(g_ast_imports[i].key, mname) == 0) {
            path = g_ast_imports[i].path;
            break;
        }
    }
    if (!path) return NULL;
    ModuleSymbolTable* dep = ast_dep_table(table, path);
    if (!dep) return NULL;
    ModuleVarSymbol* v = module_symbol_table_find_var(dep, member);
    if (v) {
        if (v->type_info) return type_copy(v->type_info);
        if (v->type != TYPE_ANY) return type_new(v->type);
        return NULL;
    }
    if (module_symbol_table_find_enum(dep, member)) return type_new(TYPE_INT);
    ModuleStructSymbol* s = module_symbol_table_find_struct(dep, member);
    if (s) {
        TypeInfo* t = type_new(s->is_cstruct ? TYPE_CSTRUCT : TYPE_STRUCT);
        if (t) t->struct_name = strdup(s->name);
        return t;
    }
    if (module_symbol_table_find_face(dep, member)) {
        TypeInfo* t = type_new(TYPE_FACE);
        if (t) t->struct_name = strdup(member);
        return t;
    }
    if (module_symbol_table_find_clib(dep, member)) {
        TypeInfo* t = type_new(TYPE_CLIB);
        if (t) t->struct_name = strdup(member);
        return t;
    }
    ModuleFuncSymbol* f = module_symbol_table_find_func(dep, member);
    if (f) {
        if (f->return_type_info) return type_copy(f->return_type_info);
        if (f->return_type != TYPE_ANY) return type_new(f->return_type);
    }
    return NULL;
}

// 未标注变量（`var x = 1`）的类型推断：只看初值的**语法种类** ✓
//   为什么不复用语义的 infer_expr_type：本填充器跑在**语义之前**（get_shared 收口点，
//   被跨模块查询触发时那个模块可能根本没编译过）⇒ 只能做**声明级**推断 ✓
//   推断不出 ⇒ NULL（调用方按"没有信息"处理，不会比原来更差 ✓）
static TypeInfo* ast_infer_var_type(ModuleSymbolTable* table, Ast* init) {
    if (!init) return NULL;
    switch (init->kind) {
        case AST_NUM:    return type_new(init->u.num.is_float ? TYPE_FLOAT : TYPE_INT);
        case AST_STRING: return type_new(TYPE_STRING);
        case AST_BOOL:   return type_new(TYPE_BOOL);
        case AST_ARRAY: {
            // ⚠ 必须带**元素类型**：只给裸 Array 的话，跨模块 `mod.ARR[0]` 取不到元素类型 ⇒
            //   退化成 any ⇒「变量 'a0' 声明类型与初始化值类型不匹配」✗（test_var / test_nested_2d）
            //   元素类型取**首个**元素（与扫描链同一口径）；嵌套数组靠递归得到 Array[Array[int]] ✓
            TypeInfo* elem = NULL;
            if (init->u.array.items && init->u.array.count > 0) {
                elem = ast_infer_var_type(table, init->u.array.items[0]);
            }
            return type_array(elem);   // type_array 直接持有入参（见 type.c:26）⇒ 无需另拷 ✓
        }
        case AST_DICT: {
            TypeInfo* k = NULL;
            TypeInfo* v = NULL;
            if (init->u.dict.entries && init->u.dict.count > 0) {
                k = ast_infer_var_type(table, init->u.dict.entries[0].key);
                v = ast_infer_var_type(table, init->u.dict.entries[0].value);
            }
            return type_dict(k, v);
        }
        case AST_STRUCT_INIT: {
            if (!init->u.struct_init.struct_name) return NULL;
            TypeInfo* named = type_new(TYPE_STRUCT);
            if (!named) return NULL;
            named->struct_name = strdup(init->u.struct_init.struct_name);
            TypeInfo* r = ast_resolved_copy(table, named, 0);   // 别名/聚合 kind 修正 ✓
            type_free(named);
            return r;
        }
        case AST_CALL: {
            // `export var fromFunc = getNum()` / `export var arrFunc = [getNum()]`（**没写**类型标注）
            //   ⇒ 取被调函数的返回类型（2026-10-02 修，由 examples 全量扫描抓出：
            //   `测试/export array or dict/test_enhanced.leno`）。
            //   为什么必须有它：这族"未标注 + 调用"原先靠**文本扫描链的增强推断**算元素/整体类型；
            //   扫描链退役后没人接管 ⇒ 表里退化成 any ⇒ 跨模块 `m.arrFunc[0]` 也判成 any ⇒
            //   「变量 'a' 声明类型与初始化值类型不匹配（期望 int，实际 any）」✗
            //   只认**指向本模块函数**的直接调用（callee 是 AST_VAR）：填充器逐条走，
            //   函数声明在变量之前 ⇒ 此时已登记 ✓；跨模块 `mod.f()` 走
            //   `ast_infer_module_access` 那条路，方法调用/其它形态一律留空（宁漏不误报 ✓）
            Ast* callee = init->u.call.callee;
            if (!callee || callee->kind != AST_VAR || !callee->u.var.name) return NULL;
            ModuleFuncSymbol* f = module_symbol_table_find_func(table, callee->u.var.name);
            if (!f) return NULL;
            if (f->return_type_info) return type_copy(f->return_type_info);
            if (f->return_type != TYPE_ANY) return type_new(f->return_type);
            return NULL;
        }
        case AST_VAR: {
            // 引用本模块已登记的变量/常量 ⇒ 直接用那张表的结论（与扫描链同口径 ✓）
            ModuleVarSymbol* v = module_symbol_table_find_var(table, init->u.var.name);
            if (!v) return NULL;
            if (v->type_info) return type_copy(v->type_info);
            if (v->type != TYPE_ANY) return type_new(v->type);
            return NULL;
        }
        // `mod.MEMBER`（含 `export const X = base.Y` 的跨模块常量）⇒ 递归查依赖模块 ✓
        case AST_MODULE_ACCESS: return ast_infer_module_access(table, init);
        case AST_UNARY:
            // 取负等一元运算：类型跟操作数（`export const NEG_VAL = -100` ✓ test_export_const_type）
            if (init->u.unary.operand) return ast_infer_var_type(table, init->u.unary.operand);
            return NULL;
        case AST_BINOP: {
            // 算术/拼接：两侧都判得出时取结论 —— 数值取更宽（float 优先）、字符串相加仍是 string ✓
            TypeInfo* l = ast_infer_var_type(table, init->u.binop.l);
            TypeInfo* r = ast_infer_var_type(table, init->u.binop.r);
            TypeKind lk = l ? l->kind : TYPE_ANY;
            TypeKind rk = r ? r->kind : TYPE_ANY;
            if (l) type_free(l);
            if (r) type_free(r);
            int ln = (lk == TYPE_INT || lk == TYPE_FLOAT);
            int rn = (rk == TYPE_INT || rk == TYPE_FLOAT);
            if (ln && rn) return type_new((lk == TYPE_FLOAT || rk == TYPE_FLOAT) ? TYPE_FLOAT : TYPE_INT);
            if (lk == TYPE_STRING && rk == TYPE_STRING) return type_new(TYPE_STRING);
            if (ln) return type_new(lk);
            if (rn) return type_new(rk);
            return NULL;
        }
        // 调用等 ⇒ 声明级判不出：留空，交给后续（不比原来更差 ✓）
        default: return NULL;
    }
}

static void ast_fill_one_var(ModuleSymbolTable* table, Ast* vd) {
    if (!vd || !vd->u.var_decl.name) return;
    ModuleVarSymbol* sym = module_symbol_table_find_var(table, vd->u.var_decl.name);
    TypeInfo* src = vd->u.var_decl.type;

    // ★ 判据（2026-10-01 实测查明，此前误判为"parser 不解析类型名"，实为写法区别）：
    //   有显式标注（`int x = 5` / `Array[int] a = ...`）⇒ parser 已给真实类型，用它 ✓
    //   TYPE_INFER(1) / TYPE_UNKNOWN(0) = **本来就没写标注**（`var x = 1`）⇒ 改从初值推断 ✓
    //   （此前只要见到 TYPE_INFER 就 return ⇒ 建表路径永远拿不到未标注变量 ✗）
    TypeInfo* resolved = NULL;
    if (src && src->kind != TYPE_INFER && src->kind != TYPE_UNKNOWN) {
        resolved = ast_resolved_copy(table, src, 0);
    } else {
        resolved = ast_infer_var_type(table, vd->u.var_decl.init);
    }

    if (!sym) {
        // ★ 建表路径（scan_var.inc 退役的前提）：AST 直接建条目 ✓
        //   add_var 内部**复制** type_info（见 sym_table_add.inc:378）⇒ 这里随后释放临时值 ✓
        module_symbol_table_add_var(table, vd->u.var_decl.name,
                                    resolved ? resolved->kind : TYPE_ANY,
                                    (resolved && resolved->struct_name) ? resolved->struct_name : NULL,
                                    vd->u.var_decl.is_const, resolved);
        if (resolved) type_free(resolved);
        return;
    }
    if (!resolved) return;   // 已有条目且本轮没算出更好的 ⇒ 保留扫描链结论 ✓

    // 退化保护（原判据保留）：AST 判成 TYPE_STRUCT 而表里已有更精确的结论
    //   ⇒ 说明该名字来自依赖模块、本表查不到 ⇒ 不覆盖 ✓
    if (resolved->kind == TYPE_STRUCT && sym->type_info && sym->type_info->kind != TYPE_STRUCT) {
        type_free(resolved);
        return;
    }
    sym->type = resolved->kind;
    // 多轮填充：旧的名/类型副本先释放
    free(sym->struct_name);
    if (sym->type_info) type_free(sym->type_info);
    sym->struct_name = resolved->struct_name ? strdup(resolved->struct_name) : NULL;
    sym->type_info = resolved;   // 所有权转移
    sym->is_const = vd->u.var_decl.is_const;
}

// ---- 解构声明接管（`var (a, b) = ...` / `const {x, y} = ...`）----
//   扫描链在这里为**每个**名字建条目（scan_var.inc:65-75 那条重复路径）⇒ AST 侧同样逐个建 ✓
//   槽位类型 slot_types[i] 由 parser 解析好 ⇒ 走同一个 ast_resolved_copy（别名整体展开 ✓）
static void ast_fill_one_destruct(ModuleSymbolTable* table, Ast* dd) {
    if (!dd || !dd->u.destruct_decl.names) return;
    int n = dd->u.destruct_decl.slot_count;
    for (int i = 0; i < n; i++) {
        const char* nm = dd->u.destruct_decl.names[i];
        if (!nm || !nm[0]) continue;
        if (module_symbol_table_find_var(table, nm)) continue;   // 已有条目 ⇒ 交给覆盖路径 ✓
        TypeInfo* st = dd->u.destruct_decl.slot_types ? dd->u.destruct_decl.slot_types[i] : NULL;
        TypeInfo* r = st ? ast_resolved_copy(table, st, 0) : NULL;
        module_symbol_table_add_var(table, nm, r ? r->kind : TYPE_ANY,
                                    (r && r->struct_name) ? r->struct_name : NULL,
                                    dd->u.destruct_decl.is_const, r);
        if (r) type_free(r);
    }
}

// ============================================================================
// `use` / `import` 传导接管（S10 收尾 —— 文本扫描链**最后**一块活）
// ============================================================================
// 为什么需要它：本模块**自己的**声明由上面的 ast_fill_one_* 建表；而 `use dep.X` 的语义是
//   "把 dep 模块的类型 X 引进本模块符号表" —— 这条**跨模块引进**的链在 AST 侧原本没有对应物，
//   一直由 scan_pass2_init.inc 的文本扫描做（认 use 行 → 找 dep 表 → 逐个 add_*）。
//   实测（把扫描链整体停用）：只红 22 个，且**全部**是 use 链 / clib 跨模块 / cfunc 传导 /
//   enum 链 / alias 泛型 —— 即这一块就是扫描链剩下的全部价值 ✓
// 做法：parser 已把 `use` 解析成 AST_USE 节点 ⇒ 按节点做同样的事（不再需要文本匹配）✓
//   依赖路径用本模块 import 语句建的别名表（g_ast_imports，见 ast_infer_module_access）✓

// alias 底层类型依赖的**递归传导**（与 sym_table_import_alias.inc 的语义对齐）：
//   `use m.EventHandler`（= func(Event):bool）时，Event 也要一起进来，否则
//   "返回类型里的聚合名在本表查不到" ⇒ 消费方看到 struct/any ✗
static void ast_transmit_type_deps(ModuleSymbolTable* table, ModuleSymbolTable* dep,
                                   TypeInfo* ti, int depth) {
    if (!table || !dep || !ti || depth > 8) return;
    switch (ti->kind) {
        case TYPE_FUNCTION:
            if (ti->param_types) {
                for (int i = 0; i < ti->param_count; i++) {
                    ast_transmit_type_deps(table, dep, ti->param_types[i], depth + 1);
                }
            }
            if (ti->return_type) ast_transmit_type_deps(table, dep, ti->return_type, depth + 1);
            return;
        case TYPE_ARRAY:
        case TYPE_PTR_GENERIC:
            if (ti->element_type) ast_transmit_type_deps(table, dep, ti->element_type, depth + 1);
            return;
        case TYPE_DICT:
            if (ti->key_type) ast_transmit_type_deps(table, dep, ti->key_type, depth + 1);
            if (ti->value_type) ast_transmit_type_deps(table, dep, ti->value_type, depth + 1);
            return;
        default: break;
    }
    if (!ti->struct_name) return;
    const char* nm = ti->struct_name;
    // 本地已有 ⇒ 不动（与扫描链的 !find_* 判据一致 ✓）
    if (module_symbol_table_find_struct(table, nm) || module_symbol_table_find_face(table, nm) ||
        module_symbol_table_find_enum(table, nm) || module_symbol_table_find_alias(table, nm) ||
        module_symbol_table_find_clib(table, nm)) {
        return;
    }
    ModuleStructSymbol* ss = module_symbol_table_find_struct(dep, nm);
    if (ss) {
        module_symbol_table_add_struct(table, nm, ss->field_count, ss->fields, ss->method_count,
                                       ss->methods, ss->is_cstruct, ss->type_param_count,
                                       ss->type_param_names, /*is_exported=*/1);
        module_symbol_table_set_struct_constraints(table, nm, ss->type_param_count,
                                                   ss->type_param_constraints);
        module_symbol_table_set_struct_impls(table, nm, ss->impl_count, ss->impl_names);
        module_symbol_table_set_struct_consts(table, nm, ss->const_count, ss->const_names,
                                              ss->const_value_strs);
        return;
    }
    ModuleFaceSymbol* fs = module_symbol_table_find_face(dep, nm);
    if (fs) {
        module_symbol_table_add_face(table, nm, fs->method_count, fs->methods, fs->type_param_count, fs->is_exported);
        return;
    }
    ModuleEnumSymbol* es = module_symbol_table_find_enum(dep, nm);
    if (es) {
        // ★ 2026-11-10（P4 enum 载荷）：载荷信息随枚举一起转导出（否则消费端
        //   `use p.Msg` 只拿到"纯 int 枚举"，`Msg.progress(...)` 会落到"int 没有方法"）
        module_symbol_table_add_enum(table, nm, es->member_count, es->member_names,
                                     es->member_values, es->member_param_counts,
                                     es->member_param_types, es->is_exported);
        return;
    }
    ModuleAliasSymbol* as = module_symbol_table_find_alias(dep, nm);
    if (as) {
        // add_alias 内部会 type_copy（见 ast_fill_one_alias 的注释）⇒ 这里传借用指针，
        //   再套一层 type_copy 的话那份临时副本没人释放（实测每个 alias 漏一份 TypeInfo）
        module_symbol_table_add_alias(table, nm, as->type_info,
                                      (const char**)as->type_params, as->type_param_count,
                                      as->is_exported);
        if (as->type_info) ast_transmit_type_deps(table, dep, as->type_info, depth + 1);
        return;
    }
    ModuleClibSymbol* cs = module_symbol_table_find_clib(dep, nm);
    if (cs) module_symbol_table_add_clib(table, nm, cs->func_count, cs->funcs);
}

// `use m.X`（单名）：把 X 从 m 的表里引进本表 ✓
//   ⚠ 批量写法 `use m.(A, B, C)` 由 parser 拆成多个 AST_USE 节点 ⇒ 这里只处理单名 ✓
static void ast_fill_one_use(ModuleSymbolTable* table, Ast* us) {
    if (!table || !us) return;
    const char* mname = us->u.use.module_name;
    const char* sname = us->u.use.symbol_name;
    if (!mname || !sname || !sname[0]) return;
    const char* path = NULL;
    for (int i = 0; i < g_ast_import_count; i++) {
        if (g_ast_imports[i].key && strcmp(g_ast_imports[i].key, mname) == 0) {
            path = g_ast_imports[i].path;
            break;
        }
    }
    if (!path) return;                      // 原生模块（io / ffi / maths…）⇒ 无符号表可传导 ✓
    ModuleSymbolTable* dep = ast_dep_table(table, path);
    if (!dep || dep == table) return;
    // ★ 依赖登记（`.lenosymc` 失效判定要用；扫描链原先在文本路径里做）✓
    if (dep->module_path) module_symbol_table_add_dep(table, dep->module_path);

    ModuleStructSymbol* ss = module_symbol_table_find_struct(dep, sname);
    if (ss) {
        if (!module_symbol_table_find_struct(table, sname)) {
            module_symbol_table_add_struct(table, sname, ss->field_count, ss->fields,
                                           ss->method_count, ss->methods, ss->is_cstruct,
                                           ss->type_param_count, ss->type_param_names,
                                           /*is_exported=*/1);
            module_symbol_table_set_struct_impls(table, sname, ss->impl_count, ss->impl_names);
            module_symbol_table_set_struct_consts(table, sname, ss->const_count, ss->const_names,
                                                  ss->const_value_strs);
        }
        return;
    }
    ModuleFaceSymbol* fs = module_symbol_table_find_face(dep, sname);
    if (fs) {
        if (!module_symbol_table_find_face(table, sname)) {
            module_symbol_table_add_face(table, sname, fs->method_count, fs->methods,
                                         fs->type_param_count, fs->is_exported);
        }
        return;
    }
    ModuleClibSymbol* cs = module_symbol_table_find_clib(dep, sname);
    if (cs) {
        if (!module_symbol_table_find_clib(table, sname)) {
            module_symbol_table_add_clib(table, sname, cs->func_count, cs->funcs);
        }
        return;
    }
    ModuleCfuncSymbol* cf = module_symbol_table_find_cfunc(dep, sname);
    if (cf) {
        if (!module_symbol_table_find_cfunc(table, sname)) {
            module_symbol_table_add_cfunc(table, sname, cf->param_count, cf->param_types,
                                          cf->param_element_types, cf->param_struct_names,
                                          cf->param_names, cf->return_type,
                                          cf->return_element_type, cf->return_struct_name);
        }
        return;
    }
    ModuleEnumSymbol* es = module_symbol_table_find_enum(dep, sname);
    if (es) {
        if (!module_symbol_table_find_enum(table, sname)) {
            // ★ 2026-11-10（P4 enum 载荷）：载荷信息一起转导出
            module_symbol_table_add_enum(table, sname, es->member_count, es->member_names,
                                         es->member_values, es->member_param_counts,
                                         es->member_param_types, es->is_exported);
        }
        return;
    }
    ModuleAliasSymbol* as = module_symbol_table_find_alias(dep, sname);
    if (as) {
        if (!module_symbol_table_find_alias(table, sname)) {
            // 同 ast_fill_one_use_name：add_alias 内部复制 ⇒ 传借用指针（外层 type_copy 会泄漏）
            // 形参名也要一起传导（别名再导出时不能把"泛型"这件事丢掉）
            module_symbol_table_add_alias(table, sname, as->type_info,
                                          (const char**)as->type_params, as->type_param_count,
                                          as->is_exported);
        }
        if (as->type_info) ast_transmit_type_deps(table, dep, as->type_info, 0);
    }
}

// ---- clib 类接管 ----
//   ModuleClibSymbol 与它的 funcs[] 全是扁平的（TypeKind + 名字 + 计数），
//   没有嵌套 TypeInfo 指针 ⇒ 可以整类换 ✓ 与 cfunc 同类。
//   ★ 建表路径尤其必要：扫描链对 `export clib X { … }` **只登记名字数组**
//     （scan_pass1.inc:179 推完 clib_names 就 continue），**从不建 clib 条目** ⇒
//     依赖符号表的新路径（AST 的类型分类、语义侧 `use m.X` 的查找、clib 的 use 传导）
//     全都找不到它 ✗（实测 test_sdl_capture / test_plane_war_headless 的 `use fnt.sdl3_ttf`）
static void ast_fill_one_clib(ModuleSymbolTable* table, Ast* cd) {
    if (!cd || !cd->u.clib_def.name || !cd->u.clib_def.func_names) return;
    ModuleClibSymbol* sym = module_symbol_table_find_clib(table, cd->u.clib_def.name);
    int fc = cd->u.clib_def.func_count;
    if (fc < 0) return;
    ModuleClibFuncSymbol* fs =
        (ModuleClibFuncSymbol*)malloc(sizeof(ModuleClibFuncSymbol) * (fc > 0 ? (size_t)fc : 1));
    if (!fs) return;
    for (int i = 0; i < fc; i++) {
        memset(&fs[i], 0, sizeof(ModuleClibFuncSymbol));
        fs[i].name = cd->u.clib_def.func_names[i] ? strdup(cd->u.clib_def.func_names[i]) : NULL;
        TypeInfo* rt = cd->u.clib_def.func_return_types ? cd->u.clib_def.func_return_types[i] : NULL;
        fs[i].return_type = ast_kind_of(table, rt);
        fs[i].return_element_type = TYPE_PTR;      // 约定值：表示"无元素类型" ✓
        fs[i].return_struct_name = (rt && rt->struct_name) ? strdup(rt->struct_name) : NULL;
        int pc = cd->u.clib_def.func_param_counts ? cd->u.clib_def.func_param_counts[i] : 0;
        fs[i].param_count = pc;
        if (pc > 0 && cd->u.clib_def.func_param_types && cd->u.clib_def.func_param_types[i]) {
            TypeKind* pts = (TypeKind*)malloc(sizeof(TypeKind) * pc);
            TypeKind* pets = (TypeKind*)malloc(sizeof(TypeKind) * pc);
            char** psn = (char**)malloc(sizeof(char*) * pc);
            if (pts && pets && psn) {
                for (int k = 0; k < pc; k++) {
                    TypeInfo* ti = cd->u.clib_def.func_param_types[i][k];
                    pts[k] = ast_kind_of(table, ti);
                    pets[k] = TYPE_PTR;
                    psn[k] = (ti && ti->struct_name) ? strdup(ti->struct_name) : NULL;
                }
                fs[i].param_types = pts;
                fs[i].param_element_types = pets;
                fs[i].param_struct_names = psn;
            } else {
                free(pts); free(pets); free(psn);
            }
        }
    }
    if (sym) {
        // 多轮填充：旧 funcs 数组（含深拷贝的字符串）必须先释放
        if (sym->funcs) {
            for (int i = 0; i < sym->func_count; i++) {
                free(sym->funcs[i].name);
                free(sym->funcs[i].return_struct_name);
                free(sym->funcs[i].param_types);
                free(sym->funcs[i].param_element_types);
                if (sym->funcs[i].param_struct_names) {
                    for (int k = 0; k < sym->funcs[i].param_count; k++)
                        free(sym->funcs[i].param_struct_names[k]);
                    free(sym->funcs[i].param_struct_names);
                }
            }
            free(sym->funcs);
        }
        sym->func_count = fc;
        sym->funcs = fs;
        return;
    }
    // ★ 建表：add_clib 内部深拷贝（且要求 func_count > 0）⇒ 随后释放我们造的临时数组 ✓
    if (fc > 0) {
        module_symbol_table_add_clib(table, cd->u.clib_def.name, fc, fs);
        for (int i = 0; i < fc; i++) {
            free(fs[i].name);
            free(fs[i].return_struct_name);
            if (fs[i].param_struct_names) {
                for (int k = 0; k < fs[i].param_count; k++) free(fs[i].param_struct_names[k]);
                free(fs[i].param_struct_names);
            }
            free(fs[i].param_types);
            free(fs[i].param_element_types);
        }
    }
    free(fs);
}

// 关联常量的**值文本**：符号表侧存的是**原始文本**（消费者 visit_module.inc:97/165 按文本解析：
//   true/false/null/"引号串"/数值）⇒ 这里从 AST 字面量还原成同款文本 ✓
// 非字面量（如 `= OtherMod.CONST`）⇒ 返回 NULL：消费者取不到文本时退回 val_null()，
//   与扫描链"文本存下了但解析不出来"是同一下场（不会比原来更差 ✓）
static char* ast_const_value_text(Ast* v) {
    if (!v) return NULL;
    char buf[64];
    switch (v->kind) {
        case AST_NUM:
            if (v->u.num.is_bigint && v->u.num.bigint_str) return strdup(v->u.num.bigint_str);
            if (v->u.num.is_float) {
                snprintf(buf, sizeof(buf), "%g", v->u.num.value);
            } else {
                snprintf(buf, sizeof(buf), "%lld", (long long)v->u.num.value);
            }
            return strdup(buf);
        case AST_STRING: {
            if (!v->u.string.value) return NULL;
            // 带引号还原（消费者的字符串分支就是判首字符是引号 ⇒ 必须带 ✓）
            size_t n = strlen(v->u.string.value);
            char* s = (char*)malloc(n + 3);
            if (!s) return NULL;
            s[0] = '"';
            memcpy(s + 1, v->u.string.value, n);
            s[n + 1] = '"';
            s[n + 2] = '\0';
            return s;
        }
        case AST_BOOL: return strdup(v->u.boolean ? "true" : "false");
        case AST_NULL: return strdup("null");
        case AST_UNARY: {
            // 一元符号常量（`const LEG_TODAY = -1` 的 `-1` 是 AST_UNARY(TOK_MINUS)，**不是** AST_NUM）
            //   旧的文本扫描链是原样摘录（"-1"），消费者再用 strtoll/atof 解析 ⇒ 这里必须对齐
            //   ✗ 漏掉它 ⇒ 文本侧拿不到 ⇒ const_value_strs 为 NULL ⇒ 跨模块读该常量得 null
            //   （数值和类型一起丢：`Calendar.LEG_TODAY` 实测打印 null，
            //     又因数组字面量退化 Array[any] 撞出「set_legend 参数类型不匹配」✓）
            if (v->u.unary.op == TOK_PLUS) {
                return ast_const_value_text(v->u.unary.operand);   // 一元正号 = 原值（不前缀 "+"，
                                                                  // 免把 "+0x1F" 交给 strtoll(…,10) 解析成 0 ✓）
            }
            if (v->u.unary.op != TOK_MINUS) return NULL;
            char* inner = ast_const_value_text(v->u.unary.operand);
            if (!inner) return NULL;
            size_t n = strlen(inner);
            char* s = (char*)malloc(n + 2);
            if (!s) { free(inner); return NULL; }
            s[0] = '-';
            memcpy(s + 1, inner, n + 1);
            free(inner);
            return s;
        }
        default: return NULL;
    }
}

// ============================================================================
// 默认参数的**常量折叠**（2026-10-17：修跨模块默认值）
// ----------------------------------------------------------------------------
// 背景：跨模块调用点拿不到被调函数的 AST，只能读符号表里的 `param_default_texts`，
//   而生成文本的 ast_const_value_text **只认字面量** ⇒ `= INFO` / `= Flags.X` / `= 10+20`
//   一律返回 NULL ⇒ 实参静默变 null（LenoLog 的 `level = INFO` 就这么踩的）。
// 这里在**定义模块**（编译期，AST 还在）把默认值折成字面量文本：
//   · 顶层 const / var 的初始值（递归，深度上限 8）
//   · enum 成员（`Flags.ALL`）
//   · 一元 ± / !、二元 + - * / % << >> & | ^、字符串拼接
// 折不出来的（函数调用、非本模块符号…）仍返回 NULL —— 与旧行为一致，但**不再覆盖绝大多数写法**。
// ⚠ 语义口径：跨模块默认值按**定义时**取值（同 C++/Python 的默认参数）；同模块仍按调用时求值
//   ⇒ 可变全局变量被改写后两边可能不同。默认值建议只用常量（本文件的口径）。
static Ast* g_fold_program = NULL;

typedef struct { int kind; long long i; double d; char* s; } FoldVal;
enum { FV_NONE = 0, FV_INT, FV_FLOAT, FV_STR, FV_BOOL, FV_NULL };

static FoldVal fv_none(void) { FoldVal v; v.kind = FV_NONE; v.i = 0; v.d = 0; v.s = NULL; return v; }

static Ast* fold_find_top_init(const char* name) {
    if (!g_fold_program || g_fold_program->kind != AST_BLOCK || !name) return NULL;
    for (int i = 0; i < g_fold_program->u.block.count; i++) {
        Ast* st = g_fold_program->u.block.items[i];
        Ast* d = (st && st->kind == AST_EXPORT && st->u.export.decl) ? st->u.export.decl : st;
        if (d && d->kind == AST_VAR_DECL && d->u.var_decl.name &&
            strcmp(d->u.var_decl.name, name) == 0) {
            return d->u.var_decl.init;
        }
    }
    return NULL;
}

static int fold_enum_member(const char* ename, const char* mname, long long* out) {
    if (!g_fold_program || !ename || !mname) return 0;
    for (int i = 0; i < g_fold_program->u.block.count; i++) {
        Ast* st = g_fold_program->u.block.items[i];
        Ast* d = (st && st->kind == AST_EXPORT && st->u.export.decl) ? st->u.export.decl : st;
        if (!d || d->kind != AST_ENUM_DEF || !d->u.enum_def.name) continue;
        if (strcmp(d->u.enum_def.name, ename) != 0) continue;
        for (int k = 0; k < d->u.enum_def.member_count; k++) {
            if (d->u.enum_def.member_names[k] &&
                strcmp(d->u.enum_def.member_names[k], mname) == 0) {
                *out = d->u.enum_def.member_values[k];
                return 1;
            }
        }
    }
    return 0;
}

static FoldVal fold_expr(Ast* v, int depth);

static int fold_is_numeric(FoldVal v) { return v.kind == FV_INT || v.kind == FV_FLOAT; }
static double fold_as_d(FoldVal v) { return v.kind == FV_INT ? (double)v.i : v.d; }
static void fold_free(FoldVal* v) { if (v->s) { free(v->s); v->s = NULL; } v->kind = FV_NONE; }

static FoldVal fold_expr(Ast* v, int depth) {
    FoldVal none = fv_none();
    if (!v || depth > 8) return none;
    switch (v->kind) {
        case AST_NUM: {
            FoldVal r = fv_none();
            if (v->u.num.is_bigint) return none;
            if (v->u.num.is_float) { r.kind = FV_FLOAT; r.d = v->u.num.value; }
            else { r.kind = FV_INT; r.i = (long long)v->u.num.value; }
            return r;
        }
        case AST_STRING: {
            FoldVal r = fv_none();
            if (!v->u.string.value) return none;
            r.kind = FV_STR;
            r.s = strdup(v->u.string.value);
            return r;
        }
        case AST_BOOL: { FoldVal r = fv_none(); r.kind = FV_BOOL; r.i = v->u.boolean ? 1 : 0; return r; }
        case AST_NULL: { FoldVal r = fv_none(); r.kind = FV_NULL; return r; }
        case AST_VAR: {
            Ast* init = fold_find_top_init(v->u.var.name);
            if (!init) return none;
            return fold_expr(init, depth + 1);
        }
        case AST_MODULE_ACCESS: {
            long long val = 0;
            if (fold_enum_member(v->u.module_access.module_name,
                                 v->u.module_access.member_name, &val)) {
                FoldVal r = fv_none(); r.kind = FV_INT; r.i = val; return r;
            }
            return none;
        }
        case AST_FIELD_ACCESS: {
            Ast* obj = v->u.field_access.obj;
            long long val = 0;
            if (obj && obj->kind == AST_VAR &&
                fold_enum_member(obj->u.var.name, v->u.field_access.field_name, &val)) {
                FoldVal r = fv_none(); r.kind = FV_INT; r.i = val; return r;
            }
            return none;
        }
        case AST_UNARY: {
            if (v->u.unary.is_postfix) return none;
            FoldVal a = fold_expr(v->u.unary.operand, depth + 1);
            if (v->u.unary.op == TOK_NOT) {
                if (a.kind == FV_BOOL) { a.i = a.i ? 0 : 1; return a; }
                fold_free(&a);
                return none;
            }
            if (!fold_is_numeric(a)) { fold_free(&a); return none; }
            if (v->u.unary.op == TOK_MINUS) {
                if (a.kind == FV_INT) a.i = -a.i; else a.d = -a.d;
                return a;
            }
            if (v->u.unary.op == TOK_PLUS) return a;
            fold_free(&a);
            return none;
        }
        case AST_BINOP: {
            FoldVal a = fold_expr(v->u.binop.l, depth + 1);
            FoldVal b = fold_expr(v->u.binop.r, depth + 1);
            FoldVal r = fv_none();
            LenoTokenType op = v->u.binop.op;
            if (a.kind == FV_STR && b.kind == FV_STR && op == TOK_PLUS) {
                size_t la = strlen(a.s), lb = strlen(b.s);
                r.kind = FV_STR;
                r.s = (char*)malloc(la + lb + 1);
                if (r.s) {
                    memcpy(r.s, a.s, la);
                    memcpy(r.s + la, b.s, lb);
                    r.s[la + lb] = '\0';
                }
                fold_free(&a); fold_free(&b);
                return r;
            }
            if (!fold_is_numeric(a) || !fold_is_numeric(b)) {
                fold_free(&a); fold_free(&b);
                return none;
            }
            int use_float = (a.kind == FV_FLOAT || b.kind == FV_FLOAT);
            if (!use_float) {
                long long x = a.i, y = b.i;
                switch (op) {
                    case TOK_PLUS:  r.kind = FV_INT; r.i = x + y; break;
                    case TOK_MINUS: r.kind = FV_INT; r.i = x - y; break;
                    case TOK_STAR:  r.kind = FV_INT; r.i = x * y; break;
                    case TOK_SLASH: if (y == 0) { fold_free(&a); fold_free(&b); return none; } r.kind = FV_INT; r.i = x / y; break;
                    case TOK_MOD:   if (y == 0) { fold_free(&a); fold_free(&b); return none; } r.kind = FV_INT; r.i = x % y; break;
                    case TOK_SHL:   r.kind = FV_INT; r.i = (y >= 0 && y < 63) ? (x << y) : 0; break;
                    case TOK_SHR:   r.kind = FV_INT; r.i = (y >= 0 && y < 63) ? (x >> y) : 0; break;
                    case TOK_BITAND: r.kind = FV_INT; r.i = x & y; break;
                    case TOK_BITOR:  r.kind = FV_INT; r.i = x | y; break;
                    case TOK_BITXOR: r.kind = FV_INT; r.i = x ^ y; break;
                    default: fold_free(&a); fold_free(&b); return none;
                }
            } else {
                double x = fold_as_d(a), y = fold_as_d(b);
                r.kind = FV_FLOAT;
                switch (op) {
                    case TOK_PLUS:  r.d = x + y; break;
                    case TOK_MINUS: r.d = x - y; break;
                    case TOK_STAR:  r.d = x * y; break;
                    case TOK_SLASH: if (y == 0.0) { fold_free(&a); fold_free(&b); return none; } r.d = x / y; break;
                    default: fold_free(&a); fold_free(&b); return none;
                }
            }
            fold_free(&a);
            fold_free(&b);
            return r;
        }
        default: return none;
    }
}

static char* fold_text_quoted(const char* s) {
    size_t n = strlen(s);
    char* out = (char*)malloc(n * 4 + 3);
    if (!out) return NULL;
    size_t o = 0;
    out[o++] = '"';
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"':  out[o++] = '\\'; out[o++] = '"';  break;
            case '\\': out[o++] = '\\'; out[o++] = '\\'; break;
            case '\n': out[o++] = '\\'; out[o++] = 'n';  break;
            case '\t': out[o++] = '\\'; out[o++] = 't';  break;
            case '\r': out[o++] = '\\'; out[o++] = 'r';  break;
            default:   out[o++] = (char)c; break;
        }
    }
    out[o++] = '"';
    out[o] = '\0';
    return out;
}

// 折出字面量文本；折不出来返回 NULL（调用方保持旧行为：跨模块该实参为 null）
static char* ast_default_text(Ast* v) {
    FoldVal f = fold_expr(v, 0);
    char buf[64];
    char* out = NULL;
    switch (f.kind) {
        case FV_INT:
            snprintf(buf, sizeof(buf), "%lld", (long long)f.i);
            out = strdup(buf);
            break;
        case FV_FLOAT:
            snprintf(buf, sizeof(buf), "%g", f.d);
            // 消费者按"含 . / e"判浮点 ⇒ 2.0 必须写成 2.0，不能退化成 2
            if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'E')) {
                size_t n = strlen(buf);
                snprintf(buf + n, sizeof(buf) - n, ".0");
            }
            out = strdup(buf);
            break;
        case FV_STR:  out = fold_text_quoted(f.s ? f.s : ""); break;
        case FV_BOOL: out = strdup(f.i ? "true" : "false"); break;
        case FV_NULL: out = strdup("null"); break;
        default:      out = NULL; break;
    }
    fold_free(&f);
    return out;
}

// 该类型名是否是"泛型形参"（本 struct 的 T/U… 或本方法的）⇒ 返回形参名，否则 NULL ✓
//   为什么要单独认它：泛型形参在符号表里**不是聚合类型**，而是 TYPE_GENERIC_PARAM + 形参名
//   （扫描链经 mod_resolve_param_type 的**唯一实现**这么归，见 scan_struct.inc:335/369）
//   ⇒ AST 给的 `struct T` 必须翻译过来，否则跨模块调用报
//     「push 第 1 个参数类型不匹配: 期望 struct T, 实际 int」✗（8 个泛型用例）
static const char* ast_type_param_name(Ast* sd, Ast* fn, TypeInfo* ti) {
    if (!ti || !ti->struct_name) return NULL;
    const char* want = ti->struct_name;
    if (sd && sd->u.struct_def.type_params) {
        for (int i = 0; i < sd->u.struct_def.type_param_count; i++) {
            if (sd->u.struct_def.type_params[i] && strcmp(sd->u.struct_def.type_params[i], want) == 0)
                return sd->u.struct_def.type_params[i];
        }
    }
    if (fn && fn->u.func.type_params) {
        for (int i = 0; i < fn->u.func.type_param_count; i++) {
            if (fn->u.func.type_params[i] && strcmp(fn->u.func.type_params[i], want) == 0)
                return fn->u.func.type_params[i];
        }
    }
    return NULL;
}

// ---- struct / face 的"扁平元信息"接管 ----
//   为什么只接管这几项：structs[] / faces[] 的主体是**结构体数组**（fields / methods），
//   其中含 TypeInfo* ⇒ 触碰表示层（见 var 那段结论）✗；
//   而泛型形参名、impl 名这些是**纯字符串数组 + 计数**，与 AST 同一节点 ⇒ 天然同源，
//   可以安全接管 ✓（计数必须与它的平行数组一起换 —— 本迁移反复验证的规律 ✓）
static void ast_fill_one_struct_meta(ModuleSymbolTable* table, Ast* sd, int is_exported) {
    if (!sd || !sd->u.struct_def.name) return;
    ModuleStructSymbol* sym = module_symbol_table_find_struct(table, sd->u.struct_def.name);

    // 条目已存在（scan_struct 仍在建表）⇒ **任何阶段都只覆盖"扁平元信息"**（泛型形参名 / impl 名）。
    //   为什么 phase==1（语义之后）**也不**整体覆盖字段/方法（2026-10-01 定案，实测抓到 3 个回归）：
    //     · AST 的 TypeInfo 与符号表那套是**两套表示层**（后者随 .lenosymc 往返、被语义/代码生成直接读）
    //       ⇒ 换指针/换数组会让消费者读到"另一个世界"的东西 ✗
    //     · 具体症状（`--export-diff` 同批发现，均为全新编译才复现 ⇒ 缓存掩盖了它）：
    //       - generic_face_mid.leno(23,5) 「返回类型不匹配：期望 string，实际 any」
    //         （User 的方法表被换掉 ⇒ fmt 查不到 ⇒ 退化成 any ✗）
    //       - test_plane_war_headless 多出 [struct与null比较] 警告
    //         （fields[i].nullable 被 AST 侧覆盖 ⇒ 丢了可空性 ✗）
    //     · 而当初扫描链那份本来就是正确的，再覆盖一次纯属自伤 ✗
    //       （2026-10-01：scan_struct.inc 已整文件退役，建表由本文件的建表路径承担；
    //        这里"条目已存在就不碰 fields/methods"的判据**仍然保留** —— 它对 func/var
    //        那些仍由扫描链产出的类同样成立，且能挡住"两套表示层互踩"✗）
    if (sym) {
        int tpc = sd->u.struct_def.type_param_count;
        if (tpc >= 0 && sd->u.struct_def.type_params) {
            char** tpn = (char**)malloc(sizeof(char*) * (tpc > 0 ? (size_t)tpc : 1));
            if (tpn) {
                for (int i = 0; i < tpc; i++) {
                    tpn[i] = sd->u.struct_def.type_params[i]
                                 ? strdup(sd->u.struct_def.type_params[i]) : NULL;
                }
                if (sym->type_param_names) {
                    for (int i = 0; i < sym->type_param_count; i++) free(sym->type_param_names[i]);
                    free(sym->type_param_names);
                }
                sym->type_param_count = tpc;
                sym->type_param_names = tpn;
            }
        }
        int ic = sd->u.struct_def.impl_count;
        if (ic >= 0 && sd->u.struct_def.impl_names) {
            char** inn = (char**)malloc(sizeof(char*) * (ic > 0 ? (size_t)ic : 1));
            if (inn) {
                for (int i = 0; i < ic; i++) {
                    inn[i] = sd->u.struct_def.impl_names[i]
                                 ? strdup(sd->u.struct_def.impl_names[i]) : NULL;
                }
                if (sym->impl_names) {
                    for (int i = 0; i < sym->impl_count; i++) free(sym->impl_names[i]);
                    free(sym->impl_names);
                }
                sym->impl_count = ic;
                sym->impl_names = inn;
            }
        }
        return;
    }

    // 到这里 = 语义之后（phase 1，类型已完整）或条目不存在（建表）⇒ 整体搬字段与方法 ✓
    {
        int fc = sd->u.struct_def.field_count;
        int mc = sd->u.struct_def.method_count;
        if (fc < 0 || mc < 0) return;
        ModuleStructField* fields = (ModuleStructField*)calloc((size_t)(fc > 0 ? fc : 1), sizeof(ModuleStructField));
        ModuleStructMethod* methods = (ModuleStructMethod*)calloc((size_t)(mc > 0 ? mc : 1), sizeof(ModuleStructMethod));
        if (!fields || !methods) {
            free(fields);
            free(methods);
            return;
        }
        for (int i = 0; i < fc; i++) {
            fields[i].name = (sd->u.struct_def.field_names && sd->u.struct_def.field_names[i])
                                 ? strdup(sd->u.struct_def.field_names[i]) : NULL;
            TypeInfo* ti = sd->u.struct_def.field_types ? sd->u.struct_def.field_types[i] : NULL;
            fields[i].element_type = TYPE_PTR;
            const char* f_gname = ast_type_param_name(sd, NULL, ti);
            if (ti && f_gname) {
                // 泛型形参字段（`struct Pair[K,V] { K first }`）：与扫描链**同一口径**
                //   （scan_struct.inc:875-880）：type = TYPE_GENERIC_PARAM、struct_name 留空、
                //   **名字放进 type_info**（type_generic_param）—— 消费方优先读 type_info ✓
                //   缺了它 ⇒ 跨模块构造报「字段 'first' 类型不匹配: 期望 'struct K'，实际 'string'」✗
                fields[i].type = TYPE_GENERIC_PARAM;
                fields[i].struct_name = NULL;
                fields[i].type_info = type_generic_param(f_gname);
                fields[i].nullable = ti->nullable;
                fields[i].line = ti->line;
            } else if (ti) {
                fields[i].type = ast_kind_of(table, ti);
                fields[i].struct_name = ti->struct_name ? strdup(ti->struct_name) : NULL;
                if (ti->element_type) {
                    fields[i].element_type = ast_kind_of(table, ti->element_type);
                    fields[i].element_struct_name = ti->element_type->struct_name
                        ? strdup(ti->element_type->struct_name) : NULL;
                }
                fields[i].type_info = type_copy(ti);
                if (fields[i].type_info) ast_fix_agg_kind(table, fields[i].type_info);
                fields[i].nullable = ti->nullable;
                fields[i].line = ti->line;
            } else {
                fields[i].type = TYPE_ANY;
            }
            fields[i].is_private = sd->u.struct_def.field_private ? sd->u.struct_def.field_private[i] : 0;
        }
        for (int i = 0; i < mc; i++) {
            Ast* fn = sd->u.struct_def.methods ? sd->u.struct_def.methods[i] : NULL;
            if (!fn) continue;
            // ⚠ 方法名必须是 **`Struct::方法名`** 全名（2026-10-01 修）：
            //   符号表里方法的键就是这个格式（scan_struct.inc:275 同款），
            //   而 `module_symbol_table_find_struct_method` 也按 "%s::%s" 查
            //   ⇒ 这里存裸名会让所有跨模块方法解析失败（实测症状：
            //      `类型 'struct User' 没有方法 'fmt'` ✗）
            if (fn->u.func.name) {
                char mkey[256];
                snprintf(mkey, sizeof(mkey), "%s::%s", sd->u.struct_def.name, fn->u.func.name);
                methods[i].name = strdup(mkey);
            } else {
                methods[i].name = NULL;
            }
            TypeInfo* rt = fn->u.func.return_type;
            const char* rt_gname = ast_type_param_name(sd, fn, rt);
            if (rt_gname) {
                // 返回泛型形参：符号表口径是 kind + 形参名（不是聚合类型）✓
                methods[i].return_type = TYPE_GENERIC_PARAM;
                methods[i].return_struct_name = NULL;
                methods[i].return_type_param_name = strdup(rt_gname);
                methods[i].return_generic_count = 0;
                methods[i].return_type_info = NULL;
            } else {
                // ⚠ 必须用**完整解析副本**（别名整体展开）：只取 kind 会丢元素/键值类型，
                //   而且**扁平三元组**（return_type / return_struct_name / return_type_info）
                //   必须同源 ⇒ 名字也从解析后的副本取（别名指向 Dict 时名字为空 ✓）
                TypeInfo* rti = ast_resolved_copy(table, rt, 0);
                methods[i].return_type = rti ? rti->kind : TYPE_ANY;
                methods[i].return_struct_name = (rti && rti->struct_name) ? strdup(rti->struct_name) : NULL;
                methods[i].return_type_info = rti;
            }
            int pc = fn->u.func.pcnt;
            methods[i].param_count = pc;
            // v36：默认参数（`default_count` + 逐参默认值文本）——
            //   `fn` 是**建表时**（self 尚未前置）的方法 AST ⇒ pc 就是"不含 self 的真实参数个数"，
            //   与 param_defaults 的下标天然对齐（与 ModuleFuncSymbol 同一套还原函数 ast_const_value_text ✓）
            methods[i].default_count = fn->u.func.default_count;
            if (pc > 0) {
                methods[i].param_default_texts = (char**)calloc((size_t)pc, sizeof(char*));
                if (methods[i].param_default_texts && fn->u.func.param_defaults) {
                    for (int k = 0; k < pc; k++) {
                        if (fn->u.func.param_defaults[k]) {
                            // 同 ast_fill_one_func：struct 方法的默认值也要折叠
                            methods[i].param_default_texts[k] =
                                ast_default_text(fn->u.func.param_defaults[k]);
                        }
                    }
                }
            }
            if (pc > 0 && fn->u.func.param_types) {
                TypeKind* pts = (TypeKind*)malloc(sizeof(TypeKind) * pc);
                char** psn = (char**)malloc(sizeof(char*) * pc);
                char** pg = (char**)calloc((size_t)pc, sizeof(char*));
                // ★ 2026-12-02（M15 第二段，v52）：完整参数类型 —— 方法侧同款缺陷
                //   （`func load(Array[SongRow] jobs)` 跨模块只剩裸 `Array` ⇒ 检查整类跳过）
                TypeInfo** pinfos = (TypeInfo**)calloc((size_t)pc, sizeof(TypeInfo*));
                if (pts && psn && pg && pinfos) {
                    for (int k = 0; k < pc; k++) {
                        TypeInfo* ti = fn->u.func.param_types[k];
                        const char* gname = ast_type_param_name(sd, fn, ti);
                        if (gname) {
                            pts[k] = TYPE_GENERIC_PARAM;
                            psn[k] = NULL;
                            pg[k] = strdup(gname);
                            pinfos[k] = NULL;   // 泛型形参：消费方跳过该位
                        } else {
                            pts[k] = ast_kind_of(table, ti);
                            psn[k] = (ti && ti->struct_name) ? strdup(ti->struct_name) : NULL;
                            pinfos[k] = ast_resolved_copy_deep(table, ti, 0);
                        }
                    }
                    methods[i].param_types = pts;
                    methods[i].param_struct_names = psn;
                    methods[i].param_generic_names = pg;
                    methods[i].param_type_infos = pinfos;
                } else {
                    free(pts);
                    free(psn);
                    free(pg);
                    if (pinfos) {
                        for (int k = 0; k < pc; k++) {
                            if (pinfos[k]) type_free(pinfos[k]);
                        }
                        free(pinfos);
                    }
                }
            }
            // ★ v55：方法自己的类型形参名（跨模块 `u.idf[SongRow](...)` 显式实参代入用）
            if (fn->u.func.type_param_count > 0 && fn->u.func.type_params) {
                int mtp = fn->u.func.type_param_count;
                methods[i].type_param_names = (char**)calloc((size_t)mtp, sizeof(char*));
                if (methods[i].type_param_names) {
                    methods[i].type_param_count = mtp;
                    for (int ti = 0; ti < mtp; ti++) {
                        methods[i].type_param_names[ti] = fn->u.func.type_params[ti]
                            ? strdup(fn->u.func.type_params[ti]) : NULL;
                    }
                }
                // ★ 2026-12-04（压测，v58）：方法自己的类型形参**约束**（跨模块调用点校验用）
                if (fn->u.func.type_param_constraints) {
                    methods[i].type_param_constraints =
                        (char**)calloc((size_t)mtp, sizeof(char*));
                    if (methods[i].type_param_constraints) {
                        for (int ti = 0; ti < mtp; ti++) {
                            if (fn->u.func.type_param_constraints[ti]) {
                                methods[i].type_param_constraints[ti] =
                                    strdup(fn->u.func.type_param_constraints[ti]);
                            }
                        }
                    }
                }
            }
            // v38：参数列表文本（悬停/参数提示用）——与 ModuleFuncSymbol 同一套重建
            //   （`param_types`+`param_struct_names` 表达不了元素类型 ⇒ `Array[Button]` 只能是 `Array`）
            //   ⚠ pc 是"不含 self"的真实参数个数（见上面 v36 的注释）⇒ 文本也不含 self ✓
            methods[i].param_text = ast_func_param_text(fn);
            methods[i].line = fn->line;
            methods[i].is_async = fn->u.func.is_async;
            methods[i].is_private = fn->u.func.is_private;
            methods[i].is_mut = fn->u.func.is_mut;   // v45：跨模块判 WARN_ITER_MUTATE
        }
        if (sym) {
            // 整组覆盖（phase 1）：构造出来的数组**所有权交给符号表** ⇒ 这里不要释放 ✓
            sym->field_count = fc;
            sym->fields = fields;
            sym->method_count = mc;
            sym->methods = methods;
            sym->is_exported = is_exported;   // ★ 2026-11-28：覆盖导出标记
            int tpc2 = sd->u.struct_def.type_param_count;
            sym->type_param_count = tpc2;
            if (sd->u.struct_def.type_params && tpc2 >= 0) {
                char** tpn2 = (char**)malloc(sizeof(char*) * (tpc2 > 0 ? (size_t)tpc2 : 1));
                if (tpn2) {
                    for (int i = 0; i < tpc2; i++) {
                        tpn2[i] = sd->u.struct_def.type_params[i]
                                      ? strdup(sd->u.struct_def.type_params[i]) : NULL;
                    }
                    sym->type_param_names = tpn2;
                }
            }
            if (sd->u.struct_def.impl_names) {
                int ic2 = sd->u.struct_def.impl_count;
                char** inn2 = (char**)malloc(sizeof(char*) * (ic2 > 0 ? (size_t)ic2 : 1));
                if (inn2) {
                    for (int i = 0; i < ic2; i++) {
                        inn2[i] = sd->u.struct_def.impl_names[i]
                                      ? strdup(sd->u.struct_def.impl_names[i]) : NULL;
                    }
                    sym->impl_count = ic2;
                    sym->impl_names = inn2;
                }
            }
            return;
        }
        // 建表（条目不存在）：add_struct 内部复制 ⇒ 随后释放本地构造 ✓
        module_symbol_table_add_struct(table, sd->u.struct_def.name, fc, fields, mc, methods, 0,
                                       sd->u.struct_def.type_param_count, sd->u.struct_def.type_params,
                                       is_exported);
        // ★ 2026-11-07：泛型约束名也要进符号表（跨模块 new 校验用）
        module_symbol_table_set_struct_constraints(table, sd->u.struct_def.name,
                                                   sd->u.struct_def.type_param_count,
                                                   sd->u.struct_def.type_param_constraints);
        // ⚠ impl 必须单独设置（add_struct 的形参里没有它，见 module_symbol_table.h 的说明）：
        //   缺了它 ⇒ 语义判不出"该 struct 实现了哪个 face" ⇒ 经 face 的方法解析整条路径走不到 ✗
        module_symbol_table_set_struct_impls(table, sd->u.struct_def.name,
                                            sd->u.struct_def.impl_count, sd->u.struct_def.impl_names);
        // ⚠ 关联常量同理（add_struct 也没有 const 形参）：
        //   缺了它 ⇒ 跨模块引用 `spl.Splitter.HORIZONTAL` 报
        //   「struct 'Splitter' 没有字段 'HORIZONTAL'」✗（plane_war 冷跑的下一批错误）
        if (sd->u.struct_def.const_count > 0) {
            int cc = sd->u.struct_def.const_count;
            char** cnames = (char**)calloc((size_t)cc, sizeof(char*));
            char** cvals = (char**)calloc((size_t)cc, sizeof(char*));
            if (cnames && cvals) {
                for (int i = 0; i < cc; i++) {
                    cnames[i] = (sd->u.struct_def.const_names && sd->u.struct_def.const_names[i])
                                   ? strdup(sd->u.struct_def.const_names[i]) : NULL;
                    cvals[i] = (sd->u.struct_def.const_values && sd->u.struct_def.const_values[i])
                                   ? ast_const_value_text(sd->u.struct_def.const_values[i]) : NULL;
                }
                module_symbol_table_set_struct_consts(table, sd->u.struct_def.name, cc, cnames, cvals);
                for (int i = 0; i < cc; i++) {
                    free(cnames[i]);
                    free(cvals[i]);
                }
            }
            free(cnames);
            free(cvals);
        }
        for (int i = 0; i < fc; i++) {
            free(fields[i].name);
            free(fields[i].struct_name);
            free(fields[i].element_struct_name);
            if (fields[i].type_info) type_free(fields[i].type_info);
        }
        for (int i = 0; i < mc; i++) {
            free(methods[i].name);
            free(methods[i].return_struct_name);
            if (methods[i].return_type_info) type_free(methods[i].return_type_info);
            if (methods[i].param_generic_names) {
                for (int k = 0; k < methods[i].param_count; k++) free(methods[i].param_generic_names[k]);
                free(methods[i].param_generic_names);
            }
            if (methods[i].param_struct_names) {
                for (int k = 0; k < methods[i].param_count; k++) free(methods[i].param_struct_names[k]);
                free(methods[i].param_struct_names);
            }
            if (methods[i].param_default_texts) {   // v36：同上，add_struct 已深拷贝
                for (int k = 0; k < methods[i].param_count; k++) free(methods[i].param_default_texts[k]);
                free(methods[i].param_default_texts);
            }
            free(methods[i].param_text);   // v38：add_struct 已 strdup ⇒ 本地副本释放 ✓
            free(methods[i].param_types);
            // v52：完整参数类型（add_struct 已 type_copy ⇒ 本地副本逐个释放）
            if (methods[i].param_type_infos) {
                for (int k = 0; k < methods[i].param_count; k++) {
                    if (methods[i].param_type_infos[k]) type_free(methods[i].param_type_infos[k]);
                }
                free(methods[i].param_type_infos);
            }
        }
        free(fields);
        free(methods);
    }
}

// ============================================================================
// 跨模块 extend 登记（2026-11-02，见 LenoDocsSrc/site/struct_extend_设计草案.html 第 12 节）
// ----------------------------------------------------------------------------
// 只处理**跨模块**写法（`extend player.Player`）：同文件的 extend 在语义阶段就并进
// 目标 struct 的 methods 数组了，不需要进符号表。
// ⚠ 这里不解析目标模块（那是 import 时的事）：只登记"本模块扩展了 类型 X 的哪些方法"，
//   由导入方决定如何与目标模块的符号合并 ✓
// ============================================================================
static void ast_fill_one_extend(ModuleSymbolTable* table, Ast* ext) {
    if (!table || !ext || ext->kind != AST_EXTEND_DEF) return;
    if (!ext->u.extend_def.module_name) return;      // 同文件 extend：不进符号表
    if (!ext->u.extend_def.type_name) return;
    int n = ext->u.extend_def.method_count;
    if (n <= 0) return;

    ModuleStructMethod* ms = (ModuleStructMethod*)calloc((size_t)n, sizeof(ModuleStructMethod));
    if (!ms) return;
    int real = 0;
    for (int i = 0; i < n; i++) {
        Ast* fn = ext->u.extend_def.methods[i];
        if (!fn || fn->kind != AST_FUNC_DEF || !fn->u.func.name) continue;
        ModuleStructMethod* m = &ms[real++];
        m->name = strdup(fn->u.func.name);
        m->line = fn->line;
        m->is_async = fn->u.func.is_async;
        m->is_private = fn->u.func.is_private;
        // ★ v55：扩展方法自己的类型形参名（跨模块显式实参代入用；口径同 struct 方法）
        if (fn->u.func.type_param_count > 0 && fn->u.func.type_params) {
            int mtp = fn->u.func.type_param_count;
            m->type_param_names = (char**)calloc((size_t)mtp, sizeof(char*));
            if (m->type_param_names) {
                m->type_param_count = mtp;
                for (int ti = 0; ti < mtp; ti++) {
                    m->type_param_names[ti] = fn->u.func.type_params[ti]
                        ? strdup(fn->u.func.type_params[ti]) : NULL;
                }
            }
            // ★ 2026-12-04（压测，v58）：扩展方法自己的类型形参约束（同 struct 方法）
            if (fn->u.func.type_param_constraints) {
                m->type_param_constraints = (char**)calloc((size_t)mtp, sizeof(char*));
                if (m->type_param_constraints) {
                    for (int ti = 0; ti < mtp; ti++) {
                        if (fn->u.func.type_param_constraints[ti]) {
                            m->type_param_constraints[ti] =
                                strdup(fn->u.func.type_param_constraints[ti]);
                        }
                    }
                }
            }
        }
        m->return_type = fn->u.func.return_type ? fn->u.func.return_type->kind : TYPE_ANY;
        m->return_struct_name = (fn->u.func.return_type && fn->u.func.return_type->struct_name)
                                    ? strdup(fn->u.func.return_type->struct_name) : NULL;
        m->param_count = fn->u.func.pcnt;
        // ★ 2026-11-04：默认参数也要带进符号表 —— 否则**跨模块调用点**省略默认参数时
        //   无从补齐：codegen 拿到 msm=NULL / 没有 param_default_texts ⇒ 发 nil，
        //   运行期形参是 null（实测 `extend` 的 `func dmg(int n = 5)`，`p.dmg()` 在
        //   方法体里报「减法: null 不能参与运算」，而 --check 是过的 ✗）。
        //   口径与 struct 方法（ast_fill_one_struct_meta）完全一致：按参数下标对齐、
        //   用 ast_default_text 折叠成字面量文本 ✓
        m->default_count = fn->u.func.default_count;
        if (fn->u.func.pcnt > 0) {
            m->param_types = (TypeKind*)calloc((size_t)fn->u.func.pcnt, sizeof(TypeKind));
            if (m->param_types) {
                for (int k = 0; k < fn->u.func.pcnt; k++) {
                    TypeInfo* pt = fn->u.func.param_types ? fn->u.func.param_types[k] : NULL;
                    m->param_types[k] = pt ? pt->kind : TYPE_ANY;
                }
            }
            // ★ 2026-11-04：聚合类型参数名也要带进符号表。`T` 在扩展模块里被解析成
            //   TYPE_STRUCT("T") —— 调用方需要知道它是**目标 struct 的类型参数**还是真 struct，
            //   否则 `wrap(T x)` 的跨模块调用会被判成「期望 struct, 实际 int」（实测 ✗）。
            //   这里按原样记下 struct_name，由 semantic_register_extends_from_module 对照
            //   目标类型的 type_params 决定是否转成 TYPE_GENERIC_PARAM ✓
            m->param_struct_names = (char**)calloc((size_t)fn->u.func.pcnt, sizeof(char*));
            if (m->param_struct_names && fn->u.func.param_types) {
                for (int k = 0; k < fn->u.func.pcnt; k++) {
                    TypeInfo* pt = fn->u.func.param_types[k];
                    if (pt && pt->struct_name) {
                        m->param_struct_names[k] = strdup(pt->struct_name);
                    }
                }
            }
            m->param_default_texts = (char**)calloc((size_t)fn->u.func.pcnt, sizeof(char*));
            if (m->param_default_texts && fn->u.func.param_defaults) {
                for (int k = 0; k < fn->u.func.pcnt; k++) {
                    if (fn->u.func.param_defaults[k]) {
                        m->param_default_texts[k] = ast_default_text(fn->u.func.param_defaults[k]);
                    }
                }
            }
            // ★ 2026-12-02（v52，M15 同款）：完整参数类型 —— `Array[SongRow]` 的元素类型
            //   只有它带得过来（Kind + 聚合名只能给裸 `Array`）。方法自己的泛型形参位
            //   （`func wrap[T](T x)`）存 NULL，消费方跳过该位 ✓
            m->param_type_infos = (TypeInfo**)calloc((size_t)fn->u.func.pcnt, sizeof(TypeInfo*));
            if (m->param_type_infos && fn->u.func.param_types) {
                for (int k = 0; k < fn->u.func.pcnt; k++) {
                    TypeInfo* pt = fn->u.func.param_types[k];
                    if (pt && !ast_type_param_name(NULL, fn, pt)) {
                        m->param_type_infos[k] = ast_resolved_copy_deep(table, pt, 0);
                    }
                }
            }
        }
    }
    if (real > 0) {
        module_symbol_table_add_extend(table, ext->u.extend_def.module_name,
                                       ext->u.extend_def.type_name, real, ms);
    }
    // add_extend 内部深拷贝 ⇒ 临时的释放掉（与 ast_fill_one_struct_meta 同口径 ✓）
    for (int i = 0; i < real; i++) {
        free(ms[i].name);
        free(ms[i].return_struct_name);
        free(ms[i].param_types);
        if (ms[i].param_struct_names) {
            for (int k = 0; k < ms[i].param_count; k++) free(ms[i].param_struct_names[k]);
            free(ms[i].param_struct_names);
        }
        if (ms[i].param_default_texts) {
            for (int k = 0; k < ms[i].param_count; k++) free(ms[i].param_default_texts[k]);
            free(ms[i].param_default_texts);
        }
        // v52：完整参数类型（add_extend 已 type_copy ⇒ 本地副本逐个释放）
        if (ms[i].param_type_infos) {
            for (int k = 0; k < ms[i].param_count; k++) {
                if (ms[i].param_type_infos[k]) type_free(ms[i].param_type_infos[k]);
            }
            free(ms[i].param_type_infos);
        }
        // v55：方法自己的类型形参名（本地临时副本）
        if (ms[i].type_param_names) {
            for (int k = 0; k < ms[i].type_param_count; k++) free(ms[i].type_param_names[k]);
            free(ms[i].type_param_names);
        }
    }
    free(ms);
}

static void ast_fill_one_face_meta(ModuleSymbolTable* table, Ast* fd, int is_exported) {
    if (!fd || !fd->u.face_def.name) return;
    ModuleFaceSymbol* sym = module_symbol_table_find_face(table, fd->u.face_def.name);
    if (sym) {
        sym->type_param_count = fd->u.face_def.type_param_count;   // 已有条目 ⇒ 只覆盖这项（无平行数组 ✓）
        sym->is_exported = is_exported;   // ★ 2026-11-28：多轮填充时同样刷新可见性
        return;
    }
    // ★ 建表路径（scan_face.inc 退役的前提）：把 methods 数组整体建出来 ✓
    int mc = fd->u.face_def.method_count;
    if (mc < 0) return;
    ModuleFaceMethodSymbol* methods =
        (ModuleFaceMethodSymbol*)calloc((size_t)(mc > 0 ? mc : 1), sizeof(ModuleFaceMethodSymbol));
    if (!methods) return;
    for (int i = 0; i < mc; i++) {
        methods[i].name = (fd->u.face_def.method_names && fd->u.face_def.method_names[i])
                              ? strdup(fd->u.face_def.method_names[i]) : NULL;
        TypeInfo* rt = fd->u.face_def.method_return_types ? fd->u.face_def.method_return_types[i] : NULL;
        methods[i].return_type = ast_kind_of(table, rt);
        methods[i].return_struct_name = (rt && rt->struct_name) ? strdup(rt->struct_name) : NULL;
        int pc = fd->u.face_def.method_param_counts ? fd->u.face_def.method_param_counts[i] : 0;
        methods[i].param_count = pc;
        if (pc > 0 && fd->u.face_def.method_param_types && fd->u.face_def.method_param_types[i]) {
            TypeKind* pts = (TypeKind*)malloc(sizeof(TypeKind) * pc);
            char** psn = (char**)malloc(sizeof(char*) * pc);
            // ★ 2026-12-02（M15 第三段，v53）：完整参数类型（face 方法侧同款缺陷）
            TypeInfo** pinfos = (TypeInfo**)calloc((size_t)pc, sizeof(TypeInfo*));
            if (pts && psn && pinfos) {
                for (int k = 0; k < pc; k++) {
                    TypeInfo* ti = fd->u.face_def.method_param_types[i][k];
                    // ★ 泛型 face 的形参占位必须翻成 TYPE_GENERIC_PARAM（2026-10-02 修，
                    //   由 examples 全量扫描抓出：`test_generic_use_face.leno`）：
                    //   `face Comparable[T] { func compareTo(T other): int }` 里 `T` 在 AST 中是
                    //   **TYPE_STRUCT 占位**（struct_name="T"）⇒ 直接落表的话，
                    //   ★ 2026-10-03 产生端根治：parser 的 face 声明现在会把 `T` 直接转成
                    //     TYPE_GENERIC_PARAM ✓ ⇒ 这条占位兼容只兜**外部/旧缓存**来的 AST ✓
                    //   `semantic_type_utils.c:552` 的**跨模块 face 形参检查**会把它当真类型比：
                    //   「compareTo 第 1 个参数类型不匹配: 期望 struct T, 实际 int」✗
                    //   为什么这是 S10 回归：迁移前扫描器 `mod_resolve_param_type` 对**认不出的名字
                    //   一律记 TYPE_ANY**（宁漏不误报），而它给 face 传的 type_param_names 是 NULL
                    //   ⇒ `T` 当时就是 ANY ⇒ 消费方跳过 ✓；AST 侧"什么名字都当 struct"⇒ 退化了 ✗
                    //   记成 TYPE_GENERIC_PARAM 后两边都对：跨模块检查经
                    //   `type_is_compatible`（type.c:840 泛型通配）跳过；同文件检查在
                    //   `semantic_type_utils.c:491` 显式跳过泛型 ✓
                    const char* gname = NULL;
                    if (ti && ti->struct_name && fd->u.face_def.type_params) {
                        for (int tp = 0; tp < fd->u.face_def.type_param_count; tp++) {
                            if (fd->u.face_def.type_params[tp] &&
                                strcmp(ti->struct_name, fd->u.face_def.type_params[tp]) == 0) {
                                gname = ti->struct_name;
                                break;
                            }
                        }
                    }
                    if (gname) {
                        pts[k] = TYPE_GENERIC_PARAM;
                        psn[k] = NULL;
                        pinfos[k] = NULL;   // 泛型形参：消费方跳过该位
                    } else {
                        pts[k] = ast_kind_of(table, ti);
                        psn[k] = (ti && ti->struct_name) ? strdup(ti->struct_name) : NULL;
                        pinfos[k] = ast_resolved_copy_deep(table, ti, 0);
                    }
                }
                methods[i].param_types = pts;
                methods[i].param_struct_names = psn;
                methods[i].param_type_infos = pinfos;
            } else {
                free(pts);
                free(psn);
                if (pinfos) {
                    for (int k = 0; k < pc; k++) {
                        if (pinfos[k]) type_free(pinfos[k]);
                    }
                    free(pinfos);
                }
            }
        }
    }
    // add_face 内部复制（与扫描链同一约定）⇒ 随后释放临时结构 ✓
    module_symbol_table_add_face(table, fd->u.face_def.name, mc, methods,
                                 fd->u.face_def.type_param_count, is_exported);
    for (int i = 0; i < mc; i++) {
        free(methods[i].name);
        free(methods[i].return_struct_name);
        if (methods[i].param_struct_names) {
            for (int k = 0; k < methods[i].param_count; k++) free(methods[i].param_struct_names[k]);
            free(methods[i].param_struct_names);
        }
        free(methods[i].param_types);
        // v53：完整参数类型（add_face 已 type_copy ⇒ 本地副本逐个释放）
        if (methods[i].param_type_infos) {
            for (int k = 0; k < methods[i].param_count; k++) {
                if (methods[i].param_type_infos[k]) type_free(methods[i].param_type_infos[k]);
            }
            free(methods[i].param_type_infos);
        }
    }
    free(methods);
}

// ---- cstruct：**建表**（scan_cstruct.inc 退役的前提）----
//   为什么现在要建表而不是覆盖：AST 填充器只做覆盖时，删掉 scan_cstruct.inc 那张表就没人建了 ✗
//   字段映射：AST 的 field_types[i] 一个 TypeInfo 同时给出 kind、聚合名与元素类型 ✓
static void ast_fill_one_cstruct(ModuleSymbolTable* table, Ast* cd, int is_exported) {
    if (!cd || !cd->u.cstruct_def.name) return;
    if (module_symbol_table_find_struct(table, cd->u.cstruct_def.name)) return;  // 已有条目 ⇒ 交给覆盖路径
    int fc = cd->u.cstruct_def.field_count;
    if (fc < 0) return;
    ModuleStructField* fields =
        (ModuleStructField*)calloc((size_t)(fc > 0 ? fc : 1), sizeof(ModuleStructField));
    if (!fields) return;
    for (int i = 0; i < fc; i++) {
        fields[i].name = (cd->u.cstruct_def.field_names && cd->u.cstruct_def.field_names[i])
                             ? strdup(cd->u.cstruct_def.field_names[i]) : NULL;
        TypeInfo* ti = cd->u.cstruct_def.field_types ? cd->u.cstruct_def.field_types[i] : NULL;
        fields[i].element_type = TYPE_PTR;      // 约定值：表示"无元素类型"（与扫描链一致 ✓）
        if (ti) {
            fields[i].type = ast_kind_of(table, ti);
            fields[i].struct_name = ti->struct_name ? strdup(ti->struct_name) : NULL;
            if (ti->element_type) {
                // ⚠ 元素类型也要走同一个修正：嵌套 cstruct 的元素名在本表里能查到，
                //   直接取 kind 会停在 TYPE_STRUCT（test_nested_cstruct_field_type 抓到的 ✓）
                fields[i].element_type = ast_kind_of(table, ti->element_type);
                fields[i].element_struct_name = ti->element_type->struct_name
                    ? strdup(ti->element_type->struct_name) : NULL;
            }
            fields[i].type_info = type_copy(ti);
            if (fields[i].type_info) {
                // ⚠ 副本里的 kind 也要修正：消费者读的是 type_info 而不是上面的扁平 type。
                //   嵌套 cstruct 字段（`cstruct Rect { Point top_left }`）不修就仍是 TYPE_STRUCT
                //   ⇒ 消费方看到 struct/any ⇒ 「不能在 any 上访问字段」硬编译错
                //   （test_nested_cstruct_field_type 抓到的正是这条 ✓）
                ast_fix_agg_kind(table, fields[i].type_info);
            }
            fields[i].nullable = ti->nullable;
            fields[i].line = ti->line;
        } else {
            fields[i].type = TYPE_ANY;
        }
        fields[i].is_private = 0;   // cstruct 字段没有 pri 语法 ✓
        // ★ 2026-12-04（压测）：数组字段维度（`u8 data[32]`）必须带进符号表 ——
        //   否则跨模块 `buf.data[0]` 被当成标量 int（不支持下标的编译错）
        fields[i].array_dim = cd->u.cstruct_def.field_array_dims
                                  ? cd->u.cstruct_def.field_array_dims[i] : 0;
    }
    // add_struct 内部复制字段（与扫描链同一约定 ✓）⇒ 随后释放我们造的临时名字
    module_symbol_table_add_struct(table, cd->u.cstruct_def.name, fc, fields,
                                   0, NULL, /*is_cstruct=*/1, 0, NULL, is_exported);
    for (int i = 0; i < fc; i++) {
        free(fields[i].name);
        free(fields[i].struct_name);
        free(fields[i].element_struct_name);
        // add_struct 内部**深拷贝** type_info（sym_table_add.inc:89）⇒ 本地副本必须释放
        //   （此前注释写成"所有权转移"⇒ 每个 cstruct 字段漏一份 TypeInfo，实测 3 个用例命中）
        if (fields[i].type_info) type_free(fields[i].type_info);
    }
    free(fields);
}

// ---- enum 类接管 ----
//   member_names / member_values 与 member_count 是同一节点的**同源平行数组** ⇒ 整组换 ✓
//   （与 func 的 param 组同一条规律：要么整组换，要么别动 ✓）
static void ast_fill_one_enum(ModuleSymbolTable* table, Ast* ed, int is_exported) {
    if (!ed || !ed->u.enum_def.name) return;
    ModuleEnumSymbol* sym = module_symbol_table_find_enum(table, ed->u.enum_def.name);
    int mc = ed->u.enum_def.member_count;
    if (mc < 0) return;
    char** mn = (char**)malloc(sizeof(char*) * (mc > 0 ? (size_t)mc : 1));
    int64_t* mv = (int64_t*)malloc(sizeof(int64_t) * (mc > 0 ? (size_t)mc : 1));
    if (!mn || !mv) {
        free(mn);
        free(mv);
        return;
    }
    for (int i = 0; i < mc; i++) {
        mn[i] = (ed->u.enum_def.member_names && ed->u.enum_def.member_names[i])
                    ? strdup(ed->u.enum_def.member_names[i]) : NULL;
        mv[i] = ed->u.enum_def.member_values ? ed->u.enum_def.member_values[i] : 0;
    }
    if (!sym) {
        // ★ 建表路径（S10 删除老解析的前置）：条目不存在时由 AST 直接建出来。
        //   add_enum 内部会**复制**名字（扫描链随后自己 free 临时 buf ⇒ 同一约定 ✓）✓
        //   有这条之后，scan_enum.inc 的"符号建表"部分就可以停用，只留它的导出名登记 ✓
        // ★ 2026-11-10（P4 enum 载荷）：连同"成员参数个数 + 参数类型"一起导出 ——
        //   跨模块构造/匹配全靠这两组（见 ModuleEnumSymbol 的说明）。
        module_symbol_table_add_enum(table, ed->u.enum_def.name, mc, mn, mv,
                                     ed->u.enum_def.member_param_counts,
                                     ed->u.enum_def.member_param_types, is_exported);
        for (int i = 0; i < mc; i++) free(mn[i]);
        free(mn);
        free(mv);
        return;
    }
    // 多轮填充：旧成员数组先释放
    if (sym->member_names) {
        for (int i = 0; i < sym->member_count; i++) free(sym->member_names[i]);
        free(sym->member_names);
    }
    free(sym->member_values);
    sym->member_count = mc;
    sym->member_names = mn;
    sym->member_values = mv;
    sym->is_exported = is_exported;   // ★ 2026-11-28：多轮填充时同样刷新可见性
    // 载荷信息同样整组换（类型是深拷贝，旧的一组要先释放）
    if (sym->member_param_counts) {
        for (int i = 0; i < mc; i++) {
            int pc = sym->member_param_counts[i];
            if (pc <= 0 || !sym->member_param_types) continue;
            for (int k = 0; k < pc; k++) {
                if (sym->member_param_types[i][k]) type_free(sym->member_param_types[i][k]);
            }
            free(sym->member_param_types[i]);
        }
        free(sym->member_param_types);
        free(sym->member_param_counts);
        sym->member_param_counts = NULL;
        sym->member_param_types = NULL;
    }
    if (ed->u.enum_def.member_param_counts) {
        int total = 0;
        for (int i = 0; i < mc; i++) total += ed->u.enum_def.member_param_counts[i];
        if (total > 0) {
            sym->member_param_counts = (int*)calloc((size_t)mc, sizeof(int));
            sym->member_param_types = (TypeInfo***)calloc((size_t)mc, sizeof(TypeInfo**));
            for (int i = 0; i < mc; i++) {
                int pc = ed->u.enum_def.member_param_counts[i];
                sym->member_param_counts[i] = pc;
                if (pc <= 0) continue;
                sym->member_param_types[i] = (TypeInfo**)calloc((size_t)pc, sizeof(TypeInfo*));
                for (int k = 0; k < pc; k++) {
                    TypeInfo* src = (ed->u.enum_def.member_param_types &&
                                     ed->u.enum_def.member_param_types[i])
                                        ? ed->u.enum_def.member_param_types[i][k] : NULL;
                    sym->member_param_types[i][k] = src ? type_copy(src) : type_new(TYPE_ANY);
                }
            }
        }
    }
}

// ---- cfunc 类接管 ----
//   ModuleCfuncSymbol 的字段全是扁平量（TypeKind / 名字 / 计数），没有嵌套结构指针
//   ⇒ 可以整套换，不碰表示层 ✓（这正是"能托管"与"不能托管"的分界线：是否触碰 TypeInfo 内部）
//   ⚠ param_element_types / return_element_type 恒填 TYPE_PTR —— 那是这套符号表里表示
//     "无元素类型"的约定值（Ptr[T] 的 T）；AST 侧没有对应的扁平字段 ⇒ 保守取此值 ✓
static void ast_fill_one_cfunc(ModuleSymbolTable* table, Ast* cf) {
    if (!cf || !cf->u.cfunc_decl.name) return;
    ModuleCfuncSymbol* sym = module_symbol_table_find_cfunc(table, cf->u.cfunc_decl.name);
    int pc = cf->u.cfunc_decl.param_count;
    if (pc < 0) return;

    // ---- 先把 AST 映射成"符号表口径"的扁平数组（建表与覆盖共用同一套映射 ✓）----
    TypeKind* pts = NULL;
    TypeKind* pets = NULL;
    char** psn = NULL;
    char** pnm = NULL;
    int have_params = (pc == 0);
    if (pc > 0 && cf->u.cfunc_decl.param_types) {
        pts = (TypeKind*)malloc(sizeof(TypeKind) * pc);
        pets = (TypeKind*)malloc(sizeof(TypeKind) * pc);
        psn = (char**)malloc(sizeof(char*) * pc);
        pnm = (char**)malloc(sizeof(char*) * pc);
        if (pts && pets && psn && pnm) {
            for (int i = 0; i < pc; i++) {
                TypeInfo* ti = cf->u.cfunc_decl.param_types[i];
                pts[i] = ast_kind_of(table, ti);
                pets[i] = TYPE_PTR;
                psn[i] = (ti && ti->struct_name) ? strdup(ti->struct_name) : NULL;
                pnm[i] = (cf->u.cfunc_decl.param_names && cf->u.cfunc_decl.param_names[i])
                             ? strdup(cf->u.cfunc_decl.param_names[i]) : NULL;
            }
            have_params = 1;
        } else {
            free(pts); free(pets); free(psn); free(pnm);
            pts = NULL; pets = NULL; psn = NULL; pnm = NULL;
        }
    }
    int have_ret = (cf->u.cfunc_decl.return_type != NULL);
    TypeKind rt = TYPE_ANY;
    char* rsn = NULL;
    if (have_ret) {
        rt = ast_kind_of(table, cf->u.cfunc_decl.return_type);
        rsn = cf->u.cfunc_decl.return_type->struct_name
                  ? strdup(cf->u.cfunc_decl.return_type->struct_name) : NULL;
    }

    if (sym) {
        // 覆盖：旧数组必须先释放（多轮填充会重复覆盖同一符号）
        if (sym->param_struct_names) {
            for (int i = 0; i < sym->param_count; i++) free(sym->param_struct_names[i]);
            free(sym->param_struct_names);
        }
        if (sym->param_names) {
            for (int i = 0; i < sym->param_count; i++) free(sym->param_names[i]);
            free(sym->param_names);
        }
        free(sym->param_types);
        free(sym->param_element_types);
        free(sym->return_struct_name);
        if (have_params) {
            sym->param_count = pc;
            sym->param_types = pts;
            sym->param_element_types = pets;
            sym->param_struct_names = psn;
            sym->param_names = pnm;
        }
        if (have_ret) {
            sym->return_type = rt;
            sym->return_element_type = TYPE_PTR;
            sym->return_struct_name = rsn;
        }
        return;
    }

    // ★ 建表路径（scan_pass1 的非 export cfunc 分支退役的前提）：
    //   `export cfunc X(...)` 的条目原先**只在扫描链里建**（AST 侧只做覆盖）⇒ 停用扫描链后
    //   跨模块 `use m.X`、以及"把 cfunc 当参数类型"的用法全部失联
    //   （实测 test_cfunc_use / test_cfunc_chain / test_cfunc_ffi / test_cfunc_sub ✓）
    //   add_cfunc 内部深拷贝 ⇒ 随后释放临时数组 ✓
    module_symbol_table_add_cfunc(table, cf->u.cfunc_decl.name, pc, pts, pets, psn, pnm,
                                  rt, TYPE_PTR, rsn);
    if (pts) {
        for (int i = 0; i < pc; i++) {
            free(psn[i]);
            free(pnm[i]);
        }
        free(pts); free(pets); free(psn); free(pnm);
    }
    free(rsn);
}

static void ast_symbol_fill_provider(ModuleSymbolTable* table, const char* src) {
    if (!table || !src) return;
    // ⚠ 解析的是 table 对应模块的源码 ⇒ 当前文件必须切成它，否则包内裸文件名 import
    //   会被解析到**外层编译单元所在目录**的同名文件上（假循环依赖的成因，见 AstFileCtx）
    AstFileCtx ctx;
    ast_file_ctx_enter(table->module_path, &ctx);
    Parser p;
    parser_init(&p, src);
    if (parser_parse(&p) < 0) {
        ast_free(p.root);
        parser_free(&p);
        ast_file_ctx_leave(&ctx);
        return;         // 语法错 ⇒ 不覆盖（编译本来就会在 parse 阶段报错 ✓）
    }
    Ast* root = p.root;
    // 默认参数常量折叠需要**本模块的顶层 AST**（解析 const/var/enum）⇒ 存进全局
    //   save/restore：下面解析依赖会触发对方的填充器，不能把外层在用的根覆盖掉
    Ast* saved_fold_program = g_fold_program;
    g_fold_program = root;
    // 本模块 import 别名表（供 `export const X = base.Y` 递归解析依赖模块 ✓）
    //   ⚠ save/restore 必须成对：下面解析依赖会触发**对方的**填充器 ⇒ 不能覆盖外层在用的表 ✗
    AstImportRef* saved_imports = g_ast_imports;
    int saved_import_count = g_ast_import_count;
    ast_imports_build(root, &g_ast_imports, &g_ast_import_count);
    if (root && root->kind == AST_BLOCK) {
        for (int i = 0; i < root->u.block.count; i++) {
            Ast* st = root->u.block.items[i];
            if (!st) continue;
            Ast* d = (st->kind == AST_EXPORT && st->u.export.decl) ? st->u.export.decl : st;
            // ⚠ 批量 `use m.(A, B, C)`（**>1 个**）会被 parser 打成 **AST_BLOCK**，里面才是
            //   一串 AST_USE（见 parser_module.c:565 —— 单名才直接返回 AST_USE）⇒
            //   这里必须展开一层，否则跨行批量 use 整条传导都丢掉
            //   （实测 test_scanwrap 的 `use base.(Base,\n Other)` 就是这个形状 ✗）
            if (d->kind == AST_BLOCK) {
                for (int k = 0; k < d->u.block.count; k++) {
                    Ast* sub = d->u.block.items[k];
                    if (sub && sub->kind == AST_USE) ast_fill_one_use(table, sub);
                }
                continue;
            }
            if (d->kind == AST_FUNC_DEF) ast_fill_one_func(table, d);
            else if (d->kind == AST_ALIAS) ast_fill_one_alias(table, d, st->kind == AST_EXPORT);
            else if (d->kind == AST_CFUNC_DECL) ast_fill_one_cfunc(table, d);
            else if (d->kind == AST_ENUM_DEF) ast_fill_one_enum(table, d, st->kind == AST_EXPORT);
            else if (d->kind == AST_STRUCT_DEF) ast_fill_one_struct_meta(table, d, st->kind == AST_EXPORT);
            else if (d->kind == AST_EXTEND_DEF) ast_fill_one_extend(table, d);   // 跨模块 extend（2026-11-02）
            else if (d->kind == AST_FACE_DEF) ast_fill_one_face_meta(table, d, st->kind == AST_EXPORT);
            else if (d->kind == AST_CLIB_DEF) ast_fill_one_clib(table, d);
            else if (d->kind == AST_CSTRUCT_DEF) ast_fill_one_cstruct(table, d, st->kind == AST_EXPORT);
            else if (d->kind == AST_VAR_DECL) ast_fill_one_var(table, d);
            else if (d->kind == AST_DESTRUCT_DECL) ast_fill_one_destruct(table, d);
            else if (d->kind == AST_USE) ast_fill_one_use(table, d);   // ★ 跨模块传导（S10 收尾）
            // 注（2026-10-01）：var 类现在**既建表也覆盖**（建表路径见 ast_fill_one_var）。
            //   此前那套"先对齐表示层"的结论**已作废** —— 障碍不在表示层，而在
            //   旧实现开头就是 `if (!sym) return;`：停用 scan_var 后**没有任何人建 var 条目**，
            //   于是"接管"变成了"什么都不做"，才表现为 396/10 / 399/7 那些红 ✓
        }
    }
    g_fold_program = saved_fold_program;
    ast_imports_free(g_ast_imports, g_ast_import_count);
    g_ast_imports = saved_imports;
    g_ast_import_count = saved_import_count;
    ast_file_ctx_leave(&ctx);
    ast_free(p.root);
    parser_free(&p);
}

// （2026-10-02 S10 收尾）此处原有"填充阶段"概念与 `ast_fill_phase()` 查询接口，**已删**：
//   它唯一的用途是让"条目已存在时是否整体覆盖字段/方法"**分阶段**判断（phase==1 才覆盖）；
//   而那条整体覆盖路径已定案为"**任何阶段都不做**"（见 ast_fill_one_struct_meta 的注释：
//   AST 的 TypeInfo 与符号表是两套表示层，换指针会让消费者读到另一个世界 ✗）
//   ⇒ 该接口**零调用点**、阶段变量只剩自己写自己读 ✓ 留着会让下一个人以为"阶段还在起作用" ✗

// 第二次填充入口：由 module_compiler 在**语义分析之后**调用，传**已语义化的 AST**
//   （void* 是为了不在 core 头里引入 Ast 类型 ✓）
void module_ast_symbols_fill_from_ast(void* table_v, void* ast_root) {
    ModuleSymbolTable* table = (ModuleSymbolTable*)table_v;
    Ast* root = (Ast*)ast_root;
    if (!table || !root || root->kind != AST_BLOCK) return;
    Ast* saved_fold_program = g_fold_program;
    g_fold_program = root;      // 默认参数折叠用（同上）
    for (int i = 0; i < root->u.block.count; i++) {
        Ast* st = root->u.block.items[i];
        if (!st) continue;
        Ast* d = (st->kind == AST_EXPORT && st->u.export.decl) ? st->u.export.decl : st;
        if (d->kind == AST_FUNC_DEF) ast_fill_one_func(table, d);
        else if (d->kind == AST_ALIAS) ast_fill_one_alias(table, d, st->kind == AST_EXPORT);
        else if (d->kind == AST_CFUNC_DECL) ast_fill_one_cfunc(table, d);
        else if (d->kind == AST_ENUM_DEF) ast_fill_one_enum(table, d, st->kind == AST_EXPORT);
        else if (d->kind == AST_STRUCT_DEF) ast_fill_one_struct_meta(table, d, st->kind == AST_EXPORT);
        else if (d->kind == AST_FACE_DEF) ast_fill_one_face_meta(table, d, st->kind == AST_EXPORT);
        else if (d->kind == AST_CLIB_DEF) ast_fill_one_clib(table, d);
        else if (d->kind == AST_CSTRUCT_DEF) ast_fill_one_cstruct(table, d, st->kind == AST_EXPORT);
        else if (d->kind == AST_VAR_DECL) ast_fill_one_var(table, d);
    }
    g_fold_program = saved_fold_program;
}

void module_ast_symbols_register(void) {
    module_symbol_table_set_ast_fill_provider(ast_symbol_fill_provider);
}
