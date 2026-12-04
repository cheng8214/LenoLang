#include "../../include/lenolang.h"
#include "../../include/leno_vm.h"
#include "../../include/leno_value.h"
#include "../../include/native.h"
#include "../../include/leno_types.h"
#include <string.h>

// ============================================================================
// async 模块 - 协程支持
// ============================================================================

static inline VM* get_current_vm(void) {
    extern THREAD_LOCAL VM* current_exec_vm;
    extern VM vm;
    return current_exec_vm ? current_exec_vm : &vm;
}

// async.sleep(ms) - 暂停指定毫秒，返回 Future
static Value native_async_sleep(int arg_count, Value* args) {
    if (arg_count < 1 || (!val_is_int(args[0]) && !val_is_float(args[0]))) {
        native_throw_error("async.sleep 需要一个数字参数（毫秒）");
        return val_null();
    }
    
    int ms = val_is_int(args[0]) ? val_as_int(args[0]) : (int)val_as_num(args[0]);
    
    ObjCoroutine* current = vm_current_coroutine();
    if (!current) {
        native_throw_error("async.sleep 只能在 async 函数中调用");
        return val_null();
    }
    
    ObjFuture* future = future_new();
    
    uint64_t wake_time = current_time_ms() + ms;
    VM* target_vm = get_current_vm();
    event_loop_add_timer(target_vm->event_loop, wake_time, current);
    
    future->waiter = current;
    current->waiting_for = future;
    // GC 写屏障：Future/协程都可能已晋升老年代，互相持有对方引用
    gc_write_barrier_obj((Object*)future, (Object*)current);
    gc_write_barrier_obj((Object*)current, (Object*)future);

    return val_obj((Object*)future);
}

// 把 loop->errors 里收集到的协程异常抛给调用方（run / run_for 共用）
//   返回 1 = 已抛出（调用方直接返回），0 = 没有错误
static int asyncs_raise_collected_errors(VM* target_vm) {
    EventLoop* loop = target_vm->event_loop;
    if (!loop || loop->error_count <= 0) return 0;

    if (loop->error_count == 1) {
        // 单个错误：直接设置异常，让 try-catch 捕获
        Value err = loop->errors[0];
        loop->error_count = 0;
        target_vm->exception = err;
        target_vm->has_exception = 1;
        target_vm->exception_line = native_get_current_line();
        return 1;
    }

    // 多个错误：汇总为字符串异常
    char buf[512];
    int offset = snprintf(buf, sizeof(buf), "%d 个协程失败: ", loop->error_count);
    for (int i = 0; i < loop->error_count && offset < (int)sizeof(buf) - 64; i++) {
        if (i > 0) {
            offset += snprintf(buf + offset, sizeof(buf) - offset, "; ");
        }
        char* err_str = value_to_string(loop->errors[i]);
        offset += snprintf(buf + offset, sizeof(buf) - offset, "%s", err_str);
        free(err_str);
    }
    loop->error_count = 0;
    ObjString* err_obj = str_copy(buf, strlen(buf));
    target_vm->exception = val_obj((Object*)err_obj);
    target_vm->has_exception = 1;
    target_vm->exception_line = native_get_current_line();
    return 1;
}

