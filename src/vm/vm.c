#include "../include/leno_vm_runtime.h"
#include "../include/string_table.h"
#include "../include/native.h"
#include "../include/leno_diag.h"     // 「没有方法」等文案的单一事实来源（与语义层共用 ✓）
#include "../module/ffi/ffi_clib.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <limits.h>

// ============================================================================
// 跳转表优化配置（Computed Goto）
// 1. GCC/Clang：自动启用跳转表（VM_USE_JUMPTABLE = 1）
// 2. MSVC：自动回退到 switch 模式（VM_USE_JUMPTABLE = 0）
// 3. 强制切换：编译时添加 -DVM_FORCE_SWITCH 或 -DVM_FORCE_JUMPTABLE
//
#if defined(__GNUC__) || defined(__clang__)
    #define VM_USE_JUMPTABLE 1
    #define unlikely(x) __builtin_expect(!!(x), 0)
    #define likely(x)   __builtin_expect(!!(x), 1)
#else
    #define VM_USE_JUMPTABLE 0
    #define unlikely(x) (x)
    #define likely(x)   (x)
#endif

// 手动覆盖（用于测试）
#if defined(VM_FORCE_JUMPTABLE)
    #undef VM_USE_JUMPTABLE
    #define VM_USE_JUMPTABLE 1
#endif
#if defined(VM_FORCE_SWITCH)
    #undef VM_USE_JUMPTABLE
    #define VM_USE_JUMPTABLE 0
#endif

// 主线程使用全局 VM 以获得最佳性能
VM vm = {0};
int vm_initialized = 0;

// ============================================================================
// 单文件打包（-p --onefile）释放出的**资源目录**（含结尾分隔符；未解包时为空串）
// ----------------------------------------------------------------------------
// ⚠ 存储**必须定义在 core**（`sources_core.txt`）里，理由：
//   · 读它的是 `src\module\dirs\dirs.c`（`dirs.res_dir()`，也在 core）；
//   · 写它的是 `src\vm_main.c`（解包后调用 `vm_set_res_dir()`），
//     而 vm_main.c **只属于 VM-only 构建**（`sources_vm.txt`，见 build_vm.bat）。
//   ⇒ 若把它定义在 vm_main.c，带编译器的 `leno.exe`（core + compiler，不含 vm_main.c）
//     一旦让 dirs.c 引用它就会 **undefined reference 链接失败**。
// ============================================================================
static char g_res_dir[MAX_PATH_LEN] = {0};

const char* vm_res_dir(void) { return g_res_dir; }

// 供 VM 运行时（vm_main.c）在解包完成后写入；传 NULL / 空串表示"本次未解包"。
void vm_set_res_dir(const char* dir) {
    if (!dir || !dir[0]) { g_res_dir[0] = '\0'; return; }
    snprintf(g_res_dir, sizeof(g_res_dir), "%s", dir);
}

// 主程序 VM 全局变量（效率第一）
// 子线程使用独立的局部 VM，不共享此全局变量


// ============================================================================
// INC/DEC 操作码公共辅助函数
// ============================================================================

// 执行增减计算（delta: +1 表示 INC, -1 表示 DEC）
// 返回新的 Value，保持原操作数类型
static inline Value do_inc_dec(Value val, int delta, int* error) {
    *error = 0;

    if (!val_is_num(val)) {
        *error = 1;
        return val_null();
    }

    // 如果值是 BigInt，直接使用 BigInt 运算
    if (val_is_bigint(val)) {
        ObjBigInt* big_val = val_as_bigint(val);
        ObjBigInt* big_delta = bigint_from_int64(delta);
        Value result = bigint_add(big_val, big_delta);
        return result;
    }

    // float 保持小数部分（此前先转 int64 再 +1 再转回 float ⇒ 1.5++ 变 2.0 ✗）
    if (val_is_float(val)) {
        return val_float(val_as_num(val) + (double)delta);
    }

    // 获取旧值
    int64_t old_int = (int64_t)val_as_num(val);

    // 计算新值
    int64_t new_int = old_int + delta;

    // 检查 int64 溢出
    if ((delta > 0 && old_int > INT64_MAX - delta) ||
        (delta < 0 && old_int < INT64_MIN - delta)) {
        // int64 溢出，使用 BigInt
        ObjBigInt* big_val = bigint_from_int64(old_int);
        ObjBigInt* big_delta = bigint_from_int64(delta);
        return bigint_add(big_val, big_delta);
    }

    // 检查是否超出 int32 范围
    if (new_int < INT32_MIN || new_int > INT32_MAX) {
        return val_bigint_from_int64(new_int);
    }

    // 保持操作数的类型
    if (val_is_bigint(val)) {
        // 原来是 BigInt，保持为 BigInt（但值已经在 int32 范围内）
        return val_bigint_from_int64(new_int);
    } else {
        return val_int((int)new_int);
    }
}

// 注意：bigint_to_double 和 value_to_double 现在定义在 leno_value.h 中作为 static inline
// 这样所有模块都可以内联使用这些函数，避免函数调用开销

// 将 Value 转换为数组/字符串索引（int）
// 返回 1 表示成功，0 表示失败（非数字类型）
static inline int value_to_index(Value val, int* index) {
    if (val_is_int(val)) {
        *index = val_as_int(val);
        return 1;
    } else if (val_is_float(val)) {
        *index = (int)val_as_num(val);
        return 1;
    } else if (val_is_bigint(val)) {
        // 使用 value_to_double 处理超出 int64 范围的 BigInt
        *index = (int)value_to_double(val);
        return 1;
    }
    return 0;
}

// ============================================================================
// 类型特化指令 BigInt 运算通用辅助函数
// ============================================================================

// 检查两个操作数是否需要使用 BigInt 运算（当任一操作数超出 int64 范围时）
static inline int need_bigint_arith(Value va, Value vb) {
    if (val_is_bigint(va) && !bigint_fits_in_int64(val_as_bigint(va))) return 1;
    if (val_is_bigint(vb) && !bigint_fits_in_int64(val_as_bigint(vb))) return 1;
    return 0;
}

// 获取操作数的 BigInt 指针（如果是 int 则创建临时 BigInt）
static inline ObjBigInt* get_bigint_operand(Value v) {
    if (val_is_bigint(v)) {
        return val_as_bigint(v);
    }
    return bigint_from_int64(val_as_int(v));
}

// 根据 int64 结果推送 Value（自动选择 int 或 BigInt）
// 注意：此函数不处理 int64 溢出，调用前需要确保不会溢出
// 定义在 vminc/vm_helpers.inc 中，以便在 vm_run_with_vm 的 #define vm (*vm_ptr) 上下文中正确展开

// 比较两个 Value（支持 BigInt 超出 int64 范围的情况）
// 返回值: -1(a<b), 0(a==b), 1(a>b)
static inline int compare_values(Value va, Value vb) {
    // 如果都不是超大 BigInt，使用 int64 比较
    if (bigint_fits_in_int64(get_bigint_operand(va)) && 
        bigint_fits_in_int64(get_bigint_operand(vb))) {
        int64_t a = val_is_bigint(va) ? bigint_to_int64(val_as_bigint(va)) : val_as_int(va);
        int64_t b = val_is_bigint(vb) ? bigint_to_int64(val_as_bigint(vb)) : val_as_int(vb);
        return (a < b) ? -1 : (a > b) ? 1 : 0;
    }
    // 使用 BigInt 比较
    return bigint_compare(get_bigint_operand(va), get_bigint_operand(vb));
}

// 比较 Value 和 int64 立即数
static inline int compare_value_imm(Value va, int64_t imm) {
    if (val_is_bigint(va) && !bigint_fits_in_int64(val_as_bigint(va))) {
        // 超大 BigInt 与立即数比较
        ObjBigInt* bigint_imm = bigint_from_int64(imm);
        int result = bigint_compare(val_as_bigint(va), bigint_imm);
        return result;
    }
    int64_t a = val_is_bigint(va) ? bigint_to_int64(val_as_bigint(va)) : val_as_int(va);
    return (a < imm) ? -1 : (a > imm) ? 1 : 0;
}

// ============================================================================
// OP_SWITCH_LOOKUP 的查找逻辑 —— **语义唯一来源**（§8.61）
//   在按类型分组排好序的 case 值数组里查 switch_val，返回匹配下标；
//   -1 = 未匹配（走 default）。类型不匹配按原实现的语义**直接放弃查找**
//   （`break` 出整个循环，而不是继续探测）。
// 所有调用方都必须调它：各写一套二分查找迟早会分叉，
// 而分叉表现为"某些值悄悄跳到错误分支"。
// arr_val 传 Value（而不是 ObjArray*），使声明只依赖 Value —— 头文件零耦合，
// 且与原实现的 OBJ_ARRAY 检查天然合一。
// ============================================================================
int switch_lookup_index(Value switch_val, Value arr_val, int case_count) {
    if (case_count <= 0) return -1;
    if (!val_is_obj(arr_val) || val_as_obj(arr_val)->type != OBJ_ARRAY) return -1;

    ObjArray* arr = (ObjArray*)val_as_obj(arr_val);
    int matched_index = -1;

    // 根据类型选择比较策略
    if (val_is_int(switch_val)) {
        // 整数二分查找
        int64_t target = val_as_int(switch_val);
        int lo = 0, hi = case_count - 1;
        while (lo <= hi) {
            int mid = lo + (hi - lo) / 2;
            Value cv = arr->elements[mid];
            int64_t cmp_val;
            if (val_is_int(cv)) {
                cmp_val = val_as_int(cv);
            } else if (val_is_bigint(cv)) {
                int c = compare_values(switch_val, cv);
                if (c == 0) { matched_index = mid; break; }
                if (c < 0) { hi = mid - 1; }
                else { lo = mid + 1; }
                continue;
            } else {
                break;  // 类型不匹配，回退
            }
            if (cmp_val == target) { matched_index = mid; break; }
            else if (cmp_val < target) { lo = mid + 1; }
            else { hi = mid - 1; }
        }
    } else if (val_is_bigint(switch_val)) {
        // BigInt 二分查找
        int lo = 0, hi = case_count - 1;
        while (lo <= hi) {
            int mid = lo + (hi - lo) / 2;
            Value cv = arr->elements[mid];
            if (val_is_int(cv) || val_is_bigint(cv)) {
                int c = compare_values(switch_val, cv);
                if (c == 0) { matched_index = mid; break; }
                if (c < 0) { hi = mid - 1; }
                else { lo = mid + 1; }
            } else {
                break;
            }
        }
    } else if (val_is_float(switch_val)) {
        // 浮点数二分查找
        double target = val_as_double(switch_val);
        int lo = 0, hi = case_count - 1;
        while (lo <= hi) {
            int mid = lo + (hi - lo) / 2;
            Value cv = arr->elements[mid];
            if (val_is_float(cv)) {
                double cmp_val = val_as_double(cv);
                if (cmp_val == target) { matched_index = mid; break; }
                else if (cmp_val < target) { lo = mid + 1; }
                else { hi = mid - 1; }
            } else {
                break;
            }
        }
    } else if (val_is_string(switch_val)) {
        // 字符串二分查找（按字典序）
        ObjString* target = (ObjString*)val_as_obj(switch_val);
        int lo = 0, hi = case_count - 1;
        while (lo <= hi) {
            int mid = lo + (hi - lo) / 2;
            Value cv = arr->elements[mid];
            if (val_is_string(cv)) {
                ObjString* cs = (ObjString*)val_as_obj(cv);
                // 先比 hash（快速路径）
                if (cs->hash == target->hash && cs->len == target->len) {
                    if (memcmp(cs->chars, target->chars, cs->len) == 0) {
                        matched_index = mid;
                        break;
                    }
                }
                // hash 不等，按字典序比较
                int min_len = cs->len < target->len ? cs->len : target->len;
                int cmp = memcmp(cs->chars, target->chars, min_len);
                if (cmp == 0) {
                    cmp = cs->len - target->len;
                }
                if (cmp == 0) { matched_index = mid; break; }
                else if (cmp < 0) { lo = mid + 1; }
                else { hi = mid - 1; }
            } else {
                break;
            }
        }
    }

    return matched_index;
}

// ============================================================================
// OP_STRING_ADD 的语义唯一来源（§8.64）
//   字符串拼接：两侧都是 ObjString 时走 str_concat（正确处理内嵌 NUL），
//   否则把两侧都转成字符串（value_to_string）再拼。
// 所有调用方都必须调它 —— 各写一套拼接迟早分叉，
// 而分叉表现是"某些值拼出来不一样"。
// 纯 Value→Value：不碰 VM 状态、不报错（任何值都能转成字符串）。
// ============================================================================
Value string_add(Value a, Value b) {
    // 快速路径：两个操作数都是 ObjString，直接使用 str_concat（正确处理 null 字节）
    if (val_is_obj(a) && val_as_obj(a)->type == OBJ_STRING &&
        val_is_obj(b) && val_as_obj(b)->type == OBJ_STRING) {
        ObjString* result = str_concat((ObjString*)val_as_obj(a), (ObjString*)val_as_obj(b));
        return val_obj((Object*)result);
    }

    // 将两个值都转换为字符串
    char* str_a = value_to_string(a);
    char* str_b = value_to_string(b);

    // 计算新字符串长度（转换后的字符串不含 null 字节，strlen 安全）
    int len_a = (int)strlen(str_a);
    int len_b = (int)strlen(str_b);
    int total_len = len_a + len_b;

    // 创建新字符串
    ObjString* result = str_alloc(total_len);
    memcpy(result->chars, str_a, len_a);
    memcpy(result->chars + len_a, str_b, len_b);
    result->chars[total_len] = '\0';
    // ★ 必须补上 char_len：str_alloc 把它留成 0（"调用者需在填充内容后设置"），
    //   而 str->len() / slice / to_lower 等都**直接读这个缓存**。
    //   漏了它的后果是**静默**的：`("abc" + 1).len()` 返回 0、`.slice(0,2)` 返回空串、
    //   `.to_lower()` 把 0 继续传下去；只有内容（byte_len/打印）看起来是对的，
    //   所以极难定位（本仓库 2026-10-06 由 LenoWeb 的 URL 归一化踩到）。
    //   str_concat 走 str_new（内部已算），这条 value_to_string 路径是唯一的缺口。
    result->char_len = utf8_char_len(result->chars, total_len);
    result->hash = hash_string(result->chars, total_len);

    // 释放临时字符串
    free(str_a);
    free(str_b);

    return val_obj((Object*)result);
}

