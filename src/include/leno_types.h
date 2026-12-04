#ifndef LENO_TYPES_H
#define LENO_TYPES_H

#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>

// ============================================================================
// 基础常量定义
// ============================================================================

#define MAX_SYMBOLS 1024      // 最大符号数量（全局变量、函数、局部变量等）
#define MAX_STACK 4096        // 最大栈深度（值栈容量）
#define MAX_CONSTANTS 4096    // 最大常量数量（每个代码块）
#define MAX_UPVALUES 256     // 最大上值数量（闭包捕获变量）
#define MAX_ERRORS 256        // 最大错误记录数量
#define MAX_CODE_SIZE 65536   // 最大字节码大小（每个代码块）
#define MAX_FRAMES 512        // 最大调用帧深度（递归限制）

// ============================================================================
// 编译限制常量
// ============================================================================

#define MAX_ARITY 255         // 函数最大参数数量（字节码限制）
#define MAX_NAME_LEN 255      // 标识符最大长度

// ============================================================================
// 循环控制常量
// ============================================================================

#define MAX_BREAK_JUMPS 256   // 单个循环中最大 break 数量
#define MAX_CONTINUE_JUMPS 256 // 单个循环中最大 continue 数量

// ============================================================================
// 缓冲区大小常量
// ============================================================================

#define BUFFER_SMALL 128      // 小型缓冲区（文件名等）
#define BUFFER_MEDIUM 256     // 中型缓冲区（临时串、短消息等）
#define BUFFER_LARGE 512      // 大型缓冲区（路径等）
#define BUFFER_XLARGE 1024    // 超大缓冲区（行读取等）
#define BUFFER_XXLARGE 4096   // 最大缓冲区（文件读取等）

// ★ 2026-10-14：**报错 / 警告文案**的统一缓冲尺寸（单一来源 ✓）
//   为什么不复用 BUFFER_MEDIUM(256)：文案要"说清原因 + 给怎么办"，中文每字 3 字节
//   ⇒ 256 只够 ~85 个汉字，写长一点就被 `snprintf` **静默截断**，还可能切在 UTF-8
//   多字节序列中间 ⇒ 终端打出乱码 ✗（2026-10-14 实测：字典"锁定点回溯"那条第一版
//   ~220 字节，被截在中文中间 ✓）。
//   ⇒ 收口到 `error_add_fmt` / `error_add_at_fmt` / `warning_add_fmt` /
//     `warning_add_at_fmt` 四个入口里（见 leno_error.h）——**改长度只改这里** ✓
#define BUFFER_MSG 1024

// printf 风格格式串检查（只对自己实现了 printf 语义的函数有用 ✓）
//   GCC / Clang 支持；其它编译器退化为空宏（不报错、也不检查 ✓）
#if defined(__GNUC__) || defined(__clang__)
#define LENO_ATTR_PRINTF(fmt_idx, arg_idx) __attribute__((format(printf, fmt_idx, arg_idx)))
#else
#define LENO_ATTR_PRINTF(fmt_idx, arg_idx)
#endif

// ============================================================================
// 路径相关常量
// ============================================================================

#ifdef PATH_MAX
#define MAX_PATH_LEN PATH_MAX
#else
#define MAX_PATH_LEN 4096
#endif

// ============================================================================
// 错误类型
// ============================================================================

typedef enum {
    ERR_NONE,
    ERR_SYNTAX,
    ERR_SEMANTIC,
    ERR_UNDEFINED_VAR,
    ERR_UNDEFINED_FUNC,
    ERR_DUPLICATE_VAR,
    ERR_TYPE_MISMATCH,
    ERR_CLOSURE,
    ERR_RUNTIME,
} ErrorType;

// ============================================================================
// 警告类型（"担心系统"）
// ============================================================================

typedef enum {
    SEV_ERROR,     // 错误：阻断编译/运行
    SEV_WARNING,   // 警告：默认开启，仅提示不阻断
    SEV_HINT,      // 提示（预留）
} Severity;

