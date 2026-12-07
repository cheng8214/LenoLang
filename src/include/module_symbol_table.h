#ifndef MODULE_SYMBOL_TABLE_H
#define MODULE_SYMBOL_TABLE_H

#include "leno_types.h"

// 模块函数符号
typedef struct {
    char* name;                 // 函数名
    TypeKind return_type;       // 返回类型（基本类型枚举，向后兼容）
    TypeInfo* return_type_info; // 完整返回类型信息（支持 Dict[K,V]/Array[T] 等泛型）
    char* return_struct_name;   // 如果返回类型是 struct，存储 struct 名称
    int type_param_count;       // 泛型类型参数数量（如 identity[T] 的 type_param_count=1）
    // 泛型类型形参**名**（如 ["K","V"]，长度 = type_param_count；v31 补）
    //   为什么需要：只记数量时，调用点无法把返回类型 `Pair[K, V]` 里的**占位符按名**换成
    //   调用点的类型实参（`gm.makePair[string, int]` 的静态类型会停在 `Pair[K, V]` ⇒
    //   `string k = p.getKey()` 编不过，实际类型 `struct K`）。
    //   struct **方法**侧早有这套（`ModuleStructMethod::return_generic_param_names`），
    //   模块**函数**侧一直缺 —— 这里是把它补齐。
    char** type_param_names;
    // ★ 2026-12-03（压测，.lenosymc v56）：与 type_param_names **按下标对齐**的泛型约束名
    //   （如 ["Named", NULL]；NULL/空串 = 无约束）。此前 struct 侧有、函数侧没有 ⇒ 跨模块
    //   `m.show(new Rock())`（show[T: Named]）不校验约束、运行期才炸「不存在方法 name」✗
    char** type_param_constraints;
    char* param_text;           // 原始参数文本（如 "Dict opts" 或 "string name, int age"）
    int param_count;            // 参数总数量
    int default_count;          // 有默认值的参数数量
    char** param_default_texts; // 每个参数的默认值文本（NULL 表示该参数无默认值）
    // ---- ⑱ 转正（2026-09-18 补）：参数类型 ----
    // 此前只有 `param_text` ⇒ 跨模块调用的实参**类型**判不了，语义侧只能就地解析文本
    // （那是"参数表 → 类型"的第三份实现）。现在扫描器用唯一实现 `mod_scan_params`
    // （`inc/sym_table_params.inc`）填这两个字段，随 `.lenosymc` v29 往返。
    TypeKind* param_types;      // 长度 = param_count（NULL = 未记录，消费方跳过）
    char** param_struct_names;  // 聚合类型参数（struct/face/cstruct/clib）的名字，按参数下标对齐
                                 // （无名的槽位为 NULL）
    // ---- ★ 2026-12-02（M15，`.lenosymc` v51）：参数**完整**类型 ----
    // 为什么必须再加一组：上面两个字段**表达不了元素类型** —— `Array[SongRow]` 只剩
    //   kind=TYPE_ARRAY + 无名 ⇒ 跨模块调用点既判不了元素、又不敢按"裸 Array"放行，
    //   实际做法是**整类跳过** ⇒ `f.start_download([ctx_row(row)])`（`Array[Array[string]]`
    //   传 `Array[SongRow]` 形参）编译全绿、运行期才炸「字段访问需要结构体对象」✗
    //   （LenoDocsSrc 的《语言摩擦与陷阱清单》M15，LenoMusic 线上实况）。
    // 口径：与 AST 侧 `fn->u.func.param_types[i]` 同源的 type_copy；泛型形参槽位
    //   （`T`，AST 侧记 TYPE_GENERIC_PARAM）存 NULL ⇒ 消费方跳过该位（宁漏不误报）。
    TypeInfo** param_type_infos; // 长度 = param_count（NULL = 未记录）

    int line;                   // 函数定义所在行号（1-based，0 表示未知）
    int is_async;               // 是否 `async func`（C2：扫描器要认 async，消费者侧据它
                                // 判"调用返回 Future"/发 OP_ASYNC_CALL；随 .lenosymc 往返）
    // ---- 注解 @optkeys（2026-10-31，.lenosymc v39）----
    // 逗号分隔的选项键表；NULL = 该函数没声明注解；"*" = 声明为通配（不检查）。
    // 为什么要进符号表：跨模块调用（`SDL3.createHBox({...})`）时调用方**拿不到被调函数的
    //   AST** ⇒ 只有符号表这条路能把"这个构造函数接受哪些键"带过去 ✓
    //   （模块内调用走 AST 上的 `annos`，不查这里 ✓）
    char* optkeys;
} ModuleFuncSymbol;

