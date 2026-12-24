// ============================================================================
// 寄存器式 codegen：语句生成
// ============================================================================

#include "codegen.h"
#include "include/leno_dce.h"

// 前向声明（与 codegen.h 中非 static 声明一致）
void gen_stmt(CodeGen* gen, Ast* ast);
void gen_index_assign(CodeGen* gen, Ast* ast, int dst);
static void gen_var_decl(CodeGen* gen, Ast* ast);
static void gen_return(CodeGen* gen, Ast* ast);
static void gen_return_multi(CodeGen* gen, Ast* ast);
static void gen_while(CodeGen* gen, Ast* ast);
static void gen_for(CodeGen* gen, Ast* ast);
static void gen_for_iter(CodeGen* gen, Ast* ast);
static void gen_switch(CodeGen* gen, Ast* ast);
static void gen_try(CodeGen* gen, Ast* ast);
static void gen_throw(CodeGen* gen, Ast* ast);
static void gen_struct_def(CodeGen* gen, Ast* ast);
// 跨模块 extend：把方法挂到已存在的 struct 上（发 OP_STRUCT_EXTEND，2026-11-02）
static void gen_struct_extend(CodeGen* gen, Ast* ast);
static void gen_enum_def(CodeGen* gen, Ast* ast);
static void gen_face_def(CodeGen* gen, Ast* ast);
static void gen_cstruct_def(CodeGen* gen, Ast* ast);
static void gen_clib_def(CodeGen* gen, Ast* ast);
static void gen_cfunc_decl(CodeGen* gen, Ast* ast);
static void gen_alias(CodeGen* gen, Ast* ast);
static void gen_destruct_decl(CodeGen* gen, Ast* ast);
static void gen_import(CodeGen* gen, Ast* ast);
static void gen_export(CodeGen* gen, Ast* ast);
static void gen_use(CodeGen* gen, Ast* ast);

// 表达式声明（codegen_expr.c）
extern void gen_expr_to(CodeGen* gen, Ast* ast, int dst);
extern int gen_expr(CodeGen* gen, Ast* ast);

// ============================================================================
// 赋值/声明处的基本类型 CAST（与栈式 codegen_stmt.c 的 assign_cast_needed 一致）
// ----------------------------------------------------------------------------
// 只有"字面量且静态类型与目标一致"才可省 CAST；其余节点（比较、算术、调用…）
// 的 cached_type 只是推断结果，运行时可能不是该类型 —— 必须保留 CAST 做规范化
// （例：`int i = (k >= 0)` 得到的是 bool，必须 CAST_INT 成 1/0）。
// ============================================================================
static int assign_cast_needed(CodeGen* gen, TypeKind target_kind, Ast* value_ast) {
    if (!value_ast) return 1;
    switch (value_ast->kind) {
        case AST_NUM:
        case AST_STRING:
        case AST_BOOL:
        case AST_NULL:
            return !value_ast->cached_type || value_ast->cached_type->kind != target_kind;
        case AST_VAR: {
            // 局部变量/参数的**声明类型**与目标一致时免 CAST：它的值在赋值/声明处
            // 已经按声明类型规范化过（见 emit_cast_for_target），返回时不必再转。
            // ⚠ `var x`（未声明类型 ⇒ 符号类型是 any）不在此列 —— 那正是 A4 要防的情形。
            SymRef* vr = &value_ast->u.var.ref;
            if ((vr->kind == SYM_LOCAL || vr->kind == SYM_PARAM) &&
                (target_kind == TYPE_INT || target_kind == TYPE_FLOAT) &&
                vr->type_kind == target_kind) {
                return 0;
            }
            return 1;
        }
        case AST_BINOP:
        case AST_UNARY:
            // 算术/一元运算的结果类型是**可靠**的：int 运算的结果只可能是 int，或者
            // 溢出提升出来的 BigInt —— 两者都是整数，按 `: int` 声明返回无需再 CAST；
            // float 运算同理。省掉这类 CAST 是为了对齐栈式（fib 每次递归有 3 条
            // 纯属白花的 CAST_INT，占 21 条指令的 1/7）。
            // ⚠ 调用 / 索引 / 字段等节点**不能**这样省：它们的 cached_type 只是声明推断，
            //   运行期可能不是该类型 —— 那正是 A4（`export float x = 1`）要防的事。
            return !(value_ast->cached_type && value_ast->cached_type->kind == target_kind &&
                     (target_kind == TYPE_INT || target_kind == TYPE_FLOAT));
        case AST_CALL: {
            // ★ 例外 1：native 的**定点截断函数**（`_int32` / `_uint32`）可以免 CAST ——
            //   它们的返回类型是**运行期保证**的：实现里每个分支（int / bigint / float /
            //   bool / null / 非法类型）都收敛到 `return val_int(...)`，绝不会逃逸成
            //   bigint 或别的类型。这与上面 ⚠ 说的"普通调用只有声明推断"是完全不同的事。
            //   ⚠ **必须是白名单**，不能图省事写成"所有 native"：native 注册表里登记的
            //     返回类型只是给语义分析用的标注，不少 native 运行期会返回 null
            //     （如 io.read 读不到时）⇒ 一概免 CAST 会破坏 A4 那类防护。
            //   实测收益：pbkdf2 的 SHA-256 压缩轮体共 40 条指令/轮，其中 4 处
            //   `int T1 = _int32(...)` 每轮白花 4 条 CAST_INT、4 条结果 MOV 尾随其后。
            Ast* callee = value_ast->u.call.callee;
            if (callee && callee->kind == AST_VAR && callee->u.var.ref.name &&
                callee->u.var.ref.kind == SYM_NATIVE && target_kind == TYPE_INT) {
                const char* n = callee->u.var.ref.name;
                if (strcmp(n, "_int32") == 0 || strcmp(n, "_uint32") == 0) return 0;
            }
            // ★ 例外 2（2026-10-03 新增）：**声明了返回类型的全局脚本函数**直呼 ——
            //   它的返回值类型由**返回点**保证，而不是"声明推断"：gen_return 里
            //   emit_cast_for_return() 对每条 `return expr` 都按 fn->u.func.return_type
            //   插了一条 CAST（见 codegen_stmt.c 的 C1），声明 `:int/:float/:string`
            //   的函数返回前已被强制规范化 ⇒ 调用点再 CAST 一次纯属白花。
            //   （每次调用白花 1 条指令 ≈2.7ns；`s = f(s)` 这类热循环里 1 条 = 1 次派发。
            //     顺带把 float 参数调用里那条 CAST_FLOAT 也从热循环拿掉。）
            //   两处边角都安全：
            //     · 函数**没有** return（codegen_func.c 收尾发 nresults=0 的 OP_RETURN）
            //       或 `return null` ⇒ 调用方拿到 null，而 OP_CAST_INT/FLOAT/STRING 对
            //       null **原样放行**（04_compare_bit_cast.inc 的三处 val_is_null 分支）
            //       ⇒ 插与不插结果一致 ✓
            //     · 泛型 / async / ctor / dtor 一律排除（它们的返回不是这个 kind）
            //   判据用**符号槽位身份**（index 相同 ⇒ 同一个函数），不按名字查表 ——
            //   避免同名多形态 / 前向引用时 func_table_find 取到另一个形态。
            if (callee && callee->kind == AST_VAR &&
                callee->u.var.ref.kind == SYM_GLOBAL_FUNC &&
                callee->u.var.ref.index >= 0 &&
                value_ast->u.call.generic_type_count == 0 &&
                !value_ast->u.call.callee_is_async) {
                Ast* fdef = func_table_find(&gen->sem->func_table, callee->u.var.ref.name);
                if (fdef && fdef->kind == AST_FUNC_DEF &&
                    fdef->u.func.ref.kind == SYM_GLOBAL_FUNC &&
                    fdef->u.func.ref.index == callee->u.var.ref.index &&
                    !fdef->u.func.is_ctor && !fdef->u.func.is_dtor &&
                    !fdef->u.func.is_async && fdef->u.func.type_param_count == 0 &&
                    fdef->u.func.return_type &&
                    fdef->u.func.return_type->kind == target_kind) {
                    return 0;
                }
            }
            return 1;
        }
        default:
            return 1;
    }
}

// 若目标声明类型是 int/float/string，就地插入对应的 CAST
static void emit_cast_for_target(CodeGen* gen, TypeKind target_kind, Ast* value_ast, int reg, int line) {
    if (!value_ast) return;
    if (target_kind != TYPE_INT && target_kind != TYPE_FLOAT && target_kind != TYPE_STRING) return;
    if (!assign_cast_needed(gen, target_kind, value_ast)) return;
    if (target_kind == TYPE_INT) emit_cast_int(gen, reg, reg, line);
    else if (target_kind == TYPE_FLOAT) emit_cast_float(gen, reg, reg, line);
    else emit_cast_string(gen, reg, reg, line);
}

// ★ 2026-12-04（压测）：把同一套"按目标静态类型规范化"的 CAST 暴露给 codegen_expr.c 的
//   字面量 / 容器写路径（数组·字典字面量、`arr.add`、struct 初始化等）。
//   背景：`bool→int`（true→1）的隐式加宽此前只在**赋值 / 返回 / 形参**三处生效；
//   容器元素与 struct 字段写入不转换 ⇒ `Array[int] a = [true]` 里真的躺着 bool，
//   静态类型却说是 int（`a[0] > 0` 运行期报「操作数不可比较」）✗
void cg_cast_value_to(CodeGen* gen, TypeKind target_kind, Ast* value_ast, int reg, int line) {
    emit_cast_for_target(gen, target_kind, value_ast, reg, line);
}


// ============================================================================
// ast_default_to_value：把 AST 常量表达式求值为 Value（编译期）
// 寄存器式与栈式语义一致（直接照搬栈式基线实现，供全局变量默认值等场景使用）
// ============================================================================
Value ast_default_to_value(Ast* expr) {
    if (!expr) return val_null();
    switch (expr->kind) {
        case AST_NUM:
            if (expr->u.num.is_float) return val_float(expr->u.num.value);
            return val_num(expr->u.num.value);
        case AST_STRING: {
            ObjString* str = str_copy(expr->u.string.value, expr->u.string.len);
            return val_obj((Object*)str);
        }
        case AST_BOOL:
            return val_bool(expr->u.boolean);
        case AST_NULL:
            return val_null();
        case AST_UNARY: {
            // 支持一元负号常量（如 -1、-3.14）
            Value operand_val = ast_default_to_value(expr->u.unary.operand);
            if (val_is_null(operand_val)) return val_null();
            if (expr->u.unary.op == TOK_MINUS) {
                if (val_is_int(operand_val)) return val_num(-val_as_int(operand_val));
                if (val_is_float(operand_val)) return val_float(-val_as_double(operand_val));
            }
            return val_null();
        }
        case AST_ARRAY: {
            ObjArray* arr = arr_new(expr->u.array.count > 0 ? expr->u.array.count : 1);
            for (int i = 0; i < expr->u.array.count; i++) {
                arr_grow(arr);
                arr_write(arr, i, ast_default_to_value(expr->u.array.items[i]));
            }
            return val_obj((Object*)arr);
        }
        case AST_DICT: {
            ObjDict* dict = dict_new(expr->u.dict.count > 0 ? expr->u.dict.count : 8);
            for (int i = 0; i < expr->u.dict.count; i++) {
                Value key_val = ast_default_to_value(expr->u.dict.entries[i].key);
                Value val = ast_default_to_value(expr->u.dict.entries[i].value);
                dict_set(dict, key_val, val);
            }
            return val_obj((Object*)dict);
        }
        default:
            return val_null();
    }
}

// ============================================================================
// 循环上下文的跳转表：按需增长 + 统一初始化/释放
// ----------------------------------------------------------------------------
// 固定 [256] 的数组在"同一循环里 >256 条 break/continue"时会越界写
// （ASAN 实测 heap-buffer-overflow，2026-10-30）。改为 realloc 增长，
// 语言层面不再有"最多 256 条"的限制。
// ============================================================================
static void loop_ctx_init(LoopContext* c) {
    c->break_jumps = NULL;
    c->break_count = 0;
    c->break_cap = 0;
    c->continue_jumps = NULL;
    c->continue_count = 0;
    c->continue_cap = 0;
}

static void loop_ctx_add_jump(int** arr, int* count, int* cap, int pos) {
    if (*count >= *cap) {
        int next = (*cap == 0) ? 8 : (*cap * 2);
        int* grown = (int*)realloc(*arr, sizeof(int) * next);
        if (!grown) return;   // 内存不足：跳过登记（与原有 malloc 失败口径一致）
        *arr = grown;
        *cap = next;
    }
    (*arr)[(*count)++] = pos;
}

static void loop_ctx_dispose(LoopContext* c) {
    free(c->break_jumps);
    free(c->continue_jumps);
    c->break_jumps = NULL;
    c->continue_jumps = NULL;
}

// ============================================================================
// break / continue 的统一跳转
// ----------------------------------------------------------------------------
// 两类"先跑清理再跳"的情形：
//   ① 当前位置在**finally 体里**（gen->finally_depth 高于建循环时）⇒ 补 N 条
//      END_TRY A=2 注销 finally（既有路径，保持字节码不变）。
//   ② 当前位置在**try/catch 体里**、且该 try 在目标循环内部 ⇒ 用 OP_FIN_GOTO：
//      先跑 finally，再续跳到循环出口/回边。
//      ✗ 修前这里只有普通 JMP ⇒ try 体内的 break/continue**整段跳过 finally**（实测：
//        `for { try { … break } finally { sum += 10 } }` 的 finally 不执行、结果静默错）✗
// 返回允许被 patch 的跳转位置（>=0）；无循环上下文返回 -1。
// ============================================================================
static int gen_loop_exit_jump(CodeGen* gen, Ast* ast, LoopContextNode* target) {
    if (!target) return -1;

    int crossed = gen->finally_depth - target->ctx.finally_depth;
    if (crossed < 0) crossed = 0;   // 防御：理论上不会为负
    if (crossed > 0) {
        for (int i = 0; i < crossed; i++) emit_leave_finally(gen, ast->line);
        return emit_jmp(gen, ast->line);
    }

    // try 是否在目标循环内部：进入该 try 时的外层循环数 > 建循环时的外层循环数
    int target_depth = target->ctx.loop_depth;
    int layers = 0;
    for (TryFinNode* n = gen->try_fin_head; n && n->loop_depth > target_depth; n = n->prev) {
        layers++;
    }
    if (layers > 0) return emit_fin_goto(gen, layers, ast->line);
    return emit_jmp(gen, ast->line);
}

// ============================================================================
// 语句分发
// ============================================================================

void gen_stmt(CodeGen* gen, Ast* ast) {
    if (!ast) return;

    switch (ast->kind) {
        case AST_BLOCK:       gen_block(gen, ast); break;
        case AST_VAR_DECL:   gen_var_decl(gen, ast); break;
        case AST_IF:          gen_if(gen, ast); break;
        case AST_WHILE:       gen_while(gen, ast); break;
        case AST_FOR:         gen_for(gen, ast); break;
        case AST_SWITCH:      gen_switch(gen, ast); break;
        case AST_RETURN:      gen_return(gen, ast); break;
        case AST_RETURN_MULTI: gen_return_multi(gen, ast); break;
        case AST_BREAK: {
            // break: 跳转到循环尾（switch 的 break 目标是 switch 出口）
            if (gen->loop_head) {
                int jmp = gen_loop_exit_jump(gen, ast, gen->loop_head);
                if (jmp >= 0) {
                    loop_ctx_add_jump(&gen->loop_head->ctx.break_jumps,
                                      &gen->loop_head->ctx.break_count,
                                      &gen->loop_head->ctx.break_cap, jmp);
                }
            }
            break;
        }
        case AST_CONTINUE: {
            // continue: 跳回**真正的循环**头。switch 压在链上只为 break，
            //   继续跳过它 ⇒ 否则跳转登记到 switch 的 continue_jumps（无人回填）✗
            LoopContextNode* tgt = gen->loop_head;
            while (tgt && tgt->ctx.is_switch) tgt = tgt->prev;
            if (tgt) {
                int jmp = gen_loop_exit_jump(gen, ast, tgt);
                if (jmp >= 0) {
                    loop_ctx_add_jump(&tgt->ctx.continue_jumps,
                                      &tgt->ctx.continue_count,
                                      &tgt->ctx.continue_cap, jmp);
                }
            }
            break;
        }
        case AST_ASSIGN:      gen_assign(gen, ast); break;
        case AST_COMPOUND_ASSIGN: gen_compound_assign(gen, ast); break;
        // 独立索引赋值：parser 对 `c.count += 5`（AST_MODULE_ACCESS + 复合赋值）与
        // 语义阶段把方法内 `count = v` 的 AST_ASSIGN 就地改写成 AST_INDEX_ASSIGN，
        // 这两类节点都是**裸**的（不挂在 AST_ASSIGN.targets 下）⇒ 此前无人生成 ✗
        case AST_INDEX_ASSIGN: gen_index_assign(gen, ast, -1); break;
        case AST_EXPR_STMT: {
            // 赋值语句会被解析器包在表达式语句里，直接走赋值生成（少一次搬运）
            Ast* e = ast->u.expr_stmt.expr;
            if (e && (e->kind == AST_ASSIGN || e->kind == AST_COMPOUND_ASSIGN ||
                      e->kind == AST_INDEX_ASSIGN)) {
                gen_stmt(gen, e);
                break;
            }
            // ★ 语句位置的 `arr.add(x)`：结果没人要 ⇒ 不写回长度、不搬寄存器（T10-②）。
            //   与栈式的 OP_ARRAY_APPEND_NOPUSH 同一目的，这里复用 OP_ARRAY_APPEND 的 C 位。
            if (try_emit_stmt_array_add(gen, e)) break;

            // ★ 语句位置的 `i++` / `++i` / `i--`（局部/参数）：结果没人要 ⇒ 只发
            //   OP_INC/OP_DEC，省掉通用路径那条"把旧值搬进 dst"的 MOV
            //   （与栈式语句位置的 OP_INC_LOCAL_NOPUSH 同一目的；此前 `i++` 每轮 2 条
            //   指令、反而比 `i = i + 1` 慢 13%）。
            if (try_emit_stmt_incdec(gen, e)) break;

            int r = gen_expr(gen, ast->u.expr_stmt.expr);
            reg_free(gen, r);
            break;
        }
        case AST_FUNC_DEF:    gen_func(gen, ast); break;
        case AST_IMPORT:      gen_import(gen, ast); break;
        case AST_EXPORT:      gen_export(gen, ast); break;
        case AST_USE:         gen_use(gen, ast); break;
        case AST_TRY:         gen_try(gen, ast); break;
        case AST_THROW:       gen_throw(gen, ast); break;
        case AST_STRUCT_DEF:  gen_struct_def(gen, ast); break;
        case AST_EXTEND_DEF:  gen_struct_extend(gen, ast); break;
        case AST_ENUM_DEF:    gen_enum_def(gen, ast); break;
        case AST_FACE_DEF:    gen_face_def(gen, ast); break;
        case AST_CSTRUCT_DEF: gen_cstruct_def(gen, ast); break;
        case AST_CLIB_DEF:    gen_clib_def(gen, ast); break;
        case AST_CFUNC_DECL:  gen_cfunc_decl(gen, ast); break;
        case AST_ALIAS:       gen_alias(gen, ast); break;
        case AST_DESTRUCT_DECL: gen_destruct_decl(gen, ast); break;
        default:
            // ★ 兜底：语句位置出现**裸表达式节点**时求值后丢弃（值不要了就 reg_free）。
            //   必须与栈式 gen_stmt 的 default 同口径（那边是 gen_expr + OP_POP）——
            //   优化器的 DCE 会把 `if true then X else Y` **原地替换**成 X
            //   （optimize.c：memcpy(ast, then_branch, sizeof(Ast))），语句位置于是
            //   可能出现 AST_CALL / AST_NUM 这类表达式节点；没有这一支就**静默丢语句**
            //   （实测 examples/验证/repro_if_expr.leno 末行 `print(99)` 不执行，
            //    整份输出少一行且零诊断）。
            {
                int r = gen_expr(gen, ast);
                reg_free(gen, r);
            }
            break;
    }
}

// ============================================================================
// block
// ============================================================================

// 逆序对 [from, gen->dtor_count) 区间内的条目发射 OP_DTOR_LOCAL
static void emit_dtors_from(CodeGen* gen, int from, int line, int nrvo_skip) {
    for (int i = gen->dtor_count - 1; i >= from; i--) {
        int slot = gen->dtor_entries[i].local_slot;
        if (slot == nrvo_skip) continue;   // NRVO：直接返回该局部变量时不析构
        reg_encode_iABC(gen->chunk, OP_DTOR_LOCAL, slot, 0, 0, line);
    }
}

// 可提升的局部函数：非循环体内定义的 SYM_LOCAL/SYM_PARAM 函数定义。
//   循环体内的（is_in_loop）**不提升** —— 它们的语义是每轮迭代重新创建（值捕获），
//   提到循环外生成会改掉捕获语义。
static int is_hoistable_local_func(Ast* st) {
    return st && st->kind == AST_FUNC_DEF && st->u.func.ref.name &&
           (st->u.func.ref.kind == SYM_LOCAL || st->u.func.ref.kind == SYM_PARAM) &&
           !st->u.func.is_in_loop;
}

void gen_block(CodeGen* gen, Ast* ast) {
    if (!ast) return;
    int dtor_at_entry = gen->dtor_count;
    int n = ast->u.block.count;

    // ★ 局部函数**提升**（照栈式 gen_block 的两遍策略）：函数体内先调用、后声明
    //   （`test(); func test() { ... }`）必须能跑通 —— 按语句顺序生成的话调用点在
    //   槽位还是 null 时就执行了，运行期报「函数未定义」（examples/func/前向引用.leno、
    //   func 闭包.leno 就是这条；栈式靠同样的两遍策略支持"前向引用"）。
    //   ① 先把这些槽位预置 null（槽位存在、值为空，与栈式一致）；
    //   ② 再在**其它语句之前**生成它们的闭包。
    int has_hoist = 0;
    for (int i = 0; i < n; i++) {
        if (is_hoistable_local_func(ast->u.block.items[i])) { has_hoist = 1; break; }
    }
    if (has_hoist) {
        for (int i = 0; i < n; i++) {
            Ast* st = ast->u.block.items[i];
            if (is_hoistable_local_func(st)) emit_loadnil_to(gen, st->u.func.ref.index, st->line);
        }
        for (int i = 0; i < n; i++) {
            Ast* st = ast->u.block.items[i];
            if (is_hoistable_local_func(st)) gen_func(gen, st);
        }
    }

    for (int i = 0; i < n; i++) {
        Ast* st = ast->u.block.items[i];
        if (has_hoist && is_hoistable_local_func(st)) continue;   // 已在上面生成
        // ★ 语句边界回收临时寄存器高水位（reg_scope_enter/exit 从未被调用过：
        //   next_reg 只升不降 ⇒ 函数越长顶得越高。SDL 的 Window.run / process 被顶到
        //   655 / 563，而指令里的寄存器号只有 8 位（MAX_REG=256）⇒ `OP_MOV A=70 B=320`
        //   里的 B 被 &0xFF 截断成 64，把 R64 的值当成了 `i`（恰好是 null ⇒
        //   `_runEvts[i]` 报「数组索引必须是数字」）。
        //   语句内的临时寄存器在本语句结束时全部失效（跨语句存活的值都在**变量槽位**里），
        //   所以退回 _nr_before 是安全的；被丢弃的空闲项由 reg_alloc 自行跳过。
        int _nr_before = gen->next_reg;
        int _ft_before = gen->freetop;
        gen_stmt(gen, st);
        if (gen->next_reg > _nr_before) {
            gen->next_reg = _nr_before;
            if (gen->freetop > _ft_before) gen->freetop = _ft_before;
            // ★ 回退高水位后还必须**按值**修剪空闲栈：栈里保留下来的号可能 ≥ next_reg
            //   （本语句之前压进去的），此刻它们只是"悬空"（reg_alloc 弹出时才丢弃），
            //   但一旦后续某个调用点把 next_reg 抬高（预留实参块），它们就**重新合法**，
            //   而那个槽位很可能正落在实参区里 ⇒ 求值实参时的临时寄存器把实参盖掉。
            //   实测（植物大战僵尸 渲染崩溃的真凶）：updatePlants 里
            //     `p.timer = 0` / `p.fuse = 1`（临时 R19/R20，语句结束回退高水位到 20）
            //     → `spawnSunAt(g, p.x - 6.0, ...)`：dst=R19、base=R19、
            //     实参0 g 落在 R20，而空闲栈里那个悬空的 20 被抬高水位重新合法化、
            //     被 `p.x - 6.0` 的 float 常量临时寄存器拿去 ⇒ g 变成 6.0
            //     ⇒ 被调方报「字段访问需要结构体对象」。
            reg_prune_free_from(gen, gen->next_reg);
        }
    }
    // 块结束：逆序析构本层声明的带析构函数 struct 局部变量（栈式同一语义）
    emit_dtors_from(gen, dtor_at_entry, ast->line, -1);
    if (gen->dtor_count > dtor_at_entry) gen->dtor_count = dtor_at_entry;
}

// ============================================================================
// if / if-else
// ============================================================================

void gen_if(CodeGen* gen, Ast* ast) {
    gen_if_ex(gen, ast, 0, -1);
}

// 分支生成（唯一实现）：
//   语句位置：块 / `eif` 链（AST_IF）按语句生成；普通表达式求值后丢弃。
//   表达式位置：块按语句生成（值补 null）；AST_IF（三元链的 else if）按表达式
//   递归生成，值写入 dst；其余表达式直接写入 dst。
// ⚠ 此前表达式位置只认 AST_EXPR_STMT，三元 `if c then a else b` 的 then/else
//   是普通表达式（AST_VAR 等），走 gen_stmt 被静默忽略 ⇒ 结果永远是 null ✗
static void gen_if_branch_to(CodeGen* gen, Ast* branch, int want_value, int dst, int line) {
    if (!branch) {
        if (want_value) emit_loadnil_to(gen, dst, line);
        return;
    }
    if (branch->kind == AST_BLOCK) {
        gen_stmt(gen, branch);
        if (want_value) emit_loadnil_to(gen, dst, line);
        return;
    }
    // ★ 2026-10-24（round5 的 N5/Q5）：`if c then return 1 else return 2` 的 then/else
    //   是**跳转语句**（parser 现在收这种形态）⇒ 必须按语句生成。
    //   原先只认 AST_IF / AST_EXPR_STMT，跳转语句会掉到下面 gen_expr ——
    //   gen_expr 对 AST_RETURN 无分支 ⇒ 静默什么都不发（返回语句凭空消失 ✗）
    if (branch->kind == AST_RETURN || branch->kind == AST_RETURN_MULTI ||
        branch->kind == AST_THROW || branch->kind == AST_BREAK ||
        branch->kind == AST_CONTINUE) {
        gen_stmt(gen, branch);
        if (want_value) emit_loadnil_to(gen, dst, line);
        return;
    }
    if (!want_value) {
        // 语句位置：AST_IF（eif 链）与表达式语句都按语句生成
        if (branch->kind == AST_IF || branch->kind == AST_EXPR_STMT) {
            gen_stmt(gen, branch);
            return;
        }
        int r = gen_expr(gen, branch);
        reg_free(gen, r);
        return;
    }
    // 表达式位置
    if (branch->kind == AST_EXPR_STMT) {
        gen_expr_to(gen, branch->u.expr_stmt.expr, dst);
        return;
    }
    gen_expr_to(gen, branch, dst);
}

