#include "../../include/native.h"
#include "../../include/leno_value.h"
#include "../../include/platform_thread.h"
#include "../../include/platform.h"
#include "../../include/leno_vm.h"     // VM 结构体（threads.local_* 用 vm->thread_local_store，TH5）
#include <string.h>

extern ObjThread* thread_new_with_args(ObjClosure* closure, Value* call_args, int call_arg_count);
// ★ 2026-11-26（线程池）：池任务没有自己的 OS 线程，由常驻 worker 代跑（见 object_thread.c 末尾）
extern ObjThread* thread_new_pool_task(ObjClosure* closure, Value* call_args, int call_arg_count);
extern int pool_submit(ObjThread* task, ObjClosure* closure);
extern int pool_size(void);
extern int pool_set_size(int n);   // 1=生效 / 0=池已启动 / -1=越界（都不静默）
extern int pool_worker_count(void);
extern int pool_ready(void);
extern Value thread_join(ObjThread* thread);
// 收结果但**不抛异常**（批量接口要在排空整批之后再统一抛第一个错误）
extern int thread_reap_quiet(ObjThread* thread, Value* out, char* err, int err_cap);
extern int thread_join_for(ObjThread* thread, int timeout_ms);   // TH9：带超时的等待
extern ThreadState thread_get_state(ObjThread* thread);
extern ObjChannel* channel_new(int capacity);
extern void channel_close(ObjChannel* channel);
extern int channel_send(ObjChannel* channel, Value value);
extern Value channel_receive(ObjChannel* channel);
extern int channel_try_send(ObjChannel* channel, Value value);
extern Value channel_try_receive(ObjChannel* channel);
extern int channel_try_take(ObjChannel* channel, Value* out);   // TH13：非阻塞取（能区分"空"与"null 值"）
extern int channel_send_for(ObjChannel* channel, Value value, int timeout_ms);  // TH13：带超时的发送

// 外部声明：线程方法注册函数
extern void thread_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);
extern void channel_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);
// 外部声明：创建原生函数对象的辅助函数
extern ObjNative* make_native(NativeFn fn, int arity, const char* name);
// 外部声明：初始化方法表
extern void thread_init_methods(void);
extern void channel_init_methods(void);

// ==================== Thread 实例方法 ====================

static Value thread_method_join(int argc, Value* args) {
    (void)argc;
    ObjThread* thread = (ObjThread*)val_as_obj(args[0]);
    return thread_join(thread);
}

// t.join_for(timeout_ms) -> bool（TH9）
//   true  = 线程已结束（已收尾，之后 join() 仍能拿到返回值）
//   false = 超时（线程还在跑，状态未动）
//   负数 = 无限等（等价于 join()，但只给 bool）
static Value thread_method_join_for(int argc, Value* args) {
    (void)argc;
    ObjThread* thread = (ObjThread*)val_as_obj(args[0]);
    int timeout_ms = 0;
    if (val_is_int(args[1])) {
        timeout_ms = (int)val_as_num(args[1]);
    } else {
        native_throw_error("Thread.join_for() 需要一个整数毫秒参数");
        return val_null();
    }
    return val_bool(thread_join_for(thread, timeout_ms) != 0);
}

// t.error() -> string（TH11，2026-10-20）：取线程的错误信息
//   为什么需要：fire-and-forget 的线程（没人 join）出错时，错误只存在 thread_obj->error_msg 里
//   ⇒ 没有 join 就永远看不到（表现为"任务静默没结果"✗）。有了它就能先 error() 再决定是否 join。
//   没有错误 ⇒ 空串（不是 null，省掉调用方判空）
static Value thread_method_error(int argc, Value* args) {
    (void)argc;
    ObjThread* thread = (ObjThread*)val_as_obj(args[0]);
    Value out = val_null();
    platform_mutex_lock(&thread->mutex);
    const char* msg = thread->error_msg;
    if (msg && msg[0] != '\0') {
        ObjString* s = str_copy(msg, (int)strlen(msg));
        if (s) out = val_obj((Object*)s);
    } else {
        ObjString* s = str_copy("", 0);
        if (s) out = val_obj((Object*)s);
    }
    platform_mutex_unlock(&thread->mutex);
    return out;
}

// threads.select(Array[Channel], timeout_ms) -> Dict|null（TH13，2026-10-20）
//   多路等待：返回**第一个有数据的通道** `{index, value}`；超时/没有 ⇒ null
//   timeout_ms：0（默认）= 只查一次；< 0 = 无限等；> 0 = 最多等这么多毫秒
//   实现是**轮询**（1ms 粒度）：平台上没有"等待多个 channel"的现成原语，要做得靠
//   给每个 channel 登记等待者 + send 时唤醒，改动面大。轮询 1ms 对绝大多数场景够用，
//   且完全不改现有 Channel 结构（零风险）。
//   ⚠ 多个消费者同时 select 同一组通道时，选中的值可能被抢走（那一条会取不到）⇒
//     本函数已经把值**取走**一并返回，所以正常用法（一组消费者各拿一个）不会丢。
static Value threads_select(int argc, Value* args) {
    if (argc < 1 || !val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_ARRAY) {
        native_throw_error("threads.select() 需要一个 Channel 数组");
        return val_null();
    }
    ObjArray* chs = (ObjArray*)val_as_obj(args[0]);
    int timeout_ms = 0;
    if (argc >= 2 && val_is_int(args[1])) timeout_ms = (int)val_as_num(args[1]);
    if (chs->count <= 0) return val_null();

    int waited = 0;
    while (true) {
        for (int i = 0; i < chs->count; i++) {
            Value chv = chs->elements[i];
            if (!val_is_obj(chv) || val_as_obj(chv)->type != OBJ_CHANNEL) continue;
            Value got = val_null();
            if (channel_try_take((ObjChannel*)val_as_obj(chv), &got) == 1) {
                ObjDict* d = dict_new(4);
                if (!d) return val_null();
                ObjString* k1 = str_copy("index", 5);
                ObjString* k2 = str_copy("value", 5);
                if (k1) dict_set(d, val_obj((Object*)k1), val_int(i));
                if (k2) dict_set(d, val_obj((Object*)k2), got);
                return val_obj((Object*)d);
            }
        }
        if (timeout_ms == 0) return val_null();                 // 只查一次
        if (timeout_ms > 0 && waited >= timeout_ms) return val_null();
        platform_sleep_ms(1);
        waited += 1;
    }
}