// 模块 struct 字段
typedef struct {
    char* name;                 // 字段名
    TypeKind type;              // 字段类型
    TypeKind element_type;      // Array[T]/Dict[K,V] 中 T/V 的类型（当 type 为 TYPE_ARRAY/TYPE_DICT/TYPE_PTR_GENERIC 时有效）
    char* struct_name;          // 类型名（当 type 为 TYPE_STRUCT/TYPE_CLIB/TYPE_CSTRUCT/TYPE_FACE 时）
    char* element_struct_name;  // Array[T]/Dict[K,V] 中 T/V 的类型名（当 element_type 为 TYPE_STRUCT/TYPE_FACE/TYPE_CSTRUCT/TYPE_CLIB 时）
    TypeInfo* type_info;        // 完整类型信息（支持 Array[Array[int]]/Array[Ptr[u8]] 等嵌套泛型类型）
                                // 非 NULL 时优先使用，element_type/element_struct_name 为向后兼容的扁平降级
    int nullable;               // 可空字段标记：1=Type?，0=Type
    // ★ 2026-12-04（压测）：cstruct 数组字段的维度（`u8 data[32]` ⇒ 32；0 = 非数组）。
    //   为什么必须进符号表：AST 侧有 `field_array_dims`，但跨模块导入时拿不到定义 AST ⇒
    //   `buf.data[0] = x` 把 `data` 当成标量 int，报「int 不支持下标赋值」（编译错）✗
    int array_dim;
    int line;                   // 字段定义所在行号（1-based，0 表示未知）
    // `pri` 成员私有（默认全公有 ⇒ 只有显式写 pri 的才是 1）
    //   为什么必须放进模块符号表（只留在 AST 不够）：**跨模块**访问时当前编译单元拿不到
    //   被导入 struct 的定义 AST ⇒ 只有符号表这条路能判私有 ✓
    int is_private;
} ModuleStructField;

