#include "include/native.h"
#include <string.h>
#include <stdio.h>
#include <limits.h>

// ==================== 辅助函数 ====================

// 值比较统一使用 value_shallow_equal（定义在 leno_value.h）
static inline int values_equal(Value a, Value b) {
    return value_shallow_equal(a, b);
}

// ==================== 核心方法实现 ====================

static Value arr_len(int argc, Value* args) {
    (void)argc;
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);
    return val_int(arr->count);
}

// ★ 2026-10-24：**const 深保护的运行期那一半** —— 只读对象拒绝一切原地修改。
//   背景：const A = [1,2]; tryMut(A) 里函数体拿到的是形参（不是 const）⇒ 编译期拦不住 ✗
//   （round8 N14）。现在 const 声明处会给对象打 OBJ_FLAG_READONLY（OP_LOCK_REF），
//   所有 mutator 走这一个宏检查。
//   ⚠ 只放 mutator：len/has/copy/map/filter/flatten/sum/join/reduce/index_of 都是只读操作 ✓
#define ARR_REJECT_READONLY()                                                          \
    do {                                                                              \
        if (obj_is_immutable(args[0])) {                                              \
            native_throw_error(immutable_msg(args[0], "const 数组不可修改（const 是**整体不可变**：需要可变数组请声明为 var）")); \
            return val_null();                                                        \
        }                                                                             \
    } while (0)
static Value arr_add(int argc, Value* args) {
    (void)argc;
    ARR_REJECT_READONLY();
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);
    if (arr->count >= arr->capacity) {
        if (!arr_grow(arr)) {
            return val_null();
        }
    }
    arr->elements[arr->count++] = args[1];
    gc_write_barrier((Object*)arr, args[1]);
    return val_int(arr->count);
}

// 数组缩容公共函数
// 当使用率低于 25% 时，缩容到 50% 容量
// 成功返回 1，失败返回 0（但不影响操作）
static int array_shrink(ObjArray* arr) {
    // 缩容条件：使用率 < 25% 且容量 > 16
    if (arr->count < arr->capacity / 4 && arr->capacity > 16) {
        int new_capacity = arr->capacity / 2;
        if (new_capacity < 16) new_capacity = 16;
        // 确保至少能容纳当前元素
        if (new_capacity < arr->count) new_capacity = arr->count;
        
        size_t old_size = (size_t)arr->capacity * sizeof(Value);
        size_t new_size = (size_t)new_capacity * sizeof(Value);
        
        Value* new_elements = (Value*)realloc(arr->elements, new_size);
        if (!new_elements) {
            // 缩容失败不是致命错误，继续用原内存
            return 0;
        }
        
        gc_track_memory((Object*)arr, old_size, new_size);
        arr->elements = new_elements;
        arr->capacity = new_capacity;
        return 1;
    }
    return 0;
}

// arr.sum() / arrays.sum(arr) —— 数字数组求和（2026-10-01 新增）
//   返回 **float**（与 `maths.max/min` 同族，规格与实现同源 ✓）；要整数写 `_int(xs.sum())` ✓
//     ⚠ 为什么不"全整数就给 int"：那样**返回规格没法诚实**（规格只能标一个类型），
//       标 ANY 又会让 `int total = xs.sum()` 编不过、标 INT 则含小数时等于说谎 ✗
//       ⇒ 统一 float，把转换交给调用点，是这里唯一不撒谎的写法 ✓
//   元素不是数字 ⇒ **抛错并指出第几个**（不默默跳过 —— 静默错数据比报错难查得多 ✗）
//   ⚠ 不配套做 `sorted` / 数组版 `min`/`max`：前者 `arr.copy().sort()` 已能表达、
//     后者 `maths.min/max(...)` 已有 ⇒ 再加就是同一件事两种写法 ✗（见 LenoDocsSrc/site/module_arrays.html ✓）
static Value arr_sum(int argc, Value* args) {
    (void)argc;
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);
    double acc = 0.0;

    for (int i = 0; i < arr->count; i++) {
        Value v = arr->elements[i];
        if (val_is_int(v)) {
            acc += (double)val_as_int(v);
        } else if (val_is_bigint(v)) {
            acc += (double)bigint_to_int64(val_as_bigint(v));
        } else if (val_is_num(v)) {          // float
            acc += val_as_num(v);
        } else {
            char msg[128];
            snprintf(msg, sizeof(msg),
                     "sum 只能用于数字数组（第 %d 个元素不是数字）", i);
            native_throw_error(msg);
            return val_null();
        }
    }
    return val_float(acc);
}

static Value arr_pop(int argc, Value* args) {
    (void)argc;
    ARR_REJECT_READONLY();
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);
    if (arr->count == 0) return val_null();
    Value result = arr->elements[--arr->count];
    // 尝试缩容
    array_shrink(arr);
    return result;
}

static Value arr_insert(int argc, Value* args) {
    (void)argc;
    ARR_REJECT_READONLY();
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);
    // ⚠ 不能先 `(int)val_as_num(...)`：int48 的值 > INT32_MAX 时 `(int)` 是 UB（实测
    //   变成 INT_MIN）⇒ `insert(4294967296, x)` 被当成"负数"插到**头部**（应插末尾）。
    //   先按 int64 取，算好再收窄（2026-11-30 修）。
    int64_t idx = val_is_bigint(args[1]) ?
                  bigint_to_int64(val_as_bigint(args[1])) :
                  (int64_t)val_as_num(args[1]);
    if (idx < 0) idx = (int64_t)arr->count + idx + 1;
    if (idx < 0) idx = 0;
    if (idx > arr->count) idx = arr->count;
    int index = (int)idx;
    if (arr->count >= arr->capacity) {
        if (!arr_grow(arr)) {
            return val_null();
        }
    }
    for (int i = arr->count; i > index; i--) {
        arr->elements[i] = arr->elements[i - 1];
    }
    arr->elements[index] = args[2];
    gc_write_barrier((Object*)arr, args[2]);
    arr->count++;
    return val_int(arr->count);
}