typedef enum {
    WARN_NONE,
    WARN_FOR_EMPTY_RANGE,  // for A:B 无显式步长且 A>B → 空循环（如 for 5:0）
    WARN_UNUSED_VAR,       // 变量定义未使用
    WARN_SHADOW_VAR,       // 变量遮蔽
    WARN_DEPRECATED,       // 弃用语法/API
    WARN_BAD_ESCAPE,       // 无效转义序列（如 \q，按原样保留）
    WARN_IMPLICIT_TRUNC,   // 浮点隐式截断为整数
    WARN_UNREACHABLE,      // 不可达代码
    WARN_NULL_FIELD_CHAIN, // null 字段链式访问
    WARN_OR_TYPE_GUARD,    // or 条件中的类型守卫不会收窄
    WARN_GENERIC_NO_CONSTRAINT, // 泛型参数参与运算但无约束
    WARN_NULLABLE_ARITH,    // nullable 值类型参与算术运算（可能为 null）
    WARN_EMPTY_SOURCE,     // 源文件为空（或只有空白）：会"编译成功"却不做任何事
    WARN_ASSIGN_IN_COND,   // if/while 条件位置出现赋值（可能漏写 ==）
    WARN_FOR_IN_COND,      // for 头写 'x in arr'（in 是成员测试，遍历应写 'for x to arr'）
    // ★ 2026-10-24：if 表达式的两个分支类型不同（结果退化成 any，类型检查被推迟）
    WARN_IF_BRANCH_TYPE_MISMATCH,
    WARN_PARTIAL_DECL_INIT, // var 声明列表只有部分变量带初值（Python 多重赋值习惯）
    WARN_FIELD_NO_INIT,     // struct 标量字段未显式初始化（默认是 null 而不是 0，参与运算会报错）
    WARN_AMBIGUOUS_MODULE,  // 裸文件名 import 撞名：多个包目录都有同名 .leno 且内容不同（静默选错文件）
    WARN_NATIVE_TYPE_NAME_CLASH, // 脚本 struct 与已注册的 native 类型同名（字段解析会优先用脚本定义）
    WARN_MISSING_RETURN,     // 声明了返回值的函数存在没有 return 的路径（调用点会静默拿到 null）
    WARN_SYMTAB_INCOMPLETE, // 符号表扫描与源码不一致（诊断 ✓）
                            //   ★ 2026-09-30：这条校验原本用 **error_add** ✗ ⇒ 扫描器一旦被
                            //   畸形输入带偏（实测：struct 收到 0 个方法 ✓），**整个构建**就死在
                            //   这句"请报告编译器 bug"上 ✗，而真正的症状在远处的调用点（
                            //   "类型 'struct Button' 没有方法 'set_enabled'" ✗）⇒ 极难定位 ✓
                            //   ⇒ 降级为**警告**：不中断编译 ✓，消息里直接写清"先删 .lenocache
                            //   重编、仍复现才报告" ✓（诊断该是提示，不该是砖 ✗）
    WARN_FIELD_SHADOW_ASSIGN, // 赋值落在"遮蔽了同名字段"的形参/局部变量上（含自赋值 X = X）
                              //   ★ 2026-09-30：struct 方法里字段与形参/局部同名时，裸名一律
                              //   解析为形参/局部（见 transform_method_body 的遮蔽集合）⇒
                              //   `root = root` 这种写法**静默失效**、字段纹丝不动 ✗。实测踩到：
                              //   pri 去下划线重构把 16 处 `_字段 = 形参` 批量改成 `字段 = 形参`
                              //   ⇒ Window.root 永远是 null ⇒ 整个界面空白，而编译期一声不吭 ✗
                              //   （966/966 "编译通过"完全测不出运行时语义 ✗）⇒ 补编译期诊断 ✓
                              //   正确写法：改字段写 `self.字段 = ...`（读字段写 `self.字段` ✓）
    WARN_SELF_FORWARD,        // 裸调用与所在 struct 方法同名、且实参就是它自己的形参 ⇒ 自己调自己
                              //   ★ 2026-09-30：struct 方法体内的裸调用会被优先解析成"调本 struct
                              //   的同名方法"（见 transform_method_body 的方法名改写）⇒ 一旦方法名
                              //   与**所在文件的模块级函数**撞名，"转发给模块函数"的写法就变成自递归：
                              //   实测 sdl_calendar 的 `func _dow(...) { return dow(y, m, d) }` 在
                              //   去下划线改名成 `dow` 后 ⇒ 数据看板/dashboard 直接「调用栈溢出」，
                              //   编译期一声不吭 ✗（又是"编译通过、运行才炸" ✓）
                              //   正确写法：给方法改名（如 `dowOf`）或直接调用模块级函数 ✓
    WARN_METHOD_NAME_AMBIGUOUS, // 裸调用与**所在方法同名**，而该名字还能按裸名解析到形参个数相同的
                              //   全局/模块函数 ⇒ 两种解释都成立，实际走方法（方法优先）✗
                              //   ★ 2026-09-30：就是这个形状让去下划线重构把"转发给模块函数"变成了
                              //   自递归（`_dow` 改名 `dow` 后 `return dow(y,m,d)` 调自己 ⇒ dashboard 栈溢出）
                              //   ⇒ 补这条提示 ✓。只收"与所在方法同名"（调兄弟方法时作者本意几乎必是
                              //   那个兄弟方法 ⇒ 报了是噪音 ✗）；只收"形参个数相同"（个数不同时编译器
                              //   会当场报参数不足/过多，**响的** ✓ 实测）⇒ 少报不误报 ✓
                              //   正确写法：要调方法写 `self.NAME(...)`；要调那个函数请改名区分 ✓
    WARN_PRINTF_NO_FORMAT,    // `printf` 名字骗人：只做"**不换行打印**"、**不做 % 格式化**（2026-10-10 加）
                              //   ★ 实测（速查 §三 ㉖）：`printf("%d = %s\n", 3, "x")` **不报错** ✗、
                              //     `%d`/`%s` 原样打出来、后面实参按空格拼在末尾 ✓ —— 从 C/Python
                              //     过来**第一眼必踩** ✓，而编译器一声不吭 ✗ ⇒ 补这条 ✓
                              //   只吃一种形状：**首参是含 '%' 的字符串字面量、且实参 > 1** ✓
                              //     （变量里装的格式串无从判断 ⇒ 不猜 ✓ 少报不误报 ✓）
    WARN_NOT_PRECEDENCE,      // `not x is T` / `not x in arr` ⇒ **`not` 先算**（结果常反 ✗，2026-10-10 加）
                              //   ★ 实测：x = 42 时 `not x is string` = **false** ✗
                              //     而 `not (x is string)` = **true** ✓ —— 结论**正好相反** ✓
                              //     同病 `not x in arr` ⇒ `(not x) in arr` ✗（几乎恒 false ✗）
                              //   ★ 为什么值得单独一条：从 Python 过来**必踩** ✓（那边 `not`
                              //     比 `is` / `in` **低**优先级 ⇒ `not x is T` 就是 `not (x is T)` ✓）
                              //   ★ 只查这两处 ✗（`is` 与 `in` / `not in`）：`not a == b` 那种
                              //     偶尔是**有意**写法 ⇒ 不碰 ✓ 少报不误报 ✓
    // 注：原 `WARN_EMPTY_CATCH`（空 catch）与 `WARN_IMPOSSIBLE_CAST`（不可能收窄）已于
    //     2026-09-28 **升为错误** ✗（改用 `error_add_at(ERR_SEMANTIC, ...)`，消息自带
    //     `[类别名]` 前缀 ✓）⇒ 不再需要这两个枚举值 ✓
    WARN_MODULE_ALIAS_SHADOWED, // **模块别名被同名符号遮蔽**（2026-10-11 加 / M4）：
                                //   `import "./bang_page.leno" as bang` 而 struct 又有个字段
                                //   叫 `bang` ⇒ 方法内裸写 `bang.create_bang_page(...)` 里的
                                //   `bang` 被解析成**字段** ✗，报错却是"在该字段上找不到方法" ✗
                                //   —— 一个字不提遮蔽 ✓（拆 LenoMusic 时白烧几轮编译 ✓）。
                                //   这种冲突几乎从不合法 ⇒ 报 warning 把话说清（不改语义 ✓）
    WARN_STRUCT_NAME_CLASH,     // **脚本 struct 与已导入模块导出的 struct 同名**（2026-10-14 加）
                                //   为什么必须（实测**静默错值** ✗）：字段索引是编译期按
                                //   "本文件看得见的那份定义"算出来的常量，而对象按**定义它的模块**
                                //   的布局创建 ⇒ 两个同名 struct 字段顺序不同时，读 `s.name`
                                //   会拿到 `s.count` 的槽 ✗ —— **一个字都不报错** ✓✗
                                //   现场：用户文件里定义 `struct Session`，同时又 import 了
                                //   LenoWeb（`web_net.leno` 也 `export struct Session`）✓
                                //   ⚠ 同族只覆盖了 **native 类型**（WARN_NATIVE_TYPE_NAME_CLASH）
                                //     ⇒ "脚本 struct 撞脚本 struct"这一格此前是空的 ✗
                                //   用**警告**而非错误：形状一致时是合法用法（与 native 那条同口径 ✓）
    WARN_DEFAULT_VAR_SNAPSHOT,  // **导出函数**的默认值引用了可变的模块变量（2026-10-17 加）
                                //   跨模块调用点拿不到被调 AST ⇒ 默认值在**定义模块编译期折叠**
                                //   ⇒ 取的是**定义时**的值；而同模块调用仍按**调用时**求值 ✗
                                //   两边可能不同（可变全局被改写后）。建议改成 const 或字面量。
                                //   ⚠ 只对**导出函数**报：非导出函数不可能跨模块调用 ⇒ 不会分叉 ✓
    WARN_SWITCH_CASE_TYPE,      // **case 常量值 / 区间 的类型与 switch 表达式的类型不一致**（2026-10-24 加）
                                //   运行期 switch 按"值 + 类型"分组查找 ⇒ 类型对不上的 case
                                //   **永远不会命中**，但原来一声不吭（round8 N15）✗
                                //   ★ 2026-12-03（压测）：**区间 case** 此前整段绕过这项检查 ——
                                //     `switch s`（string）配 `case 1:2` / `case "a":"c"` 编译全绿、
                                //     永远不命中；空区间 `case 9:3` 也无诊断。现一并归到本警告
                                //     （"case 不可达"）。
                                //   警告而非错误：既有性能测试（test_op_switch_lookup）就故意
                                //   用 string 表达式配 int case 来压 switch 的查找路径 ✓
    WARN_SLICE_NEG_END,         // **切片结束下标是负常量** ⇒ 结果恒为空（2026-10-25 加）
                                //   Leno 的负下标只对**起点**生效（负起点从末尾数），负终点
                                //   在 VM 里直接得空结果 ⇒ `arr[:-1]`（Python 习惯）静默变空 ✗
                                //   切片是**闭区间**，"去掉最后 N 个"要写 `arr[0 : arr.len()-N-1]`
    WARN_DUPLICATE_CASE,        // **switch 里出现重复的 case 值**（2026-11-05 加）
                                //   `case 1 { … } case 1 { … }`：命中前一个即跳出 ⇒ 后一个
                                //   **永远不会执行**，但此前一声不吭 ✗。只比编译期常量，
                                //   区间 / 运行期表达式跳过（宁漏勿误报 ✓）；警告而非错误，
                                //   与 WARN_SWITCH_CASE_TYPE 同口径 ✓
    WARN_OVERLAP_CASE,          // **switch 里的区间 case 与前面的区间重叠**（2026-11-07 加）
                                //   `case 1:4 { … } case 3:6 { … }`：switch 按顺序匹配 ⇒
                                //   重叠部分（3、4）被前一个分支先命中，后一个分支**部分不可达** ✗
                                //   只比两端都是整数字面量的区间（变量端点不猜 ✓）
    WARN_DIV_ZERO,              // **除数是字面量 0**（2026-11-07 加）
                                //   `1 / 0`、`x % 0`：运行到这条必报「除零错误」（int/float 都是）⇒
                                //   编译期先提醒；警告而非错误（所在分支可能永不执行）
    WARN_NEG_SHIFT,             // **移位量是负的字面量**（2026-11-07 加）
                                //   `1 << -1`：运行期必报「移位量不能为负」⇒ 编译期先提醒
    WARN_FIELD_DEFAULT_TYPE,    // **struct 字段默认值与字段类型不匹配**（2026-11-08 加）
                                //   `string s = 0` / `bool b = 0` 这类历史写法：数值会被原样
                                //   当成字段初值（运行期类型对不上）⇒ 警告并给出正确字面量；
                                //   其它明确不兼容（如 `int x = "a"`）走**错误**（ERR_TYPE_MISMATCH）
    WARN_FORMAT_TYPE,           // **format / 插值字符串的转换符与实参类型不匹配**（2026-11-08 加）
                                //   `$"{字符串:d}"` 运行期静默输出 `<type_error>`；
                                //   `$"{字符串:.2f}"` 输出 0.00 —— 编译期能看出来就先提醒 ✓
    WARN_DICT_KEY_TYPE,         // **Dict 方法（has/get/set/remove）的键类型与 Dict[K,V] 不匹配**
                                //   （2026-11-08 加）：`Dict[string,int].has(1)` 编译期静默通过、
                                //   运行期恒 false（1 与 "1" 不是同一个键）⇒ 先提醒 ✓
    WARN_VOID_CALL_VALUE,       // **把 void 函数的结果赋给变量**（2026-11-08 加）：
                                //   `var x = f()` 且 f 声明为 void ⇒ x 恒为 null，此前零诊断 ✗
    WARN_REG_PRESSURE,          // **函数寄存器高水位逼近 255 上限**（2026-11-10 加）
                                //   寄存器号是 8 位（P3 后半的"宽索引"没做：实测四个项目
                                //   共 1.6 万个函数、最高 134，加宽是纯成本）⇒ 超过 200 就
                                //   提前提醒"再涨就编不过了"，别等硬报错才发现没余量 ✓
    WARN_EMPTY_ENUM,            // **enum 一个成员都没有**（2026-11-10 加）：
                                //   `enum Color { }` 是合法但几乎必然是写漏/占位 ——
                                //   编译期一声不吭，下游 `Color.red` / `switch` 才报别的错。
                                //   只警告不拦（万一真要用"空集合"占位）。
    WARN_SWITCH_NOT_EXHAUSTIVE, // **switch 主题是 enum，但 case 没盖全且没有 default**（2026-11-10 加）
                                //   漏掉的值会"穿过去"什么都不做（运行期语义如此，不算错）⇒
                                //   警告并列缺失成员。判据"宁漏勿误报"：case 值里有任何
                                //   编译期认不出的形状就整条放弃检查 ✓
    WARN_CLIB_CSTRUCT_AS_PTR,   // **clib 声明里用了裸 cstruct 类型名**（2026-11-12 加）
                                //   语义：`void f(Point p)` 里的 `Point` 会被当作
                                //   **指针**（等价 `Ptr[Point]`），而不是 C 的按值传结构体。
                                //   照 C 头文件直译（`void f(SDL_Rect r)`）就会**静默传错**，
                                //   所以给一条警告，提示显式写 `Ptr[Point]` 确认语义。
    WARN_DEFER_LATE_WRITE,      // **defer 表达式里的变量在 defer 之后被重新赋值**（2026-11-11 加）
                                //   defer 是**块退出时求值**（不是 Go 那种注册时求值）⇒
                                //   `defer ffi.free(p)` 之后 `p = ffi.malloc(...)` 释放的是
                                //   **新值**、旧缓冲泄漏。只提示不改语义（见 docs/密集数据
                                //   与FFI能力评估_2026-11-11.md 的 P2）。
                                //   判据极保守：只扫本块**顶层语句**的变量赋值目标。
    WARN_DUP_ENUM_VALUE,        // **enum 里两个成员的值相同**（2026-11-14 加）：
                                //   `enum E { A = 1, B = 1 }` 是合法的（可以做别名），
                                //   但**极可能是复制粘贴写错** ⇒ switch/比较会把两者混为一谈
                                //   （实测 `E.A == E.B` 为 true，switch 也只会命中一个 case）。
                                //   只警告不拦（别名是合法用法），但必须看得见。
    WARN_FORMAT_SPEC,           // **format 字面量格式串与实参不匹配**（2026-11-15 加）：
                                //   · 转换符比实参多 ⇒ 运行期静默输出 `<missing>`
                                //   · 实参比转换符多 ⇒ 多余实参被静默忽略
                                //   · 未知转换符（`%q` 拼错）⇒ 运行期把 `%q` 原样输出
                                //   （类型不匹配仍走 WARN_FORMAT_TYPE；两条互补）
    WARN_ITER_MUTATE,           // **遍历中结构性修改正在遍历的容器**（2026-11-15 加）：
                                //   `for a to v { a.remove(...) }` 会**跳过**下一个元素；
                                //   `for d to k { d.remove(k) }` 同样跳键；
                                //   `for d to k { d["x"+…] = 1 }` 会"边加边遍历"。
                                //   三者零诊断，症状是"循环少跑一轮 / 结果像数据不全"。
    WARN_MULTI_RET_DEGRADE,     // **多返回值在 return 处被静默截断成第一个值**（2026-11-16 加）：
                                //   `func f(): int { return two() }`（two 声明返回 [int,int]）
                                //   ⇒ 只交出第 1 个值，其余**静默丢掉**（走的是
                                //   `type_is_compatible` 的"非解构上下文退化成首元素"规则）。
                                //   这条规则本身要留（`int a = two()` 取首值是合法写法），
                                //   但"在 return 处把别的函数的多返回值当单值交出去"几乎必然
                                //   是漏写/抄错（2026-11-16 实测：用户看到 `return two()`
                                //   能编过、只拿到 5，觉得不对劲 ⇒ 补提示，不改语义 ✓）
                                //   ⚠ 只在"函数**声明了**具体单值返回类型"时报：声明成 any /
                                //     省略返回类型的情形太随意，报了是噪音 ✗
    WARN_NULLABLE_FLOW,         // **可空变量流入非可空位置**（2026-11-18 加，F2 的 L2）
                                //   `P? q = null; P w = q;` 两行就把 null 洗回"非可空"
                                //   ⇒ 只禁 `T x = null`（L1）挡不住。四条通路：
                                //   变量声明 / 赋值 / 实参 / `return`。
                                //   ⚠ 带**收窄**：`if q != null { … }` 的 then 分支、
                                //     `if q == null { return }` 之后的代码里 q 视作非空 ⇒ 不报
                                //     （先判空再用是最常见也最正确的写法 ✗ 报了就没法用）
    // 注：`WARN_NULL_LITERAL`（非可空类型 ← null 字面量）已于 2026-11-18 **升为错误**
    //     （F2 的 L3，`ERR_TYPE_MISMATCH`，见 semantic_visit_ast.c 的 check_null_literal）——
    //     存量 25 处已全部迁移到 `T?`，不再需要"先警告一轮"的过渡态 ✓
    WARN_BUILTIN_MODULE_SHADOWED, // **内置模块名被同名东西遮蔽**（2026-11-18 加；两种来源）：
                                //   ① 同名 .leno **文件**：`import ffi` 原本只写裸名 ⇒ 解析器先在
                                //      本目录找 ffi.leno，一旦命中就把「内置模块 ffi」换成那个脚本
                                //      文件 ✗ 全程零提示。实测（Android 示例目录里放了测试文件
                                //      ffi.leno）：`ffi.load(...)` 那一行报「函数未定义」，位置/文案
                                //      跟真实原因（模块被换掉了）毫无关系 ✗
                                //      ⇒ 现在**内置模块名优先**，被忽略的文件必须报出来。
                                //   ② 同名**变量/形参**（2026-11-28 加）：`func f(Array[int] bytes)`、
                                //      `var files = …`。`x.方法(...)` 一律建成"模块调用"（见 parse_dot）
                                //      ⇒ 语义层曾先判"是不是内置模块"并报「模块 'bytes' 未导入」✗。
                                //      现已改成**局部变量优先**，但撞名本身仍是坑（本作用域里
                                //      `bytes.xxx()` 不再是模块调用，`import bytes` 也救不回来）
                                //      ⇒ 报一条 warning 把话说清（不改语义 ✓）
    WARN_CROSS_TYPE_EQ,         // **== / != 两侧静态类型不同**（2026-12-02 加）：
                                //   `1 == "1"` 编译通过，运行期按类型标记比较 ⇒ **恒 false**
                                //   （`1 != "1"` 恒 true），不报错。两侧类型都确知且不兼容
                                //   （数值互比除外）时提示 —— 这类比较几乎必然是写错了类型。
    WARN_IS_ALWAYS_FALSE,       // **`is` 的类型检查恒为 false**（2026-12-03 加）：
                                //   左值静态类型与目标类型**都具体且确定不相容**（如 `int is string`、
                                //   `A is B` 两个不同 struct）⇒ 运行期按类型标签比较，分支永不执行。
                                //   face / any / 泛型 / 数值族 / 可空收窄（`int? is int`）一律跳过。
    WARN_PAYLOAD_ENUM_TAG_CASE, // **载荷 enum 的 switch case 写成纯数字**（2026-12-03 加）：
                                //   降级后 case 会跟隐藏的 `tag` 比较 —— `case 0` 命中第 0 个
                                //   成员（`Msg.progress`），**成员声明顺序一变就静默走错分支**。
                                //   正确写法是成员模式 `case Msg.progress(d, t)`。用警告提示
                                //   （有人可能有意按 tag 做底层匹配）。
    WARN_CALLBACK_EXTRA_PARAM,  // **Array 回调声明了多余形参**（2026-12-03 加）：
                                //   map/filter 只传 (元素, 索引)、sort 传 (a, b)、reduce 传
                                //   (累加器, 元素, 索引)；多出来的形参运行期恒为 null ——
                                //   `func(int x, int i, string z) { return z + "!" }` 会静默
                                //   产出 "null!"。用警告（不打断既有代码）。
    WARN_BITFIELD_OVERRANGE,    // **cstruct 位域写入的字面量超出声明宽度**（2026-12-03 加）：
                                //   `u32 x : 3` 写 `t.x = 9` 运行期按位截断成 1；`i8 y : 3`
                                //   写 5 变 -3。截断是**有意支持**的语义（assert/
                                //   test_cstruct_bitfield 就断言这一点）⇒ 用警告提示，
                                //   不打断既有代码。
    WARN_GENERIC_TO_CONCRETE,   // **泛型值流入具体类型**（2026-12-04 加）：
                                //   泛型函数/方法体里 `string s = x`（x 的类型是 T）、
                                //   `func name(): string { return self.v }`（v 是 T）——
                                //   编译通过，实例化成 `f(1)` / `Box[int]` 后，局部量/返回值
                                //   里真的装着 int（静默错值）。T 到调用点才知道 ⇒ 定义处
                                //   用警告点名；约束匹配（`[T: int]` 流入 int）不报。
    WARN_GENERIC_CONCRETE_VALUE, // **具体值流入类型形参 T**（2026-12-04 加）：
                                //   泛型函数/方法体里 `func f[T](...): T { return 0 }`、
                                //   `self.v = 0`（v 的类型是 T）—— 编译通过，实例化成
                                //   `f[string]` 后返回值/字段里真的装着 int（静默错值）。
                                //   T 具体是什么要到调用点才知道 ⇒ 定义处无法判错，用警告
                                //   点名"只对部分类型实参成立"（约束为具体内建类型且匹配的
                                //   `[T: int]` + `return 0` 不报）。
} WarnType;

