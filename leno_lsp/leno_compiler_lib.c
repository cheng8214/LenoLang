/**
 * Leno 编译器集成库
 * 为 LSP 提供符号分析和类型信息
 */

#include "leno_compiler_lib.h"
#include "../src/include/lenolang.h"
#include "../src/include/native.h"
#include "../src/include/leno_package.h"   // T19：package_scan_shadowed_modules（撞名扫描）
#include "../src/include/module_symbol_table.h"   // module_symbol_table_reset_memo（常驻宿主每轮分析前清缓存）
#include "../src/include/module_ast_exports.h"    // module_ast_exports_cache_clear（同上）
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#else
#include <unistd.h>
#endif

// LSP 构建不链接 main.c，这里补定义 g_use_gui_vm（lenolang.h 中 extern 声明）。
// 语义分析 visit_expr.inc 会读写该标志；LSP 仅做静态分析，始终为 0 即可。
int g_use_gui_vm = 0;

// LSP 分析时临时抑制 stderr（防止 "错误收集器已满" 洪水输出导致 CPU 飙升）
static int lsp_saved_stderr_fd = -1;

static void lsp_suppress_stderr(void) {
    fflush(stderr);
#ifdef _WIN32
    lsp_saved_stderr_fd = _dup(_fileno(stderr));
    FILE* nul = fopen("NUL", "w");
    if (nul) { _dup2(_fileno(nul), _fileno(stderr)); fclose(nul); }
#else
    lsp_saved_stderr_fd = dup(fileno(stderr));
    FILE* nul = fopen("/dev/null", "w");
    if (nul) { dup2(fileno(nul), fileno(stderr)); fclose(nul); }
#endif
}

static void lsp_restore_stderr(void) {
    if (lsp_saved_stderr_fd < 0) return;
    fflush(stderr);
#ifdef _WIN32
    _dup2(lsp_saved_stderr_fd, _fileno(stderr));
    _close(lsp_saved_stderr_fd);
#else
    dup2(lsp_saved_stderr_fd, fileno(stderr));
    close(lsp_saved_stderr_fd);
#endif
    lsp_saved_stderr_fd = -1;
}

// 初始化编译器上下文
bool compiler_context_init(CompilerContext* ctx) {
    if (!ctx) return false;
    
    ctx->root_scope = NULL;
    ctx->ast_root = NULL;
    ctx->has_errors = false;
    
    return true;
}

// 清理编译器上下文
void compiler_context_cleanup(CompilerContext* ctx) {
    if (!ctx) return;
    
    // 释放 AST（之前未释放，导致严重内存泄露）
    if (ctx->ast_root) {
        ast_free(ctx->ast_root);
        ctx->ast_root = NULL;
    }
    
    // 释放作用域
    if (ctx->root_scope) {
        scope_free(ctx->root_scope);
        ctx->root_scope = NULL;
    }
}