// 模块 struct 方法
typedef struct {
    char* name;                 // 方法名
    TypeKind return_type;       // 返回类型（基本类型枚举，向后兼容）
    TypeInfo* return_type_info; // 完整返回类型信息（支持 Dict[K,V]/Array[T] 等泛型）
    char* return_struct_name;   // 如果返回类型是 struct，存储 struct 名称
    char* return_type_param_name; // 如果返回类型是泛型参数（如 T），存储参数名
    int return_generic_count;   // 返回类型的泛型参数数量（如 Holder[K] 的 return_generic_count=1）
    char** return_generic_param_names; // 返回类型的泛型参数名数组（如 ["K"]）
    int param_count;            // 参数数量（不包括 self）
    TypeKind* param_types;      // 参数类型数组（不包括 self）
    char** param_struct_names;  // 参数 struct/face/cstruct/clib 名数组（该参数是聚合类型时；否则 NULL）
                                // —— 此前**没有**这个字段（clib 的 ModuleClibFuncSymbol 有）⇒
                                //    扫描器虽然算出了名字（scan_struct.inc 的 param_struct_name[64]）
                                //    却没处可存 ⇒ 跨模块方法的聚合类型参数不可判（只能跳过）。
                                //    补上它，跨模块方法实参检查才能覆盖聚合参数（⑯）。
    char** param_generic_names; // 参数泛型类型参数名（如 "T", "K"），用于泛型方法参数类型检查
    // ---- ★ 2026-12-02（`.lenosymc` v55）：方法**自己的**类型形参 ----
    // 为什么必须有：`func idf[U](U x)` 跨模块调用 `u.idf[SongRow](...)` 时，调用点
    //   显式给了 `[SongRow]`，但符号表只存了"参数用到的泛型名 param_generic_names"，
    //   没有**声明顺序**的类型形参名 ⇒ 无法把 `[SongRow]` 按名代入形参里的 `U`
    //   ⇒ 检查整位跳过（`u.idf[SongRow]("hello")` 静默通过，运行期才炸）。
    // 与 ModuleFuncSymbol::type_param_names 同口径：顺序 = 声明 `[U, V]` 的顺序。
    int type_param_count;
    char** type_param_names;
    // ★ 2026-12-04（压测，`.lenosymc` v58）：与 type_param_names **按下标对齐**的泛型约束名
    //   （如 ["Named"]；NULL/空串 = 无约束）。struct 的 type_param_constraints、模块函数的
    //   同名字段早就有，**方法自己的**类型形参一直没有 ⇒ 跨模块（以及同文件调用点）
    //   `s.id(123)`（`func id[U: Named](U x)`）不校验约束，运行期才炸
    //   「类型 object 上不存在方法 name」。方法/扩展方法共用本结构 ⇒ 两处都随缓存往返。
    char** type_param_constraints;
    // ---- ★ 2026-12-02（M15 第二段，`.lenosymc` v52）：参数**完整**类型 ----
    // 与 ModuleFuncSymbol::param_type_infos 同因同口径：`param_types`(Kind) +
    //   `param_struct_names` 表达不了元素/键值类型 ⇒ `func load(Array[SongRow] jobs)`
    //   在跨模块调用点只剩裸 `Array` ⇒ 检查整类跳过 ⇒ 传 `Array[Array[string]]` 能编过、
    //   进方法访问 `jobs[0].id` 才炸「字段访问需要结构体对象」✗（M15 的同款，方法侧）。
    // 长度 = param_count（不含 self）；泛型形参槽位为 NULL（消费方跳过）。
    TypeInfo** param_type_infos;
    // ---- 默认参数（2026-10-02 补）----
    // 为什么必须有：跨模块调用点 `s.get()` 拿不到被调方法的 AST（它在另一个模块里）⇒
    //   调用点只能从符号表读"缺哪几个参数、默认值是什么"来补齐。此前这两项**只**长在
    //   ModuleFuncSymbol 上（模块级函数跨模块默认值一直是对的），struct 方法侧缺 ⇒ 交叉验证
    //   实测：`struct M { func get(int y = 7) }` 模块内 `m.get()` = 7 ✓，
    //   跨模块 `m.get()` = `<object>`、`m.sum(10)` = 随机整数 ✗（**静默垃圾**，不报错）
    // 口径与 ModuleFuncSymbol 同：数组按**参数下标**对齐（无默认值的槽位为 NULL），
    //   default_count = 有默认值的参数个数（默认值只允许在尾部）。
    int default_count;
    char** param_default_texts;
    // 原始参数文本（如 `Widget c, Dict opts` 或 `Array[Button] buttons, float spacing`）。
    //   ⚠ 为什么需要它（与 ModuleFuncSymbol::param_text 同一理由，见 ast_func_param_text）：
    //     `param_types`（TypeKind）+ `param_struct_names`（聚合名）**表达不了元素类型**——
    //     `Array[Button] buttons` 只能显示成裸 `Array`、`Ptr[u8] p` 只能显示成 `Ptr`
    //     （LSP 悬停实测：`HBox.add(Widget, Dict)` 修好了，但 `Array[Button]` 这类仍丢元素）。
    //   LSP 的悬停/参数提示读它；语义检查**不读**（继续走 param_types/param_struct_names）✓
    //   由 AST 填充器用 ast_func_param_text() 重建（类型走 type_to_string ⇒ 带元素/泛型 ✓）
    char* param_text;
    int line;                   // 方法定义所在行号（1-based，0 表示未知）
    int is_async;               // 是否 `async func` 方法（C2，同 ModuleFuncSymbol.is_async）
    // `pri` 成员私有（同 ModuleStructField.is_private 的理由：跨模块只能靠符号表判 ✓）
    int is_private;
    // ★ 2026-11-26（LENOSYMC v45）：`mut` 方法（会改结构）。
    //   为什么必须进符号表：`for st to v { st.push(x) }` 的 WARN_ITER_MUTATE 要判断
    //   "push 是不是结构性修改"，而调用方模块看不到 Containers 的方法 AST ⇒ 只能靠导出。
    int is_mut;
} ModuleStructMethod;

// 跨模块 `extend` 的登记项（2026-11-02，见 LenoDocsSrc/site/struct_extend_设计草案.html 第 12 节）
// ----------------------------------------------------------------------------
// `lib/page_download.leno` 里 `extend player.Player { func paint_dl }` ⇒ 这个模块导出
// **一条扩展记录**：目标类型 + 方法签名。
//   为什么必须进符号表：调用方（主程序）import 的是 `player`（定义模块），看不到
//   `page_download` 里的方法；只有把它登记进 page_download 的符号表，调用方 import
//   它时才能注册 `Player::paint_dl` 占位符，"方法存在"检查才通得过 ✓
//   运行期由 `OP_STRUCT_EXTEND` 真正把方法挂到 class 上（按名字查表，不需要索引）。
typedef struct {
    char* module_name;          // 目标类型所在模块的**别名**（`extend player.Player` ⇒ "player"）
    char* type_name;            // 目标 struct 名（已去掉模块前缀）
    int method_count;           // 扩展方法数量
    ModuleStructMethod* methods; // 复用方法符号结构：名字 / 参数 / 返回类型 / is_private 都在
} ModuleExtendSymbol;

