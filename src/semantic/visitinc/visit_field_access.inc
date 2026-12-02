        case AST_FIELD_ACCESS:
            ast->u.field_access.field_index = -1;
            if (ast->u.field_access.obj) {
                visit(s, ast->u.field_access.obj);

                // ★ 2026-10-16：多类型 case（`case is A, B { … }`）里访问字段 ⇒ 编译期拦下 ✓
                //   （窄化只按首类型 ⇒ 下标不一致时会越界崩溃或静默读错字段 ✗ —— 见
                //     semantic_check_union_field 的说明；这里放在**字段解析之前**，
                //     报错位置就是那句字段访问本身 ✓）
                semantic_check_union_field(s, ast);

                // 检查 clib 类型的函数调用
                TypeInfo* obj_type = infer_expr_type(s, ast->u.field_access.obj);
                if (obj_type && obj_type->kind == TYPE_CLIB && obj_type->struct_name) {
                    // 检查 clib 函数是否存在
                    Symbol* clib_sym = scope_resolve(s->current, obj_type->struct_name);
                    if (clib_sym && clib_sym->clib_func_count > 0) {
                        const char* func_name = ast->u.field_access.field_name;
                        int func_found = 0;
                        for (int i = 0; i < clib_sym->clib_func_count; i++) {
                            if (strcmp(clib_sym->clib_func_names[i], func_name) == 0) {
                                func_found = 1;
                                ast->u.field_access.field_index = i;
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
                type_free(obj_type);
                break;
            }

            // 检查：基础类型不支持点号属性访问（如 float.w）
            if (obj_type) {
                TypeKind ok = obj_type->kind;
                if (ok != TYPE_ARRAY && ok != TYPE_DICT && ok != TYPE_STRING &&
                    ok != TYPE_STRUCT && ok != TYPE_CSTRUCT && ok != TYPE_FACE &&
                    ok != TYPE_ENUM && ok != TYPE_CLIB && ok != TYPE_PTR_GENERIC &&
                    ok != TYPE_ANY && ok != TYPE_INFER && ok != TYPE_UNKNOWN &&
                    ok != TYPE_GENERIC_PARAM && ok != TYPE_MULTI_RET && ok != TYPE_POISON) {
                    const char* field_name = ast->u.field_access.field_name;
                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                        "类型 '%s' 不支持属性访问 '.%s'（只有 struct、dict、array 等类型才能访问属性）",
                        type_kind_to_string(ok), field_name);
                }
            }

            // 检查 enum 成员是否存在（跨模块 Module.EnumName.member 访问）
            if (obj_type && obj_type->kind == TYPE_ENUM && obj_type->struct_name) {
                const char* member_name = ast->u.field_access.field_name;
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
                type_free(obj_type);
                break;
            }

            // 检查 struct/cstruct 字段是否存在，并设置字段索引
                if (obj_type && (obj_type->kind == TYPE_STRUCT || obj_type->kind == TYPE_CSTRUCT || obj_type->kind == TYPE_FACE)) {
                    const char* field_name = ast->u.field_access.field_name;
                    Symbol* struct_sym = NULL;
                    const char* var_name = NULL;

                    // face 类型限制：只能访问 face 中定义的方法，不能访问底层 struct 的字段
                    if (obj_type->kind == TYPE_FACE && obj_type->struct_name) {
                        // 使用 face_def_find 获取 face 的方法列表（比 scope_resolve 更可靠）
                        ObjFaceDef* fdef = face_def_find(obj_type->struct_name);
                        if (fdef && fdef->method_count > 0) {
                            // 检查字段是否是 face 定义的方法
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
                                type_free(obj_type);
                                break;
                            }
                        }
                    }

                    // 获取变量名（支持嵌套访问）
                    if (ast->u.field_access.obj->kind == AST_VAR) {
                        var_name = ast->u.field_access.obj->u.var.name;
                        struct_sym = scope_resolve(s->current, var_name);
                        if (struct_sym && struct_sym->struct_field_count == 0 && obj_type->struct_name) {
                            struct_sym = scope_resolve(s->current, obj_type->struct_name);
                        }
                    }

                    // 如果找不到符号，尝试通过类型名称查找 struct/cstruct 定义
                    if (!struct_sym && obj_type->struct_name) {
                    struct_sym = scope_resolve(s->current, obj_type->struct_name);
                }

                    // 检查是否是 self["field_name"] 形式（在 struct 方法中）
                    if (!struct_sym && ast->u.field_access.obj->kind == AST_INDEX) {
                        Ast* index_obj = ast->u.field_access.obj->u.index.obj;
                        Ast* index_index = ast->u.field_access.obj->u.index.index;
                        if (index_obj && index_obj->kind == AST_VAR &&
                            strcmp(index_obj->u.var.name, "self") == 0 &&
                            index_index && index_index->kind == AST_STRING) {
                            // 这是 self["field_name"] 形式，查找 self 的类型
                            Symbol* self_sym = scope_resolve(s->current, "self");
                            if (self_sym && self_sym->type && self_sym->type->struct_name) {
                                struct_sym = scope_resolve(s->current, self_sym->type->struct_name);
                            }
                        }
                    }

                    // ---- 字段索引：与表达式侧共用 infer_field_type（唯一实现）----
                    // 上面那套 struct_sym 解析只有**一级**（`scope_resolve(类型名)`），而
                    // `infer_field_type` 是**三级**（作用域 → 全局定义表 → 导入模块符号表；cstruct
                    // 那一支本来就是三级，两边深度不对称）。表达式上下文（读 `pa.x`）会由
                    // infer_expr_type 调一次推断把 field_index 补上，但**赋值目标**（`pa.x = 1`）
                    // 没有任何人调推断 ⇒ 索引停在 -1 ⇒ codegen 兜底报
                    // 「无法确定字段索引，struct 类型可能未定义」。
                    // 实测（assert/test_module_qualified_new_field.leno）：`var pa = new a.Pair()`
                    // 之后 `pa.x = 1` 编译失败，而同一字段**读得到**（读那条走了推断）——
                    // 同族第 5 例"同一件事两处深度不一致"。
                    // 只在"一级解析拿不到字段"时补一手：拿得到就走原路径，零风险。
                    if (obj_type->kind == TYPE_STRUCT && obj_type->struct_name &&
                        !(struct_sym && struct_sym->struct_field_count > 0)) {
                        int inferred_idx = -1;
                        TypeInfo* inferred_field = infer_field_type(s, obj_type, field_name, &inferred_idx);
                        if (inferred_field) type_free(inferred_field);
                        if (inferred_idx >= 0) {
                            ast->u.field_access.field_index = inferred_idx;
                        }
                    }

                    // ★ pri：私有字段检查（2026-11-08 统一到这一处 ✓）
                    //   此前只在 `struct_sym`（本地定义）分支里查 ⇒ 跨模块私有字段**漏检** ✗；
                    //   infer_field_type 里那份备用检查又没有 ast ⇒ 用字段声明行 + 当前文件名，
                    //   报错**指错文件**且同一次访问被各调用点重复报 ✗
                    //   这里拿得到 ast ⇒ 本地/跨模块都由 pri_check_field_access 报在使用处 ✓
                    if (obj_type->kind == TYPE_STRUCT) {
                        pri_check_field_access(s, ast, obj_type, field_name);
                    }

                    if (struct_sym && struct_sym->struct_field_count > 0) {
                        int field_found = 0;
                        for (int i = 0; i < struct_sym->struct_field_count; i++) {
                            if (strcmp(struct_sym->struct_field_names[i], field_name) == 0) {
                                field_found = 1;
                                ast->u.field_access.field_index = i;
                                break;
                            }
                        }

                        // ★ 成员方法当**函数值**取（2026-10-28，LenoDocsSrc/site/待修_编译与语义问题.html §3）：
                        //   名字不在字段表里、但**是本 struct 的方法** ⇒ 放行（不是笔误）。
                        //   `field_index` 保持 -1 ⇒ codegen 的 AST_FIELD_ACCESS 走**通用 OP_INDEX**
                        //   （obj + "名字" 常量），运行期 VM 对 struct + 字符串下标会按方法名兜底，
                        //   返回**已绑定 self** 的 bound closure ⇒ `h.track_row_like` 是一等函数值 ✓。
                        //   判据与 infer 侧那条（semantic_type.c 的"既非字段也非方法才报"）**同一来源**：
                        //   struct 定义的 type_decl_ast 里的方法表 ✓
                        int name_is_method = 0;
                        if (!field_found) {
                            // 判据走**统一入口**（func_table 的 "Struct::method" + struct 定义
                            //   的方法表）—— 跨模块也成立：导入模块时方法占位符按同一键注册 ✓
                            //   ⚠ 不能只看 type_decl_ast：struct_sym 常常是**接收者变量**的符号
                            //     （`h.x` 里的 `h`），它的 type_decl_ast 是 NULL ⇒ 方法表不在那儿；
                            //     跨模块 struct 的 AST_STRUCT_DEF 也不在本编译单元 ⇒ 判不出来 ✗
                            name_is_method = semantic_struct_has_method(s, obj_type->struct_name, field_name);
                        }

                        if (!field_found && !name_is_method) {
                            // ★ 文案必须与**类型推断那条检查**（semantic_type.c 的 AST_FIELD_ACCESS /
                            //   AST_INDEX）**一字不差** ✓ —— 两处覆盖的是**不同路径**（访问器这条看不见
                            //   "裸字段名"✗，推断那条才看得见 ✓），但同一处错会**同时命中两边** ✗
                            //   ⇒ 文案不一致时，用户会看到两句不同措辞的同一件事（实测：
                            //   「struct 没有字段 'x'」+「struct 'X' 没有字段 'x'」✗）
                            //   ⇒ 统一后编译器按文案合并重复（输出里的"已合并重复"✓）⇒ 只报一条 ✓✓
                            //   顺带带上 struct 名 ✓（比原来裸的 "struct 没有字段 'x'" 更能定位 ✓）
                            const char* skind = (obj_type->kind == TYPE_CSTRUCT) ? "cstruct" : "struct";
                            // ★ 2026-11-20：**改名过**的字段先报迁移提示（如 RegexMatch.end ⇒ last）
                            //   否则用户只看到"没有字段 'end'"，猜不到新名字与换算 ✓
                            const char* renamed = semantic_renamed_field_hint(
                                obj_type->struct_name, field_name);
                            if (renamed) {
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column, "%s", renamed);
                            } else {
                            // ★ 2026-11-11：字段名拼错时给相似名提示（与"方法拼错"同款）
                            const char** fnames = (const char**)malloc(
                                sizeof(char*) * struct_sym->struct_field_count);
                            for (int fi = 0; fi < struct_sym->struct_field_count; fi++) {
                                fnames[fi] = struct_sym->struct_field_names[fi];
                            }
                            const char* fhint = get_similar_in_names(fnames,
                                struct_sym->struct_field_count, field_name);
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                     "%s '%s' 没有字段 '%s'%s",
                                     skind, obj_type->struct_name ? obj_type->struct_name : "?", field_name,
                                     fhint);
                            free(fnames);
                            }
                        }

                        // 注意：单层字段访问（如 o.inner）不需要检查 null 默认值
                        // 因为获取 null 本身不会运行时出错
                        // 链式访问（如 o.inner.value）的 null 检查在 AST_INDEX 中处理
                    } else if (!struct_sym && obj_type->kind == TYPE_STRUCT && obj_type->struct_name &&
                               native_find_struct_spec(obj_type->struct_name)) {
                        // native struct（v3.2.3）：字段存在时上面的 infer_field_type 已把索引补上；
                        // 到这里还 < 0 ⇒ 名字真的不存在，给出比 codegen 兜底更准的报错
                        if (ast->u.field_access.field_index < 0) {
                            const char* renamed = semantic_renamed_field_hint(
                                obj_type->struct_name, field_name);
                            if (renamed) {
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column, "%s", renamed);
                            } else {
                                const NativeStructSpec* nspec = native_find_struct_spec(obj_type->struct_name);
                                const char* fhint = (nspec && nspec->field_count > 0)
                                    ? get_similar_in_names((const char**)nspec->field_names,
                                                           nspec->field_count, field_name)
                                    : "";
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                         "struct '%s' 没有字段 '%s'%s",
                                         obj_type->struct_name, field_name, fhint);
                            }
                        }
                    } else if (!struct_sym && obj_type->kind == TYPE_CSTRUCT && obj_type->struct_name) {
                        // 从全局 cstruct 定义表查找（跨模块导入的 cstruct）
                        ObjCStructDef* cdef = cstruct_def_find(obj_type->struct_name);
                        if (cdef) {
                            int idx = cstruct_get_field_index(cdef, field_name);
                            if (idx >= 0) {
                                ast->u.field_access.field_index = idx;
                            } else {
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                 "cstruct 没有字段 '%s'", field_name);
                            }
                        } else {
                            // 全局表可能还没注册（语义分析阶段模块尚未编译执行），从导入模块的符号表查找
                            int found = 0;
                            for (int mi = 0; mi < s->imported_module_count && !found; mi++) {
                                ImportedModuleInfo* mod = &s->imported_modules[mi];
                                if (mod->sym_table) {
                                    ModuleStructSymbol* ssym = module_symbol_table_find_struct(mod->sym_table, obj_type->struct_name);
                                    if (ssym && ssym->is_cstruct) {
                                        for (int fi = 0; fi < ssym->field_count; fi++) {
                                            if (strcmp(ssym->fields[fi].name, field_name) == 0) {
                                                ast->u.field_access.field_index = fi;
                                                found = 1;
                                                break;
                                            }
                                        }
                                    }
                                }
                            }
                            if (!found) {
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                 "cstruct 没有字段 '%s'", field_name);
                            }
                        }
                    } else if (!struct_sym && obj_type->kind == TYPE_STRUCT && obj_type->struct_name) {
                        // ★★ 跨模块**脚本 struct** 的字段存在性检查（2026-09-30 补上 ✗）
                        //   此前这条 if/else 链只有三支：本作用域 struct ✓ / native struct ✓ /
                        //   cstruct ✓ —— 而"定义在别的模块里的脚本 struct"**一支都没有** ✗✗
                        //   实测（leno_gui/应用/文件管理器/file_manager.leno:346 `btnBack._loaded`
                        //   —— Button 定义在 LenoSDL3 ✓）：`struct_sym` 一级解析为空 ✗、既不是
                        //   native 也不是 cstruct ✗ ⇒ 三支全不命中 ⇒ **编译期一句不报** ✗ ⇒
                        //   一路漏到**运行期**才炸（"[错误] struct 不存在字段 '_loaded'" + 调用栈 ✗）
                        //   —— 这类"编译期不拦、运行期才死"的错最难查，必须在这里兜住 ✓
                        //
                        //   判定同样保守（宁可不报、不可误报 ✓）：只有**确知**字段表
                        //   （导入模块符号表里有这个 struct 且 field_count > 0）而名字不在其中，
                        //   才报错 ✓；拿不到符号表就保持沉默 ✓（与上面 native/cstruct 两支一致 ✓）
                        //   ⚠ 只报错、不动 field_index ✗ —— 运行期按名字查本来就能跑通 ✓
                        //      （要顺带补索引是另一件事，别和"能拦住错名字"混在一起 ✓）
                        for (int mi = 0; mi < s->imported_module_count; mi++) {
                            ImportedModuleInfo* mod = &s->imported_modules[mi];
                            if (!mod->sym_table) continue;
                            ModuleStructSymbol* ssym = module_symbol_table_find_struct(mod->sym_table, obj_type->struct_name);
                            if (!ssym || ssym->is_cstruct || ssym->field_count <= 0) continue;
                            int hit = 0;
                            for (int fi = 0; fi < ssym->field_count; fi++) {
                                if (ssym->fields[fi].name && strcmp(ssym->fields[fi].name, field_name) == 0) {
                                    hit = 1;
                                    break;
                                }
                            }
                            if (!hit) {
                                const char** fnames = (const char**)malloc(
                                    sizeof(char*) * ssym->field_count);
                                for (int fi = 0; fi < ssym->field_count; fi++) {
                                    fnames[fi] = ssym->fields[fi].name;
                                }
                                const char* fhint = get_similar_in_names(fnames,
                                    ssym->field_count, field_name);
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                         "struct '%s' 没有字段 '%s'%s",
                                         obj_type->struct_name, field_name, fhint);
                                free(fnames);
                            }
                            break;   // 该 struct 已在本模块符号表里找到 ⇒ 判完即止 ✓
                        }
                    }
                }
                if (obj_type) type_free(obj_type);
            }
            break;

        case AST_ADDRESS_OF:
            // 取地址运算符：&expr，仅支持 cstruct 字段
            if (ast->u.address_of.operand) {
                visit(s, ast->u.address_of.operand);

                // 验证操作数是字段访问
                if (ast->u.address_of.operand->kind != AST_FIELD_ACCESS) {
                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column, "& 取地址运算符只能用于 cstruct 字段访问（如 &c.r）");
                    break;
                }

                // 验证对象类型是 cstruct
                Ast* field_access = ast->u.address_of.operand;
                TypeInfo* obj_type = infer_expr_type(s, field_access->u.field_access.obj);
                if (obj_type && obj_type->kind != TYPE_CSTRUCT) {
                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column, "& 取地址运算符仅支持 cstruct 字段（普通 struct 字段无 C 稳定地址）");
                    type_free(obj_type);
                    break;
                }
                if (obj_type) type_free(obj_type);

                // 验证字段索引已解析
                if (field_access->u.field_access.field_index < 0) {
                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column, "无法确定字段索引，& 取地址失败");
                    break;
                }
            }
            break;

        case AST_SAFE_ACCESS:
            // 安全访问：expr?.field / expr?.method()
            // 特殊处理：obj 可能是 struct 字段（如 _inner?.method()），
            // 需要将 AST_VAR("field") 转换为 AST_FIELD_ACCESS(self, "field")
            if (ast->u.safe_access.obj) {
                if (ast->u.safe_access.obj->kind == AST_VAR) {
                    const char* var_name = ast->u.safe_access.obj->u.var.name;
                    Symbol* var_sym = resolve_variable_with_upvalue(s, var_name, &ast->u.safe_access.obj->u.var.ref);
                    if (!var_sym) {
                        // 不是局部变量，可能是当前 struct 的字段
                        // 将 AST_VAR("field") 转换为 AST_FIELD_ACCESS(self, "field")
                        Symbol* self_sym = scope_resolve(s->current, "self");
                        if (self_sym && self_sym->type && self_sym->type->struct_name) {
                            Symbol* struct_sym = scope_resolve(s->current, self_sym->type->struct_name);
                            if (struct_sym && struct_sym->struct_field_count > 0) {
                                int field_idx = -1;
                                for (int i = 0; i < struct_sym->struct_field_count; i++) {
                                    if (strcmp(struct_sym->struct_field_names[i], var_name) == 0) {
                                        field_idx = i;
                                        break;
                                    }
                                }
                                if (field_idx >= 0) {
                                    // 转换：释放旧的 AST_VAR，创建 AST_FIELD_ACCESS
                                    Ast* old_obj = ast->u.safe_access.obj;
                                    // 创建 self AST_VAR
                                    Ast* self_var = ast_new(AST_VAR, old_obj->line);
                                    self_var->u.var.name = strdup("self");
                                    self_var->u.var.ref.kind = self_sym->kind;
                                    self_var->u.var.ref.index = self_sym->index;
                                    self_var->u.var.ref.name = self_sym->name ? strdup(self_sym->name) : NULL;
                                    self_var->u.var.ref.type_kind = self_sym->type ? self_sym->type->kind : TYPE_UNKNOWN;
                                    self_var->u.var.ref.struct_name = self_sym->type->struct_name ? strdup(self_sym->type->struct_name) : NULL;
                                    if (self_sym->type) self_var->cached_type = type_copy(self_sym->type);
                                    // 创建 AST_FIELD_ACCESS
                                    Ast* field_access = ast_new(AST_FIELD_ACCESS, old_obj->line);
                                    field_access->u.field_access.obj = self_var;
                                    field_access->u.field_access.field_name = strdup(var_name);
                                    field_access->u.field_access.field_index = field_idx;
                                    if (struct_sym->struct_field_types[field_idx]) {
                                        field_access->cached_type = type_copy(struct_sym->struct_field_types[field_idx]);
                                    }
                                    // 释放旧的 AST_VAR
                                    free(old_obj->u.var.name);
                                    old_obj->u.var.name = NULL;
                                    if (old_obj->u.var.ref.name) { free(old_obj->u.var.ref.name); old_obj->u.var.ref.name = NULL; }
                                    if (old_obj->u.var.ref.struct_name) { free(old_obj->u.var.ref.struct_name); old_obj->u.var.ref.struct_name = NULL; }
                                    if (old_obj->cached_type) { type_free(old_obj->cached_type); old_obj->cached_type = NULL; }
                                    free(old_obj);
                                    // 替换 obj
                                    ast->u.safe_access.obj = field_access;
                                    var_sym = self_sym;  // 标记为已解析
                                }
                            }
                        }
                        if (!var_sym) {
                            // 仍然找不到，执行正常 visit 让它报错
                            visit(s, ast->u.safe_access.obj);
                        }
                    } else {
                        // 找到了局部变量，正常 visit
                        visit(s, ast->u.safe_access.obj);
                    }
                } else {
                    // 非 AST_VAR（如链式访问 self._inner?.field 中的 field_access 节点）
                    visit(s, ast->u.safe_access.obj);
                }
            }
            // 访问方法参数
            for (int i = 0; i < ast->u.safe_access.args.count; i++) {
                visit(s, ast->u.safe_access.args.items[i]);
            }

            if (ast->u.safe_access.obj) {
                TypeInfo* obj_type = infer_expr_type(s, ast->u.safe_access.obj);
                const char* name = ast->u.safe_access.name;

                if (obj_type && (obj_type->kind == TYPE_STRUCT || obj_type->kind == TYPE_CSTRUCT || obj_type->kind == TYPE_FACE)) {
                    Symbol* struct_sym = NULL;
                    const char* var_name = NULL;

                    if (ast->u.safe_access.obj->kind == AST_VAR) {
                        var_name = ast->u.safe_access.obj->u.var.name;
                        struct_sym = scope_resolve(s->current, var_name);
                        if (struct_sym && struct_sym->struct_field_count == 0 && obj_type->struct_name) {
                            struct_sym = scope_resolve(s->current, obj_type->struct_name);
                        }
                    }

                    if (!struct_sym && obj_type->struct_name) {
                        struct_sym = scope_resolve(s->current, obj_type->struct_name);
                    }

                    // 字段索引兜底（v3.2.3）：一级解析拿不到时，与表达式/赋值路径**共用**
                    // infer_field_type（它含 native struct 规格分支）⇒ `native值?.field` 也能解析
                    if (!ast->u.safe_access.is_call && obj_type->kind == TYPE_STRUCT &&
                        obj_type->struct_name &&
                        !(struct_sym && struct_sym->struct_field_count > 0)) {
                        int inferred_idx = -1;
                        TypeInfo* inferred_field = infer_field_type(s, obj_type, name, &inferred_idx);
                        if (inferred_field) type_free(inferred_field);
                        if (inferred_idx >= 0) ast->u.safe_access.field_index = inferred_idx;
                    }

                    if (struct_sym && struct_sym->struct_field_count > 0) {
                        if (ast->u.safe_access.is_call) {
                            // 方法调用：设置 obj 的符号引用
                            if (ast->u.safe_access.obj->kind == AST_VAR) {
                                Symbol* var_sym2 = scope_resolve(s->current, var_name);
                                if (var_sym2) {
                                    ast->u.safe_access.ref.kind = var_sym2->kind;
                                    ast->u.safe_access.ref.index = var_sym2->index;
                                    ast->u.safe_access.ref.name = var_sym2->name ? strdup(var_sym2->name) : NULL;
                                    ast->u.safe_access.ref.type_kind = var_sym2->type ? var_sym2->type->kind : TYPE_UNKNOWN;
                                    ast->u.safe_access.ref.struct_name = var_sym2->type && var_sym2->type->struct_name ? strdup(var_sym2->type->struct_name) : NULL;
                                }
                            }
                        } else {
                            // 字段访问：查找字段索引
                            int field_found = 0;
                            for (int i = 0; i < struct_sym->struct_field_count; i++) {
                                if (strcmp(struct_sym->struct_field_names[i], name) == 0) {
                                    field_found = 1;
                                    ast->u.safe_access.field_index = i;
                                    break;
                                }
                            }
                            if (!field_found) {
                                const char* type_kind_name = (obj_type->kind == TYPE_CSTRUCT) ? "cstruct" : "struct";
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                 "%s 没有字段 '%s'", type_kind_name, name);
                            }
                        }
                    } else if (!struct_sym && obj_type->kind == TYPE_CSTRUCT && obj_type->struct_name) {
                        // 跨模块导入的 cstruct
                        ObjCStructDef* cdef = cstruct_def_find(obj_type->struct_name);
                        if (cdef && !ast->u.safe_access.is_call) {
                            int idx = cstruct_get_field_index(cdef, name);
                            if (idx >= 0) {
                                ast->u.safe_access.field_index = idx;
                            } else {
                                error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                                 "cstruct 没有字段 '%s'", name);
                            }
                        }
                    }
                }
                if (obj_type) {
                    // ★ 2026-12-02（压测发现）：`u?.m(args)` 此前**只 visit 实参、从不比对签名**
                    //   ⇒ `Util? u; u?.take("hello")`（take 要 SongRow）编译全绿、运行期才炸
                    //   （同文件 / 跨模块都中招；普通 `u.m(...)` 两条路径都查）。
                    //   复用共享检查器：struct 走占位符/符号表（含 v55 的方法类型形参代入），
                    //   face 走 face 方法检查。判不了的类型（native 等）由检查器自行跳过，不误报。
                    if (ast->u.safe_access.is_call) {
                        if (obj_type->kind == TYPE_FACE) {
                            semantic_check_face_method_args(s, obj_type->struct_name, name,
                                                            &ast->u.safe_access.args,
                                                            ast->line, ast->column, obj_type);
                        } else {
                            semantic_check_method_args_from_placeholder(
                                s, obj_type->struct_name, name,
                                &ast->u.safe_access.args, ast->line, ast->column, obj_type,
                                ast->u.safe_access.generic_type_args,
                                ast->u.safe_access.generic_type_count);
                        }
                    }
                    type_free(obj_type);
                }
            }
            break;