// ============================================================================
// 类型判定 / 转换的**叶子口径** + **递归类型规格**（type spec）
// ----------------------------------------------------------------------------
// 历史问题（栈式时代就有、移植后照抄）：指令里只带得动**一个**泛型实参（TypeKind 字节），
//   于是 `Dict[K,V]` 的 K/V 没有通道、`Array[Array[int]]` 只能看一层、
//   `Array[Rect]` 丢掉 struct 名字 ⇒ 一律退化成"顶层是不是容器"。
// 现在分两条路（发射端怎么选见 codegen_expr.c 的 type_needs_spec）：
//   ① 叶子类型（int/string/… 、裸 Array/Dict、带名字的 struct/face/enum）⇒
//      紧凑指令 OP_TYPE_CHECK / OP_AS_CAST（1 个 TypeKind + 可选名字常量），
//      与旧版**逐字节一致**，热路径（`case is Rect` 之类）零开销变化；
//   ② 泛型实参带约束（`Array[int]`、`Dict[string,string]`、`Array[Array[int]]`、
//      `Array[Rect]`、`Ptr[u8]` …）⇒ OP_TYPE_CHECK_SPEC / OP_AS_CAST_SPEC，
//      指令后跟**递归类型规格**（格式见 leno_vm.h），判定递归到底。
// 叶子口径只此一份（value_matches_kind），两条路共用 ⇒ 不会漂移。
// ============================================================================
static int value_matches_kind(Value v, TypeKind kind) {
    switch (kind) {
        // 无约束：发射端会把 UNKNOWN/INFER 归一成 ANY，这里一并放行
        case TYPE_ANY:
        case TYPE_UNKNOWN:
        case TYPE_INFER:
            return 1;
        case TYPE_INT:
            return val_is_int(v) || val_is_bigint(v);
        case TYPE_BIGINT:
            return val_is_bigint(v);
        case TYPE_FLOAT:
            return val_is_float(v);
        case TYPE_STRING:
            return val_is_obj(v) && val_as_obj(v)->type == OBJ_STRING;
        case TYPE_BOOL:
            return val_is_bool(v);
        case TYPE_NULL:
            return val_is_null(v);
        case TYPE_ARRAY:
            return val_is_obj(v) && val_as_obj(v)->type == OBJ_ARRAY;
        case TYPE_DICT:
            return val_is_obj(v) && val_as_obj(v)->type == OBJ_DICT;
        case TYPE_STRUCT:
        case TYPE_FACE:
            // face 在运行期就是 struct 实例（具体是谁要比名字，见 kind_name_matches）
            return val_is_obj(v) && val_as_obj(v)->type == OBJ_STRUCT;
        case TYPE_ENUM:
            // 枚举成员在运行期就是 int；`Color` 这种"枚举定义对象"也存在（见 type_check_value）
            return val_is_int(v) || val_is_bigint(v) ||
                   (val_is_obj(v) && val_as_obj(v)->type == OBJ_ENUM_DEF);
        case TYPE_FILE:
            return val_is_obj(v) && val_as_obj(v)->type == OBJ_FILE;
        case TYPE_SOCKET:
            return val_is_obj(v) && val_as_obj(v)->type == OBJ_SOCKET;
        case TYPE_CHANNEL:
            return val_is_obj(v) && val_as_obj(v)->type == OBJ_CHANNEL;
        case TYPE_THREAD:
            return val_is_obj(v) && val_as_obj(v)->type == OBJ_THREAD;
        case TYPE_CLIB:
            // clib 句柄（ffi.load 的结果）；嵌套在 Array/Dict 规格里也要认得
            return val_is_obj(v) && val_as_obj(v)->type == OBJ_FFI_LIBRARY;
        case TYPE_FUNCTION:
            return val_is_obj(v) &&
                   (val_as_obj(v)->type == OBJ_CLOSURE ||
                    val_as_obj(v)->type == OBJ_NATIVE ||
                    val_as_obj(v)->type == OBJ_FFI_CALLBACK);
        case TYPE_PTR:
        case TYPE_PTR_GENERIC:
            return val_is_obj(v) &&
                   (val_as_obj(v)->type == OBJ_FFI_POINTER ||
                    val_as_obj(v)->type == OBJ_FFI_LIBRARY ||
                    val_as_obj(v)->type == OBJ_FFI_CALLBACK);
        default:
            // 其余（FFI 数值窄类型等）**fail-closed**：判不出来就说不匹配
            // —— 与 type_check_value 的 default 同口径（收窄进不去，好过拿脏值去用）
            return 0;
    }
}

// 带名字的三种（struct / face / enum）的**名字判定**—— 紧凑指令与类型规格共用，避免漂移。
static int kind_name_matches(Value value, TypeKind kind, const char* name) {
    if (!name) return 0;

    if (kind == TYPE_STRUCT) {
        return val_is_obj(value) && val_as_obj(value)->type == OBJ_STRUCT &&
               ((ObjStruct*)val_as_obj(value))->def &&
               ((ObjStruct*)val_as_obj(value))->def->name &&
               strcmp(((ObjStruct*)val_as_obj(value))->def->name, name) == 0;
    }
    if (kind == TYPE_FACE) {
        if (!val_is_obj(value) || val_as_obj(value)->type != OBJ_STRUCT) return 0;
        ObjStruct* obj = (ObjStruct*)val_as_obj(value);
        if (!obj->def) return 0;
        ObjFaceDef* fdef = face_def_find(name);
        return fdef ? struct_implements_face(obj->def, fdef) : 0;
    }
    if (kind == TYPE_ENUM) {
        // 枚举成员是 int ⇒ 从"值"无从校验它属于哪个 enum（语言本身也不区分），放行；
        // 传的是 enum 定义对象（`c is Color` 里 c == Color）时才比名字
        if (val_is_int(value) || val_is_bigint(value)) return 1;
        if (val_is_obj(value) && val_as_obj(value)->type == OBJ_ENUM_DEF) {
            ObjEnumDef* edef = (ObjEnumDef*)val_as_obj(value);
            return edef->name && strcmp(edef->name, name) == 0;
        }
        return 0;
    }
    return 0;
}

// 嵌套深度上限：自引用容器（`a.add(a)`）会让递归判定无限下行 ⇒ 到顶即 fail-closed。
#define TYPE_SPEC_MAX_DEPTH 32

// ============================================================================
// 类型规格的**唯一格式认知**（2026-11-17 单源化）
// ----------------------------------------------------------------------------
// 历史上这个格式有三份独立实现：发射端（codegen_expr.c 的 emit_type_spec）、
// 执行端（这里）、**校验器**（bytecode_verify.c 的 spec_scan）—— 改格式要记得三处一起改，
// 漏一处就会出现"合法字节码被判成损坏"或"签名被当成下一条指令"。2026-11-17 补 TYPE_FUNCTION
// 时又踩了一次（校验器不认识新变体）⇒ 现在把**读侧**收敛到这里：
//   · `type_spec_size*`：只算长度（运行期要推进 ip、反汇编要算指令总长）；
//   · `type_spec_verify`：严格模式 —— 算长度的同时校验 kind 合法 + struct/face/enum 的
//     名字常量索引在 chunk 常量表内（字节码校验器用）；
//   · `type_spec_render`：渲染成可读文本（反汇编 + `as` 失败警告用）。
// 发射端仍是"写侧"，但 codegen 每发完一条规格都会调 `type_spec_verify` **自检**
// （见 emit_type_spec_op）⇒ 两侧一旦不一致，编译当场报内部错误，不会拖到运行期。
// ============================================================================

// 递归走一遍规格。返回占用的字节数；非法/越界返回 0（strict）或已走的字节数（lenient）。
//   strict = 0：字节码已通过校验器 ⇒ 相信它，只算长度（被截断时返回已走部分，供反汇编兜底）
//   strict = 1：kind 越界 / 名字常量索引越界 / 被截断 / 嵌套过深 ⇒ 直接 0
//   chunk 只在 strict 时用（常量表边界），NULL = 跳过名字索引检查
//   root  = 规格起点（只为把"第几字节出错"算出来）；err 非空时回填原因与规格内偏移
typedef struct {
    int off;              // 出错处相对规格起点的字节偏移
    const char* reason;   // 静态字符串（不拥有）
} SpecErr;

static int spec_scan_rec(const uint8_t* root, const uint8_t* spec, const uint8_t* end,
                         const Chunk* chunk, int depth, int strict, SpecErr* err) {
    // 嵌套深度：严格模式用 TYPE_SPEC_MAX_DEPTH（与 type_spec_match 同一上限 ——
    //   以前这里用 64、判定用 32 ⇒ 33~64 层的规格"能过校验却在 as/is 时静默判不匹配"，
    //   现在校验期就 fail-closed）；宽松模式仍是 64（反汇编兜底，只求不越界）。
    int max_depth = strict ? TYPE_SPEC_MAX_DEPTH : 64;
    if (!spec || depth > max_depth) {
        if (err && !err->reason) { err->off = (int)(spec - root); err->reason = "嵌套层数超限"; }
        return 0;
    }
    if (strict && end && spec >= end) {
        if (err && !err->reason) { err->off = (int)(spec - root); err->reason = "越过 chunk 末尾（截断）"; }
        return 0;
    }
    TypeKind k = (TypeKind)spec[0];
    if (strict && (int)k >= (int)TYPE_KIND_COUNT) {
        if (err && !err->reason) {
            err->off = (int)(spec - root);
            err->reason = "类型 kind 非法（超出 TypeKind 范围）";
        }
        return 0;
    }
    int n = 1;
    if (k == TYPE_STRUCT || k == TYPE_FACE || k == TYPE_ENUM) {
        if (end && spec + 3 > end) {   // 名字常量索引（大端 16 位）被截断
            if (strict && err && !err->reason) {
                err->off = (int)(spec - root);
                err->reason = "struct/face/enum 的名字常量索引被截断";
            }
            return strict ? 0 : n;
        }
        if (strict && chunk) {
            int idx = ((int)spec[1] << 8) | (int)spec[2];
            if (idx < 0 || idx >= chunk->const_cnt) {
                if (err && !err->reason) {
                    err->off = (int)(spec - root);
                    err->reason = "struct/face/enum 的名字常量索引越界";
                }
                return 0;
            }
        }
        n += 2;
    } else if (k == TYPE_ARRAY) {
        int c = spec_scan_rec(root, spec + n, end, chunk, depth + 1, strict, err);
        if (strict && c <= 0) return 0;
        n += c;
    } else if (k == TYPE_DICT) {
        int c = spec_scan_rec(root, spec + n, end, chunk, depth + 1, strict, err);   // K
        if (strict && c <= 0) return 0;
        n += c;
        c = spec_scan_rec(root, spec + n, end, chunk, depth + 1, strict, err);       // V
        if (strict && c <= 0) return 0;
        n += c;
    } else if (k == TYPE_PTR_GENERIC) {
        int c = spec_scan_rec(root, spec + n, end, chunk, depth + 1, strict, err);
        if (strict && c <= 0) return 0;
        n += c;
    } else if (k == TYPE_FUNCTION) {
        // ★ 2026-11-17（F1 第二步）：函数签名规格 = 形参个数(u8) + 各形参规格 + 返回类型规格。
        //   255 = 不校验形参（裸 `func`）⇒ 此时只跟一个返回类型规格（与发射端同构，
        //   见 codegen_expr.c 的 emit_type_spec）。
        if (end && spec + n + 1 > end) {
            if (strict && err && !err->reason) {
                err->off = (int)(spec - root);
                err->reason = "函数签名的形参个数被截断";
            }
            return strict ? 0 : n;
        }
        int pc = spec[n];
        n += 1;
        if (pc != 255) {
            for (int i = 0; i < pc; i++) {
                int c = spec_scan_rec(root, spec + n, end, chunk, depth + 1, strict, err);
                if (strict && c <= 0) return 0;
                n += c;
            }
        }
        int c = spec_scan_rec(root, spec + n, end, chunk, depth + 1, strict, err);
        if (strict && c <= 0) return 0;
        n += c;
    }
    return n;
}

int type_spec_size(const uint8_t* spec) {
    return spec_scan_rec(spec, spec, NULL, NULL, 0, 0, NULL);
}

// 带上界版本（debug.c 的反汇编用）：解析不越过 end，避免损坏的 chunk 把越界读带进来。
int type_spec_size_bounded(const uint8_t* spec, const uint8_t* end) {
    return spec_scan_rec(spec, spec, end, NULL, 0, 0, NULL);
}

// 严格校验（bytecode_verify.c 用）：返回占用的字节数，0 = 非法。
//   chunk 非空时校验 struct/face/enum 的名字常量索引；end 为 chunk 末尾，越界即非法。
int type_spec_verify(const uint8_t* spec, const uint8_t* end, const Chunk* chunk) {
    return spec_scan_rec(spec, spec, end, chunk, 0, 1, NULL);
}

// ★ 2026-11-17：带原因版本 —— 校验失败时把"规格内第几字节 + 为什么"报出来。
//   为什么要：`.lenb` 损坏时旧报文只有"结构损坏（错误码 6）"，不知道坏在哪条指令，
//   只能靠猜（实测踩过：手工改一个 kind 字节，光看报文无法定位）。
int type_spec_verify_ex(const uint8_t* spec, const uint8_t* end, const Chunk* chunk,
                        int* out_bad_off, const char** out_reason) {
    SpecErr err;
    err.off = -1;
    err.reason = NULL;
    int n = spec_scan_rec(spec, spec, end, chunk, 0, 1, &err);
    if (n <= 0) {
        if (out_bad_off) *out_bad_off = err.off;
        if (out_reason) *out_reason = err.reason ? err.reason : "类型规格非法";
        return 0;
    }
    if (out_bad_off) *out_bad_off = -1;
    if (out_reason) *out_reason = NULL;
    return n;
}

// 把类型规格渲染成可读文本（反汇编摘要用）。**与解析同源**地写在这里：
//   调试端再也不自己解析一遍规格（历史上"反汇编长度表与发射端各写一份"就漂移过）。
typedef struct {
    Chunk* chunk;
    char* buf;
    size_t size;   // 含结尾 '\0'
    size_t used;
} SpecRender;

static void sr_append(SpecRender* r, const char* s) {
    if (!r->buf || r->size == 0) return;
    while (*s && r->used + 1 < r->size) r->buf[r->used++] = *s++;
    r->buf[r->used] = '\0';
}

static void sr_render(SpecRender* r, const uint8_t* spec, int depth) {
    if (!spec || depth > 64) return;
    TypeKind k = (TypeKind)spec[0];
    const uint8_t* p = spec + 1;

    if (k == TYPE_STRUCT || k == TYPE_FACE || k == TYPE_ENUM) {
        const char* nm = NULL;
        int nidx = ((int)p[0] << 8) | (int)p[1];
        if (r->chunk && nidx >= 0 && nidx < r->chunk->const_cnt) {
            Value nv = r->chunk->constants[nidx];
            if (val_is_obj(nv) && val_as_obj(nv)->type == OBJ_STRING) {
                nm = ((ObjString*)val_as_obj(nv))->chars;
            }
        }
        sr_append(r, nm ? nm : "<名字?>");
        return;
    }
    if (k == TYPE_ARRAY) {
        sr_append(r, "Array[");
        sr_render(r, p, depth + 1);
        sr_append(r, "]");
        return;
    }
    if (k == TYPE_DICT) {
        const uint8_t* vspec = p + type_spec_size(p);
        sr_append(r, "Dict[");
        sr_render(r, p, depth + 1);
        sr_append(r, ", ");
        sr_render(r, vspec, depth + 1);
        sr_append(r, "]");
        return;
    }
    if (k == TYPE_PTR_GENERIC) {
        sr_append(r, "Ptr[");
        sr_render(r, p, depth + 1);
        sr_append(r, "]");
        return;
    }
    if (k == TYPE_FUNCTION) {
        // ★ 2026-11-17（F1 第二步）：反汇编与 `as` 失败警告都靠这里渲染 `func(int, string):void`
        int pc = p[0];
        const uint8_t* q = p + 1;
        sr_append(r, "func(");
        if (pc == 255) {
            sr_append(r, "…");       // 裸 func：不约束签名
        } else {
            for (int i = 0; i < pc; i++) {
                if (i > 0) sr_append(r, ", ");
                sr_render(r, q, depth + 1);
                q += type_spec_size(q);
            }
        }
        sr_append(r, "):");
        // 返回类型：TYPE_NULL 在源码里写的是 `void`（`func():void`），渲染成 void 更贴近写法
        if (q && (TypeKind)q[0] == TYPE_NULL) sr_append(r, "void");
        else sr_render(r, q, depth + 1);
        return;
    }
    sr_append(r, type_kind_to_string(k));
}

void type_spec_render(Chunk* chunk, const uint8_t* spec, char* out, int out_size) {
    if (!out || out_size <= 0) return;
    out[0] = '\0';
    if (!spec) return;

    SpecRender r;
    r.chunk = chunk;
    r.buf = out;
    r.size = (size_t)out_size;
    r.used = 0;
    sr_render(&r, spec, 0);
}

