#ifndef LENO_VALUE_H
#define LENO_VALUE_H

#include <stdio.h>
#include <math.h>          // llround（val_int_from_double：maths.*i 家族的统一取值口径）
#include "leno_types.h"
#include "platform_thread.h"
// maths 纯数值函数的**唯一实现**（native 与 OP_MATH_FAST 共用，见该文件头说明）
#include "leno_math_inline.h"

// 线程局部存储定义（需要在 GC 声明之前）
#ifndef THREAD_LOCAL
#define THREAD_LOCAL __thread
#endif

// ============================================================================
// GC 对象系统
// ============================================================================

// 对象类型枚举
typedef enum {
    OBJ_STRING,
    OBJ_ARRAY,
    OBJ_DICT,
    OBJ_RANGE,      // 范围对象 (start:end)
    OBJ_CLOSURE,
    OBJ_FUNCTION,
    OBJ_NATIVE,
    OBJ_BIGINT,     // 大整数对象
    OBJ_UPVALUE,    // Upvalue 对象
    OBJ_MODULE,     // 模块对象
    OBJ_BOUND_METHOD, // 绑定方法对象
    OBJ_FILE,       // 文件对象
    OBJ_STRUCT_DEF,  // 结构体定义
    OBJ_STRUCT,      // 结构体实例
    OBJ_FACE_DEF,    // face 定义
    OBJ_ENUM_DEF,    // enum 定义
    OBJ_CSTRUCT_DEF,       // C 布局结构体定义
    OBJ_CSTRUCT,           // C 布局结构体实例
    OBJ_CSTRUCT_ARRAY_VIEW, // C 布局结构体数组字段视图
    OBJ_CSTRUCT_ARRAY,     // C 布局结构体数组（批量操作）
    OBJ_COROUTINE,         // 协程对象
    OBJ_FUTURE,     // Future 对象
    OBJ_FFI_LIBRARY, // FFI 库对象
    OBJ_FFI_POINTER, // FFI 指针对象
    OBJ_FFI_CALLBACK, // FFI 回调对象
    OBJ_THREAD,     // 线程对象
    OBJ_CHANNEL,    // Channel 对象
    OBJ_SOCKET,       // Socket 对象
    OBJ_ATOMIC,       // 原子整数（2026-11-26）：跨线程**共享**的可变状态
    OBJ_NONE,       // 无效/空类型标记
    OBJ_INT,        // int 类型标记（内联缓存用）
    OBJ_FLOAT,      // float 类型标记（内联缓存用）
} ObjType;

// 对象标志位
// 位分配（见 gc.c 的小对象池）：0x0F = 池 size-class 索引、0x80 = 池化位；
// 0x40 = 「已在 remembered set 中」——用于写屏障入集的 O(1) 去重（§8.71）。
// 该位由 gc_alloc 保证清零（新对象 obj->flags = pooled_flags 是赋值）。
// ★ 2026-11-27：**frozen**（冻结共享对象，见 LenoDocsSrc/大对象零拷贝共享设计.md）
//   为什么要这个位：冻结对象不属于任何线程堆，跨线程传递只加引用计数；
//   它必须**永远只读**，而编译期只认得静态类型 ⇒ `any` 路径要靠这一位兜底。
//   ⚠ 位选 0x10，**不能**用 0x01 —— 低 4 位是池化 size-class 索引
//     （`GC_POOL_CLASS_MASK 0x0F`，见 gc.c:371）⇒ 任何奇数 class 的池化小对象都会
//     被误判成 frozen（实测：全量断言 88 个失败，全是"数组不可修改"）。
//     0x01 原名 OBJ_FLAG_INTERNED、全仓从未使用，但它同样与 class 索引冲突，别复用。
#define OBJ_FLAG_FROZEN 0x10
#define OBJ_FLAG_IN_REMSET 0x40
// ★ 2026-10-24：**只读对象**（`const A = [...]` / `const s = new S()` 创建的那些）。
//   为什么要运行期标记：const 的语义是"整体不可变"，但编译期只认得"变量符号" ——
//   容器一旦传给函数（`tryMut(A)`），函数体里的形参不是 const ⇒ 照样改得动 ✗。
//   现在 const 声明处给对象打这个位，所有 mutator（数组 add/remove/sort…、字典 set/remove…、
//   OP_INDEX_SET / OP_SET_FIELD）都查一次 ⇒ 别名也改不动 ✓
//   ⚠ 位选 0x20：0x01=interned、0x40=rem-set、0x80=池化、低 4 位是池化 class 索引 ⇒ 只剩 0x20 空着
#define OBJ_FLAG_READONLY 0x20

// 对象是否被标为只读的判定见下面（Value 的 typedef 在本文件更靠后，函数不能放这里）。
#define GEN_YOUNG 0
#define GEN_OLD   1

typedef struct Object {
    ObjType type;
    // ★ 2026-11-27：**冻结图的对象引用计数**（0 = 普通对象，不是冻结对象）。
    //   为什么能白拿：type(4B) 与 next(8B) 之间本来有 4 字节对齐空洞
    //   ⇒ 塞在这里 sizeof(Object) 在 64 位下**不变**（下方有编译期断言钉住）。
    //   语义：>0 只对 `OBJ_FLAG_FROZEN` 的对象有意义（父→子边 + 每个 VM 的注册表各一份）；
    //         普通对象恒为 0，GC 的 sweep/晋升路径完全不看它。
    int32_t refcnt;
    struct Object* next;
    int marked;
    uint8_t flags;
    uint8_t generation;
    uint8_t survived;
    // ★ 2026-11-15：**对象所属线程的序号**（跨堆写入检测用；0 = 主线程）。
    //   为什么能白拿：上面 4 个 uint8_t 之后正好有 1 字节对齐填充（size 需要 8 对齐），
    //   加在这里 sizeof(Object) 不变。每个线程一个 VM ⇒ VM.thread_serial 在分配时抄进来。
    //   用途：模块级 var 是**全线程共享的同一份槽**；把"本线程堆的对象"写进去，
    //   本线程退出/GC 后那个槽就是悬空引用（读到残值）。module.c 的 module_set_var 用它判。
    uint8_t owner_thread;
    size_t size;
} Object;

// ★ 2026-11-27：`refcnt` 必须落进 type 之后的对齐空洞 ⇒ 64 位下 Object 仍是 32 字节。
//   本仓 -std=c99（无 _Static_assert），用负长度数组做编译期断言。
//   只对 64 位断言：32 位下 type(4)+refcnt(4) 没有空洞，Object 会从 20 长到 24 —— 本仓不构建 32 位。
typedef char leno_object_layout_check[
    (sizeof(void*) != 8 || sizeof(Object) == 32) ? 1 : -1];

// 前向声明
struct VM;
struct Chunk;
typedef struct ObjCStructDef ObjCStructDef;   // 定义在后面（ObjFFIPointer 要存 elem_cdef）

// FFI 指针对象（提前定义，供 val_is_truthy 使用）
typedef struct ObjFFIPointer {
    Object header;
    void* ptr;                         // 原始指针
    size_t size;                       // 指向的内存大小（字节），0 表示未知
    // ★ 2026-11-12：**实际分配大小**（仅 owned 指针有意义）。
    //   为什么和 size 分开：`ffi.bind_size(p, n)` 会把 size 改成用户声明的大小
    //   （用于越界检查），而 `ffi.free` 的**尾部哨兵**必须按真实分配大小定位 ——
    //   否则收紧 size 后哨兵检查会读到缓冲区中间，误报「堆缓冲区溢出」。
    size_t alloc_size;
    int owned;                         // 是否由我们分配（1=是，0=否）
    int freed;                         // 是否已释放（防止 double-free 和 use-after-free）
    // ★ 2026-12-04（压测）：非拥有指针（`cstruct.to_ptr()` / 字段地址 `&f`）的**宿主回指**。
    //   为什么：这类 Ptr 的 ptr 指向宿主内存，而宿主 `free()/free_all()` 只置自己的 data=NULL，
    //   该 Ptr 完全察觉不到 ⇒ `var raw = p.to_ptr(); p.free(); ffi.read_int(raw, 0)` **静默
    //   读到已释放内存**（实测垃圾值 -1484744951）。有了回指，读取前先问宿主是否还活着。
    //   owner_kind：0=无宿主，1=ObjCStruct，2=ObjCStructArray。
    //   ⚠ 这是**对象引用** ⇒ GC 必须 mark（gc.c 的 OBJ_FFI_POINTER 分支），否则"丢掉宿主只留
    //     Ptr"时宿主被回收，回指本身又成 UAF。
    Object* owner_obj;
    int owner_kind;
    TypeKind element_type;             // Ptr[T] 中 T 的类型，TYPE_PTR 表示未指定（通用 Ptr）
    // ★ 2026-11-12（内联下标）：元素宽度**预计算**（0 = 未知）。
    //   为什么：`p[i]` 原来每次都跨 TU 调 `ffi_read_at/write_at`，那边要重新 switch
    //   element_type 算 sizeof(T)。把宽度在**标注时**算好存这里，VM 就能对常见标量
    //   做内联 load/store（见 07_collections.inc 的 PTR_INLINE 宏），省一次函数调用
    //   + 一次 switch。0 表示未知 ⇒ 一律回落原路径，语义不受影响。
    int elem_size;
    // ★ 2026-11-11：元素是 **cstruct** 时解析出的定义（`Ptr[V3]`）。
    //   为什么单独存：read_at 要按它算元素大小并造视图，而规格里的 struct 名字是
    //   **chunk 常量索引**，ffi 层没有 chunk 上下文 ⇒ 在标注时（VM 有 chunk）就解析好。
    //   ⚠ GC 必须 mark（gc.c 的 OBJ_FFI_POINTER 分支）。
    ObjCStructDef* elem_cdef;
    // ★ 2026-11-12：`Ptr[Ptr[cstruct]]`（二级指针指向结构体数组）时，**内层**那级
    //   cstruct 的定义。为什么单独存：`pp[0]` 读出来的是 `Ptr[V3]`，它的 elem_cdef
    //   需要从 pp 的规格里拿 —— 而规格里的名字是 chunk 常量索引，read_at 在 ffi 层
    //   没有 chunk ⇒ 只能在标注时（VM 有 chunk）先解析好放这儿。
    //   ⚠ GC 必须 mark。
    ObjCStructDef* inner_cdef;
    // ★ 2026-11-11（Ptr 设计复查）：元素类型的**完整规格**（NULL = 只有上面那一层）。
    //   上面那个 TypeKind 只能表达一层，`Ptr[Ptr[u8]]` 的第二层（u8）就丢了。
    //   规格格式与 OP_TYPE_CHECK_SPEC 完全一致（见 codegen_expr.c 的 emit_type_spec /
    //   vm.c 的 type_spec_size），由 OP_SET_PTR_SPEC 写入（malloc 一份，随对象释放）。
    //   用途：`ffi.read_at` 读 PTR 元素时**剥一层**给新对象 ⇒ `pp[0]` 自带下一层类型，
    //   不必再靠 codegen 在每个"值落点"补标注。
    uint8_t* elem_spec;
} ObjFFIPointer;

// ============================================================================
// Value 系统（NaN-tagging 优化：Value = 8 字节）
// ============================================================================
//
// 位编码方案（64 位）：
//   浮点数：直接存储原始 IEEE 754 double
//   标签值：利用 NaN 空间编码类型和载荷
//     Bit 63:     1（符号位，所有标签值都置 1）
//     Bits 62-52: 0x7FF（NaN 指数，全 1）
//     Bit 51:     1（安静 NaN 位）
//     Bits 50-48: 类型标签（3 位）
//     Bits 47-0:  载荷（48 位）
//
// 类型标签：
//   000: NULL   - 载荷 = 0
//   001: FALSE  - 载荷 = 0
//   010: TRUE   - 载荷 = 0
//   011: INT    - 载荷 = 有符号 48 位整数（bits 47-0），溢出回绕
//   100: OBJ    - 载荷 = 48 位对象指针
//
// int 范围：[-2^47, 2^47-1] = [-140737488355328, 140737488355327]
// ============================================================================

typedef enum {
    VAL_NULL,
    VAL_INT,
    VAL_FLOAT,
    VAL_BOOL,
    VAL_OBJ,
} ValueType;

typedef uint64_t Value;

typedef struct ObjFFICallback {
    Object header;
    int callback_id;
    void* sig;
    void* trampoline;
    Value func_val;
} ObjFFICallback;

#define QNAN        ((uint64_t)0x7FF8000000000000ULL)
#define SIGN_BIT    ((uint64_t)0x8000000000000000ULL)
#define TAG_MASK    ((uint64_t)0x0007000000000000ULL)

#define TAG_NULL    ((uint64_t)0x0000000000000000ULL)
#define TAG_FALSE   ((uint64_t)0x0001000000000000ULL)
#define TAG_TRUE    ((uint64_t)0x0002000000000000ULL)
#define TAG_INT     ((uint64_t)0x0003000000000000ULL)
#define TAG_OBJ     ((uint64_t)0x0004000000000000ULL)

#define NULL_VAL    (QNAN | SIGN_BIT | TAG_NULL)
#define FALSE_VAL   (QNAN | SIGN_BIT | TAG_FALSE)
#define TRUE_VAL    (QNAN | SIGN_BIT | TAG_TRUE)

#define PAYLOAD_MASK ((uint64_t)0x0000FFFFFFFFFFFFULL)

static inline double bits_to_double(Value v) {
    double d;
    memcpy(&d, &v, sizeof(double));
    return d;
}

static inline Value double_to_bits(double d) {
    Value v;
    memcpy(&v, &d, sizeof(double));
    return v;
}

static inline int val_is_null(Value v) {
    return v == NULL_VAL;
}

static inline int val_is_bool(Value v) {
    return v == FALSE_VAL || v == TRUE_VAL;
}

static inline int val_is_int(Value v) {
    return (v & (QNAN | SIGN_BIT | TAG_MASK)) == (QNAN | SIGN_BIT | TAG_INT);
}

static inline int val_is_float(Value v) {
    return (v & (QNAN | SIGN_BIT)) != (QNAN | SIGN_BIT);
}

static inline int val_is_obj(Value v) {
    return (v & (QNAN | SIGN_BIT | TAG_MASK)) == (QNAN | SIGN_BIT | TAG_OBJ);
}

static inline ValueType val_get_type(Value v) {
    if (val_is_null(v)) return VAL_NULL;
    if (val_is_int(v)) return VAL_INT;
    if (val_is_float(v)) return VAL_FLOAT;
    if (val_is_bool(v)) return VAL_BOOL;
    if (val_is_obj(v)) return VAL_OBJ;
    return VAL_NULL;
}