// threads.current_id() -> int（TH11）：当前 OS 线程 id（诊断用：日志里分清是哪个 worker）
//   ⚠ 只在诊断/日志里用，**不要**拿它做业务判断（id 会被 OS 复用）
static Value threads_current_id(int argc, Value* args) {
    (void)argc;
    (void)args;
    // ⚠ 用 val_int_safe：pthread_t 在 glibc 是 TCB 地址，LA57（5 级页表）下用户地址
    //   可到 2^56（>2^47）⇒ `val_int` 会按低 48 位掩码截断成错的值；val_int_safe 升 bigint ✓
    return val_int_safe((int64_t)(uintptr_t)platform_thread_self());
}

static Value thread_method_state(int argc, Value* args) {
    (void)argc;
    ObjThread* thread = (ObjThread*)val_as_obj(args[0]);
    ThreadState state = thread_get_state(thread);
    const char* state_str;
    switch (state) {
        case THREAD_RUNNING: state_str = "running"; break;
        case THREAD_DONE:    state_str = "done";    break;
        case THREAD_ERROR:   state_str = "error";   break;
        default:             state_str = "unknown"; break;
    }
    return val_obj((Object*)str_copy(state_str, (int)strlen(state_str)));
}

// ==================== Channel 实例方法 ====================

static Value channel_method_send(int argc, Value* args) {
    (void)argc;
    ObjChannel* channel = (ObjChannel*)val_as_obj(args[0]);
    Value value = args[1];
    int result = channel_send(channel, value);
    // -3 = 克隆被拒（cstruct / Ptr / 闭包…）：异常已由 channel_clone_reject 登记，
    //   **不能**再覆盖成"通道已关闭"（那会把真因彻底盖掉）
    if (result == -3) return val_null();
    if (result != 0) {
        native_throw_error("不能向**已关闭**的通道 send —— 接收方仍可取走缓冲区里剩下的数据，但新数据一律拒绝（这是有意的：close 之后再发就是逻辑错误）");
        return val_null();
    }
    return val_null();
}

static Value channel_method_receive(int argc, Value* args) {
    (void)argc;
    ObjChannel* channel = (ObjChannel*)val_as_obj(args[0]);
    return channel_receive(channel);
}

static Value channel_method_close(int argc, Value* args) {
    (void)argc;
    ObjChannel* channel = (ObjChannel*)val_as_obj(args[0]);
    channel_close(channel);
    return val_null();
}

// ch.send_for(value, timeout_ms) -> bool（TH13，2026-10-20）
//   true = 已发送；false = 超时没发出去（通道满）或通道已关闭
//   ⚠ 与 send 的区别只有"满了会放弃"，其余语义相同（跨线程深拷贝）
static Value channel_method_send_for(int argc, Value* args) {
    (void)argc;
    ObjChannel* channel = (ObjChannel*)val_as_obj(args[0]);
    Value value = args[1];
    if (!val_is_int(args[2])) {
        native_throw_error("Channel.send_for() 的第二个参数是毫秒整数");
        return val_null();
    }
    int timeout_ms = (int)val_as_num(args[2]);
    int r = channel_send_for(channel, value, timeout_ms);
    if (r == -3) return val_bool(false);      // 克隆被拒：异常已登记，返回 false 且不覆盖文案
    return val_bool(r == 0);
}

static Value channel_method_try_send(int argc, Value* args) {
    (void)argc;
    ObjChannel* channel = (ObjChannel*)val_as_obj(args[0]);
    Value value = args[1];
    int result = channel_try_send(channel, value);
    if (result == -3) return val_bool(false);   // 克隆被拒：异常已登记
    return val_bool(result == 0);
}

static Value channel_method_try_receive(int argc, Value* args) {
    (void)argc;
    ObjChannel* channel = (ObjChannel*)val_as_obj(args[0]);
    return channel_try_receive(channel);
}

// threads.select_channels(channels[, timeoutMs]) -> [index, value]|null  ★ 2027-01-01
//   多通道等待：哪个通道先有数据就返回 [该通道下标, 值]；超时返回 null。
//   timeoutMs <= 0 / 未传 = 无限等待。轮询实现（1ms 步进）：通道本身没有跨通道的
//   等待原语，先给"能用"的版本；等待大量通道时优先把数据面收敛到更少的通道。
//   ⚠ 通道里传来的 null 值会被当成"还没数据"跳过（try_receive 用 null 表示空）
static Value threads_select_channels(int argc, Value* args) {
    if (argc < 1 || !val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_ARRAY) {
        native_throw_error("threads.select_channels(channels[, timeoutMs])：第 1 个参数需要 Array[Channel]");
        return val_null();
    }
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);
    if (arr->count == 0) {
        native_throw_error("threads.select_channels：通道列表不能为空");
        return val_null();
    }
    for (int i = 0; i < arr->count; i++) {
        if (!val_is_obj(arr->elements[i]) || val_as_obj(arr->elements[i])->type != OBJ_CHANNEL) {
            native_throw_error("threads.select_channels：通道列表里混入了非 Channel 项");
            return val_null();
        }
    }
    int timeout_ms = (argc >= 2 && val_is_int(args[1])) ? (int)val_as_int(args[1]) : 0;
    uint64_t deadline = timeout_ms > 0 ? platform_current_time_ms() + (uint64_t)timeout_ms : 0;
    for (;;) {
        for (int i = 0; i < arr->count; i++) {
            ObjChannel* ch = (ObjChannel*)val_as_obj(arr->elements[i]);
            Value v = channel_try_receive(ch);
            if (!val_is_null(v)) {
                ObjArray* out = (ObjArray*)gc_alloc(sizeof(ObjArray), OBJ_ARRAY);
                if (!out) return val_null();
                out->count = 2;
                out->capacity = 2;
                out->elements = (Value*)malloc(sizeof(Value) * 2);
                if (!out->elements) return val_null();
                out->elements[0] = val_int(i);
                out->elements[1] = v;
                gc_write_barrier((Object*)out, v);
                return val_obj((Object*)out);
            }
        }
        if (timeout_ms > 0 && platform_current_time_ms() >= deadline) {
            return val_null();
        }
        platform_sleep_ms(1);
    }
}