static Value arr_remove(int argc, Value* args) {
    (void)argc;
    ARR_REJECT_READONLY();
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);
    // 同 arr_insert：先按 int64 取索引，避免 int48 > INT32_MAX 时 `(int)` 的 UB（2026-11-30 修）
    int64_t idx = val_is_bigint(args[1]) ?
                  bigint_to_int64(val_as_bigint(args[1])) :
                  (int64_t)val_as_num(args[1]);
    if (idx < 0) idx = (int64_t)arr->count + idx;
    if (idx < 0 || idx >= arr->count) {
        native_throw_error("remove() 索引越界");
        return val_null();
    }
    int index = (int)idx;
    Value removed = arr->elements[index];
    // 使用 memmove 优化内存移动（处理重叠区域）
    if (index < arr->count - 1) {
        memmove(&arr->elements[index], &arr->elements[index + 1],
                (arr->count - index - 1) * sizeof(Value));
    }
    arr->count--;
    // 尝试缩容
    array_shrink(arr);
    return removed;
}

static Value arr_has(int argc, Value* args) {
    (void)argc;
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);
    for (int i = 0; i < arr->count; i++) {
        if (values_equal(arr->elements[i], args[1])) {
            return val_bool(1);
        }
    }
    return val_bool(0);
}

// 使用公共的 value_copy 函数（定义在 native.c 中）
// 该函数递归处理数组、字典、结构体等引用类型的深拷贝

static Value arr_copy(int argc, Value* args) {
    (void)argc;
    ObjArray* source = (ObjArray*)val_as_obj(args[0]);
    ObjArray* copy = (ObjArray*)gc_alloc(sizeof(ObjArray), OBJ_ARRAY);
    if (!copy) return val_null();
    copy->count = source->count;
    copy->capacity = source->count;
    copy->elements = NULL;
    copy->type_info = source->type_info ? type_copy(source->type_info) : NULL;
    if (source->count > 0) {
        copy->elements = (Value*)malloc(source->count * sizeof(Value));
        if (!copy->elements) {
            native_throw_error("数组拷贝内存分配失败");
            return val_null();
        }
        // 深拷贝每个元素
        for (int i = 0; i < source->count; i++) {
            copy->elements[i] = value_copy(source->elements[i]);
        }
        // 跟踪非 GC 内存
        gc_track_memory((Object*)copy, 0, source->count * sizeof(Value));
    }
    return val_obj((Object*)copy);
}

// flatten：`Array[Array[T]]` 压成 `Array[T]`（只压一层；非数组元素原样保留）
static Value arr_flatten(int argc, Value* args) {
    (void)argc;
    ObjArray* src = (ObjArray*)val_as_obj(args[0]);
    if (!src) return val_null();

    int total = 0;
    for (int i = 0; i < src->count; i++) {
        Value v = src->elements[i];
        if (val_is_obj(v) && val_as_obj(v)->type == OBJ_ARRAY) {
            ObjArray* inner = (ObjArray*)val_as_obj(v);
            total += inner ? inner->count : 0;
        } else {
            total += 1;
        }
    }

    ObjArray* out = (ObjArray*)gc_alloc(sizeof(ObjArray), OBJ_ARRAY);
    if (!out) return val_null();
    out->count = 0;
    out->capacity = total > 0 ? total : 8;
    out->type_info = NULL;
    out->elements = (Value*)malloc(out->capacity * sizeof(Value));
    if (!out->elements) return val_null();
    gc_track_memory((Object*)out, 0, out->capacity * sizeof(Value));

    for (int i = 0; i < src->count; i++) {
        Value v = src->elements[i];
        if (val_is_obj(v) && val_as_obj(v)->type == OBJ_ARRAY) {
            ObjArray* inner = (ObjArray*)val_as_obj(v);
            if (!inner) continue;
            for (int k = 0; k < inner->count; k++) {
                Value e = inner->elements[k];
                if (out->count >= out->capacity) {
                    int nc = out->capacity * 2;
                    Value* ne = (Value*)realloc(out->elements, nc * sizeof(Value));
                    if (!ne) return val_null();
                    gc_track_memory((Object*)out, out->capacity * sizeof(Value), nc * sizeof(Value));
                    out->elements = ne;
                    out->capacity = nc;
                }
                out->elements[out->count++] = e;
                gc_write_barrier((Object*)out, e);
            }
        } else {
            if (out->count >= out->capacity) {
                int nc = out->capacity * 2;
                Value* ne = (Value*)realloc(out->elements, nc * sizeof(Value));
                if (!ne) return val_null();
                gc_track_memory((Object*)out, out->capacity * sizeof(Value), nc * sizeof(Value));
                out->elements = ne;
                out->capacity = nc;
            }
            out->elements[out->count++] = v;
            gc_write_barrier((Object*)out, v);
        }
    }
    return val_obj((Object*)out);
}

