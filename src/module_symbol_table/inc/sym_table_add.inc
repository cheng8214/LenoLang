// 添加函数符号
void module_symbol_table_add_func(ModuleSymbolTable* table, const char* name, TypeKind return_type, const char* return_struct_name, int type_param_count, TypeInfo* return_type_info, const char* param_text, int param_count, int default_count, char** param_default_texts, int is_async) {
    if (!table || !name) return;

    // 扩容
    if (table->func_count >= table->func_capacity) {
        int new_capacity = table->func_capacity == 0 ? INITIAL_CAPACITY : table->func_capacity * 2;
        ModuleFuncSymbol* new_funcs = (ModuleFuncSymbol*)realloc(table->funcs, sizeof(ModuleFuncSymbol) * new_capacity);
        if (!new_funcs) return;
        table->funcs = new_funcs;
        table->func_capacity = new_capacity;
    }

    ModuleFuncSymbol* func = &table->funcs[table->func_count++];
    func->name = strdup(name);
    func->return_type = return_type;
    func->return_type_info = return_type_info ? type_copy(return_type_info) : NULL;
    func->return_struct_name = return_struct_name ? strdup(return_struct_name) : NULL;
    func->type_param_count = type_param_count;
    // v31：类型形参名由 scan_func.inc 在 add 之后填（同 param_types 的做法）
    //   —— 这里**必须**显式置空：table->funcs 是 realloc 扩容的，新槽位是垃圾值。
    func->type_param_names = NULL;
    func->type_param_constraints = NULL;   // v57：泛型约束名（由 AST 填充器 set 上来）
    func->param_text = param_text ? strdup(param_text) : NULL;
    func->param_count = param_count;
    func->default_count = default_count;
    func->param_default_texts = NULL;
    func->line = 0;  // 默认值，由 scan_func.inc 设置
    func->is_async = is_async;   // ★ 必须显式赋值（同下面的注释：扩容槽位是垃圾值）
    // v39：@optkeys 注解（由 AST 填充器随后 set 上来）
    //   ⚠ 同上面几条：realloc 扩容后新槽位是**垃圾值**，不置空会读到野指针 ✗
    func->optkeys = NULL;
    // ⑱ 转正：参数类型（由 scan_func.inc 在 add 之后填；这里**必须**显式置空 ——
    // table->funcs 是 realloc 扩容的，新槽位里是垃圾值，不初始化会读到野指针）
    func->param_types = NULL;
    func->param_struct_names = NULL;
    func->param_type_infos = NULL;   // v51：完整参数类型（由 AST 填充器 / 缓存反序列化填）
    if (param_count > 0) {
        func->param_default_texts = (char**)calloc(param_count, sizeof(char*));
        for (int i = 0; i < param_count; i++) {
            if (param_default_texts && param_default_texts[i]) {
                func->param_default_texts[i] = strdup(param_default_texts[i]);
            }
        }
    }
}