// 分析源代码，构建符号表
// ★ 2026-12-07：复现开关 —— `LENO_LSP_RESET_MEMO=1` 时恢复"每请求重置进程内缓存"的旧行为。
//   留着它是因为：旧行为下出现过"didChange 的 params.contentChanges 偶发解析成 NULL"
//   （只在带 `import "SDL3"` 的 0.9s 全量分析之后出现），怀疑就是 reset_memo 把**仍被上游
//   引用**的旧表释放掉（sym_table_entry.inc 里 retired 机制正是为这种情况准备的）⇒ 踩堆。
//   要复现/验证这个假设，编个带开关的版本、把它打开跑压测即可。默认关（= 现在的行为）。
static int lsp_reset_memo_mode(void) {
    static int v = -1;
    if (v < 0) {
        const char* e = getenv("LENO_LSP_RESET_MEMO");
        v = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    return v;
}

bool compiler_analyze_with_filename(CompilerContext* ctx, const char* source, const char* filename) {
    if (!ctx || !source) return false;
    
    clock_t t_start = clock();
    
    // 清理之前的状态（包括 AST，防止内存泄露）
    if (ctx->ast_root) {
        ast_free(ctx->ast_root);
        ctx->ast_root = NULL;
    }
    if (ctx->root_scope) {
        scope_free(ctx->root_scope);
        ctx->root_scope = NULL;
    }
    
    // 重置错误状态
    error_clear();
    warning_clear();

    // ★ 2026-12-07：**不再"每次分析都把进程内缓存全推倒"**（此前调
    //   module_symbol_table_reset_memo() + module_ast_exports_cache_clear()）。原因（实测）：
    //   LenoIDE 里带 `import "SDL3"` 的文件，每处理一条消息（didChange / completion）都要
    //   0.85~0.95 秒，`[LSP-ANALYZE] … semantic=853ms`；而这两处缓存**本来就自带失效判据**：
    //     · 符号表 memo：meta 里存源文件的 mtime+size，命中前逐条比对（见 sym_table_entry.inc）
    //     · 导出名清单：存源文件**内容哈希**，不一致就当场丢条目重扫（见 module_ast_exports.c）
    //   ⇒ 每请求清空等于把这两套失效机制全短路，只剩"全量重扫 + 反序列化"。
    //   ⚠ 换来的是语义：被 import 的模块**改了之后**，mtime/size（秒级）或内容哈希一变，
    //     下一次分析自然就重新加载 ⇒ "改完依赖立刻生效"依然成立；只有"同一秒内、同样大小"
    //     的极端改写会漏判（memo 的既有取舍，与 .lenosymc 同一口径）。
    //   会话级清理仍然保留在 ensure_session / 进程退出（切工程 = 换进程，天然干净）。
    if (lsp_reset_memo_mode()) {
        module_symbol_table_reset_memo();
        module_ast_exports_cache_clear();
    }

    // 设置文件名（用于模块路径解析，read_module_file 依赖此值解析相对路径）
    if (filename) {
        error_set_filename(filename);
    }

    // T19：裸文件名 import 的撞名扫描（**必须**在上面 error_clear/warning_clear 之后）。
    // 每次 analyze 跑一遍：目录枚举 + 只在真有同名时比内容，开销远小于紧随其后的
    // lexer+parser+semantic；结果落在全局 warnings 数组里，lsp_diagnostic.c 直接转 diagnostics，
    // 无需额外推送。警告位置挂在"实际生效"那份文件上。
    package_scan_shadowed_modules(error_report_shadowed_module, NULL);

    // LSP 分析时抑制 stderr（防止 "错误收集器已满" 洪水导致 CPU 飙升）
    lsp_suppress_stderr();

    // 1. 词法分析
    Lexer lexer;
    lexer_init(&lexer, source);

    // 2. 语法分析
    clock_t t_parse_start = clock();
    Parser parser;
    parser_init(&parser, source);
    if (parser_parse(&parser) < 0) {
        ctx->has_errors = true;
        ctx->ast_root = parser.root;
        // 不清除错误 — 语法错误需要被诊断服务收集
        lsp_restore_stderr();
        clock_t t_end = clock();
        fprintf(stderr, "[LSP-ANALYZE] file=%s FAILED(parse) time=%.0fms\n",
                filename ? filename : "null",
                (double)(t_end - t_start) * 1000.0 / CLOCKS_PER_SEC);
        fflush(stderr);
        return false;
    }
    clock_t t_parse_end = clock();

    ctx->ast_root = parser.root;

    // 3. 语义分析（使用标准的 semantic_analyze 或 semantic_analyze_module）
    Semantic sem;
    semantic_init(&sem, parser.root);

    // 标记为 LSP 模式（保留所有作用域）
    sem.is_lsp_mode = true;

    // 检测是否是模块文件（检查是否有 export 语句）
    bool is_module = false;
    if (parser.root->kind == AST_BLOCK) {
        for (int i = 0; i < parser.root->u.block.count; i++) {
            if (parser.root->u.block.items[i]->kind == AST_EXPORT) {
                is_module = true;
                break;
            }
        }
    }

    // 根据文件类型调用相应的分析函数
    clock_t t_semantic_start = clock();
    if (is_module) {
        semantic_analyze_module(&sem, parser.root);
    } else {
        semantic_analyze(&sem, parser.root);
    }
    clock_t t_semantic_end = clock();

    ctx->root_scope = sem.root_scope;

    // 保存调试信息（cleanup 前保存）
    int dbg_imported = sem.imported_module_count;
    int err_count = errors.count;

    // LSP 模式下过滤误报错误（因 .leno import 可能未完全解析）
    // 不再无条件清除所有错误，而是只移除与 import 模块解析相关的误报
    // 保留真正的语法错误、未定义变量、类型不匹配等
    {
        int write_idx = 0;
        for (int read_idx = 0; read_idx < errors.count; read_idx++) {
            Error* err = &errors.list[read_idx];
            bool is_import_false_positive = false;

            // 过滤掉因模块导入未完全解析而产生的误报
            // 这些错误的消息通常包含 "模块" 和 "未导入" 或 "use 语句错误"
            if (err->type == ERR_SEMANTIC && err->msg[0] != '\0') {
                if (strstr(err->msg, "未导入") != NULL ||
                    strstr(err->msg, "use 语句错误") != NULL ||
                    strstr(err->msg, "use 错误") != NULL) {
                    is_import_false_positive = true;
                }
            }

            if (!is_import_false_positive) {
                if (write_idx != read_idx) {
                    errors.list[write_idx] = errors.list[read_idx];
                }
                write_idx++;
            }
        }
        errors.count = write_idx;
    }

    ctx->has_errors = (errors.count > 0);

    // 清理语义分析资源（保留 root_scope）
    semantic_cleanup(&sem);

    // 恢复 stderr
    lsp_restore_stderr();

    // 调试日志（带耗时统计）
    clock_t t_end = clock();
    fprintf(stderr, "[LSP-ANALYZE] file=%s imported=%d errors=%d (filtered=%d) "
            "parse=%.0fms semantic=%.0fms total=%.0fms\n",
            filename ? filename : "null", dbg_imported, err_count,
            err_count - errors.count,
            (double)(t_parse_end - t_parse_start) * 1000.0 / CLOCKS_PER_SEC,
            (double)(t_semantic_end - t_semantic_start) * 1000.0 / CLOCKS_PER_SEC,
            (double)(t_end - t_start) * 1000.0 / CLOCKS_PER_SEC);
    fflush(stderr);

    return true;
}

// 获取符号信息
bool compiler_get_symbol_info(CompilerContext* ctx, const char* name, 
                               char** type_str_out, bool* is_global_out) {
    if (!ctx || !name || !ctx->root_scope) {
        return false;
    }
    
    // 在作用域树中查找符号（使用 BFS 遍历所有嵌套作用域）
    Symbol* sym = scope_resolve_tree_bfs(ctx->root_scope, name);
    if (!sym) return false;
    
    if (type_str_out) {
        *type_str_out = strdup(type_to_string(sym->type));
    }
    
    if (is_global_out) {
        *is_global_out = (sym->scope == ctx->root_scope);
    }
    
    return true;
}

// 递归收集作用域树中所有符号的辅助函数
static void collect_scope_symbols(Scope* scope, char*** names, char*** types,
                                   int* count, int* capacity) {
    if (!scope) return;

    // 收集当前作用域的符号
    for (int i = 0; i < scope->sym_cnt; i++) {
        Symbol* sym = scope->syms[i];
        if (!sym || !sym->name) continue;

        // 检查是否已存在同名符号（避免重复，优先保留外层作用域的）
        bool duplicate = false;
        for (int j = 0; j < *count; j++) {
            if ((*names)[j] && strcmp((*names)[j], sym->name) == 0) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;

        // 扩容
        if (*count >= *capacity) {
            *capacity *= 2;
            *names = (char**)realloc(*names, sizeof(char*) * (*capacity));
            *types = (char**)realloc(*types, sizeof(char*) * (*capacity));
        }

        (*names)[*count] = strdup(sym->name);
        (*types)[*count] = sym->type ? strdup(type_to_string(sym->type)) : strdup("unknown");
        (*count)++;
    }

    // 递归遍历子作用域
    for (int i = 0; i < scope->child_count; i++) {
        collect_scope_symbols(scope->children[i], names, types, count, capacity);
    }
}

// 获取所有符号（递归遍历所有子作用域，包括局部变量）
int compiler_get_all_symbols(CompilerContext* ctx, char*** names_out, char*** types_out) {
    if (!ctx || !ctx->root_scope) return 0;

    int capacity = 64;
    int count = 0;
    char** names = (char**)malloc(sizeof(char*) * capacity);
    char** types = (char**)malloc(sizeof(char*) * capacity);

    if (!names || !types) {
        free(names);
        free(types);
        return 0;
    }

    collect_scope_symbols(ctx->root_scope, &names, &types, &count, &capacity);

    *names_out = names;
    *types_out = types;

    return count;
}

// 释放符号列表
void compiler_free_symbol_list(char** names, char** types, int count) {
    if (names) {
        for (int i = 0; i < count; i++) {
            free(names[i]);
        }
        free(names);
    }
    
    if (types) {
        for (int i = 0; i < count; i++) {
            free(types[i]);
        }
        free(types);
    }
}

// 从指定 struct 中获取字段类型信息
// 如果找到字段，返回 true 并设置 type_str_out 和 struct_name_out
// 类型显示串 → 查表真名（实现说明见 leno_compiler_lib.h 的声明处）：
//   与 src/type.c 的 build_generic_type_string 显示口径一一对应 ——
//     TYPE_STRUCT  → "struct Name"（**有泛型实参**时是 "Name[int]"，无前缀、本身就是真名）
//     TYPE_FACE    → "face Name"
//     TYPE_CSTRUCT → "cstruct Name"
//   只挪指针不拷贝 ⇒ 没有缓冲区长度/截断问题，也不会给 LSP 构建引入 -Wformat-truncation。
const char* lsp_type_key(const char* name) {
    if (!name) return name;
    static const char* PREFIXES[] = { "struct ", "cstruct ", "face " };
    for (size_t i = 0; i < sizeof(PREFIXES) / sizeof(PREFIXES[0]); i++) {
        size_t pl = strlen(PREFIXES[i]);
        // 前缀之后必须还有内容（"struct " 这种空名不是有效类型）
        if (strncmp(name, PREFIXES[i], pl) == 0 && name[pl] != '\0') return name + pl;
    }
    return name;
}

bool compiler_get_struct_field_info(CompilerContext* ctx, const char* struct_name,
                                     const char* field_name, char** type_str_out) {
    if (!ctx || !ctx->root_scope || !struct_name || !field_name) {
        return false;
    }

    // 在作用域中查找 struct 定义
    Symbol* struct_sym = scope_resolve_tree_bfs(ctx->root_scope, struct_name);
    if (!struct_sym || !struct_sym->type ||
        (struct_sym->type->kind != TYPE_STRUCT && struct_sym->type->kind != TYPE_CSTRUCT)) {
        return false;
    }

    // 在 struct 中查找字段
    for (int i = 0; i < struct_sym->struct_field_count; i++) {
        if (struct_sym->struct_field_names[i] &&
            strcmp(struct_sym->struct_field_names[i], field_name) == 0) {
            if (type_str_out) {
                *type_str_out = strdup(type_to_string(struct_sym->struct_field_types[i]));
            }
            return true;
        }
    }

    return false;
}

// 获取所有包含指定字段的 struct 名称列表
// 返回找到的 struct 数量，names_out 需要调用者释放
int compiler_find_structs_with_field(CompilerContext* ctx, const char* field_name,
                                      char*** struct_names_out) {
    if (!ctx || !ctx->root_scope || !field_name || !struct_names_out) {
        return 0;
    }

    // 先统计有多少个 struct 包含该字段
    int count = 0;
    for (int i = 0; i < ctx->root_scope->sym_cnt; i++) {
        Symbol* sym = ctx->root_scope->syms[i];
        if (sym->type && (sym->type->kind == TYPE_STRUCT || sym->type->kind == TYPE_CSTRUCT) && sym->struct_field_count > 0) {
            for (int j = 0; j < sym->struct_field_count; j++) {
                if (sym->struct_field_names[j] &&
                    strcmp(sym->struct_field_names[j], field_name) == 0) {
                    count++;
                    break;
                }
            }
        }
    }

    if (count == 0) {
        return 0;
    }

    // 分配内存并填充 struct 名称
    char** names = (char**)malloc(sizeof(char*) * count);
    if (!names) {
        return 0;
    }

    int idx = 0;
    for (int i = 0; i < ctx->root_scope->sym_cnt && idx < count; i++) {
        Symbol* sym = ctx->root_scope->syms[i];
        if (sym->type && (sym->type->kind == TYPE_STRUCT || sym->type->kind == TYPE_CSTRUCT) && sym->struct_field_count > 0) {
            for (int j = 0; j < sym->struct_field_count; j++) {
                if (sym->struct_field_names[j] &&
                    strcmp(sym->struct_field_names[j], field_name) == 0) {
                    names[idx] = strdup(sym->name);
                    idx++;
                    break;
                }
            }
        }
    }

    *struct_names_out = names;
    return count;
}
