#ifndef LENO_VM_H
#define LENO_VM_H

#include <stdbool.h>
#include "leno_types.h"
#include "leno_value.h"
#include "platform_thread.h"

// 前置声明：Symbol 里存的是"借用的 AST 指针"（见 Symbol.decl_init），
//   这样 leno_vm.h 不必反过来依赖 leno_ast.h（后者已经包含本头文件）。
struct Ast;

// ============================================================================
// 寄存器式字节码操作码（定长 4 字节，Lua 5.x 风格编码）
// ============================================================================
// ⚠ 关于本仓库注释里大量出现的「栈式」——**总说明，只需在这里读一次**：
//   栈式 VM 已**全面弃用**，逻辑已并入本仓库的寄存器式实现，且**不再与栈式逐行对照**
//   （见 LenoDocsSrc/site/寄存式与栈式的差异清单.html 的归档说明）。
//   ⇒ 文中「栈式」一律只作为**历史来源依据 / 语义口径对照**保留：
//      · "对齐栈式 OP_CMPJMP_*"、"与栈式 op_arith.inc 同口径" = 这条特化/融合的**来处**
//        与取舍理由（有价值，别删 ✗）；
//      · "栈式仍错 / 两边都错" = **历史注记**（当年两侧的对比结论），
//        **不是**"还有另一份实现要保持同步"的意思 —— 需要改就改本处实现 ✓。
// 编码形态：
//   iABC  : op8 A8 B8 C8        — 三寄存器运算，A = 目标寄存器
//   iABx  : op8 A8 Bx16        — 寄存器 + 常量/全局/upvalue 索引
//   iAsBx : op8 A8 sBx16       — 寄存器 + 有符号立即数
//   iAsJ  : op8 + sJ24         — 跳转（24 位有符号偏移，以字节为单位）
//
// 寄存器文件 = CallFrame.locals：
//   R0..arity-1 = 参数，声明变量紧随，临时寄存器往后
//   不再使用 vm.stack 做表达式求值
// ============================================================================

