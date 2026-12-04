#ifndef SEMANTIC_INTERNAL_H
#define SEMANTIC_INTERNAL_H

#include "include/lenolang.h"
#include "include/leno_ast.h"
#include "include/leno_semantic.h"
#include "include/native.h"
#include "include/module_loader.h"
#include "include/module_symbol_table.h"
#include "include/leno_diag.h"      // 「没有方法」等诊断文案的单一事实来源 ✓
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

// ============================================================================
// 前置声明 - 类型推断
// ============================================================================
TypeInfo* infer_expr_type(Semantic* s, Ast* ast);

// 把表达式标成"语义错误占位"：根因（如"没有方法"）已经报过 ⇒ 下游
//   声明/返回/实参检查看到 TYPE_POISON 就跳过，避免级联诊断 ✓
void semantic_poison_expr(Ast* ast);
TypeInfo* infer_method_return_type(Semantic* s, TypeInfo* obj_type, const char* method_name,
                                   TypeInfo** call_type_args, int call_type_arg_count,
                                   AstList* call_args, int line, int column);

// 名字是否在「类型形参名列表」里 —— **影子判定**（方法级类型形参遮蔽 struct 级同名形参）的
//   唯一实现（2026-12-02）。泛型代入必须跳过被遮蔽的名字，否则接收者的实参先被代掉、
//   方法自己的显式实参无处可代 ⇒ 形参按 struct 的类型检查（把错的类型收下）。
int sem_name_in_list(const char* name, char** names, int count);

// 取**方法自己声明**的类型形参（排除语义阶段从 struct 注入的那份；见 leno_ast.h 的
//   type_params_from_struct）。返回 1 = 有自己的类型形参；0 = 没有（含注入的情况）。
int sem_method_own_type_params(Ast* func_def, char*** out_names, int* out_count);
TypeInfo* infer_field_type(Semantic* s, TypeInfo* obj_type, const char* field_name, int* out_field_index);

// cstruct **数组字段**查询（**唯一实现**，2026-11-11）：
//   expr 是 `x.arr` / `x[i].arr` 形态，且 arr 在 cstruct 定义里带维度（`u8 data[16]`）时，
//   返回维度（>0）并回填元素类型；否则返回 0（out_elem 不动）。
//   为什么需要：数组字段的**静态类型只有元素类型**（u8 → int），"是数组"这件事只在
//   cstruct 定义里 ⇒ 否则 `b.data.len()` 报「int 没有方法 len」、`int v = b.data[i]`
//   被判成 any。⚠ 必须查 **AST 定义**（运行期的 cstruct_def_find 在编译期是空的）。
//   ★ 2026-12-03（压测）：out_raw / out_dim 可空 —— out_raw 给**原始窄 kind**
//     （u8/i8/…，供"字面量写越界"检查），out_elem 是已映射成 Leno 类型的版本。
int sem_cstruct_array_field(Semantic* s, Ast* expr, TypeKind* out_elem,
                            TypeKind* out_raw, int* out_dim);

// cstruct 字段的位域宽度（0 = 非位域；唯一实现，2026-12-03 压测）。
//   宽度只存在 AST 的 cstruct 定义里（Symbol 的字段类型只剩 u32/i32）⇒ 字面量写越界检查回 AST 找。
int sem_cstruct_field_bit_width(Semantic* s, const char* cstruct_name,
                                const char* field_name, int* out_width);
// 「struct 有没有这个方法」的唯一判据（2026-10-28）：func_table 的 "Struct::method"（含跨模块
//   占位符）+ struct 定义 AST 的 methods[]。给"成员方法当函数值取"那类检查用
//   （`h.track_row_like` 在访问器与推断两条路上都要判，见 LenoDocsSrc/site/待修_编译与语义问题.html §3）
int semantic_struct_has_method(Semantic* s, const char* struct_name, const char* method_name);
// 报错增强用：`name` 是本编译单元里哪个 struct 的方法名（没有 ⇒ NULL）。
//   给"裸写成员方法名当值"的未定义变量诊断补一条能看懂的出路说明（§3）
const char* semantic_method_owner(Semantic* s, const char* name);

// ★ 多类型 case（`case is A, B { … }`）里访问字段 ⇒ 编译期拦下（实现见 semantic_type.c ✓）
//   为什么：窄化只按**第一个类型** ⇒ 字段下标按它取；下标在各类型间不一致时，运行期会
//   越界崩溃或静默读到别的字段 ✗（LenoMusic 实测；由来与取舍见 SemUnionNarrow 的说明块 ✓）
//   两处都要调（字段下标有两条赋值路径）：visit_field_access.inc + semantic_type.c 的推断分支 ✓
//   文案两处一致 ⇒ 编译器按文案去重 ⇒ 用户只看到一条 ✓
void semantic_check_union_field(Semantic* s, Ast* ast);

// ★ 2026-11-20：字段**改名**的迁移提示（实现见 semantic_type_utils.c）——
//   「struct 没有字段 'x'」这个报错有两处入口（访问器 / 类型推断），两处都**先问它**：
//   返回非 NULL 就改报这一句（点明新名字与换算），否则走通用文案 + 相似名 ✓
const char* semantic_renamed_field_hint(const char* type_name, const char* field_name);

// ★ pri：私有成员的字段访问检查（实现见 semantic_visit_ast.c ✓）
//   非 static：semantic_type.c 的 infer_expr_type 里也要调它 ——
//   因为只有那里跑得够晚，导入模块的符号表才**已经懒加载** ✓（实测早查会拿到 NULL ✗）
void pri_check_field_access(Semantic* s, Ast* ast, TypeInfo* obj_type, const char* field_name);

// ★ pri：私有**方法**的调用检查（实现见 semantic_visit_ast.c ✓）
//   非 static：semantic_type.c 处理 `obj.method()` 时也要调它 ✓
void pri_check_method_access(Semantic* s, Ast* ast, TypeInfo* obj_type, const char* method_name);

