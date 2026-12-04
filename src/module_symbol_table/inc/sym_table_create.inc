// 创建模块符号表
ModuleSymbolTable* module_symbol_table_create(const char* module_path) {
    ModuleSymbolTable* table = (ModuleSymbolTable*)malloc(sizeof(ModuleSymbolTable));
    if (!table) return NULL;

    table->module_path = strdup(module_path);
    table->funcs = NULL;
    table->func_count = 0;
    table->func_capacity = 0;
    table->structs = NULL;
    table->struct_count = 0;
    table->struct_capacity = 0;
    // ★ 2026-11-02：跨模块 extend 登记（新增字段**必须在这里显式置空** —— 本函数是
    //   malloc + 逐字段赋值，不是整体 memset ⇒ 漏了就是读栈/堆上的垃圾指针，
    //   下一次 sym_table_clear_symbols 里 free 它直接炸（实测：537 个用例挂了 112 个 ✗）
    table->extends = NULL;
    table->extend_count = 0;
    table->extend_capacity = 0;
    table->enums = NULL;
    table->enum_count = 0;
    table->enum_capacity = 0;
    table->faces = NULL;
    table->face_count = 0;
    table->face_capacity = 0;
    table->vars = NULL;
    table->var_count = 0;
    table->var_capacity = 0;
    table->aliases = NULL;
    table->alias_count = 0;
    table->alias_capacity = 0;
    table->clibs = NULL;
    table->clib_count = 0;
    table->clib_capacity = 0;
    table->cfuncs = NULL;
    table->cfunc_count = 0;
    table->cfunc_capacity = 0;
    table->dep_paths = NULL;
    table->dep_count = 0;
    table->dep_capacity = 0;
    table->scanned = 0;
    table->shared = 0;

    return table;
}

