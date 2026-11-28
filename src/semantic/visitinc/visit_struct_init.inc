        case AST_STRUCT_INIT:
            // 处理 struct 构造函数调用
            {
                // ★ 2026-10-23 修（B2）：泛型实参里的**未定义类型**
                //   `new Box[NotDefined]()` 原来编译通过（占位成 struct NotDefined），
                //   直到第一次使用字段才报「字段赋值类型不匹配 / 期望 struct NotDefined」——
                //   指向症状而非病因，而且错误被推迟到很远的地方。
                //   变量声明路径有这项检查（visit_var.inc 的 semantic_check_undefined_subtypes），
                //   new 表达式路径漏了 ⇒ 这里补上。
                //   ⚠ 必须用 check_undefined_type（查顶层），不能用 ..._subtypes（只查子类型）：
                //     `NotDefined` 本身就是顶层类型、没有子类型，后者查不到。
                if (ast->u.struct_init.generic_type_args) {
                    for (int gi = 0; gi < ast->u.struct_init.generic_type_count; gi++) {
                        if (ast->u.struct_init.generic_type_args[gi]) {
                            check_undefined_type(s, ast->u.struct_init.generic_type_args[gi],
                                                 ast->line, ast->column);
                        }
                    }
                }

                // 检查是否是模块限定的 struct 名称（如 "math.Point"）
                Symbol* sym = NULL;
                // 模块限定分支会临时 calloc 一份"虚拟符号"（用于字段检查），用完要整份释放 ——
                // 此前从不释放 ⇒ 每次模块限定实例化漏一份（S2 清理时发现，2026-09-16）。
                int sym_is_virtual = 0;
                int alias_hops = 0;

            resolve_init_struct_name:
                if (sym && sym_is_virtual) { symbol_free_virtual(sym); sym = NULL; sym_is_virtual = 0; }
                {
                int alias_expanded_via_module = 0;
                const char* dot_pos = strchr(ast->u.struct_init.struct_name, '.');

                if (dot_pos) {
                    // 模块限定的 struct：从导入的模块中查找
                    int mod_name_len = dot_pos - ast->u.struct_init.struct_name;
                    char* module_name = (char*)malloc(mod_name_len + 1);
                    memcpy(module_name, ast->u.struct_init.struct_name, mod_name_len);
                    module_name[mod_name_len] = '\0';
                    const char* struct_name_part = dot_pos + 1;
                    ImportedModuleInfo* module_info = find_imported_module(s, module_name);
                    if (module_info && module_info->sym_table) {
                        ModuleStructSymbol* mod_struct = module_symbol_table_find_struct(module_info->sym_table, struct_name_part);
                        // ★ 2026-11-28（编译期压测）：**struct 也要像函数/变量一样校验 export**。
                        //   此前这里只查符号表（`module_symbol_table` 收录了**未导出**的 struct），
                        //   ⇒ `new m.Secret()`（Secret 没 export）能跨模块编译并运行（实测 got=5），
                        //   绕过了模块封装。函数 `m.hidden()` / 变量 `m.SECRET` 都拦得住，唯独 struct 漏了。
                        //   判据用符号表里自带的 `is_exported`（`.lenosymc` v47 起持久化）：
                        //     • `struct X`                 ⇒ 0（文件私有）
                        //     • `export struct X`          ⇒ 1
                        //     • `use m.X` 再导出 / 依赖传导 ⇒ 1
                        //   ⚠ 不能用 `module_has_export`：它的名单只收**顶层 export**、不收
                        //     `use` 再导出 ⇒ 误伤 test_use_chain / test_alias_same_name（实测）。
                        //   只用符号表这一份数据，跨缓存/重建两条路径都一致 ✓
                        if (mod_struct && !mod_struct->is_exported) {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                "'%s.%s' 存在，但没有 **export** —— Leno 模块默认文件私有，"
                                "跨模块不能实例化；请在模块里写成 `export struct %s`",
                                module_name, struct_name_part, struct_name_part);
                        }
                        if (mod_struct) {
                            // 从模块符号表创建虚拟符号用于字段检查
                            sym = (Symbol*)calloc(1, sizeof(Symbol));
                            sym_is_virtual = 1;   // 见上面的说明：本分支结束时整份释放
                            sym->name = strdup(struct_name_part);
                            // ★ 2026-11-24（压测 reflect 时抓到的**既存 bug**）：
                            //   这里原先只搬 `fields[fi].type`（一个 TypeKind），
                            //   **struct 名 / nullable / 完整 type_info 全丢** ⇒
                            //     struct Outer { Inner? inner = null }
                            //     new m.Outer(inner = new m.Inner(...))
                            //   报「字段 'inner' 类型不匹配: 期望 'struct'，实际 'struct Inner'」
                            //   （期望侧是无名裸 struct，自然套不上）。同模块同一句是好的 ——
                            //   走的 visit_type_def，字段类型完整 ⇒ 只有跨模块退化成粗类型。
                            //   顺带丢的还有 `Array[Array[int]]` 的内层、泛型字段的 K/V 名。
                            //   修法：直接复用 `semantic_attach_struct_fields` —— 那本来就是
                            //   "把模块 struct 按完整精度搬进当前作用域"的**唯一实现**，
                            //   这里再手写一份正是它注释里说的"同一件事两处写 ⇒ 精度漂移"。
                            semantic_attach_struct_fields(sym, mod_struct);
                        }
                        if (!mod_struct) {
                            // ★ 2026-11-25：模块限定名也可能是**别名**（`new gen.Stack[int]()`）。
                            //   别名不是 struct ⇒ 上面 find_struct 查不到，这里展开成真实类型
                            //   （把调用点实参代入形参），再把名字换成 `ct.Stack` 重走一遍解析。
                            ModuleAliasSymbol* mod_alias = module_symbol_table_find_alias(
                                module_info->sym_table, struct_name_part);
                            // ★ 2026-11-28：**私有 alias 也不能经限定名 new** ——
                            //   `use m.Pub` 后 `new m.SecretAlias()`（SecretAlias 私有、指向已导出 Pub）
                            //   曾直接通过：alias 分支只展开、不查可见性，绕过了 `use m.Alias` 那道门。
                            //   判据同 struct：mod_alias->is_exported（.lenosymc v48 持久化）。
                            if (mod_alias && !mod_alias->is_exported) {
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                    "'%s.%s' 存在，但没有 **export** —— Leno 模块默认文件私有，"
                                    "跨模块不能实例化；请在模块里写成 `export alias %s`",
                                    module_name, struct_name_part, struct_name_part);
                            }
                            if (mod_alias && mod_alias->type_info &&
                                semantic_expand_alias_struct_init_ti(ast, mod_alias->type_info,
                                                                     mod_alias->type_params,
                                                                     mod_alias->type_param_count)) {
                                alias_expanded_via_module = 1;
                                // ★ 2026-11-28（压测续）：别名体写的是**本模块内的裸名**时
                                //   （`export alias UserAlias = User`），展开后得到裸 `User`，
                                //   再回**调用方**作用域解析就找不到（调用方没 `use m.User`）
                                //   ⇒ 报「未定义的 struct 类型 'User'」，与「别名本身是导出、应该可用」矛盾。
                                //   这里按别名所在模块补上 `m.` 前缀，重走解析即可命中真实 struct。
                                const char* enm = ast->u.struct_init.struct_name;
                                if (enm && !strchr(enm, '.')) {
                                    int in_mod =
                                        module_symbol_table_find_struct(module_info->sym_table, enm) != NULL ||
                                        module_symbol_table_find_alias(module_info->sym_table, enm) != NULL;
                                    if (in_mod) {
                                        size_t need = strlen(module_name) + 1 + strlen(enm) + 1;
                                        char* q = (char*)malloc(need);
                                        if (q) {
                                            snprintf(q, need, "%s.%s", module_name, enm);
                                            free(ast->u.struct_init.struct_name);
                                            ast->u.struct_init.struct_name = q;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    free(module_name);
                    if (alias_expanded_via_module) { goto resolve_init_struct_name; }
                } else {
                    // 直接的 struct 名称
                    sym = scope_resolve(s->current, ast->u.struct_init.struct_name);
                }
                }

                // ★ 2026-11-25：名字若指向**类型别名**，就地展开成真实 struct，再重新解析一次名字。
                //   场景：模块 A 里 `export alias Stack[T] = ct.Stack[T]`，消费者 `use A.Stack`
                //   之后写 `new Stack[int]()` —— parser 的别名表是**每文件一张**，跨模块拿不到，
                //   只能靠符号表导出形参名（.lenosymc v60）+ 这里用实参代入。
                //   `alias_hops < 8` 只是防御（别名套别名时的死循环保险）。
                if (sym && !sym_is_virtual && sym->is_type_alias && alias_hops < 8) {
                    if (semantic_expand_alias_struct_init(s, ast, sym)) {
                        alias_hops++;
                        goto resolve_init_struct_name;   // 名字已换成 `ct.Stack` ⇒ 重走一遍解析
                    }
                }

                if (!sym) {
                    // E5: 漏 use 提示——未定义的 struct 若是已导入模块的导出类型，指出 use 写法
                    const char* use_hint = get_module_with_struct_hint(s, ast->u.struct_init.struct_name);
                    if (use_hint[0]) {
                        error_add_at_fmt(ERR_UNDEFINED_VAR, ast->line, ast->column,
                                 "未定义的 struct 类型 '%s'%s",
                                 ast->u.struct_init.struct_name, use_hint);
                    } else {
                        error_add_at_fmt(ERR_UNDEFINED_VAR, ast->line, ast->column,
                                 "未定义的 struct 类型 '%s'", ast->u.struct_init.struct_name);
                    }
                } else if (sym->type->kind == TYPE_FACE) {
                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                     "face '%s' 不能实例化", ast->u.struct_init.struct_name);
                } else if (!ast->u.struct_init.from_enum_payload &&
                           sym->type->kind == TYPE_STRUCT &&
                           // 本地声明走 AST；跨模块（`use m.Msg`）只有符号表 ⇒ 看 enum_payload_counts
                           (sym->enum_payload_counts ||
                            (sym->type_decl_ast &&
                             ((Ast*)sym->type_decl_ast)->kind == AST_STRUCT_DEF &&
                             ((Ast*)sym->type_decl_ast)->u.struct_def.enum_src))) {
                    // ★ 2026-11-10（P4 enum 载荷 步 3/6）：带载荷 enum 降级出来的同名 struct
                    //   是**编译器的实现细节** ⇒ 不许 `new Msg(tag = 0, …)` 绕过成员构造。
                    const char* _ename = sym->enum_payload_counts
                                             ? sym->name
                                             : ((Ast*)sym->type_decl_ast)
                                                   ->u.struct_def.enum_src->u.enum_def.name;
                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                        "带载荷 enum '%s' 不能用 new 构造 —— 请写 `%s.成员(实参…)`"
                        "（成员构造会替你填 tag/载荷槽）",
                        _ename, _ename);
                } else if (sym->type->kind != TYPE_STRUCT) {
                    // ★ 2026-10-24：cstruct 用 new 构造 ⇒ 直接给出正确写法
                    //   原来只说「'Point' 不是 struct 类型」，看不出该用哪套 API
                    //   （cstruct 是 C 布局，必须自己分配内存；另一 AI 第三轮报告 t10）。
                    if (sym->type->kind == TYPE_CSTRUCT) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                            "'%s' 是 **cstruct**（C 布局），不能用 new 构造 —— "
                            "请用 `%s.malloc()` 分配（内存由你负责释放，配合 defer 用）",
                            ast->u.struct_init.struct_name,
                            ast->u.struct_init.struct_name);
                    } else {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                         "'%s' 不是 struct 类型", ast->u.struct_init.struct_name);
                    }
                } else if (sym->struct_type_param_count > 0 && ast->u.struct_init.generic_type_count == 0) {
                    // 检查是否有默认类型参数
                    int found_defaults = 0;
                    Ast* struct_def_ast = NULL;
                    if (s->root) {
                        for (int si = 0; si < s->root->u.block.count; si++) {
                            Ast* stmt = s->root->u.block.items[si];
                            if (stmt->kind == AST_STRUCT_DEF &&
                                stmt->u.struct_def.name &&
                                strcmp(stmt->u.struct_def.name, ast->u.struct_init.struct_name) == 0) {
                                struct_def_ast = stmt;
                                break;
                            }
                        }
                    }
                    if (struct_def_ast && struct_def_ast->u.struct_def.type_param_defaults) {
                        found_defaults = 1;
                        for (int tp = 0; tp < sym->struct_type_param_count; tp++) {
                            if (!struct_def_ast->u.struct_def.type_param_defaults[tp]) {
                                found_defaults = 0;
                                break;
                            }
                        }
                        if (found_defaults) {
                            ast->u.struct_init.generic_type_count = sym->struct_type_param_count;
                            ast->u.struct_init.generic_type_args = (TypeInfo**)malloc(
                                sizeof(TypeInfo*) * sym->struct_type_param_count);
                            for (int tp = 0; tp < sym->struct_type_param_count; tp++) {
                                const char* dft = struct_def_ast->u.struct_def.type_param_defaults[tp];
                                if (strcmp(dft, "int") == 0) ast->u.struct_init.generic_type_args[tp] = type_new(TYPE_INT);
                                else if (strcmp(dft, "float") == 0) ast->u.struct_init.generic_type_args[tp] = type_new(TYPE_FLOAT);
                                else if (strcmp(dft, "string") == 0) ast->u.struct_init.generic_type_args[tp] = type_new(TYPE_STRING);
                                else if (strcmp(dft, "bool") == 0) ast->u.struct_init.generic_type_args[tp] = type_new(TYPE_BOOL);
                                else {
                                    ast->u.struct_init.generic_type_args[tp] = type_new(TYPE_STRUCT);
                                    ast->u.struct_init.generic_type_args[tp]->struct_name = strdup(dft);
                                }
                            }
                        }
                    }
                    if (!found_defaults) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                         "泛型 struct '%s' 需要类型参数（如 %s[类型]）",
                                         ast->u.struct_init.struct_name, ast->u.struct_init.struct_name);
                    }
                } else {
                    // ★ 2026-11-06：泛型实参**个数**此前不校验 ✗
                    //   `new Box[int, string](...)` 对 `struct Box[T]` 会静默只取第一个实参，
                    //   后面的多余类型被丢弃 ⇒ 字段类型看似正常、实际语义错位。
                    {
                        int declared_tp = sym->struct_type_param_count;
                        int given_tp = ast->u.struct_init.generic_type_count;
                        if (given_tp > 0 && declared_tp == 0) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                             "struct '%s' 不是泛型类型，不能写类型参数",
                                             ast->u.struct_init.struct_name);
                        } else if (given_tp > 0 && declared_tp > 0 && given_tp != declared_tp) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                             "泛型 struct '%s' 需要 %d 个类型参数，实际写了 %d 个",
                                             ast->u.struct_init.struct_name, declared_tp, given_tp);
                        }
                    }

                    // ★ 2026-11-07：泛型实参必须满足 struct 声明处的约束
                    //   `struct Box[T: Comparable]` + `new Box[int](…)` 此前零诊断 ✗
                    if (sym->struct_type_param_constraints &&
                        ast->u.struct_init.generic_type_args) {
                        for (int gi = 0; gi < sym->struct_type_param_count &&
                                            gi < ast->u.struct_init.generic_type_count; gi++) {
                            if (!sym->struct_type_param_constraints[gi]) continue;
                            TypeInfo* argt = ast->u.struct_init.generic_type_args[gi];
                            if (!argt) continue;
                            semantic_check_struct_type_arg_constraint(
                                ast->u.struct_init.struct_name,
                                sym->struct_type_params ? sym->struct_type_params[gi] : "?",
                                sym->struct_type_param_constraints[gi], argt,
                                ast->line, ast->column);
                        }
                    }

                    // ★ 2026-11-06：构造时重复初始化同一字段（`new P(x = 2, x = 3)`）
                    //   此前**零诊断**，后写的值静默覆盖先写的 ⇒ 排查时看不到任何线索。
                    for (int i = 0; i < ast->u.struct_init.field_count; i++) {
                        for (int j = 0; j < i; j++) {
                            if (ast->u.struct_init.field_names[i] &&
                                ast->u.struct_init.field_names[j] &&
                                strcmp(ast->u.struct_init.field_names[i],
                                       ast->u.struct_init.field_names[j]) == 0) {
                                Ast* v = ast->u.struct_init.field_values[i];
                                error_add_at_fmt(ERR_SEMANTIC,
                                                 v && v->line > 0 ? v->line : ast->line,
                                                 v && v->column > 0 ? v->column : ast->column,
                                                 "构造 struct '%s' 时重复初始化字段 '%s'（第 %d 行已给过一次）"
                                                 "—— 后写的值会静默覆盖先写的，请删掉一个",
                                                 ast->u.struct_init.struct_name,
                                                 ast->u.struct_init.field_names[i],
                                                 ast->u.struct_init.field_values[j]
                                                     ? ast->u.struct_init.field_values[j]->line : ast->line);
                                break;
                            }
                        }
                    }

                    // 检查 struct 是否有析构函数，设置 has_dtor 标志供 codegen 使用
                    // 注意用"带模块前缀"的查找：这里的名字可能是 "a.Point"，裸名查找永远查不到
                    // （带前缀的名字不是表里的键）⇒ has_dtor 恒为假、`new a.Point()` 的析构登记
                    // 会被漏掉。struct_def_find_qualified 对不带前缀的名字与裸名查找等价（S2/2b）。
                    ObjStructDef* sdef = struct_def_find_qualified(ast->u.struct_init.struct_name);
                    if (sdef) {
                        ast->u.struct_init.has_dtor = sdef->has_dtor;
                    }

                    // 检查字段类型
                    for (int i = 0; i < ast->u.struct_init.field_count; i++) {
                        char* field_name = ast->u.struct_init.field_names[i];
                        Ast* field_value = ast->u.struct_init.field_values[i];

                        // 先递归访问字段值：解析器可能将 expr.field 初判为 AST_MODULE_ACCESS
                        //（如 p1.x），需经 visit 原地转换为 AST_FIELD_ACCESS 后才能正确推断类型；
                        // 否则 infer_expr_type 会拿到未转换节点而回落为 any（与函数参数、算术等
                        // 上下文先 visit 后推断的处理顺序保持一致）。
                        if (field_value) {
                            visit(s, field_value);
                        }

                        // 查找字段定义
                        TypeInfo* expected_type = NULL;
                        for (int j = 0; j < sym->struct_field_count; j++) {
                            if (strcmp(sym->struct_field_names[j], field_name) == 0) {
                                expected_type = sym->struct_field_types[j];
                                break;
                            }
                        }

                        if (!expected_type) {
                            error_add_at_fmt(ERR_UNDEFINED_VAR, ast->line, ast->column,
                                             "struct '%s' 没有字段 '%s'",
                                             ast->u.struct_init.struct_name, field_name);
                        } else if (field_value) {
                            // 推断参数字段的类型
                            TypeInfo* actual_type = infer_expr_type(s, field_value);

                            // 泛型 struct：用具体类型参数替换字段类型中的泛型参数
                            // ★ 2026-11-24（跨模块 func 字段被拒，实测抓到的**既存 bug**）：
                            //   这里原来靠"遍历 root AST 找本单元的 struct 定义"拿类型参数名 ⇒
                            //   **跨模块**构造时 struct_def_ast 恒为 NULL，一个参数都不替换，合法代码被拒：
                            //     new ct.PriorityQueue[int](cmp = func(int, int): int { … })
                            //     ⇒「字段 'cmp' 类型不匹配: 期望 'func(T, T):int'，实际 'func(int, int):int'」✗
                            //   （`Array[T]` 这类字段没暴露，是因为兼容检查对未替换的数组宽；func 的
                            //     参数类型是逐个严格比对 ⇒ 必崩。）
                            //   修法：类型参数名改从**符号表**取（sym->struct_type_params，跨模块也有值 ✓），
                            //   与上面 161-187 的约束校验同一个来源。
                            //   约束校验仍走上面的 sym 版（`semantic_check_struct_type_arg_constraint`）——
                            //   原来这里那份 AST 版是"同一件事两处写"，去掉一份只会更一致。
                            //   历史（2026-10-03）：**前向引用**时字段类型曾是占位形式 ⇒ 替换不生效 ⇒
                            //     new Cell[int](value=1) ⇒「期望 'struct T'，实际 'int'」✗（同一条替换路径）
                            TypeInfo* check_type = expected_type;
                            if (ast->u.struct_init.generic_type_count > 0 &&
                                sym->struct_type_param_count > 0 && sym->struct_type_params) {
                                check_type = type_copy(expected_type);
                                for (int gi = 0; gi < sym->struct_type_param_count &&
                                                    gi < ast->u.struct_init.generic_type_count; gi++) {
                                    if (!sym->struct_type_params[gi] ||
                                        !ast->u.struct_init.generic_type_args[gi]) continue;
                                    TypeInfo* sub = semantic_substitute_generic_param(check_type,
                                        sym->struct_type_params[gi],
                                        ast->u.struct_init.generic_type_args[gi]);
                                    type_free(check_type);
                                    check_type = sub;
                                }
                            }
                            
                            // 检查类型兼容性
                            if (actual_type) {
                                if (!type_is_compatible(check_type, actual_type)) {
                                    // ★ 2026-11-10（诊断质量）：带载荷 enum 的构造是编译器改写的，
                                    //   字段名是合成的 `p0/p1/…` ⇒ 直接甩给用户等于要求他理解降级布局。
                                    //   这里还原成"成员 ok 的第 1 个参数"（成员名 + 基址在改写时记下了）。
                                    int payload_idx = -1;
                                    if (ast->u.struct_init.from_enum_payload &&
                                        ast->u.struct_init.enum_payload_member &&
                                        field_name && field_name[0] == 'p' && field_name[1]) {
                                        char* endp = NULL;
                                        long pn = strtol(field_name + 1, &endp, 10);
                                        if (endp && *endp == '\0' && pn >= 0) {
                                            payload_idx = (int)(pn - ast->u.struct_init.enum_payload_base);
                                        }
                                    }
                                    if (payload_idx >= 0) {
                                        char idx_buf[16];
                                        snprintf(idx_buf, sizeof(idx_buf), "%d", payload_idx + 1);
                                        // 载荷槽在**跨模块**导入时被标记 nullable（见 semantic_import_payload_enum
                                        // 的 F2·L3 说明），那是内部默认值需要；别把 `string?` 泄漏给用户 ——
                                        // 成员声明的参数类型本来是非空的（与本地构造口径一致）。
                                        TypeInfo* disp_type = check_type;
                                        if (check_type && check_type->nullable) {
                                            disp_type = type_copy(check_type);
                                            if (disp_type) disp_type->nullable = 0;
                                        }
                                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "%s",
                                            format_type_error_text(
                                                "带载荷 enum '%s3' 的成员 '%s4' 第 %s5 个参数类型不匹配: "
                                                "期望 '%s1'，实际 '%s2'",
                                                disp_type, actual_type,
                                                ast->u.struct_init.struct_name,
                                                ast->u.struct_init.enum_payload_member,
                                                idx_buf));
                                        if (disp_type && disp_type != check_type) type_free(disp_type);
                                    } else {
                                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "%s",
                                            format_type_error_text("字段 '%s3' 类型不匹配: 期望 '%s1'，实际 '%s2'",
                                                check_type, actual_type,
                                                field_name, NULL, NULL));
                                    }
                                }
                                type_free(actual_type);
                            }
                            // 释放替换后的类型（如果做了替换）
                            if (check_type != expected_type) {
                                type_free(check_type);
                            }
                        }
                    }
                }
                // 模块限定分支的虚拟符号只服务于本节点的检查，用完整份释放（见分支开头的说明）。
                // 必须放在这个显式块 **内部**：sym / sym_is_virtual 的作用域就是这个块。
                if (sym_is_virtual) symbol_free_virtual(sym);
            }
            break;