#include "include/lenolang.h"
#include "include/native.h"
#include "include/platform_thread.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ==================== 线程安全输出锁 ====================

// 全局输出锁，确保多线程环境下输出不会交错
static PlatformMutex g_output_mutex;
static volatile int g_output_mutex_initialized = 0;
static PlatformMutex g_init_mutex;  // 用于保护初始化

// 初始化输出锁（线程安全）
static void io_init_output_mutex(void) {
    if (!g_output_mutex_initialized) {
        platform_mutex_init(&g_init_mutex);
        platform_mutex_lock(&g_init_mutex);
        if (!g_output_mutex_initialized) {
            platform_mutex_init(&g_output_mutex);
            g_output_mutex_initialized = 1;
        }
        platform_mutex_unlock(&g_init_mutex);
    }
}

// ==================== 核心实现层（纯逻辑，无参数检查）====================

// 前向声明
static void print_value_internal(Value value);
static void print_value_quoted(Value value);
static void print_array_internal(ObjArray* arr);
static void print_dict_internal(ObjDict* dict);
static void print_struct_internal(ObjStruct* st);

// 容器打印的嵌套深度保护（2026-11-16）
//   struct 可以**自引用**（`Node? next = null`），一旦构造成环，`print(a)` 就是无限递归：
//   实测未加保护时输出 200KB 以上的 `Node{v=1, next=Node{v=1, next=...` 后栈溢出崩溃
//   （0xC00000FD，try/catch 接不住）。口径与 jsons.encode 一致（512 层），超限**明确报错**
//   而不是静默截断 —— 静默截断正是本项目反复在修的那类问题。
#define PRINT_MAX_DEPTH 512
static _Thread_local int g_print_depth = 0;
// 当前打印路径上的容器地址（**只**记路径，不是全局集合 ⇒ 共享子对象不会被误判成环）
static _Thread_local const void* g_print_stack[PRINT_MAX_DEPTH + 1];

// 进入容器打印：返回 1 表示可以打印，0 表示已命中环 / 超限（已登记异常 + 打印占位）
static int print_enter_container(const void* obj) {
    // 环检测优先：同一个对象出现在自己的打印路径上 ⇒ 立刻收尾。
    //   这样 `Node a; a.next = a; print(a)` 只输出 `Node{v=1, next=<循环>}`，
    //   而不是刷出 10KB 的 `Node{v=1, next=Node{...` 再报错。
    for (int i = 0; i < g_print_depth; i++) {
        if (g_print_stack[i] == obj) {
            printf("<循环>");
            native_throw_error("打印失败：检测到循环引用（同一个对象出现在自己的子树里）");
            return 0;
        }
    }
    if (g_print_depth >= PRINT_MAX_DEPTH) {
        printf("<...>");            // 占位，避免输出到一半没有收尾
        native_throw_error("打印失败：嵌套超过 512 层（结构可能存在循环引用）");
        return 0;
    }
    g_print_stack[g_print_depth] = obj;
    g_print_depth++;
    return 1;
}

static void print_leave_container(void) {
    g_print_depth--;
}

// 外部声明：tombstone 哨兵（线程局部存储，用于标识已删除的字典条目）
extern _Thread_local ObjString* tombstone;