// 添加 struct 符号
void module_symbol_table_add_struct(ModuleSymbolTable* table, const char* name, int field_count, ModuleStructField* fields, int method_count, ModuleStructMethod* methods, int is_cstruct, int type_param_count, char** type_param_names, int is_exported) {
    if (!table || !name) return;

    // 扩容
    if (table->struct_count >= table->struct_capacity) {
        int new_capacity = table->struct_capacity == 0 ? INITIAL_CAPACITY : table->struct_capacity * 2;
        ModuleStructSymbol* new_structs = (ModuleStructSymbol*)realloc(table->structs, sizeof(ModuleStructSymbol) * new_capacity);
        if (!new_structs) return;
        table->structs = new_structs;
        table->struct_capacity = new_capacity;
    }

    ModuleStructSymbol* st = &table->structs[table->struct_count++];
    st->name = strdup(name);
    st->field_count = field_count;
    st->fields = NULL;
    st->method_count = method_count;
    st->methods = NULL;
    st->is_cstruct = is_cstruct;
    st->impl_count = 0;
    st->impl_names = NULL;
    st->type_param_count = type_param_count;
    st->type_param_names = NULL;
    st->type_param_constraints = NULL;
    st->const_names = NULL;
    st->const_value_strs = NULL;
    st->const_count = 0;
    st->def_line = 0;  // 默认值，由 scan_struct.inc 设置
    st->is_exported = is_exported;   // ★ 2026-11-28：跨模块可见性（export / use 再导出）
    if (type_param_count > 0 && type_param_names) {
        st->type_param_names = (char**)malloc(sizeof(char*) * type_param_count);
        for (int i = 0; i < type_param_count; i++) {
            st->type_param_names[i] = strdup(type_param_names[i]);
        }
    }

    if (field_count > 0 && fields) {
        st->fields = (ModuleStructField*)calloc(field_count, sizeof(ModuleStructField));
        for (int i = 0; i < field_count; i++) {
            st->fields[i].name = strdup(fields[i].name);
            st->fields[i].type = fields[i].type;
            st->fields[i].struct_name = fields[i].struct_name ? strdup(fields[i].struct_name) : NULL;
            st->fields[i].element_type = fields[i].element_type;
            st->fields[i].element_struct_name = fields[i].element_struct_name ? strdup(fields[i].element_struct_name) : NULL;
            st->fields[i].type_info = fields[i].type_info ? type_copy(fields[i].type_info) : NULL;
            st->fields[i].nullable = fields[i].nullable;
            st->fields[i].array_dim = fields[i].array_dim;   // cstruct 数组字段维度（跨模块下标必需）
        // ★ pri：逐项拷贝必须带上私有位 ✗（漏了它 = 扫描器写着 1，语义侧查到 0 ✓
        //   —— 实测就是这么被坑掉的：扫描器打印 priv=1，检查处打印 priv=0）
        st->fields[i].is_private = fields[i].is_private;
            st->fields[i].line = fields[i].line;
        }
    }

    if (method_count > 0 && methods) {
        // ★ 必须 calloc：这是**逐字段手工深拷贝**，新增字段极易漏拷 ⇒ 漏掉的那个字段
        //   在目标里就是**未初始化垃圾**（malloc 不置零）。实测踩过：C2 给
        //   ModuleStructMethod 加了 is_async 后忘了在这里拷 ⇒ 跨模块方法的 is_async
        //   是垃圾值、偶尔为 1 ⇒ 普通方法被当成 async（返回 Future、打印成 [object]），
        //   失败点还随内存布局漂移（test_use_return_edge / test_inline_module_var 等 6 个）。
        //   calloc 至少让"漏拷的字段"退化成 0（安全默认），而不是随机行为。
        st->methods = (ModuleStructMethod*)calloc(method_count, sizeof(ModuleStructMethod));
        for (int i = 0; i < method_count; i++) {
            st->methods[i].name = strdup(methods[i].name);
            st->methods[i].is_async = methods[i].is_async;
        st->methods[i].is_private = methods[i].is_private; // ★ pri：与字段侧同一个坑 ✗（漏了它=写入 1 读出 0）   // C2：漏掉它就是上面那个坑
        st->methods[i].is_mut = methods[i].is_mut;         // ★ 2026-11-26（v45）：同一个坑的第三次 ——
                                                           //   漏了它，`mut` 方法跨模块永远是 0（实测：
                                                           //   导出端打印 mut=1、消费端打印 mut=0）。
            st->methods[i].return_type = methods[i].return_type;
            st->methods[i].return_type_info = methods[i].return_type_info ? type_copy(methods[i].return_type_info) : NULL;
            st->methods[i].return_struct_name = methods[i].return_struct_name ? strdup(methods[i].return_struct_name) : NULL;
            st->methods[i].return_type_param_name = methods[i].return_type_param_name ? strdup(methods[i].return_type_param_name) : NULL;
            st->methods[i].return_generic_count = methods[i].return_generic_count;
            st->methods[i].return_generic_param_names = NULL;
            if (methods[i].return_generic_count > 0 && methods[i].return_generic_param_names) {
                st->methods[i].return_generic_param_names = (char**)malloc(sizeof(char*) * methods[i].return_generic_count);
                for (int gi = 0; gi < methods[i].return_generic_count; gi++) {
                    st->methods[i].return_generic_param_names[gi] = strdup(methods[i].return_generic_param_names[gi]);
                }
            }
            st->methods[i].param_count = methods[i].param_count;
            st->methods[i].param_types = NULL;
            st->methods[i].param_generic_names = NULL;
            st->methods[i].line = methods[i].line;
            if (methods[i].param_count > 0 && methods[i].param_types) {
                st->methods[i].param_types = (TypeKind*)malloc(sizeof(TypeKind) * methods[i].param_count);
                for (int j = 0; j < methods[i].param_count; j++) {
                    st->methods[i].param_types[j] = methods[i].param_types[j];
                }
            }
            // 深拷贝聚合类型参数名（struct/face/cstruct/clib；⑯ 补的字段）
            st->methods[i].param_struct_names = NULL;
            if (methods[i].param_count > 0 && methods[i].param_struct_names) {
                int has_sname = 0;
                for (int j = 0; j < methods[i].param_count; j++) {
                    if (methods[i].param_struct_names[j]) { has_sname = 1; break; }
                }
                if (has_sname) {
                    st->methods[i].param_struct_names = (char**)malloc(sizeof(char*) * methods[i].param_count);
                    for (int j = 0; j < methods[i].param_count; j++) {
                        st->methods[i].param_struct_names[j] = methods[i].param_struct_names[j]
                            ? strdup(methods[i].param_struct_names[j]) : NULL;
                    }
                }
            }
            // ★ 2026-12-02（v52）：完整参数类型（M15 方法侧）—— 深拷贝，消费方只读
            st->methods[i].param_type_infos = NULL;
            if (methods[i].param_count > 0 && methods[i].param_type_infos) {
                TypeInfo** pin = (TypeInfo**)calloc((size_t)methods[i].param_count, sizeof(TypeInfo*));
                if (pin) {
                    for (int j = 0; j < methods[i].param_count; j++) {
                        if (methods[i].param_type_infos[j]) {
                            pin[j] = type_copy(methods[i].param_type_infos[j]);
                        }
                    }
                    st->methods[i].param_type_infos = pin;
                }
            }
            // 深拷贝泛型参数名
            if (methods[i].param_count > 0 && methods[i].param_generic_names) {
                int has_generic = 0;
                for (int j = 0; j < methods[i].param_count; j++) {
                    if (methods[i].param_generic_names[j]) { has_generic = 1; break; }
                }
                if (has_generic) {
                    st->methods[i].param_generic_names = (char**)malloc(sizeof(char*) * methods[i].param_count);
                    for (int j = 0; j < methods[i].param_count; j++) {
                        st->methods[i].param_generic_names[j] = methods[i].param_generic_names[j]
                            ? strdup(methods[i].param_generic_names[j]) : NULL;
                    }
                }
            }
            // v38：参数列表文本（悬停/参数提示用；calloc 已置 NULL，这里补深拷贝）
            st->methods[i].param_text = methods[i].param_text ? strdup(methods[i].param_text) : NULL;
            // ★ v55：方法自己的类型形参名（跨模块泛型方法显式实参代入用）
            st->methods[i].type_param_count = methods[i].type_param_count;
            st->methods[i].type_param_names = NULL;
            if (methods[i].type_param_count > 0 && methods[i].type_param_names) {
                st->methods[i].type_param_names = (char**)calloc((size_t)methods[i].type_param_count, sizeof(char*));
                if (st->methods[i].type_param_names) {
                    for (int ti = 0; ti < methods[i].type_param_count; ti++) {
                        st->methods[i].type_param_names[ti] = methods[i].type_param_names[ti]
                            ? strdup(methods[i].type_param_names[ti]) : NULL;
                    }
                }
            }
            // v58：方法自己的类型形参约束（与 type_param_names 按下标对齐）
            st->methods[i].type_param_constraints = NULL;
            if (methods[i].type_param_count > 0 && methods[i].type_param_constraints) {
                st->methods[i].type_param_constraints =
                    (char**)calloc((size_t)methods[i].type_param_count, sizeof(char*));
                if (st->methods[i].type_param_constraints) {
                    for (int ti = 0; ti < methods[i].type_param_count; ti++) {
                        st->methods[i].type_param_constraints[ti] =
                            methods[i].type_param_constraints[ti]
                                ? strdup(methods[i].type_param_constraints[ti]) : NULL;
                    }
                }
            }
            // 深拷贝默认参数（2026-10-02：漏了它 = 跨模块方法调用补不出默认值 ⇒ 静默垃圾 ✗）
            st->methods[i].default_count = methods[i].default_count;
            if (methods[i].param_count > 0 && methods[i].param_default_texts) {
                int has_dtext = 0;
                for (int j = 0; j < methods[i].param_count; j++) {
                    if (methods[i].param_default_texts[j]) { has_dtext = 1; break; }
                }
                if (has_dtext) {
                    st->methods[i].param_default_texts =
                        (char**)calloc((size_t)methods[i].param_count, sizeof(char*));
                    for (int j = 0; j < methods[i].param_count; j++) {
                        st->methods[i].param_default_texts[j] = methods[i].param_default_texts[j]
                            ? strdup(methods[i].param_default_texts[j]) : NULL;
                    }
                }
            }
        }
    }
}