// ⑤-ae：「and 链逐侧融合」各侧跳转的统一回填 —— 目标就是**当前**代码位置
// （`if`/`while 入口` ⇒ 假标签；`while 回边`的非末侧 ⇒ 循环出口）。
static void patch_chain_jumps(CodeGen* gen, int* pos, int n) {
    for (int i = 0; i < n; i++) {
        if (pos[i] >= 0) patch_jmp(gen, pos[i]);
    }
}

// `if <expr> is T => name` 的**单次求值**融合：把内层表达式只求值一次，
//   同时（a）写入绑定槽、（b）就地做类型测试并返回 bool 所在寄存器。
//
// 为什么要单独做（2026-09-30 修 LenoWeb DOM 建树崩溃）：
//   `AST_TYPE_CHECK` 的 codegen 是「把表达式求值到寄存器后**就地覆盖**成 bool」
//   （见 codegen_expr.c 的 case AST_TYPE_CHECK）⇒ 守卫测试跑完后，被检查的值已经没了，
//   于是旧实现让绑定变量**重新求值**一遍 `guard_bind_expr`。
//   对纯变量无所谓，但对**带副作用的表达式**（如 `_parseElement(ctx)` 会推进 ctx.pos）
//   就是调用了两次：第二次从新位置解析必然失败/返回 null ⇒ 绑定变量变成 null。
//   实测：`if _parseElement(ctx) is HtmlNode => child { children.add(child) }`
//   在嵌套元素时把 null 放进 children，随后 `children[i]._parent = n` 报
//   「字段赋值需要结构体对象」（web_html.leno:510）✗
static int gen_guarded_is(CodeGen* gen, Ast* tc, int slot, int line) {
    if (slot >= gen->next_reg) {
        gen->next_reg = slot + 1;
        if (gen->next_reg > gen->max_reg) gen->max_reg = gen->next_reg;
    }
    int v = gen_expr(gen, tc->u.type_check.expr);      // ★ 只求值这一次（副作用只发生一次）
    if (v != slot) emit_mov(gen, slot, v, line);       // 绑定槽 ← 该次求值的结果
    emit_type_check_to(gen, v, tc->u.type_check.type, line);   // v 就地变 bool
    return v;
}

// cond 是否是「与 guard_bind_expr 同源的 AST_TYPE_CHECK」——可直接走单次求值融合
static int cond_is_bind_type_check(Ast* tc, Ast* bind_expr) {
    return tc && tc->kind == AST_TYPE_CHECK && bind_expr &&
           tc->u.type_check.expr == bind_expr;
}

void gen_if_ex(CodeGen* gen, Ast* ast, int want_value, int dst) {
    int need_bind = (ast->u.if_.guard_bind_var && ast->u.if_.guard_bind_index >= 0);
    Ast* cond_ast = ast->u.if_.cond;

    // 绑定赋值（`if x is T => name`）：把被检查的表达式/变量写入绑定变量槽位
    #define IF_DO_BIND()                                                          \
        do {                                                                      \
            if (need_bind) {                                                      \
                int _slot = ast->u.if_.guard_bind_index;                          \
                if (_slot >= gen->next_reg) {                                     \
                    gen->next_reg = _slot + 1;                                    \
                    if (gen->next_reg > gen->max_reg) gen->max_reg = gen->next_reg; \
                }                                                                 \
                if (ast->u.if_.guard_bind_expr) {                                 \
                    int _br = gen_expr(gen, ast->u.if_.guard_bind_expr);          \
                    if (_br != _slot) emit_mov(gen, _slot, _br, ast->line);       \
                    reg_free(gen, _br);                                           \
                } else if (ast->u.if_.guard_var_ref.name) {                       \
                    SymRef* _vr = &ast->u.if_.guard_var_ref;                      \
                    if (_vr->kind == SYM_LOCAL || _vr->kind == SYM_PARAM) {       \
                        if (_vr->index != _slot) emit_mov(gen, _slot, _vr->index, ast->line); \
                    } else if (_vr->kind == SYM_GLOBAL) {                         \
                        emit_getglobal_to(gen, _slot, _vr->index, ast->line);     \
                    } else if (_vr->kind == SYM_UPVALUE) {                        \
                        emit_getupval_to(gen, _slot, _vr->index, ast->line);      \
                    }                                                             \
                }                                                                 \
            }                                                                     \
        } while (0)

    int jmp_false = -1;
    int jmp_false2 = -1;
    // ⑤-ae：`and` 链逐侧融合的跳转位置（成功时 jmp_false 保持 -1 —— 链尾那条 JMP 已被省掉，
    // 所有回填都走 chain_jmp）。见 gen_and_cond_jumps 的说明。
    int chain_jmp[MAX_COND_JUMPS];
    int chain_n = 0;

    // 条件求值。`x is T => a and a[0] is int` 这种链式守卫里，
    // 绑定必须发生在**绑定来源的类型检查成立之后、后续条件求值之前** ——
    // 否则右半边用到的绑定变量还是 null（实测报「下标访问: 对象不支持索引」）。
    // ★ 2026-12-24：支持尾置绑定（`if cond and x is T => v`）与任意位置的 and 链：
    //   把 and 链摊平成按求值顺序的侧列表，绑定来源那一侧走 gen_guarded_is
    //   （求值一次 → 写绑定槽 → 就地类型测试），其余侧照常短路。
    //   旧实现只认「绑定守卫在 and 最左侧」，右侧的绑定表达式会被重新求值一次
    //   （对 `cond and make() is T => v` 这种带副作用的调用是实错）。
    if (need_bind && cond_ast && cond_ast->kind == AST_BINOP &&
        cond_ast->u.binop.op == TOK_AND) {
        Ast* sides[MAX_COND_JUMPS];
        int n_flat = flatten_and_sides(cond_ast, sides, MAX_COND_JUMPS);
        int bind_idx = -1;
        int bind_hits = 0;
        for (int i = 0; i < n_flat; i++) {
            if (cond_is_bind_type_check(sides[i], ast->u.if_.guard_bind_expr)) {
                bind_idx = i;
                bind_hits++;
            }
        }

        if (bind_hits == 1) {
            // 逐侧发"假则跳"（与 gen_and_cond_jumps 同形，但绑定侧改走单次求值融合）
            for (int i = 0; i < n_flat; i++) {
                int p;
                if (i == bind_idx) {
                    int c = gen_guarded_is(gen, sides[i], ast->u.if_.guard_bind_index, ast->line);
                    p = emit_jmp_if_false(gen, c, ast->line);
                    reg_free(gen, c);
                } else {
                    p = try_emit_cmpjmp(gen, sides[i], 0, ast->line);
                    if (p < 0) {
                        int c = gen_expr(gen, sides[i]);
                        p = emit_jmp_if_false(gen, c, ast->line);
                        reg_free(gen, c);
                    }
                }
                chain_jmp[chain_n++] = p;
            }
        } else {
            // 兜底（链超过 MAX_COND_JUMPS 或结构异常）：保持原有两段式行为
            int fused_left = cond_is_bind_type_check(cond_ast->u.binop.l, ast->u.if_.guard_bind_expr);
            int c1 = fused_left
                   ? gen_guarded_is(gen, cond_ast->u.binop.l, ast->u.if_.guard_bind_index, ast->line)
                   : gen_expr(gen, cond_ast->u.binop.l);
            jmp_false = emit_jmp_if_false(gen, c1, ast->line);
            reg_free(gen, c1);

            if (!fused_left) IF_DO_BIND();

            int c2 = gen_expr(gen, cond_ast->u.binop.r);
            jmp_false2 = emit_jmp_if_false(gen, c2, ast->line);
            reg_free(gen, c2);
        }
    } else {
        // 先试「and 链逐侧融合」（⑤-ae）：每个侧条件一条 CMPJMP。
        //   ⚠ 有 `=> name` 绑定时不用它 —— 绑定必须插在"第一侧成立之后、第二侧求值之前"，
        //     那种形态由上面的分支单独处理（need_bind 时 chain_n 保持 0）。
        if (cond_is_bind_type_check(cond_ast, ast->u.if_.guard_bind_expr)) {
            // 单次求值融合：求值一次 → 写绑定槽 → 就地类型测试 → 条件跳转
            int c = gen_guarded_is(gen, cond_ast, ast->u.if_.guard_bind_index, ast->line);
            jmp_false = emit_jmp_if_false(gen, c, ast->line);
            reg_free(gen, c);
        } else {
        if (!need_bind) {
            chain_n = gen_and_cond_jumps(gen, cond_ast, 0, chain_jmp, ast->line);
        }
        // 再试「比较 + 条件跳转」融合（T10-①）：成功则一条指令搞定，且不占结果寄存器
        if (chain_n == 0) {
            jmp_false = try_emit_cmpjmp(gen, cond_ast, 0, ast->line);
            if (jmp_false < 0) {
                int cond = gen_expr(gen, cond_ast);
                jmp_false = emit_jmp_if_false(gen, cond, ast->line);
                reg_free(gen, cond);
            }
        }

        IF_DO_BIND();
        }
    }
    #undef IF_DO_BIND

    // then 分支
    gen_if_branch_to(gen, ast->u.if_.then, want_value, dst, ast->line);

    // if 有 else 分支
    if (ast->u.if_.else_) {
        int jmp_end = emit_jmp(gen, ast->line);
        if (jmp_false >= 0) patch_jmp(gen, jmp_false);
        if (jmp_false2 >= 0) patch_jmp(gen, jmp_false2);
        patch_chain_jumps(gen, chain_jmp, chain_n);      // ⑤-ae：各侧的"假则跳"都指向 else

        // else 分支
        gen_if_branch_to(gen, ast->u.if_.else_, want_value, dst, ast->line);

        patch_jmp(gen, jmp_end);
    } else {
        if (jmp_false >= 0) patch_jmp(gen, jmp_false);
        if (jmp_false2 >= 0) patch_jmp(gen, jmp_false2);
        patch_chain_jumps(gen, chain_jmp, chain_n);      // ⑤-ae：各侧的"假则跳"都指向 if 之后
        if (want_value) {
            emit_loadnil_to(gen, dst, ast->line);
        }
    }
}

// ============================================================================
// while
// ============================================================================

// while —— **回边融合**（把条件的重测放在循环体之后，复用「比较 + 条件跳转」指令）
// ----------------------------------------------------------------------------
// 原形态（每轮 2 条控制指令）：
//     head:  CMPJMP_false(cond) → exit
//            <body>
//            JMP head                    ← 独立的回边，白付一次派发
//     exit:
// 现形态（每轮 1 条控制指令）：
//     entry: CMPJMP_false(cond) → exit  ; 入口测一次（与原来完全一样）
//     body:  <body>
//            CMPJMP_true(cond) → body   ; 回边：比较与跳转融合，省掉那条 JMP
//     exit:  （fall through 即为退出）
// 语义等价性：
//   · 条件求值次数不变（入口 1 次 + 每轮结束 1 次 = N+1，与原形态相同）；
//   · `break` → exit（不变）；`continue` → **回边那一次条件重测**，语义与
//     "跳回循环头重测"完全相同（只是少走一条 JMP）；
//   · 融合不成立时（复合条件、非 int 比较…）回退成 `cond + JMP_IF_TRUE body`，
//     仍是每轮 2 条控制指令 —— 与原形态的 `cond + JMP_IF_FALSE + JMP` 比还省一条。
static void gen_while(CodeGen* gen, Ast* ast) {
    // 压入循环上下文
    LoopContextNode* node = (LoopContextNode*)malloc(sizeof(LoopContextNode));
    node->prev = gen->loop_head;
    loop_ctx_init(&node->ctx);
    node->ctx.finally_depth = gen->finally_depth;   // 建循环时的 finally 深度（见 AST_BREAK/CONTINUE）
    node->ctx.loop_depth = gen->loop_count;         // 建循环时的外层循环数（见 AST_BREAK 的 try-finally）
    node->ctx.continue_target = 0;      // 本形态不用（continue 统一在下面回填）
    node->ctx.is_switch = 0;
    gen->loop_head = node;
    gen->loop_count++;

    // 入口：条件为假则跳出（先试「and 链逐侧融合」⑤-ae，再试「比较 + 条件跳转」融合 T10-①；
    // 都不满足时走原两条指令路径）
    int chain_end[MAX_COND_JUMPS];
    int chain_end_n = gen_and_cond_jumps(gen, ast->u.while_.cond, 0, chain_end, ast->line);
    int jmp_end = -1;
    if (chain_end_n == 0) {
        jmp_end = try_emit_cmpjmp(gen, ast->u.while_.cond, 0, ast->line);
        if (jmp_end < 0) {
            int cond = gen_expr(gen, ast->u.while_.cond);
            jmp_end = emit_jmp_if_false(gen, cond, ast->line);
            reg_free(gen, cond);
        }
    }

    // 循环体
    int body_start = gen->chunk->len;
    gen_stmt(gen, ast->u.while_.body);

    // 回边：条件为真则跳回循环体
    int back_pos = gen->chunk->len;                  // continue 的回填目标
    // ⚠ 尺寸闸门：CMPJMP / JMP_IF_TRUE 的偏移是 **16 位带偏置**（-32768..32767），
    //   而 `patch_common` 对超范围是**截断到边界**而不是报错 ⇒ 超长循环体会**静默跳错**。
    //   （原形态的回边是 `emit_loop` 的 OP_JMP，24 位、8MB 内都安全；换成融合回边后
    //     必须自己挡这一下，否则是"改动引入了静默错值"。）
    //   偏移 = body_start - back_pos - 8（融合指令 8 字节）；够用才走融合。
    int back_fits = (body_start - back_pos - 8) >= -32768;
    if (back_fits) {
        // ⑤-ae：and 链在回边的形态 —— 非末侧"假则跳出"（回填到循环出口），
        //   末侧"真则跳回循环体"。两者都是融合跳转，每轮省下每侧那条 JMP。
        int chain_back[MAX_COND_JUMPS];
        int chain_back_n = gen_and_cond_jumps(gen, ast->u.while_.cond, 1, chain_back, ast->line);
        if (chain_back_n > 0) {
            // 非末侧的"假则跳"：目标 = 回边代码之后（= 循环出口，此刻 chunk->len 不再增长）
            for (int i = 0; i + 1 < chain_back_n; i++) {
                if (chain_back[i] >= 0) patch_jmp(gen, chain_back[i]);
            }
            patch_jmp_to(gen, chain_back[chain_back_n - 1], body_start);   // 末侧：真则跳回
        } else {
            int back = try_emit_cmpjmp(gen, ast->u.while_.cond, 1, ast->line);
            if (back >= 0) {
                patch_jmp_to(gen, back, body_start);     // 向后跳（patch_common 支持负偏移）
            } else {
                int cond = gen_expr(gen, ast->u.while_.cond);
                int jt = emit_jmp_if_true(gen, cond, ast->line);
                reg_free(gen, cond);
                patch_jmp_to(gen, jt, body_start);
            }
        }
    } else {
        // 超大循环体（>32KB 字节码）：回退到 24 位的无条件回跳，
        //   `cond; JMP_IF_FALSE → 跳过; JMP body` —— 宁可多一条也不静默跳错。
        int cond = gen_expr(gen, ast->u.while_.cond);
        int jf = emit_jmp_if_false(gen, cond, ast->line);
        reg_free(gen, cond);
        emit_loop(gen, body_start, ast->line);
        patch_jmp(gen, jf);
    }

    // patch continue 跳转 —— ⚠ 这里曾经**漏了**，导致 `while` 里的 `continue`
    //   退化成空操作（OP_JMP 偏移停在 0 ⇒ 不跳，而是继续执行循环体剩下的语句）。
    //   是**静默错值**：`while i < 10 { i++; if i == 5 { continue }; s += i }`
    //   实测 s=55（应为 50），而套件当时 359 项全绿 —— 因为 `continue` 的用例
    //   （test_control_flow / test_for）全都在 `for` 里，没有一例在 `while` 里。
    //   回填目标 = 回边那次条件重测（语义等价于"跳回循环头重测"）。
    for (int i = 0; i < node->ctx.continue_count; i++) {
        patch_jmp_to(gen, node->ctx.continue_jumps[i], back_pos);
    }

    // patch break 跳转
    if (jmp_end >= 0) patch_jmp(gen, jmp_end);
    patch_chain_jumps(gen, chain_end, chain_end_n);   // ⑤-ae：入口各侧的"假则跳出"
    for (int i = 0; i < node->ctx.break_count; i++) {
        patch_jmp(gen, node->ctx.break_jumps[i]);
    }

    // 弹出循环上下文
    gen->loop_head = node->prev;
    loop_ctx_dispose(&node->ctx);
    free(node);
    gen->loop_count--;
}

// ============================================================================
// for
// ============================================================================

static void gen_for(CodeGen* gen, Ast* ast) {
    Ast* end_expr = ast->u.for_.end;

    // --- 判断是"容器迭代"还是"数值区间" ---
    // 无 start、有循环变量，且被遍历对象不是数字时按容器迭代处理。
    // ① 以**类型推断**为主（比栈式更准）：`var x = 10; for x to i` 推断出 INT ⇒ 数值区间，
    //    栈式只看符号 type_kind（TYPE_INFER）会误判成迭代；
    // ② 推断拿不准时按**变量类表达式 → 保守迭代**（与栈式 gen_for 的 is_var_expr 分支同口径，
    //    见 D:\CLeno\Leno 的 codegen_utils.c 注释：属性/字段访问 `d.statements` 也算）。
    //    ⚠ 判错的代价不对称：把**容器**当数值上界 ⇒ FOR_PREP 的 value_to_double(容器)=0
    //    ⇒ 循环体一次都不进（**静默**错值，minilang 例子整段不执行就是这么来的）；
    //    反过来数字被当容器，OP_LEN(数字)=0 同样直观。总之不能靠"猜"。
    int is_iter = 0;
    if (!ast->u.for_.start && ast->u.for_.var_name) {
        TypeInfo* et = infer_expr_type(gen->sem, end_expr);
        TypeKind ek = et ? et->kind : TYPE_UNKNOWN;
        if (et) type_free(et);
        if (ek == TYPE_STRING || ek == TYPE_ARRAY || ek == TYPE_DICT || ek == TYPE_STRUCT) {
            is_iter = 1;                       // 明确是容器 ⇒ 迭代
        } else if (ek == TYPE_INT || ek == TYPE_FLOAT) {
            is_iter = 0;                       // 明确是数字 ⇒ 数值区间
        } else if (is_string_expr(end_expr) || is_array_expr(end_expr) || is_dict_expr(end_expr)) {
            is_iter = 1;                       // 字面量容器 ⇒ 迭代
        } else if (is_var_expr(end_expr)) {
            // 变量 / 属性访问 / 索引 / 模块成员：只有**能证明是数字**（符号 type_kind 明确为
            // INT/FLOAT）才走数值区间，否则保守按迭代（栈式同此）。
            if (end_expr->kind == AST_VAR) {
                TypeKind vt = end_expr->u.var.ref.type_kind;
                is_iter = !(vt == TYPE_INT || vt == TYPE_FLOAT);
            } else {
                is_iter = 1;
            }
        }
        // 其余（数字字面量 / 调用 / 未知表达式）按数值区间循环处理：
        // `for 10 to i` 是 0..9，不能当容器遍历。
    }
    if (is_iter) { gen_for_iter(gen, ast); return; }

    // --- 数值区间循环（照栈式：四个独立 slot，用 8 字节 FOR_PREP/FOR_LOOP）---
    int loop_var_slot = ast->u.for_.loop_var_index;
    int end_slot = ast->u.for_.end_index;
    int step_slot = ast->u.for_.step_index;
    int start_slot = ast->u.for_.start_index;
    int counter_slot = ast->u.for_.counter_index;

    // 这些槽位本身就是寄存器号，先把高水位抬到它们之上
    int mx = loop_var_slot;
    if (end_slot > mx) mx = end_slot;
    if (step_slot > mx) mx = step_slot;
    if (start_slot > mx) mx = start_slot;
    if (counter_slot > mx) mx = counter_slot;
    if (mx + 1 > gen->next_reg) gen->next_reg = mx + 1;
    if (gen->next_reg > gen->max_reg) gen->max_reg = gen->next_reg;

    // ★ 2026-10-03：起始/步长是**小整数字面量**（含缺省：起始 0 / 步长 1）时不再发 LOADI，
    //   而是把立即数编进 FOR_PREP / FOR_LOOP 的字段（flags 位标记，格式见 leno_vm.h）——
    //   每进一次循环省 2 条派发（`for N` 4 条 → 2 条、`for 1 {}` 4 条 → 2 条）。
    //   被调函数里的小循环每次调用都要重跑这几条 ⇒ 对"短循环 × 海量调用"最划算。
    //   范围取 int8（-128..127）：0 / 1 / -1 这些常见写法全覆盖；超范围原样回落槽位形式。
    //   ⚠ 立即数形式下 A/C 字段**不再是槽位号**，所以 VM 侧那两个槽位越界检查要按 flags 跳过；
    //     步长槽位也不再被 FOR_LOOP 读取（它同样带 flags）⇒ 不写它是对的。
    //   ⚠ 高水位记账在上面（用语义分配的槽位）已经做完，这里改的是"发射形式"，不影响 local_count ✓
    int start_imm_val = 0, step_imm_val = 1;
    int for_flags = 0;
    if (ast->u.for_.start) {
        Ast* se = ast->u.for_.start;
        if (se->kind == AST_NUM && !se->u.num.is_float && !se->u.num.is_bigint &&
            se->u.num.value >= -128.0 && se->u.num.value <= 127.0) {
            start_imm_val = (int)se->u.num.value;
            for_flags |= 1;                      // bit0：A 字段是 int8 立即数
        } else {
            gen_expr_to(gen, se, start_slot);
        }
    } else {
        for_flags |= 1;                          // 无 start ⇒ 立即数 0
    }
    gen_expr_to(gen, ast->u.for_.end, end_slot);
    if (ast->u.for_.step) {
        Ast* st = ast->u.for_.step;
        if (st->kind == AST_NUM && !st->u.num.is_float && !st->u.num.is_bigint &&
            st->u.num.value >= -128.0 && st->u.num.value <= 127.0) {
            step_imm_val = (int)st->u.num.value;
            for_flags |= 2;                      // bit1：C 字段是 int8 立即数（槽位照旧存在）
        } else {
            gen_expr_to(gen, st, step_slot);
        }
    } else {
        for_flags |= 2;                          // 无 step ⇒ 立即数 1
    }

    int has_loop_var = ast->u.for_.var_name != NULL;
    int var_slot = has_loop_var ? loop_var_slot : counter_slot;
    int inclusive = ast->u.for_.inclusive ? 1 : 0;

    LoopContextNode* node = (LoopContextNode*)malloc(sizeof(LoopContextNode));
    node->prev = gen->loop_head;
    loop_ctx_init(&node->ctx);
    node->ctx.finally_depth = gen->finally_depth;   // 建循环时的 finally 深度（见 AST_BREAK/CONTINUE）
    node->ctx.loop_depth = gen->loop_count;         // 建循环时的外层循环数（见 AST_BREAK 的 try-finally）
    node->ctx.continue_target = 0;
    node->ctx.is_switch = 0;
    gen->loop_head = node;
    gen->loop_count++;

    // OP_FOR_PREP: op + A(起始：槽位 或 int8 立即数) + B(end 槽位) + C(步长：槽位 或 int8 立即数)
    //              + [var_slot, inclusive, sBx16, step_slot, flags] = 10 字节
    //   step_slot 始终写进去：立即数形式下由 VM 在**入口**把它物化进该槽
    //   ⇒ FOR_LOOP 照旧每轮读槽，回边一行都不用改（见 leno_vm.h 的格式说明）
    int prep_pos = gen->chunk->len;
    reg_encode_iABC(gen->chunk, OP_FOR_PREP,
                    (for_flags & 1) ? start_imm_val : start_slot, end_slot,
                    (for_flags & 2) ? step_imm_val : step_slot, ast->line);
    chunk_write(gen->chunk, (uint8_t)(var_slot & 0xFF), ast->line);
    chunk_write(gen->chunk, (uint8_t)inclusive, ast->line);
    chunk_write(gen->chunk, 0, ast->line);
    chunk_write(gen->chunk, 0, ast->line);
    chunk_write(gen->chunk, (uint8_t)(step_slot & 0xFF), ast->line);
    chunk_write(gen->chunk, (uint8_t)for_flags, ast->line);

    int body_start = gen->chunk->len;

    if (ast->u.for_.body) gen_stmt(gen, ast->u.for_.body);

    // OP_FOR_LOOP: op + var + step(槽位) + end(= 计数槽) + [inclusive, pad, sBx16] = 8 字节
    //   ★ 本指令**保持 8 字节、回边零改动**：步长立即数由 FOR_PREP 在入口物化进槽
    int loop_insn = gen->chunk->len;
    reg_encode_iABC(gen->chunk, OP_FOR_LOOP, var_slot, step_slot, end_slot, ast->line);
    chunk_write(gen->chunk, (uint8_t)inclusive, ast->line);
    chunk_write(gen->chunk, 0, ast->line);
    chunk_write(gen->chunk, 0, ast->line);
    chunk_write(gen->chunk, 0, ast->line);
    // 回跳目标 = body_start（sBx 相对"下一条指令" = loop_insn + 8）
    patch_sbx_at(gen, loop_insn + 6, body_start - (loop_insn + 8));

    // continue → FOR_LOOP（先自增再判断）
    for (int i = 0; i < node->ctx.continue_count; i++) {
        patch_jmp_to(gen, node->ctx.continue_jumps[i], loop_insn);
    }

    // FOR_PREP 的前跳：初始条件不满足时跳过整个循环（本指令 10 字节）
    patch_sbx_at(gen, prep_pos + 6, gen->chunk->len - (prep_pos + 10));

    for (int i = 0; i < node->ctx.break_count; i++) {
        patch_jmp(gen, node->ctx.break_jumps[i]);
    }

    gen->loop_head = node->prev;
    loop_ctx_dispose(&node->ctx);
    free(node);
    gen->loop_count--;
}