// ============================================================================
// 词法分析 Token 类型
// ============================================================================

typedef enum {
    TOK_EOF,
    TOK_IDENT,
    TOK_NUM,
    TOK_STRING,
    TOK_PLUS, TOK_MINUS, TOK_STAR, TOK_SLASH, TOK_MOD,  // + - * / %
    TOK_INC, TOK_DEC,  // ++ 和 --
    TOK_PLUSEQ, TOK_MINUSEQ, TOK_STAREQ, TOK_SLASHEQ, TOK_MODEQ,  // += -= *= /= %=
    TOK_EQ, TOK_EQEQ, TOK_NEQ, TOK_LT, TOK_GT, TOK_LE, TOK_GE,
    TOK_BITAND, TOK_BITOR, TOK_BITXOR, TOK_BITNOT,  // & | ^ ~
    TOK_BITANDEQ, TOK_BITOREQ, TOK_BITXOREQ,  // &= |= ^=
    TOK_SHL, TOK_SHR,  // << >>
    TOK_USHR,  // >>> (逻辑右移/无符号右移)
    TOK_SHLEQ, TOK_SHREQ,  // <<= >>=
    TOK_USHREQ,  // >>>= (逻辑右移复合赋值)
    TOK_LPAREN, TOK_RPAREN, TOK_LBRACE, TOK_RBRACE,
    TOK_LBRACKET, TOK_RBRACKET,
    TOK_COMMA, TOK_SEMI, TOK_COLON, TOK_DOT,
    TOK_AT,            // '@' —— 注解前缀（2026-10-31，见 LenoDocsSrc/site/注解系统与optkeys设计草案.html）
    TOK_IF, TOK_ELSE, TOK_EIF, TOK_THEN, TOK_FUNC, TOK_RETURN, TOK_WHILE, TOK_FOR, TOK_TO, TOK_BREAK, TOK_CONTINUE,
    TOK_SWITCH, TOK_CASE, TOK_DEFAULT,
    TOK_VAR, TOK_CONST, TOK_TRUE, TOK_FALSE, TOK_NULL,
    TOK_AND, TOK_OR, TOK_NOT, TOK_IS, TOK_IN, TOK_NOT_IN, TOK_QUESTION, TOK_QUESTION_DOT, TOK_NULL_COALESCE, TOK_FAT_ARROW, TOK_IMPORT, TOK_EXPORT, TOK_AS, TOK_USE,
    TOK_TRY, TOK_CATCH, TOK_THROW, TOK_FINALLY,
    TOK_DEFER,         // defer 表达式（作用域退出时执行；parser 阶段降级成 try/finally）
    TOK_STRUCT,        // struct 关键字
    TOK_ENUM,          // enum 关键字
    TOK_FACE,          // face 关键字
    TOK_IMPL,          // impl 关键字（struct 头部：声明实现了哪些 face）
TOK_EXTEND,        // extend 关键字（顶层：把 target struct 的方法写到别处，2026-11-02）
                   //   ⚠ 与 impl 是两件事：impl 声明"实现了接口"，方法体仍在 struct 内；
                   //     extend 是把方法体**搬出去**，不产生子类型、不改布局 ✓
    TOK_NEW,           // new 关键字（struct 实例化）
    TOK_ALIAS,         // alias 关键字（类型别名）
    TOK_PRI,           // pri 关键字（struct 成员私有：默认全公有，只有标了 pri 的才拦 ✓）
    TOK_MUT,           // mut 关键字（struct 方法：声明"会改结构"，2026-11-26）
                       //   用途：`for 容器 to x { 容器.mut方法(...) }` 能报警告，而**不需要**
                       //   编译器去背任何模块的方法名（信息来自这个声明，不是名字猜测）。
                       //   语义与 pri 同槽位（都写在 func 前面，可任意顺序、可同时用）。
    // 类型关键字
    TOK_INT_TYPE, TOK_FLOAT_TYPE, TOK_STRING_TYPE, TOK_BOOL_TYPE, TOK_ARRAY_TYPE, TOK_DICT_TYPE, TOK_ANY_TYPE,
    // TOK_BINT 已移除（int 统一对外，Bint 仅作为内部 TYPE_BIGINT 存在）
    TOK_FILE_TYPE, TOK_PTR_TYPE,
    TOK_SOCKET_TYPE,     // Socket 类型
    TOK_CHANNEL_TYPE,    // Channel 类型
TOK_ATOMIC_TYPE,     // Atomic 类型（2026-11-26）
    TOK_THREAD_TYPE,     // Thread 类型
    TOK_FUTURE_TYPE,     // Future 类型
    // C 布局类型关键字
    TOK_I8, TOK_U8,           // i8, u8
    TOK_I16, TOK_U16,         // i16, u16
    TOK_I32, TOK_U32,         // i32, u32
    TOK_I64, TOK_U64,         // i64, u64
    TOK_F32, TOK_F64,         // f32, f64
    TOK_C_INT, TOK_C_UINT,    // c_int, c_uint
    TOK_C_LONG, TOK_C_ULONG,  // c_long, c_ulong
    TOK_C_LONGLONG, TOK_C_ULONGLONG,  // c_longlong, c_ulonglong
    TOK_C_SIZE, TOK_C_SSIZE,  // c_size, c_ssize
    // C struct 关键字
    TOK_CSTRUCT,         // cstruct
    TOK_UNION,           // union（C 布局联合体，2026-11-12 加）
    TOK_CLIB,            // clib - C 库函数签名声明
    TOK_CFUNC,           // cfunc - C 回调函数签名声明
    // 字符串类型关键字
    TOK_STR8,           // str8 - C char* 字符串指针
    TOK_STR16,          // str16 - UTF-16 字符串数组
    // cstruct 布局属性（保留枚举值，不再作为关键字使用）
    // packed 和 align 现在是"上下文关键字"——在 parser 中通过文本匹配识别
    TOK_PACKED,         // packed - 取消 cstruct 字段间 padding（保留，未使用）
    TOK_ALIGN,          // align(N) - 指定 cstruct 整体对齐边界（保留，未使用）
    // 字符串插值 - 简化设计
    TOK_INTERP_STRING,   // $" 开始
    TOK_INTERP_PART,     // 字符串片段
    TOK_INTERP_END,      // " 结束
    // 原始字符串字面量
    TOK_RAW_STRING,      // @" 开始
    TOK_INTERP_RAW_PART, // $@"..." 里的文本片段（不处理 \ 转义，"" 表示一个引号）
    // 协程关键字
    TOK_ASYNC,           // async 关键字
    TOK_AWAIT,           // await 关键字
    // 错误 token
    TOK_ERROR,           // 词法错误，用于错误恢复
    // ★ 2026-11-02（B1）：空值合并赋值（`??` 紧跟 `=`）
    //   追加在**枚举末尾**而不是紧跟 TOK_NULL_COALESCE：tok 值不被序列化，但挪动
    //   整段枚举会同时改掉之后所有 token 的数值（调试器/日志里对不上号），
    //   而这里没有任何按数值范围遍历的代码 ⇒ 追加最省事、零风险。
    TOK_COALESCE_ASSIGN, // 空值合并赋值（?? 紧跟 =，见 lexer 的 '?' 分支）
} LenoTokenType;