// 递归把类型树里的"名字其实是 face/enum 的 TYPE_STRUCT"纠正过来（含 Array/Dict/Ptr 的实参）。
// **唯一实现**：`is`/`as`、守卫类型、switch case 的匹配类型都调它 —— 因为 v3.2.2 起
// 嵌套实参的名字会被带进运行期做名字校验，漏修就是"拿 struct 名字比 face 实例"⇒ 误判。
void resolve_type_names(Semantic* s, TypeInfo** type_ptr);

// native struct 兜底判据（v3.2.5）：`DirEntry` / `DirInfo` 这类名字由 native 模块用
//   `native_register_struct_spec()` 声明（见 leno_types.h），**不在符号表里**（native 模块
//   没有 sym_table）⇒ 类型名校验会判成"未定义的类型"，于是只能 `var d = dirs.stat(p)`，
//   不能写 `DirInfo d = dirs.stat(p)` / `Array[DirEntry] w = dirs.walk(p)`。
// 本函数回答"这个名字是不是已注册的 native struct"（**唯一来源**：`native_find_struct_spec`，
//   与字段解析、运行期 ObjStructDef 同源）⇒ 是则视作合法 struct 类型（TYPE_STRUCT + 名字）。
// 调用点（四处"查不到就报未定义"的校验）：变量声明（有/无初始化各一处）、函数参数与返回
//   （check_undefined_type，泛型实参也走它）、脚本 struct 的字段类型。
int semantic_native_struct_known(const char* name);

// 把模块符号表里的一条 struct/cstruct 符号，按完整精度搬进当前作用域的符号
// （字段类型 + 泛型参数）。这是"怎么把模块里的 struct 字段搬进当前作用域"的**唯一实现**：
// 此前 AST_USE 与 import_type_deps 各写一遍，后者丢嵌套泛型（详见 semantic_type_utils.c）。
void semantic_attach_struct_fields(Symbol* sym, const ModuleStructSymbol* ssym);

// 把一条 **native 类型规格**导入当前作用域 —— 语义上的 `use <module>.<Type>`（2026-09-27）。
// native 模块没有 sym_table（字段表在 native 类型规格注册表里）⇒ 与 semantic_attach_struct_fields
// 是**两条通道**、但目标一致：当前作用域里出现一个可用的 struct 符号。
// 返回 1 = 已导入（含"同名同类型 ⇒ 静默跳过"）；0 = 同名冲突（文案由调用方决定）。
int semantic_import_native_type(Semantic* s, const NativeStructSpec* spec);

// 把模块符号表里的一条 struct/cstruct 符号**完整注册**进当前编译：
// 全局 struct_def（含泛型参数/方法名/impl）+ 方法占位符注册到 func_table
// （带 param_types / type_params / 返回泛型实参 —— 泛型替换靠它）。
// 这是这件事的**唯一实现**：此前 AST_USE 与 import_type_deps 各写一份，后者贫到
// 泛型方法经那条路会**静默跳过类型检查**（详见 semantic_type_utils.c 的说明）。
void semantic_register_struct_from_module(Semantic* s, const ModuleStructSymbol* ssym);
// 跨模块 extend：把扩展模块登记的方法挂成 "类型::方法" 占位符（2026-11-02）
//   line/column = 触发本次登记的 import 语句位置（跨模块重名报错落在这一行）
void semantic_register_extends_from_module(Semantic* s, const ModuleSymbolTable* table,
                                          int line, int column);

// Array 风格回调（map/filter/sort/reduce）的回调签名校验（唯一实现，2026-12-02 压测）。
//   elem_type = 接收者数组的**元素类型**；call_args/cb_index = 整个实参表 + 回调所在下标。
//   只查元素位置（sort 两处、reduce 第 2 个）、reduce 的累加器位置与 index 位置
//   （必须是 int），any / 泛型 / face / enum 一律跳过（宁漏不误报）。
void semantic_check_array_callback_params(Semantic* s, const char* method_name,
                                          TypeInfo* elem_type, AstList* call_args,
                                          int cb_index, int line, int column);

// cstruct 窄整数类型（u8/i8/u16/i16/u32/i32）的合法范围（唯一实现，2026-12-03 压测）。
//   标量字段写（`t.a = 300`）与数组字段元素写（`buf.data[0] = 300`）共用；
//   返回 1 = 已填写 lo/hi/tn（tn 是 "u8" 这类源码类型名），0 = 该类型不检查。
int sem_cstruct_int_range(TypeKind k, long long* lo, long long* hi, const char** tn);

// 无比较器的 `sort()`：元素是对象类（struct/face/Array/Dict/函数/指针/bool…）时，
//   运行期 value_compare_for_sort 对所有同类元素都判「相等」⇒ 数组原样不动。
//   静态报错（2026-12-03 压测）；只有数字/字符串/enum（运行期 int）有内置顺序。
void semantic_check_bare_sort(Semantic* s, TypeInfo* elem_type, int line, int column);

// `Array.sum()` 的元素类型必须是数字（唯一实现，2026-12-03 压测）。
//   运行期 arr_sum 只接受 int/bigint/float，其它会抛「sum 只能用于数字数组」⇒ 编译期先拦。
void semantic_check_array_sum(Semantic* s, TypeInfo* elem_type, int line, int column);

// 「函数类型的**值**被调用」的实参校验（唯一实现，2026-12-02 压测）。
//   label 由调用方拼好（如 `函数值 'g'` / `函数类型字段 'cb'`）。
void semantic_check_callable_value_args(Semantic* s, TypeInfo* fn_type, const char* label,
                                        AstList* args, int line, int column);

