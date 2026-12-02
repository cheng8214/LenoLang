#include "parser_internal.h"

// ============================================================================
// defer 表达式解析（2026-10-22）
// ----------------------------------------------------------------------------
//   defer ffi.free(p)
//
// 语义：**所在代码块退出时执行**（正常结束 / return / break / continue / throw 都算）。
// 实现：本函数只产出一个 AST_DEFER 中间节点；parse_block_internal 把它**收集**起来，
//   在块末尾按**逆序**降级成 `try { 原块 } finally { 逆序表达式 }` ——
//   finally 的语义已被 try/finally 完整覆盖，所以 semantic / codegen **零改动**。
//
// 为什么是块级而不是 Go 的函数级：块级不会在循环里累积（Go 那种写法在
//   `for ... { defer f() }` 里会把内存拖爆）。FFI 包装函数两种语义结果一致，
//   但循环场景差很多 ⇒ 选块级。
//
// ⚠ 限制：defer 的表达式在**块退出时求值**（不是注册时）。所以
//   `defer ffi.free(p)` 里的 p 如果在中间被重新赋值，释放的是**新值**。
//   要"注册时锁定参数"就显式存一个局部副本。
// ============================================================================

Ast* parse_defer_stmt(Parser* p) {
    int line = p->lex.current.line;
    int col = p->lex.current.column;
    lexer_next(&p->lex);   // 消费 defer

    // 两种形态：
    //   defer ffi.free(p)                 —— 表达式（最常见）
    //   defer { if p != null { free(p) } } —— 块（需要条件/多步清理时）
    // 块形式让 defer 能覆盖 FFI 的"条件释放"（readString 那种 `if wValueName != null`）。
    Ast* expr = NULL;
    if (p->lex.current.type == TOK_LBRACE) {
        expr = parse_block_internal(p);     // 块内部的 defer 会各自再降级 ✓
    } else {
        expr = parse_expression(p);
    }
    if (!expr) {
        error_add_at_fmt(ERR_SYNTAX, line, col,
                         "defer 后面需要一个表达式或代码块（如 defer ffi.free(p) / defer { ... }）");
        return NULL;
    }

    Ast* ast = ast_new(AST_DEFER, line);
    ast->column = col;
    ast->u.defer_.expr = expr;
    ast->u.defer_.line = line;
    return ast;
}

// ============================================================================
// return 语句解析
// ============================================================================

Ast* parse_return_stmt(Parser* p) {
    int line = p->lex.current.line;
    int col = p->lex.current.column;
    lexer_next(&p->lex); // return

    Ast* value = NULL;
    // 如果后面不是分号或右大括号，则解析返回值表达式
    //   ★ 2026-11-15：**换行 = 裸 return** —— 下一行开头的表达式不再被吞成返回值。
    //     此前唯一判据是"不是 ; 或 }"（换行在词法里只是空白）⇒
    //       · `return` 换行 + `h()` ⇒ 静默变成 `return h()`（后面的代码全成不可达，无提示）
    //       · `return` 换行 + `x = 3` ⇒ 静默变成 `return (x = 3)`（还带了赋值副作用）
    //       · `return` 换行 + `defer …` ⇒ 报「期望表达式」，落点/文案都指不到真因 ✗
    //     返回到本行的表达式照常支持（`return a +` 换行继续），所以多行表达式不受影响。
    if (p->lex.current.type != TOK_SEMI && p->lex.current.type != TOK_RBRACE &&
        p->lex.current.line == line) {
        value = parse_expression(p);
    }

    // 检测多值返回: return expr1, expr2, ...
    if (value && p->lex.current.type == TOK_COMMA) {
        int count = 1;
        int capacity = 4;
        Ast** exprs = (Ast**)malloc(sizeof(Ast*) * capacity);
        exprs[0] = value;

        while (match(p, TOK_COMMA)) {
            Ast* next_expr = parse_expression(p);
            if (count >= capacity) {
                capacity *= 2;
                exprs = (Ast**)realloc(exprs, sizeof(Ast*) * capacity);
            }
            exprs[count++] = next_expr;
        }

        Ast* ast = ast_new(AST_RETURN_MULTI, line);
        ast->column = col;
        ast->u.ret_multi.exprs = exprs;
        ast->u.ret_multi.count = count;
        return ast;
    }

    Ast* ast = ast_new(AST_RETURN, line);
    ast->column = col;
    ast->u.ret = value;
    return ast;
}

// ============================================================================
// break 语句解析
// ============================================================================