// 模块 struct 符号
typedef struct {
    char* name;                 // struct 名称
    int field_count;            // 字段数量
    ModuleStructField* fields;  // 字段数组
    int method_count;           // 方法数量
    ModuleStructMethod* methods; // 方法数组
    int is_cstruct;             // 是否是 cstruct (1 = 是, 0 = 否)
    int impl_count;             // 实现的 face 数量
    char** impl_names;          // 实现的 face 名称数组
    int type_param_count;       // 泛型类型参数数量（如 Box[T] 的 type_param_count=1）
    char** type_param_names;    // 泛型类型参数名称数组（如 ["T"] 或 ["K","V"]）
    // ★ 2026-11-07：与 type_param_names **按下标对齐**的约束名数组（如 ["Comparable", NULL]）。
    //   用途：跨模块 `new m.Box[int]` 也要能校验 `struct Box[T: Comparable]` 的约束 ✓
    char** type_param_constraints;
    // 关联常量
    char** const_names;         // 关联常量名数组
    char** const_value_strs;    // 关联常量值字符串（原始文本，导入时解析）
    int const_count;            // 关联常量数量
    int def_line;               // struct 定义所在行号（1-based，0 表示未知）
    // ★ 2026-11-28：该 struct 是否对外可见（顶层 `export struct` 或经 `use` 再导出）。
    //   用途：跨模块 `new m.X()` 的导出校验 —— 符号表收录了**未导出**的 struct，
    //   没有这个标记就无法区分 `Secret`（私有）与 `Vec3`（再导出）。序列化同步（见
    //   sym_table_cache.inc，LENOSYMC 版本随之 +1）。0 = 私有/未知，1 = 可见。
    int is_exported;
} ModuleStructSymbol;

// 模块 enum 符号
typedef struct {
    char* name;                 // enum 名称
    int member_count;           // 成员数量
    char** member_names;        // 成员名称数组
    int64_t* member_values;     // 成员值数组（int64_t，支持 >= 2^31 的位标志值）
    // ★ 2026-11-10（P4 enum 载荷，LENOSYMC v44）：成员载荷（带载荷 enum 跨模块要用）
    //   member_param_counts[i] = 第 i 个成员（tag = i）的参数个数；0 = 纯 int 成员。
    //   member_param_types[i][k] = 第 k 个参数的类型（仅 counts[i] > 0 时非空）。
    //   纯 int 枚举这两个字段全为 NULL —— 老缓存/老模块行为零变化。
    //   为什么放这里（而不是 ModuleStructSymbol）：消费端 `use m.Msg` 时命中哪条分支取决于
    //   **符号表里有什么**，而 enum 符号是 parser AST 填充器**一定**会产出的那个（合成的
    //   隐藏 struct 是语义阶段才造的，不保证在表里）⇒ 载荷信息挂在 enum 符号上最可靠 ✓
    int* member_param_counts;
    TypeInfo*** member_param_types;
    // ★ 2026-11-28：该 enum 是否对外可见（顶层 `export enum` 或经 `use` 再导出）。
    //   用途：跨模块 `m.Secret.A` / `m.Secret s` / `use m.Secret` 的导出校验 ——
    //   符号表收录了**未导出**的 enum，没有这个标记就无法区分私有与导出。
    //   与 ModuleStructSymbol.is_exported 同口径，序列化同步（sym_table_cache.inc）。0 = 私有。
    int is_exported;
} ModuleEnumSymbol;

// 模块 clib 函数符号
typedef struct {
    char* name;                 // 函数名
    TypeKind return_type;       // 返回类型
    TypeKind return_element_type; // Ptr[T] 中的 T，TYPE_PTR 表示无
    char* return_struct_name;   // 返回 struct 名（为 NULL 则为空字符串兼容）
    int param_count;            // 参数数量
    TypeKind* param_types;      // 参数类型数组
    TypeKind* param_element_types; // 参数 Ptr[T] 中的 T 数组，TYPE_PTR 表示无
    char** param_struct_names;  // 参数 struct 名数组（可为 NULL）
} ModuleClibFuncSymbol;

// 模块 clib 符号
typedef struct {
    char* name;                 // clib 名称
    int func_count;             // 函数数量
    ModuleClibFuncSymbol* funcs; // 函数定义数组
} ModuleClibSymbol;

