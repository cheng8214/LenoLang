// ============================================================================
// 寄存器式 codegen：函数生成
// ============================================================================

#include "codegen.h"
#include "include/leno_dce.h"

// 当前模块（用于设置函数所属模块）
static ObjModule* g_current_module = NULL;

void codegen_set_module(ObjModule* module) {
    g_current_module = module;
    // DCE 引用图：编译单元栈与模块归属同步（NULL = 回到入口程序单元）。
    // 单元决定"槽位引用"解析到哪个模块的函数表 ⇒ 必须与 g_current_module 同源。
    if (module) dce_enter_unit(module);
    else dce_exit_unit();
}

// （原 `codegen_set_func_dict` / `g_func_dict`：模块编译第 4 步的 func_dict 用过的接口。
//   那个字典**没有任何读取点**（"兼容旧 API"的遗留），2026-09-25 与第 4 步一并删除，
//   说明见 module_compiler.c 第 4 步的注释。）

// 前向声明
static int ast_has_try(Ast* ast);
static int ast_list_has_try(AstList* list);
static int ast_return_count(Ast* ast, int* found, int* must);
static int ast_list_return_count(AstList* list, int* found, int* must);

static int ast_list_has_try(AstList* list) {
    for (int i = 0; i < list->count; i++) {
        if (ast_has_try(list->items[i])) return 1;
    }
    return 0;
}

static int ast_has_try(Ast* ast) {
    if (!ast) return 0;
    switch (ast->kind) {
        case AST_TRY: return 1;
        case AST_BLOCK: return ast_list_has_try(&ast->u.block);
        case AST_IF: return ast_has_try(ast->u.if_.then) || ast_has_try(ast->u.if_.else_);
        case AST_WHILE: return ast_has_try(ast->u.while_.body);
        case AST_FOR: return ast_has_try(ast->u.for_.body);
        case AST_SWITCH: {
            // ★ 2026-10-30：switch 的 case/default 体也是函数体的一部分。漏掉这一支
            //   ⇒ 函数若**只在 switch 里**写 try/defer，has_try 仍为 0 ⇒ VM 的
            //   FRAME_TRY_VALID 为假 ⇒ `break` 的 OP_FIN_GOTO、`return` 的 finally
            //   全被跳过（defer 不执行、静默错值；实测 break 出 switch 丢 defer）。
            for (int i = 0; i < ast->u.switch_.case_count; i++) {
                if (ast_has_try(ast->u.switch_.cases[i].body)) return 1;
            }
            return ast_has_try(ast->u.switch_.default_body);
        }
        default: return 0;
    }
}

static int ast_list_return_count(AstList* list, int* found, int* must) {
    for (int i = 0; i < list->count; i++) {
        ast_return_count(list->items[i], found, must);
    }
    return 0;
}

static int ast_return_count(Ast* ast, int* found, int* must) {
    if (!ast) return 0;
    switch (ast->kind) {
        case AST_RETURN:
            (*found)++;
            return 1;
        case AST_RETURN_MULTI:
            *must = 1;
            (*found)++;
            return 1;
        case AST_BLOCK:
            return ast_list_return_count(&ast->u.block, found, must);
        case AST_IF:
            ast_return_count(ast->u.if_.then, found, must);
            ast_return_count(ast->u.if_.else_, found, must);
            return 0;
        case AST_WHILE:
            ast_return_count(ast->u.while_.body, found, must);
            return 0;
        case AST_FOR:
            ast_return_count(ast->u.for_.body, found, must);
            return 0;
        case AST_SWITCH: {
            // 与 ast_has_try 同理：只在 switch 里 return 的函数也要被统计到
            for (int i = 0; i < ast->u.switch_.case_count; i++) {
                ast_return_count(ast->u.switch_.cases[i].body, found, must);
            }
            ast_return_count(ast->u.switch_.default_body, found, must);
            return 0;
        }
        default: return 0;
    }
}

// ============================================================================
// 函数原型生成
// ============================================================================