// ============================================================================
// 类型系统
// ============================================================================

typedef enum {
    TYPE_UNKNOWN,   // 未知/未指定类型
    TYPE_INFER,     // 类型推断
    TYPE_INT,       // 整数
    TYPE_FLOAT,     // 浮点数
    TYPE_STRING,    // 字符串
    TYPE_BOOL,      // 布尔值
    TYPE_ARRAY,     // 数组
    TYPE_DICT,      // 字典
    TYPE_BIGINT,    // 大整数
    TYPE_NULL,      // null 类型
    TYPE_FILE,      // 文件类型
    TYPE_ANY,       // 任意类型
    TYPE_FUNCTION,  // 函数类型
    TYPE_STRUCT,    // 结构体类型
    TYPE_FACE,      // 接口类型
    TYPE_ENUM,      // 枚举类型
    TYPE_PTR,       // FFI 指针类型
    // C 布局类型
    TYPE_I8, TYPE_U8,           // i8, u8
    TYPE_I16, TYPE_U16,         // i16, u16
    TYPE_I32, TYPE_U32,         // i32, u32
    TYPE_I64, TYPE_U64,         // i64, u64
    TYPE_F32, TYPE_F64,         // f32, f64
    TYPE_C_INT, TYPE_C_UINT,    // c_int, c_uint
    TYPE_C_LONG, TYPE_C_ULONG,  // c_long, c_ulong
    TYPE_C_LONGLONG, TYPE_C_ULONGLONG,  // c_longlong, c_ulonglong
    TYPE_C_SIZE, TYPE_C_SSIZE,  // c_size, c_ssize
    TYPE_CSTRUCT,               // cstruct
    TYPE_CLIB,                  // clib - C 库函数签名类型
    TYPE_CFUNC,                 // cfunc - C 回调函数签名类型
    TYPE_STR8,                 // str8 - C char* 字符串指针
    TYPE_STR16,                 // str16 - UTF-16 字符串数组
    TYPE_PTR_GENERIC,           // 泛型指针 Ptr[T]
    TYPE_THREAD,                // 线程类型
    TYPE_CHANNEL,               // Channel 类型
    TYPE_ATOMIC,                // Atomic 类型（2026-11-26）
    TYPE_FUTURE,                // Future 类型（异步结果）
    TYPE_SOCKET,                // Socket 类型
    TYPE_GENERIC_PARAM,         // 泛型类型参数（如 T、U）
    TYPE_MULTI_RET,             // 多返回值类型 [T1, T2, ...] 或 {"k": T1, ...}
    /* 语义错误占位：根因已经报过（如"没有方法"），下游的类型检查一律跳过，
     * 避免同一个错误衍生出声明/返回/实参等一串级联诊断。
     * 有错误时编译不会进入 codegen ⇒ 本类型不会写进字节码 ✓ */
    TYPE_POISON,
    TYPE_KIND_COUNT,            // TypeKind 枚举数量（用于数组边界检查）
} TypeKind;

