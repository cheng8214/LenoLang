#ifndef LENO_AST_H
#define LENO_AST_H

#include "leno_types.h"
#include "leno_value.h"

// ============================================================================
// AST 节点类型
// ============================================================================

typedef enum {
    AST_NUM,
    AST_STRING,
    AST_BOOL,
    AST_NULL,
    AST_ARRAY,
    AST_DICT,
    AST_RANGE,         // 范围字面量：0:9
    AST_VAR,
    AST_BINOP,
    AST_UNARY,
    AST_CALL,
    AST_INDEX,
    AST_SLICE,         // 数组切片：arr[start:end]
    AST_INDEX_ASSIGN,  // 索引赋值：dict["key"] = value
    AST_BLOCK,
    AST_IF,
    AST_WHILE,
    AST_FOR,
    AST_SWITCH,
    AST_FUNC_DEF,
    AST_RETURN,
AST_RETURN_MULTI,  // 多值返回: return a, b, c
    AST_BREAK,
    AST_CONTINUE,
    AST_ASSIGN,
    AST_COMPOUND_ASSIGN,  // 复合赋值: += -= *= /=
    AST_VAR_DECL,
    AST_EXPR_STMT,
    AST_IMPORT,        // import 语句
    AST_EXPORT,        // export 语句
    AST_USE,           // use 语句：use module.Type
    AST_MODULE_CALL,   // 模块方法调用：io.print()
    AST_MODULE_ACCESS, // 模块成员访问：test.PI
    AST_INTERP_STRING, // 插值字符串: $("hello {name}")
    AST_TRY,           // try-catch-finally 语句
    AST_THROW,         // throw 语句
    AST_DEFER,         // defer 表达式（parser 内部节点：降级成 try/finally 后即消失，
                       //   所以 semantic / codegen 永远见不到它）
    AST_TYPE_CHECK,    // 类型检查表达式: a is int
    AST_AS_CAST,       // 安全类型转换: a as TypeName
    AST_ALIAS,         // 类型别名: alias Name = Type
    AST_STRUCT_DEF,    // struct 定义
    AST_EXTEND_DEF,    // extend 声明（顶层：把 target struct 的方法写到别处，2026-11-02）
                       //   语义：只加方法，不加字段；方法被合并进目标 struct 的 methods 数组 ⇒
                       //   调用/可见性/codegen 与"写在 struct 里"完全等价（见 LenoDocsSrc/site/struct_extend_设计草案.html）
    AST_FACE_DEF,      // face 定义
    AST_CSTRUCT_DEF,   // cstruct 定义（C 布局结构体）
    AST_CLIB_DEF,       // clib 定义（C 库函数签名声明）
    AST_CFUNC_DECL,     // cfunc 声明（C 回调函数签名）
    AST_ENUM_DEF,      // enum 定义
    AST_STRUCT_INIT,   // struct 构造函数调用
    AST_FIELD_ACCESS,  // 字段访问: obj.field
    AST_ADDRESS_OF,    // 取地址: &obj.field（仅 cstruct 字段）
    AST_AWAIT,         // await 表达式
    AST_SAFE_ACCESS,   // 安全访问: expr?.field / expr?.method()
    AST_DESTRUCT_DECL, // 解构声明: var[int,float](a,b) = arr / var{"x":int}(a) = dict
} AstKind;

typedef struct Ast Ast;

// ============================================================================
// AST 列表（用于块、参数列表等）
// ============================================================================

typedef struct {
    Ast** items;
    int count;
    int capacity;
} AstList;

void ast_list_init(AstList* list);
void ast_list_add(AstList* list, Ast* ast);

// ============================================================================
// 符号引用信息（存储在AST节点中，避免悬空指针问题）
// ============================================================================

typedef struct {
    SymKind kind;
    int index;
    char* name;
    TypeKind type_kind;
    TypeKind element_type_kind;  // Ptr[T] 的元素类型（TYPE_ANY 表示无/未知）
    char* struct_name;
} SymRef;

// ============================================================================
// AST 节点结构
// ============================================================================

// 字典键值对结构
typedef struct {
    Ast* key;
    Ast* value;
} DictEntry;

