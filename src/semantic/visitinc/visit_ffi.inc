        case AST_CSTRUCT_DEF:
            // 注册 cstruct 类型并计算布局
            {
                // ★ 2026-11-04：cstruct 的字段数在 `OP_CSTRUCT_DEF` 里用 `cw_u8` 编码 ⇒
                //   >255 会被截断，随后字段元数据被当成字节码 ⇒ 模块反序列化失败
                //   （实测 256 个字段：--check 全绿，运行报「内存反序列化失败(6)」✗）。
                //   判据 >255：255 能正常编码；256 写成 0。
                if (ast->u.cstruct_def.field_count > 255) {
                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                     "cstruct '%s' 有 %d 个字段，超出上限（最多 255 个）："
                                     "字段数在 cstruct 定义头里是 1 字节，超出会截断（运行期反序列化失败）；"
                                     "请拆成几个 cstruct（或把一部分字段收进嵌套 cstruct）",
                                     ast->u.cstruct_def.name, ast->u.cstruct_def.field_count);
                }

                // 1. 处理嵌套 cstruct 字段类型
                // 如果字段类型是 TYPE_STRUCT 且类型名对应一个已定义的 cstruct，
                // 则将其转换为 TYPE_CSTRUCT
                for (int i = 0; i < ast->u.cstruct_def.field_count; i++) {
                    TypeInfo* field_type = ast->u.cstruct_def.field_types[i];
                    if (field_type && field_type->kind == TYPE_STRUCT && field_type->struct_name) {
                        // 查找是否是已定义的 cstruct
                        Symbol* nested_cstruct = scope_resolve(s->current, field_type->struct_name);
                        if (nested_cstruct && nested_cstruct->type && nested_cstruct->type->kind == TYPE_CSTRUCT) {
                            // 转换为 TYPE_CSTRUCT
                            type_free(field_type);
                            ast->u.cstruct_def.field_types[i] = type_new(TYPE_CSTRUCT);
                            ast->u.cstruct_def.field_types[i]->struct_name = strdup(nested_cstruct->name);
                        }
                    }
                }

                // 2. 验证所有字段类型是否有效（必须是 C 布局类型）
                for (int i = 0; i < ast->u.cstruct_def.field_count; i++) {
                    TypeInfo* field_type = ast->u.cstruct_def.field_types[i];
                    if (!field_type || !c_layout_is_valid_field_type(field_type->kind)) {
                        // ★ 2026-11-08：把"哪些类型可用"写进文案 —— 此前只说"无效的 C 布局类型"，
                        //   从别的语言过来的人不知道 Leno 的 cstruct 要用 i32/i64 那一套 ✗
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                 "cstruct '%s' 的字段 '%s' 的类型 '%s' 不是 C 布局类型 —— "
                                 "请用 i8/i16/i32/i64、u8/u16/u32/u64、f32/f64、Ptr、"
                                 "或另一个 cstruct（数组写 `i32 a[4]`）",
                                 ast->u.cstruct_def.name,
                                 ast->u.cstruct_def.field_names[i],
                                 field_type ? type_to_string(field_type) : "?");
                    }

                    // ★ 2026-11-12：位域校验（`u32 a : 3`）
                    int bw = ast->u.cstruct_def.field_bit_widths
                                 ? ast->u.cstruct_def.field_bit_widths[i] : 0;
                    if (bw > 0) {
                        TypeKind bk = field_type ? field_type->kind : TYPE_ANY;
                        int is_int_kind = ((bk >= TYPE_I8 && bk <= TYPE_U64) ||
                                           (bk >= TYPE_C_INT && bk <= TYPE_C_SSIZE));
                        int unit_bits = is_int_kind ? c_layout_type_size(bk) * 8 : 0;
                        if (!is_int_kind) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                "cstruct '%s' 的位域字段 '%s' 必须是整数类型（i8..u64 / c_int..c_ssize），"
                                "不能用 '%s'",
                                ast->u.cstruct_def.name, ast->u.cstruct_def.field_names[i],
                                field_type ? type_to_string(field_type) : "?");
                        } else if (bw > unit_bits) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                "cstruct '%s' 的位域 '%s : %d' 超过存储单元宽度（'%s' 只有 %d 位）",
                                ast->u.cstruct_def.name, ast->u.cstruct_def.field_names[i], bw,
                                type_to_string(field_type), unit_bits);
                        }
                        if (ast->u.cstruct_def.field_array_dims &&
                            ast->u.cstruct_def.field_array_dims[i] != 0) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                "cstruct '%s' 的位域 '%s' 不能是数组",
                                ast->u.cstruct_def.name, ast->u.cstruct_def.field_names[i]);
                        }
                        if (ast->u.cstruct_def.is_union) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                "union '%s' 里不支持位域（C 的 union 位域布局各编译器不一致）",
                                ast->u.cstruct_def.name);
                        }
                        // ★ 2026-11-12：位域布局按**小端**实现（bit_offset 从 LSB 起算）。
                        //   大端平台上这样打包会**静默读反**（值错了、没有任何提示）⇒ 直接
                        //   编译报错，而不是让它跑起来才发现。判据是编译期宏，运行时零开销。
                        //   `LENO_FORCE_BE=1` 是**测试钩子**：让小端机器也能验证这条报错
                        //   （否则这段代码在本仓所有 CI 上都是"永不执行"）。
                        if (LENO_HOST_BIG_ENDIAN || getenv("LENO_FORCE_BE")) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                "cstruct '%s' 的位域 '%s : %d' 无法在这个目标上正确布局："
                                "位域按**小端**实现，大端平台上位序会反（值静默读错）—— "
                                "请改用位掩码手写（`(v >> n) & mask`），或去掉位域",
                                ast->u.cstruct_def.name, ast->u.cstruct_def.field_names[i], bw);
                        }
                    }
                }

                // 3. 计算 C 布局（字段偏移、总大小、对齐要求）
                // 读取 packed / align(N) 属性
                bool is_packed = ast->u.cstruct_def.is_packed;
                int explicit_align = ast->u.cstruct_def.explicit_align;

                int* field_offsets = (int*)malloc(sizeof(int) * ast->u.cstruct_def.field_count);
                int current_offset = 0;
                int max_alignment = 1;
                // 位域：每个字段"单元内位偏移"数组 + 当前单元的游标（见循环内说明）
                int* bit_offsets = (int*)calloc((size_t)ast->u.cstruct_def.field_count, sizeof(int));
                ast->u.cstruct_def.field_bit_offsets = bit_offsets;
                int bw_unit_off = -1;    // 当前位域单元的字节偏移（-1 = 没有）
                int bw_unit_size = 0;    // 单元大小（= 声明类型大小）
                int bw_used = 0;         // 单元内已用位数
                // ★ 2026-11-12：union 的布局 —— 所有字段偏移都是 0，总大小 = **最大字段**
                //   （再按最终对齐向上取整）。其余（字段表、读写、to_ptr/size/offset_of）
                //   全部复用 cstruct 的实现：字段只是偏移都等于 0 而已。
                bool is_union_layout = ast->u.cstruct_def.is_union;

                for (int i = 0; i < ast->u.cstruct_def.field_count; i++) {
                    TypeInfo* field_type = ast->u.cstruct_def.field_types[i];
                    int field_size = c_layout_type_size(field_type->kind);
                    int field_align = c_layout_type_align(field_type->kind);
                    int array_dim = ast->u.cstruct_def.field_array_dims[i];

                    // 如果是嵌套 cstruct，需要从符号表获取其大小和对齐
                    if (field_type->kind == TYPE_CSTRUCT && field_type->struct_name) {
                        Symbol* nested_cstruct = scope_resolve(s->current, field_type->struct_name);
                        if (nested_cstruct && nested_cstruct->type && nested_cstruct->type->kind == TYPE_CSTRUCT) {
                            // 使用已存储的 cstruct 布局信息
                            field_size = nested_cstruct->cstruct_size;
                            field_align = nested_cstruct->cstruct_alignment;
                            // packed 模式下嵌套 cstruct 也按 1 对齐
                            if (is_packed) {
                                field_align = 1;
                            }
                        }
                    }

                    // packed 模式下所有字段按 1 字节对齐（无 padding）
                    if (is_packed) {
                        field_align = 1;
                    }

                    // 更新最大对齐要求
                    if (field_align > max_alignment) {
                        max_alignment = field_align;
                    }

                    // 计算字段大小（数组字段需要乘以维度）
                    int field_total_size = field_size;
                    if (array_dim > 0) {
                        field_total_size = field_size * array_dim;
                    }

                    // ★ 2026-11-12：**位域**（`u32 a : 3`）的布局，按 C 的常见规则：
                    //   · 同类型、能塞进当前存储单元 ⇒ 接着往后排（LSB 起）；
                    //   · 类型变了 / 塞不下 / 宽度 0（`u32 :0` 强制新单元）⇒ 按类型对齐开新单元。
                    //   单元大小 = 声明类型大小；位偏移存在 field_bit_offsets[i]。
                    int bit_width = ast->u.cstruct_def.field_bit_widths
                                        ? ast->u.cstruct_def.field_bit_widths[i] : 0;
                    if (bit_width > 0) {
                        int unit_bits = field_size * 8;
                        if (bw_unit_off < 0 || bw_unit_size != field_size ||
                            bw_used + bit_width > unit_bits) {
                            current_offset = c_layout_align_up(current_offset, field_align);
                            bw_unit_off = current_offset;
                            bw_unit_size = field_size;
                            bw_used = 0;
                            current_offset += field_size;
                        }
                        field_offsets[i] = bw_unit_off;
                        bit_offsets[i] = bw_used;
                        bw_used += bit_width;
                        continue;   // 位域不参与"整字段偏移"的常规推进
                    }
                    if (bit_width == 0 && ast->u.cstruct_def.field_bit_widths &&
                        ast->u.cstruct_def.field_bit_widths[i] == 0) {
                        // 普通字段 ⇒ 结束当前位域单元（后续位域开新单元）
                        bw_unit_off = -1;
                        bw_unit_size = 0;
                        bw_used = 0;
                    }

                    if (is_union_layout) {
                        // union：所有字段共用起始地址；current_offset 在此语义下
                        // 累积"最大字段大小"
                        field_offsets[i] = 0;
                        if (field_total_size > current_offset) {
                            current_offset = field_total_size;
                        }
                    } else {
                        // 对齐当前偏移
                        current_offset = c_layout_align_up(current_offset, field_align);
                        field_offsets[i] = current_offset;
                        current_offset += field_total_size;
                    }
                }

                // 应用显式对齐：最终对齐 = max(自然对齐, explicit_align)
                int final_alignment = max_alignment;
                if (explicit_align > final_alignment) {
                    final_alignment = explicit_align;
                }

                // 结构体总大小需要按最终对齐要求对齐
                int total_size = c_layout_align_up(current_offset, final_alignment);

                // 保存布局信息到 AST
                ast->u.cstruct_def.field_offsets = field_offsets;
                ast->u.cstruct_def.total_size = total_size;
                ast->u.cstruct_def.alignment = final_alignment;

                // 4. 注册到符号表（或更新已预注册的符号）
                TypeInfo* cstruct_type = type_new(TYPE_CSTRUCT);
                cstruct_type->struct_name = strdup(ast->u.cstruct_def.name);

                SymKind kind;
                if (s->current && s->current->parent == NULL) {
                    kind = s->is_module ? SYM_MODULE : SYM_GLOBAL;
                } else {
                    kind = SYM_LOCAL;
                }

                // 先检查是否已经预注册
                Symbol* sym = scope_resolve_local(s->current, ast->u.cstruct_def.name);
                if (sym && sym->type && sym->type->kind == TYPE_CSTRUCT) {
                    // 同名同种类：type_decl_ast 为空 = 预注册刚建的、主阶段还没认领（同一条声明）；
                    // 已有值且不等于当前 AST = 源码里真的又写了一条同种类同名声明 ⇒ 报重复定义。
                    // 此前只看 kind 就无条件复用，`cstruct E1 {..}` 写两遍静默通过、后写的那份生效。
                    if (sym->type_decl_ast && sym->type_decl_ast != (const void*)ast) {
                        error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                                         "cstruct '%s' 重复定义", ast->u.cstruct_def.name);
                        type_free(cstruct_type);
                        break;  // 不更新符号、不写全局定义表
                    }
                    // 已预注册（或同一条声明重复进入），更新现有符号
                    type_free(sym->type);
                    sym->type = cstruct_type;
                    sym->type_decl_ast = ast;
                } else {
                    // 未注册，创建新符号
                    sym = scope_define(s->current, ast->u.cstruct_def.name, kind);
                    if (sym) sym->type_decl_ast = ast;
                }

                if (sym) {
                    sym->type = cstruct_type;
                    // 保存符号引用信息
                    ast->u.cstruct_def.ref.kind = sym->kind;
                    ast->u.cstruct_def.ref.index = sym->index;
                    // parser 已分配过 ref.name ⇒ 覆盖前先释放
                    free(ast->u.cstruct_def.ref.name);
                    ast->u.cstruct_def.ref.name = strdup(sym->name);
                    ast->u.cstruct_def.ref.type_kind = sym->type ? sym->type->kind : TYPE_CSTRUCT;

                    // 预扫描可能已填过旧的字段/布局副本 ⇒ 覆盖前先释放
                    symbol_release_type_meta(sym);

                    // 存储 cstruct 字段信息
                    sym->struct_field_count = ast->u.cstruct_def.field_count;
                    sym->struct_field_names = (char**)malloc(sizeof(char*) * ast->u.cstruct_def.field_count);
                    sym->struct_field_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * ast->u.cstruct_def.field_count);
                    sym->struct_field_null_default = (int*)calloc(ast->u.cstruct_def.field_count, sizeof(int));

                    for (int i = 0; i < ast->u.cstruct_def.field_count; i++) {
                        sym->struct_field_names[i] = strdup(ast->u.cstruct_def.field_names[i]);
                        sym->struct_field_types[i] = type_copy(ast->u.cstruct_def.field_types[i]);
                    }

                    // 存储 cstruct 布局信息
                    sym->cstruct_size = total_size;
                    sym->cstruct_alignment = final_alignment;
                    sym->cstruct_is_packed = is_packed;
                    sym->cstruct_explicit_align = explicit_align;
                    sym->cstruct_field_offsets = (int*)malloc(sizeof(int) * ast->u.cstruct_def.field_count);
                    for (int i = 0; i < ast->u.cstruct_def.field_count; i++) {
                        sym->cstruct_field_offsets[i] = field_offsets[i];
                    }
                } else {
                    // 检查是否已经被定义为其他类型（struct/enum/face）
                    Symbol* existing = scope_resolve_local(s->current, ast->u.cstruct_def.name);
                    if (existing && existing->type) {
                        if (existing->type->kind == TYPE_STRUCT) {
                            error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                                "类型 '%s' 已经定义为 struct，不能重复定义为 cstruct", ast->u.cstruct_def.name);
                        } else if (existing->type->kind == TYPE_ENUM) {
                            error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                                "类型 '%s' 已经定义为 enum，不能重复定义为 cstruct", ast->u.cstruct_def.name);
                        } else if (existing->type->kind == TYPE_FACE) {
                            error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                                "类型 '%s' 已经定义为 face，不能重复定义为 cstruct", ast->u.cstruct_def.name);
                        } else {
                            error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                                "cstruct '%s' 重复定义", ast->u.cstruct_def.name);
                        }
                    } else {
                        error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                            "cstruct '%s' 重复定义", ast->u.cstruct_def.name);
                    }
                }
            }
            break;

        // ★ 2026-11-12：clib 里的**裸 cstruct 类型名** = 指针（不是 C 的按值传结构体）。
        //   运行期按 `FFI_TYPE_POINTER` 传（ffi.c 的"自动转换 cstruct 实例为指针"），
        //   而照 C 头文件直译（`void f(SDL_Rect r)`）就会**静默传错** ⇒ 给一条警告，
        //   提示显式写 `Ptr[T]` 确认语义（本仓口径：能静态看出来就别留到运行期）。
        #define WARN_CLIB_CSTRUCT_AS_PTR_AT(fname, tname, is_ret)                        \
            warning_add_at_fmt(WARN_CLIB_CSTRUCT_AS_PTR, ast->line, ast->column,         \
                "clib 函数 '%s' 的%s类型 '%s' 会被当作 **指针**（等价 `Ptr[%s]`），"      \
                "不是 C 的**按值传结构体** —— 照 C 头文件直译（如 `void f(SDL_Rect r)`）" \
                "会静默传错；若确实要传指针，请显式写 `Ptr[%s]` 确认语义",               \
                (fname), (is_ret) ? "返回" : "参数", (tname), (tname), (tname))

        case AST_CLIB_DEF:
            // 注册 clib 类型并存储函数签名信息
            {
                // 1. 验证函数签名中的类型是否有效（clib 只允许 C 布局类型）
                for (int i = 0; i < ast->u.clib_def.func_count; i++) {
                    // ★ 2026-12-14：clib 函数参数上限 12（= FFI_MAX_ARGS，见 src/module/ffi/leno_ffi.h）。
                    //   此前超过 12 个参数能通过编译（--check 也是绿的 ✗）：codegen 只写
                    //   min(nargs,12) 个参数类型字节，但指令里仍带真实 nargs ⇒ 内存序列化往返时
                    //   bytecode_verify 判非法，用户只看到一句「内存反序列化失败(6)」。
                    //   这里在语义阶段直接报错；口径与 VM OP_CLIB_CALL 的
                    //   `user_arg_count > FFI_MAX_ARGS` 守卫一致。
                    if (ast->u.clib_def.func_param_counts[i] > 12) {
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                 "clib 函数 '%s' 参数过多：最多 12 个（FFI 调用上限），实际 %d 个",
                                 ast->u.clib_def.func_names[i], ast->u.clib_def.func_param_counts[i]);
                    }
                    TypeInfo* ret_type = ast->u.clib_def.func_return_types[i];
                    // 允许 TYPE_NULL (void), TYPE_I32, TYPE_U32, TYPE_I64, TYPE_U64, TYPE_F32, TYPE_F64,
                    // TYPE_PTR, TYPE_PTR_GENERIC, TYPE_BOOL, TYPE_STR8, TYPE_STR16
                    // 不允许 TYPE_INT, TYPE_FLOAT, TYPE_STRING 等 Leno 类型
                    if (ret_type->kind == TYPE_INT) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                 "clib 函数 '%s' 返回类型不能使用 'int'，请使用 'i32' 或 'i64'",
                                 ast->u.clib_def.func_names[i]);
                    } else if (ret_type->kind == TYPE_FLOAT) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                 "clib 函数 '%s' 返回类型不能使用 'float'，请使用 'f32' 或 'f64'",
                                 ast->u.clib_def.func_names[i]);
                    } else if (ret_type->kind == TYPE_STRING) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                 "clib 函数 '%s' 返回类型不能使用 'string'，请使用 'str8' 或 'ptr'",
                                 ast->u.clib_def.func_names[i]);
                    } else if (ret_type->kind == TYPE_STRUCT && ret_type->struct_name) {
                        // 可能是自定义类型名（如 Ptr 被解析为 TYPE_STRUCT 带 struct_name="Ptr"）
                        if (strcmp(ret_type->struct_name, "Ptr") == 0) {
                            type_free(ret_type);
                            ast->u.clib_def.func_return_types[i] = type_new(TYPE_PTR);
                            ast->u.clib_def.func_return_types[i]->struct_name = strdup("Ptr");
                        } else if (strcmp(ret_type->struct_name, "string") == 0 ||
                                   strcmp(ret_type->struct_name, "String") == 0) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                     "clib 函数 '%s' 返回类型不能使用 'string'，请使用 'str8' 或 'ptr'",
                                     ast->u.clib_def.func_names[i]);
                        } else if (strcmp(ret_type->struct_name, "str8") == 0 ||
                                   strcmp(ret_type->struct_name, "Str8") == 0) {
                            type_free(ret_type);
                            ast->u.clib_def.func_return_types[i] = type_new(TYPE_STR8);
                        } else if (strcmp(ret_type->struct_name, "str16") == 0 ||
                                   strcmp(ret_type->struct_name, "Str16") == 0) {
                            type_free(ret_type);
                            ast->u.clib_def.func_return_types[i] = type_new(TYPE_STR16);
                        } else if (cstruct_def_find(ret_type->struct_name)) {
                            // cstruct 类型名 — 修正为 TYPE_CSTRUCT（**语义是返回指针**）
                            WARN_CLIB_CSTRUCT_AS_PTR_AT(ast->u.clib_def.func_names[i],
                                                        ret_type->struct_name, 1);
                            char* name = strdup(ret_type->struct_name);
                            type_free(ret_type);
                            ast->u.clib_def.func_return_types[i] = type_new(TYPE_CSTRUCT);
                            ast->u.clib_def.func_return_types[i]->struct_name = name;
                        } else {
                            // 尝试从符号表查找（cstruct 可能尚未注册到 cstruct_def_table）
                            Symbol* sym = scope_resolve(s->current, ret_type->struct_name);
                            if (!sym) sym = scope_resolve(s->root_scope, ret_type->struct_name);
                            if (sym && sym->type && sym->type->kind == TYPE_CSTRUCT) {
                                WARN_CLIB_CSTRUCT_AS_PTR_AT(ast->u.clib_def.func_names[i],
                                                            ret_type->struct_name, 1);
                                char* name = strdup(ret_type->struct_name);
                                type_free(ret_type);
                                ast->u.clib_def.func_return_types[i] = type_new(TYPE_CSTRUCT);
                                ast->u.clib_def.func_return_types[i]->struct_name = name;
                            } else {
                                error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                         "clib 函数 '%s' 返回类型 '%s' 不是有效的 C 布局类型，请使用 i32/i64/f32/f64/str8/str16/ptr/bool/void",
                                         ast->u.clib_def.func_names[i], ret_type->struct_name);
                            }
                        }
                    }

                    // 验证参数类型
                    for (int j = 0; j < ast->u.clib_def.func_param_counts[i]; j++) {
                        TypeInfo* param_type = ast->u.clib_def.func_param_types[i][j];
                        if (param_type->kind == TYPE_INT) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                     "clib 函数 '%s' 参数 %d 类型不能使用 'int'，请使用 'i32' 或 'i64'",
                                     ast->u.clib_def.func_names[i], j + 1);
                        } else if (param_type->kind == TYPE_FLOAT) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                     "clib 函数 '%s' 参数 %d 类型不能使用 'float'，请使用 'f32' 或 'f64'",
                                     ast->u.clib_def.func_names[i], j + 1);
                        } else if (param_type->kind == TYPE_STRING) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                     "clib 函数 '%s' 参数 %d 类型不能使用 'string'，请使用 'str8' 或 'ptr'",
                                     ast->u.clib_def.func_names[i], j + 1);
                        } else if (param_type->kind == TYPE_STRUCT && param_type->struct_name) {
                            if (strcmp(param_type->struct_name, "Ptr") == 0) {
                                type_free(param_type);
                                ast->u.clib_def.func_param_types[i][j] = type_new(TYPE_PTR);
                                ast->u.clib_def.func_param_types[i][j]->struct_name = strdup("Ptr");
                            } else if (strcmp(param_type->struct_name, "string") == 0 ||
                                       strcmp(param_type->struct_name, "String") == 0) {
                                error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                         "clib 函数 '%s' 参数 %d 类型不能使用 'string'，请使用 'str8' 或 'ptr'",
                                         ast->u.clib_def.func_names[i], j + 1);
                            } else if (strcmp(param_type->struct_name, "str8") == 0 ||
                                       strcmp(param_type->struct_name, "Str8") == 0) {
                                type_free(param_type);
                                ast->u.clib_def.func_param_types[i][j] = type_new(TYPE_STR8);
                            } else if (strcmp(param_type->struct_name, "str16") == 0 ||
                                       strcmp(param_type->struct_name, "Str16") == 0) {
                                type_free(param_type);
                                ast->u.clib_def.func_param_types[i][j] = type_new(TYPE_STR16);
                            } else if (cstruct_def_find(param_type->struct_name)) {
                                // cstruct 类型名 — 修正为 TYPE_CSTRUCT，语义为传指针
                                WARN_CLIB_CSTRUCT_AS_PTR_AT(ast->u.clib_def.func_names[i],
                                                            param_type->struct_name, 0);
                                char* name = strdup(param_type->struct_name);
                                type_free(param_type);
                                ast->u.clib_def.func_param_types[i][j] = type_new(TYPE_CSTRUCT);
                                ast->u.clib_def.func_param_types[i][j]->struct_name = name;
                            } else {
                                // 尝试从符号表查找（cstruct 可能尚未注册到 cstruct_def_table）
                                Symbol* sym = scope_resolve(s->current, param_type->struct_name);
                                if (!sym) sym = scope_resolve(s->root_scope, param_type->struct_name);
                                if (sym && sym->type && sym->type->kind == TYPE_CSTRUCT) {
                                    WARN_CLIB_CSTRUCT_AS_PTR_AT(ast->u.clib_def.func_names[i],
                                                                param_type->struct_name, 0);
                                    char* name = strdup(param_type->struct_name);
                                    type_free(param_type);
                                    ast->u.clib_def.func_param_types[i][j] = type_new(TYPE_CSTRUCT);
                                    ast->u.clib_def.func_param_types[i][j]->struct_name = name;
                                } else {
                                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                             "clib 函数 '%s' 参数 %d 类型 '%s' 不是有效的 C 布局类型，请使用 i32/i64/f32/f64/str8/str16/ptr/bool/void",
                                             ast->u.clib_def.func_names[i], j + 1, param_type->struct_name);
                                }
                            }
                        }
                    }
                }

                // 2. 注册到符号表（更新已预注册的符号）
                TypeInfo* clib_type = type_new(TYPE_CLIB);
                clib_type->struct_name = strdup(ast->u.clib_def.name);

                // 先检查是否已经预注册
                Symbol* sym = scope_resolve_local(s->current, ast->u.clib_def.name);
                if (sym && sym->type && sym->type->kind == TYPE_CLIB) {
                    // 已预注册，更新现有符号
                    type_free(sym->type);
                    sym->type = clib_type;
                } else {
                    // 未注册，创建新符号（不应发生，因为预注册已处理）
                    sym = scope_define(s->current, ast->u.clib_def.name, SYM_CLIB);
                }

                if (sym) {
                    sym->type = clib_type;
                    ast->u.clib_def.ref.kind = sym->kind;
                    ast->u.clib_def.ref.index = sym->index;
                    // parser / 预扫描可能已分配过 ref.name ⇒ 覆盖前先释放
                    free(ast->u.clib_def.ref.name);
                    ast->u.clib_def.ref.name = strdup(sym->name);
                    ast->u.clib_def.ref.type_kind = TYPE_CLIB;

                    // 存储 clib 函数签名信息
                    sym->clib_func_count = ast->u.clib_def.func_count;
                    sym->clib_func_names = (char**)malloc(sizeof(char*) * ast->u.clib_def.func_count);
                    sym->clib_func_return_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * ast->u.clib_def.func_count);
                    sym->clib_func_param_counts = (int*)malloc(sizeof(int) * ast->u.clib_def.func_count);
                    sym->clib_func_param_types = (TypeInfo***)malloc(sizeof(TypeInfo**) * ast->u.clib_def.func_count);

                    for (int i = 0; i < ast->u.clib_def.func_count; i++) {
                        sym->clib_func_names[i] = strdup(ast->u.clib_def.func_names[i]);
                        sym->clib_func_return_types[i] = type_copy(ast->u.clib_def.func_return_types[i]);
                        sym->clib_func_param_counts[i] = ast->u.clib_def.func_param_counts[i];
                        sym->clib_func_param_types[i] = (TypeInfo**)malloc(sizeof(TypeInfo*) * ast->u.clib_def.func_param_counts[i]);
                        for (int j = 0; j < ast->u.clib_def.func_param_counts[i]; j++) {
                            sym->clib_func_param_types[i][j] = type_copy(ast->u.clib_def.func_param_types[i][j]);
                        }
                    }
                } else {
                    error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                                     "clib '%s' 重复定义", ast->u.clib_def.name);
                }
            }
            break;

        case AST_CFUNC_DECL:
            // 注册 cfunc 回调签名类型
            {
                // 1. 验证返回类型（cfunc 只允许 C 布局类型）
                TypeInfo* ret_type = ast->u.cfunc_decl.return_type;
                if (ret_type) {
                    if (ret_type->kind == TYPE_INT) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                         "cfunc '%s' 返回类型不能使用 'int'，请使用 'i32' 或 'i64'", ast->u.cfunc_decl.name);
                    } else if (ret_type->kind == TYPE_FLOAT) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                         "cfunc '%s' 返回类型不能使用 'float'，请使用 'f32' 或 'f64'", ast->u.cfunc_decl.name);
                    } else if (ret_type->kind == TYPE_STRING) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                         "cfunc '%s' 返回类型不能使用 'string'，请使用 'str8' 或 'ptr'", ast->u.cfunc_decl.name);
                    } else if (ret_type->kind == TYPE_STRUCT && ret_type->struct_name) {
                        if (strcmp(ret_type->struct_name, "Ptr") == 0) {
                            type_free(ret_type);
                            ast->u.cfunc_decl.return_type = type_new(TYPE_PTR);
                            ast->u.cfunc_decl.return_type->struct_name = strdup("Ptr");
                        } else if (strcmp(ret_type->struct_name, "str8") == 0 || strcmp(ret_type->struct_name, "Str8") == 0) {
                            type_free(ret_type);
                            ast->u.cfunc_decl.return_type = type_new(TYPE_STR8);
                        } else if (strcmp(ret_type->struct_name, "str16") == 0 || strcmp(ret_type->struct_name, "Str16") == 0) {
                            type_free(ret_type);
                            ast->u.cfunc_decl.return_type = type_new(TYPE_STR16);
                        } else {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                             "cfunc '%s' 返回类型 '%s' 不是有效的 C 布局类型", ast->u.cfunc_decl.name, ret_type->struct_name);
                        }
                    }
                }

                // 2. 验证参数类型
                for (int j = 0; j < ast->u.cfunc_decl.param_count; j++) {
                    TypeInfo* ptype = ast->u.cfunc_decl.param_types[j];
                    if (ptype->kind == TYPE_INT) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                         "cfunc '%s' 参数 %d 类型不能使用 'int'，请使用 'i32' 或 'i64'", ast->u.cfunc_decl.name, j + 1);
                    } else if (ptype->kind == TYPE_FLOAT) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                         "cfunc '%s' 参数 %d 类型不能使用 'float'，请使用 'f32' 或 'f64'", ast->u.cfunc_decl.name, j + 1);
                    } else if (ptype->kind == TYPE_STRING) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                 "cfunc '%s' 参数 %d 类型不能使用 'string'，请使用 'str8' 或 'ptr'", ast->u.cfunc_decl.name, j + 1);
                    } else if (ptype->kind == TYPE_STRUCT && ptype->struct_name) {
                        if (strcmp(ptype->struct_name, "Ptr") == 0) {
                            type_free(ptype);
                            ast->u.cfunc_decl.param_types[j] = type_new(TYPE_PTR);
                            ast->u.cfunc_decl.param_types[j]->struct_name = strdup("Ptr");
                        } else if (strcmp(ptype->struct_name, "str8") == 0 || strcmp(ptype->struct_name, "Str8") == 0) {
                            type_free(ptype);
                            ast->u.cfunc_decl.param_types[j] = type_new(TYPE_STR8);
                        } else if (strcmp(ptype->struct_name, "str16") == 0 || strcmp(ptype->struct_name, "Str16") == 0) {
                            type_free(ptype);
                            ast->u.cfunc_decl.param_types[j] = type_new(TYPE_STR16);
                        } else {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                     "cfunc '%s' 参数 %d 类型 '%s' 不是有效的 C 布局类型", ast->u.cfunc_decl.name, j + 1, ptype->struct_name);
                        }
                    }
                }

                // 3. 注册到符号表
                Symbol* sym = scope_resolve_local(s->current, ast->u.cfunc_decl.name);
                if (sym && sym->type && sym->type->kind == TYPE_CFUNC) {
                    // 已预注册，更新签名信息
                    type_free(sym->type);
                    TypeInfo* cfunc_type = type_new(TYPE_CFUNC);
                    cfunc_type->struct_name = strdup(ast->u.cfunc_decl.name);
                    sym->type = cfunc_type;
                } else {
                    sym = scope_define(s->current, ast->u.cfunc_decl.name, SYM_CFUNC);
                    if (sym) {
                        TypeInfo* cfunc_type = type_new(TYPE_CFUNC);
                        cfunc_type->struct_name = strdup(ast->u.cfunc_decl.name);
                        sym->type = cfunc_type;
                    }
                }

                if (sym) {
                    ast->u.cfunc_decl.ref.kind = sym->kind;
                    ast->u.cfunc_decl.ref.index = sym->index;
                    free(ast->u.cfunc_decl.ref.name);
                    ast->u.cfunc_decl.ref.name = strdup(sym->name);
                    ast->u.cfunc_decl.ref.type_kind = TYPE_CFUNC;

                    // 存储 cfunc 签名信息
                    sym->cfunc_param_count = ast->u.cfunc_decl.param_count;
                    sym->cfunc_param_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * ast->u.cfunc_decl.param_count);
                    for (int j = 0; j < ast->u.cfunc_decl.param_count; j++) {
                        sym->cfunc_param_types[j] = type_copy(ast->u.cfunc_decl.param_types[j]);
                    }
                    sym->cfunc_return_type = ast->u.cfunc_decl.return_type ? type_copy(ast->u.cfunc_decl.return_type) : NULL;
                } else {
                    error_add_at_fmt(ERR_DUPLICATE_VAR, ast->line, ast->column,
                                     "cfunc '%s' 重复定义", ast->u.cfunc_decl.name);
                }
            }
            break;