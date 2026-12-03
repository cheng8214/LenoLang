#include "parser_internal.h"

// ============================================================================
// 类型解析 - 支持泛型语法 Array[T], Dict[K,V]
// ============================================================================

// 前向声明
static TypeInfo* parse_type_internal(Parser* p);
// ★ 2026-11-07：泛型类型参数写错后的错误恢复（定义见 parse_array_type 之前）
static void skip_type_arg_brackets(Parser* p);

// 本地辅助：将 TypeInfo 树中匹配 param_names 的 TYPE_STRUCT 节点转换为 TYPE_GENERIC_PARAM
//
// ★ 2026-10-03 产生端根治（配合语义侧收敛）：
//   `[T]` 声明的类型参数在注解里先被解析成 `TYPE_STRUCT + struct_name="T"`（因为 `T` 不是已注册
//   struct），必须再转成 `TYPE_GENERIC_PARAM` 才算"泛型参数"。本辅助就是做这件事的 —— 但此前
//   **只有 alias 一处**调用它（parser_func.c 的泛型别名分支）✗ ⇒ 函数/struct/face 全靠语义阶段
//   `resolve_generic_in_type` 补，凡是漏补的地方（典型：泛型 struct 被前向引用时的字段/方法签名）
//   就留下"占位表示"✗，语义侧那二十多处判据只能各自写"两种表示都认"（同一规则散落多处 ✗）。
//   现在三处声明（func / struct / face）也在 AST 建好后统一调用本辅助 ⇒ 下游只需认一种表示 ✓
//
//   ⚠ 幂等：只匹配 `TYPE_STRUCT`，已转换过的（含方法自己声明的类型参数）不会被覆盖 ✓
//   ⚠ 约束也要一起写：`resolve_generic_in_type` 对**已转换**的节点会直接跳过（它只认 TYPE_STRUCT）
//     ⇒ 如果这里不写 `constraint_name`，`[T: string]` 的约束就会在这一步丢掉 ✗
// ★ 2026-11-06：重复的泛型类型参数（`struct Box[T, T]`）此前**零诊断** ✗
//   —— 实例化 `Box[int, string]` 时第一个 T 与第二个 T 都参与替换，字段类型
//   实际取哪一个全凭遍历顺序，结果不可预期。这里在解析处直接拦下（四处声明通用 ✓）。
//   idx = 新参数在数组中的下标；调用时 lexer 当前 token 仍是那个名字 ⇒ 行/列准确 ✓
static void parser_check_dup_type_param(char** names, int idx, int line, int column);

static void convert_to_generic_params(TypeInfo* type, char** param_names, char** param_constraints, int count) {
    if (!type || count <= 0) return;
    if (type->kind == TYPE_STRUCT && type->struct_name) {
        for (int i = 0; i < count; i++) {
            if (param_names[i] && strcmp(type->struct_name, param_names[i]) == 0) {
                free(type->struct_name);
                type->struct_name = NULL;
                type->kind = TYPE_GENERIC_PARAM;
                type->type_param_name = strdup(param_names[i]);
                if (param_constraints && param_constraints[i]) {
                    type->constraint_name = strdup(param_constraints[i]);
                }
                return;
            }
        }
    }
    // 已经是 TYPE_GENERIC_PARAM 的（例如方法自己的类型参数）：只**补约束**，不覆盖名字 ✓
    if (type->kind == TYPE_GENERIC_PARAM && type->type_param_name && !type->constraint_name) {
        for (int i = 0; i < count; i++) {
            if (param_names[i] && strcmp(type->type_param_name, param_names[i]) == 0) {
                if (param_constraints && param_constraints[i]) {
                    type->constraint_name = strdup(param_constraints[i]);
                }
                break;
            }
        }
    }
    convert_to_generic_params(type->element_type, param_names, param_constraints, count);
    convert_to_generic_params(type->key_type, param_names, param_constraints, count);
    convert_to_generic_params(type->value_type, param_names, param_constraints, count);
    convert_to_generic_params(type->return_type, param_names, param_constraints, count);
    if (type->param_types) {
        for (int i = 0; i < type->param_count; i++) {
            convert_to_generic_params(type->param_types[i], param_names, param_constraints, count);
        }
    }
    if (type->generic_args) {
        for (int i = 0; i < type->generic_count; i++) {
            convert_to_generic_params(type->generic_args[i], param_names, param_constraints, count);
        }
    }
}

static void parser_check_dup_type_param(char** names, int idx, int line, int column) {
    if (!names || idx <= 0 || !names[idx]) return;
    for (int j = 0; j < idx; j++) {
        if (names[j] && strcmp(names[j], names[idx]) == 0) {
            error_add_at_fmt(ERR_SEMANTIC, line, column,
                "重复的类型参数 '%s'（第 %d 个与第 %d 个同名）—— 请换个名字",
                names[idx], j + 1, idx + 1);
            return;
        }
    }
}

// 解析基础类型 (int, float, string, bool, var, null) 或自定义 struct 类型
static TypeInfo* parse_base_type(Parser* p) {
    if (p->lex.current.type == TOK_INT_TYPE) {
        lexer_next(&p->lex);
        return type_new(TYPE_INT);
    }
    if (p->lex.current.type == TOK_FLOAT_TYPE) {
        lexer_next(&p->lex);
        return type_new(TYPE_FLOAT);
    }
    if (p->lex.current.type == TOK_STRING_TYPE) {
        lexer_next(&p->lex);
        return type_new(TYPE_STRING);
    }
    if (p->lex.current.type == TOK_BOOL_TYPE) {
        lexer_next(&p->lex);
        return type_new(TYPE_BOOL);
    }
    if (p->lex.current.type == TOK_VAR) {
        lexer_next(&p->lex);
        return type_new(TYPE_INFER);
    }
    if (p->lex.current.type == TOK_NULL) {
        lexer_next(&p->lex);
        return type_new(TYPE_NULL);
    }
    if (p->lex.current.type == TOK_ANY_TYPE) {
        lexer_next(&p->lex);
        return type_new(TYPE_ANY);
    }
    // TOK_BINT 已移除：对外统一用 int，Bint 不再作为独立类型关键字
    // if (p->lex.current.type == TOK_BINT) {
    //     lexer_next(&p->lex);
    //     return type_new(TYPE_BIGINT);
    // }
    if (p->lex.current.type == TOK_FILE_TYPE) {
        lexer_next(&p->lex);
        return type_new(TYPE_FILE);
    }
    if (p->lex.current.type == TOK_SOCKET_TYPE) {
        lexer_next(&p->lex);
        return type_new(TYPE_SOCKET);
    }
    if (p->lex.current.type == TOK_CHANNEL_TYPE) {
        lexer_next(&p->lex);
        // Channel[T]（TH4，2026-10-12）：T = `ch.receive()` 的返回类型
        //   写法照 Ptr[T]（本函数下面那段 ✓）：不写 `[T]` 就是裸 `Channel`（元素未知 ✓）
        if (p->lex.current.type == TOK_LBRACKET) {
            lexer_next(&p->lex); // 消费 '['
            TypeInfo* element_type = parse_type_internal(p);
            if (!element_type) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                             "Channel 元素类型解析失败");
                return type_new(TYPE_CHANNEL);
            }
            if (p->lex.current.type != TOK_RBRACKET) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                             "期望 ']' 结束 Channel 类型");
                type_free(element_type);
                return type_new(TYPE_CHANNEL);
            }
            lexer_next(&p->lex); // 消费 ']'
            return type_channel_generic(element_type);
        }
        return type_new(TYPE_CHANNEL);
    }
    if (p->lex.current.type == TOK_ATOMIC_TYPE) {
        // ★ 2026-11-26：`Atomic`（跨线程共享的原子整数）。无元素类型参数。
        //   ⚠ 只解决"能标注"（`Atomic a` / 字段 / 形参）；操作仍走模块函数
        //     `threads.atomic_add(a, n)` —— 实例方法形态要接 VM 的方法分派，另说。
        lexer_next(&p->lex);
        return type_new(TYPE_ATOMIC);
    }
    if (p->lex.current.type == TOK_THREAD_TYPE) {
        lexer_next(&p->lex);
        // Thread[T]（TH4 顺带）：此前**只有原生规格内部能造** Thread[T]，用户写不出来 ✗
        //   ⇒ 现在 `Thread[int] t = threads.start(...)` 也能标注了 ✓（语义同 join 的返回类型）
        if (p->lex.current.type == TOK_LBRACKET) {
            lexer_next(&p->lex); // 消费 '['
            TypeInfo* element_type = parse_type_internal(p);
            if (!element_type) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                             "Thread 元素类型解析失败");
                return type_new(TYPE_THREAD);
            }
            if (p->lex.current.type != TOK_RBRACKET) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                             "期望 ']' 结束 Thread 类型");
                type_free(element_type);
                return type_new(TYPE_THREAD);
            }
            lexer_next(&p->lex); // 消费 ']'
            return type_thread_generic(element_type);
        }
        return type_new(TYPE_THREAD);
    }
    if (p->lex.current.type == TOK_FUTURE_TYPE) {
        lexer_next(&p->lex);
        // Future[T]（T3，2026-10-12）：T = `await` 解包出来的类型。写法照上面的 Channel[T] / Thread[T] ✓。
        //   ⚠ 裸 `Future` 仍然合法（元素未知 ⇒ await 退回旧的"调用点启发式" ✓）——
        //     所以这里只**多**支持一种写法，不改变既有代码 ✓
        if (p->lex.current.type == TOK_LBRACKET) {
            lexer_next(&p->lex); // 消费 '['
            TypeInfo* element_type = parse_type_internal(p);
            if (!element_type) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                             "Future 元素类型解析失败");
                return type_new(TYPE_FUTURE);
            }
            if (p->lex.current.type != TOK_RBRACKET) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                             "期望 ']' 结束 Future 类型");
                type_free(element_type);
                return type_new(TYPE_FUTURE);
            }
            lexer_next(&p->lex); // 消费 ']'
            return type_future_generic(element_type);
        }
        return type_new(TYPE_FUTURE);
    }
    if (p->lex.current.type == TOK_PTR_TYPE) {
        lexer_next(&p->lex);
        // 检查是否有泛型参数 Ptr[T]
        if (p->lex.current.type == TOK_LBRACKET) {
            lexer_next(&p->lex); // 消费 '['
            TypeInfo* element_type = parse_type_internal(p);
            if (!element_type) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "Ptr 元素类型解析失败");
                skip_type_arg_brackets(p);
                return type_ptr_generic(type_new(TYPE_ANY));
            }
            if (p->lex.current.type != TOK_RBRACKET) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望 ']' 结束 Ptr 类型");
                type_free(element_type);
                skip_type_arg_brackets(p);
                return type_ptr_generic(type_new(TYPE_ANY));
            }
            lexer_next(&p->lex); // 消费 ']'
            return type_ptr_generic(element_type);
        }
        return type_new(TYPE_PTR);
    }
    // C 布局类型
    if (p->lex.current.type == TOK_I8) {
        lexer_next(&p->lex);
        return type_new(TYPE_I8);
    }
    if (p->lex.current.type == TOK_U8) {
        lexer_next(&p->lex);
        return type_new(TYPE_U8);
    }
    if (p->lex.current.type == TOK_I16) {
        lexer_next(&p->lex);
        return type_new(TYPE_I16);
    }
    if (p->lex.current.type == TOK_U16) {
        lexer_next(&p->lex);
        return type_new(TYPE_U16);
    }
    if (p->lex.current.type == TOK_I32) {
        lexer_next(&p->lex);
        return type_new(TYPE_I32);
    }
    if (p->lex.current.type == TOK_U32) {
        lexer_next(&p->lex);
        return type_new(TYPE_U32);
    }
    if (p->lex.current.type == TOK_I64) {
        lexer_next(&p->lex);
        return type_new(TYPE_I64);
    }
    if (p->lex.current.type == TOK_U64) {
        lexer_next(&p->lex);
        return type_new(TYPE_U64);
    }
    if (p->lex.current.type == TOK_STR8) {
        lexer_next(&p->lex);
        return type_new(TYPE_STR8);
    }
    if (p->lex.current.type == TOK_STR16) {
        lexer_next(&p->lex);
        return type_new(TYPE_STR16);
    }
    if (p->lex.current.type == TOK_F32) {
        lexer_next(&p->lex);
        return type_new(TYPE_F32);
    }
    if (p->lex.current.type == TOK_F64) {
        lexer_next(&p->lex);
        return type_new(TYPE_F64);
    }
    if (p->lex.current.type == TOK_C_INT) {
        lexer_next(&p->lex);
        return type_new(TYPE_C_INT);
    }
    if (p->lex.current.type == TOK_C_UINT) {
        lexer_next(&p->lex);
        return type_new(TYPE_C_UINT);
    }
    if (p->lex.current.type == TOK_C_LONG) {
        lexer_next(&p->lex);
        return type_new(TYPE_C_LONG);
    }
    if (p->lex.current.type == TOK_C_ULONG) {
        lexer_next(&p->lex);
        return type_new(TYPE_C_ULONG);
    }
    if (p->lex.current.type == TOK_C_LONGLONG) {
        lexer_next(&p->lex);
        return type_new(TYPE_C_LONGLONG);
    }
    if (p->lex.current.type == TOK_C_ULONGLONG) {
        lexer_next(&p->lex);
        return type_new(TYPE_C_ULONGLONG);
    }
    if (p->lex.current.type == TOK_C_SIZE) {
        lexer_next(&p->lex);
        return type_new(TYPE_C_SIZE);
    }
    if (p->lex.current.type == TOK_C_SSIZE) {
        lexer_next(&p->lex);
        return type_new(TYPE_C_SSIZE);
    }
    // 支持自定义 struct 类型：标识符作为类型名
    if (p->lex.current.type == TOK_IDENT) {
        char* type_name = copy_string(p->lex.current.text, p->lex.current.len);
        
        // 检查是否是拼写错误的类型名（大小写不敏感比较）
        // 使用 strcmp 模拟大小写不敏感比较
        int is_dict = (strcmp(type_name, "dict") == 0 || strcmp(type_name, "Dict") == 0 || strcmp(type_name, "DICT") == 0);
        int is_array = (strcmp(type_name, "array") == 0 || strcmp(type_name, "Array") == 0 || strcmp(type_name, "ARRAY") == 0);
        int is_int = (strcmp(type_name, "int") == 0 || strcmp(type_name, "Int") == 0 || strcmp(type_name, "INT") == 0);
        int is_float = (strcmp(type_name, "float") == 0 || strcmp(type_name, "Float") == 0 || strcmp(type_name, "FLOAT") == 0);
        int is_string = (strcmp(type_name, "string") == 0 || strcmp(type_name, "String") == 0 || strcmp(type_name, "STRING") == 0);
        int is_bool = (strcmp(type_name, "bool") == 0 || strcmp(type_name, "Bool") == 0 || strcmp(type_name, "BOOL") == 0);
        int is_any = (strcmp(type_name, "any") == 0 || strcmp(type_name, "Any") == 0 || strcmp(type_name, "ANY") == 0);
        int is_var = (strcmp(type_name, "var") == 0 || strcmp(type_name, "Var") == 0 || strcmp(type_name, "VAR") == 0);
        int is_null = (strcmp(type_name, "null") == 0 || strcmp(type_name, "Null") == 0 || strcmp(type_name, "NULL") == 0);
        int is_file = (strcmp(type_name, "file") == 0 || strcmp(type_name, "File") == 0 || strcmp(type_name, "FILE") == 0);
        int is_ptr = (strcmp(type_name, "ptr") == 0 || strcmp(type_name, "Ptr") == 0 || strcmp(type_name, "PTR") == 0);
        // ★ 2026-12-02（parser 造错）：Java / C# / Kotlin 的**类型名别名**。
        //   `boolean` 与 `bool` 编辑距离 3、`integer` 与 `int` 也差 4 ⇒ 相似名机制给不出建议，
        //   此前只报「未定义的类型: boolean（请检查是否已通过 use 语句导入…）」—— 指错方向。
        int is_boolean = (strcmp(type_name, "boolean") == 0 || strcmp(type_name, "Boolean") == 0 ||
                          strcmp(type_name, "BOOLEAN") == 0);
        int is_integer = (strcmp(type_name, "integer") == 0 || strcmp(type_name, "Integer") == 0 ||
                          strcmp(type_name, "INTEGER") == 0);
        int is_double = (strcmp(type_name, "double") == 0 || strcmp(type_name, "Double") == 0 ||
                         strcmp(type_name, "DOUBLE") == 0);
        
        if (is_dict || is_array || is_int || is_float || is_string || is_bool || is_any || is_var || is_null || is_file || is_ptr ||
            is_boolean || is_integer || is_double) {
            const char* correct_name = type_name;
            if (is_dict) correct_name = "Dict";
            else if (is_array) correct_name = "Array";
            else if (is_int || is_integer) correct_name = "int";
            else if (is_float || is_double) correct_name = "float";
            else if (is_string) correct_name = "string";
            else if (is_bool || is_boolean) correct_name = "bool";
            else if (is_any) correct_name = "any";
            else if (is_var) correct_name = "var";
            else if (is_null) correct_name = "null";
            else if (is_file) correct_name = "File";
            else if (is_ptr) correct_name = "Ptr";

            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                     "未知类型 '%s'，您是否想使用 '%s'？",
                     type_name, correct_name);
            free(type_name);
            lexer_next(&p->lex);
            return type_new(TYPE_ANY); // 返回 any 类型继续解析
        }
        
        lexer_next(&p->lex);

        // ★ US1（2026-10-12，见 LenoDocsSrc/site/类型可见性与use逃生阀修复追踪.html）：**模块限定类型名**
        //   `m.Pt` —— 第一个标识符是**模块别名**，真正的类型名在点号后面。
        //   解析器只负责把**两个名字都记下来**（`module_qualifier` = `m`）；"去模块符号表查类型"
        //   留给语义层（解析器不该知道模块加载状态 ✓；而类型名归一化有单一入口
        //   `resolve_alias_in_type` ✓ ⇒ 在这里查会另开一套口径 ✗）。
        //   ⚠ 必须"点号 + 标识符"**两个 token 都确认**才消费：只看点号就吃会破坏别的写法
        //     （`m.Pt.Sub` 这类非法写法留给 `parser_reject_module_qualified_type` 兜底 ✓）。
        char* module_qualifier = NULL;
        if (p->lex.current.type == TOK_DOT) {
            Lexer dot_saved = p->lex;
            lexer_next(&p->lex);   // 消费 '.'
            if (p->lex.current.type == TOK_IDENT) {
                module_qualifier = type_name;                                       // `m`
                type_name = copy_string(p->lex.current.text, p->lex.current.len);   // `Pt`
                lexer_next(&p->lex);   // 消费类型名
            } else {
                p->lex = dot_saved;    // 不是 `模块.类型` ⇒ 回退（点号交给别的路径处理 ✓）
            }
        }

        // 检查是否是类型别名（限定名不走这条：别名表是**本文件解析器**的，`m.Pt` 的类型在别的模块 ✓）
        char** alias_tp_names = NULL;
        int alias_tp_count = 0;
        TypeInfo* alias_type = module_qualifier
            ? NULL
            : find_alias_with_params(p, type_name, &alias_tp_names, &alias_tp_count);
        if (alias_type) {
            // 检查是否有泛型参数：MyBox[int], MyPair[string, float] 等
            if (p->lex.current.type == TOK_LBRACKET && alias_tp_count > 0) {
                lexer_next(&p->lex); // 消费 '['
                TypeInfo* result = type_copy(alias_type);
                // 先将别名体中的 TYPE_STRUCT 引用转为 TYPE_GENERIC_PARAM
                //   （别名这里没有约束数组 ⇒ 传 NULL ✓；语义侧仍会按需要补）
                convert_to_generic_params(result, alias_tp_names, NULL, alias_tp_count);
                
                // 解析泛型参数并依次替换
                for (int tp = 0; tp < alias_tp_count; tp++) {
                    TypeInfo* arg_type = parse_type_internal(p);
                    if (!arg_type) {
                        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "泛型类型参数解析失败");
                        type_free(result);
                        free(type_name);
                        return type_new(TYPE_ANY);
                    }
                    TypeInfo* substituted = type_substitute(result, alias_tp_names[tp], arg_type);
                    type_free(result);
                    type_free(arg_type);
                    result = substituted;
                    if (tp + 1 < alias_tp_count && p->lex.current.type == TOK_COMMA) {
                        lexer_next(&p->lex);
                    }
                }
                
                if (p->lex.current.type != TOK_RBRACKET) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望 ']' 结束泛型别名参数");
                    type_free(result);
                    free(type_name);
                    return type_new(TYPE_ANY);
                }
                lexer_next(&p->lex); // 消费 ']'
                free(type_name);
                return result;
            }
            free(type_name);
            return type_copy(alias_type);
        }
        
        TypeInfo* struct_type;
        // 限定名（`m.Pt`）**一律先记成 TYPE_STRUCT**：它的真身是 struct / cstruct / clib /
        //   face / enum 要到语义层查过**模块符号表**才知道 ✓。⚠ 这里不能拿 `face_def_find()`
        //   去猜 —— 它只看本进程已注册的 face（`use` 过 / 本文件定义过），拿它判跨模块的
        //   cstruct / enum 名字会**猜歪** ✗（US1：kind 由 resolve_alias_in_type 归一 ✓）。
        if (!module_qualifier && face_def_find(type_name)) {
            struct_type = type_new(TYPE_FACE);
        } else {
            struct_type = type_new(TYPE_STRUCT);
        }
        struct_type->struct_name = type_name;
        struct_type->module_qualifier = module_qualifier;   // NULL = 普通（非限定）类型名 ✓
        
        // 检查是否有泛型参数：Box[int], Pair[string, int] 等
        if (p->lex.current.type == TOK_LBRACKET) {
            lexer_next(&p->lex); // 消费 '['
            
            int ga_capacity = 8;
            struct_type->generic_args = (TypeInfo**)malloc(sizeof(TypeInfo*) * ga_capacity);
            struct_type->generic_count = 0;
            
            do {
                if (struct_type->generic_count >= ga_capacity) {
                    ga_capacity *= 2;
                    struct_type->generic_args = (TypeInfo**)realloc(struct_type->generic_args, sizeof(TypeInfo*) * ga_capacity);
                }
                TypeInfo* arg_type = parse_type_internal(p);
                if (!arg_type) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "泛型类型参数解析失败");
                    break;
                }
                struct_type->generic_args[struct_type->generic_count++] = arg_type;
            } while (p->lex.current.type == TOK_COMMA && (lexer_next(&p->lex), 1));
            
            if (p->lex.current.type != TOK_RBRACKET) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望 ']' 结束泛型类型参数");
            } else {
                lexer_next(&p->lex); // 消费 ']'
            }
        }
        
        return struct_type;
    }
    return NULL;
}

// 解析泛型参数列表 (用于 Dict[K, V])
static TypeInfo* parse_dict_type(Parser* p) {
    lexer_next(&p->lex); // 消费 'Dict'
    
    if (p->lex.current.type != TOK_LBRACKET) {
        // Dict 不带参数，类型未指定（NULL表示），可以接受任何 Dict 赋值
        return type_dict(NULL, NULL);
    }
    
    lexer_next(&p->lex); // 消费 '['
    
    // 解析键类型
    TypeInfo* key_type = parse_type_internal(p);
    if (!key_type) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "Dict 键类型解析失败");
        skip_type_arg_brackets(p);
        return type_dict(type_new(TYPE_ANY), type_new(TYPE_ANY));
    }
    // ★ 2026-11-15：**不让明显不能作键的类型过**（唯一收口：所有 `Dict[K,V]` 标注）。
    //   为什么：dict 字面量的浮点键**编译期就报错**（"浮点数不能作键"），而
    //   `Dict[float, string]` 这条类型标注此前**静默通过** ⇒ 同一件事两种态度；
    //   更麻烦的是运行期 `d[1]` 与 `d[1.0]` 是**两个不同的键**（`==` 却说它们相等）
    //   ⇒ 存了却查不到，且看不出为什么 ✗（实测 len 会变 2）。
    //   允许：string / int（bigint 走 int）/ enum（就是 int）/ any / 推断 / 泛型参数。
    //   ⚠ 只拦**语法层就能确定**的类型：parse 阶段 `Color`（enum）与泛型参数 `K` 都还是
    //     "命名的用户类型"（TYPE_STRUCT 占位），语义阶段才区分 ⇒ 不在这里判 struct/face
    //     （否则 `Dict[Color, string]` / `Dict[K, V]` 会被误杀 ✗）。
    switch (key_type->kind) {
        case TYPE_FLOAT:
            error_add_at_fmt(ERR_SYNTAX, key_type->line, key_type->column,
                "Dict 的键不能用 float —— 浮点键存了会查不到（`1` 与 `1.0` 在字典里是两个键，"
                "而 `==` 判定相等）。要按数值查找请用**整数键**（`d[_int(x)]`）"
                "或字符串键（`d[_str(x)]`）✓");
            break;
        case TYPE_BOOL:
        case TYPE_NULL:
        case TYPE_ARRAY:
        case TYPE_DICT:
        case TYPE_CSTRUCT:
        case TYPE_PTR_GENERIC:
        case TYPE_FUNCTION:
            error_add_at_fmt(ERR_SYNTAX, key_type->line, key_type->column,
                "Dict 的键只支持 **string / int / enum**（另外 any / 泛型参数也可以）"
                " —— bool、数组、字典、cstruct、指针、函数不能作键");
            break;
        default:
            break;   // string / int / enum / any / unknown / 泛型参数 / 命名的用户类型 ⇒ 放行
    }
    
    if (p->lex.current.type != TOK_COMMA) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "Dict 类型需要两个参数: Dict[KeyType, ValueType]");
        type_free(key_type);
        skip_type_arg_brackets(p);
        return type_dict(type_new(TYPE_ANY), type_new(TYPE_ANY));
    }
    lexer_next(&p->lex); // 消费 ','
    
    // 解析值类型
    TypeInfo* value_type = parse_type_internal(p);
    if (!value_type) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "Dict 值类型解析失败");
        type_free(key_type);
        skip_type_arg_brackets(p);
        return type_dict(type_new(TYPE_ANY), type_new(TYPE_ANY));
    }
    
    if (p->lex.current.type != TOK_RBRACKET) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望 ']' 结束 Dict 类型");
        type_free(key_type);
        type_free(value_type);
        skip_type_arg_brackets(p);
        return type_dict(type_new(TYPE_ANY), type_new(TYPE_ANY));
    }
    lexer_next(&p->lex); // 消费 ']'
    
    return type_dict(key_type, value_type);
}