static Value channel_method_is_closed(int argc, Value* args) {
    (void)argc;
    ObjChannel* channel = (ObjChannel*)val_as_obj(args[0]);
    platform_mutex_lock(&channel->mutex);
    int closed = channel->closed;
    platform_mutex_unlock(&channel->mutex);
    return val_bool(closed);
}

static Value channel_method_len(int argc, Value* args) {
    (void)argc;
    ObjChannel* channel = (ObjChannel*)val_as_obj(args[0]);
    platform_mutex_lock(&channel->mutex);
    int count = channel->count;
    platform_mutex_unlock(&channel->mutex);
    return val_num(count);
}

// ==================== 入口校验（start / parallel_for / map 共用 —— 单一实现）====================
//
// ★ 两条判据（都在**主线程**把话说清楚，别让用户从 join() 的垃圾文案里猜）：
//   ① 所属模块必须**已初始化**（TH2，2026-10-12）：
//      模块函数现在可以直接作线程入口 ✓（根因只是协程首帧漏设 `frame->module`，
//      见 `LenoDocsSrc/site/线程并发能力修复追踪.html` 的 TH2）。模块对象由 `loaded_modules` **进程级缓存**共享，
//      init_chunk 主线程已跑过 ⇒ globals / 函数槽都在 ✓。**唯一例外**是模块此刻还没初始化
//      （不在入口脚本的 import 链上）⇒ globals 全空、进去只会拿到一堆 null、报错毫无线索 ✗
//      ⇒ 这里明确拦住（正常流程下不可能发生 ✓）。
//   ② 实参个数必须**恰好**等于形参个数（B13，2026-10-07）：
//      此前少传实参的症状是 `join()` 抛「非字符串异常…常见于进入函数体之前就失败」
//      —— 把人往"模块没加载"上引 ✗。
//      ⚠ 判据用**严格相等**：Leno 的默认参数是**调用点**补齐的（codegen 的 fill_default_args），
//        而线程入口由 VM 直接调用 ⇒ 默认值不会被补，少传就是真错位 ✓。
//
// 返回 0 = 通过；返回 -1 = 已报错（调用方直接 `return val_null()`）
static int threads_check_entry(ObjClosure* closure, int got_args, const char* who) {
    if (!closure || !closure->function) {
        char msg[128];
        snprintf(msg, sizeof(msg), "%s: 入口不是函数", who);
        native_throw_error(msg);
        return -1;
    }

    if (closure->function->module) {
        ObjModule* mod = (ObjModule*)closure->function->module;
        if (!mod->initialized) {
            char msg[512];
            snprintf(msg, sizeof(msg),
                "%s: 入口函数 '%s' 所属的模块 '%s' 尚未初始化 ✗ —— "
                "模块的 init_chunk 还没跑过（globals 是空的）⇒ 进去只会拿到 null。"
                "常见原因：该模块没有出现在入口脚本的 import 链上（或用了非常规的加载方式）。"
                "解决办法：在入口脚本里 `import` 该模块（正常用法）✓",
                who,
                closure->function->name ? closure->function->name : "?",
                mod->name ? mod->name : "?");
            native_throw_error(msg);
            return -1;
        }
    }

    int want = closure->function->arity;
    // ★ 2026-11-08：允许**少传**（用 null 占位，函数体里的默认值逻辑会把 null 换成默认值）。
    //   原来要求 got_args == want 严格相等，而普通调用 `f(a)` 对 `f(a, b = "x")` 是合法的
    //   ⇒ 同一个函数 `threads.start(f, a)` 却报「默认参数不会被补齐」，两处行为不一致 ✗
    //   实测踩坑：Aria 的 `ver.download_update(base, url, size, ch, targetOverride = "")`
    //   在定时器里调用正常，改走线程就必须显式传第 5 个 ""（否则报错）。
    //   多传仍然报错（与普通调用一致）✓
    if (got_args != want) {
        // ★ 2026-11-08：错误信息升级 —— 说清「为什么」和「怎么改」，而不只是报个数。
        //   不能说"补 null 就行"：Leno 的默认参数是**调用点**展开的，VM 直接调用绕过了那层，
        //   传 null 只是让参数变 null（实测），所以必须显式传全。
        char msg[512];
        if (got_args < want) {
            // ⚠ 文案里必须保留「期望 N 个参数」这个说法：assert/test_threads_start_args.leno
            //   用 strings.has(msg, "期望 2 个参数") 做断言，改措辞会把它打破 ✓
            snprintf(msg, sizeof(msg),
                "%s: 入口函数期望 %d 个参数，实际传了 %d 个（少 %d 个）—— "
                "线程入口由 VM 直接调用，**默认参数不会自动补齐**"
                "（默认值由编译器在普通调用点展开）。"
                "请把缺的 %d 个显式写上（不想传给默认值，就把默认值抄过来）✓",
                who, want, got_args, want - got_args, want - got_args);
        } else {
            snprintf(msg, sizeof(msg),
                "%s: 入口函数期望 %d 个参数，实际传了 %d 个（多 %d 个）",
                who, want, got_args, got_args - want);
        }
        native_throw_error(msg);
        return -1;
    }

    return 0;
}

// ==================== 模块静态方法 ====================