static inline Value val_int(int64_t n) {
    return QNAN | SIGN_BIT | TAG_INT | ((uint64_t)n & PAYLOAD_MASK);
}

static inline Value val_float(double n) {
    Value v = double_to_bits(n);
    if ((v & (QNAN | SIGN_BIT)) == (QNAN | SIGN_BIT)) {
        v = QNAN;
    }
    return v;
}

static inline Value val_bool(int b) {
    return b ? TRUE_VAL : FALSE_VAL;
}

static inline Value val_null(void) {
    return NULL_VAL;
}

static inline Value val_obj(Object* obj) {
    return QNAN | SIGN_BIT | TAG_OBJ | (uint64_t)(uintptr_t)obj;
}

static inline int val_as_bool(Value v) {
    return v == TRUE_VAL;
}

// 48 位有符号整数，范围 [-2^47, 2^47-1]
#define INT48_SIGN_BIT  ((uint64_t)0x0000800000000000ULL)  // bit 47
#define INT48_MAX   ((int64_t)0x00007FFFFFFFFFFFULL)  // 2^47 - 1
#define INT48_MIN   ((int64_t)0xFFFF800000000000ULL)  // -2^47

// ★ 2026-10-03（与 Lua 5.5 对拍后的热路径微调，两个共用宏）：
//   ① `INT48_IN_RANGE(nv)`：把"两次有符号比较 + 两个分支"折成**一次无符号比较** ——
//      `(uint64_t)(nv - INT48_MIN) <= (uint64_t)(INT48_MAX - INT48_MIN)`。
//      减法按无符号回绕、定义明确，且 |nv| ≤ 2^48（两侧都是 int48 时）⇒ 不会 UB ✓
//   ② `VAL_INT48_PAYLOAD(v)`：**无分支**取出 NaN-boxed Value 的 int48 载荷 ——
//      `(int64_t)(payload << 16) >> 16`（算术右移即从 bit47 符号扩展），
//      替代 `val_as_int` 里那句 `if (payload & INT48_SIGN_BIT) payload |= 0xFFFF...` ✗
//   两者语义与各自替代的写法**逐条等价**（见 VM 侧的实测与断言护栏）
#define INT48_IN_RANGE(nv) \
    ((uint64_t)((int64_t)(nv) - INT48_MIN) <= (uint64_t)(INT48_MAX - INT48_MIN))
#define VAL_INT48_PAYLOAD(v) ((int64_t)((((uint64_t)(v)) & PAYLOAD_MASK) << 16) >> 16)

static inline int64_t val_as_int(Value v) {
    int64_t val = (int64_t)(v & PAYLOAD_MASK);
    // sign-extend from bit 47
    if (val & INT48_SIGN_BIT) {
        val |= 0xFFFF000000000000ULL;
    }
    return val;
}

static inline double val_as_double(Value v) {
    return bits_to_double(v);
}

static inline Object* val_as_obj(Value v) {
    return (Object*)(uintptr_t)(v & PAYLOAD_MASK);
}

// 对象是否被标为只读（`const A = [...]` / `const s = new S()` 创建的那些；非对象 ⇒ 0）。
//   判据唯一实现：VM 的写指令（OP_INDEX_SET 族 / OP_SET_FIELD）与 native 模块的
//   mutator（arrays.c / dicts.c 的宏）都调它 ✓
static inline int obj_is_readonly(Value v) {
    if (!val_is_obj(v)) return 0;
    return (val_as_obj(v)->flags & OBJ_FLAG_READONLY) != 0;
}

// ★ 2026-11-27：**写只读对象的统一文案**（NULL = 可写）。
//   为什么要单列一个函数：frozen 与 const 走的是两套位、却共用同一批写入口，
//   以前 native 侧（`s["f"]=v` / `jsons.fill` / `native_struct_set`）**根本没查** ——
//   实测 `jsons.fill(frozenStruct, d)` 把冻结实例的字**改掉了且不报错** ✗（真正的洞）。
static inline const char* obj_write_error_msg(Object* o) {
    if (!o) return NULL;
    if ((o->flags & OBJ_FLAG_FROZEN) != 0) {
        return "冻结对象（frozen）不可修改 —— 需要可变副本请用 _thaw() 复制一份";
    }
    if ((o->flags & OBJ_FLAG_READONLY) != 0) {
        return "const 对象不可修改（const 是**整体不可变**：需要可变对象请声明为 var）";
    }
    return NULL;
}

// ★ 2026-11-27：**冻结对象**（`_freeze()` 产生的共享只读图；见 LenoDocsSrc/大对象零拷贝共享设计.md）。
//   与 const 的 READONLY 位刻意分开：两者的生命周期与文案都不一样 ——
//     · const  = 「本堆里、只是不许写」，由 GC 正常回收；
//     · frozen = 「堆外共享区、跨线程零拷贝」，靠引用计数存活，GC 永不回收它。
//   判据唯一实现：写指令与 native mutator 都调 obj_is_immutable（= 两者之一）✓
static inline int obj_is_frozen(Value v) {
    if (!val_is_obj(v)) return 0;
    return (val_as_obj(v)->flags & OBJ_FLAG_FROZEN) != 0;
}

static inline int obj_is_immutable(Value v) {
    if (!val_is_obj(v)) return 0;
    return (val_as_obj(v)->flags & (OBJ_FLAG_READONLY | OBJ_FLAG_FROZEN)) != 0;
}

// 不可改写失败时的文案：frozen 要给出**可执行的解法**（_thaw），否则用户只能猜。
static inline const char* immutable_msg(Value v, const char* const_msg) {
    if (obj_is_frozen(v)) {
        return "冻结对象（frozen）不可修改 —— 需要可变副本请用 _thaw() 复制一份";
    }
    return const_msg;
}

static inline Value val_num(double n) {
    if (n == (int64_t)n && n >= (double)INT48_MIN && n <= (double)INT48_MAX) {
        return val_int((int64_t)n);
    } else {
        return val_float(n);
    }
}

static inline int val_is_truthy(Value v) {
    if (val_is_bool(v)) {
        return v == TRUE_VAL;
    }
    if (val_is_int(v)) {
        return val_as_int(v) != 0;
    }
    if (val_is_float(v)) {
        return val_as_double(v) != 0.0;
    }
    if (val_is_null(v)) {
        return 0;
    }
    if (val_is_obj(v) && val_as_obj(v)->type == OBJ_FFI_POINTER) {
        return ((ObjFFIPointer*)val_as_obj(v))->ptr != NULL;
    }
    if (val_is_obj(v) && val_as_obj(v)->type == OBJ_FFI_CALLBACK) {
        return ((ObjFFICallback*)val_as_obj(v))->trampoline != NULL;
    }
    return 1;
}

const char* val_to_string(Value v);
char* value_to_string(Value v);

// 浮点 -> 字符串：**最短往返**表示（9.7 -> "9.7"，而不是 "9.6999999999999993"）。
// 保证能 strtod 回读为同一个 double；整数值的浮点带 ".0"（1.0 不写成 1）。
// buf 由调用者提供；NaN/Inf 输出 "nan"/"inf"/"-inf"（不带 ".0"）。
void val_format_float(double v, char* buf, size_t size);

static inline int val_is_num(Value v) {
    return val_is_int(v) || val_is_float(v) ||
           (val_is_obj(v) && val_as_obj(v)->type == OBJ_BIGINT);
}

static inline double val_as_num(Value v) {
    if (val_is_int(v)) return (double)val_as_int(v);
    if (val_is_float(v)) return val_as_double(v);
    return 0.0;
}

static inline int val_is_string(Value v) {
    return val_is_obj(v) && val_as_obj(v)->type == OBJ_STRING;
}

TypeInfo* type_infer_from_value(Value* v);

// ============================================================================
// 具体对象类型
// ============================================================================

// 字符串对象
typedef struct {
    Object header;
    char* chars;
    int len;          // UTF-8 字节长度
    // Unicode 字符数（缓存，O(1) 访问）。**-1 = 还没算**（大块串惰性求值，见 str_char_len_of）
    //   ⇒ 除了 str_alloc / str_new 这些"产出方"，**读它一律走 str_char_len_of()**；
    //   直接读字段会拿到 -1，而 -1 会静默变成"长度 -1"（循环不进 / 切片空 / 索引越界）✗
    int char_len;
    // FNV-1a 哈希。**0 = 还没算**（同上，见 str_hash_of）
    //   ⇒ 比较/查表时"hash 为 0"只代表未知，**不能**当成"两串不相等"的判据 ✓
    uint32_t hash;
    // 实际分配的缓冲字节数。全模块**只有一个用途**：`capacity > len + 1` 表示"这块缓冲是
    //   本 VM 为自追加链特意预留的" ⇒ 允许原地追加（见 str_append_copy / OP_STR_APPEND）。
    //   其余所有创建路径都设成 `len + 1`（精确大小）⇒ 字面量、内化去重共享串、外部传入的串
    //   天然不可能被原地修改。gc_alloc 会清零 ⇒ 万一漏设也是 0（保守方向：不可追加）✓
    int capacity;
} ObjString;

// 数组对象
typedef struct {
    Object header;
    Value* elements;
    int count;
    int capacity;
    TypeInfo* type_info;  // 运行时类型信息，使用 TypeInfo 结构体，NULL 表示未设置
} ObjArray;

// 字典条目（使用开放寻址法的哈希表）
typedef struct {
    Value key;        // 键（支持 int/string/float/bool），NULL_VAL 表示空槽
    Value value;
    // ★ 2026-10-19：该键在 `order[]` 里的下标（-1 = 不在顺序表里）
    //   用途：`dict.remove` 要维护插入顺序，原来靠**线性扫描** order 数组找 key
    //   ⇒ 删除是 O(n)：10 万键删 5 万要 **4.0 秒** ✗。有下标后 swap-remove O(1) ✓
    int order_index;
} ObjDictEntry;

// 字典对象
// 使用数组+哈希混合结构，优化连续整数索引的访问性能
#define DICT_MAX_LOAD 0.75  // 哈希表最大负载因子
#define DICT_ARRAY_MAX_LOAD 0.75  // 数组部分最大负载因子

typedef struct {
    Object header;

    // 数组部分：存储连续整数索引 0..(asize-1) 的值
    // 使用数组可以 O(1) 直接访问，无需哈希计算
    Value* array;           // 数组部分
    int asize;              // 数组部分大小（实际分配的容量）
    int acount;             // 数组部分实际元素数量
    int last_index;         // 最后一个使用的数组索引（用于快速判断是否需要扩容）

    // 哈希部分：存储其他键（字符串、非连续整数等）
    ObjDictEntry* entries;  // 哈希表数组
    int count;              // 哈希表实际条目数（不包括 tombstone）
    int capacity;           // 哈希表容量
    int tombstone_count;    // tombstone 数量

    TypeInfo* type_info;    // 运行时类型信息（键值类型），NULL 表示未指定泛型类型

    // 插入顺序维护（用于保持输出顺序）
    Value* order;           // 插入顺序的键数组
    int order_count;        // 当前顺序数组元素数
    int order_capacity;     // 顺序数组容量

    // ★ 2026-10-19：数组部分的 order 下标（与 array 同长；-1 = 不在顺序表里）
    //   哈希部分的下标存在 ObjDictEntry.order_index 上；两边合起来让删除 O(1) ✓
    int* aorder;
} ObjDict;

// 函数对象
typedef struct {
    Object header;
    int arity;
    int upvalue_count;
    int local_count;  // 局部变量数量（包括参数和 callee）
    struct Chunk* chunk;
    char* name;
    void* module;  // 所属模块（如果是模块函数），使用 void* 避免循环依赖
    int has_try;  // 是否包含 try-catch-finally 语句
    TypeKind* param_types;  // 参数类型数组（可选，用于运行时类型检查）
    char** param_generic_names;  // 参数泛型类型参数名（如 "T", "K"），用于泛型方法参数类型检查
    int param_generic_count;     // 有泛型参数名的参数数量
    int type_param_count;        // 函数级泛型类型参数数量（如 func f[T] 的 type_param_count=1）
    char** type_param_names;     // 函数级泛型类型参数名称数组（如 ["T"] 或 ["K","V"]）
    char** type_param_constraints; // 函数级泛型类型参数约束 face 名数组（如 ["Comparable"]，NULL 表示无约束）
    int is_ctor;              // 是否是构造函数（用于 OP_RETURN 返回 self）
    int is_async;             // 是否是 async 函数 —— **运行期**判定"调用即建协程"用。
                              //   编译器只在静态能确定 callee 是 async 时发 OP_ASYNC_CALL，
                              //   而 `var f = some_async; f()`、把 async 函数当参数传、
                              //   绑定方法等写法静态判不出来 ⇒ 必须由虚拟机按本字段兜底，
                              //   否则函数体会被**同步执行**（返回值不是 Future，体里的 await
                              //   还会把当前协程的帧搞乱 ⇒ 静默无输出）。
    int return_count;         // 返回值个数（编译期统计；所有 return 个数一致时记录，
                               // 不一致或无法静态确定时为 -1。无 return 的函数为 0）
    TypeKind* return_types;    // 返回值类型数组（编译期从声明提取，长度=return_count；
                               // return_count<=0 时为 NULL。编译期已知，供调用点/工具链消费）
} ObjFunction;

// 原生函数类型
typedef Value (*NativeFn)(int argCount, Value* args);

// 原生函数对象
typedef struct {
    Object header;
    NativeFn function;
    int arity;
    char* name;
} ObjNative;

// Upvalue（运行时）
typedef struct Upvalue {
    Object header;
    Value* location;
    Value closed;
    struct Upvalue* next;
} Upvalue;

// 闭包对象
typedef struct ObjClosure {
    Object header;
    ObjFunction* function;
    Upvalue* upvalues[MAX_UPVALUES];
    int upvalue_count;
    int type_param_count;        // 泛型函数调用时传入的类型参数数量
    char** type_param_args;      // 泛型函数调用时传入的类型参数（如 ["int"] 或 ["float"]）
} ObjClosure;

