#ifndef LENO_CODEGEN_INTERNAL_H
#define LENO_CODEGEN_INTERNAL_H

#include "include/lenolang.h"
#include "include/leno_ast.h"
#include "include/leno_semantic.h"
#include "include/native.h"
#include "include/leno_codegen.h"
#include <stdlib.h>
#include <string.h>
#include <limits.h>

// 前向声明模块加载函数
extern char* read_module_file(const char* file_path, const char* current_file);
extern void extract_module_exports(const char* source, char exports[][64], int* count);
extern ObjModule* load_module_file(const char* file_path, const char* current_file, const char* alias_name);

// 前向声明 - 类型推断（用于 struct 方法调用）
TypeInfo* infer_expr_type(Semantic* s, Ast* ast);
// 字段名 → 字段索引（semantic 的**唯一实现**，三级解析：作用域 → 全局定义表 → 导入模块符号表）。
// 只在名字确实是该 struct 的**字段**时把 *out_field_index 填成 ≥0（方法名不会命中）
// ⇒ 正是"发特化字段指令"需要的那个前提（见 codegen_expr.c 的 struct 字段读分支）。
TypeInfo* infer_field_type(Semantic* s, TypeInfo* obj_type, const char* field_name, int* out_field_index);

// ============================================================================
// 寄存器式 codegen 核心接口
// ============================================================================

// 表达式生成：结果写入指定寄存器 dst
void gen_expr_to(CodeGen* gen, Ast* ast, int dst);

// 表达式生成：借一个临时寄存器，返回寄存器号（调用方负责 reg_free）
int gen_expr(CodeGen* gen, Ast* ast);

// 语句生成
void gen_stmt(CodeGen* gen, Ast* ast);
void gen_block(CodeGen* gen, Ast* ast);
void gen_if(CodeGen* gen, Ast* ast);
// want_value=1（表达式位置）时结果写入 dst；want_value=0 时 dst 被忽略（传 -1）
void gen_if_ex(CodeGen* gen, Ast* ast, int want_value, int dst);

// 函数生成
void gen_func(CodeGen* gen, Ast* ast);

// 模块语句生成
void gen_stmt_module(CodeGen* gen, Ast* ast);
void gen_block_module(CodeGen* gen, Ast* ast);

// 赋值相关
void gen_assign(CodeGen* gen, Ast* ast);
void gen_compound_assign(CodeGen* gen, Ast* ast);
// 裸索引赋值（AST_INDEX_ASSIGN）：dst >= 0 时结果写入 dst，dst < 0 表示丢弃
void gen_index_assign(CodeGen* gen, Ast* ast, int dst);

// 导入
void gen_import_inline(CodeGen* gen, Ast* ast);

// 类型检查 / 安全转换（就地作用于 R[reg]，定义在 codegen_expr.c）
void emit_type_check_to(CodeGen* gen, int reg, TypeInfo* t, int line);
void emit_as_cast_to(CodeGen* gen, int reg, TypeInfo* t, int line);

// --- 表达式内部函数（定义在 codegen_expr.c） ---
void gen_binop(CodeGen* gen, Ast* ast, int dst);
void gen_unary(CodeGen* gen, Ast* ast, int dst);
void gen_call(CodeGen* gen, Ast* ast, int dst);
// 多返回值调用：结果连续落在 R[返回的 base] .. +nresults-1（调用方负责 reg_free_block）
int gen_call_multi(CodeGen* gen, Ast* ast, int nresults, int line);
void gen_interp_string(CodeGen* gen, Ast* ast, int dst);
void gen_module_access(CodeGen* gen, Ast* ast, int dst);
// 跨模块写导出变量（N1 写侧）：`m.x = v` ⇒ 写穿到 module->globals（见实现处说明）
void gen_module_member_set(CodeGen* gen, Ast* target, Ast* value, int value_reg, int line);
// 跨模块 .leno 调用的公共准备（模块对象 + callee + 实参 + 默认参数补齐）
//   返回 base，*out_expected 回填实参个数；调用方自己 emit_call + reg_free_block
int gen_module_call_prep(CodeGen* gen, Ast* mcall, int nresults, int* out_expected);
void gen_module_call(CodeGen* gen, Ast* ast, int dst);
void gen_struct_init(CodeGen* gen, Ast* ast, int dst);
void gen_safe_access(CodeGen* gen, Ast* ast, int dst);
int emit_jmp_if_true_ex(CodeGen* gen, int a, int line);

