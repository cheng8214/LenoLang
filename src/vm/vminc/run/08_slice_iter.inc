    LABEL(OP_SLICE): {
        int a = READ_A(), b = READ_B();
        Value obj_val = R(b);
        Value start_val = R(a + 1);
        Value end_val = R(a + 2);
        int line = GET_CURRENT_LINE();

        if (likely(val_is_obj(obj_val) && val_as_obj(obj_val)->type == OBJ_ARRAY)) {
            ObjArray* arr = (ObjArray*)val_as_obj(obj_val);
            int arr_len = arr->count;
            int64_t start_idx = 0, end_idx = arr_len - 1;

            if (!val_is_null(start_val)) {
                if (unlikely(!val_is_num(start_val))) {
                    if (!throw_runtime_error("切片起始索引必须是数字", line)) return -1;
                    frame = &vm.frames[vm.frame_cnt - 1];
                    DISPATCH();
                }
                // ⚠ 下标用 int64 取：int48 > INT32_MAX 时 `(int)` 是 UB（2^32 实测变 INT_MIN）
                //   ⇒ `a[2^32:]` 被钳成 0 返回整串（应空）。2026-11-30 修。
                start_idx = vm_index_i64(start_val);
                // ★ 2026-10-10：负起点从末尾数（与方法 `slice` 同口径；此前一律钳到 0）
                if (start_idx < 0) start_idx = (int64_t)arr_len + start_idx;
                if (start_idx < 0) start_idx = 0;
                if (start_idx > arr_len) start_idx = arr_len;
            }
            if (!val_is_null(end_val)) {
                if (unlikely(!val_is_num(end_val))) {
                    if (!throw_runtime_error("切片结束索引必须是数字", line)) return -1;
                    frame = &vm.frames[vm.frame_cnt - 1];
                    DISPATCH();
                }
                end_idx = vm_index_i64(end_val);
                // ★ 2026-10-10：**终点不支持负索引**（与方法 `slice` 同口径）—— 置 -1 ⇒
                //   slice_len/nchars 变负 ⇒ 下面钳成 0 ⇒ 空结果 ✓（此前钳到 0 ⇒ 会给第一个元素）
                if (end_idx < 0) end_idx = -1;
                if (end_idx >= arr_len) end_idx = arr_len - 1;
            }

            int slice_len = (int)(end_idx - start_idx + 1);
            if (slice_len < 0) slice_len = 0;
            ObjArray* result = arr_new(slice_len > 0 ? slice_len : 1);
            if (unlikely(!result)) {
                runtime_error("切片数组内存分配失败", line);
                return -1;
            }
            for (int i = 0; i < slice_len; i++) {
                arr_write(result, i, arr->elements[(int)start_idx + i]);
            }
            R(a) = val_obj((Object*)result);
            DISPATCH();
        }

        if (val_is_obj(obj_val) && val_as_obj(obj_val)->type == OBJ_STRING) {
            ObjString* s = (ObjString*)val_as_obj(obj_val);
            int arr_len = str_char_len_of(s);   // 大块串的 char_len 可能是惰性未算 ✓
            int64_t start_idx = 0, end_idx = arr_len - 1;

            if (!val_is_null(start_val)) {
                if (unlikely(!val_is_num(start_val))) {
                    if (!throw_runtime_error("切片起始索引必须是数字", line)) return -1;
                    frame = &vm.frames[vm.frame_cnt - 1];
                    DISPATCH();
                }
                start_idx = vm_index_i64(start_val);
                // ★ 2026-10-10：负起点从末尾数（与方法 `slice` 同口径；此前一律钳到 0）
                if (start_idx < 0) start_idx = (int64_t)arr_len + start_idx;
                if (start_idx < 0) start_idx = 0;
                if (start_idx > arr_len) start_idx = arr_len;
            }
            if (!val_is_null(end_val)) {
                if (unlikely(!val_is_num(end_val))) {
                    if (!throw_runtime_error("切片结束索引必须是数字", line)) return -1;
                    frame = &vm.frames[vm.frame_cnt - 1];
                    DISPATCH();
                }
                end_idx = vm_index_i64(end_val);
                // ★ 2026-10-10：**终点不支持负索引**（与方法 `slice` 同口径）—— 置 -1 ⇒
                //   slice_len/nchars 变负 ⇒ 下面钳成 0 ⇒ 空结果 ✓（此前钳到 0 ⇒ 会给第一个元素）
                if (end_idx < 0) end_idx = -1;
                if (end_idx >= arr_len) end_idx = arr_len - 1;
            }

            int nchars = (int)(end_idx - start_idx + 1);
            if (nchars < 0) nchars = 0;
            if (nchars == 0) {
                R(a) = val_obj((Object*)str_new("", 0));
                DISPATCH();
            }
            int byte_start = utf8_char_offset(s->chars, s->len, (int)start_idx);
            int byte_end = (start_idx + nchars >= arr_len)
                               ? s->len
                               : utf8_char_offset(s->chars, s->len, (int)(start_idx + nchars));
            R(a) = val_obj((Object*)str_new(&s->chars[byte_start], byte_end - byte_start));
            DISPATCH();
        }

        // cstruct 数组字段视图：切片 → 物化成普通 Array（文档承诺"语法与普通数组一致"）
        //   ★ 2026-11-02：此前视图只支持逐元素索引，OP_SLICE 直接落到「切片: 对象必须
        //   是数组或字符串」⇒ `cstruct.values[2:5]` 跑不通（LenoDocsSrc/site/module_cstructs.html §数组
        //   字段切片 的示例因此是坏的）。切出的元素与索引读取同口径：标量按 C 布局读，
        //   嵌套 cstruct 给**非拥有视图**（指向父对象内存，不 free）。
        if (val_is_obj(obj_val) && val_as_obj(obj_val)->type == OBJ_CSTRUCT_ARRAY_VIEW) {
            ObjCStructArrayView* view = (ObjCStructArrayView*)val_as_obj(obj_val);
            int arr_len = view->array_dim;
            int64_t start_idx = 0, end_idx = arr_len - 1;

            if (!val_is_null(start_val)) {
                if (unlikely(!val_is_num(start_val))) {
                    if (!throw_runtime_error("切片起始索引必须是数字", line)) return -1;
                    frame = &vm.frames[vm.frame_cnt - 1];
                    DISPATCH();
                }
                start_idx = vm_index_i64(start_val);
                if (start_idx < 0) start_idx = (int64_t)arr_len + start_idx;
                if (start_idx < 0) start_idx = 0;
                if (start_idx > arr_len) start_idx = arr_len;
            }
            if (!val_is_null(end_val)) {
                if (unlikely(!val_is_num(end_val))) {
                    if (!throw_runtime_error("切片结束索引必须是数字", line)) return -1;
                    frame = &vm.frames[vm.frame_cnt - 1];
                    DISPATCH();
                }
                end_idx = vm_index_i64(end_val);
                if (end_idx < 0) end_idx = -1;
                if (end_idx >= arr_len) end_idx = arr_len - 1;
            }

            int slice_len = (int)(end_idx - start_idx + 1);
            if (slice_len < 0) slice_len = 0;
            ObjArray* result = arr_new(slice_len > 0 ? slice_len : 1);
            if (unlikely(!result)) {
                runtime_error("切片数组内存分配失败", line);
                return -1;
            }
            ObjCStruct* parent = view->cstruct;
            CStructFieldInfo* vf = &parent->def->fields[view->field_index];
            for (int i = 0; i < slice_len; i++) {
                uint8_t* elem_addr = parent->data + vf->offset +
                                     ((size_t)(start_idx + i) * view->element_size);
                Value ev = val_null();
                if (view->element_type == TYPE_CSTRUCT) {
                    ObjCStructDef* edef = vf->struct_name ? cstruct_def_find(vf->struct_name) : NULL;
                    if (edef) {
                        ObjCStruct* elem = (ObjCStruct*)gc_alloc(sizeof(ObjCStruct), OBJ_CSTRUCT);
                        if (unlikely(!elem)) { runtime_error("内存不足", line); return -1; }
                        elem->def = edef;
                        elem->data = elem_addr;
                        elem->owns_memory = 0;
                        ev = val_obj((Object*)elem);
                    }
                } else {
                    ev = vm_c_layout_read_scalar(elem_addr, view->element_type);
                }
                arr_write(result, i, ev);
            }
            R(a) = val_obj((Object*)result);
            DISPATCH();
        }

        if (!throw_runtime_error("切片: 对象必须是数组或字符串", line)) return -1;
        frame = &vm.frames[vm.frame_cnt - 1];
        DISPATCH();
    }

    // --- 迭代 ---
    // OP_ITER_GET A B C: R[A] = iterate(R[B], R[C])
    //   数组 → 元素；字符串 → 第 N 个字符（按码点）；字典/struct → 第 N 个键/字段名；
    //   数字 → 序号本身（for n to i 的遍历语义）
    LABEL(OP_ITER_GET): {
        int a = READ_A(), b = READ_B(), c = READ_C();
        Value obj_val = R(b);
        Value idx_val = R(c);
        int line = GET_CURRENT_LINE();

        if (unlikely(!val_is_num(idx_val))) {
            if (!throw_runtime_error("ITER_GET 索引必须是数字", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        int64_t index = vm_index_i64(idx_val);

        if (val_is_num(obj_val)) {
            R(a) = val_int_safe(index);
            DISPATCH();
        }
        if (unlikely(!val_is_obj(obj_val))) {
            if (!throw_runtime_error("ITER_GET 需要对象或数字类型", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }

        switch (val_as_obj(obj_val)->type) {
            case OBJ_ARRAY: {
                ObjArray* arr = (ObjArray*)val_as_obj(obj_val);
                if (likely((uint64_t)index < (uint64_t)arr->count)) {
                    R(a) = arr->elements[index];
                    DISPATCH();
                }
                // ★ 2026-11-26：`for` 的边界在进入时固定（见 codegen_stmt.c），
                //   所以走到这里几乎只有一个原因：**循环体里把容器改短了**
                //   （pop/remove/clear，含通过别名、闭包、线程改的）。把这条说出来，
                //   而不是只报"索引越界"让人反推。
                if (!throw_runtime_error("数组迭代索引越界（遍历中容器被改短了？"
                                         "for 的边界在进入时已确定；请先收集再统一删除）", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            case OBJ_STRING: {
                ObjString* str = (ObjString*)val_as_obj(obj_val);
                if (unlikely(index < 0 || index >= str_char_len_of(str))) {
                    if (!throw_runtime_error("字符串迭代索引越界", line)) return -1;
                    frame = &vm.frames[vm.frame_cnt - 1];
                    DISPATCH();
                }
                int byte_offset = utf8_char_offset(str->chars, str->len, (int)index);
                int char_bytes = utf8_char_byte_len(str->chars, str->len, byte_offset);
                ObjString* result = str_new(&str->chars[byte_offset], char_bytes);
                R(a) = val_obj((Object*)result);
                DISPATCH();
            }
            case OBJ_DICT: {
                ObjDict* dict = (ObjDict*)val_as_obj(obj_val);
                if (unlikely(index < 0 || index >= dict->order_count)) {
                    if (!throw_runtime_error("字典键迭代索引越界", line)) return -1;
                    frame = &vm.frames[vm.frame_cnt - 1];
                    DISPATCH();
                }
                R(a) = dict_get_key_by_index(dict, (int)index);
                DISPATCH();
            }
            case OBJ_ENUM_DEF: {
                ObjEnumDef* edef = (ObjEnumDef*)val_as_obj(obj_val);
                if (unlikely(index < 0 || index >= edef->member_count)) {
                    if (!throw_runtime_error("枚举迭代索引越界", line)) return -1;
                    frame = &vm.frames[vm.frame_cnt - 1];
                    DISPATCH();
                }
                R(a) = val_int_safe(edef->members[(int)index].value);
                DISPATCH();
            }
            case OBJ_STRUCT: {
                ObjStruct* so = (ObjStruct*)val_as_obj(obj_val);
                if (unlikely(index < 0 || index >= so->def->field_count)) {
                    if (!throw_runtime_error("结构体字段迭代索引越界", line)) return -1;
                    frame = &vm.frames[vm.frame_cnt - 1];
                    DISPATCH();
                }
                R(a) = val_obj((Object*)str_copy(so->def->fields[(int)index].name,
                                                 (int)strlen(so->def->fields[(int)index].name)));
                DISPATCH();
            }
            default:
                if (!throw_runtime_error("ITER_GET 不支持的类型", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
        }
    }
    // OP_ITER_GET_VALUE A B C: R[A] = 第 R[C] 个键对应的值（字典 / struct 字段值）
    LABEL(OP_ITER_GET_VALUE): {
        int a = READ_A(), b = READ_B(), c = READ_C();
        Value obj_val = R(b);
        Value idx_val = R(c);
        int line = GET_CURRENT_LINE();

        if (unlikely(!val_is_num(idx_val))) {
            if (!throw_runtime_error("ITER_GET_VALUE 索引必须是数字", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        int64_t index = vm_index_i64(idx_val);

        if (unlikely(!val_is_obj(obj_val))) {
            if (!throw_runtime_error("ITER_GET_VALUE 需要对象类型", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }

        if (val_as_obj(obj_val)->type == OBJ_DICT) {
            ObjDict* dict = (ObjDict*)val_as_obj(obj_val);
            if (unlikely(index < 0 || index >= dict->order_count)) {
                if (!throw_runtime_error("字典值迭代索引越界", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            R(a) = dict_get_value_by_index(dict, (int)index);
            DISPATCH();
        }
        if (val_as_obj(obj_val)->type == OBJ_STRUCT) {
            ObjStruct* so = (ObjStruct*)val_as_obj(obj_val);
            if (unlikely(index < 0 || index >= so->def->field_count)) {
                if (!throw_runtime_error("结构体字段值迭代索引越界", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            R(a) = struct_get_field(so, (int)index);
            DISPATCH();
        }
        if (!throw_runtime_error("ITER_GET_VALUE 只能用于字典或结构体", line)) return -1;
        frame = &vm.frames[vm.frame_cnt - 1];
        DISPATCH();
    }

    // --- 范围 ---
    // OP_RANGE A B C: R[A] = Range(R[B], R[C])（左闭右闭：parser 只产出 inclusive=1）
    LABEL(OP_RANGE): {
        int a = READ_A(), b = READ_B(), c = READ_C();
        Value start = R(b), end = R(c);
        int64_t start_val = 0, end_val = 0;
        if (val_is_int(start)) start_val = val_as_int(start);
        else if (val_is_float(start)) start_val = (int64_t)value_to_double(start);
        if (val_is_int(end)) end_val = val_as_int(end);
        else if (val_is_float(end)) end_val = (int64_t)value_to_double(end);
        ObjRange* range = range_new(start_val, end_val, 1);
        if (unlikely(!range)) {
            if (!throw_runtime_error("range 创建失败", GET_CURRENT_LINE())) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        R(a) = val_obj((Object*)range);
        DISPATCH();
    }

    // --- in ---
    // OP_IN A B C: R[A] = (R[B] in R[C])
    LABEL(OP_IN): {
        int a = READ_A(), b = READ_B(), c = READ_C();
        Value item = R(b);
        Value collection = R(c);
        int found = 0;

        if (val_is_obj(collection)) {
            switch (val_as_obj(collection)->type) {
                case OBJ_ARRAY: {
                    ObjArray* arr = (ObjArray*)val_as_obj(collection);
                    for (int i = 0; i < arr->count; i++) {
                        Value elem = arr->elements[i];
                        // ★ 2026-12-04（压测）：**数值（int/float/bigint）与 bool 跨类型按值比较**，
                        //   与 `==`（value_eq_stdlib：`1 == 1.0`、`true == 1` 都为真）及
                        //   `Array[int].has(true)`（实参 bool→int 隐式加宽）同口径。
                        //   原来先做 `val_get_type` 守卫会把不同数值/bool 类型直接 continue ⇒
                        //   `1.0 in [1,2]`、`true in [1]` 静默 false，且把下面 `value_to_double`
                        //   的跨比较变成了**死代码**（作者本意显然要它生效）。
                        //   bool-bool 走这里结果不变（true/false 映射 1/0）。
                        {
                            int item_num = val_is_num(item) || val_is_bool(item);
                            int elem_num = val_is_num(elem) || val_is_bool(elem);
                            if (item_num && elem_num) {
                                double di = val_is_bool(item)
                                    ? (val_as_bool(item) ? 1.0 : 0.0) : value_to_double(item);
                                double de = val_is_bool(elem)
                                    ? (val_as_bool(elem) ? 1.0 : 0.0) : value_to_double(elem);
                                if (di == de) { found = 1; break; }
                                continue;
                            }
                        }
                        if (val_get_type(item) != val_get_type(elem)) continue;
                        if (val_is_string(item) && val_is_string(elem)) {
                            ObjString* istr = (ObjString*)val_as_obj(item);
                            ObjString* estr = (ObjString*)val_as_obj(elem);
                            if (istr->len == estr->len && strcmp(istr->chars, estr->chars) == 0) { found = 1; break; }
                        } else if (val_is_obj(item) && val_as_obj(item) == val_as_obj(elem)) {
                            found = 1; break;
                        } else if (val_is_null(item)) {
                            found = 1; break;
                        }
                    }
                    break;
                }
                case OBJ_DICT:
                    found = dict_has((ObjDict*)val_as_obj(collection), item);
                    break;
                case OBJ_STRING: {
                    ObjString* str = (ObjString*)val_as_obj(collection);
                    if (val_is_obj(item) && val_as_obj(item)->type == OBJ_STRING) {
                        ObjString* substr = (ObjString*)val_as_obj(item);
                        found = (strstr(str->chars, substr->chars) != NULL);
                    }
                    break;
                }
                case OBJ_RANGE: {
                    ObjRange* range = (ObjRange*)val_as_obj(collection);
                    if (val_is_num(item)) found = range_contains(range, (int64_t)value_to_double(item));
                    break;
                }
                default:
                    break;
            }
        }

        R(a) = val_bool(found);
        DISPATCH();
    }

    // --- 异常处理 ---
    // OP_TRY Bx: Bx = catch 块相对本指令起始的字节偏移