typedef enum {
    // --- 空操作 / 杂项 ---
    OP_NOP,             // iABC  空操作

    // --- 装载 / 移动 ---
    OP_LOADK,           // iABx  R[A] = K[Bx]            常量表
    OP_LOADI,           // iAsBx R[A] = sBx              整数立即数
    OP_LOADF,           // iAsBx R[A] = (double)sBx      浮点立即数
    OP_LOADNIL,         // iABC  R[A] = null
    OP_LOADTRUE,        // iABC  R[A] = true
    OP_LOADFALSE,       // iABC  R[A] = false
    OP_MOV,             // iABC  R[A] = R[B]

    // --- 全局变量 ---
    OP_GETGLOBAL,       // iABx  R[A] = globals[Bx]
    OP_SETGLOBAL,       // iABx  globals[Bx] = R[A]
    OP_DEFGLOBAL,       // iABx  globals[Bx] = R[A]（定义）
    OP_GETGLOBALFUNC,   // iABx  R[A] = global_funcs[Bx]
    OP_DEFGLOBALFUNC,   // iABx  global_funcs[Bx] = R[A]

    // --- upvalue / 闭包 ---
    OP_GETUPVAL,        // iABx  R[A] = upvalues[Bx]
    OP_SETUPVAL,        // iABx  upvalues[Bx] = R[A]
    OP_CLOSE,           // iABx  关闭 R[A..A+Bx-1] 的 upvalue
    OP_CLOSURE,         // iABx  R[A] = closure(func_const[Bx])

    // --- 算术运算（通用） ---
    OP_ADD,             // iABC  R[A] = R[B] + R[C]
    OP_SUB,             // iABC  R[A] = R[B] - R[C]
    OP_MUL,             // iABC  R[A] = R[B] * R[C]
    OP_DIV,             // iABC  R[A] = R[B] / R[C]
    OP_MOD,             // iABC  R[A] = R[B] % R[C]
    OP_NEG,             // iABC  R[A] = -R[B]            一元取负
    OP_NOT,             // iABC  R[A] = !R[B]            逻辑取反

    // --- 算术运算 int 特化（溢出自动提升 bigint） ---
    OP_ADD_INT,         // iABC  R[A] = R[B] + R[C] (int 快速路径)
    OP_SUB_INT,         // iABC
    OP_MUL_INT,         // iABC
    OP_NEG_INT,         // iABC  R[A] = -R[B] (int 快速路径)

    // --- 算术运算 float 特化 ---
    OP_ADD_F,           // iABC  float 快速路径
    OP_SUB_F,           // iABC
    OP_MUL_F,           // iABC
    OP_DIV_F,           // iABC
    OP_NEG_F,           // iABC

    // --- 比较运算（结果为 bool） ---
    OP_EQ,              // iABC  R[A] = (R[B] == R[C])
    OP_LT,              // iABC  R[A] = (R[B] <  R[C])
    OP_GT,              // iABC  R[A] = (R[B] >  R[C])
    OP_LE,              // iABC  R[A] = (R[B] <= R[C])
    OP_GE,              // iABC  R[A] = (R[B] >= R[C])
    OP_NEQ,             // iABC  R[A] = (R[B] != R[C])

    // --- 比较 int 特化 ---
    OP_LT_INT,          // iABC
    OP_GT_INT,          // iABC
    OP_LE_INT,          // iABC
    OP_GE_INT,          // iABC
    OP_EQ_INT,          // iABC

    // --- 位运算 ---
    OP_BITAND,          // iABC  R[A] = R[B] & R[C]
    OP_BITOR,           // iABC  R[A] = R[B] | R[C]
    OP_BITXOR,          // iABC  R[A] = R[B] ^ R[C]
    OP_BITNOT,          // iABC  R[A] = ~R[B]
    OP_SHL,             // iABC  R[A] = R[B] << R[C]
    OP_SHR,             // iABC  R[A] = R[B] >> R[C]（算术右移）
    OP_USHR,            // iABC  R[A] = R[B] >>> R[C]（逻辑右移）

    // --- 类型转换 ---
    OP_CAST_FLOAT,      // iABC  R[A] = (float)R[B]
    OP_CAST_INT,        // iABC  R[A] = (int)R[B]
    OP_CAST_STRING,     // iABC  R[A] = (string)R[B]
    OP_IS_NULL,         // iABC  R[A] = (R[B] == null)

    // --- 字符串拼接 ---
    OP_STRCAT,          // iABC  R[A] = str(R[B]) .. str(R[C])

    // --- 跳转 ---
    OP_JMP,             // iAsJ  pc += sJ
    OP_JMP_IF_FALSE,    // iAsBx if !R[A] then pc += sBx
    OP_JMP_IF_TRUE,     // iAsBx if R[A] then pc += sBx
    OP_TEST,            // iABC  if !(R[B] op C) then pc++  (C=0:not, C=1:is)

    // --- 自增自减 ---
    OP_INC,             // iABC  R[A] = R[B] + 1
    OP_DEC,             // iABC  R[A] = R[B] - 1

    // --- 调用 / 返回 ---
    // OP_CALL: R[A] = callee, R[A+1..A+B-1] = 实参, B = nargs+1, C = nresults+1
    OP_CALL,            // iABC
    // OP_CALL_NATIVE: R[A] = 结果, Bx = 常量表中函数名索引, C 通过 EXTRAARG 编码（或固定）
    // 简化：CALL_NATIVE 用 iABC，A=结果寄存器，B=函数名常量索引(低8位)，C=nargs
    OP_CALL_NATIVE,     // iABC  R[A] = native(K[B>>0])(R[A+1..A+C-1])
    // OP_RETURN: 返回 R[A..A+B-2], B = nresults+1
    //   C = 专精标记（1 = codegen 已证明本函数「无 try、非构造」⇒ 跳过 is_ctor/finally
    //   两组检查；见 emit_return 与 06_call.inc 的 handler）
    OP_RETURN,          // iABC
    OP_RETURN_MULTI,    // iABC  B = 存放个数的寄存器
    OP_TAIL_CALL,       // iABC  尾调用：复用当前帧

    // --- 数组 ---
    OP_NEWARRAY,        // iABC  R[A] = new array(R[A+1..A+C-1]), C = count
    OP_ARRAY_APPEND,    // iABC  append R[A] to R[B], R[A] = new len（表达式用）
    OP_LEN,             // iABC  R[A] = len(R[B])

    // --- 字典 ---
    OP_NEWDICT,         // iABC  R[A] = new dict, C = 初始容量
    OP_DICT_SET,        // iABC  R[B][R[C]] = R[A]（仅超大字典字面量 >255 项的兜底路径发；
                        //        常规 d[k]=v 走 OP_INDEX_SET，d[k] 读走 OP_INDEX 的字典分支）

    // --- 通用索引 ---
    OP_INDEX,           // iABC  R[A] = R[B][R[C]]（数组或字典）
    // 静态类型特化索引（codegen 已确认 R[B] 是 **Array**、R[C] 为 int48）：
    // 信任静态类型，跳过 obj 判型与下标数字判型，直接取元素（少 2~3 次检查）。
    // ⚠ `_INT` / `_FLOAT` 后缀说的是**下标是 int48**，**与元素类型无关**（两个 handler
    //   逐字相同，只是历史上分了两个编号；保留编号是为了不动既有字节码）。
    //   ⑤-ai（2026-09-25）：原先 codegen 只对元素类型是 int/float 的数组发这两条，
    //   元素是 struct/string/嵌套数组时白走通用 OP_INDEX ⇒ 已放宽为"是 Array 且下标 int 即可"。
    OP_INDEX_ARRAY_INT,
    OP_INDEX_ARRAY_FLOAT,
    OP_INDEX_SET,       // iABC  R[B][R[C]] = R[A]
    OP_SLICE,           // iABC  R[A] = R[B][R[A+1]:R[A+2]]  切片

    // --- 迭代 ---
    OP_ITER_GET,        // iABC  R[A] = iterate(R[B], R[C])
    OP_ITER_GET_VALUE,  // iABC  R[A] = iterate_value(R[B], R[C])

    // --- 范围 ---
    OP_RANGE,           // iABC  R[A] = Range(R[B], R[C])

    // --- in 操作符 ---
    OP_IN,              // iABC  R[A] = (R[B] in R[C])

    // --- 异常处理 ---
    OP_TRY,             // iABx  设置 catch_ip = chunk->code + Bx
    OP_CATCH,           // iABx  清除 catch_ip，设置异常变量 R[A]
    OP_FINALLY,         // iABx  设置 finally_ip
    OP_END_TRY,         // iABC  清除 try 上下文
    OP_THROW,           // iABC  throw R[A]

    // --- 模块 ---
    OP_LOAD_NATIVE_MODULE, // iABx  加载原生模块
    OP_MODULE_CALL,     // iABC  R[A] = module.method(R[A+1..])
    OP_GET_MODULE_CONST, // iABx  R[A] = module_const[Bx]
    OP_GET_MODULE_VAR,  // iABC  R[A] = module[B].var[C]
    OP_SET_MODULE_VAR,  // iABC  module[B].var[C] = R[A]
    OP_GET_MODULE_FUNC, // iABC
    OP_DEFINE_MODULE_FUNC, // iABC
    OP_INIT_LENOMODULE, // iABx  初始化 .leno 模块

    // --- struct ---
    OP_STRUCT_DEF,      // iABx  定义结构体
    OP_STRUCT_INIT,     // iABC  R[A] = new struct(R[A+1..A+C-1])
    OP_GET_FIELD,       // iABC  R[A] = R[B].field(C)
    OP_SET_FIELD,       // iABC  R[B].field(C) = R[A]
    OP_GET_FIELD_ADDR,  // iABC  R[A] = &R[B].field(C)（cstruct）
    OP_GET_METHOD,      // iABC  R[A] = R[B].method(C)
    OP_SET_PTR_ELEM_TYPE, // iABC  R[A] 是 FFI 指针时设置 element_type = (TypeKind)B
    OP_SET_DECLARED_FACE, // iABx  R[A] 是 struct 实例时设置 declared_face = K[Bx]

    // --- enum / face / cstruct ---
    OP_ENUM_DEF,        // iABx
    OP_FACE_DEF,        // iABx
    OP_CSTRUCT_DEF,     // iABx
    OP_GET_CSTRUCT_DEF, // iABx

    // --- 类型检查 / 转换 ---
    OP_TYPE_CHECK,      // iABx  R[A] = (R[A] is type(Bx))
    OP_AS_CAST,         // iABx  R[A] = R[A] as type(Bx)

    // --- 协程 ---
    OP_AWAIT,           // iABC  R[A] = await R[B]
    OP_ASYNC_CALL,      // iABC  R[A] = async call R[B]

    // --- FFI ---
    OP_CLIB_CALL,       // iABC  R[A] = clib(R[B], R[C]...)
    OP_CFUNC_CALLBACK,  // iABx  R[A] = cfunc_callback(K[Bx])
    OP_U8_TO_F64,       // iABC  R[A] = (double)(uint8)R[B]

    // --- 泛型 / 析构 ---
    OP_PUSH_TYPE_ARGS,  // iABx  推送类型参数
    OP_DTOR_LOCAL,      // iABC  析构 R[A]..R[A+C-1]

    // --- switch ---
    OP_SWITCH_LOOKUP,   // iABx  switch 查找

    // --- for 数值循环 ---
    // OP_FOR_PREP A B C + [var_slot:u8][inclusive:u8][sBx:u16][step_slot:u8][flags:u8] = 10 字节
    //   A = 起始值槽位（flags.bit0=1 时该字段**直接是 int8 立即数**）
    //   B = 上界槽位（**始终是槽位**：本指令把"剩余迭代次数"写回该槽，见计数制快路径）
    //   C = 步长槽位（flags.bit1=1 时该字段**直接是 int8 立即数**）
    //   step_slot = 步长的**真实槽位**（立即数形式下由 PREP 在入口把立即数写进它）；
    //   var_slot  = 循环变量槽位；初始条件不满足 ⇒ ip += sBx（跳过循环体）
    // OP_FOR_LOOP A B C + [inclusive:u8][pad:u8][sBx:u16] = 8 字节（**回边零改动**）
    //   A = 循环变量槽位；B = 步长槽位（恒读槽）；C = 计数槽（= PREP 的 B）
    //   每轮：变量 += 步长；计数 > 0 ⇒ ip += sBx（负值 = 回跳）
    // ★ 立即数化只为省掉"每次进循环那 2 条 LOADI"（`for N` 4 条 → 2 条、`for 1 {}` 4 条 → 2 条）。
    //   ⚠ 代价一律放在**入口**：最初那版让 FOR_LOOP 也带 flags、每轮在回边分支取立即数 ——
    //     实测空循环 +7~8%（分布不重叠）⇒ 已改成"入口物化进槽、回边照旧读槽"。
    //   ⚠ 超出 int8（-128..127）的起止/步长照旧走槽位形式（codegen 侧判）。
    //   sBx 仍在尾随数据的第 3..4 字节（patch_sbx_at 的偏移不变）✓
    OP_FOR_PREP,
    OP_FOR_LOOP,

    // --- 扩展指令（寄存器号 > 255 或常量索引 > 65535 时使用） ---
    OP_EXTRAARG,        // iAx   24 位无符号扩展值
    OP_EXTEND,          // iABC  前缀：扩展紧随指令的 A/B/C 高 8 位

    // --- 立即数快速路径（追加在末尾，避免改动既有 opcode 编号）-------------
    // 右操作数是小整数字面量时，省掉「求右值 → LOADI → *_INT」两条指令。
    // 立即数用 C 的 8 位**有符号**表示（-128..127），覆盖 `n-1` / `i+1` 这类最常见写法。
    OP_ADD_INT_IMM,     // iABC   R[A] = R[B] + (int8_t)C
    OP_SUB_INT_IMM,     // iABC   R[A] = R[B] - (int8_t)C
    // 立即数比较（`n <= 1` 这类）：省掉「求右值 → LOADI」一条指令。
    // 与 OP_*_INT 同口径：左值为 null ⇒ 结果 false（立即数本身不会为 null）。
    OP_LT_INT_IMM,      // iABC   R[A] = R[B] <  (int8_t)C
    OP_GT_INT_IMM,      // iABC   R[A] = R[B] >  (int8_t)C
    OP_LE_INT_IMM,      // iABC   R[A] = R[B] <= (int8_t)C
    OP_GE_INT_IMM,      // iABC   R[A] = R[B] >= (int8_t)C
    // 全局函数直呼：省掉「GETGLOBALFUNC 取函数值 → CALL」两条里的取函数。
    //   A = 结果寄存器（实参在 R[A+1 .. A+B]），B = 实参个数，C = 全局函数槽位（8 位）。
    //   只支持槽位/实参数 ≤ 255 的调用点（codegen 不满足时不发这条指令，走老路径）。
    OP_CALL_GLOBAL_FUNC,

    // 「比较 + 条件跳转」融合（T10-①，对齐栈式的 OP_CMPJMP_*）：
    //   省掉一条 OP_JMP_IF_FALSE 的**派发**（条件判断在热循环里每次都要付）。
    //   编码：byte1 = A = 左操作数寄存器
    //         byte2 = B = 右操作数（寄存器号；C 的最高位为 1 时是 int8 立即数）
    //         byte3 = C = 0x80 位表示"立即数形式"，其余位保留
    //         紧随**第二个 4 字节字**：跳转偏移（16 位，存 offset + 32768，与 iAsBx 同约定）
    //   语义与 `OP_LT_INT[_IMM] + OP_JMP_IF_FALSE` 逐条等价：**比较为假则跳转**，
    //   且 int 快路径与 *_INT 系列完全一致（只排除 null，不做类型检查 —— 这是栈式口径，
    //   test_generic_face_impl 依赖它）。
    //   ⚠ codegen 只在"两侧静态类型都是 int、左操作数是普通局部变量/参数"时才发这条，
    //     与 *_INT / *_INT_IMM 的发射条件一致；不满足时仍走原来的两条指令。
    OP_CMPJMP_LT,       // (R[A] <  rhs) 为假 ⇒ 跳
    OP_CMPJMP_LE,       // (R[A] <= rhs) 为假 ⇒ 跳
    OP_CMPJMP_GT,       // (R[A] >  rhs) 为假 ⇒ 跳
    OP_CMPJMP_GE,       // (R[A] >= rhs) 为假 ⇒ 跳

    // 乘法立即数版（T10-③）：`x * 5` 原先要 `LOADI r=5 + MUL_INT`，
    // 立即数编进 C 字段后省掉那条 LOADI（与 ADD/SUB/LT/LE/GT/GE_INT_IMM 同族）。
    //   A = 结果寄存器，B = 左操作数，C = int8 立即数。
    // 语义与 OP_MUL_INT 完全一致（含 bigint 与溢出提升）。
    OP_MUL_INT_IMM,     // iABC   R[A] = R[B] * (int8_t)C

    // 浮点有序比较特化（T10-④）：两侧静态类型都是 float 时，替代通用 OP_LT/LE/GT/GE。
    //   通用版每次都要走 `value_compare_stdlib()`（一次跨 TU 的函数调用 + 类型派发），
    //   而编译器已经知道两边是 float ⇒ 直接取双精度比较。
    //   语义与通用版保持一致：任一操作数为 null ⇒ false；两边都是数值 ⇒ 按数值比；
    //   其余情况（字符串/bigint 等）**回退** value_compare_stdlib，保证不改变行为。
    OP_LT_F,            // iABC   R[A] = R[B] <  R[C]
    OP_LE_F,            // iABC   R[A] = R[B] <= R[C]
    OP_GT_F,            // iABC   R[A] = R[B] >  R[C]
    OP_GE_F,            // iABC   R[A] = R[B] >= R[C]

    // 类型已核实的全局函数直呼（T10-⑤，对齐栈式 OP_CALL_GLOBAL_FUNC_TYPED）：
    //   与 OP_CALL_GLOBAL_FUNC 编码相同（A = 结果寄存器/基址，B = 实参个数，C = 槽位），
    //   区别是 codegen **已核实每个实参的静态类型与形参声明类型一致** ⇒ 被调帧建立时
    //   可以跳过"逐参数类型转换检查"（那段每个参数要 4–6 个判断/转换），只做复制。
    //   ⚠ 只在实参/形参类型**都是具体类型且相同**（如 int→int、float→float）时才发；
    //     实参是 any / null / 类型不同（int 传进 float 形参需要转换）时仍走非 typed 版。
    OP_CALL_GLOBAL_FUNC_TYPED,

    // 静态类型特化字段读（对齐栈式 OP_GET_FIELD_FAST）：
    //   codegen 已核实 R[B] 的静态类型是 struct（**不是** cstruct）且 C 是合法字段索引
    //   ⇒ 省掉 cstruct 分流与 struct_get_field() 调用（一次跨 TU 函数调用 + 内部重复越界检查）。
    //   仍保留 tag/类型/越界三项轻检查 ⇒ 错误语义与 OP_GET_FIELD **完全一致**
    //   （「字段访问需要结构体对象」/「字段索引越界」照旧能报出来）。
    OP_GET_FIELD_FAST,  // iABC   R[A] = R[B].field(C)

    // 多字段累加融合（对齐栈式 OP_ACC_FIELDS）：
    //   `s.cx + s.cy + s.cz + s.r` 原先是 GET_FIELD×4 + ADD_F×3 = 7 条派发，合成 1 条
    //   （对象只读一次；字段索引紧随指令）。
    //   A = 结果寄存器，B = 对象寄存器，C = 字段个数（紧随 C 个字节的字段索引）。
    //   语义与「逐字段 OP_ADD_F 连加」**逐位等价**：按 double 左到右累加、结果 val_float
    //   （与 OP_ADD_F 的兜底 val_as_num_ex + val_float 同一口径）。
    //   ⚠ codegen 只在「整棵 `+` 子树都是同一对象的字段访问、且字段静态类型全是 float」时发，
    //     其它形态（含 int 字段、混入其它项）一律走原路径。
    OP_ACC_FIELDS,      // iABC + C 字节字段索引

    // struct 方法「取方法 + 调用」融合（对齐栈式 OP_INVOKE_METHOD_TYPED）。
    //   `obj.method(a, b)` 原先是 OP_GET_METHOD（查表 + 每次分配一个 ObjBoundMethod）
    //   + OP_CALL（还要判"receiver 是否已在实参首位"做去重）两条派发，合成一条。
    //   操作数：A = 基址（R[A] = receiver，实参在 R[A+1 .. A+B]），
    //           B = 实参个数（**与 OP_CALL 的 B 同口径**：含不含 receiver 由调用形态决定，
    //               VM 侧沿用 OP_CALL 那段"receiver 去重 + 形参个数佐证"的判定），C = 保留。
    //           紧随**第二个 4 字节字**：方法名常量(16) + 静态类型名常量(16)。合计 8 字节
    //           （与 OP_CMPJMP_* 一样是"指令 + 附加数据"，见 instr_bytes_at）。
    //   VM 侧仍按**运行时实际类型**分发（静态类型名常量只读掉、不参与查找）⇒ 语义与
    //   「OP_GET_METHOD + OP_CALL」等价；类型名常量保留给将来的编译期去虚拟化。
    //   ⚠ codegen 只在「接收者静态类型是 struct、该 struct 的该方法是脚本方法且非 async、
    //     实参个数 ≤ 255」时才发；其它形态（含 `t.cb()` 这种函数类型字段调用）走老路径。
    OP_INVOKE_METHOD_TYPED,  // iABC + 4 字节（name_const16, type_name_const16）

    // 立即数下标读（对齐 Lua 5.5 的 `OP_GETI`：小下标直接编在指令里）：
    //   `arr[0]` 原先是「LOADI tmp,0 + OP_INDEX_ARRAY_INT」两条派发，下标那个临时寄存器
    //   纯属为了凑一条寄存器操作数 —— 现在 C 字段就是字面量下标，一条搞定。
    //   与 OP_INDEX_ARRAY_INT/_FLOAT 是**同一份逻辑**（那两个 handler 本来就逐字相同），
    //   所以一条指令同时服务 Array[int] 与 Array[float]。
    //   ★ C 是**无符号 0..255**，与 Lua 同口径（`lcode.c:isCint()` 用 `l_castS2U` 比
    //     `MAXARG_C` = 255 ⇒ 负字面量下标两侧都不走立即数）。Leno 的负下标本就必然越界，
    //     取无符号反而把 128..255（查找表 / 定长数组）这段纳进来。
    //   ⚠ codegen 只在「数组静态类型是 Array[int]/Array[float]、下标是 [0,255] 整数字面量」
    //     时才发；变量下标、超出 255 的字面量（`arr[300]`）仍走 LOADI + 寄存器版，行为不变。
    //   ⚠ 4 字节定长（无附加数据），追加在末尾 ⇒ 既有 opcode 编号不动，旧 .lenb 仍可执行。
    OP_INDEX_ARRAY_IMM,  // iABC   R[A] = R[B][C]，C ∈ [0,255]

    // for 容器迭代的条件融合（T13）：`idx < len(容器)` + 条件跳转（可选"先自增索引"），
    //   把原先的 `OP_LEN + OP_LT + OP_JMP_IF_FALSE`（回边另有 `OP_INC + OP_JMP`）
    //   合成**一条** —— 每轮固定开销由 6 条降到 2 条。
    //   A = 索引寄存器，B = 容器寄存器；
    //   C 只当标志：bit6 = 真则跳（回边用），bit5 = 先自增索引再测试（回边用）；
    //   紧随 4 字节字的**低 16 位** = 跳转偏移（offset + 32768，与 CMPJMP 同约定）⇒ 共 8 字节。
    //   ★ 关键：长度仍在**每次测试时**读取（与 OP_LEN 逐支同口径，非容器 ⇒ 0）⇒
    //     `for a to x { a.add(..) }` 这种"迭代中增删容器"的语义**一字不变**
    //     （实测：2 元素起跑、每轮追加一个，长度每轮重算 ⇒ 6 轮结束、最终 len=6；
    //      把长度提到循环外会静默变成 2 轮 —— 那才是语义改动，不做）。
    //   追加在末尾 ⇒ 既有 opcode 编号不动，旧 .lenb 仍可执行。
    OP_CMPJMP_ITER,

    // 位运算 / 移位的**常量化**形式（T14）：`inp & 7`、`inp >> 8` 原先要
    //   `LOADI r,K + OP_BITAND/…`（两条，且**每轮重装同一个常量**），
    //   常量编进 C 字段后省掉那条 LOADI（实测位运算基准每轮 10 条 → 6 条）。
    //   编码：A = 结果寄存器，B = 左操作数寄存器，C = 常量索引
    //        （C 为 0 或 > 255 时紧随一条 EXTRAARG 携带 24 位索引，与 OP_CALL_NATIVE 同惯例）。
    //   语义与对应的寄存器版**逐字同体**（唯一差异：右操作数取 `constants[C]` 而非 `R[C]`）
    //   ⇒ 左值是 bigint / null / 任何类型时行为完全一致（handler 由同一个宏实例化，
    //     见 04_compare_bit_cast.inc 的 BITAND_BODY 等）。
    //   为什么走常量表而不是 int8 立即数：`x & 0xFFFF`、`x & 1135` 这类超 8 位常量同样常见
    //   （本例的 1125/1135 就在 int8 之外），常量表没有幅度限制。
    //   追加在末尾 ⇒ 既有 opcode 编号不动，旧 .lenb 仍可执行。
    OP_BITAND_K,
    OP_BITOR_K,
    OP_BITXOR_K,
    OP_SHL_K,
    OP_SHR_K,
    OP_USHR_K,

    // 静态类型特化索引写（对齐读路径的 OP_INDEX_ARRAY_INT）：
    //   codegen 已核实 R[B] 的静态类型是 Array[int]、R[C] 是 int48 ⇒ 跳过 obj 判型
    //   与下标数字判型，且下标**直接 val_as_int 解码**。
    //   通用 OP_INDEX_SET 的下标是 `val_is_num(idx) ? (int)value_to_double(idx) : -1`，
    //   对 int48 来说是「int→double→int」两次浮点往返（读路径的特化版早就省掉了，
    //   写路径一直漏着）——这是本指令要消掉的那部分。
    //   越界检查与 GC 写屏障与通用版**逐条一致**（越界同样报「数组索引越界: …」）。
    //   ⚠ 发射条件与读路径同源（codegen_stmt.c 的 index_set_op_for）：接收者静态类型是
    //     **Array**（元素类型不限）+ 下标静态类型 int；字典 / 推断不出类型 ⇒ 仍走通用
    //     OP_INDEX_SET，行为不变。`_INT` 后缀同样指"下标是 int"。
    //   追加在末尾 ⇒ 既有 opcode 编号不动，旧 .lenb 仍可执行。
    OP_INDEX_SET_ARRAY_INT,  // iABC  R[B][R[C]] = R[A]（Array 特化，下标 int）

    // 泛型实参的**递归类型规格**版类型判定 / 转换。
    //   背景：紧凑版 OP_TYPE_CHECK / OP_AS_CAST 只带得动**一个** TypeKind（那一个字节是
    //   "元素类型"），于是 Dict[K,V] 的 K/V 没通道、Array[Array[int]] 只能看一层、
    //   Array[Rect] 丢掉 struct 名字 —— 栈式时代就有这个盲区，移植时照抄了下来。
    //   这两条把完整类型树写进指令尾随字节，判定递归到底：
    //     [4 字节头] A = 寄存器，B/C 保留（0）  +  紧随 **类型规格**（长度由 type_spec_size 算）
    //   类型规格（前缀、自定界，不需要长度前缀）：
    //     spec := kind(1)
    //             [TYPE_STRUCT|TYPE_FACE|TYPE_ENUM]  name_const(2, 大端；chunk->constants 下标)
    //             [TYPE_ARRAY]       spec(元素)
    //             [TYPE_DICT]        spec(键) spec(值)
    //             [TYPE_PTR_GENERIC] spec(元素)
    //             [TYPE_FUNCTION]    param_count(1) + spec(形参)* + spec(返回)   ★ v3.2.43
    //                               param_count == 255 ⇒ 不校验形参（裸 `func`），后面只跟返回类型
    //     其余 kind 无附加字节；发射端把 TYPE_UNKNOWN / TYPE_INFER 归一为 TYPE_ANY（无约束）。
    //   ⚠ 函数签名的判据（vm.c 的 fn_params_match）：只比**形参个数 + 标量形参类型**；
    //     复合 / struct / face / enum 在运行期只有 kind、没有名字与元素类型 ⇒ 不判（宁漏勿误报）；
    //     返回类型不比（`func():int` 可以当 `func():void` 用，与静态侧一致）。
    //   判定口径（vm.c 的 value_matches_kind + type_spec_match，**唯一来源**）：
    //     · 叶子（int/float/string/bool/null/…）与容器（array/dict/struct/face/enum/…）比类型；
    //     · Array 的**每个元素**、Dict 的**每个键与值**递归过子规格；
    //     · Ptr[T] 只校验顶层（FFI 指针里没有"元素值"可递归；`as` 会把叶子元素类型回填）；
    //     · 嵌套深度上限 TYPE_SPEC_MAX_DEPTH（防自引用容器无限递归）⇒ 超限 fail-closed。
    //   ⚠ codegen 只在「泛型实参**带约束**」或「目标类型是**函数**」时才发这两条
    //     （见 codegen_expr.c 的 type_needs_spec）：
    //     `Array[int]` / `Dict[string,string]` / `Array[Array[int]]` / `Array[Rect]` / `Ptr[u8]` /
    //     `func(int):void`（含裸 `func`，用 param_count=255 表达"任意签名"）…
    //     裸 `Array` / `Dict` / `Ptr` / 带名字的 struct·face·enum 顶层仍走紧凑版 ——
    //     热路径（`case is Rect` 等）与旧版**逐字节一致**，零额外开销。
    //   追加在末尾 ⇒ 既有 opcode 编号不动。
    OP_TYPE_CHECK_SPEC,  // iABC + 类型规格  R[A] = (R[A] is <spec>)
    OP_AS_CAST_SPEC,     // iABC + 类型规格  R[A] = R[A] as <spec>（不匹配 → null）

    // ★ 2026-10-03：字典**静态类型特化**的索引读/写（对齐数组的 OP_INDEX_ARRAY_INT /
    //   OP_INDEX_SET_ARRAY_INT）。codegen 已核实"接收者静态是 Dict + 下标静态是 int"
    //   ⇒ 省掉 `val_is_obj` + `OBJ_ARRAY`/`OBJ_DICT` 判型与 `val_is_int` 检查。
    //   动机（与 Lua 5.5 对拍实测）：`d[i] = v` 原先落在通用 OP_INDEX_SET 的**第 3 个类型分支**
    //   （要先判掉 array、string 才轮到 dict），而 Lua 有专门的 OP_SETI ⇒ 重写已存在键慢 1.23x。
    //   追加在末尾 ⇒ 既有 opcode 编号全部不变，但**仍必须 bump 版本**（见 leno_serialize.h）✓
    OP_INDEX_DICT_INT,      // iABC  R[A] = R[B][R[C]]（Dict 特化，下标 int）
    OP_INDEX_SET_DICT_INT,  // iABC  R[B][R[C]] = R[A]（Dict 特化，下标 int）

    // ★ 2026-10-03：数组下标**写**的立即数版本（补齐读路径 OP_INDEX_ARRAY_IMM 的那一半）。
    //   动机：读侧 `arr[0]` 早已是「一条指令」（下标编在 C 字段里 ✓），而写侧 `arr[0] = v`
    //   仍要「`OP_LOADI` 装下标 + `OP_INDEX_SET_ARRAY_INT`」两条 —— 下标是编译期字面量时
    //   那条 LOADI 是**纯浪费的一次派发**，正好落在文档里唯一测得出来的档位
    //   （"整条指令削减 0.9~2.9ns 测得出来；抠 uop 测得出来才怪"，见 ⑤-c 的分辨率表）。
    //   口径完全对齐读侧：下标取 **[0,255] 无符号**（C 是 8 位；负字面量必然越界 ⇒ 两侧都不走
    //   立即数路径），越界检查/写屏障/报错文案与寄存器版 OP_INDEX_SET_ARRAY_INT 逐条一致。
    //   语料实测：常量下标写入 **151 处**（chacha20 三兄弟 27 处都在热循环里）。
    //   追加在末尾 ⇒ 既有 opcode 编号全部不变，但**仍必须 bump 版本**（见 leno_serialize.h）✓
    OP_INDEX_SET_ARRAY_IMM,  // iABC  R[B][C] = R[A]（Array 特化，下标 C ∈ [0,255]）

    // 等值比较 + 条件跳转融合（T31，对齐既有的 OP_CMPJMP_LT/LE/GT/GE）：
    //   动机（2026-10-03 dump 实证的不对称）：`if i < 500` 是 `LOADI + OP_CMPJMP_LT` **2 条**，
    //   而 `if i == 500` 是 `LOADI + 通用 OP_EQ + JMP_IF_FALSE` **3 条** ✗ ——
    //   CMPJMP 族和"立即数内联进 C"的编码早就有了，**唯独 `==`/`!=` 没进这个族**。
    //   语料实测（只编译不运行，examples 体积前 10）：`OP_EQ` 共 **327 处**，
    //   其中解释器/状态机那类（minilang 145、win_reg_enum 47~50）正是热循环里全是比较的程序 ✓
    //   `!=` **不需要新 opcode**：C 的 bit6 是极性位（真则跳/假则跳），翻转即可 ✓
    //   安全性：codegen 只在**两侧静态类型都是 int** 时才发（try_emit_cmpjmp 的 cached_type 判据）
    //   ⇒ 静态 int 不可能是 null ⇒ 与既有 LT/LE/GT/GE"只排除 null、不做类型检查"的口径一致 ✓
    //   （对 `==` 这条尤其要紧：通用 OP_EQ 的 `null == null` 为真，而本指令左值为 null 时为假，
    //     所以"两侧都是 int"这个前提不能松 ✗）
    //   ⚠ 本条是**末尾追加** ⇒ 不在 `OP_CMPJMP_LT..OP_CMPJMP_GE` 的编号区间里 ✗
    //     ⇒ codegen_emit.c 的 `instr_bytes_at` / `patch_common` 必须**单独**加它，
    //       否则按 4 字节算、跳距写错（本文档反复警告过的那类坑）。
    //   ⚠ 既有 opcode 编号全部不变，但**仍必须 bump 版本**（见 leno_serialize.h）✓
    OP_CMPJMP_EQ,       // (R[A] == rhs) 按 C 的极性位决定是否跳；8 字节，第二个字带 16 位偏移

    // 自追加链的原地追加（T33）：R[A] = R[A] + R[B]，**允许原地修改** R[A] 指向的字符串。
    //   由编译器在"该槽位的全部使用都是 `s = s + e` 形式、没有任何别名/读取"时生成
    //   （见 codegen 的 str-append 特化）。目的：把 `s = s + e` 的 O(n²) 摊平成 O(n)。
    //   运行时仍有两道闸：只有 `capacity > len + 1` 的串（即 str_append_copy 预留过容量的）
    //   才会被原地追加，其余一律回退 string_add ⇒ **编译期判断失误只会变慢，不会出错** ✓
    //   ⚠ 末尾追加 ⇒ 既有 opcode 编号不变；但仍必须 bump 序列化版本（见 leno_serialize.h）。
    OP_STR_APPEND,      // iABC   R[A] = R[A] + R[B]（字符串自追加，可原地）

    // ★ 2026-10-24：把 R[A] 指向的对象标成**只读**（const 深保护的运行期那一半）。
    //   codegen 只在 `const` 声明、且初值是容器/struct 实例时代码后置发一条
    //   （数组/字典字面量、`new S()`、函数返回的容器…）。
    //   标了之后所有 mutator 都拒绝改它 —— 包括"把 const 传给函数、函数里改"这条
    //   编译期看不见的别名路径 ✗（round8 N14 的核心）。
    //   为什么用指令而不是内置函数：不想让用户看到一个可调用的 `_lock_ref`；
    //   末尾追加 ⇒ 既有 opcode 编号不动，但仍按惯例 bump 序列化版本（见 leno_serialize.h）。
    OP_LOCK_REF,        // iA     R[A] 指向的对象 = 只读

    // ★ 2026-10-30：`break`/`continue` 跨出 try-finally 的续跳（末尾追加 ⇒ 既有编号不变，
    //   但仍按惯例 bump 序列化版本，见 leno_serialize.h）。
    //   iABx：A = 还要执行几层 finally；Bx = 续跳目标（**原始** 16 位偏移，相对本指令起点，
    //   不做 +32768 偏置，与 OP_TRY/OP_FINALLY 的 Bx 约定一致）。
    //   语义：记录 (target, layers) ⇒ 若本层有 finally 则跳进去，每层 finally 结束时递减，
    //   减到 0 续跳到 target（见 09_exception.inc / codegen_stmt.c 的 AST_BREAK 说明）。
    OP_FIN_GOTO,

    // ★ 2026-11-01：`maths.*` 纯数值函数的**编译期内联**（末尾追加 ⇒ 既有编号不变，
    //   按惯例 bump 序列化版本，见 leno_serialize.h）。
    //   iABC：A = 目标寄存器；B = 实参起始寄存器（连续存放）；C = MATHF_* 子操作码。
    //   为什么需要：`maths.clamp(...)` 走的是"取模块对象 → 常量装方法名 → OP_INDEX 查表 →
    //   native 调用"四步，实测比手写内联贵 2~4 ns（tools/bench_maths_native.leno）。
    //   下面这批函数**无副作用、不分配、不抛异常** ⇒ 编译期直接发一条指令是安全的，
    //   运行期开销降到一次分派 ✓（表达式一律只求值一次，不存在重复求值的坑）。
    OP_MATH_FAST,

    // ========================================================================
    // ★★ 新增 opcode 的**必做清单**（2026-11-01，加 OP_MATH_FAST 时踩过全流程）
    // ------------------------------------------------------------------------
    // 少做任何一步都会出问题，其中第 ⑤ 步的**症状最坑**：进程静默 `exit(-1)`、
    // 一行输出都没有（校验器在运行前就把 chunk 判死，而且不打印原因）。
    //
    //   ① 在这里**末尾追加**（不要插到中间 / 不要改既有编号）：
    //        · 追加后 `OP_OPCODE_COUNT` 自然 +1，序列化版本必须 bump（见第 ⑥ 步）
    //   ② VM 跳转表：`src/vm/vminc/run/01_prologue.inc` 的 jump_table
    //        加 `[OP_你的指令] = &&LABEL(OP_你的指令),`
    //      漏了会编译报 `label defined but not used`（computed-goto 版本）；
    //      switch 分发版本由 `LABEL(op)` 宏展开成 `case op:`，不用额外写。
    //   ③ VM 实现：在 `src/vm/vminc/run/` 下的对应 .inc 里写
    //      `LABEL(OP_你的指令): { … DISPATCH(); }`
    //        ⚠ 读取顺序：DISPATCH 已 ADVANCE 过 opcode 字节，`READ_A/READ_B/READ_C`
    //          直接读后 3 字节；指令固定 4 字节（除非像 OP_CMPJMP_* 那样自带偏移字，
    //          此时必须同步 `codegen_emit.c` 的 `instr_bytes_at`，否则跳距全错 ✗）
    //   ④ 反汇编名表：`src/debug.c` 的 `opCodeNames[]` 加名字（有长度断言钉住，
    //      少一项会在编译期报错，这一步不会静默漏）
    //   ⑤ **字节码校验器**：`src/bytecode_verify.c` 的 `switch (op)` 加 case
    //        · 漏了 ⇒ 校验失败 ⇒ 进程静默 `exit(-1)`、无输出（最难查的那次就是它）
    //        · 注意 C 字段若**不是寄存器号**（比如本例的子操作码），不能并进
    //          `REG_CHK(a); REG_CHK(b); REG_CHK(cc);` 那一组，要单独写边界检查
    //   ⑥ 版本号：`src/include/leno_serialize.h` 同时 bump
    //        `LENO_BIN_VERSION` 与 `LENO_MODCACHE_VERSION`（旧字节码含新 opcode ⇒
    //        旧构建加载后跳转会发散，必须整体失效）
    //   ⑦ **重跑 `build_vm.bat`**：`leno_vm_gui.exe` / `leno_vm.exe` 是独立二进制，
    //        build.bat 只产 leno.exe。宿主与编译器版本不一致时，打包类断言
    //        （`test_cli_script_args` / `test_no_console_capture`）会因为"旧宿主
    //        读不了新 .lenb"而失败 ✗
    //   ⑧ 回归：`assert\run_tests.leno` 全绿（535+）+ 一个真实模块的 `--check`
    // ========================================================================

    // ★ 2026-11-02：跨模块 `extend`（见 LenoDocsSrc/site/struct_extend_设计草案.html 第 12 节）
    //   OP_STRUCT_EXTEND：给**已存在**的 struct 追加方法（扩展模块初始化时执行一次）
    //     iABx：Bx = 类型名常量索引；后跟 u8 方法数，再每项 [u16 方法名常量, u16 函数常量]
    //   ⚠ 不需要"按名字取方法"的新指令：现有 `OP_GET_METHOD` 本来就是
    //     `struct_method_lookup(def, name)` **按名字线性查**方法表（12_fields_object.inc:276）
    //     ⇒ 追加进去的方法照常能调到，只要追加后 **bump struct_def_generation()**
    //        （否则方法调用的内联缓存会命中旧结果 ✗）
    OP_STRUCT_EXTEND,

    // ★ 2026-11-03：`R[A] = (R[B] 是数值)`（int / float / bigint）
    //   为什么需要它：switch 的**区间 case**（`case 1 to 3`）生成的是 `tmp < lo` /
    //   `tmp > hi` 两条比较，而 Leno 的 `<` 对"string 比 int"是**运行期错误**。
    //   `switch any` 里混用区间 case 和 `case is string` 时，实测直接崩在比较指令上
    //   （`操作数类型不可比较`）。区间前加一条 IS_NUM 守卫就能"不是数值 ⇒ 跳过本 case"，
    //   语义上正好符合"区间只对数值有意义"。
    //   ⚠ 追加在**枚举末尾**（名字表同步），不动既有 opcode 的数值。
    OP_IS_NUM,          // iABC  R[A] = is_num(R[B])

    // ★ 2026-11-10（P3 前半）：**字段索引 > 255** 的宽索引变体（**追加在枚举末尾** ⇒ 既有
    //   opcode 的数值一个都不动，仍按惯例 bump 序列化版本，见 leno_serialize.h）。
    //   为什么需要：字段索引一直挤在 iABC 的 C 字段（8 位）里 ⇒ 单个 struct 上限 256 个字段，
    //   Aria 的 `Player` 涨到 260 个字段时只能拆类型（评估报告 P3 / §3.4「宽索引」）。
    //   编码：A = 目标寄存器，B = 对象寄存器，C = 0，**紧随一条 OP_EXTRAARG** 携带 24 位字段索引
    //         （与 OP_CALL_NATIVE 的宽常量索引同一惯例：VM 侧 `READ_CONST_IDX(0)` 读走它）。
    //   ⚠ codegen **只在字段索引 > 255 时**才发这几条；≤255 仍发老的 4 字节指令
    //     ⇒ 既有字节码逐位不变，只有真的超限的 struct 才会看到新指令。
    OP_GET_FIELD_W,      // iABC + EXTRAARG   R[A] = R[B].field(idx24)
    OP_SET_FIELD_W,      // iABC + EXTRAARG   R[B].field(idx24) = R[A]
    OP_GET_FIELD_FAST_W, // iABC + EXTRAARG   R[A] = R[B].field(idx24)（codegen 已核实是 struct）
    OP_GET_FIELD_ADDR_W, // iABC + EXTRAARG   R[A] = &R[B].field(idx24)（cstruct）

    // ★ 2026-11-11（P0）：cstruct **数组**的「索引 + 字段」融合读写（**追加在枚举末尾**）。
    //   为什么需要：`a[i].x` 原先 = `a[i]`（OP_INDEX，每次 **gc_alloc 一个视图对象**）
    //   + `["x"]`（OP_INDEX_SET / OP_INDEX 的字符串下标分支，每次再做一次字段名比较）。
    //   实测 20 万顶点 × 4 字段：融合前 **52 ms**，手写 ffi.write_float 只要 **9 ms**
    //   ⇒ 「用连续 cstruct 数组代替手工偏移」反而是 5.8 倍的反向优化。
    //   编码：A = 值寄存器（读=结果 / 写=被写的值），B = cstruct 数组寄存器，
    //         C = 下标寄存器（int），**紧随一条 OP_EXTRAARG** 携带 24 位字段索引
    //         （与 OP_GET_FIELD_W 同一惯例：VM 侧 READ_CONST_IDX(0) 读走它）。
    //   ⚠ codegen 只在「接收者静态类型是 cstruct + 下标是数字 + 字段索引编译期已知」时发射；
    //     其它形态（动态下标、字段名运行期才知道）仍走老的 OP_INDEX + OP_INDEX_SET，行为不变。
    //     运行时 B 不是 OBJ_CSTRUCT_ARRAY 时（静态推断只知 TYPE_CSTRUCT，实例也可能是单对象
    //     或 Ptr[T]）**逐条回退**到老语义与老文案，不比现状更差。
    OP_CSTRUCT_ARR_GETF, // iABC + EXTRAARG   R[A] = R[B][R[C]].field(idx24)
    OP_CSTRUCT_ARR_SETF, // iABC + EXTRAARG   R[B][R[C]].field(idx24) = R[A]

    // ★ 2026-11-11（Ptr 设计复查）：`Ptr[T]` 的**完整类型规格**标注（末尾追加）。
    //   为什么需要：`ObjFFIPointer.element_type` 只有一个 TypeKind（一层）⇒ `Ptr[Ptr[u8]]`
    //   运行期只知道"指向某个指针"，第二层是 u8 这件事丢了。于是 `pp[0]` 读出来的对象
    //   是"无元素 Ptr" ⇒ 必须靠 codegen 在**每一个值落点**补标注，漏一处就静默不可用。
    //   本条指令把整棵类型树写进尾随字节（复用 OP_TYPE_CHECK_SPEC 的**同一套规格格式**
    //   与 `type_spec_size`）⇒ 对象自带完整元素类型，`pp[0]` 读出来就自带下一层，
    //   **不再依赖"落点穷举"**。
    //   编码：iABC 头（A = 目标寄存器，B/C 保留 0）+ 自定界类型规格（描述"元素类型"）。
    //   ⚠ 只在**元素是复合类型**（Ptr/Array/Dict）时才发；标量元素仍走紧凑的
    //     OP_SET_PTR_ELEM_TYPE（既有字节码逐位不变）。
    OP_SET_PTR_SPEC,     // iABC + 类型规格   R[A] 是 FFI 指针时设元素类型规格

    // ★ 2026-11-11（Ptr[cstruct] 支持）：把元素类型是 **cstruct** 的指针标上定义。
    //   为什么单独一条而不是走 OP_SET_PTR_SPEC：规格里的 struct 名字是 **chunk 常量索引**，
    //   而 `ffi.read_at` 在 ffi 层执行、**没有 chunk 上下文** ⇒ 必须在 VM 侧（有 chunk +
    //   常量表）就把 `ObjCStructDef*` 解析好存进指针对象，read_at 才能按元素大小造视图。
    //   编码：iABx（A = 目标寄存器，Bx = 类型名字符串的常量索引）。
    //   语义：R[A] 若是 FFI 指针 ⇒ element_type = TYPE_CSTRUCT、elem_cdef = 解析结果。
    OP_SET_PTR_CDEF,     // iABx   R[A].elem_cdef = cstruct_def_find(K[Bx])

    // ★ 2026-11-12（Ptr[Ptr[cstruct]]）：`Ptr[Ptr[V3]]` 的**内层** cstruct 定义标注。
    //   语义：R[A] 是 FFI 指针 ⇒ element_type = TYPE_PTR_GENERIC、inner_cdef = 定义。
    //   之后 `ffi.read_at(pp, 0)` 读出来的新指针直接带上 elem_cdef ⇒
    //   `var x = pp[0]; x[0].字段` 不用显式标注也能用。
    //   编码：iABx（A = 目标寄存器，Bx = 类型名字符串的常量索引）。
    OP_SET_PTR_INNER_CDEF, // iABx  R[A].inner_cdef = cstruct_def_find(K[Bx])

    // ★ 2026-11-12（Ptr 下标特化）：`Ptr[f32]` 的 `p[i]` / `p[i] = v`。
    //   与 OP_INDEX / OP_INDEX_SET 的 FFI 分支语义**完全一致**，只是把三件事编掉了：
    //     ① obj 判型（编译期已知是 FFI 指针）② 下标判型（已知 int）
    //     ③ element_type → 元素宽度 switch（已知 4 字节）
    //   编码 iABC：读 A = 目标、B = 指针、C = 下标；写 A = 值、B = 指针、C = 下标。
    //   ⚠ 快路径的任何前置条件不满足（null / 已释放 / 越界 / 值不是数值）⇒ 一律落回
    //     通用实现，报错文案与判定口径仍只有那一份（不复制语义）。
    OP_INDEX_PTR_F32,
    OP_INDEX_SET_PTR_F32,
    // 同族的 i32 / u8 版本（元素宽度 4 / 1）。用途：
    //   · i32 —— C 侧 int 数组（配置表、索引表、计数器）
    //   · u8  —— 逐字节打包 / 像素操作（LenoSDL3 的 PixelBuffer 就是这条路径）
    //   编码与 f32 版逐位一致（iABC：A = 目标/值，B = 指针，C = 下标）。
    OP_INDEX_PTR_I32,
    OP_INDEX_SET_PTR_I32,
    OP_INDEX_PTR_U8,
    OP_INDEX_SET_PTR_U8,

    // ★ 2026-11-15：`thread_local var` 的声明（**追加在枚举末尾** ⇒ 既有 opcode 编号不动，
    //   仍按惯例 bump 序列化版本，见 leno_serialize.h）。
    //   编码 iABx：A = 初值寄存器，Bx = 模块全局槽号。
    //   语义（模块顶层、主线程执行一次）：
    //     ① 在 module->tls_slots[Bx] 登记"这个槽是 thread_local"，按 R[A] 的**运行期种类**
    //        得出别的线程的默认值怎么建（int/float/bool/string 直接复制；Array/Dict 让每个
    //        线程各自新建**空容器**；null 就是 null）；
    //     ② 给这个槽分配一个**进程内唯一**的 TLS 槽位号（VM.tls_slots 的下标）；
    //     ③ 把 R[A] 写进**当前线程**的槽（主线程的初值就是声明处算出来的值）。
    //   为什么用指令而不是"编译器直接记在模块上"：模块可能来自 .lenb 反序列化（没有 AST），
    //   而模块顶层一定会执行 ⇒ 用一条指令登记，编译路径与反序列化路径**天然一致** ✓
    OP_TLS_DECL,        // iABx   thread_local var 声明：登记槽位 + 写入本线程初值

    OP_OPCODE_COUNT,    // 用于跳转表大小
} OpCode;

