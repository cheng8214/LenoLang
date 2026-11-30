    // ★★ 2026-10-10（A 组第 3 条）：**这四处的文案收口到一处** ✓（值不是对象 / 不是 struct
    //   两条路径各两处 ✓ —— 改一处漏三处是必然 ✓）。
    //   ★ 2026-10-12 更正（TH1，见 LenoDocsSrc/site/线程并发能力修复追踪.html）：**"跨线程只支持纯字符串数组，
    //     不支持 struct"这句已经过期** ✗ —— struct 现在能跨线程（深克隆 + 接收侧按定义重建 ✓）
    //     ⇒ 跨线程的 struct 拿到手**仍是 struct**，字段访问不会因此失败 ✓。
    //     所以文案改成讲**真正剩下的**成因（值不是 struct：null / 标量 / 未赋值 / 收到的东西
    //     本来就不是 struct），并点明"跨线程的 struct 是深拷贝、能正常收到"✓
    //     （不可跨线程的只剩 cstruct / `Ptr` / 闭包 —— 那两条由闸门自己报，与本句无关 ✓）。
    //   ⚠ 保持运行期抛错 ✓ 不改成警告级别 ✓（够响 ✓）
    #ifndef VM_MSG_FIELD_NEEDS_STRUCT
    #define VM_MSG_FIELD_NEEDS_STRUCT \
        "字段访问需要结构体对象 —— 这个值不是 struct 实例（可能是 null / 标量 / 还没赋值）。" \
        "若它来自 Channel / 线程返回值：先确认收到的是不是 struct（`if v is Point => q { q.x }`）" \
        "—— 跨线程的 struct 是**深拷贝**、能正常收到 ✓ 不可跨线程的只有 cstruct / Ptr / 闭包"
    #endif

    // ★ 2026-11-10（P3）：字段读写的**公共体**，供「8 位字段索引」与「24 位宽索引」两条指令共用。
    //   为什么用宏而不是复制两遍：这几段里有 6 处 DISPATCH/return 的早退路径，
    //   复制一份就等于埋一份"改一处漏三处"（本文件开头就已经为文案踩过这个坑）。
    //   ⚠ 宏里含 DISPATCH / return，只能在 handler 里用；a/b 由宏自己从指令里读，
    //     字段索引由调用方给（8 位版给 READ_C()，宽索引版给 READ_CONST_IDX(0)）。
    // ★ 2026-11-11（奇葩组合压测）：cstruct **元素视图**的父数组已被 free_all 释放时，
    //   必须明确报错而不是继续读 —— 视图的 `data` 指向已被 free 的那块内存，
    //   实测 `var e = a[0]; a.free_all(); e.x` **静默读到 1**（内存还没被覆盖，纯属运气；
    //   一旦被复用就是垃圾值 ✗）。判据靠 ObjCStruct 的回指 owner_arr（见 leno_value.h）。
    #define CSTRUCT_VIEW_ALIVE_CHECK(co)                                              \
    do {                                                                              \
        /* ★ 2026-11-11（压测）：三种失效都要拦 ——                                          \
         *   ① 自己 free()（data 置 NULL）；② 元素视图的父数组 free_all；                    \
         *   ③ 嵌套字段视图的父实例 free（parent_obj 链）。判据收敛在 cstruct_is_alive。      \
         *   原先只判 ② ⇒ `var v = V3.malloc(); v.free(); v.x` 直接 0xC0000005 崩溃，          \
         *   而 `var e = o.inner; o.free(); e.v = 7` 更是静默写进已释放内存。 */              \
        if (unlikely(!cstruct_is_alive(co))) {                                         \
            if (!throw_runtime_error(                                                  \
                    "cstruct 数据已释放（free/free_all 之后不能再读写字段）",          \
                    line)) return -1;                                                  \
            frame = &vm.frames[vm.frame_cnt - 1];                                      \
            DISPATCH();                                                                \
        }                                                                              \
    } while (0)

    // cstruct **数组**（或数组字段视图）被当成**单个实例**访问时的专用文案。
    //   原先统一落到 VM_MSG_FIELD_NEEDS_STRUCT（"这个值不是 struct 实例…跨线程…"），
    //   对"明明是数组"的接收者误导性很强。实测来源：`func f(V3 v)` 传
    //   `V3.malloc_array(n)` 的结果、或 `V3 v = arr; v.x`。
    #define VM_FIELD_NOT_INSTANCE_GUARD(objv)                                         \
    do {                                                                              \
        if (unlikely(val_is_obj(objv) &&                                              \
                     (val_as_obj(objv)->type == OBJ_CSTRUCT_ARRAY ||                  \
                      val_as_obj(objv)->type == OBJ_CSTRUCT_ARRAY_VIEW))) {           \
            if (!throw_runtime_error(                                                 \
                    "这是 cstruct **数组**（malloc_array / 数组字段的结果），不是单个实例：" \
                    "请用 `a[i].字段名` 访问元素字段", line)) return -1;               \
            frame = &vm.frames[vm.frame_cnt - 1];                                     \
            DISPATCH();                                                               \
        }                                                                             \
    } while (0)

    #define VM_FIELD_READ_BODY(idx_expr)                                              \
    {                                                                                 \
        int a = READ_A(), b = READ_B();                                               \
        int c = (idx_expr);                                                           \
        Value obj = R(b);                                                             \
        int line = GET_CURRENT_LINE();                                                \
        if (unlikely(!val_is_obj(obj))) {                                             \
            if (!throw_runtime_error(VM_MSG_FIELD_NEEDS_STRUCT, line)) return -1;     \
            frame = &vm.frames[vm.frame_cnt - 1];                                     \
            DISPATCH();                                                               \
        }                                                                             \
        /* cstruct（C 布局）字段读：数组/嵌套字段返回视图（见 vm_cstruct_field_read） */ \
        if (val_as_obj(obj)->type == OBJ_CSTRUCT) {                                   \
            ObjCStruct* co = (ObjCStruct*)val_as_obj(obj);                            \
            CSTRUCT_VIEW_ALIVE_CHECK(co);                                             \
            if (unlikely(c < 0 || c >= co->def->field_count)) {                       \
                if (!throw_runtime_error("cstruct 字段索引越界", line)) return -1;    \
                frame = &vm.frames[vm.frame_cnt - 1];                                 \
                DISPATCH();                                                           \
            }                                                                         \
            R(a) = vm_cstruct_field_read(co, c);                                      \
            DISPATCH();                                                               \
        }                                                                             \
        VM_FIELD_NOT_INSTANCE_GUARD(obj);                                             \
        if (unlikely(val_as_obj(obj)->type != OBJ_STRUCT)) {                           \
            if (!throw_runtime_error(VM_MSG_FIELD_NEEDS_STRUCT, line)) return -1;     \
            frame = &vm.frames[vm.frame_cnt - 1];                                     \
            DISPATCH();                                                               \
        }                                                                             \
        ObjStruct* so = (ObjStruct*)val_as_obj(obj);                                  \
        if (unlikely(c < 0 || c >= so->def->field_count)) {                           \
            if (!throw_runtime_error("字段索引越界", line)) return -1;                \
            frame = &vm.frames[vm.frame_cnt - 1];                                     \
            DISPATCH();                                                               \
        }                                                                             \
        R(a) = struct_get_field(so, c);                                               \
        DISPATCH();                                                                   \
    }

    #define VM_FIELD_READ_FAST_BODY(idx_expr)                                         \
    {                                                                                 \
        int a = READ_A(), b = READ_B();                                               \
        int c = (idx_expr);                                                           \
        Value obj = R(b);                                                             \
        int line = GET_CURRENT_LINE();                                                \
        if (unlikely(!val_is_obj(obj) || val_as_obj(obj)->type != OBJ_STRUCT)) {      \
            if (!throw_runtime_error(VM_MSG_FIELD_NEEDS_STRUCT, line)) return -1;     \
            frame = &vm.frames[vm.frame_cnt - 1];                                     \
            DISPATCH();                                                               \
        }                                                                             \
        ObjStruct* so = (ObjStruct*)val_as_obj(obj);                                  \
        if (unlikely(c < 0 || c >= so->def->field_count)) {                           \
            if (!throw_runtime_error("字段索引越界", line)) return -1;                \
            frame = &vm.frames[vm.frame_cnt - 1];                                     \
            DISPATCH();                                                               \
        }                                                                             \
        R(a) = so->field_values[c];                                                   \
        DISPATCH();                                                                   \
    }

    #define VM_FIELD_WRITE_BODY(idx_expr)                                             \
    {                                                                                 \
        int a = READ_A(), b = READ_B();                                               \
        int c = (idx_expr);                                                           \
        Value obj = R(b);                                                             \
        int line = GET_CURRENT_LINE();                                                \
        if (unlikely(!val_is_obj(obj))) {                                             \
            if (!throw_runtime_error("字段赋值需要结构体对象", line)) return -1;      \
            frame = &vm.frames[vm.frame_cnt - 1];                                     \
            DISPATCH();                                                               \
        }                                                                             \
        /* ★ 2026-10-24：const 深保护 —— `const s = new S()` 的实例字段也不许写。 */  \
        if (unlikely(obj_is_immutable(obj))) {                                        \
            if (!throw_runtime_error(immutable_msg(obj, "const 对象的字段不可修改（const 是**整体不可变**：需要可变对象请声明为 var）"), line)) return -1; \
            frame = &vm.frames[vm.frame_cnt - 1];                                     \
            DISPATCH();                                                               \
        }                                                                             \
        /* cstruct（C 布局）字段写：数值类型自动提升 */                               \
        if (val_as_obj(obj)->type == OBJ_CSTRUCT) {                                   \
            ObjCStruct* co = (ObjCStruct*)val_as_obj(obj);                            \
            CSTRUCT_VIEW_ALIVE_CHECK(co);                                             \
            if (unlikely(c < 0 || c >= co->def->field_count)) {                       \
                if (!throw_runtime_error("cstruct 字段索引越界", line)) return -1;    \
                frame = &vm.frames[vm.frame_cnt - 1];                                 \
                DISPATCH();                                                           \
            }                                                                         \
            Value nv = R(a);                                                          \
            TypeKind ft = co->def->fields[c].type;                                     \
            if (val_is_int(nv) && (ft == TYPE_F32 || ft == TYPE_F64)) {               \
                nv = val_float((double)val_as_int(nv));                               \
            } else if (val_is_bigint(nv) && (ft == TYPE_F32 || ft == TYPE_F64)) {     \
                nv = val_float(bigint_to_double(val_as_bigint(nv)));                  \
            } else if (val_is_float(nv) && (ft >= TYPE_I8 && ft <= TYPE_U64)) {       \
                nv = val_num(val_as_num(nv));                                         \
            }                                                                         \
            cstruct_set_field_value(co, c, nv);                                       \
            DISPATCH();                                                               \
        }                                                                             \
        VM_FIELD_NOT_INSTANCE_GUARD(obj);                                             \
        if (unlikely(val_as_obj(obj)->type != OBJ_STRUCT)) {                          \
            if (!throw_runtime_error("字段赋值需要结构体对象", line)) return -1;      \
            frame = &vm.frames[vm.frame_cnt - 1];                                     \
            DISPATCH();                                                               \
        }                                                                             \
        ObjStruct* so = (ObjStruct*)val_as_obj(obj);                                  \
        if (unlikely(c < 0 || c >= so->def->field_count)) {                           \
            if (!throw_runtime_error("字段索引越界", line)) return -1;                \
            frame = &vm.frames[vm.frame_cnt - 1];                                     \
            DISPATCH();                                                               \
        }                                                                             \
        struct_set_field(so, c, R(a));                                                \
        DISPATCH();                                                                   \
    }

    #define VM_FIELD_ADDR_BODY(idx_expr)                                              \
    {                                                                                 \
        int a = READ_A(), b = READ_B();                                               \
        int c = (idx_expr);                                                           \
        int line = GET_CURRENT_LINE();                                                \
        Value obj = R(b);                                                             \
        if (unlikely(!val_is_obj(obj) || val_as_obj(obj)->type != OBJ_CSTRUCT)) {      \
            if (!throw_runtime_error("& 取地址仅支持 cstruct 字段", line)) return -1; \
            frame = &vm.frames[vm.frame_cnt - 1];                                     \
            DISPATCH();                                                               \
        }                                                                             \
        ObjCStruct* co = (ObjCStruct*)val_as_obj(obj);                                \
        if (unlikely(c < 0 || c >= co->def->field_count)) {                           \
            if (!throw_runtime_error("cstruct 字段索引越界", line)) return -1;        \
            frame = &vm.frames[vm.frame_cnt - 1];                                     \
            DISPATCH();                                                               \
        }                                                                             \
        ObjFFIPointer* ptr = cstruct_field_addr_new(co, c);                           \
        if (unlikely(!ptr)) {                                                         \
            runtime_error("内存不足", line);                                          \
            return -1;                                                                \
        }                                                                             \
        R(a) = val_obj((Object*)ptr);                                                 \
        DISPATCH();                                                                   \
    }

    LABEL(OP_GET_FIELD): VM_FIELD_READ_BODY(READ_C())
    // 宽索引版：C 恒为 0，真实字段索引在紧随的 OP_EXTRAARG（24 位）里
    //   —— codegen 只在字段索引 > 255 时发这条（见 codegen_emit.c 的 emit_field_op）
    LABEL(OP_GET_FIELD_W): VM_FIELD_READ_BODY(READ_CONST_IDX(0))
    // OP_GET_FIELD_FAST A B C: R[A] = R[B].field(C)
    //   —— 静态类型特化的字段读（对齐栈式 OP_GET_FIELD_FAST）：codegen 已核实 R[B] 的静态
    //   类型是 struct（非 cstruct）且 C 合法 ⇒ 省掉 cstruct 分流与 struct_get_field() 调用，
    //   直接读 field_values。仍保留 tag/类型/越界三项轻检查 ⇒ 报错口径与 OP_GET_FIELD 一致。
    LABEL(OP_GET_FIELD_FAST): VM_FIELD_READ_FAST_BODY(READ_C())
    LABEL(OP_GET_FIELD_FAST_W): VM_FIELD_READ_FAST_BODY(READ_CONST_IDX(0))
    // OP_ACC_FIELDS A B C: R[A] = R[B].field(idx[0]) + ... + R[B].field(idx[C-1])
    //   —— 多字段累加融合（对齐栈式 OP_ACC_FIELDS）：紧随指令 C 个字节的字段索引。
    //   语义与「逐字段 OP_ADD_F 连加」逐位等价：double 左到右累加 + val_float。
    //   ⚠ 尾随字节必须在**任何分支之前**走完（否则错误路径会把索引当指令执行）。
    LABEL(OP_ACC_FIELDS): {
        int a = READ_A(), b = READ_B(), c = READ_C();
        Value obj = R(b);
        int line = GET_CURRENT_LINE();
        frame->ip += c;                       // 跳过尾随的字段索引字节
        const uint8_t* idx = frame->ip - c;
        if (unlikely(!val_is_obj(obj))) {
            if (!throw_runtime_error(VM_MSG_FIELD_NEEDS_STRUCT, line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        // ★ 2026-11-11（cstruct 压测发现）：**cstruct 也走这条融合**。
        //   原来这里只认 OBJ_STRUCT ⇒ codegen 的 try_emit_acc_fields 判据（"叶子全是字段
        //   访问 + 同一对象 + 静态类型都是 float"）对 cstruct 同样成立、照发不误，
        //   于是 `func addv(V3 v): float { return v.x + v.y + v.z }` 直接报
        //   「字段访问需要结构体对象」—— 一个**能编译、必然运行期报错**的坑。
        //   语义与"GET_FIELD ×n + ADD_F ×(n-1)"逐位等价：double 左到右累加 + val_float。
        if (val_as_obj(obj)->type == OBJ_CSTRUCT) {
            ObjCStruct* co = (ObjCStruct*)val_as_obj(obj);
            // 数据已释放（实例 free / 元素视图的父数组 free_all）一律走同一条检查
            CSTRUCT_VIEW_ALIVE_CHECK(co);
            double csum = 0.0;
            for (int i = 0; i < c; i++) {
                int fi = (int)idx[i];
                if (unlikely(fi < 0 || fi >= co->def->field_count)) {
                    if (!throw_runtime_error("cstruct 字段索引越界", line)) return -1;
                    frame = &vm.frames[vm.frame_cnt - 1];
                    DISPATCH();
                }
                CStructFieldInfo* cf = &co->def->fields[fi];
                // codegen 只在"字段静态类型全是 float"时发这条 ⇒ 正常只走前两支
                if (cf->type == TYPE_F32) {
                    float fv; memcpy(&fv, co->data + cf->offset, sizeof(fv));
                    csum += (double)fv;
                } else if (cf->type == TYPE_F64 || cf->type == TYPE_FLOAT) {
                    double dv; memcpy(&dv, co->data + cf->offset, sizeof(dv));
                    csum += dv;
                } else if (cf->type >= TYPE_I8 && cf->type <= TYPE_U64) {
                    // 整数字段：codegen 的判据要求"字段静态类型全是 float" ⇒ 正常走不到，
                    // 这里是防御性分支（按标量读，数值口径与 ADD_F 的 val_as_num_ex 一致）
                    csum += val_as_num_ex(vm_cstruct_field_read(co, fi));
                } else {
                    // 数组字段 / 嵌套 cstruct / 字符串：读出来是视图对象或字符串，
                    // 参与浮点累加毫无意义 ⇒ 明确报错，不要静默读成 0
                    if (!throw_runtime_error(
                            "多字段累加只支持数值字段（该字段是数组/嵌套 cstruct/字符串）", line)) return -1;
                    frame = &vm.frames[vm.frame_cnt - 1];
                    DISPATCH();
                }
            }
            R(a) = val_float(csum);
            DISPATCH();
        }
        VM_FIELD_NOT_INSTANCE_GUARD(obj);
        if (unlikely(val_as_obj(obj)->type != OBJ_STRUCT)) {
            if (!throw_runtime_error(VM_MSG_FIELD_NEEDS_STRUCT, line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        ObjStruct* so = (ObjStruct*)val_as_obj(obj);
        double sum = 0.0;
        for (int i = 0; i < c; i++) {
            int fi = (int)idx[i];
            if (unlikely(fi >= so->def->field_count)) {
                if (!throw_runtime_error("字段索引越界", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            sum += val_as_num_ex(so->field_values[fi]);
        }
        R(a) = val_float(sum);
        DISPATCH();
    }
    // OP_SET_FIELD A B C: R[B].field(C) = R[A]
    LABEL(OP_SET_FIELD): VM_FIELD_WRITE_BODY(READ_C())
    LABEL(OP_SET_FIELD_W): VM_FIELD_WRITE_BODY(READ_CONST_IDX(0))
    // OP_GET_METHOD A B C: R[A] = R[B].方法名(K[C]) —— 内置类型 → 绑定原生方法；
    //   struct → 绑定脚本方法闭包；dict → 退化为按键取属性。
    LABEL(OP_GET_METHOD): {
        // 调用点标识（读操作数之前取）—— 内联缓存的索引用它
        uint8_t* ip_before = frame->ip;
        int a = READ_A(), b = READ_B();
        int cidx = READ_CONST_IDX(READ_C());
        int line = GET_CURRENT_LINE();
        if (unlikely(cidx < 0 || cidx >= frame->chunk->const_cnt)) {
            if (!throw_runtime_error("方法名常量索引越界", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        Value name_val = frame->chunk->constants[cidx];
        if (unlikely(!val_is_obj(name_val) || val_as_obj(name_val)->type != OBJ_STRING)) {
            if (!throw_runtime_error("方法名必须是字符串", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        ObjString* name = (ObjString*)val_as_obj(name_val);
        Value receiver = R(b);
        ObjType rt = get_receiver_type(receiver);

        // ★ 2026-11-24：`OBJ_STRUCT` **不走**这里的原生快路。
        //   为什么：`struct` 类型注册了原生 `len`（返回**字段个数**，给迭代器协议用）
        //   和 `copy`；而容器类几乎都会定义自己的 `len() / copy()`。
        //   跨模块调用走的是 GET_METHOD + CALL 两指令形状（codegen 不为它们发融合指令），
        //   原先进来先查 `struct_find_method("len")` 命中 ⇒ **脚本方法永远轮不到**。
        //   实测：两个跨模块 struct 各有 1 个字段、都定义了 len()，结果两个都返回 1
        //   （字段数），而不是各自逻辑的结果。
        //   同模块内看不出来：那边走融合指令，直接按 def 查脚本方法 ✓。
        //   现在改为"**脚本方法优先**"：OBJ_STRUCT 先走下面的 def->methods 分支，
        //   找不到再回退原生表（见该分支尾部）。
        if (ic_type_supported(rt) && rt != OBJ_STRUCT) {
            // ★ 内联缓存：此前 vm.ic_cache 是**死字段** —— leno_vm.h 里定义了、
            //   vm_init.inc 里初始化了、vm_ic.inc 里连 ic_cache_index() 都写好了，
            //   但**全仓库没有一处读写它**。于是每次 `arr.len()` / `str.len()` /
            //   `d.has(x)` 都要 find_method_by_type() 查一次方法表（哈希 + strcmp）。
            //   键 =（调用点、receiver 类型、方法名哈希），值 = ObjNative*。
            //   与栈式 op_property.inc 同口径（那边主线程分支也是按调用点缓存 method）。
            //   安全性：方法表里的 ObjNative 由各自 *_mark_methods() 作为 GC 根标记，
            //   且本 GC 非移动式 ⇒ 裸指针稳定。
            InlineCacheEntry* ic = &vm.ic_cache[ic_cache_index(ip_before)];
            uint32_t mhash = name->hash;
            ObjNative* method;
            if (likely(ic->valid && ic->receiver_type == rt && ic->name_hash == mhash)) {
                vm.ic_hits++;
                method = ic->method;
            } else {
                vm.ic_misses++;
                method = find_method_by_type(rt, name->chars);
                if (method) {
                    ic->valid = 1;
                    ic->receiver_type = (int)rt;
                    ic->name_hash = mhash;
                    ic->method = method;
                }
            }
            if (method) {
                // ★ 窥孔优化：若**下一条就是 OP_CALL、且调用的正是本寄存器**，
                //   就不必构造 ObjBoundMethod（每次调用一次 GC 分配），
                //   直接把 receiver 当第 0 个实参调原生函数，并就地吃掉那条 OP_CALL。
                //   与栈式 op_property.inc 的窥孔同口径（那边同样检测 OP_CALL 后直接
                //   `method->function(arg_count + 1, ...)`，不经过 bound method）。
                //   实测 examples/性能测试/内联缓存 (Inline Caching) 性能对比测试.leno：
                //   只接 ic_cache 时 671ms（栈式 92ms，7.3x），窥孔后见提交信息。
                //   边界：只在无 EXTEND 前缀（a <= 255）、单返回值（C == 2，即
                //   nresults == 1）时才走这条快路；其余形态原样退回分配 bound method。
                if (likely(a <= 255 && *frame->ip == (uint8_t)OP_CALL &&
                           frame->ip[1] == (uint8_t)a && frame->ip[3] == 2)) {
                    int nargs = (int)frame->ip[2] - 1;
                    frame->ip += 4;              // 吃掉 OP_CALL
                    // ★ 2026-11-01：参数区改用独立的 ffi_args（永不 realloc ⇒ 回调期间指针不悬空 ✓）
                    int abase = vm_ffi_begin(&vm, nargs + 1);
                    if (unlikely(abase < 0)) {
                        runtime_error("FFI 参数区溢出（native 嵌套过深）", line);
                        return -1;
                    }
                    vm.ffi_args[abase] = receiver;
                    for (int i = 0; i < nargs; i++) vm.ffi_args[abase + 1 + i] = R(a + 1 + i);
                    Value result = method->function(nargs + 1, vm.ffi_args + abase);
                    vm_ffi_end(&vm, abase);
                    // ★ native 方法也可能回调 Leno（ffi 回调）⇒ 期间 vm.frames 可能 realloc
                    frame = &vm.frames[vm.frame_cnt - 1];
                    if (unlikely(vm.has_exception)) {
                        // ★ 统一走 throw_pending_exception（vm_exception.inc）：已是异常对象
                        //   的原样保留（这里的 receiver 方法可能反弹回 VM）
                        if (!throw_pending_exception(line)) return -1;
                        frame = &vm.frames[vm.frame_cnt - 1];
                        DISPATCH();
                    }
                    R(a) = result;
                    DISPATCH();
                }
                ObjBoundMethod* bound = bound_method_new(receiver, method);
                if (unlikely(!bound)) { runtime_error("内存分配失败", line); return -1; }
                R(a) = val_obj((Object*)bound);
                DISPATCH();
            }
        }

        if (rt == OBJ_STRUCT) {
            ObjStruct* so = (ObjStruct*)val_as_obj(receiver);
            ObjStructDef* def = so->def;
            ObjClosure* pre = NULL;
            ObjFunction* fn = NULL;

            // ★ 内联缓存：此前 vm.ic_method_cache 是**死字段**（leno_vm.h 里定义了、
            //   vm_init.inc 里初始化了，本 handler 从没读写过）⇒ 每次方法调用都要
            //   struct_method_lookup() **线性 strcmp 遍历方法表**。
            //   键 =（调用点、def 指针、方法名哈希、struct 定义表代数）；
            //   值 = **预创建方法闭包**。与栈式 op_struct.inc 同口径
            //   （它同样按调用点索引 + 比 struct_def_generation()）。
            //   只缓存预创建闭包（无 upvalue 的方法）；带 upvalue 的方法每次都要新建
            //   闭包，不缓存 —— 与 leno_vm.h 里该结构体的注释一致。
            //   安全性：ObjStructDef 是 GC 根（struct_def_mark_all），
            //   def->methods[i].closure 经 def 可达，且本 GC 非移动式 ⇒ 裸指针稳定。
            InlineMethodCacheEntry* mc = NULL;
            uint32_t mgen = 0;
            ObjClosure* cl = NULL;   // ★ 取到的方法闭包（IC 命中 / 查表结果），收尾时统一用
            if (def) {
                mgen = struct_def_generation();
                int cache_idx = (int)(((uintptr_t)ip_before >> 2) & (IC_METHOD_CACHE_SIZE - 1));
                mc = &vm.ic_method_cache[cache_idx];
                if (likely(mc->valid && mc->def == def && mc->name_hash == name->hash &&
                           mc->gen == mgen)) {
                    vm.ic_hits++;
                    cl = mc->closure;
                } else {
                    vm.ic_misses++;
                }
            }

            if (!cl && def && struct_method_lookup(def, name, &pre, &fn)) {
                if (pre && mc) {   // 只缓存预创建闭包（upvalue 方法不缓存）
                    mc->valid = 1;
                    mc->def = def;
                    mc->name_hash = name->hash;
                    mc->gen = mgen;
                    mc->closure = pre;
                }
                cl = pre;
                if (!cl) {
                    cl = (ObjClosure*)gc_alloc(sizeof(ObjClosure), OBJ_CLOSURE);
                    if (unlikely(!cl)) { runtime_error("内存分配失败", line); return -1; }
                    cl->function = fn;
                    cl->upvalue_count = fn->upvalue_count;
                    cl->type_param_count = 0;
                    cl->type_param_args = NULL;
                    for (int ui = 0; ui < fn->upvalue_count; ui++) cl->upvalues[ui] = NULL;
                }
            }

            if (cl) {
                // ★ struct 方法调用的**窥孔**（⑤-ab）—— 与上文"内置类型方法"那条窥孔
                //   同口径（条件逐字一致：a <= 255 即无 EXTEND 前缀、下一条就是 OP_CALL、
                //   同一基址 a、C == 2 即单返回值）：
                //   紧邻的 OP_CALL 一定会消费 R[a] ⇒ 无需把方法值"物化"成绑定对象，
                //   直接按 OP_INVOKE_METHOD_TYPED 那套做（receiver 去重 + call_reg）。
                //   为什么值得：face / 静态类型未知的接收者走的就是 GET_METHOD + CALL 这条
                //   两指令形状（codegen 不为它们发融合指令），实测 **95.7ns/次**，而每轮那次
                //   ObjBoundMethod 分配（64B + GC 压力）是主要开销；融合路径只要 38.2ns。
                //   ⚠ async 方法**不走窥孔**：它要"调用即建协程"，退回下面分配绑定对象，
                //     由 OP_CALL 的绑定分支走 vm_start_async_call（见 06_call.inc）。
                if (likely(a <= 255 && !(cl->function && cl->function->is_async) &&
                           *frame->ip == (uint8_t)OP_CALL && frame->ip[1] == (uint8_t)a &&
                           frame->ip[3] == 2)) {
                    int nargs = (int)frame->ip[2] - 1;
                    frame->ip += 4;              // 吃掉那条 OP_CALL
                    // 实参取法与 OP_INVOKE_METHOD_TYPED / OP_CALL 绑定分支**逐字同口径**：
                    //   语义分析对 struct 方法调用会把 receiver 放进实参首位，而"值相等"
                    //   会被自引用骗到（`a.add(a)`）⇒ 再用形参个数佐证。
                    int self_in_args = 0;
                    int expect_arity = cl->function ? cl->function->arity : 0;
                    if (nargs > 0) {
                        Value a0 = R(a + 1);
                        if (val_is_obj(a0) && val_is_obj(receiver)) {
                            self_in_args = (val_as_obj(a0) == val_as_obj(receiver));
                        } else if (!val_is_obj(a0) && !val_is_obj(receiver)) {
                            self_in_args = (a0 == receiver);
                        }
                        if (self_in_args && expect_arity > 0 && nargs != expect_arity &&
                            nargs + 1 == expect_arity) {
                            self_in_args = 0;   // 个数表明调用方没传 receiver ⇒ 自引用误判
                        }
                    }
                    // 窥孔条件已保证 nresults == 1（C == 2）⇒ 结果直接写回 R[a]
                    if (likely(call_reg(cl, self_in_args ? 0 : 1, receiver, a + 1, nargs, a, 1, line))) {
                        frame = &vm.frames[vm.frame_cnt - 1];
                        DISPATCH();
                    }
                    if (!vm.has_exception) return -1;
                    frame = &vm.frames[vm.frame_cnt - 1];
                    DISPATCH();
                }
                // 窥孔不适用（多返回值 / 跨 255 寄存器 / async）⇒ 照旧物化绑定对象
                ObjBoundMethod* bound = bound_closure_method_new(receiver, cl);
                if (unlikely(!bound)) { runtime_error("内存分配失败", line); return -1; }
                R(a) = val_obj((Object*)bound);
                DISPATCH();
            }
            // ★ 没有同名方法：退化为"取同名字段"—— 支持 `func():int cb` 这种**函数类型字段**
            //   的 `obj.cb()` 调用（字段里就是一等函数值，CALL 直接调它）。
            //   否则 `self.on_click()` 会误报「类型 object 上不存在方法 'on_click'」✗
            if (def) {
                int fi = struct_get_field_index(def, name->chars);
                if (fi >= 0) {
                    R(a) = struct_get_field(so, fi);
                    DISPATCH();
                }
            }

            // ★ 2026-11-24：脚本方法 / 同名字段都没有 ⇒ **最后**回退到 struct 的原生方法表
            //   （`copy` / `len` 这些通用能力）。顺序必须是"脚本优先"：
            //   原生 `len` 给的是**字段个数**（迭代器协议），而用户定义的 `len()`
            //   才是这个类型自己的语义 —— 上面那段抢跑就是反过来的教训。
            //   这里不做窥孔（不走 337 行那条免分配快路）：能落到这儿说明脚本里
            //   没有同名方法，调用频率低；简单构造绑定对象即可，少一条要同步维护的分支。
            {
                extern ObjNative* struct_find_method(const char* name);
                ObjNative* native_struct_method = struct_find_method(name->chars);
                if (native_struct_method) {
                    ObjBoundMethod* bound = bound_method_new(receiver, native_struct_method);
                    if (unlikely(!bound)) { runtime_error("内存分配失败", line); return -1; }
                    R(a) = val_obj((Object*)bound);
                    DISPATCH();
                }
            }
        }

        if (rt == OBJ_DICT) {
            R(a) = dict_get((ObjDict*)val_as_obj(receiver), name_val);
            DISPATCH();
        }

        // cstruct 定义 / 实例 / 实例数组：malloc / size / free 等方法来自 C 侧方法表
        //   （`v.free()` 里 v 是 malloc_array 得到的 ObjCStructArray，也要能取到方法）
        if (rt == OBJ_CSTRUCT_DEF || rt == OBJ_CSTRUCT || rt == OBJ_CSTRUCT_ARRAY ||
            rt == OBJ_CSTRUCT_ARRAY_VIEW) {
            extern ObjNative* cstruct_find_method(const char* name);
            ObjNative* native_method = cstruct_find_method(name->chars);
            if (unlikely(!native_method)) {
                char msg[256];
                snprintf(msg, sizeof(msg), "cstruct 不存在方法 '%s'", name->chars);
                if (!throw_runtime_error(msg, line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            // 实例方法需要绑定 receiver（native 调用约定：args[0] = receiver）
            ObjType receiver_type = val_as_obj(receiver)->type;
            if (receiver_type != OBJ_CSTRUCT_DEF) {
                ObjBoundMethod* bound = (ObjBoundMethod*)gc_alloc(sizeof(ObjBoundMethod), OBJ_BOUND_METHOD);
                if (unlikely(!bound)) { runtime_error("内存分配失败", line); return -1; }
                bound->receiver = receiver;
                bound->method = native_method;
                bound->closure = NULL;
                R(a) = val_obj((Object*)bound);
                DISPATCH();
            }
            R(a) = val_obj((Object*)native_method);
            DISPATCH();
        }

        // .leno 模块：成员（变量 / 函数 / 类型）都在 exports 字典里
        if (rt == OBJ_MODULE) {
            Value member = dict_get(((ObjModule*)val_as_obj(receiver))->exports, name_val);
            if (unlikely(val_is_null(member))) {
                char msg[256];
                snprintf(msg, sizeof(msg), "模块中不存在成员 '%s'", name->chars);
                if (!throw_runtime_error(msg, line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            R(a) = member;
            DISPATCH();
        }

        {
            char msg[256];
            // ★ 2026-10-23：接收者是 null 时**别报"类型 object"**（实测把
            //   `dirs.listdir(不存在目录)` 的 null 拿去 `.len()`，报的是
            //   「类型 object 上不存在方法 'len'」⇒ 完全指不到"这里是个空值"这个事实上 ✗）
            if (val_is_null(receiver)) {
                snprintf(msg, sizeof(msg), "对 null 调用方法 '%s'（接收者是空值）—— 请先判空", name->chars);
            } else {
                snprintf(msg, sizeof(msg), "类型 %s 上不存在方法 '%s'", obj_type_to_name(rt), name->chars);
            }
            if (!throw_runtime_error(msg, line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
    }
    // OP_INVOKE_METHOD_TYPED A B C —— struct 方法「取方法 + 调用」融合
    //   （对齐栈式同名指令）。等价于「OP_GET_METHOD + OP_CALL」，但省掉：
    //     ① 一次指令派发；
    //     ② 每次调用一次 ObjBoundMethod 分配（老路径 bound_closure_method_new）；
    //     ③ OP_CALL 里"receiver 是否已在实参首位"的去重判断。
    //   操作数：A = 基址（R[A] = receiver，实参在 R[A+1 .. A+B]），
    //           B = 实参个数（与 OP_CALL 的 B 同口径），C = 保留；
    //           紧随 4 字节：方法名常量(16) + 静态类型名常量(16)。
    //   VM 侧仍按**运行时实际类型**分发 —— 类型名常量只读掉、不参与查找（与栈式一致），
    //   语义与老路径一致；它留着给将来的编译期去虚拟化。
    //   ⚠ codegen 只在「接收者静态类型是 struct、该方法是脚本方法且非 async」时发本指令。
    LABEL(OP_INVOKE_METHOD_TYPED): {
        uint8_t* ip_before = frame->ip;      // 调用点标识（IC 索引用，指向本指令的 op 字节）
        int a = READ_A(), argc = READ_B();
        int cidx = ((int)frame->ip[0] << 8) | (int)frame->ip[1];
        frame->ip += 4;                      // 走完"方法名 + 类型名"两个字
        int line = GET_CURRENT_LINE();
        if (unlikely(cidx < 0 || cidx >= frame->chunk->const_cnt)) {
            if (!throw_runtime_error("方法名常量索引越界", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        Value name_val = frame->chunk->constants[cidx];
        if (unlikely(!val_is_obj(name_val) || val_as_obj(name_val)->type != OBJ_STRING)) {
            if (!throw_runtime_error("方法名必须是字符串", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        ObjString* name = (ObjString*)val_as_obj(name_val);
        Value receiver = R(a);
        ObjType rt = get_receiver_type(receiver);
        // 静态类型已由 codegen 核实是 struct；运行期不是 struct 时报错口径与老路径一致
        // （老路径走 OP_GET_METHOD 的兜底分支，报的就是这句话）。
        if (unlikely(rt != OBJ_STRUCT)) {
            char msg[256];
            // null 单独点名（与 OP_GET_METHOD 兜底同一口径，见那里的注释）
            if (val_is_null(receiver)) {
                snprintf(msg, sizeof(msg), "对 null 调用方法 '%s'（接收者是空值）—— 请先判空", name->chars);
            } else {
                snprintf(msg, sizeof(msg), "类型 %s 上不存在方法 '%s'", obj_type_to_name(rt), name->chars);
            }
            if (!throw_runtime_error(msg, line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        ObjStruct* so = (ObjStruct*)val_as_obj(receiver);
        ObjStructDef* def = so->def;
        ObjClosure* cl = NULL;

        // 与 OP_GET_METHOD 共用同一张 ic_method_cache（键含 def 指针 + 方法名哈希 + 定义表代数）
        uint32_t mgen = struct_def_generation();
        int cache_idx = (int)(((uintptr_t)ip_before >> 2) & (IC_METHOD_CACHE_SIZE - 1));
        InlineMethodCacheEntry* mc = &vm.ic_method_cache[cache_idx];
        if (likely(def && mc->valid && mc->def == def && mc->name_hash == name->hash &&
                   mc->gen == mgen)) {
            vm.ic_hits++;
            cl = mc->closure;
        } else {
            vm.ic_misses++;
            ObjClosure* pre = NULL;
            ObjFunction* fn = NULL;
            if (unlikely(!def || !struct_method_lookup(def, name, &pre, &fn))) {
                char msg[256];
                // 文案走 leno_diag.h 的唯一宏（与编译期同一份 ✓）
                snprintf(msg, sizeof(msg), LENO_FMT_NO_METHOD,
                         (def && def->name) ? def->name : "?", name->chars);
                if (!throw_runtime_error(msg, line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            if (pre) {
                // 只缓存预创建闭包（带 upvalue 的方法每次新建，与 OP_GET_METHOD 同口径）
                mc->valid = 1;
                mc->def = def;
                mc->name_hash = name->hash;
                mc->gen = mgen;
                mc->closure = pre;
                cl = pre;
            } else {
                cl = (ObjClosure*)gc_alloc(sizeof(ObjClosure), OBJ_CLOSURE);
                if (unlikely(!cl)) { runtime_error("内存分配失败", line); return -1; }
                cl->function = fn;
                cl->upvalue_count = fn->upvalue_count;
                cl->type_param_count = 0;
                cl->type_param_args = NULL;
                for (int ui = 0; ui < fn->upvalue_count; ui++) cl->upvalues[ui] = NULL;
            }
        }

        // ★ 实参取法与 OP_CALL 的绑定方法分支**逐字同口径**（见 06_call.inc）：
        //   语义分析对 struct 方法调用**并不统一**地把 receiver 放进实参首位
        //   （MODULE_CALL 改写的调用不含、AST_CALL 形态含），而且"值相等"会被自引用骗到
        //   （`a.add(a)` 只传 1 个实参却被当成 [receiver]）⇒ 光靠"首实参 == receiver"
        //   不够，还要用形参个数佐证。
        //   ⚠ 这里绝不能按"R[a+1] 就是 self 副本"的假设直接跳过 —— 实测那样会让被调方
        //     实参整体错位（光线追踪 Phase B/C 的 hits 从 900000/585500 变成 0）。
        int nargs = argc;
        int self_in_args = 0;
        int expect_arity = cl->function ? cl->function->arity : 0;
        if (nargs > 0) {
            Value a0 = R(a + 1);
            if (val_is_obj(a0) && val_is_obj(receiver)) {
                self_in_args = (val_as_obj(a0) == val_as_obj(receiver));
            } else if (!val_is_obj(a0) && !val_is_obj(receiver)) {
                self_in_args = (a0 == receiver);
            }
            if (self_in_args && expect_arity > 0 && nargs != expect_arity &&
                nargs + 1 == expect_arity) {
                self_in_args = 0;   // 个数表明调用方没传 receiver ⇒ 自引用误判
            }
        }
        // （codegen 不为 async 方法发本指令，故这里没有协程分支；nresults 固定 1。）
        int call_ok = call_reg(cl, self_in_args ? 0 : 1, receiver, a + 1, nargs, a, 1, line);
        if (likely(call_ok)) {
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        if (!vm.has_exception) return -1;
        frame = &vm.frames[vm.frame_cnt - 1];
        DISPATCH();
    }
    // OP_GET_FIELD_ADDR A B C: R[A] = &R[B].field(C)（仅 cstruct 字段）
    LABEL(OP_GET_FIELD_ADDR): VM_FIELD_ADDR_BODY(READ_C())
    LABEL(OP_GET_FIELD_ADDR_W): VM_FIELD_ADDR_BODY(READ_CONST_IDX(0))

    // ★ 2026-11-11（P0）：cstruct **数组**的「索引 + 字段」融合读写。
    //   为什么：`a[i].x` 原先要「OP_INDEX 建视图（每次 gc_alloc）+ 字符串下标字段写」
    //   两步 ⇒ 20 万顶点 × 4 字段实测 **52 ms**，手写 ffi.write_float 只要 **9 ms**
    //   （见 LenoDocsSrc/site/archive/密集数据与FFI能力评估_2026-11-11.html）。
    //   做法：只承认 B 是 OBJ_CSTRUCT_ARRAY；其余类型（静态推断只知 TYPE_CSTRUCT，
    //   可能是单实例或 Ptr[T]）**逐条回退**，文案与 OP_INDEX / OP_INDEX_SET 保持一致，
    //   不比现状更差。
    //   ⚠ 标量字段用 C 栈上的临时 ObjCStruct 算地址 ⇒ 零 GC 分配；
    //     但「数组字段 / 嵌套 cstruct」读出来是**视图**（视图里存了父对象指针），
    //     父对象必须在 GC 堆上 ⇒ 这两类仍走 cstruct_array_get 建真对象。
    LABEL(OP_CSTRUCT_ARR_GETF): {
        int a = READ_A(), b = READ_B(), c = READ_C();
        int fi = READ_CONST_IDX(0);          // ⚠ 必须在任何早退之前读走（它会推进 ip）
        int line = GET_CURRENT_LINE();
        Value ov = R(b);
        // ★ 2026-11-11（压测）：B 可能是**数组字段视图** —— `var cols = m[0].cols` 之后
        //   `cols[0].x`。视图的静态类型同样是 TYPE_CSTRUCT，codegen 分不出"cstruct 数组"
        //   与"数组字段视图" ⇒ 融合指令照发不误，实测报「下标读取: 对象不支持索引」。
        //   这里补视图分支：元素地址 = 父对象 data + 字段偏移 + ci * 元素大小。
        if (likely(val_is_obj(ov)) && val_as_obj(ov)->type == OBJ_CSTRUCT_ARRAY_VIEW) {
            ObjCStructArrayView* view = (ObjCStructArrayView*)val_as_obj(ov);
            Value ivv = R(c);
            if (unlikely(!val_is_int(ivv))) {
                if (!throw_runtime_error("cstruct 数组索引必须是数字", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            int64_t vci = val_as_int(ivv);
            if (unlikely(vci < 0 || vci >= (int64_t)view->array_dim)) {
                char msg[160];
                snprintf(msg, sizeof(msg), "cstruct 数组索引越界: 索引 %lld, 长度 %d",
                         (long long)vci, view->array_dim);
                if (!throw_runtime_error(msg, line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            ObjCStruct* parent = view->cstruct;
            // ★ 2026-11-11（压测）：父对象已 free（自己 free / 所属数组 free_all / 更上层）⇒ 报错
            if (unlikely(!cstruct_is_alive(parent))) {
                if (!throw_runtime_error(
                        "cstruct 数据已释放（free/free_all 之后不能再读写字段）", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            CStructFieldInfo* vf = &parent->def->fields[view->field_index];
            if (unlikely(view->element_type != TYPE_CSTRUCT || !vf->struct_name)) {
                if (!throw_runtime_error("数组字段的元素不是 cstruct，不能用 .字段 访问", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            ObjCStructDef* edef = cstruct_def_find(vf->struct_name);
            if (unlikely(!edef || fi < 0 || fi >= edef->field_count)) {
                if (!throw_runtime_error("cstruct 字段索引越界", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            ObjCStruct vtmp;
            memset(&vtmp, 0, sizeof(vtmp));
            vtmp.def = edef;
            vtmp.data = parent->data + (size_t)vf->offset + (size_t)vci * (size_t)view->element_size;
            vtmp.owns_memory = 0;
            R(a) = vm_cstruct_field_read(&vtmp, fi);
            DISPATCH();
        }
        // ★ 2026-11-13（Ptr[cstruct] 融合读）：`p[i].字段` 也走这条融合指令。
        //   此前 codegen 只给 cstruct 数组发它 ⇒ `Ptr[cstruct]` 退化成
        //   「OP_INDEX 造一个视图对象 + 再读字段」，实测写满 54 个顶点慢 8.4 倍
        //   （3300 ns → 27667 ns）；而 module 级复用的缓冲区只能用 `Ptr[T]` 表达
        //   （cstruct 数组类型写不成注解）⇒ 这条快路径正是"可复用缓冲"的前提。
        //   地址口径：`ptr + i*元素大小 + 字段偏移`，元素大小取 elem_cdef->total_size。
        if (likely(val_is_obj(ov)) && val_as_obj(ov)->type == OBJ_FFI_POINTER) {
            ObjFFIPointer* pp = (ObjFFIPointer*)val_as_obj(ov);
            if (unlikely(!pp->ptr || pp->freed)) {
                if (!throw_runtime_error("Ptr[cstruct] 下标访问：指针为空或已释放", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            // 文案与 ffi.c 的 read_at 那条**逐字对齐**：深度 ≥3 时要告诉用户"显式标注一次就行"
            if (unlikely(pp->element_type != TYPE_CSTRUCT || !pp->elem_cdef)) {
                if (!throw_runtime_error(
                        "Ptr[cstruct] 缺少元素类型信息：这一级指针不知道自己指向哪个 cstruct"
                        "（常见于**深度 ≥3 的指针**，如 `ppp[0]` 的结果）—— "
                        "请显式标注一次元素类型：`Ptr[V3] x = ppp[0]`", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            Value ivp = R(c);
            if (unlikely(!val_is_int(ivp))) {
                if (!throw_runtime_error("cstruct 数组索引必须是数字", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            ObjCStructDef* pdef = pp->elem_cdef;
            size_t psz = (size_t)pdef->total_size;
            int64_t pci = val_as_int(ivp);
            if (unlikely(pci < 0 ||
                         (pp->size > 0 && (size_t)pci * psz + psz > pp->size))) {
                char msg[128];
                snprintf(msg, sizeof(msg), "cstruct 数组索引越界: 索引 %d", (int)pci);
                if (!throw_runtime_error(msg, line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            if (unlikely(fi < 0 || fi >= pdef->field_count)) {
                if (!throw_runtime_error("cstruct 字段索引越界", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            CStructFieldInfo* pf = &pdef->fields[fi];
            if (unlikely(pf->type == TYPE_CSTRUCT ||
                         (pf->array_dim > 0 && pf->type != TYPE_STR16))) {
                // 元素/字段本身是 cstruct 或数组字段 ⇒ 必须给视图（与原实现同口径）
                ObjCStruct* elem = cstruct_from_ptr(pdef, (uint8_t*)pp->ptr + (size_t)pci * psz);
                R(a) = vm_cstruct_field_read(elem, fi);
                DISPATCH();
            }
            ObjCStruct ptmp;
            memset(&ptmp, 0, sizeof(ptmp));
            ptmp.def = pdef;
            ptmp.data = (uint8_t*)pp->ptr + (size_t)pci * psz;
            ptmp.owns_memory = 0;
            R(a) = vm_cstruct_field_read(&ptmp, fi);
            DISPATCH();
        }
        if (unlikely(!val_is_obj(ov) || val_as_obj(ov)->type != OBJ_CSTRUCT_ARRAY)) {
            if (!throw_runtime_error("下标读取: 对象不支持索引", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        ObjCStructArray* ca = (ObjCStructArray*)val_as_obj(ov);
        Value iv = R(c);
        if (unlikely(!val_is_int(iv))) {
            if (!throw_runtime_error("cstruct 数组索引必须是数字", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        int64_t ci = val_as_int(iv);
        if (unlikely(ci < 0 || ci >= (int64_t)ca->count)) {
            char msg[160];
            snprintf(msg, sizeof(msg), "cstruct 数组索引越界: 索引 %lld, 长度 %d", (long long)ci, ca->count);
            if (!throw_runtime_error(msg, line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        if (unlikely(fi < 0 || fi >= ca->def->field_count)) {
            if (!throw_runtime_error("cstruct 字段索引越界", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        CStructFieldInfo* f = &ca->def->fields[fi];
        int need_view = (f->type == TYPE_CSTRUCT) ||
                        (f->array_dim > 0 && f->type != TYPE_STR16);
        if (unlikely(need_view)) {
            ObjCStruct* elem = cstruct_array_get(ca, (int)ci);
            if (unlikely(!elem)) {
                runtime_error("内存不足", line);
                return -1;
            }
            R(a) = vm_cstruct_field_read(elem, fi);
        } else {
            ObjCStruct tmp;
            memset(&tmp, 0, sizeof(tmp));
            tmp.def = ca->def;
            tmp.data = ca->data + (size_t)ci * (size_t)ca->element_size;
            tmp.owns_memory = 0;
            R(a) = vm_cstruct_field_read(&tmp, fi);
        }
        DISPATCH();
    }
    LABEL(OP_CSTRUCT_ARR_SETF): {
        int a = READ_A(), b = READ_B(), c = READ_C();
        int fi = READ_CONST_IDX(0);
        int line = GET_CURRENT_LINE();
        Value ov = R(b);
        // ★ 2026-11-11（压测）：B 是**数组字段视图**时按视图语义写（同读路径那段说明）
        if (likely(val_is_obj(ov)) && val_as_obj(ov)->type == OBJ_CSTRUCT_ARRAY_VIEW) {
            ObjCStructArrayView* view = (ObjCStructArrayView*)val_as_obj(ov);
            Value ivv = R(c);
            if (unlikely(!val_is_int(ivv))) {
                if (!throw_runtime_error("cstruct 数组索引必须是数字", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            int64_t vci = val_as_int(ivv);
            if (unlikely(vci < 0 || vci >= (int64_t)view->array_dim)) {
                char msg[160];
                snprintf(msg, sizeof(msg), "cstruct 数组索引越界: 索引 %lld, 长度 %d",
                         (long long)vci, view->array_dim);
                if (!throw_runtime_error(msg, line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            ObjCStruct* parent = view->cstruct;
            // ★ 2026-11-11（压测）：父对象已 free ⇒ 报错（同读路径）
            if (unlikely(!cstruct_is_alive(parent))) {
                if (!throw_runtime_error(
                        "cstruct 数据已释放（free/free_all 之后不能再读写字段）", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            CStructFieldInfo* vf = &parent->def->fields[view->field_index];
            if (unlikely(view->element_type != TYPE_CSTRUCT || !vf->struct_name)) {
                if (!throw_runtime_error("数组字段的元素不是 cstruct，不能用 .字段 访问", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            ObjCStructDef* edef = cstruct_def_find(vf->struct_name);
            if (unlikely(!edef || fi < 0 || fi >= edef->field_count)) {
                if (!throw_runtime_error("cstruct 字段索引越界", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            ObjCStruct vtmp;
            memset(&vtmp, 0, sizeof(vtmp));
            vtmp.def = edef;
            vtmp.data = parent->data + (size_t)vf->offset + (size_t)vci * (size_t)view->element_size;
            vtmp.owns_memory = 0;
            cstruct_set_field_value(&vtmp, fi, R(a));
            DISPATCH();
        }
        // ★ 2026-11-13（Ptr[cstruct] 融合写）：与上面读路径同一口径，地址 = ptr + i*元素大小
        //   + 字段偏移；f32 / i32 / f64 标量走与 cstruct 数组**同一条**快路径
        //   （位域绕开，理由见下面那段注释）。
        if (likely(val_is_obj(ov)) && val_as_obj(ov)->type == OBJ_FFI_POINTER) {
            ObjFFIPointer* pp = (ObjFFIPointer*)val_as_obj(ov);
            if (unlikely(!pp->ptr || pp->freed)) {
                if (!throw_runtime_error("Ptr[cstruct] 下标赋值：指针为空或已释放", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            if (unlikely(pp->element_type != TYPE_CSTRUCT || !pp->elem_cdef)) {
                if (!throw_runtime_error(
                        "Ptr[cstruct] 缺少元素类型信息：这一级指针不知道自己指向哪个 cstruct"
                        "（常见于**深度 ≥3 的指针**，如 `ppp[0]` 的结果）—— "
                        "请显式标注一次元素类型：`Ptr[V3] x = ppp[0]`", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            Value ivp = R(c);
            if (unlikely(!val_is_int(ivp))) {
                if (!throw_runtime_error("cstruct 数组索引必须是数字", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            ObjCStructDef* pdef = pp->elem_cdef;
            size_t psz = (size_t)pdef->total_size;
            int64_t pci = val_as_int(ivp);
            if (unlikely(pci < 0 ||
                         (pp->size > 0 && (size_t)pci * psz + psz > pp->size))) {
                char msg[128];
                snprintf(msg, sizeof(msg), "cstruct 数组索引越界: 索引 %d", (int)pci);
                if (!throw_runtime_error(msg, line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            if (unlikely(fi < 0 || fi >= pdef->field_count)) {
                if (!throw_runtime_error("cstruct 字段索引越界", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            Value pnv = R(a);
            CStructFieldInfo* pf = &pdef->fields[fi];
            TypeKind pft = pf->type;
            uint8_t* pfaddr = (uint8_t*)pp->ptr + (size_t)pci * psz + (size_t)pf->offset;
            int pf_bitfield = (pf->bit_width > 0);
            if (likely(!pf_bitfield && pft == TYPE_F32 &&
                       (val_is_int(pnv) || val_is_float(pnv)))) {
                float fv = (float)val_as_num(pnv);
                memcpy(pfaddr, &fv, sizeof(fv));
                DISPATCH();
            }
            if (likely(!pf_bitfield && pft == TYPE_I32 && val_is_int(pnv))) {
                int32_t iv32 = (int32_t)val_as_int(pnv);
                memcpy(pfaddr, &iv32, sizeof(iv32));
                DISPATCH();
            }
            if (likely(!pf_bitfield && (pft == TYPE_F64 || pft == TYPE_FLOAT) &&
                       (val_is_int(pnv) || val_is_float(pnv)))) {
                double dv = val_as_num(pnv);
                memcpy(pfaddr, &dv, sizeof(dv));
                DISPATCH();
            }
            // 慢路径：其余类型/值形态，转换口径与 cstruct 数组那条逐条一致
            if (val_is_int(pnv) && (pft == TYPE_F32 || pft == TYPE_F64)) {
                pnv = val_float((double)val_as_int(pnv));
            } else if (val_is_bigint(pnv) && (pft == TYPE_F32 || pft == TYPE_F64)) {
                pnv = val_float(bigint_to_double(val_as_bigint(pnv)));
            } else if (val_is_float(pnv) && (pft >= TYPE_I8 && pft <= TYPE_U64)) {
                pnv = val_num(val_as_num(pnv));
            }
            ObjCStruct ptmp;
            memset(&ptmp, 0, sizeof(ptmp));
            ptmp.def = pdef;
            ptmp.data = (uint8_t*)pp->ptr + (size_t)pci * psz;
            ptmp.owns_memory = 0;
            cstruct_set_field_value(&ptmp, fi, pnv);
            DISPATCH();
        }
        if (unlikely(!val_is_obj(ov) || val_as_obj(ov)->type != OBJ_CSTRUCT_ARRAY)) {
            if (!throw_runtime_error("下标赋值: 对象不支持索引", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        ObjCStructArray* ca = (ObjCStructArray*)val_as_obj(ov);
        Value iv = R(c);
        if (unlikely(!val_is_int(iv))) {
            if (!throw_runtime_error("cstruct 数组索引必须是数字", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        int64_t ci = val_as_int(iv);
        if (unlikely(ci < 0 || ci >= (int64_t)ca->count)) {
            char msg[160];
            snprintf(msg, sizeof(msg), "cstruct 数组索引越界: 索引 %lld, 长度 %d", (long long)ci, ca->count);
            if (!throw_runtime_error(msg, line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        if (unlikely(fi < 0 || fi >= ca->def->field_count)) {
            if (!throw_runtime_error("cstruct 字段索引越界", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        Value nv = R(a);
        CStructFieldInfo* f = &ca->def->fields[fi];
        TypeKind ft = f->type;
        // ★ 快路径：顶点/矩阵场景 99% 是 f32 与 i32 标量。原先每次写都跨 TU 调
        //   cstruct_set_field_value（它内部还要再 switch 一遍）—— 80 万次写实测多花
        //   ~4 ms（12ms vs 手写 ffi.write_float 的 8ms）。这里直接按字段类型 memcpy，
        //   转换口径与原实现逐条一致（val_as_num 对 int/float 的语义相同）。
        //   ⚠ bigint 不走快路径（原实现用 bigint_to_double，语义不同）；其余类型回落。
        uint8_t* faddr = ca->data + (size_t)ci * (size_t)ca->element_size + (size_t)f->offset;
        // ★ 2026-11-12：**位域必须绕开这些快路径** —— 它们直接按整个字段宽度 memcpy，
        //   会把同一存储单元里的相邻位域一起冲掉（`u32 a:1, b:2` 写 a 会毁掉 b）。
        int f_is_bitfield = (f->bit_width > 0);
        if (likely(!f_is_bitfield && ft == TYPE_F32 && (val_is_int(nv) || val_is_float(nv)))) {
            float fv = (float)val_as_num(nv);
            memcpy(faddr, &fv, sizeof(fv));
            DISPATCH();
        }
        if (likely(!f_is_bitfield && ft == TYPE_I32 && val_is_int(nv))) {
            int32_t iv = (int32_t)val_as_int(nv);
            memcpy(faddr, &iv, sizeof(iv));
            DISPATCH();
        }
        if (likely(!f_is_bitfield && (ft == TYPE_F64 || ft == TYPE_FLOAT) &&
                   (val_is_int(nv) || val_is_float(nv)))) {
            double dv = val_as_num(nv);
            memcpy(faddr, &dv, sizeof(dv));
            DISPATCH();
        }
        // 慢路径：其余类型/值形态，口径与 VM_FIELD_WRITE_BODY 的 cstruct 分支逐条一致
        if (val_is_int(nv) && (ft == TYPE_F32 || ft == TYPE_F64)) {
            nv = val_float((double)val_as_int(nv));
        } else if (val_is_bigint(nv) && (ft == TYPE_F32 || ft == TYPE_F64)) {
            nv = val_float(bigint_to_double(val_as_bigint(nv)));
        } else if (val_is_float(nv) && (ft >= TYPE_I8 && ft <= TYPE_U64)) {
            nv = val_num(val_as_num(nv));
        }
        ObjCStruct tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.def = ca->def;
        tmp.data = ca->data + (size_t)ci * (size_t)ca->element_size;
        tmp.owns_memory = 0;
        cstruct_set_field_value(&tmp, fi, nv);
        DISPATCH();
    }
    // OP_SET_PTR_ELEM_TYPE A B: R[A] 若是 FFI 指针，设置其 element_type = (TypeKind)B
    //   由 `Ptr[u32] p = ffi.malloc(...)` 这类**声明**发射（gen_var_decl）。ffi.read_at /
    //   write_at 靠 element_type 算元素宽度，读不到就报「需要 Ptr[T] 类型指针」
    //   （examples/clib/test_read_write_at.leno、test_cfunc_qsort.leno 整份跑不出来）。
    LABEL(OP_SET_PTR_ELEM_TYPE): {
        int a = READ_A(), b = READ_B();
        Value v = R(a);
        if (val_is_obj(v) && val_as_obj(v)->type == OBJ_FFI_POINTER) {
            ObjFFIPointer* p = (ObjFFIPointer*)val_as_obj(v);
            if (!p->freed) {
                p->element_type = (TypeKind)b;
                // 预计算元素宽度（供 `p[i]` 内联快路径用）
                p->elem_size = c_layout_type_size((TypeKind)b);
            }
        }
        DISPATCH();
    }
    // OP_SET_PTR_SPEC A + <类型规格>：R[A] 是 FFI 指针时把**完整元素类型规格**记进对象。
    //   用在"元素本身是复合类型"的场合（`Ptr[Ptr[u8]]` 的第二层 u8 就靠它保住）——
    //   标量元素仍走上面那条紧凑版，既有字节码不受影响。
    LABEL(OP_SET_PTR_SPEC): {
        int a = READ_A();
        const uint8_t* spec = frame->ip;
        ptr_annotate_elem(R(a), spec);
        frame->ip += type_spec_size(spec);   // 自定界：与发射端 / 反汇编端同一份长度实现
        DISPATCH();
    }
    // OP_SET_PTR_CDEF A Bx：`Ptr[cstruct]` 的元素类型标注
    //   Bx = 类型名字符串的常量索引；在这里（有 chunk + 常量表）就把定义解析好存进对象 ——
    //   `ffi.read_at` 在 ffi 层执行、没有 chunk 上下文，之后只能靠这个指针算元素大小。
    // OP_SET_PTR_INNER_CDEF A Bx：`Ptr[Ptr[cstruct]]` 的**内层**定义标注
    //   （element_type = PTR_GENERIC、inner_cdef = 定义）；read_at 读 PTR 元素时
    //   把它带给新指针 ⇒ `var x = pp[0]` 自带 elem_cdef，不必显式标注。
    LABEL(OP_SET_PTR_INNER_CDEF): {
        int a = READ_A();
        int bx = READ_Bx();
        Value v = R(a);
        if (val_is_obj(v) && val_as_obj(v)->type == OBJ_FFI_POINTER) {
            const char* nm = NULL;
            if (bx >= 0 && bx < frame->chunk->const_cnt) {
                Value cv = frame->chunk->constants[bx];
                if (val_is_obj(cv) && val_as_obj(cv)->type == OBJ_STRING) {
                    nm = ((ObjString*)val_as_obj(cv))->chars;
                }
            }
            if (nm) {
                ObjCStructDef* cdef = cstruct_def_find(nm);
                ObjFFIPointer* fp = (ObjFFIPointer*)val_as_obj(v);
                if (!fp->freed && cdef) {
                    fp->element_type = TYPE_PTR_GENERIC;
                    fp->inner_cdef = cdef;
                    fp->elem_size = (int)sizeof(void*);   // 元素本身是个指针
                }
            }
        }
        DISPATCH();
    }
    LABEL(OP_SET_PTR_CDEF): {
        int a = READ_A();
        int bx = READ_Bx();
        Value v = R(a);
        if (val_is_obj(v) && val_as_obj(v)->type == OBJ_FFI_POINTER) {
            const char* nm = NULL;
            if (bx >= 0 && bx < frame->chunk->const_cnt) {
                Value cv = frame->chunk->constants[bx];
                if (val_is_obj(cv) && val_as_obj(cv)->type == OBJ_STRING) {
                    nm = ((ObjString*)val_as_obj(cv))->chars;
                }
            }
            if (nm) {
                ObjCStructDef* cdef = cstruct_def_find(nm);
                ObjFFIPointer* fp = (ObjFFIPointer*)val_as_obj(v);
                if (!fp->freed && cdef) {
                    fp->element_type = TYPE_CSTRUCT;
                    fp->elem_cdef = cdef;
                    fp->elem_size = cdef->total_size;
                }
                // 找不到定义（类型来自别的模块且尚未注册）⇒ 不标，read_at 会给出明确报错
            }
        }
        DISPATCH();
    }
    // OP_SET_DECLARED_FACE A Bx: R[A] 若是 struct 实例，设置 declared_face = K[Bx]
    //   face 声明的变量（`Speaker s = ...`）：type()/数组元素类型推断会把实例当 face 看
    //   （types.c 读 obj->declared_face）。
    LABEL(OP_SET_DECLARED_FACE): {
        int a = READ_A(), bx = READ_Bx();
        Value v = R(a);
        if (val_is_obj(v) && val_as_obj(v)->type == OBJ_STRUCT &&
            bx >= 0 && bx < frame->chunk->const_cnt) {
            Value nv = frame->chunk->constants[bx];
            if (val_is_obj(nv) && val_as_obj(nv)->type == OBJ_STRING) {
                ((ObjStruct*)val_as_obj(v))->declared_face = (ObjString*)val_as_obj(nv);
            }
        }
        DISPATCH();
    }

    // --- cstruct ---
    // OP_CSTRUCT_DEF A Bx: R[A] = C 布局结构体定义；Bx = 名字常量索引
    //   紧随元数据（与 codegen 的 gen_cstruct_def 严格同序）：
    //   field_count(1) total_size(2) alignment(1) is_packed(1) explicit_align(1)
    //   fields: name_const(2) type(1) offset(2) array_dim(2) struct_name_const(2)
    //           + PTR_GENERIC 时 elem_type(1)
    LABEL(OP_CSTRUCT_DEF): {
        int a = READ_A();
        int name_idx = READ_Bx();
        uint8_t* ip = frame->ip;
        int field_count = ip[0]; ip += 1;
        int total_size = (ip[0] << 8) | ip[1]; ip += 2;
        int alignment = ip[0]; ip += 1;
        int is_packed = ip[0]; ip += 1;
        int explicit_align = ip[0]; ip += 1;

        if (unlikely(name_idx < 0 || name_idx >= frame->chunk->const_cnt)) {
            if (!throw_runtime_error("cstruct 名字常量越界", GET_CURRENT_LINE())) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        Value name_val = frame->chunk->constants[name_idx];
        if (unlikely(!val_is_obj(name_val) || val_as_obj(name_val)->type != OBJ_STRING)) {
            if (!throw_runtime_error("cstruct 名称必须是字符串", GET_CURRENT_LINE())) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        ObjString* cname = (ObjString*)val_as_obj(name_val);

        ObjCStructDef* def = cstruct_def_new(cname->chars, field_count, total_size, alignment);
        if (unlikely(!def)) {
            runtime_error("cstruct 定义分配失败", GET_CURRENT_LINE());
            return -1;
        }
        if (!def->owner) def->owner = module_frame_current_module();
        def->is_packed = (is_packed != 0);
        def->explicit_align = explicit_align;

        for (int i = 0; i < field_count; i++) {
            int fname_idx = (ip[0] << 8) | ip[1]; ip += 2;
            TypeKind ftype = (TypeKind)ip[0]; ip += 1;
            int foffset = (ip[0] << 8) | ip[1]; ip += 2;
            int fdim = (ip[0] << 8) | ip[1]; ip += 2;
            // ★ 2026-11-12：位域（单元内位偏移 + 位宽；宽度 0 = 普通字段）
            int fbitoff = ip[0]; ip += 1;
            int fbitw = ip[0]; ip += 1;
            int sname_idx = (ip[0] << 8) | ip[1]; ip += 2;

            const char* fname = "";
            if (fname_idx >= 0 && fname_idx < frame->chunk->const_cnt) {
                Value fnv = frame->chunk->constants[fname_idx];
                if (val_is_obj(fnv) && val_as_obj(fnv)->type == OBJ_STRING) {
                    fname = ((ObjString*)val_as_obj(fnv))->chars;
                }
            }
            const char* sname = NULL;
            if (ftype == TYPE_CSTRUCT && sname_idx != 0xFFFF &&
                sname_idx >= 0 && sname_idx < frame->chunk->const_cnt) {
                Value snv = frame->chunk->constants[sname_idx];
                if (val_is_obj(snv) && val_as_obj(snv)->type == OBJ_STRING) {
                    sname = ((ObjString*)val_as_obj(snv))->chars;
                }
            }
            int fsize = c_layout_type_size(ftype);
            if (ftype == TYPE_CSTRUCT && sname) {
                ObjCStructDef* nested = cstruct_def_find(sname);
                if (nested) fsize = nested->total_size;
            }
            TypeKind elem = TYPE_PTR;
            if (ftype == TYPE_PTR_GENERIC) { elem = (TypeKind)ip[0]; ip += 1; }

            cstruct_def_set_field(def, i, fname, ftype, foffset, fsize, fdim, sname, elem);
            def->fields[i].bit_offset = fbitoff;
            def->fields[i].bit_width = fbitw;
        }
        // 元数据是变长的，ip 必须由我们自己推进
        frame->ip = ip;

        cstruct_def_register(def);
        R(a) = val_obj((Object*)def);
        DISPATCH();
    }
    // OP_GET_CSTRUCT_DEF A Bx: R[A] = cstruct_def_find(K[Bx])
    LABEL(OP_GET_CSTRUCT_DEF): {
        int a = READ_A();
        int name_idx = READ_Bx();
        if (unlikely(name_idx < 0 || name_idx >= frame->chunk->const_cnt)) {
            if (!throw_runtime_error("cstruct 名字常量越界", GET_CURRENT_LINE())) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        Value name_val = frame->chunk->constants[name_idx];
        if (unlikely(!val_is_obj(name_val) || val_as_obj(name_val)->type != OBJ_STRING)) {
            if (!throw_runtime_error("cstruct 名称必须是字符串", GET_CURRENT_LINE())) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        ObjCStructDef* def = cstruct_def_find(((ObjString*)val_as_obj(name_val))->chars);
        if (unlikely(!def)) {
            char msg[256];
            snprintf(msg, sizeof(msg), "找不到 cstruct 定义 '%s'",
                     ((ObjString*)val_as_obj(name_val))->chars);
            if (!throw_runtime_error(msg, GET_CURRENT_LINE())) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        R(a) = val_obj((Object*)def);
        DISPATCH();
    }

    // --- 类型检查 / 转换 ---
    // OP_TYPE_CHECK A B C: R[A] = (R[A] is 类型B[元素C])
    //   需要名字的类型（struct/face/enum）在指令后紧跟 2 字节名字常量索引