typedef struct TypeInfo TypeInfo;

struct TypeInfo {
    TypeKind kind;
    TypeInfo* element_type;  // 数组元素类型
    TypeInfo* key_type;      // 字典键类型
    TypeInfo* value_type;    // 字典值类型
    // 函数类型相关
    TypeInfo* return_type;   // 函数返回类型
    TypeInfo** param_types;  // 函数参数类型数组
    int param_count;         // 函数参数数量
    // 结构体类型相关
    char* struct_name;       // 结构体名称 / face 名称 / cstruct/clib/cfunc 名称
    // ★ US1（2026-10-12，见 LenoDocsSrc/site/类型可见性与use逃生阀修复追踪.html）：类型名**在源码里带的
    //   模块前缀**（`m.Pt` 里的 `m` —— 写的是**模块别名**，不是模块真名 ✓）。
    //   · 语义：只在"解析阶段"有意义 —— `resolve_alias_in_type()` 见到它就等价执行一次
    //     **隐式 `use m.Pt`**（复用同一实现 ⇒ 报错文案与可用性判据不可能漂移 ✓），
    //     随后**清空**（归一化之后，它与"用 use 导入的普通名字"完全无异 ✓）。
    //   · ⚠ **不参与 `type_equals`**：它是归一化前的临时标记，参与比较会把 `m.Pt` 与 `Pt`
    //     误判成不同类型（见 src/type.c 的说明 ✓）。
    char* module_qualifier;
    // 泛型类型参数
    char* type_param_name;   // 泛型类型参数名（如 "T", "U"）
    char* constraint_name;   // 泛型约束 face 名（如 "Comparable"），NULL 表示无约束
    // 泛型 struct 实例化时的具体类型参数（如 Box[int] 的 int）
    TypeInfo** generic_args; // 具体类型参数数组
    int generic_count;       // 类型参数数量
    int nullable;            // 可空类型标记：1=Type?，0=Type
    // ★ 2026-11-27：**frozen 位**（`Frozen[T]`，见 LenoDocsSrc/大对象零拷贝共享设计.md §3.5）
    //   为什么不新增 TypeKind：读特化的判据就是静态 kind（codegen_expr.c:782 / codegen_stmt.c:1790），
    //   新 kind 会让 `f[i]` 全部回落通用 OP_INDEX（恰好在拖慢大对象读）。
    //   语义：kind 仍是底层类型（ARRAY/DICT/STRUCT/...），这一位只表示"不可写 + 跨线程共享"。
    //   类型规则：frozen ↔ 可变 **双向不兼容**（必须显式 _freeze()/_thaw()）。
    int frozen;              // 0=普通，1=Frozen[...]（只读视图）
    // 位置信息（用于错误报告）
    int line;                // 类型在源代码中的行号（1-based），0 表示未知
    int column;               // 类型在源代码中的列号（1-based），0 表示未知
    // 驻留标记：1=运行时共享的驻留类型（如 Array[int]），不可被 type_free 释放
    int interned;
};

