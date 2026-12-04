        case AST_RETURN: {
            // ★ 2026-11-05：模块顶层的 return 此前**静默中止模块初始化** ——
            //   后面的 main 不会被调用、进程直接以非 0 退出，而且一个字都不报 ✗
            //   （实测 `var x = 1` + `return x` + `main(){print("after")}`：
            //    零输出、exit=1）。这里编译期直接拦下。
            if (!s->current_func) {
                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                    "return 只能写在函数体内 —— 模块顶层的 return 会**中止整个模块的初始化**"
                    "（后面的 main 不会被调用）；请把这段逻辑放进函数里");
                visit(s, ast->u.ret);
                break;
            }
            // ★ 2026-11-10（泛型载荷 enum 步 3/3）：把**函数返回类型**作为"期望类型"传下去，
            //   这样 `return Res.ok(42)` 能从签名推出类型实参（与 var 声明同一个通道）。
            {
                TypeInfo* saved_expected = s->expected_type;
                TypeInfo* rt = s->current_func ? s->current_func->u.func.return_type : NULL;
                s->expected_type = (rt && rt->kind != TYPE_INFER) ? rt : NULL;
                visit(s, ast->u.ret);
                s->expected_type = saved_expected;
            }

            // ★ 2026-11-18（F2·L1）：`return null` 而返回类型非可空且非句柄 ⇒ 警告
            //   （`func f(): P { return null }` 此前零诊断 ⇒ 调用点拿到 null 还以为它是对象 ✗）
            if (ast->u.ret && s->current_func) {
                check_null_literal(ast->u.ret, s->current_func->u.func.return_type,
                                  "返回值", s->current_func->u.func.name);
                // ★ 2026-11-18（F2·L2）：`return q`（q 可空、返回类型非可空）⇒ 警告
                //   ★ 2026-12-03：改用表达式版（覆盖 `return s?.n` 等可空表达式）
                warn_nullable_expr_flow(s, ast->u.ret, s->current_func->u.func.return_type,
                                        "返回值", s->current_func->u.func.name);
            }

            // ★ 2026-11-15：**裸 return（不返回值）** 在声明了返回类型的函数里要定向报错。
            //   此前走下面的 infer_expr_type(NULL) ⇒ 报「期望 int，实际 any」——
            //   文案既没说"你没写返回值"，也看不出是 return 少写了值 ✗
            //   （新解析规则下 `return` 换行不再吞下一行，这条路径会更常见）。
            if (!ast->u.ret) {
                TypeInfo* rt0 = s->current_func->u.func.return_type;
                if (rt0 && rt0->kind != TYPE_INFER && rt0->kind != TYPE_ANY &&
                    rt0->kind != TYPE_NULL) {   // TYPE_NULL = 声明成 void
                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                        "return 没有返回值，但函数声明返回 %s —— 写 `return 值`，"
                        "或把返回类型改成 void / 省略返回类型",
                        type_to_string(rt0));
                }
                break;
            }

            if (s->current_func) {
                TypeInfo* return_type_info = infer_expr_type(s, ast->u.ret);
                if (return_type_info) {
                    TypeInfo* expected_type = s->current_func->u.func.return_type;

                    // main 未声明返回类型时，返回值作为进程退出码，按 int 检查
                    // （声明为 int 时走下方通用检查；声明为其他类型已在 visit_func_impl 报错）
                    int main_exit_check = s->in_main_func &&
                        (!expected_type || expected_type->kind == TYPE_INFER);

                    // TYPE_INFER 表示函数声明时未指定返回类型，保持为 any（不推断）
                    if (main_exit_check) {
                        if (return_type_info->kind != TYPE_ANY &&
                            return_type_info->kind != TYPE_INFER &&
                            return_type_info->kind != TYPE_INT) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                "main 函数的返回值将作为进程退出码，只能返回 int，实际 %s",
                                type_kind_to_string(return_type_info->kind));
                        }
                    } else if (!expected_type || expected_type->kind == TYPE_INFER) {
                        // 省略返回类型的函数返回 any，不进行推断
                        // 保持 TYPE_INFER（在类型系统中等同于 any）
                    } else if (!type_is_compatible(expected_type, return_type_info)) {
                        // 返回类型不匹配
                        const char* expected_str = type_to_string(expected_type);
                        char expected_buf[64];
                        strncpy(expected_buf, expected_str, 63);
                        expected_buf[63] = '\0';
                        const char* actual_str = type_to_string(return_type_info);
                        // ★ 2026-10-24（round6 复核 N3）：**函数返回函数**时最常见的原因是
                        //   "签名没写全"—— `func(int)`（无返回类型）与 `func(int):int` 是两个
                        //   不同类型，而报错只摆两个长得几乎一样的字符串，看不出差在哪 ✗
                        //   ⇒ 两侧都是函数类型时补一句口径说明（不改变判据，只加提示 ✓）
                        char fn_hint[256];
                        fn_hint[0] = '\0';
                        if (expected_type->kind == TYPE_FUNCTION &&
                            return_type_info->kind == TYPE_FUNCTION) {
                            snprintf(fn_hint, sizeof(fn_hint),
                                "（函数类型按**完整签名**比较：`func(int)` 与 `func(int):int` 是两个不同类型 —— "
                                "返回闭包时括号右边那截返回类型也要写全）");
                        }
                        // ★ 2026-11-16：多返回值按**位置**逐项比较 —— 个数不一样时把个数说出来。
                        //   不然 `[int, int]` vs `[int, int, int]` 只能靠眼睛数逗号（而且两串很像 ✗）
                        if (expected_type->kind == TYPE_MULTI_RET &&
                            return_type_info->kind == TYPE_MULTI_RET) {
                            if (expected_type->param_count != return_type_info->param_count) {
                                snprintf(fn_hint, sizeof(fn_hint),
                                    "（多返回值按**位置**逐项比较：声明 %d 个，实际 %d 个）",
                                    expected_type->param_count, return_type_info->param_count);
                            } else {
                                // 个数一样 ⇒ 逐项找出**第几个**不同，别让人对着两串相似的
                                // `[int, string]` / `[int, int]` 用眼睛数位置 ✓
                                int bad = -1;
                                for (int i = 0; i < expected_type->param_count; i++) {
                                    if (!type_is_compatible(expected_type->param_types ? expected_type->param_types[i] : NULL,
                                                            return_type_info->param_types ? return_type_info->param_types[i] : NULL)) {
                                        bad = i;
                                        break;
                                    }
                                }
                                if (bad >= 0) {
                                    snprintf(fn_hint, sizeof(fn_hint),
                                        "（多返回值按**位置**逐项比较：第 %d 个不同）", bad + 1);
                                }
                            }
                        }
                        // ★ 2026-11-17（F7）：给"实际类型"补**出处**。
                        //   两端字符串一模一样时（`期望 [int, int]，实际 [int, int]`），读者分不清
                        //   是"个数不同 / 元素不同"还是"根本没取到多返回值"；点名来源
                        //   （`two() 的返回值`）能直接把视线引到那个函数上 —— 这是最难查的一类报文。
                        char src_hint[160];
                        src_hint[0] = '\0';
                        if (ast->u.ret && ast->u.ret->kind == AST_CALL) {
                            Ast* callee = ast->u.ret->u.call.callee;
                            const char* cname = NULL;
                            if (callee) {
                                if (callee->kind == AST_VAR && callee->u.var.name) {
                                    cname = callee->u.var.name;
                                } else if (callee->kind == AST_FIELD_ACCESS && callee->u.field_access.field_name) {
                                    cname = callee->u.field_access.field_name;
                                } else if (callee->kind == AST_MODULE_ACCESS && callee->u.module_access.member_name) {
                                    cname = callee->u.module_access.member_name;
                                }
                            }
                            if (cname) snprintf(src_hint, sizeof(src_hint), "（%s() 的返回值）", cname);
                        }
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                 "返回类型不匹配：期望 %s，实际 %s%s%s",
                                 expected_buf, actual_str, src_hint, fn_hint);
                    } else if (semantic_generic_concrete_value(expected_type, return_type_info)) {
                        // ★ 2026-12-04（压测）：泛型函数/方法体里 `return 0`（返回类型是 T）
                        //   编译通过，实例化成 `f[string]` 后返回值真的装着 int（静默错值）。
                        //   T 到调用点才知道 ⇒ 定义处用警告点名"只对部分类型实参成立"。
                        char gsv_ebuf[128], gsv_abuf[128];
                        snprintf(gsv_ebuf, sizeof(gsv_ebuf), "%s", type_to_string(expected_type));
                        snprintf(gsv_abuf, sizeof(gsv_abuf), "%s", type_to_string(return_type_info));
                        warning_add_at_fmt(WARN_GENERIC_CONCRETE_VALUE, ast->line, ast->column,
                            "泛型返回类型 '%s' 含类型参数，这里返回的是具体类型 '%s' —— "
                            "实例化成别的类型时返回值会与声明不符（静默错值）；请返回类型参数本身，"
                            "或把返回类型写成具体类型",
                            gsv_ebuf, gsv_abuf);
                    } else if (semantic_generic_to_concrete(expected_type, return_type_info)) {
                        // ★ 2026-12-04（压测）：反方向 —— `func name(): string { return self.v }`
                        //   （v 的类型是 T）在 `Box[int]` 上返回值真的是 int（静默错值）。
                        char gsc_ebuf[128], gsc_abuf[128];
                        snprintf(gsc_ebuf, sizeof(gsc_ebuf), "%s", type_to_string(expected_type));
                        snprintf(gsc_abuf, sizeof(gsc_abuf), "%s", type_to_string(return_type_info));
                        warning_add_at_fmt(WARN_GENERIC_TO_CONCRETE, ast->line, ast->column,
                            "返回类型 '%s' 是具体类型，这里返回的值类型 '%s' 含类型参数 —— "
                            "实例化成别的类型时返回值会与声明不符（静默错值）；请显式转换"
                            "（_str / _int …）或把返回类型改成类型参数本身",
                            gsc_ebuf, gsc_abuf);
                    } else if (expected_type->kind != TYPE_MULTI_RET &&
                               return_type_info->kind == TYPE_MULTI_RET &&
                               return_type_info->param_count > 1) {
                        // ★ 2026-11-16：**静默截断** —— `func f(): int { return two() }`
                        //   （two 声明返回 [int,int]）走的是 type_is_compatible 的
                        //   "非解构上下文退化成首元素"规则 ⇒ 只交出第 1 个值，其余**默默丢掉**。
                        //   这条规则本身要保留（`int a = two()` 取首值是合法写法），但在 return
                        //   处把**别的函数的多返回值**当单值交出去，几乎必然是漏写/抄错
                        //   ⇒ 补一条警告（不改语义：仍是取首值，运行结果与以前逐位一致 ✓）
                        //   ⚠ 只在"声明了具体单值返回类型"时报：声明成 any / 省略返回类型
                        //     那种写法太随意，逐个报就是噪音 ✗
                        warning_add_at_fmt(WARN_MULTI_RET_DEGRADE, ast->line, ast->column,
                            "`return` 拿到 %d 个返回值，但函数声明返回 %s ⇒ 只取**第 1 个**，"
                            "其余 %d 个被静默丢掉（要全部交出去：把返回类型写成多返回值"
                            "`[T1, T2]`，或先解构 `var[T1, T2](a, b) = …` 再用 a/b）",
                            return_type_info->param_count, type_to_string(expected_type),
                            return_type_info->param_count - 1);
                    }
                    type_free(return_type_info);
                }
            }
            break;
        }
            
        case AST_RETURN_MULTI: {
            // 多值返回: return a, b, c
            int count = ast->u.ret_multi.count;

            // ★ 2026-11-05：与 AST_RETURN 同口径 —— 模块顶层的 return 会静默中止模块初始化
            if (!s->current_func) {
                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                    "return 只能写在函数体内 —— 模块顶层的 return 会**中止整个模块的初始化**"
                    "（后面的 main 不会被调用）；请把这段逻辑放进函数里");
                for (int i = 0; i < count; i++) visit(s, ast->u.ret_multi.exprs[i]);
                break;
            }

            // main 的返回值作为进程退出码，不支持多值返回
            if (s->in_main_func) {
                error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                    "main 函数的返回值将作为进程退出码，不支持多值返回");
            }
            
            // 访问每个返回值表达式
            for (int i = 0; i < count; i++) {
                visit(s, ast->u.ret_multi.exprs[i]);
            }
            
            if (s->current_func) {
                TypeInfo* expected_type = s->current_func->u.func.return_type;
                
                if (expected_type && expected_type->kind == TYPE_MULTI_RET) {
                    // 函数声明了多返回值类型，检查数量和类型
                    if (count != expected_type->param_count) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                            "多返回值数量不匹配：期望 %d 个，实际 %d 个",
                            expected_type->param_count, count);
                    } else {
                        // 逐个检查类型兼容性
                        for (int i = 0; i < count; i++) {
                            TypeInfo* actual = infer_expr_type(s, ast->u.ret_multi.exprs[i]);
                            if (actual) {
                                if (!type_is_compatible(expected_type->param_types[i], actual)) {
                                    // type_to_string 使用线程本地单缓冲区，
                                    // 连续调用会覆盖，必须先拷贝到独立缓冲区
                                    char expected_buf[64];
                                    char actual_buf[64];
                                    strncpy(expected_buf, type_to_string(expected_type->param_types[i]), 63);
                                    expected_buf[63] = '\0';
                                    strncpy(actual_buf, type_to_string(actual), 63);
                                    actual_buf[63] = '\0';
                                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->u.ret_multi.exprs[i]->line, ast->u.ret_multi.exprs[i]->column,
                                        "返回值 %d 类型不匹配：期望 %s，实际 %s",
                                        i + 1, expected_buf, actual_buf);
                                }
                                type_free(actual);
                            }
                        }
                    }
                } else if (expected_type && expected_type->kind != TYPE_INFER) {
                    // 函数声明了单返回值类型但 return 了多个值
                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                        "函数声明返回单个值，但 return 语句返回了 %d 个值", count);
                }
                // TYPE_INFER（无注解）允许多返回值，不报错
            }
            break;
        }
            
        case AST_EXPR_STMT:
            // ★ 2026-11-17（F6）：这里**故意不报**"返回值被丢弃"。
            //   试做过一版"内置 must-use 清单"（files.delete / dirs.delete / dirs.mkdir_p …）：
            //   在**本仓库自己的**代码上就命中 30+ 处，绝大多数是测试里的**收尾清理**
            //   （删临时文件失败本来就可以不管）⇒ 全员挨警告，等于训练用户忽略警告 ✗。
            //   更合适的形态是**按函数 opt-in** 的 `@must_use` 注解（要跨模块登记进符号表，
            //   牵动 .lenosymc 版本），等真有第三方库需要再做。
            //   这一类的真问题是"跑完在盘上留垃圾"⇒ 改由两个 runner 的**收尾快照断言**兜住
            //   （见 assert/run_tests.leno 与 build/leno_module/run_all_tests.leno 的 top_snapshot）。
            visit(s, ast->u.expr_stmt.expr);
            break;

        case AST_ARRAY:
            for (int i = 0; i < ast->u.array.count; i++) {
                visit(s, ast->u.array.items[i]);
            }
            break;

        case AST_DICT:
            for (int i = 0; i < ast->u.dict.count; i++) {
                visit(s, ast->u.dict.entries[i].key);
                visit(s, ast->u.dict.entries[i].value);
            }
            break;

        case AST_INTERP_STRING:
            for (int i = 0; i < ast->u.interp_string.count - 1; i++) {
                if (ast->u.interp_string.exprs[i]) {
                    visit(s, ast->u.interp_string.exprs[i]);
                }
            }
            break;

        case AST_BREAK:
        case AST_CONTINUE: {
            // B3：循环外使用 break/continue——此前静默通过（编译不报错、运行期什么都不做）
            // 沿作用域链向上找循环作用域；先碰到函数边界（闭包体）即视为不在循环内
            // ★ 2026-11-11：`break` 在 switch 的 case 里**合法**（codegen 把 switch 当
            //   break 目标 ⇒ 离开该 switch）；此前只认 is_loop ⇒ `switch x { case 1 { break } }`
            //   在不带循环的函数里被误报「break 不能用在循环外」✗。`continue` 仍只认循环。
            int in_loop = 0;
            int in_switch = 0;
            for (Scope* sc = s->current; sc; sc = sc->parent) {
                if (sc->is_loop) { in_loop = 1; break; }
                if (sc->is_switch) { in_switch = 1; continue; }   // 不 break：continue 要越过 switch 找循环
                if (sc->is_func) break;
            }
            if (ast->kind == AST_CONTINUE) {
                if (!in_loop) {
                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                             "'continue' 不能用在循环外（只能出现在 for/while 循环体内）");
                }
            } else if (!in_loop && !in_switch) {
                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                         "'break' 不能用在循环或 switch 外（只能出现在 for/while 循环体内，"
                         "或 switch 的 case 分支里）");
            }
            break;
        }