// ★ 2026-11-07：泛型类型参数写错时的错误恢复 —— 把 `[...]` 整段跳掉（含配对的 ']'）。
//   此前 `Array[int, int] x` / `Dict[string] d` / `Array[]` 报完类型错误后**不消费**剩余 token
//   ⇒ 调用方接着报「期望变量名」等级联（一处笔误刷 2~3 条 ✗）。
static void skip_type_arg_brackets(Parser* p) {
    int depth = 0;
    while (p->lex.current.type != TOK_EOF) {
        if (p->lex.current.type == TOK_LBRACKET) {
            depth++;
        } else if (p->lex.current.type == TOK_RBRACKET) {
            if (depth == 0) { lexer_next(&p->lex); return; }
            depth--;
        }
        lexer_next(&p->lex);
    }
}

// 解析 Array 类型
static TypeInfo* parse_array_type(Parser* p) {
    lexer_next(&p->lex); // 消费 'Array'
    
    if (p->lex.current.type != TOK_LBRACKET) {
        // Array 不带参数，元素类型未指定（NULL），可以接受任何具体类型
        return type_array(NULL);
    }
    
    lexer_next(&p->lex); // 消费 '['
    
    // 解析元素类型（递归支持 Array[Array[int]]）
    TypeInfo* element_type = parse_type_internal(p);
    if (!element_type) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "Array 元素类型解析失败");
        skip_type_arg_brackets(p);
        return type_array(type_new(TYPE_ANY));
    }
    
    if (p->lex.current.type != TOK_RBRACKET) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望 ']' 结束 Array 类型");
        type_free(element_type);
        skip_type_arg_brackets(p);
        return type_array(type_new(TYPE_ANY));
    }
    lexer_next(&p->lex); // 消费 ']'
    
    return type_array(element_type);
}

// 解析多返回值类型: [T1, T2, ...] 或 {"k1": T1, "k2": T2, ...}
// 用于函数返回类型: func f(): [int, string] { return 42, "hello" }
static TypeInfo* parse_multi_return_type(Parser* p) {
    int is_named = (p->lex.current.type == TOK_LBRACE);
    int line = p->lex.current.line;
    lexer_next(&p->lex);  // 消费 '[' 或 '{'

    TypeInfo** ret_types = NULL;
    int count = 0;
    int capacity = 4;
    ret_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * capacity);

    if (is_named) {
        // {"k1": T1, "k2": T2, ...} — 键名仅用于文档，忽略
        if (p->lex.current.type != TOK_RBRACE) {
            do {
                // 解析键名（字符串字面量或标识符）
                if (p->lex.current.type == TOK_STRING) {
                    lexer_next(&p->lex);  // 消费键名
                } else if (p->lex.current.type == TOK_IDENT) {
                    lexer_next(&p->lex);  // 消费标识符作为键名
                } else {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                        "多返回值类型键名应为字符串或标识符");
                    free(ret_types);
                    return NULL;
                }
                consume(p, TOK_COLON, "期望 ':' 分隔键名和类型");
                TypeInfo* t = parse_type_internal(p);
                if (!t) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                        "期望返回值类型");
                    free(ret_types);
                    return NULL;
                }
                if (count >= capacity) {
                    capacity *= 2;
                    ret_types = (TypeInfo**)realloc(ret_types, sizeof(TypeInfo*) * capacity);
                }
                ret_types[count++] = t;
            } while (match(p, TOK_COMMA));
        }
        consume(p, TOK_RBRACE, "期望 '}'");
    } else {
        // [T1, T2, ...]
        if (p->lex.current.type != TOK_RBRACKET) {
            do {
                TypeInfo* t = parse_type_internal(p);
                if (!t) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                        "期望返回值类型");
                    free(ret_types);
                    return NULL;
                }
                if (count >= capacity) {
                    capacity *= 2;
                    ret_types = (TypeInfo**)realloc(ret_types, sizeof(TypeInfo*) * capacity);
                }
                ret_types[count++] = t;
            } while (match(p, TOK_COMMA));
        }
        consume(p, TOK_RBRACKET, "期望 ']'");
    }

    if (count == 0) {
        error_add_at_fmt(ERR_SYNTAX, line, 0, "多返回值类型不能为空");
        free(ret_types);
        return NULL;
    }

    TypeInfo* type = type_multi_ret(ret_types, count);
    // 释放临时数组（type_multi_ret 内部已做深拷贝）
    for (int i = 0; i < count; i++) {
        type_free(ret_types[i]);
    }
    free(ret_types);
    return type;
}

// 解析函数类型: func 或 func():ReturnType 或 func(ParamType1, ParamType2):ReturnType
static TypeInfo* parse_function_type(Parser* p) {
    lexer_next(&p->lex); // 消费 'func'
    
    TypeInfo* return_type = NULL;
    TypeInfo** param_types = NULL;
    int param_count = 0;
    int param_capacity = 8;
    
    // 检查是否有参数列表
    if (p->lex.current.type == TOK_LPAREN) {
        lexer_next(&p->lex); // 消费 '('
        
        // 解析参数类型列表
        if (p->lex.current.type != TOK_RPAREN) {
            param_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * param_capacity);
            
            do {
                TypeInfo* param_type = parse_type_internal(p);
                if (!param_type) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望参数类型");
                    break;
                }
                
                // 扩容检查
                if (param_count >= param_capacity) {
                    param_capacity *= 2;
                    param_types = (TypeInfo**)realloc(param_types, sizeof(TypeInfo*) * param_capacity);
                }
                
                param_types[param_count++] = param_type;

                // ★ 2026-12-02（parser 造错）：函数**类型**里写了参数名（`func(int a)`）。
                //   类型注解只能写类型；这种写法多半是"想定义函数但漏了函数名"。
                //   此前会一路报「期望 ')'」+ 一串级联，看不出真因。
                if (p->lex.current.type == TOK_IDENT) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                        "函数类型只写参数**类型**（如 `func(int, string): int`），不能写参数名 —— "
                        "如果你是想定义函数，请在 `func` 后面写函数名（`func 名字(int a): int { … }`）");
                    lexer_next(&p->lex);   // 吃掉参数名，继续按类型表解析（错误恢复）
                }
            } while (match(p, TOK_COMMA));
        }
        
        consume(p, TOK_RPAREN, "期望 ')'");
        
        // 解析可选的返回类型
        if (p->lex.current.type == TOK_COLON) {
            lexer_next(&p->lex); // 消费 ':'
            return_type = parse_type_internal(p);
            if (!return_type) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望返回类型");
                return_type = type_new(TYPE_ANY);
            }
            // void 返回类型转换为 TYPE_NULL
            if (return_type->kind == TYPE_STRUCT && return_type->struct_name &&
                strcmp(return_type->struct_name, "void") == 0) {
                type_free(return_type);
                return_type = type_new(TYPE_NULL);  // TYPE_NULL 表示 void 返回
            }
        }
    }
    
    TypeInfo* fn_type = type_function(return_type, param_types, param_count);
    // type_function 内部会 type_copy 每个形参类型 ⇒ 这里临时数组与元素必须自己释放
    for (int i = 0; i < param_count; i++) {
        if (param_types[i]) type_free(param_types[i]);
    }
    free(param_types);
    return fn_type;
}

// 内部类型解析 - 支持泛型和可空类型 Type?
static TypeInfo* parse_type_internal(Parser* p) {
    // 保存类型起始位置（用于错误报告）
    int type_line = p->lex.current.line;
    int type_column = p->lex.current.column;
    TypeInfo* t = NULL;

    // ★ 2026-11-15：`thread_local` **不是类型名**，它是每线程一份的模块级变量修饰符。
    //   放在这里 = 单一收口：`struct S { thread_local var x = 0 }` / face / cstruct 字段位置
    //   此前把它当类型名吃掉 ⇒ 报的是「期望字段名 / 逗号后只写名字」这类指不出真因的话 ✗
    //   （thread_local 从来不是合法类型名 ⇒ 这条拦截不会误伤任何正常代码 ✓）
    if (p->lex.current.type == TOK_IDENT && p->lex.current.len == 12 &&
        memcmp(p->lex.current.text, "thread_local", 12) == 0) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
            "'thread_local' 不是类型名 —— 它是**每线程一份的模块级变量**修饰符："
            "写 `thread_local var x = 初值` 或 `thread_local int n = 0`，而且**只能在模块顶层**。"
            "struct / face / cstruct 体内要每个实例一份，直接写普通字段即可");
        return NULL;
    }

    // ★ 2026-11-27：`Frozen[T]` —— 只读视图（见 LenoDocsSrc/大对象零拷贝共享设计.md §3.5）。
    //   为什么用**上下文关键字**（大写 Frozen + 紧跟 '['）而不是新增 TOK_*：
    //     · 只出现在类型位置，新增 token 只会污染词法器与所有 switch；
    //     · `Frozen` 仍可当普通标识符（变量/字段名）→ 对既有代码零影响 ✓
    //   语法：`Frozen[Array[int]]`、`Frozen[Dict[string,int]]`、`Frozen[Pt]`、`Frozen[int]`（标量也允许，
    //   虽然没意义，但拒它要额外一条规则、收益为零）。
    if (p->lex.current.type == TOK_IDENT && p->lex.current.len == 6 &&
        memcmp(p->lex.current.text, "Frozen", 6) == 0) {
        lexer_next(&p->lex);                       // 消费 Frozen
        if (p->lex.current.type != TOK_LBRACKET) {
            error_add_at_fmt(ERR_SYNTAX, type_line, type_column,
                "Frozen 后面要紧跟 '[' —— 写法是 `Frozen[Array[int]]` / `Frozen[Dict[string,int]]`");
            return NULL;
        }
        lexer_next(&p->lex);                       // 消费 '['
        TypeInfo* inner = parse_type_internal(p);
        if (!inner) return NULL;                   // 内层已报错
        if (p->lex.current.type != TOK_RBRACKET) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "期望 ']' 结束 Frozen 类型");
            type_free(inner);
            return NULL;
        }
        lexer_next(&p->lex);                       // 消费 ']'
        t = type_frozen(inner);                    // 消费 inner（内部深拷贝 + 释放原名）
    }
    // 尝试解析函数类型
    else if (p->lex.current.type == TOK_FUNC) {
        t = parse_function_type(p);
    }
    // 尝试解析 Array[T]
    else if (p->lex.current.type == TOK_ARRAY_TYPE) {
        t = parse_array_type(p);
    }
    // 尝试解析 Dict[K,V]
    else if (p->lex.current.type == TOK_DICT_TYPE) {
        t = parse_dict_type(p);
    }
    // 解析基础类型
    else {
        t = parse_base_type(p);
    }

    // 设置位置信息（用于错误报告，如未定义类型）
    if (t) {
        t->line = type_line;
        t->column = type_column;
    }

    // 统一检查 ? 后缀（可空类型：Type?）
    if (t && p->lex.current.type == TOK_QUESTION) {
        lexer_next(&p->lex); // 消费 '?'
        t->nullable = 1;
    }

    // ★ 类型位置不接受**模块限定名**（`d.DirEntry`）—— 2026-10-12 收口到这一处 ✓
    //   此前这道检查只在 `is` / `as` / 局部声明等几处**显式**调用（见
    //   parser_expr.c / parser_stmt_control.c 的 5 个调用点 ✓）⇒ **函数形参/返回类型/
    //   struct 字段**这些位置漏了 ✗，报出来的是一串看不懂的语法错误：
    //   `func show(d.DirEntry e)` 实测报 **8 条 7 种** —— `期望参数名` / `期望 ')'` /
    //   `期望 '{'` / 「字典解构期望字符串键名」…✗（全都在指向标点，看不出"这里不能写限定名"）。
    //   放在这里 = **单一收口**：凡走 parse_type_internal 的位置（含 `Ptr[T]` / `Array[T]`
    //   的元素、泛型实参）全部覆盖 ✓；返回值 NULL = 解析失败（既有调用点都有 NULL 分支 ✓），
    //   错误已由该函数报出、t 也已被它释放 ✓（别在这里再 free ✗）。
    if (t && !parser_reject_module_qualified_type(p, t)) {
        return NULL;
    }

    return t;
}

// 公共接口：解析类型
TypeInfo* parse_type(Parser* p) {
    return parse_type_internal(p);
}

// 类型位置**剩余的**非法点号兜底（`m.Pt.Sub` 这种多级、或 `m.` 后面不是标识符）——
//   ★ US1（2026-10-12）后：**合法的**模块限定名 `m.Pt` 已由 `parse_base_type` 吃掉并记进
//     `TypeInfo.module_qualifier` ✓ ⇒ 这里只剩"连限定名都不是"的写法要拦 ✓
//   （声明处 `m.Pt 变量名 = …` 也已放行，见 src/parser/parser.c 的 qualified_decl 分支 ✓）。
//
// 为什么必须留（2026-09-16 实测）：这类写法此前**静默 misparse** —— parse_type_internal 只吃掉
// 前面的标识符 `a`，剩下的 `.Point` 落到外层被当成属性访问，于是：
//   `if v is a.Point {`      ⇒ 报 "if 语句体必须用大括号 {} 包裹"（完全指不到真正原因）
//   `(v is a.Point)`         ⇒ 报 "类型 'bool' 不支持属性访问 '.Point'"
//   `var w = v as a.Point`   ⇒ **语法通过**，运行期才炸 "索引操作需要对象类型，但实际类型为 'null'"
// 这比"明确不支持"更糟：既误导，又可能把问题拖到运行期。返回 0 = 已报错并释放 t。
int parser_reject_module_qualified_type(Parser* p, TypeInfo* t) {
    if (!t) return 0;
    if (p->lex.current.type != TOK_DOT) return 1;   // 后面不是点号 ⇒ 正常类型

    // ★ US1（2026-10-12）：`a.Point` 本身**已经合法** ✓ ⇒ 走到这里的是更长的写法
    //   （`a.Point.Sub` / `a.Box[int].Sub` …），照旧给处方（最省事的对照写法）
    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
             "不支持的模块限定类型名（类型位置最多只能写「模块.类型」一级，如 'a.Point'）："
             "请改写 'a.Point' 形式，或先用 `use a.Point` 再直接写 'Point'");
    type_free(t);
    return 0;
}

// ============================================================================
// 类型别名解析
// ============================================================================

Ast* parse_alias_stmt(Parser* p) {
    int line = p->lex.current.line;
    int column = p->lex.current.column;
    lexer_next(&p->lex); // 跳过 alias

    if (p->lex.current.type != TOK_IDENT) {
        // ★ M5b（2026-10-11，见 LenoDocsSrc/site/语言摩擦与隐式契约清单.html）：旧文案只有"期望别名名称" ✗
        //   实测（2026-10-11）：写 `Outer alias = o`（想声明变量、名字顺手用了保留字 `alias` ✗）
        //   会**一头撞进别名声明这条路** ⇒ 报"期望别名名称"，用户完全看不出"是名字碰到了保留字" ✓
        //   ⇒ 这里把两条出路都说清：① 真要写别名 ⇒ `alias 名字 = 类型` ✓；
        //     ② 其实是想声明变量 ⇒ **换个变量名**（保留字不能当名字 ✓）。
        const char* kw = lexer_keyword_text(p->lex.current.type);
        if (kw) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "'alias' 是**保留字**（它开启一条**类型别名声明**，形如 `alias 名字 = 类型`）✗ —— "
                "这里需要别名名字，却拿到了保留字 '%s'。若你本来是想**声明变量**"
                "（`类型 名字 = 值`）⇒ 换个变量名即可 ✓（保留字不能当名字）", kw);
        } else {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "'alias' 是**保留字**（它开启一条**类型别名声明**，形如 `alias 名字 = 类型`）✗ —— "
                "这里需要的是别名名字。若你本来是想**声明变量**（`类型 名字 = 值`，"
                "如 `Outer alias = o`）⇒ 换个变量名即可 ✓（保留字不能当名字："
                "alias / struct / for / func / const / return …）");
        }
        return NULL;
    }

    char* name = copy_string(p->lex.current.text, p->lex.current.len);
    lexer_next(&p->lex);

    // 解析可选的泛型类型参数: alias MyBox[T, U] = Box[T, U]
    char** type_params = NULL;
    int type_param_count = 0;
    if (p->lex.current.type == TOK_LBRACKET) {
        lexer_next(&p->lex);  // 跳过 '['
        int tp_capacity = 8;
        type_params = (char**)malloc(sizeof(char*) * tp_capacity);
        
        do {
            if (type_param_count >= tp_capacity) {
                tp_capacity *= 2;
                type_params = (char**)realloc(type_params, sizeof(char*) * tp_capacity);
            }
            if (p->lex.current.type != TOK_IDENT) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望类型参数名");
                break;
            }
            type_params[type_param_count] = copy_string(p->lex.current.text, p->lex.current.len);
            parser_check_dup_type_param(type_params, type_param_count, p->lex.current.line, p->lex.current.column);
            type_param_count++;
            lexer_next(&p->lex);
        } while (match(p, TOK_COMMA));
        
        consume(p, TOK_RBRACKET, "期望 ']' 结束泛型参数列表");
    }

    if (!match(p, TOK_EQ)) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望 '='");
        free(name);
        for (int i = 0; i < type_param_count; i++) free(type_params[i]);
        free(type_params);
        return NULL;
    }

    // 检查是否是值别名模式：alias X = EnumName.member
    // 模式：IDENT DOT IDENT — 即 . 紧跟在第一个标识符之后
    // ★ 2026-11-25：加了**两条排除条件**。此前这两种写法都会被误判成"值别名"，
    //   于是右值那截 `[T]` 被当成**下标表达式** ⇒ 报「未定义的变量: T」（指错靶子，
    //   完全看不出是别名解析走了岔路；实测 `export alias Stack[T] = ct.Stack[T]` 必崩）：
    //     ① `alias Box[T] = m.Box[T]` —— 值别名**没有类型参数**，带参数的一律是类型别名；
    //     ② `alias S = m.Stack[int]`  —— 成员名后面跟 `[` 说明是泛型类型引用。
    if (p->lex.current.type == TOK_IDENT && type_param_count == 0) {
        // 保存当前词法位置以便回退
        int saved_pos = p->lex.pos;
        int saved_line = p->lex.line;
        int saved_line_start = p->lex.line_start;
        Token saved_current = p->lex.current;
        // 防止回退时释放 saved_current.bigint_str（标识符不会有大整数字符串）
        saved_current.bigint_str = NULL;

        char* first_ident = copy_string(p->lex.current.text, p->lex.current.len);
        lexer_next(&p->lex);

        if (p->lex.current.type == TOK_DOT) {
            // 可能是值别名：alias X = EnumName.member（也可能是泛型类型，见下面的 `[` 判断）
            lexer_next(&p->lex); // 消费 '.'
            if (p->lex.current.type != TOK_IDENT) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望枚举成员名");
                free(name);
                free(first_ident);
                for (int i = 0; i < type_param_count; i++) free(type_params[i]);
                free(type_params);
                return NULL;
            }

            char* member_name = copy_string(p->lex.current.text, p->lex.current.len);
            lexer_next(&p->lex); // 消费成员名

            if (p->lex.current.type == TOK_LBRACKET) {
                // ② 泛型类型引用（`alias S = m.Stack[int]`）⇒ 不是值别名，回退按类型解析
                free(member_name);
            } else {
                // 构建 AST_MODULE_ACCESS 表达式（与 parse_dot 中的逻辑一致）
                Ast* expr = ast_new(AST_MODULE_ACCESS, line);
                expr->u.module_access.module_name = first_ident;
                expr->u.module_access.member_name = member_name;
                expr->u.module_access.ref.kind = SYM_GLOBAL;
                expr->u.module_access.ref.index = -1;
                expr->u.module_access.ref.name = NULL;

                Ast* ast = ast_new(AST_ALIAS, line);
                ast->u.alias.name = name;
                ast->u.alias.type = NULL;  // 值别名，无类型
                ast->u.alias.expr = expr;
                ast->u.alias.type_params = type_params;
                ast->u.alias.type_param_count = type_param_count;
                // 值别名不注册到解析器别名表
                return ast;
            }
        }

        // 不是值别名，回退词法分析器状态
        free(first_ident);
        p->lex.pos = saved_pos;
        p->lex.line = saved_line;
        p->lex.line_start = saved_line_start;
        p->lex.current = saved_current;
    }


    TypeInfo* type = parse_type(p);
    if (!type) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望类型");
        free(name);
        for (int i = 0; i < type_param_count; i++) free(type_params[i]);
        free(type_params);
        return NULL;
    }

    // 泛型别名：NOTE: 类型体中的泛型参数名在语义分析阶段转换为 TYPE_GENERIC_PARAM
    // ★ 2026-11-06：重复的类型别名此前**零诊断** ✗ —— parser 的 find_alias 从头遍历、
    //   永远返回**第一次**的定义 ⇒ 第二次 `alias Num = string` 既不生效也无人提示。
    //   （值别名 `alias X = Enum.member` 不走别名表，这里只管类型别名 ✓）
    if (find_alias(p, name)) {
        error_add_at_fmt(ERR_DUPLICATE_VAR, line, column,
            "类型别名 '%s' 重复定义 —— 编译器只认第一次的定义，后写的**不会生效**；"
            "请改名或删掉一个", name);
    }

    Ast* ast = ast_new(AST_ALIAS, line);
    ast->u.alias.name = name;
    ast->u.alias.type = type;
    ast->u.alias.expr = NULL;
    ast->u.alias.type_params = type_params;
    ast->u.alias.type_param_count = type_param_count;
    
    // 注册到解析器别名表，使后续类型解析可识别
    add_alias_with_params(p, name, type, type_param_count, type_params);
    
    return ast;
}

// ============================================================================
// 变量声明解析 - 支持新类型语法
// ============================================================================

// 检查变量声明语句边界：声明后同一行不允许出现未分隔的额外 token
// 例如 `string str="Hello World" 1231` 应该报错，因为 1231 不是合法的分隔符
static void check_var_decl_boundary(Parser* p, int decl_line) {
    LenoTokenType t = p->lex.current.type;
    if (t == TOK_EOF || t == TOK_SEMI || t == TOK_RBRACE) {
        return; // 合法的语句结束位置（EOF、分号、右花括号）
    }
    // 同一行出现非分隔符 token，说明缺少换行或分号
    if (p->lex.current.line == decl_line) {
        const char* found;
        // ★ 2026-10-24：**全角标点**定向提示
        //   `；`(U+FF1B) / `，`(U+FF0C) / `：`(U+FF1A) 这些在词法上是**标识符**，
        //   于是原来只报「同一行出现标识符」—— 完全指不出真因（用户想不到是全角）。
        //   UTF-8 全角区 U+FF00..U+FF3F 的前两字节固定是 EF BC。
        if (t == TOK_IDENT && p->lex.current.len >= 3) {
            const unsigned char* bs = (const unsigned char*)p->lex.current.text;
            if (bs[0] == 0xEF && bs[1] == 0xBC) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                    "出现**全角标点** `%.*s` —— Leno 只认半角 ASCII 标点："
                    "`;` `,` `:` `(` `)` `{` `}` `[` `]`（中文输入法下很容易打成全角）",
                    p->lex.current.len, p->lex.current.text);
                return;
            }
        }
        if (t == TOK_NUM) {
            found = "数字";
        } else if (t == TOK_STRING) {
            found = "字符串";
        } else if (t == TOK_IDENT) {
            found = "标识符";
        } else {
            found = "符号";
        }
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                         "声明语句后期望换行或 ';'，但同一行出现%s", found);
    }
}

// ★ 2026-11-15：花括号成员列表的**同一行分隔**规则（enum 成员 / struct 成员 / cstruct 字段共用）
//   设计口径：换行 = 分隔；同一行 = 必须写 `;`（或 `,`）。**只写空格不算分隔**。
//   由来：`enum Msg { a(int x) b(int y) }` 此前能编过，与"同一行用 ; 或换行"的设计不一致
//   （用户 2026-11-15 指出）；struct / cstruct 是同一个口子，一并按这条规则拦。
//   item_line = 该成员**起始**行；had_separator = 刚消费过 `;` / `,`。
static void check_member_same_line_separator(Parser* p, int item_line, int had_separator,
                                             const char* what) {
    if (had_separator) return;
    if (p->lex.current.type == TOK_RBRACE || p->lex.current.type == TOK_EOF) return;
    if (p->lex.current.line != item_line) return;
    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
        "同一行%s之间必须用 ';' 分隔（或者换行）—— 只写空格不算分隔", what);
}

