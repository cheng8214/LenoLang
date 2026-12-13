#include "include/lenolang.h"
#include "include/leno_lexer.h"
#include "include/leno_hash.h"
#include <ctype.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <errno.h>      // 浮点字面量范围检查（strtod 的 ERANGE）
#include <math.h>       // isinf / isnan

// ============================================================================
// Unicode 支持函数
// ============================================================================

// 检查字符是否是 UTF-8 多字节序列的开始（中文等）
static int is_utf8_start(char c) {
    unsigned char uc = (unsigned char)c;
    // 110xxxxx - 2字节序列开始（大部分常用中文）
    // 1110xxxx - 3字节序列开始
    // 11110xxx - 4字节序列开始
    return (uc >= 0xC0 && uc <= 0xFD);
}

// 检查字符是否是 UTF-8 的后续字节
static int is_utf8_continuation(char c) {
    unsigned char uc = (unsigned char)c;
    // 10xxxxxx - 后续字节
    return (uc >= 0x80 && uc <= 0xBF);
}

// 检查字符是否可以作为标识符的开始（字母或中文）
static int is_ident_start(char c) {
    return isalpha(c) || c == '_' || is_utf8_start(c);
}

// 检查字符是否可以作为标识符的后续字符（字母、数字、中文）
static int is_ident_char(char c) {
    return isalnum(c) || c == '_' || is_utf8_start(c) || is_utf8_continuation(c);
}

// ============================================================================
// 关键字哈希表 - O(1) 查找
// ============================================================================

#define KEYWORD_TABLE_SIZE 64  // 2的幂，便于位运算
#define KEYWORD_TABLE_MASK (KEYWORD_TABLE_SIZE - 1)

typedef struct KeywordEntry {
    const char* keyword;
    LenoTokenType type;
    struct KeywordEntry* next;
} KeywordEntry;

static KeywordEntry* keyword_table[KEYWORD_TABLE_SIZE];
static int keyword_table_initialized = 0;

// 初始化关键字哈希表
static void init_keyword_table(void) {
    if (keyword_table_initialized) return;
    
    // 清空哈希表
    for (int i = 0; i < KEYWORD_TABLE_SIZE; i++) {
        keyword_table[i] = NULL;
    }
    
    // 关键字列表
    struct { const char* kw; LenoTokenType type; } keywords[] = {
        {"if", TOK_IF},
        {"defer", TOK_DEFER},
        {"else", TOK_ELSE},
        {"eif", TOK_EIF},
        {"then", TOK_THEN},
        {"while", TOK_WHILE},
        {"for", TOK_FOR},
        {"to", TOK_TO},
        {"break", TOK_BREAK},
        {"continue", TOK_CONTINUE},
        {"switch", TOK_SWITCH},
        {"case", TOK_CASE},
        {"default", TOK_DEFAULT},
        {"var", TOK_VAR},
        {"const", TOK_CONST},
        {"return", TOK_RETURN},
        {"func", TOK_FUNC},
        {"true", TOK_TRUE},
        {"false", TOK_FALSE},
        {"null", TOK_NULL},
        {"import", TOK_IMPORT},
        {"export", TOK_EXPORT},
        // pri：struct 成员的**真私有**（opt-in）—— 默认全公有 ✓
        //   为什么不复用 `_` 前缀：`_` 是书写者的命名习惯（本仓大量在用 ✓），
        //   它没有任何语义；真正要机器拦住的必须显式写 pri ✓
        //   为什么不学 packed/align 做成"上下文关键字"：pri 在本仓 .leno 里
        //   一次都没被当标识符用过 ⇒ 注册成真关键词反而更安全（误用会得到明确报错 ✓）
        {"pri", TOK_PRI},
        {"as", TOK_AS},
        {"use", TOK_USE},
        {"and", TOK_AND},
        {"or", TOK_OR},
        {"not", TOK_NOT},
        {"is", TOK_IS},
        {"in", TOK_IN},
        {"try", TOK_TRY},
        {"catch", TOK_CATCH},
        {"throw", TOK_THROW},
        {"finally", TOK_FINALLY},
        {"struct", TOK_STRUCT},
        {"enum", TOK_ENUM},
        {"face", TOK_FACE},
        {"alias", TOK_ALIAS},
        {"impl", TOK_IMPL},
        {"mut", TOK_MUT},
    {"extend", TOK_EXTEND},
        {"new", TOK_NEW},
        {"int", TOK_INT_TYPE},
        {"float", TOK_FLOAT_TYPE},
        {"string", TOK_STRING_TYPE},
        {"bool", TOK_BOOL_TYPE},
        {"Array", TOK_ARRAY_TYPE},
        {"Dict", TOK_DICT_TYPE},
        {"any", TOK_ANY_TYPE},
        // {"Bint", TOK_BINT},  // 已移除：对外统一用 int
        {"File", TOK_FILE_TYPE},

        {"Socket", TOK_SOCKET_TYPE},
        {"Channel", TOK_CHANNEL_TYPE},
        {"Atomic", TOK_ATOMIC_TYPE},
        {"Thread", TOK_THREAD_TYPE},
        {"Future", TOK_FUTURE_TYPE},
        {"Ptr", TOK_PTR_TYPE},
        {"async", TOK_ASYNC},
        {"await", TOK_AWAIT},
        // C 布局类型关键字
        {"i8", TOK_I8},
        {"u8", TOK_U8},
        {"i16", TOK_I16},
        {"u16", TOK_U16},
        {"i32", TOK_I32},
        {"u32", TOK_U32},
        {"i64", TOK_I64},
        {"u64", TOK_U64},
        {"f32", TOK_F32},
        {"f64", TOK_F64},
        {"c_int", TOK_C_INT},
        {"c_uint", TOK_C_UINT},
        {"c_long", TOK_C_LONG},
        {"c_ulong", TOK_C_ULONG},
        {"c_longlong", TOK_C_LONGLONG},
        {"c_ulonglong", TOK_C_ULONGLONG},
        {"c_size", TOK_C_SIZE},
        {"c_ssize", TOK_C_SSIZE},
        {"cstruct", TOK_CSTRUCT},
        {"union", TOK_UNION},   // C 布局联合体（字段共享同一块内存）
        {"clib", TOK_CLIB},
        {"cfunc", TOK_CFUNC},
        {"str8", TOK_STR8},
        {"str16", TOK_STR16},
        // 注意：packed 和 align 不注册为关键字——它们是"上下文关键字"，
        // 仅在 cstruct 定义前缀位置才具有特殊含义。
        // parser 通过 is_cstruct_layout_attr() 进行文本匹配识别。
        // 这样可以保证 align/packed 在字典键、变量名等位置仍作为普通标识符使用。
    };
    
    int keyword_count = sizeof(keywords) / sizeof(keywords[0]);
    
    // 插入到哈希表
    for (int i = 0; i < keyword_count; i++) {
        uint32_t hash = leno_fnv1a_len(keywords[i].kw, (int)strlen(keywords[i].kw));
        int index = hash & KEYWORD_TABLE_MASK;
        
        KeywordEntry* entry = (KeywordEntry*)malloc(sizeof(KeywordEntry));
        entry->keyword = keywords[i].kw;
        entry->type = keywords[i].type;
        entry->next = keyword_table[index];
        keyword_table[index] = entry;
    }
    
    keyword_table_initialized = 1;
}