static Value arr_clear(int argc, Value* args) {
    (void)argc;
    ARR_REJECT_READONLY();
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);

    // 计算旧内存大小用于跟踪
    size_t old_size = (size_t)arr->capacity * sizeof(Value);
    
    // 释放元素数组内存
    if (arr->elements) {
        free(arr->elements);
        arr->elements = NULL;
    }
    
    // 重置数组状态
    arr->count = 0;
    arr->capacity = 0;
    
    // 跟踪内存变化
    gc_track_memory((Object*)arr, old_size, 0);
    
    // 返回数组自身，支持链式调用
    return args[0];
}

// ==================== 新增方法 ====================

static Value arr_index_of(int argc, Value* args) {
    (void)argc;
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);
    for (int i = 0; i < arr->count; i++) {
        if (values_equal(arr->elements[i], args[1])) {
            return val_int(i);
        }
    }
    return val_int(-1);
}

static Value arr_last_index_of(int argc, Value* args) {
    (void)argc;
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);
    for (int i = arr->count - 1; i >= 0; i--) {
        if (values_equal(arr->elements[i], args[1])) {
            return val_int(i);
        }
    }
    return val_int(-1);
}

static Value arr_reverse(int argc, Value* args) {
    (void)argc;
    ARR_REJECT_READONLY();
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);
    int left = 0;
    int right = arr->count - 1;
    while (left < right) {
        Value temp = arr->elements[left];
        arr->elements[left] = arr->elements[right];
        arr->elements[right] = temp;
        left++;
        right--;
    }
    return args[0];
}

// `call_closure` 定义在本文件靠后处，但比较器排序（下面）要用 ⇒ 前向声明
static int call_closure(Value callee, int arg_count, Value* args, Value* out);

// 排序比较函数
static int value_compare_for_sort(const void* a, const void* b) {
    Value va = *(Value*)a;
    Value vb = *(Value*)b;
    
    // 处理数字类型 (VAL_INT 和 VAL_FLOAT 都使用 as.num)
    if ((val_is_int(va) || val_is_float(va)) &&
        (val_is_int(vb) || val_is_float(vb))) {
        double da = val_as_num(va);
        double db = val_as_num(vb);
        if (da < db) return -1;
        if (da > db) return 1;
        return 0;
    }
    
    // 处理字符串类型
    if (val_is_obj(va) && val_is_obj(vb) &&
        val_as_obj(va)->type == OBJ_STRING && val_as_obj(vb)->type == OBJ_STRING) {
        ObjString* sa = (ObjString*)val_as_obj(va);
        ObjString* sb = (ObjString*)val_as_obj(vb);
        return strcmp(sa->chars, sb->chars);
    }
    
    // 不同类型，按类型排序
    if (val_get_type(va) != val_get_type(vb)) {
        return (int)val_get_type(va) - (int)val_get_type(vb);
    }
    
    return 0;
}

// ★ 2026-11-08：**自定义比较器排序** `arr.sort(cmp)` / `arrays.sort(arr, cmp)`。
//
//   此前 `sort()` 只吃 0 参，想按"时长 / 大小 / 名字长度"这类业务字段排序只能手写 ——
//   实测 LenoMusic 有三处（`player.leno` 的 `lrc_sort` / `insert_sorted`、
//   `search_page.leno` 的去重+插入排序），Aria 也有。这是评估文档 §2.3 记的真实缺口。
//
//   契约：`cmp(a, b)` 返回 **int**，负数 ⇒ a 排前、0 ⇒ 相等、正数 ⇒ b 排前
//   （与 C `qsort` / Java `Comparator` 同口径）。
//
// 三个实现要点：
//   ① 用**归并排序**而不是 qsort：要稳定（相等元素保持原顺序，业务排序几乎总需要），
//      而且 qsort 无法携带上下文（回调得走全局变量，递归实现本来就更清楚）。
//   ② 排序前把元素**复制**到 malloc 缓冲：回调里可能 `arr.add()` / `arr.clear()`
//      （实测这类"边排边改"最容易写出），直接操作 `arr->elements` 会在 realloc 后野指针。
//   ③ GC 是**标记-清除、不移动对象**（src/gc.c）⇒ 回调期间持有的 Value 副本安全。
// ★ 2026-11-15：比较器改成**线程局部**。此前是普通 static —— 两个线程同时 `sort(比较器)`
//   时后一个会把前一个的 g_sort_cmp 覆盖掉 ⇒ 前一个线程**用别人的比较器排序**（静默错序，
//   比较器签名不同时还会把错类型的 Value 交给回调 ⇒ 崩）。与 regexs 的内存池同一条教训。
static _Thread_local Value g_sort_cmp = {0};   // 排序期间的比较器（非递归调用时置 null）
// ★ 2026-11-15：比较器返回**非数字**（bool / string / …）时只报一次错，随后按"相等"走完。
//   此前一律 `return 0` ⇒ 所有比较都"相等" ⇒ **排序整体静默失效**（实测
//   `a.sort(func(int x, int y) { return x < y })` 返回后 a 仍是 [3, 1, 2] —— 不报错、不排序 ✗）。
static _Thread_local int g_sort_cmp_failed = 0;
// ★ 2026-11-15：比较器**中途抛异常**时也停下并保持原数组（此前归并已把 buf 排了一半，
//   写回后调用方在 catch 里看到的是**半排序**的中间态：实测 [5,3,1,4,2] ⇒ [3,5,1,2,4] ✗）。
static _Thread_local int g_sort_cmp_threw = 0;