// 容器迭代：for arr to v [, idx] / for "abc" to ch / for d to k, v
static void gen_for_iter(CodeGen* gen, Ast* ast) {
    int lv = ast->u.for_.loop_var_index;
    int iv = ast->u.for_.index_var_index;
    int obj_slot = ast->u.for_.end_index;      // 被遍历对象
    int idx_slot = ast->u.for_.counter_index;  // 运行时索引
    // ⚠ 只有真的写了索引变量（index_var_name 非空）才有 index_var_index；
    //   后者未分配时是脏值（0），按 >=0 判断会把索引写进别人的槽位。
    int has_idx_var = (ast->u.for_.index_var_name != NULL);

    int mx = obj_slot;
    if (idx_slot > mx) mx = idx_slot;
    if (lv > mx) mx = lv;
    if (has_idx_var && iv > mx) mx = iv;
    if (mx + 1 > gen->next_reg) gen->next_reg = mx + 1;
    if (gen->next_reg > gen->max_reg) gen->max_reg = gen->next_reg;

    gen_expr_to(gen, ast->u.for_.end, obj_slot);
    emit_loadi_to(gen, idx_slot, 0, ast->line);

    LoopContextNode* node = (LoopContextNode*)malloc(sizeof(LoopContextNode));
    node->prev = gen->loop_head;
    loop_ctx_init(&node->ctx);
    node->ctx.finally_depth = gen->finally_depth;   // 建循环时的 finally 深度（见 AST_BREAK/CONTINUE）
    node->ctx.loop_depth = gen->loop_count;         // 建循环时的外层循环数（见 AST_BREAK 的 try-finally）
    node->ctx.continue_target = 0;
    node->ctx.is_switch = 0;
    gen->loop_head = node;
    gen->loop_count++;

    // ★ 2026-11-26：**循环边界在进入时确定**（捕获一次 len 到寄存器）。
    //   此前用融合指令 OP_CMPJMP_ITER，它每次测试都**重读** len ⇒
    //     · `for a to v { a.add(x) }` 会"边加边遍历"（实测 5 项跑到 20 次，理论上停不下来）；
    //     · 别名 / 闭包捕获 / 线程 / FFI 里的增删同样能改变边界 —— 编译器看不到这些，
    //       只能靠**语义**兜住（这也是"不允许静默错误"的唯一可靠做法：不看是谁改的，只看长度）。
    //   现在：边界 = 进入时的 len；容器**变短**时 OP_ITER_GET 的越界检查会当场抛错
    //   （文案已补"遍历中容器被改短？"）⇒ 不再有静默的"跳过元素 / 边加边遍历"。
    //   代价：每次迭代多一条比较（原来融合指令内部也要读 len，差一条指令的量级）。
    int len_slot = reg_alloc(gen);
    reg_encode_iABC(gen->chunk, OP_LEN, len_slot, obj_slot, 0, ast->line);
    if (len_slot + 1 > gen->next_reg) gen->next_reg = len_slot + 1;
    if (gen->next_reg > gen->max_reg) gen->max_reg = gen->next_reg;

    // 入口测试：`idx < len(进入时的边界)` 为假则跳出
    int exit_pos = emit_cmpjmp(gen, OP_CMPJMP_LT, idx_slot, len_slot, /*is_imm*/0,
                               /*want_true*/0, ast->line);
    int body_start = gen->chunk->len;

    // 元素 / 键 → 循环变量
    //   第一个循环变量：数组/字符串 → 元素；dict/struct → 键（字段名）
    //   第二个循环变量：数组/字符串 → 下标；dict/struct → **值**（OP_ITER_GET_VALUE）
    //   （此前第二个变量一律当下标 ⇒ `for d to k, v` 的 v 拿到的是序号 ✗）
    if (ast->u.for_.var_name) {
        reg_encode_iABC(gen->chunk, OP_ITER_GET, lv, obj_slot, idx_slot, ast->line);
    }
    if (has_idx_var) {
        TypeInfo* ot = infer_expr_type(gen->sem, ast->u.for_.end);
        int is_kv_container = (ot && (ot->kind == TYPE_DICT || ot->kind == TYPE_STRUCT));
        if (ot) type_free(ot);
        if (is_kv_container) {
            reg_encode_iABC(gen->chunk, OP_ITER_GET_VALUE, iv, obj_slot, idx_slot, ast->line);
        } else {
            emit_mov(gen, iv, idx_slot, ast->line);
        }
    }

    if (ast->u.for_.body) gen_stmt(gen, ast->u.for_.body);

    // 回边：先自增索引、再测 `idx < 进入时的边界`，成立则跳回体首。
    //   ⚠ continue 跳到的是**自增那一条**（与旧融合指令 pre_inc 的位置一致）。
    int back_pos = gen->chunk->len;                  // continue 的回填目标（自增指令）
    emit_inc(gen, idx_slot, idx_slot, ast->line);
    int cmp_pos = gen->chunk->len;
    // ⚠ 尺寸闸门：比较指令的偏移是 16 位带偏置（±32767），超大循环体要回退，
    //   否则 patch_common 会报 T12 的编译期错误（宁可报错也不静默跳错）。
    if ((body_start - cmp_pos - 8) >= -32768) {
        emit_cmpjmp(gen, OP_CMPJMP_LT, idx_slot, len_slot, /*is_imm*/0,
                    /*want_true*/1, ast->line);
        patch_jmp_to(gen, cmp_pos, body_start);
    } else {
        // 超大循环体（>32KB 字节码）：回退成"比较 + 16 位条件跳过 + 24 位回跳"
        int cond = reg_alloc(gen);
        emit_lt(gen, cond, idx_slot, len_slot, ast->line);
        int jf = emit_jmp_if_false(gen, cond, ast->line);
        emit_loop(gen, body_start, ast->line);       // 24 位，安全
        patch_jmp(gen, jf);
        reg_free(gen, cond);
    }
    reg_free(gen, len_slot);

    patch_jmp(gen, exit_pos);

    for (int i = 0; i < node->ctx.continue_count; i++) {
        patch_jmp_to(gen, node->ctx.continue_jumps[i], back_pos);
    }
    for (int i = 0; i < node->ctx.break_count; i++) {
        patch_jmp(gen, node->ctx.break_jumps[i]);
    }

    gen->loop_head = node->prev;
    loop_ctx_dispose(&node->ctx);
    free(node);
    gen->loop_count--;
}

// ============================================================================
// switch
// ============================================================================

// switch：展开为"比较链 + 跳板 + 各 case 体"。
// 语义与栈式一致（常量 case 用相等比较，命中后执行对应 body 并跳出；
// 无命中走 default；body 之间不 fallthrough）。
// case is Type 模式匹配需要类型检查指令，见后续阶段。
// ============================================================================
// switch 的**二叉比较树**（2026-11-10，性能：大分支从 O(n) 降到 O(log n)）
// ----------------------------------------------------------------------------
// 动机（基准实测，300k 次调用，见 LenoDocsSrc/site/archive/性能_分支与枚举.html）：
//   线性链在 100 个 case、命中最后一个时是 66ms；同一场景 7 次比较就够。
// 做法：命中判定不变（还是 OP_CMPJMP_EQ），只是把"N 条平铺"改成"按值排序后的二分树"：
//   每个节点：`== v` ⇒ 跳到跳板；`< v` ⇒ 左子树；否则右子树。
//   落空自然落到后面的 miss_jump ⇒ **default / 出口逻辑一行不用改**。
// 没有新指令、不动字节码格式：全用既有的 OP_CMPJMP_EQ / OP_CMPJMP_LT（都带 16 位立即数）。
// ⚠ 只在"全是互不相同的整数字面量且主题是 int/enum"时用（判据见 gen_switch）；
//   有重复值时"第一个命中"是可观测语义，排序树会改变它 ⇒ 退回线性链。
// ============================================================================
typedef struct {
    int value;      // case 的字面量值
    int case_idx;   // 对应的 case 下标（回填跳板用）
} SwTreeLeaf;

// 递归发射 [lo, hi] 这棵子树。命中跳转登记进 hit_pos/hit_case（跳板区之后统一回填）。
static void emit_switch_tree(CodeGen* gen, int tmp, SwTreeLeaf* leaves, int lo, int hi, int line,
                             int** hit_pos, int** hit_case, int* cap, int* cnt) {
    if (lo > hi) return;
    int mid = lo + (hi - lo) / 2;
    int v = leaves[mid].value;

    // 比较值：fits int16 ⇒ 立即数（1 条指令够）；否则先装进寄存器再比。
    //   ⚠ 立即数范围按 codegen 的既有口径 **[-32767, 32767]**（AST_NUM 那边用的就是它，
    //     -32768 刻意不用）—— 树里若按 -32768 发，会和其它地方的编码口径不一致。
    int imm_ok = (v >= -32767 && v <= 32767);
    int vreg = -1;
    if (!imm_ok) {
        vreg = reg_alloc(gen);
        int cidx = make_constant(gen, val_int((int64_t)v));
        emit_loadk_to(gen, vreg, cidx, line);
    }

    // ① 相等 ⇒ 命中（跳到跳板）
    int jhit = emit_cmpjmp(gen, OP_CMPJMP_EQ, tmp, imm_ok ? v : vreg, imm_ok ? 1 : 0, 1, line);
    if (*cnt == *cap) {
        *cap *= 2;
        *hit_pos = (int*)realloc(*hit_pos, sizeof(int) * (size_t)(*cap));
        *hit_case = (int*)realloc(*hit_case, sizeof(int) * (size_t)(*cap));
    }
    (*hit_pos)[*cnt] = jhit;
    (*hit_case)[*cnt] = leaves[mid].case_idx;
    (*cnt)++;

    // ② tmp < v ⇒ 左子树；否则右子树
    int jl = emit_cmpjmp(gen, OP_CMPJMP_LT, tmp, imm_ok ? v : vreg, imm_ok ? 1 : 0, 1, line);
    if (vreg >= 0) reg_free(gen, vreg);   // 两条比较都已发出，临时寄存器可以还了
    int jr = emit_jmp(gen, line);

    patch_jmp_to(gen, jl, gen->chunk->len);
    emit_switch_tree(gen, tmp, leaves, lo, mid - 1, line, hit_pos, hit_case, cap, cnt);
    int jend = emit_jmp(gen, line);            // 左子树走完 ⇒ 跳过右子树
    patch_jmp_to(gen, jr, gen->chunk->len);
    emit_switch_tree(gen, tmp, leaves, mid + 1, hi, line, hit_pos, hit_case, cap, cnt);
    patch_jmp_to(gen, jend, gen->chunk->len);
}

// 用二叉比较树的最小 case 数。**这个数是量出来的，不是拍的**：
//   10 个 case：树 13ms / 线性 13ms（打平；命中靠前时树反而更慢）
//   16 个 case：树开始稳定赢
//   30 个 case：树 15ms / 线性 27ms
//   100 个 case：树 20ms / 线性 66ms
//   ⇒ 阈值取 16。低于它的 switch 继续走线性链（每条 case 一条融合比较，本来就很快）。
#define SW_TREE_MIN_CASES 16

static void gen_switch(CodeGen* gen, Ast* ast) {
    int n = ast->u.switch_.case_count;
    int has_default = ast->u.switch_.default_body != NULL;
    int line = ast->line;

    int tmp = reg_alloc(gen);
    gen_expr_to(gen, ast->u.switch_.expr, tmp);

    // 主题的静态类型（用于判断"字面量 case 能不能走融合比较"）
    TypeKind sw_kind = ast->u.switch_.expr && ast->u.switch_.expr->cached_type
                           ? ast->u.switch_.expr->cached_type->kind : TYPE_ANY;
    int sw_is_int = (sw_kind == TYPE_INT || sw_kind == TYPE_ENUM);

    // break 支持
    LoopContextNode* node = (LoopContextNode*)malloc(sizeof(LoopContextNode));
    node->prev = gen->loop_head;
    loop_ctx_init(&node->ctx);
    node->ctx.finally_depth = gen->finally_depth;   // 建循环时的 finally 深度（见 AST_BREAK/CONTINUE）
    node->ctx.loop_depth = gen->loop_count;         // 建循环时的外层循环数（见 AST_BREAK 的 try-finally）
    node->ctx.continue_target = 0;
    node->ctx.is_switch = 1;   // 只为 break 跳出 switch；continue 要继续向外找真正的循环
    gen->loop_head = node;
    gen->loop_count++;

    // --- 命中判定：大分支走二叉比较树，其余走线性链（命中就跳到对应跳板）---
    int cap = 8, cnt = 0;
    int* hit_pos = (int*)malloc(sizeof(int) * cap);
    int* hit_case = (int*)malloc(sizeof(int) * cap);

    // ★ 2026-11-10（性能）：能不能走树？四条判据，任何一条不满足就退回线性链——
    //   ① 主题静态类型是 int / enum（树用 OP_CMPJMP_EQ/LT 的整数立即数比较）
    //   ② 每个 case **恰好一个**值（`case 1, 2` 这种多值、`case 1 to 3` 区间都不进树）
    //   ③ 值都是整数字面量且落在 int32（更大的值退回线性链；
    //      int16 之外的**大值仍进树**，比较时把常量装进寄存器）
    //   ④ 值**互不相同**（有重复时"第一个命中"是可观测语义，排序会改掉它）
    //   ⑤ case 数 ≥ SW_TREE_MIN_CASES
    SwTreeLeaf* leaves = NULL;
    int leaf_n = 0;
    int use_tree = 0;
    if (sw_is_int && n >= SW_TREE_MIN_CASES) {
        int ok = 1;
        leaves = (SwTreeLeaf*)malloc(sizeof(SwTreeLeaf) * (size_t)n);
        for (int i = 0; ok && i < n; i++) {
            if (ast->u.switch_.cases[i].is_type_match) { ok = 0; break; }
            AstList* vl = &ast->u.switch_.cases[i].values;
            if (vl->count != 1) { ok = 0; break; }
            Ast* cv0 = vl->items[0];
            if (!cv0 || cv0->kind != AST_NUM ||
                cv0->u.num.is_float || cv0->u.num.is_bigint) { ok = 0; break; }
            // 超出 int32 的值退回线性链（树里按 int 存；int16 之外的**大值照样进树**，
            // 只是比较时先把常量装进寄存器 —— 见 emit_switch_tree 的 imm_ok）
            if (cv0->u.num.value < -2147483647.0 || cv0->u.num.value > 2147483647.0) { ok = 0; break; }
            leaves[leaf_n].value = (int)cv0->u.num.value;
            leaves[leaf_n].case_idx = i;
            leaf_n++;
        }
        // ④ 重复值 ⇒ 退回线性链
        for (int i = 0; ok && i < leaf_n; i++) {
            for (int j = 0; ok && j < i; j++) {
                if (leaves[i].value == leaves[j].value) ok = 0;
            }
        }
        if (ok && leaf_n >= SW_TREE_MIN_CASES) {
            // 按值升序排（插入排序：n 最多几百，且 case 值通常接近有序）
            for (int i = 1; i < leaf_n; i++) {
                SwTreeLeaf t = leaves[i];
                int j = i - 1;
                while (j >= 0 && leaves[j].value > t.value) {
                    leaves[j + 1] = leaves[j];
                    j--;
                }
                leaves[j + 1] = t;
            }
            use_tree = 1;
        }
        if (!use_tree) {
            free(leaves);
            leaves = NULL;
            leaf_n = 0;
        }
    }

    if (use_tree) {
        emit_switch_tree(gen, tmp, leaves, 0, leaf_n - 1, line,
                         &hit_pos, &hit_case, &cap, &cnt);
        free(leaves);
    }

    // use_tree 时这个循环不执行（0 次）：判定已经由上面的树发完了
    for (int i = 0; i < (use_tree ? 0 : n); i++) {
        // case is Type [,...]：类型匹配（任一命中即进入该 case）
        if (ast->u.switch_.cases[i].is_type_match) {
            int tcount = ast->u.switch_.cases[i].match_type_count;
            for (int k = 0; k < (tcount > 0 ? tcount : 1); k++) {
                TypeInfo* mt = (tcount > 0 && ast->u.switch_.cases[i].match_types)
                                   ? ast->u.switch_.cases[i].match_types[k]
                                   : ast->u.switch_.cases[i].match_type;
                // ★★ 2026-10-10 治本（上游 LenoSDL3「打包后窗口句柄下发静默失效」根因 ②）：
                //   把"本 case 收窄到哪些类型"记进 DCE 的**已引用类型** ✓
                //   为什么非记不可：合并写法 `case is A, B, C { c.m(...) }` 下变量收窄不出具体类型
                //   （等价 any ✓）⇒ 那条 `c.m(...)` 退化成**按名动态派发** ⇒ DCE 只知道
                //   "方法名 m 被通配引用、但不知道谁在用"✗ ⇒ 若 A/B/C 不计入已引用类型，
                //   它们的方法就被判死、写成 `<dce-cut>` 空桩（调用方拿到 null、**静默 no-op** ✗）。
                //   症状极难查：`.leno` 直跑/模块缓存都正常 ✓，**只有入口 .lenb / 打包**（唯一开
                //   DCE 的产物）才犯 ✓ —— 上游那次输入法候选框跑到窗口左上角就是这条 ✓。
                //   注：dce.c 那侧也把"名字通配"默认改成安全档了（见 resolve_wildcard_methods ✓），
                //   这里是**更精确**的那一半：知道类型 ⇒ 只留该类型的方法，不必全留 ✓
                if (mt && mt->struct_name) dce_note_type_ref(mt->struct_name);
                // 就地检查会覆盖 tmp：先复制一份到临时寄存器
                int tr = reg_alloc(gen);
                emit_mov(gen, tr, tmp, line);
                emit_type_check_to(gen, tr, mt, line);
                int jp = emit_jmp_if_true(gen, tr, line);
                if (cnt == cap) {
                    cap *= 2;
                    hit_pos = (int*)realloc(hit_pos, sizeof(int) * cap);
                    hit_case = (int*)realloc(hit_case, sizeof(int) * cap);
                }
                hit_pos[cnt] = jp;
                hit_case[cnt] = i;
                cnt++;
                reg_free(gen, tr);
            }
            continue;
        }
        AstList* vals = &ast->u.switch_.cases[i].values;
        for (int k = 0; k < vals->count; k++) {
            Ast* cv = vals->items[k];
            // ★ 2026-11-02（C4）：**区间 case** `case 1 to 3 { }`（闭区间）⇒
            //   `tmp >= lo` 且 `tmp <= hi` 才算命中。实现成两条"不满足就跳过"的跳转，
            //   跳过目标就是本 case 检查结束处（顺序生成，patch 到当前位置即可）。
            //   ⚠ 不能直接 `gen_expr_to(..., vr)` 再 `emit_eq` —— AST_RANGE 的值是一个
            //     Range 对象，跟 switch 值比相等永远不成立。
            if (cv->kind == AST_RANGE) {
                // ★ 2026-11-03（fuzz 发现）：**类型守卫**。
                //   区间比较用的是 `<` / `>`，而 Leno 的 `<` 对"string 比 int"是
                //   **运行期错误**（不是返回 false）⇒ `switch any { case 1 to 3 … }`
                //   遇到字符串值时直接崩在比较上（实测「操作数类型不可比较」）。
                //   先判"是不是数值"，不是就跳过本 case —— 语义上正好是
                //   "区间只对数值有意义"。
                int isnum = reg_alloc(gen);
                emit_is_num(gen, isnum, tmp, line);
                int s0 = emit_jmp_if_false(gen, isnum, line);   // 非数值 ⇒ 跳过本 case
                reg_free(gen, isnum);
                int lo = gen_expr(gen, cv->u.range.start);
                int hi = gen_expr(gen, cv->u.range.end);
                int cl = reg_alloc(gen);
                emit_lt(gen, cl, tmp, lo, line);              // tmp < lo ?
                int s1 = emit_jmp_if_true(gen, cl, line);     // 是 ⇒ 跳过本 case
                reg_free(gen, cl);
                int cg = reg_alloc(gen);
                emit_gt(gen, cg, tmp, hi, line);              // tmp > hi ?
                int s2 = emit_jmp_if_true(gen, cg, line);     // 是 ⇒ 跳过本 case
                reg_free(gen, cg);
                int jp = emit_jmp(gen, line);                 // 落在区间内 ⇒ 命中
                patch_jmp(gen, s1);
                patch_jmp(gen, s2);
                patch_jmp(gen, s0);                           // 非数值的跳过 也落到这里
                if (cnt == cap) {
                    cap *= 2;
                    hit_pos = (int*)realloc(hit_pos, sizeof(int) * cap);
                    hit_case = (int*)realloc(hit_case, sizeof(int) * cap);
                }
                hit_pos[cnt] = jp;
                hit_case[cnt] = i;
                cnt++;
                reg_free(gen, lo);
                reg_free(gen, hi);
                continue;
            }
            // ★ 2026-11-10（性能，基准实测后改）：**整数字面量 case 走融合比较**。
            //   老路径 = `LOADK vr` + `OP_EQ cr` + `OP_JMP_IF_TRUE`（3 条 12 字节）；
            //   融合的 `OP_CMPJMP_EQ`（T31，`if a == 3` 早就在用）只要 **1 条 8 字节**。
            //   基准（300k 次调用、30 个 case、命中最后一个）：50ms → 见 docs 的性能小节。
            //   ⚠ 只在"主题静态类型是 int/enum"且字面量落在 int16 内时才发 ——
            //     `OP_CMPJMP_EQ` 的立即数是 16 位，且它只对 int 语义等价（string/float 要原路径）。
            {
                int is_int_imm = (cv->kind == AST_NUM && !cv->u.num.is_float &&
                                  !cv->u.num.is_bigint &&
                                  cv->u.num.value >= -32768 && cv->u.num.value <= 32767);
                if (is_int_imm && sw_is_int) {
                    int jp2 = emit_cmpjmp(gen, OP_CMPJMP_EQ, tmp, (int)cv->u.num.value, 1, 1, line);
                    if (cnt == cap) {
                        cap *= 2;
                        hit_pos = (int*)realloc(hit_pos, sizeof(int) * cap);
                        hit_case = (int*)realloc(hit_case, sizeof(int) * cap);
                    }
                    hit_pos[cnt] = jp2;
                    hit_case[cnt] = i;
                    cnt++;
                    continue;
                }
            }
            int vr = reg_alloc(gen);
            gen_expr_to(gen, cv, vr);
            int cr = reg_alloc(gen);
            emit_eq(gen, cr, tmp, vr, line);
            int jp = emit_jmp_if_true(gen, cr, line);
            if (cnt == cap) {
                cap *= 2;
                hit_pos = (int*)realloc(hit_pos, sizeof(int) * cap);
                hit_case = (int*)realloc(hit_case, sizeof(int) * cap);
            }
            hit_pos[cnt] = jp;
            hit_case[cnt] = i;
            cnt++;
            reg_free(gen, cr);
            reg_free(gen, vr);
        }
    }

    // 全部未命中
    int miss_jump = emit_jmp(gen, line);

    // --- 跳板区（连续的无条件跳转）---
    int* pad_pos = (int*)malloc(sizeof(int) * (n > 0 ? n : 1));
    for (int i = 0; i < n; i++) {
        pad_pos[i] = gen->chunk->len;
        emit_jmp(gen, line);
    }
    for (int i = 0; i < cnt; i++) {
        patch_jmp_to(gen, hit_pos[i], pad_pos[hit_case[i]]);
    }

    // --- 各 case 体 ---
    int* body_end_jumps = (int*)malloc(sizeof(int) * (n > 0 ? n : 1));
    for (int i = 0; i < n; i++) {
        int here = gen->chunk->len;
        patch_jmp_to(gen, pad_pos[i], here);

        // `case is T => name`：匹配成功（正好跳到这里）后把 switch 表达式的值
        // 绑定到新局部变量。switch 表达式的值一直保存在 tmp 里（函数末尾才回收），
        // 所以这里直接 MOV 即可。
        if (ast->u.switch_.cases[i].guard_bind_var &&
            ast->u.switch_.cases[i].guard_bind_index >= 0) {
            int slot = ast->u.switch_.cases[i].guard_bind_index;
            if (slot >= gen->next_reg) {
                gen->next_reg = slot + 1;
                if (gen->next_reg > gen->max_reg) gen->max_reg = gen->next_reg;
            }
            if (slot != tmp) emit_mov(gen, slot, tmp, line);
        }

        // `case is Point(x, y)` 的解构：从匹配到的值里按字段名取出各分量
        {
            int dc = ast->u.switch_.cases[i].destructure_count;
            int* dindices = ast->u.switch_.cases[i].destructure_indices;
            char** dfields = ast->u.switch_.cases[i].destructure_field_names;
            for (int k = 0; k < dc && dindices && dfields; k++) {
                int slot = dindices[k];
                const char* fname = dfields[k];
                if (slot < 0 || !fname) continue;
                if (slot >= gen->next_reg) {
                    gen->next_reg = slot + 1;
                    if (gen->next_reg > gen->max_reg) gen->max_reg = gen->next_reg;
                }
                int ireg = reg_alloc(gen);
                int c = make_constant(gen, val_obj((Object*)str_copy(fname, (int)strlen(fname))));
                emit_loadk_to(gen, ireg, c, line);
                reg_encode_iABC(gen->chunk, OP_INDEX, slot, tmp, ireg, line);
                reg_free(gen, ireg);
            }
        }

        // ★★ 2026-10-10 治本（配合 dce.c）：**合并 `case is A, B` 的 case 体内**，
        //   按名的方法调用除了记"精确 (A, 方法名)"之外，还要**再按名字通配记一次** ✓
        //   为什么：语义侧只把 scrutinee 收窄成**第一个**类型（visit_control.inc:786 ✓）
        //   ⇒ 精确引用只覆盖 A ✗，而 B 也可能收到这次派发 ⇒ B 的同名方法被判死、
        //   写成空桩 ⇒ 调用方**静默 no-op** ✗（只有入口 .lenb / 打包才犯 ✓）。
        //   本处同时把 case 里的每个类型记为"已引用类型"（见上面 emit_type_check 那段 ✓）
        //   ⇒ 通配名 + 类型被引用 ⇒ 这些类型的方法正确保活 ✓（精度不塌：只放行这几个类型 ✓）
        int _mtc = ast->u.switch_.cases[i].match_type_count;
        int _multi = ast->u.switch_.cases[i].is_type_match && _mtc > 1;
        if (_multi) dce_enter_multitype_case();
        if (ast->u.switch_.cases[i].body) gen_stmt(gen, ast->u.switch_.cases[i].body);
        if (_multi) dce_leave_multitype_case();
        body_end_jumps[i] = emit_jmp(gen, line);   // 不 fallthrough
    }

    // --- default ---
    int default_pos = gen->chunk->len;
    if (has_default) {
        gen_stmt(gen, ast->u.switch_.default_body);
    }

    int end_pos = gen->chunk->len;
    patch_jmp_to(gen, miss_jump, has_default ? default_pos : end_pos);
    for (int i = 0; i < n; i++) patch_jmp(gen, body_end_jumps[i]);
    for (int i = 0; i < node->ctx.break_count; i++) patch_jmp(gen, node->ctx.break_jumps[i]);

    gen->loop_head = node->prev;
    loop_ctx_dispose(&node->ctx);
    free(node);
    gen->loop_count--;

    reg_free(gen, tmp);
    free(hit_pos);
    free(hit_case);
    free(pad_pos);
    free(body_end_jumps);
}