// ============================================================================
// native 类型规格（NativeTypeSpec / NativeStructSpec）—— native 模块声明类型的**唯一来源**
// ----------------------------------------------------------------------------
// 为什么要有：native 方法元数据（ModuleMethodMeta）过去只有"**一个** TypeKind 槽"
//   （return_type + return_element_type），表达不了 `Array[DirEntry]` / `Dict[string,string]`
//   这类**参数化或带名字**的类型 ⇒ 编译器只能拿到"无名 struct / 裸容器"，字段和泛型实参全丢。
//   模块侧写**一份** static 规格，编译期由 native_type_spec_to_info() 转 TypeInfo、
//   运行期由 native_struct_def_for() 按**同一份规格、同一字段顺序**造 ObjStructDef
//   ⇒ 编译期字段索引与运行期槽位不可能各自漂（历史上就吃过"两边各写一份"的亏）。
// 用法（模块的 xxx_init_module 里各写一次即可）：
//     static const NativeTypeSpec S_STRING   = { NTYPE_STRING, NULL, NULL, NULL, 0, -1 };
//     static const NativeTypeSpec S_STRARR[] = { {NTYPE_ARRAY, NULL, &S_STRING, NULL, 0, -1} };  // 元素
//     static const char* DIRENTRY_FIELDS[] = {"root", "dirs", "files"};
//     static const NativeTypeSpec* DIRENTRY_TYPES[] = { &S_STRING, &S_STRARR[0], &S_STRARR[0] };
//     static const NativeStructSpec DIRENTRY = { "dirs", "DirEntry", 3, DIRENTRY_FIELDS, DIRENTRY_TYPES };
//     static const NativeTypeSpec S_DIRENTRY  = { NTYPE_STRUCT, "DirEntry", NULL, NULL, 0, -1 };
//     static const NativeTypeSpec S_DIRENTRY_ARR[] = { {NTYPE_ARRAY, NULL, &S_DIRENTRY, NULL, 0, -1} };
//     native_register_struct_spec(&DIRENTRY);
//     native_register_module_method("dirs", "walk_entries", fn, &S_DIRENTRY_ARR[0], params);
// ⚠ 被引用的 struct 规格**必须也注册**（native_register_struct_spec），否则编译期字段解析
//   会找不到字段表（运行期同样造不出定义）。
// ⚠ native struct 与脚本 struct 共用**同一个全局名字空间**（按名字索引）⇒ 取名请避免与
//   用户类型撞（如 `DirEntry` 这种模块专属名）。2026-09-27 起两条兜底：
//   ① `use <module>.<Type>` 可显式导入（显式、作用域内、可发现 —— 见 semantic 的 AST_USE）；
//   ② 脚本 struct 与已注册的 native 类型**同名**时给编译期警告（WARN_NATIVE_TYPE_NAME_CLASH），
//      提示"字段解析会优先用脚本定义、而 native 值按 native 规格解释"。
// ============================================================================
typedef enum {
    NTYPE_ANY = 0,      // 无约束（等价 TypeInfo 的 TYPE_ANY）
    NTYPE_INT,
    NTYPE_FLOAT,
    NTYPE_STRING,
    NTYPE_BOOL,
    NTYPE_NULL,
    NTYPE_ARRAY,        // sub  = 元素类型（**sub == NULL = "元素类型未指定"**，与老的
                        //        `TYPE_ARRAY + TYPE_UNKNOWN` 逐字等价 ⇒ 编译器拿到裸 Array）
    NTYPE_DICT,         // sub  = 键 K；sub2 = 值 V（两者皆 NULL = 裸 Dict，同老口径）
    NTYPE_STRUCT,       // name = 结构体名（字段表见同名的 NativeStructSpec）
    NTYPE_PTR_GENERIC,  // sub  = 元素类型（Ptr[T]）
    // ---- 以下为"补齐 237 个调用点"时新增（**追加在末尾**：既有数值不变，避免影响任何
    //      按数值使用的旧二进制）。它们只用于 native 返回类型的顶层声明。 ----
    NTYPE_PTR,          // 裸指针 Ptr（无元素类型）
    NTYPE_FILE,
    NTYPE_SOCKET,
    NTYPE_CHANNEL,
    NTYPE_ATOMIC,
    NTYPE_THREAD,
    NTYPE_FUTURE,
    // ---- "引用第 0 个实参"的**关系型**标签（2026-09-27）----
    //   为什么需要：容器方法常返回"入参里那个容器的元素/键/值" —— `arrays.copy(xs)` 真实类型是
    //   `Array[T]`、`d.keys()` 是 `Array[K]`。写成 `Array[any]` 会把元素类型丢掉；写成具体类型
    //   （如 `Array[int]`）更是错的（会拒绝 `Array[DirEntry]`）。这里把"关系"表达出来，由语义侧
    //   在**调用点**用实参的实际类型替换（见 native_type_spec_to_info_with_args）。
    //   ⚠ 只支持"第 0 个实参"（模块形式的首个实参 / 实例形式的**接收者**）—— 现有两个真实用户
    //     （arrays / dicts）都只需它；将来要"第 N 个实参"再补 index 字段（YAGNI）。
    //   ⚠ 实参缺失或类型不明（裸 `Array` / 裸 `Dict`）⇒ 解析成 TYPE_ANY（自然退化到旧行为）。
    //   ⚠ 只影响**编译期推断**：规格不进字节码 ⇒ 不需要升 LENO_BIN_VERSION。
    NTYPE_ARG0_ELEM,    // 第 0 个实参的元素类型（Array[T] 的 T）
    NTYPE_ARG0_KEY,     // 第 0 个实参的键类型（Dict[K,V] 的 K）
    NTYPE_ARG0_VALUE,   // 第 0 个实参的值类型（Dict[K,V] 的 V）
    // ---- "回调返回类型"标签（2026-09-28，⓪ 族声明化）----
    //   含义：第 arg_index 个实参是**回调** ⇒ 推它的返回类型（内联闭包推函数体 / 命名函数取
    //   声明返回类型）。此前的 map/reduce/threads.start 各自在语义层硬编码 if 链（三份手写
    //   拷贝、精度互不一致）⇒ 收敛后注册即数据，语义侧只有一个通用推断点。
    //   下标约定与 ARG0_* 一致：实例形态接收者 = 0、实参顺延；模块形态 0 = 首实参。
    //   ⚠ 结构解析器（native.c）**解析不了**它 —— 需要语义侧先推好 T，再经
    //     native_type_spec_to_info_with_cb() 代入；推不出 ⇒ 该节点给 NULL（顶层自然回落
    //     Kind 槽旧行为，宁漏勿误报 ✓）。
    //   acc_index >= 0 ⇒ **reduce 语义**：守卫时第 0 参 = 第 acc_index 个实参的类型（累加器）、
    //     第 1 参 = 元素；< 0 ⇒ map 语义（第 0 参 = arg0 的元素）。
    NTYPE_ARG_CB_RET,   // 第 arg_index 个实参（回调）的返回类型
    // ---- "按实参个数选形态"标签（2026-09-28）----
    //   双形态内置函数（同名两种用法、返回类型不同，如 `_env`：1 参读 ⇒ string、
    //   2 参写 ⇒ bool）单一静态类型必谎报其一，Kind 槽也表达不了 arity 分支 ⇒
    //   规格层声明：实参数 < arg_index 取 sub 形态，否则取 sub2 形态。
    //   ⚠ 结构解析器（native.c 的 native_type_spec_to_info*）**解析不了**它 ——
    //     需要调用点实参个数 ⇒ 语义侧先经 native_type_spec_resolve_for_call()
    //     定型成具体子规格，再走正常解析。
    NTYPE_BY_ARITY,     // 按 argc 分支：argc < arg_index ⇒ sub，否则 ⇒ sub2
    // 第 0 个实参的**二层**元素类型（Array[Array[T]] 的 T），flatten 用
    NTYPE_ARG0_ELEM2,
    // ---- `_freeze` / `_thaw` 的"跟随第 0 个实参"（2026-11-27）----
    //   NTYPE_ARG0_FROZEN：返回 arg0 类型的**副本 + frozen 位**（`Frozen[T]`）
    //   NTYPE_ARG0_THAWED：返回 arg0 类型的**副本、清 frozen 位**（解冻回可变的 T）
    //   为什么要关系标签：`_freeze(Array[int])` 的返回类型不是固定的 `Array`，
    //   而是"和实参同形、只是不可写" —— 写成 `Array[any]` 会把元素类型丢掉，
    //   后续 `f[0]` 就退化成 any（编译期检查全丢）。
    NTYPE_ARG0_FROZEN,
    NTYPE_ARG0_THAWED,
    // ---- "可空"包装（2026-10-28）----
    //   含义：**内层规格（sub）描述的类型是可空的**（Leno 侧写 `T?`）。
    //   为什么需要：规格是 native 返回/字段类型的**唯一来源**，此前只能表达"非可空 T" ⇒
    //     调用点拿到的静态类型永远是 T。于是 `var r = _exec(...)`（_exec 在首参不是
    //     string / 分配失败时确实返回 null）推出来的是**非可空** `struct ExecResult`，
    //     紧跟的 `if r != null` 会触发「struct 与 null 比较」误报；正确写法得手写
    //     `ExecResult? r = _exec(...)` —— 这与 `var` 的语义（"跟随返回值类型"）矛盾，
    //     实际踩到的地方只好留注释绕开（sdl_capture.leno / screenshot_hotkey.leno，
    //     见 LenoDocsSrc/site/待修_编译与语义问题.html §1）。
    //   为什么用 tag 而不是给 NativeTypeSpec 加 int 字段：全仓 40+ 处规格都是**位置式**
    //     初始化，加字段会让它们全部触发 -Wmissing-field-initializers（实测 40 条噪音），
    //     而"没写就是非可空"正是我们要的默认值 ⇒ 用包装 tag 表达，既有规格逐字不变 ✓
    //   ⚠ 结构解析器要**先剥壳**再解析 sub（见 native_type_spec_to_info_impl）；
    //     `native_spec_kind` 取内层的 kind；LSP/诊断渲染成 `内层?`。
    NTYPE_NULLABLE,
} NativeTypeTag;

