#include "parser_internal.h"

// 判断 token 类型是否可能是泛型类型参数的起始 token
// 包括明确的类型关键字和标识符（可能是自定义 struct 名）
static int is_generic_type_start_token(LenoTokenType type) {
    switch (type) {
        case TOK_INT_TYPE: case TOK_FLOAT_TYPE: case TOK_STRING_TYPE:
        case TOK_BOOL_TYPE: case TOK_ANY_TYPE: case TOK_PTR_TYPE:
        case TOK_ARRAY_TYPE: case TOK_DICT_TYPE:
        case TOK_FILE_TYPE:
        case TOK_SOCKET_TYPE:
        case TOK_ATOMIC_TYPE:
        case TOK_CHANNEL_TYPE:
        case TOK_THREAD_TYPE:
        case TOK_FUTURE_TYPE:
        case TOK_IDENT:
            return 1;
        default:
            return 0;
    }
}

// ============================================================================
// 前向声明
// ============================================================================

static Ast* parse_anon_func(Parser* p);
static Ast* parse_new(Parser* p);
static Ast* parse_addr_of(Parser* p);
static Ast* parse_arrow_infix(Parser* p, Ast* left);   // 箭头函数：`x => expr`（C2）

// ============================================================================
// Pratt 规则表 - 定义每个 token 的前缀/中缀解析器和优先级
// ============================================================================

static ParseRule rules[] = {
    [TOK_LPAREN]    = {parse_grouping, parse_call,   PREC_CALL},
    [TOK_RPAREN]    = {NULL,     NULL,   PREC_NONE},
    [TOK_LBRACE]    = {parse_dict,     NULL,   PREC_NONE},
    [TOK_RBRACE]    = {NULL,     NULL,   PREC_NONE},
    [TOK_LBRACKET]  = {parse_array,    parse_index,   PREC_CALL},
    [TOK_RBRACKET]  = {NULL,     NULL,   PREC_NONE},
    [TOK_DOT]       = {NULL,     parse_dot,   PREC_CALL},
    [TOK_QUESTION_DOT] = {NULL, parse_safe_dot, PREC_CALL},
    [TOK_COMMA]     = {NULL,     NULL,   PREC_NONE},
    [TOK_COLON]     = {NULL,     NULL,   PREC_NONE},
    [TOK_MINUS]     = {parse_unary,    parse_binary, PREC_TERM},
    [TOK_PLUS]      = {NULL,     parse_binary, PREC_TERM},
    [TOK_INC]       = {parse_prefix_inc_dec, parse_postfix_inc_dec, PREC_POSTFIX},
    [TOK_DEC]       = {parse_prefix_inc_dec, parse_postfix_inc_dec, PREC_POSTFIX},
    [TOK_PLUSEQ]    = {NULL,     parse_assignment, PREC_ASSIGNMENT},
    [TOK_MINUSEQ]   = {NULL,     parse_assignment, PREC_ASSIGNMENT},
    [TOK_STAREQ]    = {NULL,     parse_assignment, PREC_ASSIGNMENT},
    [TOK_SLASHEQ]   = {NULL,     parse_assignment, PREC_ASSIGNMENT},
    [TOK_MODEQ]     = {NULL,     parse_assignment, PREC_ASSIGNMENT},
    [TOK_BITANDEQ]  = {NULL,     parse_assignment, PREC_ASSIGNMENT},
    [TOK_BITOREQ]   = {NULL,     parse_assignment, PREC_ASSIGNMENT},
    [TOK_BITXOREQ]  = {NULL,     parse_assignment, PREC_ASSIGNMENT},
    [TOK_SHLEQ]     = {NULL,     parse_assignment, PREC_ASSIGNMENT},
    [TOK_SHREQ]     = {NULL,     parse_assignment, PREC_ASSIGNMENT},
    [TOK_USHREQ]    = {NULL,     parse_assignment, PREC_ASSIGNMENT},  // >>>=
    [TOK_COALESCE_ASSIGN] = {NULL, parse_assignment, PREC_ASSIGNMENT},  // 空值合并赋值（B1）
    // 箭头函数（C2）：`x => expr`。**必须**挂在 PREC_ASSIGNMENT 这一档 ——
    //   `if x is T => v` / `case is A => v` 里的 `is` 是 PREC_IN（更高）⇒ 解析到
    //   AST_TYPE_CHECK 就停在这一档；此时 parse_arrow_infix 发现 left 不是裸变量、
    //   原样返回不消费 ⇒ `=>` 留着给 if/switch 的绑定语法 ✓
    [TOK_FAT_ARROW] = {NULL, parse_arrow_infix, PREC_ASSIGNMENT},
    [TOK_SEMI]      = {NULL,     NULL,   PREC_NONE},
    [TOK_SLASH]     = {NULL,     parse_binary, PREC_FACTOR},
    [TOK_STAR]      = {NULL,     parse_binary, PREC_FACTOR},
    [TOK_MOD]       = {NULL,     parse_binary, PREC_FACTOR},
    [TOK_BITAND]    = {parse_addr_of, parse_binary, PREC_BITAND},
    [TOK_BITOR]     = {NULL,     parse_binary, PREC_BITOR},
    [TOK_BITXOR]    = {NULL,     parse_binary, PREC_BITXOR},
    [TOK_BITNOT]    = {parse_unary, NULL,       PREC_NONE},
    [TOK_SHL]       = {NULL,     parse_binary, PREC_SHIFT},
    [TOK_SHR]       = {NULL,     parse_binary, PREC_SHIFT},
    [TOK_USHR]      = {NULL,     parse_binary, PREC_SHIFT},  // >>>
    [TOK_EQ]        = {NULL,     parse_assignment, PREC_ASSIGNMENT},
    [TOK_EQEQ]      = {NULL,     parse_binary, PREC_EQUALITY},
    [TOK_NEQ]       = {NULL,     parse_binary, PREC_EQUALITY},
    [TOK_LT]        = {NULL,     parse_binary, PREC_COMPARISON},
    [TOK_GT]        = {NULL,     parse_binary, PREC_COMPARISON},
    [TOK_LE]        = {NULL,     parse_binary, PREC_COMPARISON},
    [TOK_GE]        = {NULL,     parse_binary, PREC_COMPARISON},
    [TOK_IDENT]     = {parse_identifier_expr, parse_call,   PREC_CALL},
    [TOK_STRING]        = {parse_string,        NULL,   PREC_NONE},
    [TOK_INTERP_STRING] = {parse_interp_string, NULL,   PREC_NONE},
    [TOK_RAW_STRING]    = {parse_raw_string,    NULL,   PREC_NONE},
    [TOK_NUM]           = {parse_number,        NULL,   PREC_NONE},
    [TOK_AND]       = {NULL,     parse_binary, PREC_AND},
    [TOK_OR]        = {NULL,     parse_binary, PREC_OR},
    [TOK_NULL_COALESCE] = {NULL, parse_binary, PREC_NULL_COALESCE},
    [TOK_NOT]       = {parse_unary,    NULL,   PREC_NONE},
    [TOK_AWAIT]     = {parse_await,    NULL,   PREC_NONE},
    [TOK_IS]        = {NULL,     parse_type_check, PREC_IN},
    [TOK_AS]        = {NULL,     parse_as_cast,    PREC_AS},
    [TOK_IN]        = {NULL,     parse_binary, PREC_IN},
    [TOK_NOT_IN]    = {NULL,     parse_binary, PREC_IN},
    [TOK_TRUE]      = {parse_literal,  NULL,   PREC_NONE},
    [TOK_FALSE]     = {parse_literal,  NULL,   PREC_NONE},
    [TOK_NULL]      = {parse_literal,  NULL,   PREC_NONE},
    [TOK_IF]        = {parse_if_expr,    NULL,   PREC_NONE},  // if 表达式
    [TOK_FUNC]      = {parse_anon_func,  NULL,   PREC_NONE},  // 匿名函数表达式
    [TOK_NEW]       = {parse_new,        NULL,   PREC_NONE},  // new StructName() struct 实例化
    [TOK_EOF]       = {NULL,     NULL,   PREC_NONE},
    // 类型关键字 - 只在语句解析中使用，不在表达式解析中使用
    [TOK_INT_TYPE]       = {NULL,     NULL,   PREC_NONE},
    [TOK_FLOAT_TYPE]     = {NULL,     NULL,   PREC_NONE},
    [TOK_STRING_TYPE] = {NULL,   NULL,   PREC_NONE},
    [TOK_BOOL_TYPE] = {NULL,     NULL,   PREC_NONE},
    [TOK_ARRAY_TYPE] = {NULL,    NULL,   PREC_NONE},
    [TOK_DICT_TYPE] = {NULL,     NULL,   PREC_NONE},
    // [TOK_BINT]      = {NULL,     NULL,   PREC_NONE},  // 已移除
    // 错误 token - 用于错误恢复
    [TOK_ERROR]     = {NULL,     NULL,   PREC_NONE},
};

// 获取指定 token 类型的解析规则
ParseRule* get_rule(LenoTokenType type) {
    return &rules[type];
}

// ============================================================================
// 核心表达式解析 - Pratt 解析器
// ============================================================================

// 表达式解析入口
Ast* parse_expression(Parser* p) {
    return parse_precedence(p, PREC_ASSIGNMENT);
}

// 解析调用级别的表达式（用于赋值左侧目标，不包括赋值运算符）
Ast* parse_call_expression(Parser* p) {
    return parse_precedence(p, PREC_CALL);
}

// ★ 2026-11-22（压测）：表达式递归入口加**深度守卫** —— 20000 项 `1+1+…` 这类长链
//   会把编译器的栈打爆（0xC0000000FD 级崩溃）；到上限改为报「语法嵌套过深」并返回占位节点。
static Ast* parse_precedence_impl(Parser* p, Precedence precedence);

Ast* parse_precedence(Parser* p, Precedence precedence) {
    if (!parse_nest_enter(p, "表达式")) {
        // 同 parse_statement：超限时必须消耗一个 token，否则外层会原地重试同一个符号
        Ast* ph = ast_new(AST_NULL, p->lex.current.line);
        if (p->lex.current.type != TOK_EOF) lexer_next(&p->lex);
        return ph;
    }
    Ast* r = parse_precedence_impl(p, precedence);
    parse_nest_leave(p);
    return r;
}

// Pratt 表达式解析核心函数
static Ast* parse_precedence_impl(Parser* p, Precedence precedence) {
    LenoTokenType type = p->lex.current.type;
    ParseRule* rule = get_rule(type);
    
    // 没有前缀解析器，报错并消费错误 token 后返回 NULL
    // 消费 token 确保高级别错误恢复不会重复遇到同一个无法解析的 token
    if (!rule->prefix) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望表达式");
        if (p->lex.current.type != TOK_EOF) {
            lexer_next(&p->lex);
        }
        return NULL;
    }
    
    // 解析前缀表达式
    Ast* left = rule->prefix(p);
    
    // 处理中缀表达式（根据优先级）
    //   ★ 2026-11-22（压测）：**长二元链上限** —— `1+1+…`（2 万项）解析本身是**循环**、
    //   不会把解析器递归压深，但产出的 AST 是**左深 2 万层** ⇒ 随后的语义遍历 / 代码生成 /
    //   `ast_free` 都会栈溢出（实测 `0xC00000FD`，编译进程直接崩，用户只看到"编译器挂了"）。
    //   ⇒ 在这里就截断：超过上限报一条错并停止加长，后面的阶段就看不到超深 AST ✓
    int chain = 0;
    while (precedence <= get_rule(p->lex.current.type)->precedence) {
        if (++chain > 400) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "表达式过长（同一表达式的二元运算超过 400 项）—— 请拆成多个中间变量，"
                "或用循环累加；再长的链会让编译器的递归栈吃不消（有意的硬上限）");
            break;
        }
        type = p->lex.current.type;
        rule = get_rule(type);
        // 如果没有中缀解析器，退出循环
        if (!rule->infix) break;
        // 注意：infix 解析器会自己消费操作符
        Ast* new_left = rule->infix(p, left);
        // 如果 infix 解析器没有消费任何 token（返回原 left），则退出循环
        if (new_left == left) break;
        left = new_left;
    }

    // ★ 2026-10-14：`条件 ? a : b`（C/Java/JS 风格三元）⇒ **定向报错 + 给出 Leno 写法**
    //   为什么钉在这里：`?` 在表达式位置**没有中缀规则**（PREC_NONE ⇒ 上面那个 while
    //   压根不进入），于是外层只会报「期望 ';'」「期望 ')'」这类**指不出真因**的话 ✗ ——
    //   而写惯 C/Java/JS 的人第一反应就是 `a ? b : c`（用户提出 ✓）。
    //   `?` 在 Leno 里另有三个**合法**用途，都不会走到这里：
    //     · **类型位置**的 `Type?`（由 parse_type 内部消费 ✓）
    //     · `?.` 安全访问 / `??` 空合并（**是不同的 token** ✓）
    //   ⇒ 走到这里的 `TOK_QUESTION` 只可能是"想写三元" ✓
    //   处理：报一条错，然后把 `? expr : expr` **整段吃掉** —— 只报一条，且不把残渣丢给
    //   外层（否则 `:` 与 else 分支会再刷一串级联错误，反而盖住这条真因 ✗）。
    //   返回值照旧是左侧表达式（解析能继续往下走 ✓）。
    if (p->lex.current.type == TOK_QUESTION) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
            "Leno **没有** `条件 ? a : b` 这种三元表达式 ✗ —— 请写成 "
            "`if 条件 then a else b`（多分支可链 `eif`："
            "`if c1 then a eif c2 then b else d`，`then` 是三元表达式的专属标记 ✓）");
        lexer_next(&p->lex);                       // 吃掉 '?'
        Ast* then_branch = parse_expression(p);    // then 分支（丢弃，只为跳过）
        if (then_branch) ast_free(then_branch);
        if (p->lex.current.type == TOK_COLON) {
            lexer_next(&p->lex);                   // 吃掉 ':'
            Ast* else_branch = parse_expression(p);
            if (else_branch) ast_free(else_branch);
        }
        return left;
    }

    return left;
}

// ============================================================================
// 前缀表达式解析器
// ============================================================================

// 解析数字字面量
Ast* parse_number(Parser* p) {
    Ast* ast = ast_new(AST_NUM, p->lex.current.line);
    ast->u.num.value = p->lex.current.num_val;
    ast->u.num.is_bigint = p->lex.current.is_bigint;
    ast->u.num.is_float = p->lex.current.is_float;
    ast->u.num.is_color = p->lex.current.is_color;   // `#RRGGBBAA` 的身份（见 Token.is_color）
    if (p->lex.current.is_bigint && p->lex.current.bigint_str) {
        ast->u.num.bigint_str = copy_string(p->lex.current.bigint_str, strlen(p->lex.current.bigint_str));
    } else {
        ast->u.num.bigint_str = NULL;
    }
    lexer_next(&p->lex);
    return ast;
}

// 解析字符串字面量
Ast* parse_string(Parser* p) {
    Ast* ast = ast_new(AST_STRING, p->lex.current.line);
    int processed_len;
    ast->u.string.value = process_escape_sequences(p->lex.current.text, p->lex.current.len, &processed_len,
                                                    p->lex.current.line, p->lex.current.column);
    ast->u.string.len = processed_len;
    lexer_next(&p->lex);
    return ast;
}