static int sort_cmp_via_callback(Value a, Value b) {
    Value cargs[2];
    cargs[0] = a;
    cargs[1] = b;
    Value r = val_int(0);
    if (!call_closure(g_sort_cmp, 2, cargs, &r)) {   // 回调抛异常 ⇒ 记账（异常已在 VM 里）
        g_sort_cmp_threw = 1;
        return 0;
    }
    if (g_sort_cmp_failed || g_sort_cmp_threw) return 0;
    // 接受 int / float / bigint；返回值语义：<0 前、0 等、>0 后
    if (val_is_int(r)) {
        // ★ 2026-11-30：用 int64 判符号。原 `(int)` 会把 2^32 这类大返回值截成 0
        //   ⇒ 比较器返回"很大正数"被当成"相等"，排序静默失效。
        int64_t c = val_as_int(r);
        return c < 0 ? -1 : (c > 0 ? 1 : 0);
    }
    if (val_is_float(r)) {
        double d = val_as_num(r);
        return d < 0 ? -1 : (d > 0 ? 1 : 0);
    }
    if (val_is_bigint(r)) {
        double d = bigint_to_double(val_as_bigint(r));
        return d < 0 ? -1 : (d > 0 ? 1 : 0);
    }
    // 非数字 ⇒ **响亮失败**（此前静默当"相等" ⇒ 排序整体不生效，实测难察觉）
    g_sort_cmp_failed = 1;
    native_throw_error("sort 比较器必须返回数字（负数 ⇒ 排前、0 ⇒ 相等、正数 ⇒ 排后）；"
                       "返回 bool / string 会让排序静默失效 —— 请写 "
                       "return if a < b then -1 else (if a > b then 1 else 0)");
    return 0;
}

static void merge_sort_rec(Value* a, Value* tmp, int n) {
    if (n < 2) return;
    int mid = n / 2;
    merge_sort_rec(a, tmp, mid);
    merge_sort_rec(a + mid, tmp, n - mid);
    int i = 0, j = mid, k = 0;
    while (i < mid && j < n) {
        // `<= 0` ⇒ 取左侧（**稳定**：相等时保持原序）
        if (sort_cmp_via_callback(a[j], a[i]) < 0) tmp[k++] = a[j++];
        else                                       tmp[k++] = a[i++];
    }
    while (i < mid) tmp[k++] = a[i++];
    while (j < n)   tmp[k++] = a[j++];
    memcpy(a, tmp, sizeof(Value) * (size_t)n);
}

static Value arr_sort(int argc, Value* args) {
    ARR_REJECT_READONLY();
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);
    if (arr->count > 1) {
        // 无比较器（或第二个实参不是对象）⇒ 走原来的内置比较，行为一字不变
        if (argc < 2 || !val_is_obj(args[1])) {
            qsort(arr->elements, arr->count, sizeof(Value), value_compare_for_sort);
            return args[0];
        }
        int n = arr->count;
        Value* buf = (Value*)malloc(sizeof(Value) * (size_t)n);
        Value* tmp = (Value*)malloc(sizeof(Value) * (size_t)n);
        if (!buf || !tmp) { free(buf); free(tmp); return val_null(); }
        memcpy(buf, arr->elements, sizeof(Value) * (size_t)n);

        Value saved = g_sort_cmp;
        g_sort_cmp = args[1];
        g_sort_cmp_failed = 0;
        g_sort_cmp_threw = 0;
        merge_sort_rec(buf, tmp, n);
        int cmp_failed = g_sort_cmp_failed;
        int cmp_threw = g_sort_cmp_threw;
        g_sort_cmp = saved;
        g_sort_cmp_failed = 0;
        g_sort_cmp_threw = 0;

        // 回调里可能删过元素 ⇒ 只写回 min(当前count, 原count) 个
        // 比较器返回了非数字（已报错）/ 回调抛异常（异常已在 VM 里）⇒ **不写回**，
        // 数组保持原样（不留半排序的中间态）
        int m = (cmp_failed || cmp_threw) ? 0 : ((arr->count < n) ? arr->count : n);
        if (m > 0) memcpy(arr->elements, buf, sizeof(Value) * (size_t)m);
        free(buf);
        free(tmp);
    }
    return args[0];
}

// 把单个元素按 join 的口径转成字符串（返回 malloc 串，*out_len 写长度）。
//   标量走就地格式化（int/float/bool/null）；bigint 走十进制展开（2026-11-30 修）。
//   ★ 2026-12-03（压测）：**对象元素**（struct / Array / Dict…）改走 value_to_string，
//     与 `_str` / 字符串拼接同一口径 —— 此前一律 "[object]"，join 出来静默丢光内容。
static char* arr_join_part(Value v, int* out_len) {
    if (val_is_obj(v) && val_as_obj(v)->type == OBJ_STRING) {
        ObjString* s = (ObjString*)val_as_obj(v);
        char* r = (char*)malloc((size_t)s->len + 1);
        if (r) { memcpy(r, s->chars, (size_t)s->len); r[s->len] = '\0'; }
        *out_len = s->len;
        return r;
    }
    char tmp[64];
    int n = 0;
    if (val_is_int(v)) {
        n = snprintf(tmp, sizeof(tmp), "%lld", (long long)val_as_int(v));
    } else if (val_is_bigint(v)) {
        char* bs = bigint_to_string(val_as_bigint(v));
        *out_len = bs ? (int)strlen(bs) : 0;
        return bs;
    } else if (val_is_float(v)) {
        val_format_float(val_as_num(v), tmp, sizeof(tmp));
        n = (int)strlen(tmp);
    } else if (val_is_bool(v)) {
        n = snprintf(tmp, sizeof(tmp), "%s", val_as_bool(v) ? "true" : "false");
    } else if (val_is_null(v)) {
        n = snprintf(tmp, sizeof(tmp), "null");
    } else {
        // ★ 2026-12-03（压测）：struct / Array / Dict 等对象此前一律 "[object]" ——
        //   文档写的是"自动转字符串"，而 `_str` 能给出 `P{x=1}` / `[1, 2]`；
        //   两套口径不一致 ⇒ join 出来的内容静默丢光。这里复用 value_to_string
        //   （返回 malloc 串、调用方负责 free，正好符合本函数的契约）。
        char* s = value_to_string(v);
        if (s) {
            *out_len = (int)strlen(s);
            return s;
        }
        n = snprintf(tmp, sizeof(tmp), "[object]");
    }
    char* r = (char*)malloc((size_t)n + 1);
    if (r) { memcpy(r, tmp, (size_t)n); r[n] = '\0'; }
    *out_len = n;
    return r;
}