// ============================================================================
// 寄存器式 emit 函数声明（定义在 codegen_emit.c）
// ============================================================================

void emit_reg_iABC(CodeGen* gen, OpCode op, int a, int b, int c, int line);
void emit_reg_iABx(CodeGen* gen, OpCode op, int a, int bx, int line);
void emit_reg_iAsBx(CodeGen* gen, OpCode op, int a, int sbx, int line);

// 装载
void emit_loadk_to(CodeGen* gen, int dst, int const_idx, int line);
void emit_loadi_to(CodeGen* gen, int dst, int imm, int line);
void emit_loadf_to(CodeGen* gen, int dst, double val, int line);
void emit_loadnil_to(CodeGen* gen, int dst, int line);
void emit_loadtrue_to(CodeGen* gen, int dst, int line);
void emit_loadfalse_to(CodeGen* gen, int dst, int line);
void emit_mov(CodeGen* gen, int dst, int src, int line);

// ★ 2026-11-10（P3）：字段访问统一入口 —— 字段索引 ≤255 发 4 字节老指令，
//   >255 自动改发「宽索引 opcode + EXTRAARG(24 位)」。**所有**字段读写都必须走这里，
//   别再直接 reg_encode_iABC(…, OP_GET_FIELD, …) —— 那会把索引截断成 8 位（编译期就报错，
//   但报错信息会指到"寄存器号"，人会被带偏；2026-11-04 已经为此修过一次文案）。
void emit_field_op(CodeGen* gen, OpCode op, int a, int b, int field_idx, int line);

// ★ 2026-11-11（Ptr 复查）：发"规格版"指令（4 字节头 + 自定界类型规格）。
//   目前用于 OP_SET_PTR_SPEC（Ptr 元素类型是复合类型时，如 `Ptr[Ptr[u8]]`）。
void emit_type_spec_op(CodeGen* gen, OpCode op, int reg, TypeInfo* t, int line);

// ★ 2026-11-15：单独写出一棵**自定界类型规格**（不带指令头）。
//   `OP_STRUCT_DEF` 的 ARRAY / DICT 字段用它带"完整声明类型树"（容器套容器），
//   供 `jsons.fill` 逐层转换。格式与 OP_TYPE_CHECK_SPEC 完全同一份（长度用 type_spec_size 算）。
void cg_emit_type_spec(CodeGen* gen, TypeInfo* t, int line);

// Ptr[T] 的元素类型标注（唯一发射点）：标量 → OP_SET_PTR_ELEM_TYPE，
// 复合（Ptr/Array/Dict/Struct…）→ OP_SET_PTR_SPEC（带完整子树）。
void emit_ptr_elem_annotation(CodeGen* gen, int reg, TypeInfo* elem, int line);

// `Ptr[T][i]` 下标特化指令的选择（**唯一实现**，读写两处共用）：
//   读 → OP_INDEX_PTR_F32 / _I32 / _U8；写 → OP_INDEX_SET_PTR_*。
//   返回 (OpCode)-1 表示该元素类型没有特化（调用方回落通用 OP_INDEX / OP_INDEX_SET）。
OpCode ptr_index_op_for_kind(TypeKind elem);
OpCode ptr_index_set_op_for_kind(TypeKind elem);

// ★ 2026-11-09：局部量槽位自检（防"符号 kind 退化"整类 bug，实现与原因见 codegen_emit.c）
//   读/写局部量之前都调一次：index 若是"模块/全局槽位号"被误当成寄存器号，这里当场报编译错误。
void cg_check_local_slot(CodeGen* gen, const SymRef* ref, const Ast* ast);