// BigInt 对象（大整数）- 使用 base-1e9 存储，支持任意精度
// 每个 limb 存储 9 位十进制数 (0-999999999)，大幅减少内存占用
//
// ★ 小 bigint 的 limb **内联**在对象里（BIGINT_INLINE_LIMBS = 2，覆盖整个 int64 范围）：
//   原先每个 bigint 都是 gc_alloc(对象) + malloc(limb 数组) 两次分配，GC 时还要 free(limbs)。
//   而"值刚超过 int48"的 bigint（位运算/移位/加法的中间结果，crypto/hash/PRNG 里成千上万次）
//   正好只需要 2 个 limb ⇒ 每次分配都白搭一次 malloc/free。
//   实测（examples/crypto/pbkdf2.leno 的 SHA-256 主轮，每次调用约 420 次提升）：
//     `ux << 30` 这类移位结果超 int48 ⇒ 每次提升一次 malloc+free
//     ⇒ 寄存式比栈式慢 2.5x（栈式的 OP_SHL 直接 48 位截断、根本不提升）。
//   内联后 limbs 不再单独分配；limbs 仍可能指向**对象外**（bigint_view_from_int64 用栈上
//   stash 当 limbs），所以判断"是否要 free"只能比指针（见 gc.c 的 OBJ_BIGINT 释放）。
#define BIGINT_INLINE_LIMBS 2
typedef struct {
    Object header;
    uint32_t* limbs;   // 数字数组（小端序，limbs[0] 是最低位）
    int limb_count;    // limb 数量
    int is_negative;   // 是否为负数
    uint32_t inline_limbs[BIGINT_INLINE_LIMBS];  // limb_count <= 2 时 limbs 指向这里
} ObjBigInt;

// 导出名 -> 全局变量索引映射（用于运行时更新导出值）
typedef struct {
    char* name;
    int global_index;
} ExportGlobalMapping;

// ★ 2026-11-15：`thread_local var` 的槽位描述（下标 = 模块全局槽号）。
//   tls_id 是**进程内唯一**的线程局部槽位号（VM.tls_slots 的下标），在模块顶层执行
//   `OP_TLS_DECL` 时分配；kind 描述"别的线程首次访问时按什么新建默认值"。
//   为什么每个线程要能自己新建：声明处的初值只在**主线程**执行一次（模块顶层），
//   子线程从 `default` 建自己那份 —— 容器必须是**新对象**（不能跨堆共享）。
typedef struct {
    int tls_id;      // >= 0：本槽是 thread_local；-1：普通模块变量
    uint8_t kind;    // TLS_DEF_*（见 leno_vm.h）
    Value def;       // 标量 / 字符串默认值（TLS_DEF_ARRAY/DICT 不用，每线程新建空容器）
} TlsSlotInfo;

// 模块对象 - 包含模块级别的变量和函数
typedef struct {
    Object header;
    char* name;           // 模块名称（别名）
    char* source_path;    // 规范化绝对路径（与 loaded_modules 键一致，用于模块缓存与 MODULE_REF 匹配）
    Value* globals;       // 模块全局变量数组
    int global_count;     // 全局变量数量
    int global_capacity;  // 全局变量数组容量
    ObjDict* exports;     // 导出表（名称 -> 值）
    struct ModuleFrame* frame;  // 模块执行帧（运行时）
    char** native_imports;      // 引用的原生模块名列表
    int native_import_count;    // 原生模块引用数量
    struct Chunk* init_chunk;   // 模块初始化字节码（延迟到运行时执行）
    int initialized;            // 是否已在运行时初始化
    ExportGlobalMapping* export_mappings;  // 导出名 -> 全局变量索引映射
    int export_mapping_count;   // 导出映射数量
    // ★ 2026-10-24：**槽位 → 导出名**的反查表（下标 = 全局槽号；NULL = 该槽没导出）。
    //   为什么要它：跨模块读 `m.x` 走 exports 字典，而模块内部读写走 globals ⇒ 两份存储，
    //   exports 里那份是**初始化时的快照**（N1 的 P0）。现在 OP_SET_MODULE_VAR 写完
    //   globals 后按这张表顺手同步 exports，跨模块读到的就永远是**最新值** ✓
    //   建表时机：模块初始化末尾（由 export_mappings 反建，长度 = global_capacity）。
    //   ⚠ 存 ObjString* 而不是 char*：写路径每次都要用它当字典键，懒得反复 str_copy ✓
    ObjString** slot_export_names;
    int slot_export_cap;        // slot_export_names 的长度（= 建表时的 global_capacity）
    char** use_reexport_names;  // use 导入的需要 re-export 的类型名（运行时添加到 exports）
    int* use_reexport_kinds;    // use re-export 的类型种类（TYPE_ENUM, TYPE_STRUCT 等）
    int use_reexport_count;     // use re-export 数量
    // ★ 2026-11-15：`thread_local var` 槽位表（下标 = 模块全局槽号；NULL = 本模块没有）。
    //   读写模块变量时（OP_GET/SET_MODULE_VAR）按它分流到 **本线程** 的 VM.tls_slots。
    //   为什么挂在模块上而不是编译期常量表：模块对象是进程共享的，tls_id 只需分配一次，
    //   所有线程（含从 .lenb 加载的）都读同一份描述 ⇒ 不需要改序列化格式 ✓
    TlsSlotInfo* tls_slots;
    int tls_slot_cap;           // tls_slots 的长度（跟着 global_capacity 一起长）
} ObjModule;

// 绑定方法对象 - 将 receiver 和 method 绑定在一起
typedef struct {
    Object header;
    Value receiver;       // 接收者（如数组、字符串等）
    ObjNative* method;    // 方法（原生函数），非闭包方法时使用
    ObjClosure* closure;  // 闭包方法（用户自定义 struct 方法），非 NULL 时优先使用
} ObjBoundMethod;

// 范围对象
typedef struct {
    Object header;
    int64_t start;      // 起始值（int48，用 int64_t 容器存储，与 Leno int 模型对齐）
    int64_t end;        // 结束值（int48，用 int64_t 容器存储，与 Leno int 模型对齐）
    int inclusive;      // 是否包含结束值（1=包含，0=不包含）
} ObjRange;

// 文件对象
typedef struct {
    Object header;
    FILE* fp;           // C 标准库文件指针
    ObjString* path;    // 文件路径（使用 ObjString 便于 GC 管理）
    ObjString* mode;    // 打开模式（使用 ObjString 便于 GC 管理）
    int is_closed;      // 是否已关闭
} ObjFile;

// 跨平台 socket 类型（不依赖 winsock2.h，使用通用整数类型）
#ifdef _WIN32
    typedef uintptr_t socket_fd_t;
    #define INVALID_SOCKET_FD ((socket_fd_t)(~((uintptr_t)0)))
#else
    typedef int socket_fd_t;
    #define INVALID_SOCKET_FD (-1)
#endif

#define SOCKET_TYPE_TCP 1
#define SOCKET_TYPE_UDP 2

// Socket 对象
typedef struct {
    Object header;
    socket_fd_t fd;
    int type;           // SOCKET_TYPE_TCP 或 SOCKET_TYPE_UDP
    int is_connected;   // TCP 是否已连接
    int is_listening;   // TCP 是否在监听
    int is_nonblocking; // 是否非阻塞模式
    int last_error;     // 最后一次错误码
    // ★ 2026-12-31：TLS 状态（内置 tls 模块，src/module/tls/tls.c）
    //   为什么挂在 Socket 上而不是新造对象类型：sockets.c 的 send/recv/close/shutdown、
    //   sockets.select、fd()/from_fd() 等全都只认 Socket ⇒ 包一层 TLS 后**同一套 API 照用**
    //   （Python ssl.wrap_socket 的思路）。这里用 void* 而不是 OpenSSL 的类型：
    //   OpenSSL 是**运行期动态加载**的（不链接、不需要头文件），leno_value.h 不依赖它。
    //   tls_ssl != NULL 时 send/recv 走 SSL_write/SSL_read；GC 回收时 gc.c 调
    //   tls_socket_free_handles 释放这两个句柄（普通 socket 恒为 NULL，零开销）。
    void* tls_ssl;      // SSL*
    void* tls_ctx;      // SSL_CTX*（与 tls_ssl 同生共死，绑定在这个 socket 上）
} ObjSocket;

// ★ 2026-11-15：字段声明类型的**递归描述**（容器套容器用）。
//   为什么需要：此前的元数据只记"外层容器的直接元素 / 值类型"（Array 的 element_type、
//   Dict 的 dict_key_type / dict_value_type），再往里就不知道了 ⇒
//   `Dict[string, Array[int]]` 里 `["1", 2]` 的 `"1"` 会留在声明为 int 的数组里、
//   `Dict[string, Dict[string,int]]` 连外层都不校验（实测 `{"x":5}` 的 5 留在 Dict 字段里）✗
//   —— 静态类型说谎、运行期静默错值，与本项目"要么报错要么警告"的口径冲突。
//   现在每个 ARRAY / DICT 字段带一棵**声明类型树**（标量叶子 + 逐层容器），
//   `jsons.fill` 按树递归转换。
//   ⚠ 只在 ARRAY / DICT 字段上分配（其余字段为 NULL ⇒ jsons 走既有单层逻辑）。
typedef struct ContainerTypeMeta {
    TypeKind type;                      // 标量 / TYPE_ARRAY / TYPE_DICT / TYPE_STRUCT
    char* struct_name;                  // TYPE_STRUCT 时（其余 NULL）
    struct ContainerTypeMeta* element;  // TYPE_ARRAY 的元素
    struct ContainerTypeMeta* key;      // TYPE_DICT 的键
    struct ContainerTypeMeta* value;    // TYPE_DICT 的值
} ContainerTypeMeta;

// 结构体字段信息
typedef struct {
    char* name;         // 字段名称
    TypeKind type;      // 字段类型
    char* struct_type_name; // 嵌套 struct 类型名称（当 type == TYPE_STRUCT 时有效）
    Value default_value; // 字段默认值
    int has_default;    // 是否有默认值
    // Ptr[T] 中 T 的类型（type == TYPE_PTR_GENERIC 时有效）；
    // Array[T] 中 T 是 struct 时也置为 TYPE_STRUCT（2026-11-09，供 jsons.fill 构造元素）
    TypeKind element_type;
    // ★ 2026-11-09：`Array[T]` 里 T 是 **struct** 时的类型名（其余情况 NULL）。
    //   为什么需要：`jsons.fill(target, json)` 要按字段**声明类型**把 JSON 装进 struct，
    //   而 `Array[Item]` 的元素类型此前在运行时**根本没有记录** —— 实测 `element_type`
    //   读出来是 `TYPE_PTR`（未初始化的默认值），于是 `Array[Item]` 字段会被塞进
    //   `Array[Dict]`，字段的声明类型被静默破坏，直到第一次 `arr[0].field` 才报
    //   「字段访问需要结构体对象」（离病因很远）。
    //   数据来源链：AST `TypeInfo.element_type` → `ModuleStructField.element_struct_name`
    //   → **字节码**（codegen_stmt.c 的 OP_STRUCT_DEF 元数据）→ 本字段。
    //   ⚠ 改了字节码布局 ⇒ LENO_BIN_VERSION / LENO_MODCACHE_VERSION 已同步 bump。
    char* element_struct_name;
    // ★ 2026-11-15：`Dict[K, V]` 的键 / 值类型（供 `jsons.fill` 逐项转换用）。
    //   为什么必须（实测**静默错类型** ✗）：`Dict[string, string] meta = {}` 填
    //   `{"a": 1}` 时，运行时此前对字典整份"原样赋" ⇒ 字典里真的躺着一个 int，
    //   而字段静态类型是 string ⇒ 之后 `meta["a"].len()` 报「类型 object 上不存在方法」
    //   （离病因很远），更糟的是打印/拼接时看着像正常值。
    //   取值：未记录/非 Dict 字段 = TYPE_UNKNOWN（⇒ fill 保持原样，不误伤）。
    //   数据来源链与 element_type 完全同一条：AST `TypeInfo.key_type/value_type`
    //   → 字节码 / 序列化 → 本结构。
    TypeKind dict_key_type;
    TypeKind dict_value_type;
    char* dict_value_struct_name;   // V 是 struct 时的类型名（其余 NULL）
    // ★ 2026-11-15：ARRAY / DICT 字段的**完整声明类型树**（见上面 ContainerTypeMeta 的说明）。
    //   非容器字段为 NULL；有了它 `jsons.fill` 才能按内层类型递归转换（容器套容器）。
    //   生命周期：与 ObjStructDef 同寿（定义表是进程级的，不释放）。
    ContainerTypeMeta* container;
    int nullable;       // 可空字段标记：1=Type?，0=Type
} StructFieldInfo;

// 结构体方法信息
typedef struct {
    char* name;                    // 方法名称
    ObjFunction* func;             // 方法函数对象
    ObjClosure* closure;           // 预创建的闭包（优化用）
} StructMethodInfo;

// enum 成员信息
typedef struct {
    char* name;         // 成员名称
    int64_t value;      // 成员值（使用int64_t支持大整数）
} EnumMemberInfo;

// enum 定义对象
typedef struct {
    Object header;
    char* name;                    // enum 名称
    EnumMemberInfo* members;       // 成员信息数组
    int member_count;              // 成员数量
    ObjModule* owner;              // 声明来源模块（同 ObjStructDef::owner）
} ObjEnumDef;

// C 布局结构体字段信息
typedef struct {
    char* name;         // 字段名称
    TypeKind type;      // 字段类型
    int offset;         // 字段偏移量（字节）
    int size;           // 字段大小（字节）
    int array_dim;      // 数组维度（0 表示非数组，>0 表示数组大小）
    char* struct_name;  // 嵌套结构体类型名称（仅当 type == TYPE_CSTRUCT 时有效）
    TypeKind element_type;  // Ptr[T] 中 T 的类型（仅当 type == TYPE_PTR_GENERIC 时有效）
    // ★ 2026-11-12：位域（`u32 a : 3`）—— 位宽 0 表示普通字段；
    //   位域时 offset = 存储单元起始字节，bit_offset = 单元内位偏移（LSB 起）。
    int bit_offset;
    int bit_width;
} CStructFieldInfo;

// C 布局结构体字段哈希表条目
typedef struct CStructFieldHashEntry {
    char* name;                    // 字段名（key）
    int field_index;               // 字段在数组中的索引
    struct CStructFieldHashEntry* next;  // 链表处理冲突
} CStructFieldHashEntry;

// C 布局结构体定义对象（具名 tag：ObjFFIPointer 的 elem_cdef 要前置引用它）
typedef struct ObjCStructDef {
    Object header;
    char* name;                    // 结构体名称
    CStructFieldInfo* fields;      // 字段信息数组
    int field_count;               // 字段数量
    int total_size;                // 总大小（字节）
    int alignment;                 // 对齐要求（字节）
    bool is_packed;                 // 是否 packed（取消所有字段间 padding）
    int  explicit_align;            // 显式对齐要求（0 = 未指定）
    // 字段名哈希表（运行时 O(1) 查找）
    CStructFieldHashEntry** field_hash_table;  // 哈希表数组
    int field_hash_capacity;       // 哈希表容量
    ObjModule* owner;              // 声明来源模块（同 ObjStructDef::owner）
} ObjCStructDef;

