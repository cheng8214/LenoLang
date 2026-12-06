    LABEL(OP_LOAD_NATIVE_MODULE): {
        int a = READ_A();
        int bx = READ_Bx();
        int line = GET_CURRENT_LINE();
        if (unlikely(bx < 0 || bx >= frame->chunk->const_cnt)) {
            if (!throw_runtime_error("模块名常量索引越界", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        Value mv = frame->chunk->constants[bx];
        if (unlikely(!val_is_obj(mv) || val_as_obj(mv)->type != OBJ_STRING)) {
            if (!throw_runtime_error("模块名必须是字符串", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        const char* module_name = ((ObjString*)val_as_obj(mv))->chars;
        if (native_init_module(module_name) != 0) {
            char nmsg[256];
            snprintf(nmsg, sizeof(nmsg), "未知的原生模块: %s", module_name);
            if (!throw_runtime_error(nmsg, line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        R(a) = val_null();
        DISPATCH();
    }
    // OP_MODULE_CALL A B C: R[A] = 模块方法(R[A+1 .. A+C])
    //   B = 常量表中 "模块名\0方法名" 组合串的索引（0/>255 时紧随 EXTRAARG）
    LABEL(OP_MODULE_CALL): {
        // 调用点标识（读操作数**之前**取，保证每个调用点一个稳定值）——
        // 内联缓存的索引用它，见下面 native_find_module_method 那段的说明。
        uint8_t* ip_before = frame->ip;
        int a = READ_A(), b = READ_B();
        int nargs = READ_C();
        int line = GET_CURRENT_LINE();
        int cidx = READ_CONST_IDX(b);
        if (unlikely(cidx < 0 || cidx >= frame->chunk->const_cnt)) {
            if (!throw_runtime_error("模块方法名常量索引越界", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        Value nv = frame->chunk->constants[cidx];
        if (unlikely(!val_is_obj(nv) || val_as_obj(nv)->type != OBJ_STRING)) {
            if (!throw_runtime_error("模块方法名必须是字符串", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        ObjString* combo = (ObjString*)val_as_obj(nv);

        // ★ 内联缓存：按**调用点**缓存 "module\0method" → ModuleMethodMeta*。
        //   此前这里每次调用都直接 native_find_module_method()（哈希 + 两次 strcmp）——
        //   实测 examples/性能测试/函数调用数学计算.leno（5000 万轮 × 3 次模块调用）
        //   因此比栈式慢 **1.68x**（≈22ns/次；同一份样例里纯循环与浮点算术
        //   寄存器式反而更快，差距全集中在这一处）。
        //   字段与初始化（vm.ic_module_cache / IC_MODULE_CACHE_SIZE）早就随移植带过来了
        //   （leno_vm.h 的注释就写着"避免每次调用都做哈希表查找"），
        //   只是本 handler 从没读写过它 —— 一直是个**死字段**；
        //   栈式的 op_module_call.inc 正是靠这份缓存。
        //   安全性：`meta` 指向 native 方法表里**单独分配、永不释放**的 entry，
        //   表扩容只是重新分桶、复用同一批 entry 对象 ⇒ 指针稳定（GC 也不管它）。
        int cache_idx = (int)(((uintptr_t)ip_before >> 2) & (IC_MODULE_CACHE_SIZE - 1));
        InlineModuleCallCacheEntry* cache = &vm.ic_module_cache[cache_idx];
        uint32_t name_hash = combo->hash;   // 合并串的哈希同时覆盖模块名与方法名

        ModuleMethodMeta* meta;
        if (likely(cache->valid && cache->combined_hash == name_hash)) {
            vm.ic_hits++;
            meta = (ModuleMethodMeta*)cache->meta;
        } else {
            vm.ic_misses++;
            // 未命中才解析名字：命中路径连 strlen / strcmp 都省掉
            const char* module_name = combo->chars;
            int mlen = (int)strlen(module_name);
            if (unlikely(mlen + 1 > combo->len)) {
                if (!throw_runtime_error("模块方法名格式错误", line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            const char* method_name = combo->chars + mlen + 1;
            meta = native_find_module_method(module_name, method_name);
            if (unlikely(!meta)) {
                char msg[512];
                snprintf(msg, sizeof(msg), "未找到模块方法: %s.%s", module_name, method_name);
                if (!throw_runtime_error(msg, line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
            cache->valid = 1;
            cache->combined_hash = name_hash;
            cache->meta = (void*)meta;
        }

        // ★ 2026-11-15：**null 实参兜底**（native 侧普遍 `(ObjString*)val_as_obj(args[i])`
        //   无校验盲转 ⇒ null 直接 0xC0000005）。静态通道只拦得住"静态看得出是 null 的"
        //   （null 字面量 / 可空类型）；any / 泛型 / 回调带进来的 null 只能到运行期才现形。
        //   这里报错而不是崩 —— 与「有问题要么报错、要么警告」的口径一致。
        if (unlikely(meta->param_type_count > 0)) {
            int nchk = nargs < MAX_METHOD_PARAMS ? nargs : MAX_METHOD_PARAMS;
            for (int i = 0; i < nchk; i++) {
                TypeKind want = meta->param_types[i];
                if (want == TYPE_ANY || want == TYPE_NULL || want == TYPE_UNKNOWN) continue;
                if (!val_is_null(R(a + 1 + i))) continue;
                // 冷路径：只有真要报错时才拆 "模块名\0方法名"（命中路径不做 strlen ✓）
                char msg[256];
                const char* mn = combo->chars;
                int ml = (int)strlen(mn);
                snprintf(msg, sizeof(msg),
                         "%s.%s 的第 %d 个参数是 null（期望 '%s'）—— native 函数不做 null 校验，"
                         "传 null 会崩；请先判空或给默认值",
                         mn, mn + ml + 1, i + 1, type_kind_to_string(want));
                if (!throw_runtime_error(msg, line)) return -1;
                frame = &vm.frames[vm.frame_cnt - 1];
                DISPATCH();
            }
        }

        // ★ 2026-11-01：参数区改用独立的 ffi_args（永不 realloc ⇒ 回调期间指针不悬空 ✓）
        //   原来用 `vm.stack + base`：native 回调里再调 native 会 push ⇒ realloc ⇒ UAF ✗
        int abase = vm_ffi_begin(&vm, nargs);
        if (unlikely(abase < 0)) {
            runtime_error("FFI 参数区溢出（native 嵌套过深）", line);
            return -1;
        }
        for (int i = 0; i < nargs; i++) vm.ffi_args[abase + i] = R(a + 1 + i);
        Value result = meta->function(nargs, vm.ffi_args + abase);
        vm_ffi_end(&vm, abase);

        // ★ 2026-10-25：**native 可以回调 Leno**（ffi 回调、array.map 的闭包、asyncs…）——
        //   重入期间 vm.frames 可能扩容（`realloc`）⇒ 上面那个 `frame` 指针**悬空**，
        //   而下一行 `R(a) = result` 正是通过它写本地量 ⇒ 写进已释放内存 ⇒ 0xC0000005。
        //   实测现场：LenoWeb 的 HttpClient 用 ffi 写回调，curl 连续回调 ~23 次后帧表
        //   从 cap=8 扩到 16，随后在这里崩（报在调用点，看着像 curl 崩的 ✗）。
        //   这一行是**必须**的：异常路径早就有同样的刷新，成功路径一直没有。
        frame = &vm.frames[vm.frame_cnt - 1];

        if (unlikely(vm.has_exception)) {
            // ★ 统一走 throw_pending_exception（vm_exception.inc）：原生只给裸消息就按调用点
            //   造统一文案；**已经是异常对象**的（如协程经 asyncs.run() 抛回）原样保留
            //   —— 修前这里把它 flatten 成字符串，位置被改写成 asyncs.run() 那一行 ✗
            if (!throw_pending_exception(line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }

        R(a) = result;
        DISPATCH();
    }
    LABEL(OP_GET_MODULE_CONST): DISPATCH();
    // 模块变量 / 函数：以**当前帧所属模块**为上下文，索引到 module->globals[]
    // OP_GET_MODULE_VAR A Bx: R[A] = 模块全局[Bx]
    LABEL(OP_GET_MODULE_VAR): {
        int a = READ_A();
        int bx = READ_Bx();
        int line = GET_CURRENT_LINE();
        ObjModule* module = (ObjModule*)frame->module;
        if (unlikely(!module)) {
            if (!throw_runtime_error("模块变量访问: 不在模块上下文中", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        // ★ 2026-11-15：thread_local var ⇒ 读**本线程**的槽位（不在共享的 module->globals 里）。
        //   ⚠ 这一段必须在下面 `bx >= global_count` 的"未写入 ⇒ null"之前：
        //     thread_local 声明发的是 OP_TLS_DECL、**不写 globals** ⇒ global_count 可能还是 0，
        //     放在后面会把"已初始化的线程局部量"当成未初始化返回 null ✗
        if (unlikely(module->tls_slots && bx >= 0 && bx < module->tls_slot_cap &&
                     module->tls_slots[bx].tls_id >= 0)) {
            // 快路径（已初始化过）：两次下标 + 一次标记位判断，不进出 C 函数；
            // 首次访问 / 数组还没分配 ⇒ 走冷路径按声明初值新建（module.c）
            int tid = module->tls_slots[bx].tls_id;
            if (likely(tid < vm.tls_slot_count && vm.tls_slot_ready[tid])) {
                R(a) = vm.tls_slots[tid];
            } else {
                R(a) = module_tls_get(&vm, module, bx);
            }
            DISPATCH();
        }
        if (unlikely(bx < 0 || bx >= module->global_count)) {
            // 尚未写入过的槽位：视为 null（与全局变量未初始化一致）
            R(a) = val_null();
            DISPATCH();
        }
        R(a) = module->globals[bx];
        DISPATCH();
    }
    // OP_SET_MODULE_VAR A Bx: 模块全局[Bx] = R[A]（必要时扩容，见 DEFINE_MODULE_FUNC）
    LABEL(OP_SET_MODULE_VAR): {
        int a = READ_A();
        int bx = READ_Bx();
        int line = GET_CURRENT_LINE();
        ObjModule* module = (ObjModule*)frame->module;
        if (unlikely(!module)) {
            if (!throw_runtime_error("模块变量设置: 不在模块上下文中", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        // ★ 2026-11-15：thread_local var ⇒ 写**本线程**的槽位。
        //   这条分支让"子线程写模块级 var"不再发生跨堆引用（也就不需要跨堆警告）✓
        if (unlikely(module->tls_slots && bx >= 0 && bx < module->tls_slot_cap &&
                     module->tls_slots[bx].tls_id >= 0)) {
            int tid = module->tls_slots[bx].tls_id;
            if (likely(tid < vm.tls_slot_count)) {
                vm.tls_slots[tid] = R(a);
                vm.tls_slot_ready[tid] = 1;      // 写入即视为已初始化
            } else {
                module_tls_set(&vm, module, bx, R(a));
            }
            DISPATCH();
        }
        if (bx >= module->global_capacity) {
            int new_capacity = module->global_capacity == 0 ? 8 : module->global_capacity * 2;
            while (new_capacity <= bx) new_capacity *= 2;
            Value* new_globals = (Value*)realloc(module->globals, sizeof(Value) * (size_t)new_capacity);
            if (unlikely(!new_globals)) {
                runtime_error("模块变量设置: 内存分配失败", line);
                return -1;
            }
            for (int i = module->global_capacity; i < new_capacity; i++) {
                new_globals[i] = val_null();
            }
            module->globals = new_globals;
            module->global_capacity = new_capacity;
        }
        // ★ 2026-12-07：跨堆写入先**晋升**（深拷贝到堆外 frozen 共享区）再写槽 ——
        //   编译后的 `m.g = ...` 走这里 ⇒ 必须接（见 module.c 的 module_prepare_var_write）。
        //   这样线程退出/GC 之后槽里的值仍然有效，而不是只打一条 GUI 里看不见的警告。
        Value to_store = R(a);
        if (unlikely(!module_prepare_var_write(module, bx, R(a), &to_store))) {
            // frozen 预检/深拷贝失败（含环 / 子线程 struct 定义…）⇒ 按原生异常统一派发
            if (!throw_pending_exception(line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        module->globals[bx] = to_store;
        if (bx >= module->global_count) module->global_count = bx + 1;
        gc_write_barrier((Object*)module, to_store);
        // ★ 2026-10-24（round5 N1 的 P0）：这个槽位是**导出的模块变量** ⇒ 顺手同步进 exports。
        //   背景：跨模块读 `m.x` 走 exports 字典，模块内部读写走 globals ⇒ 两份存储，
        //   exports 那份是**初始化时的快照** ⇒ `c.bump()` 之后外部仍读到旧值 ✗
        //   现在写 globals 的同时刷新 exports（反查表在建模块时按 export_mappings 建好 ✓）。
        //   代价：写模块变量多一次指针判空 + （仅导出变量）一次字典写；
        //   读路径**零改动**（跨模块读本来就查 exports，那里现在是新值）。
        //   ⚠ 只放在 OP_SET_MODULE_VAR（**别**放进 OP_DEFINE_MODULE_FUNC）：两者尾部代码
        //     一模一样，复制粘贴极易放错位置（我第一次就放错了 —— 函数定义处同步函数槽，
        //     真正的变量写反而没同步，表现为"改了没生效"✗）。
        if (module->slot_export_names && bx < module->slot_export_cap) {
            ObjString* export_key = module->slot_export_names[bx];
            if (export_key) {
                dict_set(module->exports, val_obj((Object*)export_key), module->globals[bx]);
            }
        }
        DISPATCH();
    }
    // OP_TLS_DECL A Bx: `thread_local var` 声明（模块顶层、每个线程各认一次默认值）
    //   A = 初值寄存器，Bx = 模块槽号。
    //   做三件事：① 把该槽登记成 thread_local 并分配**进程内唯一**的 TLS 槽位号；
    //   ② 记下"别的线程首次访问时按什么建默认值"（标量/字符串复制，Array/Dict 各建空容器）；
    //   ③ 写入**本线程**的槽（= 声明处算出来的初值）。
    //   ⚠ 不写 module->globals —— 那正是"全线程共享同一份槽"的来源。
    LABEL(OP_TLS_DECL): {
        int a = READ_A();
        int bx = READ_Bx();
        int line = GET_CURRENT_LINE();
        ObjModule* module = (ObjModule*)frame->module;
        if (unlikely(!module)) {
            if (!throw_runtime_error("thread_local var 声明: 不在模块上下文中", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        if (unlikely(module_tls_declare(module, bx, R(a)) < 0)) {
            runtime_error("thread_local var 槽位登记失败（内存不足）", line);
            return -1;
        }
        DISPATCH();
    }
    // OP_GET_MODULE_FUNC A Bx: 同 GET_MODULE_VAR（模块函数与变量共用 globals 槽）
    LABEL(OP_GET_MODULE_FUNC): {
        int a = READ_A();
        int bx = READ_Bx();
        int line = GET_CURRENT_LINE();
        ObjModule* module = (ObjModule*)frame->module;
        if (unlikely(!module)) {
            if (!throw_runtime_error("模块函数访问: 不在模块上下文中", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        if (unlikely(bx < 0 || bx >= module->global_count)) {
            if (!throw_runtime_error("模块函数索引越界", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        R(a) = module->globals[bx];
        DISPATCH();
    }
    // OP_DEFINE_MODULE_FUNC A Bx: 模块全局[Bx] = R[A]（必要时扩容）
    LABEL(OP_DEFINE_MODULE_FUNC): {
        int a = READ_A();
        int bx = READ_Bx();
        int line = GET_CURRENT_LINE();
        ObjModule* module = (ObjModule*)frame->module;
        if (unlikely(!module)) {
            if (!throw_runtime_error("模块函数定义: 不在模块上下文中", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }
        if (bx >= module->global_capacity) {
            int new_capacity = module->global_capacity == 0 ? 8 : module->global_capacity * 2;
            while (new_capacity <= bx) new_capacity *= 2;
            Value* new_globals = (Value*)realloc(module->globals, sizeof(Value) * (size_t)new_capacity);
            if (unlikely(!new_globals)) {
                runtime_error("模块函数定义: 内存分配失败", line);
                return -1;
            }
            for (int i = module->global_capacity; i < new_capacity; i++) {
                new_globals[i] = val_null();
            }
            module->globals = new_globals;
            module->global_capacity = new_capacity;
        }
        module->globals[bx] = R(a);
        if (bx >= module->global_count) module->global_count = bx + 1;
        gc_write_barrier((Object*)module, R(a));
        DISPATCH();
    }
    // OP_LOCK_REF A: R[A] 指向的对象标成**只读**（const 深保护的运行期那一半，2026-10-24）
    //   背景：const 的编译期检查只认得"变量符号" ⇒ `const A = [1,2]; tryMut(A)` 里函数内的
    //   形参不是 const，照样改得动（round8 N14 的唯一缺口）。现在 const 声明处给对象打标，
    //   所有 mutator（数组/字典的实例方法、OP_INDEX_SET / OP_SET_FIELD）都查这一位 ⇒
    //   别名路径也拦得住 ✓
    //   ⚠ 只标**可变对象**（数组/字典/struct 实例）；字符串/数字/函数等本身就不可变，
    //     不必打标（打了也无害，但少一次判型）。
    LABEL(OP_LOCK_REF): {
        int a = READ_A();
        // 递归深度上限：const 标记只在声明处跑一次，代价可忽略；上限只为防病态嵌套/环。
        // 环的常规防护是"已标过就停"（同一个对象第二次进来第一件事就 return ✓）。
        lock_value_deep(R(a), 4);
        DISPATCH();
    }
    // OP_INIT_LENOMODULE A: 若 R[A] 是未初始化的 .leno 模块，执行其 init_chunk
    //   执行完毕 R[A] 仍是模块对象（供别名变量持有）
    LABEL(OP_INIT_LENOMODULE): {
        int a = READ_A();
        int line = GET_CURRENT_LINE();
        Value module_val = R(a);

        if (unlikely(!val_is_obj(module_val) || val_as_obj(module_val)->type != OBJ_MODULE)) {
            if (!throw_runtime_error("模块初始化: 目标不是模块对象", line)) return -1;
            frame = &vm.frames[vm.frame_cnt - 1];
            DISPATCH();
        }

        ObjModule* module = (ObjModule*)val_as_obj(module_val);

        if (!module->initialized) {
            module->initialized = 1;

            // 模块依赖的原生模块
            if (module->native_imports && module->native_import_count > 0) {
                for (int i = 0; i < module->native_import_count; i++) {
                    if (native_init_module(module->native_imports[i]) != 0) {
                        char nmsg[256];
                        snprintf(nmsg, sizeof(nmsg), "未知的原生模块: %s", module->native_imports[i]);
                        if (!throw_runtime_error(nmsg, line)) return -1;
                        frame = &vm.frames[vm.frame_cnt - 1];
                        DISPATCH();
                    }
                }
            }

            if (module->init_chunk) {
                int saved_sp = vm.sp;
                ModuleFrame* mod_frame = module_frame_new(module);
                module_frame_enter(mod_frame);
                int result = vm_run_chunk(module->init_chunk);
                module_frame_exit();
                free(mod_frame);   // frame 壳已退出，必须释放（此前每模块漏一份）
                vm_stack_drop(&vm, saved_sp);
                // 递归执行后 vm.frames 可能已 realloc，frame 必须重新取
                frame = &vm.frames[vm.frame_cnt - 1];
                if (result < 0) return -1;
            }

            // 导出映射：把模块内全局变量/类型补进 exports
            if (module->export_mappings && module->export_mapping_count > 0) {
                for (int i = 0; i < module->export_mapping_count; i++) {
                    ExportGlobalMapping* mapping = &module->export_mappings[i];
                    ObjString* key = str_copy(mapping->name, (int)strlen(mapping->name));
                    Value current_val = dict_get(module->exports, val_obj((Object*)key));
                    if (val_is_null(current_val)) {
                        if (mapping->global_index >= 0 && mapping->global_index < module->global_count) {
                            Value actual_val = module->globals[mapping->global_index];
                            if (!val_is_null(actual_val)) {
                                dict_set(module->exports, val_obj((Object*)key), actual_val);
                            }
                        } else if (mapping->global_index == -2) {
                            ObjStructDef* def = struct_def_find(mapping->name);
                            if (def) {
                                dict_set(module->exports, val_obj((Object*)key), val_obj((Object*)def));
                            }
                        }
                    }
                }
            }

            // ★ 2026-10-24：建 **槽位 → 导出名** 反查表（供 OP_SET_MODULE_VAR 同步 exports）。
            //   由 export_mappings 反建一次：长度取 global_capacity（槽号就是下标），
            //   只有 global_index >= 0 的条目才是真正的全局槽（-2 是 struct 定义，跳过 ✓）。
            //   ⚠ 必须在上面的"初值拷贝"和 init_chunk **之后**建：init 期间写变量时表还没建，
            //     但那些值已经被上面的拷贝带进 exports 了 ⇒ 不会漏 ✓
            if (module->export_mappings && module->export_mapping_count > 0 &&
                !module->slot_export_names) {
                int cap = module->global_capacity > 0 ? module->global_capacity : module->global_count;
                if (cap > 0) {
                    ObjString** names = (ObjString**)calloc((size_t)cap, sizeof(ObjString*));
                    if (names) {
                        for (int i = 0; i < module->export_mapping_count; i++) {
                            int gi = module->export_mappings[i].global_index;
                            const char* nm = module->export_mappings[i].name;
                            if (gi < 0 || gi >= cap || !nm) continue;
                            names[gi] = str_copy(nm, (int)strlen(nm));
                        }
                        module->slot_export_names = names;
                        module->slot_export_cap = cap;
                    }
                }
            }

            // use 再导出的类型
            if (module->use_reexport_names && module->use_reexport_count > 0) {
                for (int i = 0; i < module->use_reexport_count; i++) {
                    const char* name = module->use_reexport_names[i];
                    TypeKind kind = (TypeKind)module->use_reexport_kinds[i];
                    ObjString* key = str_copy(name, (int)strlen(name));
                    Value current_val = dict_get(module->exports, val_obj((Object*)key));
                    if (val_is_null(current_val)) {
                        if (kind == TYPE_ENUM) {
                            ObjEnumDef* def = enum_def_find(name);
                            if (def) dict_set(module->exports, val_obj((Object*)key), val_obj((Object*)def));
                        } else if (kind == TYPE_STRUCT) {
                            ObjStructDef* def = struct_def_find(name);
                            if (def) dict_set(module->exports, val_obj((Object*)key), val_obj((Object*)def));
                        }
                    }
                }
            }
        }

        R(a) = module_val;
        DISPATCH();
    }

    // --- struct ---
    // OP_STRUCT_DEF A Bx: Bx = 结构体名常量索引；其余元数据紧随指令（布局与栈式一致）：
    //   field_count(1) method_count(1)
    //   impl_count(1) + impl_name_idx(2)×n
    //   type_param_count(1) + param_name_idx(2)×n
    //   每个字段: name_idx(2) type(1) nullable(1)
    //             [type==STRUCT: has_name(1) [name_idx(2)]]
    //             [type==PTR_GENERIC: elem_type(1)]
    //             has_default(1) [default_idx(2)]
    //   每个方法: method_name_idx(2) func_idx(2)
    //   ctor_dtor_flags(1) [ctor_index(1)] [dtor_index(1)]
    //   const_count(1) + (cname_idx(2) cval_idx(2))×n
    //   has_enum_sig(1) [sig_idx(2)]   ← ★ 2026-11-10（P4 enum 载荷）：带载荷 enum 的
    //                                    成员/参数名签名（读取见 11_struct_face_enum.inc）