// ★ 2026-11-13：opcode 条数的**编译期**上限。
//   opcode 是单字节编码（`uint8_t op = chunk->code[pos]`，见 codegen_emit.c），
//   一旦超过 256，第 257 条起会**静默截断**（变成 OP_NOP，或被别的 handler 当成
//   完全不同的指令执行）—— 那种错误在产品里极难查，所以必须在**编译期**拦住。
//   超限时下面的数组长度变负 ⇒ 编译器直接报错，且错误信息里会出现这个醒目的名字。
//   ⚠ 用 typedef 而不是 C11 的 `_Static_assert`：本仓编译标准是 `-std=c99`。
typedef char leno_opcode_count_exceeded_the_1_byte_limit_256
    [(OP_OPCODE_COUNT <= 256) ? 1 : -1];

// ============================================================================
// OP_MATH_FAST 的子操作码（存在指令的 C 字段）
// ----------------------------------------------------------------------------
// 语义与 maths 模块里的同名函数**严格一致**（返回类型也一样）：
//   · 结果是 float 的：abs / clamp / min / max / lerp / smoothstep / saturate / fract
//   · 结果是 int 的：roundi / clampi / mini / maxi / mod
// 实参个数：abs/smoothstep/saturate/roundi/fract 是 1 个；clamp/lerp/min/max/clampi/
//   mini/maxi/mod 是 2 或 3 个，全部从 R[B] 起连续取。
// ⚠ 这里只收"纯数值、平凡参数、无默认值"的函数；`ease_*`（分支多、收益小）与
//   `remap/inverse_lerp`（5 参）暂时留在 native 路径上。
// ============================================================================
typedef enum {
    MATHF_ABS = 0,      // 1 参 → float
    MATHF_CLAMP,        // 3 参 → float
    MATHF_MIN,          // 2 参 → float
    MATHF_MAX,          // 2 参 → float
    MATHF_LERP,         // 3 参 → float
    MATHF_SMOOTHSTEP,   // 1 参 → float
    MATHF_SATURATE,     // 1 参 → float
    MATHF_FRACT,        // 1 参 → float
    MATHF_ROUNDI,       // 1 参 → int
    MATHF_CLAMPI,       // 3 参 → int
    MATHF_MINI,         // 2 参 → int
    MATHF_MAXI,         // 2 参 → int
    MATHF_MOD,          // 2 参 → int（正取模）
    MATHF_ABSI,         // 1 参 → int（int 版绝对值，2026-11-01 补）
    MATHF_COUNT
} MathFastOp;