typedef struct {
    DictEntry* entries;
    int count;
    int capacity;
} DictEntryList;

// 类型守卫条件结构（使用新的泛型类型系统）
typedef struct {
    char* var_name;        // 被检查的变量名
    char* field_name;      // 被检查的字段名（如 s.age is int 中的 "age"），NULL 表示简单变量守卫
    char* index_key;      // 被检查的索引键字符串（如 arr[0] is int 中的 "0"，d["name"] is int 中的 "name"），NULL 表示非索引守卫
    TypeInfo* guard_type;  // 检查的完整类型信息（支持 Array[int], Dict[string, int] 等）
} TypeGuardCond;

typedef struct {
    TypeGuardCond* items;
    int count;
    int capacity;
} TypeGuardList;

void type_guard_list_init(TypeGuardList* list);
void type_guard_list_add(TypeGuardList* list, TypeGuardCond cond);
void type_guard_list_free(TypeGuardList* list);

// ==================== 注解（2026-10-31）====================
//   `@optkeys([...])` 这类**编译期元数据**，挂在声明节点上（func / struct / var / const）。
//   设计见 LenoDocsSrc/site/注解系统与optkeys设计草案.html ✓
//   ⚠ 一期只接受**字面量参数**（字符串 / 数字 / 布尔 / 字符串数组）——
//     一旦允许表达式就要引入"注解求值"，失败语义与顺序全得设计，收益不值当 ✓
typedef struct AstAnno {
    char*     name;         // "optkeys" / "deprecated" …
    int       line;         // 注解所在行（诊断用：指向声明处，比运行期日志有用 ✓）
    int       arg_kind;     // 0=无参 / 1=string / 2=int / 3=float / 4=bool / 5=string 数组
    char*     arg_str;
    long long arg_int;
    double    arg_float;
    int       arg_bool;
    char**    arg_list;     // arg_kind == 5 时的字符串数组
    int       arg_list_len;
} AstAnno;