// ============================================================================
// return
// ============================================================================

// 返回值按**声明类型**规范化（C1）
// ----------------------------------------------------------------------------
// `func f(): float { return 1 }` 此前返回值完全不 CAST ⇒ 运行期拿到 int：
//   `type(f())` = "int"、`f() / 2` 走 int 除法得 0（应为 0.5）；
// 跨模块调用同样错（调用点只信声明类型，值本身是 int）。（历史：栈式侧同样如此，
// 属当时的共有缺口 —— 栈式已弃用，本处已是唯一实现，改这里即可 ✓）
// 口径与变量声明 / 赋值完全一致（emit_cast_for_target）：只对 int/float/string 目标插 CAST；
// 构造函数（func StructName() 返回 self）与多返回值不走这里。
static void emit_cast_for_return(CodeGen* gen, Ast* ret_ast, int reg, int line) {
    if (!ret_ast) return;
    Ast* fn = gen->current_func_ast;
    if (!fn || fn->kind != AST_FUNC_DEF) return;
    if (fn->u.func.is_ctor) return;
    TypeInfo* rt = fn->u.func.return_type;
    if (!rt) return;
    emit_cast_for_target(gen, rt->kind, ret_ast, reg, line);
    // ★ 2026-11-11（奇葩组合压测）：返回 `Ptr[T]` 时补发 element_type 标注。
    //   否则 `func makeBuf(n): Ptr[u8] { return ffi.malloc(n) }` + `var b = makeBuf(8)`
    //   拿到的是**裸 Ptr**（裸 void* 自身不带元素类型）⇒ `b[0]` 报
    //   「write_at 需要 Ptr[T] 类型指针」—— 而写成 `Ptr[u8] b = makeBuf(8)` 就正常，
    //   两条写法只差一个标注。标注点与 var_decl / 变量赋值同源（都是"值落到一个
    //   静态类型已知的位置"）。
    if (rt->kind == TYPE_PTR_GENERIC && rt->element_type) {
        emit_ptr_elem_annotation(gen, reg, rt->element_type, line);
    }
}

// ★ 2026-12-04（压测）：当前函数的声明返回类型（供 "return 容器字面量" 带类型生成）。
//   没有声明/构造/析构 ⇒ NULL（调用方退回普通 gen_expr_to）。
static TypeInfo* current_return_type(CodeGen* gen) {
    Ast* fn = gen->current_func_ast;
    if (!fn || fn->kind != AST_FUNC_DEF) return NULL;
    if (fn->u.func.is_ctor) return NULL;
    return fn->u.func.return_type;
}

// 本次 return 是否需要按声明类型插 CAST（判据与 emit_cast_for_return 完全一致）
static int return_cast_needed(CodeGen* gen, Ast* ret_ast) {
    if (!ret_ast) return 0;
    Ast* fn = gen->current_func_ast;
    if (!fn || fn->kind != AST_FUNC_DEF) return 0;
    if (fn->u.func.is_ctor) return 0;
    TypeInfo* rt = fn->u.func.return_type;
    if (!rt) return 0;
    // ★ 2026-11-11（压测）：返回 `Ptr[T]` 时**必须**走临时寄存器 —— 补发的
    //   OP_SET_PTR_ELEM_TYPE 是就地改对象字段，直接落在变量寄存器上会改掉那个
    //   变量本身的 element_type（`return q` 之后 q 被别人当别的元素类型用就错了）。
    if (rt->kind == TYPE_PTR_GENERIC && rt->element_type) return 1;
    return assign_cast_needed(gen, rt->kind, ret_ast);
}

static void gen_return(CodeGen* gen, Ast* ast) {
    // ★ 2026-11-16：**多返回值转发** —— `return 另一个多返回函数()`（`fwd` 只是把 `src` 的结果交出去）。
    //   语义层此前把它拦下了（详见 type.c 里两侧 TYPE_MULTI_RET 的分支）；
    //   这里补生成：与 var 解构声明**同一套准备函数**（AST_CALL → gen_call_multi，
    //   跨模块 AST_MODULE_CALL → gen_module_call_prep + emit_call）⇒ 结果落在连续寄存器，
    //   再发 RETURN_MULTI（B = 个数）。这样转发和手写 `return a, b, c` 是**同一形态**的字节码 ✓
    //   ⚠ 必须排在"带析构"分支之前：多返回值没有"单个返回值寄存器"可存 ✓
    {
        TypeInfo* mrt = ast->u.ret ? ast->u.ret->cached_type : NULL;
        TypeInfo* frt = NULL;                        // 本函数**声明**的返回类型
        if (gen->current_func_ast && gen->current_func_ast->kind == AST_FUNC_DEF) {
            frt = gen->current_func_ast->u.func.return_type;
        }
        // ⚠ 只有"**声明也是多返回值**"才走这条路 ✗ 否则会把 `int f() { return two() }`
        //   也生成成返回两个值（语义层的规定是"非解构上下文退化成第一个值"）✓
        if (mrt && mrt->kind == TYPE_MULTI_RET && mrt->param_count > 0 &&
            frt && frt->kind == TYPE_MULTI_RET && frt->param_count == mrt->param_count &&
            (ast->u.ret->kind == AST_CALL || ast->u.ret->kind == AST_MODULE_CALL)) {
            int n = mrt->param_count;
            int base = -1;
            if (ast->u.ret->kind == AST_CALL) {
                base = gen_call_multi(gen, ast->u.ret, n, ast->line);
            } else {
                int expected = 0;
                base = gen_module_call_prep(gen, ast->u.ret, n, &expected);
                emit_call(gen, base, expected, n, ast->line);
            }
            if (base >= 0) {
                int count_reg = reg_alloc(gen);
                emit_loadi_to(gen, count_reg, n, ast->line);
                // 有析构的局部变量：结果已经在连续寄存器里（不涉及局部槽位）⇒ 直接析构再交值 ✓
                if (gen->dtor_count > 0) emit_dtors_from(gen, 0, ast->line, -1);
                emit_return_multi(gen, base, count_reg, ast->line);
                reg_free(gen, count_reg);
                reg_free_block(gen, base);
                return;
            }
        }
    }

    // 有带析构的局部变量：先把返回值存进临时寄存器 → 逆序析构 → 再 RETURN。
    //   （先析构会把返回值本身销毁 ✗）
    if (gen->dtor_count > 0) {
        int r = reg_alloc(gen);
        if (ast->u.ret) {
            // ★ 2026-12-04（压测）：`return [true]`（返回类型 Array[int]）也要逐元素转换
            cg_gen_typed_initializer(gen, ast->u.ret, r, current_return_type(gen));
            emit_cast_for_return(gen, ast->u.ret, r, ast->line);   // C1
        } else {
            emit_loadnil_to(gen, r, ast->line);
        }
        int nrvo_skip = -1;
        if (ast->u.ret && ast->u.ret->kind == AST_VAR) {
            SymRef* rref = &ast->u.ret->u.var.ref;
            if (rref->kind == SYM_LOCAL || rref->kind == SYM_PARAM) nrvo_skip = rref->index;
        }
        emit_dtors_from(gen, 0, ast->line, nrvo_skip);
        emit_return(gen, r, 1, ast->line);
        reg_free(gen, r);
        return;
    }

    if (ast->u.ret) {
        // ★ `return <普通局部变量/参数>` 且**不需要 CAST** 时，直接返回变量所在寄存器
        //   （RETURN 的 A 可以是任意寄存器），省掉一次"搬进临时寄存器"的 MOV ——
        //   fib 基例 `return n` 就是这一条。
        //   ⚠ 只有不需要 CAST 才能省：CAST 是**就地**转换，会顺手改掉变量槽
        //     （return 之后若还要跑 finally 块就会读到被改过的值）。
        //   ⚠ 变量寄存器不能 reg_free（它是活着的槽，释放掉会被分配器当临时寄存器复用）。
        int r;
        int r_is_temp = 1;
        int direct = -1;
        if (ast->u.ret->kind == AST_VAR) {
            SymRef* vr = &ast->u.ret->u.var.ref;
            if ((vr->kind == SYM_LOCAL || vr->kind == SYM_PARAM) && vr->index >= 0) {
                direct = vr->index;
            }
        }
        if (direct >= 0 && !return_cast_needed(gen, ast->u.ret)) {
            r = direct;
            r_is_temp = 0;
        } else {
            // ★ 2026-10-03（T30）：其余取值也要**直落返回寄存器**，不先落临时再搬。
            //   原路径 `r = gen_expr(...)` 选一个临时寄存器 ⇒ 紧跟一条 `MOV r_ret, tmp`
            //   （dump 实证：`hit()` 里 4 处 `return new Hit(...)` 都是
            //   `STRUCT_INIT A=17` + `MOV A=15 B=17`，而 `hit` 是 Phase B 的 3M 次调用）。
            //   这条与**本函数上面那段"带析构"路径**（`reg_alloc + gen_expr_to`）**逐字同口径** ✓
            //   —— 之前只有那条路径这么写，等于同一件事两套写法、其中一套白搬一条 MOV ✗。
            //   `gen_expr_to` 自己处理"需要相邻寄存器"的值（如调用：实参要在 A+1..）
            //   ⇒ 不能直落的它内部会退回"临时 + MOV"，语义不变 ✓（构造/字面量/算术
            //   这些只吃 A 字段的值则直接落进返回寄存器 ✓）。
            r = reg_alloc(gen);
            // ★ 2026-12-04（压测）：`return [true]` 按声明返回类型逐元素转换
            cg_gen_typed_initializer(gen, ast->u.ret, r, current_return_type(gen));
        }
        emit_cast_for_return(gen, ast->u.ret, r, ast->line);   // C1：返回值按声明类型规范化
        emit_return(gen, r, 1, ast->line);
        if (r_is_temp) reg_free(gen, r);
    } else {
        // 裸 `return`（无返回值）：与「LOADNIL + RETURN(1)」同结果（nresults==0 时
        // OP_RETURN 直接返回 null），省掉一条指令。reg_alloc 保留以维持 max_reg 记账。
        int r = reg_alloc(gen);
        emit_return(gen, r, 0, ast->line);
        reg_free(gen, r);
    }
}

static void gen_return_multi(CodeGen* gen, Ast* ast) {
    // 多值返回：求值每个返回值到连续寄存器
    int count = ast->u.ret_multi.count;
    if (count == 0) {
        int r = reg_alloc(gen);
        emit_loadnil_to(gen, r, ast->line);
        emit_return(gen, r, 1, ast->line);
        reg_free(gen, r);
        return;
    }

    // 结果区必须连号：整块分配 base .. base+count-1，count 寄存器紧随其后
    int base = reg_alloc_block(gen, count + 1);
    for (int i = 0; i < count; i++) {
        gen_expr_to(gen, ast->u.ret_multi.exprs[i], base + i);
    }

    // RETURN_MULTI: A = base, B = count_reg
    int count_reg = base + count;
    emit_loadi_to(gen, count_reg, count, ast->line);

    if (gen->dtor_count > 0) {
        int nrvo_skip[16];
        int nrvo_count = 0;
        for (int j = 0; j < count && j < 16; j++) {
            Ast* e = ast->u.ret_multi.exprs[j];
            if (e && e->kind == AST_VAR) {
                SymRef* rref = &e->u.var.ref;
                if (rref->kind == SYM_LOCAL || rref->kind == SYM_PARAM) nrvo_skip[nrvo_count++] = rref->index;
            }
        }
        for (int i = gen->dtor_count - 1; i >= 0; i--) {
            int slot = gen->dtor_entries[i].local_slot;
            int skip = 0;
            for (int j = 0; j < nrvo_count; j++) if (slot == nrvo_skip[j]) { skip = 1; break; }
            if (skip) continue;
            reg_encode_iABC(gen->chunk, OP_DTOR_LOCAL, slot, 0, 0, ast->line);
        }
    }

    emit_return_multi(gen, base, count_reg, ast->line);
    reg_free_block(gen, base);
}

// ============================================================================
// var_decl
// ============================================================================

// 声明类型要求"运行时类型标注"时，在值已写进 R[reg] 之后补发设置指令：
//   Ptr[u32] / Ptr[u8] …  → OP_SET_PTR_ELEM_TYPE（ffi.read_at/write_at 靠它算元素宽度）
//   face 类型（Speaker 等）→ OP_SET_DECLARED_FACE（type()/数组类型推断把实例当 face 看）
// ⚠ 照栈式 gen_var_decl 的做法（它在赋值前后各发一次）。寄存器式的这两条此前是**空实现**
//   且从未发射 ⇒ `Ptr[u32] p = ffi.malloc(20); ffi.write_at(p, 0, 10)` 直接抛
//   「write_at 需要 Ptr[T] 类型指针（如 Ptr[u32]），不支持无类型 Ptr」。
static void emit_decl_runtime_type(CodeGen* gen, int reg, TypeInfo* t, int line) {
    if (!t) return;
    if (t->kind == TYPE_PTR_GENERIC && t->element_type) {
        // 标量元素走紧凑版；复合元素（Ptr[Ptr[u8]] 等）走规格版（见唯一发射点）
        emit_ptr_elem_annotation(gen, reg, t->element_type, line);
    } else if (t->kind == TYPE_FACE && t->struct_name) {
        ObjString* face_name = str_copy(t->struct_name, (int)strlen(t->struct_name));
        int name_const = make_constant(gen, val_obj((Object*)face_name));
        reg_encode_iABx(gen->chunk, OP_SET_DECLARED_FACE, reg, name_const, line);
    }
}

// "声明了但没初始化"时的**类型默认值**（照栈式 gen_var_decl / gen_var_decl_module）：
//   Array[T] → 空数组、Dict → 空字典、其余 → null。
//   ⚠ 不能一律 null：`Array[int] res` + `res.add(x)` 是极常见写法，null 上调用方法
//   会直接抛「类型 object 上不存在方法 'add'」（实测 examples/type类型/
//   处理 非数值的健壮函数.leno；栈式同一段代码正常返回 [10]）。
static void emit_typed_default_to(CodeGen* gen, int dst, TypeInfo* t, int line) {
    if (t && t->kind == TYPE_ARRAY) {
        reg_encode_iABC(gen->chunk, OP_NEWARRAY, dst, 0, 0, line);   // A=dst C=元素个数(0)
        return;
    }
    if (t && t->kind == TYPE_DICT) {
        reg_encode_iABC(gen->chunk, OP_NEWDICT, dst, 0, 0, line);
        return;
    }
    emit_loadnil_to(gen, dst, line);
}

// const 声明 ⇒ 给初值对象打**只读**标记（OP_LOCK_REF，2026-10-24）。
//   为什么需要：编译期的 const 检查只认得"变量符号"⇒ `const A = [1,2]; tryMut(A)` 里
//   函数内的形参不是 const，照样改得动 ✗（round8 N14）。运行期打标后所有 mutator 都查它。
//   ⚠ 判据**从宽**：只跳过"确定是标量字面量"的几种（数字/字符串/bool/null），其余一律发 ——
//     宁可多一条 1 字节指令，也不要漏锁（漏了就是静默可变）。
//   ⚠ 对 null 初值也跳过：`const X = null` 没有对象。
static void emit_lock_if_const(CodeGen* gen, Ast* ast, int reg) {
    if (!ast->u.var_decl.is_const) return;
    Ast* init = ast->u.var_decl.init;
    if (!init) return;
    switch (init->kind) {
        case AST_NUM:
        case AST_STRING:
        case AST_BOOL:
        case AST_NULL:
            return;      // 标量/空值：没有对象可锁
        default:
            break;
    }
    reg_encode_iABx(gen->chunk, OP_LOCK_REF, reg, 0, ast->line);
}

static void gen_var_decl(CodeGen* gen, Ast* ast) {
    SymRef* ref = &ast->u.var_decl.ref;
    if (!ref->name) return;

    // 全局变量：值存 vm.globals[ref->index]，寄存器只做中转
    if (ref->kind == SYM_GLOBAL) {
        int r = reg_alloc(gen);
        if (ast->u.var_decl.init) {
            TypeInfo* gvt = ast->u.var_decl.type;
            cg_gen_typed_initializer(gen, ast->u.var_decl.init, r, gvt);
            // ★ 声明类型是 float/int/string 时同样要规范化（与下面的局部变量分支一致）。
            //   漏掉会让 `float g = 1` 在全局里**存成 int**：print 出 `1` 而不是 `1.0`，
            //   后续算术也走 int 语义 —— 静默错值（实测 examples/测试/export array or dict：
            //   `float val = m.mixedArr[0]` 打印 1、栈式打印 1.0）。
            if (gvt) emit_cast_for_target(gen, gvt->kind, ast->u.var_decl.init, r, ast->line);
        } else {
            emit_typed_default_to(gen, r, ast->u.var_decl.type, ast->line);
        }
        emit_lock_if_const(gen, ast, r);
        emit_decl_runtime_type(gen, r, ast->u.var_decl.type, ast->line);
        emit_defglobal(gen, r, ref->index, ast->line);
        reg_free(gen, r);
        return;
    }

    // 模块变量：值存 module->globals[ref->index]
    if (ref->kind == SYM_MODULE) {
        int r = reg_alloc(gen);
        if (ast->u.var_decl.init) {
            TypeInfo* mvt = ast->u.var_decl.type;   // 同上：模块变量也要 CAST
            cg_gen_typed_initializer(gen, ast->u.var_decl.init, r, mvt);
            if (mvt) emit_cast_for_target(gen, mvt->kind, ast->u.var_decl.init, r, ast->line);
        } else {
            emit_typed_default_to(gen, r, ast->u.var_decl.type, ast->line);
        }
        emit_lock_if_const(gen, ast, r);
        emit_decl_runtime_type(gen, r, ast->u.var_decl.type, ast->line);
        // ★ 2026-11-15：`thread_local var` ⇒ 发 OP_TLS_DECL（登记每线程槽位 + 写入本线程初值），
        //   而**不是** OP_SET_MODULE_VAR（那会写进全线程共享的 module->globals ✗）。
        //   之后所有读/写仍走 OP_GET/SET_MODULE_VAR —— VM 按 module->tls_slots 分流到本线程，
        //   所以复合赋值、自增、`m.x`（不导出）等既有路径全都自动正确 ✓
        if (ast->u.var_decl.is_thread_local) {
            reg_encode_iABx(gen->chunk, OP_TLS_DECL, r, ref->index, ast->line);
        } else {
            reg_encode_iABx(gen->chunk, OP_SET_MODULE_VAR, r, ref->index, ast->line);
        }
        reg_free(gen, r);
        return;
    }

    // 局部变量 / 参数：寄存器号 = ref->index（语义分析决定的固定槽位）
    int dst = ref->index;
    if (dst >= gen->next_reg) {
        gen->next_reg = dst + 1;
        if (gen->next_reg > gen->max_reg) gen->max_reg = gen->next_reg;
    }
    // ★ 这个槽位从此属于**变量**，绝不能再当临时寄存器发出去：空闲栈里若恰好留着
    //   同一个号（它曾经是临时寄存器），必须丢掉 —— 否则后续 reg_alloc 会把它发出去，
    //   把刚声明的变量就地覆盖（静默错值，比报错更难查）。
    //   （语义阶段的槽位计数器与 codegen 的 next_reg 各算各的，两者并不总是同步。）
    reg_prune_free_from(gen, dst);

    if (ast->u.var_decl.init) {
        TypeInfo* vt = ast->u.var_decl.type;
        cg_gen_typed_initializer(gen, ast->u.var_decl.init, dst, vt);
        if (vt) emit_cast_for_target(gen, vt->kind, ast->u.var_decl.init, dst, ast->line);
    } else {
        emit_typed_default_to(gen, dst, ast->u.var_decl.type, ast->line);
    }
    // Ptr[T] / face 的运行时类型标注（局部变量同样需要：ffi.read_at 等要靠它）
    emit_decl_runtime_type(gen, dst, ast->u.var_decl.type, ast->line);
    // ★ 2026-11-12：记下槽位的声明类型 —— 之后 `p = ffi.malloc(...)` 重新赋值时，
    //   补标注需要 element 的**完整类型**（cstruct 要类型名）。见 leno_codegen.h 的说明。
    if (dst >= 0 && dst < MAX_REG && ast->u.var_decl.type &&
        ast->u.var_decl.type->kind == TYPE_PTR_GENERIC) {
        gen->ptr_decl_local[dst] = ast->u.var_decl.type;
    }
    // ★ 2026-12-04：记下**每个**局部槽位的声明类型（容器写入处按元素类型补 CAST 用）
    if (dst >= 0 && dst < MAX_REG && ast->u.var_decl.type) {
        gen->decl_local_type[dst] = ast->u.var_decl.type;
    }
    emit_lock_if_const(gen, ast, dst);

    // 追踪带析构的 struct 局部变量：作用域结束 / return 时发 OP_DTOR_LOCAL。
    // ⚠ `var r = new Resource()` 的声明类型是 `var`（u.var_decl.type 不是 TYPE_STRUCT），
    //   必须回退到**初始化表达式的推断类型**，否则析构整类不触发 ✗
    TypeInfo* t = ast->u.var_decl.type;
    int is_struct_local = (t && t->kind == TYPE_STRUCT && t->struct_name);
    if (!is_struct_local && ast->u.var_decl.init) {
        TypeInfo* it = infer_expr_type(gen->sem, ast->u.var_decl.init);
        if (it && it->kind == TYPE_STRUCT && it->struct_name) is_struct_local = 1;
        if (it) type_free(it);
    }
    if (is_struct_local) {
        codegen_add_dtor_entry(gen, dst);
    }
}

// ============================================================================
// assign
// ============================================================================

// 取赋值目标的符号引用：语义分析把结果写在 assign.refs[i]（不是 targets[i]->u.var.ref）
static SymRef* assign_target_ref(Ast* ast, int i) {
    Ast* target = ast->u.assign.targets[i];
    if (ast->u.assign.refs && ast->u.assign.refs[i].name) {
        return &ast->u.assign.refs[i];
    }
    return &target->u.var.ref;
}

// 索引写该发哪条指令 + 立即数字段索引（out_field_idx，仅 OP_SET_FIELD 时有效）。
//   ① 接收者静态类型是 struct + 下标是**字符串字面量**且确实是该 struct 的字段 ⇒
//      OP_SET_FIELD（字段索引编译期定死）。理由与读路径**同源**（见 codegen_expr.c 的
//      struct 字段读分支）：`ps[i].y = 9` 这类非变量接收者的 `.name` 被解析器编成
//      `["name"]`，原先落通用 OP_INDEX_SET ⇒ 运行期逐字段 strcmp 线性扫。
//      ⚠ 只在 infer_field_type 解析出字段索引（≥0）时才走 ⇒ 方法名兜底路径不受影响。
//   ② 否则：接收者静态类型是 Array + 下标静态 int ⇒ 特化版 OP_INDEX_SET_ARRAY_INT
//      （**不限元素类型** —— 特化指令只依赖"接收者是数组 + 下标是 int"）。
//   ②b ★ 2026-10-03：接收者静态类型是 Dict + 下标静态 int ⇒ 特化版 OP_INDEX_SET_DICT_INT
//      （同精神：省掉运行期判型与 val_is_int；越界/洞/负数在 VM 里回退通用路径 ✓）
//   ③ 其余（推断不出类型）⇒ 通用 OP_INDEX_SET，行为不变。
//   infer_expr_type / infer_field_type 返回**新分配的副本**，调用方负责释放。
static OpCode index_set_op_for(CodeGen* gen, Ast* obj_ast, Ast* idx_ast, int* out_field_idx) {
    *out_field_idx = -1;
    TypeInfo* ot = obj_ast ? infer_expr_type(gen->sem, obj_ast) : NULL;
    TypeInfo* it = idx_ast ? infer_expr_type(gen->sem, idx_ast) : NULL;
    OpCode op = OP_INDEX_SET;
    if (ot && ot->kind == TYPE_STRUCT && idx_ast && idx_ast->kind == AST_STRING &&
        idx_ast->u.string.value && idx_ast->u.string.value[0]) {
        int fi = -1;
        TypeInfo* ft = infer_field_type(gen->sem, ot, idx_ast->u.string.value, &fi);
        if (ft) type_free(ft);
        if (fi >= 0) {
            dce_note_method_ref(NULL, idx_ast->u.string.value);   // 与读路径同口径，不省
            *out_field_idx = fi;
            op = OP_SET_FIELD;
        }
    }
    if (op == OP_INDEX_SET) {
        // ★ 2026-11-12/13：`Ptr[T]` 的 `p[i] = v` 特化（宽度编译期已知）——
        //   具体是 f32 / i32 / u8 由 ptr_index_set_op_for_kind 决定（读写共用一份映射）
        OpCode pop = (OpCode)-1;
        if (ot && ot->kind == TYPE_PTR_GENERIC && ot->element_type &&
            it && it->kind == TYPE_INT) {
            pop = ptr_index_set_op_for_kind(ot->element_type->kind);
        }
        int pspec = (pop != (OpCode)-1);
        int spec = (!pspec && ot && ot->kind == TYPE_ARRAY && ot->element_type &&
                    it && it->kind == TYPE_INT);
        if (pspec) {
            op = pop;
        } else if (spec) {
            op = OP_INDEX_SET_ARRAY_INT;
            // ★ 2026-10-03：下标是 **[0,255] 整数字面量** ⇒ 发立即数版 OP_INDEX_SET_ARRAY_IMM
            //   （对应读路径的 OP_INDEX_ARRAY_IMM）。动机：`a[0] = v` 原先要
            //   「OP_LOADI 装下标 + OP_INDEX_SET_ARRAY_INT」两条派发 ⇒ 白费一条整指令。
            //   判据与读路径 codegen_expr.c 的 idx_imm **逐字同口径**：AST_NUM、非 float、
            //   非 bigint、无符号落在 [0,255]（负字面量必然越界 ⇒ 两侧都不走立即数路径，
            //   与 Lua 5.5 `isCint()` 的 `l_castS2U(v) <= MAXARG_C` 一致）。
            if (idx_ast && idx_ast->kind == AST_NUM && !idx_ast->u.num.is_float &&
                !idx_ast->u.num.is_bigint) {
                double dv = idx_ast->u.num.value;
                if (dv >= 0.0 && dv <= 255.0 && dv == (double)(int)dv) {
                    op = OP_INDEX_SET_ARRAY_IMM;
                }
            }
        } else {
            // ★ 2026-10-03 字典特化（对齐读路径的 OP_INDEX_DICT_INT / 数组的 _ARRAY_INT）：
            //   接收者静态已知是 Dict、下标静态已知是 int ⇒ 发 OP_INDEX_SET_DICT_INT
            //   ⚠ `!ot->nullable` 同读路径：可空 Dict 运行期可能是 null，特化指令不做判型检查 ✗
            int dspec = (ot && ot->kind == TYPE_DICT && !ot->nullable && it && it->kind == TYPE_INT);
            if (dspec) op = OP_INDEX_SET_DICT_INT;
        }
    }
    if (ot) type_free(ot);
    if (it) type_free(it);
    return op;
}