// 在 check_keyword 之前自动初始化
static LenoTokenType lookup_keyword(const char* text, int len) {
    if (!keyword_table_initialized) {
        init_keyword_table();
    }
    
    uint32_t hash = leno_fnv1a_len(text, len);
    int index = hash & KEYWORD_TABLE_MASK;
    
    KeywordEntry* entry = keyword_table[index];
    while (entry) {
        if (strncmp(entry->keyword, text, len) == 0 && entry->keyword[len] == '\0') {
            return entry->type;
        }
        entry = entry->next;
    }
    return TOK_IDENT;
}

static char peek(Lexer* lex) {
    return lex->src[lex->pos];
}

static char peek_next(Lexer* lex) {
    return lex->src[lex->pos + 1];
}

static char advance(Lexer* lex) {
    char c = lex->src[lex->pos];
    if (c != '\0') {
        lex->pos++;
        if (c == '\n') {
            lex->line++;
            lex->line_start = lex->pos;
        }
    }
    return c;
}

static Token make_token(Lexer* lex, LenoTokenType type) {
    Token tok;
    tok.type = type;
    tok.text = NULL;
    tok.len = 0;
    tok.line = lex->line;
    // 用 current_column（由 lexer_next 在 skip_whitespace 后设置），
    // 这是 token 开始位置的列号，而非 token 结束后的列号
    tok.column = error_get_column();
    tok.num_val = 0;
    tok.is_bigint = 0;
    tok.bigint_str = NULL;
    tok.is_float = 0;
    tok.is_color = 0;      // 只有 read_color 会置 1（见 Token.is_color 的注释）
    return tok;
}

static void skip_whitespace(Lexer* lex) {
    while (1) {
        char c = peek(lex);
        switch (c) {
            case ' ':
            case '\r':
            case '\t':
            case '\n':
                advance(lex);
                break;
            case '/':
                if (peek_next(lex) == '/') {
                    while (peek(lex) != '\n' && peek(lex) != '\0') {
                        advance(lex);
                    }
                } else if (peek_next(lex) == '*') {
                    advance(lex);
                    advance(lex);
                    // ★ 2026-11-02（B5）：**嵌套块注释**（深度计数）。
                    //   此前在第一个 `*/` 就结束 ⇒ 注释掉"含块注释的代码段"时，后半段会被
                    //   当成代码继续词法分析：轻则报「期望表达式」（指不到真因），
                    //   重则编译通过但语义变了（"注释吞代码"）。Rust / Swift / D 都支持嵌套。
                    //   未闭合时到 EOF 为止（与既有的"不报错"行为一致 —— 保持原状，别引入新错）。
                    int depth = 1;
                    while (depth > 0 && peek(lex) != '\0') {
                        if (peek(lex) == '/' && peek_next(lex) == '*') {
                            advance(lex);
                            advance(lex);
                            depth++;
                        } else if (peek(lex) == '*' && peek_next(lex) == '/') {
                            advance(lex);
                            advance(lex);
                            depth--;
                        } else {
                            advance(lex);
                        }
                    }
                } else {
                    return;
                }
                break;
            default:
                return;
        }
    }
}

static LenoTokenType check_keyword(const char* text, int len) {
    // 使用哈希表 O(1) 查找
    return lookup_keyword(text, len);
}

static Token read_string(Lexer* lex, char quote) {
    Token tok = make_token(lex, TOK_STRING);
    const char* start = lex->src + lex->pos;
    advance(lex);

    while (peek(lex) != '\0') {
        if (peek(lex) == '\\') {
            advance(lex);
            if (peek(lex) != '\0') {
                advance(lex);
            }
        } else if (peek(lex) == quote) {
            break;
        } else {
            advance(lex);
        }
    }

    if (peek(lex) == quote) {
        tok.text = start + 1;
        tok.len = (lex->src + lex->pos) - tok.text;
        advance(lex);
    } else {
        error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1, "未终止的字符串");
    }

    return tok;
}

// 读取原始字符串字面量（不处理转义字符，但支持 "" 表示 "）
static Token read_raw_string(Lexer* lex) {
    Token tok = make_token(lex, TOK_RAW_STRING);
    advance(lex); // 跳过 @
    
    if (peek(lex) != '"') {
        error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1, "原始字符串需要使用 @\"...\"");
        return tok;
    }
    advance(lex); // 跳过 "
    
    const char* start = lex->src + lex->pos;
    int raw_len = 0;
    
    while (peek(lex) != '\0') {
        if (peek(lex) == '"') {
            // 检查是否是 ""（两个连续的引号）
            if (peek_next(lex) == '"') {
                // 这是转义的引号，跳过第一个，保留第二个
                advance(lex); // 跳过第一个 "
                advance(lex); // 跳过第二个 "
                raw_len += 2; // 计两个字符（解析器会处理 "" -> " 的转换）
            } else {
                // 字符串结束
                break;
            }
        } else {
            advance(lex);
            raw_len++;
        }
    }
    
    if (peek(lex) == '"') {
        tok.text = start;
        tok.len = raw_len;
        advance(lex); // 跳过结尾的 "
    } else {
        error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1, "未终止的原始字符串");
    }
    
    return tok;
}

// 读取**原始**插值字符串片段（`$@"..."`）
//   规则与 `@"..."` 一致：`\` 不转义、`""` 表示一个字面引号；
//   另外 `{` 开启插值（与普通 `$"..."` 相同），`{{` 表示一个字面 `{`（2026-12-13）。
//   为什么需要 `{{`：原始字符串里 `\` 不转义 ⇒ 写内联 CSS/JS 时没有任何办法输出字面左花括号，
//   只能退回 `@"..."` + 变量拼接，那正是 `$@"..."` 想避免的手工拼接 ✗
//   `}` 不需要成对：`}` 只在插值表达式里才有闭合含义，片段里出现多少个都是字面量。
static Token read_interp_raw_part(Lexer* lex) {
    Token tok = make_token(lex, TOK_INTERP_RAW_PART);
    const char* start = lex->src + lex->pos;

    while (peek(lex) != '\0') {
        char c = peek(lex);
        if (c == '{') {
            if (peek_next(lex) == '{') {     // {{ ⇒ 一个字面 {，不是插值开始
                advance(lex);
                advance(lex);
                continue;
            }
            break;                           // 单个 { ⇒ 插值开始
        }
        if (c == '"') {
            if (peek_next(lex) == '"') {     // "" ⇒ 一个字面引号，继续读
                advance(lex);
                advance(lex);
                continue;
            }
            break;                           // 单个 " ⇒ 整个字符串结束
        }
        advance(lex);
    }

    tok.text = start;
    tok.len = (int)((lex->src + lex->pos) - start);
    return tok;
}