// 设置 struct 的 impl 列表（S10：AST 填充器的建表路径用 —— add_struct 不带 impl 形参）
void module_symbol_table_set_struct_impls(ModuleSymbolTable* table, const char* struct_name,
                                          int impl_count, char** impl_names) {
    if (!table || !struct_name || impl_count < 0) return;
    ModuleStructSymbol* st = module_symbol_table_find_struct(table, struct_name);
    if (!st) return;
    char** names = (char**)malloc(sizeof(char*) * (impl_count > 0 ? (size_t)impl_count : 1));
    if (!names) return;
    for (int i = 0; i < impl_count; i++) {
        names[i] = (impl_names && impl_names[i]) ? strdup(impl_names[i]) : NULL;
    }
    st->impl_count = impl_count;
    st->impl_names = names;   // 旧数组不释放：同其它覆盖路径（量小、先避 use-after-free ✓）
}

// 设置泛型 struct 的约束名数组（与 type_param_names 按下标对齐，NULL 项 = 无约束）
void module_symbol_table_set_struct_constraints(ModuleSymbolTable* table, const char* struct_name,
                                                int count, char** constraints) {
    if (!table || !struct_name || count < 0) return;
    ModuleStructSymbol* st = module_symbol_table_find_struct(table, struct_name);
    if (!st) return;
    char** names = (char**)calloc((size_t)(count > 0 ? count : 1), sizeof(char*));
    if (!names) return;
    for (int i = 0; i < count; i++) {
        names[i] = (constraints && constraints[i]) ? strdup(constraints[i]) : NULL;
    }
    st->type_param_constraints = names;   // 旧数组不释放（与 impl/const 的覆盖路径同口径）
}

// ★ 2026-12-03（v56）：设置模块**函数**的泛型约束名数组（与 type_param_names 按下标对齐，
//   NULL 项 = 无约束）。供跨模块 `m.show(new Rock())` 校验 `show[T: Named]` 的约束 ——
//   此前只有 struct 侧有约束、函数侧没有 ⇒ 跨模块静默放过、运行期才炸 ✗
void module_symbol_table_set_func_constraints(ModuleSymbolTable* table, const char* name,
                                              int count, char** constraints) {
    if (!table || !name || count < 0) return;
    ModuleFuncSymbol* fn = module_symbol_table_find_func(table, name);
    if (!fn) return;
    char** names = (char**)calloc((size_t)(count > 0 ? count : 1), sizeof(char*));
    if (!names) return;
    for (int i = 0; i < count; i++) {
        names[i] = (constraints && constraints[i]) ? strdup(constraints[i]) : NULL;
    }
    fn->type_param_constraints = names;   // 旧数组不释放（与 struct 版同口径）
}

// 设置 struct 的关联常量（S10：AST 填充器的建表路径用 —— add_struct 不带 const 形参）
void module_symbol_table_set_struct_consts(ModuleSymbolTable* table, const char* struct_name,
                                           int const_count, char** const_names, char** const_value_strs) {
    if (!table || !struct_name || const_count < 0) return;
    ModuleStructSymbol* st = module_symbol_table_find_struct(table, struct_name);
    if (!st) return;
    char** names = (char**)malloc(sizeof(char*) * (const_count > 0 ? (size_t)const_count : 1));
    char** vals = (char**)calloc((size_t)(const_count > 0 ? const_count : 1), sizeof(char*));
    if (!names || !vals) {
        free(names);
        free(vals);
        return;
    }
    for (int i = 0; i < const_count; i++) {
        names[i] = (const_names && const_names[i]) ? strdup(const_names[i]) : NULL;
        vals[i] = (const_value_strs && const_value_strs[i]) ? strdup(const_value_strs[i]) : NULL;
    }
    st->const_count = const_count;
    st->const_names = names;
    st->const_value_strs = vals;   // 旧数组不释放：同其它覆盖路径（量小、先避 use-after-free ✓）
}