// ============================================================================
// 函数签名比较（2026-11-17，F1 第二步）
// ----------------------------------------------------------------------------
// 规格里的签名是**编译期**写下来的（形参个数 + 每个形参的类型规格）；运行期这边能拿到的是
// 闭包的 `ObjFunction->param_types`（TypeKind 数组，可能为 NULL）与 `arity`。
// 判据刻意窄（宁漏勿误报）：
//   · 裸 `func`（规格 count == 255）⇒ 任意签名都收；
//   · 原生函数 / ffi callback 没有类型信息 ⇒ 只比个数（native）/ 直接放行（callback）；
//   · 闭包没记 param_types ⇒ 只比个数；
//   · 形参**类型**只比标量（int/float/string/bool）—— 复合（Array/Dict/Ptr）、
//     struct/face/enum 在 param_types 里只有一个 kind、没有名字与元素类型，硬比会误杀；
//   · 返回类型**不比**（`func():int` 能当 `func():void` 用，与静态侧口径一致）。
// ============================================================================
static int fn_params_match(Value value, const uint8_t* pspec, int pc) {
    if (!value_matches_kind(value, TYPE_FUNCTION)) return 0;
    if (pc == 255) return 1;
    Object* o = val_as_obj(value);
    if (o->type == OBJ_NATIVE) return ((ObjNative*)o)->arity == pc;
    if (o->type != OBJ_CLOSURE) return 1;          // ffi callback 等：判不了 ⇒ 放行
    ObjFunction* f = ((ObjClosure*)o)->function;
    if (!f) return 1;
    if (f->arity != pc) return 0;
    if (!f->param_types) return 1;
    const uint8_t* p = pspec;
    for (int i = 0; i < pc; i++) {
        TypeKind want = (TypeKind)p[0];
        TypeKind have = f->param_types[i];
        if (have != TYPE_ANY && want != TYPE_ANY && want != TYPE_UNKNOWN && want != TYPE_INFER) {
            switch (want) {
                case TYPE_INT:
                    if (have != TYPE_INT && have != TYPE_BIGINT) return 0;
                    break;
                case TYPE_FLOAT:
                    if (have != TYPE_FLOAT) return 0;
                    break;
                case TYPE_STRING:
                    if (have != TYPE_STRING) return 0;
                    break;
                case TYPE_BOOL:
                    if (have != TYPE_BOOL) return 0;
                    break;
                default:
                    break;      // 复合 / struct / face / enum：缺名字信息，不判
            }
        }
        p += type_spec_size(p);
    }
    return 1;
}

// 把一个函数值渲染成 `func(int, string)`（`as` 失败警告用）
static void fn_value_to_str(Value v, char* out, size_t n) {
    if (!out || n == 0) return;
    out[0] = '\0';
    if (!value_matches_kind(v, TYPE_FUNCTION)) {
        snprintf(out, n, "非函数值");
        return;
    }
    Object* o = val_as_obj(v);
    if (o->type == OBJ_CLOSURE && ((ObjClosure*)o)->function) {
        ObjFunction* f = ((ObjClosure*)o)->function;
        size_t used = (size_t)snprintf(out, n, "func(");
        for (int i = 0; i < f->arity; i++) {
            TypeKind k = (f->param_types && i < f->arity) ? f->param_types[i] : TYPE_ANY;
            if (i > 0 && used + 1 < n) { out[used++] = ','; out[used++] = ' '; out[used] = '\0'; }
            const char* nm = (k == TYPE_ANY || k == TYPE_UNKNOWN) ? "any" : type_kind_to_string(k);
            used += (size_t)snprintf(out + used, n - used, "%s", nm);
            if (used + 1 >= n) break;
        }
        // 返回类型运行期拿不到（ObjFunction.return_types 只由编译期统计填）⇒ 只渲染形参，
        // 警告文案里说明"形参不符"即可，避免写出一个假的返回类型。
        snprintf(out + used, n - used, ")");
        return;
    }
    if (o->type == OBJ_NATIVE) {
        snprintf(out, n, "原生函数（%d 个参数）", ((ObjNative*)o)->arity);
        return;
    }
    snprintf(out, n, "func(…)");
}

// 判定 value 是否符合 spec（**递归**：Array 的每个元素、Dict 的每个键/值都要过子规格）。
static int type_spec_match(Value value, const uint8_t* spec, Chunk* chunk, int depth) {
    if (!spec || depth > TYPE_SPEC_MAX_DEPTH) return 0;
    TypeKind kind = (TypeKind)spec[0];
    const uint8_t* p = spec + 1;

    if (kind == TYPE_STRUCT || kind == TYPE_FACE || kind == TYPE_ENUM) {
        int nidx = ((int)p[0] << 8) | (int)p[1];
        if (!chunk || nidx < 0 || nidx >= chunk->const_cnt) return 0;
        Value name_val = chunk->constants[nidx];
        if (!val_is_obj(name_val) || val_as_obj(name_val)->type != OBJ_STRING) return 0;
        return kind_name_matches(value, kind, ((ObjString*)val_as_obj(name_val))->chars);
    }

    if (kind == TYPE_ARRAY) {
        if (!value_matches_kind(value, TYPE_ARRAY)) return 0;
        ObjArray* arr = (ObjArray*)val_as_obj(value);
        for (int i = 0; i < arr->count; i++) {
            if (!type_spec_match(arr->elements[i], p, chunk, depth + 1)) return 0;
        }
        return 1;
    }

    if (kind == TYPE_DICT) {
        if (!value_matches_kind(value, TYPE_DICT)) return 0;
        ObjDict* dict = (ObjDict*)val_as_obj(value);
        const uint8_t* vspec = p + type_spec_size(p);
        // 数组部分（连续非负整数键）+ 哈希部分都要扫：不走 ObjDict->order，
        // 因为它只是"输出顺序"的记账，判定不该依赖它与两部分是否同步。
        for (int i = 0; i < dict->asize; i++) {
            Value v = dict->array[i];
            if (val_is_null(v)) continue;   // 空槽（与 dict_set 的 is_new 同口径）
            if (!type_spec_match(val_int(i), p, chunk, depth + 1)) return 0;
            if (!type_spec_match(v, vspec, chunk, depth + 1)) return 0;
        }
        for (int i = 0; i < dict->capacity; i++) {
            Value k = dict->entries[i].key;
            if (k == DICT_TOMBSTONE_VAL || val_is_null(k)) continue;
            if (!type_spec_match(k, p, chunk, depth + 1)) return 0;
            if (!type_spec_match(dict->entries[i].value, vspec, chunk, depth + 1)) return 0;
        }
        return 1;
    }

    // ★ 2026-11-17（F1 第二步）：函数签名 —— 形参个数 + 标量形参类型（判据见 fn_params_match）
    //   ⚠ p 指向 param_count 那一字节，形参规格从 **p + 1** 开始（踩过一次：把 pc 当成类型）。
    if (kind == TYPE_FUNCTION) {
        return fn_params_match(value, p + 1, (int)p[0]);
    }

    // Ptr[T]：FFI 指针里没有"元素值"可递归 ⇒ 只校验顶层（元素类型在 as 里回填，见下）
    return value_matches_kind(value, kind);
}

// Ptr[T] 的元素类型标注：把**整棵规格**记进 FFI 指针对象。
//   ★ 2026-11-11（Ptr 设计复查）：此前"复合元素直接跳过" ⇒ `Ptr[Ptr[u8]]` 只知道
//     "元素是 PTR"，第二层 u8 永远丢了 ⇒ `pp[0]` 读出来的对象是"无元素 Ptr"，
//     只能靠 codegen 在每个"值落点"补标注（漏一处就静默不可用）。
//     现在：复合元素也记 —— element_type 存第一层 kind（既有代码照旧可读），
//     另存一份 malloc 的**完整规格**（随对象释放），供 ffi.read_at 剥层使用。
static void ptr_annotate_elem(Value value, const uint8_t* elem_spec) {
    if (!elem_spec || !val_is_obj(value) || val_as_obj(value)->type != OBJ_FFI_POINTER) return;
    ObjFFIPointer* ffi_ptr = (ObjFFIPointer*)val_as_obj(value);
    TypeKind ek = (TypeKind)elem_spec[0];

    int composite = (ek == TYPE_ARRAY || ek == TYPE_DICT || ek == TYPE_PTR_GENERIC ||
                     ek == TYPE_STRUCT || ek == TYPE_FACE || ek == TYPE_ENUM);
    if (!composite) {
        if (ffi_ptr->element_type == TYPE_ANY || ffi_ptr->element_type == TYPE_PTR) {
            ffi_ptr->element_type = ek;
            // 元素宽度预计算（供 `p[i]` 的内联快路径，见 07_collections.inc）
            ffi_ptr->elem_size = c_layout_type_size(ek);
        }
        return;
    }

    // 复合元素：一层 kind + 完整规格（规格是自定界的，长度用唯一实现算）
    ffi_ptr->element_type = ek;
    // 元素是指针/数组/字典时宽度就是指针宽度（cstruct 定义这里拿不到，留 0 走原路径）
    if (ek == TYPE_PTR_GENERIC || ek == TYPE_ARRAY || ek == TYPE_DICT) {
        ffi_ptr->elem_size = (int)sizeof(void*);
    }
    int sz = type_spec_size(elem_spec);
    if (sz > 0) {
        uint8_t* copy = (uint8_t*)malloc((size_t)sz);
        if (copy) {
            memcpy(copy, elem_spec, (size_t)sz);
            free(ffi_ptr->elem_spec);      // 重复标注：先释放旧的（同类型重复标注无害）
            ffi_ptr->elem_spec = copy;
        }
    }
}

// OP_TYPE_CHECK_SPEC（定义见 leno_vm.h）—— 语义唯一来源，供解释器的规格版 opcode 调用。
//   out_bytes 回填规格占用的字节数（解释器按它推进 ip）⇒ 调用方不必自己算长度。
int type_spec_check(Value value, Chunk* chunk, const uint8_t* spec, int* out_bytes) {
    if (out_bytes) *out_bytes = type_spec_size(spec);
    return type_spec_match(value, spec, chunk, 0);
}

// OP_AS_CAST_SPEC —— 匹配则返回原值（**不做元素转换**，与 vm_as_cast 的容器分支一致），
// 否则 null；Ptr[T] 匹配后回填元素类型。
Value type_spec_cast(Value value, Chunk* chunk, const uint8_t* spec, int* out_bytes) {
    if (out_bytes) *out_bytes = type_spec_size(spec);
    if (!type_spec_match(value, spec, chunk, 0)) return val_null();
    if (spec && (TypeKind)spec[0] == TYPE_PTR_GENERIC) ptr_annotate_elem(value, spec + 1);
    return value;
}