// async.run() - 启动事件循环，运行所有协程直到全部完成
static Value native_async_run(int arg_count, Value* args) {
    (void)arg_count;
    (void)args;

    // 子线程中 current_exec_vm 为 NULL，回退到主线程 &vm 会导致并发访问崩溃
    // 必须在主线程中调用 asyncs.run()
    extern THREAD_LOCAL VM* current_exec_vm;
    if (!current_exec_vm) {
        native_throw_error("asyncs.run() 只能在主线程调用，子线程不支持事件循环");
        return val_null();
    }

    VM* target_vm = current_exec_vm;
    if (!target_vm->event_loop) {
        // ★ 2026-11-14：子线程里调 run 时，`asyncs_init_globals` 是在 current_exec_vm 为 NULL
        //   的时刻跑的（落到主 VM）⇒ 子线程的 event_loop 恒为 NULL。原来这里只报
        //   「需要在初始化事件循环后调用」，会把人引向"是不是忘了 import" ✗
        extern VM vm;
        if (target_vm != &vm) {
            native_throw_error("asyncs.run() 不能在子线程里跑：事件循环是**每进程一个**（在主线程）。"
                               "子线程请用阻塞 IO，或把结果经 Channel 交回主线程再 await");
        } else {
            native_throw_error("async.run 需要在初始化事件循环后调用");
        }
        return val_null();
    }

    // ★ 2026-11-16：事件循环**不能嵌套**（文档一直这么写，但此前只是"跑坏"而不是"拦住"）。
    //   实测在 `async func` 里调 run()（`loop->running` 已是 1）：
    //     ① 有时 0xC0000005 访问违例崩溃（重入 event_loop_run_for 会在本协程栈上再跑别的协程）
    //     ② 有时不崩，但 run() 返回后本协程的 current_coroutine 已被清空 ⇒ 后面的 `await`
    //        报「await 只能在 async 函数中使用」——**完全指错真因**（它明明就在 async 函数里）
    //   ⇒ 在这里拦住，并把真因写清楚。
    if (target_vm->event_loop->running) {
        native_throw_error("asyncs.run() 不能在协程内部调用：事件循环不能嵌套。"
                           "请让当前协程先返回（用 await 拿结果），再在主线程 / main 里调用 run()；"
                           "限时驱动用 asyncs.run_for(ms) 也受同一限制");
        return val_null();
    }
    
    event_loop_run(target_vm->event_loop);

    // 检查是否有失败的协程（与 run_for 共用同一份实现）
    if (asyncs_raise_collected_errors(target_vm)) return val_null();

    return val_null();
}

// asyncs.run_for(ms) -> bool（TH17，2026-10-20）
//   跑事件循环最多 ms 毫秒：true = 所有协程都完成了；false = 超时（状态保留，可再 run）
//   ms <= 0 = 无限（等价 run，但返回 bool）
//   ⚠ 协程失败时与 run 一样**抛异常**（错误比超时更需要看见），调用方用 try/catch
static Value native_async_run_for(int arg_count, Value* args) {
    if (arg_count < 1 || !val_is_int(args[0])) {
        native_throw_error("asyncs.run_for(ms) 需要一个毫秒整数");
        return val_bool(false);
    }
    int ms = (int)val_as_int(args[0]);

    extern THREAD_LOCAL VM* current_exec_vm;
    if (!current_exec_vm) {
        native_throw_error("asyncs.run_for() 只能在主线程调用，子线程不支持事件循环");
        return val_bool(false);
    }
    VM* target_vm = current_exec_vm;
    if (!target_vm->event_loop) {
        extern VM vm;   // 同上：子线程的 event_loop 恒为 NULL ⇒ 给出真正的原因
        if (target_vm != &vm) {
            native_throw_error("asyncs.run_for() 不能在子线程里跑：事件循环是**每进程一个**（在主线程）。"
                               "子线程请用阻塞 IO，或把结果经 Channel 交回主线程再 await");
        } else {
            native_throw_error("asyncs.run_for 需要在初始化事件循环后调用");
        }
        return val_bool(false);
    }

    // 同一限制：协程内不能嵌套驱动事件循环（见 native_async_run 的说明）
    if (target_vm->event_loop->running) {
        native_throw_error("asyncs.run_for() 不能在协程内部调用：事件循环不能嵌套。"
                           "请让当前协程先返回，再在主线程 / main 里驱动");
        return val_bool(false);
    }

    int finished = event_loop_run_for(target_vm->event_loop, (uint64_t)(ms > 0 ? ms : 0));

    if (asyncs_raise_collected_errors(target_vm)) return val_bool(false);
    return val_bool(finished != 0);
}

// async.yield() - 主动让出执行权
static Value native_async_yield(int arg_count, Value* args) {
    (void)arg_count;
    (void)args;
    
    ObjCoroutine* current = vm_current_coroutine();
    if (!current) {
        native_throw_error("async.yield 只能在 async 函数中调用");
        return val_null();
    }
    
    ObjFuture* future = future_new();
    future->waiter = current;
    // GC 写屏障：Future 可能已晋升老年代而协程是新分配的年轻代对象
    gc_write_barrier_obj((Object*)future, (Object*)current);

    VM* target_vm = get_current_vm();
    event_loop_add_ready(target_vm->event_loop, current);
    
    return val_obj((Object*)future);
}

