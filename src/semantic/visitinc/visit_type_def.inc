                // ★ 2026-11-02：跨模块 extend（`extend player.Player { func paint_dl }`）
        //   目标 struct 不在本编译单元 ⇒ 字段名 / 方法名从**模块符号表**取，然后做与
        //   "写在 struct 里"完全相同的两件事：① 方法体字段名 → self.字段名
        //   ② 前置隐式 self 参数 ③ 注册 `P::方法` 到函数表。
        //   同文件 extend 不走这里：那批方法已被 extend_merge_into_block 并进目标 struct 的
        //   methods 数组，由下面的 AST_STRUCT_DEF 分支统一处理 ✓
        case AST_EXTEND_DEF: {
            if (!ast->u.extend_def.module_name) break;

            // ★ 2026-11-04：跨模块 extend 的方法数也是 **u8** 编码
            //   （codegen 的 OP_STRUCT_EXTEND 用 `cw_u8(add_count)` 写方法数）⇒ >255 会被
            //   截断成 (n & 0xFF)，随后那 256 项元数据被当成字节码 ⇒ 模块反序列化失败 /
            //   运行期「类型 'BX' 没有方法 'm260'」（实测 260 个方法：--check 全绿，
            //   运行期只注册前 4 个 ✗）。本地 extend 会被并进 struct，由 struct 的
            //   method_count 上限检查覆盖 ✓
            if (ast->u.extend_def.method_count > 255) {
                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                    "extend 块里有 %d 个方法，超出上限（最多 255 个）："
                    "OP_STRUCT_EXTEND 里的方法数是 1 字节，超出会截断（运行期只有前一部分注册，"
                    "调用后续方法报「类型没有方法」）；请拆成多个 extend 块",
                    ast->u.extend_def.method_count);
                break;
            }

            // ⚠ 幂等保护**只管"改写方法体 + 前置 self"**，不能连方法体分析一起跳过。
            //   为什么：同一个 AST 会被**两个不同的 Semantic 实例**各分析一次
            //   （主程序编译一次、该模块被单独编译成 .lenb 再一次）——
            //   判据（首参已叫 self）长在 AST 上，是**跨实例共享**的 ✗
            //   ⇒ 第二个实例若整体 break，方法体里所有局部变量都不会进作用域，
            //     表现为 `Label st = ...` 后面的 `st.xxx` 报「模块 'st' 未导入」
            //     （听起来完全是另一回事，实测在这上面绕了很久 ✓）。
            //   正确做法：改写只做一次（AST 上的判据），**分析每次都做**（实例级）。
            int ext_already_prepared = 0;
            if (ast->u.extend_def.method_count > 0) {
                Ast* probe = ast->u.extend_def.methods[0];
                if (probe && probe->kind == AST_FUNC_DEF && probe->u.func.pcnt > 0 &&
                    probe->u.func.params && probe->u.func.params[0] &&
                    strcmp(probe->u.func.params[0], "self") == 0) {
                    ext_already_prepared = 1;
                }
            }

            ImportedModuleInfo* ext_mi = find_imported_module(s, ast->u.extend_def.module_name);
            if (!ext_mi || !ext_mi->sym_table) {
                error_add_at_fmt(ERR_SEMANTIC, ast->u.extend_def.line, 0,
                    "extend 的目标模块 '%s' 没有导入（请先 import）", ast->u.extend_def.module_name);
                break;
            }
            ModuleStructSymbol* ext_ssym =
                module_symbol_table_find_struct(ext_mi->sym_table, ast->u.extend_def.type_name);
            if (!ext_ssym) {
                // ★ 2026-11-04：目标名在模块里**确实存在**、但不是 struct 时，此前一律报
                //   「模块 'b' 里没有类型 'Col'」—— 可枚举 Col 明明就在那儿，用户会怀疑
                //   自己模块名/别名写错 ✗。这里先认 enum/face/别名，点名它是什么、为什么不能 extend。
                const char* not_struct_kind = NULL;
                if (module_symbol_table_find_enum(ext_mi->sym_table, ast->u.extend_def.type_name)) {
                    not_struct_kind = "enum（枚举）";
                } else if (module_symbol_table_find_face(ext_mi->sym_table, ast->u.extend_def.type_name)) {
                    not_struct_kind = "face（接口）";
                } else if (module_symbol_table_find_alias(ext_mi->sym_table, ast->u.extend_def.type_name)) {
                    not_struct_kind = "类型别名（alias）";
                }
                if (not_struct_kind) {
                    error_add_at_fmt(ERR_SEMANTIC, ast->u.extend_def.line, 0,
                        "extend 的目标 '%s.%s' 是 %s —— extend 只能给 struct 加方法；"
                        "enum/face/别名没有方法体，请把方法写进一个 struct",
                        ast->u.extend_def.module_name, ast->u.extend_def.type_name, not_struct_kind);
                } else {
                    error_add_at_fmt(ERR_SEMANTIC, ast->u.extend_def.line, 0,
                        "模块 '%s' 里没有类型 '%s'",
                        ast->u.extend_def.module_name, ast->u.extend_def.type_name);
                }
                break;
            }
            // cstruct 也有 is_cstruct 标记（和 struct 一起存在同一张符号表里）
            if (ext_ssym->is_cstruct) {
                error_add_at_fmt(ERR_SEMANTIC, ast->u.extend_def.line, 0,
                    "extend 的目标 '%s.%s' 是 cstruct —— cstruct 只有字段、没有方法，不能 extend；"
                    "要加方法请改写成普通 struct",
                    ast->u.extend_def.module_name, ast->u.extend_def.type_name);
                break;
            }

            // ★ 方法体的 self 参数类型就是 `P`（TYPE_STRUCT + struct_name）⇒ visit 方法体时
            //   作用域里必须有 `P`，否则报「未定义的类型: P（请补 use pl.P）」✗
            //   这里按需把目标类型登记进当前作用域（只在**本编译单元**可见，与
            //   `use` 导入类型的口径一致；已存在则跳过 ✓）
            if (!scope_resolve(s->current, ast->u.extend_def.type_name)) {
                Symbol* ext_sym = scope_define(s->current, ast->u.extend_def.type_name, SYM_STRUCT);
                if (ext_sym) {
                    ext_sym->type = type_new(TYPE_STRUCT);
                    if (ext_sym->type) ext_sym->type->struct_name = strdup(ast->u.extend_def.type_name);
                    semantic_attach_struct_fields(ext_sym, ext_ssym);
                }
            }

            // 字段名表：直接引用符号表里的字符串（不拥有，循环结束不释放）
            char** ext_fnames = NULL;
            if (ext_ssym->field_count > 0 && ext_ssym->fields) {
                ext_fnames = (char**)malloc(sizeof(char*) * (size_t)ext_ssym->field_count);
                for (int fi = 0; ext_fnames && fi < ext_ssym->field_count; fi++) {
                    ext_fnames[fi] = ext_ssym->fields[fi].name;
                }
            }
            // 方法名表：符号表里存的是 `P::paint` ⇒ 剥掉前缀再交给转换器。
            // ★★ 表里必须**同时包含本 extend 块内的方法** —— 块内方法互相裸调用
            //    （`queue_clear()` / `sync_play_ui()`）要能被识别成"方法调用"，
            //    否则报「未定义函数: queue_clear」✗（实测：Aria 拆 166 个方法时，
            //    首轮报了一串"未定义函数"，全是块内互调）。
            // ★★ 方法名表 = 目标 struct 的方法 + **本块方法** + **所有导入模块 extends 的方法**
            //   （2026-11-02 补第三条：把同一类型拆到多个 page_*.leno 后，A 文件的方法会调
            //    B 文件的方法（`queue_clear()`），而 B 的方法只登记在 B 的符号表 extends 段里
            //    ⇒ 表里看不到就报「未定义函数: queue_clear」✗ 这是拆分时才暴露的缺口）
            int ext_sym_methods = ext_ssym->method_count > 0 ? ext_ssym->method_count : 0;
            int ext_own_methods = ast->u.extend_def.method_count > 0 ? ast->u.extend_def.method_count : 0;
            int ext_other_methods = 0;
            for (int im = 0; im < s->imported_module_count; im++) {
                ModuleSymbolTable* t = s->imported_modules[im].sym_table;
                if (!t) continue;
                for (int ei3 = 0; ei3 < t->extend_count; ei3++) {
                    ext_other_methods += t->extends[ei3].method_count;
                }
            }
            int ext_total_methods = ext_sym_methods + ext_own_methods + ext_other_methods;
            char** ext_mnames = NULL;
            int*   ext_mpcnts = NULL;
            if (ext_total_methods > 0) {
                ext_mnames = (char**)calloc((size_t)ext_total_methods, sizeof(char*));
                ext_mpcnts = (int*)calloc((size_t)ext_total_methods, sizeof(int));
                for (int mi2 = 0; ext_mnames && mi2 < ext_sym_methods; mi2++) {
                    const char* full = ext_ssym->methods[mi2].name;
                    if (!full) continue;
                    const char* sep = strstr(full, "::");
                    ext_mnames[mi2] = (char*)(sep ? sep + 2 : full);
                    ext_mpcnts[mi2] = ext_ssym->methods[mi2].param_count;
                }
                for (int mi3 = 0; ext_mnames && mi3 < ext_own_methods; mi3++) {
                    Ast* own = ast->u.extend_def.methods[mi3];
                    if (!own || own->kind != AST_FUNC_DEF || !own->u.func.name) continue;
                    ext_mnames[ext_sym_methods + mi3] = own->u.func.name;
                    ext_mpcnts[ext_sym_methods + mi3] = own->u.func.pcnt;
                }
                int slot = ext_sym_methods + ext_own_methods;
                for (int im = 0; ext_mnames && im < s->imported_module_count; im++) {
                    ModuleSymbolTable* t = s->imported_modules[im].sym_table;
                    if (!t) continue;
                    for (int ei3 = 0; ei3 < t->extend_count; ei3++) {
                        ModuleExtendSymbol* oex = &t->extends[ei3];
                        for (int mi4 = 0; mi4 < oex->method_count && slot < ext_total_methods; mi4++) {
                            const char* nm = oex->methods[mi4].name;
                            if (!nm) continue;
                            ext_mnames[slot] = (char*)nm;
                            ext_mpcnts[slot] = oex->methods[mi4].param_count;
                            slot++;
                        }
                    }
                }
            }

            // 改写只做一次（AST 是跨实例共享的）；分析（下面 ④）每次都做 ✓
            if (!ext_already_prepared) {
            for (int ei = 0; ei < ast->u.extend_def.method_count; ei++) {
                Ast* m = ast->u.extend_def.methods[ei];
                if (!m || m->kind != AST_FUNC_DEF) continue;

                // ① 字段名 → self.字段名、裸方法名 → Struct::method(self, ...)
                transform_method_body(m->u.func.body,
                                      ext_fnames, ext_ssym->field_count,
                                      ext_mnames, ext_total_methods,
                                      ast->u.extend_def.type_name,
                                      m->u.func.params, m->u.func.pcnt,
                                      NULL, 0,                 // 关联常量：扩展方法用不到
                                      m->u.func.name,
                                      NULL, NULL, 0,
                                      ext_mpcnts, NULL);

                // ② 前置隐式 self（与 struct 方法同一套：pfx[0]="self"，类型是目标 struct）
                int new_pcnt = m->u.func.pcnt + 1;
                char** new_params = (char**)malloc(sizeof(char*) * (size_t)new_pcnt);
                TypeInfo** new_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * (size_t)new_pcnt);
                Ast** new_defaults = (Ast**)calloc((size_t)new_pcnt, sizeof(Ast*));
                if (!new_params || !new_types || !new_defaults) {
                    free(new_params); free(new_types); free(new_defaults);
                    continue;
                }
                new_params[0] = strdup("self");
                new_types[0] = type_new(TYPE_STRUCT);
                if (new_types[0]) {
                    new_types[0]->struct_name = strdup(ast->u.extend_def.type_name);
                    // ★ 2026-11-03：跨模块扩展**泛型 struct** 时，把目标类型的类型参数带上
                    //   （与 struct 分支给 self 填 generic_args 同一口径）。
                    //   此前这里只填名字 ⇒ 方法签名/方法体里的 `T` 停在 TYPE_STRUCT("T")，
                    //   在 visit_func_impl / check_undefined_type 里报「未定义的类型: T（请 use 导入）」
                    //   ——提示指向"去导入一个叫 T 的类型"，完全指不到真因（实测）。
                    //   现在自带的 generic_args 会让 visit_func_impl 用 T 解析签名、
                    //   visit_func_body 把 T 注册进作用域 ⇒ 与写在 struct 里等价。
                    if (ext_ssym->type_param_count > 0 && ext_ssym->type_param_names) {
                        new_types[0]->generic_count = ext_ssym->type_param_count;
                        new_types[0]->generic_args = (TypeInfo**)malloc(
                            sizeof(TypeInfo*) * (size_t)ext_ssym->type_param_count);
                        for (int gi = 0; new_types[0]->generic_args && gi < ext_ssym->type_param_count; gi++) {
                            TypeInfo* gp = type_new(TYPE_GENERIC_PARAM);
                            if (gp) gp->type_param_name = strdup(ext_ssym->type_param_names[gi]);
                            new_types[0]->generic_args[gi] = gp;
                        }
                    }
                }
                new_defaults[0] = NULL;
                for (int pj = 0; pj < m->u.func.pcnt; pj++) {
                    new_params[pj + 1] = m->u.func.params[pj];
                    new_types[pj + 1] = m->u.func.param_types ? m->u.func.param_types[pj] : NULL;
                    new_defaults[pj + 1] = m->u.func.param_defaults ? m->u.func.param_defaults[pj] : NULL;
                }
                free(m->u.func.params);
                free(m->u.func.param_types);
                free(m->u.func.param_defaults);
                m->u.func.params = new_params;
                m->u.func.param_types = new_types;
                m->u.func.param_defaults = new_defaults;
                m->u.func.pcnt = new_pcnt;

                // ③ 注册成 `P::paint`（与导入模块方法的键同一套 ✓；已存在则跳过）
                char ext_key[256];
                snprintf(ext_key, sizeof(ext_key), "%s::%s",
                         ast->u.extend_def.type_name, m->u.func.name);
                if (!func_table_find(&s->func_table, ext_key)) {
                    func_table_add(&s->func_table, ext_key, m);
                }
            }
            }   // end if (!ext_already_prepared)

            // ④ 方法体语义分析 —— 与 struct 方法的"阶段2"**同一入口**。
            //   缺了这一步，方法体里的形参名不会进作用域 ⇒ codegen 按名字找不到槽位
            //   ⇒ 形参恒为 nil（实测：无参方法完全正常，带参方法的第一个参数起全是 null ✓，
            //   而 VM 侧打点显示 argc/arity/R[a+1]/R[a+2] 全都对 —— 问题在被调方不在调用方）
            for (int ei2 = 0; ei2 < ast->u.extend_def.method_count; ei2++) {
                Ast* m2 = ast->u.extend_def.methods[ei2];
                if (!m2 || m2->kind != AST_FUNC_DEF) continue;
                Ast* saved_gs = s->cur_generic_struct;
                char* saved_gm = s->cur_struct_method_name;
                // 跨模块扩展的泛型解析放在方法签名的 self 上（generic_args ⇒ visit_func_impl ✓），
                //   这里不需要 cur_generic_struct（它只服务"泛型需求推断"）。
                s->cur_generic_struct = NULL;
                s->cur_struct_method_name = m2->u.func.name;
                // ★ 2026-11-04：标记"当前是跨模块 extend 的方法体"⇒ pri 检查不把 self 当"自己人"
                int saved_xm = s->in_cross_module_extend;
                s->in_cross_module_extend = 1;
                visit_func_as_struct_method(s, m2);
                s->in_cross_module_extend = saved_xm;
                s->cur_generic_struct = saved_gs;
                s->cur_struct_method_name = saved_gm;
            }

            free(ext_fnames);
            free(ext_mnames);
            free(ext_mpcnts);
            break;
        }

        case AST_STRUCT_DEF:
            // 注册 struct 类型
            {
                // 关联常量求值函数（定义在 codegen_stmt.c 中）
                extern Value ast_default_to_value(Ast* expr);
                TypeInfo* struct_type = type_new(TYPE_STRUCT);
                struct_type->struct_name = strdup(ast->u.struct_def.name);

                // ★ 2026-12-04（压测发现）：先把 `impl Cmp[int]` 的**类型实参**登记进旁路表
                //   —— `Cmp[string] c = new IntCmp()` 要在下面的赋值/实参检查里被拦住。
                //   必须在这里做：本分支是"本模块 struct 声明"的语义入口，且先于任何使用点；
                //   登记时对类型副本跑 resolve_alias_in_type（与检查点同口径）✓
                semantic_register_struct_impl_args(s, ast);

                // ★ 与 native 类型**同名**的编译期诊断（2026-09-27）：
                //   类型名两边共用同一个全局名字空间，而字段解析是"先查符号表" ⇒ 脚本定义会
                //   **静默遮蔽** native 规格：同一个名字下，字段按脚本定义解析、native 值却按
                //   native 规格解释 ⇒ 形状不一致时只有**运行期**才报错（native_struct_def_for 的
                //   "同形才复用"）。这里提前到编译期讲清楚。
                //   用**警告**而非错误：形状完全一致时是合法用法（运行期复用同一份定义）。
                //   ★ 2026-11-10（P4 enum 载荷 步 2/6）：**合成 struct**（带载荷 enum 降级）
                //     跳过这一整类"用户源码写了同名类型"的诊断 —— 用户写的是 enum，不是 struct ✓
                if (!ast->u.struct_def.is_synthetic) {
                    const NativeStructSpec* ns = native_find_struct_spec(ast->u.struct_def.name);
                    if (ns) {
                        const char* owner = (ns->module_name && ns->module_name[0]) ? ns->module_name : "?";
                        warning_add_at_fmt(WARN_NATIVE_TYPE_NAME_CLASH, ast->line, ast->column,
                                 "struct '%s' 与 native 类型同名（来自 '%s'）：字段解析会优先用你这个"
                                 "脚本定义，而 native 值按 native 规格解释 —— 形状不一致时运行期会"
                                 "直接报错。建议改名（如 'My%s'），或 `use %s.%s` 直接用 native 类型",
                                 ast->u.struct_def.name, owner,
                                 ast->u.struct_def.name, owner, ast->u.struct_def.name);
                    }
                }

                // ★ 2026-10-14 新增：与**已导入模块导出的** struct 撞名 ⇒ 警告
                //   为什么必须（实测**静默错值** ✗）：字段索引是编译期按"本文件看得见的那份
                //   struct 定义"算出来的**常量**，而对象是按**定义它的那个模块**的布局创建的
                //   ⇒ 两个同名 struct 字段顺序不同时，读 `s.name` 会拿到 `s.count` 的槽 ✗
                //   实测（两个 Session，字段同名、顺序相反）：`name = 7` / `count = from_a`
                //   —— **一个字都不报错** ✓✗
                //   现场：用户的文件里定义了 `struct Session`，同时又 import 了 LenoWeb
                //   （`web_net.leno` 也 `export struct Session`）⇒ 静默读错字段（用户实测踩到 ✓）。
                //   ⚠ 同族检查此前只覆盖 **native 类型**（WARN_NATIVE_TYPE_NAME_CLASH）
                //     ⇒ "脚本 struct 撞脚本 struct"这一格是空的 ✗
                //   判据：本文件 import 的模块符号表里能查到同名 struct ⇒ 警告（每个定义最多报一次 ✓）
                //   （显式 `use 模块.X` 的场景会先撞"重复定义"报错 ⇒ 走不到这里 ✓）
                if (!ast->u.struct_def.is_synthetic && s->imported_module_count > 0) {
                    for (int im = 0; im < s->imported_module_count; im++) {
                        ImportedModuleInfo* mi = &s->imported_modules[im];
                        if (!mi->sym_table || mi->load_failed) continue;
                        ModuleStructSymbol* ssym = module_symbol_table_find_struct(
                            mi->sym_table, ast->u.struct_def.name);
                        if (!ssym) continue;

                        // ★ 形状比对 —— 决定"报错"还是"只警告"（2026-10-14）：
                        //   判据 = 字段**数量 + 逐字段名（顺序敏感）**（类型不比：名字序列已足以
                        //   区分"碰巧同形"与"必然错位"，而误报错误比漏报更烦人 ✓）
                        //   · **异形** ⇒ 字段索引必然错位 ⇒ **静默读错值** ⇒ **报错**（本次核心判断 ✓）
                        //   · **同形** ⇒ 两个定义碰巧一样、可能是有意重用 ⇒ **警告**
                        //     （与 native 那条 WARN_NATIVE_TYPE_NAME_CLASH 同口径 ✓）
                        //   ⚠ 符号表没记字段（老缓存 / 只有数量）⇒ 判不了 ⇒ 退回警告（宁轻勿误报错 ✓）
                        int same_shape = (ssym->field_count == ast->u.struct_def.field_count);
                        int shape_known = (ssym->field_count == 0) || (ssym->fields != NULL);
                        if (same_shape && ssym->fields != NULL && ast->u.struct_def.field_names != NULL) {
                            for (int fi = 0; fi < ssym->field_count; fi++) {
                                const char* an = ssym->fields[fi].name;
                                const char* bn = ast->u.struct_def.field_names[fi];
                                if (!an || !bn || strcmp(an, bn) != 0) { same_shape = 0; break; }
                            }
                        }
                        const char* alias = mi->alias ? mi->alias : "?";
                        if (shape_known && !same_shape) {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                "struct '%s' 与已导入模块 '%s' 导出的同名 struct **字段布局不一致**"
                                "（本文件 %d 个字段 / 对方 %d 个，或顺序不同）⇒ 字段索引按本文件这份算、"
                                "对象却按对方的布局存 ⇒ **读 A 的字段会拿到 B 的值**，而且运行期"
                                "**不会有任何报错** ✗。请改名（如 'My%s'），或 `use %s.%s` 明确用对方那个 ✓",
                                ast->u.struct_def.name, alias,
                                ast->u.struct_def.field_count, ssym->field_count,
                                ast->u.struct_def.name, alias, ast->u.struct_def.name);
                        } else {
                            warning_add_at_fmt(WARN_STRUCT_NAME_CLASH, ast->line, ast->column,
                                "struct '%s' 与已导入模块 '%s' 导出的同名 struct 撞名（形状一致）——"
                                "当前能跑，但**任一方改了字段就会静默读错值** ✗（实测：两边字段同名、顺序"
                                "不同时，读 A 的字段会拿到 B 的值且全无报错）。建议改名（如 'My%s'）✓",
                                ast->u.struct_def.name, alias, ast->u.struct_def.name);
                        }
                        break;
                    }
                }

                // 泛型 struct：将字段类型中的泛型参数标记为 TYPE_GENERIC_PARAM
                if (ast->u.struct_def.type_param_count > 0 && ast->u.struct_def.type_params) {
                    for (int i = 0; i < ast->u.struct_def.field_count; i++) {
                        resolve_generic_in_type(ast->u.struct_def.field_types[i],
                            ast->u.struct_def.type_params, ast->u.struct_def.type_param_constraints, ast->u.struct_def.type_param_count);
                    }
                    // ★ 2026-10-03：**方法签名**也要解析（此前只解析了字段 ✗）
                    //   不解析的后果：方法参数/返回里的 T 停在"TYPE_STRUCT 占位"表示、且**不带约束**
                    //   —— 实测（调试打印）：`struct Cell[T: int]` 的方法体里 arg_cons=null、
                    //     method_cons0=null，只有接收者声明表里有约束 ⇒ 只能靠各处兜底 ✗；
                    //   解析后：`T` 统一成 TYPE_GENERIC_PARAM + constraint_name ✓
                    //   （那一批"只认 TYPE_GENERIC_PARAM"的判据在方法参数上也因此受益 ✓）
                    for (int mi = 0; mi < ast->u.struct_def.method_count; mi++) {
                        Ast* ma = ast->u.struct_def.methods[mi];
                        if (!ma || ma->kind != AST_FUNC_DEF) continue;
                        for (int pi = 0; pi < ma->u.func.pcnt; pi++) {
                            resolve_generic_in_type(ma->u.func.param_types[pi],
                                ast->u.struct_def.type_params, ast->u.struct_def.type_param_constraints,
                                ast->u.struct_def.type_param_count);
                        }
                        resolve_generic_in_type(ma->u.func.return_type,
                            ast->u.struct_def.type_params, ast->u.struct_def.type_param_constraints,
                            ast->u.struct_def.type_param_count);
                    }
                }

                // 先验证所有字段类型是否有效（在注册 struct 之前）
                for (int i = 0; i < ast->u.struct_def.field_count; i++) {
                    TypeInfo* field_type = ast->u.struct_def.field_types[i];

                    // ★ 解析字段类型中的 alias（如 Color = int）
                    //   跨模块 use 导入的 alias 在 parser 阶段可能未传导到 parser alias 表，
                    //   导致字段类型保留为 TYPE_STRUCT + struct_name="Color"。
                    //   此处与函数参数/变量声明一样调用 resolve_alias_in_type，
                    //   通过语义作用域中注册的 SYM_TYPE 符号解析为底层类型。
                    if (field_type) {
                        resolve_alias_in_type(s, &ast->u.struct_def.field_types[i], ast->line);
                        field_type = ast->u.struct_def.field_types[i]; // resolve 后指针可能变
                    }

                    // struct 字段不能使用 var 或 any，必须有具体类型
                    if (field_type && (field_type->kind == TYPE_INFER || field_type->kind == TYPE_ANY)) {
                        const char* kind_str = (field_type->kind == TYPE_INFER) ? "var" : "any";
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                 "struct '%s' 的字段 '%s' 不能使用 %s，必须使用具体类型",
                                 ast->u.struct_def.name, ast->u.struct_def.field_names[i], kind_str);
                    }

                    // 如果字段类型是 struct/clib/cstruct/face，验证是否已定义
                    if (field_type && field_type->struct_name) {
                        int is_named_type = (field_type->kind == TYPE_STRUCT ||
                                            field_type->kind == TYPE_CLIB ||
                                            field_type->kind == TYPE_CSTRUCT ||
                                            field_type->kind == TYPE_FACE);
                        if (!is_named_type && field_type->kind == TYPE_STRUCT) is_named_type = 1;
                        if (is_named_type) {
                            // 允许自引用（struct 包含自身类型的字段，如链表节点）
                            if (strcmp(field_type->struct_name, ast->u.struct_def.name) != 0) {
                                // 检查引用的类型是否已定义
                                Symbol* ref_type = scope_resolve(s->current, field_type->struct_name);
                                if (!ref_type && semantic_native_struct_known(field_type->struct_name)) {
                                    // native struct 兜底（v3.2.5）：脚本 struct 的字段可以是
                                    //   `DirInfo` / `DirEntry`（字段表由 native 规格提供，
                                    //   与运行期 ObjStructDef 同源）
                                } else if (!ref_type || !ref_type->type ||
                                    (ref_type->type->kind != TYPE_STRUCT &&
                                     ref_type->type->kind != TYPE_CLIB &&
                                     ref_type->type->kind != TYPE_CSTRUCT &&
                                     ref_type->type->kind != TYPE_FACE)) {
                                    char hint[BUFFER_MEDIUM];
                                    // ★ 2026-10-10：提示走共享实现 ⇒ 会去已导入模块里找它 ✓
                                    semantic_undefined_type_hint(s, field_type->struct_name, hint, sizeof(hint));
                                    error_add_at_fmt(ERR_UNDEFINED_VAR, ast->line, ast->column,
                                             "%s: struct '%s' 的字段 '%s' 使用了未定义的类型 '%s'%s",
                                             "未定义的类型", ast->u.struct_def.name,
                                             ast->u.struct_def.field_names[i],
                                             field_type->struct_name, hint);
                                } else if (ref_type->type->kind == TYPE_CLIB) {
                                    // 修正字段类型为 TYPE_CLIB
                                    field_type->kind = TYPE_CLIB;
                                } else if (ref_type->type->kind == TYPE_CSTRUCT) {
                                    field_type->kind = TYPE_CSTRUCT;
                                } else if (ref_type->type->kind == TYPE_FACE) {
                                    field_type->kind = TYPE_FACE;
                                }
                            }
                        }
                    }
                }

                // 注册到符号表（或更新已预注册的符号）
                SymKind kind;
                if (s->current && s->current->parent == NULL) {
                    // 根作用域：模块模式下使用 SYM_MODULE，否则使用 SYM_GLOBAL
                    kind = s->is_module ? SYM_MODULE : SYM_GLOBAL;
                } else {
                    kind = SYM_LOCAL;
                }

                // 同名冲突标记：跨种类重名或同类重复定义时置 1。
                // 四张类型表（struct/cstruct/enum/face）统一策略——**报错后不再写入全局定义表**，
                // 否则一个非法定义会留在表里，被后续 *_def_find / struct_def_find 取到并派生次级错误。
                int struct_dup = 0;

                // 先检查是否已经预注册
                Symbol* sym = scope_resolve_local(s->current, ast->u.struct_def.name);
                if (sym && sym->type && sym->type->kind == TYPE_STRUCT) {
                    // 同名同种类：既可能是"预注册占位"（同一条声明），也可能是"源码里又写了
                    // 一条"。type_decl_ast 记的是该符号归哪条声明：为空 = 预注册刚建的、主阶段
                    // 还没认领，故必是同一条声明；已有值且不等于当前 AST，就是真的又声明了一次。
                    // 此前这里只看 kind 就无条件复用，于是 `struct E1 {..}` 写两遍静默通过，
                    // 且第二份把第一份的字段整份顶掉（直到用 E1.x 才报"没有字段 x"，归因跑偏）。
                    if (sym->type_decl_ast && sym->type_decl_ast != (const void*)ast) {
                        error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                                         "struct '%s' 重复定义", ast->u.struct_def.name);
                        type_free(struct_type);
                        break;  // 不更新符号、不写全局定义表
                    }
                    // 已预注册（或同一条声明重复进入），更新现有符号
                    type_free(sym->type);
                    sym->type = struct_type;
                    sym->type_decl_ast = ast;
                } else {
                    // 未注册，创建新符号
                    sym = scope_define(s->current, ast->u.struct_def.name, kind);
                    if (sym) sym->type_decl_ast = ast;
                }

                if (sym) {
                    sym->type = struct_type;

                    // ★ 2026-11-10（P3）：字段数上限从 255 抬到 **65535**。
                    //   历史：2026-11-04 这里报"最多 255 个字段"，两个原因各自独立：
                    //     ① 字段索引挤在 OP_*_FIELD 的 C 字段（8 位）；
                    //     ② `OP_STRUCT_DEF` 的元数据用 u8 写字段数（>255 会静默截断成别的数）。
                    //   现在 ①由宽索引指令（OP_GET_FIELD_W / OP_SET_FIELD_W /
                    //   OP_GET_FIELD_FAST_W / OP_GET_FIELD_ADDR_W，C=0 + 紧随 EXTRAARG 的 24 位索引）
                    //   解决，②由 u16 字段数解决 ⇒ 真正的上限变成 u16 的 65535。
                    //   codegen 侧只剩"寄存器号 > 255"那条老限制（那是另一件事，见 P3 后半）。
                    //   ⚠ field_count 不含方法（方法在 methods[] 里、走独立的方法表）✓
                    if (ast->u.struct_def.field_count > 65535) {
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                         "struct '%s' 有 %d 个字段，超出上限（最多 65535 个）："
                                         "字段数在 struct 定义头里是 u16；请拆成几个小 struct"
                                         "（或把其中一部分状态放到模块级变量 / 另一个结构体里）",
                                         ast->u.struct_def.name, ast->u.struct_def.field_count);
                    }
                    // 方法数也是 u8 编码：>255 会同样静默截断（struct 体内的方法；extend 的不占这个数）
                    // ⚠ 本文件的 `extend`（不写模块名）也会**并进 methods**、同样占这个上限；
                    //   此前处方只说「请用 extend 挂」——而用户往往已经用了 extend（实测 200 个
                    //   struct 方法 + 100 个同文件 extend ⇒ 报「定义了 300 个方法」却让再写 extend ✗）。
                    //   真正能绕开该上限的是**跨模块** `extend 模块名.类型`（运行期 OP_STRUCT_EXTEND 追加，
                    //   实测 200 + 100 跨模块扩展共 300 个方法可正常调用 ✓）。
                    if (ast->u.struct_def.method_count > 255) {
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                         "struct '%s' 定义了 %d 个方法，超出上限（最多 255 个）："
                                         "方法数在 struct 定义头里是 1 字节；本文件的 `extend`（不写模块名）"
                                         "也会并进这里、同样占这个上限。请把一部分方法改成**跨模块** "
                                         "`extend 模块名.类型`（运行期追加，不受此限），或拆成几个 struct",
                                         ast->u.struct_def.name, ast->u.struct_def.method_count);
                    }
                    // ★ 2026-11-04：struct 的**关联常量数 / impl 数 / 泛型参数数**也都是 u8 编码
                    //   （codegen 的 OP_STRUCT_DEF 依次 `cw_u8(const_count)` / `impl_count` /
                    //   `type_param_count`）⇒ >255 静默截断，后面的元数据被当成字节码
                    //   （实测 256 个 const：--check 全绿，运行报「内存反序列化失败(6)」✗）。
                    if (ast->u.struct_def.const_count > 255) {
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                         "struct '%s' 有 %d 个关联常量，超出上限（最多 255 个）："
                                         "常量数在 struct 定义头里是 1 字节，超出会截断（运行期反序列化失败）；"
                                         "请拆成多个 struct，或改用模块级 const",
                                         ast->u.struct_def.name, ast->u.struct_def.const_count);
                    }
                    if (ast->u.struct_def.impl_count > 255) {
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                         "struct '%s' 有 %d 个 impl，超出上限（最多 255 个）："
                                         "impl 数在 struct 定义头里是 1 字节，超出会截断（运行期反序列化失败）；"
                                         "请把 impl 拆到多个 struct / 多个文件",
                                         ast->u.struct_def.name, ast->u.struct_def.impl_count);
                    }
                    if (ast->u.struct_def.type_param_count > 255) {
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                         "struct '%s' 有 %d 个泛型参数，超出上限（最多 255 个）："
                                         "泛型参数数在 struct 定义头里是 1 字节，超出会截断（运行期反序列化失败）；"
                                         "请用更少类型参数（或把它们收进一个类型）",
                                         ast->u.struct_def.name, ast->u.struct_def.type_param_count);
                    }

                    // 预扫描阶段可能已给该符号填过一份字段元数据 ⇒ 覆盖前先释放旧副本
                    symbol_release_type_meta(sym);

                    // 存储 struct 字段信息
                    sym->struct_field_count = ast->u.struct_def.field_count;
                    sym->struct_field_names = (char**)malloc(sizeof(char*) * ast->u.struct_def.field_count);
                    sym->struct_field_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * ast->u.struct_def.field_count);
                    sym->struct_field_null_default = (int*)malloc(sizeof(int) * ast->u.struct_def.field_count);

                    for (int i = 0; i < ast->u.struct_def.field_count; i++) {
                        sym->struct_field_names[i] = strdup(ast->u.struct_def.field_names[i]);
                        sym->struct_field_types[i] = type_copy(ast->u.struct_def.field_types[i]);
                        // 检查字段默认值是否为 null
                        if (ast->u.struct_def.field_defaults[i] &&
                            ast->u.struct_def.field_defaults[i]->kind == AST_NULL) {
                            sym->struct_field_null_default[i] = 1;
                        } else if (!ast->u.struct_def.field_defaults[i] &&
                                   ast->u.struct_def.field_types[i]->nullable) {
                            // nullable 字段无显式默认值时，默认为 null
                            sym->struct_field_null_default[i] = 1;
                        } else {
                            sym->struct_field_null_default[i] = 0;
                        }

                        // ★ 标量字段未显式初始化 ⇒ 运行时是 **null**（不是 0 ✗）
                        //   实测：`struct S { int k }` 里 k + 1 直接报「null 不能参与运算」✗。
                        //   Array 字段自动成空数组 ✓、Ptr 自动 null ✓（都安全 ✓），只有标量最坑 ✗
                        //   ⇒ 给一条编译期警告 ✓（可空标量字段 `int? k` 是显式选择 null，跳过 ✓）
                        {
                            TypeInfo* ftt = ast->u.struct_def.field_types[i];
                            int fld_line = ast_struct_field_line(ast, i);   // ★ 字段自己那一行
                            // ⚠ `TYPE_ENUM` 也算标量（2026-10-12 补）：口径「枚举 = int」⇒
                            //   `struct S { E mode }` 与 `struct S { int k }` 是同一个坑（运行期是 null ✗），
                            //   此前枚举这半边**漏报**（实测：int 字段有警告、枚举字段没有 ✗）
                            int is_scalar = ftt && (ftt->kind == TYPE_INT || ftt->kind == TYPE_FLOAT ||
                                                    ftt->kind == TYPE_BOOL || ftt->kind == TYPE_STRING ||
                                                    ftt->kind == TYPE_ENUM);
                            //   ★ 2026-11-10（P4 enum 载荷 步 2/6）：合成 struct 的字段（tag/p0…）
                            //     是编译器造的，不该让用户去"补初值" ⇒ 跳过这条警告 ✓
                            if (!ast->u.struct_def.is_synthetic &&
                                is_scalar && !ftt->nullable && !ast->u.struct_def.field_defaults[i]) {
                                if (ftt->kind == TYPE_ENUM) {
                                    // 枚举字段的初值示例**不能**沿用 `= 0`（枚举没有这种写法 ✗）⇒
                                    //   用枚举名 + 成员示例（枚举名就在 struct_name 里 ✓）；可空写法同理 ✓
                                    const char* en = ftt->struct_name ? ftt->struct_name : "枚举名";
                                    warning_add_at_fmt(WARN_FIELD_NO_INIT, fld_line, 1,
                                             "struct '%s' 的字段 '%s' 未显式初始化 —— 标量字段默认是 null（不是 0），"
                                             "参与运算会直接报错；请写明初值（如 '%s %s = %s.某个成员'）"
                                             "或改用可空类型 '%s? %s'",
                                             ast->u.struct_def.name, ast->u.struct_def.field_names[i],
                                             en, ast->u.struct_def.field_names[i], en, en,
                                             ast->u.struct_def.field_names[i]);
                                } else {
                                    // ★ 2026-11-05：初值建议按字段类型给**能编译**的字面量 ——
                                    //   原来一律写 "= 0"，于是 string 字段被建议成 `string b = 0` ✗
                                    const char* init_lit = "0";
                                    if (ftt->kind == TYPE_FLOAT) init_lit = "0.0";
                                    else if (ftt->kind == TYPE_BOOL) init_lit = "false";
                                    else if (ftt->kind == TYPE_STRING) init_lit = "\"\"";
                                    warning_add_at_fmt(WARN_FIELD_NO_INIT, fld_line, 1,
                                             "struct '%s' 的字段 '%s' 未显式初始化 —— 标量字段默认是 null（不是 0），"
                                             "参与运算会直接报错；请写明初值（如 '%s %s = %s'）或改用可空类型 '%s? %s'",
                                             ast->u.struct_def.name, ast->u.struct_def.field_names[i],
                                             type_kind_to_string(ftt->kind), ast->u.struct_def.field_names[i], init_lit,
                                             type_kind_to_string(ftt->kind), ast->u.struct_def.field_names[i]);
                                }
                            }
                        }

                        // ★ M4（2026-10-11）：字段名撞上**模块别名** ⇒ 遮蔽告警 ✓
                        //   放在这里正好：字段名与 import 别名都已知 ✓（实测复现见 M4 文档 ✓）
                        //   （合成 struct 的 tag/p0… 不是用户写的名字 ⇒ 跳过 ✓）
                        if (!ast->u.struct_def.is_synthetic) {
                            semantic_check_alias_shadow(s, ast->u.struct_def.field_names[i], "字段",
                                                        ast_struct_field_line(ast, i), 1);
                        }
                    }

                    // 存储泛型类型参数信息
                    if (ast->u.struct_def.type_param_count > 0 && ast->u.struct_def.type_params) {
                        sym->struct_type_param_count = ast->u.struct_def.type_param_count;
                        sym->struct_type_params = (char**)malloc(sizeof(char*) * ast->u.struct_def.type_param_count);
                        for (int i = 0; i < ast->u.struct_def.type_param_count; i++) {
                            sym->struct_type_params[i] = strdup(ast->u.struct_def.type_params[i]);
                        }
                        // ★ 2026-11-07：约束名一并登记（`new B[int]` 校验用）
                        if (ast->u.struct_def.type_param_constraints) {
                            sym->struct_type_param_constraints =
                                (char**)calloc((size_t)ast->u.struct_def.type_param_count, sizeof(char*));
                            for (int i = 0; i < ast->u.struct_def.type_param_count; i++) {
                                if (ast->u.struct_def.type_param_constraints[i]) {
                                    sym->struct_type_param_constraints[i] =
                                        strdup(ast->u.struct_def.type_param_constraints[i]);
                                }
                            }
                        }
                    }
                } else {
                    // 检查是否已经被定义为其他类型（cstruct/enum/face）
                    Symbol* existing = scope_resolve_local(s->current, ast->u.struct_def.name);
                    if (existing && existing->type) {
                        if (existing->type->kind == TYPE_CSTRUCT) {
                            error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                                "类型 '%s' 已经定义为 cstruct，不能重复定义为 struct", ast->u.struct_def.name);
                        } else if (existing->type->kind == TYPE_ENUM) {
                            error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                                "类型 '%s' 已经定义为 enum，不能重复定义为 struct", ast->u.struct_def.name);
                        } else if (existing->type->kind == TYPE_FACE) {
                            error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                                "类型 '%s' 已经定义为 face，不能重复定义为 struct", ast->u.struct_def.name);
                        } else {
                            error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                                "struct '%s' 重复定义", ast->u.struct_def.name);
                        }
                    } else {
                        error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                            "struct '%s' 重复定义", ast->u.struct_def.name);
                    }
                    struct_dup = 1;
                }

                // 处理关联常量：语义检查 + 求值存入 ObjStructDef
                // 必须在字段默认值之前处理，以便字段初始化器可以引用 StructName.CONST
                if (ast->u.struct_def.const_count > 0 && ast->u.struct_def.const_values) {
                    ObjStructDef* cdef = struct_def_find(ast->u.struct_def.name);
                    if (cdef) {
                        cdef->const_count = ast->u.struct_def.const_count;
                        cdef->const_names = (char**)malloc(sizeof(char*) * cdef->const_count);
                        cdef->const_values = (Value*)calloc(cdef->const_count, sizeof(Value));
                        for (int ci = 0; ci < cdef->const_count; ci++) {
                            // 语义检查常量表达式
                            if (ast->u.struct_def.const_values[ci]) {
                                visit(s, ast->u.struct_def.const_values[ci]);
                                // 求值为常量 Value
                                Value cv = ast_default_to_value(ast->u.struct_def.const_values[ci]);
                                if (val_is_null(cv) && ast->u.struct_def.const_values[ci]->kind != AST_NULL) {
                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                        "struct '%s' 的关联常量 '%s' 不是常量表达式（仅支持数字、字符串、bool、null、数组字面量、字典字面量）",
                                        ast->u.struct_def.name, ast->u.struct_def.const_names[ci]);
                                }
                                cdef->const_values[ci] = cv;
                            } else {
                                cdef->const_values[ci] = val_null();
                            }
                            cdef->const_names[ci] = strdup(ast->u.struct_def.const_names[ci]);
                        }
                    }
                }

                // 处理默认值表达式（在关联常量之后，以便字段初始化器可引用 StructName.CONST）
                // 先将字段初始化器中的裸常量名转换为 StructName.CONST（AST_MODULE_ACCESS）
                // 传 NULL/0 给 field_names 和 method_names，只转换常量名，不转换字段/方法引用
                if (ast->u.struct_def.const_count > 0) {
                    for (int i = 0; i < ast->u.struct_def.field_count; i++) {
                        if (ast->u.struct_def.field_defaults[i]) {
                            transform_method_body(ast->u.struct_def.field_defaults[i],
                                NULL, 0, NULL, 0, ast->u.struct_def.name,
                                NULL, 0, ast->u.struct_def.const_names, ast->u.struct_def.const_count, NULL,
                                NULL, NULL, 0,
                                NULL, NULL);
                        }
                    }
                }
                for (int i = 0; i < ast->u.struct_def.field_count; i++) {
                    if (ast->u.struct_def.field_defaults[i]) {
                        visit(s, ast->u.struct_def.field_defaults[i]);
                        // ★ 2026-11-08：字段默认值的**类型**必须与字段类型兼容。
                        //   此前 `struct P { int x = "a" }` **零诊断**，实例里真的装着字符串
                        //   （实测 `print(p.x)` 打出 `a` ✗）⇒ 后面按 int 用时才炸，且离现场很远 ✗
                        if (ast->u.struct_def.field_types && ast->u.struct_def.field_types[i]) {
                            // ★ 2026-11-18（F2·L1）：字段默认值是 null、而字段类型非可空且非句柄 ⇒ 警告
                            //   （`struct B { P inner = null }` 之后每个实例的 inner 都是 null，
                            //     取字段直接运行期报错 —— 与变量那条同口径 ✓）
                            check_null_literal(ast->u.struct_def.field_defaults[i],
                                              ast->u.struct_def.field_types[i],
                                              "字段", ast->u.struct_def.field_names[i]);
                            TypeInfo* ft = ast->u.struct_def.field_types[i];
                            TypeInfo* dt = infer_expr_type(s, ast->u.struct_def.field_defaults[i]);
                            // ⚠ 这里**不要**再单独放行 null：哪些类型能取 null 统一由
                            //   `type_is_compatible`（src/type.c 的 kind_accepts_null_ref）判定。
                            //   2026-11-08 之前此处有一份局部名单，结果是"字段默认值能写 null、
                            //   局部变量/赋值/实参却不能"，同一个 null 换位置就换答案 ✗
                            if (dt && !type_is_compatible(ft, dt)) {
                                // ⚠ type_to_string 返回**共享静态缓冲** ⇒ 不能在同一句里调两次
                                //   （否则两个占位符都变成后一个的类型名，实测报 "int / int" ✗）
                                char ft_buf[128], dt_buf[128];
                                snprintf(ft_buf, sizeof(ft_buf), "%s", type_to_string(ft));
                                snprintf(dt_buf, sizeof(dt_buf), "%s", type_to_string(dt));
                                if (dt->kind == TYPE_INT &&
                                    (ft->kind == TYPE_STRING || ft->kind == TYPE_BOOL)) {
                                    // ★ 历史写法 `string s = 0` / `bool b = 0` 全仓有几十处
                                    //   （原意多半是"给个零值"）⇒ **降为警告**：不打断编译，
                                    //   但说清数值会被原样当作字段初值、并给出正确字面量 ✓
                                    warning_add_at_fmt(WARN_FIELD_DEFAULT_TYPE,
                                        ast->u.struct_def.field_defaults[i]->line,
                                        ast->u.struct_def.field_defaults[i]->column,
                                        "struct '%s' 的字段 '%s' 默认值类型不匹配：字段类型 '%s'，"
                                        "默认值却是 '%s' —— 这个数值会被原样当成初值；"
                                        "请写 '%s' 字面量（%s）",
                                        ast->u.struct_def.name, ast->u.struct_def.field_names[i],
                                        ft_buf, dt_buf, ft_buf,
                                        ft->kind == TYPE_STRING ? "如 \"\" / \"x\"" : "如 false / true");
                                } else {
                                    error_add_at_fmt(ERR_TYPE_MISMATCH,
                                        ast->u.struct_def.field_defaults[i]->line,
                                        ast->u.struct_def.field_defaults[i]->column,
                                        "struct '%s' 的字段 '%s' 默认值类型不匹配：字段类型 '%s'，实际默认值 '%s'",
                                        ast->u.struct_def.name, ast->u.struct_def.field_names[i],
                                        ft_buf, dt_buf);
                                }
                            }
                            // ★ 2026-12-04（压测）：泛型字段的**具体**默认值无法保证对任意类型实参成立。
                            //   `struct Box[T] { T v = 0 }` 的上面那条兼容检查走 type_is_compatible(T, int)，
                            //   TYPE_GENERIC_PARAM 对任何类型都放行 ⇒ 零诊断；但 `new Box[string]()` 的字段
                            //   里会装 int 0，`string s = b.v` 仍按 string 静态通过（实测打出 "0" ✗）。
                            //   口径：声明类型含类型参数时，默认值只能取 null / 空容器（`[]` / `{}`）——
                            //   这两类对任意 T 都不会装出"静态类型说谎"的值；其它具体值一律编译期拒绝。
                            if (dt && type_utils_mentions_generic_param(ft) &&
                                !type_utils_is_generic_default_safe(dt)) {
                                char gft_buf[128], gdt_buf[128];
                                snprintf(gft_buf, sizeof(gft_buf), "%s", type_to_string(ft));
                                snprintf(gdt_buf, sizeof(gdt_buf), "%s", type_to_string(dt));
                                error_add_at_fmt(ERR_TYPE_MISMATCH,
                                    ast->u.struct_def.field_defaults[i]->line,
                                    ast->u.struct_def.field_defaults[i]->column,
                                    "泛型 struct '%s' 的字段 '%s' 类型是 '%s'（含类型参数），"
                                    "默认值却是具体类型 '%s' —— 这个默认值只对部分类型实参成立，"
                                    "实例化成别的类型时字段里会静默装着不匹配的值；"
                                    "请去掉默认值、在 new 时按字段赋值，或改用 null / 空容器（[] / {}）",
                                    ast->u.struct_def.name, ast->u.struct_def.field_names[i],
                                    gft_buf, gdt_buf);
                            }
                            if (dt) type_free(dt);
                        }
                    }
                }

                // 处理方法定义：分两阶段
                // ★ 诊断用「同名歧义表」（2026-09-30）：本 struct 的方法名中，哪些**还能按裸名调用到**
                //   全局/模块函数（scope_resolve 命中 SYM_GLOBAL_FUNC/SYM_MODULE ⇒ 裸名确实可调用 ✓），
                //   并记下那个函数的形参个数。方法体内的裸 `NAME(...)` 会被优先解析成**方法** ⇒
                //   个数两边都吻合时两种解释都成立（静默走错目标 ✗）⇒ 由 transform 报 [同名歧义] ✓
                //   ⚠ 用 scope_resolve 而不是 func_table_find 单独判：前者才是"这个裸名在这里到底
                //     能不能调到东西"的口径（能挡掉同名但不可裸调的库函数，少误报 ✓）
                char** amb_names = NULL;
                int*   amb_pcnts = NULL;
                int*   amb_meth_pcnts = NULL;   // ★ 撞名**方法自己**的形参个数（配合个数闸门 ✓）
                int    amb_count = 0;
                if (ast->u.struct_def.method_count > 0) {
                    amb_names = (char**)malloc(sizeof(char*) * ast->u.struct_def.method_count);
                    amb_pcnts = (int*)malloc(sizeof(int) * ast->u.struct_def.method_count);
                    amb_meth_pcnts = (int*)malloc(sizeof(int) * ast->u.struct_def.method_count);
                }
                for (int m = 0; amb_names && m < ast->u.struct_def.method_count; m++) {
                    Ast* ma = ast->u.struct_def.methods[m];
                    if (!ma || ma->kind != AST_FUNC_DEF || !ma->u.func.name) continue;
                    Symbol* sym = scope_resolve(s->current, ma->u.func.name);
                    if (!sym || (sym->kind != SYM_GLOBAL_FUNC && sym->kind != SYM_MODULE)) continue;
                    Ast* gf = func_table_find(&s->func_table, ma->u.func.name);
                    if (!gf || gf->kind != AST_FUNC_DEF) continue;
                    // ★★ 2026-10-10 改：**不再只收"个数相同"的** ✗
                    //   旧口径（`if (gf->u.func.pcnt != ma->u.func.pcnt) continue;`）有个致命副作用：
                    //   个数**不同**时（= 裸调用其实只可能是那个函数的 ✓）既不收进表、也没人管 ⇒
                    //   裸调用照样被"方法优先"劫持 ⇒ 报“参数过多”或**静默调错目标** ✗
                    //   （上游 LenoSDL3 那次「打包后句柄下发静默失效」+ 本仓 10 组同名撞车 ✓）
                    //   现在**全收** ✓：个数闸门（semantic_visit_method.c）拿它判"这行调用到底更像哪一个" ✓；
                    //   下面的歧义告警自带"两边个数都吻合"的条件 ✓ ⇒ 告警语义与从前逐字一致 ✓
                    //   ⚠ 两列含义别搞混：amb_pcnts = 同名**函数**的个数 ✓、amb_meth_pcnts = **方法**自己的 ✓
                    amb_names[amb_count] = ma->u.func.name;
                    amb_pcnts[amb_count] = gf->u.func.pcnt;
                    amb_meth_pcnts[amb_count] = ma->u.func.pcnt;
                    amb_count++;
                }
                // ★★ 2026-10-10：方法名表 / 形参个数表**必须在"逐个方法补 self"之前**就建好 ✓
                //   为什么：下面阶段1 每处理完一个方法就把它的 `u.func.pcnt` **+1**（补隐式 self ✓）
                //   ⇒ 若在循环内部建表，**前面已处理过的方法**读到的是"形参个数 + 1" ✗
                //   （实测：`func poke(Widget c)` 被闸门读成 2 ✗ ⇒ 判据失效、劫持照旧 ✗）
                //   这里一律在进循环前读，此时每个 pcnt 都还是"声明里写的那个" ✓
                char** method_names = NULL;
                int*   method_pcounts = NULL;      // 与 method_names 平行：各方法声明的形参个数 ✓
                int    method_count = ast->u.struct_def.method_count;
                if (method_count > 0) {
                    method_names = (char**)malloc(sizeof(char*) * method_count);
                    method_pcounts = (int*)malloc(sizeof(int) * method_count);
                    for (int m = 0; m < method_count; m++) {
                        Ast* mi = ast->u.struct_def.methods[m];
                        method_names[m] = (mi && mi->u.func.name) ? mi->u.func.name : NULL;
                        method_pcounts[m] = (mi && mi->kind == AST_FUNC_DEF) ? mi->u.func.pcnt : -1;
                    }
                }
                // 阶段1：准备所有方法（转换方法体、添加self参数、注册到函数表）
                for (int i = 0; i < ast->u.struct_def.method_count; i++) {
                    Ast* method_ast = ast->u.struct_def.methods[i];
                    if (method_ast && method_ast->kind == AST_FUNC_DEF) {
                        // 1. 转换方法体：将字段名访问转换为 self.字段名，方法名调用转换为 self.方法名
                        transform_method_body(method_ast->u.func.body, ast->u.struct_def.field_names, ast->u.struct_def.field_count, method_names, method_count, ast->u.struct_def.name,
                            method_ast->u.func.params, method_ast->u.func.pcnt, ast->u.struct_def.const_names, ast->u.struct_def.const_count,
                            method_ast->u.func.name,   // 本方法名（诊断用：判裸调用是否与自身同名 ⇒ 自递归 ✓）
                            amb_names, amb_pcnts, amb_count,   // 同名表（见上 ✓）
                            method_pcounts, amb_meth_pcnts);   // ★ 个数闸门的两张表 ✓

                        // 2. 添加隐式 self 参数作为第一个参数
                        int new_pcnt = method_ast->u.func.pcnt + 1;
                        char** new_params = (char**)malloc(sizeof(char*) * new_pcnt);
                        TypeInfo** new_param_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * new_pcnt);
                        Ast** new_param_defaults = (Ast**)calloc(new_pcnt, sizeof(Ast*));

                        new_params[0] = strdup("self");
                        new_param_types[0] = type_new(TYPE_STRUCT);
                        new_param_types[0]->struct_name = strdup(ast->u.struct_def.name);
                        // 携带泛型类型参数（如 Calc[T] 的 T）
                        if (ast->u.struct_def.type_param_count > 0 && ast->u.struct_def.type_params) {
                            new_param_types[0]->generic_count = ast->u.struct_def.type_param_count;
                            new_param_types[0]->generic_args = (TypeInfo**)malloc(sizeof(TypeInfo*) * ast->u.struct_def.type_param_count);
                            for (int gi = 0; gi < ast->u.struct_def.type_param_count; gi++) {
                                TypeInfo* gp = type_new(TYPE_GENERIC_PARAM);
                                gp->type_param_name = strdup(ast->u.struct_def.type_params[gi]);
                                new_param_types[0]->generic_args[gi] = gp;
                            }
                        }
                        new_param_defaults[0] = NULL;

                        for (int j = 0; j < method_ast->u.func.pcnt; j++) {
                            new_params[j + 1] = method_ast->u.func.params[j];
                            new_param_types[j + 1] = method_ast->u.func.param_types[j];
                            new_param_defaults[j + 1] = method_ast->u.func.param_defaults ? method_ast->u.func.param_defaults[j] : NULL;
                        }

                        free(method_ast->u.func.params);
                        free(method_ast->u.func.param_types);
                        free(method_ast->u.func.param_defaults);

                        method_ast->u.func.params = new_params;
                        method_ast->u.func.param_types = new_param_types;
                        method_ast->u.func.param_defaults = new_param_defaults;
                        method_ast->u.func.pcnt = new_pcnt;

                        // 3. 注册方法到函数表（使用 struct_name::method_name 格式，避免与全局函数冲突）
                        // 但不注册到符号表作用域链，struct 方法不能从外部直接调用
                        char method_key[256];
                        snprintf(method_key, sizeof(method_key), "%s::%s", ast->u.struct_def.name, method_ast->u.func.name);
                        func_table_add(&s->func_table, method_key, method_ast);
                    }
                }
                if (amb_names) free(amb_names);   // 同名歧义表用完即释（表里存的是 method_name 指针，不拥有 ✓）
                if (amb_pcnts) free(amb_pcnts);
                if (amb_meth_pcnts) free(amb_meth_pcnts);   // ★ 新增的同名表（个数闸门用 ✓）
                if (method_names) free(method_names);       // ★ 名字表/个数表也随阶段1 结束释放 ✓
                if (method_pcounts) free(method_pcounts);

                
                // 阶段2：处理所有方法体（语义分析）
                // 这样方法间可以互相引用，因为所有方法都已注册到函数表
                // 使用 visit_func_as_struct_method 避免将方法注册到外部作用域
                for (int i = 0; i < ast->u.struct_def.method_count; i++) {
                    Ast* method_ast = ast->u.struct_def.methods[i];
                    if (method_ast && method_ast->kind == AST_FUNC_DEF) {
                        // ★ 泛型 struct 的方法体上下文（B 方案第二步，2026-10-02）：方法体里的 T 属于
                        //   **本 struct**（方法自己不声明类型参数）⇒ 需求按 (struct, 方法, T) 记，
                        //   随后在该方法的**调用点**用接收者的类型实参校验 ✓
                        Ast* saved_gs = s->cur_generic_struct;
                        char* saved_gm = s->cur_struct_method_name;
                        s->cur_generic_struct = (ast->u.struct_def.type_param_count > 0) ? ast : NULL;
                        s->cur_struct_method_name = method_ast->u.func.name;

                        visit_func_as_struct_method(s, method_ast);

                        s->cur_generic_struct = saved_gs;
                        s->cur_struct_method_name = saved_gm;
                    }
                }

                // ★ 2026-11-06：`struct S impl F, F` 重复列同一个 face 此前**零诊断** ✗
                //   虽然只是重复检查、不影响运行，但几乎都是笔误 ⇒ 明确指出并让用户删掉。
                for (int i = 0; i < ast->u.struct_def.impl_count; i++) {
                    for (int j = 0; j < i; j++) {
                        if (ast->u.struct_def.impl_names[i] && ast->u.struct_def.impl_names[j] &&
                            strcmp(ast->u.struct_def.impl_names[i],
                                   ast->u.struct_def.impl_names[j]) == 0) {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                             "struct '%s' 重复声明 impl '%s'（第 %d 个与第 %d 个相同）"
                                             "—— 请删掉重复项",
                                             ast->u.struct_def.name,
                                             ast->u.struct_def.impl_names[i], j + 1, i + 1);
                            break;
                        }
                    }
                }

                // 检查 impl 声明：struct 是否真正满足声明的 face
                for (int i = 0; i < ast->u.struct_def.impl_count; i++) {
                    const char* face_name = ast->u.struct_def.impl_names[i];
                    ObjFaceDef* fdef = face_def_find(face_name);
                    // ★ 2026-12-04（压测）：impl 的类型实参校验。
                    //   此前 `impl Cmp`（漏实参）、`impl Cmp[int,string]`（多给）、
                    //   `impl Cmp[Nope]`（未定义类型）全部静默通过 —— 泛型 face 的契约根本没定下来。
                    //   ① 每个实参必须是已定义类型（复用 check_undefined_type）；
                    //   ② 个数必须与 face 的类型形参数量一致（见下面两条分支）。
                    int impl_argc = (ast->u.struct_def.impl_type_args && i < ast->u.struct_def.impl_count)
                                    ? ast->u.struct_def.impl_type_arg_counts[i] : 0;
                    if (ast->u.struct_def.impl_type_args && ast->u.struct_def.impl_type_args[i]) {
                        for (int gi = 0; gi < impl_argc; gi++) {
                            if (ast->u.struct_def.impl_type_args[i][gi]) {
                                check_undefined_type(s, ast->u.struct_def.impl_type_args[i][gi],
                                                     ast->line, ast->column);
                            }
                        }
                    }
                    if (fdef) {
                        // ⚠ `use` 导入的 face 建 ObjFaceDef 时**没带 type_param_count**（本地记为 0），
                        //   直接用它判"是否泛型"会把导入的泛型 face 误判成非泛型 ⇒ 回查导入模块符号表。
                        int face_tp = fdef->type_param_count;
                        if (face_tp == 0) {
                            for (int mi = 0; mi < s->imported_module_count; mi++) {
                                ImportedModuleInfo* im = &s->imported_modules[mi];
                                if (!im->sym_table) continue;
                                ModuleFaceSymbol* mf = module_symbol_table_find_face(im->sym_table, face_name);
                                if (mf && mf->type_param_count > 0) { face_tp = mf->type_param_count; break; }
                            }
                        }
                        if (face_tp > 0 && impl_argc != face_tp) {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                "struct '%s' 实现泛型 face '%s' 需要 %d 个类型实参（如 `impl %s[...]`），实际给了 %d 个",
                                ast->u.struct_def.name, face_name, face_tp,
                                face_name, impl_argc);
                        } else if (face_tp == 0 && impl_argc > 0) {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                "face '%s' 不是泛型，不能带类型实参（写成 `impl %s`）",
                                face_name, face_name);
                        }
                    }
                    if (!fdef) {
                        int found_in_module = 0;
                        for (int mi = 0; mi < s->imported_module_count && !found_in_module; mi++) {
                            ImportedModuleInfo* m = &s->imported_modules[mi];
                            if (m && m->sym_table) {
                                ModuleFaceSymbol* mface = module_symbol_table_find_face(m->sym_table, face_name);
                                if (mface) {
                                    found_in_module = 1;
                                    // ★ 2026-12-04（压测）：跨模块 face 的类型实参个数校验（同上）
                                    if (mface->type_param_count > 0 && impl_argc != mface->type_param_count) {
                                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                            "struct '%s' 实现泛型 face '%s' 需要 %d 个类型实参（如 `impl %s[...]`），实际给了 %d 个",
                                            ast->u.struct_def.name, face_name, mface->type_param_count,
                                            face_name, impl_argc);
                                    } else if (mface->type_param_count == 0 && impl_argc > 0) {
                                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                            "face '%s' 不是泛型，不能带类型实参（写成 `impl %s`）",
                                            face_name, face_name);
                                    }
                                    for (int j = 0; j < mface->method_count; j++) {
                                        const char* mname = mface->methods[j].name;
                                        int found = 0;
                                        for (int k = 0; k < ast->u.struct_def.method_count; k++) {
                                            if (strcmp(ast->u.struct_def.methods[k]->u.func.name, mname) == 0) {
                                                found = 1;
                                                // ★ 2026-11-07：impl 的 face 方法不能是 pri ——
                                                //   此前通过 face 调用照样能进（pri 对 face 派发不生效）⇒
                                                //   用户以为私有，实际全公开 ✗
                                                if (ast->u.struct_def.methods[k]->u.func.is_private) {
                                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                        "struct '%s' 实现 face '%s' 的方法 '%s' 不能声明为 pri —— "
                                                        "face 方法必须对外可调用；请去掉 pri",
                                                        ast->u.struct_def.name, face_name, mname);
                                                }
                                                if (mface->methods[j].return_type != TYPE_ANY && ast->u.struct_def.methods[k]->u.func.return_type) {
                                                    TypeKind face_ret = mface->methods[j].return_type;
                                                    TypeKind impl_ret = ast->u.struct_def.methods[k]->u.func.return_type->kind;
                                                    // ★ v3.2.8：同同文件那条 —— impl 方法**没标返回类型**时
                                                    //   先推函数体，推不出才跳过（宁漏不误报）
                                                    int impl_ret_unknown = 0;
                                                    if (impl_ret == TYPE_INFER) {
                                                        TypeInfo* body_ret = infer_return_type_from_body(
                                                            s, ast->u.struct_def.methods[k]->u.func.body);
                                                        if (body_ret && body_ret->kind != TYPE_ANY) {
                                                            impl_ret = body_ret->kind;
                                                        } else {
                                                            impl_ret_unknown = 1;
                                                        }
                                                        if (body_ret) type_free(body_ret);
                                                    }
                                                    // 允许 TYPE_STRUCT ↔ TYPE_CLIB 互转（都是命名自定义类型）
                                                    int type_match = (face_ret == impl_ret);
                                                    if (!type_match &&
                                                        ((face_ret == TYPE_STRUCT && impl_ret == TYPE_CLIB) ||
                                                         (face_ret == TYPE_CLIB && impl_ret == TYPE_STRUCT))) {
                                                        type_match = 1;
                                                    }
                                                    // ★ v3.2.8：语言允许 **int → float 的隐式加宽**
                                                    //   （实测 `func f(int a): float { return a }` ✓ /
                                                    //   `float x = intVar` ✓），而**收窄**（float → int）
                                                    //   是报错的（要求 `_int()`）⇒ 只放行"期望 float、
                                                    //   实际 int"这一个方向（实测误报：
                                                    //   examples/switch/test_switch_is_face.leno）。
                                                    if (!type_match && face_ret == TYPE_FLOAT && impl_ret == TYPE_INT) {
                                                        type_match = 1;
                                                    }
                                                    if (!impl_ret_unknown && !type_match) {
                                                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                                 "struct '%s' 的方法 '%s' 返回类型与 face '%s' 不匹配: 期望 %s, 实际 %s",
                                                                 ast->u.struct_def.name, mname, face_name,
                                                                 type_kind_to_string(face_ret),
                                                                 type_kind_to_string(impl_ret));
                                                    }
                                                }
                                                if (mface->methods[j].param_count >= 0 && ast->u.struct_def.methods[k]->u.func.pcnt >= 1) {
                                                    int expected_params = mface->methods[j].param_count;
                                                    int actual_params = ast->u.struct_def.methods[k]->u.func.pcnt - 1;
                                                    if (expected_params != actual_params) {
                                                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                                 "struct '%s' 的方法 '%s' 参数数量与 face '%s' 不匹配: 期望 %d, 实际 %d",
                                                                 ast->u.struct_def.name, mname, face_name,
                                                                 expected_params, actual_params);
                                                    } else if (mface->methods[j].param_types) {
                                                        // ★ 2026-11-07：跨模块也校验参数**类型**（此前只判个数）✗
                                                        for (int pi = 0; pi < expected_params; pi++) {
                                                            TypeKind fk = mface->methods[j].param_types[pi];
                                                            TypeInfo* itp = ast->u.struct_def.methods[k]->u.func.param_types
                                                                                ? ast->u.struct_def.methods[k]->u.func.param_types[pi + 1]
                                                                                : NULL;
                                                            if (!itp) continue;
                                                            TypeKind ik = itp->kind;
                                                            if (fk == TYPE_GENERIC_PARAM || ik == TYPE_GENERIC_PARAM ||
                                                                fk == TYPE_ANY || ik == TYPE_ANY ||
                                                                fk == TYPE_INFER || ik == TYPE_INFER) continue;
                                                            int pmatch = (fk == ik);
                                                            if (!pmatch &&
                                                                ((fk == TYPE_STRUCT && ik == TYPE_CLIB) ||
                                                                 (fk == TYPE_CLIB && ik == TYPE_STRUCT))) {
                                                                pmatch = 1;
                                                            }
                                                            // 同名聚合类型：face 名在自身签名里可能仍是 TYPE_STRUCT，
                                                            // impl 侧已归一成 TYPE_FACE ⇒ 名字相同就算同一个类型 ✓
                                                            if (!pmatch &&
                                                                mface->methods[j].param_struct_names &&
                                                                mface->methods[j].param_struct_names[pi] &&
                                                                itp->struct_name &&
                                                                strcmp(mface->methods[j].param_struct_names[pi],
                                                                       itp->struct_name) == 0) {
                                                                pmatch = 1;
                                                            }
                                                            if (!pmatch) {
                                                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                                         "struct '%s' 的方法 '%s' 第 %d 个参数类型与 face '%s' 不匹配: 期望 %s, 实际 %s",
                                                                         ast->u.struct_def.name, mname, pi + 1, face_name,
                                                                         type_kind_to_string(fk),
                                                                         type_kind_to_string(ik));
                                                            }
                                                        }
                                                    }
                                                }
                                                break;
                                            }
                                        }
                                        if (!found) {
                                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                     "struct '%s' 声明 impl '%s' 但缺少方法 '%s'",
                                                     ast->u.struct_def.name, face_name, mname);
                                        }
                                    }
                                }
                            }
                        }
                        if (!found_in_module) {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                             "未定义的 face: '%s'", face_name);
                        }
                        continue;
                    }
                    for (int j = 0; j < fdef->method_count; j++) {
                        const char* mname = fdef->methods[j].name;
                        int found = 0;
                        for (int k = 0; k < ast->u.struct_def.method_count; k++) {
                            if (strcmp(ast->u.struct_def.methods[k]->u.func.name, mname) == 0) {
                                found = 1;
                                // ★ 2026-11-07：impl 的 face 方法不能是 pri（face 派发不检查 pri）✗
                                if (ast->u.struct_def.methods[k]->u.func.is_private) {
                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                        "struct '%s' 实现 face '%s' 的方法 '%s' 不能声明为 pri —— "
                                        "face 方法必须对外可调用；请去掉 pri",
                                        ast->u.struct_def.name, face_name, mname);
                                }
                                if (fdef->methods[j].return_type && ast->u.struct_def.methods[k]->u.func.return_type) {
                                    // 泛型 face impl：如果返回类型是泛型参数，替换为 impl 提供的具体类型
                                    TypeKind expected_kind = fdef->methods[j].return_type->kind;
                                    if (expected_kind == TYPE_GENERIC_PARAM &&
                                        fdef->type_param_count > 0 &&
                                        ast->u.struct_def.impl_type_args &&
                                        i < ast->u.struct_def.impl_count &&
                                        ast->u.struct_def.impl_type_args[i]) {
                                        const char* gp_name = fdef->methods[j].return_type->type_param_name;
                                        if (gp_name) {
                                            for (int gi = 0; gi < fdef->type_param_count; gi++) {
                                                if (fdef->type_param_names[gi] &&
                                                    strcmp(fdef->type_param_names[gi], gp_name) == 0 &&
                                                    gi < ast->u.struct_def.impl_type_arg_counts[i]) {
                                                    expected_kind = ast->u.struct_def.impl_type_args[i][gi]->kind;
                                                    break;
                                                }
                                            }
                                        }
                                    }
                                    TypeKind impl_ret2 = ast->u.struct_def.methods[k]->u.func.return_type->kind;
                                    // ★ v3.2.8：impl 方法**没标返回类型**时不能拿 `var` 直接比 ——
                                    //   实测误报（examples/switch/test_switch_{simple2,face2,is_face}.leno
                                    //   三个都撞上）：`func area() { return width * height }` 配 face 的
                                    //   `: int` 报「期望 int, 实际 var」。
                                    //   口径与实例二十五/二十七一致：**没标注就推函数体**
                                    //   （`infer_return_type_from_body`，唯一实现），推不出才跳过（宁漏不误报）。
                                    int impl_ret2_unknown = 0;
                                    if (impl_ret2 == TYPE_INFER) {
                                        TypeInfo* body_ret = infer_return_type_from_body(
                                            s, ast->u.struct_def.methods[k]->u.func.body);
                                        if (body_ret && body_ret->kind != TYPE_ANY) {
                                            impl_ret2 = body_ret->kind;
                                        } else {
                                            impl_ret2_unknown = 1;
                                        }
                                        if (body_ret) type_free(body_ret);
                                    }
                                    int type_match2 = (expected_kind == impl_ret2);
                                    if (!type_match2 &&
                                        ((expected_kind == TYPE_STRUCT && impl_ret2 == TYPE_CLIB) ||
                                         (expected_kind == TYPE_CLIB && impl_ret2 == TYPE_STRUCT))) {
                                        type_match2 = 1;
                                    }
                                    // ★ v3.2.8：同跨模块那条 —— 只放行 int → float 的**加宽**方向
                                    //   （收窄 float → int 仍要报，语言要求显式 `_int()`）
                                    if (!type_match2 && expected_kind == TYPE_FLOAT && impl_ret2 == TYPE_INT) {
                                        type_match2 = 1;
                                    }
                                    if (!impl_ret2_unknown && expected_kind != TYPE_ANY && !type_match2) {
                                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                 "struct '%s' 的方法 '%s' 返回类型与 face '%s' 不匹配: 期望 %s, 实际 %s",
                                                 ast->u.struct_def.name, mname, face_name,
                                                 type_kind_to_string(expected_kind),
                                                 type_kind_to_string(impl_ret2));
                                    }
                                    // ★ 2026-12-04（压测）：跨模块 face 同样要判**可空性**（见同文件那条）。
                                    if (!impl_ret2_unknown && expected_kind != TYPE_ANY && type_match2 &&
                                        !fdef->methods[j].return_type->nullable &&
                                        ast->u.struct_def.methods[k]->u.func.return_type->nullable) {
                                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                 "struct '%s' 的方法 '%s' 返回类型与 face '%s' 的可空性不匹配: "
                                                 "face 要求非空 '%s'，实现却返回可空 '%s?'（通过 face 调用可能拿到 null）",
                                                 ast->u.struct_def.name, mname, face_name,
                                                 type_kind_to_string(expected_kind),
                                                 type_kind_to_string(impl_ret2));
                                    }
                                    // ★ 2026-12-04（压测）：返回类型的**嵌套泛型**也要一致 —— 上面只比最外层
                                    //   kind ⇒ `face Conv[T] { func f(T): Array[T] }` 的 `impl Conv[int]` 返回
                                    //   `Array[string]` 漏检（kind 都是 ARRAY）。只收紧"外层同 kind 且都带
                                    //   元素/泛型信息"：Array/Dict 比元素/键值，同名泛型 struct 比实参；
                                    //   普通 struct 不比名字（允许协变返回 impl 的具体类型）。
                                    if (type_match2 && !impl_ret2_unknown && expected_kind != TYPE_ANY) {
                                        TypeInfo* fret = fdef->methods[j].return_type;
                                        TypeInfo* iret = ast->u.struct_def.methods[k]->u.func.return_type;
                                        if (fret && iret && iret->kind != TYPE_INFER) {
                                            TypeInfo* fret_sub = type_copy(fret);
                                            if (fdef->type_param_count > 0 && ast->u.struct_def.impl_type_args &&
                                                ast->u.struct_def.impl_type_args[i]) {
                                                int ng = fdef->type_param_count < ast->u.struct_def.impl_type_arg_counts[i]
                                                         ? fdef->type_param_count
                                                         : ast->u.struct_def.impl_type_arg_counts[i];
                                                for (int gi = 0; gi < ng; gi++) {
                                                    if (!fdef->type_param_names[gi] ||
                                                        !ast->u.struct_def.impl_type_args[i][gi]) continue;
                                                    TypeInfo* nxt = semantic_substitute_generic_param(fret_sub,
                                                        fdef->type_param_names[gi],
                                                        ast->u.struct_def.impl_type_args[i][gi]);
                                                    if (nxt) { type_free(fret_sub); fret_sub = nxt; }
                                                }
                                            }
                                            int tighten = 0;
                                            if (fret_sub->kind == TYPE_ARRAY && iret->kind == TYPE_ARRAY &&
                                                fret_sub->element_type && iret->element_type) {
                                                tighten = 1;
                                            } else if (fret_sub->kind == TYPE_DICT && iret->kind == TYPE_DICT &&
                                                       fret_sub->key_type && fret_sub->value_type &&
                                                       iret->key_type && iret->value_type) {
                                                tighten = 1;
                                            } else if (fret_sub->kind == TYPE_STRUCT && iret->kind == TYPE_STRUCT &&
                                                       fret_sub->struct_name && iret->struct_name &&
                                                       strcmp(fret_sub->struct_name, iret->struct_name) == 0 &&
                                                       (fret_sub->generic_count > 0 || iret->generic_count > 0)) {
                                                tighten = 1;
                                            }
                                            if (tighten && !type_equals(fret_sub, iret)) {
                                                char eb2[128], ab2[128];
                                                snprintf(eb2, sizeof(eb2), "%s", type_to_string(fret_sub));
                                                snprintf(ab2, sizeof(ab2), "%s", type_to_string(iret));
                                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                         "struct '%s' 的方法 '%s' 返回类型与 face '%s' 不匹配: 期望 %s, 实际 %s",
                                                         ast->u.struct_def.name, mname, face_name, eb2, ab2);
                                            }
                                            type_free(fret_sub);
                                        }
                                    }
                                }
                                if (fdef->methods[j].param_count >= 0 && ast->u.struct_def.methods[k]->u.func.pcnt >= 0) {
                                    int expected_params = fdef->methods[j].param_count;
                                    int actual_params = ast->u.struct_def.methods[k]->u.func.pcnt - 1;
                                    if (expected_params != actual_params) {
                                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                 "struct '%s' 的方法 '%s' 参数数量与 face '%s' 不匹配: 期望 %d, 实际 %d",
                                                 ast->u.struct_def.name, mname, face_name,
                                                 expected_params, actual_params);
                                    } else if (fdef->methods[j].param_types) {
                                        // ★ 2026-11-07：参数**类型**也按 face 契约校验（此前只看个数）✗
                                        //   方法形参从下标 1 开始（0 是 self）⇒ face 第 pi 个对 impl 的 pi+1
                                        for (int pi = 0; pi < expected_params; pi++) {
                                            TypeInfo* ft = fdef->methods[j].param_types[pi];
                                            TypeInfo* it = ast->u.struct_def.methods[k]->u.func.param_types
                                                               ? ast->u.struct_def.methods[k]->u.func.param_types[pi + 1]
                                                               : NULL;
                                            if (!ft || !it) continue;
                                            // ★ 2026-12-04（压测）：face 形参里的泛型形参（裸 `T` / 嵌套 `Array[T]`）
                                            //   先按 impl 声明的类型实参替换，再比较 —— 否则裸 `T` 被直接跳过、
                                            //   `Array[T]` 里的 `T` 被当通配 ⇒ `impl Cmp[int]` 却写 `cmp(string)` /
                                            //   `load(Array[string])` 都静默通过（运行期才炸或静默按错类型用）。
                                            TypeInfo* ft_owned = NULL;
                                            if (fdef->type_param_count > 0 && ast->u.struct_def.impl_type_args &&
                                                ast->u.struct_def.impl_type_args[i]) {
                                                ft_owned = type_copy(ft);
                                                int ng = fdef->type_param_count < ast->u.struct_def.impl_type_arg_counts[i]
                                                         ? fdef->type_param_count
                                                         : ast->u.struct_def.impl_type_arg_counts[i];
                                                for (int gi = 0; gi < ng; gi++) {
                                                    if (!fdef->type_param_names[gi] ||
                                                        !ast->u.struct_def.impl_type_args[i][gi]) continue;
                                                    TypeInfo* nxt = semantic_substitute_generic_param(ft_owned,
                                                        fdef->type_param_names[gi],
                                                        ast->u.struct_def.impl_type_args[i][gi]);
                                                    if (nxt) { type_free(ft_owned); ft_owned = nxt; }
                                                }
                                            }
                                            TypeInfo* ftc = ft_owned ? ft_owned : ft;
                                            // 泛型参数 / any / infer 不猜（与返回类型那条同口径 ✓；替换后仍判不了就跳过）
                                            if (ftc->kind == TYPE_GENERIC_PARAM || it->kind == TYPE_GENERIC_PARAM ||
                                                ftc->kind == TYPE_ANY || it->kind == TYPE_ANY ||
                                                ftc->kind == TYPE_INFER || it->kind == TYPE_INFER) {
                                                if (ft_owned) type_free(ft_owned);
                                                continue;
                                            }
                                            // 双向兼容：只允许**互可赋值**的类型（单向放宽会把收窄放过）✓
                                            int pmatch = type_is_compatible(ftc, it) &&
                                                         type_is_compatible(it, ftc);
                                            // face 名在 face 自身的签名里可能还没归一化成 TYPE_FACE
                                            // （仍是 TYPE_STRUCT + 名字）⇒ 同名聚合类型视为同一个类型 ✓
                                            if (!pmatch && ftc->struct_name && it->struct_name &&
                                                strcmp(ftc->struct_name, it->struct_name) == 0 &&
                                                ((ftc->kind == TYPE_STRUCT || ftc->kind == TYPE_FACE ||
                                                  ftc->kind == TYPE_ENUM || ftc->kind == TYPE_CSTRUCT ||
                                                  ftc->kind == TYPE_CLIB) &&
                                                 (it->kind == TYPE_STRUCT || it->kind == TYPE_FACE ||
                                                  it->kind == TYPE_ENUM || it->kind == TYPE_CSTRUCT ||
                                                  it->kind == TYPE_CLIB))) {
                                                pmatch = 1;
                                            }
                                            // ★ 2026-12-04（压测）：泛型 struct 的**实参**必须完全一致 ——
                                            //   `type_is_compatible` 对 struct 只比名字 ⇒ `Box[int]` 被当成
                                            //   `Box[string]`（`impl Cmp[Box[int]]` 写 `cmp(Box[string],…)` 漏检）。
                                            //   只收紧"同名泛型 struct"，不碰数值/可空/普通 struct，避免误报。
                                            if (pmatch && ftc->kind == TYPE_STRUCT && it->kind == TYPE_STRUCT &&
                                                ftc->struct_name && it->struct_name &&
                                                strcmp(ftc->struct_name, it->struct_name) == 0 &&
                                                (ftc->generic_count > 0 || it->generic_count > 0) &&
                                                !type_equals(ftc, it)) {
                                                pmatch = 0;
                                            }
                                            if (!pmatch) {
                                                // type_to_string 用**线程本地静态缓冲**，同一句里调两次会串
                                                char exp_buf[128], act_buf[128];
                                                snprintf(exp_buf, sizeof(exp_buf), "%s", type_to_string(ftc));
                                                snprintf(act_buf, sizeof(act_buf), "%s", type_to_string(it));
                                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                         "struct '%s' 的方法 '%s' 第 %d 个参数类型与 face '%s' 不匹配: 期望 %s, 实际 %s",
                                                         ast->u.struct_def.name, mname, pi + 1, face_name,
                                                         exp_buf, act_buf);
                                            }
                                            if (ft_owned) type_free(ft_owned);
                                        }
                                    }
                                }
                                break;
                            }
                        }
                        if (!found) {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                     "struct '%s' 声明 impl '%s' 但缺少方法 '%s'",
                                     ast->u.struct_def.name, face_name, mname);
                        }
                    }
                }

                // 同名冲突已报错：不再创建/覆盖全局 struct 定义表（与 cstruct/enum/face 统一策略）
                if (struct_dup) break;

                ObjStructDef* early_def = struct_def_find(ast->u.struct_def.name);
                if (early_def) {
                    // 预注册阶段已创建 early_def，但可能缺少 ctor/dtor 信息，补上
                    for (int i = 0; i < ast->u.struct_def.method_count; i++) {
                        if (ast->u.struct_def.methods[i]->u.func.is_ctor) {
                            if (early_def->has_ctor) {
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column, "结构体不能有多个构造函数");
                            }
                            early_def->has_ctor = 1;
                            early_def->ctor_index = i;
                        }
                        if (ast->u.struct_def.methods[i]->u.func.is_dtor) {
                            if (early_def->has_dtor) {
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column, "结构体不能有多个析构函数");
                            }
                            early_def->has_dtor = 1;
                            early_def->dtor_index = i;
                        }
                    }
                } else {
                    early_def = struct_def_new(ast->u.struct_def.name, ast->u.struct_def.field_count, ast->u.struct_def.method_count);
                    if (early_def) {
                        early_def->impl_count = ast->u.struct_def.impl_count;
                        early_def->type_param_count = ast->u.struct_def.type_param_count;
                        if (early_def->type_param_count > 0 && ast->u.struct_def.type_params) {
                            early_def->type_param_names = (char**)malloc(sizeof(char*) * early_def->type_param_count);
                            for (int i = 0; i < early_def->type_param_count; i++) {
                                early_def->type_param_names[i] = strdup(ast->u.struct_def.type_params[i]);
                            }
                        }
                        if (early_def->impl_count > 0) {
                            early_def->impl_names = (char**)malloc(sizeof(char*) * early_def->impl_count);
                            for (int i = 0; i < early_def->impl_count; i++) {
                                early_def->impl_names[i] = strdup(ast->u.struct_def.impl_names[i]);
                            }
                        }
                        for (int i = 0; i < ast->u.struct_def.method_count; i++) {
                            early_def->methods[i].name = strdup(ast->u.struct_def.methods[i]->u.func.name);
                            // 检查构造/析构函数
                            if (ast->u.struct_def.methods[i]->u.func.is_ctor) {
                                if (early_def->has_ctor) {
                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column, "结构体不能有多个构造函数");
                                }
                                early_def->has_ctor = 1;
                                early_def->ctor_index = i;
                            }
                            if (ast->u.struct_def.methods[i]->u.func.is_dtor) {
                                if (early_def->has_dtor) {
                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column, "结构体不能有多个析构函数");
                                }
                                early_def->has_dtor = 1;
                                early_def->dtor_index = i;
                            }
                        }
                        semantic_fill_struct_mut_names(early_def, ast);   // mut 方法名（WARN_ITER_MUTATE）
                        struct_def_register(early_def);
                    }
                }
            }
            break;

        case AST_FACE_DEF:
            {
                TypeInfo* face_type = type_new(TYPE_FACE);
                face_type->struct_name = strdup(ast->u.face_def.name);

                // ★ 2026-11-04：face 的**方法数 / 泛型参数数**在 `OP_FACE_DEF` 里都是 u8 编码
                //   （`cw_u8(method_count)` / `cw_u8(type_param_count)`）⇒ 超 255 直接报。
                //   ⚠ 必须写在**预注册复用分支之外**：预注册已建好 TYPE_FACE 符号时走
                //   `if (existing && TYPE_FACE)` 那条，原先把检查塞在 else 里根本执行不到
                //   （实测 256 个泛型参数：--check 全绿，未触发检查 ✗）。
                if (ast->u.face_def.method_count > 255) {
                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                     "face '%s' 定义了 %d 个方法，超出上限（最多 255 个）："
                                     "方法数在 face 定义头里是 1 字节，超出的方法会丢失",
                                     ast->u.face_def.name, ast->u.face_def.method_count);
                }
                if (ast->u.face_def.type_param_count > 255) {
                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                     "face '%s' 有 %d 个泛型参数，超出上限（最多 255 个）："
                                     "泛型参数数在 face 定义头里是 1 字节，超出会截断（方法签名/约束可能错乱）",
                                     ast->u.face_def.name, ast->u.face_def.type_param_count);
                }

                // ★ 2026-11-26：`Iterable` 是**语言保留的 face 名**（地位与 `main` 相同：不是关键字，
                //   但语言赋予它语义）。`for c to v` 只认"impl 列表里有 Iterable"这一条声明，
                //   所以这里必须把它的**形状**钉死，否则 `each()` 返回什么都可能：
                //     恰好 1 个方法、0 个参数、返回 Array（元素类型不限：各容器自己写 Array[T]）
                //   形状不对 ⇒ 报错（而不是让 `for` 静默地退回字段遍历）。
                if (strcmp(ast->u.face_def.name, "Iterable") == 0) {
                    int shape_ok = (ast->u.face_def.method_count == 1);
                    if (shape_ok) {
                        shape_ok = (ast->u.face_def.method_param_counts &&
                                    ast->u.face_def.method_param_counts[0] == 0);
                    }
                    if (shape_ok) {
                        TypeInfo* rt = ast->u.face_def.method_return_types
                                           ? ast->u.face_def.method_return_types[0] : NULL;
                        shape_ok = (rt && rt->kind == TYPE_ARRAY);
                    }
                    if (!shape_ok) {
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                            "face 'Iterable' 是语言保留的**遍历协议**，形状固定为"
                            "「恰好 1 个方法、无参数、返回 Array」；当前声明不符合 ⇒ "
                            "`for c to v` 不会遍历元素（要么按契约改，要么换个 face 名）");
                    }
                }

                // 同名冲突标记（与 struct 分支同一策略：报错后不再写入全局 face 定义表）
                int face_dup = 0;

                Symbol* existing = scope_resolve_local(s->current, ast->u.face_def.name);
                if (existing && existing->type && existing->type->kind == TYPE_FACE) {
                    // 同名同种类：type_decl_ast 为空 = 预注册刚建的、主阶段还没认领（同一条声明）；
                    // 已有值且不等于当前 AST = 源码里真的又写了一条同种类同名声明 ⇒ 报重复定义。
                    // 此前只看 kind 就无条件复用，`face E1 {..}` 写两遍静默通过、后写的那份生效。
                    if (existing->type_decl_ast && existing->type_decl_ast != (const void*)ast) {
                        error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                                         "face '%s' 重复定义", ast->u.face_def.name);
                        type_free(face_type);
                        break;  // 不更新符号、不写全局定义表
                    }
                    type_free(existing->type);
                    existing->type = face_type;
                    existing->type_decl_ast = ast;
                } else if (existing && existing->type) {
                    // 跨种类同名：struct 分支早已检查（cstruct/enum 亦然），唯独 face 漏了，
                    // 于是 `struct Foo` + `face Foo` 不报错、两张全局表各存一份，后续按名查
                    // 全局表会取到"碰巧先命中的那份"。这里补齐同一套检查。
                    if (existing->type->kind == TYPE_STRUCT) {
                        error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                            "类型 '%s' 已经定义为 struct，不能重复定义为 face", ast->u.face_def.name);
                    } else if (existing->type->kind == TYPE_CSTRUCT) {
                        error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                            "类型 '%s' 已经定义为 cstruct，不能重复定义为 face", ast->u.face_def.name);
                    } else if (existing->type->kind == TYPE_ENUM) {
                        error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                            "类型 '%s' 已经定义为 enum，不能重复定义为 face", ast->u.face_def.name);
                    } else {
                        error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                            "face '%s' 重复定义", ast->u.face_def.name);
                    }
                    face_dup = 1;
                    type_free(face_type);   // 未挂到任何 symbol 上，避免泄漏
                } else {
                    SymKind kind = SYM_TYPE;
                    Symbol* sym = scope_define(s->current, ast->u.face_def.name, kind);
                    if (sym) {
                        type_free(sym->type);
                        sym->type = face_type;
                        sym->type_decl_ast = ast;
                        symbol_release_type_meta(sym);   // 预扫描可能已填过旧副本
                        sym->struct_field_count = ast->u.face_def.method_count;
                        sym->struct_field_names = (char**)malloc(sizeof(char*) * ast->u.face_def.method_count);
                        sym->struct_field_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * ast->u.face_def.method_count);
                        for (int i = 0; i < ast->u.face_def.method_count; i++) {
                            sym->struct_field_names[i] = strdup(ast->u.face_def.method_names[i]);
                            if (ast->u.face_def.method_return_types[i]) {
                                sym->struct_field_types[i] = type_copy(ast->u.face_def.method_return_types[i]);
                                resolve_generic_in_type(sym->struct_field_types[i],
                                    ast->u.face_def.type_params, ast->u.face_def.type_param_constraints,
                                    ast->u.face_def.type_param_count);
                            } else {
                                sym->struct_field_types[i] = type_new(TYPE_ANY);
                            }
                        }
                    }
                }

                // 同名冲突已报错：不再注册（全局 face 定义表保持原状）
                if (face_dup) break;

                ObjFaceDef* fdef = face_def_new(ast->u.face_def.name, ast->u.face_def.method_count);
                if (fdef) {
                    if (ast->u.face_def.type_param_count > 0 && ast->u.face_def.type_params) {
                        face_def_set_type_params(fdef, ast->u.face_def.type_param_count,
                            ast->u.face_def.type_params, ast->u.face_def.type_param_constraints);
                    }
                    for (int i = 0; i < ast->u.face_def.method_count; i++) {
                        fdef->methods[i].name = strdup(ast->u.face_def.method_names[i]);
                        fdef->methods[i].param_count = ast->u.face_def.method_param_counts[i];
                        // ★ 2026-11-07：face 的参数类型此前**没有存进 ObjFaceDef**（param_types 恒 NULL）
                        //   ⇒ impl 方法的参数类型与 face 不匹配时零诊断（实测 `face m(int)` 配
                        //   `func m(string)` 静默通过，调用靠隐式转换蒙混）✗ 现在记录下来 ✓
                        if (ast->u.face_def.method_param_types &&
                            ast->u.face_def.method_param_types[i] &&
                            fdef->methods[i].param_count > 0) {
                            int pc = fdef->methods[i].param_count;
                            fdef->methods[i].param_types =
                                (TypeInfo**)calloc((size_t)pc, sizeof(TypeInfo*));
                            for (int pi = 0; pi < pc && pi < ast->u.face_def.method_param_counts[i]; pi++) {
                                TypeInfo* src_pt = ast->u.face_def.method_param_types[i][pi];
                                if (!src_pt) continue;
                                fdef->methods[i].param_types[pi] = type_copy(src_pt);
                                resolve_generic_in_type(fdef->methods[i].param_types[pi],
                                    ast->u.face_def.type_params, ast->u.face_def.type_param_constraints,
                                    ast->u.face_def.type_param_count);
                            }
                        }
                        if (ast->u.face_def.method_return_types && ast->u.face_def.method_return_types[i]) {
                            fdef->methods[i].return_type = type_copy(ast->u.face_def.method_return_types[i]);
                            resolve_generic_in_type(fdef->methods[i].return_type,
                                ast->u.face_def.type_params, ast->u.face_def.type_param_constraints,
                                ast->u.face_def.type_param_count);
                        } else {
                            fdef->methods[i].return_type = NULL;
                        }
                    }
                    face_def_register(fdef);
                }
            }
            break;