// 索引赋值（裸 AST_INDEX_ASSIGN）：R[obj][R[idx]] = R[val]
//   dst >= 0 时把被赋的值也写入 dst（表达式位置）；dst < 0 表示语句位置（丢弃结果）
void gen_index_assign(CodeGen* gen, Ast* ast, int dst) {
    Ast* obj_ast = ast->u.index_assign.obj;
    Ast* idx_ast = ast->u.index_assign.index;
    Ast* val_ast = ast->u.index_assign.value;

    // ★ 2026-11-02（B1）：`obj[i] ?? = v` / `obj.f ?? = v` —— 读一次 → 判空 →
    //   只在 null 时求值 v 并写回。下标只求值一次（与下面的 c_arith 路径同一保证）。
    //   ⚠ 这里的"写回"放在条件跳转**内部**：非 null 时连写都不做（`??` 的短路口径）。
    if (ast->u.index_assign.op == TOK_COALESCE_ASSIGN) {
        int c_obj = gen_expr(gen, obj_ast);
        int c_idx = gen_expr(gen, idx_ast);
        int c_old = reg_alloc(gen);
        reg_encode_iABC(gen->chunk, OP_INDEX, c_old, c_obj, c_idx, ast->line);
        int isnull = reg_alloc(gen);
        emit_is_null(gen, isnull, c_old, ast->line);
        int skip = emit_jmp_if_false(gen, isnull, ast->line);   // 非 null ⇒ 跳过
        reg_free(gen, isnull);
        int c_val = gen_expr(gen, val_ast);
        if (c_val < 0) {
            c_val = reg_alloc(gen);
            emit_loadnil_to(gen, c_val, ast->line);
        }
        reg_encode_iABC(gen->chunk, OP_INDEX_SET, c_val, c_obj, c_idx, ast->line);
        emit_mov(gen, c_old, c_val, ast->line);   // 表达式位置的结果 = 写入后的值
        reg_free(gen, c_val);
        patch_jmp(gen, skip);
        if (dst >= 0 && dst != c_old) emit_mov(gen, dst, c_old, ast->line);
        reg_free(gen, c_old);
        reg_free(gen, c_idx);
        reg_free(gen, c_obj);
        return;
    }

    // 复合索引赋值 `arr[i] += v`：读-改-写，下标只求值一次。
    // 判据逐个 token 命中（index_assign 在 union 里，脱糖节点可能残留旧字节）
    int c_arith = -1;
    switch (ast->u.index_assign.op) {
        case TOK_PLUSEQ:   c_arith = OP_ADD;    break;
        case TOK_MINUSEQ:  c_arith = OP_SUB;    break;
        case TOK_STAREQ:   c_arith = OP_MUL;    break;
        case TOK_SLASHEQ:  c_arith = OP_DIV;    break;
        case TOK_MODEQ:    c_arith = OP_MOD;    break;
        case TOK_BITANDEQ: c_arith = OP_BITAND; break;
        case TOK_BITOREQ:  c_arith = OP_BITOR;  break;
        case TOK_BITXOREQ: c_arith = OP_BITXOR; break;
        case TOK_SHLEQ:    c_arith = OP_SHL;    break;
        case TOK_SHREQ:    c_arith = OP_SHR;    break;
        case TOK_USHREQ:   c_arith = OP_USHR;   break;
        default: break;
    }
    if (c_arith >= 0) {
        int c_obj = gen_expr(gen, obj_ast);
        int c_idx = gen_expr(gen, idx_ast);
        int c_old = reg_alloc(gen);
        reg_encode_iABC(gen->chunk, OP_INDEX, c_old, c_obj, c_idx, ast->line);
        int c_val = gen_expr(gen, val_ast);
        if (c_val < 0) {
            c_val = reg_alloc(gen);
            emit_loadnil_to(gen, c_val, ast->line);
        }
        int c_new = reg_alloc(gen);
        reg_encode_iABC(gen->chunk, (OpCode)c_arith, c_new, c_old, c_val, ast->line);
        reg_encode_iABC(gen->chunk, OP_INDEX_SET, c_new, c_obj, c_idx, ast->line);
        if (dst >= 0 && dst != c_new) emit_mov(gen, dst, c_new, ast->line);
        reg_free(gen, c_new);
        reg_free(gen, c_val);
        reg_free(gen, c_old);
        reg_free(gen, c_idx);
        reg_free(gen, c_obj);
        return;
    }
    // ★ 接收者 / 下标 / 值**直取变量自己的寄存器**（与读路径 AST_INDEX 同一手法）：
    //   原路径对三者各发一条 `gen_expr` ⇒ 各多一条 `OP_MOV`。而 `INDEX_SET A B C` 的
    //   A/B/C 本来就是任意寄存器 ⇒ 是可省的整条指令（实测排序基准的
    //   `arr[i] = arr[j]` 由 4 条降到 2 条、`arr[j] = temp` 由 4 条降到 1 条）。
    //   ⚠ 安全性（写路径比读路径多一条约束）：
    //     ① 读路径的论证照旧：OP_INDEX_SET 是"先读 R[A]/R[B]/R[C]，再写数组元素"，
    //        即使三者是同一个寄存器也安全（写的是数组内部，不是寄存器）；
    //     ② **新增约束**：值的求值发生在派发 INDEX_SET 之前 ⇒ 若右值会改写 obj/下标
    //        所绑的局部量，直取就会读到**新值**（`arr[i] = f()`，f 内改了 i）⇒
    //        必须先用 ast_may_write_slot 在编译期排除（见该函数说明）；
    //     ③ 值那一侧只对**裸变量**（AST_VAR）直取 —— 裸变量无副作用，天然满足 ②。
    int val_slot = direct_local_reg(val_ast);
    int obj_slot = direct_local_reg(obj_ast);
    int idx_slot = direct_local_reg(idx_ast);
    // 右值会改写 obj/下标 ⇒ 两者都必须先快照（退化为原路径），值那一侧同样处理
    int snap_needed = 0;
    if (obj_slot >= 0 && ast_may_write_slot(val_ast, obj_slot)) snap_needed = 1;
    if (idx_slot >= 0 && ast_may_write_slot(val_ast, idx_slot)) snap_needed = 1;
    if (snap_needed) { val_slot = -1; }

    int obj_reg, idx_reg = 0, val_reg, val_is_temp, idx_is_temp = 0, obj_is_temp = 0;
    // 先定"发哪条指令"：struct 字段写（`ps[i].y = 9`）时**下标不必求值**（字段索引编译期已知），
    // 与读路径的立即数下标同一手法（跳过求值就必须跳过释放）。
    // ★ 2026-11-11（P0）：`a[i].x = v`（cstruct 数组 + 字面量字段名）融合成 **一条**指令。
    //   原先 = `a[i]`（OP_INDEX，每次 **gc_alloc 一个视图对象**）+ OP_INDEX_SET 的字符串
    //   下标分支（再做一次字段名比较）。实测 20 万顶点 × 4 字段 **52 ms** vs 手写
    //   ffi.write_float 的 9 ms。根因与实测见 LenoDocsSrc/site/archive/密集数据与FFI能力评估_2026-11-11.html。
    //   判据与读路径（codegen_expr.c 的 AST_INDEX 分支）**逐条同源**：
    //     接收者是 `a[非字符串下标]` + `a[i]` 与 `a` 的静态类型都是 cstruct + 字段索引解析得出。
    //   求值顺序：arr、下标先求值，右值最后（与下面通用路径一致）；右值可能改写这两个
    //   槽位时先把它们搬进临时寄存器（口径同 snap_needed，见 1815 行那段说明）。
    if (obj_ast && obj_ast->kind == AST_INDEX && idx_ast && idx_ast->kind == AST_STRING &&
        idx_ast->u.string.value && idx_ast->u.string.value[0] &&
        obj_ast->u.index.obj && obj_ast->u.index.index &&
        obj_ast->u.index.index->kind != AST_STRING) {
        TypeInfo* et = infer_expr_type(gen->sem, obj_ast);
        TypeInfo* rt = infer_expr_type(gen->sem, obj_ast->u.index.obj);
        // ★ 2026-11-13：`Ptr[cstruct]` 也走这条融合指令（`p[i].x = v`）—— 明细见 VM 的
                    //   OP_CSTRUCT_ARR_SETF 里那段说明；判据只是"接收者静态类型是 cstruct 或 Ptr[cstruct]"。
                    int is_cs_arr = (et && et->kind == TYPE_CSTRUCT && rt &&
                                     (rt->kind == TYPE_CSTRUCT ||
                                      (rt->kind == TYPE_PTR_GENERIC && rt->element_type &&
                                       rt->element_type->kind == TYPE_CSTRUCT)));
        int cs_fi = -1;
        if (is_cs_arr) {
            TypeInfo* ft = infer_field_type(gen->sem, et, idx_ast->u.string.value, &cs_fi);
            if (ft) type_free(ft);
        }
        if (et) type_free(et);
        if (rt) type_free(rt);
        // ⚠ 排除「a 本身是字段访问」（`m[0].cols[1].x`）：`m[0].cols` 静态类型也是
        //   TYPE_CSTRUCT，但运行期是 OBJ_CSTRUCT_ARRAY_VIEW（数组字段视图）⇒ 融合指令
        //   会把 VIEW 当数组用（字段错位）。实测报「下标赋值: 对象不支持索引」。
        int cs_a_is_field = (obj_ast->u.index.obj->kind == AST_INDEX &&
                             obj_ast->u.index.obj->u.index.index &&
                             obj_ast->u.index.obj->u.index.index->kind == AST_STRING);
        if (is_cs_arr && cs_fi >= 0 && !cs_a_is_field) {
            Ast* cs_arr_ast = obj_ast->u.index.obj;
            Ast* cs_idx_ast = obj_ast->u.index.index;
            int cs_arr_slot = direct_local_reg(cs_arr_ast);
            int cs_idx_slot = direct_local_reg(cs_idx_ast);
            int cs_snap = 0;
            if (cs_arr_slot >= 0 && ast_may_write_slot(val_ast, cs_arr_slot)) cs_snap = 1;
            if (cs_idx_slot >= 0 && ast_may_write_slot(val_ast, cs_idx_slot)) cs_snap = 1;
            int cs_arr, cs_idx, cs_arr_tmp = 0, cs_idx_tmp = 0;
            if (cs_arr_slot >= 0 && !cs_snap) { cs_arr = cs_arr_slot; }
            else { cs_arr = gen_expr(gen, cs_arr_ast); cs_arr_tmp = 1; }
            if (cs_idx_slot >= 0 && !cs_snap) { cs_idx = cs_idx_slot; }
            else { cs_idx = gen_expr(gen, cs_idx_ast); cs_idx_tmp = 1; }
            int cs_val = direct_local_reg(val_ast);
            int cs_val_tmp = 0;
            if (cs_val < 0) {
                cs_val = val_ast ? gen_expr(gen, val_ast) : -1;
                cs_val_tmp = 1;
                if (cs_val < 0) {
                    cs_val = reg_alloc(gen);
                    emit_loadnil_to(gen, cs_val, ast->line);
                }
            }
            reg_encode_iABC(gen->chunk, OP_CSTRUCT_ARR_SETF, cs_val, cs_arr, cs_idx, ast->line);
            reg_encode_iAx(gen->chunk, OP_EXTRAARG, cs_fi, ast->line);
            if (dst >= 0 && dst != cs_val) emit_mov(gen, dst, cs_val, ast->line);
            if (cs_val_tmp) reg_free(gen, cs_val);
            if (cs_idx_tmp) reg_free(gen, cs_idx);
            if (cs_arr_tmp) reg_free(gen, cs_arr);
            return;
        }
    }
    int field_idx = -1;
    OpCode set_op = index_set_op_for(gen, obj_ast, idx_ast, &field_idx);
    // 立即数下标版同样**跳过下标求值**（与字段写同一手法：跳过求值就必须跳过释放 ——
    // 不分配 ⇒ idx_is_temp 保持 0 ⇒ 下面不会去 free 一个不属于本表达式的寄存器）
    int idx_skip = (set_op == OP_SET_FIELD || set_op == OP_INDEX_SET_ARRAY_IMM);
    if (obj_slot >= 0) { obj_reg = obj_slot; }
    else { obj_reg = obj_ast ? gen_expr(gen, obj_ast) : -1; obj_is_temp = (obj_reg >= 0); }
    if (idx_skip) { /* 字段索引已定死，不发 LOADK */ }
    else if (idx_slot >= 0) { idx_reg = idx_slot; }
    else { idx_reg = idx_ast ? gen_expr(gen, idx_ast) : -1; idx_is_temp = (idx_reg >= 0); }
    if (val_slot >= 0) { val_reg = val_slot; val_is_temp = 0; }
    else {
        val_reg = val_ast ? gen_expr(gen, val_ast) : -1;
        val_is_temp = 1;
        if (val_reg < 0) {
            val_reg = reg_alloc(gen);
            emit_loadnil_to(gen, val_reg, ast->line);
        }
    }
    // INDEX_SET / SET_FIELD: R[B][R[C]] = R[A]（静态类型已知 ⇒ 发特化版，见 index_set_op_for）
    if (set_op == OP_SET_FIELD) {
        emit_field_op(gen, OP_SET_FIELD, val_reg, obj_reg, field_idx, ast->line);
    } else if (set_op == OP_INDEX_SET_ARRAY_IMM) {
        // 立即数下标：C 字段直接放字面量（[0,255]，上面已判过 ⇒ 截断安全）
        reg_encode_iABC(gen->chunk, set_op, val_reg, obj_reg,
                        (int)(uint8_t)idx_ast->u.num.value, ast->line);
    } else {
        reg_encode_iABC(gen->chunk, set_op, val_reg, obj_reg, idx_reg, ast->line);
    }
    if (dst >= 0 && dst != val_reg) emit_mov(gen, dst, val_reg, ast->line);
    if (val_is_temp) reg_free(gen, val_reg);
    if (idx_is_temp) reg_free(gen, idx_reg);
    if (obj_is_temp) reg_free(gen, obj_reg);
}

// 第 i 个右侧值：多目标时 parser 把 RHS 包成 AST_ARRAY（`a, b = b, a`）
static Ast* assign_rhs_value(Ast* ast, int i) {
    Ast* value = ast->u.assign.value;
    if (ast->u.assign.name_count > 1 && value && value->kind == AST_ARRAY &&
        i < value->u.array.count) {
        return value->u.array.items[i];
    }
    return value;
}

// ★ 2026-12-04（压测）：取一个**变量/形参表达式**的声明类型。
//   优先每槽位声明表（局部/形参，最可靠）；非局部再回退符号表（模块级/全局）。
//   为什么不用 infer_expr_type：实测局部数组的推断结果可能只是**裸 Array**
//   （element_type 为 NULL）⇒ `Array[int] a; a.add(true)` 漏掉 bool→int 转换。
TypeInfo* cg_decl_type_of(CodeGen* gen, Ast* e) {
    if (!e || e->kind != AST_VAR) return NULL;
    SymRef* r = &e->u.var.ref;
    if (r->kind == SYM_LOCAL || r->kind == SYM_PARAM) {
        // 局部量：**只信每槽位声明表**。codegen 期的 `sem->current` 不对应声明点，
        //   按名字回查可能撞到别的同名符号 ⇒ 拿错类型去 CAST 会写坏值，宁可放弃转换。
        if (r->index >= 0 && r->index < MAX_REG && gen->decl_local_type[r->index]) {
            return gen->decl_local_type[r->index];
        }
        return NULL;
    }
    // 模块级 / 全局：名字在**根作用域**里稳定（局部量不会进根作用域）
    if (r->name) {
        Symbol* sym = scope_resolve(gen->sem->root_scope, r->name);
        if (sym && sym->type) return sym->type;
    }
    return NULL;
}

// 求值一次赋值的右值：容器字面量 + 容器声明类型 ⇒ 带类型生成；否则普通 gen_expr。
//   `*is_temp` 表示调用方负责 reg_free。
static int gen_rhs_for_decl_type(CodeGen* gen, Ast* value, TypeInfo* dt, int pre_reg, int* is_temp) {
    if (pre_reg >= 0) { *is_temp = 0; return pre_reg; }
    if (dt && (dt->kind == TYPE_ARRAY || dt->kind == TYPE_DICT) && value &&
        (value->kind == AST_ARRAY || value->kind == AST_DICT)) {
        int r = reg_alloc(gen);
        cg_gen_typed_initializer(gen, value, r, dt);
        *is_temp = 1;
        return r;
    }
    *is_temp = 1;
    return gen_expr(gen, value);
}

