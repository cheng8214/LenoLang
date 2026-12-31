#include "include/bytecode_verify.h"
#include <stdint.h>
#include <stdlib.h>

// ============================================================================
// .lenb 字节码校验器
// ----------------------------------------------------------------------------
// 反序列化后的 chunk 是**不可信输入**。这里按"指令网格"逐条趟一遍：
//   pass 1：算出每条指令的总长度（含所有变长尾随数据），并标记合法的指令起点；
//   pass 2：用起点位图校验跳转目标，同时校验常量索引 / 寄存器（槽位）索引。
//
// 长度规则必须与 codegen 的发射顺序、debug.c 的反汇编、VM 的读取顺序**三处一致**；
// 任何一处漏掉一条变长指令，后面整段网格就错位（历史事故：dump 后半段全是 OP_NOP）。
// 详见 LenoDocsSrc/site/archive/VM字节码校验与崩溃防护设计方案.html。
//
// ★★ 新增 opcode 时**必须**在下面的 `switch (op)` 里加一个 case（完整步骤见
//    `leno_vm.h` 里 OpCode 枚举末尾的「新增 opcode 的必做清单」）。
//    漏掉这里的症状最难查：**进程静默 `exit(-1)`、一行输出都没有** ——
//    校验在运行前就把 chunk 判死，而且不打印任何原因（2026-11-01 加 OP_MATH_FAST
//    时就是这么绕了一圈：反汇编正确、换指令二分正常，最后才发现是校验器）。
//    ⚠ 也别忘了：若该指令的 C 字段**不是寄存器号**（例如子操作码），不能并进
//      `REG_CHK(a); REG_CHK(b); REG_CHK(cc);` 那一组 —— 那样子操作码会被当成
//      寄存器序号来校验，等于什么都没查。
// ============================================================================

#define VERIFY_MAX_REG 256               // 与 codegen 的 MAX_REG 同口径（寄存器号 8 位）
#define VERIFY_CLIB_MAX_ARGS 12          // codegen 的 CLIB_CALL_MAX_ARGS
#define VERIFY_CFUNC_MAX_ARGS 12         // VM OP_CFUNC_CALLBACK 的上限
// （原来的 VERIFY_SPEC_MAX_DEPTH 已删：类型规格的深度上限现在只有 vm.c 的 type_spec_verify
//   一处 —— 2026-11-17 单源化，见 spec_scan 的注释）

typedef struct {
    const Chunk* c;
    int p;      // 绝对偏移（chunk->code 下标）
    int bad;    // 1 = 越界 / 截断
} Cur;

static int cur_u8(Cur* k) {
    if (k->p < 0 || k->p >= k->c->len) { k->bad = 1; k->p++; return 0; }
    return (int)k->c->code[k->p++];
}

static int cur_u16(Cur* k) {
    int hi = cur_u8(k);
    int lo = cur_u8(k);
    return (hi << 8) | lo;
}

static int const_ok(const Chunk* c, int idx) {
    return idx >= 0 && idx < c->const_cnt;
}

static int ck_const(Cur* k, int idx) {
    if (!const_ok(k->c, idx)) { k->bad = 1; return 0; }
    return 1;
}

static int ck_const_direct(const Chunk* c, int idx) {
    return const_ok(c, idx);
}

// ----------------------------------------------------------------------------
// 尾随数据的长度/边界扫描（checks=1 时同时校验其中的常量索引）
// ----------------------------------------------------------------------------

// 类型规格扫描（定义在下面；scan_struct_def 的 ARRAY/DICT 字段元数据要用）
//   只是 vm.c `type_spec_verify_ex()` 的指针薄壳 —— 格式认知不再有第二份（见函数处注释）
//   reason 非空时把"规格内第几字节 + 原因"写成一句人话（诊断用）。
static int spec_scan_ex(const Chunk* c, int p, int end, int checks, int* out,
                        char* reason, int reason_cap);
static int spec_scan(const Chunk* c, int p, int end, int checks, int* out) {
    return spec_scan_ex(c, p, end, checks, out, NULL, 0);
}