// 解析原始字符串字面量（不处理转义字符，但处理 "" 转义）
Ast* parse_raw_string(Parser* p) {
    Ast* ast = ast_new(AST_STRING, p->lex.current.line);
    // 原始字符串处理 "" 转义
    int raw_len;
    ast->u.string.value = process_raw_string(p->lex.current.text, p->lex.current.len, &raw_len);
    ast->u.string.len = raw_len;
    lexer_next(&p->lex);
    return ast;
}

// ============================================================================
// 插值字符串的格式说明符（C3，2026-11-02）：`$"{x:.2f}"` / `$"{n:d}"` / `$"{n:x}"`
//
// 语法：`{expr:spec}`，spec 直接复用 `format` 的转换子集：
//   `.Nf`（保留 N 位小数）/ `f` / `d` / `x` / `X` / `s` / `e` / `g`，也允许自己写 `%` 开头。
// 脱糖：`format("%" + spec, expr)` —— 不新增 AST 节点，语义/字节码完全复用现成的 format。
//
// 为什么在**词法层**直接扫原文字符：`.2f` 这种 spec 用 token 流没法干净地表达
// （`.` 是 TOK_DOT、`2f` 会被切成数字 + 标识符），而它是纯 ASCII、不含换行，
// 直接按原文扫到 `}` 最省事。扫完把 lexer 的 pos 推到 `}`，再正常取一个 token 即可。
// ============================================================================
// 插值 spec 的**编译期校验**（2026-11-03）：`{x:.2F}` / `{n:y}` / `{n:dd}` 这类手误
//   以前会静默输出垃圾（实测 `{n:y}` ⇒ `%y`、`{pi:.2F}` ⇒ `%F`、`{n:dd}` ⇒ `42d`），
//   数字整个丢掉却一声不吭 —— 正是本项目最忌讳的"看起来对、结果错"。
//
// 合法结构（与 printf 一致）：`[flags][width][.precision]conversion`
//   flags      : `-` `+` 空格 `0` `#`（可重复、任意顺序）
//   width      : 十进制数字
//   precision  : `.` + 十进制数字
//   conversion : 必须属于 **format 实际支持**的那一组（见 src/module/strings/strings.c
//                的 switch：s d i u f e E g G c x X o b t %）
//
// 返回 1 = 合法；0 = 不合法（err 里写原因，调用方再拼成完整提示）。
static int interp_spec_validate(const char* spec, char* err, int errsz) {
    const char* p = spec;
    if (!p || !*p) { snprintf(err, (size_t)errsz, "说明符为空"); return 0; }
    if (*p == '%') p++;                       // 允许自己写 `%` 开头

    // ① flags
    while (*p == '-' || *p == '+' || *p == ' ' || *p == '0' || *p == '#') p++;

    // ② width
    while (*p >= '0' && *p <= '9') p++;

    // ③ precision
    if (*p == '.') {
        p++;
        if (!(*p >= '0' && *p <= '9')) {
            snprintf(err, (size_t)errsz,
                     "`.` 后面要跟数字（如 `.2f` 表示保留两位小数），现在是 `.%c`", *p ? *p : '\0');
            return 0;
        }
        while (*p >= '0' && *p <= '9') p++;
    }

    // ④ conversion
    if (!*p) {
        // ★ 2026-11-04：`{x:%}` 单写一个 % 时，格式化会**不消费表达式**（只输出一个百分号，
        //   x 整个丢掉）⇒ 点明它，并给出正确写法。此前只说"缺少转换符"，用户会以为
        //   % 不是合法转换符（而错误列表里又写着"%% 百分号"，自相矛盾 ✗）。
        if (spec[0] == '%') {
            snprintf(err, (size_t)errsz,
                     "单独的 `%%` 不会消费表达式（只输出一个百分号、表达式被丢弃）—— "
                     "百分号写在 `}` **外面**（只写一个 %%）：`{x}%%` / `{x * 100:.1f}%%`；"
                     "确实只要一个字面百分号、不要表达式时写 `{x:%%%%}`（`%%%%` 是转换符）");
        } else {
            snprintf(err, (size_t)errsz,
                     "缺少转换符 —— 结尾要写 `f`（小数）/ `d`（整数）/ `s`（字符串）这类");
        }
        return 0;
    }
    int known = 0;
    switch (*p) {
        case 's': case 'd': case 'i': case 'u': case 'f':
        case 'e': case 'E': case 'g': case 'G': case 'c':
        case 'x': case 'X': case 'o': case 'b': case 't': case '%':
            known = 1;
            break;
        default:
            known = 0;
            break;
    }
    if (!known) {
        if (*p == 'F') {
            snprintf(err, (size_t)errsz,
                     "转换符 `F` 不支持（format 只认小写 `f`）—— 保留两位小数写 `.2f`");
        } else {
            snprintf(err, (size_t)errsz,
                     "转换符 `%c` 不认识 —— 可用：f 小数 / d 整数 / s 字符串 / x 十六进制 / "
                     "X 大写十六 / o 八进制 / b 二进制 / e E g G 科学计数与通用 / c 字符 / %% 百分号",
                     *p);
        }
        return 0;
    }
    p++;

    // ⑤ 转换符之后不能再有东西
    if (*p) {
        if (*p == '%') {
            // ★ 2026-11-04：`{x:.1f%%}` 这种"百分号写进 spec 末尾"的常见写法，除了说他多写了
            //   字符，还要给出正确写法（跑到 `}` 外面、只写一个 %）—— 否则用户会改成
            //   `{x:.1f}%%`（外面两个 %）⇒ 输出多一个百分号（实测 `87.0%%` ✗）。
            snprintf(err, (size_t)errsz,
                     "转换符 `%c` 之后还有多余字符 `%s` —— `%%` 不能写在 spec 里；"
                     "百分号请写到 `}` **外面**（只写一个 %%）：`{表达式:.1f}%%`",
                     *(p - 1), p);
        } else {
            snprintf(err, (size_t)errsz,
                     "转换符 `%c` 之后还有多余字符 `%s` —— 完整写法是 `[宽度][.精度]转换符`，"
                     "例如 `.2f` / `08d` / `x`", *(p - 1), p);
        }
        return 0;
    }
    return 1;
}

static Ast* parse_interp_format_spec(Parser* p, Ast* expr) {
    int line = p->lex.current.line;
    int col = p->lex.current.column;

    // 当前 token 是 ':' ⇒ lex->pos 正好停在它后面
    const char* src = p->lex.src;
    int i = p->lex.pos;
    int start = i;
    while (src[i] && src[i] != '}' && src[i] != '"' && src[i] != '\n') i++;

    int spec_len = i - start;
    if (spec_len <= 0) {
        error_add_at_fmt(ERR_SYNTAX, line, col,
            "插值的格式说明符不能为空：写成 `{表达式:.2f}` / `{表达式:d}` 这样");
    } else if (spec_len >= 40) {
        error_add_at_fmt(ERR_SYNTAX, line, col,
            "插值的格式说明符过长（%d 个字符）：只支持 format 的转换子集，如 .2f / d / x", spec_len);
    } else {
        char spec[64];
        memcpy(spec, src + start, (size_t)spec_len);
        spec[spec_len] = '\0';

        // ★ 2026-11-03：**编译期校验说明符**。以前拼错（`.2F` / `y` / `dd` / `2f`）
        //   会静默输出 `%F` / `%y` / `42d` —— 数字整个丢掉却一声不吭。
        //   校验规则与 format 实际支持的转换符一一对应（见 interp_spec_validate 的说明）。
        {
            // ★ 2026-11-04：256 不够 —— 长的中文诊断（如"单独的 % 不消费表达式"那条）
            //   会在**多字节字符中间**被截断，输出半个汉字（实测 `是转�` ✗）
            char serr[512];
            if (!interp_spec_validate(spec, serr, (int)sizeof(serr))) {
                error_add_at_fmt(ERR_SYNTAX, line, col,
                    "插值的格式说明符不合法：%s", serr);
            }
        }

        // ★ 2026-11-03（fuzz 发现）：`{x:.1%}` 这种"百分比"写法会把数字整个吃掉。
        //   `%` 在 printf 里是"输出一个百分号"、**不消费参数** ⇒ 拼成 `"%.1%"` 后
        //   实际只输出一个 `%`（实测 87.0% 变成 "%"），属于"看起来对、结果错"。
        //   合法形态只有两种：单个 `%`（就想输出百分号）、或 `%%` 结尾（`%.1f%%`）。
        //   其余"末尾是 % 但前面不是 %"的一律拦下，并给出两种正确写法。
        if (spec_len >= 2 && spec[spec_len - 1] == '%' && spec[spec_len - 2] != '%') {
            // ★ 2026-11-04：这段曾在 `}` 外面写 **两个** `%`（`{x:.1f}%%`）—— 插值字符串里
            //   `}` 外面的字符是**原样输出**的，跟着写 `%%` 会得到 `87.0%%`（多一个 ✗）。
            //   正确写法是外面只写**一个** `%`。实测过的输出：`0.9%` / `87.0%` ✓
            error_add_at_fmt(ERR_SYNTAX, line, col,
                "末尾的 `%%` 不是 Leno format 的转换符（它只输出一个百分号、不吃数字）—— "
                "百分号请写在 `}` **外面**（只写一个 %%）：`{x:.1f}%%`；"
                "想把 0.87 显示成 87.0%% 要先乘 100：`{x * 100:.1f}%%`");
        }

        // 允许直接写 `%` 开头（老手习惯），否则自动补一个
        char fmtbuf[72];
        if (spec[0] == '%') snprintf(fmtbuf, sizeof(fmtbuf), "%s", spec);
        else                snprintf(fmtbuf, sizeof(fmtbuf), "%%%s", spec);

        // 构建 format(fmt, expr)
        Ast* callee = ast_new(AST_VAR, line);
        callee->column = col;
        callee->u.var.name = strdup("format");

        Ast* fmt = ast_new(AST_STRING, line);
        fmt->column = col;
        fmt->u.string.value = strdup(fmtbuf);
        fmt->u.string.len = (int)strlen(fmtbuf);

        Ast* call = ast_new(AST_CALL, line);
        call->column = col;
        call->u.call.callee = callee;
        ast_list_init(&call->u.call.args);
        call->u.call.generic_type_args = NULL;
        call->u.call.generic_type_count = 0;
        call->u.call.generic_type_names = NULL;
        ast_list_add(&call->u.call.args, fmt);
        ast_list_add(&call->u.call.args, expr);
        expr = call;
    }

    // 把词法位置推到 `}`（它此时还没被消费），让调用方照常走"期望 }"那段
    p->lex.pos = i;
    lexer_next(&p->lex);
    return expr;
}

// `$"..."` / `$@"..."` 片段里的 `{{` ⇒ 一个字面 `{`、`}}` ⇒ 一个字面 `}`（2026-12-13）。
//   词法层已经把成对花括号收进同一个片段（不当作插值开始/结束），这里做原地折叠。
//   为什么加：原始字符串 `\` 不转义 ⇒ 之前根本写不出字面 `{`，
//   内联 <style>/<script> 模板只能退回 `@"..."` + 手工拼接，`$@"..."` 的价值就没了。
//   口径与 C# / Python 的插值串一致（成对 ⇒ 一个）；`s }}` 原本是两个字面 `}`，
//   全仓检查过没有 `$"..."` 依赖这种写法，所以对称折叠是安全的。
static void collapse_double_braces(char* s, int* len) {
    int r = 0, w = 0;
    while (r < *len) {
        if (r + 1 < *len && ((s[r] == '{' && s[r + 1] == '{') || (s[r] == '}' && s[r + 1] == '}'))) {
            s[w++] = s[r];
            r += 2;
        } else {
            s[w++] = s[r++];
        }
    }
    s[w] = '\0';
    *len = w;
}