static Value arr_join(int argc, Value* args) {
    (void)argc;
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);

    const char* sep = "";
    int sep_len = 0;
    if (argc > 1 && val_is_obj(args[1]) && val_as_obj(args[1])->type == OBJ_STRING) {
        ObjString* sep_str = (ObjString*)val_as_obj(args[1]);
        sep = sep_str->chars;
        sep_len = sep_str->len;
    }

    // ★ 2026-11-30 修：原实现"每项按 32 字节估长、再用 64 字节栈缓冲格式化"，
    //   · bigint 落到 "[object]"（bigint 是 OBJ，走了未知分支）；
    //   · 2^200 这类 60+ 位的 bigint 会超出 32 字节预算 ⇒ **堆缓冲区溢出**。
    //   改为逐项生成（长度按实际值累加），再一次性拼接。
    int n = arr->count;
    char** parts = (char**)malloc(sizeof(char*) * (size_t)(n > 0 ? n : 1));
    int* lens = (int*)malloc(sizeof(int) * (size_t)(n > 0 ? n : 1));
    if (!parts || !lens) {
        free(parts); free(lens);
        native_throw_error("内存分配失败");
        return val_null();
    }

    long long total = 0;
    for (int i = 0; i < n; i++) {
        int len = 0;
        parts[i] = arr_join_part(arr->elements[i], &len);
        lens[i] = parts[i] ? len : 0;
        total += lens[i];
        if (i < n - 1) total += sep_len;
        if (total > INT_MAX) {
            for (int j = 0; j <= i; j++) free(parts[j]);
            free(parts); free(lens);
            native_throw_error("结果字符串太长");
            return val_null();
        }
    }

    char* result = (char*)malloc((size_t)total + 1);
    if (!result) {
        for (int j = 0; j < n; j++) free(parts[j]);
        free(parts); free(lens);
        native_throw_error("内存分配失败");
        return val_null();
    }

    int pos = 0;
    for (int i = 0; i < n; i++) {
        if (lens[i] > 0) {
            memcpy(result + pos, parts[i], (size_t)lens[i]);
            pos += lens[i];
        }
        free(parts[i]);
        if (i < n - 1 && sep_len > 0) {
            memcpy(result + pos, sep, (size_t)sep_len);
            pos += sep_len;
        }
    }
    result[pos] = '\0';
    free(parts);
    free(lens);

    ObjString* result_str = str_copy(result, pos);
    free(result);
    return val_obj((Object*)result_str);
}

// 辅助函数：调用 Leno 函数/闭包
//   成功：返回 1，回调返回值写到 *out
//   失败：返回 0，且**保留** vm.has_exception（回调里抛的异常）—— 调用方必须**立刻 return**，
//         让异常沿 C 栈回到原生边界（OP_MODULE_CALL 的 throw_pending_exception）再统一派发。
//   ⚠ 修前这里是 `has_exception = 0; exception = null;`：既**吞掉**异常，又掩盖了
//     "异常已经被内层解释器跳进外层 catch 执行过一遍" 的帧错位（那是进程随机崩的根因）。
static int call_closure(Value callee, int arg_count, Value* args, Value* out) {
    VM* vm_ptr = current_exec_vm ? current_exec_vm : &vm;
    int saved_sp = vm_ptr->sp;
    int saved_frame_cnt = vm_ptr->frame_cnt;

    // 压入参数（从第一个参数开始）
    for (int i = 0; i < arg_count; i++) {
        vm_stack_push(vm_ptr, args[i]);
    }
    // 压入被调用者
    vm_stack_push(vm_ptr, callee);

    // ★ 2026-10-02 统一：line 传真值（native_get_current_line() = 触发本回调的脚本行）。
    //   此前写死 0 ⇒ 回调里抛出的**裸消息**异常（native_throw_error 那类）会带上 line=0，
    //   报错变成"file:0:"、位置与 [位置] 块对不上 ✗
    int call_result = vm_call_value(callee, arg_count, native_get_current_line());

    vm_ptr->sp = saved_sp;
    if (call_result != 1) {
        // 异常退出：回调帧没走正常返回路径 ⇒ 手动把帧数恢复；异常**原样留着**（不清）
        vm_ptr->frame_cnt = saved_frame_cnt;
        *out = val_null();
        return 0;
    }
    *out = vm_ptr->last_return_value;
    return 1;
}