// 查找函数符号
ModuleFuncSymbol* module_symbol_table_find_func(ModuleSymbolTable* table, const char* func_name) {
    if (!table || !func_name) return NULL;

    for (int i = 0; i < table->func_count; i++) {
        if (strcmp(table->funcs[i].name, func_name) == 0) {
            return &table->funcs[i];
        }
    }
    return NULL;
}

// 查找 struct 符号
ModuleStructSymbol* module_symbol_table_find_struct(ModuleSymbolTable* table, const char* struct_name) {
    if (!table || !struct_name) return NULL;

    for (int i = 0; i < table->struct_count; i++) {
        if (strcmp(table->structs[i].name, struct_name) == 0) {
            return &table->structs[i];
        }
    }
    return NULL;
}

// 查找 struct 方法
ModuleStructMethod* module_symbol_table_find_struct_method(ModuleSymbolTable* table, const char* struct_name, const char* method_name) {
    if (!table || !struct_name || !method_name) return NULL;

    ModuleStructSymbol* st = module_symbol_table_find_struct(table, struct_name);
    if (!st || !st->methods) return NULL;

    char full_method_name[256];
    snprintf(full_method_name, sizeof(full_method_name), "%s::%s", struct_name, method_name);

    for (int i = 0; i < st->method_count; i++) {
        if (strcmp(st->methods[i].name, full_method_name) == 0) {
            return &st->methods[i];
        }
    }
    return NULL;
}

// 查找 enum 符号
ModuleEnumSymbol* module_symbol_table_find_enum(ModuleSymbolTable* table, const char* enum_name) {
    if (!table || !enum_name) return NULL;

    for (int i = 0; i < table->enum_count; i++) {
        if (strcmp(table->enums[i].name, enum_name) == 0) {
            return &table->enums[i];
        }
    }
    return NULL;
}

// 添加 enum 符号
void module_symbol_table_add_enum(ModuleSymbolTable* table, const char* name, int member_count,
                                  char** member_names, int64_t* member_values,
                                  const int* member_param_counts,
                                  TypeInfo*** member_param_types, int is_exported) {
    if (!table || !name) return;

    // 扩容
    if (table->enum_count >= table->enum_capacity) {
        int new_capacity = table->enum_capacity == 0 ? INITIAL_CAPACITY : table->enum_capacity * 2;
        ModuleEnumSymbol* new_enums = (ModuleEnumSymbol*)realloc(table->enums, sizeof(ModuleEnumSymbol) * new_capacity);
        if (!new_enums) return;
        table->enums = new_enums;
        table->enum_capacity = new_capacity;
    }

    ModuleEnumSymbol* en = &table->enums[table->enum_count++];
    en->name = strdup(name);
    en->member_count = member_count;
    en->member_names = NULL;
    en->member_values = NULL;
    en->member_param_counts = NULL;
    en->member_param_types = NULL;
    en->is_exported = is_exported;   // ★ 2026-11-28：跨模块可见性（export / use 再导出）
    if (member_count > 0 && member_names) {
        en->member_names = (char**)malloc(sizeof(char*) * member_count);
        en->member_values = (int64_t*)malloc(sizeof(int64_t) * member_count);
        for (int i = 0; i < member_count; i++) {
            en->member_names[i] = strdup(member_names[i]);
            // 值一律原样接收：自动递增已在扫描阶段（scan_enum.inc）解析完毕。
            // 这里曾用 `member_values[i] != -1` 判「是否有显式值」，于是显式写 `= -1` 的成员
            // 会被改写成下标 i（enum 用 -1 当错误码是常见写法，静默出错）。
            en->member_values[i] = member_values ? member_values[i] : 0;
        }
    }
    // ★ 2026-11-10（P4 enum 载荷，LENOSYMC v44）：载荷参数个数 + 参数类型（深拷贝）。
    //   只有带载荷 enum 才分配；纯 int 枚举保持两个 NULL ⇒ 老行为零变化。
    if (member_param_counts && member_count > 0) {
        int total = 0;
        for (int i = 0; i < member_count; i++) total += member_param_counts[i];
        if (total > 0) {
            en->member_param_counts = (int*)malloc(sizeof(int) * member_count);
            for (int i = 0; i < member_count; i++) {
                en->member_param_counts[i] = member_param_counts[i];
            }
            en->member_param_types = (TypeInfo***)calloc((size_t)member_count, sizeof(TypeInfo**));
            for (int i = 0; i < member_count; i++) {
                int pc = member_param_counts[i];
                if (pc <= 0) continue;
                en->member_param_types[i] = (TypeInfo**)calloc((size_t)pc, sizeof(TypeInfo*));
                for (int k = 0; k < pc; k++) {
                    TypeInfo* src = (member_param_types && member_param_types[i])
                                        ? member_param_types[i][k] : NULL;
                    en->member_param_types[i][k] = src ? type_copy(src) : type_new(TYPE_ANY);
                }
            }
        }
    }
}

int module_symbol_table_enum_is_payload(const ModuleEnumSymbol* es) {
    if (!es || !es->member_param_counts) return 0;
    for (int i = 0; i < es->member_count; i++) {
        if (es->member_param_counts[i] > 0) return 1;
    }
    return 0;
}