// ============================================================================
// 寄存器式 4 字节指令编码/解码宏
// ============================================================================
// 指令布局（大端，与旧 emit 一致）：
//   字节0: opcode (8 位)
//   字节1: A (8 位)
//   字节2-3: B/C 或 Bx 或 sBx 或 sJ
//
// iABC :  op8 A8 B8 C8        B = byte2, C = byte3
// iABx :  op8 A8 Bx16         Bx = (byte2<<8)|byte3
// iAsBx:  op8 A8 sBx16        sBx = Bx - 32768 (偏移使 0 = -32768)
// iAsJ :  op8 + sJ24          sJ = (byte1<<16)|(byte2<<8)|byte3, 符号扩展
// iAx  :  op8 + Ax24          Ax = (byte1<<16)|(byte2<<8)|byte3

// 前向声明：reg_encode_* 内联函数在 Chunk 完整定义之前就需要 Chunk* 与 chunk_write
typedef struct Chunk Chunk;
void chunk_write(Chunk* chunk, uint8_t byte, int line);

// 寄存器号超过 8 位上限（编码会静默截断 ⇒ 读到别的槽位）
//   ⚠ T34 起这是**编译硬错误**（原先只在 stderr 告警、随后照样写截断字节码 ✗ ⇒ 产物错却编译通过）。
//   定义在 codegen_emit.c（那边能拿到 error_add）；判据与立项见 LenoDocsSrc/site/待办与路线图.html 的「寄存器号 8 位上限」一节
void codegen_reg_overflow_error(OpCode op, int a, int b, int c, int line);

// 编码：把 4 字节写入 chunk（大端）
//   ⚠ A/B/C 都是 8 位：任何寄存器号 ≥ 256 都会被 &0xFF 静默截断成别的槽位号
//   ——"读出来是 null / 写坏了别人"这类怪现象的真凶。这里加一道编译期告警，
//   免得再靠猜（函数寄存器高水位 = func->local_count，超过 256 就已经不可寻址）。
static inline void reg_encode_iABC(Chunk* chunk, OpCode op, int a, int b, int c, int line) {
    if (a > 255 || b > 255 || c > 255) {
        codegen_reg_overflow_error(op, a, b, c, line);
    }
    chunk_write(chunk, (uint8_t)op, line);
    chunk_write(chunk, (uint8_t)(a & 0xFF), line);
    chunk_write(chunk, (uint8_t)(b & 0xFF), line);
    chunk_write(chunk, (uint8_t)(c & 0xFF), line);
}

static inline void reg_encode_iABx(Chunk* chunk, OpCode op, int a, int bx, int line) {
    if (a > 255) {
        codegen_reg_overflow_error(op, a, bx, -1, line);
    }
    chunk_write(chunk, (uint8_t)op, line);
    chunk_write(chunk, (uint8_t)(a & 0xFF), line);
    chunk_write(chunk, (uint8_t)((bx >> 8) & 0xFF), line);
    chunk_write(chunk, (uint8_t)(bx & 0xFF), line);
}

static inline void reg_encode_iAsBx(Chunk* chunk, OpCode op, int a, int sbx, int line) {
    int bx = sbx + 32768;  // 偏移使 0 表示 -32768
    reg_encode_iABx(chunk, op, a, bx, line);
}

static inline void reg_encode_iAsJ(Chunk* chunk, OpCode op, int sj, int line) {
    uint32_t j = (uint32_t)(sj & 0xFFFFFF);  // 24 位
    chunk_write(chunk, (uint8_t)op, line);
    chunk_write(chunk, (uint8_t)((j >> 16) & 0xFF), line);
    chunk_write(chunk, (uint8_t)((j >> 8) & 0xFF), line);
    chunk_write(chunk, (uint8_t)(j & 0xFF), line);
}

static inline void reg_encode_iAx(Chunk* chunk, OpCode op, int ax, int line) {
    uint32_t v = (uint32_t)(ax & 0xFFFFFF);
    chunk_write(chunk, (uint8_t)op, line);
    chunk_write(chunk, (uint8_t)((v >> 16) & 0xFF), line);
    chunk_write(chunk, (uint8_t)((v >> 8) & 0xFF), line);
    chunk_write(chunk, (uint8_t)(v & 0xFF), line);
}

// 解码宏（VM 侧使用）
#define REG_A(byte1)            (byte1)
#define REG_B(byte2)            (byte2)
#define REG_C(byte3)            (byte3)
#define REG_Bx(byte2, byte3)    (((int)(byte2) << 8) | (int)(byte3))
#define REG_sBx(byte2, byte3)   (REG_Bx(byte2, byte3) - 32768)
static inline int REG_sJ(int byte1, int byte2, int byte3) {
    uint32_t raw = ((uint32_t)(byte1 & 0xFF) << 16) | ((uint32_t)(byte2 & 0xFF) << 8) | (uint32_t)(byte3 & 0xFF);
    if (raw & 0x800000) return (int)(raw | 0xFF000000);  // 符号扩展
    return (int)raw;
}
#define REG_Ax(byte1, byte2, byte3) (((int)(byte1) << 16) | ((int)(byte2) << 8) | (int)(byte3))