// `threads.start(f, a1, …)` / `threads.parallel_for(n, f)` 的**回调实参类型**校验
//   （唯一实现，2026-12-03 压测）。
//   threads.start：第 1 实参是函数值，其余按它的形参类型逐位比（只比两边都有的位置；
//     arity 不符由运行期 threads_check_entry 大声报，无需编译期重复）。
//   threads.parallel_for：回调第 1 个形参必须能接收 int（循环下标）。
//   签名推不出（非 TYPE_FUNCTION / 无 param_types）/ 形参是 any/泛型 ⇒ 跳过（宁漏不误报）。
void semantic_check_thread_start_args(Semantic* s, AstList* call_args, int line, int column);
void semantic_check_parallel_for_cb(Semantic* s, AstList* call_args, int line, int column);

// 泛型 struct 的 `is`/`as` **静默陷阱**判定（唯一实现，2026-12-03 压测）。
//   运行期 struct 只按名字比对、不区分泛型实参 ⇒ `Box[int] 的值 is Box[string]` 恒真、
//   `as Box[string]` 恒成功。返回 1 仅当静态可判定"同 base 名、具体实参不同"（宁漏不误报）。
int semantic_generic_struct_args_conflict(TypeInfo* a, TypeInfo* b);

// `==` / `in` 的「跨类型恒不相等」判据（唯一实现，2026-12-03 压测）。
//   两侧静态类型都具体且不属于同一可互比组 ⇒ 返回 1（== 恒 false / in 恒 false）；
//   数值/bool 互比、enum 视作 int 都算可互比；any/face/Ptr/泛型等一律放行（宁漏不误报）。
int sem_kinds_definitely_unequal(TypeInfo* a, TypeInfo* b);

// 目标类型是否"天然接受 null"（可空 / any / 泛型 / 句柄类 ⇒ 1；非空值类型 ⇒ 0）。
//   可空流诊断的共用判据（原 static 于 semantic_visit_ast.c，2026-12-03 压测暴露给
//   semantic_type.c 的 as 收窄诊断复用，避免复制句柄清单导致两处口径漂移）。
int type_null_literal_ok(TypeInfo* t);

// 跨模块 struct 方法的实参检查（**唯一实现**）：方法调用的实参检查在本仓有两份拷贝，
// 两份都只在本编译单元的 root AST 里找 struct 声明 ⇒ 跨模块时整块跳过。
// 本函数改用 semantic_register_struct_from_module 注册的**方法占位符**（key = "Struct::method"）
// 做"参数过多 + 逐参类型"检查（不查参数不足：占位符不记默认值个数）。
// receiver_type：调用点的**接收者静态类型**（可空）。泛型 struct 的 `Box[SongRow]` 要把
//   形参里的 `Array[T]` 代入成 `Array[SongRow]` 再判 —— 否则含 T 的位整位跳过，
//   `b.put([row])`（row 是 Array[string]）会编过、运行期才炸（2026-12-02 M15 同款）。
// 返回：1 = 按占位符检查过；0 = 没有占位符。
int semantic_check_method_args_from_placeholder(Semantic* s, const char* struct_name,
                                                const char* method_name, AstList* args,
                                                int line, int column, TypeInfo* receiver_type,
                                                TypeInfo** explicit_type_args,
                                                int explicit_type_arg_count);

// 类型树里含**未约束的类型形参**（TYPE_GENERIC_PARAM）？
//   ★ 2026-12-02（M15，`.lenosymc` v51）：跨模块参数检查要按 `ModuleFuncSymbol::param_type_infos`
//   的**完整类型**判（`Array[srow.SongRow]` 的元素名只有它带得过来），但泛型函数的形参
//   （`Array[T]`、`Dict[K, V]`）在调用点没做类型实参代入 ⇒ 拿占位符比真类型必然误报 ✗
//   ⇒ 这棵类型树里只要有一处占位符就整位跳过（宁漏不误报，与既有保守闸门同口径）。
int semantic_type_has_placeholder_param(TypeInfo* t);

// 跨模块实参检查专用的**宽松**兼容判据（`semantic_type_has_placeholder_param` 的姊妹）：
//   与 type_is_compatible 的差别只有一处 —— **任一位置是 any 就当"未知"放行**，
//   包括函数类型的返回/参数位（闭包箭头体的返回类型常被推成 any）。
//   为什么需要：跨模块调用点的实参类型来自 AST 推断，比同文件更容易退化（实测
//   `(Widget c, Theme ct) => applyThemeWidget(c, ct)` 推成 `func(...):any`，而形参是
//   `func(...):void` ⇒ 严格比较会误报合法代码；原跨模块路径**完全不查**，所以放宽不更差）。
//   Array 的 "Array[any] ↔ 具体元素数组" 规则仍按 type_is_compatible 的口径，不放宽。
int semantic_type_compatible_loose(TypeInfo* want, TypeInfo* got);

// `format` 字面量格式串的对账（**唯一实现**，2026-11-22 抽出）：裸调 `format(...)` 与
// 模块调 `strings.format(...)` 共用 ⇒ 两种形态的 WARN_FORMAT_SPEC / WARN_FORMAT_TYPE 一致。
// `args->items[0]` 必须是格式串**字面量**，其余是实参；不是字面量时整条放弃（不猜）。
void semantic_check_format_literal(Semantic* s, AstList* args, int line, int column);

// 「未定义的类型」提示（**唯一实现**，2026-10-10 加 / A 组第 4 条）：去**已导入模块**的
//   符号表里按名字找（struct/face/enum/别名/clib ✓）⇒ 命中就写清「它其实是模块 'X' 导出的
//   某类 ⇒ 请补 `use X.名字`」✓；找不到才退回泛泛提示 ✓。
//   为什么要共享：这句话在本仓有**七处拷贝** ✗（实测：visit_var.inc 四处 / visit_type_def.inc 一处 /
//   semantic_visit_func.c 一处 / visit_module.inc 一处）⇒ 各写各的必然改漏 ✓。buf 写成"（…）"（含括号 ✓）
//   ⇒ 调用方直接 `snprintf(msg, …, "未定义的类型: %s%s", type_name, hint)` 即可 ✓。
void semantic_undefined_type_hint(Semantic* s, const char* type_name, char* buf, size_t size);