typedef struct NativeTypeSpec {
    NativeTypeTag tag;
    const char* name;                  // NTYPE_STRUCT 的类型名；其余传 NULL
    const struct NativeTypeSpec* sub;  // 容器元素 / Dict 的 K / Ptr 的元素
    const struct NativeTypeSpec* sub2; // Dict 的 V（其余传 NULL）
    // ---- 关系型下标（仅 NTYPE_ARG_CB_RET 用；其余传 0 / -1 即可）----
    int arg_index;                     // 回调所在的实参下标（接收者 = 0，见上）
    int acc_index;                     // reduce 语义的累加器实参下标；非 reduce 传 -1
} NativeTypeSpec;

typedef struct NativeStructSpec {
    // **拥有 / 导出**这个类型的 native 模块名（`use <module>.<Type>` 的左侧）。
    //   2026-09-27 起必须有：`use dirs.DirEntry` 通道与"脚本 struct 撞名"的诊断都靠它定位来源。
    //   （只做纯名字查表的老接口 native_find_struct_spec 不受影响。）
    const char* module_name;
    const char* name;                          // 类型名（Leno 侧写这个）
    int field_count;
    const char* const* field_names;            // 与 field_types **同序** ⇒ 下标即字段号
    const NativeTypeSpec* const* field_types;
} NativeStructSpec;