static Value threads_start(int argc, Value* args) {
    if (argc < 1 || !val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_CLOSURE) {
        native_throw_error("threads.start() 的第 1 个实参必须是函数（要传参数就写在后面：threads.start(worker, 1, 2)）");
        return val_null();
    }

    ObjClosure* closure = (ObjClosure*)val_as_obj(args[0]);

    if (threads_check_entry(closure, argc - 1, "threads.start()") != 0) {
        return val_null();
    }

    // ★ 2026-11-08：不足 arity 时用 null 补齐（函数体里的默认值逻辑会把 null 换成默认值）。
    //   原来按 argc-1 原样传，少传就直接被 threads_check_entry 拦掉了 ✗
    // ⚠ 不能用 null 补默认参数：Leno 的默认参数是**调用点**展开的（编译器把缺省值填进实参），
    //   VM 直接调用绕过了那一层 ⇒ 传 null 进去拿到的就是 null，比报错更危险（静默）✗
    //   实测：`func w(int i, string tag = "DEF")`，普通调用 `w(1)` 得 tag="DEF"，
    //         `threads.start(w, 1)` 若补 null 则得 tag=null。
    //   ⇒ 保持严格 arity，只在错误信息里说清楚怎么改 ✓
    Value* call_args = NULL;
    int call_arg_count = argc - 1;
    if (call_arg_count > 0) {
        call_args = (Value*)malloc((size_t)call_arg_count * sizeof(Value));
        if (call_args) {
            memcpy(call_args, &args[1], (size_t)call_arg_count * sizeof(Value));
        } else {
            call_arg_count = 0;      // 分配失败就别把野指针传下去
        }
    }

    ObjThread* thread = thread_new_with_args(closure, call_args, call_arg_count);
    if (call_args) free(call_args);
    if (!thread) {
        // 参数克隆失败（循环引用 / 不可跨线程类型）时 clone 已登记**具体**异常
        //   ⇒ 别用"资源不足"把它盖掉（2026-12-05 压测）
        extern THREAD_LOCAL VM* current_exec_vm;
        extern VM vm;
        VM* tvm = current_exec_vm ? current_exec_vm : &vm;
        if (!tvm->has_exception) {
            native_throw_error("创建线程失败（系统资源或内存不足）");
        }
        return val_null();
    }

    return val_obj((Object*)thread);
}

static Value threads_channel(int argc, Value* args) {
    int capacity = 0;

    if (argc > 0 && val_is_int(args[0])) {
        capacity = (int)val_as_num(args[0]);
        if (capacity < 0) capacity = 0;
    }

    ObjChannel* channel = channel_new(capacity);
    if (!channel) {
        native_throw_error("创建通道失败（容量非法，或内存不足）");
        return val_null();
    }

    return val_obj((Object*)channel);
}

// ★ 2026-11-26（线程池）：`threads.pool_size()` / `threads.set_pool_size(n)`
static Value threads_pool_size(int argc, Value* args) {
    (void)argc; (void)args;
    return val_int(pool_size());
}

static Value threads_set_pool_size(int argc, Value* args) {
    if (argc < 1 || !val_is_int(args[0])) {
        native_throw_error("threads.set_pool_size(n) 需要一个整数（1~64）");
        return val_null();
    }
    int n = (int)val_as_num(args[0]);
    int rc = pool_set_size(n);
    if (rc == -1) {
        native_throw_error("threads.set_pool_size(n)：n 必须在 1~64 之间");
        return val_null();
    }
    if (rc == 0) {
        // ★ 2026-11-26：此前是**静默忽略**（调用方以为改了，其实没改）
        native_throw_error("threads.set_pool_size(n)：线程池已经启动，大小不能再改 —— "
                           "请在**第一次** parallel_for / map 之前调用（可用 pool_size() 查当前值）");
        return val_null();
    }
    return val_null();
}

static Value threads_sleep(int argc, Value* args) {
    if (argc < 1 || !val_is_int(args[0])) {
        native_throw_error("threads.sleep() 需要一个整数毫秒参数");
        return val_null();
    }
    int ms = (int)val_as_num(args[0]);
    if (ms < 0) ms = 0;
    platform_sleep_ms((uint64_t)ms);
    return val_null();
}

// ==================== 并行原语（TH3，2026-10-12）====================
//
// 设计取向：**不加新对象类型、不加新关键字**（语言对"新特性"的一贯取向是够用就行 ✓）
//   ⇒ "凑齐 N 个线程"用 `join_all(Array[Thread])`、"分 N 份并行"用 `parallel_for(n, f)`、
//     "并行 map"用 `map(arr, f)` —— 三个普通模块函数，零类型系统改动。
// 见 `LenoDocsSrc/site/线程并发能力修复追踪.html` 的 TH3 ✓

// 等一组线程结束（“WaitGroup”的等价物）—— `Array[Thread]`，返回真正 joined 的个数（int）
//   ⚠ 某个线程出错时：`thread_join` 会登记异常但**不跳转** ⇒ 这里把**剩下的也等完**再让异常浮出来
//     （不然会留下没人 join 的活线程 ✓）
static Value threads_join_all(int argc, Value* args) {
    if (argc < 1 || !val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_ARRAY) {
        native_throw_error("threads.join_all() 需要一个 Array[Thread] 参数");
        return val_null();
    }
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);
    int joined = 0;
    for (int i = 0; i < arr->count; i++) {
        Value v = arr->elements[i];
        if (val_is_obj(v) && val_as_obj(v)->type == OBJ_THREAD) {
            thread_join((ObjThread*)val_as_obj(v));
            joined++;
        }
    }
    return val_int(joined);
}

// 分 n 份并行：`f(int index)` 在 n 个线程上各跑一次（index = 0..n-1），等全部结束。
//   返回值 = **真正起来的线程数**（int；创建失败时可能小于 n）。
//   ⚠ 并行度要自己控（`n` 不是"自动按核数"）—— 与 `parallelFor` 的语义一致：说几份就几份。
static Value threads_parallel_for(int argc, Value* args) {
    if (argc < 2 || !val_is_int(args[0]) ||
        !val_is_obj(args[1]) || val_as_obj(args[1])->type != OBJ_CLOSURE) {
        native_throw_error("threads.parallel_for(n, f) 需要 (int, 函数) 两个参数");
        return val_null();
    }

    int n = (int)val_as_num(args[0]);
    ObjClosure* closure = (ObjClosure*)val_as_obj(args[1]);

    // 回调形态：f(index) —— 一个参数
    if (threads_check_entry(closure, 1, "threads.parallel_for()") != 0) {
        return val_null();
    }
    if (n <= 0) return val_int(0);

    ObjThread** threads = (ObjThread**)malloc(sizeof(ObjThread*) * (size_t)n);
    if (!threads) {
        native_throw_error("threads.parallel_for(): 内存不足");
        return val_null();
    }

    int started = 0;
    for (int i = 0; i < n; i++) {
        Value idx = val_int(i);
        // ★ 2026-11-26（线程池）：优先走池（线程数 = 池大小，不再是 n）；
        //   池起不来（比如系统资源不足）才回退到"一任务一线程"的老路径。
        ObjThread* t = NULL;
        if (pool_ready()) {
            ObjThread* pt = thread_new_pool_task(closure, &idx, 1);
            if (pt && pool_submit(pt, closure)) t = pt;
        }
        if (!t) t = thread_new_with_args(closure, &idx, 1);   // 池不可用 ⇒ 老路径
        if (!t) break;                  // 起不来就停手，把已起的等完
        threads[started++] = t;
    }
    // ★ 2026-11-26（线程池）：同 map —— 整批排空后再抛第一个错误（否则 worker 会卡住）
    char first_err[256];
    first_err[0] = '\0';
    int failed = 0;
    for (int i = 0; i < started; i++) {
        char e[256];
        if (thread_reap_quiet(threads[i], NULL, e, (int)sizeof(e))) {
            if (!failed) { failed = 1; snprintf(first_err, sizeof(first_err), "%s", e); }
        }
    }
    free(threads);
    if (failed) {
        native_throw_error(first_err);
        return val_null();
    }
    return val_int(started);
}