// 解析插值字符串: $"hello {name} world {a + b}"
Ast* parse_interp_string(Parser* p) {
    int line = p->lex.current.line;
    Ast* ast = ast_new(AST_INTERP_STRING, line);

    // 初始化数组
    ast->u.interp_string.parts = NULL;
    ast->u.interp_string.exprs = NULL;
    ast->u.interp_string.count = 0;

    int capacity = 4;
    ast->u.interp_string.parts = (char**)malloc(sizeof(char*) * capacity);
    ast->u.interp_string.exprs = (Ast**)malloc(sizeof(Ast*) * capacity);

    // 初始化 exprs 数组为 NULL，防止 patch_ast_indices 访问未初始化的槽位
    for (int i = 0; i < capacity; i++) {
        ast->u.interp_string.exprs[i] = NULL;
    }

    bool has_content = false;
    int idx = 0;

    // 消费 TOK_INTERP_STRING 标记
    lexer_next(&p->lex);

    while (true) {
        // 读取字符串片段
        //   TOK_INTERP_RAW_PART = `$@"..."` 里的原始片段：**不处理 \ 转义**，只把 `""` 折叠成 `"`
        if (p->lex.current.type == TOK_INTERP_PART
            || p->lex.current.type == TOK_INTERP_RAW_PART) {
            // ★ 2026-12-13：先在**源片段**上折叠字面 `{{`/`}}`，再走转义 / 原始串处理。
            //   顺序很关键：`$"\u007B\u007B"` 必须输出 `{{`（转义产物不是字面花括号，
            //   不能参与折叠）；若放在转义之后，会把两个转义出来的 `{` 折成一个（实测 ✗）。
            char* folded = NULL;
            int folded_len = p->lex.current.len;
            if (p->lex.current.text && folded_len > 0) {
                folded = copy_string(p->lex.current.text, folded_len);
                if (folded) collapse_double_braces(folded, &folded_len);
            }
            int processed_len;
            char* text;
            if (p->lex.current.type == TOK_INTERP_RAW_PART) {
                text = process_raw_string(folded ? folded : p->lex.current.text, folded_len, &processed_len);
            } else {
                text = process_escape_sequences(folded ? folded : p->lex.current.text, folded_len, &processed_len,
                                                p->lex.current.line, p->lex.current.column);
            }
            free(folded);

            if (processed_len > 0) {
                // 扩展数组
                if (idx >= capacity) {
                    int old_cap = capacity;
                    capacity *= 2;
                    ast->u.interp_string.parts = (char**)realloc(ast->u.interp_string.parts, sizeof(char*) * capacity);
                    ast->u.interp_string.exprs = (Ast**)realloc(ast->u.interp_string.exprs, sizeof(Ast*) * capacity);
                    // 初始化新分配的 exprs 槽位为 NULL
                    for (int i = old_cap; i < capacity; i++) {
                        ast->u.interp_string.exprs[i] = NULL;
                    }
                }
                ast->u.interp_string.parts[idx] = text;
                has_content = true;
            } else {
                free(text);
            }
            lexer_next(&p->lex);
        }

        // 检查是否是表达式开始
        if (p->lex.current.type == TOK_LBRACE) {
            lexer_next(&p->lex); // 消费 {

            // ★ 2026-11-08：`$"x{}y"`（空插值）此前只报「期望表达式」+「期望 '}'」+
            //   「期望 ')'」三条，看不出是插值里没写表达式 ✗
            if (p->lex.current.type == TOK_RBRACE) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                    "插值表达式不能为空 —— 大括号里必须写一个表达式（如 `{x}`）");
                lexer_next(&p->lex); // 消费 }
                continue;            // 该插值不产出表达式，继续读后面的片段 ✓
            }

            // 解析表达式
            Ast* expr = parse_expression(p);

            // ★ 2026-11-02（C3）：格式说明符 `{expr:spec}` ⇒ 脱糖成 `format("%spec", expr)`
            //   例：`$"pi={x:.2f}"` ⇒ `format("%.2f", x)`。
            //   解析完 spec 后 current 会停在 `}` 上，下面那段收尾照常走 ✓
            if (p->lex.current.type == TOK_COLON) {
                expr = parse_interp_format_spec(p, expr);
            }

            // 期望 }
            if (p->lex.current.type == TOK_RBRACE) {
                lexer_next(&p->lex); // 消费 }
            } else {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望 '}'");
                break;
            }

            // 扩展数组
            if (idx >= capacity) {
                int old_cap = capacity;
                capacity *= 2;
                ast->u.interp_string.parts = (char**)realloc(ast->u.interp_string.parts, sizeof(char*) * capacity);
                ast->u.interp_string.exprs = (Ast**)realloc(ast->u.interp_string.exprs, sizeof(Ast*) * capacity);
                // 初始化新分配的 exprs 槽位为 NULL
                for (int i = old_cap; i < capacity; i++) {
                    ast->u.interp_string.exprs[i] = NULL;
                }
            }

            // 如果没有前置字符串片段，添加空字符串
            if (!has_content) {
                ast->u.interp_string.parts[idx] = strdup("");
                has_content = true;
            }

            ast->u.interp_string.exprs[idx] = expr;
            idx++;
            has_content = false; // 重置，等待下一个片段
        } else {
            break;
        }
    }

    // 消费结束标记
    if (p->lex.current.type == TOK_INTERP_END) {
        lexer_next(&p->lex);
    }

    // 如果没有内容，添加空字符串
    if (!has_content && idx == 0) {
        ast->u.interp_string.parts[0] = strdup("");
        ast->u.interp_string.count = 1;
    } else {
        // 如果最后一个表达式后没有字符串片段，添加空字符串
        if (!has_content) {
            if (idx >= capacity) {
                int old_cap = capacity;
                capacity *= 2;
                ast->u.interp_string.parts = (char**)realloc(ast->u.interp_string.parts, sizeof(char*) * capacity);
                // ⚠ parts / exprs 是**平行**数组（上面两处扩容都是成对的），这里也必须一起扩：
                //   只扩 parts 会让 `count = idx + 1` 超过 exprs 的容量 ⇒ 任何按 `i < count`
                //   读 exprs[i] 的消费端都堆越界（见 codegen gen_interp_string 的注释）。
                ast->u.interp_string.exprs = (Ast**)realloc(ast->u.interp_string.exprs, sizeof(Ast*) * capacity);
                for (int i = old_cap; i < capacity; i++) {
                    ast->u.interp_string.exprs[i] = NULL;
                }
            }
            ast->u.interp_string.parts[idx] = strdup("");
        }
        ast->u.interp_string.count = idx + 1;
    }

    return ast;
}

// 解析布尔和 null 字面量
Ast* parse_literal(Parser* p) {
    LenoTokenType type = p->lex.current.type;
    Ast* ast = NULL;
    
    if (type == TOK_TRUE) {
        ast = ast_new(AST_BOOL, p->lex.current.line);
        ast->u.boolean = 1;
    } else if (type == TOK_FALSE) {
        ast = ast_new(AST_BOOL, p->lex.current.line);
        ast->u.boolean = 0;
    } else if (type == TOK_NULL) {
        ast = ast_new(AST_NULL, p->lex.current.line);
    }
    
    lexer_next(&p->lex);
    return ast;
}

// 解析标识符表达式（变量引用）
Ast* parse_identifier_expr(Parser* p) {
    Ast* ast = ast_new(AST_VAR, p->lex.current.line);
    ast->u.var.name = copy_string(p->lex.current.text, p->lex.current.len);
    lexer_next(&p->lex);
    return ast;
}

// ============================================================================
// 箭头函数（C2，2026-11-02）
//   `x => expr` / `(a, b) => expr` / `(int x) => expr` / `() => expr`
//
// 纯语法糖：直接 desugar 成 `func(参数) { return expr }`（AST_FUNC_DEF），
//   **不动语义分析与字节码** —— 语义/闭包/类型推断全部沿用既有匿名函数那条路。
// 两种入口：
//   ① `x => expr`：TOK_FAT_ARROW 的中缀规则（见 rules[] 与 parse_arrow_infix）
//   ② `(…) => expr`：parse_grouping 先**投机**解析一遍参数表（静默期 + 词法回滚），
//      失败就回退成普通括号表达式 —— `(a + b)` / `(x)` 必须照旧可用。
// ============================================================================

// 把"参数 + 一个表达式"拼成 AST_FUNC_DEF（体 = { return expr }）
static Ast* make_arrow_func(int line, int column, char** params,
                            TypeInfo** param_types, int pcnt, Ast* body_expr) {
    Ast* fn = ast_new(AST_FUNC_DEF, line);
    fn->column = column;
    fn->u.func.name = copy_string("<arrow>", 7);
    fn->u.func.params = params;
    fn->u.func.param_types = param_types;
    fn->u.func.param_defaults = (Ast**)calloc((size_t)(pcnt > 0 ? pcnt : 1), sizeof(Ast*));
    fn->u.func.pcnt = pcnt;
    fn->u.func.return_type = type_new(TYPE_INFER);
    fn->u.func.type_params = NULL;
    fn->u.func.type_param_constraints = NULL;
    fn->u.func.type_param_defaults = NULL;
    fn->u.func.type_param_count = 0;
    fn->u.func.default_count = 0;
    fn->u.func.is_async = 0;

    Ast* blk = ast_new(AST_BLOCK, line);
    ast_list_init(&blk->u.block);
    Ast* ret = ast_new(AST_RETURN, line);
    ret->column = column;
    ret->u.ret = body_expr;
    ast_list_add(&blk->u.block, ret);
    fn->u.func.body = blk;
    return fn;
}

static void free_arrow_params(char** params, TypeInfo** types, int pcnt) {
    for (int i = 0; i < pcnt; i++) {
        if (params) free(params[i]);
        if (types && types[i]) type_free(types[i]);
    }
    free(params);
    free(types);
}

// `x => expr`：中缀规则。left 不是裸标识符时**不消费** token 并原样返回
//   ⇒ 调用方的 while 循环会立刻退出，`=>` 留给 if / switch 的绑定语法
//   （`if x is T => v` / `case is A => v`）。这是两者共存的关键。
static Ast* parse_arrow_infix(Parser* p, Ast* left) {
    if (!left || left->kind != AST_VAR) return left;   // 不消费，交给上层

    int line = p->lex.current.line;
    int arrow_column = left->column;              // 报错落点用箭头**左端**（参数名）的列
    char** params = (char**)malloc(sizeof(char*) * 1);
    TypeInfo** types = (TypeInfo**)malloc(sizeof(TypeInfo*) * 1);
    params[0] = copy_string(left->u.var.name, (int)strlen(left->u.var.name));
    // 省略类型的参数 ⇒ **any**（与 `(a) => …` 同口径）。
    //   ⚠ 不能用 TYPE_INFER：语义层明确拒绝"参数是 var 类型"（报「参数 'x' 不能使用
    //     var 类型，请改用 any」）⇒ 用 INFER 连编译都过不了。
    //   代价：签名比较是"按完整签名比"的 ⇒ 省略类型得到的是 `func(any):any`，
    //   传给 `func(int):int` 形参会被判不匹配。要传到有明确签名的位置就写类型：
    //   `(int x) => x * x` ✓
    types[0] = type_new(TYPE_ANY);
    ast_free(left);

    lexer_next(&p->lex);                        // 消费 '=>'

    // ★ 2026-11-03：`x => { … }` —— 箭头体只支持**单个表达式**。
    //   不特判的话这里会落到 parse_expression 撞 `{`，报一句「期望表达式」，
    //   完全指不到"箭头函数没有块体"这个真因（fuzz 实测就是这个现象）。
    if (p->lex.current.type == TOK_LBRACE) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
            "箭头函数的体只能是**单个表达式**（`x => x + 1`）—— 多语句请改回 "
            "`func(参数) { … }`；块体（`x => { … }`）目前不支持");
        Ast* blk = parse_block_internal(p); // 吞掉块，避免后面再刷一串级联错
        if (blk) ast_free(blk);
        // ★ 2026-11-03：params/types 已在这里分配，但本次不会交给 make_arrow_func
        //   ⇒ 必须显式释放（ASAN 实测这条错误路径每次漏一个 TypeInfo ✗）
        free_arrow_params(params, types, 1);
        return ast_new(AST_NULL, line);
    }

    Ast* body = parse_expression(p);
    return make_arrow_func(line, arrow_column, params, types, 1, body);
}

// ★ C2 护栏（2026-11-02）：条件位置出现箭头函数 ⇒ 定向报错。
//   为什么必须有这一条：`=>` 以前在 if/while 头**只**用于类型绑定（`if x is T => v`），
//   裸变量紧跟 `=>`（如 `if x => 1 { }`）本来是语法错误。加了箭头函数后它会被
//   解析成"条件是一个函数值 + 体" ⇒ **恒为真**且一声不吭 —— 把"编不过"变成
//   "悄悄走另一条路"，正是本项目最忌讳的那种退化。
//   `if check(x => x) { }` 不受影响（cond 是 AST_CALL）。
void check_arrow_in_cond(Ast* cond) {
    if (cond && cond->kind == AST_FUNC_DEF) {
        error_add_at_fmt(ERR_SYNTAX, cond->line, cond->column,
            "if / while 的条件、switch 的 case 值都不接受箭头函数："
            "`x => 表达式` 求值出来是**函数值**（条件恒为真、case 永不命中）。"
            "若要类型绑定请写 `if x is 类型 => 名字 { … }`；"
            "确实想用函数值做条件，先赋给变量再判（`var f = x => …` 然后 `if f != null`）");
    }
}

// `(…) => expr`：投机解析。**不报错**（由调用方开静默段），失败返回 NULL。
static Ast* try_parse_arrow_parens(Parser* p) {
    int line = p->lex.current.line;
    int column = p->lex.current.column;

    if (p->lex.current.type != TOK_LPAREN) return NULL;
    lexer_next(&p->lex);                        // '('

    char** params = NULL;
    TypeInfo** types = NULL;
    int pcnt = 0, cap = 8;
    params = (char**)malloc(sizeof(char*) * cap);
    types = (TypeInfo**)malloc(sizeof(TypeInfo*) * cap);

    if (p->lex.current.type != TOK_RPAREN) {
        while (1) {
            // 判断"裸名字"（无类型）：`a` 后面紧跟 ',' 或 ')'
            int bare = 0;
            if (p->lex.current.type == TOK_IDENT) {
                Lexer save = p->lex;
                lexer_next(&p->lex);
                if (p->lex.current.type == TOK_COMMA || p->lex.current.type == TOK_RPAREN) {
                    bare = 1;
                }
                p->lex = save;
            }

            TypeInfo* ty = NULL;
            char* nm = NULL;
            if (bare) {
                ty = type_new(TYPE_ANY);     // 省略类型的参数 ⇒ any（理由见 parse_arrow_infix）
                nm = copy_string(p->lex.current.text, p->lex.current.len);
                lexer_next(&p->lex);
            } else {
                ty = parse_type(p);
                if (!ty) goto fail;
                // ★ 2026-11-03：`(int x` 后面不是标识符（如 `(int + 1)`）时，
                //   这个刚解析出来的 ty 还没入 types[] ⇒ 必须在这里释放，
                //   否则投机解析每次失败都漏一个 TypeInfo（ASAN 实测 120B/次 ✗）。
                if (p->lex.current.type != TOK_IDENT) {
                    type_free(ty);
                    goto fail;
                }
                nm = copy_string(p->lex.current.text, p->lex.current.len);
                lexer_next(&p->lex);
            }

            if (pcnt >= cap) {
                cap *= 2;
                params = (char**)realloc(params, sizeof(char*) * cap);
                types = (TypeInfo**)realloc(types, sizeof(TypeInfo*) * cap);
            }
            params[pcnt] = nm;
            types[pcnt] = ty;
            pcnt++;

            if (p->lex.current.type == TOK_COMMA) {
                lexer_next(&p->lex);
                continue;
            }
            break;
        }
    }

    if (p->lex.current.type != TOK_RPAREN) goto fail;
    lexer_next(&p->lex);                        // ')'

    // ★ 2026-11-03：`(int x): int => …` —— 箭头函数**不支持**写返回类型。
    //   这里是静默投机段（不能报错），所以：记下原因 → **把剩余语法吞干净** →
    //   返回占位节点。这样错误信息只有一条定向提示，不会连锁刷一串「期望 ')'」。
    if (p->lex.current.type == TOK_COLON) {
        p->arrow_hint = 2;
        lexer_next(&p->lex);                    // ':'
        TypeInfo* rt = parse_type(p);           // 吞掉声明的"返回类型"
        if (rt) type_free(rt);
        if (p->lex.current.type == TOK_FAT_ARROW) {
            lexer_next(&p->lex);                // '=>'
            Ast* body = (p->lex.current.type == TOK_LBRACE)
                            ? parse_block_internal(p)
                            : parse_expression(p);
            if (body) ast_free(body);
        }
        free_arrow_params(params, types, pcnt);
        return ast_new(AST_NULL, line);
    }

    if (p->lex.current.type != TOK_FAT_ARROW) goto fail;
    lexer_next(&p->lex);                        // '=>'

    // ★ `(a, b) => { … }`：同 parse_arrow_infix 的块体限制（吞块 + 占位）
    if (p->lex.current.type == TOK_LBRACE) {
        p->arrow_hint = 1;
        Ast* blk = parse_block_internal(p);
        if (blk) ast_free(blk);
        free_arrow_params(params, types, pcnt);
        return ast_new(AST_NULL, line);
    }

    {
        Ast* body = parse_expression(p);
        return make_arrow_func(line, column, params, types, pcnt, body);
    }

fail:
    free_arrow_params(params, types, pcnt);
    return NULL;
}