Ast* parse_break_stmt(Parser* p) {
    int line = p->lex.current.line;
    lexer_next(&p->lex); // break
    return ast_new(AST_BREAK, line);
}

// ============================================================================
// continue 语句解析
// ============================================================================

Ast* parse_continue_stmt(Parser* p) {
    int line = p->lex.current.line;
    lexer_next(&p->lex); // continue
    return ast_new(AST_CONTINUE, line);
}

// ============================================================================
// throw 语句解析
// ============================================================================

Ast* parse_throw_stmt(Parser* p) {
    int line = p->lex.current.line;
    int col = p->lex.current.column;
    lexer_next(&p->lex); // throw
    
    Ast* expr = NULL;
    // ★ 2026-11-08：`throw` 后面**必须**有表达式。
    //   此前只有「分号 / 右大括号」才算缺省 ⇒ `throw` 单独一行会被**静默**解析成
    //   `throw null`（运行期只打出 "[错误] 文件:行: null"，看不出是谁抛的 ✗）；
    //   若下一行是普通语句，还会被**吞进抛出表达式**（`throw` 换行 `print("x")`
    //   ⇒ `throw print("x")` ✗）。这里按行号判定"本行没有表达式"，定向报错。
    if (p->lex.current.type == TOK_SEMI || p->lex.current.type == TOK_RBRACE ||
        p->lex.current.type == TOK_EOF || p->lex.current.line > line) {
        error_add_at_fmt(ERR_SYNTAX, line, col,
            "throw 后面必须跟要抛出的表达式 —— 如 `throw \"错误信息\"` 或 `throw 异常对象`");
        Ast* ast = ast_new(AST_THROW, line);
        ast->u.throw_.expr = NULL;
        return ast;
    }
    expr = parse_expression(p);
    
    Ast* ast = ast_new(AST_THROW, line);
    ast->u.throw_.expr = expr;
    return ast;
}

// ============================================================================
// try-catch-finally 语句解析
// ============================================================================