int module_symbol_table_enum_member_base(const ModuleEnumSymbol* es, int mi) {
    if (!es || !es->member_param_counts || mi <= 0) return 0;
    int base = 0;
    for (int i = 0; i < mi && i < es->member_count; i++) {
        base += es->member_param_counts[i];
    }
    return base;
}

// 查找 face 符号
ModuleFaceSymbol* module_symbol_table_find_face(ModuleSymbolTable* table, const char* face_name) {
    if (!table || !face_name) return NULL;

    for (int i = 0; i < table->face_count; i++) {
        if (strcmp(table->faces[i].name, face_name) == 0) {
            return &table->faces[i];
        }
    }
    return NULL;
}

// 添加 face 符号
void module_symbol_table_add_face(ModuleSymbolTable* table, const char* name, int method_count, ModuleFaceMethodSymbol* methods, int type_param_count, int is_exported) {
    if (!table || !name) return;

    // 扩容
    if (table->face_count >= table->face_capacity) {
        int new_capacity = table->face_capacity == 0 ? INITIAL_CAPACITY : table->face_capacity * 2;
        ModuleFaceSymbol* new_faces = (ModuleFaceSymbol*)realloc(table->faces, sizeof(ModuleFaceSymbol) * new_capacity);
        if (!new_faces) return;
        table->faces = new_faces;
        table->face_capacity = new_capacity;
    }

    ModuleFaceSymbol* face = &table->faces[table->face_count++];
    face->name = strdup(name);
    face->method_count = method_count;
    face->type_param_count = type_param_count;
    face->is_exported = is_exported;   // ★ 2026-11-28：跨模块可见性（export / use 再导出）
    // 深拷贝 methods 数组
    if (method_count > 0 && methods) {
        face->methods = (ModuleFaceMethodSymbol*)malloc(sizeof(ModuleFaceMethodSymbol) * method_count);
        for (int i = 0; i < method_count; i++) {
            face->methods[i].name = strdup(methods[i].name);
            face->methods[i].return_type = methods[i].return_type;
            face->methods[i].return_struct_name = methods[i].return_struct_name ? strdup(methods[i].return_struct_name) : NULL;
            face->methods[i].param_count = methods[i].param_count;
            // ⑰-2：参数类型与聚合类型参数名（深拷贝；无名槽位保持 NULL）
            face->methods[i].param_types = NULL;
            face->methods[i].param_struct_names = NULL;
            if (methods[i].param_count > 0 && methods[i].param_types) {
                face->methods[i].param_types = (TypeKind*)malloc(sizeof(TypeKind) * methods[i].param_count);
                for (int j = 0; j < methods[i].param_count; j++) {
                    face->methods[i].param_types[j] = methods[i].param_types[j];
                }
            }
            if (methods[i].param_count > 0 && methods[i].param_struct_names) {
                int has_sname = 0;
                for (int j = 0; j < methods[i].param_count; j++) {
                    if (methods[i].param_struct_names[j]) { has_sname = 1; break; }
                }
                if (has_sname) {
                    face->methods[i].param_struct_names = (char**)calloc(methods[i].param_count, sizeof(char*));
                    for (int j = 0; j < methods[i].param_count; j++) {
                        face->methods[i].param_struct_names[j] = methods[i].param_struct_names[j]
                            ? strdup(methods[i].param_struct_names[j]) : NULL;
                    }
                }
            }
            // ★ 2026-12-02（v53）：完整参数类型（M15 第三段，face 方法侧）
            face->methods[i].param_type_infos = NULL;
            if (methods[i].param_count > 0 && methods[i].param_type_infos) {
                TypeInfo** pin = (TypeInfo**)calloc((size_t)methods[i].param_count, sizeof(TypeInfo*));
                if (pin) {
                    for (int j = 0; j < methods[i].param_count; j++) {
                        if (methods[i].param_type_infos[j]) {
                            pin[j] = type_copy(methods[i].param_type_infos[j]);
                        }
                    }
                    face->methods[i].param_type_infos = pin;
                }
            }
        }
    } else {
        face->methods = NULL;
    }
}

// 查找变量符号
ModuleVarSymbol* module_symbol_table_find_var(ModuleSymbolTable* table, const char* var_name) {
    if (!table || !var_name) return NULL;

    for (int i = 0; i < table->var_count; i++) {
        if (strcmp(table->vars[i].name, var_name) == 0) {
            return &table->vars[i];
        }
    }
    return NULL;
}

// 添加变量符号
void module_symbol_table_add_var(ModuleSymbolTable* table, const char* name, TypeKind type, const char* struct_name, int is_const, TypeInfo* type_info) {
    if (!table || !name) return;

    // 扩容
    if (table->var_count >= table->var_capacity) {
        int new_capacity = table->var_capacity == 0 ? INITIAL_CAPACITY : table->var_capacity * 2;
        ModuleVarSymbol* new_vars = (ModuleVarSymbol*)realloc(table->vars, sizeof(ModuleVarSymbol) * new_capacity);
        if (!new_vars) return;
        table->vars = new_vars;
        table->var_capacity = new_capacity;
    }

    ModuleVarSymbol* var = &table->vars[table->var_count++];
    var->name = strdup(name);
    var->type = type;
    var->struct_name = struct_name ? strdup(struct_name) : NULL;
    var->type_info = type_info ? type_copy(type_info) : NULL;
    var->is_const = is_const;
}