// 解析括号分组表达式 (expr)
Ast* parse_grouping(Parser* p) {
    // ★ 先试箭头函数：`(a, b) => …` / `(int x) => …` / `() => …`
    //   投机解析必须**词法回滚 + 静默错误** —— 否则 `(a + b)` 会先刷一串
    //   "期望参数类型"之类的假报错，再被当成括号表达式解析第二遍。
    Lexer saved = p->lex;
    p->arrow_hint = 0;
    error_silence_begin();
    Ast* lam = try_parse_arrow_parens(p);
    int dropped = error_silence_end();
    int hint = p->arrow_hint;
    p->arrow_hint = 0;
    if (lam && dropped == 0 && hint == 0) return lam;

    // ★ 2026-11-03：投机解析**知道失败原因**时（箭头误写），try 那边已经把剩余语法
    //   吞干净并返回了占位节点 ⇒ 这里只报一条定向错、直接返回占位，
    //   不再回退成括号表达式（否则会连锁刷一串「期望 ')'」「期望表达式」）。
    if (hint != 0 && lam) {
        if (hint == 1) {
            error_add_at_fmt(ERR_SYNTAX, saved.current.line, saved.current.column,
                "箭头函数的体只能是**单个表达式**（`(a, b) => a + b`）—— 多语句请改回 "
                "`func(参数) { … }`；块体（`=> { … }`）目前不支持");
        } else {
            error_add_at_fmt(ERR_SYNTAX, saved.current.line, saved.current.column,
                "箭头函数不支持写**返回类型**（`(int x): int => …`）—— 去掉 `: 类型`，"
                "或改用 `func(int x): int { … }`");
        }
        return lam;
    }

    if (lam) ast_free(lam);
    p->lex = saved;
    error_set_column(saved.current.column);

    lexer_next(&p->lex);
    Ast* expr = parse_expression(p);
    consume(p, TOK_RPAREN, "期望 ')'");
    return expr;
}

// 解析数组字面量 [1, 2, 3]
Ast* parse_array(Parser* p) {
    int line = p->lex.current.line;
    Ast* ast = ast_new(AST_ARRAY, line);
    ast_list_init(&ast->u.array);
    
    lexer_next(&p->lex); // 消费 '['
    
    // 空数组 []
    if (p->lex.current.type == TOK_RBRACKET) {
        lexer_next(&p->lex);
        return ast;
    }
    
    // 解析数组元素
    while (1) {
        // ★ 2026-11-07：空元素（`[,1]` / `[1,,2]`）此前 parse_expression 报「期望表达式」后
        //   又刷「期望 ',' 或 ']'」「声明语句后期望换行」共 3~4 条 ✗。这里定向报一次，
        //   吃掉多余的逗号后**继续解析后续元素**（只留这一条错误 ✓）。
        if (p->lex.current.type == TOK_COMMA || p->lex.current.type == TOK_RBRACKET) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "数组元素不能为空（多写了一个逗号）—— 逗号之间必须写表达式");
            if (p->lex.current.type == TOK_RBRACKET) { lexer_next(&p->lex); break; }
            lexer_next(&p->lex);   // 吃掉多余的 ','
            if (p->lex.current.type == TOK_RBRACKET) { lexer_next(&p->lex); break; }
            continue;
        }
        Ast* element = parse_expression(p);
        if (element) {
            ast_list_add(&ast->u.array, element);
        }
        
        if (p->lex.current.type == TOK_RBRACKET) {
            lexer_next(&p->lex);
            break;
        }
        
        if (!consume(p, TOK_COMMA, "期望 ',' 或 ']'")) {
            break;
        }
        // ★ 尾随逗号（B3，2026-10-07）：`[1, 2, 3,]` 是**合法**的。
        //   此前逗号之后直接进 parse_expression、撞上 ']' 会报"期望表达式"且列号指向 ']'
        //   —— 完全指不到真病因（那个逗号）。多行数组里顺手留个尾随逗号是很自然的写法，
        //   多数语言都允许；不支持的代价是新手第一分钟就撞墙并盯着"期望表达式"找半天。
        if (p->lex.current.type == TOK_RBRACKET) {
            lexer_next(&p->lex);
            break;
        }
    }
    
    return ast;
}

// 字典字面量键比较（2026-11-06）：只处理字面量键 —— 字符串 / 整数 / 大整数
//   （浮点键已在 parse_dict 里拒绝；变量/表达式键不存在）。返回 1 = 同一个键。
static int ast_dict_key_same(const Ast* a, const Ast* b) {
    if (!a || !b || a->kind != b->kind) return 0;
    if (a->kind == AST_STRING) {
        if (!a->u.string.value || !b->u.string.value) return 0;
        return strcmp(a->u.string.value, b->u.string.value) == 0;
    }
    if (a->kind == AST_NUM) {
        if (a->u.num.is_bigint || b->u.num.is_bigint) {
            return a->u.num.bigint_str && b->u.num.bigint_str &&
                   strcmp(a->u.num.bigint_str, b->u.num.bigint_str) == 0;
        }
        if (a->u.num.is_float || b->u.num.is_float) return 0;
        return a->u.num.value == b->u.num.value;
    }
    return 0;
}

// 把键转成诊断里可读的文本（重复键报错用）
static void ast_dict_key_display(const Ast* k, char* buf, int cap) {
    if (!buf || cap <= 0) return;
    buf[0] = '\0';
    if (!k) return;
    if (k->kind == AST_STRING && k->u.string.value) {
        snprintf(buf, (size_t)cap, "%s", k->u.string.value);
    } else if (k->kind == AST_NUM) {
        if (k->u.num.is_bigint && k->u.num.bigint_str) {
            snprintf(buf, (size_t)cap, "%s", k->u.num.bigint_str);
        } else {
            snprintf(buf, (size_t)cap, "%lld", (long long)k->u.num.value);
        }
    }
}

// 解析字典字面量 {"key": value, "key2": value2}
Ast* parse_dict(Parser* p) {
    int line = p->lex.current.line;
    Ast* ast = ast_new(AST_DICT, line);
    // 初始化字典条目列表
    ast->u.dict.entries = NULL;
    ast->u.dict.count = 0;
    ast->u.dict.capacity = 0;
    
    lexer_next(&p->lex); // 消费 '{'
    
    // 空字典 {}
    if (p->lex.current.type == TOK_RBRACE) {
        lexer_next(&p->lex);
        return ast;
    }
    
    // 解析字典键值对
    while (1) {
        // 键: 字符串、标识符(转为字符串)、整数
        int key_line = p->lex.current.line;
        int key_col = p->lex.current.column;
        Ast* key_ast = NULL;
        if (p->lex.current.type == TOK_STRING) {
            int key_len;
            char* key_str = process_escape_sequences(p->lex.current.text, p->lex.current.len, &key_len,
                                                      p->lex.current.line, p->lex.current.column);
            key_ast = ast_new(AST_STRING, line);
            key_ast->u.string.value = key_str;
            key_ast->u.string.len = key_len;
            lexer_next(&p->lex);
        } else if (p->lex.current.type == TOK_IDENT) {
            // 标识符键转为字符串键（向后兼容 {name: value} 语法）
            char* key_str = copy_string(p->lex.current.text, p->lex.current.len);
            key_ast = ast_new(AST_STRING, line);
            key_ast->u.string.value = key_str;
            key_ast->u.string.len = (int)strlen(key_str);
            lexer_next(&p->lex);
        } else if (p->lex.current.type == TOK_NUM) {
            // 整数键（通过 parse_number 解析，自动处理 int/bigint）
            // ★ v3.2.8：**浮点数不能作键** —— 循环头的注释（"字符串、标识符(转为字符串)、整数"）、
            //   下面的报错文案（"…或整数"）与 LenoDocsSrc/site/module_dicts.html（"字典的键必须是字符串"）三处
            //   口径一致，而实现此前把 TOK_NUM **整份**交给 parse_number ⇒ `{1.5: v}` **静默编译通过**
            //   （实测：examples/验证/error_column_tests/test16_dict_key.leno 的期望错误不再出现）。
            key_ast = parse_number(p);
            if (key_ast && key_ast->kind == AST_NUM && key_ast->u.num.is_float) {
                error_add_at_fmt(ERR_SYNTAX, key_line, key_col,
                             "字典键必须是字符串、标识符或整数（浮点数不能作键）");
                ast_free(key_ast);
                // 恢复：吃掉本字典剩下的 token 到配对的 '}'（含）为止 —— 不这么做的话调用方会在
                // 同一行看到残留的 `:` / 值 ⇒ 又报"期望换行"+"期望表达式"两条级联噪声
                // （实测：1 处笔误报 3 条）。语义与循环正常的收尾（消费 '}' 后 break）一致。
                int depth = 0;
                while (p->lex.current.type != TOK_EOF) {
                    if (p->lex.current.type == TOK_LBRACE) {
                        depth++;
                    } else if (p->lex.current.type == TOK_RBRACE) {
                        if (depth == 0) { lexer_next(&p->lex); break; }
                        depth--;
                    }
                    lexer_next(&p->lex);
                }
                break;
            }
        } else {
            if (is_type_keyword(p->lex.current.type)) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                         "不能使用关键字(%.*s)作为字典键",
                         p->lex.current.len, p->lex.current.text);
            } else {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "字典键必须是字符串、标识符或整数");
            }
            break;
        }
        
        // ★ 2026-11-06：字典字面量里的重复键此前**零诊断** ✗
        //   `{"a": 1, "a": 2}` 实测后写的值静默覆盖先写的（运行期只看到 2）。
        //   只比**字面量键**（字符串 / 整数 / 大整数）—— 这正是字面量字典里仅有的键形态 ✓
        if (key_ast) {
            char keybuf[64];
            ast_dict_key_display(key_ast, keybuf, sizeof(keybuf));
            for (int ei = 0; ei < ast->u.dict.count; ei++) {
                Ast* oldk = ast->u.dict.entries[ei].key;
                if (ast_dict_key_same(oldk, key_ast)) {
                    error_add_at_fmt(ERR_SEMANTIC, key_line, key_col,
                        "字典字面量里重复的键 '%s' —— 后写的值会静默覆盖先写的；请删掉重复项",
                        keybuf);
                    break;
                }
            }
        }

        // 期望 ':'
        // ★ 2026-11-07：缺冒号（`{"a" 1}`）此前 consume 报一句后直接 break，把 `1` 留在流里
        //   ⇒ 再刷「声明语句后期望换行」+「期望表达式」（还指到别的行）✗。
        //   这里定向报一次，并把本条目剩余 token 跳到同层的 ',' / '}' 后**继续解析后续条目** ✓
        if (p->lex.current.type != TOK_COLON) {
            error_add_at_fmt(ERR_SYNTAX, key_line, key_col,
                "字典键后面必须跟 ':'（如 {\"a\": 1}）");
            ast_free(key_ast);
            int depth = 0;
            while (p->lex.current.type != TOK_EOF) {
                if (p->lex.current.type == TOK_LBRACE ||
                    p->lex.current.type == TOK_LPAREN ||
                    p->lex.current.type == TOK_LBRACKET) {
                    depth++;
                } else if (p->lex.current.type == TOK_RPAREN ||
                           p->lex.current.type == TOK_RBRACKET) {
                    if (depth > 0) depth--;
                } else if (p->lex.current.type == TOK_RBRACE) {
                    if (depth == 0) break;
                    depth--;
                } else if (p->lex.current.type == TOK_COMMA && depth == 0) {
                    break;
                }
                lexer_next(&p->lex);
            }
            if (p->lex.current.type == TOK_RBRACE) { lexer_next(&p->lex); break; }
            lexer_next(&p->lex);   // 吃掉 ','
            if (p->lex.current.type == TOK_RBRACE) { lexer_next(&p->lex); break; }
            continue;
        }
        lexer_next(&p->lex);   // 吃掉 ':'

        // ★ 2026-11-07：值缺失（`{"a": }` / `{"a": , "b": 2}`）—— 此前 parse_expression
        //   报「期望表达式」后又刷「期望 ',' 或 '}'」✗。定向报一次并继续后续条目 ✓
        if (p->lex.current.type == TOK_COMMA || p->lex.current.type == TOK_RBRACE) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "字典的值不能为空 —— ':' 后面必须写表达式（如 {\"a\": 1}）");
            ast_free(key_ast);
            if (p->lex.current.type == TOK_RBRACE) { lexer_next(&p->lex); break; }
            lexer_next(&p->lex);   // 吃掉 ','
            if (p->lex.current.type == TOK_RBRACE) { lexer_next(&p->lex); break; }
            continue;
        }

        // 解析值
        Ast* value = parse_expression(p);
        
        // 添加到字典条目列表
        if (ast->u.dict.count >= ast->u.dict.capacity) {
            int new_capacity = ast->u.dict.capacity == 0 ? 8 : ast->u.dict.capacity * 2;
            DictEntry* new_entries = (DictEntry*)realloc(ast->u.dict.entries, sizeof(DictEntry) * new_capacity);
            if (!new_entries) {
                ast_free(key_ast);
                error_add_at_fmt(ERR_RUNTIME, line, p->lex.current.column, "内存分配失败");
                break;
            }
            ast->u.dict.entries = new_entries;
            ast->u.dict.capacity = new_capacity;
        }
        ast->u.dict.entries[ast->u.dict.count].key = key_ast;
        ast->u.dict.entries[ast->u.dict.count].value = value;
        ast->u.dict.count++;
        
        if (p->lex.current.type == TOK_RBRACE) {
            lexer_next(&p->lex);
            break;
        }
        
        if (!consume(p, TOK_COMMA, "期望 ',' 或 '}'")) {
            break;
        }
        // ★ 尾随逗号（B3）：`{"a": 1,}` —— 与数组字面量同一口径
        if (p->lex.current.type == TOK_RBRACE) {
            lexer_next(&p->lex);
            break;
        }
    }
    
    return ast;
}

// `then` / `else` 后面的**分支**：通常是表达式（三元式 if），但也可以是**跳转语句**
//   ★ 2026-10-24（round5 的 N5/Q5）：`if n <= 1 then return 1 else return n * f(n-1)` 这种
//     写法原来直接报「期望表达式」（parse_expression 见到 return 就失败）+「if 表达式需要
//     使用 'else'」（因为 then 分支解析失败后整条挂了）⇒ 两句话都指不到真因 ✗
//     Leno 的 if 是"语句和表达式共用节点"：AST_IF 的 then/else 既能放表达式、也能放语句块
//     （codegen 的 gen_if_branch_to 按节点 kind 分派）⇒ 这里把跳转语句也收进分支即可，
//     语义/代码生成都不需要新指令（return/throw/break/continue 本身就是语句 ✓）
static Ast* parse_if_branch(Parser* p) {
    switch (p->lex.current.type) {
        case TOK_RETURN:   return parse_return_stmt(p);
        case TOK_THROW:    return parse_throw_stmt(p);
        case TOK_BREAK:    return parse_break_stmt(p);
        case TOK_CONTINUE: return parse_continue_stmt(p);
        default:           return parse_expression(p);
    }
}

// 分支是不是"语句"（而不是表达式）—— 决定 else 是否可省（`if c then return 1` 是完整语句 ✓）
static int if_branch_is_stmt(Ast* branch) {
    if (!branch) return 0;
    return branch->kind == AST_RETURN || branch->kind == AST_RETURN_MULTI ||
           branch->kind == AST_THROW || branch->kind == AST_BREAK ||
           branch->kind == AST_CONTINUE;
}