// ============================================================================
// OP_AS_CAST 的安全类型转换 —— **语义唯一来源**（§8.83）
//   从 vm/vminc/op_as_cast.inc 整段抽出（解释器那一坨 TypeKind switch）。
//   与 type_check_value 同一做法：操作数不再用 READ_BYTE/READ_SHORT 就地消费，
//   而是由调用方把 elem_type / name_val 传进来（名字常量要查 chunk->constants，
//   由调用方查好再传 —— 与 §8.61/§8.65 同一套路）。
//   ⚠ 行为必须与抽取前**逐字一致**（含各类型不匹配时压 null 的语义），
//     特别是：**TYPE_ENUM 不在本 switch 里**（抽取前它是落到 default ⇒ matches=0），
//     所以调用方对 TYPE_ENUM 仍按 1 字节操作数读，不能想当然当成"带名字常量"。
//   匹配则返回（可能已转换的）value，不匹配返回 null —— 不报错、但可能分配
//   （字符串转换 / 整数转 FFI 指针）；分配只会置延迟回收标志、不会就地回收（§8.36），
//   所以调用中途不会被 GC 打断。
//   ⚠ 本 switch 是编译期「as 恒失败」静态诊断的**同一套口径**：semantic/visitinc/
//     visit_type_check.inc 里按"源/目标类型对"挡掉必然回 null 的组合（string→数值、
//     数值→bool 等）。两边改动要**一起改**，否则会出现"运行期已支持 / 编译期仍拦"
//     或反向的漂移 ✗。
// ============================================================================
Value vm_as_cast(Value value, TypeKind expected_type, TypeKind elem_type, Value name_val) {
    int matches = 0;

    switch (expected_type) {
        case TYPE_INT: {
            if (val_is_int(value)) {
                matches = 1;
            } else if (val_is_bigint(value)) {
                // bigint 在 int32 范围内 → 转为 int，否则保持原值
                ObjBigInt* bi = val_as_bigint(value);
                if (bigint_fits_in_int64(bi)) {
                    int64_t i64 = bigint_to_int64(bi);
                    if (i64 >= INT32_MIN && i64 <= INT32_MAX) {
                        value = val_int((int)i64);
                    }
                }
                matches = 1;
            } else if (val_is_float(value)) {
                // float 转换为 int（截断小数）
                value = val_num((int64_t)val_as_double(value));
                matches = 1;
            } else if (val_is_bool(value)) {
                // bool 转 int（true→1, false→0）
                value = val_int(val_as_bool(value) ? 1 : 0);
                matches = 1;
            } else {
                matches = 0;
            }
            break;
        }
        case TYPE_FLOAT: {
            if (val_is_float(value)) {
                matches = 1;
            } else if (val_is_int(value)) {
                // int 转换为 float
                value = val_float((double)val_as_int(value));
                matches = 1;
            } else if (val_is_bigint(value)) {
                // bigint 转换为 float
                value = val_float(bigint_to_double(val_as_bigint(value)));
                matches = 1;
            } else if (val_is_bool(value)) {
                // bool 转换为 float（true→1.0, false→0.0）
                value = val_float(val_as_bool(value) ? 1.0 : 0.0);
                matches = 1;
            } else {
                matches = 0;
            }
            break;
        }
        case TYPE_STRING:
            if (val_is_obj(value) && val_as_obj(value)->type == OBJ_STRING) {
                matches = 1;
            } else if (!val_is_null(value)) {
                // 与 as int/as float 一致：非字符串类型自动转换
                const char* str = val_to_string(value);
                value = val_obj((struct Object*)str_copy(str, (int)strlen(str)));
                matches = 1;
            } else {
                matches = 0;
            }
            break;
        case TYPE_BOOL:
            matches = val_is_bool(value);
            break;

        case TYPE_ARRAY: {
            if (!val_is_obj(value) || val_as_obj(value)->type != OBJ_ARRAY) {
                matches = 0;
                break;
            }
            if (elem_type != TYPE_ANY) {
                ObjArray* arr = (ObjArray*)val_as_obj(value);
                matches = 1;
                for (int i = 0; i < arr->count; i++) {
                    if (!value_matches_kind(arr->elements[i], elem_type)) {
                        matches = 0;
                        break;
                    }
                }
            } else {
                matches = 1;
            }
            break;
        }

        case TYPE_DICT:
            // 裸 `Dict`（无 K/V 通道）⇒ 只校验顶层。带实参的走 OP_AS_CAST_SPEC（递归规格）
            matches = value_matches_kind(value, TYPE_DICT);
            break;
        // STRUCT / FACE 的名字判定与规格路径共用 kind_name_matches（口径一处）
        //   ⚠ 这里**不合并 ENUM**：`as Color` 旧行为是"不在 switch 里 ⇒ 不匹配"（§8.83 注释里
        //     明确要求保持），而规格路径对枚举成员的放行只用于嵌套位置。
        case TYPE_STRUCT:
        case TYPE_FACE: {
            if (!val_is_obj(name_val) || val_as_obj(name_val)->type != OBJ_STRING) {
                matches = 0;
                break;
            }
            matches = kind_name_matches(value, expected_type, ((ObjString*)val_as_obj(name_val))->chars);
            break;
        }

        case TYPE_FILE:
            matches = (val_is_obj(value) && val_as_obj(value)->type == OBJ_FILE);
            break;
        case TYPE_SOCKET:
            matches = (val_is_obj(value) && val_as_obj(value)->type == OBJ_SOCKET);
            break;
        case TYPE_CHANNEL:
            matches = (val_is_obj(value) && val_as_obj(value)->type == OBJ_CHANNEL);
            break;
        case TYPE_THREAD:
            matches = (val_is_obj(value) && val_as_obj(value)->type == OBJ_THREAD);
            break;
        // ★ 2026-11-08：clib 句柄的 `as` —— 运行期就是 `ffi.load` 得到的 OBJ_FFI_LIBRARY。
        //   缺这一条时 `x as kernel32` **恒为 null**（落 default ⇒ matches=0）：
        //   LenoWin32 新版 `_krnlLib()`（threads.local_get + `as kernel32` 懒加载）因此
        //   每次都拿到 null ⇒ `_krnlLib().OpenProcess(...)` 报「clib 库对象为空（null）」，
        //   test_lenosys / test_single_instance 挂在这里 ✗
        //   ⚠ 只认 OBJ_FFI_LIBRARY：指针 / callback 不是"库句柄"，不能当 clib 用。
        case TYPE_CLIB:
            matches = (val_is_obj(value) && val_as_obj(value)->type == OBJ_FFI_LIBRARY);
            break;
        // ★ 2026-11-17：函数类型的 `as` —— 缺这一条时 `x as func(int):void` **恒为 null**
        //   （落 default ⇒ matches=0），而且**不报错**。症状是"回调永远不触发"：
        //     · Aria 桌面歌词配色：`opts.get("onPick", null) as func(Color):void` ⇒ 点确定没反应
        //     · LenoSDL3 `sdl_menu.leno:70` 的 Dict 菜单项 `action:` ⇒ 菜单能弹、点了没反应
        //   两个都是"沉默死代码"，靠肉眼查不出来（2026-11-17 实测复现）。
        //   ⚠ 这里**不做签名核对**：OP_AS_CAST 只带 TypeKind（形参类型不在指令里，
        //     要带就得升字节码格式）。签名不符由**调用点**报（参数个数 / 实参类型）；
        //     等 F1 第二步（rt_as_fn + sig_hash）再补运行期的精确报文。
        case TYPE_FUNCTION:
            // ★ 2026-11-17（F1）：值确实是闭包 / 原生函数 ⇒ 透传（不复制、保留 upvalue）。
            //   ⚠ 带签名的函数类型现在走 **OP_AS_CAST_SPEC**（签名在尾随字节里，见
            //     fn_params_match）；这里只兜"紧凑版"（理论上已不会有函数类型走到这，
            //     留着是为了 fail-open：判不了就当能转，好过给出 null）。
            matches = value_matches_kind(value, TYPE_FUNCTION);
            break;
        case TYPE_PTR:
            if (val_is_obj(value) &&
                (val_as_obj(value)->type == OBJ_FFI_POINTER ||
                 val_as_obj(value)->type == OBJ_FFI_LIBRARY ||
                 val_as_obj(value)->type == OBJ_FFI_CALLBACK)) {
                matches = 1;
            } else if (val_is_int(value)) {
                // 整数转指针（如 -1 表示 SQLITE_TRANSIENT）
                int64_t addr = (int64_t)val_as_int(value);
                ObjFFIPointer* ffi_ptr = (ObjFFIPointer*)gc_alloc(sizeof(ObjFFIPointer), OBJ_FFI_POINTER);
                if (ffi_ptr) {
                    ffi_ptr->ptr = (void*)addr;
                    ffi_ptr->size = 0;
                    ffi_ptr->owned = 0;
                    ffi_ptr->freed = 0;
                    ffi_ptr->element_type = TYPE_PTR;
                    value = val_obj((Object*)ffi_ptr);
                    matches = 1;
                } else {
                    matches = 0;
                }
            } else if (val_is_float(value)) {
                int64_t addr = (int64_t)val_as_double(value);
                ObjFFIPointer* ffi_ptr = (ObjFFIPointer*)gc_alloc(sizeof(ObjFFIPointer), OBJ_FFI_POINTER);
                if (ffi_ptr) {
                    ffi_ptr->ptr = (void*)addr;
                    ffi_ptr->size = 0;
                    ffi_ptr->owned = 0;
                    ffi_ptr->freed = 0;
                    ffi_ptr->element_type = TYPE_PTR;
                    value = val_obj((Object*)ffi_ptr);
                    matches = 1;
                } else {
                    matches = 0;
                }
            } else {
                matches = 0;
            }
            break;
        case TYPE_PTR_GENERIC: {
            TypeKind elem_kind = elem_type;
            matches = (val_is_obj(value) &&
                      (val_as_obj(value)->type == OBJ_FFI_POINTER ||
                       val_as_obj(value)->type == OBJ_FFI_LIBRARY ||
                       val_as_obj(value)->type == OBJ_FFI_CALLBACK));
            // 如果匹配，将元素类型记录到 FFI 指针对象中
            if (matches && val_as_obj(value)->type == OBJ_FFI_POINTER) {
                ObjFFIPointer* ffi_ptr = (ObjFFIPointer*)val_as_obj(value);
                if (ffi_ptr->element_type == TYPE_ANY || ffi_ptr->element_type == TYPE_PTR) {
                    ffi_ptr->element_type = elem_kind;
                }
            }
            break;
        }
        case TYPE_NULL:
            matches = val_is_null(value);
            break;
        case TYPE_ANY:
            matches = 1;
            break;

        /* 整数截断类型：as i8/u8/i16/u16/i32/u32/i64/u64 — 显式截断高位，始终成功 */
        case TYPE_I8: {
            if (val_is_int(value)) {
                value = val_int((int)(int8_t)val_as_int(value));
                matches = 1;
            } else if (val_is_bigint(value)) {
                value = val_int((int)(int8_t)bigint_to_int64(val_as_bigint(value)));
                matches = 1;
            } else if (val_is_float(value)) {
                value = val_int((int)(int8_t)(int64_t)val_as_double(value));
                matches = 1;
            } else if (val_is_bool(value)) {
                value = val_int(val_as_bool(value) ? 1 : 0);
                matches = 1;
            } else {
                matches = 0;
            }
            break;
        }
        case TYPE_U8: {
            if (val_is_int(value)) {
                value = val_int((int)(uint8_t)val_as_int(value));
                matches = 1;
            } else if (val_is_bigint(value)) {
                value = val_int((int)(uint8_t)bigint_to_int64(val_as_bigint(value)));
                matches = 1;
            } else if (val_is_float(value)) {
                value = val_int((int)(uint8_t)(int64_t)val_as_double(value));
                matches = 1;
            } else if (val_is_bool(value)) {
                value = val_int(val_as_bool(value) ? 1 : 0);
                matches = 1;
            } else {
                matches = 0;
            }
            break;
        }
        case TYPE_I16: {
            if (val_is_int(value)) {
                value = val_int((int)(int16_t)val_as_int(value));
                matches = 1;
            } else if (val_is_bigint(value)) {
                value = val_int((int)(int16_t)bigint_to_int64(val_as_bigint(value)));
                matches = 1;
            } else if (val_is_float(value)) {
                value = val_int((int)(int16_t)(int64_t)val_as_double(value));
                matches = 1;
            } else if (val_is_bool(value)) {
                value = val_int(val_as_bool(value) ? 1 : 0);
                matches = 1;
            } else {
                matches = 0;
            }
            break;
        }
        case TYPE_U16: {
            if (val_is_int(value)) {
                value = val_int((int)(uint16_t)val_as_int(value));
                matches = 1;
            } else if (val_is_bigint(value)) {
                value = val_int((int)(uint16_t)bigint_to_int64(val_as_bigint(value)));
                matches = 1;
            } else if (val_is_float(value)) {
                value = val_int((int)(uint16_t)(int64_t)val_as_double(value));
                matches = 1;
            } else if (val_is_bool(value)) {
                value = val_int(val_as_bool(value) ? 1 : 0);
                matches = 1;
            } else {
                matches = 0;
            }
            break;
        }
        case TYPE_I32: {
            if (val_is_int(value)) {
                value = val_int((int)(int32_t)val_as_int(value));
                matches = 1;
            } else if (val_is_bigint(value)) {
                value = val_int((int)(int32_t)bigint_to_int64(val_as_bigint(value)));
                matches = 1;
            } else if (val_is_float(value)) {
                value = val_int((int)(int32_t)(int64_t)val_as_double(value));
                matches = 1;
            } else if (val_is_bool(value)) {
                value = val_int(val_as_bool(value) ? 1 : 0);
                matches = 1;
            } else {
                matches = 0;
            }
            break;
        }
        case TYPE_U32: {
            if (val_is_int(value)) {
                value = val_int((int)(uint32_t)val_as_int(value));
                matches = 1;
            } else if (val_is_bigint(value)) {
                value = val_int((int)(uint32_t)bigint_to_int64(val_as_bigint(value)));
                matches = 1;
            } else if (val_is_float(value)) {
                value = val_int((int)(uint32_t)(int64_t)val_as_double(value));
                matches = 1;
            } else if (val_is_bool(value)) {
                value = val_int(val_as_bool(value) ? 1 : 0);
                matches = 1;
            } else {
                matches = 0;
            }
            break;
        }
        case TYPE_I64: {
            if (val_is_int(value)) {
                matches = 1;
            } else if (val_is_bigint(value)) {
                // ⚠ 目标宽度是 **64 位** ⇒ 不能写 `val_int((int)…)`（2026-10-12 修）：那会把
                //   64 位实参截成低 32 位。实测（修前）：`281474976710657 as i64` = 1、
                //   `4294967296.0 as i64` = 0 ✗（后者是浮点字面量，最容易撞上）
                value = val_int_safe(bigint_to_int64(val_as_bigint(value)));
                matches = 1;
            } else if (val_is_float(value)) {
                value = val_int_safe((int64_t)val_as_double(value));
                matches = 1;
            } else if (val_is_bool(value)) {
                value = val_int(val_as_bool(value) ? 1 : 0);
                matches = 1;
            } else {
                matches = 0;
            }
            break;
        }
        case TYPE_U64: {
            if (val_is_int(value)) {
                matches = 1;
            } else if (val_is_bigint(value)) {
                // 与 `_uint64`（types.c 的 `native_to_uint64`）和 ffi 返回路径的 TYPE_U64
                // 同一口径：按 **uint64 全宽**取，超 INT64_MAX 才用 `val_bigint_from_uint64`
                // 保留无符号值（本轮顺手统一；修前这里也是 `(int)` 截断 ✗）
                uint64_t u = (uint64_t)bigint_to_int64(val_as_bigint(value));
                value = (u <= (uint64_t)INT64_MAX) ? val_int_safe((int64_t)u)
                                                   : val_bigint_from_uint64(u);
                matches = 1;
            } else if (val_is_float(value)) {
                uint64_t u = (uint64_t)val_as_double(value);
                value = (u <= (uint64_t)INT64_MAX) ? val_int_safe((int64_t)u)
                                                   : val_bigint_from_uint64(u);
                matches = 1;
            } else if (val_is_bool(value)) {
                value = val_int(val_as_bool(value) ? 1 : 0);
                matches = 1;
            } else {
                matches = 0;
            }
            break;
        }
        /* 浮点窄化类型 */
        case TYPE_F32: {
            if (val_is_float(value)) {
                /* float→f32: 始终可转换（可能损失精度） */
                value = val_float((double)(float)val_as_double(value));
                matches = 1;
            } else if (val_is_int(value)) {
                value = val_float((double)(float)val_as_int(value));
                matches = 1;
            } else if (val_is_bigint(value)) {
                value = val_float((double)(float)bigint_to_double(val_as_bigint(value)));
                matches = 1;
            } else if (val_is_bool(value)) {
                value = val_float(val_as_bool(value) ? 1.0 : 0.0);
                matches = 1;
            } else {
                matches = 0;
            }
            break;
        }
        case TYPE_F64: {
            if (val_is_float(value)) {
                matches = 1;
            } else if (val_is_int(value)) {
                value = val_float((double)val_as_int(value));
                matches = 1;
            } else if (val_is_bigint(value)) {
                value = val_float(bigint_to_double(val_as_bigint(value)));
                matches = 1;
            } else if (val_is_bool(value)) {
                value = val_float(val_as_bool(value) ? 1.0 : 0.0);
                matches = 1;
            } else {
                matches = 0;
            }
            break;
        }
        /* cstruct 类型 */
        case TYPE_CSTRUCT: {
            if (!val_is_obj(name_val) || val_as_obj(name_val)->type != OBJ_STRING) {
                matches = 0;
                break;
            }
            const char* cs_name = ((ObjString*)val_as_obj(name_val))->chars;
            if (val_is_obj(value) && val_as_obj(value)->type == OBJ_CSTRUCT) {
                ObjCStruct* obj = (ObjCStruct*)val_as_obj(value);
                if (obj->def && obj->def->name) {
                    matches = (strcmp(obj->def->name, cs_name) == 0);
                } else {
                    matches = 0;
                }
            } else {
                matches = 0;
            }
            break;
        }
        default:
            matches = 0;
            break;
    }

    return matches ? value : val_null();
}

// ============================================================================
// OP_TYPE_CHECK 的类型判定 —— **语义唯一来源**（§8.65）
//   从 vm/vminc/op_type_check.inc 整段抽出（解释器那一坨 TypeKind switch）。
//   区别只有两点：操作数不再用 READ_BYTE/READ_SHORT 就地消费，而是由调用方
//   把 elem_type / name_val 传进来 —— 因为**名字常量要查 chunk->constants**，
//   而调用方查好再传（与 §8.61 的 switch case 数组同一做法）。
//   纯判定：不分配、不报错。
// ============================================================================
int type_check_value(Value value, TypeKind expected_type, TypeKind elem_type, Value name_val) {
    int matches = 0;

    switch (expected_type) {
        // --- 简单类型：仅检查值类型 ---
        case TYPE_INT:
            matches = val_is_int(value) || val_is_bigint(value);
            break;
        case TYPE_FLOAT:
            matches = val_is_float(value);
            break;
        case TYPE_STRING:
            matches = (val_is_obj(value) && val_as_obj(value)->type == OBJ_STRING);
            break;
        case TYPE_BOOL:
            matches = val_is_bool(value);
            break;

        // --- 数组类型: elem_type 用于检查每个元素的类型 ---
        case TYPE_ARRAY: {
            if (!val_is_obj(value) || val_as_obj(value)->type != OBJ_ARRAY) {
                matches = 0;
                break;
            }
            // TYPE_ANY 表示不检查元素类型，只确认是数组即可
            if (elem_type != TYPE_ANY) {
                ObjArray* arr = (ObjArray*)val_as_obj(value);
                matches = 1;
                for (int i = 0; i < arr->count; i++) {
                    if (!value_matches_kind(arr->elements[i], elem_type)) {
                        matches = 0;
                        break;
                    }
                }
            } else {
                matches = 1;
            }
            break;
        }

        // --- 文件/指针/空值/任意: 仅检查值类型 ---
        //   Dict：裸 `Dict` 只校验顶层；带 K/V 实参的走 OP_TYPE_CHECK_SPEC（递归规格）。
        case TYPE_DICT:
            matches = value_matches_kind(value, TYPE_DICT);
            break;

        // STRUCT / FACE：名字判定与规格路径共用 kind_name_matches（口径一处）
        case TYPE_STRUCT:
        case TYPE_FACE: {
            if (!val_is_obj(name_val) || val_as_obj(name_val)->type != OBJ_STRING) {
                matches = 0;
                break;
            }
            matches = kind_name_matches(value, expected_type, ((ObjString*)val_as_obj(name_val))->chars);
            break;
        }

        // ENUM：**保持既有行为**（只认枚举定义对象 + 名字）。
        //   枚举成员在运行期就是 int ⇒ 从值无从校验它属于哪个 enum；顶层 `x is Color`
        //   维持旧结论（int ⇒ 不匹配），嵌套位置（`Array[Color]` 的元素）由规格路径放行。
        case TYPE_ENUM: {
            if (!val_is_obj(name_val) || val_as_obj(name_val)->type != OBJ_STRING) {
                matches = 0;
                break;
            }
            const char* enum_name = ((ObjString*)val_as_obj(name_val))->chars;
            if (val_is_obj(value) && val_as_obj(value)->type == OBJ_ENUM_DEF) {
                ObjEnumDef* edef = (ObjEnumDef*)val_as_obj(value);
                if (edef->name) {
                    matches = (strcmp(edef->name, enum_name) == 0);
                } else {
                    matches = 0;
                }
            } else {
                matches = 0;
            }
            break;
        }

        case TYPE_FILE:
            matches = (val_is_obj(value) && val_as_obj(value)->type == OBJ_FILE);
            break;
        case TYPE_SOCKET:
            matches = (val_is_obj(value) && val_as_obj(value)->type == OBJ_SOCKET);
            break;
        case TYPE_CHANNEL:
            matches = (val_is_obj(value) && val_as_obj(value)->type == OBJ_CHANNEL);
            break;
        case TYPE_THREAD:
            matches = (val_is_obj(value) && val_as_obj(value)->type == OBJ_THREAD);
            break;
        // PTR / PTR_GENERIC：顶层判定共用叶子口径（Ptr[T] 带实参时走规格路径）
        case TYPE_PTR:
        case TYPE_PTR_GENERIC:
            matches = value_matches_kind(value, TYPE_PTR);
            break;
        // clib：`x is kernel32` 与 `as` 同口径（都是 ffi.load 的库对象）
        case TYPE_CLIB:
            matches = value_matches_kind(value, TYPE_CLIB);
            break;
        case TYPE_NULL:
            matches = val_is_null(value);
            break;
        case TYPE_FUNCTION:
            matches = (val_is_obj(value) &&
                      (val_as_obj(value)->type == OBJ_CLOSURE ||
                       val_as_obj(value)->type == OBJ_NATIVE ||
                       val_as_obj(value)->type == OBJ_FFI_CALLBACK));
            break;
        case TYPE_ANY:
            matches = 1;
            break;
        default:
            matches = 0;
            break;
    }

    return matches;
}

