/**
 * LSP Signature Help - 函数参数提示
 *
 * 检测光标是否在函数调用的括号内，匹配函数名，
 * 从内置函数/用户函数/原生模块方法/模块导入函数获取签名信息。
 */

#include "leno_lsp.h"
#include "lsp_completion.h"
#include "leno_builtins.h"
#include "leno_compiler_lib.h"
#include "../src/include/leno_types.h"
#include "../src/include/native.h"
#include "../src/include/module_symbol_table.h"
#include "../src/include/module_ast_exports.h"   // module_ast_type_text_into（悬停口径的类型文本）
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ========== 内部辅助 ========== */

// 从光标位置向前查找最近的未闭合 '(' 及其前面的函数名
// 返回：函数名（需 free），设置 *out_active_param 为当前参数索引（0-based）
static char* find_func_call_before_cursor(const char* content, int cursor_offset,
                                           int* out_active_param) {
    *out_active_param = 0;

    if (cursor_offset < 0 || cursor_offset >= (int)strlen(content)) return NULL;

    int depth = 0;
    int paren_pos = -1;

    // ★ 2026-12-08：光标停在 ')' 上或紧随其后时（`test(|)` / `test()|`），先把这一个 ')'
    //   当作"光标右侧"跳过。否则从光标向前扫会先把它算成闭合了一个内层调用，
    //   一路把当前调用的 '(' 也抵消掉 ⇒ 返回空签名（实测 `test()` 里完全没有参数提示）。
    //   只跳一个：嵌套 `test(foo())|` 跳掉外层 ')' 后，内层 ')' 与 '(' 正常配对，
    //   最终找到的是 test ✓
    int scan_from = cursor_offset;
    if (scan_from > 0 && (content[scan_from] == ')' || content[scan_from - 1] == ')')) {
        scan_from--;
        // 光标紧跟在 ')' 之后（`test()|`）时再退一格，让当前调用的 '(' 露出来
        if (scan_from > 0 && content[scan_from] == ')') scan_from--;
    }

    // 从光标向前扫描，找最近的未闭合 '('
    for (int i = scan_from; i >= 0; i--) {
        char c = content[i];
        if (c == ')') depth++;
        else if (c == '(') {
            if (depth == 0) {
                paren_pos = i;
                break;
            }
            depth--;
        }
        // 跳过字符串内容
        else if (c == '"') {
            int bs = 0;
            int j = i - 1;
            while (j >= 0 && content[j] == '\\') { bs++; j--; }
            if (bs % 2 == 0) {
                // 进入字符串，跳过整个字符串
                i--;
                while (i >= 0) {
                    if (content[i] == '"') {
                        bs = 0;
                        int k = i - 1;
                        while (k >= 0 && content[k] == '\\') { bs++; k--; }
                        if (bs % 2 == 0) break;
                    }
                    i--;
                }
            }
        }
    }

    if (paren_pos < 0) return NULL;

    // 计算当前参数索引（基于逗号）
    int param_idx = 0;
    int pdepth = 0;  // 嵌套括号深度
    int in_str = 0;
    char str_q = 0;
    for (int i = paren_pos + 1; i <= cursor_offset && i < (int)strlen(content); i++) {
        char c = content[i];
        if (in_str) {
            if (c == str_q) { in_str = 0; }
            continue;
        }
        if (c == '"' || c == '\'') { in_str = 1; str_q = c; continue; }
        if (c == '(' || c == '[' || c == '{') pdepth++;
        else if (c == ')' || c == ']' || c == '}') pdepth--;
        else if (c == ',' && pdepth == 0) param_idx++;
    }
    *out_active_param = param_idx;

    // 从 '(' 向前提取函数名
    int end = paren_pos - 1;
    while (end >= 0 && isspace((unsigned char)content[end])) end--;
    if (end < 0) return NULL;

    int start = end;
    // 支持点号表达式（如 io.print 或 obj.method）
    while (start >= 0 && (isalnum((unsigned char)content[start]) || content[start] == '_' || content[start] == '.')) {
        start--;
    }
    start++;

    int name_len = end - start + 1;
    if (name_len <= 0) return NULL;

    char* name = (char*)malloc(name_len + 1);
    if (!name) return NULL;
    memcpy(name, content + start, name_len);
    name[name_len] = '\0';

    return name;
}