ObjFunction* gen_func_proto(CodeGen* gen, Ast* ast) {
    (void)gen; // 模块归属取全局 g_current_module，此处不用 gen
    // 创建函数对象（栈式基线做法：直接 gc_alloc + 单独 malloc Chunk）
    ObjFunction* func = (ObjFunction*)gc_alloc(sizeof(ObjFunction), OBJ_FUNCTION);
    if (!func) return NULL;

    func->arity = ast->u.func.pcnt;
    func->name = strdup(ast->u.func.name);
    func->chunk = (Chunk*)malloc(sizeof(Chunk));
    if (func->chunk) chunk_init(func->chunk);
    func->upvalue_count = ast->u.func.upvalue_count;
    func->local_count = ast->u.func.local_count;
    func->has_try = ast_has_try(ast->u.func.body);
    func->param_types = NULL;
    func->param_generic_names = NULL;
    func->param_generic_count = 0;
    func->module = g_current_module;
    func->type_param_count = ast->u.func.type_param_count;
    func->type_param_names = NULL;
    func->type_param_constraints = NULL;
    // ★ 2026-12-04（压测）：**函数级泛型名必须落到运行期函数对象上** ——
    //   寄存器式改造（0f0cf529）把这段丢了（栈式基线 c07a9f66 是有的）⇒
    //   `new Result[T]()` 这类"泛型函数体里 new 泛型 struct"在 11_struct_face_enum.inc
    //   的实参替换里失去了推断依据，实例的 generic_type_args 停在字面 "T"：
    //   实测 `type(res.ok(5))` == "Result[T]"（应为 Result[int]）⇒ jsons.fill 按声明
    //   类型转换也失效（静态类型说 int，运行期原样装 string）。
    if (ast->u.func.type_param_count > 0 && ast->u.func.type_params) {
        func->type_param_names = (char**)malloc(sizeof(char*) * ast->u.func.type_param_count);
        if (func->type_param_names) {
            for (int tpi = 0; tpi < ast->u.func.type_param_count; tpi++) {
                func->type_param_names[tpi] = ast->u.func.type_params[tpi]
                    ? strdup(ast->u.func.type_params[tpi]) : NULL;
            }
        }
        if (ast->u.func.type_param_constraints) {
            func->type_param_constraints = (char**)calloc((size_t)ast->u.func.type_param_count, sizeof(char*));
            if (func->type_param_constraints) {
                for (int tpi = 0; tpi < ast->u.func.type_param_count; tpi++) {
                    func->type_param_constraints[tpi] = ast->u.func.type_param_constraints[tpi]
                        ? strdup(ast->u.func.type_param_constraints[tpi]) : NULL;
                }
            }
        }
    }
    func->is_ctor = ast->u.func.is_ctor;
    // ★ async 标记必须落到**函数对象**上（运行期要用，见 ObjFunction.is_async 的注释）：
    //   `var f = some_async; f()` / 把 async 函数当参数传 / 绑定方法 这些写法
    //   静态判不出 async ⇒ 由 VM 在 OP_CALL 里按这个标记建协程。
    func->is_async = ast->u.func.is_async;
    func->return_count = 0;
    func->return_types = NULL;
    // ★ 2026-12-31：把声明返回类型落到运行期函数对象 —— 此前 return_count/return_types
    //   恒为 0/NULL（死字段），modules.meta 的导出签名 manifest 因此读不到返回类型。
    //   .lenm 序列化本就有这两个字段（读/写都兼容），这里只是开始真正填值；
    //   旧 .lenm 仍是 return_count=0，加载后 meta 返回类型退化为 any，不影响加载 ✓
    if (ast->u.func.return_type &&
        ast->u.func.return_type->kind != TYPE_UNKNOWN &&
        ast->u.func.return_type->kind != TYPE_INFER &&
        ast->u.func.return_type->kind != TYPE_NULL) {
        func->return_count = 1;
        func->return_types = (TypeKind*)malloc(sizeof(TypeKind));
        if (func->return_types) func->return_types[0] = ast->u.func.return_type->kind;
    }

    // 设置参数类型
    if (ast->u.func.param_types) {
        func->param_types = (TypeKind*)malloc(sizeof(TypeKind) * ast->u.func.pcnt);
        for (int i = 0; i < ast->u.func.pcnt; i++) {
            func->param_types[i] = ast->u.func.param_types[i]->kind;
        }
        // ★ 2026-12-04（压测）：逐参泛型名（`Ok[T](T val)` 的 val ⇒ "T"）——
        //   运行期 11_struct_face_enum.inc 的"按函数参数运行时值反推类型实参"靠它；
        //   寄存器式改造漏了这段（栈式基线有），`new X[T]()` 于是永远停在 "T"。
        int generic_count = 0;
        for (int i = 0; i < ast->u.func.pcnt; i++) {
            TypeInfo* ti = ast->u.func.param_types[i];
            if (!ti) continue;
            if (ti->kind == TYPE_GENERIC_PARAM && ti->type_param_name) {
                generic_count++;
            } else if (ti->kind == TYPE_STRUCT && ti->struct_name &&
                       ast->u.func.type_param_count > 0 && ast->u.func.type_params) {
                for (int tpi = 0; tpi < ast->u.func.type_param_count; tpi++) {
                    if (ast->u.func.type_params[tpi] &&
                        strcmp(ti->struct_name, ast->u.func.type_params[tpi]) == 0) {
                        generic_count++;
                        break;
                    }
                }
            }
        }
        if (generic_count > 0) {
            char** names = (char**)calloc((size_t)ast->u.func.pcnt, sizeof(char*));
            if (names) {
                for (int i = 0; i < ast->u.func.pcnt; i++) {
                    TypeInfo* ti = ast->u.func.param_types[i];
                    if (!ti) continue;
                    if (ti->kind == TYPE_GENERIC_PARAM && ti->type_param_name) {
                        names[i] = strdup(ti->type_param_name);
                    } else if (ti->kind == TYPE_STRUCT && ti->struct_name &&
                               ast->u.func.type_param_count > 0 && ast->u.func.type_params) {
                        for (int tpi = 0; tpi < ast->u.func.type_param_count; tpi++) {
                            if (ast->u.func.type_params[tpi] &&
                                strcmp(ti->struct_name, ast->u.func.type_params[tpi]) == 0) {
                                names[i] = strdup(ast->u.func.type_params[tpi]);
                                break;
                            }
                        }
                    }
                }
                func->param_generic_names = names;
                func->param_generic_count = generic_count;
            }
        }
    }

    // 检查返回值数量（简化：统计 return 个数，无法静态确定则置 -1）
    // TODO: 完整 ast_return_count 多路径分析（参考栈式 codegen_func.c）
    int found = 0, must = 0;
    ast_return_count(ast->u.func.body, &found, &must);
    if (must) {
        func->return_count = 1;
    } else if (found > 0) {
        func->return_count = 1;
    } else {
        func->return_count = 0;
    }

    // TODO: upvalue_indices / upvalue_is_local 字段在寄存器式 ObjFunction 中不存在
    // 寄存器式闭包捕获改用 OP_CLOSURE + OP_GETUPVAL/SETUPVAL，捕获信息由 codegen 阶段
    // 在 OP_CLOSURE 后续字节编码（参考栈式 OP_CLOSURE 实现）

    return func;
}