static Value arr_map(int argc, Value* args) {
    (void)argc;
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);
    Value fn = args[1];

    ObjArray* result = (ObjArray*)gc_alloc(sizeof(ObjArray), OBJ_ARRAY);
    if (!result) return val_null();
    result->count = 0;
    result->capacity = arr->count > 0 ? arr->count : 8;
    result->elements = (Value*)malloc(result->capacity * sizeof(Value));
    if (!result->elements) return val_null();
    result->type_info = NULL;
    gc_track_memory((Object*)result, 0, result->capacity * sizeof(Value));

    // ★ 2026-11-22（压测）：**回调里会触发 GC** —— `result` 只有 C 局部变量引用它，
    //   GC 一跑就被当垃圾回收，之后 `result->elements[...] = …` 是 UAF。
    //   实测：`a.map(func(int x, int _i) { a.add(99)  return x * 2 })` 直接 **0xC0000005**。
    //   （`a.add` 会分配内存 ⇒ 触发 GC ⇒ 把还没交出去的 result 收掉）
    //   ⇒ 循环前先登记成根，**所有出口都要 pop** ✓
    Value result_val = val_obj((Object*)result);
    gc_push_root(&result_val);

    for (int i = 0; i < arr->count; i++) {
        Value call_args[2];
        call_args[0] = arr->elements[i];
        call_args[1] = val_int(i);
        Value mapped = val_null();
        // 回调里抛异常 ⇒ 立刻 return（异常挂在 vm 上），别继续拿"半成品"结果
        if (!call_closure(fn, 2, call_args, &mapped)) {
            gc_pop_root();
            return val_null();
        }
        if (result->count >= result->capacity) {
            int new_cap = result->capacity * 2;
            Value* new_elems = (Value*)realloc(result->elements, new_cap * sizeof(Value));
            if (!new_elems) {
                gc_pop_root();
                return val_null();
            }
            gc_track_memory((Object*)result, result->capacity * sizeof(Value), new_cap * sizeof(Value));
            result->elements = new_elems;
            result->capacity = new_cap;
        }
        result->elements[result->count++] = mapped;
        gc_write_barrier((Object*)result, mapped);
    }

    gc_pop_root();
    return result_val;
}

static Value arr_filter(int argc, Value* args) {
    (void)argc;
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);
    Value fn = args[1];

    ObjArray* result = (ObjArray*)gc_alloc(sizeof(ObjArray), OBJ_ARRAY);
    if (!result) return val_null();
    result->count = 0;
    result->capacity = arr->count > 0 ? arr->count : 8;
    result->elements = (Value*)malloc(result->capacity * sizeof(Value));
    if (!result->elements) return val_null();
    result->type_info = NULL;
    gc_track_memory((Object*)result, 0, result->capacity * sizeof(Value));

    // ★ 2026-11-22（压测）：同 map —— 回调会分配/触发 GC，`result` 必须自保（实测 filter
    //   回调里 `b.remove(0)` 也会 0xC0000005）。所有出口都要 gc_pop_root ✓
    Value result_val = val_obj((Object*)result);
    gc_push_root(&result_val);

    for (int i = 0; i < arr->count; i++) {
        Value call_args[2];
        call_args[0] = arr->elements[i];
        call_args[1] = val_int(i);
        Value pred = val_null();
        if (!call_closure(fn, 2, call_args, &pred)) {   // 回调抛异常 ⇒ 上抛
            gc_pop_root();
            return val_null();
        }
        if (val_is_bool(pred) && val_as_bool(pred)) {
            if (result->count >= result->capacity) {
                int new_cap = result->capacity * 2;
                Value* new_elems = (Value*)realloc(result->elements, new_cap * sizeof(Value));
                if (!new_elems) {
                    gc_pop_root();
                    return val_null();
                }
                gc_track_memory((Object*)result, result->capacity * sizeof(Value), new_cap * sizeof(Value));
                result->elements = new_elems;
                result->capacity = new_cap;
            }
            result->elements[result->count++] = arr->elements[i];
            gc_write_barrier((Object*)result, arr->elements[i]);
        }
    }

    gc_pop_root();
    return result_val;
}

static Value arr_reduce(int argc, Value* args) {
    (void)argc;
    ObjArray* arr = (ObjArray*)val_as_obj(args[0]);
    Value fn = args[1];

    // ★ 2026-11-03：**有初值时空数组直接返回初值**（标准 reduce 语义）。
    //   原来先判 `arr->count == 0` 就抛错，于是 `[].reduce(f, 42)` 报
    //   「reduce() 不能在空数组上调用」—— 明明给了兜底值，用户会觉得莫名其妙
    //   （Python 的 functools.reduce(f, [], 42) 就是 42）。
    Value acc;
    int start_idx;
    if (argc > 2) {
        acc = args[2];
        start_idx = 0;
    } else {
        if (arr->count == 0) {
            native_throw_error("reduce() 不能在空数组上调用（既没有初值，也没有首元素可用）");
            return val_null();
        }
        acc = arr->elements[0];
        start_idx = 1;
    }

    for (int i = start_idx; i < arr->count; i++) {
        Value call_args[3];
        call_args[0] = acc;
        call_args[1] = arr->elements[i];
        call_args[2] = val_int(i);
        Value next = val_null();
        if (!call_closure(fn, 3, call_args, &next)) return val_null();   // 回调抛异常 ⇒ 上抛
        acc = next;
    }

    return acc;
}

// ==================== 初始化 ====================