// ★ 2026-11-10：带载荷 enum 的显示 —— `Msg{tag=0, p0=7, p1=null, p2=null}`
//   ⇒ `Msg.a(7)`。签名遍历与 jsons 共用 `enum_sig_member_at`（leno_value.h）。
//   签名缺失 / tag 越界 / 不是 int tag ⇒ 退回通用 struct 显示（宁可多暴露字段，不崩）。
static void print_struct_internal_impl(ObjStruct* st) {
    ObjStructDef* def = st ? st->def : NULL;
    if (!def) {
        printf("<struct>");
        return;
    }
    if (def->enum_sig && def->field_count >= 1 &&
        val_get_type(st->field_values[0]) == VAL_INT) {
        int tag = (int)val_as_int(st->field_values[0]);
        const char* mname = NULL;
        int mlen = 0;
        int base = 0;
        int pc = 0;
        if (enum_sig_member_at(def->enum_sig, tag, &mname, &mlen, &base, NULL, NULL, &pc)) {
            int avail = def->field_count - 1 - base;
            if (pc > avail) pc = avail > 0 ? avail : 0;
            printf("%s.%.*s(", def->name, mlen, mname);
            for (int k = 0; k < pc; k++) {
                if (k > 0) printf(", ");
                print_value_quoted(st->field_values[1 + base + k]);
            }
            printf(")");
            return;
        }
    }
    printf("%s{", def->name);
    for (int i = 0; i < def->field_count; i++) {
        if (i > 0) printf(", ");
        printf("%s=", def->fields[i].name);
        print_value_quoted(st->field_values[i]);
    }
    printf("}");
}

// 带深度保护的 struct 打印（见文件上方 PRINT_MAX_DEPTH）
static void print_struct_internal(ObjStruct* st) {
    if (!print_enter_container(st)) return;
    print_struct_internal_impl(st);
    print_leave_container();
}

// 打印值（用于普通输出，字符串不加引号）
static void print_value_internal(Value value) {
    switch (val_get_type(value)) {
        case VAL_NULL:
            printf("null");
            break;
        case VAL_BOOL:
            printf(val_as_bool(value) ? "true" : "false");
            break;
        case VAL_INT:
            printf("%lld", (long long)val_as_int(value));
            break;
        case VAL_FLOAT: {
            char fbuf[64];
            val_format_float(val_as_num(value), fbuf, sizeof(fbuf));
            printf("%s", fbuf);
            break;
        }
        case VAL_OBJ: {
            Object* obj = val_as_obj(value);
            switch (obj->type) {
                case OBJ_STRING: {
                    ObjString* s = (ObjString*)obj;
                    fwrite(s->chars, 1, s->len, stdout);
                    break;
                }
                case OBJ_ARRAY:
                    print_array_internal((ObjArray*)obj);
                    break;
                case OBJ_DICT:
                    print_dict_internal((ObjDict*)obj);
                    break;
                case OBJ_BIGINT: {
                    ObjBigInt* bigint = (ObjBigInt*)obj;
                    char* str = bigint_to_string(bigint);
                    if (str) {
                        printf("%s", str);
                        free(str);
                    }
                    break;
                }
                case OBJ_STRUCT: {
                    print_struct_internal((ObjStruct*)obj);
                    break;
                }
                case OBJ_ENUM_DEF: {
                    ObjEnumDef* enum_def = (ObjEnumDef*)obj;
                    printf("{");
                    for (int i = 0; i < enum_def->member_count; i++) {
                        if (i > 0) printf(", ");
                        printf("%s: %lld", enum_def->members[i].name, (long long)enum_def->members[i].value);
                    }
                    printf("}");
                    break;
                }
                case OBJ_FFI_POINTER: {
                    void* ptr = ((ObjFFIPointer*)obj)->ptr;
                    printf("<ptr %p>", ptr);
                    break;
                }
                case OBJ_FFI_CALLBACK: {
                    void* trampoline = ((ObjFFICallback*)obj)->trampoline;
                    printf("<callback %p>", trampoline);
                    break;
                }
                case OBJ_FILE: {
                    printf("<file>");
                    break;
                }
                case OBJ_CSTRUCT_DEF: {
                    ObjCStructDef* def = (ObjCStructDef*)obj;
                    printf("cstruct %s{", def->name);
                    for (int i = 0; i < def->field_count; i++) {
                        if (i > 0) printf(", ");
                        printf("%s %s", type_kind_to_string(def->fields[i].type), def->fields[i].name);
                    }
                    printf("}");
                    break;
                }
                case OBJ_CSTRUCT: {
                    ObjCStruct* cst = (ObjCStruct*)obj;
                    ObjCStructDef* def = cst->def;
                    printf("cstruct %s{", def->name);
                    for (int i = 0; i < def->field_count; i++) {
                        if (i > 0) printf(", ");
                        printf("%s=", def->fields[i].name);
                        Value field_val = cstruct_get_field_value(cst, i);
                        print_value_quoted(field_val);
                    }
                    printf("}");
                    break;
                }
                case OBJ_SOCKET: {
                    ObjSocket* sock = (ObjSocket*)obj;
                    printf("<Socket fd=%d>", (int)sock->fd);
                    break;
                }
                default:
                    printf("<object>");
                    break;
            }
            break;
        }
    }
}