// ============================================================================
// 字节码块
// ============================================================================

// OP_SWITCH_LOOKUP 的查找逻辑（定义在 vm.c）—— **语义唯一来源**，
// 所有调用方共用（见 vm.c 的说明与文档 §8.61）。
// 在 case 值数组（Value，必须是 OBJ_ARRAY）里二分查找 switch_val；
// 返回匹配下标，-1 = 未匹配（走 default）。case_count <= 0 或非数组 → -1。
int switch_lookup_index(Value switch_val, Value arr_val, int case_count);

// OP_STRING_ADD 的语义唯一来源（定义在 vm.c）—— 所有调用方共用（§8.64）。
// 字符串拼接：两侧都是 ObjString 时走 str_concat（正确处理内嵌 NUL），
// 否则两侧各自转字符串再拼。纯 Value→Value，不依赖 VM 状态、不报错。
Value string_add(Value a, Value b);

// OP_TYPE_CHECK 的类型判定（定义在 vm.c）—— **语义唯一来源**（§8.65）。
//   expected_type: 期望类型（TypeKind）
//   elem_type    : 元素类型字节（TYPE_ANY = 不检查元素；仅数组用）
//   name_val     : TYPE_STRUCT / TYPE_FACE / TYPE_ENUM 的名字字符串常量（其余类型忽略）
// 返回 1 = 匹配。纯判定：不分配、不报错。
int type_check_value(Value value, TypeKind expected_type, TypeKind elem_type, Value name_val);

// OP_TYPE_CHECK_SPEC / OP_AS_CAST_SPEC 的语义唯一来源（定义在 vm.c）。
//   spec   = 指令尾随的**递归类型规格**（格式见 OpCode 枚举处 OP_TYPE_CHECK_SPEC 的说明）
//   chunk  = 用于解析规格里 STRUCT/FACE/ENUM 的名字常量（其余 kind 用不到）
//   out_bytes（可空）= 回填该规格占用的字节数 ⇒ 解释器按它推进 ip，不必自己算长度
//   判定递归到底（Array 逐元素 / Dict 逐键值），口径与紧凑路径共用同一个叶子函数；
//   深度上限 TYPE_SPEC_MAX_DEPTH，超限 fail-closed。
// type_spec_check: 纯判定，返回 1/0；type_spec_cast: 匹配则原值（含 Ptr[T] 的元素类型回填）、
//   否则 null；两者都不报错、不因不匹配而分配（Ptr 回填不分配）。
int type_spec_check(Value value, Chunk* chunk, const uint8_t* spec, int* out_bytes);
Value type_spec_cast(Value value, Chunk* chunk, const uint8_t* spec, int* out_bytes);

// 类型规格的字节长度（递归、自定界）。**发射端 / 判定端 / 反汇编端唯一的格式认知**：
//   debug.c 的反汇编长度表也调它 ⇒ 三者不可能各自算错（历史上一旦长度表漂移，
//   dump 后半段就全变成 OP_NOP 垃圾）。
//   _bounded 版本：解析不越过 end（反汇编读被截断/损坏的 chunk 时防越界），其余相同。
int type_spec_size(const uint8_t* spec);
int type_spec_size_bounded(const uint8_t* spec, const uint8_t* end);

// ★ 2026-11-17（单源化）：**严格**校验并返回字节数，0 = 非法（kind 越界 / 名字常量索引越界 /
//   被 end 截断）。字节码校验器（bytecode_verify.c）就用这一个 —— 历史上它自己实现了一份
//   spec 扫描，加 TYPE_FUNCTION 变体时漏改 ⇒ 合法字节码被判成"字节码校验失败"。
//   chunk 非空时校验 STRUCT/FACE/ENUM 的名字常量索引落在常量表内（NULL = 跳过该检查）。
//   格式的**唯一认知**在 vm.c 的 type_spec_size_impl（长度 / 校验 / 渲染三处共用同一次遍历）。
int type_spec_verify(const uint8_t* spec, const uint8_t* end, const Chunk* chunk);

// 同上，但失败时回填「规格内第几字节 + 静态原因字符串」（诊断用；成功时 off=-1、reason=NULL）。
//   用途：.lenb 校验失败时别只说"结构损坏（错误码 6）"，要能指到具体那条指令的规格。
int type_spec_verify_ex(const uint8_t* spec, const uint8_t* end, const Chunk* chunk,
                        int* out_bad_off, const char** out_reason);

// 把类型规格渲染成可读文本（如 "Dict[string, Array[int]]"），供反汇编摘要用。
//   与解析同源写在 vm.c ⇒ 调试端不再自己解析一遍规格（避免第三份格式认知）。
void type_spec_render(Chunk* chunk, const uint8_t* spec, char* out, int out_size);

// OP_AS_CAST 的安全类型转换（定义在 vm.c）—— **语义唯一来源**（§8.83）。
// 解释器（vm/vminc/op_as_cast.inc）与原生模块都调它：
//   value        : 被转换的值
//   expected_type: 期望类型（TypeKind）
//   elem_type    : 元素类型字节（TYPE_ANY = 不检查元素；仅数组 / 泛型指针用）
//   name_val     : TYPE_STRUCT / TYPE_FACE / TYPE_CSTRUCT 的名字字符串常量
//                  （其余类型忽略；ENUM **不在**本函数处理的类型里 —— 与解释器一致）
// 返回：匹配则为（可能已转换的）值，不匹配为 null。不报错；可能分配
//       （字符串转换 / 整数转 FFI 指针）。
Value vm_as_cast(Value value, TypeKind expected_type, TypeKind elem_type, Value name_val);

// struct 方法表查找（定义在 vm.c）—— 规则唯一来源（§8.66）。
// 按名字线性比对、跳过 ctor/dtor；找到返回 1 并回填 out_closure（预创建闭包，可为 NULL）
// 与 out_func。GC 安全的 push-pop / 报错文本留在调用方（各调用方各自处理）。
int struct_method_lookup(ObjStructDef* def, ObjString* method_name,
                         ObjClosure** out_closure, ObjFunction** out_func);

typedef struct Chunk {
    uint8_t* code;
    int len;
    int code_capacity;
    Value* constants;
    int const_cnt;
    int const_capacity;
    int* lines;
    char* filename;  // 源代码文件名（用于错误报告）
    int local_count; // 主代码块的局部变量数量（用于闭包捕获）
} Chunk;

// Chunk API
void chunk_init(Chunk* chunk);
void chunk_free(Chunk* chunk);
int chunk_add_const(Chunk* chunk, Value value);
void chunk_write(Chunk* chunk, uint8_t byte, int line);

// ============================================================================
// 调用栈帧
// ============================================================================

// 内联 locals 数组大小 - 小函数直接使用栈上空间，避免 malloc/free
// 经验值：大多数函数的局部变量不超过 8 个
// 性能修复：8 太小——7 参函数（如 sphereHit 16 槽、trace 18 槽）每次调用
// 都会 malloc/free，光追测试中 1600 万次调用的堆分配开销是输给 Python 的主因
// （见 LenoDocsSrc/site/archive/函数调用性能优化_调用帧与多返回值解构.html）。
// ---------------------------------------------------------------------------
// 32 → 64（2026-09-22，i5-14400F；依据见 LenoDocsSrc/site/待办与路线图.html ⑤-o）：
//   槽位数是**寄存器高水位**（`func->local_count = gen->max_reg`，含表达式临时寄存器），
//   不是"声明的局部变量个数" —— 所以比直觉更容易越过阈值。实测语料里
//   `光线追踪对象版.leno` 的 `trace` 是 **37 槽**、`全部测试` 的 `main` 是 44 槽，
//   都在 33..64 这个"32 不够、64 够"的区间里，每次调用都要 malloc+free（约 30ns）。
//   **实测（同机同轮、双向 A/B）**：
//     · 大帧深递归（34 槽函数 × 40 层 × 20 万轮）：**1515 → 1024ms（−32.4%）**
//     · `arr32` 微探针（34 槽平调用 300 万次）：**487 → 425ms（−12.7%，每次 −20.7ns）**
//     · 光线追踪 Phase C（`trace` 37 槽）：1691 → 1666ms（−1.5%；每次调用本来要 1127ns，
//       省下的 20ns 占比自然小）
//     · 回退面：小帧深递归 +0.6%、光追 Phase A/B/B2 ±2%、`全部测试` 36 项全在 ±4.6% 内
//       （多数 ±2%）⇒ **没测到回退**。
//   代价：`CallFrame` 384 → 640 字节。帧池是 realloc 增长、按**历史最大深度**算，
//   100 层也就 38KB→64KB，可忽略；只有**被触到的**帧才影响缓存。
#define INLINE_LOCALS_MAX 64

// 调用帧硬上限：防止无限递归把 realloc 一路撑到内存耗尽才失败——那样只能报
// "调用栈内存分配失败"，掩盖了"栈溢出/可能无限递归"这个真正的原因。
// 1,000,000 帧 × CallFrame 640B ≈ 640MB，正常程序递归远到不了这个深度。
#define VM_MAX_FRAMES 1000000

// ============================================================================
// try 处理栈（每帧一份）
// ----------------------------------------------------------------------------
// 每次 OP_TRY 把**外层**处理状态压栈，END_TRY 出栈还原。
// 单槽 prev_* 只能记 2 层，第 3 层起外层 catch/finally 会被覆盖丢失（2026-10-30 实测）。
// 24 层对真实代码绰绰有余（同块里 24 个 defer 才会撞上限）；撞上时运行期报错。
// ============================================================================
#define MAX_TRY_NEST 24

typedef struct {
    uint8_t* catch_ip;
    uint8_t* finally_ip;
    int has_catch;
    int in_finally;
} SavedTryLevel;

typedef struct CallFrame {
    Chunk* chunk;
    uint8_t* ip;
    int stack_base;      // 栈基址索引（用于操作数栈）
    int slot_count;      // locals数组大小（包括参数和局部变量）
    ObjClosure* closure;
    Value* locals;       // 独立的局部变量数组（可能指向 inline_locals）
    int local_count;     // locals数组大小（与slot_count相同）
    // 内联 locals 数组 - 小函数直接使用，避免内存分配
    Value inline_locals[INLINE_LOCALS_MAX];
    int locals_is_dynamic;  // 1 = 使用 malloc 分配，0 = 使用 inline_locals
    // locals 数组的**真实可用容量**（从 frame->locals 起算、还能安全写到第几个槽）：
    //   自有 inline_locals → INLINE_LOCALS_MAX；malloc → local_count；
    //   零拷贝原地帧（locals 指向调用方实参区）→ 调用方容量 减去 别名的起始偏移。
    //   与 local_count 的区别：local_count 是**寄存器高水位/GC 扫描范围**，本字段是
    //   **物理容量**。零拷贝原地帧的建帧判定必须用物理容量（用高水位会白白漏掉一大片
    //   可安全别名的空间 —— 数组明明有 64 格却没被用满）。
    int locals_capacity;
    // 异常处理
    // ★ 2026-10-30：单槽 `prev_catch_ip/prev_finally_ip` 换成**每帧 try 处理栈**。
    //   单槽只能记 2 层：第 3 层嵌套开始，保存值被覆盖 ⇒ 外层 catch/finally 丢失
    //   （实测：三层 try/finally 抛异常，最外层 catch 收不到；两个 defer + 用户 try
    //    正好 3 层）。栈按 LIFO 压/弹，任意嵌套深度都能正确还原。
    uint8_t* catch_ip;   // 当前层 catch 块的指令指针
    uint8_t* finally_ip; // 当前层 finally 块的指令指针
    int has_catch;       // 当前层是否**带 catch 块**（决定异常先走 catch 还是 finally）
    int in_finally;      // 标记是否在 finally 块中（防止无限循环）
    SavedTryLevel try_saved[MAX_TRY_NEST];  // 外层处理状态（OP_TRY 压栈 / END_TRY 出栈）
    int try_top;                            // 栈深度（0 = 不在任何 try 内）
    // ★ 2026-10-30：`break`/`continue` 跨出 try-finally 时的"续跳"状态。
    //   这两个原本被静默丢弃：break 直接 JMP 到循环出口，finally 整段没跑 ✗。
    //   OP_FIN_GOTO 先记录 (target, layers)，再跳进最内层 finally；每跑完一层
    //   （END_TRY A=4）层数递减，减到 0 就跳到 target。
    //   `owner` = 当前正在为它执行 finally 的那一层入口：嵌套 try 在 finally 体内正常
    //   结束时也会走 END_TRY A=4，必须靠它区分"这是不是我在等的那个 finally"。
    uint8_t* finally_goto_target;   // 续跳目标（NULL = 无）
    uint8_t* finally_goto_owner;    // 该续跳对应的 finally 入口
    int finally_goto_layers;        // 还要执行几层 finally（0 = 无）
    Value try_return_value;  // 保存 try 块中的 return 值
    int has_try_return;      // 标记是否有 try return 值需要处理
    // 模块信息
    void* module;        // 所属模块（如果是模块函数）
    // 优化标志
    int has_captures;    // 1 = 本帧有**被捕获的局部量**（挂着指向本帧窗口的 open upvalue）
    // --- 寄存器式返回目标（call_reg 设置；栈式 call() 走 ret_frame = -1）---
    //  ret_frame >= 0：结果写回 vm.frames[ret_frame].locals[ret_reg ...]（寄存器式 OP_CALL）
    //  ret_frame <  0：宿主调用（vm_call_value），结果压回 vm.stack[stack_base]
    //  用「帧索引 + 寄存器号」而不是裸指针：调用期间 vm.frames 可能 realloc，
    //  或调用方帧的 inline_locals 被搬移，裸指针会失效（写回时踩坏内存）。
    int ret_frame;
    int ret_reg;         // 结果起始寄存器号（调用方）
    int ret_want;        // 期望结果个数；-1 = 1 个；0 = 丢弃
} CallFrame;

// ============================================================================
// 帧复用：try 字段有效性守护宏
//
// 性能优化（结构短板 B）：call() 仅在 function->has_try 时才初始化帧的 7 个
// try 字段（catch_ip/finally_ip/prev_catch_ip/prev_finally_ip/in_finally/
// try_return_value/has_try_return，~50B/次），无 try 的函数（绝大多数）跳过。
// 帧槽（vm.frames[]）被复用，跳过初始化时这些字段是上一次调用的脏值，
// 读取前必须用本宏守护，否则脏的 catch_ip/finally_ip 会导致异常误捕获、
// OP_RETURN 误跳 finally、GC 扫描脏 try_return_value 而崩溃。
//
// 字段有效的两种情况：
// - 主帧 / 线程帧：vm_load / vm_init 显式初始化（closure 或 function 为 NULL）
// - 函数帧：function->has_try == 1 时 call() 初始化
// ============================================================================
#define FRAME_TRY_VALID(frame) \
    ((frame)->closure == NULL || (frame)->closure->function == NULL || \
     (frame)->closure->function->has_try)