// 读取插值字符串片段（到 { 或 " 为止；`{{` 是字面 `{`）
static Token read_interp_part(Lexer* lex) {
    Token tok = make_token(lex, TOK_INTERP_PART);
    const char* start = lex->src + lex->pos;

    while (peek(lex) != '\0') {
        char c = peek(lex);
        if (c == '\\') {
            advance(lex);
            if (peek(lex) != '\0') advance(lex);
        } else if (c == '{') {
            if (peek_next(lex) == '{') {     // {{ ⇒ 一个字面 {（与 $@"..." 同口径）
                advance(lex);
                advance(lex);
                continue;
            }
            break;                           // 单个 { ⇒ 插值开始
        } else if (c == '"') {
            break;
        } else {
            advance(lex);
        }
    }

    tok.text = start;
    tok.len = (lex->src + lex->pos) - start;
    return tok;
}

// 读取颜色字面量：#RGB / #RRGGBB / #RRGGBBAA
// 语义：
//   #RGB      → 0xFFRRGGBB（每位重复，如 #F00 → 0xFFFF0000）
//   #RRGGBB   → 0xFFRRGGBB（默认 Alpha=255 不透明）
//   #RRGGBBAA → 0xAARRGGBB（显式 Alpha，写在最后，与 CSS #RGBA 一致）
// 内部存储和运算仍走 int（Alpha 在最高字节），零运行时开销。
static Token read_color(Lexer* lex) {
    Token tok = make_token(lex, TOK_NUM);
    const char* start = lex->src + lex->pos;  // 指向 '#'

    advance(lex);  // 跳过 '#'

    // 读取十六进制数字
    char hex_buf[9];
    int hex_len = 0;
    while (isxdigit(peek(lex)) && hex_len < 8) {
        hex_buf[hex_len++] = advance(lex);
    }
    hex_buf[hex_len] = '\0';

    // 校验长度：仅支持 3、6、8 位
    if (hex_len != 3 && hex_len != 6 && hex_len != 8) {
        error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - hex_len - lex->line_start + 1,
                     "颜色字面量格式错误：# 后需 3(RGB)、6(RRGGBB) 或 8(RRGGBBAA) 位十六进制数字");
        tok.text = start;
        tok.len = (lex->src + lex->pos) - start;
        tok.num_val = 0;
        tok.is_bigint = 0;
        tok.bigint_str = NULL;
        tok.is_float = 0;
        tok.is_color = 0;      // 格式错误：别把半成品当成颜色字面量 ✓
        return tok;
    }

    // 辅助：将单个十六进制字符转为数值
    #define HEX_VAL(c) ((c) >= 'a' ? (c) - 'a' + 10 : (c) >= 'A' ? (c) - 'A' + 10 : (c) - '0')

    unsigned int color;
    if (hex_len == 3) {
        // #RGB → 每位重复为 #RRGGBB，Alpha 默认 0xFF
        unsigned int r = HEX_VAL(hex_buf[0]);
        unsigned int g = HEX_VAL(hex_buf[1]);
        unsigned int b = HEX_VAL(hex_buf[2]);
        color = 0xFF000000U
              | (r << 20) | (r << 16)
              | (g << 12) | (g << 8)
              | (b << 4)  | b;
    } else if (hex_len == 6) {
        // #RRGGBB → Alpha 默认 0xFF
        unsigned int r = (HEX_VAL(hex_buf[0]) << 4) | HEX_VAL(hex_buf[1]);
        unsigned int g = (HEX_VAL(hex_buf[2]) << 4) | HEX_VAL(hex_buf[3]);
        unsigned int b = (HEX_VAL(hex_buf[4]) << 4) | HEX_VAL(hex_buf[5]);
        color = 0xFF000000U | (r << 16) | (g << 8) | b;
    } else {
        // #RRGGBBAA → Alpha 在最后，与 CSS #RGBA 一致
        unsigned int r = (HEX_VAL(hex_buf[0]) << 4) | HEX_VAL(hex_buf[1]);
        unsigned int g = (HEX_VAL(hex_buf[2]) << 4) | HEX_VAL(hex_buf[3]);
        unsigned int b = (HEX_VAL(hex_buf[4]) << 4) | HEX_VAL(hex_buf[5]);
        unsigned int a = (HEX_VAL(hex_buf[6]) << 4) | HEX_VAL(hex_buf[7]);
        color = (a << 24) | (r << 16) | (g << 8) | b;
    }

    tok.text = start;
    tok.len = (lex->src + lex->pos) - start;
    tok.num_val = (double)color;
    tok.is_bigint = 0;
    tok.bigint_str = NULL;
    tok.is_float = 0;
    tok.is_color = 1;      // 留身份：`@optkeys(...:color)` 靠它判"这是颜色还是裸 int" ✓

    return tok;
}

// ============================================================================
// 大整数 token 的字符串登记池
// ----------------------------------------------------------------------------
// 为什么需要：`bigint_str` 是**每个 token 单独 malloc** 的，而 Token 会随
//   `Lexer saved = p->lex` 整体复制成回退快照，也可能在回退时被直接丢弃
//   ⇒ **没有一个安全的“消费点”能就地 free**（在 lexer_next 顶部释放旧 current，
//     会让某个快照持有的指针悬空 → UAF）。
// 折中：分配时登记到池里，Parser 结束（lexer_free）时统一释放。
// 池用**稳定指针**（lexer_init 里分配，所有快照共享）——不能是值语义数组：
//   旧快照回滚后若拿着过期的容量/指针，下次登记会写坏内存。
static void bigint_pool_register(Lexer* lex, char* s) {
    if (!lex->bigint_pool || !s) return;
    LenoBigintPool* p = lex->bigint_pool;
    if (p->count >= p->capacity) {
        int nc = p->capacity ? p->capacity * 2 : 8;
        char** ni = (char**)realloc(p->items, sizeof(char*) * (size_t)nc);
        if (!ni) return;   // 登记失败 ⇒ 退回旧行为（可控泄漏，不影响词法正确性）
        p->items = ni;
        p->capacity = nc;
    }
    p->items[p->count++] = s;
}

void lexer_free(Lexer* lex) {
    if (!lex || !lex->bigint_pool) return;
    LenoBigintPool* p = lex->bigint_pool;
    for (int i = 0; i < p->count; i++) free(p->items[i]);
    free(p->items);
    free(p);
    lex->bigint_pool = NULL;
}