// 打印值（用于数组/字典内部输出，字符串加引号）
static void print_value_quoted(Value value) {
    switch (val_get_type(value)) {
        case VAL_NULL:
            printf("null");
            break;
        case VAL_BOOL:
            printf(val_as_bool(value) ? "true" : "false");
            break;
        case VAL_INT:
            printf("%lld", (long long)val_as_int(value));
            break;
        case VAL_FLOAT: {
            char fbuf[64];
            val_format_float(val_as_num(value), fbuf, sizeof(fbuf));
            printf("%s", fbuf);
            break;
        }
        case VAL_OBJ: {
            Object* obj = val_as_obj(value);
            switch (obj->type) {
                case OBJ_STRING: {
                    ObjString* s = (ObjString*)obj;
                    printf("\"");
                    fwrite(s->chars, 1, s->len, stdout);
                    printf("\"");
                    break;
                }
                case OBJ_ARRAY:
                    print_array_internal((ObjArray*)obj);
                    break;
                case OBJ_DICT:
                    print_dict_internal((ObjDict*)obj);
                    break;
                case OBJ_BIGINT: {
                    ObjBigInt* bigint = (ObjBigInt*)obj;
                    char* str = bigint_to_string(bigint);
                    if (str) {
                        printf("%s", str);
                        free(str);
                    }
                    break;
                }
                case OBJ_STRUCT: {
                    print_struct_internal((ObjStruct*)obj);
                    break;
                }
                case OBJ_FFI_POINTER: {
                    // FFI 指针显示为 <ptr 0x...>，方便调试
                    void* ptr = ((ObjFFIPointer*)obj)->ptr;
                    printf("<ptr %p>", ptr);
                    break;
                }
                case OBJ_FFI_CALLBACK: {
                    void* trampoline = ((ObjFFICallback*)obj)->trampoline;
                    printf("<callback %p>", trampoline);
                    break;
                }
                case OBJ_FILE: {
                    printf("<file>");
                    break;
                }
                case OBJ_SOCKET: {
                    ObjSocket* sock = (ObjSocket*)obj;
                    printf("<Socket fd=%d>", (int)sock->fd);
                    break;
                }
                default:
                    printf("<object>");
                    break;
            }
            break;
        }
    }
}

static void print_array_internal(ObjArray* arr) {
    if (!print_enter_container(arr)) return;
    printf("[");
    for (int i = 0; i < arr->count; i++) {
        print_value_quoted(arr->elements[i]);
        if (i < arr->count - 1) {
            printf(", ");
        }
    }
    printf("]");
    print_leave_container();
}