// OP_STRUCT_DEF：字段/方法/impl/泛型参数/关联常量表
static int scan_struct_def(const Chunk* c, int base, int checks, Cur* k) {
    k->c = c; k->p = base; k->bad = 0;
    // ★ 2026-11-10（P3）：字段数是 u16 大端（改自 u8，为了支持 >255 字段的 struct）
    // ★ 2026-12-13：方法数同样改为 u16（支持 >255 方法的 struct）
    int fields = cur_u16(k);
    int methods = cur_u16(k);
    int impls = cur_u8(k);
    for (int i = 0; i < impls && !k->bad; i++) {
        int idx = cur_u16(k);
        if (checks) ck_const(k, idx);
    }
    int tps = cur_u8(k);
    for (int i = 0; i < tps && !k->bad; i++) {
        int idx = cur_u16(k);
        if (checks) ck_const(k, idx);
    }
    for (int i = 0; i < fields && !k->bad; i++) {
        int name_idx = cur_u16(k);
        if (checks) ck_const(k, name_idx);
        int ftype = cur_u8(k);
        cur_u8(k);                                    // nullable
        if (ftype == TYPE_STRUCT) {
            int has_name = cur_u8(k);
            if (has_name) {
                int idx = cur_u16(k);
                if (checks) ck_const(k, idx);
            }
        }
        if (ftype == TYPE_PTR_GENERIC) cur_u8(k);     // 元素类型
        // ★ 2026-11-09：`Array[T]` 的元素 struct 名（has 标志 + 可选 u16 常量索引）。
        //   加了它之后字段元数据变长，**这里漏改会让整条字节码流从下一个字段起全部错位**
        //   —— 实测表现是「内存反序列化失败(6)」（6 = SERIALIZE_ERR_FORMAT，
        //   由 bytecode_verify_chunk 返回），而 `--check` 全绿，很难定位。
        if (ftype == TYPE_ARRAY) {
            int has_esn = cur_u8(k);
            if (has_esn) {
                int idx = cur_u16(k);
                if (checks) ck_const(k, idx);
            } else {
                cur_u8(k);                            // ★ 2026-11-11：标量元素类型
            }
        }
        // ★ 2026-11-15：`Dict[K,V]` 的 key/value 类型（+ V 是 struct 时的类型名常量索引）
        if (ftype == TYPE_DICT) {
            cur_u8(k);                                // K
            int vk = cur_u8(k);                       // V
            if (vk == TYPE_STRUCT) {
                int has_vsn = cur_u8(k);
                if (has_vsn) {
                    int idx = cur_u16(k);
                    if (checks) ck_const(k, idx);
                }
            }
        }
        // ★ 2026-11-15：ARRAY / DICT 字段的递归声明类型规格（自定界，长度由 spec_scan 算）。
        //   ⚠ 漏改会让整条字节码流从下一个字段起错位（症状是"内存反序列化失败(6)"）。
        if (ftype == TYPE_ARRAY || ftype == TYPE_DICT) {
            int after = 0;
            if (!spec_scan(c, k->p, c->len, checks, &after)) { k->bad = 1; break; }
            k->p = after;
        }
        int has_default = cur_u8(k);
        if (has_default) {
            int idx = cur_u16(k);
            if (checks) ck_const(k, idx);
        }
    }
    for (int i = 0; i < methods && !k->bad; i++) {
        int name_idx = cur_u16(k);
        int func_idx = cur_u16(k);
        if (checks) {
            ck_const(k, name_idx);
            ck_const(k, func_idx);
        }
    }
    int flags = cur_u8(k);
    if (flags & 1) cur_u16(k);                        // ctor 下标（u16，2026-12-13）
    if (flags & 2) cur_u16(k);                        // dtor 下标（u16，2026-12-13）
    int consts = cur_u16(k);                              // 关联常量数（u16，2026-12-13）
    for (int i = 0; i < consts && !k->bad; i++) {
        int name_idx = cur_u16(k);
        int value_idx = cur_u16(k);
        if (checks) {
            ck_const(k, name_idx);
            ck_const(k, value_idx);
        }
    }
    // ★ 2026-11-10（P4 enum 载荷）：尾部"成员/参数名签名"（1 字节标志 + 可选 u16 常量）。
    //   ⚠ 漏读会让**紧跟其后的指令**被当成数据头 ⇒ 运行期"内存反序列化失败(6)"，
    //   而 --check 仍然是绿的（与上面 TYPE_ARRAY 那条同一个坑）。
    int has_enum_sig = cur_u8(k);
    if (has_enum_sig) {
        int idx = cur_u16(k);
        if (checks) ck_const(k, idx);
    }
    return !k->bad;
}

// OP_FACE_DEF：方法签名表
static int scan_face_def(const Chunk* c, int base, int checks, Cur* k) {
    k->c = c; k->p = base; k->bad = 0;
    int methods = cur_u16(k);                             // face 方法数（u16，2026-12-13）
    int tps = cur_u8(k);
    for (int i = 0; i < tps && !k->bad; i++) {
        int idx = cur_u16(k);
        if (checks) ck_const(k, idx);
    }
    for (int i = 0; i < methods && !k->bad; i++) {
        int name_idx = cur_u16(k);
        if (checks) ck_const(k, name_idx);
        int pc = cur_u8(k);
        cur_u8(k);                                    // 返回类型
        for (int j = 0; j < pc && !k->bad; j++) cur_u8(k);
    }
    return !k->bad;
}

// OP_ENUM_DEF：成员表（名字常量 + 值常量）
static int scan_enum_def(const Chunk* c, int base, int checks, Cur* k) {
    k->c = c; k->p = base; k->bad = 0;
    int members = cur_u16(k);                             // enum 成员数（u16，2026-12-13）
    for (int i = 0; i < members && !k->bad; i++) {
        int name_idx = cur_u16(k);
        int value_idx = cur_u16(k);
        if (checks) {
            ck_const(k, name_idx);
            ck_const(k, value_idx);
        }
    }
    return !k->bad;
}

// OP_CSTRUCT_DEF：字段布局表
static int scan_cstruct_def(const Chunk* c, int base, int checks, Cur* k) {
    k->c = c; k->p = base; k->bad = 0;
    int fields = cur_u8(k);
    cur_u16(k);                                       // total_size
    cur_u8(k);                                        // alignment
    cur_u8(k);                                        // is_packed
    cur_u8(k);                                        // explicit_align
    for (int i = 0; i < fields && !k->bad; i++) {
        int name_idx = cur_u16(k);
        if (checks) ck_const(k, name_idx);
        int ftype = cur_u8(k);
        cur_u16(k);                                   // offset
        cur_u16(k);                                   // array_dim
        cur_u8(k);                                    // 位域：单元内位偏移（2026-11-12）
        cur_u8(k);                                    // 位域：位宽（0 = 普通字段）
        int sname_idx = cur_u16(k);                   // 0xFFFF = 无嵌套 cstruct
        if (sname_idx != 0xFFFF && checks) ck_const(k, sname_idx);
        if (ftype == TYPE_PTR_GENERIC) cur_u8(k);     // 元素类型
    }
    return !k->bad;
}