Ast* parse_try_stmt(Parser* p) {
    int line = p->lex.current.line;
    lexer_next(&p->lex); // try
    
    // try 体必须用大括号包裹
    if (p->lex.current.type != TOK_LBRACE) {
        error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "try 语句体必须用大括号 {} 包裹");
        return NULL;
    }
    
    // 解析 try 块
    Ast* try_body = parse_block_internal(p);
    
    char* catch_var = NULL;
    Ast* catch_body = NULL;
    Ast* finally_body = NULL;
    
    // 可选的 catch 子句
    if (p->lex.current.type == TOK_CATCH) {
        lexer_next(&p->lex); // catch
        
        // 可选的 catch 变量（支持 catch e 或 catch(e)）
        int has_paren = 0;
        if (p->lex.current.type == TOK_LPAREN) {
            has_paren = 1;
            lexer_next(&p->lex); // (
        }
        
        // 解析 catch 变量名
        if (p->lex.current.type == TOK_IDENT) {
            catch_var = copy_string(p->lex.current.text, p->lex.current.len);
            lexer_next(&p->lex);
        }
        
        // 如果有左括号，需要匹配右括号
        if (has_paren) {
            if (p->lex.current.type != TOK_RPAREN) {
                // ★ 2026-11-06：`catch (int e)` / `catch (Error e)` 原来只报
                //   「catch 变量后缺少右括号」并 return NULL ⇒ 后面又级联「期望换行 / 期望表达式」，
                //   完全指不到真因（Leno 的 catch 变量**不带类型**，统一是异常对象）。
                //   现在点名"不支持类型标注"，并尽量把真正的变量名捞回来（catch 体里对它的引用照常有效）。
                int type_anno = 0;
                if (catch_var && p->lex.current.type == TOK_IDENT) {
                    // `catch (Error err)`：先吃到的 "Error" 其实是类型名，后一个才是变量
                    type_anno = 1;
                    free(catch_var);
                    catch_var = copy_string(p->lex.current.text, p->lex.current.len);
                    lexer_next(&p->lex);
                } else if (is_type_keyword(p->lex.current.type)) {
                    // `catch (int err)`
                    type_anno = 1;
                    lexer_next(&p->lex);   // 跳过类型名
                    if (p->lex.current.type == TOK_IDENT) {
                        catch_var = copy_string(p->lex.current.text, p->lex.current.len);
                        lexer_next(&p->lex);
                    }
                }

                if (type_anno) {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                        "catch 括号里只接受**一个变量名**（`catch e` / `catch (e)`）—— "
                        "不支持类型标注（如 `catch (int e)` / `catch (Error err)`）；"
                        "异常对象统一带 .msg / .file / .line / .stack 属性");
                } else {
                    error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                        "catch 变量后缺少右括号 )");
                }
                // 恢复：吃掉括号内剩余 token（含配对的 ')'），避免一条错变三条
                {
                    int depth = 0;
                    while (p->lex.current.type != TOK_EOF) {
                        if (p->lex.current.type == TOK_LPAREN) {
                            depth++;
                        } else if (p->lex.current.type == TOK_RPAREN) {
                            if (depth == 0) { lexer_next(&p->lex); break; }
                            depth--;
                        }
                        lexer_next(&p->lex);
                    }
                }
            } else {
                lexer_next(&p->lex); // )
            }
        }

        // ★ 2026-12-02（parser 造错）：**无括号的类型标注** `catch string e` / `catch Error e`。
        //   此前只报「catch 语句体必须用大括号 {} 包裹」，落点在类型名上，看不出真因。
        if (!has_paren) {
            int anno_line = p->lex.current.line;
            int anno_col = p->lex.current.column;
            int type_anno = 0;
            if (catch_var && p->lex.current.type == TOK_IDENT) {
                // `catch Error e`：先吃到的 "Error" 其实是类型名，后一个才是变量名
                type_anno = 1;
                free(catch_var);
                catch_var = copy_string(p->lex.current.text, p->lex.current.len);
                lexer_next(&p->lex);
            } else if (!catch_var && is_type_keyword(p->lex.current.type)) {
                // `catch string e` / `catch int e`
                type_anno = 1;
                lexer_next(&p->lex);   // 跳过类型关键字
                if (p->lex.current.type == TOK_IDENT) {
                    catch_var = copy_string(p->lex.current.text, p->lex.current.len);
                    lexer_next(&p->lex);
                }
            }
            if (type_anno) {
                error_add_at_fmt(ERR_SYNTAX, anno_line, anno_col,
                    "catch 只写**变量名**（`catch e` / `catch (e)`）—— 不支持类型标注"
                    "（如 `catch string e` / `catch Error e`）；"
                    "异常对象统一带 .msg / .file / .line / .stack 属性");
            }
        }
        
        // catch 体必须用大括号包裹
        if (p->lex.current.type != TOK_LBRACE) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "catch 语句体必须用大括号 {} 包裹");
            free(catch_var);
            return NULL;
        }
        catch_body = parse_block_internal(p);
    }
    
    // 可选的 finally 子句
    if (p->lex.current.type == TOK_FINALLY) {
        lexer_next(&p->lex); // finally
        
        // finally 体必须用大括号包裹
        if (p->lex.current.type != TOK_LBRACE) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column, "finally 语句体必须用大括号 {} 包裹");
            free(catch_var);
            return NULL;
        }
        finally_body = parse_block_internal(p);
    }
    
    // 必须至少有一个 catch 或 finally
    if (!catch_body && !finally_body) {
        // ★ 2026-12-02（parser 造错）：Python 的 `except` 分支。
        //   此前只报「try 语句必须至少有一个 catch 或 finally 子句」+ 后面一串级联，
        //   看不出"该写 catch"。这里点名，并把 `except [e] { … }` 整段跳掉。
        if (p->lex.current.type == TOK_IDENT && p->lex.current.len == 6 &&
            p->lex.current.text && memcmp(p->lex.current.text, "except", 6) == 0) {
            error_add_at_fmt(ERR_SYNTAX, p->lex.current.line, p->lex.current.column,
                "Leno **没有 `except`** ✗（那是 Python 的写法）—— 捕获异常用 "
                "`catch e { … }`：`try { … } except e { … }` 请改成 `try { … } catch e { … }`");
            lexer_next(&p->lex);                                   // except
            if (p->lex.current.type == TOK_IDENT) lexer_next(&p->lex);  // 异常变量名
            if (p->lex.current.type == TOK_LBRACE) {
                Ast* skipped_except = parse_block_internal(p);
                if (skipped_except) ast_free(skipped_except);
            }
            return NULL;
        }
        error_add_at_fmt(ERR_SYNTAX, line, p->lex.current.column, "try 语句必须至少有一个 catch 或 finally 子句");
        return NULL;
    }
    
    // 创建 try-catch-finally AST 节点
    Ast* ast = ast_new(AST_TRY, line);
    ast->u.try_.try_body = try_body;
    ast->u.try_.catch_var = catch_var;
    ast->u.try_.catch_body = catch_body;
    ast->u.try_.finally_body = finally_body;
    return ast;
}