// 并行 map：`f(item, index)` 每个元素起一个线程（**回调形态与 arrays.map 同口径** ✓），
//   按**输入顺序**收回结果 ⇒ `Array[回调返回类型]`（返回类型规格见 threads_init_module ✓）。
//   ⚠ 代价：线程数 = 元素数（元素多时线程开销会盖过收益）⇒ 重活请用 `parallel_for` 自己分块 ✓
static Value threads_map(int argc, Value* args) {
    if (argc < 2 ||
        !val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_ARRAY ||
        !val_is_obj(args[1]) || val_as_obj(args[1])->type != OBJ_CLOSURE) {
        native_throw_error("threads.map(arr, f) 需要 (Array, 函数) 两个参数");
        return val_null();
    }

    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);
    ObjClosure* closure = (ObjClosure*)val_as_obj(args[1]);

    if (threads_check_entry(closure, 2, "threads.map()") != 0) {
        return val_null();
    }

    int count = arr->count;
    ObjArray* result = arr_new(count > 0 ? count : 1);
    if (!result) return val_null();
    if (count == 0) return val_obj((Object*)result);

    ObjThread** threads = (ObjThread**)malloc(sizeof(ObjThread*) * (size_t)count);
    if (!threads) {
        native_throw_error("threads.map(): 内存不足");
        return val_null();
    }

    int started = 0;
    for (int i = 0; i < count; i++) {
        Value a[2];
        a[0] = arr->elements[i];
        a[1] = val_int(i);
        // ★ 2026-11-26（线程池）：线程数 = 池大小（原来是元素数 ⇒ 1 万元素 1 万条线程）
        ObjThread* t = NULL;
        if (pool_ready()) {
            ObjThread* pt = thread_new_pool_task(closure, a, 2);
            if (pt && pool_submit(pt, closure)) t = pt;
        }
        if (!t) t = thread_new_with_args(closure, a, 2);      // 池不可用 ⇒ 老路径
        if (!t) break;
        threads[started++] = t;
    }
    // 按输入顺序收结果（reap 已把结果克隆到本线程堆 ✓）。
    // ★ 2026-11-26（线程池）：**先把整批排空再抛错** —— 若中途 return/抛异常，
    //   剩下没 reap 的任务会让 worker 永远卡在"等 reap"（池越用越少 → 死锁）。
    char first_err[256];
    first_err[0] = '\0';
    int failed = 0;
    for (int i = 0; i < started; i++) {
        Value r;
        char e[256];
        if (thread_reap_quiet(threads[i], &r, e, (int)sizeof(e))) {
            if (!failed) { failed = 1; snprintf(first_err, sizeof(first_err), "%s", e); }
        } else if (!failed) {
            arr_write(result, i, r);
        }
    }
    free(threads);
    if (failed) {
        native_throw_error(first_err);
        return val_null();
    }
    return val_obj((Object*)result);
}

// ==================== 线程局部存储（TH5，2026-10-12）====================
//
// 为什么需要：**模块级可变 `var` 是跨线程共享的**（`ObjModule.globals` 挂进程级
//   `loaded_modules` 缓存，**有意不隔离** —— 见 LenoDocsSrc/site/线程并发能力修复追踪.html 的「明确不做」表）
//   ⇒ 库想"每个线程一份状态"时此前没有现成手段（只能把状态收进实例、由调用方传进来）。
//
// 实现要点：存储挂在 **VM 结构体**上（`vm->thread_local_store`）——
//   子线程用的是**自己的 VM 结构体**（`thread_obj` 里的 `child_vm`）⇒ **天然每线程一份** ✓
//   不需要任何 TLS 机制 ✓。字段的 GC 标记在 `src/gc.c` 的 mark_roots（**漏了就 use-after-free** ✗）。
//
// ⚠ 与"模块 globals"的区别：模块 globals 是**所有线程同一份**（故意）；这里是**每线程一份** ✓

static inline VM* threads_current_vm(void) {
    extern THREAD_LOCAL VM* current_exec_vm;
    extern VM vm;
    return current_exec_vm ? current_exec_vm : &vm;
}

// 取本线程的存储字典（不存在返回 NULL —— get / has 路径据此直接走默认值 ✓）
//   ⚠ 不需要写屏障：`thread_local_store` 不是堆对象，字典本身又是**新对象**（无老→新引用）✓
static ObjDict* threads_local_dict_existing(VM* v) {
    if (!v || !val_is_obj(v->thread_local_store)) return NULL;
    if (val_as_obj(v->thread_local_store)->type != OBJ_DICT) return NULL;
    return (ObjDict*)val_as_obj(v->thread_local_store);
}

// 取（或懒建）本线程的存储字典
static ObjDict* threads_local_dict(VM* v) {
    ObjDict* d = threads_local_dict_existing(v);
    if (d) return d;
    d = dict_new(8);
    if (!d) return NULL;
    v->thread_local_store = val_obj((Object*)d);
    return d;
}