static Token read_number(Lexer* lex) {
    Token tok = make_token(lex, TOK_NUM);
    const char* start = lex->src + lex->pos;

    // 检查进制前缀：0x/0X 十六进制、0b/0B 二进制
    // 注：0b 此前完全没有支持，`0b1010` 会被切成 `0` + 标识符 `b1010`——
    //   在语句里报语法错误（响亮），但在 enum 成员值里被当成字面量 0（静默错值：
    //   同模块内 `= 0b1010` 得 0，而跨模块 use 导入时扫描器算出的却是 10）。
    int is_hex = 0;
    int is_bin = 0;
    int bin_digits = 0;
    if (peek(lex) == '0' && (peek_next(lex) == 'x' || peek_next(lex) == 'X')) {
        is_hex = 1;
        advance(lex); // 跳过 '0'
        advance(lex); // 跳过 'x' 或 'X'
        // 读取十六进制数字（B3：允许 `_` 作分隔符，但只在**两个十六进制数字之间**）
        int hex_digits = 0;
        while (1) {
            if (isxdigit(peek(lex))) { advance(lex); hex_digits++; }
            else if (peek(lex) == '_' && hex_digits > 0 && isxdigit(peek_next(lex))) advance(lex);
            else break;
        }
        // F4: 0x 后无数字此前静默按 0 解析（strtoull 停在前缀上）——与 0b 同样响亮报错
        if (hex_digits == 0) {
            error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1,
                         "十六进制字面量需要 0x 后跟至少一位十六进制数字");
            // 顺带把 `0x_1` 里剩下的 `_1` 吞掉：否则它会变成标识符，
            // 再触发一条「同一行出现标识符」的级联错（fuzz 实测）
            while (peek(lex) == '_' || is_ident_char(peek(lex))) advance(lex);
        }
    } else if (peek(lex) == '0' && (peek_next(lex) == 'b' || peek_next(lex) == 'B')) {
        is_bin = 1;
        advance(lex); // 跳过 '0'
        advance(lex); // 跳过 'b' 或 'B'
        while (1) {
            if (peek(lex) == '0' || peek(lex) == '1') { advance(lex); bin_digits++; }
            else if (peek(lex) == '_' && bin_digits > 0 &&
                     (peek_next(lex) == '0' || peek_next(lex) == '1')) advance(lex);
            else break;
        }
        if (bin_digits == 0) {
            error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1,
                         "二进制字面量需要 0b 后跟至少一位 0/1");
            while (peek(lex) == '_' || is_ident_char(peek(lex))) advance(lex);   // 同上，吃掉 `0b_1` 的尾巴
        }
    } else {
        // 普通十进制数字（B3：`_` 必须在两个数字之间；`1_` / `_1` 不吞 ⇒ 后者仍是标识符）
        while (1) {
            if (isdigit(peek(lex))) advance(lex);
            else if (peek(lex) == '_' && isdigit(peek_next(lex))) advance(lex);
            else break;
        }
    }

    int is_float = 0;
    if (!is_hex && !is_bin && peek(lex) == '.' && isdigit(peek_next(lex))) {
        is_float = 1;
        advance(lex);
        int frac_digits = 0;
        while (1) {
            if (isdigit(peek(lex))) { advance(lex); frac_digits++; }
            else if (peek(lex) == '_' && frac_digits > 0 && isdigit(peek_next(lex))) advance(lex);
            else break;
        }
    }

    // ★ 2026-11-07：`1.`（小数点后没数字）此前被切成数字 `1` + `.`，解析成"在 int 上调方法"⇒
    //   报「变量 'x' 在初始化前使用」+「类型 'int' 没有方法 'print'」两条**完全指不到真因** ✗。
    //   只在 `.` 后面**不是标识符**时拦（`1._str()` 这类"数字字面量上调方法"必须放行 ✓）；
    //   吞掉 '.' 并标记为 float ⇒ strtod("1.") = 1.0，token 流回到正轨（只留这一条错误 ✓）。
    if (!is_hex && !is_bin && peek(lex) == '.' && !isdigit(peek_next(lex))) {
        char next_ch = peek_next(lex);
        if (next_ch == '.') {
            // ★ 2026-12-02（parser 造错）：`1..5` / `1...5`（Swift/Kotlin/Rust 的区间习惯）。
            //   此前落到下面的「小数点后面必须跟数字（`1.` 不是合法数字）—— 写 `1.0`」，
            //   完全指不到真因（用户写的是区间，不是小数）。这里点名区间写法，并把
            //   `..` / `...` 连同后面的数字一起吃掉 ⇒ 只留这一条错、不再级联。
            error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1,
                "数字后面不能紧跟 '..' —— Leno 的区间用 ':'（如 `case 1:5`、`arr[1:5]`），"
                "没有 `1..5` / `1...5` 这种写法");
            advance(lex);                        // 第一个 '.'
            while (peek(lex) == '.') advance(lex);   // 把 `..` / `...` 全吃掉
            while (isdigit(peek(lex))) advance(lex); // 区间终点也吃掉（错误恢复，避免级联）
        } else if (!is_ident_char(next_ch)) {
            error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1,
                             "小数点后面必须跟数字（`1.` 不是合法数字）—— 写 `1.0`");
            is_float = 1;
            advance(lex);   // 吃掉 '.'，避免后面再刷"int 没有方法"的级联错
        }
    }

    // ★ 科学计数法（2026-10-12 支持）：1e10 / 1.0e10 / 1.5e-3 / 2E+8
    //   **为什么补**：enum 成员值那条路**本来就吃**（const 文本求值器交给 strtod ⇒
    //   `enum E { X = 1e10 }` 算得 10000000000 ✓），可普通表达式走词法却把 `1e10` 切成
    //   `1` + 标识符 `e10` ⇒ 同一个字面量**两条路两种结果**（保真度漏洞，
    //   出处 LenoDocsSrc/site/语言摩擦与隐式契约清单.html 的 M7 ✓）。
    //   ⚠ 三条护栏（都不许省）：
    //     ① **只在十进制**下生效 —— `0x1E10` 的 `E` 是十六进制数字，必须仍是整数 7696 ✓
    //     ② `e/E` 之后**必须真跟数字**（可带一个 +/-）—— 否则这一段不吃：
    //        `1efoo` / `1e` / `1e+` 保持原样 ⇒ 照旧报语法错（不会把标识符悄悄吞掉 ✗）
    //     ③ 只吃**一次**指数 ⇒ `1e1e1` = `1e1` + 标识符 `e1` ⇒ 报错 ✓（不会越界读）
    if (!is_hex && !is_bin && (peek(lex) == 'e' || peek(lex) == 'E')) {
        const char* after = lex->src + lex->pos + 1;   // peek 非 '\0' ⇒ 这一步在缓冲区内 ✓
        if (*after == '+' || *after == '-') after++;   // 最多再看一格；尽头是 '\0' ⇒ 安全 ✓
        if (isdigit((unsigned char)*after)) {
            is_float = 1;
            advance(lex);                              // e / E
            if (peek(lex) == '+' || peek(lex) == '-') advance(lex);
            int exp_digits = 0;
            while (1) {
                if (isdigit(peek(lex))) { advance(lex); exp_digits++; }
                else if (peek(lex) == '_' && exp_digits > 0 && isdigit(peek_next(lex))) advance(lex);
                else break;
            }
        }
    }

    tok.text = start;
    tok.len = (lex->src + lex->pos) - start;

    // ★ 2026-11-03：下划线出现在**不合法的位置**（`1_` / `1__2` / `0xFF_`）时给定向报错。
    //   不特判的话会落到 parser 的「声明语句后期望换行或 ';'，但同一行出现标识符」——
    //   完全指不到"数字分隔符用法错了"这个真因（fuzz 实测）。
    //   `0x_1` / `0b_1` 已由上面的「至少一位数字」分支报过，这里跳过避免重复。
    if (peek(lex) == '_') {
        int head_len = (int)((lex->src + lex->pos) - start);
        int only_prefix = (head_len == 2 && start[0] == '0' &&
                           (start[1] == 'x' || start[1] == 'X' ||
                            start[1] == 'b' || start[1] == 'B'));
        if (!only_prefix) {
            error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1,
                "数字分隔符 `_` 只能夹在两个数字之间（如 1_000 / 0xFF_FF / 1_000.5）—— "
                "`1_`、`1__0`、`0xFF_` 都不合法");
            // 吞掉这个 `_` 和后面连续的标识符字符：让 token 流回到正轨，
            // 不再连带刷一串「同一行出现标识符」的级联错
            while (peek(lex) == '_' || is_ident_char(peek(lex))) advance(lex);
        }
    }

    // ★ 2026-11-02（B3）：数字分隔符 `_` 只是**给人看的**，真正做数值转换前必须去掉 ——
    //   strtod / strtoull 会在 `_` 处停下，直接拿带下划线的文本会**静默截断**
    //   （`1_000` 变成 1）。token 的 text/len 保持原文（诊断/高亮要看原样 ✓）。
    char num_buf[256];
    const char* numtext = start;
    int nlen = tok.len;
    {
        int has_sep = 0;
        for (int i = 0; i < tok.len; i++) {
            if (start[i] == '_') { has_sep = 1; break; }
        }
        if (has_sep) {
            int ci = 0;
            for (int i = 0; i < tok.len && ci < (int)sizeof(num_buf) - 1; i++) {
                if (start[i] != '_') num_buf[ci++] = start[i];
            }
            num_buf[ci] = '\0';
            numtext = num_buf;
            nlen = ci;
        }
    }

    if (is_float) {
        // ★ 2026-11-22：**浮点字面量超出 double 范围**（`1.0e400`）此前 strtod 静默给 inf，
        //   而运行期 `1.0/0.0` 却报「除零错误」⇒ 同一个"非有限值"两套口径（一处静默一处报错 ✗）。
        //   字面量是**写死的**：超范围几乎必然是笔误（多打一位 / 单位写错），编译期报错最省事；
        //   运行期的算术溢出（`1e308 * 10`）仍走 IEEE —— 那是数据驱动，拦了会误伤 ✓
        errno = 0;
        tok.num_val = strtod(numtext, NULL);
        // ⚠ ERANGE **不等于**溢出：glibc 对"下溢到次正规数"也置 ERANGE（POSIX 允许）。
        //   实测 `4.9406564584124654e-324`（double 最小次正规数）在 Linux 上被误判成超范围，
        //   而它是**可精确表示**的字面量（LenoXLSX 用它解 IEEE754 次正规数）⇒ 只看 ERANGE
        //   会让跨平台模块在 Linux 编译不过。真正要拦的是 inf/nan 溢出，以及下溢成 0 的笔误。
        int underflow_to_zero = (errno == ERANGE && tok.num_val == 0.0);
        if (isinf(tok.num_val) || isnan(tok.num_val) || underflow_to_zero) {
            // ⚠ 别用 `%.20s`：token 的 text 指向源码、**没有 NUL 结尾**（长度在 tok.len），
            //   直接按字符串打会把后面的源码一起吞进来（实测打出 `1.0e400\n    print(_` ✗）
            // ⚠ numtext 可能直接指向**源码**（没有 NUL 结尾，长度在 tok.len）⇒ 不能用 strlen
            int show_len = (numtext == start) ? tok.len : nlen;
            if (show_len > 24) show_len = 24;
            if (show_len < 0) show_len = 0;
            error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1,
                             "浮点字面量超出范围：`%.*s` —— double 约 4.9e-324 ~ 1.8e308；"
                             "这个字面量要么多写/少写了一位，要么应该拆成「数量 × 量级」两步算",
                             show_len, numtext);
            tok.num_val = 0;
        }
        tok.is_bigint = 0;
        tok.bigint_str = NULL;
        tok.is_float = 1;
    } else if (is_bin) {
        // 二进制：手动累加。不能用 strtoull(..., 2) —— 它不吃 "0b" 前缀，
        // 会停在 'b' 上得到 0（这正是以前静默错值的来源）。
        if (bin_digits > 63) {
            // 超 63 位：响亮报错，不再留静默值（跨模块比对需要编译期确定的值）
            error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1,
                         "二进制字面量超过 63 位，超出 int64 可表示范围");
            tok.is_bigint = 0;
            tok.bigint_str = NULL;
            tok.num_val = 0;
            tok.is_float = 0;
        } else {
            unsigned long long bval = 0;
            for (const char* p = numtext + 2; p < numtext + nlen; p++) {
                if (*p == '0' || *p == '1') bval = bval * 2 + (unsigned long long)(*p - '0');
            }
            if (bval > 140737488355327ULL) {
                // ★ 2026-12-05（压测）：阈值必须是 **INT48_MAX(2^47-1)**，不是 2^53。
                //   int 只有 48 位，值一旦超过 INT48_MAX 就必须升 bigint；此前用 2^53
                //   （double 精度）⇒ (2^47, 2^53] 的二进制字面量被存成 double num_val，
                //   转 Value 时按 48 位**静默截断**（与十进制字面量口径不一致 ✗）。
                // 内部按 0x 十六进制文本存：下游（eval_const_expr 等）按 base 0 解析，
                // 认 0x 但不认 0b。
                tok.is_bigint = 1;
                tok.bigint_str = (char*)malloc(32);
                if (tok.bigint_str) {
                    snprintf(tok.bigint_str, 32, "0x%llX", bval);
                    tok.num_val = 0;
                } else {
                    tok.is_bigint = 0;   // 内存不足：退化为 double，但不至于静默变 0
                    tok.num_val = (double)bval;
                }
                tok.is_float = 0;
            } else {
                tok.is_bigint = 0;
                tok.bigint_str = NULL;
                tok.num_val = (double)bval;
                tok.is_float = 0;
            }
        }
    } else if (is_hex) {
        // 解析十六进制数字
        // 检查是否需要 BigInt（长度超过16位，或值超过 INT48_MAX 无法表示为 48 位 int）
        if (nlen > 18) {  // 0x + 16位 = 18字符，超过需要 BigInt
            tok.is_bigint = 1;
            tok.bigint_str = (char*)malloc(nlen + 1);
            if (tok.bigint_str) {
                memcpy(tok.bigint_str, numtext, nlen);
                tok.bigint_str[nlen] = '\0';
                bigint_pool_register(lex, tok.bigint_str);
            }
            tok.num_val = 0;
            tok.is_float = 0;
        } else {
            // 使用 strtoull 解析十六进制（无符号）
            unsigned long long val = strtoull(numtext, NULL, 16);
            // ★ 2026-12-05（压测）：阈值必须是 INT48_MAX(2^47-1)，不是 2^53。
            //   int 只有 48 位 ⇒ (2^47, 2^53] 的十六进制值此前被当 double 存、转 Value 时
            //   按 48 位**静默截断**（`0x800000000000` 得 -2^47、`0x1000000000000` 得 0），
            //   而同值十进制会正确升 bigint ⇒ 进制不同结果不同。统一用 INT48_MAX。
            if (val > 140737488355327ULL) {
                tok.is_bigint = 1;
                tok.bigint_str = (char*)malloc(nlen + 1);
                if (tok.bigint_str) {
                    memcpy(tok.bigint_str, numtext, nlen);
                    tok.bigint_str[nlen] = '\0';
                    bigint_pool_register(lex, tok.bigint_str);
                }
                tok.num_val = 0;
                tok.is_float = 0;
            } else {
                tok.is_bigint = 0;
                tok.bigint_str = NULL;
                tok.num_val = (double)val;
                tok.is_float = 0;
            }
        }
    } else {
        double val = strtod(numtext, NULL);
        // int48 范围内的整数用 double 精确存储（double 可精确表示到 2^53）；
        // 仅当超出 int48（INT48_MAX=2^47-1=140737488355327）才升级为 bigint。
        // 此前用 int32(2^31) 阈值过于激进，导致 2147483648 等 int48 值被误判为 bigint，
        // num_val 被置 0，引发 codegen 误报"空循环"警告等问题。
        // ⚠ 长度判据用 nlen（去掉下划线后的长度）：`1_000` 是 5 个字符但只有 4 位数字。
        if (nlen > 15 || val > 140737488355327.0 || val < -140737488355328.0) {
            tok.is_bigint = 1;
            tok.bigint_str = (char*)malloc(nlen + 1);
            if (tok.bigint_str) {
                memcpy(tok.bigint_str, numtext, nlen);
                tok.bigint_str[nlen] = '\0';
                bigint_pool_register(lex, tok.bigint_str);
            }
            tok.num_val = 0;
            tok.is_float = 0;
        } else {
            tok.is_bigint = 0;
            tok.bigint_str = NULL;
            tok.num_val = val;
            tok.is_float = 0;
        }
    }

    return tok;
}