// ============================================================================
// 函数闭包生成
// ============================================================================

void gen_func_closure(CodeGen* gen, Ast* ast, ObjFunction* func) {
    // 生成函数体字节码到 func->chunk
    Chunk* saved_chunk = gen->chunk;
    // ★ 函数 chunk 继承**所属文件**名（照栈式 gen_func 的实现）：
    //   运行期异常 dict 的 `file`、调用栈里的 `func (file:line)` 都取
    //   `frame->chunk->filename` —— 不继承的话每个函数 chunk 的 filename 都是 NULL，
    //   报错与栈追溯只剩一个光秃秃的 `main (:16)`（examples/try catch/* 一整批差异）。
    if (saved_chunk && saved_chunk->filename && !func->chunk->filename) {
        func->chunk->filename = strdup(saved_chunk->filename);
    }
    gen->chunk = func->chunk;  // func->chunk 已是 Chunk*（malloc 出的实例）

    // 保存当前函数
    ObjFunction* saved_func = gen->current_func;
    gen->current_func = func;
    // DCE：本函数成为"引用归属"（函数体内发出的引用记在它名下；嵌套函数记成它的局部函数）。
    // ctor/dtor 标记必须带上 —— VM 按 ctor_index/dtor_index 隐式调用它们，静态没有引用点。
    dce_enter_func(func, ast->u.func.is_ctor, ast->u.func.is_dtor);
    // ★ 还要记住当前函数的 **AST**：gen_return 靠它取声明返回类型做规范化（C1）。
    //   嵌套函数（局部函数 / 方法）会层层覆盖，所以必须保存/恢复。
    Ast* saved_func_ast = gen->current_func_ast;
    gen->current_func_ast = ast;
    // T33：分析本函数体的"可原地追加"槽位。结果只在本函数体内有效 ⇒ 与寄存器分配器
    //   状态一样保存/恢复（嵌套函数会把它覆盖掉）。
    unsigned char saved_append_ok[MAX_REG];
    memcpy(saved_append_ok, gen->str_append_ok, sizeof(saved_append_ok));
    str_append_analyze(gen, ast->u.func.body);

    // ★ 必须保存/恢复寄存器分配器状态：函数体是独立寄存器空间。
    //   注意 free 栈要连**内容**一起保存 —— 只恢复 freetop 计数是不够的：
    //   内层函数会把 free_regs[0..] 覆盖成自己的小号码，外层恢复计数后就会
    //   拿到那些号码（常常正是 0/1 之类的变量槽位），把变量静默覆盖掉。
    int saved_next_reg = gen->next_reg;
    int saved_max_reg = gen->max_reg;
    int saved_freetop = gen->freetop;
    int saved_scope_base = gen->scope_base;
    // 析构条目也是**每函数独立**的：外层函数的条目不能泄漏进本函数
    // （否则 return 时会对外层变量发析构指令，槽位号还会撞车）
    int saved_dtor_count = gen->dtor_count;
    gen->dtor_count = 0;
    int saved_free_regs[MAX_REG];
    if (saved_freetop > 0) {
        memcpy(saved_free_regs, gen->free_regs, sizeof(int) * (size_t)saved_freetop);
    }

    // 重置寄存器分配器。
    // 关键：局部变量（参数 + 声明变量）的槽位号由语义分析分配，可能远大于 arity；
    // 临时寄存器必须从"所有槽位之上"开始，否则会覆盖变量（静默错值）。
    int base_reg = func->arity;
    if (func->local_count > base_reg) base_reg = func->local_count;
    gen->next_reg = base_reg;
    gen->max_reg = base_reg;
    gen->freetop = 0;
    gen->scope_base = base_reg;

    // ★ 2026-11-12（回调压测）：`Ptr[T]` / `Ptr[cstruct]` 形参在**函数入口自标注**。
    //   为什么不能只靠调用点：C 回调（`ffi.callback(fn, Cfunc)`）的实参是 **trampoline
    //   在 C 侧调用时填的**，没有 codegen 调用点 ⇒
    //     `cfunc Cmp(Ptr[V3] a, Ptr[V3] b)` + `cmp_v3` 里 `a[0].v`
    //   实测报「read_at 需要 Ptr[T] 类型指针（如 Ptr[u32]）」—— 形参是裸 Ptr。
    //   入口标注对普通调用是**幂等重复**（同一元素类型，后写覆盖前写），无副作用；
    //   顺带也覆盖了"跨模块调用 / 方法引用"等所有拿不到调用点标注的路径。
    //   形参槽位就是 0..pcnt-1（`base_reg = func->arity` 从 arity 起分配临时寄存器）。
    // 槽位声明类型表是按函数独立的（槽位号在函数间复用）⇒ 入口清零
    memset(gen->ptr_decl_local, 0, sizeof(gen->ptr_decl_local));
    memset(gen->decl_local_type, 0, sizeof(gen->decl_local_type));
    if (ast->u.func.param_types) {
        for (int i = 0; i < ast->u.func.pcnt; i++) {
            TypeInfo* pt = ast->u.func.param_types[i];
            if (i < MAX_REG) gen->decl_local_type[i] = pt;   // 容器写入补 CAST 用
            if (pt && pt->kind == TYPE_PTR_GENERIC && pt->element_type) {
                emit_ptr_elem_annotation(gen, i, pt->element_type, ast->line);
                if (i < MAX_REG) gen->ptr_decl_local[i] = pt;   // 赋值处补标注要用
            }
        }
    }

    // 生成函数体
    if (ast->u.func.body) {
        gen_stmt(gen, ast->u.func.body);
    }

    // 如果函数没有显式 return，补一个
    //   ★ 不再发 LOADNIL：OP_RETURN 在 nresults == 0（B 字段 = 1）时就返回 null，
    //     与原「LOADNIL + RETURN(nresults=1)」**结果完全相同**（两者都让调用方拿到 null），
    //     但空体函数从 2 条指令降到 1 条 —— 空函数调用基准里 callee 体就是这一条。
    //   ⚠ 仍保留 reg_alloc/reg_free：max_reg（→ local_count → locals 数组大小、GC 扫描范围）
    //     的记账必须与改动前逐位一致，不能顺手把槽位也省掉。
    //   ⚠ A 字段此时指向一个**未初始化**的寄存器，但 nresults==0 ⇒ VM 根本不读它
    //     （OP_RETURN: `Value result = (nresults >= 1) ? R(a) : val_null();`）。
    int r = reg_alloc(gen);
    emit_return(gen, r, 0, ast->line);
    reg_free(gen, r);

    // 寄存器高水位写回 local_count
    func->local_count = gen->max_reg;

    // ★ 2026-11-10（P3 可行性结论 → 只做"跑道提醒"，不做加宽）：
    //   寄存器号仍是 8 位（A/B/C 各 8 位，上限 255）。实测四个项目共 **16,245 个函数**，
    //   最高 `_ensureKeyNameMap` = 134、次高 130，≥150 的一个都没有 ⇒ 把寄存器加宽
    //   （等于给 ~60 条指令的操作数整体换编码）是**纯成本、零收益**，因此不做。
    //   但"撞上限"是硬错误、撞上时用户没有任何预警 ⇒ 这里给一条跑道提醒：
    //   高水位 ≥ 200 就报，并说清还剩多少、该拆什么。
    //   ⚠ 为什么不干脆把上限抬到 65535：见上 —— 那条路的代价是**所有**指令都要能寻址
    //     超过 255 的寄存器（不只是字段那 4 条），属全指令格式改造。
    if (gen->max_reg >= 200) {
        warning_add_at_fmt(WARN_REG_PRESSURE, ast->line, ast->column,
                           "函数 '%s' 的寄存器高水位是 %d（上限 255，只剩 %d 个槽位）："
                           "再涨就编不过了（会报「寄存器号超出 8 位上限」）。"
                           "处方：把长函数拆成几个小函数，或把一组相关局部量收进一个 struct"
                           "（struct 字段数上限已抬到 65535，装状态不受 255 限制）",
                           func->name ? func->name : "(匿名函数)",
                           gen->max_reg, 255 - gen->max_reg);
    }

    // 恢复（含寄存器分配器状态与 free 栈内容）
    dce_exit_func();   // 与上面的 dce_enter_func 配对
    gen->chunk = saved_chunk;
    gen->current_func = saved_func;
    gen->current_func_ast = saved_func_ast;
    gen->next_reg = saved_next_reg;
    gen->max_reg = saved_max_reg;
    gen->freetop = saved_freetop;
    gen->scope_base = saved_scope_base;
    gen->dtor_count = saved_dtor_count;
    if (saved_freetop > 0) {
        memcpy(gen->free_regs, saved_free_regs, sizeof(int) * (size_t)saved_freetop);
    }
}