// threads.local_get(key, default) ⇒ 本线程存过就给它，没存过给 default（**不写**）
//   ⚠ 与 `local_has` 配套：存过 `null` 与"没存过"是两回事 ✓
static Value threads_local_get(int argc, Value* args) {
    if (argc < 2 || !val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_STRING) {
        native_throw_error("threads.local_get(key, default) 需要 (string, 任意) 两个参数");
        return val_null();
    }
    ObjDict* d = threads_local_dict_existing(threads_current_vm());
    if (!d || !dict_has(d, args[0])) return args[1];
    return dict_get(d, args[0]);
}

// threads.local_has(key) ⇒ bool
static Value threads_local_has(int argc, Value* args) {
    if (argc < 1 || !val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_STRING) {
        native_throw_error("threads.local_has(key) 需要一个 string 参数");
        return val_null();
    }
    ObjDict* d = threads_local_dict_existing(threads_current_vm());
    return val_bool(d && dict_has(d, args[0]));
}

// threads.local_set(key, value) ⇒ null（只对**本线程**可见）
static Value threads_local_set(int argc, Value* args) {
    if (argc < 2 || !val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_STRING) {
        native_throw_error("threads.local_set(key, value) 需要 (string, 任意) 两个参数");
        return val_null();
    }
    ObjDict* d = threads_local_dict(threads_current_vm());
    if (!d) return val_null();
    dict_set(d, args[0], args[1]);
    return val_null();
}

// ==================== 原子整数（2026-11-26）====================
// 为什么只有这几个操作：见 leno_value.h 的 ObjAtomic 说明 —— 提供**封闭操作集**，
//   不用锁、也就没有"忘了解锁 = 静默死锁"这条路。
static int64_t atomic_add_impl(ObjAtomic* a, int64_t d) {
#ifdef _WIN32
    return (int64_t)InterlockedExchangeAdd64((volatile LONG64*)&a->value, (LONG64)d) + d;
#else
    return __atomic_add_fetch(&a->value, d, __ATOMIC_SEQ_CST);
#endif
}

static int64_t atomic_sub_impl(ObjAtomic* a, int64_t d) { return atomic_add_impl(a, -d); }

static int64_t atomic_load_impl(ObjAtomic* a) {
#ifdef _WIN32
    return (int64_t)InterlockedCompareExchange64((volatile LONG64*)&a->value, 0, 0);
#else
    return __atomic_load_n(&a->value, __ATOMIC_SEQ_CST);
#endif
}

static void atomic_store_impl(ObjAtomic* a, int64_t v) {
#ifdef _WIN32
    InterlockedExchange64((volatile LONG64*)&a->value, (LONG64)v);
#else
    __atomic_store_n(&a->value, v, __ATOMIC_SEQ_CST);
#endif
}

static int64_t atomic_swap_impl(ObjAtomic* a, int64_t v) {
#ifdef _WIN32
    return (int64_t)InterlockedExchange64((volatile LONG64*)&a->value, (LONG64)v);
#else
    return __atomic_exchange_n(&a->value, v, __ATOMIC_SEQ_CST);
#endif
}