// 前导小数点浮点（B2，2026-11-02）：`.5` / `.25` / `.5e3`（也允许 `_` 分隔，如 `.5_0`）
//   token 文本保留原文（`.5`），转数值时补一个前导 '0' 并剥掉下划线 ⇒ strtod 不会在 `_` 处停。
static Token read_leading_dot_number(Lexer* lex) {
    Token tok = make_token(lex, TOK_NUM);
    const char* start = lex->src + lex->pos;

    advance(lex);                                   // '.'
    int digits = 0;
    while (1) {
        if (isdigit(peek(lex))) { advance(lex); digits++; }
        else if (peek(lex) == '_' && digits > 0 && isdigit(peek_next(lex))) advance(lex);
        else break;
    }

    // 指数部分（三条护栏与 read_number 完全一致：只在十进制、e 后必须跟数字、只吃一次）
    if (peek(lex) == 'e' || peek(lex) == 'E') {
        const char* after = lex->src + lex->pos + 1;
        if (*after == '+' || *after == '-') after++;
        if (isdigit((unsigned char)*after)) {
            advance(lex);
            if (peek(lex) == '+' || peek(lex) == '-') advance(lex);
            int ed = 0;
            while (1) {
                if (isdigit(peek(lex))) { advance(lex); ed++; }
                else if (peek(lex) == '_' && ed > 0 && isdigit(peek_next(lex))) advance(lex);
                else break;
            }
        }
    }

    tok.text = start;
    tok.len = (lex->src + lex->pos) - start;

    char buf[128];
    int ci = 0;
    buf[ci++] = '0';                                // `.5` ⇒ `0.5`
    for (const char* p = start; p < lex->src + lex->pos && ci < (int)sizeof(buf) - 1; p++) {
        if (*p != '_') buf[ci++] = *p;
    }
    buf[ci] = '\0';

    tok.num_val = strtod(buf, NULL);
    tok.is_float = 1;
    tok.is_bigint = 0;
    tok.bigint_str = NULL;
    return tok;
}