// 释放符号内容（保留表壳：module_path 与 scanned/shared 等状态不变，各计数归零）
// 用途一：.lenosymc 反序列化中途失败 ⇒ 必须回到「空表」再重新扫描，否则会把
//         半张表 + 重扫结果叠在一起，产出重复符号；
// 用途二：module_symbol_table_destroy 复用它清理内容。
static void sym_table_clear_symbols(ModuleSymbolTable* table) {
    if (!table) return;

    // 释放函数符号
    for (int i = 0; i < table->func_count; i++) {
        free(table->funcs[i].name);
        free(table->funcs[i].return_struct_name);
        free(table->funcs[i].param_text);
        // ⑱ 转正：参数类型与聚合类型参数名
        free(table->funcs[i].param_types);
        if (table->funcs[i].param_struct_names) {
            for (int pi = 0; pi < table->funcs[i].param_count; pi++) {
                free(table->funcs[i].param_struct_names[pi]);
            }
            free(table->funcs[i].param_struct_names);
        }
        // ★ v51：完整参数类型（每个都是独立 type_copy ⇒ 逐个 type_free）
        if (table->funcs[i].param_type_infos) {
            for (int pi = 0; pi < table->funcs[i].param_count; pi++) {
                if (table->funcs[i].param_type_infos[pi]) {
                    type_free(table->funcs[i].param_type_infos[pi]);
                }
            }
            free(table->funcs[i].param_type_infos);
        }
        // v31: 泛型类型形参名
        if (table->funcs[i].type_param_names) {
            for (int tpi = 0; tpi < table->funcs[i].type_param_count; tpi++) {
                free(table->funcs[i].type_param_names[tpi]);
            }
            free(table->funcs[i].type_param_names);
        }
        // v56: 泛型约束名（与 type_param_names 按下标对齐）
        if (table->funcs[i].type_param_constraints) {
            for (int tpi = 0; tpi < table->funcs[i].type_param_count; tpi++) {
                free(table->funcs[i].type_param_constraints[tpi]);
            }
            free(table->funcs[i].type_param_constraints);
        }
        if (table->funcs[i].return_type_info) {
            type_free(table->funcs[i].return_type_info);
        }
        // 释放默认参数文本
        if (table->funcs[i].param_default_texts) {
            for (int j = 0; j < table->funcs[i].param_count; j++) {
                free(table->funcs[i].param_default_texts[j]);
            }
            free(table->funcs[i].param_default_texts);
        }
    }
    free(table->funcs);

    // 释放 struct 符号
    for (int i = 0; i < table->struct_count; i++) {
        free(table->structs[i].name);
        for (int j = 0; j < table->structs[i].field_count; j++) {
            free(table->structs[i].fields[j].name);
            free(table->structs[i].fields[j].struct_name);
            free(table->structs[i].fields[j].element_struct_name);
            if (table->structs[i].fields[j].type_info) {
                type_free(table->structs[i].fields[j].type_info);
            }
        }
        free(table->structs[i].fields);
        // 释放方法数组
        for (int j = 0; j < table->structs[i].method_count; j++) {
            free(table->structs[i].methods[j].name);
            free(table->structs[i].methods[j].return_struct_name);
            if (table->structs[i].methods[j].return_type_info) {
                type_free(table->structs[i].methods[j].return_type_info);
            }
            free(table->structs[i].methods[j].return_type_param_name);
            for (int gi = 0; gi < table->structs[i].methods[j].return_generic_count; gi++) {
                free(table->structs[i].methods[j].return_generic_param_names[gi]);
            }
            free(table->structs[i].methods[j].return_generic_param_names);
            free(table->structs[i].methods[j].param_types);
            // ★ v52：完整参数类型（add_struct 深拷贝 / 缓存反序列化都会填）
            if (table->structs[i].methods[j].param_type_infos) {
                for (int pi = 0; pi < table->structs[i].methods[j].param_count; pi++) {
                    if (table->structs[i].methods[j].param_type_infos[pi]) {
                        type_free(table->structs[i].methods[j].param_type_infos[pi]);
                    }
                }
                free(table->structs[i].methods[j].param_type_infos);
            }
            free(table->structs[i].methods[j].param_text);   // v38：参数列表文本
            // 聚合类型参数名（sym_table_add.inc 深拷贝进来的那组，此前漏释放）
            if (table->structs[i].methods[j].param_struct_names) {
                for (int pi = 0; pi < table->structs[i].methods[j].param_count; pi++) {
                    free(table->structs[i].methods[j].param_struct_names[pi]);
                }
                free(table->structs[i].methods[j].param_struct_names);
            }
            // 释放泛型参数名
            if (table->structs[i].methods[j].param_generic_names) {
                for (int pi = 0; pi < table->structs[i].methods[j].param_count; pi++) {
                    free(table->structs[i].methods[j].param_generic_names[pi]);
                }
                free(table->structs[i].methods[j].param_generic_names);
            }
            // v55：方法自己的类型形参名
            if (table->structs[i].methods[j].type_param_names) {
                for (int pi = 0; pi < table->structs[i].methods[j].type_param_count; pi++) {
                    free(table->structs[i].methods[j].type_param_names[pi]);
                }
                free(table->structs[i].methods[j].type_param_names);
            }
            // v58：方法自己的类型形参约束
            if (table->structs[i].methods[j].type_param_constraints) {
                for (int pi = 0; pi < table->structs[i].methods[j].type_param_count; pi++) {
                    free(table->structs[i].methods[j].type_param_constraints[pi]);
                }
                free(table->structs[i].methods[j].type_param_constraints);
            }
            // 释放默认值文本（v36）
            if (table->structs[i].methods[j].param_default_texts) {
                for (int pi = 0; pi < table->structs[i].methods[j].param_count; pi++) {
                    free(table->structs[i].methods[j].param_default_texts[pi]);
                }
                free(table->structs[i].methods[j].param_default_texts);
            }
        }
        free(table->structs[i].methods);
        // 释放 impl 名称数组
        for (int j = 0; j < table->structs[i].impl_count; j++) {
            free(table->structs[i].impl_names[j]);
        }
        free(table->structs[i].impl_names);
        // 释放泛型参数名数组
        for (int j = 0; j < table->structs[i].type_param_count; j++) {
            free(table->structs[i].type_param_names[j]);
        }
        free(table->structs[i].type_param_names);
        // ★ 2026-11-07：泛型约束名数组
        if (table->structs[i].type_param_constraints) {
            for (int j = 0; j < table->structs[i].type_param_count; j++) {
                free(table->structs[i].type_param_constraints[j]);
            }
            free(table->structs[i].type_param_constraints);
        }
        // 释放关联常量名数组
        for (int j = 0; j < table->structs[i].const_count; j++) {
            free(table->structs[i].const_names[j]);
            if (table->structs[i].const_value_strs && table->structs[i].const_value_strs[j]) {
                free(table->structs[i].const_value_strs[j]);
            }
        }
        free(table->structs[i].const_names);
        free(table->structs[i].const_value_strs);
    }
    free(table->structs);

    // 释放跨模块 extend 登记（2026-11-02）：方法数组里的字段与 struct 方法同一套 ✓
    for (int i = 0; i < table->extend_count; i++) {
        free(table->extends[i].module_name);
        free(table->extends[i].type_name);
        for (int j = 0; j < table->extends[i].method_count; j++) {
            free(table->extends[i].methods[j].name);
            free(table->extends[i].methods[j].return_struct_name);
            if (table->extends[i].methods[j].return_type_info) {
                type_free(table->extends[i].methods[j].return_type_info);
            }
            free(table->extends[i].methods[j].return_type_param_name);
            free(table->extends[i].methods[j].param_types);
            free(table->extends[i].methods[j].param_text);
            // ★ v52：extend 方法目前不填完整参数类型（add_extend 用 calloc ⇒ NULL），
            //   这里仍按同一口径释放，避免以后填上时漏释放 ✓
            if (table->extends[i].methods[j].param_type_infos) {
                for (int k = 0; k < table->extends[i].methods[j].param_count; k++) {
                    if (table->extends[i].methods[j].param_type_infos[k]) {
                        type_free(table->extends[i].methods[j].param_type_infos[k]);
                    }
                }
                free(table->extends[i].methods[j].param_type_infos);
            }
            // 2026-11-04：聚合类型参数名（add_extend / 缓存反序列化都会填）
            if (table->extends[i].methods[j].param_struct_names) {
                for (int k = 0; k < table->extends[i].methods[j].param_count; k++) {
                    free(table->extends[i].methods[j].param_struct_names[k]);
                }
                free(table->extends[i].methods[j].param_struct_names);
            }
            // 2026-11-04：默认值文本（add_extend / 缓存反序列化都会填）
            if (table->extends[i].methods[j].param_default_texts) {
                for (int k = 0; k < table->extends[i].methods[j].param_count; k++) {
                    free(table->extends[i].methods[j].param_default_texts[k]);
                }
                free(table->extends[i].methods[j].param_default_texts);
            }
            // v55：扩展方法自己的类型形参名
            if (table->extends[i].methods[j].type_param_names) {
                for (int k = 0; k < table->extends[i].methods[j].type_param_count; k++) {
                    free(table->extends[i].methods[j].type_param_names[k]);
                }
                free(table->extends[i].methods[j].type_param_names);
            }
            // v58：扩展方法的类型形参约束
            if (table->extends[i].methods[j].type_param_constraints) {
                for (int k = 0; k < table->extends[i].methods[j].type_param_count; k++) {
                    free(table->extends[i].methods[j].type_param_constraints[k]);
                }
                free(table->extends[i].methods[j].type_param_constraints);
            }
        }
        free(table->extends[i].methods);
    }
    free(table->extends);
    table->extends = NULL;
    table->extend_count = 0;
    table->extend_capacity = 0;

    // 释放 enum 符号
    for (int i = 0; i < table->enum_count; i++) {
        free(table->enums[i].name);
        for (int j = 0; j < table->enums[i].member_count; j++) {
            free(table->enums[i].member_names[j]);
        }
        free(table->enums[i].member_names);
        free(table->enums[i].member_values);
        // ★ 2026-11-10（P4 enum 载荷）：载荷参数个数 + 参数类型（纯 int 枚举这两个是 NULL）
        if (table->enums[i].member_param_counts) {
            for (int j = 0; j < table->enums[i].member_count; j++) {
                int pc = table->enums[i].member_param_counts[j];
                if (pc <= 0 || !table->enums[i].member_param_types) continue;
                for (int k = 0; k < pc; k++) {
                    if (table->enums[i].member_param_types[j][k]) {
                        type_free(table->enums[i].member_param_types[j][k]);
                    }
                }
                free(table->enums[i].member_param_types[j]);
            }
            free(table->enums[i].member_param_types);
            free(table->enums[i].member_param_counts);
        }
    }
    free(table->enums);

    // 释放 face 符号
    for (int i = 0; i < table->face_count; i++) {
        free(table->faces[i].name);
        for (int j = 0; j < table->faces[i].method_count; j++) {
            free(table->faces[i].methods[j].name);
            free(table->faces[i].methods[j].return_struct_name);
            // ⑰-2：参数类型与聚合类型参数名
            free(table->faces[i].methods[j].param_types);
            if (table->faces[i].methods[j].param_struct_names) {
                for (int pi = 0; pi < table->faces[i].methods[j].param_count; pi++) {
                    free(table->faces[i].methods[j].param_struct_names[pi]);
                }
                free(table->faces[i].methods[j].param_struct_names);
            }
            // ★ v53：完整参数类型（add_face 深拷贝 / 缓存反序列化都会填）
            if (table->faces[i].methods[j].param_type_infos) {
                for (int pi = 0; pi < table->faces[i].methods[j].param_count; pi++) {
                    if (table->faces[i].methods[j].param_type_infos[pi]) {
                        type_free(table->faces[i].methods[j].param_type_infos[pi]);
                    }
                }
                free(table->faces[i].methods[j].param_type_infos);
            }
        }
        free(table->faces[i].methods);
    }
    free(table->faces);

    // 释放变量符号
    for (int i = 0; i < table->var_count; i++) {
        free(table->vars[i].name);
        free(table->vars[i].struct_name);
        if (table->vars[i].type_info) {
            type_free(table->vars[i].type_info);
        }
    }
    free(table->vars);

    // 释放别名符号
    for (int i = 0; i < table->alias_count; i++) {
        free(table->aliases[i].name);
        if (table->aliases[i].type_info) {
            type_free(table->aliases[i].type_info);
        }
    }
    free(table->aliases);

    // 释放 clib 符号
    for (int i = 0; i < table->clib_count; i++) {
        free(table->clibs[i].name);
        for (int j = 0; j < table->clibs[i].func_count; j++) {
            free(table->clibs[i].funcs[j].name);
            free(table->clibs[i].funcs[j].return_struct_name);
            free(table->clibs[i].funcs[j].param_element_types);
            for (int k = 0; k < table->clibs[i].funcs[j].param_count; k++) {
                free(table->clibs[i].funcs[j].param_struct_names[k]);
            }
            free(table->clibs[i].funcs[j].param_types);
            free(table->clibs[i].funcs[j].param_struct_names);
        }
        free(table->clibs[i].funcs);
    }
    free(table->clibs);

    // 释放 cfunc 符号
    for (int i = 0; i < table->cfunc_count; i++) {
        free(table->cfuncs[i].name);
        free(table->cfuncs[i].param_types);
        free(table->cfuncs[i].param_element_types);
        free(table->cfuncs[i].return_struct_name);
        if (table->cfuncs[i].param_struct_names) {
            for (int j = 0; j < table->cfuncs[i].param_count; j++) {
                free(table->cfuncs[i].param_struct_names[j]);
            }
            free(table->cfuncs[i].param_struct_names);
        }
        if (table->cfuncs[i].param_names) {
            for (int j = 0; j < table->cfuncs[i].param_count; j++) {
                free(table->cfuncs[i].param_names[j]);
            }
            free(table->cfuncs[i].param_names);
        }
    }
    free(table->cfuncs);

    // 释放依赖路径数组
    for (int i = 0; i < table->dep_count; i++) {
        free(table->dep_paths[i]);
    }
    free(table->dep_paths);

    // 全部归零：调用方随后会往同一张表里重新扫描，必须从「空表」开始
    table->funcs = NULL;      table->func_count = 0;      table->func_capacity = 0;
    table->structs = NULL;    table->struct_count = 0;    table->struct_capacity = 0;
    table->enums = NULL;      table->enum_count = 0;      table->enum_capacity = 0;
    table->faces = NULL;      table->face_count = 0;      table->face_capacity = 0;
    table->vars = NULL;       table->var_count = 0;       table->var_capacity = 0;
    table->aliases = NULL;    table->alias_count = 0;     table->alias_capacity = 0;
    table->clibs = NULL;      table->clib_count = 0;      table->clib_capacity = 0;
    table->cfuncs = NULL;     table->cfunc_count = 0;     table->cfunc_capacity = 0;
    table->dep_paths = NULL;  table->dep_count = 0;       table->dep_capacity = 0;
}

// 销毁模块符号表
void module_symbol_table_destroy(ModuleSymbolTable* table) {
    if (!table) return;
    // 由进程内记忆化持有的表（module_symbol_table_get_shared 返回）不归调用方所有
    if (table->shared) return;
    sym_table_clear_symbols(table);
    free(table->module_path);
    free(table);
}