struct Ast {
    AstKind kind;
    int line;
    int column;             // 列号（1-based，用于错误报告，-1 表示未知）
    TypeInfo* cached_type;  // 类型推断缓存，避免重复推断同一表达式
    // 注解链（2026-10-31）：放在 union 之外 ⇒ func / struct / var 都能挂，不必各加一份
    AstAnno* annos;
    int anno_count;
    // 实参是**用户显式加括号**的表达式（2026-11-02，C1 命名实参配套）：
    //   parser 的 parse_call_arg 在"实参起始列 ≠ 赋值左端列"时置 1。
    //   `f(a = 1)` 与 `f((a = 1))` 在 AST 上都是 AST_ASSIGN（括号不留节点），
    //   靠这个标记区分"可能是命名实参"与"用户明确表态这是赋值"。
    int arg_paren;
    // ★ 2026-11-05：AST_BLOCK 是否是**用户书写的词法块**（`{ … }` 语句）。
    //   语义分析据此决定要不要建新作用域 —— 只有真块该建：
    //     · `{ var a = 1 }` ⇒ 1（a 不泄漏到块外，与 if/while/for 块体同口径）
    //     · 语法糖造出来的容器块（`use m.(A,B)` 的批量容器、`var a=1, b=2` 的多声明容器、
    //       函数体）⇒ 0，否则这些"容器里的声明"会被关进临时作用域，块结束后凭空消失 ✗
    //   由 parser.c 的 `case TOK_LBRACE:`（独立的块语句）置位，其余保持 calloc 的 0 ✓
    int lexical_scope;
    union {
        // is_color（2026-11-17，F3 阶段一）：这个数字字面量写的是 `#RRGGBBAA`。
        //   运行期表示与普通 int 完全相同，只是给编译期诊断留个身份（见 Token.is_color）
        // enum_owner（2026-11-23，压测）：这个数字是**从哪个枚举成员折过来的**
        //   （`Mode.on` → AST_NUM(value=0, enum_owner="Mode")）。
        //   为什么需要：成员在语义阶段就被折成纯数字 ⇒ `var m = Mode.on` 的 m 推成 int，
        //   于是 `switch m` 的**穷尽性检查看不到 enum**（实测零警告，而 `Mode m = Mode.on` 有）。
        //   记下来源后，变量声明可以把出处带到符号上，检查用它兜底 —— **不改类型语义**（零风险）。
        struct { double value; int is_bigint; char* bigint_str; int is_float; int is_color;
                 char* enum_owner; } num;
        struct { char* value; int len; } string;
        int boolean;
        AstList array;
        DictEntryList dict;
        struct { Ast* start; Ast* end; int inclusive; } range;  // 范围：0:9
        struct { char* name; SymRef ref; } var;
        struct { Ast* l; Ast* r; LenoTokenType op; } binop;
        struct { Ast* operand; LenoTokenType op; int is_postfix; } unary;
        struct { Ast* callee; AstList args; int is_tail_call;
                 char** generic_type_names; TypeInfo** generic_type_args; int generic_type_count;
                 int callee_is_async;
                 // ★ 2026-11-03：命名实参保留**书写顺序**的求值表。
                 //   args 被 sem_normalize_named_args 按形参名**重排**过（类型检查/codegen 照旧
                 //   按位置读），但表达式求值必须按用户写的顺序（否则有副作用的实参静默换序 ✗）。
                 //   arg_eval[i] 是某个实参表达式节点（节点本身归 args 所有，这里只借指针），
                 //   arg_eval_slots[i] 表示它要落到第几个形参槽（R[base+1+slot]）。
                 //   没有命名实参时三字段均为空/NULL ⇒ codegen 走原来的顺序循环。
                 Ast** arg_eval; int* arg_eval_slots; int arg_eval_count; } call;
        struct { Ast* obj; Ast* index; } index;
        struct { Ast* obj; Ast* start; Ast* end; } slice;  // 切片：arr[start:end]
        struct { Ast* obj; Ast* index; Ast* value; int field_index;
                 LenoTokenType op; } index_assign;
        AstList block;
        struct {
            Ast* cond;
            Ast* then;
            Ast* else_;
            // 类型守卫相关字段（使用新的泛型类型系统）
            char* guard_var;       // 被检查的变量名（如 "a"）
            TypeInfo* guard_type;  // 检查的完整类型信息（支持 Array[int] 等）
            SymRef guard_var_ref;  // 被检查变量的符号引用（用于代码生成）
            // 多条件类型守卫支持
            TypeGuardList guard_conds; // 所有类型守卫条件列表
            // 绑定变量（=> var）：当使用 if expr is Type => var 语法时，
            // expr 求值一次，类型匹配后赋值给新局部变量 var
            char* guard_bind_var;       // 绑定的变量名（NULL 表示无绑定）
            int guard_bind_index;       // 绑定变量的局部变量索引
            Ast* guard_bind_expr;      // 被绑定的表达式（codegen 使用）
            // ★ 2026-12-24：绑定位置 —— 1 = 尾置 `if cond and x is T => v`（v 只在 then 分支可见，
            //   条件里出现的同名标识符仍是外层变量）；0 = 前置 `if x is T => v and cond`
            //   （v 在后续条件里可见，语义分析需在 visit(cond) 之前预定义它）。
            int guard_bind_after;
        } if_;
        struct { Ast* cond; Ast* body; } while_;
        struct {
            Ast* start;      // 起始值（可为NULL，表示从0开始）
            Ast* end;        // 结束值
            Ast* step;       // 步进值（可为NULL，表示根据方向自动判断）
            int inclusive;   // 是否包含结束值（有:表示包含）
            char* var_name;  // 循环变量名（NULL表示无变量）
            char* index_var_name;  // 索引变量名（NULL表示无索引变量）
            Ast* body;
            int loop_var_index;  // 循环变量的局部变量索引
            int end_index;       // 结束值的局部变量索引
            int step_index;      // 步进值的局部变量索引
            int start_index;     // 起始值的局部变量索引（用于浮点数循环）
            int counter_index;   // 整数计数器的局部变量索引（用于浮点数循环）
            int index_var_index; // 索引变量的局部变量索引（用于迭代循环）
        } for_;
        struct { 
            Ast* expr;           // switch 表达式
            struct SwitchCase {
                AstList values;  // case 值列表（支持多个值）
                Ast* body;       // case 体
                int line;        // `case` 关键字所在行（诊断定位用；0 = 未知）
                int column;      // `case` 关键字所在列
                int is_type_match;    // 1 = case is Type 模式
                TypeInfo* match_type; // 匹配的首类型（= match_types[0]，用于类型窄化和解构）
                TypeInfo** match_types;  // 匹配类型数组（逗号合并：case is A, B, C）
                int match_type_count;    // 匹配类型数量（1=单类型，>1=逗号合并）
                char* guard_var;      // switch 表达式变量名（用于类型收窄）
                SymRef guard_var_ref; // switch 表达式变量的符号引用
                char* guard_bind_var;      // => 绑定变量名（case is Type => var 模式）
                int guard_bind_index;      // 绑定变量的局部变量索引（语义分析时填充）
                char** destructure_vars;      // 解构变量名数组（如 case is Point(x, y) → ["x", "y"]）
                int destructure_count;        // 解构变量数量（0 = 无解构）
                int* destructure_indices;     // 解构变量的局部变量索引数组（语义分析时填充）
                char** destructure_field_names; // 对应的 struct 字段名数组（语义分析时填充，如 ["x", "y"]）
            }* cases;            // case 数组
            int case_count;      // case 数量
            Ast* default_body;   // default 体
        } switch_;
        struct {
            char* name;
            char** params;
            TypeInfo** param_types;    // 参数完整类型信息
            int pcnt;
            TypeInfo* return_type;     // 返回完整类型信息
            Ast* body;
            SymRef ref;
            int local_count;
            // 闭包信息
            char** upvalue_names;      // upvalue 名称数组
            int* upvalue_indices;      // upvalue 在外层函数的索引
            int* upvalue_is_local;     // upvalue 是否是外层函数的局部变量（1=局部，0=upvalue）
            int* upvalue_is_value_capture; // upvalue 是否使用值捕获（1=值捕获，0=引用捕获）
            int upvalue_count;         // upvalue 数量
            int is_in_loop;            // 函数是否在循环体内定义（1=是，0=否）
            // 默认参数信息
            Ast** param_defaults;      // 参数默认值表达式数组（NULL 表示没有默认值）
            int default_count;         // 有默认值的参数数量
            // 协程信息
            int is_async;              // 是否是 async 函数（1=是，0=否）
            int is_ctor;               // 是否是构造函数（func StructName()）
            int is_dtor;               // 是否是析构函数（func ~StructName()）
            // pri 方法私有（默认全公有 ✓）：1 = 只有该 struct 自己的方法能调用 ✓
            //   仅编译期检查 ✓；未显式 pri 的一律 0 ⇒ 对既有代码零影响 ✓
            int is_private;
            // mut 方法：声明"会改结构"（增/删/清/排序）。2026-11-26
            //   仅 struct 方法用（`mut func push(T v) { … }`，可写 `mut pri func`）。
            //   消费点只有一处：`for 容器 to x { 容器.方法() }` 的 WARN_ITER_MUTATE ——
            //   它据此判断"这是结构性修改"，而不是靠编译器背一张方法名表。
            int is_mut;
            // 泛型类型参数
            char** type_params;        // 类型参数名数组（如 ["T", "U"]）
            char** type_param_constraints; // 类型参数约束 face 名（如 ["Comparable", NULL]）
            char** type_param_defaults;    // 类型参数默认值（如 ["int", NULL]），NULL=无默认
            int type_param_count;      // 类型参数数量
            // ★ 2026-12-02（压测）：`type_params` 是否**从 struct 注入**（不是方法自己声明的）。
            //   为什么必须有：`Box[T] { func get(): T }` 在语义阶段会把 struct 的 [T] 拷进方法
            //   AST（见 semantic_visit_func.c 的 visit_func_impl），于是"方法自己的类型形参"
            //   与"struct 注入的"在 AST 上**完全同形**，无法区分 ⇒
            //     ① 泛型返回类型没法按接收者实参替换（T 被误判成方法自己的影子形参）；
            //     ② `b.get[int]()` 会被误当成合法（get 其实不是泛型方法）。
            //   置 1 = 这份 type_params 是注入的；方法自己声明的保持 0。
            int type_params_from_struct;
        } func;
        Ast* ret;
        struct {
            char** names;         // 目标变量名数组（并行赋值）
            int name_count;       // 目标变量数量
            Ast** targets;        // 目标表达式数组（支持复杂赋值目标）
            Ast* value;           // 右侧表达式（可能是元组/列表）
            SymRef* refs;         // 符号引用数组
        } assign;
        struct { char* name; Ast* value; SymRef ref; LenoTokenType op; } compound_assign;  // 复合赋值
        // is_synthetic：编译器改写出来的声明（目前是"带载荷 enum 的 case 绑定变量"）
        //   ⇒ 不参与 WARN_UNUSED_VAR（用户没写这条声明，让他去"删掉"或改 `_` 没有意义）
        struct { char* name; Ast* init; SymRef ref; TypeInfo* type; int is_const;
                 // ★ 2026-11-15：`thread_local var x: T = 初值` —— 每个线程各一份的模块级变量。
                 //   语义：存储不在 module->globals（全线程共享），而在 **本线程的 VM 槽位**里；
                 //   首次访问按声明时的字面量/空容器**惰性初始化**（见 module.c 的 module_tls_declare）。
                 int is_thread_local;
                 int is_synthetic; } var_decl;
        struct { Ast* expr; } expr_stmt;
        struct { char* module_name; char* alias; char* file_path; } import;
        struct { Ast* decl; } export;
        struct { char* module_name; char* symbol_name; } use;
        struct { char* module_name; char* method_name; AstList args; SymRef lib_ref; TypeInfo** generic_type_args; int generic_type_count; char** generic_type_names; TypeInfo* clib_return_type; } module_call;
        struct { char* module_name; char* member_name; SymRef ref; } module_access;
        struct {
            char** parts;      // 字符串片段数组
            Ast** exprs;       // 表达式数组
            int count;         // 片段/表达式数量
        } interp_string;
        struct {
            Ast* try_body;     // try 代码块
            char* catch_var;   // catch 变量名（可为 NULL）
            Ast* catch_body;   // catch 代码块（可为 NULL）
            Ast* finally_body; // finally 代码块（可为 NULL）
            SymRef catch_var_ref; // catch 变量的引用信息
        } try_;
        struct {
            Ast* expr;         // throw 的表达式
        } throw_;
        struct {
            Ast* expr;         // defer 的表达式（通常是一次调用，如 ffi.free(p)）
            int line;          // 出错提示用
        } defer_;
        struct {
            Ast* expr;         // 被检查的表达式
            TypeInfo* type;    // 检查的类型
        } type_check;
        struct {
            char* name;        // 别名名称
            TypeInfo* type;    // 别名指向的类型（类型别名时非NULL）
            Ast* expr;         // 值表达式（值别名时非NULL，如 alias X = Signal.mid）
            char** type_params;        // 泛型类型参数名（如 ["T"]），NULL 表示非泛型别名
            int type_param_count;      // 泛型类型参数数量
            SymRef ref;        // 符号引用信息（值别名时使用）
        } alias;
        struct {
            char* name;        // struct 名称
            char** field_names; // 字段名称数组
            TypeInfo** field_types; // 字段类型数组
            Ast** field_defaults;   // 字段默认值表达式数组（可为 NULL）
            int field_count;    // 字段数量
            // ★ 2026-11-05：每个字段**声明所在行**（与 field_names 同长）——
            //   诊断落点用。此前"重复字段 / 字段默认值非法 / 字段未初始化"全报在
            //   `struct` 关键字那一行，几十个字段时根本定位不到是哪一条 ✗
            int* field_lines;
            // 每个字段是否 pri（1 = 私有 ✓；与 field_names 同长 ✓）
            //   默认 0 = 公有 ⇒ 只有显式写 pri 的才在编译期拦 ✓（改前全仓无一处 pri ⇒ 零影响 ✓）
            int* field_private;
            Ast** methods;      // 方法定义数组（AST_FUNC_DEF）
            int method_count;   // 方法数量
            char** impl_names;  // impl 声明的 face 名称数组
            int impl_count;     // impl 声明数量
            TypeInfo*** impl_type_args;  // impl 声明的 face 泛型参数（如 impl Comparable[int] 中的 [int]）
            int* impl_type_arg_counts;   // 每个 impl 的泛型参数数量
            // 泛型类型参数
            char** type_params;        // 类型参数名数组（如 ["T", "U"]）
            char** type_param_constraints; // 类型参数约束 face 名
            char** type_param_defaults;    // 类型参数默认值（如 ["int", NULL]）
            int type_param_count;      // 类型参数数量
            // 关联常量（associated constants）
            char** const_names;       // 关联常量名数组
            Ast** const_values;       // 关联常量值表达式数组
            int const_count;          // 关联常量数量
            // ★ 2026-11-10（P4 enum 载荷 步 2/6）：这个 struct 是**编译器合成的**
            //   （目前只有"带载荷 enum 降级"这一种，见 LenoDocsSrc/site/enum载荷_设计草案.html）。
            //   为 1 时跳过面向用户源码的诊断（字段未初始化 / 与 native 或导入模块同名 …）——
            //   用户根本没写这个 struct，报给他也无处可改 ✓
            int is_synthetic;
            // ★ 2026-11-10（P4 enum 载荷 步 2/6）：本 struct 由某条**带载荷 enum** 降级而来
            //   ⇒ 指向那条 `AST_ENUM_DEF`（**借用**，不拥有、不释放；两条声明都在同一个
            //   block 的语句列表里）。判据"是不是带载荷 enum 的隐藏 struct"**只看这一条**，
            //   不要去看名字前缀（名字就是 enum 名，见 semantic.c 的合成说明）。
            Ast* enum_src;
        } struct_def;
        struct {
            char* module_name;       // 可空：`extend p.Player` 的 "p"；空 = 本文件/本模块
            char* type_name;         // 被扩展的 struct 名（已去掉模块前缀）
            Ast** methods;           // AST_FUNC_DEF 数组（方法体，原样搬运 ✓）
            int method_count;
            int line;                // extend 声明所在行（"未匹配"之类报错用）
        } extend_def;
        struct {
            char* name;              // face 名称
            char** method_names;     // 方法名称数组
            TypeInfo** method_return_types; // 方法返回类型数组
            TypeInfo*** method_param_types; // 方法参数类型数组
            int* method_param_counts;      // 方法参数数量数组
            int method_count;        // 方法数量
            char** type_params;      // 类型参数名数组（如 ["T"]）
            char** type_param_constraints; // 类型参数约束 face 名
            int type_param_count;    // 类型参数数量
        } face_def;
        struct {
            char* name;        // cstruct 名称
            char** field_names; // 字段名称数组
            TypeInfo** field_types; // 字段类型数组（必须是 C 布局类型）
            int field_count;    // 字段数量
            int total_size;     // 总大小（编译期计算）
            int alignment;      // 对齐要求（编译期计算）
            int* field_offsets; // 字段偏移量数组（编译期计算）
            int* field_array_dims; // 字段数组维度（0 表示非数组，>0 表示数组大小）
            int* field_bit_widths;  // 位域宽度（0 = 普通字段；2026-11-12）
            int* field_bit_offsets; // 位域在**存储单元内**的位偏移（语义分析时计算）
            bool is_packed;     // 是否 packed（取消所有字段间 padding）
            bool is_union;      // 是否 union（所有字段偏移 0，总大小 = 最大字段，2026-11-12）
            int  explicit_align; // 显式对齐要求（0 表示未指定，否则必须是 2 的幂）
            SymRef ref;        // 符号引用信息
        } cstruct_def;
        struct {
            char* name;        // clib 名称
            char** func_names; // 函数名称数组
            TypeInfo** func_return_types; // 函数返回类型数组
            TypeInfo*** func_param_types; // 函数参数类型数组（二维）
            int* func_param_counts;       // 函数参数数量数组
            int func_count;     // 函数数量
            SymRef ref;        // 符号引用信息
        } clib_def;
        struct {
            char* name;           // cfunc 名称
            TypeInfo** param_types; // 参数类型数组
            char** param_names;     // 参数名数组
            int param_count;        // 参数数量
            TypeInfo* return_type;  // 返回类型
            SymRef ref;           // 符号引用信息
        } cfunc_decl;
        struct {
            char* name;        // enum 名称
            char** member_names; // 成员名称数组
            int64_t* member_values;  // 成员值数组（显式指定或自动分配）
            int member_count;    // 成员数量
            // ★ 2026-11-10（P4，步 1）：**带载荷成员**的语法槽位
            //   `enum Msg { progress(int done, int total) }` ⇒
            //     member_param_counts[0] = 2
            //     member_param_names[0]  = ["done", "total"]
            //     member_param_types[0]  = [int, int]
            //   不带载荷的老写法 ⇒ 三个数组为 NULL（或对应项 count = 0），
            //   **旧行为一个字节都不变**（成员仍然是 int 常量，见 visit_module.inc 的改写）。
            //   设计见 LenoDocsSrc/site/enum载荷_设计草案.html：语义阶段会把它降级成"隐藏 struct + tag"。
            char*** member_param_names;      // [member][param] 参数名
            TypeInfo*** member_param_types;  // [member][param] 参数类型
            int* member_param_counts;        // 每个成员的参数个数
            // ★ 2026-11-10（泛型载荷 enum，步 1/3）：`enum Result[T] { ok(T v) }` 的类型参数。
            //   与 struct 走**同一套擦除模型**（类型系统记住实参、运行期单一定义）：
            //   载荷槽类型里跟类型参数同名的会转成 TYPE_GENERIC_PARAM（见 parse_enum_def
            //   末尾的 convert_to_generic_params）。
            //   NULL / 0 = 非泛型 enum ⇒ 老行为一个字节都不变。
            char** type_params;              // ["T", "U"]
            int type_param_count;
            // ★ 2026-11-10（压测发现）：**这个成员写没写括号**。
            //   为什么需要单独一位：`stop()`（零参数但写了括号）是一个合法的
            //   "无载荷变体"（Option 的 None、命令的 Stop 都是这个形状），而
            //   `stop`（不写括号）是老写法的 int 常量成员 —— 两者的 counts 都是 0，
            //   靠 counts 区分不了。没有这一位就只能拒绝 `stop()`，等于让所有
            //   "带载荷 enum" 都写不出 None 分支（实测：`enum Cmd { add(int n) stop() }`
            //   直接被判成"混用"）。
            int* member_payload_flags;       // [member] 1 = 写了括号（带载荷成员，可为 0 参）
            // ★ 2026-11-10（P4 enum 载荷 步 2/6）：降级状态（见 semantic.c 的合成函数）
            //   0 = 老写法（纯 int 成员）⇒ 本字段全 0，行为与改动前**逐字节一致** ✓
            //   1 = 已降级成 `struct <同名>{ tag, p0..pn }`，payload_struct 指向它（借用）
            //   2 = 降级失败（合成阶段已报过错）⇒ 语义与 codegen 都跳过这条 enum
            int payload_state;
            Ast* payload_struct;
            SymRef ref;        // 符号引用信息（用于模块变量索引）
        } enum_def;
        struct {
            char* struct_name;  // struct 名称
            char** field_names; // 字段名称数组（命名参数）
            Ast** field_values; // 字段值表达式数组
            int field_count;    // 字段数量
            // 泛型类型参数（实例化时提供，如 new Box[int]{value: 42}）
            TypeInfo** generic_type_args;   // 具体类型参数数组（如 [TYPE_INT]）
            int generic_type_count;         // 类型参数数量
            int has_dtor;                   // 该 struct 是否有析构函数（语义分析阶段设置）
            // ★ 2026-11-10（P4 enum 载荷 步 3/6）：这个 `new` 节点是**编译器改写出来的**
            //   （`Msg.progress(3,10)` ⇒ `new Msg(tag=0, p0=3, …)`）。
            //   用户显式写 `new Msg(...)` 要报"带载荷 enum 不能用 new 构造"，这一位用来区分。
            int from_enum_payload;
            // ★ 2026-11-10（诊断质量）：改写来源的成员名与载荷基址 —— 字段类型不匹配时
            //   用它把合成的 `p<N>` 还原成"成员 X 的第 k 个参数"（否则用户看到 `p0`
            //   完全不知道对应哪个参数）。仅 from_enum_payload=1 时有值。
            char* enum_payload_member;
            int enum_payload_base;
        } struct_init;
        struct {
            Ast* obj;          // 对象表达式
            char* field_name;  // 字段名称
            int field_index;   // 字段索引（编译期确定，-1 表示未确定）
        } field_access;
        struct {
            Ast* operand;      // 取地址的操作数（必须是 AST_FIELD_ACCESS）
        } address_of;
        struct {
            Ast* expr;         // await 的表达式
        } await;
        struct {
            Ast* obj;          // 对象表达式（?. 之前）
            char* name;        // 字段名或方法名（?. 之后）
            int is_call;       // 1=方法调用，0=字段访问
            AstList args;      // 方法参数（is_call=1时使用）
            int field_index;   // 字段索引（语义分析填充，-1=未确定）
            SymRef ref;        // 对象符号引用（语义分析填充）
            int callee_is_async; // 方法是否是 async
            TypeInfo** generic_type_args;
            int generic_type_count;
            char** generic_type_names;
        } safe_access;
        struct {
            TypeInfo** slot_types;  // 槽位类型数组
            char** slot_keys;      // 键名数组（数组解构为NULL，字典解构有值）
            /* 每槽的默认值表达式（2026-10-22）：
             *   `var{"x": int = 0}(x) = opts`
             *     ⇒ 缺键（OP_INDEX 得到 null）时取这个默认值，语义等价 `opts["x"] ?? 0`。
             *   数组 NULL = 该槽没有默认值（保持原行为：缺键就是 null）。
             *   整组都为 NULL ⇒ 与本次改动前**逐字节等价**（不发 IS_NULL/JMP）。 */
            Ast** slot_defaults;
            int slot_count;        // 槽位数量
            char** names;          // 变量名数组
            SymRef* refs;          // 符号引用数组（语义分析填充）
            Ast* init;             // 数据源表达式
            int is_dict;           // 0=数组解构, 1=字典解构
            int is_const;          // const 标记
} destruct_decl;
struct {
    Ast** exprs;        // 返回值表达式数组
    int count;           // 返回值数量
} ret_multi;
} u;
};