// ============================================================================
// 解构声明解析: var[T1, T2, ...](a, b, ...) = expr 或 var{"k": T, ...}(a, ...) = expr
// ============================================================================
Ast* parse_destruct_decl(Parser* p, TypeInfo* base_type, int is_const, int line, int column) {
    int is_dict = (p->lex.current.type == TOK_LBRACE) ? 1 : 0;

    // 动态数组
    int slot_cap = 4;
    int slot_count = 0;
    TypeInfo** slot_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * slot_cap);
    char** slot_keys = NULL;
    Ast** slot_defaults = NULL;     // 每槽默认值（2026-10-22，字典解构的 `= 默认值`）
    if (is_dict) {
        slot_keys = (char**)calloc(slot_cap, sizeof(char*));
    }
    slot_defaults = (Ast**)calloc(slot_cap, sizeof(Ast*));

    // 消费 '[' 或 '{'
    lexer_next(&p->lex);

    // ★ 检测空形状: var[](a, b) 或 var{}(a, b) —— 自动推断
    // 字典不支持空形状（需要键名），仅数组支持
    if (is_dict && p->lex.current.type == TOK_RBRACE) {
        // 空字典形状 var{}(...) —— 明确报错，提示使用 var[]
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                     "空形状自动推断仅支持数组 var[]，不支持字典 var{}。请使用 var[](变量名) 或 var{\"键名\": 类型}(变量名)");
        free(slot_types);
        if (slot_keys) free(slot_keys);
        return NULL;
    }
    if (!is_dict && p->lex.current.type == TOK_RBRACKET) {
        // 空数组形状 var[](...) —— 先消费 ']'，再解析变量名，最后生成 TYPE_INFER 槽位
        lexer_next(&p->lex);  // 消费 ']'

        // 解析绑定目标 (name, ...)
        if (!match(p, TOK_LPAREN)) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                         "空形状解构声明期望 '(' 开始变量名列表");
            free(slot_types);
            return NULL;
        }

        int name_cap = 4;
        int name_count = 0;
        char** names = (char**)malloc(sizeof(char*) * name_cap);

        do {
            if (name_count >= name_cap) {
                name_cap *= 2;
                names = (char**)realloc(names, sizeof(char*) * name_cap);
            }
            if (p->lex.current.type != TOK_IDENT) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                             "解构声明期望变量名");
                break;
            }
            names[name_count] = copy_string(p->lex.current.text, p->lex.current.len);
            name_count++;
            lexer_next(&p->lex);
        } while (match(p, TOK_COMMA));

        if (!match(p, TOK_RPAREN)) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                         "解构声明期望 ')' 结束变量名列表");
        }

        // 根据变量名数量生成 TYPE_INFER 槽位
        for (int i = 0; i < name_count; i++) {
            if (slot_count >= slot_cap) {
                slot_cap *= 2;
                slot_types = (TypeInfo**)realloc(slot_types, sizeof(TypeInfo*) * slot_cap);
            }
            slot_types[slot_count] = type_new(TYPE_INFER);
            slot_count++;
        }

        // 解析 = expr
        if (!match(p, TOK_EQ)) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                         "解构声明期望 '= 表达式'");
            for (int i = 0; i < slot_count; i++) type_free(slot_types[i]);
            free(slot_types);
            for (int i = 0; i < name_count; i++) free(names[i]);
            free(names);
            return NULL;
        }

        Ast* init = parse_expression(p);
        if (!init) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                         "解构声明的初始值表达式解析失败");
            for (int i = 0; i < slot_count; i++) type_free(slot_types[i]);
            free(slot_types);
            for (int i = 0; i < name_count; i++) free(names[i]);
            free(names);
            return NULL;
        }

        // 创建 AST_DESTRUCT_DECL 节点
        Ast* ast = ast_new(AST_DESTRUCT_DECL, line);
        ast->column = column;
        ast->u.destruct_decl.slot_types = slot_types;
        ast->u.destruct_decl.slot_keys = NULL;
        ast->u.destruct_decl.slot_defaults = slot_defaults;
        ast->u.destruct_decl.slot_count = slot_count;
        ast->u.destruct_decl.names = names;
        ast->u.destruct_decl.refs = (SymRef*)calloc(slot_count, sizeof(SymRef));
        ast->u.destruct_decl.init = init;
        ast->u.destruct_decl.is_dict = 0;
        ast->u.destruct_decl.is_const = is_const;

        check_var_decl_boundary(p, line);
        (void)base_type;
        return ast;
    }

    // 解析槽位
    do {
        if (slot_count >= slot_cap) {
            slot_cap *= 2;
            slot_types = (TypeInfo**)realloc(slot_types, sizeof(TypeInfo*) * slot_cap);
            if (is_dict) {
                slot_keys = (char**)realloc(slot_keys, sizeof(char*) * slot_cap);
                memset(&slot_keys[slot_count], 0, sizeof(char*) * (slot_cap - slot_count));
            }
            slot_defaults = (Ast**)realloc(slot_defaults, sizeof(Ast*) * slot_cap);
            memset(&slot_defaults[slot_count], 0, sizeof(Ast*) * (slot_cap - slot_count));
        }

        if (is_dict) {
            // ---- 简写形态（2026-10-22）：`var{x = 0, w = 360} = opts` ----
            //   键名 = 变量名；类型可省（TYPE_INFER，按默认值推断）。
            //   等价于逐个 `x = opts["x"] ?? 0`，这是 SDL3 控件 opts 解析的真实需求
            //   （原来要写 `"x": int = 0` 再加 `(x)` —— 键名/类型/变量名三处重复 ✗）。
            if (p->lex.current.type == TOK_IDENT) {
                slot_keys[slot_count] = copy_string(p->lex.current.text, p->lex.current.len);
                lexer_next(&p->lex);                     // 消费键名
                if (match(p, TOK_COLON)) {               // 可选显式类型：`x: int = 0`
                    slot_types[slot_count] = parse_type_internal(p);
                } else {
                    slot_types[slot_count] = type_new(TYPE_INFER);
                }
                if (match(p, TOK_EQ)) {                  // 可选默认值
                    Ast* def = parse_expression(p);
                    if (!def) {
                        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                                         "解构槽位默认值表达式解析失败");
                    }
                    slot_defaults[slot_count] = def;
                }
                slot_count++;
                continue;                                // 通用 type 解析已跳过
            }
            // ---- 原形态：`"key": Type` ----
            if (p->lex.current.type != TOK_STRING) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                             "字典解构期望键名（\"key\": Type 或 x = 默认值）");
                break;
            }
            slot_keys[slot_count] = copy_string(p->lex.current.text, p->lex.current.len);
            lexer_next(&p->lex);  // 消费键名
            if (!match(p, TOK_COLON)) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                             "字典解构期望 ':' 分隔键名和类型");
                break;
            }
        }

        TypeInfo* slot_type = parse_type_internal(p);
        if (!slot_type) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                         "解构槽位类型解析失败");
            slot_type = type_new(TYPE_ANY);
        }
        slot_types[slot_count] = slot_type;

        // 可选默认值：`"key": Type = 表达式`
        //   语义：源里取不到该键（OP_INDEX 得 null）时用这个表达式，等价 `src["key"] ?? 默认`。
        //   不写 ⇒ 保持原行为（缺键就是 null，可能触发后续类型错误）✓ 向后兼容
        if (match(p, TOK_EQ)) {
            Ast* def = parse_expression(p);
            if (!def) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                                 "解构槽位默认值表达式解析失败");
            }
            slot_defaults[slot_count] = def;
        }

        slot_count++;

    } while (match(p, TOK_COMMA));

    // 消费 ']' 或 '}'
    if (is_dict) {
        if (!match(p, TOK_RBRACE)) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                         "期望 '}' 结束字典解构形状");
        }
    } else {
        if (!match(p, TOK_RBRACKET)) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                         "期望 ']' 结束数组解构形状");
        }
    }

    // 解析绑定目标 (name, ...)
    //   ★ 字典简写形态可**省略**：`var{x = 0, w = 360} = opts` ⇒ 键名即变量名 ✓
    int name_cap = 4;
    int name_count = 0;
    char** names = (char**)malloc(sizeof(char*) * name_cap);

    if (!match(p, TOK_LPAREN)) {
        if (!is_dict) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                         "解构声明期望 '(' 开始变量名列表");
            // 清理
            for (int i = 0; i < slot_count; i++) type_free(slot_types[i]);
            free(slot_types);
            if (slot_keys) { for (int i = 0; i < slot_count; i++) free(slot_keys[i]); free(slot_keys); }
            if (slot_defaults) {
                for (int i = 0; i < slot_count; i++) { if (slot_defaults[i]) ast_free(slot_defaults[i]); }
                free(slot_defaults);
            }
            free(names);
            return NULL;
        }
        // 字典：用键名当变量名
        for (int i = 0; i < slot_count; i++) {
            if (name_count >= name_cap) {
                name_cap *= 2;
                names = (char**)realloc(names, sizeof(char*) * name_cap);
            }
            if (!slot_keys || !slot_keys[i]) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                             "省略变量名列表时，形状里的每一项都必须有键名（写 \"key\": Type = 默认值）");
                names[name_count] = NULL;
            } else {
                names[name_count] = copy_string(slot_keys[i], (int)strlen(slot_keys[i]));
            }
            name_count++;
        }
    } else {
        do {
            if (name_count >= name_cap) {
                name_cap *= 2;
                names = (char**)realloc(names, sizeof(char*) * name_cap);
            }
            if (p->lex.current.type != TOK_IDENT) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                             "解构声明期望变量名");
                break;
            }
            names[name_count] = copy_string(p->lex.current.text, p->lex.current.len);
            name_count++;
            lexer_next(&p->lex);
        } while (match(p, TOK_COMMA));

        // ⚠ 这句必须在 `(` 分支内部：省略变量名列表时没有 ')' 可消费
        if (!match(p, TOK_RPAREN)) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                         "解构声明期望 ')' 结束变量名列表");
        }
    }

    // 检查槽位数量与变量名数量一致
    if (slot_count != name_count) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                         "解构槽位数量(%d)与变量数量(%d)不匹配", slot_count, name_count);
        // ★ 2026-11-07 修崩溃：此前报完错仍然建 AST（slot_count=2 / names 只有 1 项），
        //   ast_free 按 slot_count 遍历 names ⇒ 越界读到垃圾指针 ⇒ SIGSEGV（实测 exit 0x0B）。
        //   这类"结构不一致"的 AST 绝不能流到后面 ⇒ 释放全部临时数组后返回 NULL。
        for (int i = 0; i < slot_count; i++) type_free(slot_types[i]);
        free(slot_types);
        if (slot_keys) {
            for (int i = 0; i < slot_count; i++) free(slot_keys[i]);
            free(slot_keys);
        }
        if (slot_defaults) {
            for (int i = 0; i < slot_count; i++) {
                if (slot_defaults[i]) ast_free(slot_defaults[i]);
            }
            free(slot_defaults);
        }
        for (int i = 0; i < name_count; i++) free(names[i]);
        free(names);
        return NULL;
    }

    // 解析 = expr
    if (!match(p, TOK_EQ)) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                     "解构声明期望 '= 表达式'");
        // 清理
        for (int i = 0; i < slot_count; i++) type_free(slot_types[i]);
        free(slot_types);
        if (slot_keys) { for (int i = 0; i < slot_count; i++) free(slot_keys[i]); free(slot_keys); }
        if (slot_defaults) {
            for (int i = 0; i < slot_count; i++) { if (slot_defaults[i]) ast_free(slot_defaults[i]); }
            free(slot_defaults);
        }
        for (int i = 0; i < name_count; i++) free(names[i]);
        free(names);
        return NULL;
    }

    Ast* init = parse_expression(p);
    if (!init) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                     "解构声明的初始值表达式解析失败");
        for (int i = 0; i < slot_count; i++) type_free(slot_types[i]);
        free(slot_types);
        if (slot_keys) { for (int i = 0; i < slot_count; i++) free(slot_keys[i]); free(slot_keys); }
        if (slot_defaults) {
            for (int i = 0; i < slot_count; i++) { if (slot_defaults[i]) ast_free(slot_defaults[i]); }
            free(slot_defaults);
        }
        for (int i = 0; i < name_count; i++) free(names[i]);
        free(names);
        return NULL;
    }

    // const 声明必须有初始值（init 已经解析成功，所以这里总是满足）

    // 创建 AST_DESTRUCT_DECL 节点
    Ast* ast = ast_new(AST_DESTRUCT_DECL, line);
    ast->column = column;
    ast->u.destruct_decl.slot_types = slot_types;
    ast->u.destruct_decl.slot_keys = slot_keys;
    ast->u.destruct_decl.slot_defaults = slot_defaults;
    ast->u.destruct_decl.slot_count = slot_count;
    ast->u.destruct_decl.names = names;
    ast->u.destruct_decl.refs = (SymRef*)calloc(slot_count, sizeof(SymRef));
    ast->u.destruct_decl.init = init;
    ast->u.destruct_decl.is_dict = is_dict;
    ast->u.destruct_decl.is_const = is_const;

    // 检查声明语句边界
    check_var_decl_boundary(p, line);

    (void)base_type;  // base_type 不再使用（解构有自己的槽位类型）
    return ast;
}

// 「解构必须写形状」的定向提示 —— **单一实现**，`var (` 与 `const (` 两个入口共用
//   （2026-10-02 补）：用户写 `var (a, b) = ...` 多半是想照 Python 那样"一行声明多个"
//   （`x, y = 1, 2`），但 Leno 的**声明**解构**必须写形状**（`var[...]` / `var{...}` / 空的 `var[]`）
//   ⇒ `(` 在 var 路径被当成表达式开头（报「期望变量名」）、在 const 路径被当成类型开头
//   （报「期望类型 (int, float, ...)」）—— 两条都指向别处、看不出真因 ✗
//   （实测踩点：写 Leno 版批量替换脚本时；文档见 LenoDocsSrc/site/Leno入门教程.html「与 Python 对照」一节）
//   顺带点出另一条容易混的：`a, b = ...` 是**并行赋值**，只能改**已存在**的变量 ✓
static void error_destruct_shape_hint(Parser* p) {
    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                 "解构声明必须写形状：var[...](a, b) = 值（const 同理）；"
                 "数据源类型确定时可省类型写成空的 var[]（源为 any 时不行）。"
                 "若要给**已存在**的变量并行赋值，请写 `a, b = ...`（那种写法不能声明新变量）");
}

Ast* parse_var_decl_internal(Parser* p) {
    int line = p->lex.current.line;
    int decl_column = p->lex.current.column;  // 变量声明起始列号
    TypeInfo* shared_type = NULL;
    int is_const = 0;
    
    // 检查是否是 const 声明
    if (p->lex.current.type == TOK_CONST) {
        is_const = 1;
        lexer_next(&p->lex); // 消费 const
        // const 后面的标识符可能是变量名（如 const PI = 3.14）或自定义类型（如 const MyStruct x = ...）
        // 如果标识符后面紧跟 = 或 ,，说明是变量名，使用类型推断
        if (p->lex.current.type == TOK_IDENT) {
            Lexer saved_lex = p->lex;
            lexer_next(&p->lex);
            LenoTokenType peek = p->lex.current.type;
            p->lex = saved_lex;
            error_set_column(saved_lex.current.column);  // 恢复列号
            if (peek == TOK_EQ || peek == TOK_COMMA) {
                shared_type = type_new(TYPE_INFER);
            }
        }
        // const 后面直接跟 [ 或 { → 解构声明
        if (p->lex.current.type == TOK_LBRACKET || p->lex.current.type == TOK_LBRACE) {
            shared_type = type_new(TYPE_INFER);
        }
    }

    // `const (a, b) = ...`：与 `var (` 同一个误解，但这条路会先落到"解析类型"⇒ 报「期望类型」✗
    //   ⇒ 同样给定向提示（与 var 路径共用同一份文案，见 error_destruct_shape_hint）
    if (!shared_type && p->lex.current.type == TOK_LPAREN) {
        error_destruct_shape_hint(p);
        return NULL;
    }

    // 解析类型（如果尚未推断）
    if (!shared_type) {
        shared_type = parse_type(p);
        if (!shared_type) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望类型 (int, float, string, bool, Array, Dict, var)");
            return NULL;
        }
    }

    // ★ 2026-12-02（parser 造错）：`func (...) { … }` / `func (...): T { … }` —— 漏写函数名。
    //   这句会被语句层当成**函数类型的变量声明**（`func(int):int f = …`），于是紧接着
    //   `{` 被当**解构声明的形状** ⇒ 报「字典解构期望键名 / 期望变量名」一串，完全指不到真因。
    //   这里在类型解析完、看到 `{` 时直接点名：函数定义要写名字，匿名函数要先赋给变量。
    if (shared_type && shared_type->kind == TYPE_FUNCTION && p->lex.current.type == TOK_LBRACE) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
            "看起来是想定义函数，但 `func` 后面漏了函数名 —— 写成 `func 名字(参数): 返回类型 { … }`；"
            "匿名函数要先赋给变量（如 `var f = func(参数) { … }`），不能直接跟 `{`");
        type_free(shared_type);
        return NULL;
    }

    // 检测解构声明语法: var[T1, T2, ...](a, b, ...) = expr 或 var{"k": T, ...}(a, ...) = expr
    if (p->lex.current.type == TOK_LBRACKET || p->lex.current.type == TOK_LBRACE) {
        Ast* destruct = parse_destruct_decl(p, shared_type, is_const, line, decl_column);
        type_free(shared_type);
        return destruct;
    }

    // 解析第一个变量名
    if (p->lex.current.type != TOK_IDENT) {
        if (is_type_keyword(p->lex.current.type)) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                     "不能使用关键字(%.*s)作为变量名",
                     p->lex.current.len, p->lex.current.text);
        } else if (p->lex.current.type == TOK_QUESTION || p->lex.current.type == TOK_NULL_COALESCE) {
            // ★ 2026-11-08：`int?? a`（可空标记重复）此前只报「期望变量名」✗
            //   注意 `??` 在词法层是**空值合并运算符**（TOK_NULL_COALESCE），不是两个 '?' ✓
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "可空标记 '?' 只能写一次 —— 类型后面加一个 '?' 即可（如 `int? a`；"
                "`??` 是空值合并运算符，不能当类型标注用）");
        } else if (p->lex.current.type == TOK_LPAREN) {
            // `var (a, b) = ...` ⇒ 定向提示（文案与 const 路径共用，见 error_destruct_shape_hint）
            error_destruct_shape_hint(p);
        } else {
            // ★ M5b（2026-10-11，见 LenoDocsSrc/site/语言摩擦与隐式契约清单.html）：**保留字撞名**要说清 ✓
            //   实测（2026-10-11）：`Outer alias = o` 报的是普通语法错"期望变量名" ✗
            //   —— 看不出问题出在 `alias` 是**保留字**上，白烧一轮编译 ✓。
            //   判据用 lexer 反查（不是类型关键字的那批也覆盖 ✓：struct / for / const / return …）
            const char* kw = lexer_keyword_text(p->lex.current.type);
            if (kw) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                    "'%s' 是**保留字** ✗ 不能用作变量名 —— 换个名字 ✓"
                    "（保留字是语法的一部分，如 alias / struct / for / func / const / return …）",
                    kw);
            } else {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望变量名");
            }
        }
        type_free(shared_type);
        return NULL;
    }
    
    // 使用动态数组存储变量声明
    Ast** decls = NULL;
    int decl_count = 0;
    int decl_capacity = 4;
    decls = (Ast**)malloc(sizeof(Ast*) * decl_capacity);
    // F1: 部分初值检测（var a, b = 1 是 Python 多重赋值习惯——实际只给 b 赋值）
    int init_count = 0;

    do {
        // 解析变量名
        char* name = copy_string(p->lex.current.text, p->lex.current.len);
        lexer_next(&p->lex);
        
        // 复制类型
        TypeInfo* var_type = type_copy(shared_type);
        
        // 解析可选的初始值
        Ast* init = NULL;
        if (p->lex.current.type == TOK_COLON) {
            // D6: 'var x: 类型' 是 TS/Kotlin 风格标注——Leno 用前置类型或推断，
            // 拦截并给出写法指引，同时吞掉标注段避免"声明语句后"级联噪音。
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "不支持 'var 名字: 类型' 标注写法：显式类型请前置（如 'int x = 5'），"
                "或省略类型由初值推断（'var x = 5'）");
            lexer_next(&p->lex);  // 消费 ':'
            lexer_next(&p->lex);  // 消费类型名（标识符形态；Array[...]/Dict[...] 只吃首 token）
            if (match(p, TOK_EQ)) {
                init = parse_expression(p);
            }
        } else if (match(p, TOK_EQ)) {
            init = parse_expression(p);
        }
        if (init) init_count++;
        
        // const 声明必须有初始值
        if (is_const && !init) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "const 声明必须有初始值");
            type_free(var_type);
            free(name);
            for (int i = 0; i < decl_count; i++) ast_free(decls[i]);
            free(decls);
            type_free(shared_type);
            return NULL;
        }
        
        // 创建变量声明节点
        Ast* ast = ast_new(AST_VAR_DECL, line);
        ast->column = decl_column;
        ast->u.var_decl.name = name;
        ast->u.var_decl.init = init;
        ast->u.var_decl.type = var_type;
        ast->u.var_decl.is_const = is_const;
        // ★ 2026-11-15：语句层看到 `thread_local var` 时置的待定标记（见 leno_parser.h）。
        //   只抄进 AST，不改解析行为 —— 合法性（模块顶层 / 初值形态 / 不能 export）由语义阶段判。
        ast->u.var_decl.is_thread_local = p->pending_thread_local ? 1 : 0;
        
        // 添加到数组
        if (decl_count >= decl_capacity) {
            decl_capacity *= 2;
            decls = (Ast**)realloc(decls, sizeof(Ast*) * decl_capacity);
        }
        decls[decl_count++] = ast;
        
    } while (match(p, TOK_COMMA)); // 如果有逗号，继续解析下一个变量

    type_free(shared_type);

    // F1: 部分初值警告——`var a, b = 1` 是 Python 多重赋值习惯，实际只给 b 赋值、
    // a 为 null。全无初值（var a, b）与全有初值（var a = 1, b = 2）都合法不警告。
    if (decl_count > 1 && init_count > 0 && init_count < decl_count) {
        warning_add_at_fmt(WARN_PARTIAL_DECL_INIT, line, decl_column,
            "声明列表中只有部分变量带初始值（前面的变量会是 null）；"
            "Leno 不支持 'var a, b = 1, 2' 多重赋值，请逐行声明并各自赋初值");
    }

    // 检查声明语句边界（检测同一行缺少分隔符的情况）
    check_var_decl_boundary(p, line);

    // 如果只有一个变量，直接返回
    if (decl_count == 1) {
        Ast* result = decls[0];
        free(decls);
        return result;
    }
    
    // 多个变量：返回一个 block 包含所有声明
    Ast* block = ast_new(AST_BLOCK, line);
    ast_list_init(&block->u.block);
    for (int i = 0; i < decl_count; i++) {
        ast_list_add(&block->u.block, decls[i]);
    }
    free(decls);
    return block;
}

// ============================================================================
// 函数定义解析
// ============================================================================