// 跨线程传值：**编译期拦截"确定是 cstruct"的实参**（2026-10-10 加 / 2026-10-12 收窄）。
//   `threads.start(f, a1, …)` 的跨线程实参支持 标量 / string / Array / Dict / struct（深克隆 ✓）
//   与 Channel（按引用 ✓）；**只有 cstruct**（裸 C 内存）与其它不可克隆类型会被运行期拦下 ✓。
//   本函数把它**提前到编译期** ✓：只拦"静态类型确定为 cstruct"的实参 ✓（`any` 放行 ✓）。
//   ★ 2026-10-12（TH1）：struct 已从名单摘掉（运行期能给 struct 深克隆了 ✓，
//     静态拦它成了误报 ✗）；face 的运行期表示就是 struct 实例 ⇒ 一并放行 ✓。
//   返回：报了几处。
int semantic_check_cross_thread_args(Semantic* s, AstList* args, int line, int column);

// 方法不存在时的**分级提示**（**唯一实现**，2026-10-10 加 / A 组第 7 条）：
//   ① `slice*` ⇒ 切片提示（`arr[start:end]` ✓ **有意优先** ✗ 见实现的说明 ✓）；
//   ② 否则给相似名（`startsWith` ⇒ `starts_with` ✓）；③ 都没有 ⇒ 空串。
const char* semantic_no_such_method_hint(TypeInfo* type, const char* method_name);

// `not` 的优先级陷阱（WARN_NOT_PRECEDENCE，2026-10-10 加）：表达式里写 `not x is T` ⇒
//   实际是 `(not x) is T` ✗（结果常相反 ✓ 实测 x = 42：false ✗ vs `not (x is T)` = true ✓）。
//   kind = 0 表示 `is`（类型检查 ✓）、1 表示 `in` / `not in`（成员测试 ✓）。
//   ⚠ 只查这两类 + 只在 **语义 visit** 调用（infer 会重复喷 ✗ 见实现处的说明 ✓）。
void semantic_check_not_precedence(Ast* operand, int line, int column, int kind);

// ★ M4（2026-10-11）：**模块别名 vs 同名符号**的遮蔽告警（**单一实现** ✓）
//   `what` 传中文名词（如 "字段" / "局部变量" ✓）；命中同名别名时发一条
//   WARN_MODULE_ALIAS_SHADOWED ✓；两个登记点共用：struct 字段（visit_type_def.inc）与
//   变量声明（visit_var.inc）✓
void semantic_check_alias_shadow(Semantic* s, const char* name, const char* what, int line, int column);

// ★ 2026-11-28：**内置模块名被同名变量遮蔽**的告警（WARN_BUILTIN_MODULE_SHADOWED）
//   `func f(Array[int] bytes)` / `var files = …` —— 语义上变量优先（能用），但本作用域里
//   `bytes.某方法(...)` 就再也不是模块调用了 ⇒ 报一条 warning 说清（不改语义 ✓）。
//   登记点：变量声明（visit_var.inc）与形参（semantic_visit_func.c）✓
void semantic_check_builtin_shadow(Semantic* s, const char* name, const char* what, int line, int column);

// ★ 2026-11-29：给「类型 'X' 没有方法 'y'」这类错误**追加一句"名字被遮蔽了"**（单一实现 ✓）
//   现场：`import bytes` 之后又有变量 `bytes`，`bytes.read_u32(...)` 报的是
//   「类型 'Array[int]' 没有方法 'read_u32'」——完全看不出真因是"模块被变量遮蔽"。
//   行为：out 里已有内容则**追加**（没有遮蔽就一个字都不加，宁漏勿误报 ✓）
void semantic_append_shadow_hint(Semantic* s, const char* name, char* out, size_t cap);

// printf 名字骗人（WARN_PRINTF_NO_FORMAT，2026-10-10 加）：`printf` 只做"**不换行打印**"、
// **不做 % 格式化** ✗（实测：`printf("%d = %s\n", 3, "x")` 不报错、`%d` 原样打出 ✓）
// ⇒ 首参是**含 '%' 的字符串字面量**且**实参 > 1** 时提醒 ✓（其它形状一律不报 ✓ 少报不误报）
// 两条通道共用：全局 `printf(...)`（visit_expr.inc）与 `io.printf(...)`（visit_module.inc）
void semantic_check_printf_style(const char* callee, AstList* args, int line, int column);

// face 方法的实参检查（唯一实现；调用点在 visit_module.inc 的 MODULE_CALL 分流处）。
// 同文件用解析器 face AST 的 method_param_types 判逐参类型；跨模块读符号表的 param_types。
// obj_type（可空，v3.2.8 加）：**接收者的静态类型** —— 泛型 face（`Comparable[int]`）要靠它的
//   类型实参把方法形参里的占位符（`T` ⇒ 解析成 TYPE_STRUCT "T"）代入，否则误报"期望 struct T"。
int semantic_check_face_method_args(Semantic* s, const char* face_name, const char* method_name,
                                    AstList* args, int line, int column, TypeInfo* obj_type);

// ============================================================================
// 前置声明 - 变量解析
// ============================================================================
int allocate_local_index(Semantic* s);

// 槽位回收（寄存器号 8 位上限；实现见 semantic_upvalue.c）:
//   local_index 可回退 ⇒ 语句/作用域边界用 sem_local_mark/sem_local_release 成对回收。
int sem_local_level(Semantic* s);              // 当前函数在 func_max_index/func_pinned 里的下标
int sem_local_mark(Semantic* s);               // 取回收标记（语句/作用域开始处）
void sem_local_release(Semantic* s, int mark); // 回退到 max(mark, 钉住下界)