// 模块 cfunc 符号（C 回调函数签名）
typedef struct {
    char* name;                 // cfunc 名称
    int param_count;            // 参数数量
    TypeKind* param_types;      // 参数类型数组（TypeKind，与 clib 一致，支持 i32/f64/str8/Ptr 等）
    TypeKind* param_element_types; // 参数 Ptr[T] 中的 T，TYPE_PTR 表示无（与 clib 一致）
    char** param_struct_names;  // 参数 struct 名数组（可为 NULL，与 clib 一致）
    char** param_names;         // 参数名数组（可为 NULL）
    TypeKind return_type;       // 返回类型
    TypeKind return_element_type; // 返回类型 Ptr[T] 中的 T，TYPE_PTR 表示无
    char* return_struct_name;   // 返回 struct 名（可为 NULL）
} ModuleCfuncSymbol;

// 模块 face 方法符号
typedef struct {
    char* name;                 // 方法名
    TypeKind return_type;       // 返回类型
    char* return_struct_name;   // 如果返回类型是 struct，存储 struct 名称
    int param_count;            // 参数数量
    // ---- ⑰-2（2026-09-18 补）：参数类型与聚合类型参数名 ----
    // 此前只有 param_count ⇒ 跨模块的 face 方法实参**只判得了个数**、判不了类型
    // （同文件能判：解析器的 face AST 有 method_param_types）。补上这两个字段，
    // 跨模块也就能判类型了。与 ModuleStructMethod 的同名字段同义。
    TypeKind* param_types;      // 参数类型数组（长度 = param_count；NULL = 未记录）
    char** param_struct_names;  // 聚合类型参数（struct/face/cstruct/clib）的名字数组，按参数下标对齐
                                 // （无名的槽位为 NULL）
    // ---- ★ 2026-12-02（M15 第三段，`.lenosymc` v53）：参数**完整**类型 ----
    // 同 ModuleFuncSymbol / ModuleStructMethod 的 param_type_infos：`param_types`(Kind) +
    //   `param_struct_names` 表达不了元素/键值类型 ⇒ `face Loader { func load(Array[SongRow] jobs) }`
    //   的跨模块调用点只剩裸 `Array` ⇒ 传 `Array[Array[string]]` 能编过 ✗
    // 长度 = param_count；泛型形参槽位为 NULL（消费方跳过）。
    TypeInfo** param_type_infos;
} ModuleFaceMethodSymbol;

// 模块 face 符号
typedef struct {
    char* name;                 // face 名称
    int method_count;           // 方法数量
    ModuleFaceMethodSymbol* methods; // 方法数组
    int type_param_count;       // 泛型类型参数数量（如 Comparable[T] 的 type_param_count=1）
    // ★ 2026-11-28：该 face 是否对外可见（顶层 `export face` 或经 `use` 再导出）。
    //   用途：跨模块 `m.Face`（类型名/约束）与 `use m.Face` 的导出校验 ——
    //   符号表收录了**未导出**的 face，没有这个标记就无法区分私有与导出。
    //   与 ModuleStructSymbol.is_exported 同口径，序列化同步（sym_table_cache.inc）。0 = 私有。
    int is_exported;
} ModuleFaceSymbol;

// 模块变量符号
typedef struct {
    char* name;                 // 变量名
    TypeKind type;              // 变量类型
    char* struct_name;          // 如果类型是 struct，存储 struct 名称
    TypeInfo* type_info;        // 完整类型信息（支持 Array[int]/Dict[K,V] 等泛型类型）
                                // 非 NULL 时优先使用，type/struct_name 为向后兼容的扁平降级
    int is_const;               // 是否为 const 声明
} ModuleVarSymbol;

// 模块类型别名符号
typedef struct {
    char* name;                 // 别名
    TypeInfo* type_info;        // 完整类型信息（支持 Array[T]/Dict[K,V] 等复杂类型）
    // ★ 2026-11-25：别名的**类型参数名**（`alias Stack[T] = ct.Stack[T]` 的 ["T"]）。
    //   此前不导出 ⇒ 消费端 `use m.Stack` 拿到的别名"没有类型参数"：
    //     new Stack[int]() ⇒「struct 'Stack' 不是泛型类型，不能写类型参数」✗
    //   （type_info 里只有 body，形参名在 parser 的别名表里、跨模块拿不到 ⇒ 必须随符号走）
    char** type_params;
    int type_param_count;
    // ★ 2026-11-28：跨模块可见性（`export alias` / use 再导出 = 1，文件私有 = 0）。
    //   与 ModuleStructSymbol.is_exported 同口径：消费端 `use m.Alias` / `m.Alias` 当类型名
    //   时校验它，否则非导出别名能经 use 导入后使用，绕过模块封装。
    int is_exported;
} ModuleAliasSymbol;