static void print_dict_internal(ObjDict* dict) {
    if (!print_enter_container(dict)) return;
    printf("{");
    int printed = 0;

    // 优先使用插入顺序数组
    for (int i = 0; i < dict->order_count; i++) {
        Value order_key = dict->order[i];
        if (val_is_null(order_key)) continue;
        // 检查键是否仍然存在（未被删除）
        Value value = dict_get(dict, order_key);
        if (!dict_has(dict, order_key)) continue;

        // 整数键：**照常打印**，不再跳过。
        //   ★ 2026-10-24 改（顺序 + 丢键一起修）：
        //     原来这里无条件 `if (val_is_int(order_key)) continue;`，指望下面的
        //     「array[0..asize) 循环」补上。但 object_dict.c 的稀疏保护会把
        //     「> asize*2 且 > 64」的 int 键挪进哈希部分 ⇒ 两个循环都不打 ⇒ 静默丢键
        //     （实测 d[0]=0; d[65]=65 ⇒ {0: 0}）。
        //     而 order 数组本来就是**插入序**（len() / keys() 都靠它，实测完整）
        //     ⇒ 直接以 order 为准打印：既不丢键，顺序也回到插入序 ✓
        //     （下面那段 array 循环已删，见注释）
        //
        // ★ 2026-11-16：删掉"跳过纯数字字符串键"的遗留逻辑。
        //   它原本配合上面那段 array 循环（把 int 键当数组下标打，怕重复），
        //   但那段循环已经在 2026-10-24 删掉 ⇒ 这段只剩副作用：
        //   `print({"123": 1, "a": 2})` ⇒ `{a: 2}`（**静默丢键**），
        //   `print({"": 5})` ⇒ `{}`（空串循环 0 次 ⇒ is_numeric 仍为 1 ⇒ 也被丢）。
        //   而 `len()` / `keys()` / `jsons.encode` 都完整 ⇒ 只有 print 一条路丢数据，
        //   调试时看到 `{}` 完全误导。现在一律照 order 全打（int 键也是 `1: 100`）。

        if (printed > 0) {
            printf(", ");
        }
        // 输出键名
        if (val_is_obj(order_key) && val_as_obj(order_key)->type == OBJ_STRING) {
            ObjString* ks = (ObjString*)val_as_obj(order_key);
            fwrite(ks->chars, 1, ks->len, stdout);
            printf(": ");
        } else {
            ObjString* ks = dict_key_to_string(order_key);
            if (ks) {
                fwrite(ks->chars, 1, ks->len, stdout);
            }
            printf(": ");
        }
        print_value_quoted(value);
        printed++;
    }

    // ★ 2026-10-24：**不再遍历 array[0..asize)**。
    //   order 数组是插入序、且包含全部键（len()/keys() 都基于它，实测各写入路径都完整），
    //   上面那段已经把数组部分的 int 键一并打了；再走 array 会**重复打印**。
    //   ⚠ 如果以后有"只写 array 不写 order"的路径，这里会漏 —— 但那种路径本身就是 bug。

    printf("}");
    print_leave_container();
}

// 核心：打印值到 stdout（带空格分隔，线程安全）
static void print_values_core(int argCount, Value* args, int addNewline) {
    // 确保输出锁已初始化
    io_init_output_mutex();

    // 加锁，确保完整的一行输出不会被其他线程打断
    platform_mutex_lock(&g_output_mutex);

    for (int i = 0; i < argCount; i++) {
        print_value_internal(args[i]);
        if (i < argCount - 1) {
            printf(" ");
        }
    }
    if (addNewline) {
        printf("\n");
    }
    fflush(stdout);  // 确保立即输出

    // 解锁
    platform_mutex_unlock(&g_output_mutex);
}

// 核心：读取用户输入
static ObjString* read_input_core(void) {
    char buffer[BUFFER_XLARGE];
    if (fgets(buffer, sizeof(buffer), stdin) == NULL) {
        return str_copy("", 0);
    }

    // 去掉换行符
    size_t len = strlen(buffer);
    if (len > 0 && buffer[len - 1] == '\n') {
        buffer[len - 1] = '\0';
        len--;
    }

    return str_copy(buffer, (int)len);
}

// ==================== 全局函数适配器层 ====================

// print(...) - 全局打印函数，自动换行
static Value native_print(int argCount, Value* args) {
    print_values_core(argCount, args, 1);
    return val_null();
}

// printf(...) - 全局打印函数，不换行
static Value native_printf(int argCount, Value* args) {
    print_values_core(argCount, args, 0);
    return val_null();
}