void gen_assign(CodeGen* gen, Ast* ast) {
    int n = ast->u.assign.name_count;
    if (n <= 0 || !ast->u.assign.targets) return;

    // ★ 并行赋值（`a, b = b, a`）必须**先把所有右侧值求到临时寄存器**，再逐个写回。
    //   求一个写一个时，第一次写回就污染了第二次还要读的变量 ——
    //   实测 `a, b = b, a` 得到 b 的新值（两个都变成 b）✗
    int* pre = NULL;
    if (n > 1 && ast->u.assign.value) {
        pre = (int*)malloc(sizeof(int) * (size_t)n);
        if (pre) {
            for (int i = 0; i < n; i++) {
                pre[i] = gen_expr(gen, assign_rhs_value(ast, i));
            }
        }
    }

    for (int i = 0; i < n; i++) {
        Ast* target = ast->u.assign.targets[i];
        if (!target) continue;

        Ast* value = assign_rhs_value(ast, i);
        int pre_reg = pre ? pre[i] : -1;

        // 取值到 val_reg：并行赋值时直接用已求值的临时寄存器
        #define ASSIGN_VAL() (pre_reg >= 0 ? pre_reg : gen_expr(gen, value))
        #define ASSIGN_FREE_VAL(_r) do { if (pre_reg < 0) reg_free(gen, (_r)); } while (0)

        switch (target->kind) {
            case AST_VAR: {
                SymRef* ref = assign_target_ref(ast, i);
                switch (ref->kind) {
                    case SYM_LOCAL:
                    case SYM_PARAM:
                        // 槽位自检：写入路径同样会"把模块槽位号当寄存器号"写坏内存（见 cg_check_local_slot）
                        cg_check_local_slot(gen, ref, ast);
                        // T33：`s = s + e` 自追加特化 —— 原地追加，把 O(n²) 摊平成 O(n)。
                        //   条件：单目标、非并行赋值、目标是 **string 局部变量**，且编译期分析
                        //   已证明该槽位"全部使用都是自追加"（gen->str_append_ok，见 codegen.c）。
                        //   类型检查是硬性要求：`i = i + 1`（int 累加）绝不能被特化到这里。
                        //   ⚠ 形态判定传的是**已解析的** ref（assign_target_ref 的返回值）——
                        //     目标节点的 u.var.ref 在语义阶段没被解析，不能拿它比对。
                        if (n == 1 && pre_reg < 0 && ref->kind == SYM_LOCAL &&
                            ref->type_kind == TYPE_STRING &&
                            ref->index >= 0 && ref->index < MAX_REG &&
                            gen->str_append_ok[ref->index] && ast_is_self_append(ref, value)) {
                            int rr = gen_expr(gen, value->u.binop.r);
                            emit_str_append(gen, ref->index, rr, ast->line);
                            reg_free(gen, rr);
                            break;
                        }
                        if (pre_reg >= 0) {
                            emit_cast_for_target(gen, ref->type_kind, value, pre_reg, ast->line);
                            if (ref->index != pre_reg) emit_mov(gen, ref->index, pre_reg, ast->line);
                        } else {
                            // ★ 2026-12-04（压测）：`b = [true]`（b 是 Array[int]）也要逐元素转换
                            TypeInfo* dt = (ref->index >= 0 && ref->index < MAX_REG)
                                               ? gen->decl_local_type[ref->index] : NULL;
                            cg_gen_typed_initializer(gen, value, ref->index, dt);
                            emit_cast_for_target(gen, ref->type_kind, value, ref->index, ast->line);
                        }
                        // ★ 2026-11-11（P1 压测发现）：`Ptr[u8] p = ffi.malloc(8)` 之后
                        //   再 `p = ffi.malloc(8)`，运行期的 element_type 会**丢** ——
                        //   OP_SET_PTR_ELEM_TYPE 只在 gen_var_decl 处发射，赋值处不补 ⇒
                        //   静态类型仍是 `Ptr[u8]`，但 `p[0]` 报「write_at 需要 Ptr[T]
                        //   类型指针」（实测 tmp_stress_ptr 的"重新 malloc 后 p[0]"）。
                        //   这里按 SymRef 里记的元素类型补发一次（其它类型没有运行期标注）。
                        // ★ 2026-11-12（Ptr[cstruct] 压测）：改用**目标的静态类型**补发，
                        //   不再只看 SymRef 里那一个 `element_type_kind` —— 元素是 cstruct 时
                        //   光有 TypeKind 拿不到定义：`Ptr[V3] gp = null; gp = ffi.malloc(12);`
                        //   之后 `gp[0].x` 报「read_at 需要 Ptr[T] 类型指针（不支持无类型 Ptr）」
                        //   （实测 tmp_g1）。目标的静态类型在 codegen 期可推断 ⇒ 走同一个
                        //   `emit_ptr_elem_annotation`，标量/复合/cstruct 三种都能覆盖。
                        if (ref->type_kind == TYPE_PTR_GENERIC &&
                            ref->index >= 0 && ref->index < MAX_REG) {
                            int done = 0;
                            // 元素是 **cstruct / 嵌套指针**：拿不到定义就只能查静态类型。
                            // 优先用**声明处记下的 TypeInfo**（`ptr_decl_local`，AST 持有，
                            // 不需要释放）；取不到再退回推断（局部量上推断常常拿不到）。
                            if (ref->element_type_kind == TYPE_CSTRUCT ||
                                ref->element_type_kind == TYPE_PTR_GENERIC) {
                                TypeInfo* vt = (ref->index >= 0 && ref->index < MAX_REG)
                                                   ? gen->ptr_decl_local[ref->index] : NULL;
                                int owned = 0;
                                if (!vt) {
                                    vt = infer_expr_type(gen->sem, target);
                                    owned = 1;
                                }
                                if (vt && vt->kind == TYPE_PTR_GENERIC && vt->element_type &&
                                    vt->element_type->kind == ref->element_type_kind) {
                                    emit_ptr_elem_annotation(gen, ref->index, vt->element_type, ast->line);
                                    done = 1;
                                }
                                if (owned && vt) type_free(vt);
                            }
                            // 标量元素：沿用紧凑版（一个 TypeKind 就够，不依赖静态推断）
                            if (!done && ref->element_type_kind != TYPE_ANY &&
                                ref->element_type_kind != TYPE_UNKNOWN) {
                                reg_encode_iABC(gen->chunk, OP_SET_PTR_ELEM_TYPE, ref->index,
                                                (int)ref->element_type_kind, 0, ast->line);
                            }
                        }
                        break;
                    case SYM_GLOBAL: {
                        int r_temp = 0;
                        int r = gen_rhs_for_decl_type(gen, value, cg_decl_type_of(gen, target),
                                                      pre_reg, &r_temp);
                        emit_cast_for_target(gen, ref->type_kind, value, r, ast->line);
                        // ★ 2026-11-12：**全局变量**的 Ptr 元素类型标注同样按目标静态类型补发
                        //   （局部量那条早就有，全局这条一直没有 ⇒ `Ptr[V3] gp = null;
                        //    gp = ffi.malloc(12); gp[0].x` 直接不可用）
                        if (ref->type_kind == TYPE_PTR_GENERIC) {
                            int done = 0;
                            if (ref->element_type_kind == TYPE_CSTRUCT ||
                                ref->element_type_kind == TYPE_PTR_GENERIC) {
                                TypeInfo* vt = infer_expr_type(gen->sem, target);
                                if (vt && vt->kind == TYPE_PTR_GENERIC && vt->element_type &&
                                    vt->element_type->kind == ref->element_type_kind) {
                                    emit_ptr_elem_annotation(gen, r, vt->element_type, ast->line);
                                    done = 1;
                                }
                                if (vt) type_free(vt);
                            }
                            if (!done && ref->element_type_kind != TYPE_ANY &&
                                ref->element_type_kind != TYPE_UNKNOWN) {
                                reg_encode_iABC(gen->chunk, OP_SET_PTR_ELEM_TYPE, r,
                                                (int)ref->element_type_kind, 0, ast->line);
                            }
                        }
                        emit_setglobal(gen, r, ref->index, ast->line);
                        if (r_temp) reg_free(gen, r);
                        break;
                    }
                    case SYM_UPVALUE: {
                        int r = ASSIGN_VAL();
                        emit_cast_for_target(gen, ref->type_kind, value, r, ast->line);
                        emit_setupval(gen, r, ref->index, ast->line);
                        ASSIGN_FREE_VAL(r);
                        break;
                    }
                    case SYM_MODULE: {
                        int r_temp = 0;
                        int r = gen_rhs_for_decl_type(gen, value, cg_decl_type_of(gen, target),
                                                      pre_reg, &r_temp);
                        emit_cast_for_target(gen, ref->type_kind, value, r, ast->line);
                        reg_encode_iABx(gen->chunk, OP_SET_MODULE_VAR, r, ref->index, ast->line);
                        if (r_temp) reg_free(gen, r);
                        break;
                    }
                    default:
                        break;
                }
                break;
            }

            // ★ 2026-10-25（N1 写侧）：**跨模块写导出变量** —— `m.x = v`。
            //   语义阶段已核实：m 是模块别名、x 是该模块**导出的非 const 变量**
            //   ⇒ 发 OP_INDEX_SET（A=值, B=模块对象, C="x"），VM 里写穿到 module->globals
            //     （见 07_collections.inc 的 OBJ_MODULE 分支）。
            //   此前这里**没有这个分支** ⇒ 赋值指令一条都不发，表现为"零报错零效果"。
            case AST_MODULE_ACCESS: {
                gen_module_member_set(gen, target, value, pre_reg, ast->line);
                break;
            }

            // 索引赋值：arr[i] = val / dict["k"] = val
            case AST_INDEX:
            case AST_INDEX_ASSIGN: {
                Ast* obj_ast = (target->kind == AST_INDEX) ? target->u.index.obj
                                                           : target->u.index_assign.obj;
                Ast* idx_ast = (target->kind == AST_INDEX) ? target->u.index.index
                                                           : target->u.index_assign.index;
                // ★ 直取变量自己的寄存器（省 2~3 条 OP_MOV）—— 判据与 gen_index_assign 同源
                int obj_slot = direct_local_reg(obj_ast);
                int idx_slot = direct_local_reg(idx_ast);
                int val_slot = (pre_reg < 0) ? direct_local_reg(value) : -1;
                int snap_needed = 0;
                if (obj_slot >= 0 && ast_may_write_slot(value, obj_slot)) snap_needed = 1;
                if (idx_slot >= 0 && ast_may_write_slot(value, idx_slot)) snap_needed = 1;
                if (snap_needed) { obj_slot = -1; idx_slot = -1; val_slot = -1; }

                int obj_reg, idx_reg = 0, val_reg;
                int obj_is_temp = 0, idx_is_temp = 0, val_is_temp = 0;
                // ★ 先定"发哪条指令"：struct 字段写（`o.inner.v = 5` / `ps[i].y = 9`）走
                //   OP_SET_FIELD 时**下标不必求值** —— 原先这条分支无条件 gen_expr(idx)，
                //   于是每次字段写都白发一条 `LOADK "字段名"`（dump 实证，死寄存器）。
                //   判据/手法与 gen_index_assign 完全一致（跳过求值就必须跳过释放）。
                // ★ 2026-11-11（P0）：`a[i].x = v`（cstruct 数组 + 字面量字段名）融合成一条
                //   指令。**语句位置的赋值走的是本函数**（gen_assign），不是 gen_index_assign
                //   ⇒ 两处都要有，否则 `a[i].x = 1.0` 这条最常见写法拿不到优化
                //   （实测：只改 gen_index_assign 时基准一点没变）。判据与那段逐条同源。
                if (obj_ast && obj_ast->kind == AST_INDEX && idx_ast && idx_ast->kind == AST_STRING &&
                    idx_ast->u.string.value && idx_ast->u.string.value[0] &&
                    obj_ast->u.index.obj && obj_ast->u.index.index &&
                    obj_ast->u.index.index->kind != AST_STRING) {
                    TypeInfo* et = infer_expr_type(gen->sem, obj_ast);
                    TypeInfo* rt = infer_expr_type(gen->sem, obj_ast->u.index.obj);
                    // ★ 2026-11-13：`Ptr[cstruct]` 也走这条融合指令（`p[i].x = v`）—— 明细见 VM 的
                    //   OP_CSTRUCT_ARR_SETF 里那段说明；判据只是"接收者静态类型是 cstruct 或 Ptr[cstruct]"。
                    int is_cs_arr = (et && et->kind == TYPE_CSTRUCT && rt &&
                                     (rt->kind == TYPE_CSTRUCT ||
                                      (rt->kind == TYPE_PTR_GENERIC && rt->element_type &&
                                       rt->element_type->kind == TYPE_CSTRUCT)));
                    int cs_fi = -1;
                    if (is_cs_arr) {
                        TypeInfo* ft = infer_field_type(gen->sem, et, idx_ast->u.string.value, &cs_fi);
                        if (ft) type_free(ft);
                    }
                    if (et) type_free(et);
                    if (rt) type_free(rt);
                    // ⚠ 同 gen_index_assign 那条：排除「a 本身是字段访问」（数组字段视图）
                    int cs_a_is_field = (obj_ast->u.index.obj->kind == AST_INDEX &&
                                         obj_ast->u.index.obj->u.index.index &&
                                         obj_ast->u.index.obj->u.index.index->kind == AST_STRING);
                    if (is_cs_arr && cs_fi >= 0 && !cs_a_is_field) {
                        Ast* cs_arr_ast = obj_ast->u.index.obj;
                        Ast* cs_idx_ast = obj_ast->u.index.index;
                        int cs_arr_slot = direct_local_reg(cs_arr_ast);
                        int cs_idx_slot = direct_local_reg(cs_idx_ast);
                        int cs_snap = 0;
                        if (cs_arr_slot >= 0 && ast_may_write_slot(value, cs_arr_slot)) cs_snap = 1;
                        if (cs_idx_slot >= 0 && ast_may_write_slot(value, cs_idx_slot)) cs_snap = 1;
                        int cs_arr, cs_idx, cs_arr_tmp = 0, cs_idx_tmp = 0;
                        if (cs_arr_slot >= 0 && !cs_snap) { cs_arr = cs_arr_slot; }
                        else { cs_arr = gen_expr(gen, cs_arr_ast); cs_arr_tmp = 1; }
                        if (cs_idx_slot >= 0 && !cs_snap) { cs_idx = cs_idx_slot; }
                        else { cs_idx = gen_expr(gen, cs_idx_ast); cs_idx_tmp = 1; }
                        int cs_val = (pre_reg < 0) ? direct_local_reg(value) : -1;
                        int cs_val_tmp = 0;
                        if (cs_val < 0) { cs_val = ASSIGN_VAL(); cs_val_tmp = 1; }
                        reg_encode_iABC(gen->chunk, OP_CSTRUCT_ARR_SETF, cs_val, cs_arr, cs_idx, ast->line);
                        reg_encode_iAx(gen->chunk, OP_EXTRAARG, cs_fi, ast->line);
                        if (cs_val_tmp) ASSIGN_FREE_VAL(cs_val);
                        if (cs_idx_tmp) reg_free(gen, cs_idx);
                        if (cs_arr_tmp) reg_free(gen, cs_arr);
                        break;
                    }
                }
                int mf_idx = -1;
                OpCode mf_op = index_set_op_for(gen, obj_ast, idx_ast, &mf_idx);
                // 立即数下标版同样跳过下标求值（同 gen_index_assign 的说明：跳过求值 ⇒ 跳过释放）
                int mf_idx_skip = (mf_op == OP_SET_FIELD || mf_op == OP_INDEX_SET_ARRAY_IMM);
                if (obj_slot >= 0) { obj_reg = obj_slot; }
                else { obj_reg = gen_expr(gen, obj_ast); obj_is_temp = 1; }
                if (mf_idx_skip) { /* 字段索引已定死，不发 LOADK */ }
                else if (idx_slot >= 0) { idx_reg = idx_slot; }
                else { idx_reg = gen_expr(gen, idx_ast); idx_is_temp = 1; }
                if (val_slot >= 0) { val_reg = val_slot; }
                else {
                    int handled = 0;
                    if (pre_reg < 0) {
                        TypeInfo* ob = cg_decl_type_of(gen, obj_ast);
                        int owned = 0;
                        if (!ob) { ob = infer_expr_type(gen->sem, obj_ast); owned = 1; }
                        if (ob) {
                            TypeInfo* etb = (ob->kind == TYPE_ARRAY) ? ob->element_type
                                             : (ob->kind == TYPE_DICT) ? ob->value_type : NULL;
                            if (etb && (etb->kind == TYPE_ARRAY || etb->kind == TYPE_DICT) &&
                                value && (value->kind == AST_ARRAY || value->kind == AST_DICT)) {
                                // ★ 2026-12-04（压测）：`arr[i] = [true]`（元素是 Array[int]）逐元素转换
                                val_reg = reg_alloc(gen); val_is_temp = 1;
                                cg_gen_typed_initializer(gen, value, val_reg, etb);
                                handled = 1;
                            }
                            if (owned) type_free(ob);
                        }
                    }
                    if (!handled) { val_reg = ASSIGN_VAL(); val_is_temp = 1; }
                }
                // ★ 2026-12-04（压测）：`a[i] = v` / `d[k] = v` / `s["f"] = v` 也按**元素/字段
                //   声明类型**补 CAST（此前 `Array[int] a = []; a[0] = true` 把 bool 存进数组，
                //   静态类型却说是 int ⇒ `a[0] > 0` 运行期报「操作数不可比较」✗）。
                {
                    TypeKind want = TYPE_ANY;
                    TypeInfo* ot2 = cg_decl_type_of(gen, obj_ast);
                    if (ot2) {
                        if (ot2->kind == TYPE_ARRAY && ot2->element_type) {
                            want = ot2->element_type->kind;
                        } else if (ot2->kind == TYPE_DICT && ot2->value_type) {
                            want = ot2->value_type->kind;
                        } else if (ot2->kind == TYPE_STRUCT) {
                            TypeInfo* ft2 = infer_expr_type(gen->sem, target);
                            if (ft2) { want = ft2->kind; type_free(ft2); }
                        }
                    } else {
                        ot2 = infer_expr_type(gen->sem, obj_ast);
                        if (ot2) {
                            if (ot2->kind == TYPE_ARRAY && ot2->element_type) {
                                want = ot2->element_type->kind;
                            } else if (ot2->kind == TYPE_DICT && ot2->value_type) {
                                want = ot2->value_type->kind;
                            } else if (ot2->kind == TYPE_STRUCT) {
                                TypeInfo* ft2 = infer_expr_type(gen->sem, target);
                                if (ft2) { want = ft2->kind; type_free(ft2); }
                            }
                            type_free(ot2);
                        }
                    }
                    if (want != TYPE_ANY) cg_cast_value_to(gen, want, value, val_reg, ast->line);
                }
                // INDEX_SET / SET_FIELD: R[B][R[C]] = R[A]（静态类型已知 ⇒ 发特化版，见 index_set_op_for）
                if (mf_op == OP_SET_FIELD) {
                    emit_field_op(gen, OP_SET_FIELD, val_reg, obj_reg, mf_idx, ast->line);
                } else if (mf_op == OP_INDEX_SET_ARRAY_IMM) {
                    // 立即数下标：C 字段直接放字面量（[0,255]，index_set_op_for 已判 ✓）
                    reg_encode_iABC(gen->chunk, mf_op, val_reg, obj_reg,
                                    (int)(uint8_t)idx_ast->u.num.value, ast->line);
                } else {
                    reg_encode_iABC(gen->chunk, mf_op, val_reg, obj_reg, idx_reg, ast->line);
                }
                if (val_is_temp) ASSIGN_FREE_VAL(val_reg);
                if (idx_is_temp) reg_free(gen, idx_reg);
                if (obj_is_temp) reg_free(gen, obj_reg);
                break;
            }

            // 字段赋值：obj.field = val
            case AST_FIELD_ACCESS: {
                // ★ 接收者也直取（与索引赋值同一手法；判据同源，见 gen_index_assign）
                Ast* fo = target->u.field_access.obj;
                int obj_slot = direct_local_reg(fo);
                int val_slot = (pre_reg < 0) ? direct_local_reg(value) : -1;
                if (obj_slot >= 0 && ast_may_write_slot(value, obj_slot)) { obj_slot = -1; val_slot = -1; }
                int obj_reg, val_reg;
                int obj_is_temp = 0, val_is_temp = 0;
                TypeInfo* ft = infer_expr_type(gen->sem, target);
                if (obj_slot >= 0) { obj_reg = obj_slot; }
                else { obj_reg = gen_expr(gen, fo); obj_is_temp = 1; }
                if (val_slot >= 0) { val_reg = val_slot; }
                else if (pre_reg < 0 && ft && (ft->kind == TYPE_ARRAY || ft->kind == TYPE_DICT) &&
                         value && (value->kind == AST_ARRAY || value->kind == AST_DICT)) {
                    // ★ 2026-12-04（压测）：`s.arr = [true]`（字段是 Array[int]）逐元素转换
                    val_reg = reg_alloc(gen); val_is_temp = 1;
                    cg_gen_typed_initializer(gen, value, val_reg, ft);
                } else { val_reg = ASSIGN_VAL(); val_is_temp = 1; }
                // ★ 2026-11-12：`obj.ptr字段 = ffi.malloc(...)` 的 Ptr 元素类型补发。
                //   字段的静态类型编译期就知道（如 `Ptr[f32] bxFill`），但赋过去的指针对象
                //   是**裸 Ptr** ⇒ `obj.field[i]` 会报「需要 Ptr[T] 类型指针（不支持无类型 Ptr）」，
                //   模块只能退而用 `ffi.write_float(buf, 字节偏移, …)`（LenoSDL3 的批处理缓冲
                //   一直这么写，就因为这里没标注）。口径与局部量/全局量那两处完全一致。
                {
                    // ★ 2026-12-04（压测）：字段写入也按**字段声明类型**补规范化 CAST。
                    //   此前 `s.n = true`（n 是 int 字段）把 bool 原样存进字段：静态类型说是 int，
                    //   运行期 `s.n > 0` 报「操作数不可比较」✗（与数组/字典字面量同族）。
                    if (ft) cg_cast_value_to(gen, ft->kind, value, val_reg, ast->line);
                    if (ft && ft->kind == TYPE_PTR_GENERIC && ft->element_type) {
                        emit_ptr_elem_annotation(gen, val_reg, ft->element_type, ast->line);
                    }
                    if (ft) { type_free(ft); ft = NULL; }
                }
                // SET_FIELD: R[B].field(C) = R[A]（字段索引 >255 时由 emit_field_op 改发宽索引版）
                emit_field_op(gen, OP_SET_FIELD, val_reg, obj_reg,
                              target->u.field_access.field_index, ast->line);
                if (val_is_temp) ASSIGN_FREE_VAL(val_reg);
                if (obj_is_temp) reg_free(gen, obj_reg);
                break;
            }

            default:
                break;
        }
        #undef ASSIGN_VAL
        #undef ASSIGN_FREE_VAL
    }

    if (pre) {
        for (int i = 0; i < n; i++) reg_free(gen, pre[i]);
        free(pre);
    }
}

// ============================================================================
// compound_assign
// ============================================================================

// 复合赋值的运算部分：R[dst] op= R[r]
static void emit_compound_op(CodeGen* gen, LenoTokenType op, int dst, int r, int line) {
    switch (op) {
        case TOK_PLUSEQ:  emit_add(gen, dst, dst, r, line); break;
        case TOK_MINUSEQ:  emit_sub(gen, dst, dst, r, line); break;
        case TOK_STAREQ:   emit_mul(gen, dst, dst, r, line); break;
        case TOK_SLASHEQ:  emit_div(gen, dst, dst, r, line); break;
        case TOK_MODEQ:    emit_mod(gen, dst, dst, r, line); break;
        case TOK_BITANDEQ: emit_bitand(gen, dst, dst, r, line); break;
        case TOK_BITOREQ:  emit_bitor(gen, dst, dst, r, line); break;
        case TOK_BITXOREQ: emit_bitxor(gen, dst, dst, r, line); break;
        case TOK_SHLEQ:    emit_shl(gen, dst, dst, r, line); break;
        case TOK_SHREQ:    emit_shr(gen, dst, dst, r, line); break;
        case TOK_USHREQ:   emit_ushr(gen, dst, dst, r, line); break;
        default: break;
    }
}

// 复合赋值的「运算部分」：能走立即数版就走立即数版，否则按老路求右值再算。
// ----------------------------------------------------------------------------
// 原先一律 `gen_expr(右值)` + `emit_compound_op`（通用 OP_ADD/SUB/MUL）⇒
// `a += 1` 是 `LOADI tmp,1` + 通用 `OP_ADD`（3 条指令，且通用算术要逐级派发
// int→string→float→bigint→null）。立即数版把它压成**一条** `OP_ADD_INT_IMM`，
// 与 `a = a + 1`（gen_binary 的 rhs_imm 路径）走到的指令对齐。
// 栈式对应物：`gen_compound_assign` 里对 `x += 1` 有专门分支发 OP_INC_LOCAL；
// 这里直接用现成的 OP_ADD_INT_IMM/SUB_INT_IMM/MUL_INT_IMM，覆盖面更大（-128..127）。
// ⚠ 触发条件必须与"真的会用立即数指令"完全一致（与 gen_binary 的 rhs_imm 同口径）：
//   ① 只有 ADD/SUB/MUL 有立即数形式（DIV/MOD/位运算没有）；
//   ② 目标静态类型必须是 int —— 立即数指令用 val_as_int 取左值，float 会被读成
//      位模式垃圾，字符串/布尔更没有立即数语义；
//   ③ 右值必须是**字面量**（无副作用）才允许跳过求值。
// null 语义：int 专用指令把 null 视作 0，通用 OP_ADD 会报「null 不能参与运算」。
//   但 `a = a + 1`（两侧都 int）本来就走 int 专用指令 ⇒ 本次改动是让 `+=` 与
//   它等价的展开式对齐，不是新引入的不一致。
static void emit_compound_value(CodeGen* gen, Ast* ast, int dst, int imm_fast, int imm_val) {
    if (imm_fast) {
        switch (ast->u.compound_assign.op) {
            case TOK_PLUSEQ:  emit_add_int_imm(gen, dst, dst, imm_val, ast->line); break;
            case TOK_MINUSEQ: emit_sub_int_imm(gen, dst, dst, imm_val, ast->line); break;
            default:          emit_mul_int_imm(gen, dst, dst, imm_val, ast->line); break;
        }
        return;
    }
    // ★ 2026-10-03（T29）：右值是**裸变量**（局部/参数）⇒ 直取它自己的寄存器，不搬临时。
    //   原路径 `gen_expr(右值)` 会先发一条 `MOV tmp, b` 再用 tmp ⇒ 白花一条**整条指令**
    //   （实测 **−13.2% / −15.0%**，分布不重叠；见 LenoDocsSrc/site/待办与路线图.html §T29 的 A/B 表）。
    //   判据用 `direct_local_reg` —— 与**索引赋值路径**的 `val_slot`、**⑤-ag 的一元运算**
    //   是同一个函数、同一套论证 ✓（不新增判据、不分叉规则；量级也与 ⑤-ag 的 −13.4% 一致 ✓）。
    //   安全性（三条，与索引写/⑤-ag 逐条同口径）：
    //     ① 裸变量**无求值副作用** ⇒ 不存在"求值过程改写了 dst"的问题
    //        （索引写路径要 `ast_may_write_slot` 防的正是这件事，这里不需要）；
    //     ② `dst == r`（如 `x += x`）也安全 —— 算术 handler 一律"先读 R[B]/R[C] 再写 R[A]"
    //        （⑤-ag 的 `x = -x` 是同一论证）；
    //     ③ 没分配临时 ⇒ 不 `reg_free`（同索引写路径"跳过求值就必须跳过释放"的约定）。
    //   ⚠ 只认 AST_VAR：字段/索引/调用（`s += p.x`）**不能**这样省 —— 那条 `GET_FIELD`
    //     是真的在读数（A5 的 `ACC_FIELDS` 同理），删了就成了读垃圾 ✗
    //     （A/B 里 `+= field` 项保持中性，正是这条判据守住的表现 ✓）
    Ast* rhs_ast = ast->u.compound_assign.value;
    int r = direct_local_reg(rhs_ast);
    int r_is_direct = (r >= 0);
    if (!r_is_direct) r = gen_expr(gen, rhs_ast);
    // ★ 2026-10-03：非立即数路径也按**静态类型**选特化算子 —— 与 gen_binary 的选码逐条同口径
    //   （`codegen_expr.c` 的 `both_int / both_float` 那两个布尔 + 同一个 switch）。
    //   原先这里一律发**通用** OP_ADD/SUB/MUL/DIV ✗ ⇒ 同一个计算写成 `x += b` 比写成
    //   `x = x + b` 慢一档（dump 实证：`x = x + b` 是 `ADD_F`，`x += b` 是
    //   `MOV tmp,b` + 通用 `OP_ADD`）。通用算术要逐级派发 int→string→float→bigint→null。
    //   为什么这是"补齐"而不是"改语义"：`x += expr` 的语义定义就是 `x = x + expr`，
    //   而后者本来就走特化指令 —— 特化与通用在**运行期守卫**上同口径（两侧类型不符时
    //   通用报错文案一致；null 参与运算同样是报错，见 03_arith.inc 的 OP_ADD_INT 说明）。
    //   ⚠ 与上面 imm_fast 同一条排除：`__self_field__` 是语义阶段就地改写出的标记，
    //     它的 type_kind 不代表真实左值类型 ⇒ 该路径继续走通用算子（保守 ✓）。
    TypeKind lt = TYPE_UNKNOWN;
    if (ast->u.compound_assign.ref.name &&
        strcmp(ast->u.compound_assign.ref.name, "__self_field__") != 0) {
        lt = ast->u.compound_assign.ref.type_kind;
    }
    Ast* rv = ast->u.compound_assign.value;
    TypeKind rt = (rv && rv->cached_type) ? rv->cached_type->kind : TYPE_UNKNOWN;
    int both_int = (lt == TYPE_INT && rt == TYPE_INT);
    int both_float = (lt == TYPE_FLOAT && rt == TYPE_FLOAT);
    switch (ast->u.compound_assign.op) {
        case TOK_PLUSEQ:
            if (both_int) emit_add_int(gen, dst, dst, r, ast->line);
            else if (both_float) emit_add_f(gen, dst, dst, r, ast->line);
            else emit_add(gen, dst, dst, r, ast->line);
            break;
        case TOK_MINUSEQ:
            if (both_int) emit_sub_int(gen, dst, dst, r, ast->line);
            else if (both_float) emit_sub_f(gen, dst, dst, r, ast->line);
            else emit_sub(gen, dst, dst, r, ast->line);
            break;
        case TOK_STAREQ:
            if (both_int) emit_mul_int(gen, dst, dst, r, ast->line);
            else if (both_float) emit_mul_f(gen, dst, dst, r, ast->line);
            else emit_mul(gen, dst, dst, r, ast->line);
            break;
        case TOK_SLASHEQ:
            // 除法与 gen_binary 同：只有 float 特化（int 除法走通用以保留 null/bigint 语义）
            if (both_float) emit_div_f(gen, dst, dst, r, ast->line);
            else emit_div(gen, dst, dst, r, ast->line);
            break;
        default:
            // MOD / 位运算 / 移位：gen_binary 那边也没有特化变体 ⇒ 原路（emit_compound_op）
            emit_compound_op(gen, ast->u.compound_assign.op, dst, r, ast->line);
            break;
    }
    if (!r_is_direct) reg_free(gen, r);   // 直取变量寄存器时没分配临时，不能 free ✓
}

// ----------------------------------------------------------------------------
// `lhs ?? = rhs`（空值合并赋值，B1，2026-11-02）
//   语义 = `if lhs == null { lhs = rhs }`，**右侧惰性求值**（与 `??` 的短路一致：
//   实测 `a ?? f()` 在 a 非空时 f 一次都不调用）。
//   ⚠ 与算术复合赋值（读旧值 → 算 → 写回）形状不同：中间是**条件跳转**，
//     所以不能复用 emit_compound_value / emit_compound_op。
// ----------------------------------------------------------------------------
static void gen_coalesce_assign_var(CodeGen* gen, Ast* ast) {
    SymRef* ref = &ast->u.compound_assign.ref;
    int line = ast->line;

    // struct 方法体内的字段形态：语义阶段把目标改写成 ref.name = "__self_field__"
    //   （self 固定占 R0），与 gen_compound_assign 的字段分支同一手法。
    if (strcmp(ref->name, "__self_field__") == 0) {
        int field_idx = ref->index;
        int slot = reg_alloc(gen);
        emit_field_op(gen, OP_GET_FIELD, slot, 0, field_idx, line);
        int isnull = reg_alloc(gen);
        emit_is_null(gen, isnull, slot, line);
        int skip = emit_jmp_if_false(gen, isnull, line);   // 非 null ⇒ 跳过赋值
        reg_free(gen, isnull);
        int r = gen_expr(gen, ast->u.compound_assign.value);
        if (r >= 0) {
            emit_mov(gen, slot, r, line);
            reg_free(gen, r);
        } else {
            emit_loadnil_to(gen, slot, line);
        }
        emit_field_op(gen, OP_SET_FIELD, slot, 0, field_idx, line);
        patch_jmp(gen, skip);
        reg_free(gen, slot);
        return;
    }

    int is_local = (ref->kind == SYM_LOCAL || ref->kind == SYM_PARAM);
    int slot;
    if (is_local) {
        slot = ref->index;
    } else {
        // 全局 / upvalue / 模块变量：先读到临时寄存器再判（与 gen_compound_assign 同源）
        slot = reg_alloc(gen);
        if (ref->kind == SYM_GLOBAL) {
            emit_getglobal_to(gen, slot, ref->index, line);
        } else if (ref->kind == SYM_UPVALUE) {
            emit_getupval_to(gen, slot, ref->index, line);
        } else if (ref->kind == SYM_MODULE) {
            reg_encode_iABx(gen->chunk, OP_GET_MODULE_VAR, slot, ref->index, line);
        } else {
            emit_loadnil_to(gen, slot, line);
        }
    }

    int isnull = reg_alloc(gen);
    emit_is_null(gen, isnull, slot, line);
    int skip = emit_jmp_if_false(gen, isnull, line);       // 非 null ⇒ 跳过赋值
    reg_free(gen, isnull);

    int r = gen_expr(gen, ast->u.compound_assign.value);
    if (r >= 0) {
        emit_mov(gen, slot, r, line);
        reg_free(gen, r);
    } else {
        emit_loadnil_to(gen, slot, line);
    }

    patch_jmp(gen, skip);

    if (!is_local) {
        // 非 null 时写回的是"读到的原值"（值相同）⇒ 无条件写回，行为等价
        if (ref->kind == SYM_GLOBAL) {
            emit_setglobal(gen, slot, ref->index, line);
        } else if (ref->kind == SYM_UPVALUE) {
            emit_setupval(gen, slot, ref->index, line);
        } else if (ref->kind == SYM_MODULE) {
            reg_encode_iABx(gen->chunk, OP_SET_MODULE_VAR, slot, ref->index, line);
        }
        reg_free(gen, slot);
    }
}