// ============================================================================
// struct 方法表查找 —— **规则唯一来源**（§8.66）
//   从 vm/vminc/op_struct.inc 的 OP_GET_METHOD（struct 分支）抽出**查找规则**：
//   按名字线性比对方法表，**跳过 ctor/dtor**（不允许显式调用）。
//   只抽"规则"，不抽周边：inline cache 更新、GC 安全的 push/pop、报错文本都留在原处
//   —— 那些是调用方的实现细节（各自的缓存与报错通道）。
//   找到 → 返回 1，并按需回填 out_closure（预创建闭包，可能为 NULL）/ out_func。
// ============================================================================
int struct_method_lookup(ObjStructDef* def, ObjString* method_name,
                         ObjClosure** out_closure, ObjFunction** out_func) {
    if (!def || !method_name) return 0;
    ObjClosure* closure = NULL;
    ObjFunction* func = NULL;
    for (int i = 0; i < def->method_count; i++) {
        if (strcmp(def->methods[i].name, method_name->chars) == 0) {
            // 跳过构造/析构函数（不允许显式调用）
            if (def->has_ctor && i == def->ctor_index) continue;
            if (def->has_dtor && i == def->dtor_index) continue;
            closure = def->methods[i].closure;
            func = def->methods[i].func;
            break;
        }
    }
    if (!func) return 0;
    if (out_closure) *out_closure = closure;
    if (out_func) *out_func = func;
    return 1;
}

// ============================================================================
// 辅助函数实现 - 从各 .c 文件合并（需要在 OPCODE 之前定义）
// ============================================================================
// 注意：按依赖顺序包含，被依赖的在前
// 使用 #define vm (*current_exec_vm) 确保子线程使用正确的 VM

THREAD_LOCAL VM* current_exec_vm = NULL;

// 异常处理（最基础，被其他函数依赖）
#define vm (*current_exec_vm)
#include "vminc/vm_exception.inc"
#undef vm

// 算术辅助宏（int48 溢出提升 bigint、安全加减乘等）
#include "vminc/vm_helpers.inc"

// 基础工具函数（依赖 exception）
#define vm (*current_exec_vm)
#include "vminc/vm_utils.inc"
#undef vm

// 字节码块操作（独立，不使用 vm）
#include "vminc/vm_chunk.inc"

// 内联缓存（独立）
#define vm (*current_exec_vm)
#include "vminc/vm_ic.inc"
#undef vm

// Upvalue 管理（独立）
#define vm (*current_exec_vm)
#include "vminc/vm_upvalue.inc"
#undef vm

// 函数调用（依赖 exception）
#define vm (*current_exec_vm)
#include "vminc/vm_call.inc"
#undef vm

// ============================================================================
// 比较语义（寄存器式 VM 的唯一来源，与栈式 op_compare.inc 保持一致）
// ============================================================================

// 相等比较（OP_EQ / OP_NEQ）：
//   int/float/bigint 数值相等；string 比内容；**array 逐元素、dict 逐键值**；null/bool 按值；
//   其余对象（struct / 闭包 / 模块…）按引用；类型不同 → 不相等。
//   ★ 2026-10-25（N11）：dict 改成**按内容**比较（与数组一致）。原来落到底部的引用比较，
//     于是 `{"a":1} == {"a":1}` 得 false、数组里的 dict 元素也退化成引用比较 ——
//     两处口径都不一致（Python 的 dict 也是按值比较，JS 才按引用）。
//   ⚠ 递归有**深度上限**：自引用结构（`d["self"] = d`）不会无限下去，到顶即判不等。
static inline int value_eq_depth(Value a, Value b, int depth) {
    // bit-exact 快速路径：同一个对象 / 同一个整数 ⇒ 必等。
    //   ⚠ 刻意**排除 float**：`NaN == NaN` 必须保持 false（走下面那条数值比较）✓
    if (a == b && !val_is_float(a)) return 1;
    if (val_is_int(a) && val_is_int(b)) return val_as_int(a) == val_as_int(b);
    if (val_is_float(a) || val_is_float(b)) {
        if (!(val_is_num(a) || val_is_bigint(a)) || !(val_is_num(b) || val_is_bigint(b))) return 0;
        return val_as_num_ex(a) == val_as_num_ex(b);
    }
    if (val_is_bigint(a) || val_is_bigint(b)) {
        return bigint_compare(promote_to_bigint(a), promote_to_bigint(b)) == 0;
    }
    if (val_is_null(a) && val_is_null(b)) return 1;
    if (val_is_bool(a) && val_is_bool(b)) return val_as_bool(a) == val_as_bool(b);
    if (val_is_obj(a) && val_is_obj(b)) {
        Object* oa = val_as_obj(a);
        Object* ob = val_as_obj(b);
        if (oa->type != ob->type) return 0;
        if (oa->type == OBJ_STRING) {
            ObjString* sa = (ObjString*)oa;
            ObjString* sb = (ObjString*)ob;
            return sa->len == sb->len && memcmp(sa->chars, sb->chars, (size_t)sa->len) == 0;
        }
        if (oa->type == OBJ_ARRAY) {
            ObjArray* aa = (ObjArray*)oa;
            ObjArray* ab = (ObjArray*)ob;
            if (aa->count != ab->count) return 0;
            if (depth <= 0) return 0;
            for (int i = 0; i < aa->count; i++) {
                if (!value_eq_depth(aa->elements[i], ab->elements[i], depth - 1)) return 0;
            }
            return 1;
        }
        if (oa->type == OBJ_DICT) {
            ObjDict* da = (ObjDict*)oa;
            ObjDict* db = (ObjDict*)ob;
            // 长度先比：免得 `{a:1}` 与 `{a:1, b:2}` 被误判相等
            if (da->acount + da->count != db->acount + db->count) return 0;
            if (depth <= 0) return 0;
            // 键**无序**：按 a 的插入序取活键，逐个到 b 里查（dict_has 的键比较是内容比较 ✓）
            if (da->order && da->order_count > 0) {
                for (int i = 0; i < da->order_count; i++) {
                    Value k = da->order[i];
                    if (!dict_has(db, k)) return 0;
                    if (!value_eq_depth(dict_get(da, k), dict_get(db, k), depth - 1)) return 0;
                }
            }
            return 1;
        }
        // ★ 2026-11-10（P4 enum 载荷）：带载荷 enum 的降级 struct **按值比较**
        //   （tag + 载荷逐字段）。普通 struct 仍是引用比较 —— 那是既有语义，
        //   改了会让"两个内容相同的对象"突然相等，属于破坏性变更 ✗
        //   判据只有 `def->enum_sig`（由 OP_STRUCT_DEF 尾部带过来）✓
        if (oa->type == OBJ_STRUCT) {
            ObjStruct* sa = (ObjStruct*)oa;
            ObjStruct* sb = (ObjStruct*)ob;
            ObjStructDef* d = sa->def;
            if (d && d->enum_sig && sb->def == d && d->field_count > 0) {
                // ★ 逐字段交给「载荷值比较的唯一实现」（leno_value.h 的
                //   value_payload_field_equal_depth）—— `Array.has / index_of / Dict 键`
                //   走的是同一个函数 ⇒ 两条路不可能再给出不同答案（2026-11-10 压测发现
                //   深层嵌套/容器载荷时 `a == b` 真而 `has(b)` 假）。
                return value_payload_field_equal_depth(a, b, depth);
            }
            return 0;
        }
        return oa == ob;
    }
    return 0;
}

// 对外入口：深度上限 8（够覆盖正常嵌套；到顶后退回"判不等"= 保守方向）
static inline int value_eq_stdlib(Value a, Value b) {
    return value_eq_depth(a, b, 8);
}

// 三向比较（OP_LT / OP_GT / OP_LE / OP_GE）
// 返回 1 = 可比（*out = -1/0/1）；0 = 不可比较（调用方报错）
static inline int value_compare_stdlib(Value a, Value b, int* out) {
    if (val_is_int(a) && val_is_int(b)) {
        int64_t x = val_as_int(a), y = val_as_int(b);
        *out = (x < y) ? -1 : (x > y ? 1 : 0);
        return 1;
    }
    if ((val_is_num(a) || val_is_bigint(a)) && (val_is_num(b) || val_is_bigint(b))) {
        if (val_is_float(a) || val_is_float(b)) {
            double x = val_as_num_ex(a), y = val_as_num_ex(b);
            *out = (x < y) ? -1 : (x > y ? 1 : 0);
            return 1;
        }
        *out = bigint_compare(promote_to_bigint(a), promote_to_bigint(b));
        return 1;
    }
    if (val_is_obj(a) && val_is_obj(b) &&
        val_as_obj(a)->type == OBJ_STRING && val_as_obj(b)->type == OBJ_STRING) {
        ObjString* sa = (ObjString*)val_as_obj(a);
        ObjString* sb = (ObjString*)val_as_obj(b);
        int min_len = sa->len < sb->len ? sa->len : sb->len;
        int c = memcmp(sa->chars, sb->chars, (size_t)min_len);
        if (c == 0) c = sa->len - sb->len;
        *out = (c < 0) ? -1 : (c > 0 ? 1 : 0);
        return 1;
    }
    return 0;
}

// ============================================================================
// cstruct 字段读取（唯一实现，供 OP_GET_FIELD / OP_INDEX / OP_GET_METHOD 复用）
//   数值字段 → 直接取值；
//   数组字段 → ObjCStructArrayView（后续按整数索引读写元素）；
//   嵌套 cstruct → 指向父内存的**非拥有**视图（`r.top_left.x = 1` 要能写回去）；
//   str16 数组 → 交给 cstruct_get_field_value 做 UTF-16 → UTF-8 转换。
// 之前三个地方各自只调 cstruct_get_field_value ⇒ 数组/嵌套字段一律得 null ✗
// ============================================================================
static inline Value vm_cstruct_field_read(ObjCStruct* co, int field_idx) {
    if (!co || !co->def || field_idx < 0 || field_idx >= co->def->field_count) return val_null();
    CStructFieldInfo* f = &co->def->fields[field_idx];

    if (f->type == TYPE_STR16 && f->array_dim > 0) {
        return cstruct_get_field_value(co, field_idx);
    }
    if (f->array_dim > 0) {
        ObjCStructArrayView* view = (ObjCStructArrayView*)gc_alloc(
            sizeof(ObjCStructArrayView), OBJ_CSTRUCT_ARRAY_VIEW);
        if (!view) return val_null();
        view->cstruct = co;
        view->field_index = field_idx;
        view->element_type = f->type;
        view->element_size = f->size;
        view->array_dim = f->array_dim;
        return val_obj((Object*)view);
    }
    if (f->type == TYPE_CSTRUCT) {
        const char* nested_name = f->struct_name ? f->struct_name : f->name;
        ObjCStructDef* nested_def = nested_name ? cstruct_def_find(nested_name) : NULL;
        if (!nested_def) return val_null();
        ObjCStruct* child = (ObjCStruct*)gc_alloc(sizeof(ObjCStruct), OBJ_CSTRUCT);
        if (!child) return val_null();
        child->def = nested_def;
        child->data = co->data + f->offset;
        child->owns_memory = 0;
        // ★ 2026-11-11（压测）：回指父实例 —— 否则 `var e = o.inner; o.free(); e.v = 7`
        //   会**静默往已释放内存里写**（堆破坏），读则静默读到旧值。判活靠这个链。
        child->parent_obj = co;
        return val_obj((Object*)child);
    }
    return cstruct_get_field_value(co, field_idx);
}

// cstruct 实例/视图"还活着吗"—— **唯一判据**（字段读写、数组字段视图、融合指令都调它）。
//   两级失效来源：
//     ① 自己 free()（data 置 NULL）；
//     ② 作为**元素视图**时父数组 free_all（owner_arr->data 置 NULL）；
//     ③ 作为**嵌套字段视图**时父实例 free（parent_obj 链上某一级失效）。
//   ⚠ 深度上限 fail-closed：链异常长时按"已释放"处理（宁可报错，不要往野指针写）。
// `Ptr[T]` 特化下标（OP_INDEX_PTR_* / OP_INDEX_SET_PTR_*）的前置判定：
//   活着 + 区间在 size 内（size == 0 表示未知 ⇒ 不查，裸指针语义）。
// 为什么抽出来：6 条特化指令原来是 6 份手写判据，改一处口径就得改六处 ——
//   而"越界到底怎么判"必须与 `CHECK_BOUNDS`（ffi.c）逐条一致。
static inline int vm_ptr_index_ok(ObjFFIPointer* p, int64_t idx, int esz) {
    if (!p->ptr || p->freed) return 0;
    if (p->size == 0) return 1;
    {
        int64_t off = idx * (int64_t)esz;
        return off >= 0 && (size_t)off + (size_t)esz <= p->size;
    }
}

// cstruct 实例 / 元素视图 / 嵌套视图是否仍可用（2026-11-16：提为**公共函数**，
//   modules/cstructs 的 to_ptr()/to_str()/hex() 也要用 —— 此前它们不检查，
//   实测 free() 之后 `hex()` 直接 0xC0000005 崩溃、`to_str()` 静默输出空字段、
//   `to_ptr()` 静默给一个**悬垂指针**（正是崩溃提示里"Ptr 在 free 之后继续用"的来源）。
int cstruct_is_alive(ObjCStruct* co) {
    int depth = 0;
    while (co && depth++ < 32) {
        if (!co->data) return 0;
        if (co->owner_arr) return co->owner_arr->data != NULL;
        // 来自 `Ptr[cstruct]` 的下标（`p[0]`）：指针被 ffi.free 之后视图必须失效
        if (co->owner_ptr) return !co->owner_ptr->freed;
        if (!co->parent_obj) return 1;
        co = co->parent_obj;
    }
    return co == NULL;
}