// 解析 if 表达式: if condition then expr1 else expr2
// 也支持 eif 链: if cond then val eif cond2 then val2 else val3
Ast* parse_if_expr(Parser* p) {
    int line = p->lex.current.line;
    // 支持 if 和 eif 关键字开头
    if (p->lex.current.type == TOK_IF || p->lex.current.type == TOK_EIF) {
        lexer_next(&p->lex); // 消费 if/eif
    } else {
        error_add_at_fmt(ERR_SYNTAX, line, p->lex.current.column, "期望 if 或 eif 关键字");
        return NULL;
    }

    // 条件表达式：**整体交给 parse_expression**，不手工剥括号
    //   ★ 2026-10-20 修 bug：原先看到 `(` 就手工消费、再 consume(')')，
    //     等于假设"括号正好包住整个条件"。于是 `if (id + 1) == 4 then ...`
    //     解析完 `(id + 1)` 就去找 `then`，撞上 `==` ⇒ 报"if 表达式需要使用 then"✗
    //     （而 `(a) == b` 在普通表达式里完全合法 ⇒ 报错误导）
    //     现在括号由 parse_expression 自己的分组规则处理，`(a) == b` / `(a > b)` 都对 ✓
    Ast* cond = parse_expression(p);

    // 表达式 if 必须有 then
    if (!consume(p, TOK_THEN, "if 表达式需要使用 'then' 关键字")) {
        return NULL;
    }

    // 解析 then 分支（表达式，或 return/throw/break/continue 语句）
    Ast* then_expr = parse_if_branch(p);
    int then_is_stmt = if_branch_is_stmt(then_expr);

    // 检查是否有 eif（else if 链）或 else
    if (p->lex.current.type == TOK_EIF) {
        // eif 链：`then` 分支是语句（`if x then return 1 eif y then return 2`）时，
        //   后续分支同样是**语句**形态 ⇒ 交给 parse_if_stmt 递归（它自己认得 TOK_EIF ✓）；
        //   否则照旧走表达式 if 递归。
        Ast* else_branch = then_is_stmt ? parse_if_stmt(p) : parse_if_expr(p);

        // 创建 AST 节点
        Ast* ast = ast_new(AST_IF, line);
        ast->u.if_.cond = cond;
        ast->u.if_.then = then_expr;
        ast->u.if_.else_ = else_branch;
        ast->u.if_.guard_var = NULL;
        ast->u.if_.guard_type = NULL;
        type_guard_list_init(&ast->u.if_.guard_conds);

        return ast;
    }

    // ★ 语句分支：`if c then return 1` 本身就是完整语句 ⇒ else 可省
    //   （表达式 if 仍然必须有 else —— 否则拿不到值 ✓）
    if (then_is_stmt) {
        Ast* else_branch = NULL;
        if (match(p, TOK_ELSE)) {
            // `else if` / `else eif`：语句链（`else` 后面的 if 是**语句** if，不是三元式）
            if (p->lex.current.type == TOK_IF || p->lex.current.type == TOK_EIF) {
                else_branch = parse_if_stmt(p);
            } else {
                else_branch = parse_if_branch(p);
            }
        }
        Ast* ast = ast_new(AST_IF, line);
        ast->u.if_.cond = cond;
        ast->u.if_.then = then_expr;
        ast->u.if_.else_ = else_branch;
        ast->u.if_.guard_var = NULL;
        ast->u.if_.guard_type = NULL;
        type_guard_list_init(&ast->u.if_.guard_conds);
        return ast;
    }

    // 表达式 if 必须有 else
    if (!consume(p, TOK_ELSE, "if 表达式需要使用 'else' 关键字"
                              "（若想条件返回，写成 `return if … then … else …`，"
                              "或 `if … then return …`）")) {
        return NULL;
    }

    // 解析 else 分支（表达式，或跳转语句）
    Ast* else_expr = parse_if_branch(p);

    // 创建 AST 节点 - 复用 AST_IF，但 then 和 else 是表达式而不是代码块
    Ast* ast = ast_new(AST_IF, line);
    ast->u.if_.cond = cond;
    ast->u.if_.then = then_expr;
    ast->u.if_.else_ = else_expr;
    ast->u.if_.guard_var = NULL;
    ast->u.if_.guard_type = NULL;
    type_guard_list_init(&ast->u.if_.guard_conds);

    return ast;
}

// 解析取地址表达式（&expr，仅 cstruct 字段）
Ast* parse_addr_of(Parser* p) {
    int line = p->lex.current.line;
    lexer_next(&p->lex);  // 消耗 '&'

    Ast* operand = parse_precedence(p, PREC_UNARY);

    Ast* ast = ast_new(AST_ADDRESS_OF, line);
    ast->u.address_of.operand = operand;
    return ast;
}

// 解析一元表达式（前缀）
Ast* parse_unary(Parser* p) {
    LenoTokenType op = p->lex.current.type;
    int line = p->lex.current.line;
    lexer_next(&p->lex);

    Ast* operand = parse_precedence(p, PREC_UNARY);

    Ast* ast = ast_new(AST_UNARY, line);
    ast->u.unary.op = op;
    ast->u.unary.operand = operand;
    return ast;
}

// 前缀 ++ 和 -- 解析器
Ast* parse_prefix_inc_dec(Parser* p) {
    LenoTokenType op = p->lex.current.type;
    int line = p->lex.current.line;
    lexer_next(&p->lex);

    // 解析操作数（必须是变量）
    Ast* operand = parse_precedence(p, PREC_UNARY);

    Ast* ast = ast_new(AST_UNARY, line);
    ast->u.unary.op = op;
    ast->u.unary.operand = operand;
    ast->u.unary.is_postfix = 0;  // 前缀形式
    return ast;
}

// ============================================================================
// 中缀表达式解析器
// ============================================================================

// 解析二元表达式
Ast* parse_binary(Parser* p, Ast* left) {
    LenoTokenType op = p->lex.current.type;
    int line = p->lex.current.line;
    
    ParseRule* rule = get_rule(op);
    lexer_next(&p->lex);
    
    Ast* right = parse_precedence(p, (Precedence)(rule->precedence + 1));
    
    // in / not in 右侧支持范围表达式: a in 0:9
    // 当 ':' 不是通用中缀操作符时，范围表达式需要在这里特殊处理
    if ((op == TOK_IN || op == TOK_NOT_IN) && p->lex.current.type == TOK_COLON) {
        int range_line = p->lex.current.line;
        lexer_next(&p->lex); // 消费 ':'
        Ast* end = parse_precedence(p, PREC_TERM);
        Ast* range = ast_new(AST_RANGE, range_line);
        range->u.range.start = right;
        range->u.range.end = end;
        range->u.range.inclusive = 1;
        right = range;
    }
    
    Ast* ast = ast_new(AST_BINOP, line);
    ast->u.binop.l = left;
    ast->u.binop.r = right;
    ast->u.binop.op = op;
    return ast;
}

// ============================================================================
// 实参解析（2026-11-02）：**实参位置禁止赋值表达式**
//
// 背景（实测）：`=` 是优先级最低的中缀运算符（rules[TOK_EQ] = parse_assignment）⇒
//   `f(a = 1, 2)` 在以前会**先真的执行 `a = 1`**，再把赋完的值当第一个实参传进去，
//   全程无错无警告（`f(a = 1, 2)` ⇒ 12 且事后 a == 1）。
//   而且 `new Point(x = 10)` 里**同样长相**的 `名 = 值` 是字段名（另一条解析路径），
//   于是同一个写法两种语义 —— 正是"命名实参"（C1）最大的拦路石，也是
//   "把命名实参当 `=` 写"这类笔误静默改状态的原因。
//
// 取舍：**只拦实参位置**，其余表达式位置一律不动：
//   · `func(...)` 实参、方法实参、`?.` 实参都走这里 ✓
//   · `(a = 1)` / `var b = (a = 1)` / `1 or (flag = 1)` 保持可用
//     （`assert/test_operator_precedence.leno` 正是用后者测短路 ✓）
//   · `new Point(x = 10)` 不受影响（parse_new 的 AST_STRUCT_INIT 路径）
// ============================================================================
static Ast* parse_call_arg(Parser* p, int allow_named) {
    // 记下实参的**起始位置**：用来区分「裸赋值」和「用户显式加括号的赋值」。
    //   `f(a = 1)`   ⇒ 起始列就是 a 的列，arg->column 与之相同 ⇒ 裸赋值
    //   `f((a = 1))` ⇒ 起始列是 '('，arg->column 是 a 的列 ⇒ 差一列 ⇒ 用户明确
    //                  表达了"我要在实参里做赋值"，放行（`(c += 5)` 这类既有用法靠它）
    int start_line = p->lex.current.line;
    int start_col = p->lex.current.column;

    Ast* arg = parse_expression(p);
    if (arg) arg->arg_paren = (arg->line != start_line) || (arg->column != start_col);
    if (arg && (arg->kind == AST_ASSIGN || arg->kind == AST_COMPOUND_ASSIGN ||
                arg->kind == AST_INDEX_ASSIGN) && !arg->arg_paren) {
        // 「命名实参候选」= 裸标识符调用的实参 + 形如 `名字 = 值`（target 是裸变量）。
        //   这种**留着不报**，交给语义阶段按函数签名判定：
        //     · 形参里确实有这个名字 ⇒ 命名实参（重排成位置实参，见 sem_normalize_named_args）
        //     · 没有 / 拿不到签名   ⇒ 在那里报错（文案与下面这条一致）
        //   为什么解析期判不了：函数可以后置定义，Parser 里也没有函数表。
        int maybe_named = allow_named && arg->kind == AST_ASSIGN &&
                          arg->u.assign.name_count == 1 && arg->u.assign.targets &&
                          arg->u.assign.targets[0] &&
                          arg->u.assign.targets[0]->kind == AST_VAR;
        if (!maybe_named) {
            error_add_at_fmt(ERR_SYNTAX, arg->line, arg->column > 0 ? arg->column : 1,
                "实参位置不能写「名 = 值」：`=` 是**赋值**（不是命名实参、也不是比较），"
                "它会在调用前真的改掉左边那个变量。想比较请写 `==`；"
                "想先赋值就把赋值单独写一行（`x = 1` 然后 `f(x, …)`）；"
                "若确实要在实参里赋值，请加括号明确写出 `f((x = 1))`；"
                "命名实参目前只支持**本模块的脚本函数**（方法 / 跨模块 / 内置函数暂不支持）");
        }
    }
    return arg;
}

// 解析函数调用表达式 func(arg1, arg2)
Ast* parse_call(Parser* p, Ast* callee) {
    // 检查当前 token 是否是 '('
    if (p->lex.current.type != TOK_LPAREN) {
        return callee;  // 不是函数调用，返回原表达式
    }

    // ★ 2026-10-24 修（第四轮报告 B6）：**跨行的 `(` 不当作调用**
    //   与 parse_postfix_inc_dec（`++`/`--`）**同一判据、同一理由**（JS restricted production）：
    //   本语言不吃分号，中缀 `(` 会把**下一行行首**的 `(expr)` 吞成对上一行表达式的调用：
    //       var a = 1
    //       (a)++          ⇒ 被吞成 `1(a)++` ⇒ 报「变量 a 在初始化前使用」（指不到真因）
    //   判据用 p->lex.prev 的行号 —— 它就是"左表达式最后一个 token"：
    //     · `var a = 1` + 换行 `(a)++` ⇒ prev(1) 行 2、`(` 行 3 ⇒ 不同行 ⇒ 不当调用 ✓
    //     · `foo(\n a,\n b)` ⇒ `(` 与 `foo` 同行 ⇒ 照旧 ✓（多行实参不受影响）
    //   代价：真把 `(` 单独写在下一行的人会得到"两条语句" —— 那种写法可读性极差，
    //   与 `++` 那条取舍一致（见 parse_postfix_inc_dec 的说明）。
    if (p->lex.current.line != p->lex.prev.line) return callee;

    int line = p->lex.current.line;

    // 普通函数调用
    Ast* ast = ast_new(AST_CALL, line);
    ast->column = callee->column;  // 用函数名的列号
    ast->u.call.callee = callee;
    ast_list_init(&ast->u.call.args);
    ast->u.call.generic_type_args = NULL;
    ast->u.call.generic_type_count = 0;
    ast->u.call.generic_type_names = NULL;
    
    lexer_next(&p->lex); // 消费 '('
    
    if (p->lex.current.type != TOK_RPAREN) {
        while (1) {
            // ★ 2026-11-07：空实参（`f(, 2)` / `f(1, , 2)`）此前报「期望表达式」+「期望 ')'」✗
            //   这里定向报一次，吃掉多余逗号后**继续解析后续实参**（只留这一条 ✓）
            if (p->lex.current.type == TOK_COMMA) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                    "实参不能为空（多写了一个逗号）—— 逗号之间必须写表达式");
                lexer_next(&p->lex);   // 吃掉多余的 ','
                if (p->lex.current.type == TOK_RPAREN) break;
                continue;
            }
            Ast* arg = parse_call_arg(p, 1);   // 裸标识符调用：允许命名实参（语义阶段判定）
            ast_list_add(&ast->u.call.args, arg);
            if (p->lex.current.type == TOK_RPAREN) break;
            if (p->lex.current.type == TOK_COMMA) {
                lexer_next(&p->lex);   // 吃掉分隔 ','
                // 尾随逗号（B3）：`f(a, b,)` 最后一个逗号之后直接是 ')' ⇒ 收尾
                if (p->lex.current.type == TOK_RPAREN) break;
                continue;
            }
            break;   // 其他情况交给下面的 consume ')' 报错 + 同步
        }
    }
    
    if (!consume(p, TOK_RPAREN, "期望 ')'")) {
        // 如果 consume 失败，继续尝试同步
        // 消费 token 直到找到 ')' 或 EOF
        while (p->lex.current.type != TOK_RPAREN && p->lex.current.type != TOK_EOF) {
            lexer_next(&p->lex);
        }
        // 如果找到 ')'，消费它
        if (p->lex.current.type == TOK_RPAREN) {
            lexer_next(&p->lex);
        }
    }
    return ast;
}