static Token read_identifier(Lexer* lex) {
    const char* start = lex->src + lex->pos;

    while (is_ident_char(peek(lex))) {
        advance(lex);
    }

    int len = (lex->src + lex->pos) - start;
    Token tok = make_token(lex, check_keyword(start, len));
    tok.text = start;
    tok.len = len;
    return tok;
}

void lexer_init(Lexer* lex, const char* source) {
    lex->src = source;
    lex->pos = 0;
    lex->line = 1;
    lex->line_start = 0;
    lex->in_interp = 0;
    lex->in_expr = 0;
    lex->brace_depth = 0;
    lex->in_interp_raw = 0;
    // 必须在**任何回退快照**之前建好：快照按值复制结构体，若池是“用到才建”，
    // 旧快照回滚后会把 pool 指针恢复成 NULL ⇒ 已登记的字符串失去引用（泄漏）✗
    lex->bigint_pool = (LenoBigintPool*)calloc(1, sizeof(LenoBigintPool));
    if ((unsigned char)source[0] == 0xEF &&
        (unsigned char)source[1] == 0xBB &&
        (unsigned char)source[2] == 0xBF) {
        lex->pos = 3;
        lex->line_start = 3;
    }
    lexer_next(lex);
}

void lexer_next(Lexer* lex) {
    // ★ 2026-10-15：把"即将被替换掉的 current"留一份到 prev（后缀 ++/-- 的跨行判定要用它 ✓）。
    //   放在**最顶部**：本函数后面有 20+ 处提前 return（每个 token 种类一支），
    //   写在顶部 = 所有路径都覆盖（不必逐个分支补 ✗）
    lex->prev = lex->current;

    // 在插值字符串中（不在表达式内）不要跳过空格，空格是字符串的一部分
    if (!(lex->in_interp && !lex->in_expr)) {
        skip_whitespace(lex);
    }
    
    // 更新当前列号（1-based，用于错误报告）
    error_set_column(lex->pos - lex->line_start + 1);

    char c = peek(lex);

    if (c == '\0') {
        lex->current = make_token(lex, TOK_EOF);
        return;
    }

    // 如果在插值字符串中但不在表达式中
    if (lex->in_interp && !lex->in_expr) {
        // 检查是否是字符串结束（原始形式下 `""` 是字面引号，不是结束）
        if (c == '"') {
            if (lex->in_interp_raw && peek_next(lex) == '"') {
                lex->current = read_interp_raw_part(lex);
                return;
            }
            advance(lex);
            lex->in_interp = 0;
            lex->in_interp_raw = 0;
            lex->current = make_token(lex, TOK_INTERP_END);
            return;
        }
        // 检查是否是表达式开始
        if (c == '{') {
            // `{{` 不是插值开始，而是片段里的字面 `{`（2026-12-13）：
            //   交回片段读取函数，让它把这两个花括号一起收进片段（parser 再折叠成一个）。
            if (peek_next(lex) == '{') {
                lex->current = lex->in_interp_raw ? read_interp_raw_part(lex) : read_interp_part(lex);
                return;
            }
            advance(lex);
            lex->in_expr = 1;
            lex->brace_depth = 1;
            lex->current = make_token(lex, TOK_LBRACE);
            return;
        }
        // 读取字符串片段
        lex->current = lex->in_interp_raw ? read_interp_raw_part(lex) : read_interp_part(lex);
        return;
    }

    // 如果在表达式中，追踪大括号嵌套
    if (lex->in_interp && lex->in_expr) {
        if (c == '{') {
            lex->brace_depth++;
        } else if (c == '}') {
            lex->brace_depth--;
            if (lex->brace_depth == 0) {
                advance(lex);
                lex->in_expr = 0;
                lex->current = make_token(lex, TOK_RBRACE);
                return;
            }
        }
        // 继续正常处理
    }

    switch (c) {
        case '(': lex->current = make_token(lex, TOK_LPAREN); advance(lex); break;
        case ')': lex->current = make_token(lex, TOK_RPAREN); advance(lex); break;
        case '{': lex->current = make_token(lex, TOK_LBRACE); advance(lex); break;
        case '}': lex->current = make_token(lex, TOK_RBRACE); advance(lex); break;
        case '[': lex->current = make_token(lex, TOK_LBRACKET); advance(lex); break;
        case ']': lex->current = make_token(lex, TOK_RBRACKET); advance(lex); break;
        case ';': lex->current = make_token(lex, TOK_SEMI); advance(lex); break;
        case ',': lex->current = make_token(lex, TOK_COMMA); advance(lex); break;
        case ':': lex->current = make_token(lex, TOK_COLON); advance(lex); break;
        case '.':
            // ★ 2026-11-02（B2）：前导小数点浮点 `.5` / `-.5`。
            //   判据不能只看"`.` 后面是数字" —— 还要排除 `a.5` / `arr[0].5` / `(x).5`
            //   这类"前面刚结束一个表达式"的位置，那里的 `.` 是成员访问。
            //   前面是标识符 / `)` / `]` / 数字 / 插值片段 ⇒ 一律按 `.` 处理，保持原状。
            if (isdigit(peek_next(lex)) &&
                lex->prev.type != TOK_IDENT &&
                lex->prev.type != TOK_RPAREN &&
                lex->prev.type != TOK_RBRACKET &&
                lex->prev.type != TOK_NUM &&
                lex->prev.type != TOK_INTERP_PART &&
                lex->prev.type != TOK_INTERP_RAW_PART) {
                lex->current = read_leading_dot_number(lex);
            } else {
                lex->current = make_token(lex, TOK_DOT);
                advance(lex);
            }
            break;
        case '+':
            if (peek_next(lex) == '+') {
                lex->current = make_token(lex, TOK_INC);
                advance(lex);
                advance(lex);
            } else if (peek_next(lex) == '=') {
                lex->current = make_token(lex, TOK_PLUSEQ);
                advance(lex);
                advance(lex);
            } else {
                lex->current = make_token(lex, TOK_PLUS);
                advance(lex);
            }
            break;
        case '-':
            if (peek_next(lex) == '-') {
                lex->current = make_token(lex, TOK_DEC);
                advance(lex);
                advance(lex);
            } else if (peek_next(lex) == '=') {
                lex->current = make_token(lex, TOK_MINUSEQ);
                advance(lex);
                advance(lex);
            } else {
                lex->current = make_token(lex, TOK_MINUS);
                advance(lex);
            }
            break;
        case '*':
            if (peek_next(lex) == '=') {
                lex->current = make_token(lex, TOK_STAREQ);
                advance(lex);
                advance(lex);
            } else {
                lex->current = make_token(lex, TOK_STAR);
                advance(lex);
            }
            break;
        case '/':
            if (peek_next(lex) == '=') {
                lex->current = make_token(lex, TOK_SLASHEQ);
                advance(lex);
                advance(lex);
            } else {
                lex->current = make_token(lex, TOK_SLASH);
                advance(lex);
            }
            break;

        case '"': lex->current = read_string(lex, '"'); break;
        case '\'': lex->current = read_string(lex, '\''); break;
        case '$':
            // ★ 2026-11-03：**插值里再套插值**（`$"…{$"…"}…"`）不支持 ——
            //   lexer 的 in_interp / in_expr 是**单值标志、不是栈**，内层一旦置位就会
            //   覆盖外层状态 ⇒ 实测报「意外的字符 '\'」+「未终止的字符串」，指不到真因。
            //   这里给定向提示，并把内层按**普通字符串**扫完（外层插值状态原样保留），
            //   这样只报一条错、不会再连锁。
            if ((peek_next(lex) == '"' ||
                 (peek_next(lex) == '@' && lex->src[lex->pos + 2] == '"')) &&
                lex->in_interp && lex->in_expr) {
                error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1,
                    "插值字符串里不能再套一层插值字符串 —— 内层请用普通字符串，"
                    "或先把值算出来存进变量（`var s = …`），再在插值里直接引用那个变量");
                advance(lex);                       // 跳过 '$'
                if (peek(lex) == '@') advance(lex); // `$@"…"` 的 '@'
                lex->current = read_string(lex, '"');   // 当普通字符串扫完
                break;
            }
            if (peek_next(lex) == '"') {
                advance(lex); // 跳过 $
                advance(lex); // 跳过 "
                lex->in_interp = 1;
                lex->in_expr = 0;
                lex->brace_depth = 0;
                lex->in_interp_raw = 0;
                lex->current = make_token(lex, TOK_INTERP_STRING);
            } else if (peek_next(lex) == '@' && lex->src[lex->pos + 2] == '"') {
                // `$@"..."` —— 插值 + 原始（2026-10-20）
                //   写 HTML 时属性引号不用再逐个别 `\"`；`""` = 一个字面引号；`\` 原样
                advance(lex); // 跳过 $
                advance(lex); // 跳过 @
                advance(lex); // 跳过 "
                lex->in_interp = 1;
                lex->in_expr = 0;
                lex->brace_depth = 0;
                lex->in_interp_raw = 1;
                lex->current = make_token(lex, TOK_INTERP_STRING);
            } else {
                error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1, "意外的字符 '$'，插值字符串需要使用 $\"...\" 或 $\"@...\"");
                advance(lex);
                lex->current = make_token(lex, TOK_ERROR);
            }
            break;
        case '@':
            // 两种用途（2026-10-31 起）：
            //   ① `@"..."`  = 原始字符串（原有语义 ✓）
            //   ② `@名字`   = 注解前缀（新）—— 语义全在 parser/semantic，词法层只出一个 TOK_AT ✓
            if (peek_next(lex) == '"') {
                lex->current = read_raw_string(lex);
            } else {
                lex->current = make_token(lex, TOK_AT);
                advance(lex);
            }
            break;