// ============================================================================
// 函数定义语句
// ============================================================================

// 发射 OP_CLOSURE 及其捕获描述（紧随指令的非指令数据，每条 **4 字节**，保持
// 4 字节指令网格不变形 —— 否则后续指令偏移全错，反汇编与跳转调试都会失真）：
//   [is_local:u8][index:u8][is_value_capture:u8][pad:u8] × upvalue_count
void emit_closure_upvals(CodeGen* gen, int dst, int const_idx, Ast* ast) {
    reg_encode_iABx(gen->chunk, OP_CLOSURE, dst, const_idx, ast->line);
    int n = ast->u.func.upvalue_count;
    for (int i = 0; i < n; i++) {
        int is_local = (ast->u.func.upvalue_is_local && ast->u.func.upvalue_is_local[i]) ? 1 : 0;
        int index = (ast->u.func.upvalue_indices && ast->u.func.upvalue_indices[i] >= 0)
                        ? ast->u.func.upvalue_indices[i] : 0;
        int is_value_capture = (ast->u.func.upvalue_is_value_capture && ast->u.func.upvalue_is_value_capture[i]) ? 1 : 0;
        chunk_write(gen->chunk, (uint8_t)(is_local & 0xFF), ast->line);
        chunk_write(gen->chunk, (uint8_t)(index & 0xFF), ast->line);
        chunk_write(gen->chunk, (uint8_t)(is_value_capture & 0xFF), ast->line);
        chunk_write(gen->chunk, 0, ast->line);
    }
}