// ============================================================================
// 前置声明 - upvalue 管理
// ============================================================================
ImportedModuleInfo* find_imported_module(Semantic* s, const char* alias);
// 名字是**未被遮蔽的用户模块别名** ⇒ 返回该模块信息，否则 NULL（判据见实现处的说明）
ImportedModuleInfo* semantic_module_alias_info(Semantic* s, const char* name);
// 名字是原生模块名、但**被当前作用域里的变量遮蔽** ⇒ 返回 1（`var bytes = …` 之后
//   `bytes.len()` 是实例方法，不是模块调用）。判据见 semantic_upvalue.c 的实现处。
int semantic_native_module_shadowed(Semantic* s, const char* name);
// （N1 的 semantic_report_module_var_write 已删：跨模块写导出变量 2026-10-25 打通，
//   `m.var = v` 会写穿到 module->globals 并同步 exports；只保留 const / 非导出两条硬约束）
// 两个模块路径是否同一个文件（N7 的重复别名判据：只用于**放过**，宁漏报不误报）
int semantic_same_module_file(const char* a, const char* b);
// const 的**深层**保护（N14）：表达式的根对象是 const 时返回 1，并把根名字写进 buf。
//   `s.v = 1` / `s.arr.add(1)` / `s.arr[0] = 1` 的根都是 `s` ⇒ const 整体不可变。
int sem_const_root_name(Semantic* s, Ast* e, char* buf, int bufsz);
// ★ 2026-11-27：**frozen 的编译期保护**（见 LenoDocsSrc/大对象零拷贝共享设计.md §8.1）
//   sem_frozen_root_type：沿 `字段/下标` 链上溯，根表达式的静态类型是 `Frozen[...]` ⇒ 返回 1
//     （buf 里写类型名，供报错文案用）。frozen 是**整图**不可变 ⇒ 必须按根判。
//   ⚠ 实现只读**已解析的符号类型**，不调 infer_expr_type（提前推断会把字段表达式缓存成
//     any，实测 7 个用例回归）。
int sem_frozen_root_type(Semantic* s, Ast* e, char* buf, int bufsz);
int add_upvalue(Ast* func_ast, const char* name, int index, int is_local, int is_value_capture);
Symbol* resolve_variable_with_upvalue(Semantic* s, const char* name, SymRef* ref);
// 上面那个的**原实现**（2026-10-10 拆出来给 WARN_UNUSED_VAR 用）：它只做解析，
// 而公开名 `resolve_variable_with_upvalue` 现在还会顺手把「该变量被读过」置位 ✓
// （见 semantic_upvalue.c 里的说明：函数式变量被调用时走的就是这条路 ✓ 漏了会误报 ✗）。
Symbol* resolve_variable_with_upvalue_raw(Semantic* s, const char* name, SymRef* ref);
// 释放 resolve_* 填进 SymRef 的堆字符串（name / struct_name）。
//   ⚠ 临时 SymRef（栈上、用完即弃）**必须**调它，否则每次解析都会漏两个 strdup；
//     存储进 AST 节点的 ref 由 ast_free 负责，不要在这里释放。
void symref_dispose(SymRef* ref);

// T11：「该变量的值**确定为 null**」⇒ 编译错误（教程：null 不能参与算术运算）。
//   判据是 Symbol.is_null_value —— 声明即 null 且此后没被写过（见 visit_var.inc 的置位/清位点，
//   与 semantic_type.c 的 report_known_null_name 实现）。
void report_known_null_name(Semantic* s, const char* name, int line, int column);

// ============================================================================
// 前置声明 - AST 访问
// ============================================================================
void visit(Semantic* s, Ast* ast);
void visit_list(Semantic* s, AstList* list);
void visit_func(Semantic* s, Ast* ast);
void visit_func_as_struct_method(Semantic* s, Ast* ast);
void infer_generic_bindings(TypeInfo* param_type, TypeInfo* arg_type,
                            char** param_names, TypeInfo** inferred, int count);
void resolve_generic_in_type(TypeInfo* type, char** type_params, char** type_param_constraints, int count);

// ============================================================================
// 前置声明 - struct 方法字段访问转换
// ============================================================================
void transform_method_body(Ast* ast, char** field_names, int field_count, char** method_names, int method_count, const char* struct_name,
    char** param_names, int param_count, char** const_names, int const_count, const char* method_name,
    char** amb_names, int* amb_pcnts, int amb_count,
    int* method_pcounts, int* amb_meth_pcnts);

// ============================================================================
// 类型工具函数
// ============================================================================
int resolve_alias_in_type(Semantic* s, TypeInfo** type_ptr, int line);

// ★ 2026-12-04：把 struct 的 `impl` 声明的**类型实参**登记进旁路表
//   （`impl Cmp[int]` ⇒ ("IntCmp","Cmp",[int])），供 `type_is_compatible` 的
//   struct → face 分支校验 —— 否则 `Cmp[string] c = new IntCmp()` 静默通过。
//   只覆盖**本模块** AST（跨模块符号表不存 impl 实参 ⇒ 那里"未知就放行"）。
//   调用点：visit_type_def.inc 的 `case AST_STRUCT_DEF`（每次 visit 都幂等覆盖）。
void semantic_register_struct_impl_args(Semantic* s, Ast* sd);

// （已删除，2026-11-25）曾声明 `semantic_rewrite_for_iterable()`：按方法名把 `for c to v`
// 改写成 `c.to_array()/c.keys()/c.raw()`。删除理由见 semantic_visit_func.c 里的说明 ——
// 编译器不该靠方法名猜测语义（同名方法会被静默劫持）。

// 把 `new <类型别名>[实参…](…)` 就地改写成真实 struct 的构造（2026-11-25，见实现处注释）。
// 返回 1 = 改写过（调用方须重新解析 struct 名）；0 = 不是可展开的别名。
int semantic_expand_alias_struct_init(Semantic* s, Ast* ast, Symbol* alias_sym);

// 同上的"裸类型信息"版：给**模块符号表**里的别名用（`new gen.Stack[int]()` 走这条，
// 那里没有 Symbol，只有 ModuleAliasSymbol 的 body + 形参名）。
int semantic_expand_alias_struct_init_ti(Ast* ast, TypeInfo* body, char** params, int param_count);

