        // 范围表达式 `x in a:b`：两端都是普通表达式 ⇒ 必须递归分析
        //   ✗ 此前**整个仓库的语义分析都没有这个 case**（落到 default 静默跳过）⇒
        //     端点里的变量/字段从未被解析，codegen 按 ref 默认值取槽位 0 ⇒ 运行期静默算错
        //     （实测 `x in 0:n` / `x in 0:字段` 判断结果永远是错的，且无任何编译期提示）✗
        case AST_RANGE:
            if (ast->u.range.start) visit(s, ast->u.range.start);
            if (ast->u.range.end) visit(s, ast->u.range.end);
            break;

        case AST_BINOP: {
            // ★ 2026-11-07：除数是**字面量 0** ⇒ 运行到这条必报「除零错误」（int / float 都是，
            //   实测 `1.0 / 0.0` 也报）⇒ 编译期先提醒一次。
            //   警告而非错误：所在分支可能永远不执行；只认字面量 0，变量/表达式一律不猜 ✓
            if ((ast->u.binop.op == TOK_SLASH || ast->u.binop.op == TOK_MOD) &&
                ast->u.binop.r && ast->u.binop.r->kind == AST_NUM &&
                !ast->u.binop.r->u.num.is_bigint && ast->u.binop.r->u.num.value == 0) {
                warning_add_at_fmt(WARN_DIV_ZERO, ast->line, ast->column,
                    "除数/模数是字面量 0 —— 运行到这里必然报「除零错误」；"
                    "请改成非零值，或在运算前判 0");
            }

            // ★ 2026-11-07：移位量是**负的字面量** ⇒ 运行到这条必报「移位量不能为负」
            //   （实测 `1 << -1` 运行期报错）⇒ 编译期先提醒；变量移位量不猜 ✓
            if ((ast->u.binop.op == TOK_SHL || ast->u.binop.op == TOK_SHR ||
                 ast->u.binop.op == TOK_USHR) &&
                ast->u.binop.r && ast->u.binop.r->kind == AST_UNARY &&
                ast->u.binop.r->u.unary.op == TOK_MINUS &&
                ast->u.binop.r->u.unary.operand &&
                ast->u.binop.r->u.unary.operand->kind == AST_NUM &&
                !ast->u.binop.r->u.unary.operand->u.num.is_bigint &&
                ast->u.binop.r->u.unary.operand->u.num.value > 0) {
                warning_add_at_fmt(WARN_NEG_SHIFT, ast->line, ast->column,
                    "移位量是负数 —— 运行到这里必然报「移位量不能为负」；请改成非负值");
            }

            // ★ 2026-10-10（A 组 ①(a)）：**`not x in arr` 的优先级陷阱** ✓
            //   ⇒ `(not x) in arr` ✗（`not x` 是 bool ⇒ 几乎恒 false ✗）。
            //   ⚠ 只在 `in` / `not in` 上查 ✗ —— `not a == b` 那种偶尔是**有意**写法
            //     （如 `not flag == true`）⇒ 不碰 ✓ 少报不误报 ✓
            if (ast->u.binop.op == TOK_IN || ast->u.binop.op == TOK_NOT_IN) {
                semantic_check_not_precedence(ast->u.binop.l, ast->line, ast->column, 1);
            }
            // 短路类型收窄：对于 `a and b`，先访问 a，如果 a 中包含类型守卫
            // (如 `x is Type`)，则在访问 b 时将 x 收窄为 Type
            if (ast->u.binop.op == TOK_AND) {
                visit(s, ast->u.binop.l);

                // 从左侧 AST 收集类型守卫（遍历 and 链）
                TypeGuardList temp_guards;
                type_guard_list_init(&temp_guards);
                {
                    Ast* stack[32];
                    int stack_top = 0;
                    stack[stack_top++] = ast->u.binop.l;
                    while (stack_top > 0) {
                        Ast* node = stack[--stack_top];
                        if (!node) continue;
                        if (node->kind == AST_TYPE_CHECK) {
                            char* gvar_name = NULL;
                            char* gfield_name = NULL;
                            char* gindex_key = NULL;
                            TypeInfo* gtype = node->u.type_check.type;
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
                                    // 构造 index_key：从最内层到最外层，格式 "inner][...][outer"
                                    // 守卫符号最终格式: "var[inner][...][outer]"
                                    if (gvar_name && key_count > 0) {
                                        int total_len = 1;
                                        for (int i = 0; i < key_count; i++) {
                                            total_len += strlen(keys[i]) + 2;
                                        }
                                        gindex_key = (char*)malloc(total_len + 1);
                                        gindex_key[0] = '\0';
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
                                TypeGuardCond gc;
                                memset(&gc, 0, sizeof(gc));
                                gc.var_name = strdup(gvar_name);
                                gc.field_name = gfield_name ? strdup(gfield_name) : NULL;
                                gc.index_key = gindex_key;  // 转移所有权
                                gc.guard_type = type_copy(gtype);
                                type_guard_list_add(&temp_guards, gc);
                            }
                        } else if (node->kind == AST_BINOP && node->u.binop.op == TOK_AND) {
                            if (stack_top < 32) stack[stack_top++] = node->u.binop.r;
                            if (stack_top < 32) stack[stack_top++] = node->u.binop.l;
                        }
                        // or / 其他节点不递归（or 不安全，其他不包含类型守卫）
                    }
                }

                if (temp_guards.count > 0) {
                    // 递归修正 guard_type 的类型名（最外层 + Array/Dict/Ptr 实参）
                    for (int gi = 0; gi < temp_guards.count; gi++) {
                        TypeGuardCond* gc = &temp_guards.items[gi];
                        resolve_type_names(s, &gc->guard_type);
                    }

                    // 创建子作用域，应用类型收窄
                    Scope* narrow_scope = scope_new(s->current, 0);
                    s->current = narrow_scope;

                    for (int gi = 0; gi < temp_guards.count; gi++) {
                        TypeGuardCond* cond = &temp_guards.items[gi];
                        if (cond->var_name == NULL) continue;

                        if (cond->field_name != NULL) {
                            // 属性访问守卫：s.age is int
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
                            int guard_name_len = strlen(cond->var_name) + strlen(cond->index_key) + 4;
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

                        SymRef ref;
                        memset(&ref, 0, sizeof(ref));
                        resolve_variable_with_upvalue(s, cond->var_name, &ref);
                        if (ref.name) {
                            // kind 必须与原符号一致（index 的口径随 kind 变，见 guard_shadow_kind）
                            SymKind guard_kind = guard_shadow_kind(ref.kind);

                            Symbol* guard_sym = scope_define(s->current, cond->var_name, guard_kind);
                            if (guard_sym) {
                                guard_sym->type = type_copy(cond->guard_type);
                                guard_sym->index = ref.index;
                            }
                        }
                        symref_dispose(&ref);
                    }

                    visit(s, ast->u.binop.r);

                    s->current = narrow_scope->parent;
                    if (!s->is_lsp_mode) {
                        scope_detach_child(s->current, narrow_scope);
                        scope_free(narrow_scope);
                    }
                    type_guard_list_free(&temp_guards);
                } else {
                    visit(s, ast->u.binop.r);
                }
            } else {
                visit(s, ast->u.binop.l);
                visit(s, ast->u.binop.r);
            }
            TypeInfo* binop_type = infer_expr_type(s, ast);
            if (binop_type) { type_free(binop_type); }
            // 泛型运算符无约束警告
            {
                TypeInfo* lt = ast->u.binop.l ? ast->u.binop.l->cached_type : NULL;
                TypeInfo* rt = ast->u.binop.r ? ast->u.binop.r->cached_type : NULL;
                if ((lt && lt->kind == TYPE_GENERIC_PARAM) || (rt && rt->kind == TYPE_GENERIC_PARAM)) {
                    if (s->current_func && s->current_func->u.func.type_param_count > 0) {
                        int op = ast->u.binop.op;
                        int is_arith = (op == TOK_PLUS || op == TOK_MINUS || op == TOK_STAR ||
                                        op == TOK_SLASH || op == TOK_MOD || op == TOK_BITAND ||
                                        op == TOK_BITOR || op == TOK_BITXOR || op == TOK_SHL ||
                                        op == TOK_SHR || op == TOK_USHR);
                        int is_cmp = (op == TOK_LT || op == TOK_GT || op == TOK_LE || op == TOK_GE);
                        if (is_arith || is_cmp) {
                            const char* gname = (lt && lt->kind == TYPE_GENERIC_PARAM) ? lt->type_param_name :
                                                (rt && rt->kind == TYPE_GENERIC_PARAM) ? rt->type_param_name : NULL;
                            if (gname) {
                                int has_c = 0;
                                for (int tp = 0; tp < s->current_func->u.func.type_param_count; tp++) {
                                    if (s->current_func->u.func.type_params[tp] &&
                                        strcmp(s->current_func->u.func.type_params[tp], gname) == 0) {
                                        if (s->current_func->u.func.type_param_constraints &&
                                            s->current_func->u.func.type_param_constraints[tp]) has_c = 1;
                                        break;
                                    }
                                }
                                if (!has_c) {
                                    warning_add_at_fmt(WARN_GENERIC_NO_CONSTRAINT, ast->line, ast->column,
                                        "泛型参数 '%s' 参与%s运算无约束",
                                        gname, is_arith ? "算术" : "比较");
                                }
                            }
                        }
                    }
                }
            }
            // struct 值类型与 null 比较：非 nullable struct 默认被立即分配（不为 null），
            // == null 仅在显式赋 null 后才成立，常导致懒初始化模式失效；
            // Type? 可空类型与 null 比较是合法的，不触发警告
            {
                int op = ast->u.binop.op;
                if (op == TOK_EQEQ || op == TOK_NEQ) {
                    Ast* la = ast->u.binop.l;
                    Ast* ra = ast->u.binop.r;
                    TypeInfo* lt = la ? la->cached_type : NULL;
                    TypeInfo* rt = ra ? ra->cached_type : NULL;
                    int struct_vs_null = (lt && lt->kind == TYPE_STRUCT && !lt->nullable && ra && ra->kind == AST_NULL) ||
                                         (rt && rt->kind == TYPE_STRUCT && !rt->nullable && la && la->kind == AST_NULL);
                    // ★ 2026-11-08：来源**真的可能是 null** 时不报 —— 否则是误报
                    //   （`var p = x as P` / `f()` 返回值 / 形参 / `a?.b` 都能是 null）。
                    //   详见语义层 sem_expr_maybe_null 的注释。
                    if (struct_vs_null) {
                        Ast* other = (lt && lt->kind == TYPE_STRUCT) ? la : ra;
                        if (sem_expr_maybe_null(s, other, 0)) struct_vs_null = 0;
                    }
                    // ★ 2026-11-26：`Atomic` 与其它类型直接比较 —— 运行期比的是
                    //   "是不是同一个对象"，恒 false 且**不报错**（实测 `a == 0` ⇒ false）。
                    //   典型的静默错值 ⇒ 编译期就拦，并给出正确写法。
                    //   `== null` / `!= null` 除外（判空是有意义的）。
                    int atom_vs_other =
                        (lt && lt->kind == TYPE_ATOMIC && rt && rt->kind != TYPE_ATOMIC &&
                         rt->kind != TYPE_ANY && rt->kind != TYPE_NULL && !(ra && ra->kind == AST_NULL)) ||
                        (rt && rt->kind == TYPE_ATOMIC && lt && lt->kind != TYPE_ATOMIC &&
                         lt->kind != TYPE_ANY && lt->kind != TYPE_NULL && !(la && la->kind == AST_NULL));
                    if (atom_vs_other) {
                        char obuf[128];
                        snprintf(obuf, sizeof(obuf), "%s",
                                 type_to_string((lt && lt->kind == TYPE_ATOMIC) ? rt : lt));
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                            "Atomic 不能和 '%s' 直接比较（运行期比的是\"是不是同一个对象\"，"
                            "结果恒为 %s 且不报错）—— 要比值请写 `a.load()`",
                            obuf, (op == TOK_EQEQ) ? "false" : "true");
                    }
                    if (struct_vs_null) {
                        // ★ 2026-11-18（F2·L4）：**升为错误**（此前是 WARN_STRUCT_EQ_NULL 警告）。
                        //   为什么现在才敢升：L3 之后"非可空类型"真的非空了（`T x = null` 编不过），
                        //   所以"确定不为 null 的操作数与 null 比较"就**永远**是逻辑错误，
                        //   不再是"碰运气"——恒 false / 恒 true 的判断留着只会写出一段死代码。
                        //   为什么是错误而不是警告：这条一旦命中，那个分支**必然**走不到，
                        //   与其让它静默存在，不如逼作者当场删掉或改成 `Type?` ✓
                        //   存量：仓内 1313 文件 + 11 个同级项目 203 文件实测 **0 命中** ⇒ 升级零返工。
                        //   文案跟着判据走：能走到这里的都是"确定不为 null"的形态
                        //   （`new X()` / struct 字面量 / 不写初值的 struct 字段；`x as P` 已排除）
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                            "这个操作数确定不为 null（`new X()` / struct 字面量 / 不写初值的 struct 字段）"
                            "⇒ `%s null` 恒为 %s —— 这个分支永远走不到\n"
                            "  提示: 要表达「可能没有」请把变量/字段声明成 `Type?`，"
                            "再 `if x != null { … }` 收窄；确定非空就直接删掉这个判断 ✓",
                            (op == TOK_EQEQ) ? "==" : "!=",
                            (op == TOK_EQEQ) ? "false" : "true");
                    }
                }
            }
            // ★ 2026-12-02 压测：`==` / `!=` 两侧**静态类型确知但不兼容** ⇒ 结果恒定
            //   ① 两个**不同的 enum**：底层都是 int，`A.X == B.X` 可能**为 true**（值撞上），
            //      switch 里已有同类拦截，但普通比较此前静默"按值相等" ✗
            //   ② 不同类别（`1 == "1"`）：VM 按类型标记比 ⇒ 恒 false / `!=` 恒 true，不报错 ✗
            //   能安全互比的：数值与 bool 组（实测 true == 1、1 == 1.0 都为 true）、
            //   enum 与 int（`A.X == 0` 合法）。any / face / null / 未推断 一律跳过。
            //   ⇒ 只警告（不改判定），把"恒真/恒假比较"暴露出来。
            {
                int op3 = ast->u.binop.op;
                if (op3 == TOK_EQEQ || op3 == TOK_NEQ) {
                    Ast* la3 = ast->u.binop.l;
                    Ast* ra3 = ast->u.binop.r;
                    TypeInfo* lt3 = la3 ? la3->cached_type : NULL;
                    TypeInfo* rt3 = ra3 ? ra3->cached_type : NULL;
                    if (lt3 && rt3 && la3->kind != AST_NULL && ra3->kind != AST_NULL) {
                        // 两个**不同 enum** 的比较：`A.X` 的 cached_type 已被折成 int ⇒ 从操作数
                        //   的 AST 形状（INDEX(obj=VAR(枚举名), "成员")）把枚举名找回来再比。
                        char lenbuf[128]; lenbuf[0] = '\0';
                        char renbuf[128]; renbuf[0] = '\0';
                        // ① 同文件/use 导入的枚举成员在语义期已折成 AST_NUM，来源记在 enum_owner
                        if (la3->kind == AST_NUM && la3->u.num.enum_owner) {
                            snprintf(lenbuf, sizeof(lenbuf), "%s", la3->u.num.enum_owner);
                        }
                        if (ra3->kind == AST_NUM && ra3->u.num.enum_owner) {
                            snprintf(renbuf, sizeof(renbuf), "%s", ra3->u.num.enum_owner);
                        }
                        // ② `import as m` 的 `m.Color.RED`：还是 AST_INDEX，从 obj 的 TYPE_ENUM 找名字
                        if (lenbuf[0] == '\0' && la3->kind == AST_INDEX && la3->u.index.obj &&
                            la3->u.index.obj->kind == AST_VAR) {
                            TypeInfo* eot = infer_expr_type(s, la3->u.index.obj);
                            if (eot) {
                                if (eot->kind == TYPE_ENUM && eot->struct_name) {
                                    snprintf(lenbuf, sizeof(lenbuf), "%s", eot->struct_name);
                                }
                                type_free(eot);
                            }
                        }
                        if (renbuf[0] == '\0' && ra3->kind == AST_INDEX && ra3->u.index.obj &&
                            ra3->u.index.obj->kind == AST_VAR) {
                            TypeInfo* eot = infer_expr_type(s, ra3->u.index.obj);
                            if (eot) {
                                if (eot->kind == TYPE_ENUM && eot->struct_name) {
                                    snprintf(renbuf, sizeof(renbuf), "%s", eot->struct_name);
                                }
                                type_free(eot);
                            }
                        }
                        int enum_diff = lenbuf[0] && renbuf[0] && strcmp(lenbuf, renbuf) != 0;
                        TypeKind lk3 = lt3->kind;
                        TypeKind rk3 = rt3->kind;
                        if (lk3 == TYPE_ENUM) lk3 = TYPE_INT;   // enum 的底层就是 int
                        if (rk3 == TYPE_ENUM) rk3 = TYPE_INT;
                        int lc = (lk3 != TYPE_ANY && lk3 != TYPE_UNKNOWN && lk3 != TYPE_INFER &&
                                  lk3 != TYPE_POISON && lk3 != TYPE_NULL && lk3 != TYPE_FACE &&
                                  lk3 != TYPE_CLIB && lk3 != TYPE_CFUNC && lk3 != TYPE_PTR &&
                                  lk3 != TYPE_PTR_GENERIC && lk3 != TYPE_STR8 && lk3 != TYPE_STR16 &&
                                  lk3 != TYPE_GENERIC_PARAM && lk3 != TYPE_MULTI_RET);
                        int rc = (rk3 != TYPE_ANY && rk3 != TYPE_UNKNOWN && rk3 != TYPE_INFER &&
                                  rk3 != TYPE_POISON && rk3 != TYPE_NULL && rk3 != TYPE_FACE &&
                                  rk3 != TYPE_CLIB && rk3 != TYPE_CFUNC && rk3 != TYPE_PTR &&
                                  rk3 != TYPE_PTR_GENERIC && rk3 != TYPE_STR8 && rk3 != TYPE_STR16 &&
                                  rk3 != TYPE_GENERIC_PARAM && rk3 != TYPE_MULTI_RET);
                        int lnum = (lk3 == TYPE_INT || lk3 == TYPE_FLOAT ||
                                    lk3 == TYPE_BIGINT || lk3 == TYPE_BOOL ||
                                    is_c_layout_type(lk3));
                        int rnum = (rk3 == TYPE_INT || rk3 == TYPE_FLOAT ||
                                    rk3 == TYPE_BIGINT || rk3 == TYPE_BOOL ||
                                    is_c_layout_type(rk3));
                        int kind_diff = lc && rc && lk3 != rk3 && !(lnum && rnum);
                        if (enum_diff) {
                            warning_add_at_fmt(WARN_CROSS_TYPE_EQ, ast->line, ast->column,
                                "比较的是两个**不同的 enum**（'%s' 与 '%s'）：底层都是 int，"
                                "值撞上时 `%s` 会得到 true —— 这是想比两个 enum 的序号吗？"
                                "请先统一到同一个 enum，或显式比较 `_int(...)`",
                                lenbuf, renbuf, (op3 == TOK_EQEQ) ? "==" : "!=");
                        } else if (kind_diff) {
                            // ⚠ type_to_string 可能共用静态缓冲 ⇒ 先各自拷出来再拼文案
                            char lbuf[128]; lbuf[0] = '\0';
                            char rbuf[128]; rbuf[0] = '\0';
                            snprintf(lbuf, sizeof(lbuf), "%s", type_to_string(lt3));
                            snprintf(rbuf, sizeof(rbuf), "%s", type_to_string(rt3));
                            warning_add_at_fmt(WARN_CROSS_TYPE_EQ, ast->line, ast->column,
                                "`%s` 两侧类型不同（'%s' 与 '%s'）⇒ 运行期按类型标记比较，"
                                "结果恒为 %s —— 是类型写错了，还是想先转换（如 `_str(...)` / `_int(...)`）？",
                                (op3 == TOK_EQEQ) ? "==" : "!=", lbuf,
                                rbuf, (op3 == TOK_EQEQ) ? "false" : "true");
                        }
                    }
                }
            }
            // ★ 2026-12-03（压测）：`x in arr` / `x not in d` 的左侧类型与元素/键类型**确定不兼容**
            //   ⇒ 运行期按类型标记比较恒 false（实测 `"x" in [1,2,3]`、`1 in Dict[string,int]`、
            //   struct in Array[int] 都静默 false）。判据复用 == 的跨类型规则（宁漏不误报）。
            {
                int opi = ast->u.binop.op;
                if ((opi == TOK_IN || opi == TOK_NOT_IN) &&
                    ast->u.binop.l && ast->u.binop.r) {
                    TypeInfo* lt = infer_expr_type(s, ast->u.binop.l);
                    TypeInfo* rt = infer_expr_type(s, ast->u.binop.r);
                    if (lt && rt) {
                        TypeInfo* want = NULL;
                        const char* what = NULL;
                        if (rt->kind == TYPE_ARRAY && rt->element_type) {
                            want = rt->element_type; what = "数组元素";
                        } else if (rt->kind == TYPE_DICT && rt->key_type) {
                            want = rt->key_type; what = "字典键";
                        }
                        if (want && sem_kinds_definitely_unequal(lt, want)) {
                            char lbuf[128], wbuf[128];
                            snprintf(lbuf, sizeof(lbuf), "%s", type_to_string(lt));
                            snprintf(wbuf, sizeof(wbuf), "%s", type_to_string(want));
                            warning_add_at_fmt(WARN_CROSS_TYPE_EQ, ast->line, ast->column,
                                "`%s` 左侧类型 '%s' 与%s类型 '%s' 不同 ⇒ 运行期按类型标记比较，"
                                "结果恒为 %s —— 是类型写错了，还是想先转换？",
                                (opi == TOK_IN) ? "in" : "not in", lbuf, what, wbuf,
                                (opi == TOK_IN) ? "false" : "true");
                        }
                    }
                    if (lt) type_free(lt);
                    if (rt) type_free(rt);
                }
            }
            break;
        }

        case AST_INDEX_ASSIGN: {
            // 初始化字段索引为 -1（未确定）
            ast->u.index_assign.field_index = -1;

            // const 检查必须在 visit 之前，因为 visit 会改变 obj 的节点类型
            // （AST_MODULE_ACCESS → AST_FIELD_ACCESS / AST_INDEX）
            Ast* obj = ast->u.index_assign.obj;

            // ★ N1（2026-10-25）：`m.var += v` 等复合形态 —— parser 把 `m.名字 op= v` 降级成
            //   AST_INDEX_ASSIGN{obj: VAR(m), index: "名字"}（见 parser_expr.c 的复合赋值分支）。
            //   写侧已打通（OP_INDEX_SET 的 OBJ_MODULE 分支写穿 globals + 同步 exports）⇒
            //   这里不再拦，只保留两条硬约束：**const 不能复合赋值**、**非导出变量不能写**。
            if (obj && obj->kind == AST_VAR && ast->u.index_assign.index &&
                ast->u.index_assign.index->kind == AST_STRING &&
                ast->u.index_assign.index->u.string.value) {
                ImportedModuleInfo* wr_mi = semantic_module_alias_info(s, obj->u.var.name);
                if (wr_mi && wr_mi->sym_table) {
                    ModuleVarSymbol* wv = module_symbol_table_find_var(
                        wr_mi->sym_table, ast->u.index_assign.index->u.string.value);
                    if (!wv) {
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                            "模块 '%s' 中没有可赋值的变量 '%s' —— 跨模块只能写 `export var` 声明的变量",
                            obj->u.var.name, ast->u.index_assign.index->u.string.value);
                        break;   // 根因已报，下游不必再围绕"模块对象下标"刷级联错误
                    }
                    if (wv->is_const) {
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                            "不能给模块 '%s' 的 const 变量 '%s' 做复合赋值 —— 常量不可修改",
                            obj->u.var.name, ast->u.index_assign.index->u.string.value);
                        break;
                    }
                }
            }

            if (obj && obj->kind == AST_VAR) {
                const char* obj_name = obj->u.var.name;
                SymRef tmp_ref;
                memset(&tmp_ref, 0, sizeof(tmp_ref));
                Symbol* sym = resolve_variable_with_upvalue(s, obj_name, &tmp_ref);
                if (sym && sym->is_const) {
                    // ★ 2026-10-24：同一个降级形态有两种来源（parser 把 `x.name op= v` 一律降成
                    //   INDEX_ASSIGN{obj: VAR(x), index: "name"}）⇒ 按接收者是不是 struct 决定
                    //   说"字段"还是"元素"，否则 `const s.v += 1` 会被说成"元素"✗
                    int is_field = (sym->type && sym->type->kind == TYPE_STRUCT);
                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                     "不能对 const 变量 '%s' 的%s重新赋值", obj_name,
                                     is_field ? "字段" : "元素");
                }
                symref_dispose(&tmp_ref);
            } else if (obj && obj->kind == AST_MODULE_ACCESS) {
                const char* mod_name = obj->u.module_access.module_name;
                const char* mem_name = obj->u.module_access.member_name;
                ImportedModuleInfo* mod_info = find_imported_module(s, mod_name);
                if (mod_info && mod_info->sym_table) {
                    ModuleVarSymbol* var_sym = module_symbol_table_find_var(mod_info->sym_table, mem_name);
                    if (var_sym && var_sym->is_const) {
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                         "不能对 const 变量 '%s.%s' 的元素重新赋值", mod_name, mem_name);
                    }
                }
            }

            visit(s, ast->u.index_assign.obj);
            visit(s, ast->u.index_assign.index);
            visit(s, ast->u.index_assign.value);

            // ★ const 检查（B1 修复）：obj 若是 struct 关联常量/枚举成员，visit 中会被
            //   折叠成字面量（AST_NUM 等）⇒ `Cfg.MAX[0] = 1` 这类写入会被静默丢弃，报错拦截。
            if (ast->u.index_assign.obj->kind == AST_NUM || ast->u.index_assign.obj->kind == AST_STRING ||
                ast->u.index_assign.obj->kind == AST_BOOL || ast->u.index_assign.obj->kind == AST_NULL) {
                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                         "不能对常量的元素赋值（'%s' 是常量值）",
                         ast->u.index_assign.obj->kind == AST_NUM ? "数值" :
                         ast->u.index_assign.obj->kind == AST_STRING ? "字符串" :
                         ast->u.index_assign.obj->kind == AST_BOOL ? "布尔" : "null");
            }

            // 获取被赋值对象的类型（支持嵌套字段访问如 r.position.x）
            TypeInfo* obj_type = infer_expr_type(s, ast->u.index_assign.obj);

            // ★ 2026-12-02：**复合赋值**也要拦"不支持下标写"的对象。
            //   普通赋值 `s[0] = "x"` 走 AST_ASSIGN（visit_var.inc 已拦）；
            //   而 `s[0] += "x"` 走这里 ⇒ 修前仍编译通过、运行期才报
            //   「下标赋值: 对象不支持索引」（压测实测）。cstruct 数组字段照旧放行。
            if (obj_type) {
                TypeKind ok = obj_type->kind;
                if (ok == TYPE_STRING) {
                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                        "不能给字符串下标赋值：**字符串不可变**（运行期会报「下标赋值: 对象不支持索引」）；"
                        "要替换字符请构造新字符串（如 strings.slice 拼接 / strings.replace）");
                } else if ((ok == TYPE_INT || ok == TYPE_FLOAT || ok == TYPE_BIGINT ||
                            ok == TYPE_BOOL || ok == TYPE_FUNCTION) &&
                           sem_cstruct_array_field(s, ast->u.index_assign.obj, NULL, NULL, NULL) <= 0) {
                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                        "类型 '%s' 不支持下标赋值（只有 Array / Dict / struct / cstruct / Ptr 可写下标）",
                        type_to_string(obj_type));
                }
            }

            // ★ 2026-10-24：**字典键类型**检查
            //   原来只有值类型的检查（semantic_type_utils.c 的「字典值类型不匹配」），
            //   键完全不管 ⇒ `Dict[string, int] d = {}; d[123] = 5` 静默通过，
            //   数据里混进一个 int 键，后续遍历/序列化时才出怪事。
            //   这里的判据与"值"同一套：键类型未指定(any) ⇒ 不检查；int->float 隐式放行。
            if (obj_type && obj_type->kind == TYPE_DICT && obj_type->key_type &&
                obj_type->key_type->kind != TYPE_ANY) {
                TypeInfo* key_t = infer_expr_type(s, ast->u.index_assign.index);
                if (key_t && key_t->kind != TYPE_ANY && key_t->kind != TYPE_UNKNOWN) {
                    // ★ 2026-11-15：enum 的底层就是 int（`Color.red == 0`）⇒ 比较前两边都
                    //   归一成 int。此前 `Dict[Color, string]` 连 `d[Color.red] = "x"` 都报
                    //   「期望 'int'，实际 'int'」（两个名字都印成 int，完全看不懂 ✗）。
                    TypeKind want_k = obj_type->key_type->kind;
                    TypeKind got_k = key_t->kind;
                    if (want_k == TYPE_ENUM) want_k = TYPE_INT;
                    if (got_k == TYPE_ENUM) got_k = TYPE_INT;
                    // int 可以隐式转 float（与值类型同一口径）
                    int allowed = (want_k == TYPE_FLOAT && got_k == TYPE_INT);
                    if (!allowed && got_k != want_k) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                            "字典键类型不匹配: 期望 '%s'，实际 '%s'",
                            type_kind_to_string(obj_type->key_type->kind),
                            type_kind_to_string(key_t->kind));
                    }
                }
                if (key_t) type_free(key_t);
            }

            // face 类型限制：不能给 face 变量的底层 struct 字段赋值
            if (obj_type && obj_type->kind == TYPE_FACE && obj_type->struct_name &&
                ast->u.index_assign.index->kind == AST_STRING) {
                const char* field_name = ast->u.index_assign.index->u.string.value;
                ObjFaceDef* fdef = face_def_find(obj_type->struct_name);
                if (fdef && fdef->method_count > 0) {
                    int is_face_method = 0;
                    for (int i = 0; i < fdef->method_count; i++) {
                        if (strcmp(fdef->methods[i].name, field_name) == 0) {
                            is_face_method = 1;
                            break;
                        }
                    }
                    if (!is_face_method) {
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                 "face '%s' 没有字段 '%s'（使用 'as' 转型访问底层 struct）",
                                 obj_type->struct_name, field_name);
                    }
                }
            }

            // 检查：**struct** 的索引必须是字符串字段名（v3.2.8；与 AST_INDEX 分支同一句文案，cstruct 豁免）
            //   ⚠ **本分支目前从源码不可达**（防御性保留）：实测三种写法各走哪条路 ——
            //     · `print(r[0])`   ⇒ AST_INDEX        ⇒ 上面那条检查拦下
            //     · `r[1] = 5`      ⇒ AST_ASSIGN(target=AST_INDEX) ⇒ 也被**读**检查拦下
            //       （普通赋值不是 AST_INDEX_ASSIGN —— 那是 parser_expr.c 给复合赋值/脱糖用的）
            //     · `r[1] += 5`     ⇒ **parser 直接拒**：「复合赋值只支持简单变量，请用
            //       arr[i] = arr[i] + val 替代」⇒ 到不了这里
            //   留着它的理由：`.field = v` 的脱糖形态确实走本分支（字符串索引，不触发报错），
            //   而**万一哪天放开"下标复合赋值"**，这里就是那条新路径的兜底 —— 不留就等于
            //   把刚补上的洞重新打开（测试 `test_diag_static_errors` 里有一条钉着该边界）。
            if (obj_type && obj_type->kind == TYPE_STRUCT) {
                TypeInfo* idx_type = infer_expr_type(s, ast->u.index_assign.index);
                if (idx_type && idx_type->kind != TYPE_STRING && idx_type->kind != TYPE_ANY) {
                    // ⚠ 与 AST_INDEX 分支**同一句文案**（单一事实来源）：本分支覆盖的是
                    //   **复合赋值**（`x[1] += v`）与 `.field = v` 的脱糖形态，而**普通赋值**
                    //   `x[1] = v` 在 parser 里是 `AST_ASSIGN(target=AST_INDEX)` ⇒ 由读分支拦下
                    //   （实测：早先这里写"字段赋值请用…"时，普通赋值用例报的却是读分支文案）。
                    //   所以文案不能带"访问/赋值"这类语境词 —— 否则总有一半场合对不上。
                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                        "struct 的字段请用 'x.field'（动态形态是 x[\"field\"]），不能用 %s 下标",
                        type_kind_to_string(idx_type->kind));
                }
                if (idx_type) type_free(idx_type);
            }

            if (obj_type && obj_type->kind == TYPE_STRUCT) {
                if (ast->u.index_assign.index->kind == AST_STRING) {
                    char* field_name = ast->u.index_assign.index->u.string.value;

                    // 从 struct 定义中查找字段类型和索引
                    TypeInfo* expected_type = NULL;
                    int expected_is_owned = 0;   // expected_type 是否为我们复制出来的（需 type_free）
                    // 字段表**查到了**（此时"查不到"才是真·没有这个字段 ✓）
                    //   ⚠ 与"struct 定义不在当前作用域"（跨模块等）区分开：那种情况两级都查不到，
                    //     属"信息不足"，不能报错（照旧交给 codegen 兜底）⇒ 用这个标记做闸门 ✓
                    int field_table_known = 0;
                    if (obj_type->struct_name) {
                        Symbol* struct_def_sym = scope_resolve(s->current, obj_type->struct_name);
                        if (struct_def_sym && struct_def_sym->struct_field_count > 0) {
                            field_table_known = 1;
                            for (int j = 0; j < struct_def_sym->struct_field_count; j++) {
                                if (strcmp(struct_def_sym->struct_field_names[j], field_name) == 0) {
                                    expected_type = struct_def_sym->struct_field_types[j];
                                    ast->u.index_assign.field_index = j; // 存储字段索引
                                    break;
                                }
                            }
                        }
                        // ---- 上面那一级查不到时，走**唯一实现**的字段类型推断（三级）----
                        // 这条路径是 `pa["x"] = v`，也是 `pa.x += v` 的**脱糖形态**
                        // （parser_expr.c：AST_MODULE_ACCESS + 复合赋值 ⇒ AST_INDEX_ASSIGN）。
                        // 此前这里 struct 分支只有一级，而**紧邻的 cstruct 分支是三级** ⇒ 两件事同时坏：
                        //   · `field_index` 停在 -1 ⇒ **合法代码被 codegen 兜底判死**
                        //     （实测：不 use 类型名时 `var pa = new a.Pair()` 后 `pa.x += 2` 报
                        //      「无法确定字段索引，struct 类型可能未定义」）；
                        //   · `expected_type` 为 NULL ⇒ 下面的类型检查**静默跳过**
                        //     （实测：同样写法 `pa["x"] = "oops"` 零诊断、exit=0）。
                        // 一次修两件：拿不到就向 infer_field_type 要（它同时给出类型与索引）。
                        if (!expected_type) {
                            int inferred_idx = -1;
                            TypeInfo* inferred = infer_field_type(s, obj_type, field_name, &inferred_idx);
                            if (inferred) {
                                if (inferred_idx >= 0) ast->u.index_assign.field_index = inferred_idx;
                                expected_type = inferred;
                                expected_is_owned = 1;
                            }
                        }
                    }

                    // ★ pri：`pa["secret"] = v`（含复合赋值脱糖）的私有字段检查（2026-11-08）
                    if (obj_type->struct_name) {
                        pri_check_field_access(s, ast, obj_type, field_name);
                    }

                    if (expected_type) {
                        // 推断值的类型
                        TypeInfo* value_type = infer_expr_type(s, ast->u.index_assign.value);

                        // 检查类型兼容性
                        if (value_type && !type_is_compatible(expected_type, value_type)) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "%s",
                                format_type_error_text("字段 '%s3' 类型不匹配: 期望 '%s1'，实际 '%s2'",
                                    expected_type, value_type,
                                    field_name, NULL, NULL));
                        } else if (value_type &&
                                   semantic_generic_concrete_value(expected_type, value_type)) {
                            // ★ 2026-12-04（压测）：泛型 struct 的方法体里 `self.v = 0`
                            //   （v 的类型是 T）编译通过，实例化成 `Box[string]` 后字段里
                            //   真的装着 int（静默错值）。定义处用警告点名。
                            char gsv_ebuf[128], gsv_vbuf[128];
                            snprintf(gsv_ebuf, sizeof(gsv_ebuf), "%s", type_to_string(expected_type));
                            snprintf(gsv_vbuf, sizeof(gsv_vbuf), "%s", type_to_string(value_type));
                            warning_add_at_fmt(WARN_GENERIC_CONCRETE_VALUE, ast->line, ast->column,
                                "泛型字段 '%s' 的类型 '%s' 含类型参数，这里写入的是具体类型 '%s' —— "
                                "实例化成别的类型时字段里会静默装着不匹配的值；请从类型参数取值，"
                                "或把字段类型写成具体类型",
                                field_name, gsv_ebuf, gsv_vbuf);
                        } else if (value_type &&
                                   semantic_generic_to_concrete(expected_type, value_type)) {
                            // ★ 2026-12-04（压测）：反方向 —— `self.x = self.v`（x 是 int、v 是 T）
                            char gsc_ebuf[128], gsc_vbuf[128];
                            snprintf(gsc_ebuf, sizeof(gsc_ebuf), "%s", type_to_string(expected_type));
                            snprintf(gsc_vbuf, sizeof(gsc_vbuf), "%s", type_to_string(value_type));
                            warning_add_at_fmt(WARN_GENERIC_TO_CONCRETE, ast->line, ast->column,
                                "字段 '%s' 是具体类型 '%s'，这里写入的值类型 '%s' 含类型参数 —— "
                                "实例化成别的类型时字段里会静默装着不匹配的值；请显式转换，"
                                "或把字段类型改成类型参数本身",
                                field_name, gsc_ebuf, gsc_vbuf);
                        }

                        if (value_type) type_free(value_type);
                    } else if (field_table_known) {
                        // ★ 字段表查得到、这个名字不在里面 ⇒ 真·没有这个字段（2026-10-11 补）
                        //   文案与**读**那条路一致（`o.inner.nope` 读的时候就是这么报的 ✓）⇒ 读写对称 ✓。
                        //   不补的话这条会一直拖到**运行时**才报「struct 不存在字段 'nope'」✗ ——
                        //   实测：`inner.nope = 1.0`（基座是**本 struct 的字段**）此前只报运行时错，
                        //   而同一句经局部量（`o.inner.nope = 1.0`）是编译期错 ⇒ 两条路不一致 ✓
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                 "struct '%s' 没有字段 '%s'",
                                 obj_type->struct_name ? obj_type->struct_name : "?",
                                 field_name);
                    }
                    // 推断来的类型是我们的副本，用完释放（原路径的类型归符号所有，不能放）
                    if (expected_is_owned && expected_type) type_free(expected_type);
                }
            }
            // cstruct 字段赋值：设置字段索引
            else if (obj_type && obj_type->kind == TYPE_CSTRUCT) {
                if (ast->u.index_assign.index->kind == AST_STRING) {
                    char* field_name = ast->u.index_assign.index->u.string.value;

                    // ---- 类型检查（此前 cstruct 这条**只设索引、完全不检查**）----
                    // 实测：`v.x += "oops"`（i32 字段赋 string）零诊断、exit=0 —— 复合赋值脱糖成
                    // AST_INDEX_ASSIGN 后走的正是这里。与 struct 支路对齐：走唯一实现
                    // infer_field_type 取期望类型（它会把 C 布局类型映射成 Leno 类型，i32→int）。
                    {
                        TypeInfo* value_type = infer_expr_type(s, ast->u.index_assign.value);
                        if (value_type) {
                            TypeInfo* field_type = infer_field_type(s, obj_type, field_name, NULL);
                            if (field_type) {
                                if (!type_is_compatible(field_type, value_type)) {
                                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "%s",
                                        format_detailed_type_error_ex_text(field_type, value_type,
                                            "字段赋值类型不匹配", field_name));
                                }
                                type_free(field_type);
                            }
                            type_free(value_type);
                        }
                    }
                    if (obj_type->struct_name) {
                        // 先尝试从作用域查找
                        Symbol* cstruct_def_sym = scope_resolve(s->current, obj_type->struct_name);
                        if (cstruct_def_sym && cstruct_def_sym->struct_field_count > 0) {
                            for (int j = 0; j < cstruct_def_sym->struct_field_count; j++) {
                                if (strcmp(cstruct_def_sym->struct_field_names[j], field_name) == 0) {
                                    ast->u.index_assign.field_index = j;
                                    break;
                                }
                            }
                        } else {
                            // 从全局 cstruct 定义表查找
                            ObjCStructDef* cdef = cstruct_def_find(obj_type->struct_name);
                            if (cdef) {
                                int idx = cstruct_get_field_index(cdef, field_name);
                                if (idx >= 0) {
                                    ast->u.index_assign.field_index = idx;
                                }
                            } else {
                                // 从导入模块的符号表查找
                                for (int mi = 0; mi < s->imported_module_count; mi++) {
                                    ImportedModuleInfo* mod = &s->imported_modules[mi];
                                    if (mod->sym_table) {
                                        ModuleStructSymbol* ssym = module_symbol_table_find_struct(mod->sym_table, obj_type->struct_name);
                                        if (ssym && ssym->is_cstruct) {
                                            for (int fi = 0; fi < ssym->field_count; fi++) {
                                                if (strcmp(ssym->fields[fi].name, field_name) == 0) {
                                                    ast->u.index_assign.field_index = fi;
                                                    break;
                                                }
                                            }
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            // 检查数组 / Typed Ptr 索引赋值的元素类型
            else if (obj_type && (obj_type->kind == TYPE_ARRAY || obj_type->kind == TYPE_PTR_GENERIC)) {
                TypeInfo* value_type = infer_expr_type(s, ast->u.index_assign.value);
                // ★ 2026-12-04（压测）：`a[i] op= bool` 与 `x op= bool` 同口径拒绝。
                //   索引复合赋值带独立 `op`、codegen 做「读旧值 → 通用 OP_ADD → 写回」，
                //   而 `int ← bool` 属允许的隐式加宽 ⇒ `a[0] += true` 静默变 "5true" ✗
                //   （`a[0] = true` 是普通赋值，op == TOK_EQ，仍按元素类型 CAST，不受影响）。
                if (value_type && obj_type->element_type &&
                    ast->u.index_assign.op != TOK_EQ &&
                    ast->u.index_assign.op != TOK_COALESCE_ASSIGN &&
                    value_type->kind == TYPE_BOOL) {
                    TypeKind ek = obj_type->element_type->kind;
                    if (ek == TYPE_INT || ek == TYPE_FLOAT || ek == TYPE_BIGINT ||
                        ek == TYPE_ENUM || ek == TYPE_BOOL) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                            "bool 类型不能参与算术/位运算（复合赋值与 `x + bool` 同口径）"
                            " —— 数值请先 `_int(flag)` 显式转换");
                    }
                }
                type_utils_check_array_index_assignment(obj_type, value_type, ast->line, ast->column);
                if (value_type) type_free(value_type);
            }
            // 检查字典值类型和键是否存在
            else if (obj_type && obj_type->kind == TYPE_DICT) {
                // 对于变量访问，检查字典值类型
                if (ast->u.index_assign.obj->kind == AST_VAR) {
                    const char* var_name = ast->u.index_assign.obj->u.var.name;
                    SymRef ref;
                    memset(&ref, 0, sizeof(ref));
                    Symbol* sym = resolve_variable_with_upvalue(s, var_name, &ref);
                    
                    if (sym) {
                        TypeInfo* assign_type = infer_expr_type(s, ast->u.index_assign.value);
                        // ★ 2026-12-04（压测）：`d["k"] op= bool` 同上（值槽是数值/bool/enum 时拒绝）。
                        if (assign_type && obj_type->value_type &&
                            ast->u.index_assign.op != TOK_EQ &&
                            ast->u.index_assign.op != TOK_COALESCE_ASSIGN &&
                            assign_type->kind == TYPE_BOOL) {
                            TypeKind vk = obj_type->value_type->kind;
                            if (vk == TYPE_INT || vk == TYPE_FLOAT || vk == TYPE_BIGINT ||
                                vk == TYPE_ENUM || vk == TYPE_BOOL) {
                                error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                    "bool 类型不能参与算术/位运算（复合赋值与 `x + bool` 同口径）"
                                    " —— 数值请先 `_int(flag)` 显式转换");
                            }
                        }
                        type_utils_check_dict_index_assignment(sym, assign_type, ast->line, ast->column);
                        if (assign_type) type_free(assign_type);
                    }
                    symref_dispose(&ref);
                }
                // 注意：允许通过 d["key"] = value 添加新键或更新已有键
            }

            if (obj_type) type_free(obj_type);
            break;
        }

        case AST_UNARY: {
            visit(s, ast->u.unary.operand);

            // ★ 2026-10-24：**const 变量不能被 ++/-- 修改**
            //   const 检查在普通赋值（visit_var.inc 的 AST_ASSIGN）和复合赋值
            //   （visit_var.inc 的 AST_COMPOUND_ASSIGN）都有，唯独自增/自减漏了
            //   ⇒ `const C = 1; C++` 编译通过、运行时 C 变成 2 —— const 被完全绕过
            //   （第四轮报告 B1，P0：常量语义失效最容易引出难查的 bug）。
            //   ⚠ 只对 ++/-- 检查：`-C` / `!C` 是**读**操作，必须放行。
            if ((ast->u.unary.op == TOK_INC || ast->u.unary.op == TOK_DEC) &&
                ast->u.unary.operand && ast->u.unary.operand->kind == AST_VAR) {
                SymRef* ur = &ast->u.unary.operand->u.var.ref;
                if (ur->name) {
                    Symbol* usym = resolve_variable_with_upvalue(s, ur->name, ur);
                    if (usym && usym->is_const) {
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                         "不能对 const 变量 '%s' %s（常量不可修改，"
                                         "需要可变值请声明为 var）",
                                         ur->name,
                                         (ast->u.unary.op == TOK_INC) ? "自增" : "自减");
                    }
                }
            }
            // ★ N14 补漏（2026-10-24 自查）：`const s = new S8(); s.v++` —— 操作数是**字段**
            //   而不是裸变量，上面那条只管 AST_VAR ⇒ 漏了（实测能编过、运行期 v 变 1 ✗）。
            //   用"根是不是 const"判据兜住（与赋值路径同一份实现 ✓）。
            else if ((ast->u.unary.op == TOK_INC || ast->u.unary.op == TOK_DEC) &&
                     ast->u.unary.operand) {
                char const_root[BUFFER_SMALL];
                if (sem_const_root_name(s, ast->u.unary.operand, const_root, (int)sizeof(const_root))) {
                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                     "不能对 const 变量 '%s' 的成员%s（const 是**整体不可变**）",
                                     const_root,
                                     (ast->u.unary.op == TOK_INC) ? "自增" : "自减");
                }
            }

            // 触发类型推断并缓存到 AST 节点，供代码生成器使用
            TypeInfo* unary_type = infer_expr_type(s, ast);
            if (unary_type) {
                type_free(unary_type);
            }
            break;
        }
            
        case AST_CALL: {
            // ★ 2026-11-10（P4 enum 载荷 步 3/6）：带载荷 enum 的成员构造
            //   `Msg.progress(3, 10)` ⇒ 原地改写成 `new Msg(tag = 0, p0 = 3, p1 = 10)`
            //   （`Msg` 是编译器合成的**同名 struct**，见 semantic.c 的合成函数）。
            //   ⚠ 必须在下面任何"实参逐个访问"之前：改写会接管实参数组的归属。
            if (sem_enum_payload_rewrite_call(s, ast)) return;
            // ★ 命名实参（C1，2026-11-02）：`f(a = 1, b = 2)` 在语法上就是实参里的
            //   AST_ASSIGN（parser 的 allow_named 分支故意不报错）。这里按**函数签名**
            //   重排成纯位置实参 ⇒ 后面的类型检查 / 默认参数补齐 / codegen 全都不用改。
            //   ⚠ 必须在下面任何"逐个访问实参"的代码之前做（否则会先去 infer/visit 那个
            //     AST_ASSIGN，把它当赋值表达式处理）。
            if (ast->u.call.callee && ast->u.call.callee->kind == AST_VAR) {
                const char* _named_callee = ast->u.call.callee->u.var.name;
                Ast* _named_fdef = func_table_find(&s->func_table, _named_callee);
                sem_normalize_named_args(s, ast, _named_fdef,
                                         _named_callee, ast->line, ast->column);
            }
            // 注解（2026-10-31）：@optkeys 声明的选项键在这里校验
            //   （只查字面量 Dict、只警告不中断；跨模块走 module.member 分支 ✓）
            annos_check_call(s, ast);
            /* 同一次调用只报一条"没有方法"：本地 struct 分支报过之后，
             *   下面的通用分支不要再报一次（随后统一打毒，抑制级联 ✓） */
            int method_missing_reported = 0;
            Symbol* sym = NULL;
            const char* func_name = NULL;
            
            // 处理方法调用：callee 是 INDEX (obj["method"])
            if (ast->u.call.callee && ast->u.call.callee->kind == AST_INDEX) {
                Ast* index_ast = ast->u.call.callee;

                // const 检查：在 visit 之前检查，因为 visit 会改变 AST_MODULE_ACCESS 节点类型
                if (index_ast->u.index.index->kind == AST_STRING) {
                    const char* method_name = index_ast->u.index.index->u.string.value;
                    if (type_utils_is_array_element_mutator(method_name) ||
                        type_utils_is_dict_element_mutator(method_name)) {
                        Ast* obj = index_ast->u.index.obj;
                        if (obj && obj->kind == AST_VAR) {
                            SymRef tmp_ref;
                            memset(&tmp_ref, 0, sizeof(tmp_ref));
                            Symbol* sym = resolve_variable_with_upvalue(s, obj->u.var.name, &tmp_ref);
                            if (sym && sym->is_const) {
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                 "不能对 const 变量 '%s' 调用修改方法 '%s'",
                                                 obj->u.var.name, method_name);
                            }
                            symref_dispose(&tmp_ref);
                        } else if (obj && obj->kind == AST_MODULE_ACCESS) {
                            const char* mod_name = obj->u.module_access.module_name;
                            const char* mem_name = obj->u.module_access.member_name;
                            ImportedModuleInfo* mod_info = find_imported_module(s, mod_name);
                            if (mod_info && mod_info->sym_table) {
                                ModuleVarSymbol* var_sym = module_symbol_table_find_var(mod_info->sym_table, mem_name);
                                if (var_sym && var_sym->is_const) {
                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                     "不能对 const 变量 '%s.%s' 调用修改方法 '%s'",
                                                     mod_name, mem_name, method_name);
                                }
                            } else {
                                // ★ N14（2026-10-24）：`const s9 = new S9(); s9.arr.add(1)` ——
                                //   接收者是"某变量的**字段**"（parser 建的是 MODULE_ACCESS，
                                //   而 mod_name 不是模块别名）⇒ 上面的模块分支进不来。
                                //   改用"根是不是 const"判据兜住（const 整体不可变）。
                                char const_root[BUFFER_SMALL];
                                if (sem_const_root_name(s, obj, const_root, (int)sizeof(const_root))) {
                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                     "不能对 const 变量 '%s' 的成员调用修改方法 '%s'"
                                                     "（const 是**整体不可变**）",
                                                     const_root, method_name);
                                }
                            }
                        } else if (obj && obj->kind == AST_FIELD_ACCESS) {
                            // 同上（visit 之后的形态）
                            char const_root[BUFFER_SMALL];
                            if (sem_const_root_name(s, obj, const_root, (int)sizeof(const_root))) {
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                 "不能对 const 变量 '%s' 的成员调用修改方法 '%s'"
                                                 "（const 是**整体不可变**）",
                                                 const_root, method_name);
                            }
                        }
                        // ★ 2026-11-27：**Frozen 的修改方法（编译期）** —— 覆盖上面所有 receiver 形态
                        //   （裸变量 / 字段 / 下标 / 嵌套链），按"根是不是 Frozen"判。
                        {
                            char fz_type[BUFFER_SMALL];
                            if (sem_frozen_root_type(s, obj, fz_type, (int)sizeof(fz_type))) {
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                 "不能对 %s 调用修改方法 '%s' —— frozen 是**整体不可变**；"
                                                 "需要可变副本请用 _thaw() 深拷贝一份",
                                                 fz_type, method_name);
                            }
                        }
                    }
                }

                visit(s, index_ast->u.index.obj);
                visit(s, index_ast->u.index.index);
                visit_list(s, &ast->u.call.args);
                
                // 检查是否是实例方法调用
                if (index_ast->u.index.index->kind == AST_STRING) {
                    const char* method_name = index_ast->u.index.index->u.string.value;
                    TypeInfo* receiver_type = infer_expr_type(s, index_ast->u.index.obj);

                    // ★ 2026-11-11（压测缺口）：cstruct **数组字段**的 `.len()`。
                    //   数组字段的静态类型只有元素类型（`u8 data[16]` → int），`array_dim`
                    //   只存在 cstruct 定义里 ⇒ `b[0].data.len()` 会报
                    //   「类型 'int' 没有方法 'len'」，而长度其实是**编译期已知**的。
                    //   这里把整条调用折叠成整数字面量（`.len()` 无参数、纯读、无副作用）。
                    //
                    //   安全前提：接收者表达式里**不含函数调用** —— 否则折叠会把它的副作用
                    //   一起丢掉（`f().data.len()` 里的 f() 就再也不会执行）。
                    if (method_name && strcmp(method_name, "len") == 0 &&
                        ast->u.call.args.count == 0) {
                        Ast* robj = index_ast->u.index.obj;
                        const char* fname = NULL;
                        Ast* base = NULL;
                        if (robj && robj->kind == AST_INDEX && robj->u.index.index &&
                            robj->u.index.index->kind == AST_STRING) {
                            fname = robj->u.index.index->u.string.value;
                            base = robj->u.index.obj;
                        } else if (robj && robj->kind == AST_FIELD_ACCESS) {
                            fname = robj->u.field_access.field_name;
                            base = robj->u.field_access.obj;
                        }
                        if (fname && base && !sem_ast_has_call(robj)) {
                            // 维度查询走**唯一实现**（同时用于下面"数组字段下标"的推断）
                            int dim = sem_cstruct_array_field(s, robj, NULL, NULL, NULL);
                            if (dim > 0) {
                                if (receiver_type) { type_free(receiver_type); receiver_type = NULL; }
                                // 折叠成整数字面量（与"struct 关联常量折叠"同一手法）
                                ast->kind = AST_NUM;
                                ast->u.num.value = (double)dim;
                                ast->u.num.is_float = 0;
                                ast->u.num.is_bigint = 0;
                                ast->u.num.bigint_str = NULL;
                                if (ast->cached_type) { type_free(ast->cached_type); }
                                ast->cached_type = type_new(TYPE_INT);
                                break;
                            }
                        }
                    }

                    if (getenv("LENO_FACE_DEBUG")) {
                        fprintf(stderr, "[FACE-DBG] method-call: name=%s kind=%d struct_name=%s\n",
                                method_name,
                                receiver_type ? (int)receiver_type->kind : -1,
                                (receiver_type && receiver_type->struct_name) ? receiver_type->struct_name : "(null)");
                    }
                    
                    if (receiver_type) {
                        // ★ 2026-12-02（压测发现）：**链式方法调用**（接收者是表达式，
                        //   如 `makeUtil().take(x)`）此前实参完全不检查 —— 接收者是裸变量时
                        //   走的是 AST_MODULE_CALL 那条（已查）；而表达式接收者会落到这里，
                        //   下面那条 `else if (TYPE_STRUCT)` 实测没被走到 ⇒ 编译全绿、运行期才炸。
                        //   ⚠ 只对**非裸变量**接收者补：用户手写的 `obj["方法名"](...)` 是**有意的
                        //     运行期按名分发**（既有口径 v1 不拦），obj 是 AST_VAR ⇒ 跳过，不改其语义。
                        {
                            Ast* chobj = index_ast->u.index.obj;
                            if (receiver_type->kind == TYPE_STRUCT && receiver_type->struct_name &&
                                chobj && chobj->kind != AST_VAR) {
                                semantic_check_method_args_from_placeholder(
                                    s, receiver_type->struct_name, method_name,
                                    &ast->u.call.args, ast->line, ast->column, receiver_type,
                                    ast->u.call.generic_type_args,
                                    ast->u.call.generic_type_count);
                            }
                        }
                        // 检查是否是 clib 类型的方法调用
                        int is_clib_call = 0;
                        if (receiver_type->kind == TYPE_CLIB && receiver_type->struct_name) {
                            Symbol* clib_sym = scope_resolve_tree_bfs(s->root_scope, receiver_type->struct_name);
                            if (!clib_sym) {
                                clib_sym = scope_resolve(s->current, receiver_type->struct_name);
                            }
                            if (clib_sym && clib_sym->clib_func_count > 0) {
                                for (int fi = 0; fi < clib_sym->clib_func_count; fi++) {
                                    if (strcmp(clib_sym->clib_func_names[fi], method_name) == 0) {
                                        is_clib_call = 1;
                                        int expected_count = clib_sym->clib_func_param_counts[fi];
                                        int actual_count = ast->u.call.args.count;
                                        if (actual_count != expected_count) {
                                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                     "clib '%s' 函数 '%s' 参数数量不匹配: 期望 %d, 实际 %d",
                                                     receiver_type->struct_name, method_name, expected_count, actual_count);
                                        }
                                        for (int pi = 0; pi < actual_count && pi < expected_count; pi++) {
                                            TypeInfo* expected_param = clib_sym->clib_func_param_types[fi][pi];
                                            Ast* arg = ast->u.call.args.items[pi];
                                            TypeInfo* arg_type = infer_expr_type(s, arg);
                                            if (expected_param && arg_type && !type_is_clib_arg_compatible(expected_param, arg_type)) {
                                                // ★ 参数序号走 `%s5`（format_type_error 的第 5 槽 ✓）⇒ 一行收尾：
                                                //   原来这里要"先出模板、再 snprintf 把 %d 填掉"两层缓冲，
                                                //   因为 `%s1..%s4` 四个槽被（两个类型 + 结构名 + 方法名）占满了 ✗
                                                char pi_str[16];
                                                snprintf(pi_str, sizeof(pi_str), "%d", pi + 1);
                                                error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "%s",
                                                    format_type_error_text(
                                                        "clib '%s3' 函数 '%s4' 参数 %s5 类型不匹配: 期望 '%s1', 实际 '%s2'",
                                                        expected_param, arg_type,
                                                        receiver_type->struct_name, method_name, pi_str));
                                            }
                                            if (arg_type) type_free(arg_type);
                                        }
                                        // 设置 cached_type 让 codegen 识别 clib 调用
                                        if (!ast->cached_type) {
                                            TypeInfo* ret_type = clib_sym->clib_func_return_types[fi];
                                            if (ret_type) {
                                                TypeKind rk = ret_type->kind;
                                                TypeKind leno_rk = c_layout_type_to_leno(rk);
                                                if (leno_rk != rk) {
                                                    ast->cached_type = type_new(leno_rk);
                                                } else {
                                                    switch (rk) {
                                                        case TYPE_PTR:
                                                            ast->cached_type = type_new(TYPE_PTR);
                                                            ast->cached_type->struct_name = strdup("Ptr"); break;
                                                        case TYPE_PTR_GENERIC:
                                                            // 保留元素类型信息，使类型安全检查生效
                                                            if (ret_type->element_type) {
                                                                ast->cached_type = type_ptr_generic(type_copy(ret_type->element_type));
                                                            } else {
                                                                ast->cached_type = type_new(TYPE_PTR);
                                                                ast->cached_type->struct_name = strdup("Ptr");
                                                            }
                                                            break;
                                                        case TYPE_BOOL:
                                                            ast->cached_type = type_new(TYPE_BOOL); break;
                                                        case TYPE_NULL:
                                                            ast->cached_type = type_new(TYPE_NULL); break;
                                                        default:
                                                            ast->cached_type = type_copy(ret_type); break;
                                                    }
                                                }
                                            }
                                        }
                                        break;
                                    }
                                }
                            } else if (clib_sym) {
                                // 导入的 clib 类型：函数表为空，允许任意调用（运行时验证）
                                is_clib_call = 1;
                            }
                            if (!is_clib_call) {
                                // 检查是否是因为未 use 导入 clib 类型
                                Symbol* local_clib = scope_resolve(s->current, receiver_type->struct_name);
                                if (!local_clib) {
                                    // 当前作用域没有 clib 类型符号，提示用户添加 use
                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                             "clib '%s' 函数 '%s' 未找到，请添加 use 语句导入 clib 类型（如 use module.%s）",
                                             receiver_type->struct_name, method_name, receiver_type->struct_name);
                                } else {
                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                             "clib '%s' 没有声明函数 '%s'",
                                             receiver_type->struct_name, method_name);
                                }
                            }
                            type_free(receiver_type);
                            break;
                        }
                        // 非 clib 类型：走原生方法检查
                        // ★ 2026-11-11：接收者是**泛型参数**（`T`）时按约束 face 校验。
                        //   此前这里直接落到「不能在 any 类型上调用方法」✗ —— 约束处理只写在
                        //   visit_module（**裸变量**接收者）那条路上 ⇒ `arr[i].compare(…)` /
                        //   `a[i].f()` 这类**下标/字段接收者**统统误报（实测
                        //   `func f[T: Comparable](Array[T] xs) { xs[0].compare(xs[1]) }` ✗）。
                        if (receiver_type->kind == TYPE_GENERIC_PARAM) {
                            const char* gp_name = receiver_type->type_param_name
                                ? receiver_type->type_param_name : "T";
                            if (!receiver_type->constraint_name) {
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                    "泛型参数 '%s' 没有约束，不能调用方法 '%s' —— "
                                    "请给类型参数加 face 约束（如 `[%s: Comparable]`），"
                                    "或在函数体内先收窄成具体类型",
                                    gp_name, method_name, gp_name);
                                semantic_poison_expr(ast);
                                type_free(receiver_type);
                                break;
                            }
                            int face_found = 0;
                            int face_arity = -1;
                            ObjFaceDef* cf = face_def_find(receiver_type->constraint_name);
                            if (cf) {
                                for (int mi = 0; mi < cf->method_count; mi++) {
                                    if (cf->methods[mi].name &&
                                        strcmp(cf->methods[mi].name, method_name) == 0) {
                                        face_found = 1;
                                        face_arity = cf->methods[mi].param_count;
                                        break;
                                    }
                                }
                            }
                            // 约束 face 可能在导入的模块中
                            for (int mi = 0; !face_found && mi < s->imported_module_count; mi++) {
                                ImportedModuleInfo* im = &s->imported_modules[mi];
                                if (!im || !im->sym_table) continue;
                                ModuleFaceSymbol* fsym = module_symbol_table_find_face(
                                    im->sym_table, receiver_type->constraint_name);
                                if (!fsym) continue;
                                for (int fi = 0; fi < fsym->method_count; fi++) {
                                    if (fsym->methods[fi].name &&
                                        strcmp(fsym->methods[fi].name, method_name) == 0) {
                                        face_found = 1;
                                        face_arity = fsym->methods[fi].param_count;
                                        break;
                                    }
                                }
                            }
                            if (face_found) {
                                int actual_arity = ast->u.call.args.count;
                                if (face_arity >= 0 && actual_arity != face_arity) {
                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                        "方法 '%s' 参数数量不匹配: 期望 %d, 实际 %d（来自泛型约束 '%s'）",
                                        method_name, face_arity, actual_arity,
                                        receiver_type->constraint_name);
                                }
                            } else {
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                    "泛型约束 '%s' 没有方法 '%s'（类型参数 '%s' 只能调用约束 face "
                                    "声明的方法）",
                                    receiver_type->constraint_name, method_name, gp_name);
                                semantic_poison_expr(ast);
                            }
                            type_free(receiver_type);
                            break;
                        }
                        const char* type_name = native_get_type_name(receiver_type->kind);
                        
                        // face 类型：查找 face 定义验证方法存在性
                        if (receiver_type->kind == TYPE_FACE && receiver_type->struct_name) {
                            int face_method_found = 0;
                            ObjFaceDef* fdef = face_def_find(receiver_type->struct_name);
                            if (fdef) {
                                for (int fi = 0; fi < fdef->method_count; fi++) {
                                    if (strcmp(fdef->methods[fi].name, method_name) == 0) {
                                        face_method_found = 1;
                                        break;
                                    }
                                }
                            }
                            if (!face_method_found) {
                                // 在导入的模块符号表中查找
                                for (int mi = 0; mi < s->imported_module_count && !face_method_found; mi++) {
                                    ImportedModuleInfo* m = &s->imported_modules[mi];
                                    if (m && m->sym_table) {
                                        ModuleFaceSymbol* face_sym = module_symbol_table_find_face(m->sym_table, receiver_type->struct_name);
                                        if (face_sym) {
                                            for (int fi = 0; fi < face_sym->method_count; fi++) {
                                                if (strcmp(face_sym->methods[fi].name, method_name) == 0) {
                                                    face_method_found = 1;
                                                    break;
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                            if (!face_method_found) {
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                         LENO_FMT_FACE_NO_METHOD,
                                         receiver_type->struct_name, method_name);
                                semantic_poison_expr(ast);   /* 根因已报 ⇒ 抑制下游级联 */
                            }
                            type_free(receiver_type);
                            break;
                        }
                        
                        if (!type_name) {
                            // any 类型不能调用方法
                            //   毒值（TYPE_POISON）表示上游根因（如"没有方法"）已报过 ⇒ 静默 ✓
                            if (receiver_type->kind != TYPE_POISON) {
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                    "不能在 any 类型上调用方法 '%s'\n"
                                    "  提示: 使用 if ... is Type { ... } 类型收窄或指定参数类型",
                                    method_name);
                            }
                            semantic_poison_expr(ast);
                        }
                        if (type_name) {
                            int expected_arity;
                            TypeKind return_type = native_get_instance_method_return_type(type_name, method_name, &expected_arity);

                            // 当原生方法表找不到时，回退到 func_table 查找模块导入的 struct 方法
                            // ⚠ 判据直接问表（`method_meta == NULL`），**不要**用 arity 的取值来判断：旧代码写的是
                            //   `expected_arity == -1`，而那个 -1 在旧约定里**同时**表示"可变参数"与"没找到"两个含义
                            //   ⇒ 哨兵改名（可变参数 → NATIVE_ARITY_VARARG = -200）后这句恒假，
                            //   跨模块 struct 方法回退整段失效、泛型用例集体报"没有方法" ✗（本轮实测）。
                            //   直接问表则语义唯一，且顺带不再对"找到了但返回 any 的可变参数方法"误触发回退 ✓
                            const InstanceMethodMeta* method_meta = native_find_instance_method(type_name, method_name);
                            int fallback_default_count = 0;
                            if (return_type == TYPE_ANY && method_meta == NULL && receiver_type->struct_name) {
                                char full_method_name[256];
                                snprintf(full_method_name, sizeof(full_method_name), "%s::%s", receiver_type->struct_name, method_name);
                                Ast* func_def = func_table_find(&s->func_table, full_method_name);
                                if (func_def && func_def->kind == AST_FUNC_DEF) {
                                    // 从占位符函数获取参数数量和返回类型
                                    expected_arity = func_def->u.func.pcnt - 1; // 减去 self
                                    fallback_default_count = func_def->u.func.default_count;
                                    // ⚠ `use mod.(StructType)` 导入类型时，本单元这个条目只是**桩**：
                                    //   形参个数对、但默认值信息全丢（default_count == 0）⇒
                                    //   `required_arity = expected_arity - fallback_default_count`
                                    //   会把带默认值的形参当必填，于是**链式接收者**（`m.mk().f()`、
                                    //   `new T().f()`）省略默认参数时被误报「参数不足」✗
                                    //   （`var x = m.mk(); x.f()` 走另一条分支就正常 ⇒ 只看接收者形态）。
                                    //   这里回退到导入模块符号表拿真实默认值个数。
                                    //   codegen 侧已按"不含 self"的布局补这些默认值（见
                                    //   codegen_expr.c 里 self_in_args / arg_slot0 那段注释）⇒ 两条一致 ✓
                                    if (fallback_default_count == 0) {
                                        for (int mi = 0; mi < s->imported_module_count; mi++) {
                                            ImportedModuleInfo* minfo = &s->imported_modules[mi];
                                            if (!minfo->sym_table) continue;
                                            ModuleStructMethod* msym = module_symbol_table_find_struct_method(
                                                minfo->sym_table, receiver_type->struct_name, method_name);
                                            if (!msym) continue;
                                            int dc = msym->default_count;
                                            // default_count 也缺失时按默认值文本数组里非 NULL 的个数数
                                            // （与 codegen 补齐默认参数用的是同一份数据）
                                            if (dc <= 0 && msym->param_default_texts) {
                                                for (int k = 0; k < msym->param_count; k++) {
                                                    if (msym->param_default_texts[k]) dc++;
                                                }
                                            }
                                            if (dc > 0) fallback_default_count = dc;
                                            break;
                                        }
                                    }
                                    if (func_def->u.func.return_type) {
                                        return_type = func_def->u.func.return_type->kind;
                                    }
                                } else {
                                    // 回退到模块符号表查找
                                    for (int mi = 0; mi < s->imported_module_count; mi++) {
                                        ImportedModuleInfo* minfo = &s->imported_modules[mi];
                                        if (minfo->sym_table) {
                                            ModuleStructMethod* msym = module_symbol_table_find_struct_method(
                                                minfo->sym_table, receiver_type->struct_name, method_name);
                                            if (msym) {
                                                expected_arity = msym->param_count;
                                                // ★ default_count 必须一起取：下面第 895 行用
                                                //   `required_arity = expected_arity - fallback_default_count`
                                                //   判"最少要几个实参"。这里漏了它 ⇒ required_arity 恒等于
                                                //   param_count ⇒ **接收者不是简单变量**（链式：
                                                //   `m.mkCalc().plus()`、`new m.Counter().add(1)`）的调用
                                                //   在省略默认参数时被误报「参数不足」✗。
                                                //   实测：`plus(int v = 10)` 报"至少需要 1, 实际 0"；
                                                //   而 `var c = m.mkCalc(); c.plus()` 走另一条分支（本地 AST）
                                                //   就正常 —— 差别只在接收者形态，所以很难联想到元数检查。
                                                fallback_default_count = msym->default_count;
                                                return_type = msym->return_type;
                                                break;
                                            }
                                        }
                                    }
                                }
                            }

                            // 检查方法是否真实存在
                            // method_meta（上面已查）非空 ⇒ 原生表里有；expected_arity >= 0 表示通过
                            // func_table 或模块符号表回退找到了方法；fallback_default_count > 0 同样表示回退找到 ✓
                            int method_found = (method_meta != NULL) || (expected_arity >= 0) || (fallback_default_count > 0);
                            // 注：pri 私有方法的检查**不在这里** —— 这里只处理**内建类型**的方法表；
                            //     用户 struct 的方法走下面 `receiver_type->kind == TYPE_STRUCT` 那条分支
                            //     （实测：在这插过一版，调试输出证明它一次都没被执行 ✗）

                            // 对于 struct 类型，如果 func_table 没找到方法，尝试在 AST 中查找 struct 定义
                            // 这覆盖了"struct 定义在调用之后"的前向引用场景（如 tickAllTimers 在 Timer 之前定义）
                            if (!method_found && receiver_type->kind == TYPE_STRUCT && receiver_type->struct_name) {
                                Ast* struct_def_ast = NULL;
                                for (int si = 0; si < s->root->u.block.count; si++) {
                                    Ast* stmt = s->root->u.block.items[si];
                                    // 检查普通 struct 定义
                                    if (stmt->kind == AST_STRUCT_DEF && stmt->u.struct_def.name &&
                                        strcmp(stmt->u.struct_def.name, receiver_type->struct_name) == 0) {
                                        struct_def_ast = stmt;
                                        break;
                                    }
                                    // 检查 export struct 定义
                                    if (stmt->kind == AST_EXPORT && stmt->u.export.decl &&
                                        stmt->u.export.decl->kind == AST_STRUCT_DEF &&
                                        stmt->u.export.decl->u.struct_def.name &&
                                        strcmp(stmt->u.export.decl->u.struct_def.name, receiver_type->struct_name) == 0) {
                                        struct_def_ast = stmt->u.export.decl;
                                        break;
                                    }
                                }
                                if (struct_def_ast) {
                                    // 在 struct 定义中查找方法
                                    for (int mi = 0; mi < struct_def_ast->u.struct_def.method_count; mi++) {
                                        Ast* method_ast = struct_def_ast->u.struct_def.methods[mi];
                                        if (method_ast && method_ast->kind == AST_FUNC_DEF &&
                                            strcmp(method_ast->u.func.name, method_name) == 0) {
                                            method_found = 1;
                                            // 用 AST 中的方法信息更新 expected_arity
                                            // ★ 前向定义时方法 AST 还没被真实访问变换（self 参数
                                            //   在 visit_type_def 阶段才前置）⇒ 按 params[0] 是否为
                                            //   "self" 判断，避免 arity 差一
                                            int has_self = method_ast->u.func.pcnt > 0 &&
                                                method_ast->u.func.params &&
                                                method_ast->u.func.params[0] &&
                                                strcmp(method_ast->u.func.params[0], "self") == 0;
                                            expected_arity = method_ast->u.func.pcnt - (has_self ? 1 : 0);
                                            fallback_default_count = method_ast->u.func.default_count;
                                            break;
                                        }
                                    }
                                    // 如果 struct 定义在 AST 中找到了但方法没找到，是真正的错误
                                    if (!method_found) {
                                        const char* type_str = type_to_string(receiver_type);
                                        // C1：在 struct 方法列表里找相似名给出提示
                                        const char* mnames[64];
                                        int mcount = struct_def_ast->u.struct_def.method_count;
                                        if (mcount > 64) mcount = 64;
                                        for (int q = 0; q < mcount; q++) {
                                            Ast* m = struct_def_ast->u.struct_def.methods[q];
                                            mnames[q] = (m && m->kind == AST_FUNC_DEF) ? m->u.func.name : NULL;
                                        }
                                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                         LENO_FMT_NO_METHOD_HINT,
                                                         type_str, method_name,
                                                         get_similar_in_names(mnames, mcount, method_name));
                                        method_missing_reported = 1;
                                        semantic_poison_expr(ast);
                                    }
                                }
                                // 如果 struct 定义不在当前 AST 中（跨模块导入），跳过编译时检查
                            }

                            // cstruct 没有方法定义（只有字段），在 AST 中查找 cstruct 定义
                            // 如果能在 AST 中找到 cstruct 定义，说明方法确实不存在，编译时报错
                            // 如果找不到 cstruct 定义（跨模块导入），跳过编译时检查
                            if (!method_found && receiver_type->kind == TYPE_CSTRUCT && receiver_type->struct_name) {
                                int cstruct_found_in_ast = 0;
                                for (int si = 0; si < s->root->u.block.count; si++) {
                                    Ast* stmt = s->root->u.block.items[si];
                                    if (stmt->kind == AST_CSTRUCT_DEF && stmt->u.cstruct_def.name &&
                                        strcmp(stmt->u.cstruct_def.name, receiver_type->struct_name) == 0) {
                                        cstruct_found_in_ast = 1;
                                        break;
                                    }
                                    if (stmt->kind == AST_EXPORT && stmt->u.export.decl &&
                                        stmt->u.export.decl->kind == AST_CSTRUCT_DEF &&
                                        stmt->u.export.decl->u.cstruct_def.name &&
                                        strcmp(stmt->u.export.decl->u.cstruct_def.name, receiver_type->struct_name) == 0) {
                                        cstruct_found_in_ast = 1;
                                        break;
                                    }
                                }
                                if (cstruct_found_in_ast) {
                                    // cstruct 没有方法，编译时报错
                                    const char* type_str = type_to_string(receiver_type);
                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                        LENO_FMT_NO_METHOD_HINT,
                                        type_str, method_name,
                                        "\n  提示: cstruct 只有字段，没有方法");
                                    method_missing_reported = 1;
                                    semantic_poison_expr(ast);
                                }
                                // 找不到 cstruct 定义（跨模块），跳过编译时检查
                            }

                            // face 类型在第521行已做完整检查并 break，到不了这里
                            // ★ v3.2.8：receiver 是 **dict** 且方法名在 dict 的**内置方法**里找不到
                            //   ⇒ 它不是"dict 的方法"，而是**取出的值**（写成 `d["k"](args)` ＝"调用值"）。
                            //   dict 没有自定义方法 ⇒ 这个判据本身是自洽的。
                            //   原来这条会报「类型 'Dict[string, func(any):any]' 没有方法 'double'」，
                            //   提示还是"如果是数组切片请用 arr[start:end]" ⇒ **完全误导**；
                            //   实测来源：examples 里 5 个用例（匿名函数存字典 / 闭包工厂返回"方法字典" /
                            //   struct 闭包 / closure_cross_module / first_class_func）。
                            //   ⚠ 为保住"方法名拼错"的诊断：**与真·Dict 方法相似**时仍当错误报
                            //     （`d.leng()` 仍会提示 `len`）；只有完全不像内置方法的名字才放行为"调用值"。
                            int is_dict_value_call = 0;
                            if (receiver_type->kind == TYPE_DICT) {
                                // ① 值类型**就是函数** ⇒ 一定是"调用值"，无条件放行
                                //   （否则短名字会被相似度误判：实测 `greetings["en"]()` 的 "en" 与
                                //    内置方法 "len" 编辑距离 1 ⇒ 被当成拼错而报错 ✗）
                                int value_is_func = (receiver_type->value_type &&
                                                     receiver_type->value_type->kind == TYPE_FUNCTION);
                                // ② 值类型是 any/未知时，只有**不像**内置方法名（即不像拼错）才放行
                                const char* dict_hint = semantic_method_hint(receiver_type, method_name);
                                int looks_like_typo = (dict_hint != NULL && dict_hint[0] != '\0');
                                is_dict_value_call = value_is_func || !looks_like_typo;
                            }
                            if (!method_found && !is_dict_value_call &&
                                receiver_type->kind != TYPE_CSTRUCT && !method_missing_reported) {
                                // 方法不存在，编译时报错
                                // ★ 2026-10-10（A 组第 7 条）：提示**分级** ✓
                                //   原来这里**写死**了一句"如果是数组切片，请使用 arr[start:end]" ✗
                                //   —— 于是 `"a".startsWith("a")` 这种**方法名拼错**也收到切片提示 ✗
                                //   （上面 895 行的注释早就指出过这处**完全误导** ✓ 但一直没改 ✗）。
                                //   现在：① 先问**相似名**工具（`startsWith` ⇒ 提示 `starts_with` ✓，
                                //   与 `d.hass`/`arr.reverze` 那两条路径**同一份实现** ✓）；
                                //   ② 只有名字确实是 `slice*` 那种习惯写法时，才给切片提示 ✓。
                                const char* type_str = type_to_string(receiver_type);
                                // 分级提示走**共享实现** ✓（`slice*` 优先 ✓ 其次相似名 ✓
                                // 顺序为什么是这样、我第一版怎么踩的 ⇒ 见 semantic_type_utils.c）
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                         LENO_FMT_NO_METHOD_HINT,
                                         type_str, method_name,
                                         semantic_no_such_method_hint(receiver_type, method_name));
                                semantic_poison_expr(ast);
                            } else if (method_found) {
                                // 是实例方法，检查参数
                                int actual_arity = ast->u.call.args.count;
                                // 如果第一个参数是 self（方法内部调用 self["method"](self, ...)），
                                // self 已经被 func_table 的 pcnt 计入了，需要从 actual_arity 中减去
                                if (actual_arity > 0 && ast->u.call.args.items[0] &&
                                    ast->u.call.args.items[0]->kind == AST_VAR &&
                                    ast->u.call.args.items[0]->u.var.name &&
                                    strcmp(ast->u.call.args.items[0]->u.var.name, "self") == 0) {
                                    actual_arity--;
                                }
                                const InstanceMethodMeta* meta = native_find_instance_method(type_name, method_name);

                                // arity >= 0: 固定参数数量（考虑默认参数）
                                int required_arity = expected_arity - fallback_default_count;
                                if (expected_arity >= 0 && (actual_arity < required_arity || actual_arity > expected_arity)) {
                                    // `.map()` 那条提示做成尾串（原来是往 msg 尾部 strncat ✓ 等价）
                                    const char* map_hint =
                                        (strcmp(method_name, "map") == 0 && actual_arity == 1 && expected_arity == 2)
                                        ? "\n  提示: .map() 会传递 (item, index) 两个参数，"
                                          "\n     函数签名需加第二个参数，如 func compress(string w, int _): string"
                                        : "";
                                    if (actual_arity < required_arity) {
                                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                 "调用方法 '%s' 时参数不足: 至少需要 %d, 实际 %d%s",
                                                 method_name, required_arity, actual_arity, map_hint);
                                    } else {
                                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                 "调用方法 '%s' 时参数过多: 最多 %d, 实际 %d%s",
                                                 method_name, expected_arity, actual_arity, map_hint);
                                    }
                                }
                                // arity < 0: 可变参数，检查是否少于 min_arity
                                else if (expected_arity < 0 && meta && meta->min_arity >= 0 && actual_arity < meta->min_arity) {
                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                             "调用方法 '%s' 时参数过少: 最少 %d 个, 实际 %d",
                                             method_name, meta->min_arity, actual_arity);
                                }
                                // arity < 0: 可变参数，检查是否超过 max_arity
                                else if (expected_arity < 0 && meta && meta->max_arity >= 0 && actual_arity > meta->max_arity) {
                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                             "调用方法 '%s' 时参数过多: 最多 %d 个, 实际 %d",
                                             method_name, meta->max_arity, actual_arity);
                                }

                                // 检查参数类型（可变参数方法的 arity 是 NATIVE_ARITY_VARARG，个数由 min/max 管）
                                if (expected_arity == NATIVE_ARITY_VARARG || actual_arity == expected_arity) {
                                    // ★ 2026-11-14：**Channel[T] 的发送值类型检查**
                                    //   （唯一实现 + 语句位置的第二个入口见 visit_module.inc）
                                    semantic_check_channel_send_type(s, receiver_type, method_name,
                                                                     &ast->u.call.args,
                                                                     ast->line, ast->column);
                                    // 处理数组方法
                                    if (receiver_type && receiver_type->kind == TYPE_ARRAY) {
                                        // ★ 2026-12-03（压测）：无比较器的 sort() 对对象元素静默无操作
                                        //   （运行期同类元素全判相等 ⇒ 数组原样不动）
                                        if (strcmp(method_name, "sort") == 0 && actual_arity == 0 &&
                                            receiver_type->element_type) {
                                            semantic_check_bare_sort(s, receiver_type->element_type,
                                                                     ast->line, ast->column);
                                        }
                                        // ★ 2026-12-03（压测）：sum() 只接受数字元素
                                        if (strcmp(method_name, "sum") == 0 && actual_arity == 0 &&
                                            receiver_type->element_type) {
                                            semantic_check_array_sum(s, receiver_type->element_type,
                                                                     ast->line, ast->column);
                                        }
                                        // 对于数组方法，从 receiver_type 获取元素类型（如果有的话）
                                        TypeKind array_elem_kind = TYPE_ANY;
                                        if (receiver_type->element_type) {
                                            array_elem_kind = receiver_type->element_type->kind;
                                        }
                                        
                                        for (int i = 0; i < actual_arity; i++) {
                                            TypeKind expected_param_type = native_get_instance_method_param_type(type_name, method_name, i);
                                            
                                            // 如果是数组的 add/insert 方法，且 receiver 有具体元素类型，使用该类型
                                            if (type_utils_is_array_element_mutator(method_name)) {
                                                int elem_param_idx = type_utils_get_array_element_param_index(method_name, 0);
                                                if (i == elem_param_idx && array_elem_kind != TYPE_ANY) {
                                                    expected_param_type = array_elem_kind;
                                                }
                                            }
                                            
                                            TypeInfo* arg_type = infer_expr_type(s, ast->u.call.args.items[i]);

                                            // ★ 2026-12-02（压测）：map/filter/sort/reduce 的**回调签名**
                                            //   —— 原生表只登记裸 TYPE_FUNCTION（没有签名）⇒ 回调把元素声明成
                                            //   别的类型时编译全绿、运行期静默错值。用接收者元素类型比。
                                            if (expected_param_type == TYPE_FUNCTION && receiver_type->element_type) {
                                                semantic_check_array_callback_params(s, method_name,
                                                    receiver_type->element_type,
                                                    &ast->u.call.args, i,
                                                    ast->line, ast->column);
                                            }

                                            // ★ 2026-12-02（parser 造错）：**sort 比较器的返回类型**
                                            //   此前只判"实参是函数"，不判返回类型 ⇒
                                            //   `a.sort(func(int x, int y) { return x < y })` 编过、运行期才抛。
                                            //   推断与报错统一在 semantic_type.c（见该函数注释）。
                                            if (strcmp(method_name, "sort") == 0 && i == 0) {
                                                semantic_check_sort_comparator(s, ast->u.call.args.items[i],
                                                                               ast->line, ast->column);
                                            }

                                            // ★ 泛型参数 → 具体类型 native 形参：**拦**（元素 mutator 除外，见 helper 注释）
                                            if (!type_utils_is_array_element_mutator(method_name)) {
                                                char callee[256];
                                                snprintf(callee, sizeof(callee), "方法 '%s'", method_name);
                                                // ★ 2026-11-18：传**实参节点**而不是整个调用 —— 报错要指在
                                                //   出问题的那个实参上，收窄判断也要能认出它是哪个变量 ✓
                                                if (semantic_check_native_arg(s, ast->u.call.args.items[i], arg_type, expected_param_type, callee, i)) {
                                                    if (arg_type) type_free(arg_type);
                                                    continue;   // 已由需求机制接管 ⇒ 跳过常规比较（见该函数注释 ✓）
                                                }
                                            }

                                            // 处理数组元素修改方法（add/insert）的类型更新
                                            if (type_utils_is_array_element_mutator(method_name)) {
                                                int elem_param_idx = type_utils_get_array_element_param_index(method_name, 0);
                                                if (i == elem_param_idx) {
                                                    // 尝试更新数组元素类型
                                                    Symbol* arr_sym = type_utils_resolve_var_symbol(s, index_ast->u.index.obj);
                                                    int updated = 0;
                                                    // 先尝试普通数组更新（arr.add() 这种情况）
                                                    if (type_utils_try_update_array_element_type(arr_sym, arg_type)) {
                                                        expected_param_type = arg_type->kind;
                                                        updated = 1;
                                                    } else {
                                                        // 再尝试嵌套数组更新（arr[0].add()、arr[0][0].add() 等任意层级）
                                                        if (type_utils_try_update_nested_array_element_type_ex(arr_sym, index_ast->u.index.obj, arg_type)) {
                                                            expected_param_type = arg_type->kind;
                                                            updated = 1;
                                                        }
                                                    }
                                                    // 如果更新失败（类型已确定），从符号表重新获取元素类型
                                                    if (!updated && arr_sym && arr_sym->type && arr_sym->type->kind == TYPE_ARRAY) {
                                                        // 根据索引深度获取正确的元素类型
                                                        TypeInfo* current_type = arr_sym->type;
                                                        Ast* current_index = index_ast->u.index.obj;
                                                        while (current_index && current_index->kind == AST_INDEX) {
                                                            if (current_type->element_type) {
                                                                current_type = current_type->element_type;
                                                            }
                                                            current_index = current_index->u.index.obj;
                                                        }
                                                        if (current_type && current_type->kind == TYPE_ARRAY && current_type->element_type) {
                                                            expected_param_type = current_type->element_type->kind;
                                                        }
                                                    }
                                                }
                                            }
                                            
                                            if (expected_param_type != TYPE_ANY && arg_type && arg_type->kind != TYPE_ANY) {
                                                if (arg_type->kind != expected_param_type) {
                                                    // ── 通用判据合并（2026-10-02）：改用 `type_is_compatible` ──
                                                    //   （原先这套 int→float/bigint、C 布局、f32/f64、str8/str16、
                                                    //     Ptr[T]↔Ptr 的规则与 type.c 重复 ⇒ 同一规则两处写）
                                                    //   ⚠ 下面那条 **face ← struct** 规则**保留**：它依赖当前调用上下文
                                                    //     （face 名取自 receiver_type 的元素类型），type_is_compatible 里
                                                    //     的同名规则取的是 target->struct_name，语义不同，不能替代 ✓
                                                    bool type_compatible = (arg_type->kind == expected_param_type);
                                                    if (!type_compatible) {
                                                        TypeInfo expected_ti;
                                                        memset(&expected_ti, 0, sizeof(expected_ti));
                                                        expected_ti.kind = expected_param_type;
                                                        type_compatible = (type_is_compatible(&expected_ti, arg_type) != 0);
                                                    }
                                                    // 允许 impl face 的 struct 传给 face 类型的参数
                                                    if (expected_param_type == TYPE_FACE && arg_type->kind == TYPE_STRUCT && arg_type->struct_name) {
                                                        // 从 receiver_type 获取数组元素类型的 face 名称
                                                        if (receiver_type && receiver_type->element_type && receiver_type->element_type->struct_name) {
                                                            ObjFaceDef* fdef = face_def_find(receiver_type->element_type->struct_name);
                                                            ObjStructDef* sdef = struct_def_find(arg_type->struct_name);
                                                            if (fdef && sdef && struct_implements_face(sdef, fdef)) {
                                                                type_compatible = true;
                                                            }
                                                        }
                                                    }

                                                    if (!type_compatible) {
                                                        // 两步（context 要先拼出来）⇒ 用宽缓冲 + 返回串 helper ✓
                                                        char context[256];
                                                        snprintf(context, sizeof(context), "函数 '%s' 的参数 %d 类型不匹配",
                                                                 method_name, i + 1);
                                                        TypeInfo* expected_type = type_new(expected_param_type);
                                                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column, "%s",
                                                            format_detailed_type_error_text(expected_type, arg_type, context));
                                                        type_free(expected_type);
                                                    }
                                                }
                                            }
                                            if (arg_type) type_free(arg_type);
                                        }
                                    }
                                    // 处理字典 set 方法的值类型检查
                                    else if (receiver_type && receiver_type->kind == TYPE_DICT) {
                                        // 对于字典的 set 方法，从 receiver_type 获取值类型（如果有的话）
                                        // ★ dict_sym 提到本块顶部（2026-10-14）：下面的类型报错要用它做
                                        //   "锁定点回溯"（原本它只在 `i == elem_param_idx` 的分支里声明 ⇒
                                        //   报错处看不见 ✗）
                                        Symbol* dict_sym = NULL;
                                        TypeKind dict_value_kind = TYPE_ANY;
                                        TypeInfo* dict_value_type = NULL;
                                        if (receiver_type->value_type) {
                                            dict_value_kind = receiver_type->value_type->kind;
                                            dict_value_type = receiver_type->value_type;
                                        }
                                        
                                        // 获取参数数量
                                        int actual_arity = ast->u.call.args.count;
                                        
                                        for (int i = 0; i < actual_arity; i++) {
                                            TypeKind expected_param_type = native_get_instance_method_param_type(type_name, method_name, i);
                                            
                                            TypeInfo* arg_type = infer_expr_type(s, ast->u.call.args.items[i]);
                                            
                                            // 处理字典 set 方法的值类型更新和检查
                                            TypeInfo* expected_type_for_check = NULL;
                                            if (type_utils_is_dict_element_mutator(method_name)) {
                                                int elem_param_idx = type_utils_get_dict_element_param_index(method_name);
                                                if (i == elem_param_idx) {
                                                    // 获取字典变量符号
                                                    dict_sym = type_utils_resolve_var_symbol(s, index_ast->u.index.obj);
                                                    // 首先尝试更新字典值类型（如果是第一次 set）
                                                    //   （位置一并传下去 ⇒ 锁定点会被记下，供后面的报错回溯 ✓）
                                                    if (type_utils_try_update_dict_value_type(dict_sym, arg_type, ast->line, ast->column)) {
                                                        // 类型已更新，同时更新期望参数类型
                                                        expected_param_type = arg_type->kind;
                                                    } else if (dict_value_kind != TYPE_ANY) {
                                                        // 字典已有具体值类型，使用该类型检查
                                                        expected_param_type = dict_value_kind;
                                                        expected_type_for_check = dict_value_type;
                                                    }
                                                }
                                            }

                                            // ★ 泛型参数 → 具体类型 native 形参：**拦**（字典元素 mutator 除外）
                                            if (!type_utils_is_dict_element_mutator(method_name)) {
                                                char callee[256];
                                                snprintf(callee, sizeof(callee), "方法 '%s'", method_name);
                                                // ★ 2026-11-18：传**实参节点**而不是整个调用 —— 报错要指在
                                                //   出问题的那个实参上，收窄判断也要能认出它是哪个变量 ✓
                                                if (semantic_check_native_arg(s, ast->u.call.args.items[i], arg_type, expected_param_type, callee, i)) {
                                                    if (arg_type) type_free(arg_type);
                                                    continue;   // 已由需求机制接管 ⇒ 跳过常规比较（见该函数注释 ✓）
                                                }
                                            }
                                            
                                            // 类型检查：简单类型比较 kind，复杂类型使用 type_is_compatible 深度比较
                                            if (arg_type && arg_type->kind != TYPE_ANY) {
                                                if (expected_type_for_check) {
                                                    // 有完整类型信息，进行深度类型比较（支持嵌套类型）
                                                    if (!type_is_compatible(expected_type_for_check, arg_type)) {
                                                        // 先保存字符串避免 buffer 覆盖
                                                        const char* exp_str = type_to_string(expected_type_for_check);
                                                        char exp_buf[BUFFER_SMALL];
                                                        strncpy(exp_buf, exp_str, sizeof(exp_buf) - 1);
                                                        exp_buf[sizeof(exp_buf) - 1] = '\0';
                                                        const char* hint = get_type_conversion_hint(expected_type_for_check->kind, arg_type->kind);
                                                        if (hint) {
                                                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                                "类型错误: 参数 %d 期望 '%s'，但传入 '%s'\n%s%s",
                                                                i + 1, exp_buf, type_to_string(arg_type), hint,
                                                                type_utils_dict_lock_hint(dict_sym));
                                                        } else {
                                                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                                "类型错误: 参数 %d 期望 '%s'，但传入 '%s'%s",
                                                                i + 1, exp_buf, type_to_string(arg_type),
                                                                type_utils_dict_lock_hint(dict_sym));
                                                        }
                                                    }
                                                } else if (expected_param_type != TYPE_ANY) {
                                                    // 只有 kind 信息，进行简单类型比较
                                                    if (arg_type->kind != expected_param_type) {
                                                        // ── 判据合并（2026-10-02）：**与赋值/其它通道共用 `type_is_compatible`** ──
                                                        //   这里原先又抄了一份判据链（int→float/bigint、C 布局、f32/f64、
                                                        //   str8/str16、Ptr[T]↔Ptr…），与 type.c 里的规则重复 ⇒ 同一规则两处写。
                                                        //   口径不变：种类相同 ⇒ 直接兼容；对"源是 any"照旧拒绝
                                                        //   （type_is_compatible 无该放行规则、尾部 return 0 ✓）
                                                        bool type_compatible = (arg_type->kind == expected_param_type);
                                                        if (!type_compatible) {
                                                            TypeInfo expected_ti;
                                                            memset(&expected_ti, 0, sizeof(expected_ti));
                                                            expected_ti.kind = expected_param_type;
                                                            type_compatible = (type_is_compatible(&expected_ti, arg_type) != 0);
                                                        }

                                                        if (!type_compatible) {
                                                            const char* hint = get_type_conversion_hint(expected_param_type, arg_type->kind);
                                                            if (hint) {
                                                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                                    "类型错误: 参数 %d 期望 '%s'，但传入 '%s'\n%s%s",
                                                                    i + 1, type_kind_to_string(expected_param_type),
                                                                    type_to_string(arg_type), hint,
                                                                    type_utils_dict_lock_hint(dict_sym));
                                                            } else {
                                                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                                    "类型错误: 参数 %d 期望 '%s'，但传入 '%s'%s",
                                                                    i + 1, type_kind_to_string(expected_param_type),
                                                                    type_to_string(arg_type),
                                                                    type_utils_dict_lock_hint(dict_sym));
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                            if (arg_type) type_free(arg_type);
                                        }
                                    }
                                    // ★ 通用分支（2026-10-02 补）：string / number / file / socket / thread / channel…
                                    //   为什么必须补：上面这条 if 链原先只有 **ARRAY / DICT / STRUCT** 三条分支
                                    //   ⇒ 其它原生类型的实例方法**整段跳过**参数类型检查。实测：
                                    //     `"中".to_hex("x")`、`"ab".pad_start("x","0")` 一直静默编过（还能跑出结果），
                                    //     而同样的错在模块式 `strings.to_hex("中","x")` 会正常报「期望 'bool'」✗
                                    //   （根因与 B 那条同源：检查器压根没走到，不是判据写错）
                                    else {
                                        int generic_arity = ast->u.call.args.count;
                                        for (int i = 0; i < generic_arity; i++) {
                                            TypeKind expected_param_type =
                                                native_get_instance_method_param_type(type_name, method_name, i);
                                            if (expected_param_type == TYPE_ANY) continue;   // 未声明类型 ⇒ 不查

                                            TypeInfo* arg_type = infer_expr_type(s, ast->u.call.args.items[i]);
                                            if (!arg_type) continue;

                                            // ★ 泛型参数 → 具体类型 native 形参：**拦**（与模块通道同判据 ✓）
                                            //   否则实例化后无人复查 ⇒ C 侧盲转 ⇒ 访存越界（实测 0xC0000005 ✗）
                                            {
                                                char callee[256];
                                                snprintf(callee, sizeof(callee), "方法 '%s'", method_name);
                                                // ★ 2026-11-18：传**实参节点**而不是整个调用 —— 报错要指在
                                                //   出问题的那个实参上，收窄判断也要能认出它是哪个变量 ✓
                                                if (semantic_check_native_arg(s, ast->u.call.args.items[i], arg_type, expected_param_type, callee, i)) {
                                                    if (arg_type) type_free(arg_type);
                                                    continue;   // 已由需求机制接管 ⇒ 跳过常规比较（见该函数注释 ✓）
                                                }
                                            }

                                            // 判据与模块通道/赋值通道**同一实现**（type_is_compatible）：
                                            //   种类相同 ⇒ 兼容；**静态 any 照样拒绝**（与 v3.2.7 对模块通道的定案一致：
                                            //   native 侧普遍无校验强转，any 到运行期可能是 null ⇒ 必须显式 _str()/_int()）
                                            bool ok = (arg_type->kind == expected_param_type);
                                            if (!ok) {
                                                TypeInfo expected_ti;
                                                memset(&expected_ti, 0, sizeof(expected_ti));
                                                expected_ti.kind = expected_param_type;
                                                ok = (type_is_compatible(&expected_ti, arg_type) != 0);
                                            }
                                            if (!ok) {
                                                const char* hint = get_type_conversion_hint(expected_param_type, arg_type->kind);
                                                if (hint) {
                                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                             "调用方法 '%s' 时参数 %d 类型错误: 期望 '%s'，但传入 '%s'\n%s",
                                                             method_name, i + 1, type_kind_to_string(expected_param_type),
                                                             type_to_string(arg_type), hint);
                                                } else {
                                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                             "调用方法 '%s' 时参数 %d 类型错误: 期望 '%s'，但传入 '%s'",
                                                             method_name, i + 1, type_kind_to_string(expected_param_type),
                                                             type_to_string(arg_type));
                                                }
                                            }
                                            type_free(arg_type);
                                        }
                                    }
                                }
                            }
                        }
                        // 自定义 struct 方法的参数类型检查
                        else if (receiver_type->kind == TYPE_STRUCT && receiver_type->struct_name) {
                            // 在 AST 中查找 struct 定义
                            Ast* struct_def_ast = NULL;
                            for (int si = 0; si < s->root->u.block.count; si++) {
                                Ast* stmt = s->root->u.block.items[si];
                                if (stmt->kind == AST_STRUCT_DEF && strcmp(stmt->u.struct_def.name, receiver_type->struct_name) == 0) {
                                    struct_def_ast = stmt;
                                    break;
                                }
                            }
                            if (struct_def_ast) {
                                        // 查找方法定义
                                        for (int mi = 0; mi < struct_def_ast->u.struct_def.method_count; mi++) {
                                            Ast* method_ast = struct_def_ast->u.struct_def.methods[mi];
                                            if (method_ast && method_ast->kind == AST_FUNC_DEF &&
                                                strcmp(method_ast->u.func.name, method_name) == 0) {
                                                // 找到方法，检查参数类型
                                                // 注：pri 私有方法**不在这里**报 —— 实测零参调用
                                                //     走不到这条分支 ✗；已改在"成员访问"处兜底
                                                //     （visit_field_access.inc → pri_check_field_access ✓）
                                                int actual_arity = ast->u.call.args.count;
                                                // ★ 前向定义时方法 AST 未变换（self 未前置）⇒
                                                //   参数个数与实参下标都要按 has_self 调整
                                                int has_self = method_ast->u.func.pcnt > 0 &&
                                                    method_ast->u.func.params &&
                                                    method_ast->u.func.params[0] &&
                                                    strcmp(method_ast->u.func.params[0], "self") == 0;
                                                int self_off = has_self ? 1 : 0;
                                                // 方法参数从第1个开始（第0个是 self）
                                                int method_param_count = method_ast->u.func.pcnt - self_off;
                                                int default_cnt = method_ast->u.func.default_count;
                                                int required_cnt = method_param_count - default_cnt;
                                                if (actual_arity < required_cnt || actual_arity > method_param_count) {
                                                    if (actual_arity < required_cnt) {
                                                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                                 "方法 '%s' 参数不足: 至少需要 %d 个, 实际 %d",
                                                                 method_name, required_cnt, actual_arity);
                                                    } else {
                                                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                                 "方法 '%s' 参数过多: 最多 %d 个, 实际 %d",
                                                                 method_name, method_param_count, actual_arity);
                                                    }
                                                } else {
                                            // 构建泛型参数替换表
                                            char** gp_names = NULL;
                                            TypeInfo** gp_types = NULL;
                                            int gp_count = 0;

                                            // ⚠ **影子**（2026-12-02 压测）：方法自己声明了同名类型形参时
                                            //   方法级优先 ⇒ 接收者这层跳过该名字（否则 struct 的 T 先被代掉）
                                            //   ⚠ 只认**方法自己声明**的（struct 注入的那份不算）。
                                            char** mtp_names = NULL;
                                            int mtp_count = 0;
                                            sem_method_own_type_params(method_ast, &mtp_names, &mtp_count);
                                            int gp_cap = receiver_type->generic_count + mtp_count;
                                            gp_names = (char**)malloc(sizeof(char*) * (gp_cap > 0 ? gp_cap : 1));
                                            gp_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * (gp_cap > 0 ? gp_cap : 1));
                                            if (receiver_type->generic_count > 0 && receiver_type->generic_args &&
                                                struct_def_ast->u.struct_def.type_params) {
                                                for (int gi = 0; gi < receiver_type->generic_count; gi++) {
                                                    const char* spn = struct_def_ast->u.struct_def.type_params[gi];
                                                    if (sem_name_in_list(spn, mtp_names, mtp_count)) continue;
                                                    gp_names[gp_count] = (char*)spn;
                                                    gp_types[gp_count] = type_copy(receiver_type->generic_args[gi]);
                                                    gp_count++;
                                                }
                                            }
                                            // 方法自己的类型形参（显式实参；未写则 any ⇒ 该位跳过）
                                            if (mtp_count > 0) {
                                                for (int gi = 0; gi < mtp_count; gi++) {
                                                    gp_names[gp_count] = mtp_names[gi];
                                                    if (ast->u.call.generic_type_args && gi < ast->u.call.generic_type_count) {
                                                        gp_types[gp_count] = type_copy(ast->u.call.generic_type_args[gi]);
                                                    } else {
                                                        gp_types[gp_count] = type_new(TYPE_ANY);
                                                    }
                                                    gp_count++;
                                                }
                                            }

                                            // ★ 2026-12-04（压测）：方法自己的类型形参**约束**
                                            //   （`func id[U: Named](U x)`）。同文件调用走这条分支
                                            //   （不经过占位符检查）⇒ 在这里补；函数侧 v57 已修，
                                            //   方法侧此前 `s.id(123)` 编译通过、运行期才炸
                                            //   「类型 object 上不存在方法 name」。
                                            semantic_check_method_type_arg_constraints(
                                                s, method_ast->u.func.type_param_constraints,
                                                mtp_names, mtp_count,
                                                method_ast->u.func.param_types, NULL, self_off,
                                                &ast->u.call.args, ast->u.call.generic_type_args,
                                                ast->u.call.generic_type_count, ast->line, ast->column);

                                            // ★ 泛型需求校验（B 第二步，2026-10-02）：该 struct 方法的体内把 T 用在了
                                            //   native 形参上 ⇒ 用**接收者的类型实参**逐条判 ✓
                                            //   背景：`Cell[T] { T value  func bad():string { return strings.to_hex(self.value) } }`
                                            //   在 `Cell[int]` 上调 bad() 会段错误（C 侧把 int 当指针）；这里拦在编译期 ✓
                                            //   ⚠ 必须用与上面**填充循环同一个条件**（type_params 非空）：
                                            //     否则 gp_names/gp_types 是 malloc 未初始化的槽位 ⇒ 读垃圾指针 ✗（实测）
                                            if (gp_count > 0 && struct_def_ast && struct_def_ast->u.struct_def.type_params) {
                                                const char* sname = struct_def_ast->u.struct_def.name
                                                                    ? struct_def_ast->u.struct_def.name
                                                                    : receiver_type->struct_name;
                                                for (int gi = 0; gi < gp_count; gi++) {
                                                    if (!gp_names[gi] || !gp_types[gi]) continue;
                                                    semantic_record_pending_req_check(s, sname, method_name,
                                                                                        gp_names[gi], gp_types[gi], ast);
                                                }
                                            }

                                            for (int i = 0; i < actual_arity; i++) {
                                                // +1 跳过 self（前向定义时 self 还没前置，偏移为 0）
                                                TypeInfo* expected_type = method_ast->u.func.param_types[i + self_off];
                                                if (!expected_type) continue;

                                                // 替换泛型参数
                                                TypeInfo* check_type = expected_type;
                                                if (gp_count > 0) {
                                                    for (int gi = 0; gi < gp_count; gi++) {
                                                        TypeInfo* sub = type_substitute(check_type, gp_names[gi], gp_types[gi]);
                                                        if (sub != check_type) {
                                                            check_type = sub;
                                                        }
                                                    }
                                                }

                                                TypeInfo* arg_type = infer_expr_type(s, ast->u.call.args.items[i]);
                                                if (arg_type && arg_type->kind != TYPE_ANY && check_type->kind != TYPE_ANY) {
                                                    // 泛型方法参数可能是 TYPE_STRUCT "T" 而非 TYPE_GENERIC_PARAM
                                                    int is_generic = 0;
                                                    if (check_type->kind == TYPE_STRUCT && check_type->struct_name &&
                                                        struct_def_ast && struct_def_ast->u.struct_def.type_params) {
                                                        for (int tp = 0; tp < struct_def_ast->u.struct_def.type_param_count; tp++) {
                                                            if (strcmp(check_type->struct_name, struct_def_ast->u.struct_def.type_params[tp]) == 0) {
                                                                is_generic = 1; break;
                                                            }
                                                        }
                                                    }
                                                    if (!is_generic && !type_is_compatible(check_type, arg_type)) {
                                                        char idx_str[16];
                                                        snprintf(idx_str, sizeof(idx_str), "%d", i + 1);
                                                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column, "%s",
                                                            format_type_error_text("%s3 第 %s4 个参数类型不匹配: 期望 %s1, 实际 %s2",
                                                                check_type, arg_type,
                                                                method_name, idx_str, NULL));
                                                    } else if (!is_generic &&
                                                               semantic_generic_to_concrete(check_type, arg_type)) {
                                                        // ★ 2026-12-04（压测）：泛型值传入具体形参（方法版）
                                                        char gsc_eb[128], gsc_ab[128];
                                                        snprintf(gsc_eb, sizeof(gsc_eb), "%s", type_to_string(check_type));
                                                        snprintf(gsc_ab, sizeof(gsc_ab), "%s", type_to_string(arg_type));
                                                        warning_add_at_fmt(WARN_GENERIC_TO_CONCRETE, ast->line, ast->column,
                                                            "%s 第 %d 个参数是具体类型 '%s'，实参类型 '%s' 含类型参数 —— "
                                                            "实例化成别的类型时会静默传入不匹配的值；请显式转换",
                                                            method_name, i + 1, gsc_eb, gsc_ab);
                                                    }
                                                }
                                                if (arg_type) type_free(arg_type);
                                                if (check_type != expected_type) type_free(check_type);
                                            }

                                            // 清理泛型参数替换表
                                            if (gp_types) {
                                                for (int gi = 0; gi < gp_count; gi++) {
                                                    type_free(gp_types[gi]);
                                                }
                                                free(gp_types);
                                                free(gp_names);
                                            }
                                        }
                                        break;
                                    }
                                }
                            } else {
                                // ---- 跨模块 struct：本文件里没有它的 AST ⇒ 回落用**方法占位符** ----
                                // 上面那支只在本编译单元的 root AST 里找 struct 声明 ⇒ 跨模块时整块
                                // 检查被跳过（实测：`pa.set("oops")` 零诊断、exit=0 还照跑打印 R=oops；
                                // 同文件同写法**会**报「set 第 1 个参数类型不匹配: 期望 int, 实际 string」）。
                                // 走**共享实现** —— visit_module.inc 里那份拷贝同样调它，不再各写一份。
                                semantic_check_method_args_from_placeholder(
                                    s, receiver_type->struct_name, method_name,
                                    &ast->u.call.args, ast->line, ast->column,
                                    receiver_type,
                                    ast->u.call.generic_type_args,
                                    ast->u.call.generic_type_count);
                            }
                        }
                        type_free(receiver_type);
                    }
                }
                break;
            }
            
            // 处理 clib 调用：lib.func(args)
            if (ast->u.call.callee && ast->u.call.callee->kind == AST_FIELD_ACCESS) {
                Ast* field_access = ast->u.call.callee;
                visit(s, field_access->u.field_access.obj);
                visit_list(s, &ast->u.call.args);

                // 检查是否是 clib 类型的方法调用
                TypeInfo* obj_type = infer_expr_type(s, field_access->u.field_access.obj);
                if (obj_type && obj_type->kind == TYPE_CLIB && obj_type->struct_name) {
                    // 查找 clib 符号以获取函数签名
                    Symbol* clib_sym = scope_resolve(s->current, obj_type->struct_name);
                    if (clib_sym && clib_sym->clib_func_count > 0) {
                        const char* func_name = field_access->u.field_access.field_name;
                        int func_found = 0;

                        for (int i = 0; i < clib_sym->clib_func_count; i++) {
                            if (strcmp(clib_sym->clib_func_names[i], func_name) == 0) {
                                func_found = 1;
                                int expected_params = clib_sym->clib_func_param_counts[i];
                                int actual_params = ast->u.call.args.count;

                                // 检查参数数量
                                if (actual_params != expected_params) {
                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                             "clib '%s' 的函数 '%s' 参数数量不匹配: 期望 %d, 实际 %d",
                                             obj_type->struct_name, func_name, expected_params, actual_params);
                                }

                                // 设置缓存类型：C 类型映射为 Leno 类型（零摩擦）
                                // i32/u32/i64/u64/i8/u8/i16/u16 → int
                                // f32/f64 → float
                                // str8/str16 → string
                                // Ptr → Ptr
                                // bool → bool
                                // void → null
                                TypeInfo* ret_type = clib_sym->clib_func_return_types[i];
                                if (!ast->cached_type) {
                                    TypeKind rk = ret_type ? ret_type->kind : TYPE_NULL;
                                    TypeKind leno_rk = c_layout_type_to_leno(rk);
                                    if (leno_rk != rk) {
                                        ast->cached_type = type_new(leno_rk);
                                    } else {
                                        switch (rk) {
                                            case TYPE_PTR:
                                                ast->cached_type = type_new(TYPE_PTR);
                                                ast->cached_type->struct_name = strdup("Ptr");
                                                break;
                                            case TYPE_PTR_GENERIC:
                                                // 保留元素类型信息，使类型安全检查生效
                                                if (ret_type->element_type) {
                                                    ast->cached_type = type_ptr_generic(type_copy(ret_type->element_type));
                                                } else {
                                                    ast->cached_type = type_new(TYPE_PTR);
                                                    ast->cached_type->struct_name = strdup("Ptr");
                                                }
                                                break;
                                            case TYPE_BOOL:
                                                ast->cached_type = type_new(TYPE_BOOL);
                                                break;
                                            case TYPE_NULL:
                                                ast->cached_type = type_new(TYPE_NULL);
                                                break;
                                            default:
                                                ast->cached_type = type_copy(ret_type);
                                                break;
                                        }
                                    }
                                }
                                break;
                            }
                        }

                        if (!func_found) {
                            // 检查是否是因为未 use 导入 clib 类型
                            Symbol* local_clib = scope_resolve(s->current, obj_type->struct_name);
                            if (!local_clib) {
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                         "clib '%s' 函数 '%s' 未找到，请添加 use 语句导入 clib 类型（如 use module.%s）",
                                         obj_type->struct_name, func_name, obj_type->struct_name);
                            } else {
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                         "clib '%s' 没有声明函数 '%s'",
                                         obj_type->struct_name, func_name);
                            }
                        }
                    }
                }
                // face 类型：查找 face 定义验证方法存在性
                if (obj_type && obj_type->kind == TYPE_FACE && obj_type->struct_name) {
                    const char* method_name = field_access->u.field_access.field_name;
                    int face_method_found = 0;
                    ObjFaceDef* fdef = face_def_find(obj_type->struct_name);
                    if (fdef) {
                        for (int fi = 0; fi < fdef->method_count; fi++) {
                            if (strcmp(fdef->methods[fi].name, method_name) == 0) {
                                face_method_found = 1;
                                break;
                            }
                        }
                    }
                    if (!face_method_found) {
                        for (int mi = 0; mi < s->imported_module_count && !face_method_found; mi++) {
                            ImportedModuleInfo* m = &s->imported_modules[mi];
                            if (m && m->sym_table) {
                                ModuleFaceSymbol* face_sym = module_symbol_table_find_face(m->sym_table, obj_type->struct_name);
                                if (face_sym) {
                                    for (int fi = 0; fi < face_sym->method_count; fi++) {
                                        if (strcmp(face_sym->methods[fi].name, method_name) == 0) {
                                            face_method_found = 1;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if (!face_method_found) {
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                 LENO_FMT_FACE_NO_METHOD,
                                 obj_type->struct_name, method_name);
                    } else {
                        // ★ 2026-12-03（压测）：face 方法少传/多传实参 —— face 不支持默认值
                        //   ⇒ param_count 就是必填数（缺参会把接收者当返回值，静默错值）。
                        semantic_check_face_method_args(s, obj_type->struct_name, method_name,
                                                        &ast->u.call.args, ast->line, ast->column,
                                                        obj_type);
                    }
                }
                // ★ 2026-12-02（压测发现）：**链式方法调用**（接收者是表达式，如
                //   `makeUtil().take(x)`）此前**实参完全不检查** —— 这条分支只处理 clib / face
                //   存在性，script struct 的实参一个都不比 ⇒ 编译全绿、运行期才炸。
                //   （接收者是变量时走的是 AST_MODULE_CALL 那条，已查；同文件/跨模块都靠这里补。）
                if (obj_type && obj_type->kind == TYPE_STRUCT && obj_type->struct_name) {
                    semantic_check_method_args_from_placeholder(
                        s, obj_type->struct_name, field_access->u.field_access.field_name,
                        &ast->u.call.args, ast->line, ast->column, obj_type,
                        ast->u.call.generic_type_args, ast->u.call.generic_type_count);
                }
                if (obj_type) type_free(obj_type);
                break;
            }

            if (ast->u.call.callee && ast->u.call.callee->kind == AST_VAR) {
                func_name = ast->u.call.callee->u.var.name;
                // 标记被调用函数是否为 async（供代码生成使用）
                ast->u.call.callee_is_async = 0;
                Ast* callee_def = func_table_find(&s->func_table, func_name);
                if (callee_def && callee_def->kind == AST_FUNC_DEF && callee_def->u.func.is_async) {
                    ast->u.call.callee_is_async = 1;
                }
                // 编译器检测：_console(false) → 标记使用无控制台 GUI 模式
                // 语义分析阶段遍历 AST，自动设置全局标志，供 --pack 打包时使用
                if (strcmp(func_name, "_console") == 0 && ast->u.call.args.count > 0) {
                    Ast* arg0 = ast->u.call.args.items[0];
                    if (arg0->kind == AST_BOOL && !arg0->u.boolean) {
                        g_use_gui_vm = 1;
                    } else if (arg0->kind == AST_NUM && arg0->u.num.value == 0) {
                        g_use_gui_vm = 1;
                    }
                }
                // 使用resolve_variable_with_upvalue处理函数调用，支持闭包
                sym = resolve_variable_with_upvalue(s, func_name, &ast->u.call.callee->u.var.ref);
                if (!sym) {
                    // 函数未定义，检查是否是 struct 类型
                    Symbol* struct_sym = scope_resolve(s->current, func_name);
                    if (struct_sym && struct_sym->type && struct_sym->type->kind == TYPE_STRUCT) {
                        // 是 struct 类型，提示使用 new 关键字
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                "struct '%s' 需要使用 new 关键字实例化，例如: new %s()",
                                func_name, func_name);
                    } else {
                        error_add_at_fmt(ERR_UNDEFINED_FUNC, ast->line, ast->column,
                                "未定义的函数: %s%s", func_name,
                                 get_undefined_func_hint(s, func_name));
                    }
                } else {
                    ast->u.call.callee->u.var.ref.type_kind = sym->type ? sym->type->kind : TYPE_ANY;

                    // 检查是否是 use 导入的函数别名，转换为模块调用
                    if (sym->kind == SYM_FUNC_ALIAS) {
                        // 将 AST_CALL 转换为 AST_MODULE_CALL
                        // funcName(args) -> module.funcName(args)
                        char* mod_name = sym->alias_module_name;
                        char* fn_name = sym->alias_func_name;
                        AstList args = ast->u.call.args;

                        // 释放原来的 callee
                        ast_free(ast->u.call.callee);

                        // 转换为 AST_MODULE_CALL
                        ast->kind = AST_MODULE_CALL;
                        ast->u.module_call.module_name = strdup(mod_name);
                        ast->u.module_call.method_name = strdup(fn_name);
                        ast->u.module_call.args = args;
                        ast->u.module_call.generic_type_args = NULL;
                        ast->u.module_call.generic_type_count = 0;
                        memset(&ast->u.module_call.lib_ref, 0, sizeof(SymRef));

                        // 重新访问转换后的 AST_MODULE_CALL
                        visit(s, ast);
                        return;
                    }

                    // 检查是否是 struct 类型调用（未使用 new 关键字）
                    // ★ 2026-10-11：**文案修准**（原先把**变量名**当类型名用 ✗）
                    //   实测（用例 `test_diag_static_errors.leno` 的 ec1 ✓）：
                    //     `var i = new Info(x = 1)` 之后写 `i()` ⇒ 原先报「例如: new i()」✗
                    //     —— `i` 是**变量名** ✗，照着改得到 `new i()` 这种编译不过的写法 ✓
                    //     ⇒ 把"建议"变成了**第二个坑** ✗（这条在用例注释里登记很久了 ✓）。
                    //   ⇒ 现在分两句说清：① `i` 是**实例**、不能当函数调 ✓；
                    //     ② 想实例化该类型写 `new 类型名()` ✓、想调方法写 `实例.方法()` ✓。
                    if (sym->type && sym->type->kind == TYPE_STRUCT) {
                        const char* tname = sym->type->struct_name ? sym->type->struct_name
                                                                  : func_name;
                        // ⚠ 必须**按符号种类**分两句说 ✗ —— 我第一版只看"类型是 struct"就一律
                        //   说成"实例" ✓ ⇒ 实测把 `Info()`（**类型名**当函数调 ✓）也误标成
                        //   "`Info` 是 struct 实例" ✗（旧文案在那里本来是对的 ✓ 我改坏了 ✓）。
                        //   判据：脚本 struct 的**类型符号** kind = SYM_STRUCT ✓（A 组那一轮探针
                        //   实测过 ✓ 与"类型名当接收者"那条用同一判据 ✓）；变量/局部量则不是 ✓。
                        if (sym->kind == SYM_STRUCT) {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                     "`%s` 是 struct **类型名**，不能当函数调用 ✗ —— "
                                     "实例化请写 `new %s()` ✓",
                                     func_name, tname);
                        } else {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                     "`%s` 是 struct **实例**（类型 '%s'），不能当函数调用 ✗ —— "
                                     "想实例化该类型请写 `new %s()` ✓；想调它的方法请写 `%s.方法名(...)` ✓",
                                     func_name, tname, tname, func_name);
                        }
                    }
                }
            } else {
                visit(s, ast->u.call.callee);
            }
            visit_list(s, &ast->u.call.args);
            
            // 检查 native 函数的参数数量
            if (sym && sym->kind == SYM_NATIVE) {
                int count;
                const NativeFunctionMeta* builtins = native_get_all_functions(&count);
                for (int i = 0; i < count; i++) {
                    if (strcmp(builtins[i].name, func_name) == 0) {
                        int actual_arity = ast->u.call.args.count;
                        // arity >= 0: 固定参数数量
                        if (builtins[i].arity >= 0 && actual_arity != builtins[i].arity) {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                     "%s 参数数量不匹配: 期望 %d, 实际 %d",
                                     func_name, builtins[i].arity, actual_arity);
                        }
                        // arity < 0: 可变参数，检查是否少于 min_arity
                        else if (builtins[i].arity < 0 && builtins[i].min_arity >= 0 && actual_arity < builtins[i].min_arity) {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                     "%s 参数过少: 最少 %d 个, 实际 %d",
                                     func_name, builtins[i].min_arity, actual_arity);
                        }
                        // arity < 0: 可变参数，检查是否超过 max_arity
                        else if (builtins[i].arity < 0 && builtins[i].max_arity >= 0 && actual_arity > builtins[i].max_arity) {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                     "%s 参数过多: 最多 %d 个, 实际 %d",
                                     func_name, builtins[i].max_arity, actual_arity);
                        }
                        else if (actual_arity > 0) {
                            // ★ 2026-11-27：`_freeze(x)` 的实参类型**编译期**拒（Ptr/cstruct/Channel…）
                            //   放在 arity 校验通过之后：先保证实参个数对，再判类型，报错不级联。
                            if (strcmp(func_name, "_freeze") == 0) {
                                semantic_check_freeze_arg_type(
                                    s, infer_expr_type(s, ast->u.call.args.items[0]),
                                    ast->line, ast->column);
                            }
                            // 参数数量已在上面的分支校验过（定长 = 相等；可变参数 = 在 min/max 之间）
                            // ⚠ v3.2.8：条件由 `arity >= 0 && actual_arity == arity` 放宽为 `actual_arity > 0`
                            //   —— **可变参数**的内置函数此前**整段不做参数类型检查**（`input(123)` 也能编过）。
                            //   与模块方法通道（v3.2.7，实例二十三）对齐：声明了就查，没声明就跳过。
                            for (int j = 0; j < actual_arity; j++) {
                                // 有效条目数：定长 = arity；可变参数 = 0（未声明）或 MAX（已显式声明）
                                if (j >= builtins[i].param_type_count) break;
                                TypeKind expected_param_type = builtins[i].param_types[j];
                                // 如果参数类型不是 TYPE_ANY，则进行类型检查
                                if (expected_param_type != TYPE_ANY) {
                                    Ast* arg = ast->u.call.args.items[j];
                                    TypeInfo* arg_type = infer_expr_type(s, arg);
                                    // ⚠ v3.2.8：**删掉 `arg_type->kind != TYPE_ANY` 豁免** ——
                                    //   这是**全局内置函数**这条通道（第三条 native 通道；
                                    //   模块方法 / 实例方法两条已在 v3.2.7 收口）。
                                    //   同一条理由：静态 any 的值到运行期可能是 null/int/...，
                                    //   而 native 侧普遍无校验强转 ⇒ 实测 `sleep(_env("X"))`
                                    //   此前编译期直接放行。
                                    if (arg_type) {
                                        // ★ 2026-11-15：**null 字面量** → 具体类型形参 ⇒ 拦
                                        //   （与模块/实例通道同口径；null 与谁都 type_is_compatible，
                                        //    不单独拦就会一路放行到 native 的无校验强转 ⇒ 崩）
                                        if (arg_type->kind == TYPE_NULL &&
                                            expected_param_type != TYPE_NULL && expected_param_type != TYPE_UNKNOWN) {
                                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                     "类型错误: 函数 '%s' 的参数 %d 期望 '%s'，但不能传 null"
                                                     "（native 侧不做 null 校验，会崩）—— 请先判空或给默认值",
                                                     func_name, j + 1, type_kind_to_string(expected_param_type));
                                        } else if (arg_type->kind != expected_param_type) {
                                            // ★ 2026-10-12：同 visit_module.inc 那处 —— 收掉手抄的兼容小表，
                                            //   改为交给 type_is_compatible（口径唯一 ✓）。原来那份漏了枚举 ⇒
                                            //   本通道（全局内置函数）会报「期望 'int'，但传入 'int'」这种
                                            //   自相矛盾的假报错 ✗（实测 `abs(枚举变量)` 一类）
                                            TypeInfo expected_ti;
                                            memset(&expected_ti, 0, sizeof(expected_ti));
                                            expected_ti.kind = expected_param_type;
                                            if (!type_is_compatible(&expected_ti, arg_type)) {
                                                const char* hint = get_type_conversion_hint(expected_param_type, arg_type->kind);
                                                if (hint) {
                                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                             "类型错误: 函数 '%s' 的参数 %d 期望 '%s'，但传入 '%s'\n%s",
                                                             func_name, j + 1, type_kind_to_string(expected_param_type), type_to_string(arg_type), hint);
                                                } else {
                                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                             "类型错误: 函数 '%s' 的参数 %d 期望 '%s'，但传入 '%s'",
                                                             func_name, j + 1, type_kind_to_string(expected_param_type), type_to_string(arg_type));
                                                }
                                            }
                                        }
                                    }
                                    if (arg_type) type_free(arg_type);
                                }
                            }
                        }
                        break;
                    }
                }
            }
            
            // ★★ 2026-10-10 新增：`printf` 名字骗人（WARN_PRINTF_NO_FORMAT）✓
            //   见 semantic_type_utils.c 的 semantic_check_printf_style（两条通道共用 ✓）。
            //   ⚠ 判据必须**点名 printf** ✗：第一版只判"是原生函数 + 首参含 % 的字面量"
            //     ⇒ 实测把 `print("%d", 3)` 与 `format("…%d…", 3)` **也报了** ✗
            //     —— 而 `format` 正是**真格式化**函数（strings.c 的全局 `format` ✓），
            //     报它等于把正确答案骂一遍 ✗（这就是"新检查必须逐条查真实代码库误报"那条教训 ✓）。
            //   用户自定义同名 `func printf` 时 sym 不是 SYM_NATIVE ⇒ 天然不报 ✓
            if (sym && sym->kind == SYM_NATIVE && func_name && strcmp(func_name, "printf") == 0) {
                semantic_check_printf_style(func_name, &ast->u.call.args, ast->line, ast->column);
            }

            // 检查用户定义函数的参数类型
            // ★ 2026-12-04（压测）：`SYM_MODULE` 也要算 —— **export func** 的符号在预扫描里
            //   按模块级定义（SYM_MODULE），此前这里只认 SYM_GLOBAL_FUNC / SYM_LOCAL ⇒
            //   `export func ident[T](T x): T` 的同文件调用整段跳过：显式 `[int]` 不代入、
            //   形参/返回检查全失效（`int n = ident[int]("s")` 只落一条泛型警告，返回静态类型
            //   还停在 `T`，连带标准库 LenoResult 的 `return err[int](…)` 也多出假警告）。
            if (sym && (sym->kind == SYM_GLOBAL_FUNC || sym->kind == SYM_LOCAL ||
                        sym->kind == SYM_MODULE)) {
                // 在函数表中查找函数定义（O(1) 哈希表查找）
                Ast* func_def = func_table_find(&s->func_table, func_name);
                
                if (func_def && func_def->kind == AST_FUNC_DEF) {
                    // ★ 2026-11-06：泛型实参**个数**此前不校验 ✗
                    //   `id[int, string](…)` 对 `func id[T]` 会静默只取第一个实参；
                    //   非泛型函数写 `f[int](…)` 则整段类型参数被无声忽略 ⇒ 都补上明确诊断。
                    {
                        int declared_tp = func_def->u.func.type_param_count;
                        int given_tp = ast->u.call.generic_type_count;
                        if (given_tp > 0 && declared_tp == 0) {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                             "函数 '%s' 不是泛型函数，不能写类型参数",
                                             func_name ? func_name : "?");
                        } else if (given_tp > 0 && declared_tp > 0 && given_tp != declared_tp) {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                             "泛型函数 '%s' 需要 %d 个类型参数，实际写了 %d 个",
                                             func_name ? func_name : "?", declared_tp, given_tp);
                        }
                    }
                    // 泛型类型参数推断
                    int is_generic = (func_def->u.func.type_param_count > 0);
                    char** inferred_names = NULL;
                    TypeInfo** inferred_types = NULL;
                    
                    if (is_generic) {
                        inferred_names = (char**)malloc(sizeof(char*) * func_def->u.func.type_param_count);
                        inferred_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * func_def->u.func.type_param_count);
                        
                        // 从实参中推断类型参数
                        for (int i = 0; i < func_def->u.func.type_param_count; i++) {
                            // ⚠ 必须 strdup：这个数组最终会挂到 AST_CALL 上并由 ast_free 释放，
                                //   直接借用 func_def->u.func.type_params[i] 会与 FUNC_DEF 的释放重复 ✗
                            inferred_names[i] = func_def->u.func.type_params[i]
                                                    ? strdup(func_def->u.func.type_params[i]) : NULL;
                            inferred_types[i] = NULL;
                        }
                        
                        // 如果调用时显式提供了泛型类型参数（如 identity[int](42)），优先使用
                        if (ast->u.call.generic_type_count > 0 && ast->u.call.generic_type_args) {
                            for (int i = 0; i < func_def->u.func.type_param_count && i < ast->u.call.generic_type_count; i++) {
                                inferred_types[i] = type_copy(ast->u.call.generic_type_args[i]);
                            }
                        } else {
                            // 从实参推断类型参数
                            for (int i = 0; i < ast->u.call.args.count && i < func_def->u.func.pcnt; i++) {
                                TypeInfo* param_type = func_def->u.func.param_types[i];
                                TypeInfo* arg_type = infer_expr_type(s, ast->u.call.args.items[i]);
                                if (param_type && arg_type) {
                                    infer_generic_bindings(param_type, arg_type, inferred_names, inferred_types, func_def->u.func.type_param_count);
                                }
                                // 绑定内部是 type_copy 进 inferred_types ⇒ 本副本用完即释放
                                if (arg_type) type_free(arg_type);
                            }
                        }
                        
                        // 为未推断的类型参数填默认 any
                        for (int i = 0; i < func_def->u.func.type_param_count; i++) {
                            if (!inferred_types[i]) {
                                inferred_types[i] = type_new(TYPE_ANY);
                            }
                        }
                        
                        // 编译期约束校验：检查推断出的类型是否满足 T: Face 约束
                        if (func_def->u.func.type_param_constraints) {
                            for (int i = 0; i < func_def->u.func.type_param_count; i++) {
                                const char* constraint = func_def->u.func.type_param_constraints[i];
                                if (!constraint) continue;  // 无约束
                                TypeInfo* inferred = inferred_types[i];
                                if (!inferred || inferred->kind == TYPE_ANY) continue;  // 无法推断，跳过
                                
                                // ★ 2026-10-03：约束写成**具体类型名**（`[T: string]`）⇒ 直接比 kind ✓
                                //   （比 face 那条更早、更明确；不匹配就是实打实的约束违反 ✗）
                                //   `int` 约束接受 bigint —— 与 type_kind_to_string 的"对外统一为 int"一致 ✓
                                TypeKind ck = semantic_constraint_builtin_kind(constraint);
                                if (ck != TYPE_UNKNOWN) {
                                    int ok_ck = (inferred->kind == ck) ||
                                                (ck == TYPE_INT && inferred->kind == TYPE_BIGINT);
                                    if (!ok_ck) {
                                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                            "类型 '%s' 不满足约束 '%s'（该泛型参数被约束为具体类型）",
                                            type_kind_to_string(inferred->kind), constraint);
                                    }
                                    continue;   // 具体类型约束已判完，不再走 face 那条 ✓
                                }

                                // 只有 struct 类型需要检查 impl
                                // ★ 2026-11-07：**非 struct 实参**（int / string / …）此前整段跳过 ⇒
                                //   `useIt(42)`（T 约束为 face）静默通过，运行期才报「类型 object 上
                                //   不存在方法 'cmp'」✗。约束是已知 face 时，非 struct 一律不满足 ✓
                                if (inferred->kind == TYPE_FACE ||
                                    inferred->kind == TYPE_GENERIC_PARAM) {
                                    continue;   // face 值 / 未定类型：交给运行期派发
                                }
                                ObjFaceDef* fdef = face_def_find(constraint);
                                if (fdef && (inferred->kind != TYPE_STRUCT ||
                                             !inferred->struct_name)) {
                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                        "类型 '%s' 不满足约束 '%s': 需要实现 face '%s'",
                                        type_kind_to_string(inferred->kind),
                                        constraint, constraint);
                                    continue;
                                }
                                if (inferred->kind == TYPE_STRUCT && inferred->struct_name) {
                                    ObjStructDef* sdef = struct_def_find(inferred->struct_name);
                                    if (sdef && fdef && !struct_implements_face(sdef, fdef)) {
                                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                            "类型 '%s' 不满足约束 '%s': 需要实现 face '%s'",
                                            inferred->struct_name, constraint, constraint);
                                    }
                                }
                            }
                        }
                        
                        // ★ 泛型需求校验（B 方案，2026-10-02）：函数体内把 T 用在了 native 的**具体类型形参**上
                        //   ⇒ 用这里**推断出的类型实参**逐条判（定义处判不了：T 未知）✓
                        //   背景实测：`func hexit[T](T x){ return strings.to_hex(x) }` + `hexit(42)`
                        //   以前编译通过、运行期 exit=0xC0000005（C 侧把 int 的位型当指针解引用 ✗）
                        //   ⚠ 本轮补（2026-10-03）：若某参数这里**推不出来**（"调用在前、定义在后" ⇒ 定义
                        //     还没解析完，推断退化成 any ✗）⇒ 登记"收尾重新推断"，否则该形态会漏过 ✗
                        int need_re_infer = 0;
                        for (int i = 0; i < func_def->u.func.type_param_count; i++) {
                            if (!inferred_names[i]) continue;
                            if (inferred_types[i] && inferred_types[i]->kind != TYPE_ANY) {
                                semantic_record_pending_req_check(s, NULL, func_name, inferred_names[i],
                                                                  inferred_types[i], ast);
                            } else {
                                need_re_infer = 1;
                            }
                        }
                        if (need_re_infer) {
                            semantic_record_pending_generic_call(s, func_name, ast);
                        }

                        // 存储特化信息（parser 可能已给过一份显式实参 ⇒ 先释放旧副本）
                        if (ast->u.call.generic_type_args) {
                            for (int i = 0; i < ast->u.call.generic_type_count; i++) {
                                if (ast->u.call.generic_type_args[i])
                                    type_free(ast->u.call.generic_type_args[i]);
                            }
                            free(ast->u.call.generic_type_args);
                        }
                        if (ast->u.call.generic_type_names) {
                            for (int i = 0; i < ast->u.call.generic_type_count; i++) {
                                free(ast->u.call.generic_type_names[i]);
                            }
                            free(ast->u.call.generic_type_names);
                        }
                        ast->u.call.generic_type_names = inferred_names;
                        ast->u.call.generic_type_args = inferred_types;
                        ast->u.call.generic_type_count = func_def->u.func.type_param_count;
                    }
                    
                    // 注解 @optkeys（2026-10-31）：**同模块 / 跨模块**的选项键检查
                    //   放在这里：`func_def` 已经解析到被调函数（跨模块也一样，否则下面报不出
                    //   "参数数量不足"）⇒ 直接读它 AST 上的注解，不依赖符号表、不怕 AST 被改写 ✓
                    //   只查字面量 Dict、只警告不中断；非字面量一律放行（宁漏勿误报 ✓）
                    annos_check_call_def(ast, func_def, s);

                    // ★ 2026-11-25：**返回类型**里的别名同样要展开 —— 否则调用结果被推断成
                    //   别名名（`BoxAlias[int]`），与 `new BoxAlias[int]()` 得到的真身（`Box[int]`）
                    //   对不上，赋值/再传参又是一串假错误。（幂等，写回 AST）
                    if (func_def->u.func.return_type &&
                        func_def->u.func.return_type->kind == TYPE_STRUCT &&
                        func_def->u.func.return_type->struct_name) {
                        resolve_alias_in_type(s, &func_def->u.func.return_type, ast->line);
                    }

                    int expected_cnt = func_def->u.func.pcnt;
                    int actual_cnt = ast->u.call.args.count;
                    int default_cnt = func_def->u.func.default_count;
                    int required_cnt = expected_cnt - default_cnt;  // 必选参数数量
                    
                    // 检查参数数量（支持默认参数）
                    if (actual_cnt < required_cnt || actual_cnt > expected_cnt) {
                        if (actual_cnt < required_cnt) {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                     "%s 参数数量不足: 至少需要 %d 个参数，实际传入 %d 个",
                                     func_name, required_cnt, actual_cnt);
                        } else {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                     "%s 参数数量过多: 最多接受 %d 个参数，实际传入 %d 个",
                                     func_name, expected_cnt, actual_cnt);
                        }
                    } else {
                        // 检查每个提供的参数的类型
                        for (int i = 0; i < actual_cnt; i++) {
                            TypeInfo* expected_type = func_def->u.func.param_types[i];
                            if (!expected_type || expected_type->kind == TYPE_INFER) continue; // 类型推断模式，跳过检查

                            // ★ 2026-11-25：形参类型若是**别名**，这里可能还没展开 ——
                            //   前置的类型预归一化（semantic.c 的 in_type_prepass）跑在 AST_USE **之前**，
                            //   而"被调函数定义在后面、调用点在前"时，callee 自己的 visit_func_impl
                            //   也还没轮到 ⇒ 期望类型停在别名名（`BoxAlias[int]`），实参却已被
                            //   `new` 展开成真身（`Box[int]`）⇒ 假报「参数类型不匹配」✗
                            //   （实测：`use m.BoxAlias` 之后 `f(new BoxAlias[int]())`）。
                            //   就地展开（幂等；结果写回 AST ⇒ 后续调用点不再重复干活）。
                            if (expected_type->kind == TYPE_STRUCT && expected_type->struct_name) {
                                resolve_alias_in_type(s, &func_def->u.func.param_types[i], ast->line);
                                expected_type = func_def->u.func.param_types[i];
                                if (!expected_type) continue;
                            }

                            // ★ 2026-11-18（F2·L1）：`f(null)` 而形参非可空且非句柄 ⇒ 警告
                            //   （放在类型兼容检查**之前**：兼容检查认为 null 对引用类型合法，
                            //     所以我们这条是"语义提醒"，不改变它的结论 ✓）
                            if (func_def->u.func.params && func_def->u.func.pcnt > i) {
                                check_null_literal(ast->u.call.args.items[i], expected_type,
                                                  "形参", func_def->u.func.params[i]);
                                // ★ 2026-11-18（F2·L2）：`f(q)`（q 可空、形参非可空）⇒ 警告
                                //   ⚠ 该警告当前**默认关闭**（见 warn_nullable_flow 的说明）：
                                //     规则本身验过，但打开后在某些 GUI 文件上编译期崩溃，根因未定位
                                warn_nullable_flow(s, ast->u.call.args.items[i], expected_type,
                                                   "形参", func_def->u.func.params[i]);                            }

                            // 泛型函数：用推断的类型替换泛型参数
                            TypeInfo* check_type = expected_type;
                            if (is_generic && inferred_types) {
                                check_type = expected_type;
                                for (int p = 0; p < func_def->u.func.type_param_count; p++) {
                                    TypeInfo* sub = type_substitute(check_type, func_def->u.func.type_params[p], inferred_types[p]);
                                    if (sub != check_type) {
                                        // 上一轮替换出的临时副本先释放，避免逐层替换泄漏
                                        if (check_type != expected_type) type_free(check_type);
                                        check_type = sub;  // 使用替换后的类型
                                    }
                                }
                            }

                            TypeInfo* arg_type = infer_expr_type(s, ast->u.call.args.items[i]);
                            if (arg_type) {
                                // 使用类型兼容性检查
                                if (!type_is_compatible(check_type, arg_type)) {
                                    char idx_str[16];
                                    snprintf(idx_str, sizeof(idx_str), "%d", i + 1);
                                    // 如果是 struct 未实现 face，追加提示（做成尾串 ⇒ 不必先拼整条消息 ✓）
                                    char face_hint[512];
                                    face_hint[0] = '\0';
                                    if (check_type->kind == TYPE_FACE && arg_type->kind == TYPE_STRUCT
                                        && check_type->struct_name && arg_type->struct_name) {
                                        // ★ 2026-12-04（压测发现）：先分辨"没实现"与"实现了但**类型实参**不一致"
                                        //   （后者提示"请添加 impl"会让人加重复 impl ⇒ 再报重复定义 ✗）
                                        ObjFaceDef* afdef = face_def_find(check_type->struct_name);
                                        ObjStructDef* asdef = struct_def_find(arg_type->struct_name);
                                        if (afdef && asdef && struct_implements_face(asdef, afdef)) {
                                            snprintf(face_hint, sizeof(face_hint),
                                                " (struct '%s' 实现了 face '%s'，但**类型实参**不一致 —— "
                                                "检查它的 `impl` 声明，或把这里改成一致的实参)",
                                                arg_type->struct_name, check_type->struct_name);
                                        } else {
                                            snprintf(face_hint, sizeof(face_hint), " (struct '%s' 未实现 face '%s'，请添加 impl: struct %s impl %s { ... })",
                                                arg_type->struct_name, check_type->struct_name,
                                                arg_type->struct_name, check_type->struct_name);
                                        }
                                    }
                                    // ★ 2026-10-24（round5 的 N3/Q6）：**函数类型参数**不匹配时的定向提示。
                                    //   实测三条都让人无从下手：`func(int)` 与 `func(int):int` 永不相等；
                                    //   `func f` 形参等价于 `func()`；而"闭包来自某个没写返回类型的工厂"
                                    //   会让实参推成 any（看上去像"类型丢了"）。这里把两个真因说清楚 ✓
                                    else if (check_type->kind == TYPE_FUNCTION) {
                                        if (arg_type->kind == TYPE_ANY) {
                                            snprintf(face_hint, sizeof(face_hint),
                                                "（实参类型是 any —— 若它来自某个函数的返回值，那个函数没写返回签名就一律是 any，"
                                                "请给它补 `: func(int):int` 这类完整签名）");
                                        } else if (arg_type->kind == TYPE_FUNCTION) {
                                            snprintf(face_hint, sizeof(face_hint),
                                                "（函数类型按**完整签名**比较：`func(int)` 与 `func(int):int` 是两个不同类型 —— "
                                                "箭头右边的返回类型也要写全）");
                                        }
                                    }
                                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "%s%s",
                                        format_type_error_text("%s3 第 %s4 个参数类型不匹配: 期望 %s1, 实际 %s2",
                                            check_type, arg_type, func_name, idx_str, NULL),
                                        face_hint);
                                } else if (semantic_generic_to_concrete(check_type, arg_type)) {
                                    // ★ 2026-12-04（压测）：泛型值（T）传进**具体类型形参** ——
                                    //   `func f[T](T x) { take(x) }`（take(int)）在 `f("a")` 下
                                    //   运行期真的把 string 交给 int 形参（静默错值）。
                                    char gsc_eb[128], gsc_ab[128];
                                    snprintf(gsc_eb, sizeof(gsc_eb), "%s", type_to_string(check_type));
                                    snprintf(gsc_ab, sizeof(gsc_ab), "%s", type_to_string(arg_type));
                                    warning_add_at_fmt(WARN_GENERIC_TO_CONCRETE, ast->line, ast->column,
                                        "%s 第 %d 个参数是具体类型 '%s'，实参类型 '%s' 含类型参数 —— "
                                        "实例化成别的类型时会静默传入不匹配的值；请显式转换，"
                                        "或把被调函数的形参改成类型参数本身",
                                        func_name ? func_name : "?", i + 1, gsc_eb, gsc_ab);
                                }
                            }
                            if (arg_type) type_free(arg_type);
                            // 清理泛型替换产生的临时类型
                            if (check_type != expected_type) type_free(check_type);
                        }
                    }
                }
            }
            
            {
                TypeInfo* t = infer_expr_type(s, ast);
                if (t) type_free(t);
            }
            break;
        }

            case AST_INDEX: {
            // ★ 2026-11-28：裸限定名 `m.Msg.text`（载荷 enum 成员**漏写括号**）不能当值用。
            //   形状：INDEX(obj=MODULE_ACCESS(m, Msg), "text")。本地 `Msg.text` 已有同口径拦截至
            //   visit_module.inc 的 MODULE_ACCESS 分支；限定名走的是 INDEX，此前漏网 ⇒ 编译通过、
            //   运行期才崩（实测）。这里补上，给出与本地一致的指引。
            if (ast->u.index.obj && ast->u.index.obj->kind == AST_MODULE_ACCESS &&
                ast->u.index.index && ast->u.index.index->kind == AST_STRING) {
                Ast* _ma = ast->u.index.obj;
                const char* _alias = _ma->u.module_access.module_name;
                const char* _ename = _ma->u.module_access.member_name;
                const char* _mn = ast->u.index.index->u.string.value;
                ImportedModuleInfo* _mi = find_imported_module(s, _alias);
                if (_mi && _mi->sym_table && _ename && _mn) {
                    ModuleEnumSymbol* _es = module_symbol_table_find_enum(_mi->sym_table, _ename);
                    // 只处理**已导出**的带载荷 enum：非导出的交给后续访问报「没有 export」
                    if (_es && _es->is_exported && module_symbol_table_enum_is_payload(_es)) {
                        int _k = -1;
                        for (int _i = 0; _i < _es->member_count; _i++) {
                            if (_es->member_names[_i] && strcmp(_es->member_names[_i], _mn) == 0) {
                                _k = _i;
                                break;
                            }
                        }
                        if (_k >= 0) {
                            int _np = _es->member_param_counts ? _es->member_param_counts[_k] : 0;
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                "带载荷 enum '%s' 的成员 '%s' 需要 %d 个参数 —— 不能单独当值用："
                                "构造请写 `%s.%s.%s(实参…)`；匹配请写 `case %s.%s.%s(绑定变量…)`",
                                _ename, _mn, _np, _alias, _ename, _mn, _alias, _ename, _mn);
                        } else {
                            error_add_at_fmt(ERR_UNDEFINED_VAR, ast->line, ast->column,
                                "带载荷 enum '%s' 里没有成员 '%s'", _ename, _mn);
                        }
                        if (ast->cached_type) type_free(ast->cached_type);
                        ast->cached_type = type_new(TYPE_POISON);
                        break;
                    }
                }
            }
            visit(s, ast->u.index.obj);
            visit(s, ast->u.index.index);

            // 编译时检查数组索引类型
            TypeInfo* obj_type = infer_expr_type(s, ast->u.index.obj);

            // ★ 2026-10-24：**字典键类型**检查
            //   原来只有值检查（「字典值类型不匹配」），键完全不查 ⇒
            //   `Dict[string, int] d = {}; d[123] = 5` 静默通过，数据里混进 int 键。
            //   挂在这里而不是 AST_INDEX_ASSIGN：普通赋值 `d[k] = v` 在 parser 里是
            //   `AST_ASSIGN(target = AST_INDEX)`，只有复合赋值才走 AST_INDEX_ASSIGN
            //   （那一路也补了同样的检查，两处都覆盖）。
            //   判据与值同口径：键类型未指定(any) ⇒ 不检查；int -> float 隐式放行。
            if (obj_type && obj_type->kind == TYPE_DICT && obj_type->key_type &&
                obj_type->key_type->kind != TYPE_ANY) {
                TypeInfo* key_t = infer_expr_type(s, ast->u.index.index);
                if (key_t && key_t->kind != TYPE_ANY && key_t->kind != TYPE_UNKNOWN) {
                    // ★ 2026-11-15：enum 归一成 int 再比（同 AST_INDEX_ASSIGN 那条，见上面的说明）
                    TypeKind want_k = obj_type->key_type->kind;
                    TypeKind got_k = key_t->kind;
                    if (want_k == TYPE_ENUM) want_k = TYPE_INT;
                    if (got_k == TYPE_ENUM) got_k = TYPE_INT;
                    int allowed = (want_k == TYPE_FLOAT && got_k == TYPE_INT);
                    if (!allowed && got_k != want_k) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                            "字典键类型不匹配: 期望 '%s'，实际 '%s'",
                            type_kind_to_string(obj_type->key_type->kind),
                            type_kind_to_string(key_t->kind));
                    }
                }
                if (key_t) type_free(key_t);
            }

            // face 类型限制：obj["field"] 中 obj 是 face 类型时，只能访问 face 定义的方法
            if (obj_type && obj_type->kind == TYPE_FACE && obj_type->struct_name &&
                ast->u.index.index->kind == AST_STRING) {
                const char* field_name = ast->u.index.index->u.string.value;
                ObjFaceDef* fdef = face_def_find(obj_type->struct_name);
                if (fdef && fdef->method_count > 0) {
                    int is_face_method = 0;
                    for (int i = 0; i < fdef->method_count; i++) {
                        if (strcmp(fdef->methods[i].name, field_name) == 0) {
                            is_face_method = 1;
                            break;
                        }
                    }
                    if (!is_face_method) {
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                 "face '%s' 没有字段或方法 '%s'（使用 'as' 转型访问底层 struct）",
                                 obj_type->struct_name, field_name);
                    }
                }
            }

            // 检查 enum 成员是否存在（跨模块 Module.EnumName.member 访问）
            if (obj_type && obj_type->kind == TYPE_ENUM && obj_type->struct_name &&
                ast->u.index.index->kind == AST_STRING) {
                const char* member_name = ast->u.index.index->u.string.value;
                int found = 0;
                for (int mi = 0; mi < s->imported_module_count && !found; mi++) {
                    ImportedModuleInfo* mod = &s->imported_modules[mi];
                    if (mod->sym_table) {
                        ModuleEnumSymbol* es = module_symbol_table_find_enum(mod->sym_table, obj_type->struct_name);
                        if (es) {
                            for (int ei = 0; ei < es->member_count; ei++) {
                                if (strcmp(es->member_names[ei], member_name) == 0) {
                                    found = 1;
                                    break;
                                }
                            }
                        }
                    }
                }
                if (!found) {
                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                     "enum '%s' 没有成员 '%s'", obj_type->struct_name, member_name);
                }
            }

            // ★ 2026-11-11（压测缺口）：**cstruct 字段名的编译期校验（AST_INDEX 这条路）**
            //   `a[0].nope`（索引 + 字段名）原先**没有任何字段存在性检查** —— 那项检查只写在
            //   AST_FIELD_ACCESS 那条（visit_field_access.inc 的 cstruct 分支）。
            //   实测：`var q = a[0].nope` 与 `a[0].nope = 1.0` 都**编译期静默通过**，
            //   运行期才报「cstruct 不存在字段 'nope'」—— 而字段名是字面量、接收者类型已知，
            //   编译期完全可判。
            //   判据（宁漏勿误报）：
            //     ① 接收者静态类型确知是 cstruct 且有类型名（推断不出就跳过）
            //     ② 下标是**字符串字面量**（`v[k]` 动态键不查）
            //     ③ 该名字**不是** cstruct 内置方法 —— `a[0].free()` 的 callee 也是 AST_INDEX，
            //        方法名同样解析不出字段索引，照字段报错就是误报（examples 里满地都是）
            if (obj_type && obj_type->kind == TYPE_CSTRUCT && obj_type->struct_name &&
                ast->u.index.index && ast->u.index.index->kind == AST_STRING &&
                ast->u.index.index->u.string.value && ast->u.index.index->u.string.value[0]) {
                const char* cfname = ast->u.index.index->u.string.value;
                int cfidx = -1;
                TypeInfo* cft = infer_field_type(s, obj_type, cfname, &cfidx);
                if (cft) {
                    type_free(cft);
                } else if (!cstruct_find_method(cfname)) {
                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                        "cstruct '%s' 没有字段 '%s'（写字段请核对字段名；取方法则是方法不存在）",
                        obj_type->struct_name, cfname);
                }
            }

            // 检查 struct 关联常量访问（Module.StructName.CONST 或 StructName.CONST via AST_INDEX）
            if (obj_type && obj_type->kind == TYPE_STRUCT && obj_type->struct_name &&
                ast->u.index.index->kind == AST_STRING) {
                const char* const_name = ast->u.index.index->u.string.value;
                ObjStructDef* sdef = struct_def_find(obj_type->struct_name);
                if (sdef && sdef->const_count > 0) {
                    for (int ci = 0; ci < sdef->const_count; ci++) {
                        if (sdef->const_names[ci] && strcmp(sdef->const_names[ci], const_name) == 0) {
                            // 找到关联常量，将 AST_INDEX 折叠为常量值
                            Value cv = sdef->const_values[ci];
                            // 释放 AST_INDEX 的子节点
                            // obj 可能是 AST_MODULE_ACCESS（跨模块）或 AST_VAR（本地）
                            Ast* obj_node = ast->u.index.obj;
                            Ast* idx_node = ast->u.index.index;
                            // 释放 index（AST_STRING）
                            free(idx_node->u.string.value);
                            free(idx_node);
                            // 释放 obj
                            if (obj_node) {
                                if (obj_node->kind == AST_MODULE_ACCESS) {
                                    free(obj_node->u.module_access.module_name);
                                    free(obj_node->u.module_access.member_name);
                                    if (obj_node->u.module_access.ref.name) free(obj_node->u.module_access.ref.name);
                                    if (obj_node->u.module_access.ref.struct_name) free(obj_node->u.module_access.ref.struct_name);
                                } else if (obj_node->kind == AST_VAR) {
                                    free(obj_node->u.var.name);
                                    if (obj_node->u.var.ref.name) free(obj_node->u.var.ref.name);
                                    if (obj_node->u.var.ref.struct_name) free(obj_node->u.var.ref.struct_name);
                                }
                                if (obj_node->cached_type) { type_free(obj_node->cached_type); }
                                free(obj_node);
                            }
                            if (ast->cached_type) { type_free(ast->cached_type); ast->cached_type = NULL; }

                            // 根据 Value 类型转换为常量 AST 节点
                            if (val_is_int(cv)) {
                                ast->kind = AST_NUM;
                                ast->u.num.value = (double)val_as_int(cv);
                                ast->u.num.is_float = 0;
                                ast->u.num.is_bigint = 0;
                                ast->u.num.bigint_str = NULL;
                                ast->cached_type = type_new(TYPE_INT);
                            } else if (val_is_float(cv)) {
                                ast->kind = AST_NUM;
                                ast->u.num.value = val_as_double(cv);
                                ast->u.num.is_float = 1;
                                ast->u.num.is_bigint = 0;
                                ast->u.num.bigint_str = NULL;
                                ast->cached_type = type_new(TYPE_FLOAT);
                            } else if (val_is_string(cv)) {
                                ObjString* ostr = (ObjString*)val_as_obj(cv);
                                ast->kind = AST_STRING;
                                ast->u.string.value = strdup(ostr->chars);
                                ast->u.string.len = ostr->len;
                                ast->cached_type = type_new(TYPE_STRING);
                            } else if (val_is_bool(cv)) {
                                ast->kind = AST_BOOL;
                                ast->u.boolean = val_as_bool(cv);
                                ast->cached_type = type_new(TYPE_BOOL);
                            } else if (val_is_null(cv)) {
                                ast->kind = AST_NULL;
                                ast->cached_type = type_new(TYPE_ANY);
                            } else {
                                ast->kind = AST_NULL;
                                ast->cached_type = type_new(TYPE_ANY);
                            }
                            break;
                        }
                    }
                }
            }

            // 如果 AST 已被折叠为常量，跳过后续 index 专属检查
            if (ast->kind != AST_INDEX) {
                if (obj_type) type_free(obj_type);
                break;
            }

            // 检查：基础类型不支持属性访问或索引访问
            // 例如 var ms = measureString(...) 退化后 ms 是 float，ms.w 应编译报错
            if (obj_type && ast->u.index.index && ast->u.index.index->kind == AST_STRING) {
                TypeKind ok = obj_type->kind;
                if (ok != TYPE_ARRAY && ok != TYPE_DICT && ok != TYPE_STRING &&
                    ok != TYPE_STRUCT && ok != TYPE_CSTRUCT && ok != TYPE_FACE &&
                    ok != TYPE_ENUM && ok != TYPE_CLIB && ok != TYPE_PTR_GENERIC &&
                    ok != TYPE_ANY && ok != TYPE_INFER && ok != TYPE_UNKNOWN &&
                    ok != TYPE_GENERIC_PARAM && ok != TYPE_MULTI_RET && ok != TYPE_POISON) {
                    const char* field_name = ast->u.index.index->u.string.value;
                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                        "类型 '%s' 不支持属性访问 '.%s'（只有 struct、dict、array 等类型才能访问属性）",
                        type_kind_to_string(ok), field_name);
                }
            }

            if (obj_type && obj_type->kind == TYPE_ARRAY) {
                TypeInfo* index_type = infer_expr_type(s, ast->u.index.index);
                // ★ 2026-10-12：判据改用 `type_is_integer_kind`（口径：**枚举 = int**，C 布局整型亦算）
                //   原来写死 `kind != TYPE_INT` ⇒ `a[枚举变量]` 报
                //   「数组索引必须是整数类型，实际为 int」← 自相矛盾的假报错 ✗
                if (index_type && !type_is_integer_kind(index_type->kind) && index_type->kind != TYPE_ANY) {                    // ★ 2026-10-10 文案修正：`a.len`（**忘写括号**）会被解析器收成"字符串下标" ✓
                    //   原来只报「数组索引必须是整数类型，实际为 string」✗ —— 写的人看到这句话
                    //   根本想不到"原来是忘写括号" ✗（实测：`print(_str(a.len) + "\n")` 报的就是它 ✓）。
                    //   只在**字符串字面量**下标时给专门话术 ✓（下标是变量的话可能是真错 ✓
                    //   也可能是 a[i] 里 i 写错类型 ⇒ 不特殊对待 ✓ 少说不误说 ✓）。
                    if (ast->u.index.index->kind == AST_STRING) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                 "数组不能按字符串取元素 —— 这一处像是把属性/方法写成了下标："
                                 "取长度请写 'x.len()'（**要带括号** ✓）；按名字取元素请改用 Dict");
                    } else {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                 "数组索引必须是整数类型，实际为 %s",
                                 type_kind_to_string(index_type->kind));
                    }
                }
                // ★ 2026-12-02：可空索引（null 会被静默当成 0）—— 见 warn_nullable_index
                warn_nullable_index(s, ast->u.index.index, index_type,
                                    ast->line, ast->column, "数组");
                if (index_type) type_free(index_type);
            }

            // ★ 2026-12-02（parser 造错）：**字符串索引必须是整数** ——
            //   此前只对数组做了这条检查，字符串没查 ⇒ `"abc"[1.5]` 编译通过，
            //   运行期把 1.5 静默截成 1（实测输出 'b'，零提示 ✗）。
            if (obj_type && obj_type->kind == TYPE_STRING &&
                ast->u.index.index->kind != AST_STRING) {
                TypeInfo* sidx_type = infer_expr_type(s, ast->u.index.index);
                if (sidx_type && !type_is_integer_kind(sidx_type->kind) &&
                    sidx_type->kind != TYPE_ANY) {
                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                        "字符串索引必须是整数类型，实际为 %s —— 下标不会自动取整"
                        "（`s[1.5]` 会被静默截成 `s[1]`）",
                        type_kind_to_string(sidx_type->kind));
                }
                // ★ 2026-12-02：可空索引（null 会被静默当成 0）
                warn_nullable_index(s, ast->u.index.index, sidx_type,
                                    ast->line, ast->column, "字符串");
                if (sidx_type) type_free(sidx_type);
            }

            // 检查：**struct** 的索引必须是字符串字段名（v3.2.8）
            //   背景：`s.field` 在语义层被转成 `s["field"]`（见 VM 07_collections.inc 的注释），
            //   所以 struct 的**唯一**合法索引形态就是字符串字段名。此前这里只有"数组索引必须整数"
            //   的反向检查（上面那段），struct 侧漏了 ⇒ `r[0]`（r 是 struct）**编译通过**、
            //   运行期才抛「结构体字段名必须是字符串」⇒ 类型变更（如 `Array[any]` → `ExecResult`）
            //   的错误暴露得太晚（要跑起来才知道）。
            //   ⚠ **cstruct 必须豁免**：`Cv.malloc_array(n)` 的静态类型仍是那个 cstruct，
            //     但它是"cstruct 数组"⇒ `v[0].x = 1.0` 是**合法**写法（assert/cstruct_export_b.leno
            //     就是专门钉这条的，加检查时会误报 ⇒ 实测撞出来，故只查 TYPE_STRUCT）。
            if (obj_type && obj_type->kind == TYPE_STRUCT) {
                TypeInfo* idx_type = infer_expr_type(s, ast->u.index.index);
                if (idx_type && idx_type->kind != TYPE_STRING && idx_type->kind != TYPE_ANY) {
                    // 文案要点（用户指出的）：**首选写法是 `x.field`**，`x["field"]` 只是它的
                    //   动态形态（AST 层才长这样）⇒ 先给 `x.field`，否则会让人以为字段访问
                    //   就长成下标的样子。文案**不带语境词**（见 AST_INDEX_ASSIGN 分支的说明）：
                    //   这条同时兜住 `print(r[0])` 与 `r[1] = 5`（普通赋值的 LHS 也走读路径）。
                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                        "struct 的字段请用 'x.field'（动态形态是 x[\"field\"]），不能用 %s 下标",
                        type_kind_to_string(idx_type->kind));
                }
                if (idx_type) type_free(idx_type);
            }

            // 检查：**字符串**接收者的字符串下标（2026-09-28）
            //   解析器把非调用的 `.name` 编成 `["name"]`（gen_expr 的索引分支注释），
            //   于是"少了括号的方法引用"（"abc".pad_start）长成 string[string]，
            //   此前一路放行、运行期才抛「字符串索引必须是数字」——暴露得太晚。
            //   不能整体禁 string[string]：VM 字符串分支兼任「枚举类型名["成员名"]」
            //   的兜底形态（07_collections 的 enum_def_find 路径）⇒ 只拦**双字面量**子集：
            //   编译器生成的枚举形态接收者是**类型名标识符**（语义拿到 TYPE_ENUM，
            //   走上面 1755 的成员存在性检查），从不会是手写字符串字面量 ⇒
            //   「字符串字面量接收者 + 字符串字面量下标」必是错误，零误伤。
            //   ⚠ 接收者是变量/模块链/任意表达式时内容判不了 ⇒ 照旧放行运行期兜底；
            //     enum_def_find 的注册表运行期才填充（module.c / VM 指令），语义期
            //     查不了 ⇒ 也别想着在语义期查注册表放行，双字面量直接拦即可。
            if (obj_type && obj_type->kind == TYPE_STRING &&
                ast->u.index.obj->kind == AST_STRING &&
                ast->u.index.index->kind == AST_STRING) {
                error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                    "字符串不支持字符串下标 '%s'：取字符请用数字下标 s[0]，方法调用请加括号 ()",
                    ast->u.index.index->u.string.value);
            }

            // ★ 2026-12-02（parser 造错）：**字符串接收者的「方法忘写括号」**
            //   `s.len`（s 是变量）此前编译通过、运行期才抛「字符串索引必须是数字」
            //   （数组那条早在 2026-10-10 就给了定向提示，字符串这条一直漏着）。
            //   判据：index 是字符串字面量，且恰好是**字符串的实例方法名** ⇒ 必是忘写括号
            //   （字符串没有字符串键，不存在"按名字取元素"的合法写法）。
            if (obj_type && obj_type->kind == TYPE_STRING &&
                ast->u.index.obj->kind != AST_STRING &&
                ast->u.index.index->kind == AST_STRING) {
                const char* mname = ast->u.index.index->u.string.value;
                const char* str_type_name = native_get_type_name(TYPE_STRING);
                if (mname && str_type_name && native_find_instance_method(str_type_name, mname)) {
                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                        "字符串的方法要加括号：`s.%s` 不是方法引用 —— 写成 `s.%s()`"
                        "（取长度就是 `s.len()`）；不加括号会被当成\"按名字取下标\"，"
                        "运行期才报「字符串索引必须是数字」",
                        mname, mname);
                }
            }

            // 检查嵌套字段访问中的 null 默认值（如 self["head"]["next"] 或 self["items"][0]）
            // 当 obj 是 INDEX 类型，且最内层是 self 变量时，检查中间字段的 null 默认值
            if (ast->u.index.obj->kind == AST_INDEX) {
                Ast* inner_index = ast->u.index.obj;
                // 检查是否是最内层 self["field"] 模式
                if (inner_index->u.index.obj->kind == AST_VAR &&
                    strcmp(inner_index->u.index.obj->u.var.name, "self") == 0 &&
                    inner_index->u.index.index->kind == AST_STRING) {

                    char* inner_field = inner_index->u.index.index->u.string.value;
                    // 外部索引可能是字符串（字段名）或数字（数组索引）
                    char* outer_field = NULL;
                    char outer_field_str[32];
                    if (ast->u.index.index->kind == AST_STRING) {
                        outer_field = ast->u.index.index->u.string.value;
                    } else if (ast->u.index.index->kind == AST_NUM) {
                        snprintf(outer_field_str, sizeof(outer_field_str), "%d", (int)ast->u.index.index->u.num.value);
                        outer_field = outer_field_str;
                    } else if (ast->u.index.index->kind == AST_VAR) {
                        outer_field = ast->u.index.index->u.var.name;
                    }

                    // 通过 self 变量的类型来确定 struct 定义
                    // self 的类型就是当前正在定义的 struct 类型（如 LinkedList）
                    Symbol* self_sym = scope_resolve(s->current, "self");
                    Symbol* struct_sym = NULL;

                    if (self_sym && self_sym->type && self_sym->type->kind == TYPE_STRUCT &&
                        self_sym->type->struct_name) {
                        // 查找该类型的 struct 定义
                        Symbol* type_sym = scope_resolve(s->current, self_sym->type->struct_name);
                        if (type_sym && type_sym->type && type_sym->type->kind == TYPE_STRUCT &&
                            type_sym->struct_field_count > 0) {
                            struct_sym = type_sym;
                        }
                    }

                    // 如果找不到，尝试查找当前正在定义的 struct（用于方法体内）
                    if (!struct_sym) {
                        Scope* current_scope = s->current;
                        while (current_scope) {
                            for (int j = 0; j < current_scope->sym_cnt; j++) {
                                Symbol* sym = current_scope->syms[j];
                                if (sym->type && sym->type->kind == TYPE_STRUCT &&
                                    sym->struct_field_count > 0) {
                                    // 检查是否有匹配的字段
                                    for (int k = 0; k < sym->struct_field_count; k++) {
                                        if (strcmp(sym->struct_field_names[k], inner_field) == 0) {
                                            struct_sym = sym;
                                            break;
                                        }
                                    }
                                    if (struct_sym) break;
                                }
                            }
                            if (struct_sym) break;
                            current_scope = current_scope->parent;
                        }
                    }

                    // 检查内层字段是否为 null 默认值（跳过 Type? nullable 字段，? 本身已表达可空语义）
                    if (struct_sym && struct_sym->struct_field_null_default) {
                        for (int i = 0; i < struct_sym->struct_field_count; i++) {
                            if (strcmp(struct_sym->struct_field_names[i], inner_field) == 0) {
                                int is_nullable_type = (struct_sym->struct_field_types[i] && struct_sym->struct_field_types[i]->nullable);
                                if (struct_sym->struct_field_null_default[i] && !is_nullable_type) {
                                    if (outer_field) {
                                        warning_add_at_fmt(WARN_NULL_FIELD_CHAIN, ast->line, ast->column,
                                            "字段 'self.%s' 默认值为 null，访问其字段 '%s' 可能导致运行时错误",
                                            inner_field, outer_field);
                                    } else {
                                        warning_add_at_fmt(WARN_NULL_FIELD_CHAIN, ast->line, ast->column,
                                            "字段 'self.%s' 默认值为 null，访问其成员可能导致运行时错误",
                                            inner_field);
                                    }
                                }
                                break;
                            }
                        }
                    }
                }
            }

            // 检查外部变量链式访问中的 null 默认值（如 o.inner.value 或 o.items[0]）
            // 当 obj 是 FIELD_ACCESS 类型时，检查该字段是否有 null 默认值
            if (ast->u.index.obj->kind == AST_FIELD_ACCESS) {
                Ast* field_access = ast->u.index.obj;
                char* inner_field = field_access->u.field_access.field_name;

                // 外部索引可能是字符串（字段名）或数字（数组索引）
                char* outer_field = NULL;
                char outer_field_str[32];
                if (ast->u.index.index->kind == AST_STRING) {
                    outer_field = ast->u.index.index->u.string.value;
                } else if (ast->u.index.index->kind == AST_NUM) {
                    snprintf(outer_field_str, sizeof(outer_field_str), "%d", (int)ast->u.index.index->u.num.value);
                    outer_field = outer_field_str;
                } else if (ast->u.index.index->kind == AST_VAR) {
                    outer_field = ast->u.index.index->u.var.name;
                }

                // 获取被访问对象（如 o）的类型信息，而不是字段（如 inner）的类型
                TypeInfo* obj_type_info = NULL;
                Symbol* struct_sym = NULL;
                const char* base_var_name = NULL;

                if (field_access->u.field_access.obj) {
                    obj_type_info = infer_expr_type(s, field_access->u.field_access.obj);
                }

                // 从对象类型获取 struct 定义（如 Outer）
                if (obj_type_info && obj_type_info->kind == TYPE_STRUCT && obj_type_info->struct_name) {
                    Symbol* type_sym = scope_resolve(s->current, obj_type_info->struct_name);
                    if (type_sym && type_sym->type && type_sym->type->kind == TYPE_STRUCT &&
                        type_sym->struct_field_count > 0) {
                        struct_sym = type_sym;
                    }
                }

                // 尝试获取基础变量名（如 o.inner 中的 o）
                if (field_access->u.field_access.obj && field_access->u.field_access.obj->kind == AST_VAR) {
                    base_var_name = field_access->u.field_access.obj->u.var.name;
                }

                if (obj_type_info) type_free(obj_type_info);

                // 检查内层字段（如 inner）是否为 null 默认值（跳过 Type? nullable 字段）
                if (struct_sym && struct_sym->struct_field_null_default) {
                    for (int i = 0; i < struct_sym->struct_field_count; i++) {
                        if (strcmp(struct_sym->struct_field_names[i], inner_field) == 0) {
                            int is_nullable_type = (struct_sym->struct_field_types[i] && struct_sym->struct_field_types[i]->nullable);
                            if (struct_sym->struct_field_null_default[i] && !is_nullable_type) {
                                if (base_var_name && outer_field) {
                                    warning_add_at_fmt(WARN_NULL_FIELD_CHAIN, ast->line, ast->column,
                                        "字段 '%s.%s' 默认值为 null，访问其字段 '%s' 可能导致运行时错误",
                                        base_var_name, inner_field, outer_field);
                                } else if (base_var_name) {
                                    warning_add_at_fmt(WARN_NULL_FIELD_CHAIN, ast->line, ast->column,
                                        "字段 '%s.%s' 默认值为 null，访问其成员可能导致运行时错误",
                                        base_var_name, inner_field);
                                } else if (outer_field) {
                                    warning_add_at_fmt(WARN_NULL_FIELD_CHAIN, ast->line, ast->column,
                                        "字段 '%s' 默认值为 null，访问其字段 '%s' 可能导致运行时错误",
                                        inner_field, outer_field);
                                } else {
                                    warning_add_at_fmt(WARN_NULL_FIELD_CHAIN, ast->line, ast->column,
                                        "字段 '%s' 默认值为 null，访问其成员可能导致运行时错误",
                                        inner_field);
                                }
                            }
                            break;
                        }
                    }
                }
            }

            if (obj_type) type_free(obj_type);
            // 这里只为副作用（把推断结果缓存进 ast->cached_type 供 codegen 用），
            // 返回值是调用方拥有的副本 ⇒ 必须释放，否则每个索引表达式漏一个 TypeInfo。
            {
                TypeInfo* inferred = infer_expr_type(s, ast);
                if (inferred) type_free(inferred);
            }
            break;
            }
            
        case AST_SLICE:
            visit(s, ast->u.slice.obj);
            if (ast->u.slice.start) visit(s, ast->u.slice.start);
            if (ast->u.slice.end) visit(s, ast->u.slice.end);

            // ★ 2026-10-25：**切片结束下标为负常量** ⇒ 结果恒为空 ⇒ 警告。
            //   Leno 的负下标只对**起点**生效（负起点从末尾数），负终点在 VM 里直接得空结果
            //   ⇒ `arr[:-1]`（Python 习惯 = "去掉最后一个"）静默变成 `[]` ✗（round8 实测）。
            //   切片是**闭区间**，要"去掉最后 N 个"得写 `arr[0 : arr.len() - N - 1]`。
            //   ⚠ 只对**常量**负下标报：`arr[0:n]` 这种运行期才知道的判不了（宁漏勿误报）。
            if (ast->u.slice.end) {
                Ast* e = ast->u.slice.end;
                int is_neg_const = 0;
                if (e->kind == AST_UNARY && e->u.unary.op == TOK_MINUS && e->u.unary.operand &&
                    e->u.unary.operand->kind == AST_NUM && !e->u.unary.operand->u.num.is_bigint &&
                    e->u.unary.operand->u.num.value > 0) {
                    is_neg_const = 1;
                }
                if (is_neg_const) {
                    warning_add_at_fmt(WARN_SLICE_NEG_END, ast->line, ast->column,
                        "切片的**结束下标是负数** ⇒ 结果恒为空（Leno 的负下标只对**起点**生效："
                        "负起点从末尾数，负终点直接得空结果）。切片是**闭区间**，"
                        "要\"去掉最后 N 个\"请写 `arr[0 : arr.len() - N - 1]`");
                }
            }
            
            // 编译时检查切片对象类型
            TypeInfo* slice_obj_type = infer_expr_type(s, ast->u.slice.obj);
            bool is_valid_slice_target = false;
            
            if (slice_obj_type) {
                if (slice_obj_type->kind == TYPE_ARRAY || slice_obj_type->kind == TYPE_STRING || slice_obj_type->kind == TYPE_ANY) {
                    is_valid_slice_target = true;
                }
                // 检查是否是 cstruct 数组字段访问
                else if (ast->u.slice.obj->kind == AST_FIELD_ACCESS) {
                    Ast* field_access = ast->u.slice.obj;
                    if (field_access->u.field_access.obj) {
                        TypeInfo* obj_type = infer_expr_type(s, field_access->u.field_access.obj);
                        if (obj_type && obj_type->kind == TYPE_CSTRUCT) {
                            // 检查字段是否是数组字段
                            const char* field_name = field_access->u.field_access.field_name;
                            const char* var_name = NULL;
                            
                            if (field_access->u.field_access.obj->kind == AST_VAR) {
                                var_name = field_access->u.field_access.obj->u.var.name;
                            }
                            
                            if (var_name) {
                                Symbol* var_sym = scope_resolve(s->current, var_name);
                                if (var_sym && var_sym->struct_field_count > 0) {
                                    for (int i = 0; i < var_sym->struct_field_count; i++) {
                                        if (strcmp(var_sym->struct_field_names[i], field_name) == 0) {
                                            // 检查符号表中是否存储了数组维度信息
                                            // 这里我们假设如果字段名匹配，可能是数组字段
                                            // 运行时会在 OP_SLICE 中再次检查
                                            is_valid_slice_target = true;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                        if (obj_type) type_free(obj_type);
                    }
                }
                
                if (!is_valid_slice_target) {
                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                             "切片操作需要数组类型，实际为 %s",
                             type_kind_to_string(slice_obj_type->kind));
                }
            }
            if (slice_obj_type) type_free(slice_obj_type);
            
            // 检查起始索引类型
            if (ast->u.slice.start) {
                TypeInfo* start_type = infer_expr_type(s, ast->u.slice.start);
                // ★ 2026-10-12：同数组下标那处 —— 判据改用 `type_is_integer_kind`（枚举 = int ✓）
                if (start_type && !type_is_integer_kind(start_type->kind) && start_type->kind != TYPE_ANY) {
                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                             "切片起始索引必须是整数类型，实际为 %s",
                             type_kind_to_string(start_type->kind));
                }
                if (start_type) type_free(start_type);
            }
            
            // 检查结束索引类型
            if (ast->u.slice.end) {
                TypeInfo* end_type = infer_expr_type(s, ast->u.slice.end);
                // ★ 2026-10-12：同上（枚举 = int ✓）
                if (end_type && !type_is_integer_kind(end_type->kind) && end_type->kind != TYPE_ANY) {
                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                             "切片结束索引必须是整数类型，实际为 %s",
                             type_kind_to_string(end_type->kind));
                }
                if (end_type) type_free(end_type);
            }
            break;