// ★ 2026-12-08：输入到一半时括号还没闭合（`test(1,`），编译器解析整份文本会失败 ⇒
//   用户函数查不到 ⇒ signatureHelp 返回空签名，气泡根本弹不出来（实测）。
//   悬停已有 dangling-dot 修复但这里没有；在**副本**的光标处补上未闭合的 ')' 再分析，
//   原文一个字都不动。只有真的存在未闭合括号时才补，合法代码走原路径。
static char* repair_unclosed_call_parens(const char* content, int cursor_offset) {
    int depth = 0;
    int in_str = 0;
    char quote = 0;
    for (int i = 0; content[i]; i++) {
        char c = content[i];
        if (in_str) {
            if (c == '\\' && content[i + 1]) { i++; continue; }
            if (c == quote) in_str = 0;
            continue;
        }
        if (c == '"' || c == '\'') { in_str = 1; quote = c; continue; }
        if (c == '(') depth++;
        else if (c == ')') { if (depth > 0) depth--; }
    }
    if (depth <= 0) return NULL;

    size_t len = strlen(content);
    if (cursor_offset < 0 || cursor_offset > (int)len) cursor_offset = (int)len;
    // 光标紧跟着 ',' 或 '(' 时直接补 ')' 会得到 `test(1,)`（尾逗号），Leno 解析仍失败 ⇒
    // 补一个占位实参 `1`：`test(1,1)` 才能过编译、查到符号。
    int need_arg = 0;
    if (cursor_offset > 0) {
        int k = cursor_offset - 1;
        while (k >= 0 && isspace((unsigned char)content[k])) k--;
        if (k >= 0 && (content[k] == ',' || content[k] == '(')) need_arg = 1;
    }
    size_t ins_len = (size_t)depth + (size_t)need_arg;
    char* out = (char*)malloc(len + ins_len + 1);
    if (!out) return NULL;
    memcpy(out, content, (size_t)cursor_offset);
    int w = cursor_offset;
    if (need_arg) out[w++] = '1';
    for (int i = 0; i < depth; i++) out[w++] = ')';
    memcpy(out + w, content + cursor_offset, len - (size_t)cursor_offset);
    out[len + ins_len] = '\0';
    return out;
}