// ---- "元素类型跟第 0 个实参走"的返回规格（2026-09-27）----
//   arrays 里 7 个方法的返回类型**由入参决定**：copy/clear/reverse/sort/filter 返回
//   `Array[T]`、pop/remove 直接返回 `T`（T = 入参的元素类型）。写成 `Array[any]`/`any` 会把元素
//   类型丢掉；写成具体类型（`Array[int]`）更是错的（会拒绝 `Array[DirEntry]`）⇒ 用关系型标签声明。
//   ⚠ map/reduce 不在此列：它们的类型取决于**回调的返回类型**，属另一族标签（暂保持 any）。
//   （规格本身已上提为预制 `NATIVE_T_ARG0_ELEM` / `NATIVE_T_ARR_ARG0_ELEM`，见 native.h ——
//    这样 rands / sockets 等模块用同一份，不必各抄一份可能漂的副本。）

void arrays_init_module(void) {
    TypeKind len_params[] = {TYPE_ARRAY};
    native_register_module_method("arrays", "len", arr_len, &NATIVE_T_INT, NATIVE_FIXED(len_params));

    TypeKind add_params[] = {TYPE_ARRAY, TYPE_ANY};
    native_register_module_method("arrays", "add", arr_add, &NATIVE_T_INT, NATIVE_FIXED(add_params));

    TypeKind pop_params[] = {TYPE_ARRAY};
    native_register_module_method("arrays", "pop", arr_pop, &NATIVE_T_ARG0_ELEM, NATIVE_FIXED(pop_params));

    TypeKind insert_params[] = {TYPE_ARRAY, TYPE_INT, TYPE_ANY};
    native_register_module_method("arrays", "insert", arr_insert, &NATIVE_T_INT, NATIVE_FIXED(insert_params));

    TypeKind remove_params[] = {TYPE_ARRAY, TYPE_INT};
    native_register_module_method("arrays", "remove", arr_remove, &NATIVE_T_ARG0_ELEM, NATIVE_FIXED(remove_params));

    TypeKind has_params[] = {TYPE_ARRAY, TYPE_ANY};
    native_register_module_method("arrays", "has", arr_has, &NATIVE_T_BOOL, NATIVE_FIXED(has_params));

    TypeKind copy_params[] = {TYPE_ARRAY};
    native_register_module_method("arrays", "copy", arr_copy, &NATIVE_T_ARR_ARG0_ELEM, NATIVE_FIXED(copy_params));

    TypeKind clear_params[] = {TYPE_ARRAY};
    native_register_module_method("arrays", "clear", arr_clear, &NATIVE_T_ARR_ARG0_ELEM, NATIVE_FIXED(clear_params));

    // 新增方法注册
    TypeKind index_of_params[] = {TYPE_ARRAY, TYPE_ANY};
    native_register_module_method("arrays", "index_of", arr_index_of, &NATIVE_T_INT, NATIVE_FIXED(index_of_params));

    TypeKind last_index_of_params[] = {TYPE_ARRAY, TYPE_ANY};
    native_register_module_method("arrays", "last_index_of", arr_last_index_of, &NATIVE_T_INT, NATIVE_FIXED(last_index_of_params));

    TypeKind reverse_params[] = {TYPE_ARRAY};
    native_register_module_method("arrays", "reverse", arr_reverse, &NATIVE_T_ARR_ARG0_ELEM, NATIVE_FIXED(reverse_params));

    TypeKind sort_params[] = {TYPE_ARRAY};
    native_register_module_method("arrays", "sort", arr_sort, &NATIVE_T_ARR_ARG0_ELEM, NATIVE_FIXED(sort_params));

    // sum：数字数组求和（2026-10-01）。返回 **FLOAT**（与 maths.max/min 同族，规格与实现同源 ✓）
    //   为什么不按"全整数给 int"：规格只能标一个类型 —— 标 ANY 会让 `int t = xs.sum()` 编不过，
    //   标 INT 又对含小数的数组说谎 ✗ ⇒ 统一 FLOAT，转换交给调用点（`_int(xs.sum())`）✓
    TypeKind sum_params[] = {TYPE_ARRAY};
    native_register_module_method("arrays", "sum", arr_sum, &NATIVE_T_FLOAT, NATIVE_FIXED(sum_params));

    TypeKind join_params[] = {TYPE_ARRAY, TYPE_STRING};
    native_register_module_method("arrays", "join", arr_join, &NATIVE_T_STRING, NATIVE_FIXED(join_params));

    // 函数式方法
    TypeKind map_params[] = {TYPE_ARRAY, TYPE_FUNCTION};
    // map/reduce 的返回规格 = **回调的返回类型**（⓪ 族声明化，2026-09-28）：ARG_CB_RET 节点
    //   由语义层通用推断点解析（推闭包函数体 / 取命名函数声明返回），此前的语义层 if 链已删 ✓
    native_register_module_method("arrays", "map", arr_map, &NATIVE_T_ARR_CB_RET1, NATIVE_FIXED(map_params));

    TypeKind filter_params[] = {TYPE_ARRAY, TYPE_FUNCTION};
    native_register_module_method("arrays", "filter", arr_filter, &NATIVE_T_ARR_ARG0_ELEM, NATIVE_FIXED(filter_params));

    TypeKind flatten_params[] = {TYPE_ARRAY};
    native_register_module_method("arrays", "flatten", arr_flatten, &NATIVE_T_ARR_ARG0_ELEM2, NATIVE_FIXED(flatten_params));

    TypeKind reduce_params[] = {TYPE_ARRAY, TYPE_FUNCTION, TYPE_ANY};
    // ★ 2026-11-03：initial 是**可选**（arr_reduce 内部 `argc > 2` 才使用初始值；文档也写"可选"）
    //   原先写 NATIVE_FIXED ⇒ 语义层按 3 个实参硬校验，`arrays.reduce(nums, fn)` 直接报
    //   「期望 3, 实际 2」✗。改成 VARARG，min=2 / max=3，前 3 个仍按表查类型。
    native_register_module_method("arrays", "reduce", arr_reduce, &NATIVE_T_ARG_REDUCE12,
                                  NATIVE_VARARG(2, 3, 3, reduce_params, TYPE_ANY));
}