// 全局变量
void emit_getglobal_to(CodeGen* gen, int dst, int slot, int line);
void emit_setglobal(CodeGen* gen, int src, int slot, int line);
void emit_defglobal(CodeGen* gen, int src, int slot, int line);
void emit_getglobalfunc_to(CodeGen* gen, int dst, int slot, int line);
void emit_defglobalfunc(CodeGen* gen, int src, int slot, int line);

// upvalue / 闭包
void emit_getupval_to(CodeGen* gen, int dst, int idx, int line);
void emit_setupval(CodeGen* gen, int src, int idx, int line);
void emit_close(CodeGen* gen, int a, int count, int line);
void emit_closure_to(CodeGen* gen, int dst, int func_const_idx, int line);

// 算术
void emit_add(CodeGen* gen, int dst, int b, int c, int line);
// 字符串自追加（iABC，C 未用）：R[dst] = R[dst] + R[b]，可原地（见 OP_STR_APPEND 说明）
void emit_str_append(CodeGen* gen, int dst, int b, int line);
void emit_sub(CodeGen* gen, int dst, int b, int c, int line);
void emit_mul(CodeGen* gen, int dst, int b, int c, int line);
void emit_div(CodeGen* gen, int dst, int b, int c, int line);
void emit_mod(CodeGen* gen, int dst, int b, int c, int line);
void emit_neg(CodeGen* gen, int dst, int b, int line);
void emit_not(CodeGen* gen, int dst, int b, int line);

// int 特化
void emit_add_int(CodeGen* gen, int dst, int b, int c, int line);
void emit_sub_int(CodeGen* gen, int dst, int b, int c, int line);
// 立即数版加减（imm ∈ [-128,127]）：R[dst] = R[b] ± imm
void emit_add_int_imm(CodeGen* gen, int dst, int b, int imm, int line);
void emit_sub_int_imm(CodeGen* gen, int dst, int b, int imm, int line);
void emit_lt_int_imm(CodeGen* gen, int dst, int b, int imm, int line);
void emit_gt_int_imm(CodeGen* gen, int dst, int b, int imm, int line);
void emit_le_int_imm(CodeGen* gen, int dst, int b, int imm, int line);
void emit_ge_int_imm(CodeGen* gen, int dst, int b, int imm, int line);
void emit_call_global(CodeGen* gen, int base, int nargs, int slot, int line);
void emit_mul_int(CodeGen* gen, int dst, int b, int c, int line);
void emit_neg_int(CodeGen* gen, int dst, int b, int line);

// float 特化
void emit_add_f(CodeGen* gen, int dst, int b, int c, int line);
void emit_sub_f(CodeGen* gen, int dst, int b, int c, int line);
void emit_mul_f(CodeGen* gen, int dst, int b, int c, int line);
void emit_div_f(CodeGen* gen, int dst, int b, int c, int line);
void emit_neg_f(CodeGen* gen, int dst, int b, int line);

// 比较
void emit_eq(CodeGen* gen, int dst, int b, int c, int line);
void emit_lt(CodeGen* gen, int dst, int b, int c, int line);
void emit_gt(CodeGen* gen, int dst, int b, int c, int line);
void emit_le(CodeGen* gen, int dst, int b, int c, int line);
void emit_ge(CodeGen* gen, int dst, int b, int c, int line);
void emit_neq(CodeGen* gen, int dst, int b, int c, int line);
void emit_lt_int(CodeGen* gen, int dst, int b, int c, int line);
void emit_gt_int(CodeGen* gen, int dst, int b, int c, int line);
void emit_le_int(CodeGen* gen, int dst, int b, int c, int line);
void emit_ge_int(CodeGen* gen, int dst, int b, int c, int line);
void emit_eq_int(CodeGen* gen, int dst, int b, int c, int line);

// 位运算
void emit_bitand(CodeGen* gen, int dst, int b, int c, int line);
void emit_bitor(CodeGen* gen, int dst, int b, int c, int line);
void emit_bitxor(CodeGen* gen, int dst, int b, int c, int line);
void emit_bitnot(CodeGen* gen, int dst, int b, int line);
void emit_shl(CodeGen* gen, int dst, int b, int c, int line);
void emit_shr(CodeGen* gen, int dst, int b, int c, int line);
void emit_ushr(CodeGen* gen, int dst, int b, int c, int line);