// 从源码 `func name(...)` 提取真实形参文本（带名字和默认值），比符号表里的 arg1/arg2 有用。
static char* find_user_func_param_text(const char* content, const char* func_name) {
    if (!content || !func_name) return NULL;
    char pat[256];
    snprintf(pat, sizeof(pat), "func %s(", func_name);
    const char* p = strstr(content, pat);
    if (!p) return NULL;
    const char* s = p + strlen(pat);
    const char* e = s;
    int depth = 0;
    char quote = 0;
    while (*e) {
        char c = *e;
        if (quote) {
            if (c == '\\' && e[1]) { e += 2; continue; }
            if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') quote = c;
        else if (c == '(' || c == '[' || c == '{') depth++;
        else if (c == ')') { if (depth == 0) break; depth--; }
        else if (c == ']' || c == '}') { if (depth > 0) depth--; }
        e++;
    }
    if (e <= s) return NULL;
    size_t n = (size_t)(e - s);
    char* out = (char*)malloc(n + 1);
    if (!out) return NULL;
    memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

/* ========== 构建签名信息 ========== */

static char* build_builtin_signature(const BuiltinFunctionMeta* meta, int active_param) {
    // 构建 parameter labels
    JsonValue* params = json_array_new();
    // 内置函数的 signature 格式如 "print(...values)" 或 "len(collection)"
    // 简化处理：直接使用 signature 文本作为单个 label
    JsonValue* param = json_object_new();
    json_object_set(param, "label", json_string_new(meta->signature));
    json_array_add(params, param);

    // 构建 SignatureInformation
    JsonValue* sig = json_object_new();
    json_object_set(sig, "label", json_string_new(meta->signature));
    json_object_set(sig, "documentation", json_string_new(meta->description));
    json_object_set(sig, "parameters", params);
    json_object_set(sig, "activeParameter", json_int_new(active_param));

    // 构建 SignatureHelp
    JsonValue* result = json_object_new();
    JsonValue* sigs = json_array_new();
    json_array_add(sigs, sig);
    json_object_set(result, "signatures", sigs);
    json_object_set(result, "activeSignature", json_int_new(0));

    char* response = (char*)json_stringify(result);
    json_free(result);
    return response;
}

static char* build_native_module_signature(const char* module, const char* method,
                                            ModuleMethodMeta* meta, int active_param) {
    int arity = meta->arity;
    // 返回类型：优先用**完整规格**（v3.2.3）—— 只有它显示得出 `Array[DirEntry]` /
    // `Dict[string,string]` 这类参数化、带名字的类型（Kind 槽显示不出来）
    char ret_buf[128];
    const char* ret_str;
    if (meta->return_spec) {
        native_type_spec_to_string(meta->return_spec, ret_buf, (int)sizeof(ret_buf));
        ret_str = ret_buf;
    } else {
        ret_str = type_kind_to_string(meta->return_type);
    }

    // 构建签名标签：module.method(params) -> ret
    char label[512];
    char params_str[256] = {0};

    if (arity == 0) {
        snprintf(label, sizeof(label), "%s.%s() : %s", module, method, ret_str);
    } else if (arity < 0) {
        snprintf(label, sizeof(label), "%s.%s(...) : %s", module, method, ret_str);
    } else {
        int off = 0;
        for (int i = 0; i < arity && i < MAX_METHOD_PARAMS; i++) {
            const char* pt = type_kind_to_string(meta->param_types[i]);
            if (i > 0) off += snprintf(params_str + off, sizeof(params_str) - off, ", ");
            off += snprintf(params_str + off, sizeof(params_str) - off, "%s p%d", pt, i + 1);
        }
        snprintf(label, sizeof(label), "%s.%s(%s) : %s", module, method, params_str, ret_str);
    }

    // 构建参数 labels
    JsonValue* params = json_array_new();
    if (arity > 0) {
        for (int i = 0; i < arity && i < MAX_METHOD_PARAMS; i++) {
            const char* pt = type_kind_to_string(meta->param_types[i]);
            char plabel[64];
            snprintf(plabel, sizeof(plabel), "%s p%d", pt, i + 1);
            JsonValue* param = json_object_new();
            json_object_set(param, "label", json_string_new(plabel));
            json_array_add(params, param);
        }
    } else if (arity < 0) {
        JsonValue* param = json_object_new();
        json_object_set(param, "label", json_string_new("...args"));
        json_array_add(params, param);
    }

    JsonValue* sig = json_object_new();
    json_object_set(sig, "label", json_string_new(label));
    json_object_set(sig, "parameters", params);
    if (active_param >= 0 && active_param < arity) {
        json_object_set(sig, "activeParameter", json_int_new(active_param));
    }

    JsonValue* result = json_object_new();
    JsonValue* sigs = json_array_new();
    json_array_add(sigs, sig);
    json_object_set(result, "signatures", sigs);
    json_object_set(result, "activeSignature", json_int_new(0));

    char* response = (char*)json_stringify(result);
    json_free(result);
    return response;
}

static char* build_user_func_signature(const char* func_name, const char* param_text,
                                       int param_count, const char* return_str,
                                       int active_param) {
    char label[512];
    snprintf(label, sizeof(label), "func %s(%s) : %s", func_name,
             param_text ? param_text : "", return_str ? return_str : "void");

    // 构建参数 labels：按**顶层逗号**切分 ⇒ 每个参数一个 label（客户端才能高亮
    //   activeParameter；此前整串塞进一个 label，"参数提示"等于没分段 ✗）。
    //   ⚠ 必须跳过分隔符在**泛型/括号/字符串**里的逗号：`Dict[string, int] opts`、
    //      `func(int, int) cb`、`string s = "a,b"` 都只有一个参数 ✓
    JsonValue* params = json_array_new();
    if (param_text && param_text[0]) {
        const char* p = param_text;
        const char* seg = p;
        int depth = 0;
        char quote = 0;
        for (;;) {
            char c = *p;
            if (quote) {
                if (c == '\\' && p[1]) { p += 2; continue; }
                if (c == quote) quote = 0;
            } else if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == '(' || c == '[' || c == '{') {
                depth++;
            } else if (c == ')' || c == ']' || c == '}') {
                if (depth > 0) depth--;
            }
            if (c == '\0' || (c == ',' && depth == 0)) {
                const char* s = seg;
                const char* e = p;
                while (s < e && isspace((unsigned char)*s)) s++;
                while (e > s && isspace((unsigned char)e[-1])) e--;
                if (e > s) {
                    char buf[256];
                    int n = (int)(e - s);
                    if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;
                    memcpy(buf, s, (size_t)n);
                    buf[n] = '\0';
                    JsonValue* param = json_object_new();
                    json_object_set(param, "label", json_string_new(buf));
                    json_array_add(params, param);
                }
                if (c == '\0') break;
                seg = p + 1;
            }
            p++;
        }
    }

    JsonValue* sig = json_object_new();
    json_object_set(sig, "label", json_string_new(label));
    json_object_set(sig, "parameters", params);
    if (active_param >= 0 && active_param < param_count) {
        json_object_set(sig, "activeParameter", json_int_new(active_param));
    }

    JsonValue* result = json_object_new();
    JsonValue* sigs = json_array_new();
    json_array_add(sigs, sig);
    json_object_set(result, "signatures", sigs);
    json_object_set(result, "activeSignature", json_int_new(0));

    char* response = (char*)json_stringify(result);
    json_free(result);
    return response;
}

/* ========== 主入口 ========== */

char* lsp_handle_signature_help(LspServer* server, int id, JsonValue* params) {
    if (!server || server->state != LSP_STATE_INITIALIZED) {
        return lsp_create_error(id, LSP_ERROR_SERVER_NOT_INITIALIZED,
                                "Server not initialized");
    }

    JsonValue* text_doc = json_object_get(params, "textDocument");
    JsonValue* position = json_object_get(params, "position");
    if (!text_doc || !position) {
        return lsp_create_error(id, LSP_ERROR_INVALID_PARAMS,
                                "Missing textDocument or position");
    }

    JsonValue* uri = json_object_get(text_doc, "uri");
    JsonValue* line = json_object_get(position, "line");
    JsonValue* character = json_object_get(position, "character");
    if (!uri || !line || !character) {
        return lsp_create_error(id, LSP_ERROR_INVALID_PARAMS, "Invalid position");
    }

    LspTextDocument* doc = lsp_document_get(server, json_string_value(uri));
    if (!doc) {
        return lsp_create_error(id, LSP_ERROR_INVALID_PARAMS, "Document not found");
    }

    LspPosition pos = {
        .line = (uint32_t)json_int_value(line),
        .character = (uint32_t)json_int_value(character)
    };

    // 获取文件路径
    const char* uri_str = json_string_value(uri);
    char file_path_buf[1024] = {0};
    char* file_path = NULL;
    if (uri_str && strncmp(uri_str, "file:///", 8) == 0) {
        const char* p = uri_str + 8;
        char* q = file_path_buf;
        size_t len = 0;
        while (*p && len < sizeof(file_path_buf) - 1) {
            if (*p == '%' && *(p+1) && *(p+2)) {
                char hex[3] = {*(p+1), *(p+2), '\0'};
                int val = (int)strtol(hex, NULL, 16);
                *q++ = (char)val;
                p += 3;
            } else if (*p == '/') {
                *q++ = '\\';
                p++;
            } else {
                *q++ = *p++;
            }
            len++;
        }
        *q = '\0';
        file_path = file_path_buf;
    }

    int cursor_offset = lsp_position_to_offset(doc->content, pos);
    int active_param = 0;
    char* func_name = find_func_call_before_cursor(doc->content, cursor_offset, &active_param);
    if (!func_name) {
        // 不在函数调用括号内，返回空签名
        JsonValue* result = json_object_new();
        json_object_set(result, "signatures", json_array_new());
        char* response = lsp_create_response(id, result);
        json_free(result);
        return response;
    }

    char* sig_response = NULL;

    // 1. 内置函数
    const BuiltinFunctionMeta* builtin = find_builtin_function(func_name);
    if (builtin) {
        sig_response = build_builtin_signature(builtin, active_param);
    }

    // 2. 原生模块方法（如 io.print, strings.replace）
    if (!sig_response) {
        // 检查是否是 module.method 格式
        char* dot = strchr(func_name, '.');
        if (dot) {
            char mod_name[128] = {0};
            int mod_len = dot - func_name;
            if (mod_len > 0 && mod_len < 127) {
                memcpy(mod_name, func_name, mod_len);
                mod_name[mod_len] = '\0';
                const char* meth = dot + 1;

                // ★ 2026-12-09：先把**别名**换回真实模块名再做原生方法查找。
                //   实测 LenoIDE：`import rands as rand` 后输入 `rand.array(1,`，
                //   native registry 里叫 rands，用别名 rand 查 arity 得 -1 ⇒ 返回空签名，
                //   参数提示整条消失（用户截图）。find_module_by_alias 对纯 Leno 模块
                //   返回 module_name（路径），对原生模块返回真实模块名，正好两用。
                int nimp_count = 0;
                ImportAlias* nimp = parse_imports(doc->content, &nimp_count);
                const char* real_mod = nimp ? find_raw_module_by_alias(nimp, nimp_count, mod_name) : mod_name;
                if (!real_mod || !*real_mod) real_mod = mod_name;

                int arity = native_get_module_method_arity(real_mod, meth);
                (void)arity;
                fflush(stderr);
                // 注：native_get_module_method_arity 找不到方法返回 -1（可变参数方法的
                //   arity 本身也是 -1），所以这里**不做** "arity >= 0" 之类的前置过滤 ——
                //   直接查 metas（模块/方法不存在时返回 NULL，自然跳过），
                //   否则可变参数方法会被误排除（2026-12-09 整理时修正）。
                ModuleMethodMeta* metas = native_get_module_method_metas(real_mod, NULL);
                int mtd_count = 0;
                metas = native_get_module_method_metas(real_mod, &mtd_count);
                if (metas) {
                    for (int i = 0; i < mtd_count; i++) {
                        if (strcmp(metas[i].method_name, meth) == 0) {
                            sig_response = build_native_module_signature(real_mod, meth, &metas[i], active_param);
                            break;
                        }
                    }
                    native_free_module_method_metas(metas);
                }
                free_import_aliases(nimp, nimp_count);
            }
        }
    }

    // 3. 用户定义函数（当前文件）
    if (!sig_response && !strchr(func_name, '.')) {
        CompilerContext ctx;
        compiler_context_init(&ctx);
        // ★ 容错：同悬停/定义 —— 用户正在输入（某行以 `.` 结尾）时文本解析失败，
        //   参数提示会整条失效；补占位标识符后再分析。
        char* sig_fixed = comp_repair_dangling_dot_lines(doc->content);
        const char* base = sig_fixed ? sig_fixed : doc->content;
        char* sig_paren = repair_unclosed_call_parens(base, cursor_offset);
        bool sig_ok = compiler_analyze_with_filename(&ctx, sig_paren ? sig_paren : base, file_path)
                      && ctx.root_scope;
        free(sig_paren);
        free(sig_fixed);
        if (sig_ok) {
            for (int i = 0; i < ctx.root_scope->sym_cnt; i++) {
                Symbol* sym = ctx.root_scope->syms[i];
                if (sym && sym->name && strcmp(sym->name, func_name) == 0 &&
                    sym->kind == SYM_GLOBAL_FUNC && sym->type) {
                    // ★ 2026-12-08：返回类型取 return_type，别把整个函数类型当返回值
                    //   （原来 type_to_string(sym->type) 会显示 `func(int, int):int`，实测）。
                    char ret_buf[256];
                    const char* ret_str;
                    if (sym->type->return_type) {
                        module_ast_type_text_into(sym->type->return_type, ret_buf, (int)sizeof(ret_buf));
                        ret_str = ret_buf;
                    } else {
                        ret_str = type_to_string(sym->type);
                    }
                    // 优先用源码里的真实形参（带名字/默认值）；符号表只有 arg1/arg2。
                    char param_text[256] = "";
                    char* src_params = find_user_func_param_text(doc->content, func_name);
                    if (src_params && src_params[0]) {
                        snprintf(param_text, sizeof(param_text), "%s", src_params);
                    }
                    free(src_params);
                    int pcount = sym->type ? sym->type->param_count : 0;
                    if (param_text[0] == '\0' && pcount > 0 && sym->type->param_types) {
                        int off = 0;
                        for (int j = 0; j < pcount; j++) {
                            char ptbuf[256];
                            module_ast_type_text_into(sym->type->param_types[j], ptbuf, (int)sizeof(ptbuf));
                            if (j > 0) off += snprintf(param_text + off, sizeof(param_text) - off, ", ");
                            off += snprintf(param_text + off, sizeof(param_text) - off, "%s arg%d", ptbuf, j + 1);
                        }
                    }
                    sig_response = build_user_func_signature(func_name, param_text,
                                                              pcount, ret_str, active_param);
                    break;
                }
            }
        }
        compiler_context_cleanup(&ctx);
    }

    // 4. 模块导入函数
    if (!sig_response && strchr(func_name, '.')) {
        char* dot = strchr(func_name, '.');
        char mod_alias[128] = {0};
        int mod_len = dot - func_name;
        if (mod_len > 0 && mod_len < 127) {
            memcpy(mod_alias, func_name, mod_len);
            mod_alias[mod_len] = '\0';
            const char* meth = dot + 1;

            // 解析导入
            int imp_count = 0;
            ImportAlias* imports = parse_imports(doc->content, &imp_count);
            const char* mod_path = find_module_path_by_alias(imports, imp_count, mod_alias);

            char resolved[MAX_PATH_LEN] = {0};
            if (!mod_path) {
                extern int package_resolve_module_file(const char* mn, char* op, int ol);
                if (package_resolve_module_file(mod_alias, resolved, sizeof(resolved)) == 1) {
                    mod_path = resolved;
                }
            }

            if (mod_path) {
                module_symbol_table_reset_scan_stack();
                ModuleSymbolTable* table = module_symbol_table_create(mod_path);
                if (table && module_symbol_table_scan(table, file_path) == 0) {
                    ModuleFuncSymbol* fn = module_symbol_table_find_func(table, meth);
                    if (fn) {
                        // 返回类型优先用完整 TypeInfo，并按**悬停口径**渲染（裸名字；
                        // type_to_string 是诊断口径，会写成 `struct TitleBar`）✓
                        char ret_buf[256];
                        const char* ret_str;
                        if (fn->return_type_info) {
                            module_ast_type_text_into(fn->return_type_info, ret_buf, (int)sizeof(ret_buf));
                            ret_str = ret_buf;
                        } else {
                            ret_str = fn->return_struct_name ? fn->return_struct_name
                                                             : type_kind_to_string(fn->return_type);
                        }
                        sig_response = build_user_func_signature(meth, fn->param_text,
                                                                 fn->param_count, ret_str, active_param);
                    }
                }
                if (table) module_symbol_table_destroy(table);
            }
            free_import_aliases(imports, imp_count);
        }
    }

    free(func_name);

    if (sig_response) {
        // sig_response 已经是 JSON 字符串，包装为 LSP 响应
        JsonValue* result = json_parse(sig_response);
        free(sig_response);
        char* response = lsp_create_response(id, result);
        json_free(result);
        return response;
    }

    // 未找到匹配的函数签名，返回空
    JsonValue* result = json_object_new();
    json_object_set(result, "signatures", json_array_new());
    char* response = lsp_create_response(id, result);
    json_free(result);
    return response;
}