// OP_STRUCT_INIT：名字 + 泛型实参 + 字段名表 + 3 字节 module_slot
static int scan_struct_init(const Chunk* c, int base, int checks, Cur* k, int field_count) {
    k->c = c; k->p = base; k->bad = 0;
    int name_idx = cur_u16(k);
    if (checks) ck_const(k, name_idx);
    int gc = cur_u8(k);
    for (int i = 0; i < gc && !k->bad; i++) {
        int idx = cur_u16(k);
        if (checks) ck_const(k, idx);
    }
    for (int i = 0; i < field_count && !k->bad; i++) {
        int idx = cur_u16(k);
        // 0 = 按位置赋值（不是常量索引）
        if (checks && idx != 0) ck_const(k, idx);
    }
    cur_u8(k);                                        // mod_space
    cur_u16(k);                                       // mod_slot
    return !k->bad;
}

// OP_CLIB_CALL：返回类型(1) + min(nargs,12) 个参数类型
static int scan_clib_call(const Chunk* c, int base, Cur* k, int nargs) {
    k->c = c; k->p = base; k->bad = 0;
    cur_u8(k);
    int lim = nargs < VERIFY_CLIB_MAX_ARGS ? nargs : VERIFY_CLIB_MAX_ARGS;
    for (int i = 0; i < lim && !k->bad; i++) cur_u8(k);
    return !k->bad;
}

// OP_CFUNC_CALLBACK：返回类型(1) + 参数个数(1) + 参数类型
static int scan_cfunc_callback(const Chunk* c, int base, Cur* k) {
    k->c = c; k->p = base; k->bad = 0;
    cur_u8(k);                                        // ret type
    int pcnt = cur_u8(k);
    for (int i = 0; i < pcnt && !k->bad; i++) cur_u8(k);
    return !k->bad;
}

// 类型规格（OP_TYPE_CHECK_SPEC / OP_AS_CAST_SPEC / OP_SET_PTR_SPEC / struct 字段元数据的尾随数据）
// ----------------------------------------------------------------------------
// ★ 2026-11-17 **单源化**：这里**不再自己实现格式**，长度与合法性一律问 vm.c 的
//   `type_spec_verify()` —— 历史教训：这段原本是一份独立实现，2026-11-17 给规格加
//   TYPE_FUNCTION 变体时这里漏改，合法字节码被判成"字节码校验失败"；再早还有"长度表漂移"
//   把 dump 后半段变成 OP_NOP 的记录。现在只保留**指针推进**这层薄壳。
//   checks = 0 时把 chunk 传 NULL ⇒ 跳过名字常量索引检查（只算长度）。
static int spec_scan_ex(const Chunk* c, int p, int end, int checks, int* out,
                        char* reason, int reason_cap) {
    if (!c || p < 0 || p >= end) {
        if (reason && reason_cap > 0) snprintf(reason, (size_t)reason_cap, "规格起点越界（偏移 %d）", p);
        return 0;
    }
    int bad_off = -1;
    const char* why = NULL;
    int n = type_spec_verify_ex(c->code + p, c->code + end, checks ? c : NULL, &bad_off, &why);
    if (n <= 0) {
        if (reason && reason_cap > 0) {
            snprintf(reason, (size_t)reason_cap,
                     "类型规格非法（指令区偏移 %d 起的规格，第 %d 字节）—— %s",
                     p, bad_off < 0 ? 0 : bad_off, why ? why : "未知原因");
        }
        return 0;
    }
    *out = p + n;
    return 1;
}