// 类型系统 API
TypeInfo* type_new(TypeKind kind);
// 获取驻留的数组类型 Array[elem_kind]（每个线程缓存一份，重复调用返回同一实例）
TypeInfo* type_get_array_cached(TypeKind elem_kind);
TypeInfo* type_array(TypeInfo* element_type);
TypeInfo* type_dict(TypeInfo* key_type, TypeInfo* value_type);
TypeInfo* type_ptr_generic(TypeInfo* element_type);
// Channel[T] / Thread[T]（TH4，2026-10-12）：元素槽 = `receive()` / `join()` 的返回类型。
//   ⚠ 都**不是新 kind** —— 就在 TYPE_CHANNEL / TYPE_THREAD 的 element_type 槽上挂 ✓
//   （element_type == NULL 即裸 `Channel` / `Thread` = 元素类型未知）
TypeInfo* type_channel_generic(TypeInfo* element_type);
TypeInfo* type_thread_generic(TypeInfo* element_type);
// Frozen[T]（2026-11-27）：**不是新 kind**，只是给 inner 打 frozen 位（见 TypeInfo.frozen）。
//   所有权：消费 inner（内部会深拷贝一份再释放原名，避免改到驻留/共享实例）。
TypeInfo* type_frozen(TypeInfo* inner);
// Future[T]（T3，2026-10-12）：元素槽 = `await` 解包出来的类型。
//   element_type == NULL 即裸 `Future`（元素未知 ⇒ `await` 退回旧的"调用点启发式" ✓）
TypeInfo* type_future_generic(TypeInfo* element_type);
TypeInfo* type_function(TypeInfo* return_type, TypeInfo** param_types, int param_count);
TypeInfo* type_generic_param(const char* name);  // 创建泛型类型参数 T, U 等
TypeInfo* type_generic_param_constrained(const char* name, const char* constraint);  // 创建带约束的泛型类型参数
TypeInfo* type_multi_ret(TypeInfo** ret_types, int count);  // 创建多返回值类型 [T1, T2, ...]
int type_has_generic(TypeInfo* type);             // 类型是否包含泛型参数
int type_has_infer_as_param(TypeInfo* type, TypeKind* out_parent_kind);  // 类型是否将 var 用作了类型参数
TypeInfo* type_substitute(TypeInfo* type, const char* param_name, TypeInfo* concrete);  // 类型替换
void type_free(TypeInfo* type);
int type_equals(TypeInfo* a, TypeInfo* b);
TypeInfo* type_copy(TypeInfo* type);
const char* type_to_string(TypeInfo* type);
const char* type_kind_to_string(TypeKind kind);
// 宿主字节序 —— 只有**位域**的布局依赖它（bit_offset 从 LSB 起算）。
//   大端平台上位域会**静默读反**，所以语义层在定义位域时直接报错（见 visit_ffi.inc）。
//   MSVC 不定义 __BYTE_ORDER__，但 Windows 支持的架构都是小端 ⇒ 默认 0 正确。
#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && \
    (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
#define LENO_HOST_BIG_ENDIAN 1
#else
#define LENO_HOST_BIG_ENDIAN 0
#endif

int type_is_compatible(TypeInfo* target, TypeInfo* source);
// clib 实参的兼容性：比赋值宽一档（Ptr[T] ↔ Ptr[U] 放行，因为实参直接进 C、没有
// "按元素类型解引用"的函数体）。理由见 type.c 的说明。
int type_is_clib_arg_compatible(TypeInfo* expected, TypeInfo* actual);
// 整数类判定（口径：**枚举 = int**，C 布局整型也算整数）——凡是"必须是整数"的地方都该走它，
//   别再各写一份 `kind == TYPE_INT` 的小判据（历史教训：抄漏一处就出「期望 'int'，但传入 'int'」
//   这类自相矛盾的假报错，见 2026-10-12 的那批修复 ✓）
int type_is_integer_kind(TypeKind kind);
TypeKind token_to_type_kind(LenoTokenType token);
int type_is_nullable(TypeInfo* type);

// C 布局类型 API
int c_layout_type_size(TypeKind kind);
int c_layout_type_align(TypeKind kind);
int c_layout_align_up(int offset, int alignment);
int c_layout_is_valid_field_type(TypeKind kind);
int is_c_layout_type(TypeKind kind);
TypeKind c_layout_type_to_leno(TypeKind kind);

// ============================================================================
// 符号类型
// ============================================================================

typedef enum {
    SYM_GLOBAL,      // 全局变量
    SYM_GLOBAL_FUNC, // 全局函数
    SYM_LOCAL,
    SYM_PARAM,
    SYM_UPVALUE,
    SYM_NATIVE,      // native 函数
    SYM_MODULE,      // 模块级别的变量或函数
    SYM_TYPE,        // 类型定义（enum、struct），不占用运行时索引
    SYM_STRUCT,      // struct 类型定义
    SYM_CSTRUCT,     // cstruct 类型定义
    SYM_CLIB,        // clib 类型定义
    SYM_CFUNC,       // cfunc 回调签名定义
    SYM_ENUM,        // enum 类型定义
    SYM_FUNC_ALIAS,  // use 导入的模块函数别名
} SymKind;

// ========== native 注册的**参数规格**（2026-10-02；模块式与实例式共用）==========
//   为什么放这个底层头：`leno_value.h`（各类型的包装声明）与 `method_table.h` 都要用到它，
//   放这里两边都能拿到，也不会造成头文件互相包含 ✓
//   ── 参数个数标记（**不要再写裸 -1**）──
//   `-1` 过去同时承担两种意思（"这个方法可变参数" / "个数不限"）⇒ 一个数字两种含义，读代码只能猜 ✗
#define NATIVE_ARITY_VARARG (-200)  // arity 位：可变参数（个数范围看 min_arity..max_arity）
#define NATIVE_ARITY_ANY    (-1)    // min/max 位：不限（只有 max_arity 用得到）

typedef struct {
    int arity;                // 定长个数；或 NATIVE_ARITY_VARARG
    int min_arity;            // 仅可变：最少实参（定长时无意义）
    int max_arity;            // 仅可变：最多实参（NATIVE_ARITY_ANY = 不限）
    int declared_count;       // declared 的有效长度（0 = 不声明任何类型）
    const TypeKind* declared; // 前 declared_count 个实参的类型
    TypeKind tail_type;       // 其余实参的类型（TYPE_ANY = 不查）
} NativeParamSpec;

// 三个构造宏：同一形状在全仓库**写法完全一致**，且 count 由 sizeof 推出 ⇒ 不可能与个数打架 ✓
//   ⚠ NATIVE_FIXED(types) 的 types 必须是**真正的数组**（不能是数组指针，否则 sizeof 退化）
#define NATIVE_FIXED(types) \
    (NativeParamSpec){ (int)(sizeof(types) / sizeof(TypeKind)), NATIVE_ARITY_ANY, NATIVE_ARITY_ANY, \
                       (int)(sizeof(types) / sizeof(TypeKind)), (types), TYPE_ANY }
#define NATIVE_FIXED_NONE(n) \
    (NativeParamSpec){ (n), NATIVE_ARITY_ANY, NATIVE_ARITY_ANY, 0, NULL, TYPE_ANY }
#define NATIVE_VARARG(min, max, cnt, types, tail) \
    (NativeParamSpec){ NATIVE_ARITY_VARARG, (min), (max), (cnt), (types), (tail) }

#endif // LENO_TYPES_H