// ★ US1（2026-10-12，见 LenoDocsSrc/site/类型可见性与use逃生阀修复追踪.html）：
//   `use m.Sym` 的**唯一实现**（原来整段分派体长在 visitinc/visit_module.inc 的 case AST_USE 里）。
//   抽出来的目的：**类型位置写限定名**（`m.Pt`）走的是**同一条路径** ⇒ 报错文案、可用性判据、
//   重复导入的宽容度三条不可能与源码 `use` 漂移 ✓。
//   调用方：① visit_module.inc 的 case AST_USE；② resolve_alias_in_type（隐式 use ✓）。
//   返回：1 = 成功（含"同名同类型重复导入 ⇒ 静默跳过" ⇒ **幂等** ✓）；0 = 已报错
int semantic_import_use_symbol(Semantic* s, const char* module_name, const char* symbol_name,
                               int line, int column);
// 递归检查泛型实参/子类型中是否存在未定义类型（不查顶层）——B2 修复用。
// 返回 1 = 报过"未定义"错（调用方应置 declared_type_undefined 跳过级联检查）
int semantic_check_undefined_subtypes(Semantic* s, TypeInfo* type, int line, int column);
// 检查类型本身（顶层）**及**全部子类型是否有未定义类型（2026-10-23 导出：
//   `new Box[NotDefined]()` 的实参是顶层类型，semantic_check_undefined_subtypes 查不到它）
void check_undefined_type(Semantic* s, TypeInfo* type, int line, int column);
// 泛型形参替换：与 type_substitute 相同语义，但额外识别"TYPE_STRUCT 占位形参"
// （struct_name=形参名，如字段类型 Array[T] 里的 T）。返回新类型（调用方 free 旧值）。
TypeInfo* semantic_substitute_generic_param(TypeInfo* type, const char* param_name, TypeInfo* concrete);
// 从函数体推断返回类型（唯一实现，定义在 semantic_type.c）。语义：看 return 语句的实际类型；
//   推不出（空体 / 全 any）返回 NULL 或 TYPE_ANY。返回**新类型**（调用方 type_free）。
//   v3.2.8 起导出：face impl 的返回类型兼容性检查要用它处理"impl 方法没标返回类型"的情况。
TypeInfo* infer_return_type_from_body(Semantic* s, Ast* body);
// 泛型参数 → native 形参：**两段式需求推断**（B 方案，2026-10-02；实现与理由见 semantic_type_utils.c）
//   ① semantic_native_arg_generic()：native 实参检查点调用。若实参是**当前泛型函数**声明的类型参数
//      ⇒ 记一条需求（不报错 —— 此刻 T 未知）；否则兜底就地报错。返回 1 = 已报错。
//   ② semantic_check_generic_requirements()：泛型函数的**调用点**调用（那里已能推断/显式给出类型实参）
//      ⇒ 逐条校验需求 ⇒ `hexit(42)` 编译期报错、`hexit("中")` 合法 ✓
//   ⚠ 只对 native 调用点使用 —— 用户函数/字段/赋值会插运行期转换，不构成 UB，收进来只会误伤 ✓
//   `callee_desc` 形如 "strings.to_hex" / "方法 'pad_start'"
//   同时也覆盖**可空值**（`int?`/`string?` 直传非可空 native 形参 = 盲转遇 null ⇒ 段错误 ✗）
int semantic_check_native_arg(Semantic* s, Ast* ast, TypeInfo* arg_type, TypeKind expected,
                              const char* callee_desc, int arg_index);
// ★ 2026-11-15（WARN_ITER_MUTATE）：容器遍历（`for 容器 to x`）的循环体里，
//   对**同一个变量**做结构性修改（add/insert/remove/clear/pop/sort/set…，字典还包括
//   `容器[k] = v`）⇒ 警告。实测会静默跳过元素/键，或"边加边遍历"。
//   `is_dict` = 1 时把索引赋值也算作结构性修改（数组的 `arr[i] = v` 不算）。
//   `struct_name` = 接收者的 struct 名（NULL/空 = 内置类型）：struct 的"会改结构"方法靠
//   `mut` 声明（ObjStructDef.mut_names）判定，内置类型仍用名字表（它们的 API 由语言规定）。
void semantic_check_iter_mutation(const char* container_name, Ast* body, int is_dict,
                                  const char* struct_name);
// ★ 2026-11-26：把 struct 定义 AST 里标了 `mut` 的方法名收进 ObjStructDef（幂等）。
//   语义期建 early_def 的地方有多处（预扫描 / 模块级几条 / visit_type_def）⇒ 必须都调。
void semantic_fill_struct_mut_names(ObjStructDef* def, Ast* struct_ast);
// ★ 2026-11-27：frozen 的编译期拦截用 —— 该方法是否会修改接收者？
//   内置 Array/Dict 走名字表，struct 走声明里的 `mut`（ObjStructDef.mut_names）。
int semantic_is_mutating_method(const char* struct_name, const char* method_name);
// ★ 2026-11-27：`_freeze(x)` 的实参类型编译期检查（Ptr / cstruct / Channel / Atomic / 函数…）
void semantic_check_freeze_arg_type(Semantic* s, TypeInfo* t, int line, int column);
// 约束名 → 内建具体类型 kind（`[T: string]` 这类；不是具体类型名 ⇒ TYPE_UNKNOWN，走 face 那条路 ✓）
TypeKind semantic_constraint_builtin_kind(const char* name);
// ★ 2026-11-07：校验泛型 struct 的类型实参是否满足声明处的约束（new 实例化用）
void semantic_check_struct_type_arg_constraint(const char* struct_name, const char* param_name,
                                               const char* constraint, TypeInfo* arg,
                                               int line, int column);
// ★ 2026-12-03（v57）：校验一组**已推断的泛型实参**是否满足约束（跨模块函数调用点用）。
//   concrete[i] 对应 constraints[i]（声明顺序）；缺项/NULL/any/泛型 ⇒ 跳过该位（宁漏不误报）。
void semantic_check_inferred_type_arg_constraints(Semantic* s, char** constraints,
                                                  int count, TypeInfo** concrete,
                                                  int line, int column);