// 类型转换
void emit_cast_float(CodeGen* gen, int dst, int b, int line);
void emit_cast_int(CodeGen* gen, int dst, int b, int line);
void emit_cast_string(CodeGen* gen, int dst, int b, int line);
void emit_is_null(CodeGen* gen, int dst, int b, int line);
// 区间 case 的类型守卫（2026-11-03）：非数值 ⇒ false，调用方据此跳过该 case
void emit_is_num(CodeGen* gen, int dst, int b, int line);

// 字符串拼接
void emit_strcat(CodeGen* gen, int dst, int b, int c, int line);

// 跳转
int emit_jmp(CodeGen* gen, int line);
int emit_jmp_if_false(CodeGen* gen, int a, int line);
// 「比较 + 条件跳转」融合（T10-①）：返回跳转偏移回填位置（失败返回 -1 ⇒ 走原路径）
//   want_true = 0：比较为**假**则跳（if / while 入口用，与 JMP_IF_FALSE 同向）
//   want_true = 1：比较为**真**则跳（while 回边用 —— 这样回边不必再跟一条独立 OP_JMP）
int emit_cmpjmp(CodeGen* gen, OpCode op, int a, int b, int is_imm, int want_true, int line);
int try_emit_cmpjmp(CodeGen* gen, Ast* cond, int want_true, int line);
// 「and 链」条件的**逐侧**融合（⑤-ae）：`a and b [and c …]` 的每个侧条件各自融成一条
// CMPJMP —— 每侧省掉它自己的那条 JMP_IF_FALSE，链尾也不再需要"整条链求值 + 一条 JMP"。
// 成功时把各侧的跳转回填位置写进 pos[] 并返回**侧数**（≥2）；不处理（不是 and 链 /
// 侧数超过 MAX_COND_JUMPS —— 此时**一条指令都还没发**）返回 0，调用方走原路径。
//   want_true = 0（`if` / `while` 入口）：pos[0..n-1] 全是"假则跳" ⇒ 统一回填到**假标签**
//   want_true = 1（`while` 回边）：pos[0..n-2] 是"假则跳"（回填到循环出口），
//     pos[n-1] 是"真则跳" ⇒ 回填到循环体（短路语义与原形态逐条一致）
#define MAX_COND_JUMPS 8
int gen_and_cond_jumps(CodeGen* gen, Ast* cond, int want_true, int* pos, int line);
// 把 and 链摊平成按求值顺序的侧列表（`(a and b) and c` 与 `a and (b and c)` 都给 a,b,c）；
// 成功返回侧数，不是 and 链时返回 1（sides[0]=cond），结构异常或超过 max 返回 0。
int flatten_and_sides(Ast* cond, Ast** sides, int max);
// for 容器迭代的条件融合（T13）：`idx < len(容器)` + 条件跳转（pre_inc ⇒ 先自增索引）
int emit_iter_cmpjmp(CodeGen* gen, int idx_reg, int obj_reg, int pre_inc, int want_true, int line);
// 位运算 / 移位的常量化形式（T14）：右操作数是常量表里的 K[const_idx]
void emit_bitop_k(CodeGen* gen, OpCode op, int dst, int lhs, int const_idx, int line);
// 语句位置的 `arr.add(x)` ⇒ OP_ARRAY_APPEND(need_result=0)（T10-②）成功返回 1
int try_emit_stmt_array_add(CodeGen* gen, Ast* e);
// 语句位置的 `i++`/`++i`/`i--`（局部量/参数）⇒ 只发 OP_INC/OP_DEC（省掉搬旧值的 MOV）
int try_emit_stmt_incdec(CodeGen* gen, Ast* e);
// 多字段累加融合：`s.cx + s.cy + ...`（同一对象的 float 字段）⇒ OP_ACC_FIELDS，成功返回 1
int try_emit_acc_fields(CodeGen* gen, Ast* ast, int dst);
// 写路径「直取变量寄存器」的配套判据（定义在 codegen_expr.c，供 codegen_stmt.c 的
// `arr[i] = v` / `obj.f = v` 复用）：
//   direct_local_reg —— 是普通局部变量/参数则返回它自己的寄存器号，否则 -1
//   ast_may_write_slot —— 该表达式是否会**改写**槽位 slot（保守：含调用/赋值一律返回 1）
int direct_local_reg(Ast* e);
int ast_may_write_slot(Ast* ast, int slot);
void emit_mul_int_imm(CodeGen* gen, int dst, int b, int imm, int line);
// 浮点有序比较特化（T10-④）
void emit_lt_f(CodeGen* gen, int dst, int b, int c, int line);
void emit_le_f(CodeGen* gen, int dst, int b, int c, int line);
void emit_gt_f(CodeGen* gen, int dst, int b, int c, int line);
void emit_ge_f(CodeGen* gen, int dst, int b, int c, int line);
int emit_jmp_if_true(CodeGen* gen, int a, int line);
void patch_jmp(CodeGen* gen, int pos);
void patch_jmp_to(CodeGen* gen, int pos, int target);
// 写入 2 字节 sBx 数据（OP_FOR_PREP / OP_FOR_LOOP 紧随指令的跳转偏移）
void patch_sbx_at(CodeGen* gen, int pos, int sbx);
void emit_loop(CodeGen* gen, int target, int line);
// END_TRY A=2：离开 finally 块（注销 try 注册 + 丢弃在飞异常，不跳转）——
//   finally 体内的 break/continue 用它收尾，见 codegen_stmt.c 的 AST_BREAK 说明
void emit_leave_finally(CodeGen* gen, int line);
// OP_FIN_GOTO：break/continue 穿过 try-finally 时先跑 layers 层 finally 再续跳（目标由 patch 回填）
int emit_fin_goto(CodeGen* gen, int layers, int line);