// AST API
Ast* ast_new(AstKind kind, int line);

// ★ 2026-11-10（P4 enum 载荷）：带载荷 enum 的「成员/参数名签名」
//   形态 `progress(done,total);finished(path)`（调用方 free）。
//   编译期由 codegen 编进 OP_STRUCT_DEF 尾部，运行期给 `==` 与 `jsons.encode` 用
//   （它们只有 ObjStructDef，没有 AST ⇒ 必须是可恢复成名字的文本）。
//   不是带载荷 enum ⇒ 返回 NULL。
char* enum_payload_signature_text(Ast* enum_def_ast);
void ast_free(Ast* ast);

// 取 struct 第 i 个字段的声明行（诊断落点；缺 field_lines 时回退到 struct 行）。
//   2026-11-05：重复字段 / 字段默认值非法 / 字段未初始化等诊断统一用它，
//   避免几十个字段的 struct 里所有报错都指向 `struct` 关键字那一行。
static inline int ast_struct_field_line(const Ast* ast, int i) {
    if (!ast || ast->kind != AST_STRUCT_DEF) return ast ? ast->line : 0;
    if (ast->u.struct_def.field_lines && i >= 0 &&
        i < ast->u.struct_def.field_count &&
        ast->u.struct_def.field_lines[i] > 0) {
        return ast->u.struct_def.field_lines[i];
    }
    return ast->line;
}

#endif // LENO_AST_H