// C 布局结构体数组对象（批量操作）
//   ⚠ 定义**必须**在 ObjCStruct 之前：元素视图要回指它（见 owner_arr）。
typedef struct {
    Object header;
    ObjCStructDef* def;            // 结构体定义
    uint8_t* data;                 // 原始内存数据（连续数组）；free 后置 NULL
    int count;                     // 数组元素个数；free 后置 0
    int element_size;              // 单个元素大小
} ObjCStructArray;

// C 布局结构体实例对象
//   ⚠ 用**具名** tag：下面的 parent_obj 要在结构体内部回指自己这一类（匿名结构体
//     在体内拿不到自己的 typedef 名，`unknown type name 'ObjCStruct'`）。
typedef struct ObjCStruct {
    Object header;
    ObjCStructDef* def;            // 结构体定义
    uint8_t* data;                 // 原始内存数据（按 C 布局）
    int owns_memory;               // 是否拥有内存（需要 free）
    // ★ 2026-11-11（奇葩组合压测）：该实例是某个 cstruct 数组的**元素视图**时指向它
    //   （NULL = 独立实例 / 拥有自己的内存）。
    //   为什么需要：`var e = a[0]` 之后 `a.free_all()`，视图的 data 就悬空了 ——
    //   实测再读 `e.x` **静默读到 1**（已释放内存未被覆盖，纯属运气，覆盖后就是垃圾）。
    //   有了回指，字段读写先问一句"父数组还活着吗"（`owner_arr->data == NULL` ⇒ 已释放），
    //   把 use-after-free 变成明确报错。
    //   ⚠ 它是一条**对象引用** ⇒ GC 必须 mark（gc.c 的 OBJ_CSTRUCT 分支），
    //     否则"丢掉数组只留视图"时父数组被回收，回指本身就成了 UAF。
    ObjCStructArray* owner_arr;
    // ★ 2026-11-11（第三轮压测）：嵌套 cstruct 字段视图的**父实例**（NULL = 独立实例）。
    //   为什么需要：`var e = o.inner` 是 data 指向 o 内存的非拥有视图，而 o.free() 只把
    //   **o 自己**的 data 置 NULL ⇒ e 完全察觉不到。实测 `o.free(); e.v` 静默读到旧值 42、
    //   `e.v = 7` 更糟：**静默往已释放内存里写**（堆破坏）。有了回指就能逐级判断存活。
    //   ⚠ 同样必须被 GC mark（gc.c 的 OBJ_CSTRUCT 分支）。
    struct ObjCStruct* parent_obj;
    // ★ 2026-11-11：视图来自 `Ptr[cstruct]` 的下标（`p[0]`）时指向那个 FFI 指针 ——
    //   指针 `ffi.free()` 后（freed = 1）视图必须失效，否则又是一条静默 UAF。
    //   ⚠ GC 同样要 mark。
    struct ObjFFIPointer* owner_ptr;
} ObjCStruct;

// C 布局结构体数组字段视图对象
typedef struct {
    Object header;
    ObjCStruct* cstruct;           // 所属 cstruct 实例
    int field_index;               // 字段索引
    TypeKind element_type;         // 数组元素类型
    int element_size;              // 元素大小（字节）
    int array_dim;                 // 数组维度
} ObjCStructArrayView;

// 结构体定义对象（编译期）
typedef struct {
    Object header;
    char* name;                    // 结构体名称
    StructFieldInfo* fields;       // 字段信息数组
    int field_count;               // 字段数量
    StructMethodInfo* methods;     // 方法信息数组
    int method_count;              // 方法数量
    char** impl_names;             // impl 声明的 face 名称数组
    // ★ 2026-11-26：标了 `mut` 的方法名（"会改结构"：增/删/清/排序）。
    //   唯一消费点：语义期 `for 容器 to x { 容器.方法() }` 的 WARN_ITER_MUTATE ——
    //   靠这个**声明**判断"是结构性修改"，而不是让编译器背各模块的方法名表。
    //   由语义期从 AST（本模块）或符号表（跨模块）填；运行期 OP_STRUCT_DEF 不填（用不到）。
    char** mut_names;
    int mut_count;
    int impl_count;                // impl 声明数量
    int type_param_count;          // 泛型类型参数数量（如 Box[T] 的 type_param_count=1）
    char** type_param_names;       // 泛型类型参数名称数组（如 ["T"] 或 ["K","V"]）
    char** type_param_constraints;  // 泛型类型参数约束 face 名数组
    int has_ctor;                   // 是否有构造函数
    int ctor_index;                 // 构造函数在 methods[] 中的索引（-1 表示无）
    int has_dtor;                   // 是否有析构函数
    int dtor_index;                 // 析构函数在 methods[] 中的索引（-1 表示无）
    // 关联常量（associated constants）
    char** const_names;             // 关联常量名数组
    Value* const_values;            // 关联常量值数组
    int const_count;                // 关联常量数量
    // 声明来源模块（跨模块同名检测用，见 S2）。运行时由 OP_DEFINE_* 从 module frame 取；
    // NULL = 来源未知（编译期早期注册、反序列化产生的定义、入口程序自身的类型）。
    ObjModule* owner;
    // ★ 2026-11-10（P4 enum 载荷）：这个 struct 是**带载荷 enum 降级出来的**（否则 NULL）。
    //   形态：`progress(done,total);finished(path)` —— 成员名 + 参数名，分号分段。
    //   用途只有两处（都是"运行期才知道"的语义）：
    //     ① `==` 按值比较（tag + 载荷逐字段），见 value_eq_depth；
    //     ② `jsons.encode` 输出 `{"progress":{"done":3,"total":10}}`，见 jsons.c。
    //   ⚠ 它只是**成员/参数名**，不承诺是稳定序列化格式之外的任何东西。
    char* enum_sig;
} ObjStructDef;

// 结构体实例对象
typedef struct {
    Object header;
    ObjStructDef* def;             // 结构体定义
    Value* field_values;           // 字段值数组（fields_inline=1 时指向对象尾部内联数组）
    ObjString* declared_face;      // 声明时的 face 类型名称（如 "Speaker"），NULL 表示未通过 face 声明
    char** generic_type_args;      // 泛型参数类型名数组（如 ["int"]），NULL 表示非泛型实例
    int generic_type_arg_count;    // 泛型参数数量
    int fields_inline;             // 字段数组是否内联在对象内存尾部（1=随对象一次分配，释放时不可单独 free）
} ObjStruct;

// ★ 2026-11-10：**带载荷 enum 的签名遍历**——`_str` / `print` 要把
//   `Msg{tag=0, p0=7, …}` 显示成 `Msg.a(7)`，签名解析必须只有一份（jsons 里那份是
//   "编码"用的，输出形状不同，不合并）。命中第 tag 个成员 ⇒ 返回 1，并写：
//     · name / name_len   —— 成员名（指向 sig 内部，借用）
//     · base              —— 该成员的载荷基址（前面所有成员的参数个数之和）
//     · params / params_end —— 参数名串区间（逗号分隔；零参数时两指针相等）
//     · pcount            —— 参数个数
//   tag 越界 / 签名残缺 ⇒ 返回 0（调用方退回通用 struct 显示）。
static inline int enum_sig_member_at(const char* sig, int tag, const char** name, int* name_len,
                                     int* base, const char** params, const char** params_end,
                                     int* pcount) {
    if (!sig || tag < 0) return 0;
    const char* p = sig;
    int idx = 0;
    int b = 0;
    for (;;) {
        if (!*p) return 0;
        const char* nend = strchr(p, '(');
        const char* semi = strchr(p, ';');
        if (!nend || (semi && semi < nend)) nend = semi;
        if (!nend) nend = p + strlen(p);

        const char* ps = NULL;
        const char* pe = NULL;
        int pc = 0;
        if (*nend == '(') {
            pe = strchr(nend, ')');
            if (!pe) return 0;
            ps = nend + 1;
            pc = (pe > ps) ? 1 : 0;
            for (const char* q = ps; q < pe; q++) {
                if (*q == ',') pc++;
            }
        }
        if (idx == tag) {
            if (name) *name = p;
            if (name_len) *name_len = (int)(nend - p);
            if (base) *base = b;
            if (params) *params = ps;
            if (params_end) *params_end = pe;
            if (pcount) *pcount = pc;
            return 1;
        }
        if (!semi) return 0;
        b += pc;
        idx++;
        p = strchr(nend, ';');
        if (!p) return 0;
        p++;
    }
}

// face 方法签名
typedef struct {
    char* name;                    // 方法名称
    TypeInfo* return_type;         // 返回类型
    TypeInfo** param_types;        // 参数类型数组
    int param_count;               // 参数数量
} FaceMethodInfo;

// face 定义对象
typedef struct {
    Object header;
    char* name;                    // face 名称
    FaceMethodInfo* methods;       // 方法签名数组
    int method_count;              // 方法数量
    int type_param_count;          // 泛型类型参数数量
    char** type_param_names;       // 泛型类型参数名称数组
    char** type_param_constraints;  // 泛型类型参数约束 face 名数组
    ObjModule* owner;              // 声明来源模块（同 ObjStructDef::owner）
} ObjFaceDef;

// ============================================================================
// 协程系统
// ============================================================================

// 协程状态
typedef enum {
    COROUTINE_NEW,        // 刚创建，未开始
    COROUTINE_RUNNING,    // 正在执行
    COROUTINE_SUSPENDED,  // 被 await 暂停
    COROUTINE_COMPLETED,  // 执行完毕
    COROUTINE_FAILED      // 执行出错
} CoroutineState;

// 协程对象（前向声明，完整定义在 leno_vm.h）
struct CallFrame;  // 前向声明
typedef struct ObjCoroutine {
    Object header;
    // 协程 ID（`asyncs.current()` 用）：coroutine_new 时从所属 VM 的计数器递增分配。
    // 之前没有这个字段 ⇒ 文档承诺的 asyncs.current() 根本无法实现（只能返回别的近似值）。
    int id;
    CoroutineState state;
    int saved_sp;                      // 保存的栈指针（恢复时精确还原栈位置）
    int saved_frame_cnt;               // 协程的基准 frame_cnt（协程帧之前的 frame 数）
    struct CallFrame* saved_frames;   // 保存的 frame 副本数组（动态分配）
    int saved_frame_count;             // 保存的 frame 数量（0 表示无保存帧）
    Value result;                      // 返回值 / Future 结果
    ObjClosure* closure;               // 关联的闭包
    int await_count;                   // await 次数
    // ★ 寄存器式恢复点：挂起时记录 `await` 的目标寄存器号（-1 = 未挂起）。
    //   恢复时把 Future 结果写回**顶层帧**的该寄存器（栈式是把结果压栈）。
    int await_dst_reg;
    struct ObjFuture* waiting_for;     // 正在等待的 Future
    struct ObjFuture* task_future;     // task 返回给调用者的 Future（协程完成时需要触发）
    int error_propagated;             // 错误是否已通过 Future 传播给等待者
    struct ObjCoroutine* next;         // all_coroutines 链表指针（GC 遍历用）
    // ★ 2026-11-14：是否已在就绪队列里（入队去重用）。
    //   原来去重靠「入队时线性扫描整个队列」⇒ N 个协程时 O(N²)（实测 2000 协程 ×100 次
    //   让出，每次 4.3us；500 协程时 1.2us）。改成每条协程一个标志 ⇒ O(1) ✓
    unsigned char in_ready;            // 就绪队列环形缓冲（head 下标 + 容量取模）
    // 初始参数（用于协程启动时传递给 locals）
    Value* initial_args;               // 参数数组（动态分配）
    int initial_arg_count;             // 参数数量
} ObjCoroutine;

// Future 对象
typedef struct ObjFuture {
    Object header;
    int completed;                     // 是否完成
    Value result;                      // 结果值
    Value error;                       // 错误值
    ObjCoroutine* waiter;              // 等待此 Future 的协程
} ObjFuture;

// ============================================================================
// 线程系统
// ============================================================================

// 线程状态
typedef enum {
    THREAD_RUNNING,     // 运行中
    THREAD_DONE,        // 已完成
    THREAD_ERROR        // 出错
} ThreadState;

// 线程对象（前向声明 VM）
struct VM;
typedef struct ObjThread {
    Object header;
    struct VM* vm;
    PlatformThread os_thread;
    PlatformMutex mutex;
    PlatformCondVar done_cond;
    ThreadState state;
    Value result;
    char* error_msg;
    int has_result;
    int joined;
    // ★ 线程启动参数的 GC 保护锚点
    // 在 thread_new_with_args 中深拷贝到主线程 GC 堆，子线程在 thread_entry_point
    // 中读取并 re-clone 到自己的 GC 堆后清 NULL。
    // GC 通过 gc_scan_children(OBJ_THREAD) 扫描这些值，防止主线程 GC 在子线程
    // 读取前回收它们（这是多线程崩溃的主要根因）。
    Value* pending_args;
    int pending_arg_count;
    // ★ 2026-10-19：子线程退出时的 GC 堆快照（join / 对象回收时释放 ✓）
    //   为什么需要：子线程的 LenoGC 是 THREAD_LOCAL，退出后没人再碰它 ⇒ 整堆被遗弃 ✗
    //   （榜单每切一次会起 8~9 条线程，每条线程的堆都留着 ⇒ 一次涨 100MB+ ✓）
    // ★ 2026-11-20：**用过 channel 的线程也摘堆了**（靠引用计数，见 gc.c 顶部说明）。
    //   这里只在 result 是对象时钉住它（join 还要从堆里克隆 result ✓）；
    //   没人 join 时由 free_object_resources 的 unpin 兜底 ✓
    void* dead_heap;
    // ★ 2026-11-26（线程池）：当作**池任务**用时的标记 + "结果已被取走"握手。
    //   为什么要握手：任务结果分配在 worker 的堆上，而任务对象在调用方堆
    //   ⇒ worker 的 GC **看不见**那个结果。若 worker 跑完立刻接下一条，
    //   下一次 GC 就会把上一条还没被 reap 的结果回收（偶发读野指针）。
    //   所以：worker 跑完 → 等 `reaped` → 才接下一条；reap 时置位并 signal。
    int is_pool_task;
    int reaped;
    PlatformCondVar reap_cond;
} ObjThread;