// 解析函数体和创建函数定义 AST
Ast* parse_func_body_and_create(Parser* p, char* name, int line, int column) {
    // 解析泛型类型参数: func name[T, U](...) 或 func name[T: FaceName = int](...)
    char** type_params = NULL;
    char** type_param_constraints = NULL;
    char** type_param_defaults = NULL;
    int type_param_count = 0;
    if (p->lex.current.type == TOK_LBRACKET) {
        lexer_next(&p->lex);  // 跳过 '['
        int tp_capacity = 8;
        type_params = (char**)malloc(sizeof(char*) * tp_capacity);
        type_param_constraints = (char**)calloc(tp_capacity, sizeof(char*));
        type_param_defaults = (char**)calloc(tp_capacity, sizeof(char*));
        
        do {
            if (type_param_count >= tp_capacity) {
                tp_capacity *= 2;
                type_params = (char**)realloc(type_params, sizeof(char*) * tp_capacity);
                type_param_constraints = (char**)realloc(type_param_constraints, sizeof(char*) * tp_capacity);
                type_param_defaults = (char**)realloc(type_param_defaults, sizeof(char*) * tp_capacity);
                memset(&type_param_constraints[type_param_count], 0, sizeof(char*) * (tp_capacity - type_param_count));
                memset(&type_param_defaults[type_param_count], 0, sizeof(char*) * (tp_capacity - type_param_count));
            }
            if (p->lex.current.type != TOK_IDENT) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望类型参数名");
                break;
            }
            type_params[type_param_count] = copy_string(p->lex.current.text, p->lex.current.len);
            parser_check_dup_type_param(type_params, type_param_count, p->lex.current.line, p->lex.current.column);
            lexer_next(&p->lex);
            
            // 解析可选的约束: T: FaceName 或 T: 具体类型名（string / int / float / bool，2026-10-03 放开）
            //   为什么放开具体类型名：泛型体里把 T 用在 native 形参上时（如 `strings.to_hex(x)`），
            //   原先只能靠"需求推断"在**调用点**判；写成 `[T: string]` 后意图明确，
            //   且能在**定义处**直接判 native 形参是否与约束相容 ✓
            if (p->lex.current.type == TOK_COLON) {
                lexer_next(&p->lex); // 跳过 ':'
                if (p->lex.current.type != TOK_IDENT &&
                    p->lex.current.type != TOK_INT_TYPE &&
                    p->lex.current.type != TOK_FLOAT_TYPE &&
                    p->lex.current.type != TOK_STRING_TYPE &&
                    p->lex.current.type != TOK_BOOL_TYPE) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                                 "期望约束类型名（face 名或具体类型名，如 string / int / float / bool）");
                } else {
                    int c_line = p->lex.current.line;
                    int c_col = p->lex.current.column;
                    char* cname = copy_string(p->lex.current.text, p->lex.current.len);
                    lexer_next(&p->lex);
                    // `[T: m.Face]`：约束只接单一名字。此前会在 '.' 处报「期望 ']'」，
                    //   一串级联错看不出原因 ⇒ 定向提示改用 use。
                    if (p->lex.current.type == TOK_DOT) {
                        lexer_next(&p->lex);   // 吃掉 '.'
                        char* face2 = NULL;
                        if (p->lex.current.type == TOK_IDENT) {
                            face2 = copy_string(p->lex.current.text, p->lex.current.len);
                            lexer_next(&p->lex);
                        }
                        error_add_at_fmt(ERR_SYNTAX, c_line, c_col,
                            "泛型约束 `%s.%s` 不支持限定名 —— 请先 `use %s.%s`，再写 `[T: %s]`"
                            "（约束只接单一名字）",
                            cname, face2 ? face2 : "Face", cname, face2 ? face2 : "Face",
                            face2 ? face2 : "Face");
                        if (face2) { free(cname); cname = face2; }
                    }
                    type_param_constraints[type_param_count] = cname;
                }
            }
            // 解析可选的默认值: T = int
            if (p->lex.current.type == TOK_EQ) {
                lexer_next(&p->lex); // 跳过 '='
                if (p->lex.current.type != TOK_IDENT &&
                    p->lex.current.type != TOK_INT_TYPE &&
                    p->lex.current.type != TOK_FLOAT_TYPE &&
                    p->lex.current.type != TOK_STRING_TYPE &&
                    p->lex.current.type != TOK_BOOL_TYPE) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望默认类型名");
                } else {
                    type_param_defaults[type_param_count] = copy_string(p->lex.current.text, p->lex.current.len);
                    lexer_next(&p->lex);
                }
            }
            type_param_count++;
        } while (match(p, TOK_COMMA));
        
        consume(p, TOK_RBRACKET, "期望 ']'");
    }
    
    consume(p, TOK_LPAREN, "期望 '('");

    // 参数列表 - 新设计：每个参数有自己的完整类型
    char** params = NULL;
    TypeInfo** param_types = NULL;  // 改为 TypeInfo* 数组
    Ast** param_defaults = NULL;    // 参数默认值表达式数组
    int pcnt = 0;
    int param_capacity = 16;

    if (p->lex.current.type != TOK_RPAREN) {
        params = (char**)malloc(sizeof(char*) * param_capacity);
        param_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * param_capacity);
        param_defaults = (Ast**)malloc(sizeof(Ast*) * param_capacity);
        // 初始化为 NULL
        memset(param_defaults, 0, sizeof(Ast*) * param_capacity);
        
        do {
            // 解析参数类型
            TypeInfo* param_type = parse_type(p);
            if (!param_type) {
                // 检查是否是省略了 var 的情况（如 func test(n)）
                if (p->lex.current.type == TOK_IDENT) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, 
                        "函数参数需要使用关键字，例如：func test(var a)");
                } else {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, 
                        "期望参数类型（如 var, int, float, string, bool）");
                }
                break;
            }

            if (p->lex.current.type != TOK_IDENT) {
                // ★ M5b 同族（2026-10-14）：参数名撞**保留字**要说清 ✓
                //   实测：`func slice2(Array[int] arr, int from, int to)` 报的是**8 条**错误、
                //   首条"期望参数名"，全部指向标点 ⇒ 看不出问题出在 `to` 是保留字上 ✗
                //   （实测 2026-10-14，来源：写 LenoWordBuddy 时的一次真实卡壳 ✓）。
                //   ⚠ 顺带记一条容易误判的事实：`from` **不是**保留字（Leno 没有 from 关键字），
                //     只有 `to` 是（来自 `for x to y`）⇒ 反查函数天然只对前者放行 ✓。
                //   两分法与 `error_use_list_name_hint` / 「不能使用关键字作变量名」那两处同款
                //   （**内建类型 ≠ 保留字** ✓）：`func f(int)`（漏了名字）和 `func f(int to)`
                //   （撞了保留字）该给不同的话 ✓。
                if (is_type_keyword(p->lex.current.type)) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                        "'%.*s' 是**内建类型**（Leno 自带）✗ 不能用作参数名 —— "
                        "若你本来想写「类型 名字」，这里是**漏了名字**（写成 `func f(int n)` ✓）；"
                        "若确实想用它当名字，换个名字 ✓",
                        p->lex.current.len, p->lex.current.text);
                } else {
                    const char* kw = lexer_keyword_text(p->lex.current.type);
                    if (kw) {
                        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                            "'%s' 是**保留字** ✗ 不能用作参数名 —— 换个名字 ✓"
                            "（保留字是语法的一部分，如 to / for / func / var / const / return …）", kw);
                    } else {
                        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望参数名");
                    }
                }
                type_free(param_type);
                break;
            }
            
            // 扩容检查
            if (pcnt >= param_capacity) {
                param_capacity *= 2;
                params = (char**)realloc(params, sizeof(char*) * param_capacity);
                param_types = (TypeInfo**)realloc(param_types, sizeof(TypeInfo*) * param_capacity);
                param_defaults = (Ast**)realloc(param_defaults, sizeof(Ast*) * param_capacity);
                // 新分配的空间初始化为 NULL
                memset(&param_defaults[pcnt], 0, sizeof(Ast*) * (param_capacity - pcnt));
            }
            
            params[pcnt] = copy_string(p->lex.current.text, p->lex.current.len);
            param_types[pcnt] = param_type;
            
            lexer_next(&p->lex);
            
            // 解析可选的默认值: 类型 名 = 默认值
            if (match(p, TOK_EQ)) {
                // ★ 2026-11-07：默认值缺失（`func f(int a = )`）此前报「期望表达式」+「期望 ')'」✗
                //   这里定向报一次，按"没有默认值"处理，让后面的 ')' 正常收尾（只留这一条 ✓）
                if (p->lex.current.type == TOK_COMMA || p->lex.current.type == TOK_RPAREN) {
                    if (params && params[pcnt]) {
                        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                            "参数 '%s' 的默认值不能为空 —— '=' 后面必须写表达式（如 int a = 0）",
                            params[pcnt]);
                    }
                    param_defaults[pcnt] = NULL;
                } else {
                    // 解析默认值表达式
                    param_defaults[pcnt] = parse_expression(p);
                }
            } else {
                param_defaults[pcnt] = NULL;
            }
            
            pcnt++;
        } while (match(p, TOK_COMMA));
    }

    consume(p, TOK_RPAREN, "期望 ')'");
    
    // 支持可选的返回类型注解: func test(): Array[int] { }
    // 或多返回值类型: func test(): [int, string] { }
    TypeInfo* return_type = type_new(TYPE_INFER);  // 默认为推断类型

    // ★ 2026-11-07：`func f() -> int { … }`（Rust/Swift 风格）此前 parse_block_internal
    //   撞上 '-' ⇒ 连刷「期望 '{'」「期望表达式」「字典解构…」等 5 条级联 ✗。
    //   这里定向报一次错，再**按返回类型注解照常解析**（只提示不改语义，后面函数体仍能走完）。
    int arrow_return = 0;
    if (p->lex.current.type == TOK_MINUS) {
        Lexer saved = p->lex;
        lexer_next(&p->lex);
        arrow_return = (p->lex.current.type == TOK_GT);
        p->lex = saved;
        error_set_column(saved.current.column);
    }
    if (arrow_return) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
            "Leno 的返回类型写在 ':' 后面，不是 '->' —— 改成 `func 名字(参数): 返回类型 { … }` ✓");
    }

    if (p->lex.current.type == TOK_COLON || arrow_return) {
        if (arrow_return) {
            lexer_next(&p->lex);   // 吃掉 '-'
            lexer_next(&p->lex);   // 吃掉 '>'
        } else {
            lexer_next(&p->lex);   // 吃掉 ':'
        }
        
        // 检测多返回值类型: [T1, T2, ...] 或 {"k": T1, ...}
        if (p->lex.current.type == TOK_LBRACKET || p->lex.current.type == TOK_LBRACE) {
            TypeInfo* multi_ret = parse_multi_return_type(p);
            if (multi_ret) {
                type_free(return_type);
                return_type = multi_ret;
            } else {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望返回类型");
            }
        } else if (p->lex.current.type == TOK_LPAREN) {
            // ★ 2026-11-08：`func f(): (int, int)`（圆括号元组 / Python 习惯）——
            //   此前直接落到 parse_block_internal，连刷「期望返回类型」「期望 '{'」「期望表达式」
            //   「期望 ')'」… 6 条，且块还没闭合 ✗。这里定向报一次，再按元组里的类型列表**吃完**
            //   让后面的函数体能正常解析（只留这一条真因 ✓）。
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "多返回值的返回类型要写成**方括号** `[T1, T2, …]`，不是圆括号元组 `(T1, T2)` —— "
                "改成 `func 名字(参数): [T1, T2] { … }` ✓");
            lexer_next(&p->lex);                       // 吃掉 '('
            while (p->lex.current.type != TOK_RPAREN && p->lex.current.type != TOK_EOF) {
                TypeInfo* elem = parse_type(p);
                if (elem) type_free(elem);
                if (!match(p, TOK_COMMA)) break;
            }
            match(p, TOK_RPAREN);                      // 吃掉 ')'
        } else {
            // 解析普通返回类型
            TypeInfo* parsed_return = parse_type(p);
            if (parsed_return) {
                type_free(return_type);
                return_type = parsed_return;
                // void 返回类型转换为 TYPE_NULL
                if (return_type->kind == TYPE_STRUCT && return_type->struct_name &&
                    strcmp(return_type->struct_name, "void") == 0) {
                    type_free(return_type);
                    return_type = type_new(TYPE_NULL);  // TYPE_NULL 表示 void 返回
                }
                // ★ 2026-11-08：`func f(): int, string`（逗号分隔多返回值，Go/Python 习惯）——
                //   此前 parse_block_internal 撞上 ',' 同样连刷「期望 '{'」「期望表达式」…
                //   ⇒ 定向报一次，再把后面的类型逐个吃掉，函数体照常解析 ✓。
                if (p->lex.current.type == TOK_COMMA) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                        "多返回值的返回类型要写成**方括号** `[T1, T2, …]`，不能逗号分隔 —— "
                        "改成 `func 名字(参数): [T1, T2] { … }` ✓");
                    while (p->lex.current.type == TOK_COMMA) {
                        lexer_next(&p->lex);           // 吃掉 ','
                        TypeInfo* extra = parse_type(p);
                        if (!extra) break;
                        type_free(extra);
                    }
                }
            } else {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望返回类型");
            }
        }
    }

    Ast* body = parse_block_internal(p);

    Ast* ast = ast_new(AST_FUNC_DEF, line);
    ast->column = column;
    ast->u.func.name = name;
    ast->u.func.params = params;
    ast->u.func.param_types = param_types;
    ast->u.func.param_defaults = param_defaults;
    ast->u.func.pcnt = pcnt;
    ast->u.func.return_type = return_type;
    ast->u.func.body = body;
    ast->u.func.type_params = type_params;
    ast->u.func.type_param_constraints = type_param_constraints;
    ast->u.func.type_param_defaults = type_param_defaults;
    ast->u.func.type_param_count = type_param_count;
    
    // 统计有默认值的参数数量
    ast->u.func.default_count = 0;
    for (int i = 0; i < pcnt; i++) {
        if (param_defaults && param_defaults[i] != NULL) {
            ast->u.func.default_count++;
        }
    }

    // ★ 2026-10-03 产生端根治：把签名里与本函数类型参数同名的注解统一转成 TYPE_GENERIC_PARAM
    //   （连带约束一起写 ✓）。此前只有 alias 一处转换 ✗ ⇒ 漏补的地方会留下"TYPE_STRUCT + \"T\""
    //   占位表示，下游二十多处判据只能各自"两种表示都认" ✗。见 convert_to_generic_params 的说明 ✓
    if (type_param_count > 0 && type_params) {
        for (int i = 0; i < pcnt; i++) {
            convert_to_generic_params(param_types[i], type_params, type_param_constraints, type_param_count);
        }
        convert_to_generic_params(return_type, type_params, type_param_constraints, type_param_count);
    }

    return ast;
}

// 解析普通函数定义（带 func 关键字）
Ast* parse_func_stmt(Parser* p) {
    int line = p->lex.current.line;
    int func_column = p->lex.current.column;
    int is_async = 0;
    
    // 检查是否是 async 函数
    if (p->lex.current.type == TOK_ASYNC) {
        is_async = 1;
        lexer_next(&p->lex); // async
        
        // async 后面必须是 func
        if (p->lex.current.type != TOK_FUNC) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "async 后面必须是 func 关键字");
            return NULL;
        }
    }
    
    lexer_next(&p->lex); // func

    if (p->lex.current.type != TOK_IDENT) {
        // ★ 2026-11-12：`union` 现在是保留字（C 布局联合体）⇒ 点明"换个名字"，
        //   别留一句"期望函数名"让人以为是语法写错了（实测 examples 里就有 `func union`）。
        if (p->lex.current.type == TOK_UNION) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "`union` 现在是**保留字**（C 布局联合体）⇒ 函数名请换一个（如 setUnion）");
        } else if (p->lex.current.type == TOK_LPAREN) {
            // ★ 2026-12-02：`async func (...) { … }` 漏了函数名（与普通 func 同一提示）
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "看起来是想定义函数，但 `func` 后面漏了函数名 —— 写成 `func 名字(参数): 返回类型 { … }`；"
                "匿名函数要先赋给变量（如 `var f = func(参数) { … }`），不能直接跟 `{`");
        } else {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望函数名");
        }
        return NULL;
    }

    char* name = copy_string(p->lex.current.text, p->lex.current.len);
    
    // 检查是否是入口函数（如 main），入口函数不需要 func 关键字
    if (strcmp(name, "main") == 0) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "入口函数 main 不需要 func 关键字，直接使用 main() { ... }");
        free(name);
        return NULL;
    }
    
    // main 函数不能是 async
    if (is_async && strcmp(name, "main") == 0) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "main 函数不能是 async 函数，请在 main 中启动协程并调用 async.run()");
        free(name);
        return NULL;
    }
    
    lexer_next(&p->lex);

    Ast* ast = parse_func_body_and_create(p, name, line, func_column);
    if (ast) {
        ast->u.func.is_async = is_async;
    }
    return ast;
}

// ============================================================================
// 入口函数检测和解析（main() {} 这种省略 func 关键字的函数）
// ============================================================================

// 检查是否是入口函数定义（如 main() { }，没有 func 关键字）
// 模式：main ( ) {
// 只有 main 函数可以省略 func 关键字
int is_entry_function_def(Parser* p) {
    // 当前必须是标识符 "main"
    if (p->lex.current.type != TOK_IDENT) return 0;
    
    // 检查是否是 main 函数名
    if (strncmp(p->lex.current.text, "main", p->lex.current.len) != 0 ||
        p->lex.current.len != 4) {
        return 0;
    }

    // 保存当前状态，用于预读
    Lexer saved_lex = p->lex;

    // 预读：跳过标识符
    lexer_next(&p->lex);

    // 检查下一个 token 是否是 '('
    if (p->lex.current.type != TOK_LPAREN) {
        // 恢复状态
        p->lex = saved_lex;
            error_set_column(saved_lex.current.column);  // 恢复列号
        return 0;
    }

    // 预读：跳过 '('
    lexer_next(&p->lex);

    // ★ 2026-11-07：`main(参数) { … }` 也是入口函数定义（带参数）——此前这里见到非 ')'
    //   就直接返回 0 ⇒ 落到表达式语句 ⇒ 报「期望表达式」+「期望 ')'」两条，看不出真因 ✗。
    //   现在扫到匹配的 ')'，只要后面是 '{' / ':' / '->' 就认作入口函数；
    //   参数本身由语义层报"main 不能有参数"。
    int depth = 1;
    while (p->lex.current.type != TOK_EOF && depth > 0) {
        if (p->lex.current.type == TOK_LPAREN) depth++;
        else if (p->lex.current.type == TOK_RPAREN) depth--;
        if (depth > 0) lexer_next(&p->lex);
    }
    if (depth != 0) {
        // 括号没闭合 ⇒ 不是入口函数定义
        p->lex = saved_lex;
        error_set_column(saved_lex.current.column);
        return 0;
    }

    // 预读：跳过 ')'
    lexer_next(&p->lex);

    // 检查是否是 '{'，或可选的返回类型注解 `main(): int { … }`
    // ★ 2026-11-06：此前只认 `main() {` ⇒ `main(): int` 落到"表达式语句"解析，
    //   报的是**误导性的「期望表达式」**✗（语义层其实明确支持 main 返回 int 当退出码 ✓）。
    //   `main()` 后面出现 ':' 只可能是入口函数的返回类型（变量调用后跟 ':' 不合法）⇒ 直接认。
    int result = (p->lex.current.type == TOK_LBRACE ||
                  p->lex.current.type == TOK_COLON);

    // ★ 2026-11-07：`main() -> int { … }` 也认作入口函数（`->` 由解析层定向报错并纠正）
    if (!result && p->lex.current.type == TOK_MINUS) {
        Lexer tmp = p->lex;
        lexer_next(&p->lex);
        result = (p->lex.current.type == TOK_GT);
        p->lex = tmp;
        error_set_column(tmp.current.column);
    }

    // 恢复状态
    p->lex = saved_lex;
            error_set_column(saved_lex.current.column);  // 恢复列号
    return result;
}

// 解析入口函数定义（如 main() { }）
Ast* parse_entry_func_stmt(Parser* p) {
    int line = p->lex.current.line;
    int entry_column = p->lex.current.column;

    // 获取函数名
    char* name = copy_string(p->lex.current.text, p->lex.current.len);
    lexer_next(&p->lex); // 消费标识符

    return parse_func_body_and_create(p, name, line, entry_column);
}

// ============================================================================
// 匿名函数解析（用于表达式中的 func() {}）
// ============================================================================

Ast* parse_anonymous_func(Parser* p) {
    int line = p->lex.current.line;
    int anon_column = p->lex.current.column;
    
    // 消费 func 关键字
    lexer_next(&p->lex);
    
    // 匿名函数使用空字符串作为名称（或生成唯一名称）
    char* name = copy_string("<anonymous>", 11);
    
    return parse_func_body_and_create(p, name, line, anon_column);
}

// ============================================================================
// 表达式语句解析
// ============================================================================

// 前向声明
Ast* parse_expression(Parser* p);

// 辅助函数：检查 AST 节点是否是合法的赋值目标
static int is_valid_assign_target(Ast* ast) {
    return ast && (ast->kind == AST_VAR || ast->kind == AST_INDEX);
}

// 辅助函数：释放赋值目标列表
static void free_assign_targets(Ast** targets, int count) {
    for (int i = 0; i < count; i++) {
        ast_free(targets[i]);
    }
    free(targets);
}

// ★ 2026-11-03：关于"每个表达式语句解析两遍" —— 想优化前先看这段
//
// `parse_expression_stmt` 为了支持并行赋值（`a, b = c, d`），会先**完整解析一遍**猜
// "这是不是赋值语句"，判不出来就回滚重解析 ⇒ 每条以标识符开头的表达式语句都解析两遍。
//
// 我试过加"轻量词法前瞻"（扫到同层 `=` 才做探测）省掉这一遍，**实测收益不达预期**：
//   · sdl_window.leno：parse 54ms / semantic 940ms / codegen 543ms ⇒ parse 只占 3.5%
//   · examples 全量 812 个 --check：17.5s → 17.7s（噪声范围内）
// 而且前瞻在**词法器副本**上推进时，lexer_next 会顺手更新全局错误列号 ⇒ 必须额外
// 保存/还原列号，否则报错列会漂（实测 `xyz = 10` 从第 5 列漂到第 9 列）。
//
// ⇒ 结论：**不值得做**。真正的瓶颈在语义分析（60%+），要提速该去那里找。
//   （"每个语法错报两次"是另一个问题，已由 error_truncate_to 单独修掉，与性能无关。）

Ast* parse_expression_stmt(Parser* p) {
    int line = p->lex.current.line;
    int stmt_column = p->lex.current.column;
    
    // 检查是否是并行赋值：a, b = c, d 或 arr[0], arr[4] = x, y
    Ast** left_targets = NULL;
    int left_count = 0;
    int left_capacity = 8;
    
    // 保存当前位置，以便失败时恢复
    Lexer save_lex = p->lex;
    // ★ 2026-11-03：记下错误数快照。下面的"是不是赋值语句"是**探测式解析**（完整解析一遍、
    //   判不出来就回滚重解析）⇒ 探测期间报的语法错若不丢掉，正式解析会再报一遍，
    //   用户看到的就是"(重复 2 次)"（实测：`take($"{n:y}")` 一条错报两次）。
    int err_mark = error_count();
    
    // 尝试解析第一个赋值目标（变量或索引表达式）
    //   注：曾试过加"轻量前瞻"跳过不可能带赋值的语句，实测收益 <2% 已回退，
    //   原因见本函数上方那段说明。
    if (p->lex.current.type == TOK_IDENT) {
        // 调用 parse_call_expression 来解析完整的表达式（可能是索引如 arr[0]）
        // 使用 parse_call_expression 而不是 parse_expression，避免把 '=' 当作运算符
        Ast* first_target = parse_call_expression(p);
        
        // 检查是否是合法的赋值目标
        if (!is_valid_assign_target(first_target)) {
            // 不是合法的赋值目标，回退并作为普通表达式解析
            if (first_target) ast_free(first_target);
            p->lex = save_lex;
            error_set_column(save_lex.current.column);  // 恢复列号
            goto normal_parse;
        }
        
        left_targets = (Ast**)malloc(sizeof(Ast*) * left_capacity);
        left_targets[left_count++] = first_target;
        
        // 检查是否有更多赋值目标（逗号分隔）
        while (p->lex.current.type == TOK_COMMA) {
            lexer_next(&p->lex); // 消费 ','
            
            if (p->lex.current.type != TOK_IDENT) {
                // 不是标识符开头，回退
                free_assign_targets(left_targets, left_count);
                p->lex = save_lex;
                error_set_column(save_lex.current.column);  // 恢复列号
                goto normal_parse;
            }
            
            // 解析下一个赋值目标
            Ast* next_target = parse_call_expression(p);
            
            if (!is_valid_assign_target(next_target)) {
                // 不是合法的赋值目标，回退
                free_assign_targets(left_targets, left_count);
                if (next_target) ast_free(next_target);
                p->lex = save_lex;
                error_set_column(save_lex.current.column);  // 恢复列号
                goto normal_parse;
            }
            
            if (left_count >= left_capacity) {
                left_capacity *= 2;
                left_targets = (Ast**)realloc(left_targets, sizeof(Ast*) * left_capacity);
            }
            
            left_targets[left_count++] = next_target;
        }
        
        // 检查是否是赋值操作
        if (p->lex.current.type == TOK_EQ || p->lex.current.type == TOK_PLUSEQ ||
            p->lex.current.type == TOK_MINUSEQ || p->lex.current.type == TOK_STAREQ ||
            p->lex.current.type == TOK_SLASHEQ || p->lex.current.type == TOK_MODEQ ||
            p->lex.current.type == TOK_BITANDEQ || p->lex.current.type == TOK_BITOREQ ||
            p->lex.current.type == TOK_BITXOREQ || p->lex.current.type == TOK_SHLEQ ||
            p->lex.current.type == TOK_SHREQ || p->lex.current.type == TOK_USHREQ ||
            p->lex.current.type == TOK_COALESCE_ASSIGN) {
            
            // 是赋值语句
            LenoTokenType op = p->lex.current.type;
            
            // 处理复合赋值运算符 (+= -= *= /= %= &= |= ^= <<= >>= >>>=)
            if (op == TOK_PLUSEQ || op == TOK_MINUSEQ || op == TOK_STAREQ || op == TOK_SLASHEQ ||
                op == TOK_MODEQ || op == TOK_BITANDEQ || op == TOK_BITOREQ || op == TOK_BITXOREQ ||
                op == TOK_SHLEQ || op == TOK_SHREQ || op == TOK_USHREQ ||
                op == TOK_COALESCE_ASSIGN) {
                
                // 复合赋值只支持单个变量
                if (left_count != 1) {
                    error_add_at_fmt(ERR_SYNTAX, line, p->lex.current.column, "复合赋值只支持单个变量");
                    // 错误返回：已解析的目标列表必须释放，否则整组目标 AST 泄漏
                    free_assign_targets(left_targets, left_count);
                    return NULL;
                }
                
                // 目标支持索引：`arr[i] += v`
                if (left_targets[0]->kind != AST_VAR) {
                    Ast* tgt = left_targets[0];
                    if (tgt->kind != AST_INDEX) {
                        error_add_at_fmt(ERR_SYNTAX, tgt->line, tgt->column,
                            "复合赋值的目标只能是变量或索引（如 a += 1 / arr[i] += 1）");
                        free_assign_targets(left_targets, left_count);
                        return NULL;
                    }
                    lexer_next(&p->lex);
                    Ast* rhs = parse_expression(p);
                    Ast* o = tgt->u.index.obj;
                    Ast* ix = tgt->u.index.index;
                    tgt->kind = AST_INDEX_ASSIGN;
                    tgt->u.index_assign.obj = o;
                    tgt->u.index_assign.index = ix;
                    tgt->u.index_assign.value = rhs;
                    tgt->u.index_assign.field_index = -1;
                    tgt->u.index_assign.op = op;
                    free(left_targets);
                    Ast* es2 = ast_new(AST_EXPR_STMT, line);
                    es2->column = stmt_column;
                    es2->u.expr_stmt.expr = tgt;
                    return es2;
                }

                
                lexer_next(&p->lex); // 消费复合赋值运算符
                
                // 解析右侧表达式
                Ast* value = parse_expression(p);
                
                // 创建复合赋值节点
                Ast* ast = ast_new(AST_COMPOUND_ASSIGN, line);
                ast->column = left_targets[0]->column;
                ast->u.compound_assign.name = strdup(left_targets[0]->u.var.name);
                ast->u.compound_assign.value = value;
                ast->u.compound_assign.op = op;
                // ref 信息在语义分析时填充
                
                // 释放临时变量节点
                free(left_targets[0]->u.var.name);
                free(left_targets[0]);
                free(left_targets);
                
                // 包装成表达式语句
                Ast* expr_stmt = ast_new(AST_EXPR_STMT, line);
                expr_stmt->column = stmt_column;
                expr_stmt->u.expr_stmt.expr = ast;
                return expr_stmt;
            }
            
            // 普通赋值 (=)
            lexer_next(&p->lex); // 消费 '='
            
            // 收集右侧表达式
            // ★ 2026-10-30：容量按左侧个数开局，但右侧可以更多（属于语义错误，
            //   要由 visit_var 报"个数不一致"）⇒ 超出时必须扩容而不是越界写。
            //   ASAN 实测：`a, b = 1, 2, 3` 会在第 3 个右值处 heap-buffer-overflow。
            int right_cap = left_count > 0 ? left_count : 1;
            Ast** right_exprs = (Ast**)malloc(sizeof(Ast*) * right_cap);
            int right_count = 0;
            
            // 解析第一个右侧表达式
            Ast* first_expr = parse_expression(p);
            if (first_expr) {
                if (right_count >= right_cap) {
                    right_cap *= 2;
                    right_exprs = (Ast**)realloc(right_exprs, sizeof(Ast*) * right_cap);
                }
                right_exprs[right_count++] = first_expr;
            }
            
            // 解析更多右侧表达式
            while (p->lex.current.type == TOK_COMMA) {
                lexer_next(&p->lex); // 消费 ','
                Ast* next_expr = parse_expression(p);
                if (next_expr) {
                    if (right_count >= right_cap) {
                        right_cap *= 2;
                        right_exprs = (Ast**)realloc(right_exprs, sizeof(Ast*) * right_cap);
                    }
                    right_exprs[right_count++] = next_expr;
                }
            }
            
            // 创建赋值节点
            Ast* assign_ast = ast_new(AST_ASSIGN, line);
            assign_ast->column = left_targets[0]->column;  // 用左侧变量名的列号
            assign_ast->u.assign.names = (char**)malloc(sizeof(char*) * left_count);
            assign_ast->u.assign.name_count = left_count;
            assign_ast->u.assign.targets = left_targets;
            assign_ast->u.assign.refs = (SymRef*)calloc(left_count, sizeof(SymRef));
            
            for (int i = 0; i < left_count; i++) {
                if (left_targets[i]->kind == AST_VAR) {
                    assign_ast->u.assign.names[i] = strdup(left_targets[i]->u.var.name);
                } else {
                    // 索引表达式没有变量名，设为 NULL
                    assign_ast->u.assign.names[i] = NULL;
                }
            }
            
            // 处理右侧表达式
            if (right_count == 1) {
                assign_ast->u.assign.value = right_exprs[0];
                free(right_exprs);
            } else {
                // 多个右侧表达式，包装成数组
                Ast* arr = ast_new(AST_ARRAY, line);
                arr->u.array.items = right_exprs;
                arr->u.array.count = right_count;
                arr->u.array.capacity = right_count;
                assign_ast->u.assign.value = arr;
            }
            
            // 包装成表达式语句
            Ast* ast = ast_new(AST_EXPR_STMT, line);
            ast->column = stmt_column;
            ast->u.expr_stmt.expr = assign_ast;
            return ast;
        }
        
        // 不是赋值，回退并作为普通表达式解析
        free_assign_targets(left_targets, left_count);
        p->lex = save_lex;
        error_set_column(save_lex.current.column);  // 恢复列号
    }
    
normal_parse:
    // ★ 2026-11-03：走到这里说明"赋值探测"失败并回滚了（或压根没探测）。
    //   把探测期间产生的诊断截断掉 —— 正式解析会把同样的错重新报一遍，
    //   否则用户看到的是"(重复 2 次)"（一条错算两次）。
    //   ⚠ 没探测过时 err_mark 就是当前条数 ⇒ 这里是 no-op，不会误删。
    error_truncate_to(err_mark);

    // 普通表达式解析
    Ast* expr = parse_expression(p);
    
    // 如果表达式解析失败，消费当前 token 避免无限循环
    // ★ 2026-11-06：**只在"词法位置没有前进"时才吞** —— 否则会吞掉块结束的 '}'，
    //   级联出一条完全错误的「块没有闭合」（实测：`f() = 2` 已经消费了整个赋值，
    //   当前 token 是 '}'，旧代码无条件 lexer_next ⇒ '}' 被吃掉 ⇒ main 块吃到 EOF ✗）。
    //   用 save_lex（语句起点）比较位置：没前进 + 当前不是 '}'/'EOF' ⇒ 才吞一个。
    if (expr == NULL) {
        int advanced = (p->lex.current.type != save_lex.current.type ||
                        p->lex.current.line != save_lex.current.line ||
                        p->lex.current.column != save_lex.current.column);
        if (!advanced && p->lex.current.type != TOK_EOF &&
            p->lex.current.type != TOK_RBRACE) {
            lexer_next(&p->lex);
        }
        return NULL;
    }
    
    Ast* ast = ast_new(AST_EXPR_STMT, line);
    ast->column = stmt_column;
    ast->u.expr_stmt.expr = expr;
    return ast;
}