// --- try 处理栈操作（LIFO）-------------------------------------------------
// 返回 0 = 栈满（调用方应报运行期错误；正常代码到不了 MAX_TRY_NEST 层嵌套）
static inline int vm_try_push(CallFrame* f) {
    if (f->try_top >= MAX_TRY_NEST) return 0;
    SavedTryLevel* lv = &f->try_saved[f->try_top++];
    lv->catch_ip = f->catch_ip;
    lv->finally_ip = f->finally_ip;
    lv->has_catch = f->has_catch;
    lv->in_finally = f->in_finally;
    return 1;
}

static inline void vm_try_pop(CallFrame* f) {
    if (f->try_top <= 0) {
        f->catch_ip = NULL;
        f->finally_ip = NULL;
        f->has_catch = 0;
        f->in_finally = 0;
        return;
    }
    SavedTryLevel* lv = &f->try_saved[--f->try_top];
    f->catch_ip = lv->catch_ip;
    f->finally_ip = lv->finally_ip;
    f->has_catch = lv->has_catch;
    f->in_finally = lv->in_finally;
}

// 只把「外层 catch」露出来（不出栈）：try 体正常结束、进入本层 finally 时，
// finally 体内抛出的异常应直接找外层处理器，而不是再被本层 catch 抓住。
static inline void vm_try_peek_outer_catch(CallFrame* f) {
    if (f->try_top > 0) {
        SavedTryLevel* lv = &f->try_saved[f->try_top - 1];
        f->catch_ip = lv->catch_ip;
        f->has_catch = lv->has_catch;
    } else {
        f->catch_ip = NULL;
        f->has_catch = 0;
    }
}

// ============================================================================
// 模块帧 - 模块执行时的上下文
// ============================================================================

typedef struct ModuleFrame {
    ObjModule* module;    // 所属模块
    Value* globals;       // 模块全局变量数组
    int global_count;     // 全局变量数量
    int global_capacity;  // 全局变量数组容量
    struct ModuleFrame* parent;  // 父模块帧（用于嵌套模块）
} ModuleFrame;

// ============================================================================
// 作用域和符号表（前向声明）
// ============================================================================

typedef struct Symbol Symbol;
typedef struct Scope Scope;

struct Symbol {
    SymKind kind;
    char* name;
    int index;
    int is_captured;
    int is_in_loop;           // 变量是否定义在循环作用域中
    int is_initialized;       // 变量是否已初始化
    int is_const;             // 是否为 const 声明（不可重新赋值）
    // ★ 编译期专用：「该变量的值**确定为 null**」
    //   —— 声明时初始化表达式就是 `null` 字面量，且此后**再没出现过任何写操作**
    //      （`a = v` / `a += v` / `a++` … 都会把它清 0）。
    //   用途：`null 不能参与算术运算` 这条规则里**编译期就能确定**的那一半 ——
    //     `var a = null; a + 1`、`int? a = null; a + 1` 直接报编译错误（教程承诺的语义）。
    //   ⚠ 只对**局部量**置位（全局/模块级变量的写入可能发生在别的函数里，按源码顺序判不安全）。
    //   ⚠ 判据是「宁漏勿误报」：误报会让本来能跑的程序编译不过，比漏报严重得多
    //      ⇒ 只在**能确定**时置位；拿不准（含被别处赋值过）一律不置位，
    //        由 VM 的运行期检查兜底（见 src/vm/vminc/run/03_arith.inc 的 OP_ADD_INT 等）。
    int is_null_value;

    // ★ 2026-11-08：这个变量**声明时的初始化表达式**（`var x = <init>`），没有初值则为 NULL。
    //   用途之一：判断"结构体值能不能是 null" —— `var p = x as P` 的 p 可能是 null，
    //   `p == null` 就不该被「struct 值类型默认被立即分配」这条警告当成误报对象。
    //   ⚠ 借用指针：指向 AST 树，不拥有也不释放（AST 生命周期长于语义分析）。
    struct Ast* decl_init;

    // ★ 2026-11-03：`x ??= v` 之后 **x 一定非空** ⇒ 后续算术不必再报
    //   「nullable 值类型参与算术运算，运行时可能为 null」。
    //   置位：COMPOUND_ASSIGN 且 op 是空值合并赋值；清零：任何**其它**写点
    //   （普通赋值 / 其它复合赋值 / 重新声明）。
    //   ⚠ 已知的保守性缺口：`if cond { a ??= 1 }` 出块之后仍保留该标志（分支内可能没执行），
    //     后果是**少报一条警告**而不是误报错误 —— 与 is_null_value「宁漏勿误报」同一取舍。
    int is_nonnull;

    // ★ 2026-11-03：该变量**在函数内被 `??=` 初始化过**（不论在哪个分支）。
    //   用途：`switch { case 0:2 { acc ??= 1 } case 3:5 { acc + 1 } }` 这种写法里，
    //   静态上 acc 在 3:5 分支确实可能还是 null（is_nonnull 是直线路径的标记，不跨分支）
    //   ⇒ 警告本身没错，但用户会觉得"我明明 ??= 过"。
    //   有了这个标记，警告文案能直接说清"把它提到分支外"而不是泛泛地让人判空。
    int coalesce_inited;

    // ★ 编译期专用：**未使用局部量**诊断（WARN_UNUSED_VAR，2026-10-10 首次实现）
    //   背景：这条警告在 leno_types.h 有枚举、error.c 有名字表，却**全仓零调用点** ✗
    //     ⇒ 实测 `var x = 1`（从头到尾没用过）编译零诊断 ✓ 静默放过 ✓。
    //   is_read      ：该变量是否被**读过**（置位点只有一处：visit_var.inc 的 AST_VAR 读路径 ✓）；
    //   decl_line    ：声明所在行（只用于报错落点）；
    //   track_unused ：**只登记"用户代码里的局部量"** —— 模块级/全局量不登记（可能被别的
    //     模块用到 ✓）、LSP 模式不登记（编到一半的代码天天有未用变量 ✗ 会刷屏 ✓）、
    //     形参与解构名不经过声明点那条路径 ⇒ 天然豁免 ✓（不靠报告点再加判据 ✓）。
    int is_read;
    int decl_line;
    int track_unused;

    // ★ 2026-11-07：这是 **enum 成员**符号（`enum Color { red }` 里的 red）。
    //   成员必须带限定名访问（`Color.red`）；裸写 `red` 在 codegen 里拿不到值（静默 null）。
    //   visit_var 据此给定向报错，而不是让用户拿到 null 还以为是值。
    int is_enum_member;

    // ★ 2026-11-25：这条符号是**类型别名**（`alias Stack[T] = ct.Stack[T]`；本文件或 `use m.X`
    //   导入的都算）。`type` 里是别名体，形参名单独存 —— 体里只有 `T` 的引用，名字丢了就没法
    //   用实参代入（这正是"跨模块 `use m.Stack` 后 `new Stack[int]()` 报不是泛型"的根因）。
    //   用处：① visit_struct_init 把 `new Stack[int]()` 展开成真实的 `new ct.Stack[int]()`；
    //         ② resolve_alias_in_type 展开时按实参替换形参（此前直接把 body 抄走，`T` 留着）。
    int is_type_alias;
    char** alias_type_params;
    int alias_type_param_count;

    // ★ 编译期专用：「该变量的**字典值类型**是在哪一行被锁定的」（2026-10-14 加）
    //   背景（写 LenoWordBuddy 时的实录）：`d` 若是**裸 `Dict`**（键值类型未指定），
    //   第一次 `d.set(k, v)` / `d[k] = v` 会把 `value_type` **静默定死**，此后第二处
    //   传别的类型就报「参数 2 期望 'string'，但传入 'bool'」—— 而报错落在**第二处**，
    //   字面完全不提前因 ✗。实测最小复现：
    //     func mk(): Dict { return {"s": "hi"} }     // ← 返回类型是**裸 Dict**
    //     var out = mk()
    //     out.set("s", "hi")                          // ← 这里把元素类型定成 string（静默 ✗）
    //     out.set("b", true)                          // ← 报错指向**这里**，看不出是上一行定的
    //   ⇒ 记下锁定点（行/列），报错时回溯指过去。
    //   ⚠ 位置存在 **Symbol** 上而不是 TypeInfo 上：TypeInfo 有驻留/共享实例
    //     （`Array[int]` 全程序一份）⇒ 挂位置必然串台 ✗；Symbol 天然一个变量一份 ✓。
    //   ⚠ 0 = 没锁过（Symbol 由 calloc 建立 ⇒ 天然为 0 ✓）。
    int dict_value_lock_line;
    int dict_value_lock_column;

    Scope* scope;
    Symbol* next;
    TypeInfo* type;
    // 类型定义符号的"来源声明"（仅当该符号由某条 struct/cstruct/enum/face 声明注册时非空）。
    // 用途：把「预注册占位 + 主阶段复用同一条声明」与「同名同种类的第二条声明」区分开 ——
    // 前者必须静默复用，后者必须报重复定义（见 visit_type_def.inc / visit_ffi.inc /
    // visit_enum.inc 的复用路径）。由 use 导入等非声明途径建立的符号该字段为 NULL，
    // 沿用旧的静默复用行为，避免把跨模块导入的同名类型误判为重复定义。
    const void* type_decl_ast;
    // 字典键集合（仅当类型为 dict 时使用）
    char** dict_keys;
    int dict_key_count;
    int dict_key_capacity;
    // struct 字段信息（仅当类型为 struct 时使用）
    char** struct_field_names;
    TypeInfo** struct_field_types;
    int struct_field_count;
    char* struct_type_name;     // struct 类型名称（如 "Point"）
    // ★ 2026-11-29：这个**类型符号**是通过 `use 模块.类型` 导入时来自哪个模块别名。
    //   为什么要记来源：`use a.Box` 与 `use b.Box` 的裸名都是 "Box"，原来只比
    //   `struct_name` 就当成"同一类型的重复导入"**静默放行** ⇒ 第一个 use 赢，
    //   第二个模块的类型彻底不可达，`--check` 还一声不吭（实测：运行时才报、
    //   甚至形状一致时连运行时都不报）。有了来源就能区分"同一个 Box 导入两次"
    //   与"两个不同模块的 Box 撞名穿过来了" ✓
    char* imported_from_module;
    int* struct_field_null_default;  // 字段默认值是否为 null（用于空指针检查）
    // 泛型 struct 类型参数（仅当 struct 有泛型参数时使用）
    char** struct_type_params;       // 类型参数名数组（如 ["T", "U"]）
    // ★ 2026-11-07：与 struct_type_params **按下标对齐**的约束名数组（如 ["Comparable", NULL]）。
    //   用途：`new Box[int]` 时校验 `struct Box[T: Comparable]` 的约束 —— 此前 struct 侧
    //   完全不校验（只有函数调用点校验）⇒ 违反约束静默通过、使用 face 方法才运行期报错 ✗
    char** struct_type_param_constraints;
    int struct_type_param_count;     // 类型参数数量
    // cstruct 布局信息（仅当类型为 cstruct 时使用）
    int cstruct_size;           // cstruct 总大小
    int cstruct_alignment;      // cstruct 对齐要求
    int* cstruct_field_offsets; // cstruct 字段偏移量数组
    bool cstruct_is_packed;     // cstruct 是否 packed（取消所有字段间 padding）
    int  cstruct_explicit_align; // cstruct 显式对齐要求（0 = 未指定）
    // clib 函数签名信息（仅当类型为 clib 时使用）
    char** clib_func_names;         // 函数名称数组
    TypeInfo** clib_func_return_types; // 函数返回类型数组
    int* clib_func_param_counts;    // 函数参数数量数组
    TypeInfo*** clib_func_param_types; // 函数参数类型数组（二维）
    int clib_func_count;            // 函数数量
    // cfunc 回调签名信息（仅当类型为 cfunc 时使用）
    TypeInfo** cfunc_param_types;   // 参数类型数组
    int cfunc_param_count;          // 参数数量
    TypeInfo* cfunc_return_type;    // 返回类型
    // enum 成员信息（仅当类型为 enum 时使用，use 导入的 enum）
    char** enum_value_names;        // 成员名称数组
    int64_t* enum_values;           // 成员值数组（int64_t，支持 >= 2^31 的位标志值）
    int enum_value_count;           // 成员数量
    // ★ 2026-11-10（P4 enum 载荷 跨模块）：`use m.Msg` 导入的**带载荷 enum** 的载荷信息。
    //   counts[i] = 第 i 个成员（tag = i）的参数个数；NULL = 不是带载荷 enum。
    //   本地声明不靠它（走 type_decl_ast → AST_STRUCT_DEF.enum_src），
    //   跨模块没有 AST ⇒ 这是唯一来源（见 visitinc/enum_payload.inc 的 SemPayloadEnum）。
    int* enum_payload_counts;
    int enum_payload_member_count;
    // ★ 2026-11-23（压测）：变量是用**枚举成员**初始化时，记下来源枚举名（如 "Mode"）。
    //   用途只有一个：`var m = Mode.on` 的 m 会被推成 int（成员已折成数字），
    //   而 `switch m` 的穷尽性检查需要知道它来自哪个 enum ⇒ 用它兜底。
    //   ⚠ 不参与类型兼容判断（m 仍是 int），所以对既有代码零影响。
    char* enum_origin;
    // 函数别名信息（仅当 kind == SYM_FUNC_ALIAS 时使用）
    char* alias_module_name;        // 源模块名（如 "core"）
    char* alias_func_name;          // 源函数名（如 "loadTexture"）
};

struct Scope {
    Scope* parent;
    Symbol** syms;            // 动态数组：符号表
    int sym_cnt;
    int sym_capacity;         // 符号表容量
    int is_func;
    int is_loop;              // 作用域是否是循环作用域
    // ★ 2026-11-11：switch 的 case 作用域。`break` 在 switch 里是**合法**的
    //   （codegen 的 loop_head 把 switch 当 break 目标，见 codegen_stmt.c 的 AST_BREAK），
    //   但语义期此前只认 is_loop ⇒ `switch x { case 1 { break } }`（不在循环里）被误报
    //   「break 不能用在循环外」✗。`continue` 仍然只认 is_loop（要跳过 switch 到真循环）。
    int is_switch;
    int depth;
    int local_count;
    int param_count;
    int global_var_index;
    int global_func_index;
    
    // 作用域树结构
    Scope** children;         // 子作用域数组
    int child_count;          // 子作用域数量
    int child_capacity;       // 子作用域数组容量
    int id;                   // 作用域唯一标识（用于调试）
};

// 作用域 API
Scope* scope_new(Scope* parent, int is_func);
void scope_free(Scope* scope);
Symbol* scope_define(Scope* s, const char* name, SymKind kind);
Symbol* scope_resolve(Scope* s, const char* name);
Symbol* scope_resolve_local(Scope* s, const char* name);

// 字典键管理 API
void symbol_add_dict_key(Symbol* sym, const char* key);