// ============================================================================
// 按 C 布局类型从**裸地址**读一个标量值（cstruct 数组字段视图的元素读取用）
// ============================================================================
static inline Value vm_c_layout_read_scalar(const uint8_t* addr, TypeKind t) {
    if (!addr) return val_null();
    switch (t) {
        case TYPE_I8:   return val_num((double)(*(const int8_t*)addr));
        case TYPE_U8:   return val_num((double)(*(const uint8_t*)addr));
        case TYPE_I16:  return val_num((double)(*(const int16_t*)addr));
        case TYPE_U16:  return val_num((double)(*(const uint16_t*)addr));
        case TYPE_I32:  return val_num((double)(*(const int32_t*)addr));
        case TYPE_U32:  return val_num((double)(*(const uint32_t*)addr));
        case TYPE_I64:  return val_int_safe(*(const int64_t*)addr);
        case TYPE_U64:  return val_int_safe((int64_t)(*(const uint64_t*)addr));
        case TYPE_F32:  return val_num((double)(*(const float*)addr));
        case TYPE_F64:  return val_num(*(const double*)addr);
        case TYPE_BOOL: return val_bool(*(const uint8_t*)addr);
        case TYPE_PTR:
        case TYPE_PTR_GENERIC:
        case TYPE_STR8: {
            void* p = *(void* const*)addr;
            return p ? val_int_safe((int64_t)(intptr_t)p) : val_null();
        }
        default: return val_null();
    }
}

// ============================================================================
// 按 C 布局类型往**裸地址**写一个标量值
// ============================================================================
static inline void vm_c_layout_write_scalar(uint8_t* addr, TypeKind t, Value v) {
    if (!addr) return;
    double d = val_is_int(v) ? (double)val_as_int(v)
             : (val_is_float(v) ? val_as_double(v)
             : (val_is_bigint(v) ? bigint_to_double(val_as_bigint(v)) : 0.0));
    switch (t) {
        case TYPE_I8: case TYPE_U8:     *(uint8_t*)addr  = (uint8_t)(int64_t)(val_is_int(v) ? val_as_int(v) : d); break;
        case TYPE_I16: case TYPE_U16:   *(uint16_t*)addr = (uint16_t)(int64_t)(val_is_int(v) ? val_as_int(v) : d); break;
        case TYPE_I32: case TYPE_U32:   *(uint32_t*)addr = (uint32_t)(int64_t)(val_is_int(v) ? val_as_int(v) : d); break;
        case TYPE_I64: case TYPE_U64:   *(uint64_t*)addr = (uint64_t)(val_is_int(v) ? val_as_int(v) : (int64_t)d); break;
        case TYPE_F32:                  *(float*)addr    = (float)d; break;
        case TYPE_F64:                  *(double*)addr   = d; break;
        case TYPE_BOOL:                 *(uint8_t*)addr  = val_is_truthy(v) ? 1 : 0; break;
        case TYPE_PTR: case TYPE_PTR_GENERIC: case TYPE_STR8: {
            void* p = NULL;
            if (val_is_int(v)) p = (void*)(intptr_t)val_as_int(v);
            *(void**)addr = p;
            break;
        }
        default: break;
    }
}

// ============================================================================
// bigint → int64：**64 位回绕**语义（不是饱和）
// ----------------------------------------------------------------------------
// `bigint_to_int64` 对超范围值做**饱和**（2^63 → INT64_MAX、0xFFFFFFFFFFFFFFFF → INT64_MAX），
// 而 Leno 里"静态 int"就是把 64 位字当整数用（`hex64(int v)` 的 `v >> 60`、掩码
// 常量 `0xffffffffffffffff`）—— 这些场合需要 2^63 → INT64_MIN、全 1 → -1。
// 位运算 / int 特化算术统一走这个取值口。
// ============================================================================
static inline int64_t vm_bigint_as_i64(Value v) {
    ObjBigInt* b = val_as_bigint(v);
    if (!b) return val_as_int(v);
    if (b->limb_count > 2) return bigint_to_int64(b);   // 超出 64 位：交给原实现（饱和）
    uint64_t x = 0;
    for (int i = b->limb_count - 1; i >= 0; i--) {
        x = (x << 32) | (uint64_t)b->limbs[i];          // BASE_BITS = 32
    }
    if (b->is_negative) x = (uint64_t)0 - x;
    return (int64_t)x;
}

// ============================================================================
// int 特化比较的**冷路径**（2026-11-15）
// ----------------------------------------------------------------------------
// 为什么抽成 out-of-line：`OP_LT/GT/LE/GE_INT`、`*_INT_IMM`、`CMPJMP` 融合族一共要
//   用 9 次，全都内联在 dispatch 循环里会让循环体膨胀 —— 实测 compare 密集的循环
//   +2.4%（i-cache，不是算法）。抽出来之后热路径只剩「两次 tag 检查 + 比较」，
//   与改动前（两次 null 检查）同量级。
//
// 谁需要走冷路径（`val_is_int` 判据不成立）：
//   · null      ⇒ 有序/等值比较一律 false（与通用 OP_LT/GT/LE/GE 同口径）；
//   · bigint    ⇒ **必须按数值比**：`VM_IO` 是 64 位回绕语义（2^63 → i64min），
//                 拿它做顺序比较会把 `x > 0` 判成 false（实测，本函数存在的理由）；
//   · float     ⇒ 同理走通用比较；
//   · 其它类型  ⇒ 保持改动前行为（静态类型是 int 却拿到 struct/string，属**另一个**
//                 既有问题：泛型 face 实参不做适配，见 LenoDocsSrc/site/待办与路线图.html）。
//
// kind：0 `<`  1 `>`  2 `<=`  3 `>=`  4 `==`
// 返回：1 = 已算出（写 *out）；0 = 不可比较（调用方按原有文案报错）
// ============================================================================
#if defined(_MSC_VER)
#define VM_NOINLINE __declspec(noinline)
#else
#define VM_NOINLINE __attribute__((noinline))
#endif

static VM_NOINLINE int vm_int_cmp_cold(Value a, Value b, int kind, int* out) {
    *out = 0;
    if (val_is_null(a) || val_is_null(b)) return 1;

    if (val_is_bigint(a) || val_is_float(a) || val_is_bigint(b) || val_is_float(b)) {
        if (kind == 4) {
            *out = value_eq_stdlib(a, b);
            return 1;
        }
        int cmp = 0;
        if (!value_compare_stdlib(a, b, &cmp)) return 0;
        switch (kind) {
            case 0: *out = (cmp < 0); break;
            case 1: *out = (cmp > 0); break;
            case 2: *out = (cmp <= 0); break;
            default: *out = (cmp >= 0); break;
        }
        return 1;
    }

    // ★ 2026-11-15（第二轮）：非数值（struct / string / array …）**不再拿位模式硬比**，
    //   一律交给调用方报「操作数类型不可比较」。
    //   为什么：静态类型是 int 却拿到 struct，唯一已知来源是**泛型 face 的类型实参没对上**
    //   （`struct OrdInt impl Comparable[int]` + `func f[T: Comparable](T a, T b)` 里
    //     `a.compareTo(b)` 把 OrdInt 传进 `compareTo(int)` 形参）。旧代码把指针位当大正数
    //   比较 ⇒ `10 < 巨大值` 恒真、`max()` 恰好返回对的那个 —— **测试是绿的，语义是假的**。
    //   现在它会带着两个操作数的真实类型炸出来（不静默）。
    *out = 0;
    return 0;
}

// ============================================================================
// 泛型类型名推断（与栈式 vm_call.inc 的两支口径一致）
//   用于 instanceof 泛型替换：`new Holder[K](...)` 里 K 的实际类型
//   要靠**运行时值**反推（int / float / string / bool / struct X）
// ============================================================================
static inline const char* vm_value_to_generic_type_name(Value value) {
#ifdef _MSC_VER
    static __declspec(thread) char buf[64];
#else
    static __thread char buf[64];
#endif
    if (val_is_int(value) || val_is_bigint(value)) return "int";
    if (val_is_float(value)) return "float";
    if (val_is_bool(value)) return "bool";
    if (val_is_obj(value)) {
        ObjType ot = val_as_obj(value)->type;
        if (ot == OBJ_STRING) return "string";
        if (ot == OBJ_STRUCT) {
            ObjStruct* arg_s = (ObjStruct*)val_as_obj(value);
            if (arg_s->def && arg_s->def->name) {
                snprintf(buf, sizeof(buf), "struct %s", arg_s->def->name);
                return buf;
            }
            return "struct";
        }
        if (ot == OBJ_ARRAY) return "array";
    }
    return NULL;
}

static inline const char* vm_typeinfo_to_generic_type_name(TypeInfo* type) {
#ifdef _MSC_VER
    static __declspec(thread) char buf[64];
#else
    static __thread char buf[64];
#endif
    if (!type) return NULL;
    switch (type->kind) {
        case TYPE_INT:    return "int";
        case TYPE_FLOAT:  return "float";
        case TYPE_STRING: return "string";
        case TYPE_BOOL:   return "bool";
        case TYPE_STRUCT:
            if (type->struct_name) {
                snprintf(buf, sizeof(buf), "struct %s", type->struct_name);
                return buf;
            }
            return "struct";
        default: return NULL;
    }
}

// ★ 2026-11-15：把 `OP_STRUCT_DEF` 里 ARRAY/DICT 字段的**类型规格**还原成声明类型树。
//   规格格式与 OP_TYPE_CHECK_SPEC 完全同一份（kind u8；STRUCT/FACE/ENUM 跟 u16 名字常量；
//   ARRAY 跟 1 个孩子；DICT 跟 K、V 两个孩子）⇒ 长度由 type_spec_size 算，不另写一份解析。
//   树的用途：`jsons.fill` 按**内层**类型递归转换（容器套容器）。
//   所有权归 ObjStructDef（定义表是进程级的，不释放）。
static ContainerTypeMeta* vm_meta_from_spec(const uint8_t* spec, Chunk* chunk) {
    if (!spec) return NULL;
    TypeKind k = (TypeKind)spec[0];
    ContainerTypeMeta* m = (ContainerTypeMeta*)calloc(1, sizeof(ContainerTypeMeta));
    if (!m) return NULL;
    m->type = k;
    const uint8_t* p = spec + 1;
    if (k == TYPE_STRUCT || k == TYPE_FACE || k == TYPE_ENUM) {
        int idx = ((int)p[0] << 8) | (int)p[1];
        if (chunk && idx >= 0 && idx < chunk->const_cnt) {
            Value v = chunk->constants[idx];
            if (val_is_obj(v) && val_as_obj(v)->type == OBJ_STRING) {
                ObjString* s = (ObjString*)val_as_obj(v);
                if (s->len > 0) m->struct_name = strdup(s->chars);
            }
        }
    } else if (k == TYPE_ARRAY) {
        m->element = vm_meta_from_spec(p, chunk);
    } else if (k == TYPE_DICT) {
        m->key = vm_meta_from_spec(p, chunk);
        int ksz = type_spec_size(p);
        if (ksz > 0) m->value = vm_meta_from_spec(p + ksz, chunk);
    } else if (k == TYPE_PTR_GENERIC) {
        m->element = vm_meta_from_spec(p, chunk);
    }
    return m;
}

int vm_run(void) {
    // 主线程直接使用全局 vm，零开销
    current_exec_vm = &vm;

    // vm_run.inc 中直接使用 vm 变量（全局）
    #include "vminc/vm_run.inc"
}

// 使用指定的 VM 执行字节码（供子线程使用）
// 注意：vm_run.inc 中的代码使用 vm.xxx 访问 VM 成员，
// 并且所有栈操作函数都使用 &vm 作为第一个参数
// 所以我们需要将全局 vm 变量替换为 vm_ptr 指向的 VM
int vm_run_with_vm(VM* vm_ptr) {
    if (!vm_ptr) return -1;

    current_exec_vm = vm_ptr;

    // 使用宏将 vm_run.inc 中的 vm 替换为 (*vm_ptr)
    // 这样 vm.xxx 会变成 (*vm_ptr).xxx，即 vm_ptr->xxx
    // 而 &vm 会变成 &(*vm_ptr)，即 vm_ptr
    #define vm (*vm_ptr)
    
    // 执行字节码
    int result;
    #include "vminc/vm_run.inc"
    #undef vm
    
    return result;
}

/* callee 是否属于「**native 类**」—— 即 `call_value` 里**不压帧**、直接把结果 push 回
 * VM 栈（**从不写 `vm.last_return_value`**）的那两支：
 *   · `OBJ_NATIVE`：模块函数 / 原生函数值（vm_call.inc 的 native 分支）；
 *   · `OBJ_BOUND_METHOD` 且 `closure == NULL`：native 绑定方法（`T.malloc()` / `c.free()`）。 */
static int call_callee_is_native_like(Value callee) {
    if (!val_is_obj(callee)) return 0;
    Object* o = val_as_obj(callee);
    if (o->type == OBJ_NATIVE) return 1;
    if (o->type == OBJ_BOUND_METHOD) return ((ObjBoundMethod*)o)->closure == NULL;
    return 0;
}