// 原子整数（2026-11-26）—— 跨线程**共享**的可变状态
// ----------------------------------------------------------------------------
// 为什么需要它：Leno 的并发模型是 shared-nothing（跨线程一律深克隆，见 M14），
//   于是"多个线程累加同一个计数器"根本表达不出来（每个线程各改各的副本）。
//   而裸 `lock()/unlock()` 一旦忘记解锁就是**静默死锁**，与"不能有静默错误"冲突。
//   ⇒ 只提供**封闭操作集**（add/sub/load/store/cas/swap），由 VM 保证原子性，
//     用不上锁、也漏不掉解锁。
//
// 生命周期：与 ffi 库对象同口径 —— malloc 分配、**永不回收**，登记全局链由
//   atomic_free_all() 在进程收尾时统一释放。不做引用计数（Atomic 跨线程共享是常态，
//   计数的收益远小于它带来的 double-free 风险）。
typedef struct ObjAtomic {
    Object header;
    volatile int64_t value;
    struct ObjAtomic* all_next;   // 全局登记链（收尾统一释放）
} ObjAtomic;

// ★ 2026-11-27：一个值里的**冻结节点集合**（Channel 槽位用；见 leno_frozen.h 的说明）
//   为什么不是单个指针：`ch.send([frozenA, frozenB])` 送的是可变数组，元素各指一张冻结图。
typedef struct FrozenPinSet {
    int count;
    int cap;
    struct Object** objs;
} FrozenPinSet;

// Channel 对象
typedef struct ObjChannel {
    Object header;
    int ref_count;
    Value* buffer;
    // ★ 2026-11-20：与 buffer 平行的“槽位属主”数组（可空）。
    //   发消息时克隆分配在**发送方线程的堆**上；这个指针指出该槽里的对象属于哪个
    //   子线程堆（GCDeadHeap），取走槽位时由 gc_dead_heap_unref 递减引用计数，
    //   减到 0 的人才负责整堆释放（见 gc.c 顶部那段说明 ✓）
    void** buffer_owner;
    // ★ 2026-11-27：与 buffer 平行的「冻结节点 pin 表」数组（可空）。
    //   槽位里放的值只要**含**冻结节点（顶层是 frozen，或可变容器夹着 frozen 元素），
    //   槽位就必须自己持这些节点的引用：发送方线程退出 / 池任务 scope 结束都会放掉
    //   注册表，而这里还指着那张图 ⇒ 没有 pin 就是 UAF。
    //   ⚠ 表里只存 Object*、收尾时**不解引用** buffer 里的 Value：
    //     进程收尾时 gc_free_all() 可能**先**把堆释放掉，那些 Value 早已悬空 ⇒
    //     解引用就是 0xC0000005（实测 test_channel_struct 30 次里崩 3 次）。
    struct FrozenPinSet** slot_pins;
    int capacity;
    int head;
    int tail;
    int count;
    int closed;
    // ★ 2026-11-28：无缓冲（capacity 0）会合语义。
    //   此前 capacity<=0 被静默改成 1 ⇒ 文档说的「0 = 无缓冲」其实是 1 格缓冲：
    //   try_send 在没有接收者时也返回 true、发送方提前一格返回（同步点丢失）。
    //   现在 capacity 仍是 1（复用 buffer 机制），但 unbuffered=1 时：
    //     · send 在放入后**等待接收方取走**（last_taken 前进）才返回；
    //     · try_send 仅在有接收者阻塞等待时成功；
    //     · receive 取走后推进 last_taken 并唤醒发送方。
    int unbuffered;
    unsigned long long put_serial;     // 最近一次放入的序号（放入时自增）
    unsigned long long last_taken;     // 最近一次被取走那条的序号
    unsigned long long buffer_serial;  // 当前槽里那条的序号（count>0 时有效）
    int recv_waiters;                  // 正在 receive 阻塞等待的接收者数（try_send 判据）
    PlatformMutex mutex;
    PlatformCondVar not_empty;
    PlatformCondVar not_full;
    // Channel 是 malloc + 引用计数的**非 GC 对象** ⇒ GC 永远收不到它。
    // 没人 unref 时整块泄漏，故登记到全局链，由 channel_free_all() 在进程收尾时统一释放。
    struct ObjChannel* all_next;   // 全局登记链的下一个
    int released;                  // channel_unref 已释放 buffer/同步原语 ⇔ 1
} ObjChannel;

// 定时器
typedef struct {
    uint64_t wake_time;                // 唤醒时间（毫秒）
    uint64_t seq;                      // 入堆序号（同 wake_time 时保 FIFO，堆不稳定）
    ObjCoroutine* coroutine;           // 关联的协程
} Timer;

// 事件循环
typedef struct {
    Timer* timers;                     // 定时器**最小堆**（按 wake_time, seq）★ 2026-11-14
    int timer_count;
    int timer_capacity;
    uint64_t timer_seq;                // 入堆序号计数器（同到期时间保 FIFO）
    ObjCoroutine** ready_queue;        // 就绪队列**环形缓冲**（★ 2026-11-14）
    int ready_count;
    int ready_capacity;
    int ready_head;                    // 队头下标（环形；出队不移数组）
    int running;                       // 是否正在运行
    // 失败协程收集
    Value* errors;                     // 失败协程的错误信息数组
    int error_count;                   // 失败协程数量
    int error_capacity;                // 错误数组容量
} EventLoop;

// 最大协程数量
#define MAX_COROUTINES 1024
#define MAX_TIMERS 1024

// ============================================================================
// GC 系统（分代收集：年轻代 + 老年代 + 写屏障）
// ============================================================================

#define GC_MODE_FULL    0
#define GC_MODE_MINOR   1

#define GC_YOUNG_THRESHOLD   (1024 * 1024 * 8)   // 8MB
#define GC_OLD_THRESHOLD     (1024 * 1024 * 32)  // 32MB
// ★ 2026-11-01：阈值上限。阈值原本"只升不降"（= max(存活×2, 下限)），一次读进几百 MB
//   的负载会把它顶到 GB 级，之后即使那些对象全变垃圾，也要再堆同样多才触发回收 ⇒
//   用户看到"下载完内存挂着不降"（实测 keep 释放后 314MB 常驻、400 次分配都没回收）。
//   加上限后：最多攒 YOUNG_MAX(64MB) / OLD_MAX(256MB) 垃圾就一定回收 ✓
//   小对象负载（存活远小于下限）阈值恒为下限，行为与改动前完全一致 ✓
#define GC_YOUNG_THRESHOLD_MAX (1024 * 1024 * 64)   // 64MB
#define GC_OLD_THRESHOLD_MAX   (1024 * 1024 * 256)  // 256MB
#define GC_OLD_FLUSH_THRESHOLD (1024 * 1024 * 2)  // 2MB：Minor GC 时老年代超此阈值顺带清扫
#define GC_PROMOTE_AGE       2
#define GC_REMEMBERED_INIT   256

typedef struct {
    Object* young_heap;
    Object* old_heap;
    size_t young_allocated;
    size_t old_allocated;
    size_t young_threshold;
    size_t old_threshold;
    int running;
    int mode;
    struct VM* vm;
    int enabled;
    int deferred_gc;              // 延迟 GC 标志：gc_alloc 置位，由事件循环在帧间执行
    /* ---- 确定性触发 GC 的测试钩子（2026-09-13，§8.35）----
     * 环境变量读取一次，默认全部关闭。设计约束：这些钩子只改变「已有安全点
     * 何时决定回收」，不新增 GC 调用点 —— 即不会在「活值不在 vm.stack /
     * frame->locals 里」的位置触发回收（那是 §8.31 P1 的范围）。 */
    int young_threshold_pinned;   // 1 = young_threshold 被 LENO_GC_YOUNG_THRESHOLD 钉住，禁止动态上调
    int force_every;              // LENO_GC_FORCE_EVERY：每 N 次分配挂一次强制回收请求（0=关）
    int force_count;              // 分配计数（配合 force_every）
    int trace;                    // LENO_GC_TRACE：每次回收向 stderr 打一行
    int last_freed;               // 最近一次回收实际释放的对象数（诊断/trace）
    int last_promoted;            // 最近一次回收晋升到老年代的对象数（诊断/trace）
    /* 诊断（仅在 LENO_GC_TRACE 下维护）：标记阶段各根来源新标记的对象数。
     * 用途：定位「某个活对象到底是靠哪个根活下来的」——一次真实的漏标记排查用过。 */
    int mark_new;
    int dbg_roots[6];             // 0=值栈 1=模块帧 2=调用帧(含locals) 3=全局 4=其它 5=方法表
    Object** remembered_set;
    int remembered_count;
    int remembered_capacity;
    int promote_age;
    size_t minor_gc_count;
    size_t major_gc_count;
    Value** extra_roots;
    int extra_root_count;
    int extra_root_capacity;
} LenoGC;

extern THREAD_LOCAL LenoGC gc;

void gc_init(void);
void gc_mark_value(Value v);
void gc_mark_object(Object* obj);
void gc_collect(void);
void gc_minor_collect(void);
void gc_major_collect(void);

// ============================================================================
// GC 压力模式（`--gc-stress[=N]`，2026-11-25）
// ============================================================================
// 做两件事：① 每 N 次分配强制触发一次回收（默认 64）；② 每次回收**之后**
// 立刻验一遍对象图 —— 只要发现"活对象引用了本轮刚被释放的对象"就当场报
// `[GC-VERIFY]` 并中止，而不是几百条指令后在别处 0xC0000005。
// 用途：把"依赖特定分配节奏才出现"的 GC 缺陷变成必现（CI 里跑一遍全量断言即可）。
// ⚠ 慢（回收频率被放大），只用于压测；正常运行零开销（一个 int 判断）。
void gc_request_stress(int every);   // 解析命令行时登记（gc_init 应用）
void gc_set_stress(int every);       // 立即生效
int  gc_get_verify_graph(void);      // 当前是否在验图模式
Object* gc_alloc(size_t size, ObjType type);
void gc_free_all(void);
// 进程收尾时释放所有仍存活的 Channel（非 GC 对象，见 ObjChannel.all_next 的说明）。
// ⚠ 只能在**所有工作线程已结束**的退出点调用（main 包装器在 main_logic 返回后调）。
void channel_free_all(void);
// ★ 2026-10-19：子线程堆的“摘下 → 主线程释放”（见 ObjThread.dead_heap 注释 ✓）
//   `gc_detach_heap` 只能在**子线程自己**里调（它操作的是当前线程的 THREAD_LOCAL 堆 ✓）
// ★ 2026-11-20：改用引用计数 —— 摘下来的堆先由 channel 槽引用，最后一个槽取走才真正释放。
//   `gc_dead_heap_record()` 只在本线程里取（首次 send 时建记录，thread 退出时填堆头 ✓）
void* gc_detach_heap(void);
void gc_free_detached(void* dead_heap);
void* gc_dead_heap_record(void);
void gc_dead_heap_ref(void* dead_heap);
void gc_dead_heap_unref(void* dead_heap);
// 摘堆收尾：keep_ref=1 ⇒ 先转给 ObjThread 一份引用再放掉"线程自己"那份；
//   **返回后 dead_heap 可能已被释放，调用方不得再碰它** ✓
void gc_detach_heap_finish(void* dead_heap, int keep_ref);
// GC 起止标记：别的线程可能刚从 channel 槽里标记了某个死堆上的对象、还压在 mark_stack 上，
// 所以“释放死堆”必须等所有在跑的 GC 结束（见 gc.c 的 g_gc_inflight ✓）
void gc_gc_enter(void);
void gc_gc_exit(void);
// 统计（供 `_gc_stats()`；只读字段，零热路径开销 ✓）
void gc_get_counters(size_t* young, size_t* old, size_t* pooled,
                     size_t* minor, size_t* major, int* deferred, int* enabled);
size_t gc_dead_heap_bytes(void* dead_heap);
void gc_track_memory(Object* obj, size_t old_size, size_t new_size);
// 写屏障：老年代 holder 被写入年轻代引用时，需要把 holder 记入 remembered set。
// 内联在这里（而非 gc.c 导出函数）是因为它在「字段写入」热路径上每字段一次：
// 跨 TU 调用 + 两个早退分支的开销实测可观，内联后可被调用方折叠。
// 绝大多数调用在前两个分支早退；真正入集的慢路径保留在 gc.c。
void gc_remembered_set_add(Object* holder);

static inline void gc_write_barrier(Object* holder, Value value) {
    if (!val_is_obj(value)) return;
    if (holder->generation != GEN_OLD) return;
    if (val_as_obj(value)->generation == GEN_YOUNG) {
        gc_remembered_set_add(holder);
    }
}

static inline void gc_write_barrier_obj(Object* holder, Object* value_obj) {
    if (holder->generation != GEN_OLD) return;
    if (value_obj->generation == GEN_YOUNG) {
        gc_remembered_set_add(holder);
    }
}

// 将老年代对象加入 remembered set（供批量字段写入后保守调用）
void gc_remember_object(Object* holder);

void gc_set_enabled(int enabled);
int gc_get_enabled(void);
void gc_try_collect_deferred(void);
// 强制回收一次（测试钩子，§8.35）：唯一差别是不受 young_threshold 门控。
// 只在解释器安全点（OP_RETURN / OP_RETURN_MULTI）被调用。
void gc_force_collect(void);
void gc_push_root(Value* ptr);
void gc_pop_root(void);
// 线程退出时释放本线程的 GC 辅助结构（extra_roots）。已 detach 过则空操作。
void gc_release_thread_aux(void);

// ============================================================================
// 对象操作 API
// ============================================================================

// 数组操作
ObjArray* arr_new(int capacity);
// 数组元素数硬上限（50M × 16B ≈ 800MB）：触顶报"可能无限增长"而非撑到 realloc 耗尽，
// 最常见根因是 for 遍历中不断 add（遍历与增长互相追赶，永不终止）
#define OBJ_ARRAY_MAX_CAPACITY 50000000

int arr_grow(ObjArray* arr);  // 数组扩容，成功返回1，失败返回0

// 数组读写（static inline 供编译器内联优化）
static inline void arr_write(ObjArray* arr, int index, Value value) {
    if (index < 0 || index >= arr->capacity) {
        extern void native_throw_error(const char* msg);
        native_throw_error("数组索引越界");
        return;
    }
    arr->elements[index] = value;
    gc_write_barrier((Object*)arr, value);
    if (index >= arr->count) {
        arr->count = index + 1;
    }
}

static inline Value arr_read(ObjArray* arr, int index) {
    if (index < 0 || index >= arr->count) {
        extern void native_throw_error(const char* msg);
        native_throw_error("数组索引越界");
        return val_null();
    }
    return arr->elements[index];
}