// ============================================================================
// struct 定义解析
// ============================================================================

Ast* parse_struct_stmt(Parser* p) {
    int line = p->lex.current.line;
    lexer_next(&p->lex); // 消费 'struct'

    // 期望 struct 名称
    if (p->lex.current.type != TOK_IDENT) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望 struct 名称");
        return NULL;
    }

    char* struct_name = copy_string(p->lex.current.text, p->lex.current.len);
    lexer_next(&p->lex);

    // 解析可选的泛型类型参数: struct Name[T, U] { ... } 或 struct Name[T: FaceName = int]
    char** type_params = NULL;
    char** type_param_constraints = NULL;
    char** type_param_defaults = NULL;
    int type_param_count = 0;
    if (p->lex.current.type == TOK_LBRACKET) {
        lexer_next(&p->lex);  // 跳过 '['
        int tp_capacity = 8;
        type_params = (char**)malloc(sizeof(char*) * tp_capacity);
        type_param_constraints = (char**)calloc(tp_capacity, sizeof(char*));
        type_param_defaults = (char**)calloc(tp_capacity, sizeof(char*));

        do {
            if (type_param_count >= tp_capacity) {
                tp_capacity *= 2;
                type_params = (char**)realloc(type_params, sizeof(char*) * tp_capacity);
                type_param_constraints = (char**)realloc(type_param_constraints, sizeof(char*) * tp_capacity);
                type_param_defaults = (char**)realloc(type_param_defaults, sizeof(char*) * tp_capacity);
                memset(&type_param_constraints[type_param_count], 0, sizeof(char*) * (tp_capacity - type_param_count));
                memset(&type_param_defaults[type_param_count], 0, sizeof(char*) * (tp_capacity - type_param_count));
            }
            if (p->lex.current.type != TOK_IDENT) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望类型参数名");
                break;
            }
            type_params[type_param_count] = copy_string(p->lex.current.text, p->lex.current.len);
            parser_check_dup_type_param(type_params, type_param_count, p->lex.current.line, p->lex.current.column);
            lexer_next(&p->lex);
            
            // 解析可选的约束: T: FaceName 或 T: 具体类型名（string / int / float / bool，2026-10-03 放开）
            //   （与函数类型参数同一口径 ✓：泛型 struct 的 T 用在 native 形参上时也能写清约束）
            if (p->lex.current.type == TOK_COLON) {
                lexer_next(&p->lex);
                if (p->lex.current.type != TOK_IDENT &&
                    p->lex.current.type != TOK_INT_TYPE &&
                    p->lex.current.type != TOK_FLOAT_TYPE &&
                    p->lex.current.type != TOK_STRING_TYPE &&
                    p->lex.current.type != TOK_BOOL_TYPE) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                                 "期望约束类型名（face 名或具体类型名，如 string / int / float / bool）");
                } else {
                    int c_line = p->lex.current.line;
                    int c_col = p->lex.current.column;
                    char* cname = copy_string(p->lex.current.text, p->lex.current.len);
                    lexer_next(&p->lex);
                    // `[T: m.Face]`：约束只接单一名字。此前会在 '.' 处报「期望 ']'」，
                    //   一串级联错看不出原因 ⇒ 定向提示改用 use。
                    if (p->lex.current.type == TOK_DOT) {
                        lexer_next(&p->lex);   // 吃掉 '.'
                        char* face2 = NULL;
                        if (p->lex.current.type == TOK_IDENT) {
                            face2 = copy_string(p->lex.current.text, p->lex.current.len);
                            lexer_next(&p->lex);
                        }
                        error_add_at_fmt(ERR_SYNTAX, c_line, c_col,
                            "泛型约束 `%s.%s` 不支持限定名 —— 请先 `use %s.%s`，再写 `[T: %s]`"
                            "（约束只接单一名字）",
                            cname, face2 ? face2 : "Face", cname, face2 ? face2 : "Face",
                            face2 ? face2 : "Face");
                        if (face2) { free(cname); cname = face2; }
                    }
                    type_param_constraints[type_param_count] = cname;
                }
            }
            // 解析可选的默认值: T = int
            if (p->lex.current.type == TOK_EQ) {
                lexer_next(&p->lex);
                if (p->lex.current.type != TOK_IDENT &&
                    p->lex.current.type != TOK_INT_TYPE &&
                    p->lex.current.type != TOK_FLOAT_TYPE &&
                    p->lex.current.type != TOK_STRING_TYPE &&
                    p->lex.current.type != TOK_BOOL_TYPE) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望默认类型名");
                } else {
                    type_param_defaults[type_param_count] = copy_string(p->lex.current.text, p->lex.current.len);
                    lexer_next(&p->lex);
                }
            }
            type_param_count++;
        } while (match(p, TOK_COMMA));

        consume(p, TOK_RBRACKET, "期望 ']' 结束泛型参数列表");
    }

    // 解析可选的 impl 声明: struct Name impl Face1, Face2[Type] { ... }
    char** impl_names = NULL;
    TypeInfo*** impl_type_args = NULL;
    int* impl_type_arg_counts = NULL;
    int impl_count = 0;
    int impl_capacity = 4;

    if (p->lex.current.type == TOK_IMPL) {
        lexer_next(&p->lex); // 消费 'impl'
        impl_names = (char**)malloc(sizeof(char*) * impl_capacity);
        impl_type_args = (TypeInfo***)malloc(sizeof(TypeInfo**) * impl_capacity);
        impl_type_arg_counts = (int*)malloc(sizeof(int) * impl_capacity);

        while (1) {
            if (p->lex.current.type != TOK_IDENT) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望 face 名称");
                break;
            }
            int impl_name_line = p->lex.current.line;
            int impl_name_col = p->lex.current.column;
            char* iface_name = copy_string(p->lex.current.text, p->lex.current.len);
            lexer_next(&p->lex);
            // 跨模块写 `impl m.Animal`：impl 只接单一 face 名。此前会在 '.' 处一路报
            //   「期望 '{' 开始 struct 定义」，看不出该怎么改 ⇒ 定向提示改用 use。
            if (p->lex.current.type == TOK_DOT) {
                char* mod_alias = iface_name;   // 例如 'm'
                lexer_next(&p->lex);            // 吃掉 '.'
                char* face2 = NULL;
                if (p->lex.current.type == TOK_IDENT) {
                    face2 = copy_string(p->lex.current.text, p->lex.current.len);
                    lexer_next(&p->lex);
                }
                error_add_at_fmt(ERR_SYNTAX, impl_name_line, impl_name_col,
                    "`impl %s.%s` 不支持限定名 —— 请先 `use %s.%s`，再写 `impl %s`"
                    "（impl 后面只接单一 face 名）",
                    mod_alias, face2 ? face2 : "Face", mod_alias, face2 ? face2 : "Face",
                    face2 ? face2 : "Face");
                if (face2) { free(mod_alias); iface_name = face2; }
            }

            // 解析可选的泛型参数: impl Comparable[int]
            TypeInfo** type_args = NULL;
            int type_arg_count = 0;
            if (p->lex.current.type == TOK_LBRACKET) {
                int type_arg_capacity = 4;
                type_args = (TypeInfo**)malloc(sizeof(TypeInfo*) * type_arg_capacity);
                lexer_next(&p->lex); // 消费 '['
                do {
                    TypeInfo* arg_type = parse_type(p);
                    if (arg_type) {
                        if (type_arg_count >= type_arg_capacity) {
                            type_arg_capacity *= 2;
                            type_args = (TypeInfo**)realloc(type_args, sizeof(TypeInfo*) * type_arg_capacity);
                        }
                        type_args[type_arg_count++] = arg_type;
                    }
                } while (match(p, TOK_COMMA));
                consume(p, TOK_RBRACKET, "期望 ']' 结束泛型参数列表");
            }

            if (impl_count >= impl_capacity) {
                impl_capacity *= 2;
                impl_names = (char**)realloc(impl_names, sizeof(char*) * impl_capacity);
                impl_type_args = (TypeInfo***)realloc(impl_type_args, sizeof(TypeInfo**) * impl_capacity);
                impl_type_arg_counts = (int*)realloc(impl_type_arg_counts, sizeof(int) * impl_capacity);
            }
            impl_names[impl_count] = iface_name;
            impl_type_args[impl_count] = type_args;
            impl_type_arg_counts[impl_count] = type_arg_count;
            impl_count++;

            if (p->lex.current.type == TOK_COMMA) {
                lexer_next(&p->lex);
            } else {
                break;
            }
        }
    }

    // ★ 2026-12-02（parser 造错）：跨语言「继承」写法 —— Leno 的 struct 没有继承。
    //   此前 `struct B extends A { … }` / `struct B : A { … }` 只报
    //   「期望 '{' 开始 struct 定义」（落点在 `extends` / `:` 上），看不出该怎么改。
    //   这里点名"没有继承"，并跳过基类列表（标识符 / 逗号 / 点），保持能继续解析 `{`。
    {
        int is_inherit = 0;
        if (p->lex.current.type == TOK_COLON) {
            is_inherit = 1;
        } else if (p->lex.current.type == TOK_IDENT && p->lex.current.text) {
            int len = p->lex.current.len;
            if ((len == 7 && memcmp(p->lex.current.text, "extends", 7) == 0) ||
                (len == 8 && memcmp(p->lex.current.text, "inherits", 8) == 0) ||
                (len == 10 && memcmp(p->lex.current.text, "implements", 10) == 0)) {
                is_inherit = 1;
            }
        }
        if (is_inherit) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "Leno 的 struct **没有继承**，也没有 `implements` 关键字 —— 不支持 "
                "`struct B extends A` / `struct B : A` / `struct B implements F`："
                "把公共字段/方法放进被组合的 struct（如 `A a`），"
                "或抽成 face 再写 `struct B impl F { … }`");
            lexer_next(&p->lex);   // 吃掉 ':' / extends / inherits / implements
            // 错误恢复：吃掉基类列表（A / A, B / m.A / Base[int]），直到 '{'
            int depth = 0;
            while (p->lex.current.type != TOK_EOF) {
                if (p->lex.current.type == TOK_LBRACKET) depth++;
                else if (p->lex.current.type == TOK_RBRACKET && depth > 0) depth--;
                else if (p->lex.current.type == TOK_LBRACE && depth == 0) break;
                else if (p->lex.current.type == TOK_SEMI && depth == 0) break;
                else if (depth == 0 && p->lex.current.type != TOK_IDENT &&
                         p->lex.current.type != TOK_COMMA && p->lex.current.type != TOK_DOT) {
                    break;
                }
                lexer_next(&p->lex);
            }
        }
    }

    // 期望 '{'
    if (!consume(p, TOK_LBRACE, "期望 '{' 开始 struct 定义")) {
        free(struct_name);
        return NULL;
    }

    // 动态数组存储字段
    char** field_names = NULL;
    TypeInfo** field_types = NULL;
    Ast** field_defaults = NULL;
    int* field_lines = NULL;        // ★ 每个字段声明行（诊断落点，2026-11-05）
    int* field_private = NULL;      // ★ pri 标志（与 field_names 同长；0=公有 ✓）
    int field_count = 0;
    int field_capacity = 8;

    field_names = (char**)malloc(sizeof(char*) * field_capacity);
    field_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * field_capacity);
    field_defaults = (Ast**)calloc(field_capacity, sizeof(Ast*));
    field_lines = (int*)calloc(field_capacity, sizeof(int));
    field_private = (int*)calloc(field_capacity, sizeof(int));   // calloc ⇒ 默认全 0 = 公有 ✓

    // 动态数组存储方法
    Ast** methods = NULL;
    int method_count = 0;
    int method_capacity = 8;
    methods = (Ast**)malloc(sizeof(Ast*) * method_capacity);

    // 动态数组存储关联常量
    char** const_names = NULL;
    Ast** const_values = NULL;
    int* const_lines = NULL;        // ★ 每个常量的声明行（与字段重名的诊断用，2026-11-07）
    int const_count = 0;
    int const_capacity = 8;
    const_names = (char**)malloc(sizeof(char*) * const_capacity);
    const_values = (Ast**)malloc(sizeof(Ast*) * const_capacity);
    const_lines = (int*)calloc(const_capacity, sizeof(int));

    // 解析字段列表和方法
    while (p->lex.current.type != TOK_RBRACE && p->lex.current.type != TOK_EOF) {
        // 检查是否是注释（跳过）
        if (p->lex.current.type == TOK_ERROR) {
            lexer_next(&p->lex);
            continue;
        }
        // ★ 2026-11-15：同一行多个成员必须显式分隔（见 check_member_same_line_separator）
        int member_line = p->lex.current.line;

        // ★ pri：成员私有（默认全公有 ✓）—— 它只是**成员声明的前缀**：
        //     pri int _cache = 0        ← 私有字段
        //     pri func reload() { ... } ← 私有方法
        //   语义：只有**该 struct 自己的方法内部**能访问 ✓；其余地方编译期报错 ✓
        //   ⚠ 与 `_` 前缀无关 ✗ —— `_` 只是书写者的命名习惯（全仓大量在用 ✓，编译器不看它 ✓）
        //   ★★ pri 的作用范围 = **一条声明语句**（实测 2026-09-30，探针 _tmp_pri/multidecl.leno ✓）：
        //        pri int a = 1, b = 2       ⇒ a、b **都**私有 ✓（**逗号列表共享前缀** ✓）
        //        pri int a = 1; int b = 2   ⇒ a 私有 ✓、b **公有** ✗（`;` = 下一条声明 ✓）
        //        pri int a = 1; pri int b=2 ⇒ 都私有 ✓（分号后必须**再写一遍** pri ✓）
        //     ⇒ **别把 `;` 当成"上一条的继续"** ✗ —— 它等价于换行 ✓
        //       （这条最早被我写错过注释 ✗，所以特意记在这里 ✓）
        //   不支持 pri const 的**强制**（语法接受、标志已记 ✓，但检查尚未接 ✗，见下）
        int member_private = 0;
        int member_mut = 0;
        // ★ 2026-11-26：成员修饰符可以叠（`mut pri func` / `pri mut func` 等价）。
        //   `mut` 只对方法有意义（字段上写会被下面的方法分支忽略并在语义期报"未使用"），
        //   与 `pri` 同槽位 ⇒ 不引入新的语法位置。
        for (;;) {
            if (p->lex.current.type == TOK_MUT && !member_mut) {
                member_mut = 1;
                lexer_next(&p->lex);
                continue;
            }
            if (p->lex.current.type == TOK_PRI && !member_private) {
                member_private = 1;
                lexer_next(&p->lex);
                continue;
            }
            break;
        }
        // `pri` 可修饰：字段 ✓ / func ✓ / async func ✓ / **const（关联常量）** ✓
        //   ⚠ 目前 const 这一支只做到"语法接受 + 记录标志"，**强制尚未接** ✗
        //     （跨模块访问关联常量走的是另一条路 ⇒ 没有现成的检查点 ✗）
        //     写在这里免得被误当成"已支持" ✗

        // 检查是否是关联常量声明（const NAME = value 或 const TYPE NAME = value）
        if (p->lex.current.type == TOK_CONST) {
            lexer_next(&p->lex); // 消费 const

            // 复用 parse_var_decl_internal 的预读逻辑：
            // const 后面可能是 NAME = value（类型推断）或 TYPE NAME = value（显式类型）
            TypeInfo* const_type = NULL;
            if (p->lex.current.type == TOK_IDENT) {
                Lexer saved_lex = p->lex;
                lexer_next(&p->lex);
                LenoTokenType peek = p->lex.current.type;
                p->lex = saved_lex;
            error_set_column(saved_lex.current.column);  // 恢复列号
                if (peek == TOK_EQ || peek == TOK_COMMA) {
                    const_type = type_new(TYPE_INFER);  // 类型推断
                }
            }
            if (!const_type) {
                const_type = parse_type(p);  // 显式类型
                if (!const_type) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "struct 关联常量期望类型或名称");
                    while (p->lex.current.type != TOK_SEMI &&
                           p->lex.current.type != TOK_RBRACE &&
                           p->lex.current.type != TOK_EOF) {
                        lexer_next(&p->lex);
                    }
                    if (p->lex.current.type == TOK_SEMI) lexer_next(&p->lex);
                    continue;
                }
            }

            // 解析常量名
            if (p->lex.current.type != TOK_IDENT) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "struct 关联常量期望名称");
                type_free(const_type);
                while (p->lex.current.type != TOK_SEMI &&
                       p->lex.current.type != TOK_RBRACE &&
                       p->lex.current.type != TOK_EOF) {
                    lexer_next(&p->lex);
                }
                if (p->lex.current.type == TOK_SEMI) lexer_next(&p->lex);
                continue;
            }

            // 支持逗号分隔多个常量：const A = 1, B = 2
            do {
                int cname_line = p->lex.current.line;
                int cname_col = p->lex.current.column;
                char* cname = copy_string(p->lex.current.text, p->lex.current.len);
                // ★ 2026-11-07：关联常量重名（`const int X = 1` 后再写 `const int X = 2`）
                //   此前**零诊断**，后写的值静默覆盖先写的（实测 P.X 还是 1）。
                for (int ci = 0; ci < const_count; ci++) {
                    if (const_names[ci] && strcmp(const_names[ci], cname) == 0) {
                        error_add_at_fmt(ERR_SEMANTIC, cname_line, cname_col,
                            "struct '%s' 的关联常量 '%s' 重复定义 —— 后写的值会覆盖先写的；"
                            "请改名或删掉一个", struct_name, cname);
                        break;
                    }
                }
                lexer_next(&p->lex);

                // 期望 =
                if (!match(p, TOK_EQ)) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "struct 关联常量必须有初始值");
                    free(cname);
                    type_free(const_type);
                    const_type = NULL;   // ★ 下方统一的 type_free 不能再释放一次（UAF 实测）
                    break;
                }

                // 解析常量值表达式
                Ast* cexpr = parse_expression(p);
                if (!cexpr) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "struct 关联常量值解析失败");
                    free(cname);
                    type_free(const_type);
                    const_type = NULL;   // ★ 同上，避免 break 之后二次释放
                    break;
                }

                // 扩容检查
                if (const_count >= const_capacity) {
                    const_capacity *= 2;
                    const_names = (char**)realloc(const_names, sizeof(char*) * const_capacity);
                    const_values = (Ast**)realloc(const_values, sizeof(Ast*) * const_capacity);
                    const_lines = (int*)realloc(const_lines, sizeof(int) * const_capacity);
                }

                const_names[const_count] = cname;
                const_values[const_count] = cexpr;
                const_lines[const_count] = cname_line;
                const_count++;
            } while (match(p, TOK_COMMA));

            type_free(const_type);

            // 可选的分号
            int had_separator = 0;
            if (p->lex.current.type == TOK_SEMI) {
                lexer_next(&p->lex);
                had_separator = 1;
            }
            check_member_same_line_separator(p, member_line, had_separator, "的 struct 成员");
            continue;
        }

        // 检查是否是方法定义（func 或 async func）
        int is_async = 0;
        if (p->lex.current.type == TOK_ASYNC) {
            is_async = 1;
            lexer_next(&p->lex); // 消费 'async'
            // 消费完 async 后，期望 func
            if (p->lex.current.type != TOK_FUNC) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "async 后面必须跟 func");
                // 跳过错误恢复
                while (p->lex.current.type != TOK_SEMI &&
                       p->lex.current.type != TOK_RBRACE &&
                       p->lex.current.type != TOK_EOF) {
                    lexer_next(&p->lex);
                }
                continue;
            }
        }

        if (p->lex.current.type == TOK_FUNC) {
            // 预读：func 后面跟 ( 说明是函数类型字段（如 func(int):int op），走字段类型解析
            // func 后面跟 IDENT 说明是方法定义（如 func calc()）
            // func 后面跟 ~ 说明是析构函数（如 func ~StructName()）
            Lexer saved = p->lex;
            lexer_next(&p->lex);  // 跳过 func
            int is_func_type_field = (p->lex.current.type == TOK_LPAREN);
            p->lex = saved;  // 恢复
            error_set_column(saved.current.column);  // 恢复列号

            if (is_func_type_field) {
                // 函数类型字段，不走方法定义路径，fall through 到下面的字段类型解析
            } else {
            int func_line = p->lex.current.line;
            int func_col = p->lex.current.column;
            lexer_next(&p->lex); // 消费 'func'

            // 检查是否是析构函数（func ~StructName）
            int is_dtor = 0;
            int is_ctor = 0;
            if (p->lex.current.type == TOK_BITNOT) {
                is_dtor = 1;
                lexer_next(&p->lex);  // 消费 '~'
            }

            // 期望方法名
            if (p->lex.current.type != TOK_IDENT) {
                if (!is_dtor && p->lex.current.type == TOK_NEW) {
                    // ★ 2026-11-08：`func new(int v) { … }`（Java/C#/Kotlin 习惯）
                    //   此前只报「期望方法名」+「期望表达式」，看不出正确写法 ✗
                    int bad_line = p->lex.current.line;
                    error_add_at_fmt(ERR_SYNTAX, bad_line, p->lex.current.column,
                        "Leno 的构造函数是**与 struct 同名、且不能有参数**的方法 —— "
                        "写 `func %s() { … }`（在 new %s() 后自动执行），不是 `func new(...)` ✗",
                        struct_name, struct_name);
                    // 跳到本行末尾 + 整块跳掉方法体，避免级联
                    while (p->lex.current.type != TOK_EOF &&
                           p->lex.current.line == bad_line &&
                           p->lex.current.type != TOK_LBRACE) {
                        lexer_next(&p->lex);
                    }
                    if (p->lex.current.type == TOK_LBRACE) {
                        Ast* skipped_body = parse_block_internal(p);
                        if (skipped_body) ast_free(skipped_body);
                    }
                    continue;
                }
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "%s",
                                 is_dtor ? "析构函数名必须为 ~StructName" : "期望方法名");
                // 跳过错误恢复
                while (p->lex.current.type != TOK_SEMI &&
                       p->lex.current.type != TOK_RBRACE &&
                       p->lex.current.type != TOK_EOF) {
                    lexer_next(&p->lex);
                }
                continue;
            }

            char* method_name = copy_string(p->lex.current.text, p->lex.current.len);
            lexer_next(&p->lex);

            // ★ 2026-11-08：跨语言的构造/析构方法名 —— 直接点名 Leno 的写法
            if (!is_dtor && (strcmp(method_name, "__init__") == 0 ||
                             strcmp(method_name, "constructor") == 0)) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                    "Leno 的构造函数是**与 struct 同名、且不能有参数**的方法 —— "
                    "写 `func %s() { … }`（在 new %s() 后自动执行），不是 `func %s(...)` ✗",
                    struct_name, struct_name, method_name);
            } else if (!is_dtor && (strcmp(method_name, "__del__") == 0 ||
                                    strcmp(method_name, "destructor") == 0)) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                    "Leno 的析构函数写 `func ~%s() { … }`（波浪号 + struct 名），"
                    "不是 `func %s(...)` ✗", struct_name, method_name);
            }

            // 判断构造函数（方法名与 struct 名相同且无 ~）
            if (!is_dtor && strcmp(method_name, struct_name) == 0) {
                is_ctor = 1;
            }
            // 析构函数名必须与 struct 名相同
            if (is_dtor && strcmp(method_name, struct_name) != 0) {
                error_add_at_fmt(ERR_SYNTAX, func_line, p->lex.current.column,
                                 "析构函数名必须为 ~%s，而不是 ~%s", struct_name, method_name);
            }

            // 解析函数体
            Ast* func_ast = parse_func_body_and_create(p, method_name, func_line, func_col);
            if (func_ast) {
                // 设置标志
                func_ast->u.func.is_async = is_async;
                func_ast->u.func.is_ctor = is_ctor;
                func_ast->u.func.is_dtor = is_dtor;
                func_ast->u.func.is_private = member_private;   // ★ pri 方法 ✓（默认 0 = 公有 ✓）
                func_ast->u.func.is_mut = member_mut;           // ★ mut 方法（会改结构，2026-11-26）
                // 构造/析构函数不能有显式参数
                if ((is_ctor || is_dtor) && func_ast->u.func.pcnt > 0) {
                    error_add_at_fmt(ERR_SYNTAX, func_line, p->lex.current.column,
                                     "%s不能有参数", is_ctor ? "构造函数" : "析构函数");
                }
                // ★ 2026-11-06：struct 内同名方法（同一个 `func m` 写两遍）此前**零诊断** ✗
                //   运行期方法查找取第一个 ⇒ 第二个永远不会被调用，改代码时极难发现。
                //   与顶层重名函数、extend 重名同一口径（Leno 没有同名重载 ✓）。
                for (int mi = 0; mi < method_count; mi++) {
                    Ast* prev = methods[mi];
                    if (prev && prev->kind == AST_FUNC_DEF && prev->u.func.name &&
                        strcmp(prev->u.func.name, func_ast->u.func.name) == 0) {
                        // 构造函数与析构函数在 AST 里名字相同（`Resource` / `~Resource` 的
                        // name 都存成 "Resource"）⇒ 这是**合法且必须**的一对，跳过 ✓
                        if ((prev->u.func.is_ctor && func_ast->u.func.is_dtor) ||
                            (prev->u.func.is_dtor && func_ast->u.func.is_ctor)) {
                            continue;
                        }
                        error_add_at_fmt(ERR_SEMANTIC, func_ast->line, func_ast->column,
                            "struct '%s' 的方法 '%s' 重复定义（第 %d 行已有同名方法）"
                            "—— Leno 没有同名重载，运行期只有第一个生效；请改名或删掉一个",
                            struct_name, func_ast->u.func.name, prev->line);
                        break;
                    }
                }
                // 扩容检查
                if (method_count >= method_capacity) {
                    method_capacity *= 2;
                    methods = (Ast**)realloc(methods, sizeof(Ast*) * method_capacity);
                }
                methods[method_count++] = func_ast;
            }

            // 可选的分号
            int had_separator = 0;
            if (p->lex.current.type == TOK_SEMI) {
                lexer_next(&p->lex);
                had_separator = 1;
            }
            check_member_same_line_separator(p, member_line, had_separator, "的 struct 成员");
            continue;
            } // end else (方法定义)
        } // end if TOK_FUNC

        // ★ 2026-10-24：struct 内写 `static func` ⇒ 定向报错
        //   原来 `static` 被 parse_type 当成一个叫 static 的 struct 类型、`func` 被当成
        //   字段名 ⇒ 报「期望字段名 / 期望 '}' / 期望表达式」3 条级联，完全指不出真因
        //   （另一 AI 第三轮测试报告 g03）。
        //   Leno 里 struct 方法本来就不占实例内存、模块级函数天然全局 ⇒ 没有 static 概念。
        if (p->lex.current.type == TOK_IDENT && p->lex.current.len == 6 &&
            memcmp(p->lex.current.text, "static", 6) == 0) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "Leno **没有 `static`** ✗ —— struct 方法本来就不占实例内存，"
                "直接写 `func 名字(参数): 返回类型 { … }` 即可；常量写在模块顶层用 `const X = 1` ✓");
            // 跳到 struct 的 '}'（**不消费**它，留给正常收尾），避免后续级联报错
            int depth = 0;
            while (p->lex.current.type != TOK_EOF) {
                if (p->lex.current.type == TOK_LBRACE) {
                    depth++;
                } else if (p->lex.current.type == TOK_RBRACE) {
                    if (depth == 0) break;
                    depth--;
                }
                lexer_next(&p->lex);
            }
            break;
        }

        // 解析字段类型
        TypeInfo* field_type = NULL;

        // struct 字段不能使用 var 或 any，必须有具体类型
        if (p->lex.current.type == TOK_VAR) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "struct 字段不能使用 var，必须使用具体类型");
            lexer_next(&p->lex);
            // 尝试继续解析
        } else if (p->lex.current.type == TOK_ANY_TYPE) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "struct 字段不能使用 any，必须使用具体类型");
            lexer_next(&p->lex);
            // 尝试继续解析
        }

        field_type = parse_type(p);
        if (!field_type) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望字段类型");
            // 跳过错误恢复
            while (p->lex.current.type != TOK_SEMI &&
                   p->lex.current.type != TOK_RBRACE &&
                   p->lex.current.type != TOK_EOF) {
                lexer_next(&p->lex);
            }
            if (p->lex.current.type == TOK_SEMI) {
                lexer_next(&p->lex);
            }
            continue;
        }

        // 字段名（支持逗号分隔多字段：int a, b, c）
        //   ★ 2026-11-08：`struct P { int x, int y }`（C / Go / Rust 风格）此前会把
        //   `int` 当成**第二个字段名**、再把 `y` 当成类型 ⇒ 最后只在 '}' 处报一句
        //   「期望字段名」，完全看不出"逗号后只能写名字" ✗。这里在每个名字位置都校验，
        //   并直接给出正确写法；报完跳过本 struct 剩余内容，避免「期望 '}'」级联。
        do {
            if (p->lex.current.type != TOK_IDENT) {
                // ★ 2026-11-22（压测）：字段名撞**类型名 / 关键字**（`f32` / `i32` / `u8` / `func` …）
                //   时，原来报的是「逗号后只写名字」，完全指不到真因 ✗ —— 实测按 f0..f47 给
                //   字段命名，第 33 个恰好叫 `f32`（合法类型名）⇒ 用户会误判成"字段数超过 32 就废了"
                //   （现场就是这么被误导的）。这里先看"这个 token 看着像个名字却不是我 IDENT"
                //   ⇒ 点名它不能当字段名 ✓
                int looks_like_name = 0;
                if (p->lex.current.text && p->lex.current.len > 0) {
                    char c0 = p->lex.current.text[0];
                    looks_like_name = ((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z') || c0 == '_');
                }
                if (looks_like_name) {
                    // 两种成因合并成一条（都指得到真因）：
                    //   ① 写了 `int x, int y`（逗号后又写类型）⇒ 该写 `int x, y`
                    //   ② 字段名本身就是类型名/关键字（`f32` / `i32` / `u8`）⇒ 换个名字
                    //   ⚠ 别拆成两条互斥文案：`int x, int y` 同时符合①②，只报②会把
                    //     "逗号后只写名字"这条最常用的提示丢掉（既有用例正是钉它的 ✓）
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                        "期望字段名 —— 一个类型声明多个字段时，逗号后**只写名字**（如 `int x, y`），"
                        "不同类型请另起一行；另外这里写的是 `%.*s`，它是**类型名 / 关键字**，"
                        "本身不能当字段名用（若字段名恰好撞上类型名，如 `f32` / `i32` / `u8`，"
                        "换个名字即可，如 `v32`）",
                        p->lex.current.len, p->lex.current.text);
                } else {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                        "期望字段名 —— 一个类型声明多个字段时，逗号后**只写名字**（如 `int x, y`）；"
                        "不同类型请另起一行（如 `int x` 换行 `int y`）");
                }
                // ⚠ 不在这里 type_free(field_type)：do-while 之后就统一释放一次 ✓
                //   （在这里再释放会 double free ⇒ 实测编译期 SIGSEGV ✗）
                while (p->lex.current.type != TOK_RBRACE && p->lex.current.type != TOK_EOF) {
                    lexer_next(&p->lex);
                }
                break;
            }
            int field_line = p->lex.current.line;   // ★ 该字段名所在行（诊断落点）
            char* field_name = copy_string(p->lex.current.text, p->lex.current.len);
            lexer_next(&p->lex);

            // 扩容检查
            if (field_count >= field_capacity) {
                field_capacity *= 2;
                field_names = (char**)realloc(field_names, sizeof(char*) * field_capacity);
                field_types = (TypeInfo**)realloc(field_types, sizeof(TypeInfo*) * field_capacity);
                field_defaults = (Ast**)realloc(field_defaults, sizeof(Ast*) * field_capacity);
                memset(&field_defaults[field_count], 0, sizeof(Ast*) * (field_capacity - field_count));
                field_lines = (int*)realloc(field_lines, sizeof(int) * field_capacity);
                memset(&field_lines[field_count], 0, sizeof(int) * (field_capacity - field_count));
                field_private = (int*)realloc(field_private, sizeof(int) * field_capacity);
                memset(&field_private[field_count], 0, sizeof(int) * (field_capacity - field_count));
            }

            field_names[field_count] = field_name;
            field_lines[field_count] = field_line;
            field_types[field_count] = type_copy(field_type);
            // ★ pri 只作用于**本条声明语句** ✓：`pri int a, b` 里 a、b 都私有 ✓（逗号共享 ✓）；
            //   但 `pri int a; int b` 的 b 是**公有** ✗（`;` 起新语句 ✓ ⇒ member_private 会在
            //   下一轮循环被重置为 0 ✓）—— 别当成"继续上一条" ✗
            // ★ 2026-11-26：`mut` 只对方法有意义 —— 写在字段上此前被**静默忽略**
            //   （`mut int x = 0` 编译通过，等于没写），现在直接报错。
            if (member_mut) {
                error_add_at_fmt(ERR_SYNTAX, member_line, 1,
                    "`mut` 只能标在**方法**上（`mut func push(…)`）—— 字段写 `mut` 没有意义，"
                    "已忽略；若想表达\"这个字段会被改\"，请把它标在改它的那个方法上 ✗");
            }
            field_private[field_count] = member_private;

            // 解析可选的默认值: 类型 名 = 默认值
            if (match(p, TOK_EQ)) {
                field_defaults[field_count] = parse_expression(p);
            }

            field_count++;
        } while (match(p, TOK_COMMA));

        type_free(field_type);

        // 可选的分号
        int had_separator = 0;
        if (p->lex.current.type == TOK_SEMI) {
            lexer_next(&p->lex);
            had_separator = 1;
        }
        check_member_same_line_separator(p, member_line, had_separator, "的 struct 成员");
    }

    // 期望 '}'
    if (!consume(p, TOK_RBRACE, "期望 '}' 结束 struct 定义")) {
        // 清理已分配的内存
        for (int i = 0; i < field_count; i++) {
            free(field_names[i]);
            type_free(field_types[i]);
            if (field_defaults[i]) {
                ast_free(field_defaults[i]);
            }
        }
        free(field_names);
        free(field_types);
        free(field_defaults);
        free(field_lines);
        free(field_private);
        for (int i = 0; i < method_count; i++) {
            ast_free(methods[i]);
        }
        free(methods);
        // 清理关联常量
        for (int i = 0; i < const_count; i++) {
            free(const_names[i]);
            ast_free(const_values[i]);
        }
        free(const_names);
        free(const_values);
        free(const_lines);
        free(struct_name);
        return NULL;
    }

    // ★ 2026-11-07：关联常量与**字段**同名 —— 实测 `struct P { int x = 0; const int x = 1 }`
    //   访问 `p.x` 会**静默返回常量的 1**（不是字段的 0）⇒ 数据读错且零提示 ✗
    //   两个名字空间在这里会撞车，直接报错并让用户改名。
    for (int ci = 0; ci < const_count; ci++) {
        for (int fi = 0; fi < field_count; fi++) {
            if (const_names[ci] && field_names[fi] &&
                strcmp(const_names[ci], field_names[fi]) == 0) {
                int cline = const_lines[ci] > 0 ? const_lines[ci] : line;
                int fline = (field_lines && field_lines[fi] > 0) ? field_lines[fi] : line;
                error_add_at_fmt(ERR_SEMANTIC, cline, 1,
                    "struct '%s' 的关联常量 '%s'（第 %d 行）与字段 '%s'（第 %d 行）同名 —— "
                    "访问 `实例.%s` 会**静默取到常量的值**（不是字段），请改名",
                    struct_name, const_names[ci], cline, field_names[fi], fline,
                    const_names[ci]);
                break;
            }
        }
    }
    free(const_lines);
    const_lines = NULL;

    // 创建 struct 定义 AST 节点
    Ast* ast = ast_new(AST_STRUCT_DEF, line);
    ast->u.struct_def.name = struct_name;
    ast->u.struct_def.field_names = field_names;
    ast->u.struct_def.field_types = field_types;
    ast->u.struct_def.field_defaults = field_defaults;
    ast->u.struct_def.field_count = field_count;
    ast->u.struct_def.field_lines = field_lines;   // ★ 字段声明行（诊断落点）
    ast->u.struct_def.field_private = field_private;   // ★ pri 标志数组 ✓
    ast->u.struct_def.methods = methods;
    ast->u.struct_def.method_count = method_count;
    ast->u.struct_def.impl_names = impl_names;
    ast->u.struct_def.impl_count = impl_count;
    ast->u.struct_def.impl_type_args = impl_type_args;
    ast->u.struct_def.impl_type_arg_counts = impl_type_arg_counts;
    ast->u.struct_def.type_params = type_params;
    ast->u.struct_def.type_param_constraints = type_param_constraints;
    ast->u.struct_def.type_param_defaults = type_param_defaults;
    ast->u.struct_def.type_param_count = type_param_count;
    ast->u.struct_def.const_names = const_names;
    ast->u.struct_def.const_values = const_values;
    ast->u.struct_def.const_count = const_count;

    // ★ 2026-10-03 产生端根治：泛型 struct 的**字段类型**与**方法签名**里，跟 struct 类型参数同名的
    //   注解统一转成 TYPE_GENERIC_PARAM（连带约束 ✓）。
    //   此前这里完全没做 ✗ ⇒ 只能靠语义阶段 resolve_generic_in_type 补 —— 泛型 struct 被**前向引用**
    //   时那条路补不到，于是方法签名/字段里留下占位表示 ✗（实测就是这个坑：`[T: int]` 的约束在方法体
    //   里读不到，只能靠各处兜底）。见 convert_to_generic_params 的说明 ✓
    if (type_param_count > 0 && type_params) {
        for (int i = 0; i < field_count; i++) {
            convert_to_generic_params(field_types[i], type_params, type_param_constraints, type_param_count);
        }
        for (int mi = 0; mi < method_count; mi++) {
            Ast* ma = methods[mi];
            if (!ma || ma->kind != AST_FUNC_DEF) continue;
            for (int pi = 0; pi < ma->u.func.pcnt; pi++) {
                convert_to_generic_params(ma->u.func.param_types[pi], type_params,
                                          type_param_constraints, type_param_count);
            }
            convert_to_generic_params(ma->u.func.return_type, type_params,
                                      type_param_constraints, type_param_count);
        }
    }

    return ast;
}