// 查找别名符号
ModuleAliasSymbol* module_symbol_table_find_alias(ModuleSymbolTable* table, const char* alias_name) {
    if (!table || !alias_name) return NULL;

    for (int i = 0; i < table->alias_count; i++) {
        if (strcmp(table->aliases[i].name, alias_name) == 0) {
            return &table->aliases[i];
        }
    }
    return NULL;
}

// 添加别名符号
void module_symbol_table_add_alias(ModuleSymbolTable* table, const char* name, TypeInfo* type_info,
                                   const char** type_params, int type_param_count, int is_exported) {
    if (!table || !name) return;

    // 扩容
    if (table->alias_count >= table->alias_capacity) {
        int new_capacity = table->alias_capacity == 0 ? INITIAL_CAPACITY : table->alias_capacity * 2;
        ModuleAliasSymbol* new_aliases = (ModuleAliasSymbol*)realloc(table->aliases, sizeof(ModuleAliasSymbol) * new_capacity);
        if (!new_aliases) return;
        table->aliases = new_aliases;
        table->alias_capacity = new_capacity;
    }

    ModuleAliasSymbol* alias = &table->aliases[table->alias_count++];
    alias->name = strdup(name);
    alias->type_info = type_info ? type_copy(type_info) : NULL;
    // ★ 2026-11-25：泛型形参名必须随符号走（body 里只有 `T` 的引用，名字在 parser 的别名表里，
    //   跨模块拿不到 ⇒ 消费端会当成非泛型别名）
    if (type_params && type_param_count > 0) {
        alias->type_param_count = type_param_count;
        alias->type_params = (char**)calloc((size_t)type_param_count, sizeof(char*));
        for (int i = 0; i < type_param_count; i++) {
            alias->type_params[i] = (type_params[i]) ? strdup(type_params[i]) : NULL;
        }
    } else {
        alias->type_params = NULL;
        alias->type_param_count = 0;
    }
    alias->is_exported = is_exported;   // ★ 2026-11-28：跨模块可见性（export / use 再导出）
}

// 查找 clib 符号
ModuleClibSymbol* module_symbol_table_find_clib(ModuleSymbolTable* table, const char* clib_name) {
    if (!table || !clib_name) return NULL;
    for (int i = 0; i < table->clib_count; i++) {
        if (strcmp(table->clibs[i].name, clib_name) == 0) return &table->clibs[i];
    }
    return NULL;
}

// 添加 clib 符号
void module_symbol_table_add_clib(ModuleSymbolTable* table, const char* name, int func_count, ModuleClibFuncSymbol* funcs) {
    if (!table || !name || func_count <= 0) return;

    if (table->clib_count >= table->clib_capacity) {
        int new_capacity = table->clib_capacity == 0 ? 8 : table->clib_capacity * 2;
        ModuleClibSymbol* new_clibs = (ModuleClibSymbol*)realloc(table->clibs, sizeof(ModuleClibSymbol) * new_capacity);
        if (!new_clibs) return;
        table->clibs = new_clibs;
        table->clib_capacity = new_capacity;
    }

    ModuleClibSymbol* cl = &table->clibs[table->clib_count++];
    cl->name = strdup(name);
    cl->func_count = func_count;
    cl->funcs = (ModuleClibFuncSymbol*)malloc(sizeof(ModuleClibFuncSymbol) * func_count);
    for (int i = 0; i < func_count; i++) {
        cl->funcs[i].name = strdup(funcs[i].name);
        cl->funcs[i].return_type = funcs[i].return_type;
        cl->funcs[i].return_element_type = funcs[i].return_element_type;
        cl->funcs[i].return_struct_name = funcs[i].return_struct_name ? strdup(funcs[i].return_struct_name) : NULL;
        cl->funcs[i].param_count = funcs[i].param_count;
        cl->funcs[i].param_types = (TypeKind*)malloc(sizeof(TypeKind) * funcs[i].param_count);
        cl->funcs[i].param_element_types = (TypeKind*)malloc(sizeof(TypeKind) * funcs[i].param_count);
        cl->funcs[i].param_struct_names = (char**)calloc(funcs[i].param_count, sizeof(char*));
        for (int j = 0; j < funcs[i].param_count; j++) {
            cl->funcs[i].param_types[j] = funcs[i].param_types[j];
            cl->funcs[i].param_element_types[j] = funcs[i].param_element_types[j];
            if (funcs[i].param_struct_names[j]) {
                cl->funcs[i].param_struct_names[j] = strdup(funcs[i].param_struct_names[j]);
            }
        }
    }
}

// clib 符号数量
int module_symbol_table_clib_count(ModuleSymbolTable* table) {
    return table ? table->clib_count : 0;
}

// 查找 cfunc 符号
ModuleCfuncSymbol* module_symbol_table_find_cfunc(ModuleSymbolTable* table, const char* cfunc_name) {
    if (!table || !cfunc_name) return NULL;
    for (int i = 0; i < table->cfunc_count; i++) {
        if (strcmp(table->cfuncs[i].name, cfunc_name) == 0) return &table->cfuncs[i];
    }
    return NULL;
}