void semantic_record_generic_requirement(Semantic* s, const char* param_name, TypeKind expected,
                                         int line, const char* callee);
//   `owner_struct`：需求属于 struct 方法时传 struct 名、否则传 NULL（与记录侧对称 ✓）
void semantic_check_generic_requirements(Semantic* s, const char* owner_struct, const char* func_name,
                                         const char* param_name, TypeInfo* actual, Ast* call_ast);
// **顺序无关**的两个入口（2026-10-02）：调用点先 semantic_record_pending_req_check() 登记，
//   分析收尾由 semantic_flush_pending_req_checks() 统一复查（否则调用点早于定义体时会漏过 ✗）
void semantic_record_pending_req_check(Semantic* s, const char* owner_struct, const char* func_name,
                                       const char* param_name, TypeInfo* actual, Ast* call_ast);
// 调用点那一刻**推不出**类型实参时登记它（如"调用在前、定义在后"）⇒ 收尾用 func_table 里
//   已完整的定义**重新推断**再判 ✓（否则该形态会漏过 ✗）
void semantic_record_pending_generic_call(Semantic* s, const char* callee_name, Ast* call_ast);
void semantic_flush_pending_req_checks(Semantic* s);
void semantic_free_generic_requirements(Semantic* s);

// ★ 2026-12-04（压测）：从**实参**推断跨模块泛型函数的类型实参（不写回 AST；
//   供"返回类型代入"用 —— 未写 `[T]` 时也使 `m.wrap(1)` 的静态类型成为 `Wrap[int]`）。
//   返回 malloc 数组（长度 = func_sym->type_param_count；调用方逐个 type_free 后 free）；
//   推断不出的槽位用**同名泛型形参**占位（代入是恒等变换 ⇒ 保持原有宽松行为）。
TypeInfo** semantic_infer_module_call_type_args(Semantic* s, ModuleFuncSymbol* func_sym, AstList* args);

// ★ 2026-12-04（压测）：跨模块泛型函数**未写显式 `[T]`** 时，若同一类型形参从多个实参
//   推断出互不兼容的具体类型（`m.pick(Array[int], "x")`）⇒ 编译报错。只报确定矛盾
//   （两侧都具体且双向都不兼容）；未写显式实参时才应调用，避免与显式代入打架。
void semantic_check_module_call_generic_conflict(Semantic* s, ModuleFuncSymbol* func_sym,
                                                 const char* callee_name, AstList* args,
                                                 int line, int column);

// ★ 2026-12-04（压测）：同款，但用于**方法自己的类型形参**（`func merge[T](T a, T b)`）。
//   param_types 里 self 在 self_off 处（占位符是 1、符号表是 0）；裸泛型形参的
//   param_type_infos 为 NULL，靠 param_generic_names 定位。只在没有显式 `[T]` 时调用。
void semantic_check_method_generic_conflict(Semantic* s, char** names, int n,
                                            TypeInfo** param_types, char** param_generic_names,
                                            int param_count, int self_off, AstList* args,
                                            const char* callee_name, int line, int column);

// ★ 2026-12-04（压测）：具体值流入类型形参 T（`func f[T](): T { return 0 }` /
//   `self.v = 0`，v 的类型是 T）—— 返回 1 表示"只对部分类型实参成立"。
//   安全值（null / any / 泛型形参 / 空容器）与约束匹配（`[T: int]` + 0）返回 0。
int semantic_generic_concrete_value(TypeInfo* declared, TypeInfo* actual);
// ★ 2026-12-04（压测）：反方向 —— 泛型值流入具体类型（`string s = x`，x 是 T；
//   `func name(): string { return self.v }`，v 是 T）—— 返回 1 表示"只对部分类型实参成立"。
int semantic_generic_to_concrete(TypeInfo* declared, TypeInfo* actual);

// ★ 2026-12-04（压测）：方法自己的类型形参**约束**校验（`func id[U: Named](U x)`）。
//   调用点需要三处接：占位符路径、无占位符路径、**同文件 struct 方法 AST 路径**
//   （visit_expr.inc）。类型实参优先取显式 `[T]`，否则从实参按形参类型树绑定；
//   绑定不出的槽位跳过（宁漏不误报）。param_types 的 self_off 表示接收者占几个槽位
//   （占位符/方法 AST 是 1，符号表的 param_type_infos 是 0）。
void semantic_check_method_type_arg_constraints(Semantic* s, char** constraints, char** names,
                                                int count, TypeInfo** param_types,
                                                char** param_generic_names, int self_off,
                                                AstList* args, TypeInfo** explicit_args,
                                                int explicit_n, int line, int column);

// ★ 2026-12-04（压测）：类型树里是否出现泛型形参（`T v` / `Array[T]` …）。
//   用于「泛型字段的默认值」那条诊断 —— 声明类型里带 T 时，具体默认值的类型检查会
//   被 TYPE_GENERIC_PARAM 的"什么都收"放行 ⇒ 实例化成别的类型就静默装错值。
int type_utils_mentions_generic_param(const TypeInfo* t);
// ★ 2026-12-04：默认值类型是否"对任意类型实参都安全"。
//   安全 = null / any / 泛型形参本身 / 只由这些组成的容器（`[]` / `{}` / `Array[any]`）；
//   一旦出现具体标量（int/string/struct…）⇒ 某个实例化下必然错，返回 0。
int type_utils_is_generic_default_safe(const TypeInfo* t);

int type_utils_is_array_element_mutator(const char* method_name);
int type_utils_get_array_element_param_index(const char* method_name, int is_module_call);
int type_utils_try_update_array_element_type(Symbol* arr_sym, TypeInfo* elem_type);
int type_utils_try_update_nested_array_element_type(Symbol* arr_sym, TypeInfo* elem_type);
int type_utils_try_update_nested_array_element_type_ex(Symbol* arr_sym, Ast* index_ast, TypeInfo* elem_type);
Symbol* type_utils_resolve_var_symbol(Semantic* s, Ast* ast);