// 释放"语义阶段临时造的虚拟符号"（不是作用域拥有的符号！）。
// 只给 visit_struct_init.inc 的"模块限定 new a.X()"分支用：那里 calloc 了一份 Symbol 并复制了
// 字段/泛型信息，用完必须整份释放。作用域里的符号请勿用这个函数（由 scope_free 统一管）。
void symbol_free_virtual(Symbol* sym);
// 释放符号上的类型定义元数据副本（struct 字段/泛型参数/cstruct 布局）。
// 同一符号被预扫描注册后主阶段会重新填充 ⇒ 覆盖前调用本函数释放旧副本。
void symbol_release_type_meta(Symbol* sym);
int symbol_has_dict_key(Symbol* sym, const char* key);

// ============================================================================
// 作用域树 API
// ============================================================================

// 获取根作用域
Scope* scope_get_root(Scope* s);

// 获取第 n 个子作用域
Scope* scope_get_child(Scope* s, int index);

// 遍历作用域树（前序遍历）
void scope_traverse_preorder(Scope* s, void (*callback)(Scope* scope, void* userdata), void* userdata);

// 遍历作用域树（后序遍历）
void scope_traverse_postorder(Scope* s, void (*callback)(Scope* scope, void* userdata), void* userdata);

// 在作用域树中查找符号（广度优先）
Symbol* scope_resolve_tree_bfs(Scope* root, const char* name);

// 获取作用域的完整路径（用于调试）
char* scope_get_path(Scope* s);

// 打印作用域树（用于调试）
void scope_print_tree(Scope* s, int indent);

// 从父作用域中移除子作用域（不释放子作用域）
// 用于临时作用域，避免递归释放时重复释放
void scope_detach_child(Scope* parent, Scope* child);

// ============================================================================
// 内联缓存 (Inline Caching) - 优化属性访问和方法调用
// ============================================================================
//
// 原理：缓存 receiver 类型到方法的映射，避免每次查找
// 效果：对频繁访问同一类型对象的属性/方法，性能提升 2-5 倍
//

typedef struct {
    int valid;              // 缓存是否有效
    ObjType receiver_type;  // receiver 的对象类型
    uint32_t name_hash;     // 方法名的哈希值（防止不同方法碰撞到同一缓存槽）
    ObjNative* method;      // 缓存的方法指针
} InlineCacheEntry;

// 每个 OP_GET_PROPERTY 指令使用一个缓存槽
// 简单实现：使用固定大小的缓存表，以指令地址的哈希值为索引
#define IC_CACHE_SIZE 4096  // 缓存表大小（必须是 2 的幂），增大以减少冲突

// ============================================================================
// 内联缓存：全局 Native 函数 (OP_GET_NATIVE)
// 缓存 name_hash → ObjNative* 的映射，避免每次调用都线性扫描 native 函数表
// ============================================================================
typedef struct {
    int valid;
    uint32_t name_hash;     // native 函数名的 FNV-1a 哈希
    ObjNative* fn;          // 缓存的 native 函数对象
} InlineNativeCacheEntry;

#define IC_NATIVE_CACHE_SIZE 2048  // 必须是 2 的幂

// ============================================================================
// 内联缓存：模块方法调用 (OP_MODULE_CALL)
// 缓存 hash(module, method) → ModuleMethodMeta* 的映射
// 避免每次调用都做哈希表查找
// 注意：ModuleMethodMeta 在 native.h 中定义，此处用 void* 避免循环依赖
// ============================================================================
typedef struct {
    int valid;
    uint32_t combined_hash;         // hash(module_name, method_name) 组合哈希
    void* meta;                     // 实际类型为 ModuleMethodMeta*（在 native.h 中定义）
} InlineModuleCallCacheEntry;

#define IC_MODULE_CACHE_SIZE 2048   // 必须是 2 的幂

// ============================================================================
// 内联缓存：struct 方法查找 (OP_GET_METHOD) 与 struct 定义查找 (OP_STRUCT_INIT)
// 缓存 (struct def 指针, 方法名哈希) → 方法闭包，避免每次调用线性 strcmp 遍历方法表
// 安全性：ObjStructDef 由 struct_def_mark_all() 作为 GC 根标记（gc.c），
//         def->methods[i].closure 经 def 可达，缓存裸指针不会悬空；
//         Leno GC 为非移动式（晋升仅翻转 generation 标志），指针地址稳定
// ============================================================================
typedef struct {
    int valid;
    ObjStructDef* def;       // receiver 的 struct 定义（精确匹配，含继承语义下的区分）
    uint32_t name_hash;      // 方法名的 FNV-1a 哈希
    uint32_t gen;            // 写入缓存时的 struct 定义表代数（防同名 def 被覆盖后拿到旧方法）
    ObjClosure* closure;     // 缓存的方法闭包（仅缓存预创建闭包，upvalue 方法不缓存）
} InlineMethodCacheEntry;

#define IC_METHOD_CACHE_SIZE 2048  // 必须是 2 的幂

typedef struct {
    int valid;
    uint32_t name_hash;      // struct 名的 FNV-1a 哈希
    uint32_t gen;            // 写入缓存时的 struct 定义表代数（防同名 def 被覆盖后拿到旧 def）
    ObjModule* owner;        // 该次查找解析出的"声明模块"（S2/2b-2）；缓存键必须连它一起比，
                             // 否则同名不同 owner 的两个调用点会互相污染（各自要取自己那份）
    ObjStructDef* def;       // 缓存的 struct 定义
} InlineStructDefCacheEntry;

#define IC_STRUCTDEF_CACHE_SIZE 1024  // 必须是 2 的幂（分配点远少于方法调用点）

// ============================================================================
// 内联缓存：字典读写 (OP_INDEX / OP_INDEX_SET 的字典分支；OP_DICT_SET 仅供超大字面量兜底)
// 缓存 (dict 指针, key, capacity) → entries 槽位号：`d[k]=v` / `d[k]` 原先都要走
// dict_get/dict_set 那 5~8 层跨 TU 调用（实测 `d[k]=v` 51.7ns/次），命中后只剩
// 几次比较 + 一次取/存。
// 安全性：命中前校验 `dict->entries[slot].key` 与本次键**内容相等**，且 dict 来自**当前帧
//   寄存器** ⇒ 字典一定活着；槽位内容也当场核对 ⇒ 不依赖 GC 保活、也不怕"字典被回收后
//   地址被复用"（那种情况下 capacity/槽位内容核对必然挡住）。写路径**必须保留 GC 写屏障**
//   （与 dict_set 的"更新现有键"分支逐字一致）。
// ⚠ 校验必须用 `dict_ic_key_match()`（vm_helpers.inc；字符串按键内容比），**不能用 `==`**：
//   编译期字面量**不在内化表里**（`intern_table_init()` 只在 vm_init 调用，而编译发生在
//   VM 启动之前）⇒ 源码里两处 `"k"` 是**两个不同对象**，逐位比较会永远不命中（读侧第一版
//   就是这么慢 52% 的，见路线图 ⑤-k/⑤-l）。内化后的键该调用会先走指针相等快路。
// ============================================================================
typedef struct {
    ObjDict* dict;   // NULL = 空槽（未缓存）
    uint32_t cap;    // 写入缓存时的 dict->capacity（扩容/rehash 后自动失效）
    int slot;        // entries 下标；**只缓存哈希部分**（数组部分的键不缓存）
    // 连续未命中计数：命中即清零；连续 >= IC_DICT_MISS_LIMIT 次未命中就把 dead 置 1
    //   （键在多个值之间轮换的调用点永远不会命中，若每次未命中都回填，就会白付一次
    //    dict_slot_for 探测 —— 实测那种写法反而慢 13%）。
    // ⚠ dead 必须**不可逆**：轮换键每 N 次会"命中一次"从而把 miss_streak 清零，
    //   只看 streak 的话会一直反复回填 ✗（第一版就是这么踩的）。
    uint8_t miss_streak;
    uint8_t dead;        // 1 = 该调用点已放弃缓存，之后只多一次 load+compare
} InlineDictCacheEntry;

#define IC_DICT_MISS_LIMIT 3

#define IC_DICT_CACHE_SIZE 2048  // 必须是 2 的幂（≤ IC_CACHE_SIZE，便于掩码取索引）

// ============================================================================
// 虚拟机
// ============================================================================

// vm_call_value（native 回调脚本函数）路径下可读取的最大返回值个数
// 与 OP_RETURN_MULTI 的 results[16] 上限保持一致
#define VM_MAX_RETURNS 16

typedef struct VM {
    Chunk* chunk;
    uint8_t* ip;
    Value* stack;
    int sp;
    int stack_capacity;
    // ==================== FFI/native 参数区（2026-11-01）====================
    // 为什么不复用 `vm.stack`：native 拿到的参数指针（`vm.stack + base`）在 native 执行
    //   **全程**必须有效，但 native 可以回调 Leno（ffi 回调 / array.map 闭包 / async…），
    //   回调里再调 native 就会 `vm_stack_push` ⇒ 触发 `realloc(vm.stack)` ⇒
    //   **外层 native 手里那个指针当场悬空**（UAF；症状不是崩溃，而是随机读到脏 Value，
    //   表现为莫名其妙的“类型不对”）。
    //   `vm.stack` 还承担宿主调用/协程参数与 locals 回退（`vm_utils.inc` 的 stack_base），
    //   改它的语义风险大，所以单独开一块**固定容量、永不 realloc** 的参数区 ⇒ 指针天然稳定 ✓
    //   容量 512 个 Value（4KB）：native 嵌套深度 × 每层参数数远小于它；
    //   真超了由 `vm_ffi_begin` 返回 -1、调用方报运行期错误（比静默 UAF 好得多）。
    Value* ffi_args;
    int ffi_args_sp;
    CallFrame* frames;
    int frame_cnt;
    int frame_capacity;
    Scope* global_scope;
    Upvalue* open_upvalues;
    Value* globals;           // 动态数组：全局变量
    int global_count;
    int global_capacity;      // 全局变量数组容量
    Value* global_funcs;      // 动态数组：全局函数
    int global_func_count;
    int global_func_capacity; // 全局函数数组容量
    // 模块系统
    ModuleFrame* current_module_frame;  // 当前模块帧
    // 异常处理
    Value exception;          // 当前异常值
    int has_exception;        // 是否有未处理的异常
    uint8_t* catch_ip;        // catch 块的指令指针
    int catch_frame;          // catch 块的帧索引
    int pending_exception;    // finally 后需要传播的异常
    int exception_line;       // 异常发生时的行号
    int current_line;         // 当前执行行号（供原生函数使用）
    // 内联缓存
    InlineCacheEntry ic_cache[IC_CACHE_SIZE];           // 属性访问缓存表 (OP_GET_PROPERTY)
    InlineNativeCacheEntry ic_native_cache[IC_NATIVE_CACHE_SIZE];   // 全局 Native 函数缓存 (OP_GET_NATIVE)
    InlineModuleCallCacheEntry ic_module_cache[IC_MODULE_CACHE_SIZE]; // 模块方法缓存 (OP_MODULE_CALL)
    InlineMethodCacheEntry ic_method_cache[IC_METHOD_CACHE_SIZE];   // struct 方法缓存 (OP_GET_METHOD)
    InlineStructDefCacheEntry ic_structdef_cache[IC_STRUCTDEF_CACHE_SIZE]; // struct 定义缓存 (OP_STRUCT_INIT)
    InlineDictCacheEntry ic_dict_cache[IC_DICT_CACHE_SIZE];   // 字典读写缓存 (OP_INDEX/OP_INDEX_SET 字典分支)
    int ic_hits;               // 缓存命中次数（统计用）
    int ic_misses;             // 缓存未命中次数（统计用）
    // 协程系统
    EventLoop* event_loop;     // 事件循环
    ObjCoroutine* current_coroutine;
    ObjCoroutine* all_coroutines;
    int next_coroutine_id;         // 协程 ID 计数器（coroutine_new 递增；asyncs.current() 读）
    // ★ 2026-11-15：线程序号（0 = 主线程 VM；子线程从 1 开始，见 object_thread.c）。
    //   分配对象时抄进 Object.owner_thread，供"模块级 var 跨堆写入"检测（module.c）。
    uint8_t thread_serial;
                                   //   放 VM 上而不是文件级 static：各线程的 VM 都是
                                   //   memset(&vm, 0, sizeof(VM)) 出来的，天然线程安全
    Value last_return_value;
    // 多返回值：vm_call_value（native 回调脚本函数）路径下，OP_RETURN_MULTI 的
    // 全部返回值保存在这里，last_return_count 记录个数（单返回值时恒为 1）。
    // 从前只保留 results[0] 到 last_return_value，其余返回值全部丢失。
    // 注意：这里刻意不往 VM 栈压值——压栈会改变所有 vm_call_value 调用方
    // （arrays.map / FFI 回调等）看到的栈布局，存在栈漂移风险。
    Value last_return_values[VM_MAX_RETURNS];
    int last_return_count;
    // 线程系统
    ObjThread** active_threads;  // 活动线程列表
    int active_thread_count;
    int active_thread_capacity;
    int stop_frame_cnt;          // 回调执行时：帧数降到此值时停止
    // ★ 宿主回调的**异常展开下界**（f6：vm_call_value 设/恢复；>0 = 正跑在宿主回调里）。
    //   异常**不许**展开到调用方的帧去 —— 否则 catch 会在**内层**解释器循环里执行完，
    //   内层返回后外层又在同一批帧上继续跑 ⇒ 状态写坏（实测：数组 filter 回调里 throw
    //   ⇒ catch 打印正常、进程随后 0xC0000409/0xC0000005 崩，非确定性）。
    //   ⇒ 撞到下界就**不派发也不报未捕获**，把异常交回 C 侧往外传，外层再用更低的
    //     下界重新派发（见 vm_exception.inc 的 dispatch_exception）。
    int host_floor;
    // 泛型类型参数传递：OP_PUSH_TYPE_ARGS → OP_CALL 间的桥接
    char** pending_type_args;    // 待处理的泛型类型参数
    int pending_type_arg_count;  // 待处理数量
    int gc_return_counter;       // OP_RETURN 的 GC 检查计数器（放在 VM 结构体中避免 THREAD_LOCAL 开销）
    int gc_force_request;        // 测试钩子：LENO_GC_FORCE_EVERY 到点后在下一个安全点强制回收一次（§8.35）
    // ★ 2026-10-19：`gc.deferred_gc` 的**镜像**（同在 VM 结构体里 ⇒ 回边检查只需一次 vm 字段读，
    //   不必碰 THREAD_LOCAL —— 实测直接读 `gc.deferred_gc` 会让 1000 万次空循环 38ms → 99ms ✗）
    //   维护点只有三处：gc_alloc 超阈值置位；gc_try_collect_deferred / gc_force_collect 清零；
    //   gc_set_enabled(0) 清零（否则禁用期间每次回边都白调一次回收函数）。
    int gc_deferred_request;

    // ★ `threads.local_get/set` 的**线程局部存储**（TH5，2026-10-12）
    //   为什么放这里就天然"线程局部"：**子线程用的是自己的 VM 结构体**（`child_vm`）✓
    //   ⇒ 同一个 VM 槽在主/子线程各有一份 ✓，不需要任何 TLS 机制 ✓。
    //   类型 = `ObjDict`（懒创建）：key 用 string，value 任意可跨线程的值 ✓。
    //   ⚠ 新增字段必须**同时**在 gc.c 的 mark_roots 里标记（否则会被回收 ⇒ use-after-free ✗）
    Value thread_local_store;
    // ★ 2026-11-15：`thread_local var` 的**每线程值**（下标 = 全局 TLS 槽位号，见 TlsSlotInfo）。
    //   与 thread_local_store 的分工：那个是 `threads.local_*` 的字符串键字典（用户 API），
    //   这个是**语言特性**的槽位数组（编译期定位、无哈希、无字符串）。
    //   槽位号由 module_tls_declare 在模块顶层执行 OP_TLS_DECL 时分配（进程内唯一），
    //   所以不同模块、不同线程都按同一个号索引各自的数组 ✓
    //   ⚠ 同 thread_local_store：**必须在 gc.c 的 mark_roots 里标记**。
    Value* tls_slots;
    unsigned char* tls_slot_ready;  // 每个槽是否已按默认值初始化（0/1）
    int tls_slot_count;             // 已分配槽位数
    int tls_slot_capacity;          // tls_slots / tls_slot_ready 的容量
    // ========================================================================
    // ★ 2026-11-27：**冻结对象注册表**（frozen，见 LenoDocsSrc/大对象零拷贝共享设计.md §5）
    // ------------------------------------------------------------------------
    // 为什么需要：frozen 图不在任何线程堆里 ⇒ GC 的标记-清除摸不到它，
    //   存活完全靠引用计数。而引用计数**不在每次赋值上加减**（那样比深拷贝还贵），
    //   改为「本 VM 用过哪些 frozen 对象」登记一次、VM 退出时统一释放 ⇒
    //   VM 活着期间任何局部变量/容器里的指针都天然保活 ✓
    // 结构：开放寻址哈希表 ptr→count（count 恒为 1，保留给"同一对象多次 acquire"去重）；
    //   删除用墓碑（FROZEN_REG_TOMBSTONE），因为池任务要按 epoch 局部释放。
    // ⚠ 它不是 GC 对象、不参与 mark（frozen 按定义永不被 GC 回收）。
    Object** frozen_keys;
    int*     frozen_counts;      // 引用次数（去重计数；0 = 空槽）
    int*     frozen_epochs;      // 登记时的任务世代（frozen_reg_release_since 用）
    int      frozen_cap;         // 槽数（0 或 2 的幂）
    int      frozen_cnt;         // 活跃条目数
    int      frozen_epoch;       // 当前世代（每次 frozen_reg_mark 递增）
} VM;