// 解析 new StructName() 或 new StructName(field=value, ...) 或 new module.StructName(...) struct 实例化
Ast* parse_new(Parser* p) {
    int line = p->lex.current.line;
    lexer_next(&p->lex); // 消费 'new'

    // 期望 struct 名称（标识符）
    if (p->lex.current.type != TOK_IDENT) {
        // ★ 2026-11-08：`new int(1)`（拿 new 造标量）此前只报这一句，但留下的 `(1)`
        //   还会再刷「声明语句后期望换行」+「解构声明必须写形状」两条 ✗ ⇒ 定向说明并跳到行尾。
        int bad_line = p->lex.current.line;
        error_add_at_fmt(ERR_SYNTAX, bad_line, p->lex.current.column,
            "new 后面期望 struct 名称 —— `new` 只用于 struct 实例化；"
            "标量/容器直接赋值即可（如 `int x = 1`、`Array[int] a = []`）");
        while (p->lex.current.type != TOK_EOF && p->lex.current.line == bad_line) {
            lexer_next(&p->lex);
        }
        return ast_new(AST_NULL, line);
    }

    char* struct_name = copy_string(p->lex.current.text, p->lex.current.len);
    lexer_next(&p->lex); // 消费 struct 名称

    // 支持 new module.StructName(...) 和 new module.StructName[Type](...) 语法
    char* module_name = NULL;
    if (p->lex.current.type == TOK_DOT) {
        lexer_next(&p->lex); // 消费 '.'
        if (p->lex.current.type != TOK_IDENT) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望 struct 名称");
            free(struct_name);
            return ast_new(AST_NULL, line);
        }
        module_name = struct_name;  // 第一个标识符是模块名
        struct_name = copy_string(p->lex.current.text, p->lex.current.len);
        lexer_next(&p->lex); // 消费 struct 名称
    }

    // 解析可选的泛型类型参数: new Box[int](value: 42)
    TypeInfo** generic_type_args = NULL;
    int generic_type_count = 0;

    // 检查是否是别名，如果是则解析为底层 struct 名（仅当没有模块前缀时）
    if (!module_name) {
        char** alias_tp_names = NULL;
        int alias_tp_count = 0;
        TypeInfo* resolved_alias_type = find_alias_with_params(p, struct_name, &alias_tp_names, &alias_tp_count);
        if (resolved_alias_type && resolved_alias_type->kind == TYPE_STRUCT && resolved_alias_type->struct_name) {
            free(struct_name);
            if (resolved_alias_type->module_qualifier && resolved_alias_type->module_qualifier[0]) {
                // ★ 2026-11-25：别名体是**限定名**时（`export alias Stack[T] = ct.Stack[T]`）
                //   必须把 `qual.name` 一起拼回去。只取 struct_name 会丢模块前缀 ⇒
                //   报「未定义的 struct 类型 'Stack'」✗（实测 2026-11-25，LenoWeb 想
                //   收编 web_generic.Stack 时撞到；类型注解那条路走 resolve_alias_in_type，
                //   只有 `new` 这一处是手写的名字替换 ⇒ 单独丢前缀）。
                size_t qn_len = strlen(resolved_alias_type->module_qualifier) + 1
                              + strlen(resolved_alias_type->struct_name) + 1;
                char* qn = (char*)malloc(qn_len);
                snprintf(qn, qn_len, "%s.%s", resolved_alias_type->module_qualifier,
                         resolved_alias_type->struct_name);
                struct_name = qn;
            } else {
                struct_name = strdup(resolved_alias_type->struct_name);
            }
            if (alias_tp_count == 0 && resolved_alias_type->generic_count > 0 && resolved_alias_type->generic_args) {
                generic_type_count = resolved_alias_type->generic_count;
                generic_type_args = (TypeInfo**)malloc(sizeof(TypeInfo*) * generic_type_count);
                for (int gi = 0; gi < generic_type_count; gi++) {
                    generic_type_args[gi] = type_copy(resolved_alias_type->generic_args[gi]);
                }
            }
        }
    }

    if (p->lex.current.type == TOK_LBRACKET) {
        lexer_next(&p->lex);  // 跳过 '['
        int gt_capacity = 8;
        if (generic_type_args) {
            // 已有别名预填充，扩容
            generic_type_args = (TypeInfo**)realloc(generic_type_args, sizeof(TypeInfo*) * gt_capacity);
        } else {
            generic_type_args = (TypeInfo**)malloc(sizeof(TypeInfo*) * gt_capacity);
        }

        do {
            if (generic_type_count >= gt_capacity) {
                gt_capacity *= 2;
                generic_type_args = (TypeInfo**)realloc(generic_type_args, sizeof(TypeInfo*) * gt_capacity);
            }
            TypeInfo* type_arg = parse_type(p);
            if (!type_arg) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望类型参数");
                type_arg = type_new(TYPE_ANY);
            }
            generic_type_args[generic_type_count++] = type_arg;
        } while (match(p, TOK_COMMA));

        consume(p, TOK_RBRACKET, "期望 ']' 结束泛型参数列表");
    }

    // 有模块前缀 or 普通路径：都需要 '('
    if (!consume(p, TOK_LPAREN, "new 后面期望 '('")) {
        if (module_name) free(module_name);
        free(struct_name);
        return ast_new(AST_NULL, line);
    }

    // 拼接模块前缀
    if (module_name) {
        int full_len = (int)strlen(module_name) + 1 + (int)strlen(struct_name) + 1;
        char* full = (char*)malloc(full_len);
        snprintf(full, full_len, "%s.%s", module_name, struct_name);
        free(module_name);
        free(struct_name);
        struct_name = full;
    }

    // 复用 parse_struct_init 的逻辑：解析命名参数列表
    Ast* ast = ast_new(AST_STRUCT_INIT, line);
    ast->u.struct_init.struct_name = struct_name;
    ast->u.struct_init.field_names = NULL;
    ast->u.struct_init.field_values = NULL;
    ast->u.struct_init.field_count = 0;
    ast->u.struct_init.generic_type_args = generic_type_args;
    ast->u.struct_init.generic_type_count = generic_type_count;

    int capacity = 8;
    ast->u.struct_init.field_names = (char**)malloc(sizeof(char*) * capacity);
    ast->u.struct_init.field_values = (Ast**)malloc(sizeof(Ast*) * capacity);

    if (p->lex.current.type != TOK_RPAREN) {
        while (1) {
            // ★ 尾随逗号（B3）：`new P(x = 1,)` —— 逗号之后直接遇到 ')' 就是收尾。
            if (p->lex.current.type == TOK_RPAREN) break;
            // 期望字段名
            // ★ 2026-11-03：位置实参（`new P(10, 20)`）此前只报一句"期望字段名"就 break，
            //   括号里的 token 全留在流里 ⇒ 后面再级联"声明语句后期望换行/';'""块没有闭合"
            //   （一个写法错误刷 3 条，真正的原因被淹没 ✗）。现在点名"不接受位置实参"，
            //   并把本层实参整体跳过去（配对括号），只留这一条错误。
            if (p->lex.current.type != TOK_IDENT) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                                 "期望字段名：new 结构体初始化必须按字段名赋值（如 new P(x = 1, y = 2)），"
                                 "不接受位置实参");
                int depth = 0;
                while (p->lex.current.type != TOK_EOF) {
                    if (p->lex.current.type == TOK_LPAREN) {
                        depth++;
                    } else if (p->lex.current.type == TOK_RPAREN) {
                        if (depth == 0) break;   // 留给下面 consume ')' 收尾
                        depth--;
                    }
                    lexer_next(&p->lex);
                }
                break;
            }

            char* field_name = copy_string(p->lex.current.text, p->lex.current.len);
            lexer_next(&p->lex);

            // 期望 '='
            if (!consume(p, TOK_EQ, "期望 '='")) {
                free(field_name);
                break;
            }

            // ★ 2026-11-07：字段值缺失（`new P(x = )` / `new P(x = , y = 3)`）此前报
            //   「期望表达式」+「期望 ')'」(+「声明语句后期望换行」) 最多 4 条 ✗。
            //   这里定向报一次，并**继续解析后续字段**（只留这一条 ✓）
            if (p->lex.current.type == TOK_COMMA || p->lex.current.type == TOK_RPAREN) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                    "字段 '%s' 的初始值不能为空 —— '=' 后面必须写表达式（如 new P(x = 1)）",
                    field_name);
                free(field_name);
                if (p->lex.current.type == TOK_RPAREN) break;
                lexer_next(&p->lex);   // 吃掉 ','
                if (p->lex.current.type == TOK_RPAREN) break;
                continue;
            }

            // 解析字段值
            Ast* field_value = parse_expression(p);

            // 扩容检查
            if (ast->u.struct_init.field_count >= capacity) {
                capacity *= 2;
                ast->u.struct_init.field_names = (char**)realloc(ast->u.struct_init.field_names,
                                                                  sizeof(char*) * capacity);
                ast->u.struct_init.field_values = (Ast**)realloc(ast->u.struct_init.field_values,
                                                                  sizeof(Ast*) * capacity);
            }

            ast->u.struct_init.field_names[ast->u.struct_init.field_count] = field_name;
            ast->u.struct_init.field_values[ast->u.struct_init.field_count] = field_value;
            ast->u.struct_init.field_count++;

            if (p->lex.current.type == TOK_RPAREN) break;
            if (p->lex.current.type == TOK_COMMA) {
                lexer_next(&p->lex);   // 吃掉分隔 ','
                if (p->lex.current.type == TOK_RPAREN) break;   // 尾随逗号（合法）
                continue;
            }
            break;   // 其他情况交给下面 consume ')' 报错 + 同步
        }
    }

    consume(p, TOK_RPAREN, "期望 ')'");
    return ast;
}

// ★ 2026-11-08：`a[1:2:3]`（Python / C# 的"步长"写法）—— 本语言切片只支持 start:end。
//   此前第三个 ':' 留给外层 ⇒ 只报「期望 ']'」+「期望 ')'」，完全看不出是什么写错了 ✗。
//   这里定向报错，并把多余部分跳到 ']' 前，避免级联。
static void slice_reject_extra_step(Parser* p) {
    if (p->lex.current.type != TOK_COLON) return;
    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
        "切片只支持 arr[start:end] —— 不支持第三个「步长」（如 a[1:2:3] 中的 `:3`）；删掉它即可");
    while (p->lex.current.type != TOK_RBRACKET &&
           p->lex.current.type != TOK_RPAREN &&
           p->lex.current.type != TOK_SEMI &&
           p->lex.current.type != TOK_RBRACE &&
           p->lex.current.type != TOK_EOF) {
        lexer_next(&p->lex);
    }
}

// 解析索引表达式 arr[index] 或切片 arr[start:end]
// 同时支持泛型函数调用：funcName[int](args) 或 funcName[Box](args)
Ast* parse_index(Parser* p, Ast* obj) {
    // ★ 2026-10-30：前缀表达式解析失败时 obj 可能是 NULL（Pratt 循环仍会带着 NULL
    //   调中缀解析器）⇒ 直接返回，避免空指针解引用（UBSAN 实测）。
    if (!obj) return NULL;
    int line = p->lex.current.line;
    lexer_next(&p->lex); // 消费 '['

    // 检查是否是泛型函数调用：funcName[int, string](args) 或 obj.method[Type](args)
    // 条件：obj 是 AST_VAR、AST_FIELD_ACCESS、AST_MODULE_ACCESS
    //       或 AST_INDEX（属性访问 expr["method"]，index 是字符串字面量）
    //       且 [ 后面是类型关键字或标识符
    // 注意：当 [ 后面是小写开头的标识符时（如 arr[i]），不应尝试泛型解析，
    //       因为类型名通常大写开头，而小写标识符更可能是变量/表达式
    int is_generic_call_candidate = (obj->kind == AST_VAR || obj->kind == AST_FIELD_ACCESS || obj->kind == AST_MODULE_ACCESS);
    // 也支持 (expr).method[Type](args) 模式：obj 是 AST_INDEX，index 是字符串字面量
    if (obj->kind == AST_INDEX && obj->u.index.index && obj->u.index.index->kind == AST_STRING) {
        is_generic_call_candidate = 1;
    }
    // 小写开头的标识符不可能是泛型类型参数，跳过泛型解析路径
    // 这样 arr[i](args) 会被正确解析为数组索引+调用，而非泛型调用
    int is_lowercase_ident = (p->lex.current.type == TOK_IDENT &&
                              p->lex.current.text && p->lex.current.len > 0 &&
                              p->lex.current.text[0] >= 'a' && p->lex.current.text[0] <= 'z');
    if (is_generic_call_candidate && is_generic_type_start_token(p->lex.current.type) && !is_lowercase_ident) {
        // 保存词法器状态，以便回退
        Lexer saved_lex = p->lex;

        // 尝试解析为泛型类型参数
        TypeInfo** generic_type_args = (TypeInfo**)malloc(sizeof(TypeInfo*) * 8);
        char** generic_type_names = (char**)malloc(sizeof(char*) * 8);
        int gt_capacity = 8;
        int count = 0;
        int parse_ok = 1;

        // ★ 这一段是**猜测**（失败会用上面的 saved_lex 回退词法器）⇒ 期间的诊断必须**一起回滚** ✗
        //   否则下标访问会被猜测里的诊断冤枉：实测（2026-10-12，parse_type 收口"限定名检查"后）
        //     `a[Slot.ONE]`      ⇒ 猜测里报「不支持带模块前缀的类型名」✗（它根本不是类型 ✓）
        //     `colors[SDL3.X]` 这类同理 ⇒ 当时一次套件就红了 4 个用例 ✓
        //   口径与枚举求值器（parser_func.c 的 parser_eval_const_expr_text）**一致**：
        //   静默段内只要报过任何错，这次猜测就**不可信**（判失败、走回退）✓
        error_silence_begin();

        do {
            if (count >= gt_capacity) {
                gt_capacity *= 2;
                generic_type_args = (TypeInfo**)realloc(generic_type_args, sizeof(TypeInfo*) * gt_capacity);
                generic_type_names = (char**)realloc(generic_type_names, sizeof(char*) * gt_capacity);
            }
            TypeInfo* arg_type = parse_type(p);
            if (!arg_type) { parse_ok = 0; break; }
            const char* tn = type_to_string(arg_type);
            generic_type_names[count] = strdup(tn);
            generic_type_args[count] = arg_type;
            count++;
        } while (p->lex.current.type == TOK_COMMA && (lexer_next(&p->lex), 1));

        int silenced_in_speculation = error_silence_end();
        if (silenced_in_speculation > 0) parse_ok = 0;   // 报过错 ⇒ 当类型看不可信 ✓

        if (parse_ok && p->lex.current.type == TOK_RBRACKET) {
            lexer_next(&p->lex); // 消费 ']'

            // 检查后面是否跟 ( — 如果是，则为泛型函数调用
            if (p->lex.current.type == TOK_LPAREN) {
                // 如果 obj 是 MODULE_ACCESS（如 intBox.map），创建 MODULE_CALL
                if (obj->kind == AST_MODULE_ACCESS) {
                    Ast* ast = ast_new(AST_MODULE_CALL, line);
                    ast->u.module_call.module_name = obj->u.module_access.module_name;
                    ast->u.module_call.method_name = obj->u.module_access.member_name;
                    ast_list_init(&ast->u.module_call.args);
                    ast->u.module_call.lib_ref.kind = SYM_GLOBAL;
                    ast->u.module_call.lib_ref.index = -1;
                    ast->u.module_call.lib_ref.name = NULL;
                    ast->u.module_call.generic_type_args = generic_type_args;
                    ast->u.module_call.generic_type_count = count;
                    ast->u.module_call.generic_type_names = generic_type_names;
                    ast->u.module_call.clib_return_type = NULL;

                    // 释放原始 MODULE_ACCESS（name 已转移，需置 NULL 避免双重释放）
                    obj->u.module_access.module_name = NULL;
                    obj->u.module_access.member_name = NULL;
                    free(obj->u.module_access.ref.name);
                    obj->u.module_access.ref.name = NULL;
                    free(obj);

                    lexer_next(&p->lex); // 消费 '('
                    if (p->lex.current.type != TOK_RPAREN) {
                        do {
                            Ast* arg = parse_call_arg(p, 0);
                            ast_list_add(&ast->u.module_call.args, arg);
                        } while (match(p, TOK_COMMA));
                    }
                    consume(p, TOK_RPAREN, "期望 ')'");
                    return ast;
                }

                Ast* ast = ast_new(AST_CALL, line);
                ast->u.call.callee = obj;
                ast_list_init(&ast->u.call.args);
                ast->u.call.generic_type_args = generic_type_args;
                ast->u.call.generic_type_count = count;
                ast->u.call.generic_type_names = generic_type_names;

                lexer_next(&p->lex); // 消费 '('
                if (p->lex.current.type != TOK_RPAREN) {
                    do {
                        Ast* arg = parse_call_arg(p, 1);
                        ast_list_add(&ast->u.call.args, arg);
                    } while (match(p, TOK_COMMA));
                }
                consume(p, TOK_RPAREN, "期望 ')'");
                return ast;
            }

            // ★ 2026-11-10：`类型名[类型实参].成员(实参…)` —— 泛型载荷 enum 的**显式**
            //   类型实参写法（`Res[int].ok(1)`）。此前这里整段回退成"索引表达式"，
            //   最终报的是「期望表达式」（列号还指向 `]`），完全看不出该写什么 ✗。
            //   ⚠ 只认 obj 是**以大写字母开头的裸变量**（= 类型名/模块名的书写惯例）：
            //     `_runRens[i].destroy()` 这类下划线开头的数组变量必须继续走"下标 + 方法调用"
            //     ——实测不加上限时它会在这里被判成 `_runRens` 模块的成员调用 ⇒ AST 错乱，
            //     模块编译阶段 ast_free 直接 0xC0000005（sdl_window.leno）。
            //   `gm.Res[int].ok(…)` 这种限定形态仍走原路径（跨模块类型不支持显式实参）。
            if (p->lex.current.type == TOK_DOT && obj->kind == AST_VAR &&
                obj->u.var.name && obj->u.var.name[0] >= 'A' && obj->u.var.name[0] <= 'Z') {
                Lexer saved_dot = p->lex;
                int member_column = p->lex.current.column;
                lexer_next(&p->lex);   // 消费 '.'
                char* member_name = NULL;
                if (p->lex.current.type == TOK_IDENT) {
                    member_column = p->lex.current.column;
                    member_name = copy_string(p->lex.current.text, p->lex.current.len);
                    lexer_next(&p->lex);   // 消费成员名
                }
                if (member_name && p->lex.current.type == TOK_LPAREN) {
                    Ast* ast = ast_new(AST_MODULE_CALL, line);
                    ast->column = member_column;
                    ast->u.module_call.module_name = obj->u.var.name;   // 名字转移
                    ast->u.module_call.method_name = member_name;
                    ast_list_init(&ast->u.module_call.args);
                    ast->u.module_call.lib_ref.kind = SYM_GLOBAL;
                    ast->u.module_call.lib_ref.index = -1;
                    ast->u.module_call.lib_ref.name = NULL;
                    ast->u.module_call.generic_type_args = generic_type_args;
                    ast->u.module_call.generic_type_count = count;
                    ast->u.module_call.generic_type_names = generic_type_names;
                    ast->u.module_call.clib_return_type = NULL;

                    obj->u.var.name = NULL;
                    free(obj->u.var.ref.name);
                    obj->u.var.ref.name = NULL;
                    if (obj->cached_type) { type_free(obj->cached_type); obj->cached_type = NULL; }
                    free(obj);

                    lexer_next(&p->lex);   // 消费 '('
                    if (p->lex.current.type != TOK_RPAREN) {
                        do {
                            Ast* arg = parse_call_arg(p, 0);
                            ast_list_add(&ast->u.module_call.args, arg);
                        } while (match(p, TOK_COMMA));
                    }
                    consume(p, TOK_RPAREN, "期望 ')'");
                    return ast;
                }
                free(member_name);
                p->lex = saved_dot;   // 不是 `X[..].name(` ⇒ 回退成普通索引
                error_set_column(saved_dot.current.column);
            }
        }

        // 不是泛型调用，清理泛型解析结果
        for (int i = 0; i < count; i++) {
            type_free(generic_type_args[i]);
            free(generic_type_names[i]);
        }
        free(generic_type_args);
        free(generic_type_names);

        // 回退词法器状态，按普通索引处理
        p->lex = saved_lex;
            error_set_column(saved_lex.current.column);  // 恢复列号
    }

    // 检查是否是切片语法：arr[start:end]
    if (p->lex.current.type == TOK_COLON) {
        lexer_next(&p->lex); // 消费 ':'
        // 语法: arr[:end] - 从开头到end；arr[:] - 双侧省略（整段复制）
        // ★ 2026-11-02：此前 [: ] 直接 parse_expression ⇒ 报「期望表达式」，
        //   而 arr[:3] / arr[5:] 都合法 ⇒ 解析器不对称（T28）。这里补上"紧随 ] 即省略"。
        Ast* end = NULL;
        if (p->lex.current.type != TOK_RBRACKET) {
            end = parse_expression(p);
        }
        slice_reject_extra_step(p);
        consume(p, TOK_RBRACKET, "期望 ']'");

        Ast* ast = ast_new(AST_SLICE, line);
        ast->u.slice.obj = obj;
        ast->u.slice.start = NULL; // 从开头开始
        ast->u.slice.end = end;
        return ast;
    }
    
    Ast* first = parse_expression(p);
    
    // 检查是否是切片语法：arr[start:end]
    if (p->lex.current.type == TOK_COLON) {
        lexer_next(&p->lex); // 消费 ':'
        
        Ast* end = NULL;
        if (p->lex.current.type != TOK_RBRACKET) {
            end = parse_expression(p);
        }
        slice_reject_extra_step(p);
        consume(p, TOK_RBRACKET, "期望 ']'");
        
        Ast* ast = ast_new(AST_SLICE, line);
        ast->u.slice.obj = obj;
        ast->u.slice.start = first;
        ast->u.slice.end = end;
        return ast;
    }
    
    // 普通索引
    consume(p, TOK_RBRACKET, "期望 ']'");

    Ast* ast = ast_new(AST_INDEX, line);
    ast->column = obj->column;  // 用数组变量的列号
    ast->u.index.obj = obj;
    ast->u.index.index = first;
    return ast;
}

