#include "parser_internal.h"
#include "../include/native.h"
#include "../include/leno_package.h"
#include <string.h>
#include <ctype.h>

// ============================================================================
// import 语句解析（支持原生模块和文件模块）
// ============================================================================

Ast* parse_import_stmt(Parser* p) {
    int line = p->lex.current.line;
    lexer_next(&p->lex); // import
    
    char* module_name = NULL;
    char* alias = NULL;
    
    // 支持标识符或字符串作为模块名
    if (p->lex.current.type == TOK_IDENT) {
        // 标识符形式：import io
        module_name = copy_string(p->lex.current.text, p->lex.current.len);
        lexer_next(&p->lex);
        
        // 检查是否有 as 别名
        if (p->lex.current.type == TOK_AS) {
            int as_line = p->lex.current.line;
            lexer_next(&p->lex); // as
            
            // ★ 2026-11-08：`as` 后面换行再写下一句（`import "x" as` 换行 `main() {`）时，
            //   下一行的标识符（如 main）会被当成别名 ⇒ 后续 `()` 变成孤立表达式，只报
            //   「期望表达式」/「期望 ')'」，完全看不出"别名漏写了" ✗ ⇒ 按行号判定。
            if (p->lex.current.type != TOK_IDENT || p->lex.current.line > as_line) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "as 后期望别名");
                free(module_name);
                return NULL;
            }
            
            alias = copy_string(p->lex.current.text, p->lex.current.len);
            
            // 检查别名是否是内部模块名称
            if (native_is_builtin_module(alias)) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                    "import 别名不能使用内部模块名称: %s", alias);
                free(module_name);
                free(alias);
                return NULL;
            }

            lexer_next(&p->lex);
        }
    } else if (p->lex.current.type == TOK_STRING) {
        // 字符串形式：import "test.leno" 或 import "test_pkg"
        module_name = copy_string(p->lex.current.text, p->lex.current.len);
        lexer_next(&p->lex);

        // 包名解析**不在这里做** —— 见下方 AST 构造后的统一解析：
        // 那里对"标识符形式"与"字符串形式"走**同一条路**，而这里原先还另抄过一份
        // （同一个条件 + 同一次 package_resolve_module_file）⇒ 同一规则两份实现，已删。
        //
        // 检查是否有 as 别名
        if (p->lex.current.type == TOK_AS) {
            int as_line = p->lex.current.line;
            lexer_next(&p->lex); // as

            if (p->lex.current.type != TOK_IDENT || p->lex.current.line > as_line) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "as 后期望别名");
                free(module_name);
                return NULL;
            }

            alias = copy_string(p->lex.current.text, p->lex.current.len);

            // 检查别名是否是内部模块名称
            if (native_is_builtin_module(alias)) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                    "import 别名不能使用内部模块名称: %s", alias);
                free(module_name);
                free(alias);
                return NULL;
            }

            lexer_next(&p->lex);
        } else {
            // 没有别名时，从文件名提取模块名（去掉路径和扩展名）
            const char* base = strrchr(module_name, '/');
            if (!base) base = strrchr(module_name, '\\');
            if (!base) base = module_name;
            else base++; // 跳过路径分隔符

            // 去掉扩展名
            const char* dot = strrchr(base, '.');
            if (dot) {
                alias = (char*)malloc(dot - base + 1);
                strncpy(alias, base, dot - base);
                alias[dot - base] = '\0';
            } else {
                alias = copy_string(base, strlen(base));
            }

            // 检查自动提取的别名是否是内部模块名称
            if (native_is_builtin_module(alias)) {
                error_add_at_fmt(ERR_SYNTAX, line, p->lex.current.column,
                    "import 文件模块隐式别名不能使用内部模块名称: %s，请使用显式别名", alias);
                free(module_name);
                free(alias);
                return NULL;
            }
        }
    } else {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "import 语句期望模块名或文件路径");
        return NULL;
    }
    
    Ast* ast = ast_new(AST_IMPORT, line);
    ast->u.import.module_name = module_name;
    ast->u.import.alias = alias;  // 如果没有别名，alias 为 NULL
    
    // 包名写法（不含 .leno）→ 搜索路径里的文件。**"什么算包名写法"这条规则收在
    // package_resolve_import_spec 里**（解析器 / 扫描器共用一份，见 leno_package.h）。
    // 例如 import "SDL3" 与 import SDL3 都解析为 leno_module/LenoSDL3/lib/SDL3.leno。
    // ⚠ 2026-09-18：字符串形式此前在读到字符串时先解析过一次，这里又解析一次 —— 后者对
    // 字符串形式已是空操作、只对标识符形式有效 ⇒ 同一规则两份实现，已删前一份（S9 收敛）。
    {
        char resolved[MAX_PATH_LEN] = {0};
        /* T19 选项 2：告诉包层"当前导入方是谁" —— 裸名 import 会先查它自己的目录。
         * 此刻 error_get_filename() 就是导入方（module_loader 加载模块时存/还原了文件名）。 */
        package_set_importer_dir(error_get_filename());

        /* ★ 2026-11-18：内置模块名是**保留名** —— 裸名 import 不能被同名 .leno 遮蔽。
         *   （判据收在 package_resolve_import_spec 里，解析器/扫描器共用一份；
         *     这里是"同一判定"的**提示侧**：光拒绝不吭声不行 —— 用户改那个 ffi.leno
         *     却毫无效果，等于把"静默选错文件"换成"静默忽略文件"，还是坑 ✗）
         *   实测症状见 leno_types.h 的 WARN_BUILTIN_MODULE_SHADOWED。 */
        int is_builtin_bare = (strchr(module_name, '/') == NULL &&
                               strchr(module_name, '\\') == NULL &&
                               strstr(module_name, ".leno") == NULL &&
                               native_is_builtin_module(module_name));

        if (is_builtin_bare) {
            /* 探针：用**同一个**搜索实现看"本来会命中哪个文件"，不另写一套路径规则 */
            char shadowed[MAX_PATH_LEN] = {0};
            if (package_resolve_module_file(module_name, shadowed, sizeof(shadowed)) == 1) {
                warning_add_at_fmt(WARN_BUILTIN_MODULE_SHADOWED, line, 1,
                    "同名文件被忽略：%s —— `import %s` 指向**内置模块**（内置模块名是保留名）；"
                    "要导入这个文件请写 import \"%s.leno\"",
                    shadowed, module_name, module_name);
            }
            /* 保留裸名 ⇒ 语义/加载阶段按原生模块处理（与"目录里没这个文件"完全同一条路） */
        } else if (package_resolve_import_spec(module_name, resolved, sizeof(resolved)) == 1) {
            // 找到了，将 module_name 替换为完整路径
            free(module_name);
            module_name = strdup(resolved);
            // 同时更新 AST 中的 module_name
            ast->u.import.module_name = module_name;

            // [requires]：校验该模块所属包的版本是否满足项目要求。
            //   在 import 期就拦住"运行时模块太旧"（否则错误会落到几层之外的业务调用点 ✗）
            char vmsg[512];
            if (package_check_module_version(resolved, vmsg, (int)sizeof(vmsg)) == 0) {
                error_add_at_fmt(ERR_SEMANTIC, line, 1, "%s", vmsg);
            }
        }
        // 注：含 ".leno" 的**裸文件名**（如 SDL3.leno）也归上面这一句管 ——
        //     兜底规则收在 package_resolve_import_spec 里（解析器/扫描器共用一份 ✓），
        //     这里不再另写一遍，避免两处口径不一致（S9 那类静默降级就是这么来的 ✗）
    }

    // 如果是文件模块（包含 .leno），保存文件路径
    if (strstr(module_name, ".leno") != NULL) {
        ast->u.import.file_path = copy_string(module_name, strlen(module_name));
        
        // 解析期快速扫描模块的 use 语句，传导依赖模块的 export alias
        // 注意：不再自动注册 import 模块的 export alias，必须通过 use 显式导入
        extern char* read_module_file(const char* file_path, const char* current_file);
        const char* current_file = error_get_filename();
        char* module_source = read_module_file(module_name, current_file);
        if (module_source) {
            // 先收集模块中的 import 语句，建立模块别名→文件路径映射
            // 格式: import "path.leno" as alias
            struct { char* alias; char* path; } import_map[16] = {{0}};
            int import_cnt = 0;
            {
                char* scan = module_source;
                while (*scan) {
                    while (*scan && (*scan == ' ' || *scan == '\t' || *scan == '\n' || *scan == '\r')) scan++;
                    if (!*scan) break;
                    if (*scan == '/' && *(scan+1) == '/') { while (*scan && *scan != '\n') scan++; continue; }
                    if (strncmp(scan, "import", 6) == 0 && !isalnum((unsigned char)scan[6]) && scan[6] != '_') {
                        scan += 6;
                        while (*scan && (*scan == ' ' || *scan == '\t')) scan++;
                        // 读取文件路径
                        if (*scan == '"') {
                            scan++;
                            const char* path_start = scan;
                            while (*scan && *scan != '"') scan++;
                            int path_len = (int)(scan - path_start);
                            if (*scan == '"') scan++;
                            while (*scan && (*scan == ' ' || *scan == '\t')) scan++;
                            // 检查 as 别名
                            if (strncmp(scan, "as", 2) == 0 && !isalnum((unsigned char)scan[2]) && scan[2] != '_') {
                                scan += 2;
                                while (*scan && (*scan == ' ' || *scan == '\t')) scan++;
                                const char* alias_start = scan;
                                while (*scan && (isalnum((unsigned char)*scan) || *scan == '_')) scan++;
                                int alias_len = (int)(scan - alias_start);
                                if (alias_len > 0 && alias_len < 64 && path_len > 0 && import_cnt < 16) {
                                    import_map[import_cnt].alias = (char*)malloc(alias_len + 1);
                                    memcpy(import_map[import_cnt].alias, alias_start, alias_len);
                                    import_map[import_cnt].alias[alias_len] = '\0';
                                    import_map[import_cnt].path = (char*)malloc(path_len + 1);
                                    memcpy(import_map[import_cnt].path, path_start, path_len);
                                    import_map[import_cnt].path[path_len] = '\0';
                                    import_cnt++;
                                }
                            }
                        }
                    }
                    if (*scan) scan++;
                }
            }

            char* s = module_source;
            while (*s) {
                // 跳过空白
                while (*s && (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')) s++;
                if (!*s) break;
                
                // 跳过注释
                if (*s == '/' && *(s+1) == '/') { while (*s && *s != '\n') s++; continue; }

                // 查找 use 语句，传导依赖模块的 alias
                // 格式: use module.AliasName         — 单个导入
                //       use module.(A, B, C)         — 批量导入
                if (strncmp(s, "use", 3) == 0 && !isalnum((unsigned char)s[3]) && s[3] != '_') {
                    s += 3;
                    while (*s && (*s == ' ' || *s == '\t')) s++;
                    // 读取模块名
                    const char* mod_start = s;
                    while (*s && (isalnum((unsigned char)*s) || *s == '_')) s++;
                    int mod_len = (int)(s - mod_start);
                    if (mod_len > 0 && *s == '.') {
                        char mod_name[64];
                        memcpy(mod_name, mod_start, mod_len);
                        mod_name[mod_len] = '\0';
                        s++; // skip '.'

                        // 判断批量模式: use module.(A, B, C) 还是 use module.Type
                        int batch_mode = (*s == '(');
                        if (batch_mode) s++; // skip '('

                        // 循环处理每个类型名（单模式只循环一次，批量模式循环到 ')'）
                        while (1) {
                            const char* iter_start = s;   // 进度守卫基准：本圈必须推进
                            if (batch_mode) {
                                // 跳过所有空白（含换行，支持跨行 use 语句）。
                                // 只跳空格/制表符会让「use 换行」死循环：s 停在 '\n' 上，
                                // ')' 判断不成立、类型名读到 0 字符、循环体整段跳过，s 一步不动。
                                // （scan_pass2_init.inc 的同名逻辑早已含换行，这里漏了。）
                                while (*s && (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')) s++;
                                if (*s == ')') { s++; break; } // 批量模式结束
                            }

                            // 读取类型名
                            const char* type_start = s;
                            while (*s && (isalnum((unsigned char)*s) || *s == '_')) s++;
                            int type_len = (int)(s - type_start);
                            if (type_len > 0 && type_len < 64) {
                                char use_type_name[64];
                                memcpy(use_type_name, type_start, type_len);
                                use_type_name[type_len] = '\0';

                                // 查找 import_map 中模块名对应的文件路径
                                for (int im = 0; im < import_cnt; im++) {
                                    if (strcmp(import_map[im].alias, mod_name) == 0) {
                                        // 递归读取依赖模块，查找 export alias
                                        // 需要用当前模块的完整路径作为基准来解析依赖模块的相对路径
                                        // module_name 是 import 语句中的模块路径，需要从当前文件目录解析
                                        char dep_base_path[MAX_PATH_LEN] = {0};
                                        const char* current_parse_file = error_get_filename();
                                        if (current_parse_file) {
                                            strncpy(dep_base_path, current_parse_file, MAX_PATH_LEN - 1);
                                            char* last_sep = strrchr(dep_base_path, '\\');
                                            if (!last_sep) last_sep = strrchr(dep_base_path, '/');
                                            if (last_sep) {
                                                *(last_sep + 1) = '\0';
                                                strncat(dep_base_path, import_map[im].path, MAX_PATH_LEN - strlen(dep_base_path) - 1);
                                            } else {
                                                strncpy(dep_base_path, import_map[im].path, MAX_PATH_LEN - 1);
                                            }
                                        } else {
                                            strncpy(dep_base_path, import_map[im].path, MAX_PATH_LEN - 1);
                                        }
                                        char* dep_source = read_module_file(dep_base_path, current_parse_file);
                                        if (dep_source) {
                                            // 扫描依赖模块的 export alias
                                            // ★ 2026-12-13：动态扩容（原来固定 32 个，第 33 个 export alias
                                            //   起不登记 ⇒ `export alias B = A` 的链式解析会把 A 当 struct，
                                            //   调用方 use 到它时报类型不匹配）。
                                            struct { char* name; TypeInfo* type; }* dep_aliases = NULL;
                                            int dep_cnt = 0;
                                            int dep_cap = 0;
                                            char* ds = dep_source;
                                            while (*ds) {
                                                while (*ds && (*ds == ' ' || *ds == '\t' || *ds == '\n' || *ds == '\r')) ds++;
                                                if (!*ds) break;
                                                if (*ds == '/' && *(ds+1) == '/') { while (*ds && *ds != '\n') ds++; continue; }
                                                if (strncmp(ds, "export", 6) == 0 && !isalnum((unsigned char)ds[6]) && ds[6] != '_') {
                                                    ds += 6;
                                                    while (*ds && (*ds == ' ' || *ds == '\t' || *ds == '\n' || *ds == '\r')) ds++;
                                                    if (strncmp(ds, "alias", 5) == 0 && !isalnum((unsigned char)ds[5]) && ds[5] != '_') {
                                                        ds += 5;
                                                        while (*ds && (*ds == ' ' || *ds == '\t')) ds++;
                                                        const char* dn_start = ds;
                                                        while (*ds && (isalnum((unsigned char)*ds) || *ds == '_')) ds++;
                                                        int dn_len = (int)(ds - dn_start);
                                                        // ★ 2026-12-13：别名名缓冲 64 → 256（对齐 MAX_NAME_LEN 255）
                                                        if (dn_len > 0 && dn_len < 256) {
                                                            char dn[256];
                                                            memcpy(dn, dn_start, dn_len);
                                                            dn[dn_len] = '\0';
                                                            while (*ds && (*ds == ' ' || *ds == '\t')) ds++;
                                                            if (*ds == '=') {
                                                                ds++;
                                                                while (*ds && (*ds == ' ' || *ds == '\t')) ds++;
                                                                // ★ 2026-12-13：类型串缓冲 256 → 1024
                                                                //   （类型名本身已可到 255，容器如 Array[<长名>] 会超 256）
                                                                char dt_str[1024] = {0};
                                                                int dti = 0;
                                                                while (*ds && dti < 1023 && *ds != '\n' && *ds != '\r' &&
                                                                       *ds != ';' && *ds != '{' && *ds != '/') {
                                                                    if (!(*ds == '_' || isalnum((unsigned char)*ds) ||
                                                                          *ds == '[' || *ds == ']' || *ds == ',' ||
                                                                          *ds == ' ' || *ds == '\t')) break;
                                                                    if ((*ds == ' ' || *ds == '\t') && dti > 0 && (dt_str[dti-1] == ' ' || dt_str[dti-1] == '\t')) {
                                                                        ds++;
                                                                        continue;
                                                                    }
                                                                    dt_str[dti++] = (*ds == '\t') ? ' ' : *ds;
                                                                    ds++;
                                                                }
                                                                dt_str[dti] = '\0';
                                                                if (dti > 0) {
                                                                    extern TypeInfo* parse_type_from_string(const char* type_str);
                                                                    TypeInfo* dt_ptr = NULL;
                                                                    // 检查依赖模块的本地别名链
                                                                    if (!strchr(dt_str, '[') && !strchr(dt_str, ',')) {
                                                                        for (int da = 0; da < dep_cnt; da++) {
                                                                            if (strcmp(dep_aliases[da].name, dt_str) == 0) {
                                                                                dt_ptr = type_copy(dep_aliases[da].type);
                                                                                break;
                                                                            }
                                                                        }
                                                                    }
                                                                    if (!dt_ptr) dt_ptr = parse_type_from_string(dt_str);
                                                                    if (dt_ptr) {
                                                                        // ★ 2026-12-13：容量翻倍，不设上限
                                                                        if (dep_cnt == dep_cap) {
                                                                            int new_cap = dep_cap > 0 ? dep_cap * 2 : 8;
                                                                            void* grown = realloc(dep_aliases,
                                                                                sizeof(*dep_aliases) * (size_t)new_cap);
                                                                            if (grown) { dep_aliases = grown; dep_cap = new_cap; }
                                                                        }
                                                                        if (dep_cnt < dep_cap) {
                                                                            dep_aliases[dep_cnt].name = strdup(dn);
                                                                            dep_aliases[dep_cnt].type = type_copy(dt_ptr);
                                                                            dep_cnt++;
                                                                        }
                                                                        // 如果是被 use 的那个别名，注册到当前 parser
                                                                        if (strcmp(dn, use_type_name) == 0) {
                                                                            add_alias(p, use_type_name, dt_ptr);
                                                                        }
                                                                        type_free(dt_ptr);
                                                                    }
                                                                }
                                                            }
                                                        }
                                                    }
                                                }
                                                // 也扫描依赖模块的 use 语句（二级传导）
                                                if (strncmp(ds, "use", 3) == 0 && !isalnum((unsigned char)ds[3]) && ds[3] != '_') {
                                                    // 简单跳过，不递归更深层
                                                    ds += 3;
                                                    while (*ds && *ds != '\n' && *ds != '\r') ds++;
                                                    continue;
                                                }
                                                if (*ds) ds++;
                                            }
                                            // 清理依赖模块别名表
                                            for (int da = 0; da < dep_cnt; da++) {
                                                free(dep_aliases[da].name);
                                                type_free(dep_aliases[da].type);
                                            }
                                            free(dep_aliases);   // 2026-12-13：动态数组
                                            free(dep_source);
                                        }
                                        break; // 找到匹配的 import，停止查找
                                    }
                                }
                            }

                            if (!batch_mode) break; // 单模式：只处理一次

                            // 批量模式：跳过逗号和空白（含换行，支持跨行 use 语句）
                            while (*s && (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')) s++;
                            if (*s == ',') s++;
                            while (*s && (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')) s++;
                            // 允许尾逗号
                            if (*s == ')') { s++; break; }
                            // 进度守卫：本圈没推进就退出。畸形列表（如缺逗号）交由真正的
                            // 解析器报语法错误 —— 这里只是别名传导的文本扫描，绝不允许死循环。
                            if (s == iter_start) break;
                        }
                    }
                }

                if (*s) s++;
            }
            // 清理 import_map
            for (int im = 0; im < import_cnt; im++) {
                free(import_map[im].alias);
                free(import_map[im].path);
            }
            free(module_source);
        }
    } else {
        ast->u.import.file_path = NULL;
    }
    
    return ast;
}

// ============================================================================
// export 语句解析（支持导出变量、函数和结构体）
// ============================================================================

Ast* parse_export_stmt(Parser* p) {
    int line = p->lex.current.line;
    lexer_next(&p->lex); // export

    // ★ 2026-11-08：`export export func f()`（重复写）此前落到 var 声明解析 ⇒
    //   先报一条完全不相干的「期望类型 (int, float, string, …)」，再报本函数末尾那条
    //   ⇒ 两句都看不出"export 写重了" ✗。这里单条点名，并返回 NULL 让上层照常往下解析。
    if (p->lex.current.type == TOK_EXPORT) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
            "export 重复了 —— 一个声明只需写一次 `export`（如 `export func f() { … }`）");
        return NULL;
    }

    // ★ 2026-11-15：`export thread_local var` —— 每线程各一份，跨模块没有"一个一致的值"可导出。
    //   不给这条定向提示的话，thread_local 会被 parse_type 当成**类型名** ⇒ 报「期望变量名」✗
    if (p->lex.current.type == TOK_IDENT && p->lex.current.len == 12 &&
        memcmp(p->lex.current.text, "thread_local", 12) == 0) {
        Lexer saved = p->lex;
        lexer_next(&p->lex);
        int next_is_var = (p->lex.current.type == TOK_VAR);
        p->lex = saved;
        error_set_column(saved.current.column);
        if (next_is_var) {
            int bad_line = p->lex.current.line;
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "thread_local var 不能 export —— 它每个线程各一份，别的模块读到的值取决于"
                "**哪个线程在读**。要跨模块共享：① 普通 `export func get_xxx()` 提供访问器；"
                "② 或干脆用普通模块级 `var`（全线程共享，注意只由主线程写）");
            // ⚠ 吃掉整条语句，否则调用方的语句循环会在同一位置反复解析（死循环）
            while (p->lex.current.type != TOK_EOF && p->lex.current.line == bad_line) {
                lexer_next(&p->lex);
            }
            return NULL;
        }
    }

    // export 后面可以是 var/const 声明、func 定义、struct 定义、cstruct 定义或 enum 定义
    if (p->lex.current.type == TOK_VAR || p->lex.current.type == TOK_CONST) {
        Ast* decl = parse_var_decl_internal(p);
        if (!decl) return NULL;

        Ast* ast = ast_new(AST_EXPORT, line);
        ast->u.export.decl = decl;
        return ast;
    } else if (p->lex.current.type == TOK_FUNC || p->lex.current.type == TOK_ASYNC) {
        // ★ `export async func`：TOK_ASYNC 也走这里 —— parse_func_stmt 自己会吃掉
        //   `async` 并给 AST_FUNC_DEF 置 is_async（C2：此前这里只认 TOK_FUNC，
        //   `export async func work()` 直接报「export 后面期望 var、const、func…」）
        Ast* decl = parse_func_stmt(p);
        if (!decl) return NULL;

        Ast* ast = ast_new(AST_EXPORT, line);
        ast->u.export.decl = decl;
        return ast;
    } else if (p->lex.current.type == TOK_STRUCT) {
        Ast* decl = parse_struct_stmt(p);
        if (!decl) return NULL;

        Ast* ast = ast_new(AST_EXPORT, line);
        ast->u.export.decl = decl;
        return ast;
    } else if (p->lex.current.type == TOK_FACE) {
        Ast* decl = parse_face_stmt(p);
        if (!decl) return NULL;

        Ast* ast = ast_new(AST_EXPORT, line);
        ast->u.export.decl = decl;
        return ast;
    } else if (p->lex.current.type == TOK_CSTRUCT ||
               p->lex.current.type == TOK_UNION ||
               is_cstruct_layout_attr(p)) {
        Ast* decl = parse_cstruct_stmt(p);
        if (!decl) return NULL;

        Ast* ast = ast_new(AST_EXPORT, line);
        ast->u.export.decl = decl;
        return ast;
    } else if (p->lex.current.type == TOK_CLIB) {
        Ast* decl = parse_clib_stmt(p);
        if (!decl) return NULL;

        Ast* ast = ast_new(AST_EXPORT, line);
        ast->u.export.decl = decl;
        return ast;
    } else if (p->lex.current.type == TOK_CFUNC) {
        Ast* decl = parse_cfunc_stmt(p);
        if (!decl) return NULL;

        Ast* ast = ast_new(AST_EXPORT, line);
        ast->u.export.decl = decl;
        return ast;
    } else if (p->lex.current.type == TOK_ENUM) {
        Ast* decl = parse_enum_stmt(p);
        if (!decl) return NULL;

        Ast* ast = ast_new(AST_EXPORT, line);
        ast->u.export.decl = decl;
        return ast;
    } else if (p->lex.current.type == TOK_ALIAS) {
        Ast* decl = parse_alias_stmt(p);
        if (!decl) return NULL;

        Ast* ast = ast_new(AST_EXPORT, line);
        ast->u.export.decl = decl;
        return ast;
    } else if (p->lex.current.type == TOK_USE) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
            "'use' 已自带重导出语义，不需要 'export'，请直接使用 'use module.Type'");
        return NULL;
    } else {
        // 尝试解析为"类型在前"变量声明: export Array[int] arr = value, export int x = 42
        Ast* decl = parse_var_decl_internal(p);
        if (decl) {
            Ast* ast = ast_new(AST_EXPORT, line);
            ast->u.export.decl = decl;
            return ast;
        }
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "export 后面期望 var、const、func、async func、struct、cstruct、packed、align、clib、enum 或 alias");
        return NULL;
    }
}

// ============================================================================
// use 语句解析（支持将模块中的类型导入到当前作用域）
// 语法: use module.Type           — 单个导入
//       use module.(A, B, C)      — 批量导入
// ============================================================================

Ast* parse_use_stmt(Parser* p) {
    int line = p->lex.current.line;
    lexer_next(&p->lex); // use

    // 解析模块名
    if (p->lex.current.type != TOK_IDENT) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "use 语句期望模块名");
        return NULL;
    }

    char* module_name = copy_string(p->lex.current.text, p->lex.current.len);
    lexer_next(&p->lex);

    // 检查是否有 . 符号
    if (p->lex.current.type != TOK_DOT) {
        // ★ 2026-11-08：`use a, b`（一次列多个模块）—— 此前只报笼统的「use 语句语法」，
        //   看不出"逗号分隔不支持" ✗
        if (p->lex.current.type == TOK_COMMA) {
            int bad_line = p->lex.current.line;
            error_add_at_fmt(ERR_SYNTAX, bad_line, p->lex.current.column,
                "use 不支持逗号分隔（`use a, b` ✗）—— 每个模块/每组类型分开写一行："
                "`use a.X` 换行 `use b.Y`；同一模块多个类型写 `use a.(X, Y)` ✓");
            // 跳到本行末尾：否则 `, files` 的残余会再刷「期望表达式」等级联 ✗
            while (p->lex.current.type != TOK_EOF && p->lex.current.line == bad_line) {
                lexer_next(&p->lex);
            }
        } else {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "use 语句语法: use module.Type 或 use module.(A, B, C)");
        }
        free(module_name);
        return NULL;
    }
    int dot_line = p->lex.current.line;
    lexer_next(&p->lex); // .

    // ★ 2026-11-08：`use strings.` 漏写类型名时，下一行的标识符会被当成类型名吃掉
    //   ⇒ 后续 `()` 变成孤立表达式，只报「期望表达式」/「期望 ')'」✗ ⇒ 按行号判定。
    if (((p->lex.current.type != TOK_IDENT && p->lex.current.type != TOK_LPAREN) ||
         p->lex.current.line > dot_line)) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
            "use 的 '.' 后面必须跟类型名 —— 如 `use strings.String`，"
            "同一模块多个类型写 `use strings.(String, StringBuilder)` ✓");
        free(module_name);
        return NULL;
    }

    // 批量模式: use module.(A, B, C)
    if (p->lex.current.type == TOK_LPAREN) {
        lexer_next(&p->lex); // (

        // 创建 AST_BLOCK 容器
        Ast* block = ast_new(AST_BLOCK, line);
        ast_list_init(&block->u.block);

        // 括号内至少需要一个符号名
        if (p->lex.current.type == TOK_RPAREN) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "use 批量导入语法: use module.(A, B, C)，括号内不能为空");
            free(module_name);
            ast_free(block);
            return NULL;
        }

        while (1) {
            if (p->lex.current.type != TOK_IDENT) {
                // ★ M5a（2026-10-11）：内建类型 / 保留字点名说清（**单一实现**在 parser_utils.c ✓）
                error_use_list_name_hint(p, 1);
                free(module_name);
                ast_free(block);
                return NULL;
            }

            char* symbol_name = copy_string(p->lex.current.text, p->lex.current.len);
            lexer_next(&p->lex);

            // 创建 AST_USE 节点，每个子节点持有 module_name 的独立拷贝
            Ast* use_ast = ast_new(AST_USE, line);
            use_ast->u.use.module_name = strdup(module_name);
            use_ast->u.use.symbol_name = symbol_name;
            ast_list_add(&block->u.block, use_ast);

            // 逗号则继续，右括号则结束
            if (p->lex.current.type == TOK_COMMA) {
                lexer_next(&p->lex); // ,
                // 允许尾逗号: use module.(A, B, C,)
                if (p->lex.current.type == TOK_RPAREN) {
                    lexer_next(&p->lex); // )
                    break;
                }
                continue;
            } else if (p->lex.current.type == TOK_RPAREN) {
                lexer_next(&p->lex); // )
                break;
            } else {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "use 批量导入语法: 期望 ',' 或 ')'");
                free(module_name);
                ast_free(block);
                return NULL;
            }
        }

        free(module_name); // module_name 已被 strdup 到每个子节点

        // 如果只有一个符号，直接返回单个 AST_USE 而非 AST_BLOCK
        if (block->u.block.count == 1) {
            Ast* single = block->u.block.items[0];
            block->u.block.count = 0; // 防止 ast_free 递归释放子节点
            ast_free(block);
            return single;
        }

        return block;
    }

    // 单模式: use module.Type（原有逻辑）
    if (p->lex.current.type != TOK_IDENT) {
        // ★ M5a（2026-10-11）：与批量模式共用同一份提示 ✓
        error_use_list_name_hint(p, 0);
        free(module_name);
        return NULL;
    }

    char* symbol_name = copy_string(p->lex.current.text, p->lex.current.len);
    lexer_next(&p->lex);

    Ast* ast = ast_new(AST_USE, line);
    ast->u.use.module_name = module_name;
    ast->u.use.symbol_name = symbol_name;

    return ast;
}