// 添加 cfunc 符号
void module_symbol_table_add_cfunc(ModuleSymbolTable* table, const char* name,
    int param_count, TypeKind* param_types, TypeKind* param_element_types,
    char** param_struct_names, char** param_names,
    TypeKind return_type, TypeKind return_element_type, const char* return_struct_name) {
    if (!table || !name) return;

    // 扩容
    if (table->cfunc_count >= table->cfunc_capacity) {
        int new_capacity = table->cfunc_capacity == 0 ? 8 : table->cfunc_capacity * 2;
        ModuleCfuncSymbol* new_cfuncs = (ModuleCfuncSymbol*)realloc(table->cfuncs, sizeof(ModuleCfuncSymbol) * new_capacity);
        if (!new_cfuncs) return;
        table->cfuncs = new_cfuncs;
        table->cfunc_capacity = new_capacity;
    }

    ModuleCfuncSymbol* cf = &table->cfuncs[table->cfunc_count++];
    cf->name = strdup(name);
    cf->param_count = param_count;
    cf->return_type = return_type;
    cf->return_element_type = return_element_type;
    cf->return_struct_name = return_struct_name ? strdup(return_struct_name) : NULL;

    if (param_count > 0 && param_types) {
        cf->param_types = (TypeKind*)malloc(sizeof(TypeKind) * param_count);
        cf->param_element_types = (TypeKind*)malloc(sizeof(TypeKind) * param_count);
        cf->param_struct_names = (char**)calloc(param_count, sizeof(char*));
        cf->param_names = (char**)calloc(param_count, sizeof(char*));
        for (int i = 0; i < param_count; i++) {
            cf->param_types[i] = param_types[i];
            cf->param_element_types[i] = param_element_types ? param_element_types[i] : TYPE_PTR;
            if (param_struct_names && param_struct_names[i]) {
                cf->param_struct_names[i] = strdup(param_struct_names[i]);
            }
            if (param_names && param_names[i]) {
                cf->param_names[i] = strdup(param_names[i]);
            }
        }
    } else {
        cf->param_types = NULL;
        cf->param_element_types = NULL;
        cf->param_struct_names = NULL;
        cf->param_names = NULL;
    }
}

// cfunc 符号数量
int module_symbol_table_cfunc_count(ModuleSymbolTable* table) {
    return table ? table->cfunc_count : 0;
}

// 设置函数的 @optkeys（2026-10-31）：逗号分隔，"*" = 通配，NULL = 清除
//   仿 set_struct_impls 的做法 —— add_func 的形参已经很长，不必再挤一个进去 ✓
void module_symbol_table_set_func_optkeys(ModuleSymbolTable* table, const char* func_name,
                                          const char* keys_csv) {
    if (!table || !func_name) return;
    ModuleFuncSymbol* f = module_symbol_table_find_func(table, func_name);
    if (!f) return;
    free(f->optkeys);
    f->optkeys = keys_csv ? strdup(keys_csv) : NULL;
}

// ---- E1：use 符号名拼错时的相似名提示 ----
// 遍历符号表所有名字桶（struct/func/enum/face/var/alias/clib/cfunc），
// 找编辑距离最小的候选。返回"提示串"（\n  提示: 是否想用 'xxx'？），找不到返回空串。
static int sym_hint_levenshtein(const char* a, const char* b) {
    int la = strlen(a), lb = strlen(b);
    if (la >= 256 || lb >= 256) return 3;  // 过长直接放弃提示
    static int prev[256], cur[256];
    for (int j = 0; j <= lb; j++) prev[j] = j;
    for (int i = 1; i <= la; i++) {
        cur[0] = i;
        for (int j = 1; j <= lb; j++) {
            int cost = (a[i-1] == b[j-1]) ? 0 : 1;
            int m = prev[j] + 1;
            if (cur[j-1] + 1 < m) m = cur[j-1] + 1;
            if (prev[j-1] + cost < m) m = prev[j-1] + cost;
            cur[j] = m;
        }
        memcpy(prev, cur, sizeof(int) * (lb + 1));
    }
    return prev[lb];
}

const char* module_symbol_table_hint(ModuleSymbolTable* table, const char* name) {
    static char hint[128];
    hint[0] = '\0';
    if (!table || !name || !name[0]) return hint;
    const char* best = NULL;
    int best_dist = 3;  // 最多允许 2 次编辑距离
#define SYM_HINT_CHECK(nm) do { \
        if (nm && (nm)[0]) { \
            int d = sym_hint_levenshtein(name, (nm)); \
            if (d < best_dist) { best_dist = d; best = (nm); } \
        } \
    } while (0)
    for (int i = 0; i < table->struct_count; i++) SYM_HINT_CHECK(table->structs[i].name);
    for (int i = 0; i < table->func_count; i++)   SYM_HINT_CHECK(table->funcs[i].name);
    for (int i = 0; i < table->enum_count; i++)   SYM_HINT_CHECK(table->enums[i].name);
    for (int i = 0; i < table->face_count; i++)   SYM_HINT_CHECK(table->faces[i].name);
    for (int i = 0; i < table->var_count; i++)    SYM_HINT_CHECK(table->vars[i].name);
    for (int i = 0; i < table->alias_count; i++)  SYM_HINT_CHECK(table->aliases[i].name);
    for (int i = 0; i < table->clib_count; i++)   SYM_HINT_CHECK(table->clibs[i].name);
    for (int i = 0; i < table->cfunc_count; i++)  SYM_HINT_CHECK(table->cfuncs[i].name);
#undef SYM_HINT_CHECK
    if (best && strcmp(best, name) != 0) {
        snprintf(hint, sizeof(hint), "\n  提示: 是否想用 '%s'？", best);
    }
    return hint;
}

// ============================================================================