// 模块符号表
typedef struct {
    char* module_path;          // 模块文件路径
    ModuleFuncSymbol* funcs;    // 函数符号数组
    int func_count;             // 函数数量
    int func_capacity;          // 函数数组容量
    ModuleStructSymbol* structs; // struct 符号数组
    int struct_count;           // struct 数量
    int struct_capacity;        // struct 数组容量
    ModuleExtendSymbol* extends; // 跨模块 extend 登记（2026-11-02）
    int extend_count;
    int extend_capacity;
    ModuleEnumSymbol* enums;    // enum 符号数组
    int enum_count;             // enum 数量
    int enum_capacity;          // enum 数组容量
    ModuleFaceSymbol* faces;    // face 符号数组
    int face_count;             // face 数量
    int face_capacity;          // face 数组容量
    ModuleVarSymbol* vars;      // 变量符号数组
    int var_count;              // 变量数量
    int var_capacity;           // 变量数组容量
    ModuleAliasSymbol* aliases; // 类型别名符号数组
    int alias_count;            // 别名数量
    int alias_capacity;         // 别名数组容量
    ModuleClibSymbol* clibs;    // clib 符号数组
    int clib_count;             // clib 数量
    int clib_capacity;          // clib 数组容量
    ModuleCfuncSymbol* cfuncs;  // cfunc 符号数组
    int cfunc_count;             // cfunc 数量
    int cfunc_capacity;          // cfunc 数组容量
    // ---- v33：导出名清单（收敛 S10 —— 见 LenoDocsSrc/site/单一事实来源与重复实现收敛.html 第二节）----
    // 背景：`src/module_loader.c` 原先自带一个**独立的文本扫描器** `extract_exports()`
    // （`strncmp(p,"export",6)` + 自己跳注释/字符串/反引号 + 循环跳 `const` 后的类型关键字 +
    // "类型在前"兜底分支），与 `module_symbol_table` 的扫描链**各判一遍"什么算 export"**。
    // 那份复刻已删除 ⇒ 导出名只由扫描链这一处判定（唯一实现者，其余都是"读"它）。
    // 依赖模块路径（用于 .lenosymc 缓存失效判定）
    char** dep_paths;           // 依赖模块的绝对路径数组
    int dep_count;              // 依赖模块数量
    int dep_capacity;           // 依赖数组容量
    // 扫描/所有权状态（详见 module_symbol_table_get_shared 的说明）
    int scanned;                // 1 = 已扫描完成：module_symbol_table_scan 幂等，不再重复填充
    int shared;                 // 1 = 由进程内记忆化持有，module_symbol_table_destroy 不得释放
} ModuleSymbolTable;

// 创建模块符号表
ModuleSymbolTable* module_symbol_table_create(const char* module_path);

// 销毁模块符号表
void module_symbol_table_destroy(ModuleSymbolTable* table);

// 扫描模块文件并填充符号表
// current_file: 当前文件路径（用于解析相对路径）
// 返回: 0 成功，-1 失败
// 幂等：table->scanned 已为 1 时直接返回 0，不重复填充
int module_symbol_table_scan(ModuleSymbolTable* table, const char* current_file);

// 取（必要时扫描）某模块的符号表：按解析后的绝对路径做**进程内记忆化**，
// 同一路径只扫描一次，与缓存开关无关。
// 返回的表由内部缓存持有：调用方只读，且不要 destroy（destroy 对它已是 no-op）。
// 扫描失败返回 NULL。
ModuleSymbolTable* module_symbol_table_get_shared(const char* module_path, const char* current_file);

// 查找函数符号
ModuleFuncSymbol* module_symbol_table_find_func(ModuleSymbolTable* table, const char* func_name);

// 查找 struct 符号
ModuleStructSymbol* module_symbol_table_find_struct(ModuleSymbolTable* table, const char* struct_name);

// 添加函数符号
void module_symbol_table_add_func(ModuleSymbolTable* table, const char* name, TypeKind return_type, const char* return_struct_name, int type_param_count, TypeInfo* return_type_info, const char* param_text, int param_count, int default_count, char** param_default_texts, int is_async);

// 设置函数的 @optkeys 注解（keys_csv 逗号分隔，"*" = 通配，NULL = 清除）
//   与 set_struct_impls 同一路数：add_func 的形参已经很长，没必要再挤一个进去 ✓
void module_symbol_table_set_func_optkeys(ModuleSymbolTable* table, const char* func_name,
                                          const char* keys_csv);