void gen_compound_assign(CodeGen* gen, Ast* ast) {
    // a += expr → R[dst] = R[dst] + expr
    SymRef* ref = &ast->u.compound_assign.ref;
    if (!ref->name) return;

    // ★ 2026-11-02（B1）：空值合并赋值与算术复合赋值的形状不同（判空跳转，不是读-算-写），
    //   单独走一条路径：见 gen_coalesce_assign_var。
    if (ast->u.compound_assign.op == TOK_COALESCE_ASSIGN) {
        gen_coalesce_assign_var(gen, ast);
        return;
    }

    // T33：`s += e` 的字符串自追加特化（判据同 gen_assign 的 `s = s + e`，见 codegen.c）。
    //   `__self_field__` 那种语义阶段改写的标记 kind 不是 SYM_LOCAL ⇒ 天然被排除 ✓
    if (ast->u.compound_assign.op == TOK_PLUSEQ &&
        ref->kind == SYM_LOCAL && ref->type_kind == TYPE_STRING &&
        ref->index >= 0 && ref->index < MAX_REG && gen->str_append_ok[ref->index]) {
        int rr = gen_expr(gen, ast->u.compound_assign.value);
        emit_str_append(gen, ref->index, rr, ast->line);
        reg_free(gen, rr);
        return;
    }

    // ★ 立即数融合的判定（条件说明见 emit_compound_value 的注释）。
    //   `__self_field__` 排除在外：那个标记是语义阶段就地改写出来的，ref 的
    //   kind/type_kind 不再代表"一个 int 变量"，不能拿它当特化依据。
    int imm_fast = 0;
    int imm_val = 0;
    if (ref->type_kind == TYPE_INT && strcmp(ref->name, "__self_field__") != 0 &&
        (ast->u.compound_assign.op == TOK_PLUSEQ ||
         ast->u.compound_assign.op == TOK_MINUSEQ ||
         ast->u.compound_assign.op == TOK_STAREQ)) {
        Ast* v = ast->u.compound_assign.value;
        if (v && v->kind == AST_NUM && !v->u.num.is_float && !v->u.num.is_bigint) {
            double dv = v->u.num.value;
            if (dv >= -128.0 && dv <= 127.0 && dv == (double)(int)dv) {
                imm_fast = 1;
                imm_val = (int)dv;
            }
        }
    }

    // ★ struct 方法体内的字段复合赋值（`count += n`）：语义阶段把目标改写成
    //   ref.name = "__self_field__"、ref.index = 字段索引（self 固定在 R0）。
    //   此前这种标记被当成普通变量槽位用（读到 R0/R<字段索引> 的垃圾）⇒ null 参与运算 ✗
    if (strcmp(ref->name, "__self_field__") == 0) {
        int field_idx = ref->index;
        int slot = reg_alloc(gen);
        // GET_FIELD: R[slot] = R[0].field(field_idx)
        emit_field_op(gen, OP_GET_FIELD, slot, 0, field_idx, ast->line);
        emit_compound_value(gen, ast, slot, imm_fast, imm_val);
        // SET_FIELD: R[0].field(field_idx) = R[slot]
        emit_field_op(gen, OP_SET_FIELD, slot, 0, field_idx, ast->line);
        reg_free(gen, slot);
        return;
    }

    int dst;
    int is_local = (ref->kind == SYM_LOCAL || ref->kind == SYM_PARAM);
    if (is_local) {
        dst = ref->index;
    } else {
        // 全局 / upvalue / **模块变量**：先读到临时寄存器，算完再写回
        //   ⚠ SYM_MODULE 漏了会退化成"读成 null"（下面那个 else 分支发 LOADNIL）
        //   ⇒ 模块级 `var _windowCount = 0` 的 `_windowCount -= 1` 变成 `null - 1`
        //   （实测：SDL 的 Window.run 收尾报「减法: null 不能参与运算」）；
        //   而且即便不报错也从不回写。gen_assign 有 SYM_MODULE 分支，这里必须对齐。
        dst = reg_alloc(gen);
        if (ref->kind == SYM_GLOBAL) {
            emit_getglobal_to(gen, dst, ref->index, ast->line);
        } else if (ref->kind == SYM_UPVALUE) {
            emit_getupval_to(gen, dst, ref->index, ast->line);
        } else if (ref->kind == SYM_MODULE) {
            reg_encode_iABx(gen->chunk, OP_GET_MODULE_VAR, dst, ref->index, ast->line);
        } else {
            emit_loadnil_to(gen, dst, ast->line);
        }
    }

    emit_compound_value(gen, ast, dst, imm_fast, imm_val);

    if (!is_local) {
        if (ref->kind == SYM_GLOBAL) {
            emit_setglobal(gen, dst, ref->index, ast->line);
        } else if (ref->kind == SYM_UPVALUE) {
            emit_setupval(gen, dst, ref->index, ast->line);
        } else if (ref->kind == SYM_MODULE) {
            reg_encode_iABx(gen->chunk, OP_SET_MODULE_VAR, dst, ref->index, ast->line);
        }
        reg_free(gen, dst);
    }
}

// ============================================================================
// try-catch-finally
// ============================================================================

// try / catch / finally 布局（两条路径都汇入 finally，finally 必定执行）：
//   TRY  (catch_ip → CATCH 块)
//   try_body
//   END_TRY                 ← 正常结束：注销 catch（后面不再需要）
//   JMP FINALLY             ← 正常路径也要执行 finally
// CATCH:
//   CATCH A (R[A] = 异常)
//   catch_body              ← 结束后自然落入 FINALLY
// FINALLY:
//   FINALLY (设置 finally_ip，供 return/异常收尾跳回)
//   finally_body
//   END_TRY
// END:
static void gen_try(CodeGen* gen, Ast* ast) {
    int has_finally = ast->u.try_.finally_body != NULL;

    int try_pos = gen->chunk->len;
    // ★ A=1：**无 catch 体、有 finally** ⇒ Bx 指向的是 finally 块，VM 要把它登记成
    //   finally handler 而不是 catch handler。
    //   ⚠ 修前这里一律 A=0：throw 被当成"被 catch 住了"直接跳进 finally，异常既没标记
    //     pending、又被 OP_FINALLY 的 `vm.exception = val_null()` 清掉 ⇒ **整条异常静默消失**
    //     （实测：`try { throw "x" } finally { }` 连外层 catch 都不进，程序照常往下跑 ✗，
    //     而且旧二进制 aacb70b 同样如此 ⇒ 老 bug）。
    //   登记成 finally 后走"派发时标记 pending → 先跑 finally → END_TRY 处继续向外抛"的
    //   正确路径，异常文案/位置原样保留 ✓
    int try_a = (has_finally && ast->u.try_.catch_body == NULL) ? 1 : 0;
    reg_encode_iABx(gen->chunk, OP_TRY, try_a, 0, ast->line);
    int catch_patch_pos = gen->chunk->len - 2;  // Bx 字段位置
    int prep_fin_pos = -1;                       // ← OP_FINALLY A=1 的位置（catch+finally 形态）
    int prep_bx_pos = -1;

    // ★ 2026-10-30：catch+finally 形态下，OP_TRY A=0 只登记 catch（finally_ip=NULL）⇒
    //   try 体内与 catch 体内的 return 看不见本层 finally（静默跳过）✗
    //   ⇒ 在 try 体入口补一条 `OP_FINALLY A=1`（只登记 finally_ip，不动异常状态）；
    //     Bx 到 FINALLY 块的距离在这里还不知道，留占位，生成 finally 前回填。
    if (has_finally && ast->u.try_.catch_body != NULL) {
        prep_fin_pos = gen->chunk->len;
        reg_encode_iABx(gen->chunk, OP_FINALLY, 1, 0, ast->line);
        prep_bx_pos = gen->chunk->len - 2;
    }

    // try 体 / catch 体期间把本层 finally 记入"活动区域"：break/continue 跨出时按它计层数
    TryFinNode tf_node;
    if (has_finally) {
        tf_node.loop_depth = gen->loop_count;
        tf_node.prev = gen->try_fin_head;
        gen->try_fin_head = &tf_node;
        gen->try_fin_depth++;
    }

    // try body
    gen_stmt(gen, ast->u.try_.try_body);

    // 正常路径：先注销 catch 注册，再跳到 finally
    reg_encode_iABC(gen->chunk, OP_END_TRY, 0, 0, 0, ast->line);
    int jmp_finally = emit_jmp(gen, ast->line);

    // --- catch 块 ---
    int catch_pos = gen->chunk->len;
    gen->chunk->code[catch_patch_pos] = (uint8_t)(((catch_pos - try_pos) >> 8) & 0xFF);
    gen->chunk->code[catch_patch_pos + 1] = (uint8_t)((catch_pos - try_pos) & 0xFF);

    // catch 块入口：先取异常值（OP_CATCH），再注销本层 try 注册（OP_END_TRY）。
    //   - catch 体内若再次抛异常，必须向上传播，而不是被本层 catch_ip 再抓住
    //     （否则 `catch { ... 越界 ... }` 会无限跳回 catch 自己 → 挂死）。
    //     此前只有 OP_CATCH 顺带清 catch_ip，而 `} catch {`（无变量）根本不发
    //     OP_CATCH，catch_ip 与 has_exception 都不会被清理 —— test_array_bounds
    //     既卡死又把旧异常泄漏给后续调用。
    //   - 顺序必须是 CATCH → END_TRY：END_TRY 会清 vm.exception/has_exception。
    SymRef* cref = &ast->u.try_.catch_var_ref;
    int catch_fin_patch = -1;
    if (ast->u.try_.catch_var && cref->name) {
        if (cref->index >= gen->next_reg) {
            gen->next_reg = cref->index + 1;
            if (gen->next_reg > gen->max_reg) gen->max_reg = gen->next_reg;
        }
        // CATCH iABx: R[A] = 当前异常；Bx = finally 块相对本指令的偏移（0 = 无 finally）
        reg_encode_iABx(gen->chunk, OP_CATCH, cref->index, 0, ast->line);
        catch_fin_patch = gen->chunk->len - 2;   // Bx 字段位置
    }
    // A=3 表示"catch 块入口，且本层另有 finally"：保留 finally_ip/prev 链（见 09_exception.inc）
    if (ast->u.try_.catch_body != NULL) {
        reg_encode_iABC(gen->chunk, OP_END_TRY, has_finally ? 3 : 1, 0, 0, ast->line);
    }

    if (ast->u.try_.catch_body) {
        gen_stmt(gen, ast->u.try_.catch_body);
    }

    // try/catch 体已生成完 ⇒ 出栈（finally 体本身不算活动区域：那里的 break/continue
    // 由 finally_depth 那套"离开 finally"清理处理）
    if (has_finally) {
        gen->try_fin_head = tf_node.prev;
        gen->try_fin_depth--;
    }

    // --- finally 块（catch 结束自然落入这里）---
    int fin_pos = gen->chunk->len;
    // 回填 try 体入口那条 `OP_FINALLY A=1` 预备登记：目标 = 本层 FINALLY 指令
    if (prep_bx_pos >= 0) {
        int rel = fin_pos - prep_fin_pos;
        gen->chunk->code[prep_bx_pos] = (uint8_t)((rel >> 8) & 0xFF);
        gen->chunk->code[prep_bx_pos + 1] = (uint8_t)(rel & 0xFF);
    }
    patch_jmp_to(gen, jmp_finally, fin_pos);
    // 回填 CATCH 的 Bx：catch 体内再次 throw 时，仍要先执行本层 finally 再向外传播
    //   （`try { throw "first" } catch e { throw "second" } finally { ... }`）
    if (catch_fin_patch >= 0) {
        int rel = has_finally ? (fin_pos - catch_pos) : 0;
        gen->chunk->code[catch_fin_patch] = (uint8_t)((rel >> 8) & 0xFF);
        gen->chunk->code[catch_fin_patch + 1] = (uint8_t)(rel & 0xFF);
    }
    if (has_finally) {
        reg_encode_iABx(gen->chunk, OP_FINALLY, 0, 0, ast->line);
        // ★ 生成 finally 体期间登记"处在第几层 finally 里"：体内的 `break`/`continue`
        //   跳出时要先补"离开 finally"的清理（见 gen_stmt 的 AST_BREAK/AST_CONTINUE）
        gen->finally_depth++;
        gen_stmt(gen, ast->u.try_.finally_body);
        gen->finally_depth--;
        // 清除 finally 注册（A=4 = "finally 体结束"：除还原外还负责 break/continue 续跳）
        reg_encode_iABC(gen->chunk, OP_END_TRY, 4, 0, 0, ast->line);
    }
}

// ============================================================================
// throw
// ============================================================================

static void gen_throw(CodeGen* gen, Ast* ast) {
    int r = gen_expr(gen, ast->u.throw_.expr);
    // THROW iABC: throw R[A]
    reg_encode_iABC(gen->chunk, OP_THROW, r, 0, 0, ast->line);
    reg_free(gen, r);
}

// ============================================================================
// 类型定义语句（简化实现）
// ============================================================================

// 写 2 字节大端常量索引
static void cw_u16(CodeGen* gen, int v, int line) {
    chunk_write(gen->chunk, (uint8_t)((v >> 8) & 0xFF), line);
    chunk_write(gen->chunk, (uint8_t)(v & 0xFF), line);
}
static void cw_u8(CodeGen* gen, int v, int line) {
    chunk_write(gen->chunk, (uint8_t)(v & 0xFF), line);
}

// 结构体定义：指令头 iABx(op, A=0, Bx=名字常量) + 紧随元数据（布局与栈式一致）
static void gen_struct_def(CodeGen* gen, Ast* ast) {
    int method_count = ast->u.struct_def.method_count;

    int* method_name_consts = NULL;
    int* method_func_consts = NULL;
    if (method_count > 0) {
        method_name_consts = (int*)malloc(sizeof(int) * method_count);
        method_func_consts = (int*)malloc(sizeof(int) * method_count);
        // DCE：接下来这段循环里生成的函数都**属于这个 struct** ⇒ 注册时要带上所属类型名
        //   （名字通配的方法靠"所属类型是否被引用"过滤，没有它就是无主方法）。
        dce_set_method_owner(ast->u.struct_def.name);
        for (int i = 0; i < method_count; i++) {
            Ast* m = ast->u.struct_def.methods[i];
            if (m && m->kind == AST_FUNC_DEF) {
                ObjFunction* fn = gen_func_proto(gen, m);
                if (fn) gen_func_closure(gen, m, fn);   // 生成方法体字节码
                method_name_consts[i] = make_constant(
                    gen, val_obj((Object*)str_copy(m->u.func.name, (int)strlen(m->u.func.name))));
                method_func_consts[i] = fn ? make_constant(gen, val_obj((Object*)fn))
                                           : make_constant(gen, val_null());
            } else {
                method_name_consts[i] = make_constant(gen, val_null());
                method_func_consts[i] = make_constant(gen, val_null());
            }
        }
        dce_set_method_owner(NULL);   // 方法段结束，恢复"无主"
    }

    ObjString* struct_name = str_copy(ast->u.struct_def.name, (int)strlen(ast->u.struct_def.name));
    int name_const = make_constant(gen, val_obj((Object*)struct_name));

    reg_encode_iABx(gen->chunk, OP_STRUCT_DEF, 0, name_const, ast->line);
    // ★ 2026-11-10（P3）：字段数 u8 → **u16**（大端，与 impl/常量表的 u16 同序）。
    //   为什么必须改：字段数只写 1 字节 ⇒ 256 个字段被写成 0，运行期按"没有字段"建实例
    //   （旧实现为此在语义阶段直接报「最多 255 个字段」）。现在字段索引有了宽索引指令
    //   （OP_*_FIELD_W），定义头也必须能表达 >255 ⇒ 一并抬到 u16（上限 65535）。
    //   ⚠ 读取侧必须同步：VM 的 11_struct_face_enum.inc（OP_STRUCT_DEF）与
    //     debug.c 的 decode_trailing / bytecode_verify.c 的 scan_struct_def。
    cw_u16(gen, ast->u.struct_def.field_count, ast->line);
    // ★ 2026-12-13：方法数 u8 → **u16**（大端）。255 只是编码宽度，不是 VM 限制：
    //   方法调用按**名字**查表（OP_INVOKE_METHOD_TYPED / OP_GET_METHOD 带名字常量），
    //   抬宽只让定义头多 1 字节，运行期零成本。读取侧必须同步：VM 的
    //   11_struct_face_enum.inc、debug.c 的 decode_trailing、bytecode_verify.c 的
    //   scan_struct_def / OP_STRUCT_EXTEND（漏改会让整条字节码流错位）。
    cw_u16(gen, method_count, ast->line);

    // impl 声明的 face 名
    cw_u8(gen, ast->u.struct_def.impl_count, ast->line);
    for (int i = 0; i < ast->u.struct_def.impl_count; i++) {
        ObjString* impl_name = str_copy(ast->u.struct_def.impl_names[i],
                                        (int)strlen(ast->u.struct_def.impl_names[i]));
        cw_u16(gen, make_constant(gen, val_obj((Object*)impl_name)), ast->line);
    }

    // 泛型类型参数名
    cw_u8(gen, ast->u.struct_def.type_param_count, ast->line);
    for (int i = 0; i < ast->u.struct_def.type_param_count && ast->u.struct_def.type_params; i++) {
        ObjString* pn = str_copy(ast->u.struct_def.type_params[i],
                                 (int)strlen(ast->u.struct_def.type_params[i]));
        cw_u16(gen, make_constant(gen, val_obj((Object*)pn)), ast->line);
    }

    // 字段
    for (int i = 0; i < ast->u.struct_def.field_count; i++) {
        ObjString* fn = str_copy(ast->u.struct_def.field_names[i],
                                 (int)strlen(ast->u.struct_def.field_names[i]));
        cw_u16(gen, make_constant(gen, val_obj((Object*)fn)), ast->line);

        TypeInfo* ft = ast->u.struct_def.field_types ? ast->u.struct_def.field_types[i] : NULL;
        TypeKind field_type = ft ? ft->kind : TYPE_ANY;
        cw_u8(gen, field_type, ast->line);
        cw_u8(gen, (ft && ft->nullable) ? 1 : 0, ast->line);

        if (field_type == TYPE_STRUCT) {
            const char* stn = ft ? ft->struct_name : NULL;
            if (stn) {
                ObjString* tn = str_copy(stn, (int)strlen(stn));
                cw_u8(gen, 1, ast->line);
                cw_u16(gen, make_constant(gen, val_obj((Object*)tn)), ast->line);
            } else {
                cw_u8(gen, 0, ast->line);
            }
        }
        if (field_type == TYPE_PTR_GENERIC) {
            TypeKind elem = (ft && ft->element_type) ? ft->element_type->kind : TYPE_PTR;
            cw_u8(gen, elem, ast->line);
        }
        // ★ 2026-11-09：`Array[T]` 里 T 是 struct ⇒ 把类型名一起编进字节码。
        //   为什么：运行时 `StructFieldInfo` 此前**完全没有**数组元素类型（实测读出来是
        //   TYPE_PTR 默认值），于是 `jsons.fill` 只能把 JSON 数组原样塞进 `Array[Item]`
        //   字段（得到 Array[Dict]，字段声明类型被静默破坏）。
        //   ⚠ 布局变了 ⇒ LENO_BIN_VERSION / LENO_MODCACHE_VERSION 已 bump。
        if (field_type == TYPE_ARRAY) {
            const char* esn = (ft && ft->element_type) ? ft->element_type->struct_name : NULL;
            if (esn) {
                ObjString* en = str_copy(esn, (int)strlen(esn));
                cw_u8(gen, 1, ast->line);
                cw_u16(gen, make_constant(gen, val_obj((Object*)en)), ast->line);
            } else {
                // ★ 2026-11-11：元素不是 struct 时，把**标量元素类型**编进字节码。
                //   为什么：运行时 StructFieldInfo.element_type 此前对 `Array[int]` 是默认的
                //   TYPE_PTR ⇒ `jsons.fill` 只能把 JSON 数组原样塞进 `Array[int]`，字符串元素
                //   "2" 会真的躺进 Array[int]（静态类型说 int）⇒ 之后按 int48 读字符串指针，
                //   静默错值（实测 `tags[0]+tags[1]` 得 1391279286993 ✗）。
                //   ⚠ 布局变了 ⇒ LENO_BIN_VERSION / LENO_MODCACHE_VERSION 已同步 bump，
                //     且三处读取方（VM / debug.c / bytecode_verify.c）已同步。
                TypeKind ek = (ft && ft->element_type) ? ft->element_type->kind : TYPE_UNKNOWN;
                cw_u8(gen, 0, ast->line);
                cw_u8(gen, ek, ast->line);
            }
        }

        // ★ 2026-11-15：`Dict[K, V]` 的键 / 值类型（`jsons.fill` 逐项转换要用）。
        //   为什么必须：此前运行时的字段元数据里**完全没有**字典键值类型 ⇒
        //   `Dict[string, string]` 字段被 `{"a": 1}` 填成"值是 int"的字典，
        //   静态类型却说是 string（实测 `meta["a"].len()` 才在很远的地方报错 ✗）。
        //   布局：key_kind(u8) + value_kind(u8) + [V 是 struct 时：has_name(u8) + u16 常量]。
        //   ⚠ 读取侧必须同序：VM 的 11_struct_face_enum.inc、debug.c 的 decode_trailing、
        //     bytecode_verify.c 的 scan_struct_def（漏改会让整条字节码流错位）。
        //   ⚠ 布局变了 ⇒ LENO_BIN_VERSION / LENO_MODCACHE_VERSION 已同步 bump。
        if (field_type == TYPE_DICT) {
            TypeKind kk = (ft && ft->key_type) ? ft->key_type->kind : TYPE_UNKNOWN;
            TypeKind vk = (ft && ft->value_type) ? ft->value_type->kind : TYPE_UNKNOWN;
            cw_u8(gen, kk, ast->line);
            cw_u8(gen, vk, ast->line);
            if (vk == TYPE_STRUCT) {
                const char* vsn = (ft && ft->value_type) ? ft->value_type->struct_name : NULL;
                if (vsn) {
                    ObjString* vn = str_copy(vsn, (int)strlen(vsn));
                    cw_u8(gen, 1, ast->line);
                    cw_u16(gen, make_constant(gen, val_obj((Object*)vn)), ast->line);
                } else {
                    cw_u8(gen, 0, ast->line);
                }
            }
        }

        // ★ 2026-11-15：ARRAY / DICT 字段的**完整声明类型树**（自定界类型规格）。
        //   为什么：上面的 element_type / dict_key_type / dict_value_type 只记到"外层容器的
        //   直接元素"，容器套容器（`Dict[string, Array[int]]`、`Array[Dict[string,int]]`、
        //   `Dict[string, Dict[string,int]]`）的内层类型在运行时**没有记录** ⇒
        //   `jsons.fill` 只能原样放（实测 `["1"]` 的 "1"、`{"x":5}` 的 5 会留在声明为
        //   int / Dict 的位置，静态类型说谎 ✗）。
        //   格式复用 OP_TYPE_CHECK_SPEC 的**自定界类型规格**（kind u8 + 逐层孩子）⇒
        //   长度直接用 vm.c 的 type_spec_size 算，读取侧不会各写一份。
        //   ⚠ 布局变了 ⇒ LENO_BIN_VERSION / LENO_MODCACHE_VERSION 已同步 bump。
        if (field_type == TYPE_ARRAY || field_type == TYPE_DICT) {
            cg_emit_type_spec(gen, ft, ast->line);
        }

        Ast* def_expr = ast->u.struct_def.field_defaults ? ast->u.struct_def.field_defaults[i] : NULL;
        if (def_expr) {
            Value dv = ast_default_to_value(def_expr);
            if (val_is_null(dv) && def_expr->kind != AST_NULL) {
                // 只说"不许"不够 —— 最常踩的是「控件/对象类型字段想给个初值」（如 Label _l = new Label()），
                // 报错应当直接给出可操作的写法：可空字段 + null 默认 + 用前判空创建。
                // 字段类型名可得时（struct 字段）就写进提示里，能直接照抄 ✓
                const char* tn = (ft && ft->struct_name) ? ft->struct_name : NULL;
                if (tn) {
                    error_add_at_fmt(ERR_SEMANTIC, def_expr->line, def_expr->column,
                             "struct 字段 '%s' 的默认值必须是常量（数字/字符串/bool/null/数组/字典字面量）；"
                             "需要 '%s' 这类对象实例时，请改成可空字段并判空创建：'%s? %s = null'",
                             ast->u.struct_def.field_names[i], tn, tn, ast->u.struct_def.field_names[i]);
                } else {
                    error_add_at_fmt(ERR_SEMANTIC, def_expr->line, def_expr->column,
                             "struct 字段 '%s' 的默认值必须是常量（数字/字符串/bool/null/数组/字典字面量）；"
                             "需要对象实例时请改成可空字段（类型后加 '?'、默认 null），在使用前判空创建，或在 init/构造器里赋值",
                             ast->u.struct_def.field_names[i]);
                }
                cw_u8(gen, 0, ast->line);
            } else {
                cw_u8(gen, 1, ast->line);
                cw_u16(gen, make_constant(gen, dv), ast->line);
            }
        } else {
            cw_u8(gen, 0, ast->line);
        }
    }

    // 方法
    for (int i = 0; i < method_count; i++) {
        cw_u16(gen, method_name_consts[i], ast->line);
        cw_u16(gen, method_func_consts[i], ast->line);
    }

    // 构造 / 析构 标志与下标
    int ctor_idx = -1, dtor_idx = -1;
    for (int i = 0; i < method_count; i++) {
        Ast* m = ast->u.struct_def.methods[i];
        if (m && m->u.func.is_ctor) ctor_idx = i;
        if (m && m->u.func.is_dtor) dtor_idx = i;
    }
    uint8_t flags = 0;
    if (ctor_idx >= 0) flags |= 1;
    if (dtor_idx >= 0) flags |= 2;
    cw_u8(gen, flags, ast->line);
    if (ctor_idx >= 0) cw_u16(gen, ctor_idx, ast->line);   // ★ 2026-12-13：u8 → u16（>255 方法时下标不截断）
    if (dtor_idx >= 0) cw_u16(gen, dtor_idx, ast->line);

    // 关联常量
    cw_u16(gen, ast->u.struct_def.const_count, ast->line);   // ★ 2026-12-13：u8 → u16（上限 65535）
    for (int i = 0; i < ast->u.struct_def.const_count; i++) {
        ObjString* cn = str_copy(ast->u.struct_def.const_names[i],
                                 (int)strlen(ast->u.struct_def.const_names[i]));
        cw_u16(gen, make_constant(gen, val_obj((Object*)cn)), ast->line);
        Ast* ce = ast->u.struct_def.const_values[i];
        Value cv = ast_default_to_value(ce);
        cw_u16(gen, make_constant(gen, cv), ast->line);
    }

    // ★ 2026-11-10（P4 enum 载荷）：带载荷 enum 降级出来的 struct ⇒ 尾部多带一段
    //   "成员/参数名签名"，运行时 `==` 与 `jsons.encode` 靠它才知道 tag 对应哪个成员。
    //   形态：`progress(done,total);finished(path)`（构造代码：enum_payload_signature_text）
    //   ⚠ 读取侧必须同序：VM 的 OP_STRUCT_DEF、debug.c 的 decode_trailing、
    //     bytecode_verify.c 的 scan_struct_def，三处都在"关联常量"之后读这一段。
    if (ast->u.struct_def.enum_src && ast->u.struct_def.is_synthetic) {
        cw_u8(gen, 1, ast->line);
        char* sig = enum_payload_signature_text(ast->u.struct_def.enum_src);
        ObjString* ss = str_copy(sig ? sig : "", sig ? (int)strlen(sig) : 0);
        cw_u16(gen, make_constant(gen, val_obj((Object*)ss)), ast->line);
        free(sig);
    } else {
        cw_u8(gen, 0, ast->line);
    }

    if (method_name_consts) free(method_name_consts);
    if (method_func_consts) free(method_func_consts);
}

