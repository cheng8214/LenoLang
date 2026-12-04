        case AST_IF: {
            // ★ 槽位回收（寄存器号 8 位上限）：if 语句内分配的槽位在语句结束全部失效
            //   —— `=>` 绑定槽位、then/else 体内的局部变量都算在内 ⇒ 记标记、末尾回退。
            //   回退下界受"被闭包按引用捕获的槽位"约束（见 sem_local_release）。
            int _mark_if = sem_local_mark(s);

            // ★ 2026-11-18（F2·L2）：**在访问条件之前**就把"早退收窄"的候选记下来。
            //   ⚠ 必须在这里做：`visit(s, cond)` 可能会**改写/替换**条件子树
            //     （`=>` 绑定、守卫链重写…），事后再读 `u.binop.l/r` 就是野指针 ——
            //     实测在 leno_gui 的 IDE 布局上直接 0xC0000005 ✗
            int _nn_eq = 0;
            const char* _nn_name = sem_null_cmp_var(ast->u.if_.cond, &_nn_eq);
            // 同理：then 体"C 里是不是必定离开"也必须在访问前判 —— 访问之后
            // `then->u.block.items` 可能已被改写/释放（实测读了就 0xC0000005 ✗）
            int _nn_exits = (!ast->u.if_.else_) ? sem_body_always_exits(ast->u.if_.then) : 0;


            // D2: 条件位置出现赋值（`if x = 5`）几乎总是漏写 '='（想写 ==）。
            // 赋值表达式会把值写入变量并以该值作为条件——静默通过是 C 语言经典坑。
            if (ast->u.if_.cond && (ast->u.if_.cond->kind == AST_ASSIGN ||
                                    ast->u.if_.cond->kind == AST_COMPOUND_ASSIGN)) {
                warning_add_at_fmt(WARN_ASSIGN_IN_COND, ast->u.if_.cond->line, ast->u.if_.cond->column,
                    "if 条件中是赋值表达式（会把值写入变量并以该值作为条件）；若想做相等比较请写 '=='");
            }

            // 如果是 => 绑定 + and/or 链（如 if x is Array => a and a[0] is int），
            // 需要在 visit(cond) 之前定义绑定变量，否则 cond 中的 a[0] 会报未定义
            // 创建临时子作用域，在其中定义绑定变量供 visit(cond) 使用
            if (ast->u.if_.guard_bind_var != NULL && ast->u.if_.cond &&
                ast->u.if_.cond->kind == AST_BINOP) {
                Scope* pre_scope = scope_new(s->current, 0);
                s->current = pre_scope;
                // 从 cond 左侧（AST_TYPE_CHECK）提取类型
                TypeInfo* pre_bind_type = NULL;
                Ast* left = ast->u.if_.cond->u.binop.l;
                if (left && left->kind == AST_TYPE_CHECK) {
                    pre_bind_type = left->u.type_check.type;
                }
                Symbol* pre_bind_sym = scope_define(s->current, ast->u.if_.guard_bind_var, SYM_LOCAL);
                if (pre_bind_sym) {
                    if (pre_bind_type) {
                        pre_bind_sym->type = type_copy(pre_bind_type);
                    } else {
                        pre_bind_sym->type = type_new(TYPE_ANY);
                    }
                    pre_bind_sym->index = allocate_local_index(s);
                    pre_bind_sym->is_initialized = 1;
                    ast->u.if_.guard_bind_index = pre_bind_sym->index;
                }

                visit(s, ast->u.if_.cond);

                // 恢复到外层作用域，释放临时作用域
                s->current = pre_scope->parent;
                if (!s->is_lsp_mode) {
                    scope_detach_child(s->current, pre_scope);
                    scope_free(pre_scope);
                }
            } else {
                visit(s, ast->u.if_.cond);
            }

            // 从条件 AST 树中提取类型守卫（支持复合条件如 x != null and x is Type）
            // 仅在解析器未提取到守卫时（guard_var == NULL && guard_conds.count == 0）才执行
            if (ast->u.if_.guard_var == NULL && ast->u.if_.guard_conds.count == 0 && ast->u.if_.cond) {
                // 递归提取函数：从条件 AST 中收集 AST_TYPE_CHECK 信息
                // 只处理 and 连接的条件（or 不安全，不收窄）
                // 声明为嵌套函数（GCC/Clang 扩展，MSVC 用单独函数）
                // 为可移植性，使用循环+栈方式实现
                {
                    // 使用小型栈遍历 AST，收集 AST_TYPE_CHECK 节点
                    Ast* stack[32];
                    int stack_top = 0;
                    stack[stack_top++] = ast->u.if_.cond;

                    while (stack_top > 0) {
                        Ast* node = stack[--stack_top];
                        if (!node) continue;

                        if (node->kind == AST_TYPE_CHECK) {
                            // 提取变量名和类型
                            char* gvar_name = NULL;
                            char* gfield_name = NULL;
                            TypeInfo* gtype = node->u.type_check.type;

                            char* gindex_key = NULL;  // 索引守卫的键字符串
                            if (node->u.type_check.expr) {
                                Ast* expr = node->u.type_check.expr;
                                if (expr->kind == AST_VAR) {
                                    gvar_name = expr->u.var.name;
                                } else if (expr->kind == AST_FIELD_ACCESS && expr->u.field_access.obj && expr->u.field_access.obj->kind == AST_VAR) {
                                    gvar_name = expr->u.field_access.obj->u.var.name;
                                    gfield_name = expr->u.field_access.field_name;
                                } else if (expr->kind == AST_INDEX && expr->u.index.obj) {
                                    // 数组索引守卫：arr[0] is int 或 d["name"] is int
                                    // 支持任意深度连续索引：a[0]["key"] is int, config["items"][0]["url"] is string
                                    // 递归收集所有索引键，构造守卫符号 index_key
                                    char* keys[16];   // 最多 16 层
                                    int key_count = 0;
                                    Ast* cur = expr;
                                    while (cur && cur->kind == AST_INDEX && key_count < 16) {
                                        Ast* idx = cur->u.index.index;
                                        char* key = NULL;
                                        if (idx) {
                                            if (idx->kind == AST_NUM) {
                                                if (idx->u.num.is_bigint && idx->u.num.bigint_str) {
                                                    key = strdup(idx->u.num.bigint_str);
                                                } else if (idx->u.num.is_float) {
                                                    char buf[32];
                                                    snprintf(buf, sizeof(buf), "%g", idx->u.num.value);
                                                    key = strdup(buf);
                                                } else {
                                                    char buf[32];
                                                    snprintf(buf, sizeof(buf), "%d", (int)idx->u.num.value);
                                                    key = strdup(buf);
                                                }
                                            } else if (idx->kind == AST_STRING && idx->u.string.value) {
                                                key = strdup(idx->u.string.value);
                                            } else if (idx->kind == AST_VAR && idx->u.var.name) {
                                                key = strdup(idx->u.var.name);
                                            }
                                        }
                                        if (key) {
                                            keys[key_count++] = key;
                                        } else {
                                            break;
                                        }
                                        cur = cur->u.index.obj;
                                        if (cur && cur->kind == AST_VAR) {
                                            gvar_name = cur->u.var.name;
                                            break;
                                        }
                                    }
                                    // 构造 index_key 字符串：从最内层到最外层，格式 "inner][...][outer"
                                    // 守卫符号最终格式: "var[inner][...][outer]"
                                    if (gvar_name && key_count > 0) {
                                        int total_len = 1;
                                        for (int i = 0; i < key_count; i++) {
                                            total_len += strlen(keys[i]) + 2;  // "key" + "]["
                                        }
                                        gindex_key = (char*)malloc(total_len + 1);
                                        gindex_key[0] = '\0';
                                        // 从最内层(key_count-1)到最外层(0)拼接
                                        // 第一个(最内层)只拼 key，后续每个拼 "][" + key
                                        for (int i = key_count - 1; i >= 0; i--) {
                                            if (i == key_count - 1) {
                                                strcat(gindex_key, keys[i]);
                                            } else {
                                                strcat(gindex_key, "][");
                                                strcat(gindex_key, keys[i]);
                                            }
                                        }
                                    }
                                    for (int i = 0; i < key_count; i++) {
                                        if (keys[i]) free(keys[i]);
                                    }
                                }
                            }

                            if (gvar_name && gtype) {
                                // 添加到 guard_conds
                                TypeGuardCond gc;
                                memset(&gc, 0, sizeof(gc));
                                gc.var_name = strdup(gvar_name);
                                gc.field_name = gfield_name ? strdup(gfield_name) : NULL;
                                gc.index_key = gindex_key;  // NULL 或 strdup 后的字符串，直接转移所有权
                                gc.guard_type = type_copy(gtype);
                                type_guard_list_add(&ast->u.if_.guard_conds, gc);

                                // 兼容旧版：第一个守卫同时设置 guard_var/guard_type
                                if (ast->u.if_.guard_var == NULL) {
                                    ast->u.if_.guard_var = strdup(gvar_name);
                                    ast->u.if_.guard_type = type_copy(gtype);
                                }
                            }
                        } else if (node->kind == AST_BINOP && node->u.binop.op == TOK_AND) {
                            // and 连接：两边都可能包含类型守卫
                            if (stack_top < 32) stack[stack_top++] = node->u.binop.r;
                            if (stack_top < 32) stack[stack_top++] = node->u.binop.l;
                        } else if (node->kind == AST_BINOP && node->u.binop.op == TOK_OR) {
                            // or 连接：检查是否包含类型守卫，给出警告
                            if (node->u.binop.l && node->u.binop.l->kind == AST_TYPE_CHECK) {
                                warning_add_at_fmt(WARN_OR_TYPE_GUARD, node->line, node->column,
                                    "or 条件中的类型守卫不会触发类型收窄，"
                                    "因为 or 的短路语义意味着两侧条件不一定都成立");
                            }
                        }
                        // 其他节点不递归
                    }
                }
            }

            if (ast->u.if_.guard_var != NULL) {
                // 检查条件树中是否有 or 连接的类型守卫（不安全，不收窄）
                if (ast->u.if_.cond && ast->u.if_.cond->kind == AST_BINOP &&
                    ast->u.if_.cond->u.binop.op == TOK_OR) {
                    warning_add_at_fmt(WARN_OR_TYPE_GUARD, ast->u.if_.cond->line, ast->u.if_.cond->column,
                        "or 条件中的类型守卫不会触发类型收窄，"
                        "因为 or 的短路语义意味着两侧条件不一定都成立");
                }
                // 递归纠正 guard_type / 各 guard_cond 的类型名（最外层 + Array/Dict/Ptr 实参）
                resolve_type_names(s, &ast->u.if_.guard_type);
                for (int gi = 0; gi < ast->u.if_.guard_conds.count; gi++) {
                    TypeGuardCond* gc = &ast->u.if_.guard_conds.items[gi];
                    resolve_type_names(s, &gc->guard_type);
                }
            }

            if (ast->u.if_.then) {
                // 类型守卫：在进入 then_scope 之前先查找原始变量
                if (ast->u.if_.guard_var != NULL) {
                    // 使用resolve_variable_with_upvalue支持闭包
                    SymRef ref;
                    memset(&ref, 0, sizeof(ref));
                    Symbol* original_sym = resolve_variable_with_upvalue(s, ast->u.if_.guard_var, &ref);
                    if (ref.name) {
                        // 使用resolve_variable_with_upvalue返回的引用信息（支持upvalue）
                        ast->u.if_.guard_var_ref.kind = ref.kind;
                        ast->u.if_.guard_var_ref.index = ref.index;
                        ast->u.if_.guard_var_ref.name = strdup(ref.name);
                    } else if (original_sym) {
                        // 保存符号引用供代码生成使用
                        ast->u.if_.guard_var_ref.kind = original_sym->kind;
                        ast->u.if_.guard_var_ref.index = original_sym->index;
                        ast->u.if_.guard_var_ref.name = strdup(original_sym->name);
                    }
                    // ref 只是临时载体：内容已复制进 AST ⇒ 释放堆字符串
                    symref_dispose(&ref);
                }

                Scope* then_scope = scope_new(s->current, 0);
                s->current = then_scope;

                // 类型守卫：在 then 分支内收窄变量类型
                // 支持多条件类型守卫（如 if x is int or y is string）
                // 注意：or 条件下不进行类型收窄，因为类型不安全
                int has_or_in_cond = 0;
                if (ast->u.if_.cond && ast->u.if_.cond->kind == AST_BINOP && ast->u.if_.cond->u.binop.op == TOK_OR) {
                    has_or_in_cond = 1;
                }
                
                if (ast->u.if_.guard_conds.count > 0 && !has_or_in_cond) {
                    for (int gi = 0; gi < ast->u.if_.guard_conds.count; gi++) {
                        TypeGuardCond* cond = &ast->u.if_.guard_conds.items[gi];
                        if (cond->var_name == NULL) continue;

                        if (cond->field_name != NULL) {
                            // 属性访问守卫：s.age is int
                            // 在作用域中创建 "varname.fieldname" 符号记录收窄类型
                            int guard_name_len = strlen(cond->var_name) + strlen(cond->field_name) + 2;
                            char* guard_name = (char*)malloc(guard_name_len);
                            snprintf(guard_name, guard_name_len, "%s.%s", cond->var_name, cond->field_name);
                            Symbol* field_guard_sym = scope_define(s->current, guard_name, SYM_LOCAL);
                            if (field_guard_sym) {
                                field_guard_sym->type = type_copy(cond->guard_type);
                                field_guard_sym->index = -1;
                            }
                            free(guard_name);
                            continue;
                        }

                        if (cond->index_key != NULL) {
                            // 数组索引守卫：arr[0] is int 或 d["name"] is int
                            // 在作用域中创建 "arr[0]" 或 "d[name]" 符号记录收窄类型
                            // 动态分配足够大的缓冲区
                            int guard_name_len = strlen(cond->var_name) + strlen(cond->index_key) + 4; // "var[key]" + null
                            char* guard_name = (char*)malloc(guard_name_len);
                            snprintf(guard_name, guard_name_len, "%s[%s]", cond->var_name, cond->index_key);
                            Symbol* idx_guard_sym = scope_define(s->current, guard_name, SYM_LOCAL);
                            if (idx_guard_sym) {
                                idx_guard_sym->type = type_copy(cond->guard_type);
                                idx_guard_sym->index = -1;
                            }
                            free(guard_name);
                            continue;
                        }

                        // 使用resolve_variable_with_upvalue支持闭包
                        SymRef ref;
                        memset(&ref, 0, sizeof(ref));
                        Symbol* original_sym = resolve_variable_with_upvalue(s, cond->var_name, &ref);
                        if (ref.name) {
                            // 如果变量是upvalue，guard_sym也应该是upvalue
                            // 如果变量是global，guard_sym也应该是global
                            // kind 必须与原符号一致（index 的口径随 kind 变，见 guard_shadow_kind）
                            SymKind guard_kind = guard_shadow_kind(ref.kind);
                            Symbol* guard_sym = scope_define(s->current, cond->var_name, guard_kind);
                            if (guard_sym) {
                                // 检查数组类型兼容性
                                int types_compatible = 1;
                                if (original_sym && original_sym->type && original_sym->type->kind == TYPE_ARRAY &&
                                    cond->guard_type && cond->guard_type->kind == TYPE_ARRAY) {
                                    // 如果守卫类型有具体元素类型，检查是否与原始类型兼容
                                    TypeInfo* orig_elem = original_sym->type->element_type;
                                    TypeInfo* guard_elem = cond->guard_type->element_type;
                                    if (guard_elem && guard_elem->kind != TYPE_ANY && orig_elem && orig_elem->kind != TYPE_ANY) {
                                        // 两者都有具体元素类型，必须相同才兼容
                                        if (orig_elem->kind != guard_elem->kind) {
                                            types_compatible = 0;
                                        }
                                    }
                                }
                                
                                if (types_compatible) {
                                    // 类型兼容，正常收窄
                                    if (original_sym && original_sym->type && original_sym->type->kind == TYPE_ARRAY &&
                                        cond->guard_type && cond->guard_type->kind == TYPE_ARRAY) {
                                        // 守卫类型有具体元素类型时，使用守卫类型（更具体）
                                        // 否则保持原始类型（如 Array[int] + is Array，保持 Array[int]）
                                        if (cond->guard_type->element_type) {
                                            guard_sym->type = type_copy(cond->guard_type);
                                        } else {
                                            guard_sym->type = type_copy(original_sym->type);
                                        }
                                    } else if (cond->guard_type) {
                                        guard_sym->type = type_copy(cond->guard_type);
                                    } else {
                                        guard_sym->type = type_new(TYPE_ANY);
                                    }
                                } else {
                                    // 类型不兼容，保持原始类型（不收窄）
                                    guard_sym->type = type_copy(original_sym->type);
                                }
                                // 复用原始变量的索引，这样访问时会读取同一个槽位
                                guard_sym->index = ref.index;
                            }
                        } else if (original_sym == NULL) {
                            // ★ 修复：struct 字段类型守卫不传播的 bug
                            // 源码 "if data is Channel" 在 struct 方法中，transform_method_body
                            // 会将 "data" 转换为 "self.data"，但 parser 的 guard_conds 仍然
                            // 保存 var_name="data" 且 field_name=NULL。
                            // 此处检查 "data" 是否是 self 的 struct 字段，
                            // 若是则创建 "self.data" 字段守卫符号。
                            Symbol* self_sym = scope_resolve(s->current, "self");
                            if (self_sym && self_sym->type && self_sym->type->kind == TYPE_STRUCT && self_sym->type->struct_name) {
                                Symbol* struct_def = scope_resolve(s->current, self_sym->type->struct_name);
                                if (struct_def && struct_def->struct_field_names) {
                                    for (int fi = 0; fi < struct_def->struct_field_count; fi++) {
                                        if (strcmp(struct_def->struct_field_names[fi], cond->var_name) == 0) {
                                            int gn_len = strlen("self") + strlen(cond->var_name) + 2;
                                            char* gn = (char*)malloc(gn_len);
                                            snprintf(gn, gn_len, "self.%s", cond->var_name);
                                            Symbol* fg = scope_define(s->current, gn, SYM_LOCAL);
                                            if (fg) {
                                                fg->type = type_copy(cond->guard_type);
                                                fg->index = -1;
                                            }
                                            free(gn);
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                        symref_dispose(&ref);
                    }
                } else if (ast->u.if_.guard_var != NULL) {
                    // 兼容旧版本单条件类型守卫
                    // 使用resolve_variable_with_upvalue支持闭包
                    SymRef ref;
                    memset(&ref, 0, sizeof(ref));
                    Symbol* original_sym = resolve_variable_with_upvalue(s, ast->u.if_.guard_var, &ref);
                    if (ref.name) {
                        // 如果变量是upvalue，guard_sym也应该是upvalue
                        // 如果变量是global，guard_sym也应该是global
                        SymKind guard_kind = guard_shadow_kind(ref.kind);
                        Symbol* guard_sym = scope_define(s->current, ast->u.if_.guard_var, guard_kind);
                        if (guard_sym) {
                            if (original_sym && original_sym->type && original_sym->type->kind == TYPE_ARRAY &&
                                ast->u.if_.guard_type && ast->u.if_.guard_type->kind == TYPE_ARRAY) {
                                guard_sym->type = type_copy(original_sym->type);
                            } else if (ast->u.if_.guard_type) {
                                guard_sym->type = type_copy(ast->u.if_.guard_type);
                            } else {
                                guard_sym->type = type_new(TYPE_ANY);
                            }
                            guard_sym->index = ref.index;
                        }
                    } else if (original_sym == NULL) {
                        // ★ 修复：struct 字段类型守卫（旧版单条件路径）
                        Symbol* self_sym = scope_resolve(s->current, "self");
                        if (self_sym && self_sym->type && self_sym->type->kind == TYPE_STRUCT && self_sym->type->struct_name) {
                            Symbol* struct_def = scope_resolve(s->current, self_sym->type->struct_name);
                            if (struct_def && struct_def->struct_field_names) {
                                for (int fi = 0; fi < struct_def->struct_field_count; fi++) {
                                    if (strcmp(struct_def->struct_field_names[fi], ast->u.if_.guard_var) == 0) {
                                        int gn_len = strlen("self") + strlen(ast->u.if_.guard_var) + 2;
                                        char* gn = (char*)malloc(gn_len);
                                        snprintf(gn, gn_len, "self.%s", ast->u.if_.guard_var);
                                        Symbol* fg = scope_define(s->current, gn, SYM_LOCAL);
                                        if (fg) {
                                            fg->type = type_copy(ast->u.if_.guard_type);
                                            fg->index = -1;
                                        }
                                        free(gn);
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    symref_dispose(&ref);
                }
                
                // ★ T27：`if a != null` 空窄化 —— then 分支内 `a` 不再被判为「确定为 null」
                //   （放在类型守卫之后：若 `a != null and a is Type` 已建了同名影子符号，
                //    这里的 scope_define 会返回 NULL，直接复用即可）
                apply_null_narrowing(s, ast->u.if_.cond, 1);

                // => var 绑定：在 then 分支作用域内定义新局部变量
                // if expr is Type => var { ... use(var) ... }
                // var 的类型是守卫类型（Type），供 then 分支内的代码使用
                if (ast->u.if_.guard_bind_var != NULL) {
                    // 从条件中提取守卫类型
                    // 情况 1：cond 是 AST_TYPE_CHECK（纯 => 绑定）
                    // 情况 2：cond 是 AST_BINOP（=> 绑定 + and/or 链），从左侧提取
                    TypeInfo* bind_type = NULL;
                    if (ast->u.if_.cond && ast->u.if_.cond->kind == AST_TYPE_CHECK) {
                        bind_type = ast->u.if_.cond->u.type_check.type;
                    } else if (ast->u.if_.cond && ast->u.if_.cond->kind == AST_BINOP) {
                        // => 绑定 + and 链：cond->binop.l 是 AST_TYPE_CHECK
                        Ast* left = ast->u.if_.cond->u.binop.l;
                        if (left && left->kind == AST_TYPE_CHECK) {
                            bind_type = left->u.type_check.type;
                        }
                    }
                    // 修正 struct -> face/enum（与其他守卫类型修正一致；递归到实参）
                    resolve_type_names(s, &bind_type);
                    
                    // 定义绑定变量为新的局部变量
                    // 如果预处理阶段已分配 slot（=> 绑定 + and 链），复用同一 slot
                    Symbol* bind_sym = scope_define(s->current, ast->u.if_.guard_bind_var, SYM_LOCAL);
                    if (bind_sym) {
                        if (ast->u.if_.guard_bind_index >= 0) {
                            bind_sym->index = ast->u.if_.guard_bind_index;
                        } else {
                            bind_sym->index = allocate_local_index(s);
                            ast->u.if_.guard_bind_index = bind_sym->index;
                        }
                        bind_sym->is_initialized = 1;
                        if (bind_type) {
                            bind_sym->type = type_copy(bind_type);
                        } else {
                            bind_sym->type = type_new(TYPE_ANY);
                        }
                    }
                }
                
                // （`if q != null { … }` 的 then 分支收窄由 `apply_null_narrowing` 建影子符号
                //   完成 —— 影子符号的 `type->nullable` 已清零，L2 的检查自然放行 ✓
                //   这里不需要再做一遍。）
                if (ast->u.if_.then->kind == AST_BLOCK) {
                    visit_list(s, &ast->u.if_.then->u.block);
                } else {
                    visit(s, ast->u.if_.then);
                }
                s->current = then_scope->parent;
                if (!s->is_lsp_mode) {
                    scope_detach_child(s->current, then_scope);
                    scope_free(then_scope);
                }
            }
            
            if (ast->u.if_.else_) {
                Scope* else_scope = scope_new(s->current, 0);
                s->current = else_scope;

                // 类型守卫：在 else 分支内，变量类型为原始类型减去守卫类型
                // 简化处理：如果原始类型是 ANY，则 else 分支也是 ANY
                // 如果原始类型与守卫类型相同，则 else 分支应该是 ANY（因为不匹配）
                // 支持多条件类型守卫
                if (ast->u.if_.guard_conds.count > 0) {
                    for (int gi = 0; gi < ast->u.if_.guard_conds.count; gi++) {
                        TypeGuardCond* cond = &ast->u.if_.guard_conds.items[gi];
                        if (cond->var_name == NULL) continue;

                        if (cond->field_name != NULL) {
                            continue;
                        }

                        // 使用resolve_variable_with_upvalue支持闭包
                        SymRef ref;
                        memset(&ref, 0, sizeof(ref));
                        Symbol* original_sym = resolve_variable_with_upvalue(s, cond->var_name, &ref);
                        if (ref.name && original_sym && original_sym->type) {
                            // 如果变量是upvalue，else_guard_sym也应该是upvalue
                            // 如果变量是global，else_guard_sym也应该是global
                            SymKind guard_kind = guard_shadow_kind(ref.kind);
                            Symbol* else_guard_sym = scope_define(s->current, cond->var_name, guard_kind);
                            if (else_guard_sym) {
                                if (cond->guard_type && original_sym->type->kind == cond->guard_type->kind) {
                                    else_guard_sym->type = type_new(TYPE_ANY);
                                } else {
                                    else_guard_sym->type = type_copy(original_sym->type);
                                }
                                else_guard_sym->index = ref.index;
                            }
                        }
                        symref_dispose(&ref);
                    }
                } else if (ast->u.if_.guard_var != NULL) {
                    // 兼容旧版本单条件类型守卫
                    // 使用resolve_variable_with_upvalue支持闭包
                    SymRef ref;
                    memset(&ref, 0, sizeof(ref));
                    Symbol* original_sym = resolve_variable_with_upvalue(s, ast->u.if_.guard_var, &ref);
                    if (ref.name && original_sym && original_sym->type) {
                        // 如果变量是upvalue，else_guard_sym也应该是upvalue
                        // 如果变量是global，else_guard_sym也应该是global
                        SymKind guard_kind = guard_shadow_kind(ref.kind);
                        Symbol* else_guard_sym = scope_define(s->current, ast->u.if_.guard_var, guard_kind);
                        if (else_guard_sym) {
                            if (ast->u.if_.guard_type && original_sym->type->kind == ast->u.if_.guard_type->kind) {
                                else_guard_sym->type = type_new(TYPE_ANY);
                            } else {
                                else_guard_sym->type = type_copy(original_sym->type);
                            }
                            else_guard_sym->index = ref.index;
                        }
                    }
                    symref_dispose(&ref);
                }

                // ★ T27：`if a == null { } else { }` 的 else 分支内 `a` 非空 ⇒ 同样豁免
                apply_null_narrowing(s, ast->u.if_.cond, 0);

                if (ast->u.if_.else_->kind == AST_BLOCK) {
                    visit_list(s, &ast->u.if_.else_->u.block);
                } else {
                    visit(s, ast->u.if_.else_);
                }
                s->current = else_scope->parent;
                if (!s->is_lsp_mode) {
                    scope_detach_child(s->current, else_scope);
                    scope_free(else_scope);
                }
            }

            // ★ 2026-11-18（F2·L2）：**早退收窄** —— `if q == null { return/break/continue/throw }`
            //   之后，本块**剩下**的语句里 q 一定非空（否则那些语句根本执行不到）。
            //   `_nn_name`/`_nn_eq` 在**访问条件之前**就记下了（见 case 开头，那里能安全读 AST）。
            //   ⚠ 只记名字、不改 Symbol：改 `sym->type->nullable` 或持有 Symbol* 都会在
            //     作用域先释放时炸（实测 0xC0000005 ✗）；消费方两处自查名字集合
            //     （L2 的检查 + native 可空形参检查）。
            if (_nn_name && _nn_eq && _nn_exits) {
                sem_narrow_nonnull(s, _nn_name);
            }

            // if 表达式：触发类型推断并缓存到 AST 节点，供代码生成器使用
            TypeInfo* if_type = infer_expr_type(s, ast);
            if (if_type) {
                type_free(if_type);
            }
            sem_local_release(s, _mark_if);   // ★ 槽位回收：见 case 开头的说明
            break;
        }
            
        case AST_WHILE: {
            // ★ 槽位回收：while 体内声明的局部变量在本语句结束即失效
            int _mark_while = sem_local_mark(s);
            // D2: 条件位置出现赋值（`while x = next()`）——while 有读行惯用法属合法，
            // 但仍提示，避免漏写 '=' 被静默吞掉。
            if (ast->u.while_.cond && (ast->u.while_.cond->kind == AST_ASSIGN ||
                                       ast->u.while_.cond->kind == AST_COMPOUND_ASSIGN)) {
                warning_add_at_fmt(WARN_ASSIGN_IN_COND, ast->u.while_.cond->line, ast->u.while_.cond->column,
                    "while 条件中是赋值表达式（会把值写入变量并以该值作为条件）；若想做相等比较请写 '=='");
            }
            visit(s, ast->u.while_.cond);

            if (ast->u.while_.body) {
                Scope* while_scope = scope_new(s->current, 0);
                while_scope->is_loop = 1;  // 标记为循环作用域
                s->current = while_scope;
                if (ast->u.while_.body->kind == AST_BLOCK) {
                    visit_list(s, &ast->u.while_.body->u.block);
                } else {
                    visit(s, ast->u.while_.body);
                }
                s->current = while_scope->parent;
                if (!s->is_lsp_mode) {
                    scope_detach_child(s->current, while_scope);
                    scope_free(while_scope);
                }
            }
            sem_local_release(s, _mark_while);   // ★ 槽位回收：见 case 开头的说明
            break;
        }

        case AST_FOR: {
            // ★ 槽位回收（寄存器号 8 位上限）：这是**收益最大的一处** —— 一个 for 循环固定
            //   吃掉 5 个槽位（loop_var/end/step/start/counter，见下面 601-605 行）+ 可选的索引
            //   变量槽位，且这些隐藏槽位在循环结束后全部失效。此前计数器只升不降 ⇒
            //   一个函数里 30 个 for 循环就白占 150 个寄存器号（正是"寄存器高水位被声明量顶爆"
            //   的主因）。这里记标记、语句末尾回退 ⇒ 后续语句（含下一个 for）复用这些号。
            int _mark_for = sem_local_mark(s);

            // D3: for 头的 'x in arr'（Python 遍历习惯）语法上是条件循环——in 是成员测试
            // 运算符，x 需是已定义的外部变量。人类几乎总想写遍历，给出写法指引。
            Ast* for_cond = ast->u.for_.end ? ast->u.for_.end : ast->u.for_.start;
            // ★ 2026-10-24（Q3）：把 `x in ...` 里的那个 `x` 记在 s->for_in_lhs 上
            //   ⇒ 若 x **未定义**，visit_var 会给定向提示（真因是遍历要把集合写在前），
            //   而不是原来的「未定义的变量: k」+ 误导性拼写建议「是否想输入 'd'？」。
            //   保存/恢复：for 体里可能再嵌一个 `for a in b`，会覆盖本字段。
            Ast* _saved_for_in_lhs = s->for_in_lhs;
            const char* _saved_for_in_name = s->for_in_lhs_name;
            if (for_cond && for_cond->kind == AST_BINOP &&
                (for_cond->u.binop.op == TOK_IN || for_cond->u.binop.op == TOK_NOT_IN) &&
                for_cond->u.binop.l && for_cond->u.binop.l->kind == AST_VAR) {
                s->for_in_lhs = for_cond->u.binop.l;
                s->for_in_lhs_name = for_cond->u.binop.l->u.var.name;
                // ★ 2026-10-24（Q3 复核）：**只在 x 已定义时警告**（未定义交给 visit_var 报错）。
                //   顺便把文案改准 —— 实测原来的说法「这是条件循环」**是错的**：
                //     `for key in d`（key 已定义、"a" 确实是 d 的键）⇒ 循环体 **0 次**；
                //     `for e in [10,20]`（e=10 是元素）⇒ 同样 0 次。
                //   原因：本语言的 for 是**区间循环**，`x in y` 被当作区间的端点，
                //   而端点是个 bool ⇒ 空区间 ⇒ 一次都不跑。
                //   查法同 visit_expr.inc 的 const 检查（只查符号，不改状态）。
                SymRef _probe; memset(&_probe, 0, sizeof(_probe));
                if (resolve_variable_with_upvalue(s, for_cond->u.binop.l->u.var.name, &_probe)) {
                    warning_add_at_fmt(WARN_FOR_IN_COND, for_cond->line, for_cond->column,
                        "for 头的 `%s in 集合` 不是遍历写法：`in` 是成员测试运算符，"
                        "而 for 是**区间循环** ⇒ 循环体会**一次都不执行**；"
                        "遍历请写 `for 集合 to %s`（**集合在前**）",
                        for_cond->u.binop.l->u.var.name, for_cond->u.binop.l->u.var.name);
                }
                symref_dispose(&_probe);
            }

            // ★ WARN_FOR_EMPTY_RANGE（2026-10-17 实现；枚举与类别名早就有、一直零调用点）：
            //   本语言的 for 是**升序闭区间**，倒序必须显式写 `for 5:0:-1`；
            //   `for 5:0`（不写步长）**一次都不执行**，且编译期一声不吭 ✗
            //   —— 实测踩过：zigzag 放置第一版写成 `for col-1:col`，整张矩阵错位。
            //   只在**两端都是整数字面量**时判（变量边界无法静态确定 ⇒ 不猜 ✓）
            {
                long long lo = 0, hi = 0;
                long long st = 1;                       // 不写步长 = 升序
                int has_lo = ast_const_int(ast->u.for_.start, &lo);
                int has_hi = ast_const_int(ast->u.for_.end, &hi);
                int has_st = ast->u.for_.step ? ast_const_int(ast->u.for_.step, &st) : 1;
                if (has_lo && has_hi && has_st) {
                    if (st == 0) {
                        // ★ 2026-11-06：步进 0 此前**零诊断** —— VM 把 step==0 当"空循环"，
                        //   于是 `for 0:5:0` 静默一次都不执行（用户以为写了循环）。
                        warning_add_at_fmt(WARN_FOR_EMPTY_RANGE, ast->line, ast->column,
                            "for 的步进值是 **0** ⇒ 循环**一次都不执行**（VM 直接跳过）；"
                            "请写正数（升序）或负数（降序，如 `for %lld:%lld:-1`）",
                            lo, hi);
                    } else if (st > 0 && lo > hi) {
                        warning_add_at_fmt(WARN_FOR_EMPTY_RANGE, ast->line, ast->column,
                            "for %lld:%lld 是**空区间**（一次都不执行）：本语言的 for 是升序闭区间，"
                            "倒序要显式写 `for %lld:%lld:-1`",
                            lo, hi, lo, hi);
                    } else if (st < 0 && lo < hi) {
                        warning_add_at_fmt(WARN_FOR_EMPTY_RANGE, ast->line, ast->column,
                            "for %lld:%lld:%lld 是**空区间**（步长为负却把两端写反了）："
                            "倒序应写 `for %lld:%lld:-1`",
                            lo, hi, st, hi, lo);
                    }
                }
            }

            if (ast->u.for_.start) visit(s, ast->u.for_.start);
            if (ast->u.for_.end) visit(s, ast->u.for_.end);
            if (ast->u.for_.step) visit(s, ast->u.for_.step);

            // 被遍历对象的两样信息：变量名（`st`）+ struct 名（`ct.Stack`）。
            //   Iterable 改写会把 `for st to v` 变成 `for st.each() to v`，之后 `end` 就不是
            //   AST_VAR 了 ⇒ 下面 WARN_ITER_MUTATE 的"接收者识别"和"接收者类型"都要靠这里先记。
            const char* _iter_src_name = NULL;
            char _iter_struct_buf[192];
            _iter_struct_buf[0] = '\0';

            // ★ 2026-11-25（撤销当天早些时候的"容器自动改写"）：
            //   曾经这里把 `for c to v` 按**方法名**改写成 `c.to_array()` / `c.keys()` / `c.raw()`，
            //   让容器"直接可遍历"。删掉的理由 —— **编译器不该猜方法名**：
            //     · 用户结构体只要碰巧有个 `raw()`/`keys()`（哪怕返回 int），`for f to v`
            //       就会被静默劫持（实测 `func raw(): int` ⇒ 变成 `for 7 to v`，遍历 0..6，
            //       不报错也不符合预期）；
            //     · 三个名字的优先级（raw > to_array > keys）纯属约定，无处声明、无处检查，
            //       与本仓"注册即数据、拒绝名字特判"的取向冲突（同 `_env` 特判被否决那次）。
            //   现在语义回到**唯一一条**：`for <struct> to k, v` 遍历**字段**；
            //   要遍历元素就写清楚 —— `for st.raw() to v`（零分配）/ `for st.to_array() to v`（快照）
            //   / `var it = st.iter()` 游标。这些都是普通表达式，编译器一行特判都不需要。
            //   若将来要恢复语法糖，应做成**声明式**的（struct 上标注"迭代用哪个方法"），
            //   让信息来自声明而不是名字猜测。

            // ★ 2026-11-25（声明式遍历，**编译器不认识任何名字**）：
            //   判定规则 —— 被遍历的 struct 恰好实现 1 个 face、该 face 恰好 1 个方法、
            //   且那个方法返回 Array ⇒ `for c to v` 遍历**那个方法的返回值**（元素）。
            //   除此之外（0 个 face / 多个 face / 方法不返回 Array）⇒ 仍是**字段遍历**。
            //
            //   为什么不做"形状判定"（上一版就是这么写的）：形状会**误捕** —— 任何
            //   "恰好 1 个 face + 单方法 + 返回 Array" 的类型都会被当成可迭代，
            //   实测 `face Snapshot { func bytes(): Array }` + `impl Snapshot` 的 struct，
            //   `for b to k` 会去遍历 bytes 而不是字段。形状像 ≠ 声明了要遍历。
            //
            //   ⇒ 现在的判据只有一条：**impl 列表里有 `Iterable`**。
            //     `Iterable` 是语言**保留的 face 名**（地位同 `main`：不是关键字，但语言赋予语义），
            //     它的形状（1 个无参方法、返回 Array）在 face 声明处校验（visit_type_def.inc）。
            //     方法名也不是 C 里的常量 —— 从 face 声明里读（`methods[0].name`）。
            if (ast->u.for_.end && !ast->u.for_.start) {
                TypeInfo* et = infer_expr_type(s, ast->u.for_.end);
                // 记下"谁被遍历"（变量名 + struct 名），供 WARN_ITER_MUTATE 用
                if (ast->u.for_.end->kind == AST_VAR && ast->u.for_.end->u.var.name) {
                    _iter_src_name = ast->u.for_.end->u.var.name;
                }
                if (et && et->kind == TYPE_STRUCT && et->struct_name) {
                    snprintf(_iter_struct_buf, sizeof(_iter_struct_buf), "%s", et->struct_name);
                }
                if (et && !et->nullable && et->kind == TYPE_STRUCT && et->struct_name) {
                    ObjStructDef* sdef = struct_def_find(et->struct_name);
                    ObjFaceDef* fdef = face_def_find("Iterable");   // ← 语言保留名，仅此一处
                    if (sdef && fdef && struct_implements_face(sdef, fdef) &&
                        fdef->method_count == 1 && fdef->methods[0].name) {
                        Ast* endNode = ast->u.for_.end;
                        Ast* fa = ast_new(AST_FIELD_ACCESS, endNode->line);
                        fa->line = endNode->line;
                        fa->column = endNode->column;
                        fa->u.field_access.obj = endNode;
                        fa->u.field_access.field_name = strdup(fdef->methods[0].name);
                        fa->u.field_access.field_index = -1;
                        Ast* call = ast_new(AST_CALL, endNode->line);
                        call->line = endNode->line;
                        call->column = endNode->column;
                        call->u.call.callee = fa;
                        ast->u.for_.end = call;
                        // 方法调用要立刻 visit：否则没经方法解析，codegen 拿不到方法表
                        visit(s, ast->u.for_.end);
                    }
                }
                if (et) type_free(et);
            }

            // ★ 2026-11-08：for 头的类型检查。
            //   此前 `for 0:10:"x"`（步长是字符串）**静默一次都不执行** ✗；
            //   `for true to i` / `for null to i` 同样静默 0 次。
            //   口径：步长必须是数字（错误）；上限是 bool/null 时给警告（不改语义）。
            if (ast->u.for_.step) {
                TypeInfo* stt = infer_expr_type(s, ast->u.for_.step);
                if (stt && stt->kind != TYPE_ANY && stt->kind != TYPE_INT &&
                    stt->kind != TYPE_FLOAT && stt->kind != TYPE_BIGINT &&
                    stt->kind != TYPE_ENUM) {
                    error_add_at_fmt(ERR_TYPE_MISMATCH,
                        ast->u.for_.step->line, ast->u.for_.step->column,
                        "for 的步长必须是数字（int / float），实际是 '%s' —— "
                        "VM 会把它当成空循环（一次都不执行）",
                        type_to_string(stt));
                }
                if (stt) type_free(stt);
            }
            // ★ 2026-11-15（WARN_ITER_MUTATE）：被遍历对象是不是 Dict（决定"索引赋值"算不算
            //   结构性修改 —— 数组 `arr[i] = v` 是改元素，字典 `d[k] = v` 是加键）
            int _iter_is_dict = 0;
            if (ast->u.for_.end) {
                TypeInfo* et = infer_expr_type(s, ast->u.for_.end);
                // ★ 2026-11-09：容器遍历（`for 集合 to 元素`，AST 里 start==NULL）与数字区间
                //   要分开说 —— VM 从 2026-11-08 起对 **null 容器**是**运行时错误**
                //   （不再是"静默 0 次"），所以这里不能再说"一次都不执行"（那是旧口径 ✗）。
                //   判据只看**静态**类型：`Array[T]?` / `Dict?`（nullable）或 null 字面量。
                int is_container_loop = (ast->u.for_.start == NULL);
                if (is_container_loop && et && et->kind == TYPE_DICT) _iter_is_dict = 1;
                if (is_container_loop && et && (et->kind == TYPE_NULL || et->nullable)) {
                    warning_add_at_fmt(WARN_FOR_EMPTY_RANGE, ast->line, ast->column,
                        "for 的遍历对象是 '%s'（null 或可空类型）⇒ 运行时会报错"
                        "「for 的遍历对象是 null」；请先 `if x != null` 再遍历，"
                        "或把容器初始化成 `= []`",
                        type_to_string(et));
                } else if (is_container_loop && et && et->kind == TYPE_FACE) {
                    // ★ 2026-11-26：`for <face 类型的变量> to v` —— face 没有字段，
                    //   也不是"实现了 Iterable 的具体类型" ⇒ VM **一次都不进**，且此前零诊断。
                    //   实测：`Iterable it = st; for it to v { }` 静默 0 次（最难查的一类）。
                    warning_add_at_fmt(WARN_FOR_EMPTY_RANGE, ast->line, ast->column,
                        "for 的遍历对象是 '%s'（face 类型）⇒ 一次都不执行"
                        "（face 本身没有字段；要遍历元素请先收窄成具体 struct，"
                        "如 `if x is 具体类型 => t { for t to v … }`）",
                        type_to_string(et));
                } else if (et && (et->kind == TYPE_NULL || et->kind == TYPE_BOOL)) {
                    warning_add_at_fmt(WARN_FOR_EMPTY_RANGE, ast->line, ast->column,
                        "for 的上限是 '%s' ⇒ 循环一次都不执行；"
                        "数字范围请给数字，遍历容器请给 Array / Dict / string",
                        type_to_string(et));
                } else if (ast->u.for_.start && et && et->kind != TYPE_ANY &&
                           et->kind != TYPE_INT && et->kind != TYPE_FLOAT &&
                           et->kind != TYPE_BIGINT && et->kind != TYPE_ENUM) {
                    // ★ 2026-11-08：`for 0:"a"`（上限是字符串等非数字）此前**零诊断**，
                    //   实测起点 0 时跑一次、起点 ≥1 时一次都不跑（数字和字符串比较的
                    //   隐式转换）⇒ 循环次数不可预期。
                    //   ⚠ 必须带 `for_.start`：`for 集合 to 变量`（容器遍历）在 AST 里是
                    //     start=NULL、end=集合（parser 把集合塞进 end）⇒ 不加这层会把
                    //     全部容器遍历误报成"上限不是数字"（实测 Aria 刷出 86 条 ✗）。
                    warning_add_at_fmt(WARN_FOR_EMPTY_RANGE, ast->line, ast->column,
                        "for 的上限是 '%s'，不是数字 ⇒ 循环次数不可预期"
                        "（实测起点 0 时执行一次、起点 ≥1 时一次都不执行）；"
                        "数字范围请给数字，遍历容器请写 `for 集合 to 变量`（**不带 ':'**）",
                        type_to_string(et));
                }
                if (et) type_free(et);
            }

            // 注（2026-10-18）：这里曾试过加 WARN_FOR_REVERSED（"`for 变量 to 集合` 写反"），
            //   实测后**撤掉**了 —— 前提是错的：`for s to G` 不是"写反"，而是把 **s 当集合**
            //   （字符串按字符遍历：`for "abc" to ch` ⇒ a/b/c；空串 ⇒ 0 次）。本语言只有
            //   `for 集合 to 元素` 一种形状，不存在"两个操作数可交换"的写法 ⇒ 没有可判据的反转。

            ast->u.for_.loop_var_index = allocate_local_index(s);
            ast->u.for_.end_index = allocate_local_index(s);
            ast->u.for_.step_index = allocate_local_index(s);
            ast->u.for_.start_index = allocate_local_index(s);
            ast->u.for_.counter_index = allocate_local_index(s);
            
            // 如果有索引变量，分配索引
            if (ast->u.for_.index_var_name) {
                ast->u.for_.index_var_index = allocate_local_index(s);
            }

            if (ast->u.for_.body) {
                Scope* for_scope = scope_new(s->current, 0);
                for_scope->is_loop = 1;  // 标记为循环作用域
                s->current = for_scope;

                if (ast->u.for_.var_name) {
                    Symbol* sym = scope_define(s->current, ast->u.for_.var_name, SYM_LOCAL);
                    if (sym) {
                        sym->index = ast->u.for_.loop_var_index;
                        // 根据循环类型推断变量类型
                        // 如果 start 为 NULL，说明是遍历语法 (for d to v)
                        // 否则是数值循环 (for 1:10 to i)
                        if (ast->u.for_.start == NULL && ast->u.for_.end) {
                            // 遍历语法：根据被遍历对象推断类型
                            TypeInfo* iterable_type = infer_expr_type(s, ast->u.for_.end);
                            if (iterable_type) {
                                if (iterable_type->kind == TYPE_DICT) {
                                    // ★ 2026-12-04（压测）：字典遍历的第一个变量是**键**，
                                    //   类型必须取 `Dict[K,V]` 的 key_type —— 此前硬编码成
                                    //   string ⇒ `Dict[int,string]` 上 `for d to k` 的 k
                                    //   静态类型是 string，但运行期真是 int：
                                    //     · `int n = k` 被误报；`string s = k` 却编译通过、
                                    //       s 里装着 int（静默错值）。
                                    if (iterable_type->key_type) {
                                        sym->type = type_copy(iterable_type->key_type);
                                    } else {
                                        sym->type = type_new(TYPE_ANY);
                                    }
                                } else if (iterable_type->kind == TYPE_STRUCT) {
                                    // struct 遍历，键是字段名（string 类型）
                                    sym->type = type_new(TYPE_STRING);
                                } else if (iterable_type->kind == TYPE_ARRAY && iterable_type->element_type) {
                                    // 数组遍历，元素类型
                                    sym->type = type_copy(iterable_type->element_type);
                                } else if (iterable_type->kind == TYPE_ARRAY) {
                                    // 空数组遍历，元素类型未知，设为 any
                                    sym->type = type_new(TYPE_ANY);
                                } else if (iterable_type->kind == TYPE_STRING) {
                                    // 字符串遍历，字符是 string 类型
                                    sym->type = type_new(TYPE_STRING);
                                } else if (iterable_type->kind == TYPE_INT) {
                                    // 数值简写循环：for 5 to i（等价于 for 0:4 to i）
                                    sym->type = type_new(TYPE_INT);
                                } else if (iterable_type->kind == TYPE_FLOAT) {
                                    // 浮点简写循环：for 5.0 to i
                                    sym->type = type_new(TYPE_FLOAT);
                                } else if (iterable_type->kind == TYPE_ENUM) {
                                    // 枚举迭代（for E to v）：成员值是整数常量 ⇒ int
                                    // （与 EnumName.member 的推断一致；超过 int48 的成员值运行期
                                    // 自动升级为 bigint）。此前这里掉进「默认为 any」，于是
                                    // `s = s + v` 报「实际类型 any」，用户只能写 _int(v) 绕过，
                                    // 且 any 会把后续类型错误一起吞掉。
                                    sym->type = type_new(TYPE_INT);
                                } else if (iterable_type->kind == TYPE_ANY) {
                                    // any 类型：编译期无法确定，推断为 any
                                    sym->type = type_new(TYPE_ANY);
                                } else {
                                    // 默认为 any
                                    sym->type = type_new(TYPE_ANY);
                                }
                            } else {
                                sym->type = type_new(TYPE_ANY);
                            }
                            if (iterable_type) type_free(iterable_type);
                        } else {
                            // 数值循环，变量是 int 类型
                            sym->type = type_new(TYPE_INT);
                        }
                        sym->is_in_loop = 1;  // 标记为循环变量
                    }
                }
                
                // 定义索引/值变量（如果有）
                if (ast->u.for_.index_var_name) {
                    Symbol* idx_sym = scope_define(s->current, ast->u.for_.index_var_name, SYM_LOCAL);
                    if (idx_sym) {
                        idx_sym->index = ast->u.for_.index_var_index;
                        // 根据遍历类型确定第二个变量的类型
                        if (ast->u.for_.start == NULL && ast->u.for_.end) {
                            TypeInfo* iterable_type = infer_expr_type(s, ast->u.for_.end);
                            if (iterable_type && iterable_type->kind == TYPE_DICT) {
                                // 字典遍历：第二个变量是值
                                if (iterable_type->value_type) {
                                    idx_sym->type = type_copy(iterable_type->value_type);
                                } else {
                                    idx_sym->type = type_new(TYPE_ANY);
                                }
                            } else if (iterable_type && iterable_type->kind == TYPE_STRUCT) {
                                // struct 遍历：第二个变量是字段值（类型未知，设为 any）
                                idx_sym->type = type_new(TYPE_ANY);
                            } else {
                                // 数组/字符串遍历：第二个变量是索引（int）
                                idx_sym->type = type_new(TYPE_INT);
                            }
                            // infer_expr_type 返回的是**调用方拥有的副本** ⇒ 用完必须释放
                            if (iterable_type) type_free(iterable_type);
                        } else {
                            // 数值循环：第二个变量是索引（int）
                            idx_sym->type = type_new(TYPE_INT);
                        }
                        idx_sym->is_in_loop = 1;
                    }
                }

                // ★ 2026-11-15（WARN_ITER_MUTATE）：`for 容器 to x { 容器.remove(...) }`
                //   会**跳过**下一个元素/键（遍历按下标推进），字典还会"边加边遍历"。
                //   实测零诊断 ⇒ 补一条警告（只认同一个变量名的结构性修改，少报不误报）。
                //   ⚠ 必须在 **visit(body) 之前**扫：语义阶段会把 `arr.add(…)` 这种
                //     "变量当模块名"的 MODULE_CALL **就地改写成 AST_CALL**（见 visit_module.inc），
                //     改完再扫就认不出接收者了（第一版就是在后面扫、结果一条都没报 ✗）。
                //   接收者名字用改写前记下的 `_iter_src_name`（否则容器那条永远认不到）；
                //   struct 名一并传进去 —— struct 的"会改结构"方法靠 `mut` 声明判定，
                //   内置 Array/Dict 仍走名字表（它们的 API 由语言规定）。
                if (ast->u.for_.start == NULL) {
                    const char* _scan_name = _iter_src_name;
                    if (!_scan_name && ast->u.for_.end &&
                        ast->u.for_.end->kind == AST_VAR && ast->u.for_.end->u.var.name) {
                        _scan_name = ast->u.for_.end->u.var.name;
                    }
                    if (_scan_name) {
                        semantic_check_iter_mutation(_scan_name, ast->u.for_.body, _iter_is_dict,
                                                     _iter_struct_buf[0] ? _iter_struct_buf : NULL);
                    }
                }

                if (ast->u.for_.body->kind == AST_BLOCK) {
                    visit_list(s, &ast->u.for_.body->u.block);
                } else {
                    visit(s, ast->u.for_.body);
                }
                s->current = for_scope->parent;
                if (!s->is_lsp_mode) {
                    scope_detach_child(s->current, for_scope);
                    scope_free(for_scope);
                }
            }
            s->for_in_lhs = _saved_for_in_lhs;  // ★ Q3：恢复（for 体里可能嵌套覆盖过）
            s->for_in_lhs_name = _saved_for_in_name;
            sem_local_release(s, _mark_for);   // ★ 槽位回收：见 case 开头的说明
            break;
        }

        case AST_SWITCH: {
            // ★ 槽位回收：case 的 `is T => name` 绑定槽位、解构槽位、各 case 体内声明的
            //   局部变量都在本语句结束失效 ⇒ 记标记、末尾回退。
            int _mark_switch = sem_local_mark(s);

            // ★ 2026-11-10（P4 enum 载荷 步 4/6）：带载荷 enum 的 switch 模式
            //   `case Msg.progress(d, t)` ⇒ `switch m.tag { case 0 { var d = m.p0; … } }`
            //   ⚠ 必须在下面 visit 主题之前：改写会把主题换成 `m.tag`、把 case 值换成
            //     tag 常量；晚改就会先把 `Msg.progress(d, t)` 当成"构造"改写掉 ✗
            //   ★ 返回 1 = 已报根因错（主题不是本 enum 的变量）⇒ **跳过整个 switch**：
            //     否则 case 里的 `Msg.成员(绑定)` 会被当构造再求值一次、绑定变量报未定义
            //     ⇒ 一个写法错刷 7 条（实测）。
            if (sem_enum_payload_desugar_switch(s, ast)) {
                sem_local_release(s, _mark_switch);
                break;
            }

            visit(s, ast->u.switch_.expr);

            // ★ N15（2026-10-24）：**case 常量值的类型与 switch 表达式不一致** ⇒ 警告。
            //   运行期（vm.c 的 switch_lookup_index）把 case 值**按类型分组**，按表达式类型
            //   选查找段 ⇒ 类型对不上的 case **永远不会命中**，而原来一声不吭（round8 实测：
            //   `var x = "hi"; switch x { case 1 {…} case "hi" {…} }` 编过、只输出 string case）。
            //   ⚠ 用**警告**不用错误：既有性能测试 test_op_switch_lookup 就故意用
            //     `switch sv`（string）配 `case 0/1/2/3`（int）来压查找路径（那里 default 全接）。
            //   ⚠ 数值族（int/float/bigint/enum）内部不报：`switch fv`（float）配 `case 0` 是
            //     常见写法，且 `0 == 0.0` 在运行期能命中（同属数值比较）✓
            //   ⚠ 判据用的是 case 值**visit 之后缓存的 cached_type**（见下面 case 循环里的
            //     "values 访问完就检查"那段）⇒ 不再为每个值多推一遍类型 ✓
            TypeInfo* sw_expr_type = infer_expr_type(s, ast->u.switch_.expr);

            // ★ 2026-11-10（诊断压测发现）：**case 用了另一个 enum 的成员**
            //   两个 int 枚举的成员都是整数 ⇒ N15 那条"数值族内部不报"会整条放过，
            //   于是 `switch a { case B.x {…} }` 只要 B.x 的数值恰好等于某个 A 成员，
            //   就会**静默命中错误分支**（实测：A.x=0、B.x=0 ⇒ 走了 B.x 那条）。
            //   ⚠ 必须在 visit(case 值)**之前**查：枚举成员访问在语义阶段会被改写成
            //     AST_NUM（cached_type 也变成 int），改完就看不出它来自哪个 enum 了。
            //   ★ 2026-11-28（压测）：**主题也要认 `var` 推断的 enum_origin**。
            //   此前只认 `sw_expr_type->kind == TYPE_ENUM`（`A c = A.X` 这种显式类型）。
            //   但最常见的写法是 `var c = A.X`：成员在语义期被折成纯数字 ⇒ c 被推成 int，
            //   kind 不再是 TYPE_ENUM ⇒ 整条检查被跳过。实测 `var c = A.X; switch c {
            //   case A.Y {} case B.X {} }`（A.X=0/B.X=0）**静默命中 B.X 错误分支** ✗
            //   —— 与穷尽性检查同口径，靠符号上的 enum_origin 兜底找回来源枚举。
            const char* sw_enum_name = NULL;
            if (sw_expr_type && sw_expr_type->kind == TYPE_ENUM && sw_expr_type->struct_name) {
                sw_enum_name = sw_expr_type->struct_name;
            } else if (ast->u.switch_.expr && ast->u.switch_.expr->kind == AST_VAR &&
                       ast->u.switch_.expr->u.var.name) {
                Symbol* vs = scope_resolve(s->current, ast->u.switch_.expr->u.var.name);
                if (vs && vs->enum_origin) {
                    Symbol* esym = scope_resolve(s->current, vs->enum_origin);
                    if (esym && esym->type && esym->type->kind == TYPE_ENUM &&
                        esym->type->struct_name) {
                        sw_enum_name = esym->type->struct_name;
                    } else {
                        // ★ 2026-11-28（压测续）：`var c = m.Color.RED`（import as m、不经 use）
                        //   本地作用域里**没有**枚举符号 ⇒ scope_resolve 失败。此时 enum_origin
                        //   本身就是枚举名；仅在"某个导入模块确实导出了同名 enum"时才采信，
                        //   避免把偶然的 int 变量误判成枚举（宁漏勿误报）。
                        for (int mi = 0; mi < s->imported_module_count; mi++) {
                            ImportedModuleInfo* im = &s->imported_modules[mi];
                            if (im->sym_table &&
                                module_symbol_table_find_enum(im->sym_table, vs->enum_origin)) {
                                sw_enum_name = vs->enum_origin;
                                break;
                            }
                        }
                    }
                }
            }
            if (sw_enum_name) {
                for (int ci = 0; ci < ast->u.switch_.case_count; ci++) {
                    AstList* cvl = &ast->u.switch_.cases[ci].values;
                    for (int j = 0; j < cvl->count; j++) {
                        Ast* cv0 = cvl->items[j];
                        if (!cv0) continue;
                        // 这个 case 值属于哪个 enum（两种 AST 形状都要认）：
                        //   ① `Other.BLUE`            ⇒ AST_MODULE_ACCESS（本地/use 枚举）
                        //   ② `m.Color.RED`（import as）⇒ AST_FIELD_ACCESS(obj = `m.Color`)
                        const char* case_enum_name = NULL;
                        if (cv0->kind == AST_MODULE_ACCESS) {
                            const char* oname = cv0->u.module_access.module_name;
                            if (!oname || !cv0->u.module_access.member_name) continue;
                            Symbol* osym = scope_resolve(s->current, oname);
                            if (!osym || !osym->type || osym->type->kind != TYPE_ENUM ||
                                !osym->type->struct_name) continue;
                            case_enum_name = osym->type->struct_name;
                        } else if ((cv0->kind == AST_FIELD_ACCESS || cv0->kind == AST_INDEX)) {
                            // `m.Color.RED`（import as）两种 AST 形状：
                            //   AST_FIELD_ACCESS(obj=`m.Color`)  或 AST_INDEX(obj=`m.Color`, "RED")
                            // obj 是 module_access(module=m, member=Color) ⇒ m 导出 enum Color 才算
                            Ast* ob = (cv0->kind == AST_INDEX) ? cv0->u.index.obj
                                                               : cv0->u.field_access.obj;
                            if (!ob || ob->kind != AST_MODULE_ACCESS) continue;
                            const char* mname = ob->u.module_access.module_name;
                            const char* ename = ob->u.module_access.member_name;
                            if (!mname || !ename) continue;
                            ImportedModuleInfo* obmi = find_imported_module(s, mname);
                            if (!obmi || !obmi->sym_table ||
                                !module_symbol_table_find_enum(obmi->sym_table, ename)) continue;
                            case_enum_name = ename;
                        } else {
                            continue;
                        }
                        if (strcmp(case_enum_name, sw_enum_name) != 0) {
                            error_add_at_fmt(ERR_SEMANTIC, cv0->line, cv0->column,
                                "case 用的是 enum '%s' 的成员，而 switch 的主题是 enum '%s' —— "
                                "两个 enum 的成员都是整数、数值撞上就会**静默命中错误分支**；"
                                "请改成 `%s` 的成员（要按类型分支请写 `case is`）",
                                case_enum_name, sw_enum_name, sw_enum_name);
                        }
                    }
                }
            }

            for (int i = 0; i < ast->u.switch_.case_count; i++) {
                Scope* case_scope = scope_new(s->current, 0);
                // ★ 2026-11-11：case 作用域标记 is_switch ⇒ `break` 在 case 里合法
                //   （离开 switch；见 visit_stmt.inc 的 AST_BREAK / codegen 的 loop_head）
                case_scope->is_switch = 1;
                s->current = case_scope;

                // case is Type 模式：解析 guard_var 的符号引用，并修正类型（struct -> face/enum）
                if (ast->u.switch_.cases[i].is_type_match && ast->u.switch_.cases[i].match_type) {
                    // 遍历 match_types，逐个递归修正 struct→face/enum（含 Array/Dict/Ptr 实参）
                    if (ast->u.switch_.cases[i].match_types) {
                        for (int mi = 0; mi < ast->u.switch_.cases[i].match_type_count; mi++) {
                            resolve_type_names(s, &ast->u.switch_.cases[i].match_types[mi]);
                        }
                    } else {
                        // 单类型回退
                        resolve_type_names(s, &ast->u.switch_.cases[i].match_type);
                    }
                    // 解析 guard_var 的符号引用
                    if (ast->u.switch_.cases[i].guard_var) {
                        SymRef ref;
                        memset(&ref, 0, sizeof(ref));
                        Symbol* sym = resolve_variable_with_upvalue(s, ast->u.switch_.cases[i].guard_var, &ref);
                        if (ref.name) {
                            ast->u.switch_.cases[i].guard_var_ref.kind = ref.kind;
                            ast->u.switch_.cases[i].guard_var_ref.index = ref.index;
                            ast->u.switch_.cases[i].guard_var_ref.name = strdup(ref.name);
                        } else if (sym) {
                            ast->u.switch_.cases[i].guard_var_ref.kind = sym->kind;
                            ast->u.switch_.cases[i].guard_var_ref.index = sym->index;
                            ast->u.switch_.cases[i].guard_var_ref.name = strdup(sym->name);
                        }
                        symref_dispose(&ref);
                    }
                }

                // 类型守卫：在 case 分支内收窄变量类型（与 if-is 一致）
                if (ast->u.switch_.cases[i].guard_var && ast->u.switch_.cases[i].match_type) {
                    SymRef narrow_ref;
                    memset(&narrow_ref, 0, sizeof(narrow_ref));
                    Symbol* original_sym = resolve_variable_with_upvalue(s, ast->u.switch_.cases[i].guard_var, &narrow_ref);
                    if (narrow_ref.name) {
                        SymKind guard_kind = guard_shadow_kind(narrow_ref.kind);
                        Symbol* guard_sym = scope_define(s->current, ast->u.switch_.cases[i].guard_var, guard_kind);
                        if (guard_sym) {
                            // 数组类型保持原类型（与 if-is 一致：Array[int] + is Array → 保持 Array[int]）
                            if (original_sym && original_sym->type && original_sym->type->kind == TYPE_ARRAY &&
                                ast->u.switch_.cases[i].match_type->kind == TYPE_ARRAY) {
                                guard_sym->type = type_copy(original_sym->type);
                            } else {
                                guard_sym->type = type_copy(ast->u.switch_.cases[i].match_type);
                            }
                            guard_sym->index = narrow_ref.index;  // 复用原始变量槽位
                        }
                    }
                    symref_dispose(&narrow_ref);
                }

                // case is Type => var 绑定：在 case 作用域内定义新局部变量
                // 绑定变量类型为 match_type，供 case 体内使用
                if (ast->u.switch_.cases[i].guard_bind_var &&
                    ast->u.switch_.cases[i].match_type) {
                    Symbol* bind_sym = scope_define(s->current,
                        ast->u.switch_.cases[i].guard_bind_var, SYM_LOCAL);
                    if (bind_sym) {
                        bind_sym->type = type_copy(ast->u.switch_.cases[i].match_type);
                        bind_sym->index = allocate_local_index(s);
                        bind_sym->is_initialized = 1;
                        ast->u.switch_.cases[i].guard_bind_index = bind_sym->index;
                    }
                }

                // case is Type 解构：定义解构变量（如 case is Point(x, y)）
                if (ast->u.switch_.cases[i].destructure_count > 0 &&
                    ast->u.switch_.cases[i].match_type &&
                    ast->u.switch_.cases[i].match_type->kind == TYPE_STRUCT &&
                    ast->u.switch_.cases[i].match_type->struct_name) {
                    // 查找 struct 定义，获取字段类型
                    Symbol* struct_def_sym = scope_resolve(s->root_scope, ast->u.switch_.cases[i].match_type->struct_name);
                    if (!struct_def_sym) {
                        struct_def_sym = scope_resolve(s->current, ast->u.switch_.cases[i].match_type->struct_name);
                    }
                    if (struct_def_sym && struct_def_sym->struct_field_types) {
                        // 分配索引数组和字段名数组
                        int dcount = ast->u.switch_.cases[i].destructure_count;
                        ast->u.switch_.cases[i].destructure_indices =
                            malloc(sizeof(int) * dcount);
                        ast->u.switch_.cases[i].destructure_field_names =
                            malloc(sizeof(char*) * dcount);
                        for (int di = 0; di < dcount; di++) {
                            ast->u.switch_.cases[i].destructure_indices[di] = -1;
                            ast->u.switch_.cases[i].destructure_field_names[di] = NULL;
                            const char* var_name = ast->u.switch_.cases[i].destructure_vars[di];
                            if (strcmp(var_name, "_") == 0) continue;  // _ 跳过
                            if (di < struct_def_sym->struct_field_count) {
                                // 保存对应的 struct 字段名（供 codegen 使用）
                                ast->u.switch_.cases[i].destructure_field_names[di] =
                                    strdup(struct_def_sym->struct_field_names[di]);
                                Symbol* dvar = scope_define(s->current, var_name, SYM_LOCAL);
                                if (dvar) {
                                    dvar->type = type_copy(struct_def_sym->struct_field_types[di]);
                                    dvar->index = allocate_local_index(s);
                                    dvar->is_initialized = 1;
                                    ast->u.switch_.cases[i].destructure_indices[di] = dvar->index;
                                }
                            }
                        }
                    }
                }

                for (int j = 0; j < ast->u.switch_.cases[i].values.count; j++) {
                    visit(s, ast->u.switch_.cases[i].values.items[j]);
                }

                // ★ N15（2026-10-24）：case 值的类型 vs switch 表达式类型 ⇒ `[case类型不可达]` 警告。
                //   放在**values 访问之后**：直接读 visit 缓存下来的 `cached_type`，
                //   不必再为每个值多推一遍类型 ✓（见 case 开头那段说明）
                //   ⚠ 历史教训（**别退回到"报错"**）：第四轮曾把这件事做成编译**错误** ⇒
                //     · test_enum_param：`case` 用 enum 成员（TYPE_ENUM 而非 int）
                //     · test_op_switch_lookup:116-126：`switch sv`（string）配 `case 0..3`（int）
                //       是**性能测试里故意这么写的**
                //     ⇒ 3 个既有测试全挂、检查被回退。现在是**警告**（数值族内部不报），
                //     两个用例都照常通过 ✓
                if (sw_expr_type && sw_expr_type->kind != TYPE_ANY &&
                    sw_expr_type->kind != TYPE_INFER && sw_expr_type->kind != TYPE_UNKNOWN &&
                    !ast->u.switch_.cases[i].is_type_match) {
                    TypeKind sk = sw_expr_type->kind;
                    int sk_num = (sk == TYPE_INT || sk == TYPE_FLOAT ||
                                  sk == TYPE_BIGINT || sk == TYPE_ENUM);
                    for (int j = 0; j < (int)ast->u.switch_.cases[i].values.count; j++) {
                        Ast* cv = ast->u.switch_.cases[i].values.items[j];
                        // ★ 2026-11-02（C4）：区间 case（`case 1 to 3`）整体不是"单值"，
                        //   它的端点类型由 codegen 的比较链负责，这里不参与「值 + 类型」匹配判定。
                        // ★ 2026-12-03（压测）：但**主题类型 / 空区间**仍要在这里判 ——
                        //   区间只在数值 / enum 主题上生效；`switch s`（string）配 `case 1:2`
                        //   （甚至 `case "a":"c"`）此前编译全绿、运行期永远不命中 ✗；
                        //   空区间（`case 9:3`）同样永远不命中，与 `for 5:1` 的「空循环」同族 ✗
                        if (cv->kind == AST_RANGE) {
                            if (!sk_num) {
                                warning_add_at_fmt(WARN_SWITCH_CASE_TYPE, cv->line, cv->column,
                                    "case 区间只在数值 / enum 主题上生效，但 switch 表达式的类型是 %s —— "
                                    "这个区间**永远不会命中**；请改成同类型的值，或按类型分支 `case is ...`",
                                    type_kind_to_string(sk));
                            } else {
                                long long lo = 0, hi = 0;
                                if (ast_const_int(cv->u.range.start, &lo) &&
                                    ast_const_int(cv->u.range.end, &hi)) {
                                    int empty = cv->u.range.inclusive ? (lo > hi) : (lo >= hi);
                                    if (empty) {
                                        warning_add_at_fmt(WARN_SWITCH_CASE_TYPE, cv->line, cv->column,
                                            "case 区间 %lld:%lld 是空区间 —— 这个分支**永远不会命中**；"
                                            "请改成有效的区间（闭区间写成 `case 1:5`）",
                                            lo, hi);
                                    }
                                }
                            }
                            continue;
                        }
                        TypeInfo* cv_type = cv->cached_type;
                        int owned = 0;
                        if (!cv_type) { cv_type = infer_expr_type(s, cv); owned = 1; }
                        if (!cv_type) continue;
                        TypeKind ck = cv_type->kind;
                        int ck_num = (ck == TYPE_INT || ck == TYPE_FLOAT ||
                                      ck == TYPE_BIGINT || ck == TYPE_ENUM);
                        int comparable = (ck == TYPE_ANY || ck == TYPE_INFER || ck == TYPE_UNKNOWN ||
                                          ck == TYPE_NULL || ck == TYPE_POISON ||
                                          ck == sk || (ck_num && sk_num));
                        if (!comparable) {
                            warning_add_at_fmt(WARN_SWITCH_CASE_TYPE, cv->line, cv->column,
                                "case 值的类型（%s）与 switch 表达式的类型（%s）不一致 —— "
                                "switch 按『值 + 类型』匹配，这个 case **永远不会命中**；"
                                "要按类型分支请写 `case is %s => v`，否则把 case 值改成同一类型",
                                type_kind_to_string(ck), type_kind_to_string(sk),
                                type_kind_to_string(ck));
                        }
                        if (owned) type_free(cv_type);
                    }
                }

                // ★ 2026-10-16：**多类型 case 的窄化上下文**压栈（出体后弹 ✓）
                //   窄化只取首类型（上面 `guard_sym->type = match_type` 就是它）⇒ case 体里
                //   `x.f` 的下标按首类型取；候选类型间下标不一致时必须**编译期拦下** ✗
                //   （由来与取舍见 SemUnionNarrow 的说明块；检查在 semantic_check_union_field ✓）
                int _pushed_union = 0;
                if (ast->u.switch_.cases[i].is_type_match &&
                    ast->u.switch_.cases[i].match_type_count > 1 &&
                    ast->u.switch_.cases[i].guard_var &&
                    ast->u.switch_.cases[i].match_types &&
                    s->union_narrow_count < SEM_UNION_NARROW_MAX) {
                    SemUnionNarrow* uc = &s->union_narrow[s->union_narrow_count++];
                    uc->var = ast->u.switch_.cases[i].guard_var;
                    uc->types = ast->u.switch_.cases[i].match_types;
                    uc->type_count = ast->u.switch_.cases[i].match_type_count;
                    _pushed_union = 1;
                }

                if (ast->u.switch_.cases[i].body->kind == AST_BLOCK) {
                    visit_list(s, &ast->u.switch_.cases[i].body->u.block);
                } else {
                    visit(s, ast->u.switch_.cases[i].body);
                }

                if (_pushed_union) s->union_narrow_count--;   // 出了 case 体就弹（不泄漏到别的分支 ✓）

                s->current = case_scope->parent;
                if (!s->is_lsp_mode) {
                    scope_detach_child(s->current, case_scope);
                    scope_free(case_scope);
                }
            }

            // ★ 2026-11-05：重复 case 值检查（`case 1` 写两遍 ⇒ 后者永远不会执行）
            //   放在所有 case 的 values 都访问完（枚举成员此时已折叠成 AST_NUM ✓）
            sw_check_dup_cases(ast);

            if (ast->u.switch_.default_body) {
                Scope* default_scope = scope_new(s->current, 0);
                default_scope->is_switch = 1;   // 同 case：default 分支里的 break 也合法
                s->current = default_scope;
                if (ast->u.switch_.default_body->kind == AST_BLOCK) {
                    visit_list(s, &ast->u.switch_.default_body->u.block);
                } else {
                    visit(s, ast->u.switch_.default_body);
                }
                s->current = default_scope->parent;
                if (!s->is_lsp_mode) {
                    scope_detach_child(s->current, default_scope);
                    scope_free(default_scope);
                }
            }
            sem_local_release(s, _mark_switch);   // ★ 槽位回收：见 case 开头的说明

            // ★ 2026-11-10（P4）：**enum 的 switch 穷尽性**
            //   主题是 enum、case 没盖全、又没有 default ⇒ 警告并列出漏掉的成员。
            //   为什么只警告不用错误：运行期语义就是"没命中就穿过去"，那不算错；而且
            //   `switch x { case A {…} }` 只关心一个分支的写法在既有代码里是合法的
            //   （评估报告把"没有穷尽检查"列为劝退点 —— 要的是提示，不是拦截）。
            //   ⚠ 判据"宁漏勿误报"（与 WARN_SWITCH_CASE_TYPE 同口径）：case 值里只要有
            //     一个编译期认不出的形状（表达式 / 变量 / 函数调用 / case is），整条放弃。
            //   ⚠ 枚举成员访问在语义阶段**已被改写成 AST_NUM**（见 visit_module.inc 的
            //     "enum 值解析成常量"那段），所以这里主要读 AST_NUM；同模块的
            //     `Color.red` 若还保持 AST_FIELD_ACCESS 也一并认。
            if (!ast->u.switch_.default_body) {
                // ★ 2026-11-23（压测）：解析"主题来自哪个枚举"，**两条路**都要认：
                //   ① 类型就是 enum（`Mode m = …` / 形参 `Mode m`）—— 原有路径 ✓
                //   ② 类型是 int，但变量是**用枚举成员初始化**的（`var m = Mode.on`）——
                //      成员在语义期被折成纯数字 ⇒ m 被推成 int，此时靠符号上的 enum_origin 兜底。
                //      实测这条路此前**零警告**（`switch m` 少 case 也不提示），而它恰恰是最常见的写法 ✗
                Symbol* esym = NULL;
                ModuleEnumSymbol* mesym = NULL;   // ★ import-as 形态：跨界枚举没有本地 Symbol
                const char* want_name = NULL;      // 主题指向的枚举名（两条路都先记下来）
                if (sw_expr_type && sw_expr_type->kind == TYPE_ENUM && sw_expr_type->struct_name) {
                    want_name = sw_expr_type->struct_name;
                } else if (ast->u.switch_.expr && ast->u.switch_.expr->kind == AST_VAR &&
                           ast->u.switch_.expr->u.var.name) {
                    Symbol* vs = scope_resolve(s->current, ast->u.switch_.expr->u.var.name);
                    if (vs && vs->enum_origin) want_name = vs->enum_origin;
                }
                if (want_name) esym = scope_resolve(s->current, want_name);
                // ⚠ 兜底路径（`var m = Mode.on`）下 `sw_expr_type->struct_name` 是 NULL，
                //   下面两处要用枚举名（case 值比对 / 警告文案）⇒ 统一取一个非空的名字。
                //   ★ 注意：跨模块时 esym 为 NULL，但 want_name 仍非空 ⇒ 不能只回退到 esym->name
                const char* ename = want_name ? want_name : (esym ? esym->name : NULL);
                // ★ 2026-11-28（压测续）：`import as m`、不经 `use` 的形态
                //   （`func go(m.Status c)` / `var c = m.Status.OK`）里枚举**不在本地作用域**
                //   ⇒ scope_resolve 失败、esym 为 NULL ⇒ 整条穷尽性检查被跳过（实测零警告）✗
                //   与上面外来 case 的检查同口径：到已导入模块的符号表里按名找枚举。
                //   只有唯一命中时才采信（多个同名枚举 ⇒ 宁漏勿误报）。
                if (!esym && ename) {
                    for (int mi = 0; mi < s->imported_module_count; mi++) {
                        ImportedModuleInfo* im = &s->imported_modules[mi];
                        if (!im->sym_table) continue;
                        ModuleEnumSymbol* me = module_symbol_table_find_enum(im->sym_table, ename);
                        if (me) {
                            if (mesym) { mesym = NULL; break; }   // 多个同名枚举 ⇒ 放弃
                            mesym = me;
                        }
                    }
                }
                // 统一成成员表视图：本地 Symbol 与跨模块 ModuleEnumSymbol 两条路都填到这里
                char** mnames = NULL;
                int64_t* mvals = NULL;
                int mcount = 0;
                if (esym && esym->enum_value_count > 0 && esym->enum_value_names && esym->enum_values) {
                    mnames = esym->enum_value_names;
                    mvals = esym->enum_values;
                    mcount = esym->enum_value_count;
                } else if (mesym && mesym->member_count > 0 && mesym->member_names && mesym->member_values) {
                    mnames = mesym->member_names;
                    mvals = mesym->member_values;
                    mcount = mesym->member_count;
                    if (!ename) ename = mesym->name;
                }
                if (ename && mcount > 0) {
                    int* covered = (int*)calloc((size_t)mcount, sizeof(int));
                    int unknown = 0;
                    int any_case = 0;
                    for (int i = 0; covered && i < ast->u.switch_.case_count && !unknown; i++) {
                        if (ast->u.switch_.cases[i].is_type_match) { unknown = 1; break; }
                        AstList* vl = &ast->u.switch_.cases[i].values;
                        for (int vi = 0; vi < vl->count && !unknown; vi++) {
                            Ast* v = vl->items[vi];
                            long long got = 0;
                            int have = 0;
                            // 枚举成员名（case 值）：三种 AST 形状都要认
                            //   ① `Mode.On`（本地/use 枚举）—— 通常已被折成 AST_NUM；
                            //      仍保持 AST_FIELD_ACCESS(obj=AST_VAR "Mode") 时也认
                            //   ② `m.Status.OK`（import as）—— AST_FIELD_ACCESS(obj=module_access)
                            //   ③ 索引形态 AST_INDEX(obj=module_access, "OK")
                            if (v->kind == AST_NUM && !v->u.num.is_bigint && !v->u.num.is_float) {
                                got = (long long)v->u.num.value;
                                have = 1;
                            } else {
                                const char* field = NULL;
                                const char* owner = NULL;
                                if (v->kind == AST_FIELD_ACCESS && v->u.field_access.obj &&
                                    v->u.field_access.field_name) {
                                    Ast* ob = v->u.field_access.obj;
                                    field = v->u.field_access.field_name;
                                    if (ob->kind == AST_VAR && ob->u.var.name) {
                                        owner = ob->u.var.name;
                                    } else if (ob->kind == AST_MODULE_ACCESS && ob->u.module_access.member_name) {
                                        owner = ob->u.module_access.member_name;
                                    }
                                } else if (v->kind == AST_INDEX && v->u.index.obj &&
                                           v->u.index.obj->kind == AST_MODULE_ACCESS &&
                                           v->u.index.index && v->u.index.index->kind == AST_STRING &&
                                           v->u.index.obj->u.module_access.member_name) {
                                    field = v->u.index.index->u.string.value;
                                    owner = v->u.index.obj->u.module_access.member_name;
                                }
                                if (field && owner && strcmp(owner, ename) == 0) {
                                    for (int mi = 0; mi < mcount; mi++) {
                                        if (strcmp(mnames[mi], field) == 0) {
                                            got = (long long)mvals[mi];
                                            have = 1;
                                            break;
                                        }
                                    }
                                }
                            }
                            if (!have) { unknown = 1; break; }
                            any_case = 1;
                            for (int mi = 0; mi < mcount; mi++) {
                                if (mvals[mi] == got) covered[mi] = 1;
                            }
                        }
                    }
                    if (covered && !unknown && any_case) {
                        char missing[192];
                        missing[0] = '\0';
                        int missing_n = 0;
                        for (int mi = 0; mi < mcount; mi++) {
                            if (covered[mi]) continue;
                            missing_n++;
                            if (missing_n <= 6) {
                                if (missing[0]) {
                                    strncat(missing, "、", sizeof(missing) - strlen(missing) - 1);
                                }
                                strncat(missing, mnames[mi],
                                        sizeof(missing) - strlen(missing) - 1);
                            }
                        }
                        if (missing_n > 0) {
                            warning_add_at_fmt(WARN_SWITCH_NOT_EXHAUSTIVE, ast->line, ast->column,
                                "switch 的主题是 enum '%s'，但少了 %d 个成员（%s%s）且没有 default："
                                "这些值会直接穿过去、什么都不做；请补 case，或加 default"
                                "（哪怕只写 throw / 赋一个兜底值）",
                                ename, missing_n, missing,
                                missing_n > 6 ? " 等" : "");
                        }
                    }
                    if (covered) free(covered);
                }
            }

            if (sw_expr_type) type_free(sw_expr_type);   // N15 用的 switch 表达式类型
            break;
        }