// asyncs.all(futures) - 收集**已完成** Future 的结果，返回结果数组
//   ⚠ 注释与文案口径（2026-10-10 修）：
//   · 上面那行原写"**等待**所有 Future 完成" ✗ —— **假的** ✗：本函数不会等待（native 调用
//     没有协程挂起能力），文档 `LenoDocsSrc/site/module_asyncs.html:229` 的契约也是"**收集多个已完成**
//     Future 的结果" ✓ ⇒ 注释已按实现与文档改准 ✓。
//   · 更要紧的是"**没完成就塞 null**" ✗（静默给错值 ✓ 实测踩过：不先 await 直接 all
//     ⇒ 全 null，看起来像"任务没返回"而不是"你没等它" ✗）⇒ 现在**抛错** ✓
//     （见下面那个 throw）：把静默错值变成**响的** ✓，文案直接给出两种正确做法 ✓。
//   · 数组里**非 Future 的元素**照旧原样带过 ✓（那是有意用法，不动 ✓）。
static Value native_async_all(int arg_count, Value* args) {
    if (arg_count < 1 || !val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_ARRAY) {
        native_throw_error("async.all 需要一个数组参数");
        return val_null();
    }
    
    ObjArray* futures_arr = (ObjArray*)val_as_obj(args[0]);
    int count = futures_arr->count;

    // ★ T4 / C8：失败汇总的记账（声明在循环外 ⇒ 循环后统一抛 ✓）
    int fail_count = 0;
    Value first_err = val_null();
    char agg[1024];
    int agg_off = 0;
    agg[0] = '\0';
    
    if (count == 0) {
        ObjArray* result = arr_new(0);
        return val_obj((Object*)result);
    }
    
    ObjArray* results = arr_new(count);
    for (int i = 0; i < count; i++) {
        results->elements[i] = val_null();
    }
    results->count = count;
    
    for (int i = 0; i < count; i++) {
        Value fv = futures_arr->elements[i];
        if (!val_is_obj(fv) || val_as_obj(fv)->type != OBJ_FUTURE) {
            results->elements[i] = fv;
            continue;
        }
        
        ObjFuture* future = (ObjFuture*)val_as_obj(fv);
        if (future->completed) {
            // ★ T4 / C8（2026-10-12）：**失败的 Future 不再静默给 null** ✗
            //   症状（改之前）：`all([失败future])` 返回 `[null]` —— 与"成功但返回 null"
            //     完全无法区分 ✗，而错误要**拖到 `asyncs.run()`** 才炸（甚至跑到别处才炸 ✗）。
            //   这就是"静默错值"，按本仓口径（静默错值 > 编译期报错 > 性能）**必须消灭** ✓。
            //   口径照 `asyncs.run()` 的既有做法**一模一样** ✓：
            //     · 只有 1 个失败 ⇒ 抛**原错误值**（保留类型/内容，try-catch 拿到的是原物 ✓）
            //     · 多个失败 ⇒ 抛**汇总串**（`N 个协程失败: …` 那条口径的 all 版 ✓）
            //   （判据：`assert/test_asyncs_all_errors.leno` ✓）
            if (!val_is_null(future->error)) {
                fail_count++;
                if (fail_count == 1) first_err = future->error;
                // ★ 2026-11-16：这个错误可能已在"没人等的窗口"里进了 loop->errors
                //   ⇒ 已经交到这里要抛了，就从待抛列表消费掉（否则 run() 结尾再抛一次）
                VM* err_vm = get_current_vm();
                if (err_vm && err_vm->event_loop) {
                    event_loop_consume_error(err_vm->event_loop, future->error);
                }
                if (agg_off < (int)sizeof(agg) - 64) {
                    char* err_str = value_to_string(future->error);
                    agg_off += snprintf(agg + agg_off, sizeof(agg) - (size_t)agg_off,
                                        "%s第 %d 个: %s",
                                        fail_count == 1 ? "" : "; ", i + 1,
                                        err_str ? err_str : "?");
                    free(err_str);
                }
                continue;   // 失败成员**不进结果数组**（下面统一抛掉 ✓）
            }
            results->elements[i] = future->result;
        } else {
            // ★ 2026-10-10：未完成的 Future **不再静默给 null** ✗ ⇒ 抛错并指路 ✓
            //   文案近 320 字节 ⇒ 缓冲必须 ≥ 它，否则 GCC 判 -Wformat-truncation
            //   （原 BUFFER_MEDIUM=256 会截断，改用 BUFFER_LARGE=512 ✓）
            char msg[BUFFER_LARGE];
            snprintf(msg, sizeof(msg),
                     "asyncs.all：第 %d 个 Future **还没完成** ⇒ 拿到的会是 null，不是你要的值 ✗。"
                     "两种正确做法：① 在 async 函数里 `await` 它，等它完成后（或 `asyncs.run()` "
                     "把事件循环跑完）再调 all ✓；② 只想「不等待、逐个查」，请用 "
                     "`asyncs.is_done(f)` + `asyncs.get_result(f)` ✓",
                     i + 1);
            native_throw_error(msg);
            return val_null();
        }
    }
    
    // ★ T4 / C8（2026-10-12）：有失败 ⇒ **这里就炸**（不再把错误留给 asyncs.run() ✓）
    if (fail_count > 0) {
        if (fail_count == 1) {
            // 单个失败 ⇒ 抛**原错误值**（与 `asyncs.run()` 的单错分支同口径 ✓：
            //   try-catch 拿到的仍是原来那个值/类型，不被包成一串字 ✓）
            VM* target_vm = get_current_vm();
            if (target_vm) {
                target_vm->exception = first_err;
                target_vm->has_exception = 1;
                target_vm->exception_line = native_get_current_line();
            }
            return val_null();
        }
        char msg[1200];
        snprintf(msg, sizeof(msg),
                 "asyncs.all：%d 个 Future 失败 ⇒ %s"
                 "（与 asyncs.run() 的「N 个协程失败」同口径；想逐个处理请改用 "
                 "`is_done(f)` + `get_result(f)` 自己遍历 ✓）",
                 fail_count, agg);
        native_throw_error(msg);
        return val_null();
    }

    return val_obj((Object*)results);
}