// 字典操作
// 用于标记已删除哈希表条目的 Value 哨兵值
#define DICT_TOMBSTONE_VAL ((Value)(QNAN | SIGN_BIT | TAG_TRUE | 0x1))

ObjDict* dict_new(int capacity);
void dict_set(ObjDict* dict, Value key, Value value);
Value dict_get(ObjDict* dict, Value key);
// ★ 2026-10-03：一次查找同时给出**值**与"哈希部分槽位"（-1 = 不在哈希部分：数组部分的键 / 不存在）。
//   为什么加它：VM 的字典 IC 未命中路径原先要"dict_get 查一遍 + dict_slot_for 再查一遍"——
//   同一次访问两次查找 ✗（实测 str 键轮转访问时这条最贵）。dict_get 现在是它的包装 ✓
//   out_slot 传 NULL 表示不需要槽位 ✓
Value dict_get_slot(ObjDict* dict, Value key, int* out_slot);
int dict_has(ObjDict* dict, Value key);
void dict_delete(ObjDict* dict, Value key);
// ★ 2026-10-24：删除并**返回被删掉的值**（键不存在 ⇒ null），**一次查找**完成。
//   `dict_delete` 现在是它的包装（丢掉返回值）；`Dict.remove` 走这条 ⇒ 不再
//   "dict_has + dict_get + dict_delete" 三次查找。
Value dict_take(ObjDict* dict, Value key);
void dict_try_shrink(ObjDict* dict);
// 供 VM 的字典读写内联缓存用（OP_INDEX/OP_INDEX_SET 的字典分支）：
// 返回键在**哈希部分**的槽位号；找不到、或该键属于数组部分 ⇒ -1（不缓存）。
int dict_slot_for(ObjDict* dict, Value key);
int dict_get_array_size(ObjDict* dict);  // 获取数组部分大小（用于迭代）
int dict_get_hash_count(ObjDict* dict);  // 获取哈希部分条目数（用于迭代）
ObjString* dict_key_to_string(Value key); // 将键转为字符串表示

// 按索引获取字典键（static inline 供编译器内联优化）
static inline Value dict_get_key_by_index(ObjDict* dict, int index) {
    if (!dict || index < 0) return NULL_VAL;
    if (dict->order && index < dict->order_count) {
        return dict->order[index];
    }
    return NULL_VAL;
}

Value dict_get_value_by_index(ObjDict* dict, int index);  // 按索引获取值（用于for循环同时获取键值）

// 字符串操作
uint32_t hash_string(const char* key, int length);
int utf8_char_len(const char* chars, int byte_len);
int utf8_char_offset(const char* chars, int byte_len, int char_index);
int utf8_char_byte_len(const char* chars, int byte_len, int offset);
// **字节偏移 → 字符下标**（上面三个的反向 ✓，2026-10-10 加）：正则引擎给的是字节位置，
//   而语言侧的切片 / .len() / strings.find 全是字符口径 ⇒ 交给用户前必须换算 ✓。
//   返回 -1 = 偏移非法（**别**与"找不到"混用 ✓ 调用方各自守住 ✓）。
int utf8_char_index(const char* chars, int byte_len, int byte_offset);
ObjString* str_alloc(int len);
ObjString* str_alloc_cap(int len, int capacity);  // 预留容量分配（自追加链专用）
ObjString* str_new(const char* chars, int len);
ObjString* str_new_nointern(const char* chars, int len);  // 创建非内化字符串（用于长字符串）

// ----------------------------------------------------------------------------
// 大块字符串的**惰性 char_len / hash**（2026-11-28）
// ----------------------------------------------------------------------------
// 为什么：`ffi.read_bytes` / `files.read_bytes` 这类"整块二进制 → Leno 字符串"的路径，
//   以前在 str_new 里要把正文扫三遍（memcpy 一遍 + utf8_char_len 一遍 + FNV-1a 一遍）。
//   实测内存压力测试（4MB 块 read_bytes + memcmp 校验）读回只有 **0.6 GB/s**，
//   而同样的 `ffi.memset` 写能到 10.9 GB/s —— 两遍字节级扫描就是全部差距。
// 做法：len >= STR_LAZY_SCAN_MIN 时只 memcpy，`char_len = -1` / `hash = 0` 表示"还没算"，
//   首次真正用到（.len() / 切片 / 当字典键 / 参与 ==）时补算一次并缓存 ⇒ 只扫一遍、按需。
//   ⚠ 两条不变量，改代码时必须守住（见 ObjString 字段注释）：
//     ① 读 char_len 一律走 str_char_len_of；② hash == 0 只代表"未知"，不是"不相等"。
//   短串（< STR_LAZY_SCAN_MIN）仍照旧 eagerly 算好 —— 它们本来就要进内化表，也要频繁比较。
#define STR_LAZY_SCAN_MIN 1024

static inline int str_char_len_of(ObjString* s) {
    if (s->char_len >= 0) return s->char_len;
    int n = utf8_char_len(s->chars, s->len);
    s->char_len = n;
    return n;
}

// 惰性补算并缓存。⚠ 只对**内容不变**的串安全：obj_string.c 的原地追加路径必须在
//   改内容**之前**调它（见 str_append_inplace），否则算出来的是改后的哈希。
static inline uint32_t str_hash_of(ObjString* s) {
    if (s->hash != 0) return s->hash;
    if (s->len <= 0) return 0;
    uint32_t h = hash_string(s->chars, s->len);
    if (h != 0) s->hash = h;   // 恰好算出 0 ⇒ 不缓存（每次重算，但语义正确）
    return h;
}

// 字符串复制（static inline 供编译器内联优化）
static inline ObjString* str_copy(const char* chars, int len) {
    return str_new(chars, len);
}

ObjString* str_concat(ObjString* a, ObjString* b);

// 自追加链专用（见 object_string.c 的说明）：
//   `s = s + e` 由编译器特化为 OP_STR_APPEND ⇒ 走这里，把 O(n²) 变成摊销 O(n)。
//   安全性由两把锁共同保证：编译期"该槽位无别名"分析 + 运行时 capacity 判据
//   （只有 str_append_copy 预留过容量的串才可能被 str_append_inplace 原地修改）。
ObjString* str_append_copy(ObjString* a, Value b);      // 复制并预留容量（链的第一次/分叉）
ObjString* str_append_inplace(ObjString* a, Value b);   // 原地追加（调用方保证独占）

// Range 操作
ObjRange* range_new(int64_t start, int64_t end, int inclusive);
int range_contains(ObjRange* range, int64_t value);

// BigInt 操作
ObjBigInt* bigint_new(const uint32_t* limbs, int limb_count, int is_negative);
ObjBigInt* bigint_from_int64(int64_t value);
ObjBigInt* bigint_from_string(const char* str);
int bigint_is_int(ObjBigInt* bigint);
int bigint_to_int(ObjBigInt* bigint);
// BigInt 简单操作（static inline 供编译器内联优化）
static inline int val_is_bigint(Value v) {
    return val_is_obj(v) && val_as_obj(v)->type == OBJ_BIGINT;
}

static inline ObjBigInt* val_as_bigint(Value v) {
    if (val_is_bigint(v)) {
        return (ObjBigInt*)val_as_obj(v);
    }
    return NULL;
}

// 检查 BigInt 是否适合 int64 范围（简单检查，可内联）
static inline int bigint_fits_in_int64(ObjBigInt* bigint) {
    // 如果 limb 数量超过 2，肯定超过 int64 范围
    if (bigint->limb_count > 2) return 0;
    if (bigint->limb_count < 2) return 1;
    // 2个 limb：最大值为 BASE^2 - 1 < INT64_MAX
    return 1;
}

// 需要复杂计算的函数保持声明
int64_t bigint_to_int64(ObjBigInt* bigint);
Value val_bigint_from_int64(int64_t value);
Value val_bigint_from_uint64(uint64_t value);
Value val_bigint_from_string(const char* str);
Value val_bigint_from_limbs(const uint32_t* limbs, int limb_count, int is_negative);
// 检查 int 是否溢出，溢出时返回 bigint Value
Value val_int_safe(int64_t value);

// 如果 bigint 的值在 int48 范围内，将其压缩为 int Value
static inline Value bigint_compact_to_int(Value v) {
    if (val_is_bigint(v)) {
        ObjBigInt* bi = val_as_bigint(v);
        if (bigint_fits_in_int64(bi)) {
            int64_t i64 = bigint_to_int64(bi);
            if (i64 >= INT48_MIN && i64 <= INT48_MAX) {
                return val_int(i64);
            }
        }
    }
    return v;
}

// BigInt 运算
Value bigint_add(ObjBigInt* a, ObjBigInt* b);
/* §8.133：**免装箱**的 int64 操作数快路径 —— 语义与
 * `bigint_x(bigint_from_int64(v))` 完全相同 ✓（内部走同一段代码 ✓），
 * 只是省掉为 int64 操作数分配临时 bigint 的 gc_alloc + malloc ✓。 */
Value bigint_add_i64(ObjBigInt* a, int64_t v);
Value bigint_and_i64(ObjBigInt* a, int64_t v);
Value bigint_xor_i64(ObjBigInt* a, int64_t v);
Value bigint_or_i64(ObjBigInt* a, int64_t v);
Value bigint_sub(ObjBigInt* a, ObjBigInt* b);
Value bigint_mul(ObjBigInt* a, ObjBigInt* b);
Value bigint_div(ObjBigInt* a, ObjBigInt* b);
Value bigint_neg(ObjBigInt* a);
Value bigint_mod(ObjBigInt* a, ObjBigInt* b);
Value bigint_and(ObjBigInt* a, ObjBigInt* b);
Value bigint_or(ObjBigInt* a, ObjBigInt* b);
Value bigint_xor(ObjBigInt* a, ObjBigInt* b);
Value bigint_not(ObjBigInt* a);
Value bigint_shl(ObjBigInt* a, int shift);
Value bigint_shr(ObjBigInt* a, int shift);
Value bigint_ushr(ObjBigInt* a, int shift);
int bigint_compare(ObjBigInt* a, ObjBigInt* b);

// BigInt 工具函数
char* bigint_to_string(ObjBigInt* bigint);
int bigint_is_zero(ObjBigInt* bigint);

// ============================================================================
// int 语义的取值/比较（maths.*i 家族的唯一口径，★ 2026-11-15）
// ----------------------------------------------------------------------------
// 为什么需要：原先 int 家族一律 `val_as_int(v)` 或 `(int64_t)llround(double)` ⇒
//   **bigint 被当成 0 / 超出 int64 的 double 转换是 UB**，实测：
//     maths.maxi(2^63, 1) = 1、maths.clampi(2^63, 0, 10) = 0、maths.roundi(2^63) = 0
//   —— 全是静默错值 ✗。语言里 int 溢出本来就会升 bigint ⇒ 这批函数也应当**保留精确值**。
// 口径：
//   · int（int48）/ bigint ⇒ 原样参与比较，胜者原样返回（bigint 不丢精度）
//   · float ⇒ 四舍五入成整数（与 math_to_i64 原语义一致），超 int48 走 bigint
//   · NaN / ±inf ⇒ val_null()（调用方按"转不了"处理）
// ============================================================================

// 浮点 → 整数 Value：int48 内给 int；更大且整数值给 bigint；NaN/inf 给 null
static inline Value val_int_from_double(double d) {
    if (d != d) return val_null();                              // NaN
    if (d > 1.7976931348623157e308 || d < -1.7976931348623157e308) return val_null();
    if (d > -9223372036854775808.0 && d < 9223372036854775808.0) {
        return val_int_safe((int64_t)llround(d));
    }
    // ★ 2026-11-30：超 int64 的**有限** double 一律给出精确 bigint。
    //   原来这里卡在 `|d| < 1e38`（因为用了 48 字节小缓冲）⇒ 实测 `maths.roundi(1e300)`
    //   静默返回 null，而 `_int(1e300)` 能给出精确的 301 位整数（两者都是"取整"，不该两套口径）。
    //   double 本身是整数，`%.0f` 就是它的精确十进制展开；缓冲按最大 ~1.8e308（309 位）取。
    char buf[512];
    snprintf(buf, sizeof(buf), "%.0f", d);
    return val_bigint_from_string(buf);
}

// 任意数值 Value → 整数 Value（bigint 原样、int 原样、float 见上）
static inline Value val_to_int_value(Value v) {
    if (val_is_int(v) || val_is_bigint(v)) return v;
    if (val_is_bool(v)) return val_int(val_as_bool(v) ? 1 : 0);
    if (val_is_float(v)) return val_int_from_double(val_as_num(v));
    return val_null();
}

// 浮点 → 整数 Value，**向零截断**（JSON 字段填充的既有口径：`2.9 → 2`）。
//   ⚠ 与 val_int_from_double（四舍五入，maths.roundi 口径）**别混用**：
//     两者在 `2.5 / 2.9` 上结果不同，各自的既有测试都钉着（test_jsons_struct 的 172 行）。
static inline Value val_int_from_double_trunc(double d) {
    if (d != d) return val_null();
    if (d > -9223372036854775808.0 && d < 9223372036854775808.0) {
        return val_int_safe((int64_t)d);        // C 的 double→int64 就是向零截断
    }
    return val_int_from_double(d);              // 超 int64：这一档已无小数，两种口径一致
}

// bigint 与 int64 比大小（-1 / 0 / 1）
static inline int bigint_cmp_int64(ObjBigInt* a, int64_t b) {
    if (bigint_fits_in_int64(a)) {
        int64_t av = bigint_to_int64(a);
        return av < b ? -1 : (av > b ? 1 : 0);
    }
    // 超 int64 ⇒ 绝对值必然大于任何 int64（符号决定大小关系）
    return a->is_negative ? -1 : 1;
}

// 两个**整数** Value（int / bigint）比大小；调用方保证类型
static inline int val_int_cmp(Value a, Value b) {
    int ab = val_is_bigint(a);
    int bb = val_is_bigint(b);
    if (!ab && !bb) {
        int64_t x = val_as_int(a), y = val_as_int(b);
        return x < y ? -1 : (x > y ? 1 : 0);
    }
    if (ab && bb) return bigint_compare(val_as_bigint(a), val_as_bigint(b));
    if (ab) return bigint_cmp_int64(val_as_bigint(a), val_as_int(b));
    return -bigint_cmp_int64(val_as_bigint(b), val_as_int(a));
}