// ============================================================================
// face 定义解析
// ============================================================================

Ast* parse_face_stmt(Parser* p) {
    int line = p->lex.current.line;
    lexer_next(&p->lex); // 消费 'face'

    if (p->lex.current.type != TOK_IDENT) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望 face 名称");
        return NULL;
    }

    char* face_name = copy_string(p->lex.current.text, p->lex.current.len);
    lexer_next(&p->lex);

    // 解析可选的泛型类型参数: face Name[T, U] 或 face Name[T: FaceName]
    char** type_params = NULL;
    char** type_param_constraints = NULL;
    int type_param_count = 0;
    if (p->lex.current.type == TOK_LBRACKET) {
        lexer_next(&p->lex);  // 跳过 '['
        int tp_capacity = 8;
        type_params = (char**)malloc(sizeof(char*) * tp_capacity);
        type_param_constraints = (char**)calloc(tp_capacity, sizeof(char*));

        do {
            if (type_param_count >= tp_capacity) {
                tp_capacity *= 2;
                type_params = (char**)realloc(type_params, sizeof(char*) * tp_capacity);
                type_param_constraints = (char**)realloc(type_param_constraints, sizeof(char*) * tp_capacity);
                memset(&type_param_constraints[type_param_count], 0, sizeof(char*) * (tp_capacity - type_param_count));
            }
            if (p->lex.current.type != TOK_IDENT) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望类型参数名");
                break;
            }
            type_params[type_param_count] = copy_string(p->lex.current.text, p->lex.current.len);
            parser_check_dup_type_param(type_params, type_param_count, p->lex.current.line, p->lex.current.column);
            type_param_count++;
            lexer_next(&p->lex);
        } while (match(p, TOK_COMMA));

        consume(p, TOK_RBRACKET, "期望 ']' 结束泛型参数列表");
    }

    if (!consume(p, TOK_LBRACE, "期望 '{' 开始 face 定义")) {
        for (int i = 0; i < type_param_count; i++) free(type_params[i]);
        free(type_params);
        free(face_name);
        return NULL;
    }

    char** method_names = NULL;
    TypeInfo** method_return_types = NULL;
    TypeInfo*** method_param_types = NULL;
    int* method_param_counts = NULL;
    int method_count = 0;
    int method_capacity = 8;

    method_names = (char**)malloc(sizeof(char*) * method_capacity);
    method_return_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * method_capacity);
    method_param_types = (TypeInfo***)malloc(sizeof(TypeInfo**) * method_capacity);
    method_param_counts = (int*)malloc(sizeof(int) * method_capacity);

    while (p->lex.current.type != TOK_RBRACE && p->lex.current.type != TOK_EOF) {
        if (p->lex.current.type == TOK_ERROR) {
            lexer_next(&p->lex);
            continue;
        }

        if (p->lex.current.type != TOK_FUNC) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "face 中只允许方法签名");
            while (p->lex.current.type != TOK_SEMI &&
                   p->lex.current.type != TOK_RBRACE &&
                   p->lex.current.type != TOK_EOF) {
                lexer_next(&p->lex);
            }
            if (p->lex.current.type == TOK_SEMI) lexer_next(&p->lex);
            continue;
        }

        lexer_next(&p->lex); // 消费 'func'

        if (p->lex.current.type != TOK_IDENT) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望方法名");
            while (p->lex.current.type != TOK_SEMI &&
                   p->lex.current.type != TOK_RBRACE &&
                   p->lex.current.type != TOK_EOF) {
                lexer_next(&p->lex);
            }
            continue;
        }

        int method_line = p->lex.current.line;
        int method_col = p->lex.current.column;
        char* method_name = copy_string(p->lex.current.text, p->lex.current.len);
        lexer_next(&p->lex);

        // ★ 2026-12-02：face 方法**不支持自己的类型形参**（`func idf[U](U x): U`）。
        //   此前不特判 ⇒ 落到后面报「同一行的 face 方法之间必须用 ';'」+「face 中只允许方法签名」，
        //   完全看不出是 `[U]` 引起的（实测用户无从下手）。给**定向**提示 + 跳过该行，避免级联噪音。
        //   为什么不做成支持：把泛型放到 face 上（`face Boxer[T]`）已能表达同一需求，且方法级
        //   泛型要连带改 impl 匹配（alpha-等价）、调用点代入与缓存，收益低、面广。
        if (p->lex.current.type == TOK_LBRACKET) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "face 方法不支持自己的类型形参（`func %s[U](...)`）—— "
                "请把泛型放到 face 上，例如 `face 名字[T] { func %s(...): T }`",
                method_name, method_name);
            free(method_name);
            while (p->lex.current.type != TOK_SEMI &&
                   p->lex.current.type != TOK_RBRACE &&
                   p->lex.current.type != TOK_EOF) {
                lexer_next(&p->lex);
            }
            if (p->lex.current.type == TOK_SEMI) lexer_next(&p->lex);
            continue;
        }

        TypeInfo** param_types = NULL;
        int param_count = 0;
        int param_capacity = 4;

        if (match(p, TOK_LPAREN)) {
            param_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * param_capacity);
            while (p->lex.current.type != TOK_RPAREN && p->lex.current.type != TOK_EOF) {
                TypeInfo* ptype = parse_type(p);
                if (!ptype) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望参数类型");
                    break;
                }
                if (p->lex.current.type == TOK_IDENT) {
                    lexer_next(&p->lex);
                }
                if (param_count >= param_capacity) {
                    param_capacity *= 2;
                    param_types = (TypeInfo**)realloc(param_types, sizeof(TypeInfo*) * param_capacity);
                }
                param_types[param_count++] = ptype;
                if (p->lex.current.type == TOK_COMMA) lexer_next(&p->lex);
            }
            consume(p, TOK_RPAREN, "期望 ')'");
        }

        TypeInfo* return_type = NULL;
        if (match(p, TOK_COLON)) {
            return_type = parse_type(p);
        }

        if (method_count >= method_capacity) {
            method_capacity *= 2;
            method_names = (char**)realloc(method_names, sizeof(char*) * method_capacity);
            method_return_types = (TypeInfo**)realloc(method_return_types, sizeof(TypeInfo*) * method_capacity);
            method_param_types = (TypeInfo***)realloc(method_param_types, sizeof(TypeInfo**) * method_capacity);
            method_param_counts = (int*)realloc(method_param_counts, sizeof(int) * method_capacity);
        }

        // ★ 2026-11-06：face 内同名方法重复声明此前**零诊断** ✗（`func m()` 写两遍）
        //   这类重复会让"实现了 face 没有"的判定失真 ⇒ 在声明处直接拦下。
        for (int mi = 0; mi < method_count; mi++) {
            if (method_names[mi] && strcmp(method_names[mi], method_name) == 0) {
                error_add_at_fmt(ERR_SEMANTIC, method_line, method_col,
                    "face '%s' 的方法 '%s' 重复声明 —— 同一个 face 里方法名必须唯一，请删掉一个",
                    face_name, method_name);
                break;
            }
        }

        method_names[method_count] = method_name;
        method_return_types[method_count] = return_type;
        method_param_types[method_count] = param_types;
        method_param_counts[method_count] = param_count;
        method_count++;

        int had_separator = 0;
        if (p->lex.current.type == TOK_SEMI) {
            lexer_next(&p->lex);
            had_separator = 1;
        }
        check_member_same_line_separator(p, method_line, had_separator, "的 face 方法");
    }

    if (!consume(p, TOK_RBRACE, "期望 '}' 结束 face 定义")) {
        for (int i = 0; i < method_count; i++) {
            free(method_names[i]);
            if (method_return_types[i]) type_free(method_return_types[i]);
            for (int j = 0; j < method_param_counts[i]; j++) {
                type_free(method_param_types[i][j]);
            }
            free(method_param_types[i]);
        }
        free(method_names);
        free(method_return_types);
        free(method_param_types);
        free(method_param_counts);
        for (int i = 0; i < type_param_count; i++) free(type_params[i]);
        free(type_params);
        free(face_name);
        return NULL;
    }

    Ast* ast = ast_new(AST_FACE_DEF, line);
    ast->u.face_def.name = face_name;
    ast->u.face_def.method_names = method_names;
    ast->u.face_def.method_return_types = method_return_types;
    ast->u.face_def.method_param_types = method_param_types;
    ast->u.face_def.method_param_counts = method_param_counts;
    ast->u.face_def.method_count = method_count;
    ast->u.face_def.type_params = type_params;
    ast->u.face_def.type_param_constraints = type_param_constraints;
    ast->u.face_def.type_param_count = type_param_count;

    // ★ 2026-10-03 产生端根治：face 的方法签名里跟 face 类型参数同名的注解统一转成
    //   TYPE_GENERIC_PARAM（连带约束 ✓）—— 与 func / struct 同一口径 ✓
    if (type_param_count > 0 && type_params) {
        for (int mi = 0; mi < method_count; mi++) {
            convert_to_generic_params(method_return_types[mi], type_params,
                                      type_param_constraints, type_param_count);
            for (int pi = 0; pi < method_param_counts[mi]; pi++) {
                convert_to_generic_params(method_param_types[mi][pi], type_params,
                                          type_param_constraints, type_param_count);
            }
        }
    }

    return ast;
}