// ----------------------------------------------------------------------------
// 单条指令：算长度 + 校验
// ----------------------------------------------------------------------------
// 返回该指令占用的总字节数；0 = 非法（*bad 记录位置）。
// starts 非空时（且 checks=1）同时校验跳转目标必须落在合法指令起点。
// reason/reason_cap 非空时写一句"哪儿不对"（诊断用；`_ex` 入口才会传）。
static int verify_one(const Chunk* c, int pos, int cap,
                      const uint8_t* starts, int checks, int* bad,
                      char* reason, int reason_cap) {
    int len = c->len;
    if (pos < 0 || pos + 4 > len) goto bad;

    uint8_t op = c->code[pos];
    if (op >= (uint8_t)OP_OPCODE_COUNT) goto bad;

    int a = (int)c->code[pos + 1];
    int b = (int)c->code[pos + 2];
    int cc = (int)c->code[pos + 3];
    int size = 4;
    int bx = (b << 8) | cc;

    // 具体原因由各分支自己写（spec 那三处有更精确的话）；这里只兜底一句带位置的
    #define FAIL_AT() do { if (bad) *bad = pos; \
        if (reason && reason_cap > 0 && !reason[0]) \
            snprintf(reason, (size_t)reason_cap, "指令区偏移 %d 处的指令或操作数非法（opcode=%u）", pos, (unsigned)op); \
        return 0; } while (0)
    #define REG_CHK(r) do { if (checks && (r) < 0) FAIL_AT(); \
                            if (checks && (r) >= cap) FAIL_AT(); } while (0)
    #define SPAN_CHK(base, n) do { \
        if (checks) { \
            int _b = (base), _n = (n); \
            if (_b < 0 || _n < 0 || _b + _n > cap) FAIL_AT(); \
        } } while (0)
    #define CONST_CHK(idx) do { if (checks && !ck_const_direct(c, (idx))) FAIL_AT(); } while (0)

    switch (op) {
        // --- 空操作 / 装载 / 移动 ---
        case OP_NOP:
            break;
        case OP_LOADK:
            REG_CHK(a);
            CONST_CHK(bx);
            break;
        case OP_LOADI:
        case OP_LOADF:
            REG_CHK(a);
            break;
        case OP_LOADNIL:
        case OP_LOADTRUE:
        case OP_LOADFALSE:
        case OP_LOCK_REF:
            REG_CHK(a);
            break;
        case OP_MOV:
            REG_CHK(a); REG_CHK(b);
            break;

        // --- 全局变量 ---
        case OP_GETGLOBAL:
        case OP_SETGLOBAL:
        case OP_DEFGLOBAL:
        case OP_GETGLOBALFUNC:
        case OP_DEFGLOBALFUNC:
            REG_CHK(a);                                   // Bx = 全局槽位（VM 会扩容/报错）
            break;

        // --- upvalue / 闭包 ---
        case OP_GETUPVAL:
        case OP_SETUPVAL:
            REG_CHK(a);                                   // Bx = upvalue 下标（VM 有检查）
            break;
        case OP_CLOSE:
            REG_CHK(a);
            if (checks && a + bx > cap) FAIL_AT();        // 关闭 R[A..A+Bx-1]
            break;
        case OP_CLOSURE: {
            // Bx 必须是函数常量（VM 在这里**先读 constants[bx]**，越界即崩）
            if (!ck_const_direct(c, bx)) goto bad;
            Value kv = c->constants[bx];
            if (!val_is_obj(kv) || val_as_obj(kv)->type != OBJ_FUNCTION) goto bad;
            int up = ((ObjFunction*)val_as_obj(kv))->upvalue_count;
            if (up < 0 || up > MAX_UPVALUES) goto bad;
            size = 4 + up * 4;
            if (pos + size > len) goto bad;
            if (checks) {
                int d = pos + 4;
                for (int i = 0; i < up; i++, d += 4) {
                    int is_local = (int)c->code[d];
                    int index = (int)c->code[d + 1];
                    if (is_local && index >= cap) FAIL_AT();
                }
            }
            REG_CHK(a);
            break;
        }

        // --- 算术 / 比较 / 位运算（A/B/C 都是寄存器）---
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
        case OP_NEG: case OP_NOT:
        case OP_ADD_INT: case OP_SUB_INT: case OP_MUL_INT: case OP_NEG_INT:
        case OP_ADD_F: case OP_SUB_F: case OP_MUL_F: case OP_DIV_F: case OP_NEG_F:
        case OP_EQ: case OP_LT: case OP_GT: case OP_LE: case OP_GE: case OP_NEQ:
        case OP_LT_INT: case OP_GT_INT: case OP_LE_INT: case OP_GE_INT: case OP_EQ_INT:
        case OP_BITAND: case OP_BITOR: case OP_BITXOR: case OP_BITNOT:
        case OP_SHL: case OP_SHR: case OP_USHR:
        case OP_CAST_FLOAT: case OP_CAST_INT: case OP_CAST_STRING: case OP_IS_NULL:
        case OP_IS_NUM:
        case OP_STRCAT:
        case OP_INC: case OP_DEC:
        case OP_LEN:
        case OP_ITER_GET: case OP_ITER_GET_VALUE:
        case OP_RANGE:
        case OP_IN:
        case OP_DICT_SET:
        case OP_INDEX:
        case OP_INDEX_ARRAY_INT: case OP_INDEX_ARRAY_FLOAT:
        case OP_INDEX_SET:
        case OP_INDEX_SET_ARRAY_INT:
        case OP_INDEX_DICT_INT: case OP_INDEX_SET_DICT_INT:
        // ★ 2026-11-12（Ptr[f32] 下标特化）：同样是 iABC 三寄存器
        case OP_INDEX_PTR_F32: case OP_INDEX_SET_PTR_F32:
        case OP_INDEX_PTR_I32: case OP_INDEX_SET_PTR_I32:
        case OP_INDEX_PTR_U8:  case OP_INDEX_SET_PTR_U8:
        case OP_LT_F: case OP_LE_F: case OP_GT_F: case OP_GE_F:
        case OP_STR_APPEND:
            REG_CHK(a); REG_CHK(b); REG_CHK(cc);
            break;

        // --- maths.* 内联（2026-11-01）---
        //   iABC：A = 目标寄存器；B = 实参起始寄存器（连续 nargs 个）；C = MATHF_* 子操作码。
        //   ⚠ C **不是寄存器号**，所以不能并到上面那组 REG_CHK(a/b/cc) 里 —— 那样会把
        //     子操作码当寄存器序号校验（cc 恒 < cap 反而"总能过"，等于没校验）。
        case OP_MATH_FAST: {
            if ((unsigned)cc >= (unsigned)MATHF_COUNT) FAIL_AT();
            int nargs = (cc == MATHF_CLAMP || cc == MATHF_LERP || cc == MATHF_CLAMPI) ? 3
                      : (cc == MATHF_MIN || cc == MATHF_MAX || cc == MATHF_MINI
                         || cc == MATHF_MAXI || cc == MATHF_MOD) ? 2 : 1;
            REG_CHK(a);
            SPAN_CHK(b, nargs);
            break;
        }

        // --- 跳转 ---
        case OP_JMP:
            break;                                        // 目标在 pass 2 校验
        case OP_JMP_IF_FALSE:
        case OP_JMP_IF_TRUE:
            REG_CHK(a);
            break;
        case OP_TEST:
            REG_CHK(b);
            // 语义是"条件成立则跳过后一条指令" ⇒ 后面必须还有一条指令
            if (pos + 8 > len) goto bad;
            break;

        // --- 调用 / 返回 ---
        case OP_CALL:
        case OP_TAIL_CALL: {
            REG_CHK(a);
            SPAN_CHK(a, b);                               // callee + 实参：R[A..A+B-1]
            int nr = (cc == 0) ? 1 : cc - 1;              // 结果个数（C = nresults+1）
            if (nr > 0) SPAN_CHK(a, nr);
            break;
        }
        case OP_CALL_NATIVE: {
            REG_CHK(a);
            int cidx = b;
            if (b == 0) {
                if (pos + 8 > len || c->code[pos + 4] != (uint8_t)OP_EXTRAARG) goto bad;
                cidx = ((int)c->code[pos + 5] << 16) | ((int)c->code[pos + 6] << 8) |
                       (int)c->code[pos + 7];
                size = 8;
            }
            CONST_CHK(cidx);
            SPAN_CHK(a + 1, cc);                          // 实参 R[A+1..A+C]
            break;
        }
        // ★ 2026-11-10（P3）：字段宽索引版 —— A/B 是寄存器，C 恒为 0（**不是**寄存器号，
        //   所以不能并进 REG_CHK(cc) 那一组），紧随一条 EXTRAARG 携带 24 位字段索引。
        case OP_GET_FIELD_W:
        case OP_SET_FIELD_W:
        case OP_GET_FIELD_FAST_W:
        case OP_GET_FIELD_ADDR_W: {
            REG_CHK(a);
            REG_CHK(b);
            if (pos + 8 > len || c->code[pos + 4] != (uint8_t)OP_EXTRAARG) goto bad;
            int fidx = ((int)c->code[pos + 5] << 16) | ((int)c->code[pos + 6] << 8) |
                       (int)c->code[pos + 7];
            if (fidx < 0) goto bad;
            size = 8;
            break;
        }
        // ★ 2026-11-11（P0）：cstruct 数组的「索引 + 字段」融合读写 ——
        //   A/B/C **全是寄存器**（A=值 / B=数组 / C=下标），字段索引同样在紧随的 EXTRAARG。
        case OP_CSTRUCT_ARR_GETF:
        case OP_CSTRUCT_ARR_SETF: {
            REG_CHK(a);
            REG_CHK(b);
            REG_CHK(cc);
            if (pos + 8 > len || c->code[pos + 4] != (uint8_t)OP_EXTRAARG) goto bad;
            int fidx = ((int)c->code[pos + 5] << 16) | ((int)c->code[pos + 6] << 8) |
                       (int)c->code[pos + 7];
            if (fidx < 0) goto bad;
            size = 8;
            break;
        }
        case OP_RETURN: {
            int nr = b - 1;
            if (nr > 0) {
                REG_CHK(a);
                SPAN_CHK(a, nr);
            } else {
                // nresults == 0：codegen 传入的 A 可能是未初始化占位寄存器，VM 不读
            }
            break;
        }
        case OP_RETURN_MULTI:
            REG_CHK(a);
            REG_CHK(b);                                   // B = 存放个数的寄存器
            break;
        case OP_ASYNC_CALL:
            REG_CHK(a);
            SPAN_CHK(a + 1, b);                           // 实参 R[A+1..A+B]
            break;

        // --- 数组 / 字典 ---
        case OP_NEWARRAY:
            REG_CHK(a);
            SPAN_CHK(a + 1, cc);                          // R[A+1..A+C]
            break;
        case OP_ARRAY_APPEND:
            REG_CHK(a); REG_CHK(b);                       // C = 结果标志
            break;
        case OP_NEWDICT:
            REG_CHK(a);
            SPAN_CHK(a + 1, cc * 2);                      // 交替的键/值
            break;
        case OP_SLICE:
            REG_CHK(a); REG_CHK(b);
            SPAN_CHK(a, 3);                               // 起始/结束在 R[A+1],R[A+2]
            break;
        case OP_INDEX_ARRAY_IMM:
        case OP_INDEX_SET_ARRAY_IMM:
            REG_CHK(a); REG_CHK(b);                       // C = 字面量下标
            break;

        // --- 异常处理 ---
        case OP_TRY:
            // A = 0/1（catch / finally），Bx = 相对本指令起点的跳转
            break;
        case OP_CATCH:
            REG_CHK(a);
            break;
        case OP_FINALLY:
            break;
        case OP_END_TRY:
            break;
        case OP_THROW:
            REG_CHK(a);
            break;

        // --- 模块 ---
        case OP_LOAD_NATIVE_MODULE:
            REG_CHK(a);
            CONST_CHK(bx);
            break;
        case OP_MODULE_CALL: {
            REG_CHK(a);
            int cidx = b;
            if (b == 0) {
                if (pos + 8 > len || c->code[pos + 4] != (uint8_t)OP_EXTRAARG) goto bad;
                cidx = ((int)c->code[pos + 5] << 16) | ((int)c->code[pos + 6] << 8) |
                       (int)c->code[pos + 7];
                size = 8;
            }
            CONST_CHK(cidx);
            SPAN_CHK(a + 1, cc);                          // 实参 R[A+1..A+C]
            break;
        }
        case OP_GET_MODULE_CONST:
            break;                                        // VM 侧是空操作
        case OP_GET_MODULE_VAR:
        case OP_SET_MODULE_VAR:
        case OP_GET_MODULE_FUNC:
        case OP_DEFINE_MODULE_FUNC:
            REG_CHK(a);                                   // Bx = 模块 globals 下标（VM 有检查）
            break;
        // ★ 2026-11-15：`thread_local var` 声明（iABx：A=初值寄存器，Bx=模块槽号）。
        //   Bx 不是寄存器也不是常量（模块槽号由 VM 侧按容量检查）⇒ 只校验 A。
        case OP_TLS_DECL:
            REG_CHK(a);
            break;
        case OP_INIT_LENOMODULE:
            REG_CHK(a);
            break;

        // --- struct ---
        case OP_STRUCT_DEF: {
            CONST_CHK(bx);
            Cur k;
            if (!scan_struct_def(c, pos + 4, checks, &k)) goto bad;
            size = k.p - pos;
            break;
        }
        // ★ 2026-11-02：跨模块 extend（给已存在的 struct 追加方法）
        //   布局：iABx（Bx = 类型名常量）+ u16 方法数 + 每项 [u16 名字常量, u16 函数常量]
        case OP_STRUCT_EXTEND: {
            CONST_CHK(bx);
            Cur k;
            k.c = c; k.p = pos + 4; k.bad = 0;
            int add_count = cur_u16(&k);
            for (int i = 0; i < add_count && !k.bad; i++) {
                int mn_idx = cur_u16(&k);
                if (checks) ck_const(&k, mn_idx);
                int fn_idx = cur_u16(&k);
                if (checks) ck_const(&k, fn_idx);
            }
            if (k.bad) goto bad;
            size = k.p - pos;
            break;
        }
        case OP_STRUCT_INIT: {
            REG_CHK(a);
            SPAN_CHK(a + 1, b);                           // 字段值 R[A+1..A+B]
            Cur k;
            if (!scan_struct_init(c, pos + 4, checks, &k, b)) goto bad;
            size = k.p - pos;
            break;
        }
        case OP_GET_FIELD:
        case OP_SET_FIELD:
        case OP_GET_FIELD_ADDR:
        case OP_GET_FIELD_FAST:
            REG_CHK(a); REG_CHK(b);                       // C = 字段下标
            break;
        case OP_GET_METHOD: {
            REG_CHK(a); REG_CHK(b);
            int cidx = cc;
            if (cc == 0) {
                if (pos + 8 > len || c->code[pos + 4] != (uint8_t)OP_EXTRAARG) goto bad;
                cidx = ((int)c->code[pos + 5] << 16) | ((int)c->code[pos + 6] << 8) |
                       (int)c->code[pos + 7];
                size = 8;
            }
            CONST_CHK(cidx);
            break;
        }
        case OP_SET_PTR_ELEM_TYPE:
            REG_CHK(a);                                   // B = TypeKind
            break;
        case OP_SET_DECLARED_FACE:
            REG_CHK(a);
            CONST_CHK(bx);
            break;

        // --- enum / face / cstruct ---
        case OP_ENUM_DEF: {
            REG_CHK(a);
            CONST_CHK(bx);
            Cur k;
            if (!scan_enum_def(c, pos + 4, checks, &k)) goto bad;
            size = k.p - pos;
            break;
        }
        case OP_FACE_DEF: {
            CONST_CHK(bx);
            Cur k;
            if (!scan_face_def(c, pos + 4, checks, &k)) goto bad;
            size = k.p - pos;
            break;
        }
        case OP_CSTRUCT_DEF: {
            REG_CHK(a);
            CONST_CHK(bx);
            Cur k;
            if (!scan_cstruct_def(c, pos + 4, checks, &k)) goto bad;
            size = k.p - pos;
            break;
        }
        case OP_GET_CSTRUCT_DEF:
            REG_CHK(a);
            CONST_CHK(bx);
            break;

        // --- 类型检查 / 转换 ---
        case OP_TYPE_CHECK:
        case OP_AS_CAST: {
            REG_CHK(a);
            int kind = b;
            int need_name = (op == OP_TYPE_CHECK)
                                ? (kind == TYPE_STRUCT || kind == TYPE_FACE || kind == TYPE_ENUM)
                                : (kind == TYPE_STRUCT || kind == TYPE_FACE || kind == TYPE_CSTRUCT);
            if (need_name) {
                if (pos + 6 > len) goto bad;
                int idx = ((int)c->code[pos + 4] << 8) | (int)c->code[pos + 5];
                CONST_CHK(idx);
                size = 6;
            }
            break;
        }
        case OP_TYPE_CHECK_SPEC:
        case OP_AS_CAST_SPEC: {
            REG_CHK(a);
            int endp = 0;
            if (!spec_scan_ex(c, pos + 4, len, checks, &endp, reason, reason_cap)) goto bad;
            size = endp - pos;
            break;
        }
        // ★ 2026-11-11（Ptr 复查）：Ptr 元素类型的完整规格（与上面同一套自定界格式）
        case OP_SET_PTR_SPEC: {
            REG_CHK(a);
            int endp = 0;
            if (!spec_scan_ex(c, pos + 4, len, checks, &endp, reason, reason_cap)) goto bad;
            size = endp - pos;
            break;
        }
        // ★ 2026-11-11（Ptr[cstruct]）：iABx —— A 是寄存器，Bx 是类型名的常量索引
        case OP_SET_PTR_CDEF:
        case OP_SET_PTR_INNER_CDEF: {
            REG_CHK(a);
            CONST_CHK(bx);
            break;
        }

        // --- 协程 ---
        case OP_AWAIT:
            REG_CHK(a); REG_CHK(b);
            break;

        // --- FFI ---
        case OP_CLIB_CALL: {
            REG_CHK(a);
            if (cc > VERIFY_CLIB_MAX_ARGS) goto bad;      // VM 会按 C 个字节读取类型
            Cur k;
            if (!scan_clib_call(c, pos + 4, &k, cc)) goto bad;
            size = k.p - pos;
            SPAN_CHK(a, cc + 2);                          // 库对象 + 函数名 + 实参
            break;
        }
        case OP_CFUNC_CALLBACK: {
            REG_CHK(a);
            Cur k;
            if (!scan_cfunc_callback(c, pos + 4, &k)) goto bad;
            size = k.p - pos;
            int pcnt = (int)c->code[pos + 5];
            if (pcnt > VERIFY_CFUNC_MAX_ARGS) goto bad;
            break;
        }
        case OP_U8_TO_F64:
            REG_CHK(a); REG_CHK(b);
            break;

        // --- 泛型 / 析构 ---
        case OP_PUSH_TYPE_ARGS:
            break;                                        // VM 侧是空操作
        case OP_DTOR_LOCAL:
            REG_CHK(a);
            break;
        case OP_SWITCH_LOOKUP:
            break;                                        // VM 侧是空操作

        // --- for 数值循环 ---
        case OP_FOR_PREP: {
            if (pos + 10 > len) goto bad;
            size = 10;
            if (checks) {
                int var_slot = (int)c->code[pos + 4];
                int step_slot = (int)c->code[pos + 8];
                int flags = (int)c->code[pos + 9];
                if (b >= cap || var_slot >= cap || step_slot >= cap) FAIL_AT();
                if ((flags & 1) == 0 && a >= cap) FAIL_AT();      // A 是起始槽位
                if ((flags & 2) == 0 && cc >= cap) FAIL_AT();     // C 是步长槽位
            }
            break;
        }
        case OP_FOR_LOOP:
            if (pos + 8 > len) goto bad;
            size = 8;
            REG_CHK(a); REG_CHK(b); REG_CHK(cc);
            break;

        // --- 扩展指令 ---
        case OP_EXTRAARG:
        case OP_EXTEND:
            break;                                        // 前缀 / 无操作

        // --- 立即数快速路径 ---
        case OP_ADD_INT_IMM:
        case OP_SUB_INT_IMM:
        case OP_MUL_INT_IMM:
        case OP_LT_INT_IMM:
        case OP_GT_INT_IMM:
        case OP_LE_INT_IMM:
        case OP_GE_INT_IMM:
            REG_CHK(a); REG_CHK(b);                       // C = int8 立即数
            break;
        case OP_CALL_GLOBAL_FUNC:
        case OP_CALL_GLOBAL_FUNC_TYPED:
            REG_CHK(a);                                   // C = 全局函数槽位
            SPAN_CHK(a + 1, b);                           // 实参 R[A+1..A+B]
            break;

        // --- 比较 + 跳转融合 ---
        case OP_CMPJMP_LT:
        case OP_CMPJMP_LE:
        case OP_CMPJMP_GT:
        case OP_CMPJMP_GE:
        case OP_CMPJMP_EQ:
            if (pos + 8 > len) goto bad;
            size = 8;
            REG_CHK(a);
            if (checks && (cc & 0x80) == 0) {
                if (b >= cap) FAIL_AT();                  // 非立即数形式时 B 是寄存器
            }
            break;
        case OP_CMPJMP_ITER:
            if (pos + 8 > len) goto bad;
            size = 8;
            REG_CHK(a); REG_CHK(b);                       // C = 标志位
            break;

        // --- 多字段累加 / 方法调用融合 ---
        case OP_ACC_FIELDS:
            REG_CHK(a); REG_CHK(b);
            if (pos + 4 + cc > len) goto bad;
            size = 4 + cc;
            break;
        case OP_INVOKE_METHOD_TYPED: {
            if (pos + 8 > len) goto bad;
            size = 8;
            REG_CHK(a);
            SPAN_CHK(a + 1, b);                           // 实参 R[A+1..A+B]
            int name_idx = ((int)c->code[pos + 4] << 8) | (int)c->code[pos + 5];
            int type_idx = ((int)c->code[pos + 6] << 8) | (int)c->code[pos + 7];
            CONST_CHK(name_idx);
            CONST_CHK(type_idx);
            break;
        }

        // --- 位运算常量化（C 是常量索引；C == 0 时后随 EXTRAARG）---
        case OP_BITAND_K:
        case OP_BITOR_K:
        case OP_BITXOR_K:
        case OP_SHL_K:
        case OP_SHR_K:
        case OP_USHR_K: {
            REG_CHK(a); REG_CHK(b);
            int cidx = cc;
            if (cc == 0) {
                if (pos + 8 > len || c->code[pos + 4] != (uint8_t)OP_EXTRAARG) goto bad;
                cidx = ((int)c->code[pos + 5] << 16) | ((int)c->code[pos + 6] << 8) |
                       (int)c->code[pos + 7];
                size = 8;
            }
            CONST_CHK(cidx);
            break;
        }

        // --- FIN_GOTO（break/continue 穿过 finally）---
        case OP_FIN_GOTO:
            // A = finally 层数（不是寄存器）；Bx = 原始 16 位相对偏移
            break;

        default:
            // 枚举里新增了 opcode 但这里没跟上 ⇒ 直接判非法（宁可拒绝也不放过）
            goto bad;
    }

    #undef FAIL_AT
    #undef REG_CHK
    #undef SPAN_CHK
    #undef CONST_CHK

    if (pos + size > len) goto bad;

    // ---- 跳转目标：必须落在合法指令起点（pass 2）----
    if (checks && starts) {
        #define TARGET_OK(t) ((t) >= 0 && (t) < len && \
                              (starts[(t) >> 3] & (uint8_t)(1u << ((t) & 7))))
        int target = -1;
        switch (op) {
            case OP_JMP: {
                int sj = ((int)c->code[pos + 1] << 16) | ((int)c->code[pos + 2] << 8) |
                         (int)c->code[pos + 3];
                if (sj & 0x800000) sj -= 0x1000000;
                target = pos + 4 + sj;
                break;
            }
            case OP_JMP_IF_FALSE:
            case OP_JMP_IF_TRUE:
                target = pos + 4 + (bx - 32768);
                break;
            case OP_CMPJMP_LT:
            case OP_CMPJMP_LE:
            case OP_CMPJMP_GT:
            case OP_CMPJMP_GE:
            case OP_CMPJMP_EQ:
            case OP_CMPJMP_ITER: {
                int off = ((int)c->code[pos + 4] << 8) | (int)c->code[pos + 5];
                target = pos + 8 + (off - 32768);
                break;
            }
            case OP_FOR_PREP: {
                int off = ((int)c->code[pos + 6] << 8) | (int)c->code[pos + 7];
                target = pos + 10 + (off - 32768);
                break;
            }
            case OP_FOR_LOOP: {
                int off = ((int)c->code[pos + 6] << 8) | (int)c->code[pos + 7];
                target = pos + 8 + (off - 32768);
                break;
            }
            case OP_TRY:
            case OP_FINALLY:
            case OP_FIN_GOTO:
                target = pos + bx;
                break;
            default:
                break;
        }
        if (target >= 0 && !TARGET_OK(target)) goto bad;
        #undef TARGET_OK
    }

    return size;