int vm_call_value(Value callee, int arg_count, int line) {
    VM* vm_ptr = current_exec_vm ? current_exec_vm : &vm;
    int saved_frame_cnt = vm_ptr->frame_cnt;
    // 嵌套调用（回调里再 vm_call_value，如 FFI 回调 → 脚本 → 回调）时，
    // 内层返回会把 stop_frame_cnt 清零，导致外层的停止条件失效、一直跑到
    // 字节码结束。改为保存/恢复，而不是无条件清零。
    int saved_stop_frame_cnt = vm_ptr->stop_frame_cnt;
    int saved_sp = vm_ptr->sp;   /* 调用前：实参(arg_count) + callee 已在栈上 */

    current_exec_vm = vm_ptr;
    #define vm (*current_exec_vm)
    if (!call_value(callee, arg_count, line)) {
        #undef vm
        return 0;
    }
    /* ---- native 类 callee：`call_value` 已**同步完成**整个调用、**不压帧** ----
     * （vm_call.inc:268-270 与 :328-330 都是 `vm.sp -= arg_count+1;
     *   vm_stack_push(&vm, result); return 1;` —— **从不写 `vm.last_return_value`**。）
     * ⇒ 此时若照常进 `vm_run_with_vm`，那个解释器循环会**继续执行调用方帧的字节码**
     * （栈上还多着一个结果槽）⇒ **静默错**，实测三种形态：
     *   · 结果被冲成陈值（`T.malloc()` 返回 NULL_VAL 或 int48 50 ⇒ 随后"在 null 上设置字段"）；
     *   · 调用方局部量/控制流多跑一遍（热循环 acc 只加到 50，应 101）；
     *   · 执行到栈布局不符的 OP_CALL（"只能调用函数（不是对象类型）"）。
     * 修法：① 从**基准位**取出结果并发布成单返回（native 恒 1 个返回值）——
     * 这样「成功 ⇒ `last_return_value` 有效」这条契约对**所有** callee 类别成立；
     * ② **跳过** `vm_run_with_vm`（native 调用不产生帧，没有属于它的东西要跑；
     * native 内部若回调脚本，那些嵌套调用由各自的 vm_call_value 收尾）。
     * 这一处修掉即修**所有**调用方：arrays.c 的 arr.map/filter 回调、ffi.c 的 FFI
     * 回调派发，以及任何复用 `vm_call_value` 的宿主。 */
    if (call_callee_is_native_like(callee)) {
        int base = saved_sp - arg_count - 1;   /* call_value 把 arg_count+1 个槽换成 1 个结果 */
        Value res = (base >= 0 && vm_ptr->sp > base) ? vm_ptr->stack[base] : val_null();
        vm_ptr->last_return_value     = res;
        vm_ptr->last_return_values[0] = res;
        vm_ptr->last_return_count     = 1;
        vm_ptr->stop_frame_cnt        = saved_stop_frame_cnt;
        #undef vm
        return 1;
    }
    /* ★ 必须走 `vm_ptr->` 而**不能**用宏 `vm`（2026-10-06 修）：
     *   本文件里 `#define vm (*current_exec_vm)` 被多处 `#undef vm` 中途摘掉过，
     *   到这一行时宏**已不在作用域**（`vm` 解析成**全局主 VM**）⇒ 赋值落在主 VM 上，
     *   而嵌套解释器循环读的是 `vm_ptr`（子线程 = 自己的 VM）⇒ 子线程的 stop 永远是 0
     *   ⇒ 嵌套循环不停，把**调用方的帧也一路跑完**（frame_cnt → 0）⇒ 回调第二次起
     *   "成功但结果丢失"，随后 qsort 继续用已弹出的帧 ⇒ 0xC0000005。
     *   实证：修前 `&vm.stop_frame_cnt` = 主VM+0x4C158、`&vm_ptr->stop_frame_cnt` = 子VM+0x4C158，
     *   两者地址不同（同一个结构体、同一个偏移）⇒ 就是"写错对象"。
     *   本函数其余同类赋值（last_return_* / host_floor / stop 的恢复）本来就是 `vm_ptr->`，此行使之一致。 */
    vm_ptr->stop_frame_cnt = saved_frame_cnt;
    #undef vm

    // ★ 异常展开下界（f6）：本层嵌套运行里，异常**不许**跳到调用方的帧去
    //   （那会让 catch 在内层循环里跑完、外层再用同一批帧继续跑 ⇒ 状态写坏）
    int saved_host_floor = vm_ptr->host_floor;
    vm_ptr->host_floor = saved_frame_cnt;

    int r = vm_run_with_vm(vm_ptr);

    /* ★ 2026-10-31：把操作数栈**收缩回调用前的位置并清零**。
     *
     * 契约：进入时栈是 `[..., callee, arg1..argN]`（`saved_sp` 指向末尾），
     *   返回后应是 `[..., result]` ⇒ 目标 sp = `saved_sp - arg_count`。
     *
     * 不清零会怎样（实测）：FFI 回调每次派发都走本函数；闭包体里
     *   `write(ffi.read_string_n(data, 0, 1MB))` 这类"造个大临时串立刻用掉"的写法，
     *   把 1MB 串的指针留在 `stack[]` 里 ⇒ 保守式 GC 扫 `stack[0..sp)` 时判为存活
     *   ⇒ 每片泄漏 1MB，20 片稳定 +20MB，`_gc()`（Major）也压不下去 ✗
     *
     * 为什么普通函数里同样的代码不泄漏（实测 20 次仅 27MB 峰值）：
     *   只有**宿主发起**的调用（FFI 回调 / map 回调）才走这里，常规语句走解释器主循环，
     *   那条路的收缩已经带了清零（`vm_stack_drop`）✓
     *
     * `vm_stack_drop` 只收缩不扩张 ⇒ sp 已更小时原样返回，不会把脏值扩回来 ✓ */
    vm_stack_drop(vm_ptr, saved_sp - arg_count);

    vm_ptr->host_floor = saved_host_floor;
    vm_ptr->stop_frame_cnt = saved_stop_frame_cnt;
    return (r == 0) ? 1 : 0;
}

// ============================================================================
// ★ 2026-12-30：动态模块（.lenm / modules.*）初始化与导出调用
// ----------------------------------------------------------------------------
// 初始化逻辑与 OP_INIT_LENOMODULE（vminc/run/10_vars_module.inc）同口径 ——
// 两边必须一起维护（native_imports → init_chunk → export_mappings 补填 →
// slot_export_names 反查表 → use 再导出）。
// ⚠ 只能在主 VM（current_exec_vm == &vm）上执行：init_chunk 走 `vm_run_chunk`，
//   而 `vm_run_chunk` 内部 `vm_run()` 用的是全局 `vm`（参见 vminc/vm_init.inc）✓
// ============================================================================
int vm_ensure_module_initialized(ObjModule* module) {
    if (!module) return -1;
    if (module->initialized) return 0;
    if (current_exec_vm && current_exec_vm != &vm) {
        native_throw_error("动态模块只能在主线程加载初始化（modules.load_*）");
        return -1;
    }
    VM* vm_ptr = current_exec_vm ? current_exec_vm : &vm;
    module->initialized = 1;

    // ★ 2026-12-31（动态模块压测发现）：新反序列化出来的模块在初始化完成前可能**还不在**
    //   modules 的 g_bundles 缓存里（load_bundle_bytes 要等本函数返回才 remember_bundle），
    //   而 init_chunk 末尾的 OP_RETURN 是 GC 安全点：执行 init 时的分配一旦把强制回收请求
    //   挂上，就会在此回收 ⇒ module 不在任何根上（只在 C 局部变量）→ 整个模块（含函数/chunk）
    //   被扫掉，随后 remember_bundle 把**已释放**的指针挂进缓存并返回给调用方 ⇒ 野指针/静默退出。
    //   --gc-stress=64 必现；普通模式大模块 init 分配够多同样会撞上。
    //   用 gc_push_root 保护到本函数返回（返回后调用方马上 remember_bundle，中间无安全点）。
    Value mroot = val_obj((Object*)module);
    gc_push_root(&mroot);

    // ① 模块依赖的原生模块
    if (module->native_imports && module->native_import_count > 0) {
        for (int i = 0; i < module->native_import_count; i++) {
            if (native_init_module(module->native_imports[i]) != 0) {
                char nmsg[256];
                snprintf(nmsg, sizeof(nmsg), "未知的原生模块: %s", module->native_imports[i]);
                native_throw_error(nmsg);
                module->initialized = 0;
                gc_pop_root();
                return -1;
            }
        }
    }

    // ② 执行模块初始化字节码（顶层语句 / OP_DEFINE_MODULE_FUNC 写 globals）
    if (module->init_chunk) {
        int saved_sp = vm_ptr->sp;
        ModuleFrame* mod_frame = module_frame_new(module);
        if (!mod_frame) {
            native_throw_error("模块初始化: 无法创建模块帧");
            gc_pop_root();
            return -1;
        }
        module_frame_enter(mod_frame);
        int result = vm_run_chunk(module->init_chunk);
        module_frame_exit();
        free(mod_frame);
        vm_stack_drop(vm_ptr, saved_sp);
        if (result < 0) { gc_pop_root(); return -1; }
    }

    // ③ 导出映射：把模块内全局变量/类型补进 exports（同 OP_INIT_LENOMODULE）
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

    // ④ 槽位 → 导出名反查表（供 OP_SET_MODULE_VAR 同步 exports）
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

    // ⑤ use 再导出的类型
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
    gc_pop_root();
    return 0;
}

// 动态模块 call 的标量实参校验（★ 2026-12-31 压测发现）：
//   modules.call 是运行期调用边界，没有编译期类型检查 ⇒ 这里兜底。
//   标量类型不匹配（int/float/bool/string/bigint/array/dict）直接拒，避免静默产出错误结果；
//   复杂类型（struct/face/指针/枚举等）运行期判定成本高，暂放行（数量错由 arity 校验挡掉）。
static int module_arg_type_ok(Value v, TypeKind want) {
    switch (want) {
        case TYPE_ANY: case TYPE_UNKNOWN: case TYPE_INFER: case TYPE_NULL: case TYPE_GENERIC_PARAM:
            return 1;
        case TYPE_INT:
            // 与 call() 的隐式转换同口径（bool/float → int 会转，不能算错）
            return val_is_int(v) || val_is_bool(v) || val_is_float(v);
        case TYPE_FLOAT:
            return val_is_float(v) || val_is_int(v) || val_is_bool(v) ||
                   (val_is_obj(v) && val_as_obj(v)->type == OBJ_BIGINT);
        case TYPE_BOOL:
            return val_is_bool(v);
        case TYPE_STRING:
            return val_is_string(v);
        case TYPE_BIGINT:
            return val_is_obj(v) && val_as_obj(v)->type == OBJ_BIGINT;
        case TYPE_ARRAY:
            return val_is_obj(v) && val_as_obj(v)->type == OBJ_ARRAY;
        case TYPE_DICT:
            return val_is_obj(v) && val_as_obj(v)->type == OBJ_DICT;
        case TYPE_FUNCTION:
            return val_is_obj(v) && (val_as_obj(v)->type == OBJ_FUNCTION ||
                                     val_as_obj(v)->type == OBJ_CLOSURE ||
                                     val_as_obj(v)->type == OBJ_NATIVE);
        default:
            return 1;   // 复杂类型暂不拦
    }
}

int vm_call_module_export(ObjModule* module, const char* name, int argc, Value* argv, Value* out) {
    if (out) *out = val_null();
    if (!module || !name) return 0;
    if (vm_ensure_module_initialized(module) != 0) return 0;

    ObjString* key = str_copy(name, (int)strlen(name));
    if (!key) {
        native_throw_error("modules.call: 内存不足");
        return 0;
    }
    Value keyv = val_obj((Object*)key);
    gc_push_root(&keyv);
    Value fn = dict_get(module->exports, keyv);
    gc_pop_root();

    if (val_is_null(fn)) {
        char msg[320];
        snprintf(msg, sizeof(msg), "模块 '%s' 没有导出项 '%s'",
                 module->name ? module->name : "?", name);
        native_throw_error(msg);
        return 0;
    }
    if (!val_is_obj(fn)) {
        char msg[320];
        snprintf(msg, sizeof(msg), "模块导出项 '%s' 不是可调用函数", name);
        native_throw_error(msg);
        return 0;
    }
    ObjType ft = val_as_obj(fn)->type;
    if (ft != OBJ_CLOSURE && ft != OBJ_FUNCTION && ft != OBJ_NATIVE && ft != OBJ_BOUND_METHOD) {
        char msg[320];
        snprintf(msg, sizeof(msg), "模块导出项 '%s' 不是可调用函数", name);
        native_throw_error(msg);
        return 0;
    }

    // 运行期实参校验（动态 call 无编译期检查 ⇒ 这里兜底，★ 2026-12-31）
    ObjFunction* sig = NULL;
    if (ft == OBJ_CLOSURE) sig = ((ObjClosure*)val_as_obj(fn))->function;
    else if (ft == OBJ_FUNCTION) sig = (ObjFunction*)val_as_obj(fn);
    if (sig) {
        if (argc != sig->arity) {
            char msg[256];
            snprintf(msg, sizeof(msg), "模块导出项 '%s' 期望 %d 个实参，实际 %d",
                     name, sig->arity, argc);
            native_throw_error(msg);
            return 0;
        }
        if (sig->param_types) {
            for (int i = 0; i < argc && i < sig->arity; i++) {
                if (!module_arg_type_ok(argv[i], sig->param_types[i])) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "模块导出项 '%s' 的第 %d 个实参类型不匹配（期望 %s）",
                             name, i + 1, type_kind_to_string(sig->param_types[i]));
                    native_throw_error(msg);
                    return 0;
                }
            }
        }
    }

    VM* vm_ptr = current_exec_vm ? current_exec_vm : &vm;
    int saved_sp = vm_ptr->sp;
    int saved_frame_cnt = vm_ptr->frame_cnt;
    for (int i = 0; i < argc; i++) {
        vm_stack_push(vm_ptr, argv[i]);
    }
    vm_stack_push(vm_ptr, fn);
    int ok = vm_call_value(fn, argc, native_get_current_line());
    vm_ptr->sp = saved_sp;
    if (!ok) {
        vm_ptr->frame_cnt = saved_frame_cnt;
        return 0;   // 异常挂起，由原生边界统一派发
    }
    if (out) *out = vm_ptr->last_return_value;
    return 1;
}