// 点号访问解析器（dict.key 转换为 dict["key"]，或方法调用 arr.method() / io.print()）
Ast* parse_dot(Parser* p, Ast* left) {
    int line = p->lex.current.line;
    lexer_next(&p->lex); // 消费 '.'
    
    // 点号后面必须是标识符
    if (p->lex.current.type != TOK_IDENT) {
        // ★ 2026-10-20（M5b 同族）：`.` 后撞**保留字**要说清，别再只给「期望属性名」
        //   实测来源：给 LenoHTTP 加中间件时把方法名起成 `use`（`http.use(app, fn)`）
        //   ⇒ 第一条只说「期望属性名」，随后 `use` 又被当语句开头 ⇒ 再冒第二条
        //   「use 语句期望模块名」。两条都指不到"`use` 是保留字"这个真因 ✗
        if (is_type_keyword(p->lex.current.type)) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                     "不能使用关键字(%.*s)作为属性名",
                     p->lex.current.len, p->lex.current.text);
        } else {
            const char* kw = lexer_keyword_text(p->lex.current.type);
            if (kw) {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                    "'%s' 是**保留字** ✗ 不能用作方法名/字段名 —— 换个名字（如 before / apply / with）；"
                    "若确实要用这个键名，写成 x[\"%s\"] ✓", kw, kw);
            } else {
                error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "期望属性名");
            }
        }
        // 吞掉这个非法 token：否则外层还会把它当语句开头（`use` ⇒ "use 语句期望模块名"），
        //   再加"期望 ')'" "期望表达式" 一串级联噪音（实测 1 条真因 + 4 条噪音 ✗）
        lexer_next(&p->lex);
        return left;
    }
    
    // 保存方法名/属性名及其列号
    int name_column = p->lex.current.column;
    char* name = copy_string(p->lex.current.text, p->lex.current.len);
    lexer_next(&p->lex); // 消费标识符
    
    // 检查后面是否是 '(' - 方法调用
    if (p->lex.current.type == TOK_LPAREN) {
        // 方法调用：left.name(...)
        if (left->kind == AST_VAR) {
            // 变量方法调用：arr.add(...) 或 module.func(...)
            // 统一创建为 MODULE_CALL，由语义分析阶段确定具体类型
            Ast* ast = ast_new(AST_MODULE_CALL, line);
            ast->column = name_column; // 用方法名的列号，而非 '(' 的列号
            ast->u.module_call.module_name = left->u.var.name;
            ast->u.module_call.method_name = name;
            ast_list_init(&ast->u.module_call.args);
            ast->u.module_call.generic_type_args = NULL;
            ast->u.module_call.generic_type_count = 0;
            ast->u.module_call.generic_type_names = NULL;
            ast->u.module_call.clib_return_type = NULL;
            left->u.var.name = NULL;
            free(left->u.var.ref.name);
            left->u.var.ref.name = NULL;
            if (left->cached_type) { type_free(left->cached_type); left->cached_type = NULL; }
            free(left);
            
            lexer_next(&p->lex); // 消费 '('
            
            // 解析参数列表
            if (p->lex.current.type != TOK_RPAREN) {
                do {
                    Ast* arg = parse_call_arg(p, 0);
                    ast_list_add(&ast->u.module_call.args, arg);
                } while (match(p, TOK_COMMA));
            }
            
            consume(p, TOK_RPAREN, "期望 ')'");
            return ast;
        } else {
            // 表达式方法调用：(expr).method(...)
            // 创建为 CALL，callee 是 INDEX 节点 (expr)["method"]
            Ast* method_str = ast_new(AST_STRING, line);
            method_str->u.string.value = name;
            method_str->u.string.len = (int)strlen(name);

            Ast* index_ast = ast_new(AST_INDEX, line);
            index_ast->u.index.obj = left;
            index_ast->u.index.index = method_str;
            
            Ast* ast = ast_new(AST_CALL, line);
            ast->column = name_column; // 用方法名的列号
            ast->u.call.callee = index_ast;
            ast_list_init(&ast->u.call.args);
            ast->u.call.is_tail_call = 0;
            
            lexer_next(&p->lex); // 消费 '('
            
            // 解析参数列表
            if (p->lex.current.type != TOK_RPAREN) {
                do {
                    Ast* arg = parse_call_arg(p, 0);   // (expr).method(...)：本期不支持命名实参
                    ast_list_add(&ast->u.call.args, arg);
                } while (match(p, TOK_COMMA));
            }
            
            consume(p, TOK_RPAREN, "期望 ')'");
            return ast;
        }
    }
    
    // 不是方法调用，是属性访问
    if (left->kind == AST_VAR) {
        // 检查是否是模块成员访问（如 test.PI）或 struct 字段访问
        // 暂时无法确定，先创建 MODULE_ACCESS，由语义分析阶段判断
        Ast* ast = ast_new(AST_MODULE_ACCESS, line);
        ast->column = name_column; // 用属性名的列号
        ast->u.module_access.module_name = left->u.var.name;
        ast->u.module_access.member_name = name;
        ast->u.module_access.ref.kind = SYM_GLOBAL;
        ast->u.module_access.ref.index = -1;
        ast->u.module_access.ref.name = NULL;

        // 释放原始 AST_VAR 节点（name 已转移，需置 NULL 避免双重释放）
        left->u.var.name = NULL;
        free(left->u.var.ref.name);
        left->u.var.ref.name = NULL;
        if (left->cached_type) { type_free(left->cached_type); left->cached_type = NULL; }
        free(left);

        return ast;
    }
    
    // 对于非变量类型（如索引表达式 arr[index]），使用 INDEX 节点
    // 将属性名转换为字符串作为索引
    Ast* index = ast_new(AST_STRING, line);
    index->u.string.value = name;
    index->u.string.len = (int)strlen(name);

    Ast* ast = ast_new(AST_INDEX, line);
    ast->u.index.obj = left;
    ast->u.index.index = index;
    return ast;
}

// 安全访问解析器（expr?.field / expr?.method()）
Ast* parse_safe_dot(Parser* p, Ast* left) {
    int line = p->lex.current.line;
    lexer_next(&p->lex); // 消费 '?.'
    // 期望标识符（与 parse_dot 同款：撞保留字要说清，别只说「期望属性名」）
    if (p->lex.current.type != TOK_IDENT) {
        const char* kw = lexer_keyword_text(p->lex.current.type);
        if (kw) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "'%s' 是**保留字** ✗ 不能用作方法名/字段名 —— 换个名字；"
                "若确实要用这个键名，写成 x[\"%s\"] ✓", kw, kw);
        } else {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "?. 后期望属性名");
        }
        lexer_next(&p->lex);      // 吞掉非法 token，避免外层再把它当语句开头（同 parse_dot）
        return left;
    }
    char* name = copy_string(p->lex.current.text, p->lex.current.len);
    lexer_next(&p->lex); // 消费标识符
    Ast* ast = ast_new(AST_SAFE_ACCESS, line);
    ast->u.safe_access.obj = left;
    ast->u.safe_access.name = name;
    ast->u.safe_access.is_call = 0;
    ast_list_init(&ast->u.safe_access.args);
    ast->u.safe_access.field_index = -1;
    ast->u.safe_access.callee_is_async = 0;
    ast->u.safe_access.generic_type_args = NULL;
    ast->u.safe_access.generic_type_count = 0;
    ast->u.safe_access.generic_type_names = NULL;
    // 检查是否是方法调用
    if (p->lex.current.type == TOK_LPAREN) {
        ast->u.safe_access.is_call = 1;
        lexer_next(&p->lex); // 消费 '('
        if (p->lex.current.type != TOK_RPAREN) {
            do {
                Ast* arg = parse_call_arg(p, 0);   // ?.m(...)：本期不支持命名实参
                ast_list_add(&ast->u.safe_access.args, arg);
            } while (match(p, TOK_COMMA));
        }
        consume(p, TOK_RPAREN, "期望 ')'");
    }
    return ast;
}