void gen_func(CodeGen* gen, Ast* ast) {
    // 1. 生成函数原型
    ObjFunction* func = gen_func_proto(gen, ast);

    // 2. 生成函数体
    gen_func_closure(gen, ast, func);

    // 3. 绑定到符号槽位
    SymRef* ref = &ast->u.func.ref;
    int const_idx = make_constant(gen, val_obj((Object*)func));

    // DCE def 点：登记"槽位 ← 函数"。槽位引用（OP_GETGLOBALFUNC / OP_CALL_GLOBAL_FUNC /
    // OP_GET_MODULE_VAR / OP_DEFINE_MODULE_FUNC）都靠它解析到具体的函数对象。
    // 局部/参数（嵌套函数）没有槽位，靠"跟随外层父函数"覆盖，不登记。
    if (ref->kind == SYM_GLOBAL_FUNC || ref->kind == SYM_MODULE) {
        dce_note_func_def(ref->index, func);
    } else {
        // 局部/参数位置（含匿名闭包落到某个槽位的形态）：没有槽位可解析 ⇒
        // 直接记一条"函数值引用"。注意**不能**对上面两种也这么干 —— 那样"只被定义、
        // 从未被调用"的顶层函数会因自己的定义而永远判活（整个 DCE 就失效了）。
        dce_note_func_value(func);
    }

    if (ref->kind == SYM_GLOBAL_FUNC) {
        int r = reg_alloc(gen);
        emit_closure_upvals(gen, r, const_idx, ast);
        emit_defglobalfunc(gen, r, ref->index, ast->line);
        reg_free(gen, r);
    } else if (ref->kind == SYM_LOCAL || ref->kind == SYM_PARAM) {
        // 局部（嵌套）函数：函数值写到该变量自己的寄存器
        int dst = ref->index;
        if (dst >= gen->next_reg) {
            gen->next_reg = dst + 1;
            if (gen->next_reg > gen->max_reg) gen->max_reg = gen->next_reg;
        }
        emit_closure_upvals(gen, dst, const_idx, ast);
    } else if (ref->kind == SYM_GLOBAL) {
        int r = reg_alloc(gen);
        emit_closure_upvals(gen, r, const_idx, ast);
        emit_defglobal(gen, r, ref->index, ast->line);
        reg_free(gen, r);
    } else if (ref->kind == SYM_MODULE) {
        // 模块内的函数：写进 module->globals[ref->index]
        int r = reg_alloc(gen);
        emit_closure_upvals(gen, r, const_idx, ast);
        // 编码必须与 VM 的 READ_Bx() 一致（模块槽位是 16 位 Bx，不是 8 位 B）
        reg_encode_iABx(gen->chunk, OP_DEFINE_MODULE_FUNC, r, ref->index, ast->line);
        reg_free(gen, r);
    }
}