// 任意数值 Value → int64（**精确**）：bigint 装得进就给真值；装不进 / NaN / ±inf ⇒ 0。
//   用于"只能接受 int64"的入口（maths.mod）：装不下时由调用方**明确报错**，不静默截断。
static inline int val_to_int64_exact(Value v, int64_t* out) {
    Value iv = val_to_int_value(v);
    if (val_is_null(iv)) return 0;
    if (val_is_bigint(iv)) {
        ObjBigInt* b = val_as_bigint(iv);
        if (!bigint_fits_in_int64(b)) return 0;
        *out = bigint_to_int64(b);
        return 1;
    }
    *out = val_as_int(iv);
    return 1;
}


// ============================================================================
// 内联辅助函数（供VM外部模块使用）
// ============================================================================

// 将 BigInt 转换为 double（正确处理大数）- 内联版本供外部使用
// 使用 likely 提示编译器：绝大多数 BigInt 都在 int64 范围内
static inline double bigint_to_double(ObjBigInt* bigint) {
#if defined(__GNUC__) || defined(__clang__)
    if (__builtin_expect(bigint->limb_count <= 2, 1)) {
        // 可以用 int64 表示，直接转换
        return (double)bigint_to_int64(bigint);
    }
#else
    if (bigint->limb_count <= 2) {
        return (double)bigint_to_int64(bigint);
    }
#endif
    // 大数：使用 limb 计算 double 值
    // double 有 53 位有效位数，我们需要累加所有 limb
    double result = 0.0;
    double base = 4294967296.0;  // 2^32 = BASE
    // 从高位到低位计算
    for (int i = bigint->limb_count - 1; i >= 0; i--) {
        result = result * base + (double)bigint->limbs[i];
    }
    return bigint->is_negative ? -result : result;
}

// 将 Value 转换为 double（支持 int/float/bigint）- 内联版本供外部使用
// 使用 likely/unlikely 提示编译器优化分支预测
static inline double value_to_double(Value val) {
#if defined(__GNUC__) || defined(__clang__)
    if (__builtin_expect(val_is_int(val), 1)) {
        return (double)val_as_int(val);
    } else if (__builtin_expect(val_is_float(val), 0)) {
        return val_as_double(val);
    } else if (__builtin_expect(val_is_bigint(val), 0)) {
        return bigint_to_double(val_as_bigint(val));
    }
#else
    if (val_is_int(val)) {
        return (double)val_as_int(val);
    } else if (val_is_float(val)) {
        return val_as_double(val);
    } else if (val_is_bigint(val)) {
        return bigint_to_double(val_as_bigint(val));
    }
#endif
    return 0.0;
}

// ============================================================================
// 支持 BigInt 的 Value 辅助函数（在 BigInt 定义之后）
// ============================================================================

// 辅助函数：检查是否是整数类型（包含 VAL_INT 和 BigInt）
static inline int val_is_int_ex(Value v) {
    return val_is_int(v) || val_is_bigint(v);
}

static inline int val_is_num_ex(Value v) {
    return val_is_int(v) || val_is_float(v) || val_is_bigint(v);
}

static inline int64_t val_as_int_ex(Value v) {
    if (val_is_int(v)) {
        return val_as_int(v);
    }
    if (val_is_bigint(v)) {
        ObjBigInt* bigint = val_as_bigint(v);
        return bigint_to_int64(bigint);
    }
    return 0;
}

static inline double val_as_num_ex(Value v) {
    if (val_is_int(v) || val_is_float(v)) {
        return val_as_num(v);
    }
    if (val_is_bigint(v)) {
        return bigint_to_double(val_as_bigint(v));
    }
    return 0.0;
}

// ============================================================================
// 统一值比较（浅比较）— Single Source of Truth
// ============================================================================
// 相关 Issue: 统一与优化 values_equal, dict_key_equals 与 value_deep_equal 的比较逻辑
// 此函数是所有值比较的核心，其他比较函数（values_equal, dict_key_equals,
// value_deep_equal）均基于它构建。

// 检查 BigInt 是否等于 int64（无内存分配，避免临时对象）
static inline int bigint_equals_int64(ObjBigInt* a, int64_t b) {
    // 零值快速路径
    if (a->limb_count == 0 || (a->limb_count == 1 && a->limbs[0] == 0)) {
        return b == 0;
    }
    // 3+ limbs: 值超过 2^64，不可能等于 int64
    if (a->limb_count > 2) return 0;

    // 提取绝对值（base-2^32 小端序）
    uint64_t abs_a;
    if (a->limb_count == 1) {
        abs_a = (uint64_t)a->limbs[0];
    } else {
        abs_a = ((uint64_t)a->limbs[1] << 32) | (uint64_t)a->limbs[0];
    }

    if (a->is_negative) {
        if (b >= 0) return 0;
        uint64_t abs_b = (uint64_t)(-(b + 1)) + 1;  // 安全取绝对值
        return abs_a == abs_b;
    } else {
        if (b < 0) return 0;
        return abs_a == (uint64_t)b;
    }
}

// ★ 2026-11-10（压测发现的不一致，已修）：**带载荷 enum 的载荷比较深度上限**
//   必须 `==` 与 `Array.has / index_of / Dict 键` 两处**共用**。
//   修复前：`==` 走 vm.c 的 value_eq_depth（上限 8），has/index_of 走本文件的
//   value_shallow_equal（上限 4）⇒ 5 层嵌套载荷时 `a == b` 为真、`arr.has(b)` 为假
//   （实测：L5→L4→L3→L2→L1 五层，has 直接给 false）。这类自相矛盾比"两边都保守"更糟。
#define LENO_VALUE_EQ_MAX_DEPTH 8

// 载荷字段的**值比较唯一实现**（不分配、不做 bigint 提升）：
//   `==`（vm.c 的 value_eq_depth）与 `Array.has / index_of / Dict 键`（value_shallow_equal_depth）
//   都调这里 ⇒ 两条路对同一个问题给出同一个答案。
//   覆盖：数值（int/float/bigint 交叉）、字符串、**数组逐元素**、**字典按键值**、
//         嵌套的带载荷 struct；其余对象仍按指针（与既有语义一致）。
static inline int value_payload_field_equal_depth(Value a, Value b, int depth) {
    if (a == b && !val_is_float(a)) return 1;      // 同指针 / 同整数（NaN 必须 false）
    if (val_is_int(a) && val_is_int(b)) return val_as_int(a) == val_as_int(b);
    if (val_is_int(a) && val_is_float(b)) return (double)val_as_int(a) == val_as_double(b);
    if (val_is_float(a) && val_is_int(b)) return val_as_double(a) == (double)val_as_int(b);
    if (val_is_float(a) && val_is_float(b)) return val_as_double(a) == val_as_double(b);
    if (val_is_int(a) && val_is_bigint(b)) return bigint_equals_int64(val_as_bigint(b), val_as_int(a));
    if (val_is_bigint(a) && val_is_int(b)) return bigint_equals_int64(val_as_bigint(a), val_as_int(b));
    if (val_is_bigint(a) && val_is_bigint(b)) {
        return bigint_compare((ObjBigInt*)val_as_obj(a), (ObjBigInt*)val_as_obj(b)) == 0;
    }
    if (!val_is_obj(a) || !val_is_obj(b)) return 0;
    Object* oa = val_as_obj(a);
    Object* ob = val_as_obj(b);
    if (oa->type != ob->type) return 0;
    if (oa->type == OBJ_STRING) {
        ObjString* sa = (ObjString*)oa;
        ObjString* sb = (ObjString*)ob;
        return sa->len == sb->len && memcmp(sa->chars, sb->chars, (size_t)sa->len) == 0;
    }
    if (depth <= 0) return 0;                       // 自引用 / 超深：到顶判不等（保守）
    if (oa->type == OBJ_ARRAY) {
        ObjArray* aa = (ObjArray*)oa;
        ObjArray* ab = (ObjArray*)ob;
        if (aa->count != ab->count) return 0;
        for (int i = 0; i < aa->count; i++) {
            if (!value_payload_field_equal_depth(aa->elements[i], ab->elements[i], depth - 1)) {
                return 0;
            }
        }
        return 1;
    }
    if (oa->type == OBJ_DICT) {
        ObjDict* da = (ObjDict*)oa;
        ObjDict* db = (ObjDict*)ob;
        if (da->acount + da->count != db->acount + db->count) return 0;
        if (da->order && da->order_count > 0) {
            for (int i = 0; i < da->order_count; i++) {
                Value k = da->order[i];
                if (!dict_has(db, k)) return 0;
                if (!value_payload_field_equal_depth(dict_get(da, k), dict_get(db, k),
                                                     depth - 1)) {
                    return 0;
                }
            }
        }
        return 1;
    }
    if (oa->type == OBJ_STRUCT) {
        ObjStruct* sa = (ObjStruct*)oa;
        ObjStruct* sb = (ObjStruct*)ob;
        ObjStructDef* d = sa->def;
        // 只有"带载荷 enum 降级出来的 struct"按值；普通 struct 仍是引用语义
        if (d && d->enum_sig && sb->def == d && d->field_count > 0) {
            for (int i = 0; i < d->field_count; i++) {
                if (!value_payload_field_equal_depth(sa->field_values[i], sb->field_values[i],
                                                     depth - 1)) {
                    return 0;
                }
            }
            return 1;
        }
        return 0;
    }
    return 0;
}

// 核心浅比较：处理基本类型、String 内容、BigInt 值、对象指针
// 快速路径覆盖 null/bool（bit-exact）、同指针对象
// 跨类型支持 int<->float、int<->BigInt
static inline int value_shallow_equal_depth(Value a, Value b, int depth) {
    // 1. 快速路径：bit-exact 相等（涵盖 null, bool, 同指针对象, 相同的 int）
    //   ★ 2026-11-15：**刻意排除 float** —— 与 `==`（vm.c 的 value_eq_depth，那里写着
    //   "NaN == NaN 必须保持 false"）同一口径。此前这里没排除 ⇒ `nan == nan` 是 false，
    //   而 `[nan].has(nan)` 是 **true**、`arr.index_of(nan)` 能命中 —— 同一个问题两个答案 ✗
    //   （与本文件 1503 行"两条路对同一个问题给出同一个答案"的约定直接矛盾）。
    if (a == b && !val_is_float(a)) return 1;

    // 2. 跨类型比较：int <-> float
    if (val_is_int(a) && val_is_float(b)) {
        return (double)val_as_int(a) == val_as_double(b);
    }
    if (val_is_float(a) && val_is_int(b)) {
        return val_as_double(a) == (double)val_as_int(b);
    }

    // 3. 跨类型比较：int <-> BigInt（无内存分配）
    if (val_is_int(a) && val_is_bigint(b)) {
        return bigint_equals_int64(val_as_bigint(b), val_as_int(a));
    }
    if (val_is_bigint(a) && val_is_int(b)) {
        return bigint_equals_int64(val_as_bigint(a), val_as_int(b));
    }

    // 4. 同类型：int
    if (val_is_int(a) && val_is_int(b)) {
        return val_as_int(a) == val_as_int(b);
    }
    // 5. 同类型：float
    if (val_is_float(a) && val_is_float(b)) {
        return val_as_double(a) == val_as_double(b);
    }

    // 6. 对象比较
    if (val_is_obj(a) && val_is_obj(b)) {
        Object* oa = val_as_obj(a);
        Object* ob = val_as_obj(b);
        // a == b 已检查，此处指针不同
        if (oa->type != ob->type) return 0;
        if (oa->type == OBJ_STRING) {
            ObjString* sa = (ObjString*)oa;
            ObjString* sb = (ObjString*)ob;
            if (sa->len != sb->len) return 0;
            // hash 只是"不相等"的快路径：大块串的 hash 可能是 0（惰性未算，见 str_hash_of）
            //   ⇒ 只有**两侧都已知**时才敢据此判不等，否则一律落到逐字节比 ✓
            if (sa->hash != 0 && sb->hash != 0 && sa->hash != sb->hash) return 0;
            for (int i = 0; i < sa->len; i++) {
                if (sa->chars[i] != sb->chars[i]) return 0;
            }
            return 1;
        }
        if (oa->type == OBJ_BIGINT) {
            return bigint_compare((ObjBigInt*)oa, (ObjBigInt*)ob) == 0;
        }
        // ★ 2026-11-10（P4 enum 载荷）：带载荷 enum 的降级 struct **按值**比较
        //   （tag + 载荷逐字段，浅比较）。
        //   为什么必须在这里也补一份：`Array.has / index_of / remove`、Dict 的键比较都走
        //   本函数 —— VM 的 `==`（value_eq_depth）已经按值了，这里不改就会得到
        //   「a == b 为真，但 list.has(b) 为假」这种自相矛盾的观感 ✗
        //   判据是 `def->enum_sig`（普通 struct 仍是引用语义，零变化 ✓）
        if (oa->type == OBJ_STRUCT) {
            ObjStruct* sa = (ObjStruct*)oa;
            ObjStruct* sb = (ObjStruct*)ob;
            ObjStructDef* d = sa->def;
            if (d && d->enum_sig && sb->def == d && d->field_count > 0) {
                // ★ 载荷逐字段比 ⇒ 交给**唯一实现**（与 `==` 同一份，见上方
                //   value_payload_field_equal_depth 的说明：原来这里调的是
                //   value_shallow_equal_depth，深度上限 4 且不走容器 ⇒ 与 `==` 打架）
                return value_payload_field_equal_depth(a, b, depth);
            }
            return 0;
        }
        // 其他对象类型：指针不同即不等
        return 0;
    }

    return 0;
}

// 对外入口：与 `==` **共用同一个深度上限**（否则深层嵌套时两条路结论不一致）
static inline int value_shallow_equal(Value a, Value b) {
    return value_shallow_equal_depth(a, b, LENO_VALUE_EQ_MAX_DEPTH);
}

// ============================================================================
// 深拷贝 API
// ============================================================================

// 深拷贝一个 Value（递归处理数组、字典、结构体等引用类型）
Value value_copy(Value v);

// ============================================================================
// 结构体操作 API
// ============================================================================

// 创建结构体定义
ObjStructDef* struct_def_new(const char* name, int field_count, int method_count);

// 设置结构体字段
void struct_def_set_field(ObjStructDef* def, int index, const char* name, TypeKind type,
                          const char* struct_type_name, Value default_value, int has_default,
                          TypeKind element_type, const char* element_struct_name, int nullable);

// 追加设置 `Dict[K, V]` 的键/值类型（2026-11-15；与 struct_def_set_field 分开是为了
//   不给 5 个既有调用点各加 3 个实参）。key_type/value_type 传 TYPE_UNKNOWN = 未记录。
void struct_def_set_field_dict_info(ObjStructDef* def, int index,
                                    TypeKind key_type, TypeKind value_type,
                                    const char* value_struct_name);