// 添加 struct 符号
void module_symbol_table_add_struct(ModuleSymbolTable* table, const char* name, int field_count, ModuleStructField* fields, int method_count, ModuleStructMethod* methods, int is_cstruct, int type_param_count, char** type_param_names, int is_exported);
// ★ 2026-11-07：设置泛型 struct 的约束名数组（与 type_param_names 按下标对齐；NULL 项 = 无约束）
void module_symbol_table_set_struct_constraints(ModuleSymbolTable* table, const char* name,
                                                int count, char** constraints);
// ★ 2026-12-03：设置模块**函数**的泛型约束名数组（与 type_param_names 按下标对齐；NULL 项 = 无约束）
void module_symbol_table_set_func_constraints(ModuleSymbolTable* table, const char* name,
                                              int count, char** constraints);
// 登记一条跨模块 extend（2026-11-02）：目标类型 + 方法签名（内部深拷贝，调用方可立即释放临时数组）
ModuleExtendSymbol* module_symbol_table_add_extend(ModuleSymbolTable* table,
                                                   const char* module_name,
                                                   const char* type_name,
                                                   int method_count,
                                                   const ModuleStructMethod* methods);

// 设置 struct 的 impl 列表（S10：AST 填充器的**建表路径**需要它）
//   为什么单独一个接口：add_struct 的形参里**没有 impl** ⇒ 由 AST 建表时永远填不出
//   "谁实现了哪个 face"（impl_count 恒 0）⇒ 语义无法经 face 解析方法（实测症状：
//   跨模块 `u.fmt()` 报「类型 'struct User' 没有方法 'fmt'」且「struct 'User' 未实现 face 'Printable'」✗）
// 名字内部复制。旧数组不释放（符号表进程内长存活、每模块一份，量小；与其它覆盖路径同一约定 ✓）
void module_symbol_table_set_struct_impls(ModuleSymbolTable* table, const char* struct_name,
                                          int impl_count, char** impl_names);

// 设置 struct 的**关联常量**（S10：AST 填充器的建表路径需要它）
//   同 impl：add_struct 的形参里没有 const ⇒ 由 AST 建表时 const_count 恒 0
//   ⇒ 跨模块引用 `spl.Splitter.HORIZONTAL` 报「struct 'Splitter' 没有字段 'HORIZONTAL'」✗
//   value_strs 是**原始文本**（消费者 visit_module.inc 按文本解析：true/false/null/引号串/数值）
//   ⇒ 调用方负责把 AST 表达式还原成文本。名字与文本都内部复制 ✓
void module_symbol_table_set_struct_consts(ModuleSymbolTable* table, const char* struct_name,
                                           int const_count, char** const_names, char** const_value_strs);

// 查找 struct 方法
ModuleStructMethod* module_symbol_table_find_struct_method(ModuleSymbolTable* table, const char* struct_name, const char* method_name);

// 查找 enum 符号
ModuleEnumSymbol* module_symbol_table_find_enum(ModuleSymbolTable* table, const char* enum_name);

// 添加 enum 符号（member_values 一律原样接收：自动递增已在扫描阶段
// scan_enum.inc 解析完毕。-1 是合法成员值，不表示"无显式值"）
// member_param_counts / member_param_types 可为 NULL（纯 int 枚举）—— 深拷贝进符号表。
void module_symbol_table_add_enum(ModuleSymbolTable* table, const char* name, int member_count,
                                  char** member_names, int64_t* member_values,
                                  const int* member_param_counts,
                                  TypeInfo*** member_param_types, int is_exported);

// 是否「带载荷 enum」（任一成员参数个数 > 0）。纯 int 枚举一律 0（老行为）。
int module_symbol_table_enum_is_payload(const ModuleEnumSymbol* es);
// 第 mi 个成员的载荷基址（= 前面所有成员参数个数之和）—— 与语义层同一个公式
int module_symbol_table_enum_member_base(const ModuleEnumSymbol* es, int mi);

// 查找 face 符号
ModuleFaceSymbol* module_symbol_table_find_face(ModuleSymbolTable* table, const char* face_name);

// 添加 face 符号
void module_symbol_table_add_face(ModuleSymbolTable* table, const char* name, int method_count, ModuleFaceMethodSymbol* methods, int type_param_count, int is_exported);

// 查找变量符号
ModuleVarSymbol* module_symbol_table_find_var(ModuleSymbolTable* table, const char* var_name);