// 主线程使用全局 VM（效率第一）
extern VM vm;
extern int vm_initialized;

// ============================================================================
// 崩溃兜底：把"当前执行点"写进 buf（2026-10-25）
// ----------------------------------------------------------------------------
// 谁调用：error.c 的崩溃处理（Windows 的 SetUnhandledExceptionFilter / POSIX 的 signal）。
//   **野指针**（cstruct/ffi 用错、free 后继续用）在 C 层就是访问违例 ⇒ 原来只报
//   "未处理的系统异常，异常码 0xC0000005"，用户不知道是**哪一行 Leno 代码**引出来的 ✗
//   ⇒ VM 初始化时注册本函数，崩溃那一刻由它把 函数名 / 文件:行 / 上一条指令 补进报错 ✓
// ⚠ 崩溃上下文里**不能** malloc / stdio / snprintf ⇒ 实现只做定长手写拼接。
void vm_crash_location(char* buf, int bufsz, int* out_len);
// error.c 侧：注册/清空"崩溃定位提供者"（没有 VM 的场合 —— 比如纯编译器 —— 保持 NULL ✓）
void leno_set_crash_location_provider(void (*fn)(char* buf, int bufsz, int* out_len));

// 当前执行线程使用的 VM 指针（子线程使用独立的 VM）
extern THREAD_LOCAL VM* current_exec_vm;

// VM API
void vm_init(void);
void vm_init_with_scope(Scope* global_scope);
void vm_load(Chunk* c);
int vm_run(void);
int vm_run_chunk(Chunk* chunk);
int vm_run_with_vm(VM* vm_ptr);
// 读取 main 函数返回值作为进程退出码（int → 退出码，其他 → 0）
int vm_get_exit_code(void);
void vm_reset_stack(void);
void vm_free(void);
int vm_call_value(Value callee, int arg_count, int line);
bool vm_get_global(ObjString* name, Value* out);

// ============================================================================
// ★ 2026-12-30：动态模块（编号 .lenm / modules.*）运行期初始化与导出调用
// ----------------------------------------------------------------------------
// 初始化语义与 OP_INIT_LENOMODULE 完全一致（native_imports → init_chunk →
// exports 补填 → slot_export_names 反查表 → use re-export）；必须在**主线程**
// （current_exec_vm == &vm，正常由 modules.load_* 在启动时调用）执行。
// 返回 0 成功；-1 失败（异常/错误已记录，调用方直接返回 null 让原生边界派发）。
// ============================================================================
int vm_ensure_module_initialized(ObjModule* module);
// 调用模块导出函数：成功返回 1 且 *out 写入返回值；失败返回 0（异常待派发）
int vm_call_module_export(ObjModule* module, const char* name, int argc, Value* argv, Value* out);

// ============================================================================
// 栈操作（static inline 供编译器内联优化）
// ============================================================================

// 动态扩容辅助函数（内部使用）
static inline int vm_grow_capacity(int old_capacity) {
    return old_capacity < 8 ? 8 : old_capacity * 2;
}

// 栈操作：压入值（带 VM* 参数）
static inline void vm_stack_push(VM* vm, Value v) {
    if (__builtin_expect(vm->sp >= vm->stack_capacity, 0)) {
        int new_capacity = vm_grow_capacity(vm->stack_capacity);
        Value* new_stack = (Value*)realloc(vm->stack, new_capacity * sizeof(Value));
        if (!new_stack) return;
        vm->stack = new_stack;
        vm->stack_capacity = new_capacity;
    }
    vm->stack[vm->sp++] = v;
}

// ==================== FFI 参数区（2026-11-01）====================
// 详见 VM 结构里 `ffi_args` 字段的注释。要点：**永不 realloc**，所以给 native 的指针稳定。
#define VM_FFI_ARGS_CAP 512

// 分配 n 个参数槽，返回起始下标；容量不足返回 -1（调用方按运行期错误处理，不静默截断）
//   ⚠ 必须配合 vm_ffi_end 复位：游标是栈式的（支持 native → Leno 回调 → native 的嵌套），
//     不复位会让游标一路涨到上限 ⇒ 之后所有 native 调用都失败 ✗
static inline int vm_ffi_begin(VM* vm, int n) {
    if (n < 0) n = 0;
    int base = vm->ffi_args_sp;
    if (base + n > VM_FFI_ARGS_CAP) return -1;
    vm->ffi_args_sp = base + n;
    return base;
}

// 归还 [base, sp) 并清零 —— 清零是为了**不拖住 GC**：native 已经返回，这些引用不该再算根
static inline void vm_ffi_end(VM* vm, int base) {
    if (base < 0) return;
    if (base > vm->ffi_args_sp) base = vm->ffi_args_sp;
    for (int i = base; i < vm->ffi_args_sp; i++) {
        vm->ffi_args[i] = val_null();
    }
    vm->ffi_args_sp = base;
}

// 把栈顶**收缩**到 new_sp，并清零被弹出的槽位（2026-10-31）
//
// 为什么必须清零：GC 是**保守式**的 —— `stack[0..sp)` 里任何"看起来像对象指针"的
//   8 字节都被当成存活引用。原来批量回退（`vm.sp = base` / `vm.sp -= nargs`）只挪指针
//   不清值，残留的实参/临时值就把已死的大对象**永久判活**。
//   实测症状：分片下载每片造一个 1MB 临时串（`ffi.read_string_n`），
//     20 片下来 working_set 稳定 +20MB，每片都 `_gc()`（Major）也一点不降 ✗
//   native 调用的传参正是这条路径：push 参数 → native 取 → `vm.sp = base` 收尾。
//
// 只收缩不扩张：new_sp > vm->sp 时保持原样（避免误用把脏值留在新扩出的区间里）。
static inline void vm_stack_drop(VM* vm, int new_sp) {
    if (new_sp < 0) new_sp = 0;
    if (new_sp >= vm->sp) return;
    for (int i = new_sp; i < vm->sp; i++) {
        vm->stack[i] = val_null();
    }
    vm->sp = new_sp;
}

// ★ 2026-10-31：删掉 `vm_stack_push_fast` / `vm_stack_pop` / `vm_stack_pop_fast` /
//   `vm_stack_peek` / `vm_stack_peek_fast` —— 它们全是**栈式 VM 时代的遗留**：
//   现在的解释器是**寄存器式**，操作数是 `frame->locals[]` + 编译期分配的寄存器下标，
//   不走"压栈/弹栈"这条路（实测这五个函数**零调用点**）。
//   上面那个 `vm_stack_push` 仍有 23 处在用（native 调用、模块初始化等少量场合），保留 ✓

// Native 函数注册
// min_arity/max_arity: 当 arity == NATIVE_ARITY_VARARG（可变参数，值是 **-200**）时，指定最小/最大
//   允许实参个数（NATIVE_ARITY_ANY = 不限）；定长注册忽略这两项。
// ⚠ 判据写哨兵本身或 `< 0`，**别写 `== -1`**（可变参数不是 -1 ⇒ 会恒假；2026-10-02 踩过）
// 注册全局内置函数（**唯一入口**；规格用 NATIVE_FIXED / NATIVE_FIXED_NONE / NATIVE_VARARG）
void vm_register_native(const char* name, NativeFn function, TypeKind return_type,
                        TypeKind return_element_type, NativeParamSpec params);
TypeKind vm_get_native_return_type(const char* name);

// IO 模块初始化
void io_init_globals(void);

// ============================================================================
// 模块系统 API
// ============================================================================

// 创建模块对象
ObjModule* module_new(const char* name);

// 创建模块帧
ModuleFrame* module_frame_new(ObjModule* module);

// 进入模块帧
void module_frame_enter(ModuleFrame* frame);

// 退出模块帧
void module_frame_exit(void);

// 当前模块帧所属的模块（不在模块 init 中时返回 NULL）
// 供 OP_DEFINE_* 记录类型定义的"声明来源"（跨模块同名检测，见 docs 的 S2）
ObjModule* module_frame_current_module(void);

// 获取当前模块帧中的变量
Value module_get_var(int index);

// 设置当前模块帧中的变量
void module_set_var(int index, Value value);

// ★ 2026-11-15：模块级 var 的**跨堆写入现场诊断**（模块名 / 槽位 / 两个线程序号，
//   每条线程只提示一次）。2026-12-07 起它不再"独自处理"：
//   可晋升类型走 module_prepare_var_write 的深拷贝；不能晋升的类型先打印本诊断、再抛错。
void module_warn_cross_heap_write(ObjModule* mod, int slot, Value value);

// ★ 2026-12-07：模块级 var 跨堆写入的**晋升写屏障**（根治"线程退出后槽里悬空"）。
//   三个写入点都要接：OP_SET_MODULE_VAR（模块内 `g = v`）、
//   OP_INDEX_SET 的 OBJ_MODULE 分支（跨模块 `m.g = v`）、module_set_var（C API）。
//   子线程写"本线程堆上的对象"时，先把值深拷贝到堆外 frozen 共享区（引用计数永久持有），
//   再把副本写进共享槽 ⇒ 线程 join/GC 之后槽里的值仍然有效；不能安全晋升的类型直接报错。
//   返回 1 = 可以写入（*out 为实际写入值）；0 = 失败（当前 VM 已登记异常，调用方**不要**写槽）。
int module_prepare_var_write(ObjModule* mod, int slot, Value value, Value* out);

// 确保模块变量数组容量
int module_ensure_var_capacity(int slot);

// ============================================================================
// `thread_local var`（每线程一份的模块级变量，2026-11-15）
// ----------------------------------------------------------------------------
// 语言表面：`thread_local var g: Dict = {}` —— 每个线程各一份，首次访问按声明初值新建。
// 实现：值不在 ObjModule.globals（那是全线程共享的同一份槽），而在 **VM.tls_slots** 里；
//   模块只保存"这个槽是 thread_local + 默认值怎么建"（TlsSlotInfo），运行时按
//   TlsSlotInfo.tls_id 索引**当前线程**的数组。
// ============================================================================

// 默认值的种类（别的线程首次访问时按它新建）
enum {
    TLS_DEF_NULL = 0,
    TLS_DEF_INT,
    TLS_DEF_FLOAT,
    TLS_DEF_BOOL,
    TLS_DEF_STRING,
    TLS_DEF_ARRAY,   // 每线程新建**空数组**（不能跨堆共享同一个对象）
    TLS_DEF_DICT     // 每线程新建**空字典**
};

// 登记一个 thread_local 槽（OP_TLS_DECL 执行时调用，模块顶层、主线程一次）。
//   init 是本线程（= 执行声明的那一个）的初值，同时决定"别的线程的默认值怎么建"。
//   返回全局槽位号；失败返回 -1（已报运行期错误）。
int module_tls_declare(ObjModule* mod, int slot, Value init);

// 读 / 写某个 thread_local 槽的**本线程**值（首次访问按默认值初始化）。
Value module_tls_get(VM* vm, ObjModule* mod, int slot);
void module_tls_set(VM* vm, ObjModule* mod, int slot, Value value);

// 该模块槽是否是 thread_local（是则给出 tls_id）；不是返回 -1。
static inline int module_tls_id_of(ObjModule* mod, int slot) {
    if (!mod || !mod->tls_slots || slot < 0 || slot >= mod->tls_slot_cap) return -1;
    return mod->tls_slots[slot].tls_id;
}

// 模块函数定义
void module_define_func(int index, Value func);

// 获取模块函数
Value module_get_func(int index);

// ============================================================================
// 调试功能（VM 独立运行时不需要，通过 LENO_VM_ONLY 条件编译排除）
// ============================================================================

#ifndef LENO_VM_ONLY
int disassembleInstruction(Chunk* chunk, int offset);
void disassembleChunk(Chunk* chunk, const char* name);
// ★ 2026-12-21：反汇编调试名字表（只影响 --debug-out 的可读性，不改字节码格式）
void dbg_register_slot_names(Chunk* chunk, Scope* root);
void dbg_register_module_names(Chunk* chunk, ObjModule* module);
void debugPrintStack(Value* stack, int sp);
#endif // LENO_VM_ONLY

// ============================================================================
// 协程系统 API
// ============================================================================

// 获取当前正在执行的协程（NULL 表示主线程）
ObjCoroutine* vm_current_coroutine(void);

// 检查当前是否在 async 函数中
int vm_in_async_context(void);

// 挂起当前协程，等待 Future
void vm_suspend_coroutine(ObjFuture* future);

// 恢复协程执行
void vm_resume_coroutine(ObjCoroutine* co, Value result);

// 使用指定的 VM 执行协程（供子线程使用）
int vm_run_coroutine_with_vm(ObjCoroutine* co, VM* vm_ptr);

// 包装函数：主线程使用全局 vm
int vm_run_coroutine(ObjCoroutine* co);

#endif // LENO_VM_H