// ============================================================================
// 跨模块 extend 登记（2026-11-02，见 LenoDocsSrc/site/struct_extend_设计草案.html 第 12 节）
// ----------------------------------------------------------------------------
// 调用方（`lib/page_download.leno`）：`extend player.Player { func paint_dl }`
//   ⇒ 往**本模块**符号表登记一条"我扩展了 player.Player 的这些方法"。
// 使用方（主程序）：import 了 page_download ⇒ 读这条记录，注册 `Player::paint_dl`
//   占位符 ⇒ `p.paint_dl()` 的"方法存在"检查才通过（运行期由 OP_STRUCT_EXTEND
//   真正挂到 class 上，按名字查表，不需要编译期索引 ✓）。
// ⚠ 深拷贝编译期检查/调用点补默认值需要的字段（名字 / 参数类型 / 返回类型 / pri / async）；
//   泛型形参名这些扩展方法用不上，留空 —— 少拷贝只会让检查更宽松，不会误报 ✓
//   ★ 默认值文本**必须拷**（2026-11-04）：跨模块调用点省略默认参数时，codegen 只能从
//     这里补（拿不到定义模块的 AST）⇒ 漏拷就是运行期形参变 null。
// ============================================================================
ModuleExtendSymbol* module_symbol_table_add_extend(ModuleSymbolTable* table,
                                                   const char* module_name,
                                                   const char* type_name,
                                                   int method_count,
                                                   const ModuleStructMethod* methods) {
    if (!table || !type_name) return NULL;
    if (table->extend_count >= table->extend_capacity) {
        int cap = table->extend_capacity > 0 ? table->extend_capacity * 2 : 8;
        ModuleExtendSymbol* grown = (ModuleExtendSymbol*)realloc(
            table->extends, sizeof(ModuleExtendSymbol) * (size_t)cap);
        if (!grown) return NULL;
        table->extends = grown;
        table->extend_capacity = cap;
    }
    ModuleExtendSymbol* ex = &table->extends[table->extend_count++];
    memset(ex, 0, sizeof(*ex));
    ex->module_name = module_name ? strdup(module_name) : NULL;
    ex->type_name = strdup(type_name);

    if (method_count > 0 && methods) {
        ex->methods = (ModuleStructMethod*)calloc((size_t)method_count, sizeof(ModuleStructMethod));
        if (!ex->methods) {
            ex->method_count = 0;
            return ex;
        }
        ex->method_count = method_count;
        for (int i = 0; i < method_count; i++) {
            const ModuleStructMethod* src = &methods[i];
            ModuleStructMethod* dst = &ex->methods[i];
            dst->name = src->name ? strdup(src->name) : NULL;
            dst->return_type = src->return_type;
            dst->return_struct_name = src->return_struct_name ? strdup(src->return_struct_name) : NULL;
            dst->param_count = src->param_count;
            if (src->param_count > 0 && src->param_types) {
                dst->param_types = (TypeKind*)malloc(sizeof(TypeKind) * (size_t)src->param_count);
                if (dst->param_types) {
                    memcpy(dst->param_types, src->param_types, sizeof(TypeKind) * (size_t)src->param_count);
                }
            }
            // 聚合类型参数名（2026-11-04）：调用方据此区分"目标 struct 的类型参数 T"与真 struct
            if (src->param_count > 0 && src->param_struct_names) {
                dst->param_struct_names = (char**)calloc((size_t)src->param_count, sizeof(char*));
                if (dst->param_struct_names) {
                    for (int k = 0; k < src->param_count; k++) {
                        if (src->param_struct_names[k]) {
                            dst->param_struct_names[k] = strdup(src->param_struct_names[k]);
                        }
                    }
                }
            }
            dst->default_count = src->default_count;
            if (src->param_count > 0 && src->param_default_texts) {
                dst->param_default_texts = (char**)calloc((size_t)src->param_count, sizeof(char*));
                if (dst->param_default_texts) {
                    for (int k = 0; k < src->param_count; k++) {
                        if (src->param_default_texts[k]) {
                            dst->param_default_texts[k] = strdup(src->param_default_texts[k]);
                        }
                    }
                }
            }
            // ★ v52（M15）：完整参数类型（extend 方法的 `Array[SongRow]` 元素类型）
            dst->param_type_infos = NULL;
            if (src->param_count > 0 && src->param_type_infos) {
                dst->param_type_infos = (TypeInfo**)calloc((size_t)src->param_count, sizeof(TypeInfo*));
                if (dst->param_type_infos) {
                    for (int k = 0; k < src->param_count; k++) {
                        if (src->param_type_infos[k]) {
                            dst->param_type_infos[k] = type_copy(src->param_type_infos[k]);
                        }
                    }
                }
            }
            // ★ v55：方法自己的类型形参名（扩展方法 `func wrap[U](U x)` 跨模块显式实参代入用）
            dst->type_param_count = src->type_param_count;
            if (src->type_param_count > 0 && src->type_param_names) {
                dst->type_param_names = (char**)calloc((size_t)src->type_param_count, sizeof(char*));
                if (dst->type_param_names) {
                    for (int ti = 0; ti < src->type_param_count; ti++) {
                        if (src->type_param_names[ti]) {
                            dst->type_param_names[ti] = strdup(src->type_param_names[ti]);
                        }
                    }
                }
            }
            // v58：扩展方法的类型形参约束（同 struct 方法）
            dst->type_param_constraints = NULL;
            if (src->type_param_count > 0 && src->type_param_constraints) {
                dst->type_param_constraints =
                    (char**)calloc((size_t)src->type_param_count, sizeof(char*));
                if (dst->type_param_constraints) {
                    for (int ti = 0; ti < src->type_param_count; ti++) {
                        if (src->type_param_constraints[ti]) {
                            dst->type_param_constraints[ti] =
                                strdup(src->type_param_constraints[ti]);
                        }
                    }
                }
            }
            dst->is_async = src->is_async;
            dst->is_private = src->is_private;
            dst->line = src->line;
        }
    }
    return ex;
}