static bool atomic_cas_impl(ObjAtomic* a, int64_t expect, int64_t want) {
#ifdef _WIN32
    return InterlockedCompareExchange64((volatile LONG64*)&a->value,
                                        (LONG64)want, (LONG64)expect) == (LONG64)expect;
#else
    return __atomic_compare_exchange_n(&a->value, &expect, want, false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
#endif
}

// `threads.atomic(init)` -> Atomic（构造函数）
static Value threads_atomic(int argc, Value* args) {
    int64_t init = 0;
    if (argc > 0 && val_is_int(args[0])) init = (int64_t)val_as_num(args[0]);
    ObjAtomic* a = atomic_new(init);
    if (!a) {
        native_throw_error("创建 Atomic 失败（内存不足）");
        return val_null();
    }
    return val_obj((Object*)a);
}

static ObjAtomic* atomic_self(int argc, Value* args, const char* who) {
    if (argc < 1 || !val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_ATOMIC) {
        char msg[96];
        snprintf(msg, sizeof(msg), "%s 需要 Atomic 接收者", who);
        native_throw_error(msg);
        return NULL;
    }
    return (ObjAtomic*)val_as_obj(args[0]);
}

static Value atomic_method_add(int argc, Value* args) {
    ObjAtomic* a = atomic_self(argc, args, "Atomic.add");
    if (!a || argc < 2 || !val_is_int(args[1])) { native_throw_error("Atomic.add 需要一个整数"); return val_null(); }
    // ★ 2026-11-30：返回新值可能超 int48（累加久了）⇒ val_int_safe 升 bigint。
    //   原来 `val_int((double)...)` 既过 double（>2^53 丢精度）又按 int48 截断。
    return val_int_safe(atomic_add_impl(a, (int64_t)val_as_num(args[1])));
}

static Value atomic_method_sub(int argc, Value* args) {
    ObjAtomic* a = atomic_self(argc, args, "Atomic.sub");
    if (!a || argc < 2 || !val_is_int(args[1])) { native_throw_error("Atomic.sub 需要一个整数"); return val_null(); }
    return val_int_safe(atomic_sub_impl(a, (int64_t)val_as_num(args[1])));
}

static Value atomic_method_load(int argc, Value* args) {
    ObjAtomic* a = atomic_self(argc, args, "Atomic.load");
    if (!a) return val_null();
    return val_int_safe(atomic_load_impl(a));
}

static Value atomic_method_store(int argc, Value* args) {
    ObjAtomic* a = atomic_self(argc, args, "Atomic.store");
    if (!a || argc < 2 || !val_is_int(args[1])) { native_throw_error("Atomic.store 需要一个整数"); return val_null(); }
    atomic_store_impl(a, (int64_t)val_as_num(args[1]));
    return val_null();
}

static Value atomic_method_swap(int argc, Value* args) {
    ObjAtomic* a = atomic_self(argc, args, "Atomic.swap");
    if (!a || argc < 2 || !val_is_int(args[1])) { native_throw_error("Atomic.swap 需要一个整数"); return val_null(); }
    return val_int_safe(atomic_swap_impl(a, (int64_t)val_as_num(args[1])));
}

static Value atomic_method_cas(int argc, Value* args) {
    ObjAtomic* a = atomic_self(argc, args, "Atomic.cas");
    if (!a || argc < 3 || !val_is_int(args[1]) || !val_is_int(args[2])) {
        native_throw_error("Atomic.cas(期望值, 新值) 需要两个整数");
        return val_null();
    }
    bool ok = atomic_cas_impl(a, (int64_t)val_as_num(args[1]), (int64_t)val_as_num(args[2]));
    return val_bool(ok);
}

// ==================== 实例方法初始化 ====================

void threads_init_instance_methods(void) {
    thread_init_methods();
    channel_init_methods();
    atomic_init_methods();

    TypeKind any_params[] = {TYPE_ANY};

    // Atomic 实例方法（封闭操作集：add / sub / load / store / swap / cas）
    TypeKind atomic_one[] = {TYPE_INT};
    TypeKind atomic_two[] = {TYPE_INT, TYPE_INT};
    atomic_register_method("add", make_native(atomic_method_add, 2, "add"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED(atomic_one));
    atomic_register_method("sub", make_native(atomic_method_sub, 2, "sub"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED(atomic_one));
    atomic_register_method("load", make_native(atomic_method_load, 1, "load"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    atomic_register_method("store", make_native(atomic_method_store, 2, "store"), TYPE_ANY, TYPE_UNKNOWN, NATIVE_FIXED(atomic_one));
    atomic_register_method("swap", make_native(atomic_method_swap, 2, "swap"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED(atomic_one));
    atomic_register_method("cas", make_native(atomic_method_cas, 3, "cas"), TYPE_BOOL, TYPE_UNKNOWN, NATIVE_FIXED(atomic_two));

    // Thread 实例方法
    thread_register_method("join", make_native(thread_method_join, 1, "join"), TYPE_ANY, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    thread_register_method("state", make_native(thread_method_state, 1, "state"), TYPE_STRING, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    // error() -> string（TH11）：fire-and-forget 线程的错误也能看见（空串 = 没出错）
    thread_register_method("error", make_native(thread_method_error, 1, "error"), TYPE_STRING, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    // join_for(timeout_ms) -> bool（TH9）：超时返回 false，线程继续跑（之后仍可 join 取结果）
    TypeKind join_for_params[] = {TYPE_INT};
    thread_register_method("join_for", make_native(thread_method_join_for, 2, "join_for"), TYPE_BOOL, TYPE_UNKNOWN, NATIVE_FIXED(join_for_params));
    // join 返回规格 = **接收者的 T**（ARG0_ELEM）：`threads.start` 的语义特判返回 Thread[T]
    //   （T = 闭包/函数的返回类型，见 semantic_type.c 的 ⓪-b）⇒ `t.join()` 直接得到 T，
    //   调用点不再需要 `is Array[string] => x` 手工收窄 ✓（推不出 T 时 start 回落裸 Thread、
    //   这条规格解析不出元素 ⇒ join 退回 any —— 宁漏勿误报，与 map 同口径 ✓）
    native_register_instance_method_return_spec("Thread", "join", &NATIVE_T_ARG0_ELEM);

    // Channel 实例方法
    channel_register_method("send", make_native(channel_method_send, 2, "send"), TYPE_ANY, TYPE_UNKNOWN, NATIVE_FIXED(any_params));
    // send/close 的实现都是 `return val_null()`（只产生副作用）⇒ 返回类型收紧为 `null`（v3.2.6）。
    //   ★ 2026-10-12（TH4）起语言里**有** `Channel[T]` 标注了 ⇒ 下面 receive 的返回类型
    //     从 any 收紧成"接收者的元素类型"（旧注释写"语言里没有 Channel[T]" ✗ 已作废）。
    //   ⚠ `send(v)` 的**形参**仍是 `any`：要按 T 校验实参得给参数也上元素规格（另一件事，未做）✗
    native_register_instance_method_return_spec("Channel", "send", &NATIVE_T_NULL);

    // send_for(value, timeout_ms) -> bool（TH13）：通道满时最多等 timeout_ms，超时给 false
    TypeKind send_for_params[] = {TYPE_ANY, TYPE_INT};
    channel_register_method("send_for", make_native(channel_method_send_for, 3, "send_for"), TYPE_BOOL, TYPE_UNKNOWN, NATIVE_FIXED(send_for_params));

    channel_register_method("receive", make_native(channel_method_receive, 1, "receive"), TYPE_ANY, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    // ★ receive 的返回类型 = **接收者的元素类型**（TH4，2026-10-12）：
    //   `Channel[int] ch` ⇒ `ch.receive()` 就是 `int`，不再需要 `_int(...)` 或 `is` 收窄 ✓
    //   ⚠ 裸 `Channel`（无元素）解析不出 ⇒ 回落 any ✓（宁漏勿误报 ✓）
    native_register_instance_method_return_spec("Channel", "receive", &NATIVE_T_ARG0_ELEM);
    channel_register_method("close", make_native(channel_method_close, 1, "close"), TYPE_ANY, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    native_register_instance_method_return_spec("Channel", "close", &NATIVE_T_NULL);
    channel_register_method("try_send", make_native(channel_method_try_send, 2, "try_send"), TYPE_BOOL, TYPE_UNKNOWN, NATIVE_FIXED(any_params));
    // ⚠ try_receive **故意仍返回 any** ✗：通道空时它给 `null` ⇒ 说它是 `T` 就是**说谎**
    //   （会让人写出 `int x = ch.try_receive()` 这种空通道下拿到 null 的代码 ✗）。
    //   要精确得先给类型系统一个"可空元素"的表达（`T?`）—— 那是独立的需求 ✓
    channel_register_method("try_receive", make_native(channel_method_try_receive, 1, "try_receive"), TYPE_ANY, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    channel_register_method("is_closed", make_native(channel_method_is_closed, 1, "is_closed"), TYPE_BOOL, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    channel_register_method("len", make_native(channel_method_len, 1, "len"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
}

// ==================== 模块初始化 ====================

void threads_init_module(void) {
    TypeKind start_params[] = {TYPE_ANY};
    // start 返回 Thread[T]（T = 回调返回类型，⓪ 族声明化）：join 的 ARG0_ELEM 规格读这个 T ✓
    native_register_module_method("threads", "start", threads_start, &NATIVE_T_THREAD_CB_RET0, NATIVE_VARARG(1, NATIVE_ARITY_ANY, 1, start_params, TYPE_ANY));

    TypeKind channel_params[] = {TYPE_INT};
native_register_module_method("threads", "channel", threads_channel, &NATIVE_T_CHANNEL, NATIVE_FIXED(channel_params));

    // ★ 2026-11-26（线程池）：查看/设置 worker 数量。
    //   池是**懒启动**的（第一次 parallel_for / map 时按当时的设置建 worker），
    //   启动后再调 set_pool_size 只改"期望值"、不动态增删 worker（避免退出顺序复杂化）。
    native_register_module_method("threads", "pool_size", threads_pool_size, &NATIVE_T_INT,
                                  NATIVE_FIXED_NONE(0));
    {
        TypeKind pool_params[] = {TYPE_INT};
        native_register_module_method("threads", "set_pool_size", threads_set_pool_size,
                                      &NATIVE_T_NULL, NATIVE_FIXED(pool_params));
    }

    // ★ 2026-11-26：跨线程共享的原子整数。
    //   形态是**模块函数**（不是实例方法）：`threads.atomic(0)` 造一个句柄（`any`），
    //   之后用 `threads.atomic_add(h, n)` 等操作。
    //   为什么不做成方法：那需要一个新 TypeKind + 解析器类型名 + 语义期方法解析
    //   （`Atomic? a` 这类标注、`a.add()` 的静态解析链），是另一件独立的事。
    //   现在这条路径与 `arrays.xxx(...)` 同形，够用且不欠债（操作集封闭，无法绕过原子性）。
    TypeKind atomic_params[] = {TYPE_INT};
    native_register_module_method("threads", "atomic", threads_atomic, &NATIVE_T_ATOMIC,
                                  NATIVE_FIXED(atomic_params));

    TypeKind atom1[] = {TYPE_ANY};
    TypeKind atom2[] = {TYPE_ANY, TYPE_INT};
    TypeKind atom3[] = {TYPE_ANY, TYPE_INT, TYPE_INT};
    native_register_module_method("threads", "atomic_add", atomic_method_add, &NATIVE_T_INT, NATIVE_FIXED(atom2));
    native_register_module_method("threads", "atomic_sub", atomic_method_sub, &NATIVE_T_INT, NATIVE_FIXED(atom2));
    native_register_module_method("threads", "atomic_load", atomic_method_load, &NATIVE_T_INT, NATIVE_FIXED(atom1));
    native_register_module_method("threads", "atomic_store", atomic_method_store, &NATIVE_T_NULL, NATIVE_FIXED(atom2));
    native_register_module_method("threads", "atomic_swap", atomic_method_swap, &NATIVE_T_INT, NATIVE_FIXED(atom2));
    native_register_module_method("threads", "atomic_cas", atomic_method_cas, &NATIVE_T_BOOL, NATIVE_FIXED(atom3));

    TypeKind sleep_params[] = {TYPE_INT};
    // 返回 `null`（v3.2.6）：实现就是 `return val_null()`（睡完不产生值）⇒ 别再说它是 any。
    native_register_module_method("threads", "sleep", threads_sleep, &NATIVE_T_NULL, NATIVE_FIXED(sleep_params));

    // select_channels（2027-01-01）：多通道等待，返回 [index, value]|null
    TypeKind selch_params[] = {TYPE_ARRAY, TYPE_INT};
    native_register_module_method("threads", "select_channels", threads_select_channels, &NATIVE_T_ARR_ANY, NATIVE_VARARG(1, 2, 2, selch_params, TYPE_INT));

    // current_id() -> int（TH11）：当前 OS 线程 id（诊断/日志）
    native_register_module_method("threads", "current_id", threads_current_id, &NATIVE_T_INT, NATIVE_FIXED_NONE(0));

    // select(Array[Channel], timeout_ms=0) -> Dict|null（TH13）
    //   {index, value}；timeout 可省略（0 = 只查一次、<0 = 无限等）
    TypeKind select_params[] = {TYPE_ARRAY, TYPE_INT};
    native_register_module_method("threads", "select", threads_select, &NATIVE_T_ANY,
                                  NATIVE_VARARG(1, NATIVE_ARITY_ANY, 2, select_params, TYPE_ANY));

    // ---- 并行原语（TH3，2026-10-12）----
    // join_all(Array[Thread]) ⇒ int（真正 joined 的个数）
    TypeKind join_all_params[] = {TYPE_ARRAY};
    native_register_module_method("threads", "join_all", threads_join_all, &NATIVE_T_INT, NATIVE_FIXED(join_all_params));

    // parallel_for(int n, func f) ⇒ int（真正起来的线程数）；f(index) 一个参数
    TypeKind pfor_params[] = {TYPE_INT, TYPE_FUNCTION};
    native_register_module_method("threads", "parallel_for", threads_parallel_for, &NATIVE_T_INT, NATIVE_FIXED(pfor_params));

    // map(Array, func f) ⇒ Array[回调返回]（复用 arrays.map 的同一份规格：回调 = 第 1 实参 ✓）
    //   f(item, index) 两个参数（与 arrays.map 同口径 ✓）
    TypeKind tmap_params[] = {TYPE_ARRAY, TYPE_FUNCTION};
    native_register_module_method("threads", "map", threads_map, &NATIVE_T_ARR_CB_RET1, NATIVE_FIXED(tmap_params));

    // ---- 线程局部存储（TH5，2026-10-12）----
    // 返回 any：存进去的与传进来的默认值可能不是一个类型 ⇒ 只能 any（宁漏勿误报 ✓）
    TypeKind lget_params[] = {TYPE_STRING, TYPE_ANY};
    native_register_module_method("threads", "local_get", threads_local_get, &NATIVE_T_ANY, NATIVE_FIXED(lget_params));

    TypeKind lhas_params[] = {TYPE_STRING};
    native_register_module_method("threads", "local_has", threads_local_has, &NATIVE_T_BOOL, NATIVE_FIXED(lhas_params));

    TypeKind lset_params[] = {TYPE_STRING, TYPE_ANY};
    native_register_module_method("threads", "local_set", threads_local_set, &NATIVE_T_NULL, NATIVE_FIXED(lset_params));

    // 调用 threads_init_instance_methods 注册线程和通道实例方法
    threads_init_instance_methods();
}

void threads_init_globals(void) {
}