// 添加变量符号
void module_symbol_table_add_var(ModuleSymbolTable* table, const char* name, TypeKind type, const char* struct_name, int is_const, TypeInfo* type_info);

// 查找别名符号
ModuleAliasSymbol* module_symbol_table_find_alias(ModuleSymbolTable* table, const char* alias_name);

// 添加别名符号
//   type_params/type_param_count：别名的泛型形参名（`alias Stack[T] = ct.Stack[T]` ⇒ ["T"], 1）。
//   非泛型别名传 NULL, 0 ✓（与 ModuleStructSymbol 的 type_param_names 同口径）
void module_symbol_table_add_alias(ModuleSymbolTable* table, const char* name, TypeInfo* type_info,
                                   const char** type_params, int type_param_count, int is_exported);

// 查找 clib 符号
ModuleClibSymbol* module_symbol_table_find_clib(ModuleSymbolTable* table, const char* clib_name);

// 添加 clib 符号
void module_symbol_table_add_clib(ModuleSymbolTable* table, const char* name, int func_count, ModuleClibFuncSymbol* funcs);

// clib 符号数量
int module_symbol_table_clib_count(ModuleSymbolTable* table);

// 查找 cfunc 符号
ModuleCfuncSymbol* module_symbol_table_find_cfunc(ModuleSymbolTable* table, const char* cfunc_name);

// 添加 cfunc 符号
void module_symbol_table_add_cfunc(ModuleSymbolTable* table, const char* name,
    int param_count, TypeKind* param_types, TypeKind* param_element_types,
    char** param_struct_names, char** param_names,
    TypeKind return_type, TypeKind return_element_type, const char* return_struct_name);

// cfunc 符号数量
int module_symbol_table_cfunc_count(ModuleSymbolTable* table);

// E1：use 符号名拼错时的相似名提示——遍历所有符号名字桶找编辑距离最小的候选。
// 返回"提示串"（\n  提示: 是否想用 'xxx'？），找不到返回空串（非 NULL）。
const char* module_symbol_table_hint(ModuleSymbolTable* table, const char* name);

// 从字符串解析完整类型（支持 int/float/string/bool 及 Array[T]/Dict[K,V]）
TypeInfo* parse_type_from_string(const char* type_str);

// 重置模块扫描栈（用于循环依赖检测，每次编译前调用）
void module_symbol_table_reset_scan_stack(void);

// 清空进程内符号表记忆化（module_symbol_table_get_shared 的进程级缓存，含已失效换下的旧表）。
// 注：记忆化命中前会比对源文件 mtime/size 自动失效，此接口用于主动清空与回收内存。
// ★ 2026-12-07：**LSP 已不再"每个请求"调用它** —— 那样等于把上面的 mtime/size 失效机制
//   整体短路，每处理一条消息都要重扫模块（实测带 `import "SDL3"` 时单条 0.85~0.95s →
//   改为保留缓存后 0.03s）。常驻宿主应在**会话开始/切换工程/退出**时调用一次即可；
//   依赖文件改了靠 mtime/size 自动失效（只有"同一秒内、同样大小"的极端改写会漏判，
//   与 .lenosymc 的既有口径一致）。
void module_symbol_table_reset_memo(void);

// 添加依赖模块路径（用于 .lenosymc 缓存失效判定）
void module_symbol_table_add_dep(ModuleSymbolTable* table, const char* path);


// ============================================================================
// S10 迁移：AST 符号填充器（编译期注册；VM-only 不注册 ⇒ 行为与现状一致）
// ============================================================================
// 目的：让"符号信息"逐类从文本扫描链迁到 parser AST，最终删掉那套老解析。
// 机制：扫描链跑完后（`get_shared` 是唯一收口点）调用本填充器，由它**覆盖**
//   自己已接管的那些声明类；未接管的类仍由扫描链产出 ⇒ 可**逐类**替换、
//   每类都能用 `--export-diff` + 断言验收，最后逐段删掉扫描链对应分支 ✓
// 为什么用函数指针：本模块在 `sources_core.txt`（VM-only 也编），不能依赖 parser ✓
// src 由 core 侧读好传入（避免同一份源码读两遍）✓
typedef void (*ModuleSymbolFillProvider)(ModuleSymbolTable* table, const char* src);

void module_symbol_table_set_ast_fill_provider(ModuleSymbolFillProvider provider);

// 扫描链完成后调用填充器（未注册则空操作）；source 为 NULL 时内部自行读盘 ✓
void module_symbol_table_apply_ast_fill(ModuleSymbolTable* table, const char* source,
                                        const char* current_file);

#endif // MODULE_SYMBOL_TABLE_H