case '=':
if (peek_next(lex) == '=') {
lex->current = make_token(lex, TOK_EQEQ);
advance(lex);
advance(lex);
} else if (peek_next(lex) == '>') {
lex->current = make_token(lex, TOK_FAT_ARROW);
advance(lex);
advance(lex);
} else {
lex->current = make_token(lex, TOK_EQ);
advance(lex);
}
            break;
        case '!':
            if (peek_next(lex) == '=') {
                lex->current = make_token(lex, TOK_NEQ);
                advance(lex);
                advance(lex);
            } else {
                error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1, "意外的字符 '!'，请使用 'not' 关键字表示逻辑非");
                advance(lex);
                lex->current = make_token(lex, TOK_ERROR);
            }
            break;
        case '<':
            if (peek_next(lex) == '<') {
                advance(lex);
                advance(lex);
                if (peek(lex) == '=') {
                    lex->current = make_token(lex, TOK_SHLEQ);
                    advance(lex);
                } else {
                    lex->current = make_token(lex, TOK_SHL);
                }
            } else if (peek_next(lex) == '=') {
                lex->current = make_token(lex, TOK_LE);
                advance(lex);
                advance(lex);
            } else {
                lex->current = make_token(lex, TOK_LT);
                advance(lex);
            }
            break;
        case '>':
            if (peek_next(lex) == '>') {
                advance(lex);
                advance(lex);
                if (peek(lex) == '>') {
                    // >>> 逻辑右移
                    advance(lex);
                    if (peek(lex) == '=') {
                        lex->current = make_token(lex, TOK_USHREQ);
                        advance(lex);
                    } else {
                        lex->current = make_token(lex, TOK_USHR);
                    }
                } else if (peek(lex) == '=') {
                    lex->current = make_token(lex, TOK_SHREQ);
                    advance(lex);
                } else {
                    lex->current = make_token(lex, TOK_SHR);
                }
            } else if (peek_next(lex) == '=') {
                lex->current = make_token(lex, TOK_GE);
                advance(lex);
                advance(lex);
            } else {
                lex->current = make_token(lex, TOK_GT);
                advance(lex);
            }
            break;
        case '&':
            if (peek_next(lex) == '&') {
                error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1, "意外的字符 '&&'，请使用 'and' 关键字表示逻辑与");
                advance(lex);
                advance(lex);
                lex->current = make_token(lex, TOK_ERROR);
            } else if (peek_next(lex) == '=') {
                lex->current = make_token(lex, TOK_BITANDEQ);
                advance(lex);
                advance(lex);
            } else {
                lex->current = make_token(lex, TOK_BITAND);
                advance(lex);
            }
            break;
        case '|':
            if (peek_next(lex) == '|') {
                error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1, "意外的字符 '||'，请使用 'or' 关键字表示逻辑或");
                advance(lex);
                advance(lex);
                lex->current = make_token(lex, TOK_ERROR);
            } else if (peek_next(lex) == '=') {
                lex->current = make_token(lex, TOK_BITOREQ);
                advance(lex);
                advance(lex);
            } else {
                lex->current = make_token(lex, TOK_BITOR);
                advance(lex);
            }
            break;
        case '^':
            if (peek_next(lex) == '=') {
                lex->current = make_token(lex, TOK_BITXOREQ);
                advance(lex);
                advance(lex);
            } else {
                lex->current = make_token(lex, TOK_BITXOR);
                advance(lex);
            }
            break;
        case '~':
            lex->current = make_token(lex, TOK_BITNOT);
            advance(lex);
            break;
        case '?':
            if (peek_next(lex) == '.') {
                lex->current = make_token(lex, TOK_QUESTION_DOT);
                advance(lex);  // 消费 '?'
                advance(lex);  // 消费 '.'
            } else if (peek_next(lex) == '?') {
                // ★ 2026-11-02（B1）：`??` 与"`??` + `=`"（空值合并赋值）—— 三字符前瞻。
                //   必须在 `??` 分支里判，否则 `a ?? = 3` 会被切成 `??` + `=`（`=` 单独成 token）
                //   ⚠ 注释里不要连写这三个字符：那是 trigraph，翻译阶段就被换成 '#'。
                //   ⇒ parser 报「期望表达式」（这就是本特性修之前的现象）。
                if (lex->src[lex->pos + 2] == '=') {
                    lex->current = make_token(lex, TOK_COALESCE_ASSIGN);
                    advance(lex);  // 消费第一个 '?'
                    advance(lex);  // 消费第二个 '?'
                    advance(lex);  // 消费 '='
                } else {
                    lex->current = make_token(lex, TOK_NULL_COALESCE);
                    advance(lex);  // 消费第一个 '?'
                    advance(lex);  // 消费第二个 '?'
                }
            } else {
                lex->current = make_token(lex, TOK_QUESTION);
                advance(lex);
            }
            break;
        case '#':
            // 颜色字面量：#RGB / #RRGGBB / #RRGGBBAA
            // # 后必须跟十六进制数字，否则报错
            if (isxdigit(peek_next(lex))) {
                lex->current = read_color(lex);
            } else {
                // ★ 2026-11-07：Python/Shell 习惯的 `# 注释` 此前只提"颜色字面量"，
                //   完全没提"注释该写什么" ⇒ 这里把两种可能一次说清。
                error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1,
                                 "意外的字符 '#' —— Leno 的注释写 `//`（单行）或 `/* … */`（块）；"
                                 "`#` 只用于颜色字面量，后面必须紧跟十六进制数字（如 #FF0000）");
                advance(lex);
                lex->current = make_token(lex, TOK_ERROR);
            }
            break;
        case '%':
            if (peek_next(lex) == '=') {
                lex->current = make_token(lex, TOK_MODEQ);
                advance(lex);
                advance(lex);
            } else {
                lex->current = make_token(lex, TOK_MOD);
                advance(lex);
            }
            break;
        default:
            if (isdigit(c)) {
                lex->current = read_number(lex);
            } else if (is_ident_start(c)) {
                lex->current = read_identifier(lex);
                // 检查是否是 "not in" 复合 token
                if (lex->current.type == TOK_NOT) {
                    skip_whitespace(lex);
                    // 向前看是否是 in
                    if (peek(lex) == 'i' && peek_next(lex) == 'n') {
                        // 检查是否是完整的 "in" 单词
                        int saved_pos = lex->pos;
                        advance(lex); // i
                        advance(lex); // n
                        char next_after_in = peek(lex);
                        if (!is_ident_char(next_after_in)) {
                            // 确认是 "not in"
                            lex->current.type = TOK_NOT_IN;
                        } else {
                            // 不是 in，恢复位置
                            lex->pos = saved_pos;
                        }
                    }
                }
            } else {
                if (c >= 32 && c < 127) {
                    error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1,
                                     "意外的字符 '%c'", c);
                } else {
                    error_add_at_fmt(ERR_SYNTAX, lex->line, lex->pos - lex->line_start + 1,
                                     "意外的字符 (0x%02X)", (unsigned char)c);
                }
                advance(lex);
                lex->current = make_token(lex, TOK_ERROR);
            }
            break;
    }
}

int lexer_match(Lexer* lex, LenoTokenType type) {
    if (lex->current.type == type) {
        lexer_next(lex);
        return 1;
    }
    return 0;
}

// ★ M5b（2026-10-11，见 LenoDocsSrc/site/语言摩擦与隐式契约清单.html）：**token → 保留字文本**（反查 ✓）。
//   用途：撞名报错要说清"这是保留字" ✓ —— 例如 `Outer alias = o`（`alias` 是关键字 ✓）
//   旧文案只给"期望变量名" ✗，用户看不出问题出在**词**上（实录：探针 2026-10-11 ✓）。
//   表只有 ~60 项 ⇒ 反着扫一遍足够便宜，而且**只在报错路径**调用 ✓（不进热路径 ✓）。
const char* lexer_keyword_text(LenoTokenType type) {
    init_keyword_table();
    for (int i = 0; i < KEYWORD_TABLE_SIZE; i++) {
        for (KeywordEntry* e = keyword_table[i]; e; e = e->next) {
            if (e->type == type && e->keyword) return e->keyword;
        }
    }
    return NULL;
}