static void gen_enum_def(CodeGen* gen, Ast* ast) {
    // ★ 2026-11-10（P4 enum 载荷 步 2/6）：带载荷 enum 已经在语义阶段降级成**同名 struct**
    //   ⇒ 这里什么都不发（成员不是 int 常量；运行期只需要那份 struct 定义，
    //   它由 gen_struct_def 正常发射）。旧写法（payload_state == 0）逐字节不变 ✓
    if (ast->u.enum_def.payload_state != 0) return;

    int r = reg_alloc(gen);
    ObjString* nm = str_copy(ast->u.enum_def.name, (int)strlen(ast->u.enum_def.name));
    int name_const = make_constant(gen, val_obj((Object*)nm));

    reg_encode_iABx(gen->chunk, OP_ENUM_DEF, r, name_const, ast->line);
    cw_u16(gen, ast->u.enum_def.member_count, ast->line);   // ★ 2026-12-13：u8 → u16（上限 65535）
    for (int i = 0; i < ast->u.enum_def.member_count; i++) {
        ObjString* mn = str_copy(ast->u.enum_def.member_names[i],
                                 (int)strlen(ast->u.enum_def.member_names[i]));
        cw_u16(gen, make_constant(gen, val_obj((Object*)mn)), ast->line);
        Value mv = val_int_safe(ast->u.enum_def.member_values[i]);
        cw_u16(gen, make_constant(gen, mv), ast->line);
    }

    // 把 enum 定义对象绑定到它的符号槽位
    SymRef* ref = &ast->u.enum_def.ref;
    if (ref->kind == SYM_GLOBAL) {
        emit_defglobal(gen, r, ref->index, ast->line);
    } else if (ref->kind == SYM_LOCAL || ref->kind == SYM_PARAM) {
        emit_mov(gen, ref->index, r, ast->line);
    } else if (ref->kind == SYM_MODULE) {
        reg_encode_iABx(gen->chunk, OP_SET_MODULE_VAR, r, ref->index, ast->line);
    }
    reg_free(gen, r);
}

static void gen_face_def(CodeGen* gen, Ast* ast) {
    ObjString* nm = str_copy(ast->u.face_def.name, (int)strlen(ast->u.face_def.name));
    int name_const = make_constant(gen, val_obj((Object*)nm));

    reg_encode_iABx(gen->chunk, OP_FACE_DEF, 0, name_const, ast->line);
    cw_u16(gen, ast->u.face_def.method_count, ast->line);   // ★ 2026-12-13：u8 → u16（上限 65535）
    cw_u8(gen, ast->u.face_def.type_param_count, ast->line);

    for (int i = 0; i < ast->u.face_def.type_param_count && ast->u.face_def.type_params; i++) {
        ObjString* pn = str_copy(ast->u.face_def.type_params[i],
                                 (int)strlen(ast->u.face_def.type_params[i]));
        cw_u16(gen, make_constant(gen, val_obj((Object*)pn)), ast->line);
    }

    for (int i = 0; i < ast->u.face_def.method_count; i++) {
        ObjString* mn = str_copy(ast->u.face_def.method_names[i],
                                 (int)strlen(ast->u.face_def.method_names[i]));
        cw_u16(gen, make_constant(gen, val_obj((Object*)mn)), ast->line);
        int pc = ast->u.face_def.method_param_counts ? ast->u.face_def.method_param_counts[i] : 0;
        cw_u8(gen, pc, ast->line);
        TypeInfo* rt = ast->u.face_def.method_return_types ? ast->u.face_def.method_return_types[i] : NULL;
        cw_u8(gen, rt ? (uint8_t)rt->kind : (uint8_t)TYPE_INFER, ast->line);
        for (int j = 0; j < pc; j++) {
            TypeInfo* pt = ast->u.face_def.method_param_types
                               ? ast->u.face_def.method_param_types[i][j] : NULL;
            cw_u8(gen, pt ? (uint8_t)pt->kind : (uint8_t)TYPE_INFER, ast->line);
        }
    }
}

// cstruct 定义：iABx(op, A=目标寄存器, Bx=名字常量) + 紧随元数据
//   field_count(1) total_size(2) alignment(1) is_packed(1) explicit_align(1)
//   每字段：name_const(2) type(1) offset(2) array_dim(2) bit_offset(1) bit_width(1)
//           struct_name_const(2, 0xFFFF=无) + TYPE_PTR_GENERIC 时再 1 字节元素类型
//   （bit_offset/bit_width 是 2026-11-12 加的位域支持，宽 0 = 普通字段）
// VM 侧 OP_CSTRUCT_DEF 按同样顺序读（与栈式 op_cstruct.inc 的布局一致）
static void gen_cstruct_def(CodeGen* gen, Ast* ast) {
    int r = reg_alloc(gen);
    ObjString* cstruct_name = str_copy(ast->u.cstruct_def.name,
                                       (int)strlen(ast->u.cstruct_def.name));
    int name_const = make_constant(gen, val_obj((Object*)cstruct_name));

    reg_encode_iABx(gen->chunk, OP_CSTRUCT_DEF, r, name_const, ast->line);
    cw_u8(gen, ast->u.cstruct_def.field_count, ast->line);
    cw_u16(gen, ast->u.cstruct_def.total_size, ast->line);
    cw_u8(gen, ast->u.cstruct_def.alignment, ast->line);
    cw_u8(gen, ast->u.cstruct_def.is_packed ? 1 : 0, ast->line);
    cw_u8(gen, (uint8_t)ast->u.cstruct_def.explicit_align, ast->line);

    for (int i = 0; i < ast->u.cstruct_def.field_count; i++) {
        ObjString* fn = str_copy(ast->u.cstruct_def.field_names[i],
                                 (int)strlen(ast->u.cstruct_def.field_names[i]));
        cw_u16(gen, make_constant(gen, val_obj((Object*)fn)), ast->line);

        TypeInfo* ft = ast->u.cstruct_def.field_types ? ast->u.cstruct_def.field_types[i] : NULL;
        TypeKind fk = ft ? ft->kind : TYPE_ANY;
        cw_u8(gen, fk, ast->line);
        cw_u16(gen, ast->u.cstruct_def.field_offsets ? ast->u.cstruct_def.field_offsets[i] : 0, ast->line);
        cw_u16(gen, ast->u.cstruct_def.field_array_dims ? ast->u.cstruct_def.field_array_dims[i] : 0, ast->line);
        // ★ 2026-11-12：位域（`u32 a : 3`）—— 单元内位偏移 + 位宽（0 = 普通字段）
        cw_u8(gen, (uint8_t)(ast->u.cstruct_def.field_bit_offsets
                                 ? ast->u.cstruct_def.field_bit_offsets[i] : 0), ast->line);
        cw_u8(gen, (uint8_t)(ast->u.cstruct_def.field_bit_widths
                                 ? ast->u.cstruct_def.field_bit_widths[i] : 0), ast->line);

        if (fk == TYPE_CSTRUCT && ft && ft->struct_name) {
            cw_u16(gen, make_constant(gen, val_obj((Object*)str_copy(
                          ft->struct_name, (int)strlen(ft->struct_name)))), ast->line);
        } else {
            cw_u16(gen, 0xFFFF, ast->line);
        }
        if (fk == TYPE_PTR_GENERIC) {
            TypeKind elem = (ft && ft->element_type) ? ft->element_type->kind : TYPE_PTR;
            cw_u8(gen, elem, ast->line);
        }
    }

    // 定义对象绑定到符号槽位（与 enum/struct 定义一致）
    SymRef* ref = &ast->u.cstruct_def.ref;
    if (ref->kind == SYM_GLOBAL) {
        emit_defglobal(gen, r, ref->index, ast->line);
    } else if (ref->kind == SYM_LOCAL || ref->kind == SYM_PARAM) {
        emit_mov(gen, ref->index, r, ast->line);
    } else if (ref->kind == SYM_MODULE) {
        reg_encode_iABx(gen->chunk, OP_SET_MODULE_VAR, r, ref->index, ast->line);
    }
    reg_free(gen, r);
}

static void gen_clib_def(CodeGen* gen, Ast* ast) {
    (void)gen; (void)ast;
    // 简化：clib 定义不生成字节码
}

static void gen_cfunc_decl(CodeGen* gen, Ast* ast) {
    (void)gen; (void)ast;
    // 简化：cfunc 声明不生成字节码
}

static void gen_alias(CodeGen* gen, Ast* ast) {
    // 纯类型别名（`alias Handler = func(Event):bool`）：编译期语法糖，不发指令
    if (!ast->u.alias.expr) return;

    // 值别名（`alias Disabled = Enum.Member`）：必须求值并绑定到符号，
    // 否则别名在使用处是 null（枚举值别名整类失效 ✗）
    int r = gen_expr(gen, ast->u.alias.expr);
    SymRef* ref = &ast->u.alias.ref;
    if (ref->kind == SYM_GLOBAL) {
        emit_defglobal(gen, r, ref->index, ast->line);
    } else if (ref->kind == SYM_MODULE) {
        reg_encode_iABx(gen->chunk, OP_SET_MODULE_VAR, r, ref->index, ast->line);
    } else if (ref->kind == SYM_LOCAL || ref->kind == SYM_PARAM) {
        if (ref->index >= gen->next_reg) {
            gen->next_reg = ref->index + 1;
            if (gen->next_reg > gen->max_reg) gen->max_reg = gen->next_reg;
        }
        emit_mov(gen, ref->index, r, ast->line);
    }
    reg_free(gen, r);
}

// ============================================================================
// 解构声明
// ============================================================================

// 解构声明：把目标变量的值写到它的槽位。
//   变量槽位来自语义分析写好的 refs（别再 scope_resolve —— codegen 阶段的作用域
//   已不对应声明点）。
// 两种形态：
//   1) 多返回值调用：`var[int,string](a, b) = f()` → CALL 的 nresults = 槽位数，
//      结果落在连续寄存器，再逐个搬到变量槽。
//   2) 数组/字典解构：`var[int,int](a, b) = arr` / `var[...](x) = d["k"]`
//      → 对源对象做 OP_INDEX（字典用键名，数组用序号）。
static void gen_destruct_decl(CodeGen* gen, Ast* ast) {
    int n = ast->u.destruct_decl.slot_count;
    Ast* init = ast->u.destruct_decl.init;
    if (n <= 0 || !init) return;

    SymRef* refs = ast->u.destruct_decl.refs;
    int line = ast->line;

    // 把值 value_reg 写入第 i 个目标变量
    #define DESTRUCT_STORE(_i, _val_reg)                                          \
        do {                                                                      \
            SymRef* _r = (refs && refs[(_i)].name) ? &refs[(_i)] : NULL;          \
            if (_r) {                                                             \
                if (_r->kind == SYM_LOCAL || _r->kind == SYM_PARAM) {             \
                    if (_r->index != (_val_reg)) emit_mov(gen, _r->index, (_val_reg), line); \
                } else if (_r->kind == SYM_GLOBAL) {                              \
                    emit_setglobal(gen, (_val_reg), _r->index, line);             \
                } else if (_r->kind == SYM_UPVALUE) {                             \
                    emit_setupval(gen, (_val_reg), _r->index, line);              \
                } else if (_r->kind == SYM_MODULE) {                              \
                    reg_encode_iABx(gen->chunk, OP_SET_MODULE_VAR, (_val_reg), _r->index, line); \
                }                                                                 \
            }                                                                     \
        } while (0)

    // ★ 只有**确实返回多个值**的调用才能按"结果区连续"处理：
    //   `make_array()` 返回 Array[int]（一个值），若也按多返回值收发就会把数组本身
    //   当成第 1 个返回值、其余槽位读到垃圾 ✗（实测 test_destruct 得 [object]）
    int init_is_multi = (init->cached_type && init->cached_type->kind == TYPE_MULTI_RET);

    // --- 情形 1：多返回值调用 ---
    //   注意 `var{"code": int, "msg": string}(c, m) = f()` 也是这种形态：
    //   花括号里的键名只是"带键名的多返回值类型"标注，并不是字典解构。
    //   所以这里不看 is_dict，只看 init 是不是一次调用。
    //   跨模块的 `mod.f()` 是 AST_MODULE_CALL，同样要按"结果区连续"处理。
    if (init->kind == AST_MODULE_CALL && n > 0 && init_is_multi) {   // ★ n>=1：单槽也走多返回值路径
        // 与普通跨模块调用**共用**同一套准备（模块对象解析 / callee / 实参 / 默认参数）。
        // ⚠ 此前这里自带一份简化实现：模块对象只认 lib_ref 与 root_scope 兜底，
        //   于是"模块 A 的方法里调用模块 B 的多返回值函数"解析不到模块对象 ⇒ 发 nil
        //   ⇒ `nil["f"]` 报「下标访问: 对象不支持索引」（LenoSDL3 sdl_titlebar.leno:331）。
        int expected = 0;
        int base = gen_module_call_prep(gen, init, n, &expected);
        emit_call(gen, base, expected, n, line);
        for (int i = 0; i < n; i++) {
            DESTRUCT_STORE(i, base + i);
        }
        reg_free_block(gen, base);
        return;
    }

    if (init->kind == AST_CALL && n > 0 && init_is_multi) {   // ★ n>=1：单槽也走多返回值路径

        // 走公共的多返回值调用生成：方法调用（GET_METHOD）、默认参数补齐都一致
        int base = gen_call_multi(gen, init, n, line);
        for (int i = 0; i < n; i++) {
            DESTRUCT_STORE(i, base + i);
        }
        reg_free_block(gen, base);
        return;
    }

    // --- 情形 2：数组 / 字典解构 ---
    int src = gen_expr(gen, init);
    for (int i = 0; i < n; i++) {
        SymRef* r = (refs && refs[i].name) ? &refs[i] : NULL;
        if (!r || (!r->name)) continue;

        int idx_reg = reg_alloc(gen);
        if (ast->u.destruct_decl.is_dict) {
            const char* key = (ast->u.destruct_decl.slot_keys && ast->u.destruct_decl.slot_keys[i])
                                  ? ast->u.destruct_decl.slot_keys[i] : NULL;
            if (!key) { reg_free(gen, idx_reg); continue; }
            int c = make_constant(gen, val_obj((Object*)str_copy(key, (int)strlen(key))));
            emit_loadk_to(gen, idx_reg, c, line);
        } else {
            emit_loadi_to(gen, idx_reg, i, line);
        }

        // 有默认值的槽位：`dst = src[key] ?? 默认`
        //   顺序必须先取到临时再判空 —— 不能直接 OP_INDEX 到目标槽位后再判
        //   （那样默认值会覆盖"取到但为 null"和"真取不到"两种情况以外的正常值）
        Ast* def = (ast->u.destruct_decl.slot_defaults) ? ast->u.destruct_decl.slot_defaults[i] : NULL;

        // 目标不是局部槽位时，先取到临时再写回（OP_INDEX 的目标不能跨到全局）
        int is_local_slot = (r->kind == SYM_LOCAL || r->kind == SYM_PARAM);
        if (def == NULL && is_local_slot && r->index != src) {
            reg_encode_iABC(gen->chunk, OP_INDEX, r->index, src, idx_reg, line);
        } else {
            int tmp = reg_alloc(gen);
            reg_encode_iABC(gen->chunk, OP_INDEX, tmp, src, idx_reg, line);
            if (def) {
                // 与 TOK_NULL_COALESCE 的 codegen 同口径（codegen_expr.c）：
                //   只认 null —— 0 / false / "" 都要保留
                int isnull = reg_alloc(gen);
                emit_is_null(gen, isnull, tmp, line);
                int jmp = emit_jmp_if_false(gen, isnull, line);   // 非 null → 跳过默认值
                reg_free(gen, isnull);
                gen_expr_to(gen, def, tmp);
                patch_jmp(gen, jmp);
            }
            DESTRUCT_STORE(i, tmp);
            reg_free(gen, tmp);
        }
        reg_free(gen, idx_reg);
    }
    reg_free(gen, src);
    #undef DESTRUCT_STORE
}

// ============================================================================
// import / export / use
// ============================================================================

static void gen_import(CodeGen* gen, Ast* ast) {
    const char* mod = ast->u.import.module_name;
    if (!mod) return;

    // 原生模块（times / io / jsons ...）：运行时加载，确保方法表已注册
    // 是否原生模块：用原生注册表探测。
    // 不能靠"名字里有没有 .leno"来判断 —— `import multi_ret_mod`（不带后缀）
    // 同样是 .leno 源码模块，会被误当作原生模块加载（模块对象为 null，
    // 后续 mod.func() 全部失败）。
    extern int native_init_module(const char* name);
    int is_native_mod = (native_init_module(mod) == 0);

    // 别名：显式 alias 优先，否则用模块名（去掉路径与后缀）
    const char* alias = ast->u.import.alias;
    char* extracted = NULL;
    if (!alias) {
        const char* base = strrchr(mod, '/');
        if (!base) base = strrchr(mod, '\\');
        if (!base) base = mod; else base++;
        const char* dot = strrchr(base, '.');
        if (dot && dot > base) {
            extracted = (char*)malloc((size_t)(dot - base) + 1);
            memcpy(extracted, base, (size_t)(dot - base));
            extracted[dot - base] = '\0';
        } else {
            extracted = strdup(base);
        }
        alias = extracted;
    }

    // ★ 登记别名 → 是否原生模块。
    //   调用点（gen_module_call）必须据此选路径：原生模块走 OP_MODULE_CALL，
    //   .leno 模块走「取模块对象 → exports[方法名] → CALL」。
    //   两者的 AST_MODULE_CALL 字段完全一致（module_name 是别名、lib_ref 无信息），
    //   只能在这里留下线索。
    codegen_record_module_alias(gen, alias, mod, is_native_mod);

    if (is_native_mod) {
        int r = reg_alloc(gen);
        int cidx = make_constant(gen, val_obj((Object*)str_new(mod, (int)strlen(mod))));
        reg_encode_iABx(gen->chunk, OP_LOAD_NATIVE_MODULE, r, cidx, ast->line);
        reg_free(gen, r);
        if (extracted) free(extracted);
        return;
    }

    // --- .leno 源码模块 ---
    // 编译期：加载并编译模块（产出 ObjModule + init_chunk）
    // 运行期：OP_INIT_LENOMODULE 执行 init_chunk，再把模块对象绑到别名变量


    // .leno 模块文件：没写后缀就补 .leno（`import multi_ret_mod` 是合法写法）
    char mod_path_buf[512];
    const char* mod_path = mod;
    if (!strstr(mod, ".leno") && strlen(mod) + 6 < sizeof(mod_path_buf)) {
        snprintf(mod_path_buf, sizeof(mod_path_buf), "%s.leno", mod);
        mod_path = mod_path_buf;
    }

    const char* current_file = error_get_filename();
    ObjModule* module = load_module_file(mod_path, current_file, alias);

    if (!module) {
        if (!error_has_any()) {
            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                             "无法加载模块 '%s'", mod);
        }
        if (extracted) free(extracted);
        return;
    }

    int r = reg_alloc(gen);
    int cidx = make_constant(gen, val_obj((Object*)module));
    emit_loadk_to(gen, r, cidx, ast->line);
    reg_encode_iABC(gen->chunk, OP_INIT_LENOMODULE, r, 0, 0, ast->line);

    // 模块对象绑定到别名（全局 / 模块变量 / 局部）
    Symbol* sym = scope_resolve(gen->sem->root_scope, alias);
    if (sym) {
        if (sym->kind == SYM_GLOBAL) {
            emit_defglobal(gen, r, sym->index, ast->line);
        } else if (sym->kind == SYM_MODULE) {
            reg_encode_iABx(gen->chunk, OP_SET_MODULE_VAR, r, sym->index, ast->line);
        } else if (sym->kind == SYM_LOCAL || sym->kind == SYM_PARAM) {
            if (sym->index >= gen->next_reg) {
                gen->next_reg = sym->index + 1;
                if (gen->next_reg > gen->max_reg) gen->max_reg = gen->next_reg;
            }
            emit_mov(gen, sym->index, r, ast->line);
        }
    }
    reg_free(gen, r);
    if (extracted) free(extracted);
}

static void gen_export(CodeGen* gen, Ast* ast) {
    // 导出：生成声明的代码
    if (ast->u.export.decl) {
        gen_stmt(gen, ast->u.export.decl);
    }
}

static void gen_use(CodeGen* gen, Ast* ast) {
    (void)gen; (void)ast;
    // use 语句不生成字节码
}

// ============================================================================
// 模块语句生成
// ============================================================================

void gen_stmt_module(CodeGen* gen, Ast* ast) {
    // 简化：复用 gen_stmt
    gen_stmt(gen, ast);
}

void gen_block_module(CodeGen* gen, Ast* ast) {
    if (!ast) return;
    int n = ast->u.block.count;
    for (int i = 0; i < n; i++) {
        gen_stmt_module(gen, ast->u.block.items[i]);
    }
}

// ============================================================================
// 默认值生成
// ============================================================================

void gen_default_value(CodeGen* gen, Ast* default_expr) {
    // 简化：求值默认表达式
    gen_expr(gen, default_expr);
}

// ============================================================================
// 数组 append（公共函数）
// ============================================================================

void gen_array_add(CodeGen* gen, Ast* receiver_ast, Ast* arg_ast, int need_result, int line) {
    int obj_reg = gen_expr(gen, receiver_ast);
    // ★ 2026-12-04（压测）：按**数组元素声明类型**生成实参（容器字面量逐元素转换）+ 标量 CAST
    TypeInfo* rt = cg_decl_type_of(gen, receiver_ast);
    int rt_owned = 0;
    if (!rt) { rt = infer_expr_type(gen->sem, receiver_ast); rt_owned = 1; }
    TypeInfo* elem = (rt && rt->kind == TYPE_ARRAY) ? rt->element_type : NULL;
    int val_reg = reg_alloc(gen);
    cg_gen_typed_initializer(gen, arg_ast, val_reg, elem);
    if (elem) cg_cast_value_to(gen, elem->kind, arg_ast, val_reg, line);
    if (rt_owned && rt) type_free(rt);
    // ARRAY_APPEND: append R[A] to R[B], R[A] = new len
    reg_encode_iABC(gen->chunk, OP_ARRAY_APPEND, val_reg, obj_reg, need_result, line);
    reg_free(gen, val_reg);
    reg_free(gen, obj_reg);
}

void gen_array_add_by_symbol(CodeGen* gen, Symbol* var_sym, Ast* arg_ast, int need_result, int line) {
    TypeInfo* elem = (var_sym && var_sym->type && var_sym->type->kind == TYPE_ARRAY)
                         ? var_sym->type->element_type : NULL;
    int val_reg = reg_alloc(gen);
    cg_gen_typed_initializer(gen, arg_ast, val_reg, elem);
    if (elem) cg_cast_value_to(gen, elem->kind, arg_ast, val_reg, line);
    // ARRAY_APPEND: append R[A] to R[B]
    reg_encode_iABC(gen->chunk, OP_ARRAY_APPEND, val_reg, var_sym->index, need_result, line);
    reg_free(gen, val_reg);
}

// ============================================================================
// 跨模块 extend（2026-11-02，设计见 LenoDocsSrc/site/struct_extend_设计草案.html 第 12 节）
// ----------------------------------------------------------------------------
// 发 `OP_STRUCT_EXTEND`（iABx：Bx = 类型名常量；后跟 u16 方法数 + 每项 [u16 名字, u16 函数]）。
//   同文件的 extend **不走这里**：语义阶段已把方法并进目标 struct 的 methods 数组，
//   按普通 struct 方法编译（零改动搬运 ✓）。
//   跨模块时方法体在本模块编译，运行期由 VM 追加进目标 class —— 方法调用走
//   `struct_method_lookup(def, name)` 按名字查表，所以不需要编译期索引 ✓
// ============================================================================
static void gen_struct_extend(CodeGen* gen, Ast* ast) {
    if (!gen || !ast || ast->kind != AST_EXTEND_DEF) return;
    if (!ast->u.extend_def.module_name) return;          // 同文件：已并进 struct
    int n = ast->u.extend_def.method_count;
    if (n <= 0) return;

    int* name_consts = (int*)malloc(sizeof(int) * (size_t)n);
    int* fn_consts = (int*)malloc(sizeof(int) * (size_t)n);
    if (!name_consts || !fn_consts) {
        free(name_consts);
        free(fn_consts);
        return;
    }

    // 方法体照 struct 方法那条路径编译（DCE 也要知道它们属于哪个类型 ✓）
    dce_set_method_owner(ast->u.extend_def.type_name);
    int real = 0;
    for (int i = 0; i < n; i++) {
        Ast* m = ast->u.extend_def.methods[i];
        if (!m || m->kind != AST_FUNC_DEF || !m->u.func.name) continue;
        ObjFunction* fn = gen_func_proto(gen, m);
        if (fn) gen_func_closure(gen, m, fn);
        name_consts[real] = make_constant(
            gen, val_obj((Object*)str_copy(m->u.func.name, (int)strlen(m->u.func.name))));
        fn_consts[real] = fn ? make_constant(gen, val_obj((Object*)fn))
                             : make_constant(gen, val_null());
        real++;
    }
    dce_set_method_owner(NULL);

    // ★ 2026-12-13：OP_STRUCT_EXTEND 的方法数 u8 → **u16**（与 struct 定义头同步）。
    //   旧限 255 只是编码宽度；方法调用按名字查表，抬宽不影响派发。
    //   这里仍兜一道，确保不会写出**损坏的字节码**（超出 u16 语义层已报错）。
    if (real > 65535) {
        free(name_consts);
        free(fn_consts);
        return;
    }

    if (real > 0) {
        ObjString* tn = str_copy(ast->u.extend_def.type_name,
                                 (int)strlen(ast->u.extend_def.type_name));
        int type_const = make_constant(gen, val_obj((Object*)tn));
        reg_encode_iABx(gen->chunk, OP_STRUCT_EXTEND, 0, type_const, ast->line);
        cw_u16(gen, (int)real, ast->line);
        for (int i = 0; i < real; i++) {
            cw_u16(gen, name_consts[i], ast->line);
            cw_u16(gen, fn_consts[i], ast->line);
        }
    }

    free(name_consts);
    free(fn_consts);
}