// async.timeout(future, ms) - 等待 Future，超时返回 null
static Value native_async_timeout(int arg_count, Value* args) {
    if (arg_count < 2) {
        native_throw_error("async.timeout 需要两个参数: future 和 timeout_ms");
        return val_null();
    }
    
    if (!val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_FUTURE) {
        native_throw_error("async.timeout 第一个参数必须是 Future");
        return val_null();
    }
    
    if (!val_is_int(args[1]) && !val_is_float(args[1])) {
        native_throw_error("async.timeout 第二个参数必须是数字（毫秒）");
        return val_null();
    }
    
    ObjCoroutine* current = vm_current_coroutine();
    if (!current) {
        native_throw_error("async.timeout 只能在 async 函数中调用");
        return val_null();
    }
    
    ObjFuture* target = (ObjFuture*)val_as_obj(args[0]);
    int timeout_ms = val_is_int(args[1]) ? val_as_int(args[1]) : (int)val_as_num(args[1]);
    
    if (target->completed) {
        // ★ 2026-12-05（压测）：已完成时也必须返回 **Future 对象本身**（不能返回 target->result）——
        //   本函数声明返回 Future，调用方写的是 `await asyncs.timeout(f, ms)`。
        //   旧实现返回裸结果 ⇒ 已完成的情况（**任务很快结束**就会命中，典型的时序竞态）
        //   `await` 收到的是 int/null 而不是 Future ⇒ 报「await 只能等待 Future 对象」
        //   （失败的 Future 更糟：真正的错误被这条误报盖掉）。
        //   await 自己会对已完成的 Future 立即取结果 / 重抛错误 ✓
        return val_obj((Object*)target);
    }
    
    target->waiter = current;

    uint64_t wake_time = current_time_ms() + timeout_ms;
    VM* target_vm = get_current_vm();
    event_loop_add_timer(target_vm->event_loop, wake_time, current);

    current->waiting_for = target;
    // GC 写屏障：Future/协程都可能已晋升老年代，互相持有对方引用
    gc_write_barrier_obj((Object*)target, (Object*)current);
    gc_write_barrier_obj((Object*)current, (Object*)target);

    return val_obj((Object*)target);
}