// 字典类型检查工具函数
int type_utils_is_dict_element_mutator(const char* method_name);
int type_utils_get_dict_element_param_index(const char* method_name);
// line/column = 本次写入（`d.set(k,v)` / `d[k] = v`）的位置 ⇒ 锁定时记下来，供报错回溯 ✓
int type_utils_try_update_dict_value_type(Symbol* dict_sym, TypeInfo* value_type, int line, int column);
// 「字典值类型被锁定」的回溯提示（★ 2026-10-14 改为**返回串**）
//   返回一段能直接当 `%s` 用的文本；**无锁定 / 不是字典 ⇒ 空串**（拼上去无影响 ✓）。
//   用法：`error_add_at_fmt(ERR_SEMANTIC, line, col, "%s%s", 主文案, type_utils_dict_lock_hint(sym))`
//   （原来是"往调用方缓冲尾部追加"，逼着每个调用点自己开 msg 缓冲 ✗）
const char* type_utils_dict_lock_hint(Symbol* dict_sym);


// ⚠ 2026-10-15：`format_type_error` / `format_detailed_type_error(_ex)` 的 **buf 版已删**
//   （它们现在只是 semantic_type_utils.c 内部的 static 实现 ✓，被下面那些 `_text` 包装调用）。
//   ⇒ 外部**只能用返回串版**（配合统一入口一行收尾 ✓）：
//        error_add_at_fmt(ERR_TYPE_MISMATCH, line, col, "%s",
//                         format_type_error_text("字段 '%s3' 类型不匹配: 期望 '%s1'，实际 '%s2'",
//                                                expected, actual, field_name, NULL, NULL));
//   占位符：`%s1..%s2` = 两个类型（各自先拷进独立缓冲，避免 type_to_string 互相覆盖 ✓）、
//   `%s3..%s5` = 三个字符串槽（★ `%s5` 是**第 5 槽**；不用的传 NULL ✓）

// 获取类型转换建议
const char* get_type_conversion_hint(TypeKind expected, TypeKind actual);
const char* get_similar_name_hint(Scope* scope, const char* name);
// C2：未定义函数相似名提示（函数表 + 内置 native + 作用域变量）
const char* get_undefined_func_hint(Semantic* s, const char* name);
// C1：内置类型方法相似名提示（委托 method_table_similar_hint）
const char* semantic_method_hint(TypeInfo* type, const char* method_name);
// C1：在给定名字集合中找最相似的（struct 方法提示用）
const char* get_similar_in_names(const char** names, int count, const char* name);
// C1：用户 struct 方法相似名提示（扫函数表 "Struct::method" 占位符）
const char* get_similar_struct_method_hint(Semantic* s, const char* struct_name, const char* method_name);
// E5：未定义的 struct 类型若是已导入模块的导出类型，提示先 use 导入
const char* get_module_with_struct_hint(Semantic* s, const char* struct_name);

// 生成详细的类型错误信息（包含转换建议）—— ⚠ 只有返回串版（buf 版已收为内部实现，见上）

// ★ 2026-10-14：上面几个的**返回串**版本（静态缓冲，一次调用有效 ✓）
//   用途：一行收尾的报错—— `error_add_at_fmt(.., "%s", format_xxx_text(..))` ✓
//   （原来每个调用点都得自己开 msg 缓冲 + snprintf + 传 msg，24 处样板 ✗）
const char* format_type_error_text(const char* fmt, TypeInfo* type1, TypeInfo* type2,
                                   const char* str1, const char* str2, const char* str3);
const char* format_detailed_type_error_text(TypeInfo* expected, TypeInfo* actual,
                                            const char* context);
const char* format_detailed_type_error_ex_text(TypeInfo* expected, TypeInfo* actual,
                                               const char* context, const char* var_name);

// ★ 2026-11-11：Dict 方法的键类型提醒（has/get/set/remove/setdefault 的第 1 个实参）——
//   唯一实现；表达式位置（infer）与语句位置（visit_module）两个入口都要调。
void semantic_check_dict_method_key(Semantic* s, TypeInfo* obj_type, const char* method_name,
                                    AstList* args, int line, int column);

// ★ 2026-11-14：Channel[T] 发送值类型检查（send / try_send / send_for 的第 1 个实参）——
//   唯一实现；同样是"表达式位置 + 语句位置"两个入口都要调（只接一个会有漏网）。
void semantic_check_channel_send_type(Semantic* s, TypeInfo* obj_type, const char* method_name,
                                      AstList* args, int line, int column);

// ★ 2026-12-02：`sort` 比较器的**返回类型**必须是数字（负数/0/正数）。返回 bool/string
//   会让排序在运行期才报错；返回类型推不出来（any / 泛型）⇒ 不判（宁漏勿误报）。
void semantic_check_sort_comparator(Semantic* s, Ast* cb_ast, int line, int column);

// 数组索引赋值类型检查工具函数
int type_utils_check_array_index_assignment(TypeInfo* obj_type, TypeInfo* value_type, int line, int column);

// 字典索引赋值类型检查工具函数
int type_utils_check_dict_index_assignment(Symbol* dict_sym, TypeInfo* assign_type, int line, int column);
// ★ 2026-12-04（压测）：字典值写入的**表达式接收者**版本 —— `a[0]["k"] = v`
//   （a 是 `Array[Dict[string,int]]`）或 `d["x"]["k"] = v`。此前只有"接收者是裸变量"
//   那条会查值类型，表达式接收者整类跳过 ⇒ string 能静默写进 `Dict[string,int]`。
//   与上面同口径，但不做"首次赋值锁类型"（没有符号可锁）。
int type_utils_check_dict_value_write(TypeInfo* dict_type, TypeInfo* assign_type, int line, int column);

#endif // SEMANTIC_INTERNAL_H