// ============================================================================
// cstruct 定义解析（C 布局结构体）
// ============================================================================

Ast* parse_cstruct_stmt(Parser* p) {
    int line = p->lex.current.line;

    // 解析可选的 packed / align(N) 前缀（顺序可互换）
    bool is_packed = false;
    int explicit_align = 0;

    // 最多循环两次，处理 packed 和 align 的任意顺序
    // packed 和 align 是上下文关键字（普通标识符），通过文本匹配识别
    for (int attr_pass = 0; attr_pass < 2; attr_pass++) {
        if (p->lex.current.type == TOK_IDENT &&
            p->lex.current.len == 6 &&
            strncmp(p->lex.current.text, "packed", 6) == 0) {
            if (is_packed) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "packed 重复指定");
            }
            is_packed = true;
            lexer_next(&p->lex); // 消费 'packed'
        } else if (p->lex.current.type == TOK_IDENT &&
                   p->lex.current.len == 5 &&
                   strncmp(p->lex.current.text, "align", 5) == 0) {
            if (explicit_align > 0) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "align 重复指定");
            }
            lexer_next(&p->lex); // 消费 'align'
            if (!consume(p, TOK_LPAREN, "期望 '(' 开始 align 参数")) {
                return NULL;
            }
            if (p->lex.current.type != TOK_NUM || p->lex.current.is_float) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "align 参数必须是正整数");
                return NULL;
            }
            int align_val = (int)p->lex.current.num_val;
            if (align_val <= 0 || (align_val & (align_val - 1)) != 0) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                                 "align 参数 %d 不是有效的 2 的幂（1/2/4/8/16/32/64）", align_val);
                return NULL;
            }
            if (align_val > 64) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                                 "align 参数 %d 超过最大值 64", align_val);
                return NULL;
            }
            explicit_align = align_val;
            lexer_next(&p->lex); // 消费数字
            if (!consume(p, TOK_RPAREN, "期望 ')' 结束 align 参数")) {
                return NULL;
            }
        } else {
            break; // 不是 packed 也不是 align，退出循环
        }
    }

    // 现在必须遇到 'cstruct' 或 'union' 关键字
    //   ★ 2026-11-12：union 与 cstruct 共用同一套解析/字段表，只有**布局算法**不同
    //   （所有字段偏移 0、总大小取最大字段），见 semantic 的布局段。
    bool is_union = (p->lex.current.type == TOK_UNION);
    if (p->lex.current.type != TOK_CSTRUCT && !is_union) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                         "期望 'cstruct' 或 'union' 关键字");
        return NULL;
    }
    lexer_next(&p->lex); // 消费 'cstruct' / 'union'

    // 期望名称
    if (p->lex.current.type != TOK_IDENT) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                         is_union ? "期望 union 名称" : "期望 cstruct 名称");
        return NULL;
    }

    char* cstruct_name = copy_string(p->lex.current.text, p->lex.current.len);
    lexer_next(&p->lex);

    // 期望 '{'
    if (!consume(p, TOK_LBRACE, "期望 '{' 开始 cstruct 定义")) {
        free(cstruct_name);
        return NULL;
    }

    // 动态数组存储字段
    char** field_names = NULL;
    TypeInfo** field_types = NULL;
    int* field_array_dims = NULL;
    int* field_bit_widths = NULL;   // ★ 2026-11-12：位域宽度（0 = 普通字段）
    int field_count = 0;
    int field_capacity = 8;

    field_names = (char**)malloc(sizeof(char*) * field_capacity);
    field_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * field_capacity);
    field_array_dims = (int*)malloc(sizeof(int) * field_capacity);
    field_bit_widths = (int*)calloc((size_t)field_capacity, sizeof(int));

    // 解析字段列表（cstruct 不支持方法）
    while (p->lex.current.type != TOK_RBRACE && p->lex.current.type != TOK_EOF) {
        // 检查是否是注释（跳过）
        if (p->lex.current.type == TOK_ERROR) {
            lexer_next(&p->lex);
            continue;
        }
        // ★ 2026-11-15：同一行多个字段必须显式分隔（与 struct / enum 同一条规则）
        int member_line = p->lex.current.line;

        // cstruct 不支持方法
        if (p->lex.current.type == TOK_FUNC || p->lex.current.type == TOK_ASYNC) {
            int bad_line = p->lex.current.line;
            error_add_at_fmt(ERR_SYNTAX, bad_line, p->lex.current.column, "cstruct 不支持方法定义，请使用普通 struct");
            // ★ 2026-11-08：错误恢复改成"跳到本行末尾 + 整块跳掉方法体"——
            //   此前遇到第一个 '}' 就停，而那是**方法体的** '}'，留下 cstruct 的 '}' 变
            //   孤立语句 ⇒ 还刷一条「期望表达式」✗
            while (p->lex.current.type != TOK_EOF &&
                   p->lex.current.line == bad_line &&
                   p->lex.current.type != TOK_LBRACE) {
                lexer_next(&p->lex);
            }
            if (p->lex.current.type == TOK_LBRACE) {
                Ast* skipped_body = parse_block_internal(p);
                if (skipped_body) ast_free(skipped_body);
            }
            if (p->lex.current.type == TOK_SEMI) {
                lexer_next(&p->lex);
            }
            continue;
        }

        // ★ 2026-11-08：`cstruct C { int x, int y }` —— C 风格的逗号分隔。
        //   此前逗号直接走到 parse_type ⇒ 只报「期望字段类型」，看不出 cstruct 是**一行一个** ✗
        if (p->lex.current.type == TOK_COMMA) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "cstruct 字段不支持逗号分隔 —— 每行写一个字段（如 `int x` 换行 `int y`）");
            while (p->lex.current.type != TOK_SEMI &&
                   p->lex.current.type != TOK_RBRACE &&
                   p->lex.current.type != TOK_EOF) {
                lexer_next(&p->lex);
            }
            if (p->lex.current.type == TOK_SEMI) {
                lexer_next(&p->lex);
            }
            continue;
        }

        // 解析字段类型
        TypeInfo* field_type = NULL;

        // cstruct 字段不能使用 var，必须有具体类型
        if (p->lex.current.type == TOK_VAR) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "cstruct 字段不能使用 var，必须使用 C 布局类型");
            lexer_next(&p->lex);
            // 尝试继续解析
        }

        field_type = parse_type(p);
        if (!field_type) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望字段类型");
            // 跳过错误恢复
            while (p->lex.current.type != TOK_SEMI &&
                   p->lex.current.type != TOK_RBRACE &&
                   p->lex.current.type != TOK_EOF) {
                lexer_next(&p->lex);
            }
            if (p->lex.current.type == TOK_SEMI) {
                lexer_next(&p->lex);
            }
            continue;
        }

        // 期望字段名
        if (p->lex.current.type != TOK_IDENT) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望字段名");
            type_free(field_type);
            break;
        }

        char* field_name = copy_string(p->lex.current.text, p->lex.current.len);
        lexer_next(&p->lex);

        // 解析可选的数组维度 [N]
        int array_dim = 0;
        if (p->lex.current.type == TOK_LBRACKET) {
            lexer_next(&p->lex); // 消费 '['
            
            if (p->lex.current.type != TOK_NUM) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "数组维度必须是整数常量");
                free(field_name);
                type_free(field_type);
                break;
            }
            
            // 检查是否是整数
            if (p->lex.current.is_float) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "数组维度必须是整数，不能是浮点数");
                free(field_name);
                type_free(field_type);
                break;
            }
            
            array_dim = (int)p->lex.current.num_val;
            if (array_dim <= 0) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "数组维度必须是正整数");
                free(field_name);
                type_free(field_type);
                break;
            }
            
            lexer_next(&p->lex); // 消费数字
            
            if (!consume(p, TOK_RBRACKET, "期望 ']' 结束数组维度")) {
                free(field_name);
                type_free(field_type);
                break;
            }
        }

        // 可选的位域宽度：`u32 flags : 3`
        //   ★ 2026-11-12：只支持**整数类型**、宽度 1..sizeof(type)*8；数组不行。
        //   语义层再做一次校验（这里只负责取出数值，语法错误的恢复放到语义报）。
        int bit_width = 0;
        if (p->lex.current.type == TOK_COLON) {
            lexer_next(&p->lex);   // 消费 ':'
            if (p->lex.current.type != TOK_NUM || p->lex.current.is_float) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                                 "位域宽度必须是整数字面量（如 `u32 flags : 3`）");
                free(field_name);
                type_free(field_type);
                break;
            }
            // ★ 2026-12-04（压测）：显式 `: 0` 或超出可表示范围的宽度此前被当作"非位域"
            //   （field_bit_widths 里 0 = 普通字段）⇒ `u32 a:0; u32 b:3` 被静默排成两个 u32 单元
            //   （size 变 8，正确应为 4），且 `:0` 字段能像普通字段一样读写。宽度必须 >= 1；
            //   上界先卡 64（没有任何整数存储单元超过 64 位，也避免 (int)double 截断成 0 的 UB），
            //   具体"超当前存储单元宽度"仍由语义层按类型给出更精确的报错。
            double bwv = p->lex.current.num_val;
            if (bwv < 1.0 || bwv > 64.0) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                                 "位域宽度必须是 1..64 的整数（如 `u32 flags : 3`）—— "
                                 "0 或超出存储单元宽度的写法不合法");
                free(field_name);
                type_free(field_type);
                break;
            }
            bit_width = (int)bwv;
            lexer_next(&p->lex);   // 消费数字
        }

        // 扩容检查
        if (field_count >= field_capacity) {
            field_capacity *= 2;
            field_names = (char**)realloc(field_names, sizeof(char*) * field_capacity);
            field_types = (TypeInfo**)realloc(field_types, sizeof(TypeInfo*) * field_capacity);
            field_array_dims = (int*)realloc(field_array_dims, sizeof(int) * field_capacity);
            field_bit_widths = (int*)realloc(field_bit_widths, sizeof(int) * field_capacity);
        }

        field_names[field_count] = field_name;
        field_types[field_count] = field_type;
        field_array_dims[field_count] = array_dim;
        field_bit_widths[field_count] = bit_width;
        field_count++;

        // 可选的分号
        int had_separator = 0;
        if (p->lex.current.type == TOK_SEMI) {
            lexer_next(&p->lex);
            had_separator = 1;
        }
        check_member_same_line_separator(p, member_line, had_separator, "的 cstruct 字段");
    }

    // 期望 '}'
    if (!consume(p, TOK_RBRACE, "期望 '}' 结束 cstruct 定义")) {
        // 清理已分配的内存
        for (int i = 0; i < field_count; i++) {
            free(field_names[i]);
            type_free(field_types[i]);
        }
        free(field_names);
        free(field_types);
        free(field_array_dims);
        free(field_bit_widths);
        free(cstruct_name);
        return NULL;
    }

    // 创建 cstruct 定义 AST 节点
    Ast* ast = ast_new(AST_CSTRUCT_DEF, line);
    ast->u.cstruct_def.name = cstruct_name;
    ast->u.cstruct_def.field_names = field_names;
    ast->u.cstruct_def.field_types = field_types;
    ast->u.cstruct_def.field_array_dims = field_array_dims;
    ast->u.cstruct_def.field_bit_widths = field_bit_widths;
    ast->u.cstruct_def.field_bit_offsets = NULL;   // 语义分析时分配和计算
    ast->u.cstruct_def.field_count = field_count;
    ast->u.cstruct_def.total_size = 0;      // 语义分析时计算
    ast->u.cstruct_def.alignment = 0;       // 语义分析时计算
    ast->u.cstruct_def.field_offsets = NULL; // 语义分析时分配和计算
    ast->u.cstruct_def.is_packed = is_packed;
    ast->u.cstruct_def.is_union = is_union;
    ast->u.cstruct_def.explicit_align = explicit_align;
    ast->u.cstruct_def.ref.kind = SYM_CSTRUCT;
    ast->u.cstruct_def.ref.index = -1;
    ast->u.cstruct_def.ref.name = strdup(cstruct_name);
    ast->u.cstruct_def.ref.type_kind = TYPE_CSTRUCT;

    return ast;
}

// ============================================================================
// clib 定义解析 - C 库函数签名声明
// ============================================================================

Ast* parse_clib_stmt(Parser* p) {
    int line = p->lex.current.line;
    lexer_next(&p->lex); // 消费 'clib'

    // 期望 clib 名称
    if (p->lex.current.type != TOK_IDENT) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望 clib 名称");
        return NULL;
    }

    char* clib_name = copy_string(p->lex.current.text, p->lex.current.len);
    lexer_next(&p->lex);

    // 期望 '{'
    if (!consume(p, TOK_LBRACE, "期望 '{' 开始 clib 定义")) {
        free(clib_name);
        return NULL;
    }

    // 动态数组存储函数签名
    char** func_names = NULL;
    TypeInfo** func_return_types = NULL;
    TypeInfo*** func_param_types = NULL;
    int* func_param_counts = NULL;
    int func_count = 0;
    int func_capacity = 8;

    func_names = (char**)malloc(sizeof(char*) * func_capacity);
    func_return_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * func_capacity);
    func_param_types = (TypeInfo***)malloc(sizeof(TypeInfo**) * func_capacity);
    func_param_counts = (int*)malloc(sizeof(int) * func_capacity);

    // 解析函数签名列表
    while (p->lex.current.type != TOK_RBRACE && p->lex.current.type != TOK_EOF) {
        if (p->lex.current.type == TOK_SEMI) {
            lexer_next(&p->lex);
            continue;
        }

        // ★ 2026-11-08：clib 里写 `func f(): int` —— clib 是 **C 风格签名**。
        //   必须在 parse_type 之前判：parse_type 会把 `func` 当**函数类型**开头去吃
        //   `func f` ⇒ 最后停在 ':' 上报「clib 函数缺少返回类型」，完全看不出真因 ✗
        if (p->lex.current.type == TOK_FUNC || p->lex.current.type == TOK_ASYNC) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "clib 里写 **C 风格签名**，不要 `func` —— 如 `int strlen(string s)`、`void free(Ptr p)`");
            while (p->lex.current.type != TOK_RBRACE && p->lex.current.type != TOK_EOF) {
                lexer_next(&p->lex);
            }
            break;
        }

        // 解析返回类型
        TypeInfo* return_type = parse_type(p);
        if (!return_type) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "clib 函数缺少返回类型");
            // 跳到 clib 的 '}' 之前：否则后面还会刷「期望 '}'」/「期望变量名」✗
            while (p->lex.current.type != TOK_RBRACE && p->lex.current.type != TOK_EOF) {
                lexer_next(&p->lex);
            }
            break;
        }

        // 支持 void 返回类型 - "void" 被 parse_type 解析为 TYPE_STRUCT
        if (return_type->kind == TYPE_STRUCT && return_type->struct_name &&
            (strcmp(return_type->struct_name, "void") == 0 ||
             strcmp(return_type->struct_name, "void") == 0)) {
            type_free(return_type);
            return_type = type_new(TYPE_NULL);  // TYPE_NULL 表示 void 返回
        }

        // 期望函数名
        if (p->lex.current.type != TOK_IDENT) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望函数名");
            type_free(return_type);
            break;
        }

        char* func_name = copy_string(p->lex.current.text, p->lex.current.len);
        lexer_next(&p->lex);

        // 期望 '('
        if (!consume(p, TOK_LPAREN, "期望 '(' 开始参数列表")) {
            free(func_name);
            type_free(return_type);
            break;
        }

        // 解析参数列表
        int param_cap = 4;
        TypeInfo** params = (TypeInfo**)malloc(sizeof(TypeInfo*) * param_cap);
        int param_count = 0;

        while (p->lex.current.type != TOK_RPAREN && p->lex.current.type != TOK_EOF) {
            if (p->lex.current.type == TOK_COMMA) {
                lexer_next(&p->lex);
                continue;
            }

            // 解析参数类型
            TypeInfo* param_type = parse_type(p);
            if (!param_type) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望参数类型");
                break;
            }

            // 解析参数名（可选）
            if (p->lex.current.type == TOK_IDENT) {
                lexer_next(&p->lex); // 消费参数名
            }

            // 扩容
            if (param_count >= param_cap) {
                param_cap *= 2;
                params = (TypeInfo**)realloc(params, sizeof(TypeInfo*) * param_cap);
            }
            params[param_count] = param_type;
            param_count++;
        }

        // 期望 ')'
        if (p->lex.current.type == TOK_RPAREN) {
            lexer_next(&p->lex);
        } else {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望 ')' 结束参数列表");
        }

        // 扩容函数数组
        if (func_count >= func_capacity) {
            func_capacity *= 2;
            func_names = (char**)realloc(func_names, sizeof(char*) * func_capacity);
            func_return_types = (TypeInfo**)realloc(func_return_types, sizeof(TypeInfo*) * func_capacity);
            func_param_types = (TypeInfo***)realloc(func_param_types, sizeof(TypeInfo**) * func_capacity);
            func_param_counts = (int*)realloc(func_param_counts, sizeof(int) * func_capacity);
        }

        func_names[func_count] = func_name;
        func_return_types[func_count] = return_type;
        func_param_types[func_count] = params;
        func_param_counts[func_count] = param_count;
        func_count++;

        // 可选的分号
        if (p->lex.current.type == TOK_SEMI) {
            lexer_next(&p->lex);
        }
    }

    // 期望 '}'
    if (!consume(p, TOK_RBRACE, "期望 '}' 结束 clib 定义")) {
        for (int i = 0; i < func_count; i++) {
            free(func_names[i]);
            type_free(func_return_types[i]);
            for (int j = 0; j < func_param_counts[i]; j++) {
                type_free(func_param_types[i][j]);
            }
            free(func_param_types[i]);
        }
        free(func_names);
        free(func_return_types);
        free(func_param_types);
        free(func_param_counts);
        free(clib_name);
        return NULL;
    }

    // 创建 clib 定义 AST 节点
    Ast* ast = ast_new(AST_CLIB_DEF, line);
    ast->u.clib_def.name = clib_name;
    ast->u.clib_def.func_names = func_names;
    ast->u.clib_def.func_return_types = func_return_types;
    ast->u.clib_def.func_param_types = func_param_types;
    ast->u.clib_def.func_param_counts = func_param_counts;
    ast->u.clib_def.func_count = func_count;
    ast->u.clib_def.ref.kind = SYM_CLIB;
    ast->u.clib_def.ref.index = -1;
    ast->u.clib_def.ref.name = strdup(clib_name);
    ast->u.clib_def.ref.type_kind = TYPE_CLIB;

    return ast;
}

// ============================================================================
// cfunc 声明解析（C 回调函数签名）
// 语法: cfunc Name(param_type param_name, ...): return_type
// ============================================================================
Ast* parse_cfunc_stmt(Parser* p) {
    int line = p->lex.current.line;
    lexer_next(&p->lex); // 消费 'cfunc'

    // 期望 cfunc 名称
    if (p->lex.current.type != TOK_IDENT) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望 cfunc 名称");
        return NULL;
    }

    char* cfunc_name = copy_string(p->lex.current.text, p->lex.current.len);
    lexer_next(&p->lex);

    // 期望 '('
    if (!consume(p, TOK_LPAREN, "期望 '(' 开始参数列表")) {
        free(cfunc_name);
        return NULL;
    }

    // 解析参数列表
    int param_cap = 4;
    TypeInfo** param_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * param_cap);
    char** param_names = (char**)malloc(sizeof(char*) * param_cap);
    int param_count = 0;

    while (p->lex.current.type != TOK_RPAREN && p->lex.current.type != TOK_EOF) {
        if (p->lex.current.type == TOK_COMMA) {
            lexer_next(&p->lex);
            continue;
        }

        // 解析参数类型
        TypeInfo* ptype = parse_type(p);
        if (!ptype) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "cfunc 期望参数类型");
            break;
        }

        // 解析参数名
        char* pname = NULL;
        if (p->lex.current.type == TOK_IDENT) {
            pname = copy_string(p->lex.current.text, p->lex.current.len);
            lexer_next(&p->lex);
        }

        // 扩容
        if (param_count >= param_cap) {
            param_cap *= 2;
            param_types = (TypeInfo**)realloc(param_types, sizeof(TypeInfo*) * param_cap);
            param_names = (char**)realloc(param_names, sizeof(char*) * param_cap);
        }
        param_types[param_count] = ptype;
        param_names[param_count] = pname;
        param_count++;
    }

    // 期望 ')'
    if (p->lex.current.type == TOK_RPAREN) {
        lexer_next(&p->lex);
    } else {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望 ')' 结束参数列表");
    }

    // 解析返回类型: ': return_type'
    TypeInfo* return_type = NULL;
    if (p->lex.current.type == TOK_COLON) {
        lexer_next(&p->lex);
        return_type = parse_type(p);
        if (!return_type) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "cfunc 期望返回类型");
        }
        // void 返回类型处理
        if (return_type && return_type->kind == TYPE_STRUCT && return_type->struct_name &&
            strcmp(return_type->struct_name, "void") == 0) {
            type_free(return_type);
            return_type = type_new(TYPE_NULL);  // TYPE_NULL 表示 void 返回
        }
    }

    // 可选的分号
    if (p->lex.current.type == TOK_SEMI) {
        lexer_next(&p->lex);
    }

    // 创建 cfunc 声明 AST 节点
    Ast* ast = ast_new(AST_CFUNC_DECL, line);
    ast->u.cfunc_decl.name = cfunc_name;
    ast->u.cfunc_decl.param_types = param_types;
    ast->u.cfunc_decl.param_names = param_names;
    ast->u.cfunc_decl.param_count = param_count;
    ast->u.cfunc_decl.return_type = return_type;
    ast->u.cfunc_decl.ref.kind = SYM_CFUNC;
    ast->u.cfunc_decl.ref.index = -1;
    ast->u.cfunc_decl.ref.name = strdup(cfunc_name);
    ast->u.cfunc_decl.ref.type_kind = TYPE_CFUNC;

    return ast;
}

// ============================================================================
// 编译期常量表达式求值（用于 enum 成员值）
// 支持：整数字面量、十六进制(0x)、二进制(0b)、加减乘除模、位运算(| & ^ << >>)
// ============================================================================

// 前向声明
static int64_t eval_const_expr(Ast* expr, int* ok);

// enum 成员引用上下文（用于在解析 enum 成员值时引用先前定义的成员）
static char** g_enum_member_names = NULL;
static int64_t* g_enum_member_values = NULL;
static int g_enum_member_count = 0;

static int64_t eval_const_expr(Ast* expr, int* ok) {
    *ok = 1;
    if (!expr) { *ok = 0; return 0; }

    switch (expr->kind) {
        case AST_NUM:
            if (expr->u.num.is_bigint && expr->u.num.bigint_str) {
                return (int64_t)strtoll(expr->u.num.bigint_str, NULL, 0);
            }
            return (int64_t)expr->u.num.value;

        case AST_VAR: {
            // 支持 enum 成员引用（如 ALL = READ | WRITE 中的 READ 和 WRITE）
            if (g_enum_member_names && g_enum_member_count > 0) {
                for (int i = 0; i < g_enum_member_count; i++) {
                    if (strcmp(g_enum_member_names[i], expr->u.var.name) == 0) {
                        return g_enum_member_values[i];
                    }
                }
            }
            *ok = 0;
            return 0;
        }

        case AST_UNARY: {
            int64_t val = eval_const_expr(expr->u.unary.operand, ok);
            if (!*ok) return 0;
            switch (expr->u.unary.op) {
                case TOK_MINUS: return -val;
                case TOK_PLUS:  return val;
                case TOK_BITNOT: return ~val;
                case TOK_NOT:   return !val;
                default: *ok = 0; return 0;
            }
        }

        case AST_BINOP: {
            int64_t left = eval_const_expr(expr->u.binop.l, ok);
            if (!*ok) return 0;
            int64_t right = eval_const_expr(expr->u.binop.r, ok);
            if (!*ok) return 0;
            switch (expr->u.binop.op) {
                case TOK_PLUS:    return left + right;
                case TOK_MINUS:   return left - right;
                case TOK_STAR:    return left * right;
                case TOK_SLASH:   return right != 0 ? left / right : 0;
                case TOK_MOD:   return right != 0 ? left % right : 0;
                case TOK_BITOR:   return left | right;
                case TOK_BITAND:  return left & right;
                case TOK_BITXOR:  return left ^ right;
                case TOK_SHL:    return left << right;
                case TOK_SHR:    return left >> right;
                default: *ok = 0; return 0;
            }
        }

        default:
            *ok = 0;
            return 0;
    }
}