void arrays_init_instance_methods(void) {
    array_init_methods();
    array_register_method("len", make_native(arr_len,    1, "len"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));

    TypeKind add_params[] = {TYPE_ANY};
    array_register_method("add", make_native(arr_add,    2, "add"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED(add_params));

    array_register_method("pop", make_native(arr_pop,    1, "pop"), TYPE_ANY, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    native_register_instance_method_return_spec("Array", "pop", &NATIVE_T_ARG0_ELEM);

    TypeKind insert_params[] = {TYPE_INT, TYPE_ANY};
    array_register_method("insert", make_native(arr_insert, 3, "insert"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED(insert_params));

    TypeKind remove_params[] = {TYPE_INT};
    array_register_method("remove", make_native(arr_remove, 2, "remove"), TYPE_ANY, TYPE_UNKNOWN, NATIVE_FIXED(remove_params));
    native_register_instance_method_return_spec("Array", "remove", &NATIVE_T_ARG0_ELEM);

    TypeKind has_params[] = {TYPE_ANY};
    array_register_method("has", make_native(arr_has,    2, "has"), TYPE_BOOL, TYPE_UNKNOWN, NATIVE_FIXED(has_params));

    array_register_method("copy", make_native(arr_copy,   1, "copy"), TYPE_ARRAY, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    native_register_instance_method_return_spec("Array", "copy", &NATIVE_T_ARR_ARG0_ELEM);

    array_register_method("clear", make_native(arr_clear,  1, "clear"), TYPE_ARRAY, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    native_register_instance_method_return_spec("Array", "clear", &NATIVE_T_ARR_ARG0_ELEM);

    // 新增实例方法注册
    TypeKind index_of_params[] = {TYPE_ANY};
    array_register_method("index_of", make_native(arr_index_of,     2, "index_of"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED(index_of_params));

    TypeKind last_index_of_params[] = {TYPE_ANY};
    array_register_method("last_index_of", make_native(arr_last_index_of, 2, "last_index_of"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED(last_index_of_params));

    array_register_method("reverse", make_native(arr_reverse,      1, "reverse"), TYPE_ARRAY, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    native_register_instance_method_return_spec("Array", "reverse", &NATIVE_T_ARR_ARG0_ELEM);

    // ★ 2026-11-08：比较器可选（实例形态实参不含接收者 ⇒ 0 或 1 个）
    //   `arr.sort()` 走内置比较、`arr.sort(cmp)` 走回调；参数类型仍限定 FUNCTION
    //   ⇒ `arr.sort(123)` 照样报「期望 'func'，但传入 'int'」✓
    {
        TypeKind sortcmp_params[] = {TYPE_FUNCTION};
        array_register_method("sort", make_native(arr_sort, NATIVE_ARITY_VARARG, "sort"),
                              TYPE_ARRAY, TYPE_UNKNOWN,
                              NATIVE_VARARG(0, 1, 1, sortcmp_params, TYPE_ANY));
    }
    native_register_instance_method_return_spec("Array", "sort", &NATIVE_T_ARR_ARG0_ELEM);

    // sum：实例形态（接收者就是第 0 个实参）⇒ 返回规格 FLOAT，与模块形态**同一口径** ✓
    array_register_method("sum", make_native(arr_sum,          1, "sum"), TYPE_FLOAT, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));

    TypeKind join_params[] = {TYPE_STRING};
    array_register_method("join", make_native(arr_join,         2, "join"), TYPE_STRING, TYPE_UNKNOWN, NATIVE_FIXED(join_params));

    // 函数式实例方法
    TypeKind map_params[] = {TYPE_FUNCTION};
    array_register_method("map", make_native(arr_map,          2, "map"), TYPE_ARRAY, TYPE_UNKNOWN, NATIVE_FIXED(map_params));

    TypeKind filter_params[] = {TYPE_FUNCTION};
    array_register_method("filter", make_native(arr_filter,       2, "filter"), TYPE_ARRAY, TYPE_UNKNOWN, NATIVE_FIXED(filter_params));
    native_register_instance_method_return_spec("Array", "filter", &NATIVE_T_ARR_ARG0_ELEM);

    array_register_method("flatten", make_native(arr_flatten,     1, "flatten"), TYPE_ARRAY, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    native_register_instance_method_return_spec("Array", "flatten", &NATIVE_T_ARR_ARG0_ELEM2);

    TypeKind reduce_params[] = {TYPE_FUNCTION, TYPE_ANY};
    // ★ 2026-11-03：与模块形态同因 —— initial 可选（实例形态实参不含接收者 ⇒ min=1/max=2）
    array_register_method("reduce", make_native(arr_reduce, NATIVE_ARITY_VARARG, "reduce"),
                          TYPE_ANY, TYPE_UNKNOWN, NATIVE_VARARG(1, 2, 2, reduce_params, TYPE_ANY));
    // map/reduce 实例规格（⓪ 族声明化）：接收者=0、回调=1、init=2 ⇒ 语义层通用推断点解析 ✓
    native_register_instance_method_return_spec("Array", "map", &NATIVE_T_ARR_CB_RET1);
    native_register_instance_method_return_spec("Array", "reduce", &NATIVE_T_ARG_REDUCE12);
}