int vm_run_coroutine_with_vm(ObjCoroutine* co, VM* vm_ptr) {
    // 直接使用传入的 VM 指针，不再使用宏
    if (!vm_ptr) {
        fprintf(stderr, "[ERROR] vm_ptr is NULL!\n");
        fflush(stderr);
        return -1;
    }

    // 设置当前执行 VM，确保全局变量访问正确
    extern THREAD_LOCAL VM* current_exec_vm;
    VM* saved_vm = current_exec_vm;
    current_exec_vm = vm_ptr;

    // 保存当前的 current_coroutine，防止嵌套调用时覆盖
    ObjCoroutine* saved_current = vm_ptr->current_coroutine;

    // ★ 2026-11-11：进入协程前**清掉上一个协程留在 VM 上的异常状态**。
    //   协程失败时 vm.has_exception 会保持在 1（co->result 已记下错误）；
    //   事件循环紧接着跑下一个协程，若不清，它执行的第一条 native/模块调用
    //   （OP_CALL / OP_MODULE_CALL 里都有 `if (vm.has_exception) throw`）会把这个
    //   **上一个协程的旧异常**当成自己的抛出去 ⇒ 第二个协程没跑完就被判失败，
    //   且错误值/文案复制自前一个协程。
    //   实测：两个协程分别 `throw "e" + _str(n)`（n=1/2）⇒ 第二个协程的
    //   `print("after 2")` 不执行，汇总成「2 个协程失败: e1; e1」✗。
    //   协程边界即异常屏障（F1 同口径）：旧状态属于别的协程，不能带进来。
    vm_ptr->has_exception = 0;
    vm_ptr->exception = val_null();
    vm_ptr->exception_line = 0;

    // 检查协程状态
    if (co->state == COROUTINE_COMPLETED || co->state == COROUTINE_FAILED) {
        vm_ptr->current_coroutine = saved_current;
        return 0;
    }
    
    // 如果协程是NEW状态，需要初始化执行环境
    if (co->state == COROUTINE_NEW) {
        co->state = COROUTINE_RUNNING;

        // 确保 current_coroutine 被设置
        vm_ptr->current_coroutine = co;

        // 创建初始调用帧
        if (vm_ptr->frame_cnt >= vm_ptr->frame_capacity) {
            if (!vm_grow_frames(vm_ptr)) {
                vm_ptr->current_coroutine = saved_current;
                return -1;
            }
        }
        
        CallFrame* frame = &vm_ptr->frames[vm_ptr->frame_cnt++];
        ObjFunction* func = co->closure->function;
        int local_count = func->local_count;
        
        // 分配locals数组
        if (local_count <= INLINE_LOCALS_MAX) {
            frame->locals = frame->inline_locals;
            frame->locals_is_dynamic = 0;
            frame->locals_capacity = INLINE_LOCALS_MAX;
        } else {
            frame->locals = (Value*)malloc(local_count * sizeof(Value));
            frame->locals_is_dynamic = 1;
            frame->locals_capacity = local_count;
        }
        
        // 初始化所有 locals 为 null
        for (int i = 0; i < local_count; i++) {
            frame->locals[i] = val_null();
        }
        
        // 设置初始参数到 locals（参数对应前几个 locals）
        if (co->initial_args && co->initial_arg_count > 0) {
            int param_count = func->arity;  // 函数定义的参数数量
            int args_to_copy = (co->initial_arg_count < param_count) ? co->initial_arg_count : param_count;
            for (int i = 0; i < args_to_copy; i++) {
                frame->locals[i] = co->initial_args[i];
            }
        }
        
        frame->closure = co->closure;
        frame->chunk = func->chunk;
        // ★ 所属模块（TH2，2026-10-12）：模块字节码（OP_GET/SET_MODULE_VAR、
        //   OP_GET_MODULE_FUNC、OP_DEFINE_MODULE_FUNC）全部经 `frame->module` 寻址
        //   （见 `src/vm/vminc/run/10_vars_module.inc` 四处 `ObjModule* module = frame->module`）。
        //   三条 call 路径（`vm_call.inc` 的 call / call_no_type_check / call_reg）都设了这一行，
        //   **唯独本协程首帧漏了** ⇒ 后果不是"模块函数跑不起来"这么轻：子线程的线程入口
        //   （`thread_entry_point` → vm_run_coroutine_with_vm）与主线程的 async 协程都会在
        //   进函数体后的**第一条模块符号指令**上报「不在模块上下文中」。
        //   入口脚本的函数 `func->module == NULL` ⇒ 此行是 no-op，不影响既有行为 ✓
        frame->module = func->module;
        frame->ip = func->chunk->code;
        frame->stack_base = vm_ptr->sp;
        frame->slot_count = local_count;
        frame->local_count = local_count;
        frame->catch_ip = NULL;
        frame->finally_ip = NULL;
        frame->has_catch = 0;
        frame->in_finally = 0;
        frame->try_top = 0;
        frame->try_return_value = val_null();
        frame->has_try_return = 0;
        frame->finally_goto_target = NULL;
        frame->finally_goto_owner = NULL;
        frame->finally_goto_layers = 0;
        frame->has_captures = 0;   // 由 OP_CLOSURE 在真建了指向本帧窗口的 upvalue 时置 1
        
        // 保存创建此协程 frame 之前的 frame_cnt（其他协程/主程序的）= 协程首帧索引
        int saved_frame_cnt = vm_ptr->frame_cnt - 1;  // 减去新创建的 frame
        // ★ saved_frame_cnt 的语义统一为"**协程首帧的下标**"（不是"帧数上界"）：
        //   · OP_RETURN / REG_FINISH_RETURN 用它判"协程顶层函数返回"（frame_cnt <= 它）；
        //   · OP_AWAIT 用它做 co_start（保存[首帧, frame_cnt)整段）；
        //   · 异常展开用它做**协程边界**（不许跨到调用方去，见 vm_exception.inc）。
        //   此前这里存的是"含本协程帧的 frame_cnt"、恢复路径存的是"装回后总数"，
        //   两处语义不一致 ⇒ 嵌套挂起时会漏存帧、协程异常还会被调用方接走（F1）。
        co->saved_frame_cnt = saved_frame_cnt;
        
        // 执行协程直到完成或挂起
        // 使用传入的 VM 执行（子线程使用自己的 VM）
        int result = vm_run_with_vm(vm_ptr);
        
        // 恢复之前的 frame_cnt（移除本协程添加的 frame）
        if (co->state == COROUTINE_SUSPENDED) {
            // 挂起时 saved_frames 拥有动态 locals，不释放 vm.frames 中的
            vm_ptr->frame_cnt = saved_frame_cnt;
        } else {
            // 完成或失败时，清理残留帧的动态 locals
            for (int i = saved_frame_cnt; i < vm_ptr->frame_cnt; i++) {
                CallFrame* f = &vm_ptr->frames[i];
                if (f->locals_is_dynamic && f->locals) {
                    free(f->locals);
                    f->locals = NULL;
                }
            }
            vm_ptr->frame_cnt = saved_frame_cnt;
        }
        
        // 检查协程是否完成
        // 如果 result == 0 且状态不是 SUSPENDED（即没有被再次挂起），则协程已完成
        if (result == 0 && co->state != COROUTINE_SUSPENDED) {
            co->state = COROUTINE_COMPLETED;
            // 完成 task_future（这是 task 返回给调用者的 Future）
            if (co->task_future && !co->task_future->completed) {
                future_complete(co->task_future, co->result);
            }
            // 释放初始参数内存
            if (co->initial_args) {
                free(co->initial_args);
                co->initial_args = NULL;
                co->initial_arg_count = 0;
            }
        } else if (vm_ptr->has_exception) {
            co->state = COROUTINE_FAILED;
            co->result = vm_ptr->exception;
            // GC 写屏障：协程可能已晋升老年代，exception 可能是年轻代对象
            gc_write_barrier((Object*)co, vm_ptr->exception);
            if (co->task_future && !co->task_future->completed) {
                // 如果有等待者，标记错误已传播
                if (co->task_future->waiter) {
                    co->error_propagated = 1;
                }
                future_fail(co->task_future, vm_ptr->exception);
            }
            // 释放初始参数内存
            if (co->initial_args) {
                free(co->initial_args);
                co->initial_args = NULL;
                co->initial_arg_count = 0;
            }
        }

        vm_ptr->current_coroutine = saved_current;
        return result;
    }
    
    // 如果协程是SUSPENDED或RUNNING状态，恢复执行
    // 注意：被Future完成的协程会被设为RUNNING状态，然后被加入就绪队列
    if (co->state == COROUTINE_SUSPENDED || co->state == COROUTINE_RUNNING) {
        co->state = COROUTINE_RUNNING;
        
        // 确保 current_coroutine 被设置
        vm_ptr->current_coroutine = co;
        
        // 保存当前的 frame_cnt（可能属于其他协程或主程序）
        int saved_frame_cnt = vm_ptr->frame_cnt;
        
        // 恢复所有保存的 frame 到 vm.frames
        if (co->saved_frames && co->saved_frame_count > 0) {
            // 确保有足够的空间
            while (vm_ptr->frame_cnt + co->saved_frame_count >= vm_ptr->frame_capacity) {
                if (!vm_grow_frames(vm_ptr)) {
                    vm_ptr->current_coroutine = saved_current;
                    return -1;
                }
            }
            // 将所有保存的 frame 拷贝到 vm.frames
            for (int i = 0; i < co->saved_frame_count; i++) {
                CallFrame* dst = &vm_ptr->frames[vm_ptr->frame_cnt + i];
                CallFrame* src = &co->saved_frames[i];
                memcpy(dst, src, sizeof(CallFrame));
                // inline_locals 帧的 locals 指针需重定向到 vm.frames 中的 inline_locals
                if (!dst->locals_is_dynamic && dst->local_count > 0) {
                    dst->locals = dst->inline_locals;
                }
                // 动态分配的 locals 指针直接拷贝即可，所有权转回 vm.frames
            }
            vm_ptr->frame_cnt += co->saved_frame_count;
            // 释放 saved_frames 数组本身（不释放动态 locals，所有权已转移到 vm.frames）
            free(co->saved_frames);
            co->saved_frames = NULL;
            co->saved_frame_count = 0;
        }
        
        // 更新协程的首帧索引（= 装回前的 frame_cnt，见上文语义说明），
        // 使 OP_RETURN 能判断协程顶层函数返回、异常展开知道边界在哪
        co->saved_frame_cnt = saved_frame_cnt;
        
        // 恢复栈指针到挂起时的位置，确保压入 Future 结果的位置正确
        vm_ptr->sp = co->saved_sp;

        // ★ 2026-11-11：本协程是否因"await 的 Future 失败且没有处理器"而**直接终止**。
        //   置 1 后不再进入 vm_run_with_vm（见下面 no-handler 分支）。
        int run_aborted = 0;

        // 如果协程正在等待一个已完成的 Future，推送结果到栈或抛出异常
        if (co->waiting_for && co->waiting_for->completed) {
            // 检查 Future 是否有错误
            if (!val_is_null(co->waiting_for->error)) {
                // Future 失败了，抛出异常
                vm_ptr->exception = co->waiting_for->error;
                vm_ptr->has_exception = 1;
                // 查找 catch/finally 并跳转
                // ★ 同样以**协程首帧**为边界：不许展开到调用方的帧去（F1）
                for (int i = vm_ptr->frame_cnt - 1; i >= co->saved_frame_cnt; i--) {
                    CallFrame* frame = &vm_ptr->frames[i];
                    if (frame->closure && frame->closure->function && !frame->closure->function->has_try) {
                        continue;
                    }
                    if (frame->catch_ip || frame->finally_ip) {
                        // 展开调用栈
                        for (int j = vm_ptr->frame_cnt - 1; j > i; j--) {
                            CallFrame* unwind_frame = &vm_ptr->frames[j];
                            if (unwind_frame->locals && unwind_frame->locals_is_dynamic) {
                                free(unwind_frame->locals);
                                unwind_frame->locals = NULL;
                            }
                        }
                        vm_ptr->frame_cnt = i + 1;
                        vm_ptr->sp = frame->stack_base;
                        if (frame->catch_ip) {
                            frame->ip = frame->catch_ip;
                            // 手动压入异常到栈
                            if (vm_ptr->sp >= vm_ptr->stack_capacity) {
                                int new_capacity = vm_ptr->stack_capacity < 8 ? 8 : vm_ptr->stack_capacity * 2;
                                Value* new_stack = (Value*)realloc(vm_ptr->stack, new_capacity * sizeof(Value));
                                if (new_stack) {
                                    vm_ptr->stack = new_stack;
                                    vm_ptr->stack_capacity = new_capacity;
                                }
                            }
                            vm_ptr->stack[vm_ptr->sp++] = vm_ptr->exception;
                        } else {
                            vm_ptr->pending_exception = 1;
                            frame->ip = frame->finally_ip;
                        }
                        co->waiting_for = NULL;
                        // 异常已处理，清除异常状态
                        vm_ptr->has_exception = 0;
                        goto resume_done;
                    }
                }
                // 没有找到异常处理
                // ★ 2026-10-02 统一：**只登记**一条记录（保持"谁捕获谁报"：不即时打印，
                //   免得与调用方 catch 到的同一次异常形成双重报告），但登记的是**原始异常**
                //   的 msg 与位置 —— 原来写死"未捕获的异步异常"、位置取协程首行、原文全丢 ✗
                //   （位置优先用异常自己的 line；拿不到再退回协程首行）
                {
                    int uline = exception_own_line();
                    if (uline <= 0 && co->saved_frames && co->saved_frame_count > 0 &&
                        co->saved_frames[0].chunk && co->saved_frames[0].chunk->lines) {
                        uline = co->saved_frames[0].chunk->lines[0];
                    }
                    char* umsg = exception_msg_dup();
                    error_add_at_fmt(ERR_RUNTIME, uline, 0, "%s",
                                 umsg ? umsg : "未捕获的异步异常");
                    free(umsg);
                }
                // ★ 2026-11-11：没有处理器 ⇒ **立刻终止本协程**，不再执行 await 之后的语句。
                //   此前这里只登记错误、然后照常调 vm_run_with_vm ⇒ 协程带着 has_exception=1
                //   继续跑后面的代码（实测 `await 失败的f` 之后 `print("unreachable")` 会被打印 ✗），
                //   直到某条检查 has_exception 的指令才"补抛"，副作用已经发生。
                //   现在只跳过这次 vm_run，收尾复用下面统一的 FAILED 分支（登记 co->result /
                //   通知 task_future / 清理动态帧），语义与"协程里未捕获的异常"完全一致。
                run_aborted = 1;
            } else {
                // ★ 寄存器式：把 Future 结果写回挂起时记录的**目标寄存器**。
                //   OP_AWAIT 已在顶层帧保存了 await_dst_reg，恢复后顶层帧就是
                //   发起 await 的那一帧（帧已按原样装回）。栈式在这里是压栈。
                if (co->await_dst_reg >= 0 && vm_ptr->frame_cnt > 0) {
                    CallFrame* af = &vm_ptr->frames[vm_ptr->frame_cnt - 1];
                    if (af->locals && co->await_dst_reg < af->local_count) {
                        af->locals[co->await_dst_reg] = co->waiting_for->result;
                        gc_write_barrier((Object*)af->closure, co->waiting_for->result);
                    }
                }
                co->await_dst_reg = -1;
            }
            co->waiting_for = NULL;
        }
        resume_done:;
        
        // 执行协程直到完成或再次挂起
        //   run_aborted ⇒ 失败的 await 没有处理器，本次不再执行任何字节码（见上）
        int result = run_aborted ? -1 : vm_run_with_vm(vm_ptr);
        
        // 如果协程再次挂起，OP_AWAIT 已经保存了所有 frame
        // 如果协程完成，需要清理 saved_frames（如果有的话）
        // OP_AWAIT 会释放旧的 saved_frames 并重新分配，所以这里不需要处理
        
        // 恢复之前的 frame_cnt（移除本协程添加的 frame）
        // 注意：
        // - 协程挂起时: OP_AWAIT 已将帧保存到 saved_frames，动态 locals 所有权也转移了
        //   此时 vm.frames 中协程帧的 locals 指针不应被释放（所有权已转给 saved_frames）
        //   所以只需重置 frame_cnt，不释放 locals
        // - 协程完成时: OP_RETURN 已逐帧释放动态 locals 并减少 frame_cnt
        //   正常情况下 frame_cnt 已等于 saved_frame_cnt，无需清理
        // - 异常完成时: 可能有部分帧未正常 OP_RETURN，需清理这些帧的动态 locals
        //   但此时 saved_frames 应为空（恢复时已转出所有权）
        if (co->state == COROUTINE_SUSPENDED) {
            // 挂起时 saved_frames 拥有动态 locals，不释放 vm.frames 中的
            vm_ptr->frame_cnt = saved_frame_cnt;
        } else {
            // 完成或失败时，清理残留帧的动态 locals
            for (int i = saved_frame_cnt; i < vm_ptr->frame_cnt; i++) {
                CallFrame* f = &vm_ptr->frames[i];
                if (f->locals_is_dynamic && f->locals) {
                    free(f->locals);
                    f->locals = NULL;
                }
            }
            vm_ptr->frame_cnt = saved_frame_cnt;
        }
        
        // 检查协程是否完成
        // 如果 result == 0 且状态不是 SUSPENDED（即没有被再次挂起），则协程已完成
        if (result == 0 && co->state != COROUTINE_SUSPENDED) {
            co->state = COROUTINE_COMPLETED;
            // 完成 task_future（这是 task 返回给调用者的 Future）
            if (co->task_future && !co->task_future->completed) {
                future_complete(co->task_future, co->result);
            }
            // 释放初始参数内存
            if (co->initial_args) {
                free(co->initial_args);
                co->initial_args = NULL;
                co->initial_arg_count = 0;
            }
        } else if (vm_ptr->has_exception) {
            co->state = COROUTINE_FAILED;
            co->result = vm_ptr->exception;
            // GC 写屏障：协程可能已晋升老年代，exception 可能是年轻代对象
            gc_write_barrier((Object*)co, vm_ptr->exception);
            if (co->task_future && !co->task_future->completed) {
                // 如果有等待者，标记错误已传播
                if (co->task_future->waiter) {
                    co->error_propagated = 1;
                }
                future_fail(co->task_future, vm_ptr->exception);
            }
            // 释放初始参数内存
            if (co->initial_args) {
                free(co->initial_args);
                co->initial_args = NULL;
                co->initial_arg_count = 0;
            }
        }

        vm_ptr->current_coroutine = saved_current;
        current_exec_vm = saved_vm;  // 恢复之前的 VM
        return result;
    }
    
    vm_ptr->current_coroutine = saved_current;
    current_exec_vm = saved_vm;  // 恢复之前的 VM
    return 0;
}

// 包装函数：主线程使用全局 vm
int vm_run_coroutine(ObjCoroutine* co) {
    return vm_run_coroutine_with_vm(co, &vm);
}

// 获取当前协程
ObjCoroutine* vm_current_coroutine(void) {
    VM* target_vm = current_exec_vm ? current_exec_vm : &vm;
    return target_vm->current_coroutine;
}

int vm_in_async_context(void) {
    VM* target_vm = current_exec_vm ? current_exec_vm : &vm;
    return target_vm->current_coroutine != NULL;
}

// VM 初始化和栈操作（放在最后，因为它依赖前面的函数）
#include "vminc/vm_init.inc"