// ============================================================================
// 查询类 API（文档 LenoDocsSrc/site/module_asyncs.html 承诺过，但两侧引擎长期都没实现）
// ----------------------------------------------------------------------------
// 以前 `asyncs.current()` / `is_done()` / `get_result()` 在文档里有签名、有示例、
// 甚至有"调用注意"，但注册表里只有 sleep/run/yield/all/timeout ⇒ 照文档写必然报
// 「模块 'asyncs' 中没有方法 'xxx'」。运行时数据一直是齐的（协程 id 本次补上、
// Future 的 completed/result 本来就有），所以这里直接把文档兑现。
// ============================================================================

// asyncs.current() - 当前正在运行的协程 ID；不在协程里（main / 普通函数）返回 -1
static Value native_async_current(int arg_count, Value* args) {
    (void)arg_count; (void)args;
    VM* vm = get_current_vm();
    if (!vm || !vm->current_coroutine) return val_int(-1);
    return val_int(vm->current_coroutine->id);
}

// asyncs.is_done(future) - Future 是否已完成（成功、失败都算"完成"）
static Value native_async_is_done(int arg_count, Value* args) {
    if (arg_count < 1 || !val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_FUTURE) {
        native_throw_error("asyncs.is_done 需要一个 Future 参数");
        return val_bool(0);
    }
    ObjFuture* future = (ObjFuture*)val_as_obj(args[0]);
    return val_bool(future->completed ? 1 : 0);
}

// asyncs.get_result(future) - 已完成 Future 的结果；未完成返回 null
//   （与文档同一约定；Future 失败时 result 为 null，错误在 error 里，
//     要拿错误请用 `await` —— 它会重新抛出）
static Value native_async_get_result(int arg_count, Value* args) {
    if (arg_count < 1 || !val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_FUTURE) {
        native_throw_error("asyncs.get_result 需要一个 Future 参数");
        return val_null();
    }
    ObjFuture* future = (ObjFuture*)val_as_obj(args[0]);
    if (!future->completed) return val_null();
    return future->result;
}

// 注册 asyncs 模块
void asyncs_init_module(void) {
    TypeKind sleep_params[] = {TYPE_INT};
    native_register_module_method("asyncs", "sleep", native_async_sleep, &NATIVE_T_FUTURE, NATIVE_FIXED(sleep_params));

    native_register_module_method("asyncs", "run", native_async_run, &NATIVE_T_NULL, NATIVE_FIXED_NONE(0));

    // run_for(ms) -> bool（TH17）：最多跑 ms 毫秒，超时给 false（状态保留）
    TypeKind run_for_params[] = {TYPE_INT};
    native_register_module_method("asyncs", "run_for", native_async_run_for, &NATIVE_T_BOOL, NATIVE_FIXED(run_for_params));

    native_register_module_method("asyncs", "yield", native_async_yield, &NATIVE_T_FUTURE, NATIVE_FIXED_NONE(0));

    TypeKind all_params[] = {TYPE_ARRAY};
    native_register_module_method("asyncs", "all", native_async_all, &NATIVE_T_ARR_ANY, NATIVE_FIXED(all_params));

    TypeKind timeout_params[] = {TYPE_ANY, TYPE_INT};
    native_register_module_method("asyncs", "timeout", native_async_timeout, &NATIVE_T_FUTURE, NATIVE_FIXED(timeout_params));

    // 文档承诺的查询类 API（见上面的说明）
    native_register_module_method("asyncs", "current", native_async_current, &NATIVE_T_INT, NATIVE_FIXED_NONE(0));
    TypeKind is_done_params[] = {TYPE_FUTURE};
    native_register_module_method("asyncs", "is_done", native_async_is_done, &NATIVE_T_BOOL, NATIVE_FIXED(is_done_params));
    TypeKind get_result_params[] = {TYPE_FUTURE};
    native_register_module_method("asyncs", "get_result", native_async_get_result, &NATIVE_T_ANY, NATIVE_FIXED(get_result_params));
}

// 初始化 asyncs 模块全局变量和事件循环
void asyncs_init_globals(void) {
    VM* target_vm = get_current_vm();
    if (!target_vm->event_loop) {
        target_vm->event_loop = (EventLoop*)malloc(sizeof(EventLoop));
        event_loop_init(target_vm->event_loop);
        g_event_loop = target_vm->event_loop;
    }
}