// ★ 2026-11-15：设置 ARRAY / DICT 字段的**递归声明类型树**（jsons.fill 用）。
//   传 NULL = 未记录（保持既有单层行为）。树的所有权归 ObjStructDef（调用方不要 free）。
void struct_def_set_field_container(ObjStructDef* def, int index, ContainerTypeMeta* meta);

// 创建结构体实例
ObjStruct* struct_instance_new(ObjStructDef* def);

// 获取结构体字段索引
int struct_get_field_index(ObjStructDef* def, const char* name);

// 获取结构体字段值
Value struct_get_field(ObjStruct* obj, int index);

// 设置结构体字段值。
// 内联（配合已内联的写屏障）：它是 struct 字段写入的唯一入口，
// 在 OP_STRUCT_INIT / OP_SET_FIELD 等热路径上每字段调用一次。
static inline void struct_set_field(ObjStruct* obj, int index, Value value) {
    if (index < 0 || index >= obj->def->field_count) {
        return;
    }
    obj->field_values[index] = value;
    gc_write_barrier((Object*)obj, value);
}

// 结构体定义查找（运行时）
ObjStructDef* struct_def_find(const char* name);

// 按"可能带模块前缀的名字"查找（S2/2b）："a.Point" ⇒ 先按 (模块名 a, 名字 Point) 精查，
// 取不到再回退裸名查找。不带前缀的名字行为与 struct_def_find 一致。
ObjStructDef* struct_def_find_qualified(const char* qualified_name);

// 在指定模块声明的定义里按裸名查找（S2/2b-2）：最精确的一级，不依赖名字是否等于别名。
ObjStructDef* struct_def_find_in_module(ObjModule* owner, const char* name);

// 注册结构体定义
void struct_def_register(ObjStructDef* def);

// 当前结构体定义表代数（每次注册/覆盖递增），供 VM 内联缓存校验 def 是否被重定义
uint32_t struct_def_generation(void);
// 方法表原地扩展后调用（跨模块 extend）：让方法调用的内联缓存失效（2026-11-02）
void struct_def_touch_generation(void);

// 跨线程：返回当前线程结构体定义表数量（主线程抓取快照）
int struct_def_get_count(void);
// 跨线程：返回当前线程结构体定义表第 i 个定义
ObjStructDef* struct_def_get(int i);
// 跨线程：将主线程的定义导入当前（子）线程的定义表
void struct_def_import_from_thread(ObjStructDef** defs, int count);

// 更新所有结构体方法函数的 module 指针
void struct_def_update_method_modules(ObjModule* old_module, ObjModule* new_module);

// 跨模块同名类型的冲突判定（四张定义表共用，实现在 object_struct.c；见 docs 的 S2）。
// struct/cstruct/face/enum 四张表都是**全局、只按名字**索引，后注册者覆盖先注册者；
// 而字段索引/成员值是在编译期按**各自模块**的定义定死的 ⇒ 覆盖后 A 模块生成的访问
// 会读到 B 定义里的同序号字段（静默错值，实测见 S2）。
//
// 判定分三层：
//   - **声明来源相同 / 未知**（同模块重注册、子线程按指针重注册、编译期早期注册、
//     反序列化产生的定义）⇒ 放行，避免误报；
//   - 来源不同但**形状完全一致**（same_shape ⇒ 字段序号、方法名、成员值都对得上）⇒ 放行：
//     此时"覆盖"在行为上是空操作，报错反而是误伤（语料里就有这种同名同形的写法）；
//   - 来源不同且**形状不一致** ⇒ 冲突：报错并让调用方**保留先注册的那份**（不再覆盖）。
// same_shape 由各方调用点用自己那份逐项比对得出（字段/方法/impl/关联常量、enum 成员值等）。
// 返回 1 = 已报错（调用方应保留先注册的那份，不要再覆盖）。
int def_owner_conflict(const char* kind, const char* name,
                       ObjModule* old_owner, ObjModule* new_owner, int same_shape);

// NULL 安全的字符串相等（跨模块同名形状比对用，四张定义表共用；实现见 object_struct.c）
int def_str_eq(const char* a, const char* b);

// ★ 2026-12-30：动态模块包（bundle:// 路径）里的类型是**隔离副本** —— 与宿主同名类型
//   共存（不覆盖、不报跨模块同名冲突）；运行期类型查找按 owner 限定优先（OP_GET_STRUCT_DEF
//   的第 ①/② 级），所以两份各用各的 ✓ 实现见 object_struct.c。
int def_owner_is_bundle(ObjModule* owner);

// ============================================================================
// face 定义管理
// ============================================================================

ObjFaceDef* face_def_new(const char* name, int method_count);
void face_def_set_type_params(ObjFaceDef* def, int count, char** names, char** constraints);
void face_def_register(ObjFaceDef* def);
ObjFaceDef* face_def_find(const char* name);
int struct_implements_face(ObjStructDef* struct_def, ObjFaceDef* face_def);
int struct_def_has_face_method(const char* struct_name, const char* method_name, int* out_param_count, TypeKind* out_return_type);

// ---- ★ 2026-12-04：impl 声明的 **face 类型实参**（`impl Cmp[int]` 的 [int]）----
// 为什么需要：`struct_implements_face` 只比 face **名字** ⇒ `Cmp[string] c = new IntCmp()`
//   （IntCmp 只 impl Cmp[int]）静默通过，运行期 `c.cmp("x")` 才在 `cmp(int)` 里炸。
// 数据来源：语义层从**本模块 AST**（`ast->u.struct_def.impl_type_args`）登记，
//   登记前先过 `resolve_alias_in_type`（别名/模块限定名归一，与检查点同口径）。
// 口径：**未知就放行**（宁漏不误报）—— 跨模块 import 的 struct 没有这份数据（符号表
//   目前不存 impl 实参），以及任一侧实参缺失/含类型形参时都不判。
void face_impl_args_register(const char* struct_name, const char* face_name,
                             TypeInfo* const* args, int arg_count);
// 返回 1 = 兼容（或信息不足）；0 = **明确**不兼容（实参个数或某一位对不上）
int face_impl_args_compatible(const char* struct_name, const char* face_name, TypeInfo* want_face);

// ============================================================================
// enum 定义管理
// ============================================================================

// 创建 enum 定义
ObjEnumDef* enum_def_new(const char* name, int member_count);

// 设置 enum 成员
void enum_def_set_member(ObjEnumDef* def, int index, const char* name, int64_t value);

// 查找 enum 成员值
// 返回 1 = 找到（*out_value 被写入），0 = 没有这个成员。
// 不再用「返回 -1 表示未找到」：枚举成员值本身可以是负数（enum E { A = -1 }），
// 旧写法会把合法成员误报成「没有成员」（历史上多个调用方都这么判）。
int enum_def_lookup_member_value(ObjEnumDef* def, const char* name, int64_t* out_value);

// enum 定义查找（运行时）
ObjEnumDef* enum_def_find(const char* name);

// 注册 enum 定义
void enum_def_register(ObjEnumDef* def);

// C 布局结构体定义创建
ObjCStructDef* cstruct_def_new(const char* name, int field_count, int total_size, int alignment);

// 设置 C 布局结构体字段
void cstruct_def_set_field(ObjCStructDef* def, int index, const char* name, TypeKind type, int offset, int size, int array_dim, const char* struct_name, TypeKind element_type);

// 查找 C 布局结构体字段
CStructFieldInfo* cstruct_def_find_field(ObjCStructDef* def, const char* name);

// 获取 C 布局结构体字段索引
int cstruct_get_field_index(ObjCStructDef* def, const char* name);

// C 布局结构体实例创建
ObjCStruct* cstruct_new(ObjCStructDef* def);

// 从指针创建 C 布局结构体实例（不拥有内存）
ObjCStruct* cstruct_from_ptr(ObjCStructDef* def, void* ptr);

// 实例 / 元素视图 / 嵌套视图是否仍然可用（2026-11-16 提为公共）
//   判据：自己的 data 非 NULL；元素视图的父数组未 free_all；嵌套视图的父实例存活；
//         来自 `Ptr[cstruct]` 下标时指针未被 ffi.free。
//   字段读写的 VM 指令与 `to_ptr()/to_str()/hex()` 共用这一处判定。
int cstruct_is_alive(ObjCStruct* co);

// 注册 C 布局结构体定义
void cstruct_def_register(ObjCStructDef* def);

// 查找 C 布局结构体定义
ObjCStructDef* cstruct_def_find(const char* name);

// 取字段地址并包成 FFI 指针（OP_GET_FIELD_ADDR 的构造部分）—— **语义唯一来源**（§8.84）。
// 前置条件由调用方校验：obj 是 cstruct 且 0 <= field_idx < def->field_count。
// 返回**非拥有**（owned=0）的 ObjFFIPointer；分配失败返回 NULL（调用方自行报"内存不足"）。
ObjFFIPointer* cstruct_field_addr_new(ObjCStruct* obj, int field_idx);

// 获取字段值
Value cstruct_get_field_value(ObjCStruct* obj, int field_index);

// 设置字段值
void cstruct_set_field_value(ObjCStruct* obj, int field_index, Value value);

// C 布局结构体数组创建
ObjCStructArray* cstruct_array_new(ObjCStructDef* def, int count);

// 从 cstruct 数组获取指定索引的元素（返回临时 cstruct 实例，不拥有内存）
ObjCStruct* cstruct_array_get(ObjCStructArray* array, int index);

// 释放 C 布局结构体数组
void cstruct_array_free(ObjCStructArray* array);

// cstruct 方法支持
void cstruct_init_methods(void);
void cstruct_mark_methods(void);
void cstruct_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);
ObjNative* cstruct_find_method(const char* name);

// 查找结构体方法
ObjNative* struct_find_method(const char* name);
void struct_mark_methods(void);

// ============================================================================
// 绑定方法支持
// ============================================================================

// 创建绑定方法
ObjBoundMethod* bound_method_new(Value receiver, ObjNative* method);
ObjBoundMethod* bound_closure_method_new(Value receiver, ObjClosure* closure);

// 查找数组方法
ObjNative* array_find_method(const char* name);

// 查找字符串方法
ObjNative* string_find_method(const char* name);

// 查找数字方法
ObjNative* number_find_method(const char* name);

// 查找字典方法
ObjNative* dict_find_method(const char* name);

// 查找文件方法
ObjNative* file_find_method(const char* name);

ObjNative* thread_find_method(const char* name);
ObjNative* channel_find_method(const char* name);

// 原子整数（2026-11-26）：跨线程共享的可变状态，封闭操作集（add/sub/load/store/cas/swap）
ObjNative* atomic_find_method(const char* name);
void atomic_register_method(const char* name, ObjNative* method,
                            TypeKind return_type, TypeKind return_element_type,
                            NativeParamSpec params);
void atomic_init_methods(void);
void atomic_mark_methods(void);
void atomic_free_all(void);
ObjAtomic* atomic_new(int64_t init);

void thread_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);
void channel_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);

void thread_init_methods(void);
void channel_init_methods(void);
void thread_mark_methods(void);
void channel_mark_methods(void);

void threads_init_instance_methods(void);

// 查找结构体方法
ObjNative* struct_find_method(const char* name);

// 初始化数组方法表
void array_init_methods(void);

// 标记所有数组方法对象（供 GC 使用）
void array_mark_methods(void);

// 初始化文件方法表
void file_init_methods(void);

// 标记所有文件方法对象（供 GC 使用）
void file_mark_methods(void);

// ============================================================================
// 通用方法注册表（所有内置类型共享）
// ============================================================================

#include "method_table.h"

// 方法注册/查找 API（各类型保留独立函数名，内部调用通用 method_table_* 函数）

// Array
void array_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);

// String
void string_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);


// File
void file_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);


// Socket
void socket_init_methods(void);
void socket_mark_methods(void);
void socket_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);
ObjNative* socket_find_method(const char* name);

// Dict
void dict_init_methods(void);
void dict_mark_methods(void);
void dict_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);


// Struct
void struct_init_methods(void);
void struct_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);

// CStruct
void cstruct_init_methods(void);
void cstruct_mark_methods(void);
void cstruct_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);

// Thread
void thread_init_methods(void);
void thread_mark_methods(void);
void thread_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);

// Channel
void channel_init_methods(void);
void channel_mark_methods(void);
void channel_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);

// Number
void number_init_methods(void);
void number_mark_methods(void);
void number_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);

// ============================================================================
// 协程系统 API
// ============================================================================

// 创建协程对象
ObjCoroutine* coroutine_new(ObjClosure* closure);

// 创建 Future 对象
ObjFuture* future_new(void);

// 完成 Future 并设置结果
void future_complete(ObjFuture* future, Value result);

// 完成 Future 并设置错误
void future_fail(ObjFuture* future, Value error);

// 初始化事件循环
void event_loop_init(EventLoop* loop);

// 运行事件循环直到所有协程完成
void event_loop_run(EventLoop* loop);

// 带超时地运行事件循环（TH17）：timeout_ms > 0 最多跑这么久
//   返回 1 = 全部完成；0 = 超时停下（状态保留，可再次 run / run_for）
int event_loop_run_for(EventLoop* loop, uint64_t timeout_ms);

// 停止事件循环
void event_loop_stop(EventLoop* loop);

// 从"待抛错误"列表里移除一条同一个错误值（2026-11-16）
//   `await` 一个**已完成且失败**的 Future、或 `asyncs.all` 抛出某个 Future 的错误时调用
//   ⇒ 那条错误已被消费，`asyncs.run()` 结尾不再重复抛（见 coroutine.c 的实现注释）
void event_loop_consume_error(EventLoop* loop, Value err);

// ★ 2026-11-14：async 调用的"静默丢活"兜底
//   · coroutine_note_async_call：每次创建 async 协程时记一笔（没有事件循环时用来计数）
//   · vm_warn_pending_async：程序退出前检查"还有协程没跑/没跑完"并向 stderr 打警告
void coroutine_note_async_call(void);
void vm_warn_pending_async(void);

// 添加定时器
void event_loop_add_timer(EventLoop* loop, uint64_t wake_time, ObjCoroutine* coroutine);

// 添加协程到就绪队列
void event_loop_add_ready(EventLoop* loop, ObjCoroutine* coroutine);

// 获取当前时间（毫秒）
uint64_t current_time_ms(void);

// 休眠指定毫秒
void sleep_ms(uint64_t ms);

// 全局事件循环（在 VM 中使用）
extern EventLoop* g_event_loop;

#endif // LENO_VALUE_H