// ============================================================================
// 供外部调用者（符号表扫描器）复用的常量表达式求值入口
// ============================================================================
// 为什么需要它：符号表扫描器是**纯文本**扫描，不能自己建 AST，但 enum 成员值必须在扫描阶段
// 定下来（跨模块 `use mod.E` 与模块限定访问都取自这里）。历史上它为此复刻了一整套词法 +
// 递归下降求值器，语义靠手工与解析器维持对齐 —— 反复漂移且都是**静默错值**
// （`0b`、`not`、除零，每次都只在 use 路径错）。现在它直接调这里：词法与语法都是语言本身的
// 那一套，不再有第二份实现（见 LenoDocsSrc/site/单一事实来源与重复实现收敛.html 的 Phase 1）。
//
// 约定：
//   - text 必须是 NUL 结尾的稳定缓冲区（内部复制一份给 Lexer，调用方缓冲区的生命周期无关）；
//   - names/values/count 是"先前成员"引用上下文，可为空；
//   - 成功返回 1 并写 *out；失败返回 0（*out 不动）且**不产生任何诊断** ——
//     调用方按"无显式值"宽松处理，该报的错留给模块自身编译时的 parse_enum_stmt；
//   - "成功"的判定：整段文本被消费光（到达 EOF）且解析/求值全程无错误（与旧扫描器求值器
//     的"必须到 '\0' 且 ok"等价）。
int parser_eval_const_expr_text(const char* text, char** names, int64_t* values,
                                int count, int64_t* out) {
    if (!text || !out) return 0;

    size_t n = strlen(text);
    char* src = (char*)malloc(n + 1);
    if (!src) return 0;
    memcpy(src, text, n + 1);

    // 诊断静默化：这里是在读"别人的模块"，失败不该记到当前文件头上
    error_silence_begin();

    // 成员引用上下文：保存 → 设置 → 恢复（本函数可重入）
    char** saved_names = g_enum_member_names;
    int64_t* saved_values = g_enum_member_values;
    int saved_count = g_enum_member_count;
    g_enum_member_names = names;
    g_enum_member_values = values;
    g_enum_member_count = count;

    int ok = 0;
    int64_t result = 0;
    Parser p;
    parser_init(&p, src);
    Ast* expr = parse_expression(&p);
    if (expr) {
        int eval_ok = 0;
        int64_t v = eval_const_expr(expr, &eval_ok);
        // 必须整段消费光：`1 + (2` 这类残句不能因为"解析出了前缀"就算成功
        if (eval_ok && p.lex.current.type == TOK_EOF) {
            result = v;
            ok = 1;
        }
        ast_free(expr);
    }
    parser_free(&p);

    g_enum_member_names = saved_names;
    g_enum_member_values = saved_values;
    g_enum_member_count = saved_count;

    // 解析期间只要报过任何错，这次求值就不可信
    int silenced_errors_count = error_silence_end();
    free(src);
    if (silenced_errors_count > 0) ok = 0;

    if (ok) *out = result;
    return ok;
}

// ============================================================================
// enum 定义解析
// ============================================================================

Ast* parse_enum_stmt(Parser* p) {
    int line = p->lex.current.line;
    lexer_next(&p->lex); // 消费 'enum'

    // 期望 enum 名称
    if (p->lex.current.type != TOK_IDENT) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望 enum 名称");
        return NULL;
    }

    char* enum_name = copy_string(p->lex.current.text, p->lex.current.len);
    lexer_next(&p->lex);

    // ★ 2026-11-10（泛型载荷 enum，步 1/3）：解析可选的类型参数 `enum Result[T] { … }`。
    //   与 struct / func / face 走**同一套擦除模型**：类型系统记住实参，运行期只有一份
    //   同名定义（载荷槽里跟类型参数同名的类型转成 TYPE_GENERIC_PARAM，见下面的
    //   convert_to_generic_params 调用）。
    char** type_params = NULL;
    int type_param_count = 0;
    if (p->lex.current.type == TOK_LBRACKET) {
        lexer_next(&p->lex);  // 跳过 '['
        int tp_capacity = 8;
        type_params = (char**)malloc(sizeof(char*) * (size_t)tp_capacity);
        do {
            if (type_param_count >= tp_capacity) {
                tp_capacity *= 2;
                type_params = (char**)realloc(type_params, sizeof(char*) * (size_t)tp_capacity);
            }
            if (p->lex.current.type != TOK_IDENT) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                                 "期望类型参数名（如 `enum Result[T]`）");
                break;
            }
            type_params[type_param_count] = copy_string(p->lex.current.text, p->lex.current.len);
            parser_check_dup_type_param(type_params, type_param_count,
                                        p->lex.current.line, p->lex.current.column);
            type_param_count++;
            lexer_next(&p->lex);
        } while (match(p, TOK_COMMA));
        consume(p, TOK_RBRACKET, "期望 ']' 结束泛型参数列表");
    }

    // 期望 '{'
    if (!consume(p, TOK_LBRACE, "期望 '{' 开始 enum 定义")) {
        for (int i = 0; i < type_param_count; i++) free(type_params[i]);
        free(type_params);
        free(enum_name);
        return NULL;
    }

    // 动态数组存储成员
    char** member_names = NULL;
    int64_t* member_values = NULL;
    int member_count = 0;
    int member_capacity = 8;

    member_names = (char**)malloc(sizeof(char*) * member_capacity);
    member_values = (int64_t*)malloc(sizeof(int64_t) * member_capacity);
    // ★ 2026-11-10（P4，步 1）：带载荷成员的语法槽位（老写法下恒为 NULL/0）
    char*** member_param_names = (char***)calloc((size_t)member_capacity, sizeof(char**));
    TypeInfo*** member_param_types = (TypeInfo***)calloc((size_t)member_capacity, sizeof(TypeInfo**));
    int* member_param_counts = (int*)calloc((size_t)member_capacity, sizeof(int));
    // ★ 2026-11-10：**是否写了括号**（`stop()` 是合法的零参数变体，`stop` 是老 int 常量成员）
    int* member_payload_flags = (int*)calloc((size_t)member_capacity, sizeof(int));
    int saw_payload = 0;      // 是否出现过带载荷成员（用于"混用"检查，见下方收尾）
    int saw_plain = 0;        // 是否出现过不带载荷成员

    int64_t next_auto_value = 0; // 下一个自动分配的值

    // 解析成员列表
    while (p->lex.current.type != TOK_RBRACE && p->lex.current.type != TOK_EOF) {
        // ★ 2026-11-15：**同一行的成员之间必须有显式分隔符**（`;` 或 `,`），否则必须换行。
        //   设计口径：换行 = 分隔；同一行 = 写 `;`（与 var 声明的"声明语句后期望换行或 ';'"同一条）。
        //   此前成员之间**空白也算分隔** ⇒ `enum Msg { a(int x) b(int y) }` 能编过，
        //   与设计不一致（用户 2026-11-15 指出）。这里记下成员起始行，收尾时比对。
        int member_line = p->lex.current.line;

        // 检查是否是注释（跳过）
        if (p->lex.current.type == TOK_ERROR) {
            lexer_next(&p->lex);
            continue;
        }

        // 期望成员名
        if (p->lex.current.type != TOK_IDENT) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望 enum 成员名称");
            break;
        }

        char* member_name = copy_string(p->lex.current.text, p->lex.current.len);
        lexer_next(&p->lex);

        // ★ 2026-11-10（P4，步 1）：**带载荷成员**的语法 `name(type a, type b)`
        //   · 只解析形状，语义阶段才决定怎么降级（见 LenoDocsSrc/site/enum载荷_设计草案.html）
        //   · 老写法 `name` / `name = 3` 完全不经过这里 ⇒ 行为零变化
        char** pnames = NULL;
        TypeInfo** ptypes = NULL;
        int pcount = 0;
        int has_parens = 0;          // `stop()` 与 `stop` 的区别就在这一位
        if (p->lex.current.type == TOK_LPAREN) {
            has_parens = 1;
            lexer_next(&p->lex);        // '('
            int pcap = 4;
            pnames = (char**)malloc(sizeof(char*) * (size_t)pcap);
            ptypes = (TypeInfo**)malloc(sizeof(TypeInfo*) * (size_t)pcap);
            while (p->lex.current.type != TOK_RPAREN && p->lex.current.type != TOK_EOF) {
                TypeInfo* ptype = parse_type(p);
                if (!ptype) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                                     "期望 enum 成员参数的类型");
                    break;
                }
                if (p->lex.current.type != TOK_IDENT) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                                     "期望 enum 成员参数名（写成 `类型 名字`）");
                    type_free(ptype);
                    break;
                }
                if (pcount >= pcap) {
                    pcap *= 2;
                    pnames = (char**)realloc(pnames, sizeof(char*) * (size_t)pcap);
                    ptypes = (TypeInfo**)realloc(ptypes, sizeof(TypeInfo*) * (size_t)pcap);
                }
                pnames[pcount] = copy_string(p->lex.current.text, p->lex.current.len);
                ptypes[pcount] = ptype;
                pcount++;
                lexer_next(&p->lex);    // 参数名
                if (p->lex.current.type == TOK_COMMA) { lexer_next(&p->lex); continue; }
                break;
            }
            if (!consume(p, TOK_RPAREN, "期望 ')' 结束 enum 成员参数表")) {
                // 解析失败：已分配的参数名/类型照常挂在成员上，后续由语义阶段报错
                // （不要在这里 free：成员数组还没落地，统一走 ast_free）
            }
        }

        int64_t member_value = next_auto_value;

        // 检查是否有显式值: member = value
        if (p->lex.current.type == TOK_EQ) {
            lexer_next(&p->lex); // 消费 '='

            // 解析常量表达式（支持 0x200000 + 0x0C 等表达式）
            Ast* expr = parse_expression(p);
            if (!expr) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "enum 成员值表达式解析失败");
                free(member_name);
                break;
            }
            // 设置 enum 成员引用上下文，允许后续成员引用先前定义的成员
            g_enum_member_names = member_names;
            g_enum_member_values = member_values;
            g_enum_member_count = member_count;
            int eval_ok = 0;
            int64_t val = eval_const_expr(expr, &eval_ok);
            if (!eval_ok) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "enum 成员显式值必须是编译期整数常量表达式");
                free(member_name);
                ast_free(expr);
                // ★ 2026-12-02（parser 造错）：错误恢复 —— 跳到本成员的 ';' / '}' / EOF。
                //   此前直接 break ⇒ `enum E { A = "x"; B = 2 }` 停在 ';'，后面的成员全被
                //   外层当成"期望 '}'"的残渣，再刷两三条无关错误，盖住真因。
                while (p->lex.current.type != TOK_SEMI &&
                       p->lex.current.type != TOK_RBRACE &&
                       p->lex.current.type != TOK_EOF) {
                    lexer_next(&p->lex);
                }
                if (p->lex.current.type == TOK_SEMI) lexer_next(&p->lex);
                // 该成员没有落地（成员数组不会接管这些）⇒ 就地释放，避免错误路径泄漏
                if (pnames) {
                    for (int pi = 0; pi < pcount; pi++) free(pnames[pi]);
                    free(pnames);
                }
                if (ptypes) {
                    for (int pi = 0; pi < pcount; pi++) type_free(ptypes[pi]);
                    free(ptypes);
                }
                // 清除 enum 成员引用上下文
                g_enum_member_names = NULL;
                g_enum_member_values = NULL;
                g_enum_member_count = 0;
                continue;
            }
            member_value = val;
            ast_free(expr);
            // 清除 enum 成员引用上下文
            g_enum_member_names = NULL;
            g_enum_member_values = NULL;
            g_enum_member_count = 0;
        }

        // 扩容检查
        if (member_count >= member_capacity) {
            member_capacity *= 2;
            member_names = (char**)realloc(member_names, sizeof(char*) * member_capacity);
            member_values = (int64_t*)realloc(member_values, sizeof(int64_t) * member_capacity);
            member_param_names = (char***)realloc(member_param_names,
                                                   sizeof(char**) * (size_t)member_capacity);
            member_param_types = (TypeInfo***)realloc(member_param_types,
                                                      sizeof(TypeInfo**) * (size_t)member_capacity);
            member_param_counts = (int*)realloc(member_param_counts,
                                                sizeof(int) * (size_t)member_capacity);
            member_payload_flags = (int*)realloc(member_payload_flags,
                                                 sizeof(int) * (size_t)member_capacity);
            // realloc 出来的尾巴未初始化 ⇒ 清零，否则 ast_free 会读到垃圾指针
            memset(&member_param_names[member_count], 0,
                   sizeof(char**) * (size_t)(member_capacity - member_count));
            memset(&member_param_types[member_count], 0,
                   sizeof(TypeInfo**) * (size_t)(member_capacity - member_count));
            memset(&member_param_counts[member_count], 0,
                   sizeof(int) * (size_t)(member_capacity - member_count));
            memset(&member_payload_flags[member_count], 0,
                   sizeof(int) * (size_t)(member_capacity - member_count));
        }

        member_names[member_count] = member_name;
        member_values[member_count] = member_value;
        member_param_names[member_count] = pnames;
        member_param_types[member_count] = ptypes;
        member_param_counts[member_count] = pcount;
        member_payload_flags[member_count] = has_parens;
        // ⚠ 判据是"写了括号"，不是"参数个数 > 0" —— `stop()` 是合法的零参数变体
        if (has_parens) saw_payload = 1; else saw_plain = 1;
        member_count++;

        // 下一个自动分配的值为当前值 + 1
        //   ★ 2026-10-30：成员值用 int64_t，显式写 9223372036854775807（或更大，已被
        //   strtoll 饱和到 INT64_MAX）再跟一个自动递增成员时，`+1` 是有符号溢出（UB，
        //   UBSAN 实测）。与"大整数饱和到 INT64_MAX"的既有口径保持一致：饱和，不回绕。
        if (member_value >= INT64_MAX) {
            next_auto_value = INT64_MAX;
        } else {
            next_auto_value = member_value + 1;
        }

        // 可选的分隔符：分号。
        // ★ 2026-11-15（用户确认口径）：enum **成员之间**只认 `;` 或换行。
        //   逗号是"声明列表"的分隔符（`int a, b, c` / `struct S { int a, b }` ——
        //   同一个类型、同一条声明），而 enum 每个成员是**独立声明** ⇒ 用 `;`。
        //   此前为了与模块扫描器（scan_enum.inc 支持逗号）对齐而放行逗号，
        //   但两套分隔符并存会让"是不是漏写了什么"看不出来；这里给出定向报错。
        int had_separator = 0;
        if (p->lex.current.type == TOK_COMMA) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "enum 成员之间用 ';' 分隔（不是 ','）—— 逗号只用于 `int a, b, c` 这类"
                "**同一类型的多名字声明**；也可以每个成员写一行");
            lexer_next(&p->lex);      // 吃掉逗号，继续解析后面的成员（错误恢复）
            had_separator = 1;
        } else if (p->lex.current.type == TOK_SEMI) {
            lexer_next(&p->lex);
            had_separator = 1;
        }

        // ★ 2026-11-15：没有显式分隔符，且下一个成员还在**同一行** ⇒ 报错（不是静默接受）
        if (!had_separator &&
            p->lex.current.type != TOK_RBRACE && p->lex.current.type != TOK_EOF &&
            p->lex.current.line == member_line) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "同一行的 enum 成员之间必须用 ';' 分隔（或者换行）—— "
                "如 `enum E { A; B }`，或每行写一个成员；只写空格不算分隔");
        }
    }

    // 期望 '}'
    if (!consume(p, TOK_RBRACE, "期望 '}' 结束 enum 定义")) {
        // 清理已分配的内存
        for (int i = 0; i < member_count; i++) {
            free(member_names[i]);
        }
        free(member_names);
        free(member_values);
        free(enum_name);
        return NULL;
    }

    // ★ 2026-10-24：enum 成员**重名检查**
    //   `enum Color { red red blue }` 原来编译通过、无任何提示，而 Color.red 得到 0、
    //   blue 得到 2 —— 后者静默覆盖前者，值还错位了（另一 AI 的第三轮测试报告发现）。
    //   ⚠ 显式值相同（`A = 41, B = 41`）是**别名**，合法，不在检查范围（只查名字）。
    for (int i = 0; i < member_count; i++) {
        for (int j = 0; j < i; j++) {
            if (member_names[i] && member_names[j] &&
                strcmp(member_names[i], member_names[j]) == 0) {
                error_add_at_fmt(ERR_SEMANTIC, line, 1,
                    "enum '%s' 存在重复成员 '%s'（成员 %d 与成员 %d 同名）",
                    enum_name ? enum_name : "?", member_names[i], j + 1, i + 1);
                break;
            }
        }
    }

    // ★ 2026-11-10（P4）：**不许混用**"带载荷"与"不带载荷"成员。
    //   理由（写在设计草案 §2）：混用会让"值是 int"与"值是对象"两种表示并存，
    //   `switch` / `==` / 穷尽性检查的语义立刻分叉 —— 与其定义两套规则，不如直接拒绝。
    if (saw_payload && saw_plain) {
        error_add_at_fmt(ERR_SEMANTIC, line, 1,
            "enum '%s' 混用了带载荷和不带载荷的成员：同一个 enum 里要么每个成员都写参数"
            "（`name(int a)`），要么都不写 —— 混用会让\"值是 int\"和\"值是对象\"两种表示并存，"
            "switch / == / 穷尽性检查都会分叉；请统一，或拆成两个 enum",
            enum_name ? enum_name : "?");
    }

    // ★ 2026-11-10（泛型载荷 enum，步 1/3）：把载荷参数类型里跟类型参数同名的
    //   `T` 从"TYPE_STRUCT + struct_name=T"转成 TYPE_GENERIC_PARAM（与 struct 字段同款，
    //   见 convert_to_generic_params 的说明）。非泛型 enum 这里 count = 0 ⇒ 空转。
    if (type_param_count > 0 && saw_payload) {
        for (int m = 0; m < member_count; m++) {
            TypeInfo** pt = (member_param_types && member_param_types[m])
                                ? member_param_types[m] : NULL;
            if (!pt) continue;
            for (int k = 0; k < member_param_counts[m]; k++) {
                convert_to_generic_params(pt[k], type_params, NULL, type_param_count);
            }
        }
    }

    // 创建 enum 定义 AST 节点
    Ast* ast = ast_new(AST_ENUM_DEF, line);
    ast->u.enum_def.name = enum_name;
    ast->u.enum_def.member_names = member_names;
    ast->u.enum_def.member_values = member_values;
    ast->u.enum_def.member_count = member_count;
    // 类型参数：没有就**不挂**（老 AST 形状不变）
    if (type_param_count > 0) {
        ast->u.enum_def.type_params = type_params;
        ast->u.enum_def.type_param_count = type_param_count;
    } else {
        free(type_params);
        ast->u.enum_def.type_params = NULL;
        ast->u.enum_def.type_param_count = 0;
    }
    // 没有任何带载荷成员时**不挂**这三个数组（保持老 AST 形状，ast_free 也走老路径）
    if (saw_payload) {
        ast->u.enum_def.member_param_names = member_param_names;
        ast->u.enum_def.member_param_types = member_param_types;
        ast->u.enum_def.member_param_counts = member_param_counts;
        ast->u.enum_def.member_payload_flags = member_payload_flags;
    } else {
        free(member_param_names);
        free(member_param_types);
        free(member_param_counts);
        free(member_payload_flags);
        ast->u.enum_def.member_param_names = NULL;
        ast->u.enum_def.member_param_types = NULL;
        ast->u.enum_def.member_param_counts = NULL;
        ast->u.enum_def.member_payload_flags = NULL;
    }

    return ast;
}

// ============================================================================
// extend 声明（2026-11-02，设计见 LenoDocsSrc/site/struct_extend_设计草案.html）
// ----------------------------------------------------------------------------
// 语法：extend [模块名.]StructName { func ... }
//   作用：把 struct 的方法体**搬到别处**（不产生子类型、不改布局、不加字段）。
//   语义层把这里的方法追加进目标 struct 的 methods 数组 ⇒ 调用 / 可见性 / codegen
//   与"写在 struct 里"完全等价 ✓
// ⚠ 顶层一般不允许 `pri`（parser.c 的 case TOK_PRI 直接报错），但 extend 块里的方法
//   等价于 struct 成员 ⇒ 本函数自己吃掉 `pri`，记到 func->is_private（与结构体内部
//   的 `pri func` 同一口径 ✓）
// ⚠ 块内**只认 func**：出现字段/常量会点名报错并跳过那个 token，避免卡住解析 ✓
// ============================================================================
Ast* parse_extend_stmt(Parser* p) {
    int line = p->lex.current.line;
    int start_col = p->lex.current.column;   // `extend` 关键字的列（语义期报错定位用）
    lexer_next(&p->lex);            // 消费 'extend'

    char* module_name = NULL;       // `extend p.Player` 的前缀
    char* type_name = NULL;

    if (p->lex.current.type != TOK_IDENT) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                         "extend 后面要跟结构体名（如 extend Player，或 extend 模块.Player）");
        return NULL;
    }
    char* first = copy_string(p->lex.current.text, p->lex.current.len);
    lexer_next(&p->lex);

    if (p->lex.current.type == TOK_DOT) {
        lexer_next(&p->lex);        // 消费 '.'
        if (p->lex.current.type != TOK_IDENT) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                             "extend %s. 后面期望结构体名", first);
            free(first);
            return NULL;
        }
        module_name = first;
        type_name = copy_string(p->lex.current.text, p->lex.current.len);
        lexer_next(&p->lex);
    } else {
        type_name = first;
    }

    // `extend Box[T]`：类型参数**不写**（2026-11-03）
    //   目标 struct 自己声明了类型参数，方法体里的 T 由它解析（实测 `extend Box { func peek(): T ... }`
    //   对 `Box[T]` 完全可用）。此前这里直接报"后面期望 '{'"⇒ 后面的 `[T]` 被当成新语句，
    //   再级联出一串"期望表达式 / 块没有闭合"（一个写法错误刷 6 种 9 条 ✗）。
    //   ⇒ 吃掉整个 `[...]` 并只报这一条，让后续解析能继续对齐。
    if (p->lex.current.type == TOK_LBRACKET) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                         "extend 后面不用写类型参数（%s 的参数由 struct 定义决定）—— "
                         "改为 `extend %s { ... }`，方法里的类型参数会自动按 struct 的解析",
                         type_name, type_name);
        int depth = 0;
        do {
            if (p->lex.current.type == TOK_LBRACKET) depth++;
            else if (p->lex.current.type == TOK_RBRACKET) depth--;
            lexer_next(&p->lex);
        } while (depth > 0 && p->lex.current.type != TOK_EOF);
    }

    if (p->lex.current.type != TOK_LBRACE) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                         "extend %s 后面期望 '{'（块里只写方法）", type_name);
        free(module_name);
        free(type_name);
        return NULL;
    }
    lexer_next(&p->lex);            // 消费 '{'

    Ast** methods = (Ast**)malloc(sizeof(Ast*) * 8);
    int method_count = 0;
    int method_capacity = 8;

    while (p->lex.current.type != TOK_RBRACE && p->lex.current.type != TOK_EOF) {
        // 修饰符：`pri func` / `export func`（也接受 `pri export func` 这种叠写）。
        // ★ 2026-11-04：此前只认 `pri`，`export func` 会掉进下面的"只能写方法，不能加字段"
        //   ——报错完全指不到真因（明明写的就是方法），而设计文档第 3 节是允许 export 的。
        //   `export` 在这里**没有额外语义**：扩展方法随目标类型一起被导入方看见（符号表
        //   的 extends 段不分 export），接受它只是为了与"写在 struct 里"的写法一致 ✓
        int is_private = 0;
        while (p->lex.current.type == TOK_PRI || p->lex.current.type == TOK_EXPORT) {
            if (p->lex.current.type == TOK_PRI) is_private = 1;
            lexer_next(&p->lex);
        }
        if (p->lex.current.type != TOK_FUNC && p->lex.current.type != TOK_ASYNC) {
            // 只报**一次**：整条语句跳过去（`int y = 2` 逐 token 跳会连报 4 次同样的话 ✗）
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                             "extend 块里只能写方法，不能加字段；字段请写回 struct %s 的定义里", type_name);
            while (p->lex.current.type != TOK_SEMI &&
                   p->lex.current.type != TOK_RBRACE &&
                   p->lex.current.type != TOK_EOF) {
                lexer_next(&p->lex);
            }
            if (p->lex.current.type == TOK_SEMI) lexer_next(&p->lex);   // 吃掉分号
            continue;
        }
        Ast* fn = parse_func_stmt(p);
        if (fn && fn->kind == AST_FUNC_DEF) {
            fn->u.func.is_private = is_private;
            if (method_count >= method_capacity) {
                method_capacity *= 2;
                methods = (Ast**)realloc(methods, sizeof(Ast*) * method_capacity);
            }
            methods[method_count++] = fn;
        }
    }
    if (p->lex.current.type == TOK_RBRACE) lexer_next(&p->lex);   // 消费 '}'

    Ast* node = ast_new(AST_EXTEND_DEF, line);
    if (!node) {
        free(module_name);
        free(type_name);
        free(methods);
        return NULL;
    }
    node->u.extend_def.module_name = module_name;
    node->u.extend_def.type_name = type_name;
    node->u.extend_def.methods = methods;
    node->u.extend_def.method_count = method_count;
    node->u.extend_def.line = line;
    // ast_new 的 column 取的是**解析完块之后**的当前列（指向 `}` 之后）⇒ 显式改回 `extend`
    //   关键字的列，语义期（如"目标不是 struct"）报错落点才准
    node->column = start_col;
    return node;
}