bad:
    if (bad) *bad = pos;
    return 0;
}

// 寄存器/槽位物理容量：
//   local_count <= INLINE_LOCALS_MAX ⇒ 帧用内联 inline_locals，物理容量是 INLINE_LOCALS_MAX；
//   local_count  > INLINE_LOCALS_MAX ⇒ 帧用 malloc(local_count)。
// 这样判的是"VM 真的会不会越界"，而不是"寄存器号是否超过高水位"
// （后者对合法字节码也成立，但会让老 .lenb 里的合法大函数被误拒）。
static int reg_capacity(int local_count) {
    int lc = local_count;
    if (lc < 1) lc = 1;                     // VM 建帧时 local_count <= 0 会抬到 1
    if (lc <= INLINE_LOCALS_MAX) return INLINE_LOCALS_MAX;
    return lc;
}

int bytecode_verify_chunk(const Chunk* chunk, int local_count, int* bad_offset) {
    return bytecode_verify_chunk_ex(chunk, local_count, bad_offset, NULL, 0);
}

// ★ 2026-11-17：带原因的版本（诊断用）。失败时 reason 是一句人话，例如
//   `偏移 1293 处的指令或操作数非法（opcode=…）` /
//   `类型规格非法：偏移 1289 起的规格，第 0 字节 —— 类型 kind 非法（超出 TypeKind 范围）`
// 为什么加：`.lenb` 损坏时旧报文只有"结构损坏（错误码 6）"，不知道坏在哪条指令，
//   只能靠猜（实测手工改一个 kind 字节，光看报文无法定位）。
int bytecode_verify_chunk_ex(const Chunk* chunk, int local_count, int* bad_offset,
                             char* reason, int reason_cap) {
    if (bad_offset) *bad_offset = -1;
    if (reason && reason_cap > 0) reason[0] = '\0';
    if (!chunk) return 0;
    if (chunk->len < 0) return 0;
    if (chunk->len > 0 && !chunk->code) return 0;
    if (chunk->const_cnt < 0) return 0;
    if (chunk->const_cnt > 0 && !chunk->constants) return 0;

    // 防损坏的 local_count 让 VM 在 call_reg 里按 8*local_count 巨量 malloc
    if (local_count < 0 || local_count > VERIFY_MAX_REG) return 0;

    if (chunk->len == 0) return 1;          // 空 chunk（模块可序列化 NULL chunk）

    int cap = reg_capacity(local_count);
    int len = chunk->len;

    uint8_t* starts = (uint8_t*)calloc((size_t)((len + 7) / 8), 1);
    if (!starts) return 0;

    // ---- pass 1：指令边界 ----
    int pos = 0;
    int last_pos = 0;
    while (pos < len) {
        int sz = verify_one(chunk, pos, cap, NULL, 0, bad_offset, reason, reason_cap);
        if (sz <= 0 || pos + sz > len) {
            free(starts);
            return 0;
        }
        starts[pos >> 3] |= (uint8_t)(1u << (pos & 7));
        last_pos = pos;
        pos += sz;
    }
    if (pos != len) {
        free(starts);
        return 0;
    }

    // ★ 2026-12-31（压测发现）：最后一条指令必须**不可顺序落入 chunk 末尾之外**。
    //   原实现只校验指令边界/操作数/跳转目标，不检查末尾终止性 ⇒ 把最后的 OP_RETURN
    //   单字节改成空操作（如 OP_GET_MODULE_CONST）仍能通过 verify 与反序列化，
    //   随后 init_chunk 执行完最后一条后 ip 越过 code 末尾，按 chunk 外的垃圾字节
    //   解码成指令 → 访问违例（.lenm 字节变异模糊测试 1000 次内必现，不可 try/catch）。
    //   合法编译器产物末尾总是 OP_RETURN / 无条件跳转，因此这里只收终止类；
    //   跳转目标已由 pass 2 校验落在 [0, len) 的指令边界内。
    switch (chunk->code[last_pos]) {
        case OP_RETURN:
        case OP_RETURN_MULTI:
        case OP_TAIL_CALL:
        case OP_THROW:
        case OP_JMP:
        case OP_FIN_GOTO:
            break;
        default:
            if (bad_offset) *bad_offset = last_pos;
            if (reason && reason_cap > 0) {
                snprintf(reason, (size_t)reason_cap,
                         "末尾指令（偏移 %d）不是终止指令（opcode=%u），执行时会越过 chunk 末尾",
                         last_pos, (unsigned)chunk->code[last_pos]);
            }
            free(starts);
            return 0;
    }

    // ---- pass 2：跳转目标 / 常量 / 寄存器 ----
    pos = 0;
    while (pos < len) {
        int sz = verify_one(chunk, pos, cap, starts, 1, bad_offset, reason, reason_cap);
        if (sz <= 0 || pos + sz > len) {
            free(starts);
            return 0;
        }
        pos += sz;
    }

    free(starts);
    return 1;
}