// 自增自减
void emit_inc(CodeGen* gen, int dst, int b, int line);
void emit_dec(CodeGen* gen, int dst, int b, int line);

// 调用 / 返回
void emit_call(CodeGen* gen, int a, int nargs, int nresults, int line);
void emit_call_native(CodeGen* gen, int dst, int name_const_idx, int nargs, int line);
void emit_return(CodeGen* gen, int a, int nresults, int line);
void emit_return_multi(CodeGen* gen, int a, int count_reg, int line);
void emit_tail_call(CodeGen* gen, int a, int nargs, int line);

// 常量表辅助
int make_constant(CodeGen* gen, Value value);

// 数组 add 操作生成（公共函数，供 codegen_stmt.c 检测表达式语句优化）
void gen_array_add(CodeGen* gen, Ast* receiver_ast, Ast* arg_ast, int need_result, int line);
void gen_array_add_by_symbol(CodeGen* gen, Symbol* var_sym, Ast* arg_ast, int need_result, int line);

// 按目标静态类型对**已求值到 reg 的值**补发规范化 CAST（与赋值/返回同口径）。
// 供字面量 / 容器写 / struct 初始化等"值落到静态类型已知的位置"复用。
void cg_cast_value_to(CodeGen* gen, TypeKind target_kind, Ast* value_ast, int reg, int line);
// 按声明类型生成初始化表达式（数组/字典字面量会逐元素转换到声明的元素/值类型）
void cg_gen_typed_initializer(CodeGen* gen, Ast* init, int dst, TypeInfo* vt);
// 取变量/形参表达式的声明类型（局部槽位表优先，回退符号表）；**返回借用指针，勿 type_free**
TypeInfo* cg_decl_type_of(CodeGen* gen, Ast* e);

// 工具函数声明
int bigint_str_fits_in_int32(const char* str);
int is_string_expr(Ast* ast);
int is_array_expr(Ast* ast);
int is_dict_expr(Ast* ast);
int is_var_expr(Ast* ast);
int is_number_expr(Ast* ast);

typedef struct {
    int has_main;
    int main_index;
} MainFuncInfo;

MainFuncInfo find_main_function(Semantic* sem);

#endif // LENO_CODEGEN_INTERNAL_H