// input(prompt) - 全局输入函数
static Value native_input(int argCount, Value* args) {
    if (argCount > 1) {
        // 运行时错误
        return val_null();
    }

    if (argCount > 0) {
        print_value_internal(args[0]);
        // ★ 2026-12-06：提示**必须立刻可见**。stdout 接管道/重定向时是全缓冲
        //   （只有接终端才是行缓冲），不 flush 的话提示要等程序结束才出来 ——
        //   LenoIDE 里实测：程序明明在等输入，终端却一片空白，用户还以为卡住了；
        //   用户先敲的字反而出现在提示前面（`12` 然后 `请输入一个数字12`）。
        //   print 那条路径本来就有 fflush，input 这条漏了。
        fflush(stdout);
    }

    return val_obj((Object*)read_input_core());
}

// ==================== 初始化 ====================

void io_init_globals(void) {
    // 注册全局 print 函数（返回 null/void，可变参数，0~∞）
    // ⚠ 原来写的是 TYPE_ANY —— 与**本行注释**（"返回 null/void"）不一致：实现就是 `return val_null()`
    //   ⇒ 标 `TYPE_NULL`（v3.2.6）。标 any 的后果是 `var x = print(...)` 推出 any 而不是 null。
    vm_register_native("print", native_print, TYPE_NULL, TYPE_UNKNOWN, NATIVE_VARARG(0, NATIVE_ARITY_ANY, 0, NULL, TYPE_ANY));

    // 注册全局 printf 函数（返回 null/void，可变参数，0~∞）
    vm_register_native("printf", native_printf, TYPE_NULL, TYPE_UNKNOWN,
                       NATIVE_VARARG(0, NATIVE_ARITY_ANY, 0, NULL, TYPE_ANY));

    // 注册全局 input 函数（返回 string，0 或 1 个参数；那个可选参数是**提示文案**：string）
    //   (2026-10-02) 类型随注册**一次给全**：原先 `vm_register_native` 对 arity == -1 会整份忽略
    //   param_types，必须再调 `native_set_builtin_vararg_params` 补声明（两步式）⇒ 该接口已删 ✓
    TypeKind input_params[] = {TYPE_STRING};
    vm_register_native("input", native_input, TYPE_STRING, TYPE_UNKNOWN,
                       NATIVE_VARARG(0, 1, 1, input_params, TYPE_STRING));
}

// 初始化 io 模块（import io 时调用）
void io_init_module(void) {
    // 注册 io.print 方法（模块名，方法名，函数指针，参数数量，返回类型，返回元素类型，参数类型数组）
    // 返回类型 `null`（v3.2.6）：实现是 `return val_null()`（只打印、不产生值）⇒ 别再说它是 any。
    native_register_module_method("io", "print", native_print, &NATIVE_T_NULL, NATIVE_VARARG(0, NATIVE_ARITY_ANY, 0, NULL, TYPE_ANY));

    // 注册 io.printf 方法（模块名，方法名，函数指针，参数数量，返回类型，返回元素类型，参数类型数组）
    native_register_module_method("io", "printf", native_printf, &NATIVE_T_NULL, NATIVE_VARARG(0, NATIVE_ARITY_ANY, 0, NULL, TYPE_ANY));

    // 注册 io.input 方法（模块名，方法名，函数指针，参数数量，返回类型，返回元素类型，参数类型数组）
    // 参数类型 string（v3.2.8，同全局内置那处）：可选参数是提示文案 ⇒ 别再留成 any。
    //   ⚠ 可变参数方法的 param_types **由注册后的 `native_set_method_vararg_params` 声明**
    //     （注册时的实参对它整份忽略 —— 实例二十三的口径）。
    TypeKind input_params[] = {TYPE_STRING};
    native_register_module_method("io", "input", native_input, &NATIVE_T_STRING, NATIVE_VARARG(0, 1, 1, input_params, TYPE_STRING));
}