// 解析赋值表达式（复合赋值 +=, -= 等，单个赋值）
// 并行赋值 a, b = c, d 在 parse_expression_stmt 中处理
Ast* parse_assignment(Parser* p, Ast* left) {
    int line = p->lex.current.line;
    int left_column = left->column;  // 保存左侧表达式（变量名）的列号
    LenoTokenType op = p->lex.current.type;  // 保存运算符类型
    lexer_next(&p->lex); // 消费 '=' 或 '+=', '-=' 等

    // 解析右侧表达式
    Ast* value = parse_expression(p);

    // 处理索引赋值: dict["key"] = value 或 arr[0] = value
    if (left->kind == AST_INDEX) {
        // ★ 2026-10-24 修（堆损坏 0xC0000374 的真凶）：
        //   原来复合赋值这里是「新建一个 AST_INDEX 做读、但**共享** left 的 obj/index」，
        //   而下面 assign_ast 又拿走同一对 obj/index
        //   ⇒ **两个节点同时拥有同一对子节点** ⇒ 析构时释放两遍 ⇒ 堆损坏
        //     （gdb 里表现为 type_free 收到 0xFEEEFEEE = 已释放填充值）。
        //   现在不再造那个节点：运算符记进 op，由 codegen 做「读旧值 → 算 → 写回」，
        //   下标只求值一次（比手写 arr[f()] = arr[f()] + v 更正确）。
        Ast* assign_ast = ast_new(AST_INDEX_ASSIGN, line);
        assign_ast->column = left->column;
        assign_ast->u.index_assign.obj = left->u.index.obj;
        assign_ast->u.index_assign.index = left->u.index.index;
        assign_ast->u.index_assign.value = value;
        assign_ast->u.index_assign.field_index = -1;
        // 普通 '=' 时 op == TOK_EQ，codegen 只认复合 token ⇒ 自动走普通路径
        assign_ast->u.index_assign.op = op;

        // 子节点所有权已转交 ⇒ 置空后再释放壳节点（普通 free，不递归）
        left->u.index.obj = NULL;
        left->u.index.index = NULL;
        free(left);

        return assign_ast;
    }

    // 处理属性赋值: obj.prop = value（AST_MODULE_ACCESS 在赋值上下文中）
    // 保留 AST_MODULE_ACCESS，让语义分析阶段决定是字段访问还是索引访问
    if (left->kind == AST_MODULE_ACCESS) {
        // ★ 2026-11-02（B1）：`obj.prop ?? = v` ⇒ 交给 INDEX_ASSIGN 的"读-改-写"路径，
        //   与 `obj[i] ?? = v` 同一套 codegen（判空 → 只在 null 时求右值 → 写回）。
        //   ⚠ 不能像下面的 `+=` 那样脱糖成 `obj["prop"] = obj["prop"] ?? v`：
        //     那条路在**非 null 时也会写回**（值相同，行为等价但多一次写），
        //     而且右值求值时机与"只在 null 时求值"的口径不一致（`??` 是短的，写回不是）。
        //     统一走 op 让 codegen 判更干净，也避免语义阶段把 binop 当右值做类型检查。
        if (op == TOK_COALESCE_ASSIGN) {
            Ast* obj_ast = ast_new(AST_VAR, line);
            obj_ast->u.var.name = strdup(left->u.module_access.module_name);

            Ast* idx_ast = ast_new(AST_STRING, line);
            idx_ast->u.string.value = strdup(left->u.module_access.member_name);
            idx_ast->u.string.len = (int)strlen(left->u.module_access.member_name);

            Ast* assign_ast = ast_new(AST_INDEX_ASSIGN, line);
            assign_ast->column = left_column;
            assign_ast->u.index_assign.obj = obj_ast;
            assign_ast->u.index_assign.index = idx_ast;
            assign_ast->u.index_assign.value = value;
            assign_ast->u.index_assign.field_index = -1;
            assign_ast->u.index_assign.op = TOK_COALESCE_ASSIGN;

            free(left->u.module_access.member_name);
            free(left->u.module_access.module_name);
            free(left);

            return assign_ast;
        }

        // 处理复合赋值运算符
        if (op == TOK_PLUSEQ || op == TOK_MINUSEQ || op == TOK_STAREQ || op == TOK_SLASHEQ ||
            op == TOK_MODEQ || op == TOK_BITANDEQ || op == TOK_BITOREQ || op == TOK_BITXOREQ ||
            op == TOK_SHLEQ || op == TOK_SHREQ || op == TOK_USHREQ) {
            // 创建变量节点作为对象
            Ast* obj = ast_new(AST_VAR, line);
            obj->u.var.name = strdup(left->u.module_access.module_name);

            // 创建索引访问节点用于二元运算
            Ast* index = ast_new(AST_STRING, line);
            index->u.string.value = strdup(left->u.module_access.member_name);
            index->u.string.len = (int)strlen(left->u.module_access.member_name);

            Ast* index_access = ast_new(AST_INDEX, line);
            index_access->u.index.obj = obj;
            index_access->u.index.index = index;

            // 创建二元运算: obj["prop"] + value
            Ast* binop = ast_new(AST_BINOP, line);
            binop->u.binop.l = index_access;
            binop->u.binop.r = value;
            switch (op) {
                case TOK_PLUSEQ:  binop->u.binop.op = TOK_PLUS; break;
                case TOK_MINUSEQ: binop->u.binop.op = TOK_MINUS; break;
                case TOK_STAREQ:  binop->u.binop.op = TOK_STAR; break;
                case TOK_SLASHEQ: binop->u.binop.op = TOK_SLASH; break;
                case TOK_MODEQ:   binop->u.binop.op = TOK_MOD; break;
                case TOK_BITANDEQ: binop->u.binop.op = TOK_BITAND; break;
                case TOK_BITOREQ:  binop->u.binop.op = TOK_BITOR; break;
                case TOK_BITXOREQ: binop->u.binop.op = TOK_BITXOR; break;
                case TOK_SHLEQ:    binop->u.binop.op = TOK_SHL; break;
                case TOK_SHREQ:    binop->u.binop.op = TOK_SHR; break;
                case TOK_USHREQ:   binop->u.binop.op = TOK_USHR; break;
                default: break;
            }
            
            // 创建索引赋值节点
            Ast* index_ast = ast_new(AST_STRING, line);
            index_ast->u.string.value = strdup(left->u.module_access.member_name);
            index_ast->u.string.len = (int)strlen(left->u.module_access.member_name);
            
            Ast* obj_ast = ast_new(AST_VAR, line);
            obj_ast->u.var.name = strdup(left->u.module_access.module_name);
            
            Ast* assign_ast = ast_new(AST_INDEX_ASSIGN, line);
            assign_ast->u.index_assign.obj = obj_ast;
            assign_ast->u.index_assign.index = index_ast;
            assign_ast->u.index_assign.value = binop;
            
            // 释放原来的 AST_MODULE_ACCESS 节点
            free(left->u.module_access.member_name);
            free(left->u.module_access.module_name);
            free(left);
            
            return assign_ast;
        }
        
        // 普通赋值：保留 AST_MODULE_ACCESS，让语义分析阶段决定
        Ast* ast = ast_new(AST_ASSIGN, line);
        ast->column = left_column;
        ast->u.assign.names = (char**)malloc(sizeof(char*));
        ast->u.assign.name_count = 1;
        ast->u.assign.targets = (Ast**)malloc(sizeof(Ast*));
        ast->u.assign.targets[0] = left;  // 保留 AST_MODULE_ACCESS
        ast->u.assign.value = value;
        ast->u.assign.refs = (SymRef*)calloc(1, sizeof(SymRef));
        ast->u.assign.names[0] = strdup(left->u.module_access.module_name);  // 使用模块名作为变量名
        
        return ast;
    }

    if (left->kind != AST_VAR) {
        // ★ 2026-11-06：落点改到**赋值目标本身**（此前用 p->lex.current，值已解析完 ⇒
        //   报在 `}` 那一行，看不出是哪条语句）；同时把可写的形状说清。
        error_add_at_fmt(ERR_SYNTAX, left->line, left->column,
            "赋值目标必须是变量或索引（如 `a = 1` / `arr[0] = 1`），不能给表达式的结果赋值");
        return NULL;
    }

    // 处理复合赋值运算符: += -= *= /= %= &= |= ^= <<= >>= 以及空值合并赋值
    if (op == TOK_PLUSEQ || op == TOK_MINUSEQ || op == TOK_STAREQ || op == TOK_SLASHEQ ||
        op == TOK_MODEQ || op == TOK_BITANDEQ || op == TOK_BITOREQ || op == TOK_BITXOREQ ||
        op == TOK_SHLEQ || op == TOK_SHREQ || op == TOK_USHREQ ||
        op == TOK_COALESCE_ASSIGN) {
        // 创建复合赋值节点
        Ast* ast = ast_new(AST_COMPOUND_ASSIGN, line);
        ast->column = left_column;
        ast->u.compound_assign.name = strdup(left->u.var.name);
        ast->u.compound_assign.value = value;
        ast->u.compound_assign.op = op;
        // ref 信息在语义分析时填充
        
        // 释放临时变量节点
        free(left->u.var.name);
        free(left);
        
        return ast;
    }

    // 普通单个赋值
    Ast* ast = ast_new(AST_ASSIGN, line);
    ast->column = left_column;
    ast->u.assign.names = (char**)malloc(sizeof(char*));
    ast->u.assign.name_count = 1;
    ast->u.assign.targets = (Ast**)malloc(sizeof(Ast*));
    ast->u.assign.targets[0] = left;
    ast->u.assign.value = value;
    ast->u.assign.refs = (SymRef*)calloc(1, sizeof(SymRef));
    ast->u.assign.names[0] = strdup(left->u.var.name);

    return ast;
}

// 后缀 ++ 和 -- 解析器
//
// ★ 2026-10-15 修（用户实测）：**后缀 `++`/`--` 不许跨行**
//   —— 与 JS 的 "restricted production"（`++`/`--` 前不得有行终止符）同一条规则，理由也一样：
//   本语言**不吃分号**（语句尾部可选分号）+ 后缀运算符的优先级最高 ⇒
//   `上一行的表达式` 会把**下一行行首的 `++i`** 吃成 `表达式++` ✗✗
//
//   实测现象（三行最小复现）：
//       int i = 1
//       ++i
//       print(_str(i))
//   ⇒ `1` 与下一行的 `++` 绑成 `1++`，剩下的 `i print` 被当成"类型 i 的变量 print" ⇒
//     报「未定义的类型: i」+「局部变量 'print' 声明后从未被使用」✗
//   ⇒ 两条错**都指不到真因**（看着像"不支持前缀自增"，其实是跨行吞行 ✓）。
//
//   判据用 **`p->lex.prev` 的行号**（上一个已消费的 token）：它天然就是"左表达式最后一个 token" ✓
//   · `int i = 1` + 换行 `++i`   ⇒ prev(1) 行 2、`++` 行 3 ⇒ 不同行 ⇒ **不当后缀**（留给下一句当前缀）✓
//   · `var x = f(a,\n b)` + 换行 `++i` ⇒ prev(`)`) 行 2、`++` 行 3 ⇒ 同样正确拒绝 ✓
//   · `i++`（同一行）⇒ 照旧 ✓（prev=`i` 同行 ✓）
//   ⚠ 代价：真有人把后缀 `++` 单独写在下一行（`x` 换行 `++`）⇒ 会被当成"两条语句" ⇒ 报语法错 ✗
//     这是**有意**的取舍：那种写法在 JS 里同样不合法，而且它反而是最容易被误读的写法 ✓
Ast* parse_postfix_inc_dec(Parser* p, Ast* left) {
    // 跨行 ⇒ 不消费、原样返回（`parse_precedence` 见到"返回原 left"会**退出中缀循环** ✓）
    if (p->lex.current.line != p->lex.prev.line) return left;

    LenoTokenType op = p->lex.current.type;
    int line = p->lex.current.line;
    lexer_next(&p->lex);

    Ast* ast = ast_new(AST_UNARY, line);
    ast->u.unary.op = op;
    ast->u.unary.operand = left;
    ast->u.unary.is_postfix = 1;  // 后缀形式
    return ast;
}

// 解析类型检查表达式: expr is type
//
// ★ 2026-10-10（A 组第 6 条）：**`is not` 依然不合法** ✓（**有意**：类型检查的取反只写
//   `not (x is T)` ✓ —— 语言里只有这一种写法 ✓，入门教程里 `is` 也只讲类型收窄 ✓）
//   但原来这条坑的**报错很差** ✗（速查 §三 ③ 实测）：`x is not string` 会喷**两条**错 ——
//     「类型检查表达式期望类型名（如 int, float, string, bool, Array[int] 等）」
//     + 一条纯噪音「期望表达式」✗（成因：第一条失败后，解析器手里还端着 `not string` ✓）。
//   写的人从这两条里看不出"原来是 `is not` 不行" ✗ ⇒ 现在：
//     ① 报**单条**、直接说清不支持 + 给出正确写法 ✓（落点指向那个 `not` ✓）；
//     ② 顺手把 `not` 消费掉，让后面按正常的 `is 类型` 继续解析 ⇒ **不再产生第二条噪音** ✗。
//   ⚠ 注意别"顺手把它实现成合法语法" ✗ —— 我第一版就是这么干的 ✗（加了 negate 分支 ✓）：
//     那是**擅自加语言** ✓ 已撤回 ✓（语言里取反类型检查的**正式写法**是另一套 ✓ 见下 ✓）。
//   ⚠ 文案也别只甩一种写法 ✗（我第二版就只说了 `not (x is T)` ✓ 漏了地道的那个 ✓）：
//     本语言的否定类型守卫是 **`x not is T`** ✓（`if` / `for` 的条件位置 ✓ 由
//     parser_stmt_control.c 的 `is_not_is` 实现 ✓ 连 `s.age not is int` 这种字段守卫都支持 ✓，
//     用例 `assert/test_narrow_edge.leno` 的"测试 11: 否定类型守卫 (not is)" 就是它 ✓）；
//     而**表达式**位置（`return` / 赋值右侧…）没有 `not is` ✗ ⇒ 那里写 `not (x is T)` ✓。
Ast* parse_type_check(Parser* p, Ast* left) {
    int line = p->lex.current.line;
    lexer_next(&p->lex); // 消费 "is"

    // ★ `is not`：紧跟 `is` 之后的 `not` ⇒ 单条说清"不支持" ✓（别让它变成两条噪音 ✗）
    if (p->lex.current.type == TOK_NOT) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                     "本语言不支持 `is not` —— 取反请写 `x not is 类型`"
                     "（if / for 条件里 ✓ 如 if a not is string）或 `not (x is 类型)`（表达式里 ✓）");
        lexer_next(&p->lex);   // 消费 `not` ✓ 让后面按正常的 `is 类型` 继续解析（不当场再喷一条 ✗）
    }

    // 解析类型
    TypeInfo* type_info = parse_type(p);
    if (!type_info) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "类型检查表达式期望类型名（如 int, float, string, bool, Array[int] 等）");
        return left;
    }
    // 模块限定类型名（`v is a.Point`）：此前会静默 misparse 成 `(v is a).Point`
    if (!parser_reject_module_qualified_type(p, type_info)) return left;

    // 创建类型检查 AST 节点
    Ast* ast = ast_new(AST_TYPE_CHECK, line);
    ast->u.type_check.expr = left;
    ast->u.type_check.type = type_info;
    return ast;
}

Ast* parse_as_cast(Parser* p, Ast* left) {
    int line = p->lex.current.line;
    lexer_next(&p->lex);

    TypeInfo* type_info = parse_type(p);
    if (!type_info) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "as 转型表达式期望类型名");
        return left;
    }
    // 模块限定类型名（`v as a.Point`）：此前**语法通过**、运行期才炸（最坏的一种）
    if (!parser_reject_module_qualified_type(p, type_info)) return left;

    Ast* ast = ast_new(AST_AS_CAST, line);
    ast->u.type_check.expr = left;
    ast->u.type_check.type = type_info;
    return ast;
}

// 解析 await 表达式: await expr
Ast* parse_await(Parser* p) {
    int line = p->lex.current.line;
    lexer_next(&p->lex); // 消费 "await"

    // 解析被等待的表达式
    Ast* expr = parse_precedence(p, PREC_UNARY);

    // 创建 await AST 节点
    Ast* ast = ast_new(AST_AWAIT, line);
    ast->u.await.expr = expr;
    return ast;
}

// 解析匿名函数表达式: func() { ... }
static Ast* parse_anon_func(Parser* p) {
    return parse_anonymous_func(p);
}
