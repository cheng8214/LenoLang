#include "semantic_internal.h"
#include "include/module_symbol_table.h"

// 名字是否在「方法自己的类型形参」列表里（**影子**判定：方法级形参遮蔽 struct 级同名形参）。
// 2026-12-02（压测）：`Box[T] { func conv[T](T x): T }` 里方法的 T 与 struct 的 T 同名，
//   泛型实参的顺序代入必须**跳过**被方法遮蔽的那些名字 —— 否则接收者的 T 先被代掉，
//   方法的显式实参无处可代 ⇒ 形参按 struct 的 T 检查（把 int 当 SongRow 收下），
//   运行期才在字段访问处炸。
int sem_name_in_list(const char* name, char** names, int count) {
    if (!name || !names) return 0;
    for (int i = 0; i < count; i++) {
        if (names[i] && strcmp(names[i], name) == 0) return 1;
    }
    return 0;
}

// 取**方法自己声明**的类型形参名（排除语义阶段从 struct 注入的那份）。
//   为什么不能直接用 func_def->u.func.type_params：`Box[T] { func get(): T }` 会被注入 [T]，
//   与"方法自己写了 [T]"完全同形 ⇒ 影子判定/个数校验/返回类型代入都会错。
int sem_method_own_type_params(Ast* func_def, char*** out_names, int* out_count) {
    if (out_names) *out_names = NULL;
    if (out_count) *out_count = 0;
    if (!func_def || func_def->kind != AST_FUNC_DEF) return 0;
    if (func_def->u.func.type_params_from_struct) return 0;
    if (func_def->u.func.type_param_count > 0 && func_def->u.func.type_params) {
        if (out_names) *out_names = func_def->u.func.type_params;
        if (out_count) *out_count = func_def->u.func.type_param_count;
        return 1;
    }
    return 0;
}

// 把「实参类型」绑定到指定名字的泛型形参（**仅首次**，与 infer_generic_bindings 同口径）。
// 用于跨模块符号表：裸泛型形参（`func idf[U](U x)`）的 param_type_infos 槽位是 NULL，
//   只剩 param_generic_names[i] 能告诉我们这个位置用的是哪个泛型名。
static void sem_bind_generic_name(char** names, TypeInfo** binds, int count,
                                  const char* gname, TypeInfo* at) {
    if (!gname || !at || !names || !binds) return;
    for (int i = 0; i < count; i++) {
        if (names[i] && strcmp(names[i], gname) == 0) {
            if (!binds[i]) binds[i] = type_copy(at);
            return;
        }
    }
}

// 从**调用实参**推断「方法自己的」类型形参，并代入返回类型（返回新的 ret，旧的可能被释放）。
//   数据来源两路（与显式类型实参那段一致）：
//     ① 导入模块符号表（跨模块；含 extend 登记）—— 占位 AST 不带方法自己的类型形参
//     ② 本地方法 AST（**排除 struct 注入的那份**）
//   没有任何数据/没有实参 / 推断不出 ⇒ 原样返回（宁漏不误报）。
static TypeInfo* sem_infer_method_type_args_from_call(Semantic* s, TypeInfo* ret,
                                                      Ast* func_def, const char* struct_name,
                                                      const char* method_name, AstList* call_args) {
    if (!s || !ret || !struct_name || !method_name || !call_args || call_args->count == 0) return ret;

    char** tp_names = NULL;
    int tp_count = 0;
    TypeInfo** p_infos = NULL;
    char** p_gnames = NULL;
    int p_count = 0;
    int from_ast = 0;

    // ① 导入模块符号表：struct 自己声明的方法
    for (int mi = 0; mi < s->imported_module_count && tp_count == 0; mi++) {
        ImportedModuleInfo* info = &s->imported_modules[mi];
        if (!info->sym_table) continue;
        ModuleStructMethod* mm = module_symbol_table_find_struct_method(
            info->sym_table, struct_name, method_name);
        if (mm && mm->type_param_count > 0 && mm->type_param_names) {
            tp_names = mm->type_param_names;
            tp_count = mm->type_param_count;
            p_infos = mm->param_type_infos;
            p_gnames = mm->param_generic_names;
            p_count = mm->param_count;
            break;
        }
        // ② 跨模块 extend 登记（扩展方法不在 struct 的 methods 里）
        ModuleSymbolTable* st = info->sym_table;
        for (int ei = 0; ei < st->extend_count && tp_count == 0; ei++) {
            ModuleExtendSymbol* ex = &st->extends[ei];
            if (!ex->type_name || strcmp(ex->type_name, struct_name) != 0) continue;
            for (int k = 0; k < ex->method_count; k++) {
                if (!ex->methods[k].name || strcmp(ex->methods[k].name, method_name) != 0) continue;
                if (ex->methods[k].type_param_count > 0 && ex->methods[k].type_param_names) {
                    tp_names = ex->methods[k].type_param_names;
                    tp_count = ex->methods[k].type_param_count;
                    p_infos = ex->methods[k].param_type_infos;
                    p_gnames = ex->methods[k].param_generic_names;
                    p_count = ex->methods[k].param_count;
                }
                break;
            }
        }
    }

    // ② 本地方法 AST（方法自己声明的类型形参）
    int self_off = 0;
    if (tp_count == 0 && func_def) {
        if (sem_method_own_type_params(func_def, &tp_names, &tp_count) && tp_count > 0) {
            from_ast = 1;
            p_infos = NULL;
            p_gnames = NULL;
            self_off = (func_def->u.func.pcnt > 0 && func_def->u.func.params &&
                        func_def->u.func.params[0] &&
                        strcmp(func_def->u.func.params[0], "self") == 0) ? 1 : 0;
            p_count = func_def->u.func.pcnt - self_off;
        }
    }
    if (tp_count <= 0) return ret;
    if (p_count < 0) p_count = 0;

    TypeInfo** binds = (TypeInfo**)calloc((size_t)tp_count, sizeof(TypeInfo*));
    if (!binds) return ret;
    // 实参里**有没有**接收者（self）：
    //   · 本地方法（from_ast）：调用在 visit 阶段会被改写成 AST_CALL(INDEX(obj, "m"), args)，
    //     此时 args 首位是接收者（实测 at[0] = 接收者类型）；
    //   · 跨模块（符号表）：调用方 AST 同样是改写后的形态，args 首位也是接收者；
    //   · 安全访问 / 手写 `obj["m"](x)`：args 是用户写的实参（不含 self）。
    //   判据：个数（全参调用时 args 数 = 形参数 + 1）→ 带默认参数时再看**首个实参类型**
    //   是不是接收者本身。
    int args_have_self = 0;
    if (call_args->count > 0) {
        if (from_ast && self_off && call_args->count >= func_def->u.func.pcnt) {
            args_have_self = 1;
        } else if (!from_ast && p_count > 0 && call_args->count > p_count) {
            args_have_self = 1;
        } else {
            TypeInfo* a0 = infer_expr_type(s, call_args->items[0]);
            if (a0 && a0->kind == TYPE_STRUCT && a0->struct_name &&
                strcmp(a0->struct_name, struct_name) == 0) {
                args_have_self = 1;
            }
            if (a0) type_free(a0);
        }
    }
    int base = from_ast ? ((self_off && !args_have_self) ? self_off : 0)
                        : (args_have_self ? 1 : 0);
    int total_slots = from_ast ? (func_def->u.func.pcnt - base) : (p_count + base);
    if (total_slots < 0) total_slots = 0;
    int lim = call_args->count < total_slots ? call_args->count : total_slots;
    for (int i = 0; i < lim; i++) {
        TypeInfo* at = infer_expr_type(s, call_args->items[i]);
        if (!at) continue;
        TypeInfo* pt = NULL;
        int j = i - base;
        if (j < 0) { type_free(at); continue; }
        if (from_ast) {
            pt = func_def->u.func.param_types ? func_def->u.func.param_types[i + base] : NULL;
        } else if (p_infos && j < p_count) {
            pt = p_infos[j];
        }
        if (pt) {
            infer_generic_bindings(pt, at, tp_names, binds, tp_count);
        } else if (!from_ast && p_gnames && j < p_count && p_gnames[j]) {
            sem_bind_generic_name(tp_names, binds, tp_count, p_gnames[j], at);
        }
        type_free(at);
    }
    for (int gi = 0; gi < tp_count; gi++) {
        if (!binds[gi]) continue;
        if (binds[gi]->kind != TYPE_GENERIC_PARAM) {
            TypeInfo* nr = type_substitute(ret, tp_names[gi], binds[gi]);
            type_free(ret);
            ret = nr;
        }
        type_free(binds[gi]);
    }
    free(binds);
    return ret;
}

// `+` 的合法数值操作数（int/float/bigint/enum/C 布局数值）—— 2026-11-07
//   为什么需要：VM 的 OP_ADD 遇到非数值会**退化成"转字符串拼接"**，
//   于是 `[1] + [2]` 的静态类型是 Array[int]、运行时却成了字符串 "[1][2]" ✗（类型系统被打破）。
//   这个判据只用于 TOK_PLUS 的"非数值直接报错"分支，不改变其他运算符的既有口径 ✓
static int plus_operand_is_numeric(TypeKind k) {
    return type_is_integer_kind(k) || k == TYPE_FLOAT || k == TYPE_F32 || k == TYPE_F64;
}

// 算术/位运算/取模：该操作数是否"**不能排除是数值**"（⇒ 放行，不报错）。
//   与 `+` 的非数值拦截同口径，额外把 any / unknown / infer 视为"未知"放行 ——
//   否则 `any % 2`（如 filter 回调里 `func(any x) { return x % 2 == 0 }`）会被误判成
//   "确定非数值"（MOD/位运算链没有单独的 any 分支，2026-12-03 实测踩到过）。
static int binop_operand_maybe_numeric(TypeKind k) {
    return plus_operand_is_numeric(k) ||
           k == TYPE_GENERIC_PARAM || k == TYPE_MULTI_RET || k == TYPE_POISON ||
           k == TYPE_CLIB || k == TYPE_ANY || k == TYPE_UNKNOWN || k == TYPE_INFER;
}

// `==` / `in` 的「跨类型恒不相等」判据（2026-12-03，抽自 visit_expr.inc 的 == 诊断）。
//   两侧静态类型都**具体**、且不属于同一可互比组 ⇒ 运行期按类型标记比较恒不相等。
//   与 == 那条同口径：数值/bool 互比、enum 视作 int 都算可互比；any/face/Ptr/泛型 等一律放行。
//   返回 1 = 确定恒不相等（== 恒 false / in 恒 false）；0 = 不敢断言（宁漏不误报）。
int sem_kinds_definitely_unequal(TypeInfo* a, TypeInfo* b) {
    if (!a || !b) return 0;
    TypeKind lk = a->kind, rk = b->kind;
    if (lk == TYPE_ENUM) lk = TYPE_INT;
    if (rk == TYPE_ENUM) rk = TYPE_INT;
    int lc = (lk != TYPE_ANY && lk != TYPE_UNKNOWN && lk != TYPE_INFER && lk != TYPE_POISON &&
              lk != TYPE_NULL && lk != TYPE_FACE && lk != TYPE_CLIB && lk != TYPE_CFUNC &&
              lk != TYPE_PTR && lk != TYPE_PTR_GENERIC && lk != TYPE_STR8 && lk != TYPE_STR16 &&
              lk != TYPE_GENERIC_PARAM && lk != TYPE_MULTI_RET);
    int rc = (rk != TYPE_ANY && rk != TYPE_UNKNOWN && rk != TYPE_INFER && rk != TYPE_POISON &&
              rk != TYPE_NULL && rk != TYPE_FACE && rk != TYPE_CLIB && rk != TYPE_CFUNC &&
              rk != TYPE_PTR && rk != TYPE_PTR_GENERIC && rk != TYPE_STR8 && rk != TYPE_STR16 &&
              rk != TYPE_GENERIC_PARAM && rk != TYPE_MULTI_RET);
    if (!lc || !rc) return 0;
    if (lk == rk) return 0;
    int lnum = plus_operand_is_numeric(lk) || lk == TYPE_BOOL || lk == TYPE_BIGINT;
    int rnum = plus_operand_is_numeric(rk) || rk == TYPE_BOOL || rk == TYPE_BIGINT;
    if (lnum && rnum) return 0;
    return 1;
}

// 语义错误占位（见 semantic_internal.h）：错误已报过，别让下游再报一串派生类型错误 ✓
void semantic_poison_expr(Ast* ast) {
    if (!ast) return;
    if (ast->cached_type) {
        type_free(ast->cached_type);
        ast->cached_type = NULL;
    }
    ast->cached_type = type_new(TYPE_POISON);
}

// ============================================================================
// 递归修正类型名：`Shape`（face）/ `Color`（enum）被 parser 记成 TYPE_STRUCT + 名字，
//   这里按"当前作用域 → 导入模块符号表"把**整棵类型树**里的名字纠正过来。
// ----------------------------------------------------------------------------
// 为什么要递归：v3.2.2 起 `is/as` 的泛型实参会带进运行期做**名字校验**（类型规格）。
//   只修最外层的话，`Array[Shape]` 的元素仍带着 TYPE_STRUCT + "Shape"，运行期就不知道
//   那是 face ⇒ 拿 struct 名字去比 "Rect" ⇒ 误判为不匹配（实测踩到过）。
//   历史上这段逻辑在 visit_type_check / visit_control（守卫、case）/ visit_expr 里
//   各写了一份，且只修"最外层"或"数组元素"—— 这里收成唯一实现。
// 注意：不处理 TYPE_FUNCTION 的签名（那里的名字由其它路径解析），只处理
//   Array/Dict/Ptr 三种实参位置 + 最外层。
// ============================================================================
// ★ 2026-10-02：改收 `TypeInfo**` —— **别名必须换指针**（`type_free` + `type_copy`，见
//   resolve_alias_in_type）：`alias IntList = Array[int]` 这种只改 kind 会把元素类型丢掉 ✗。
//   此前只收 `TypeInfo*` ⇒ 别名这一类整个漏掉 ⇒ `x as 跨模块别名` / `x is 跨模块别名` 的
//   目标类型停在 `TYPE_STRUCT + 别名名` ⇒ 运行期按一个**不存在的 struct 名**比对 ⇒
//   **静默给 null / 静默 false**（实测 `"hi" as AliasStr` = null、`is IntList` 不进分支）✗
void resolve_type_names(Semantic* s, TypeInfo** type_ptr) {
    if (!type_ptr || !*type_ptr) return;

    // 别名 / face / enum / cstruct / clib 的解析走**唯一实现**（与变量声明、struct 字段类型、
    //   函数签名同一路）⇒ 不在这里重写一份，避免两处口径漂移 ✓
    resolve_alias_in_type(s, type_ptr, (*type_ptr)->line);

    TypeInfo* type = *type_ptr;
    if (!type) return;

    if (type->kind == TYPE_STRUCT && type->struct_name) {
        Symbol* sym = scope_resolve(s->current, type->struct_name);
        if (sym && sym->type && sym->type->kind == TYPE_FACE) {
            type->kind = TYPE_FACE;
        } else if (sym && sym->type && sym->type->kind == TYPE_ENUM) {
            type->kind = TYPE_ENUM;
        } else if (face_def_find(type->struct_name)) {
            // 兜底：编译期已注册的运行期 face 注册表（既有 fix_struct_to_face 同一判据）
            type->kind = TYPE_FACE;
        } else {
            // 当前作用域没有 ⇒ 查导入模块的符号表（face / enum）
            for (int mi = 0; mi < s->imported_module_count; mi++) {
                ImportedModuleInfo* m = &s->imported_modules[mi];
                if (!m || !m->sym_table) continue;
                if (module_symbol_table_find_face(m->sym_table, type->struct_name)) {
                    type->kind = TYPE_FACE;
                    break;
                }
                if (module_symbol_table_find_enum(m->sym_table, type->struct_name)) {
                    type->kind = TYPE_ENUM;
                    break;
                }
            }
        }
    }

    // 泛型实参递归（三种带实参的类型）
    if (type->kind == TYPE_ARRAY) {
        resolve_type_names(s, &type->element_type);
    } else if (type->kind == TYPE_DICT) {
        resolve_type_names(s, &type->key_type);
        resolve_type_names(s, &type->value_type);
    } else if (type->kind == TYPE_PTR_GENERIC) {
        resolve_type_names(s, &type->element_type);
    }
}

// 修正 TypeInfo：如果类型是 TYPE_STRUCT 但名称实际是 face 定义，改为 TYPE_FACE
// 这是因为 parser 解析字段类型时，face 可能尚未注册到全局表，导致被误判为 struct
static void fix_struct_to_face(TypeInfo* type) {
    if (type && type->kind == TYPE_STRUCT && type->struct_name) {
        if (face_def_find(type->struct_name)) {
            type->kind = TYPE_FACE;
        }
    }
    // 递归修正 Array[StructThatIsActuallyFace] 的元素类型
    if (type && type->kind == TYPE_ARRAY && type->element_type) {
        fix_struct_to_face(type->element_type);
    }
    // 递归修正 Dict[K, V] 的值类型
    if (type && type->kind == TYPE_DICT && type->value_type) {
        fix_struct_to_face(type->value_type);
    }
    // 递归修正 func(P1, P2, ...): R 的参数类型和返回类型
    if (type && type->kind == TYPE_FUNCTION) {
        if (type->param_types) {
            for (int i = 0; i < type->param_count; i++) {
                fix_struct_to_face(type->param_types[i]);
            }
        }
        if (type->return_type) {
            fix_struct_to_face(type->return_type);
        }
    }
}



// ============================================================================
// 从函数体推断返回类型
// ============================================================================

// 深扫一棵语句树，把**所有**"带值 return"的表达式类型合并进 *acc：
//   · 结束时 *acc == NULL ⇒ 树里没有任何带值 return（⇒ 调用方按 void 处理 ✓）
//   · 多个 return 类型互不兼容 ⇒ 合并成 TYPE_ANY（"推不出"，调用方自行决定宽容还是跳过 ✓）
//   ★ 2026-09-30：以前只看 **块内顶层** 的 return ⇒ `func(){ if c { return 5 } }` 推不出来 ✗
//     实测症状：回调字面量被当成 `func():any`，赋给 `func():void` 变量/字段时报
//     「变量 'x' 声明类型与初始化值类型不匹配」（日常写回调最常踩的一条 ✗）
//   ⚠ **不下钻嵌套的函数字面量**（AST_FUNC_DEF 落 default）：那里面 return 属于它自己 ✓
static void merge_return_expr_types(Semantic* s, Ast* node, TypeInfo** acc) {
    if (!node) return;

    switch (node->kind) {
        case AST_RETURN:
            if (node->u.ret) {
                TypeInfo* rt = infer_expr_type(s, node->u.ret);
                if (rt) {
                    if (!*acc) {
                        *acc = rt;
                    } else if (type_is_compatible(*acc, rt)) {
                        type_free(rt);
                    } else {
                        // 类型不兼容 ⇒ 当作"推不出"（TYPE_ANY，与旧行为一致 ✓）
                        type_free(*acc);
                        type_free(rt);
                        *acc = type_new(TYPE_ANY);
                    }
                }
            }
            return;

        // 容器语句：下钻各分支（eif 链挂在 else_ 上，递归自然覆盖 ✓）
        case AST_BLOCK:
            for (int i = 0; i < node->u.block.count; i++) {
                merge_return_expr_types(s, node->u.block.items[i], acc);
            }
            return;
        case AST_IF:
            merge_return_expr_types(s, node->u.if_.then, acc);
            merge_return_expr_types(s, node->u.if_.else_, acc);
            return;
        case AST_WHILE:
            merge_return_expr_types(s, node->u.while_.body, acc);
            return;
        case AST_FOR:
            merge_return_expr_types(s, node->u.for_.body, acc);
            return;
        case AST_SWITCH:
            for (int i = 0; i < node->u.switch_.case_count; i++) {
                merge_return_expr_types(s, node->u.switch_.cases[i].body, acc);
            }
            merge_return_expr_types(s, node->u.switch_.default_body, acc);
            return;
        case AST_TRY:
            merge_return_expr_types(s, node->u.try_.try_body, acc);
            merge_return_expr_types(s, node->u.try_.catch_body, acc);
            merge_return_expr_types(s, node->u.try_.finally_body, acc);
            return;

        // 其它语句（含嵌套函数字面量）不下钻 ✓
        default:
            return;
    }
}

// ⚠ v3.2.8 起**非 static**：`visit_type_def.inc`（编进 semantic_visit_ast.c，另一个 TU）也要用它
//   —— 判"impl 方法没标返回类型"时的实际返回类型（见该文件里 face 兼容性检查的注释）。
//   契约不变：**NULL = 推不出**（调用方见 NULL/TYPE_ANY 一律按"宁漏不误报"跳过 ✓）；
//   变的是**能推出来的场合变多了**（嵌套分支里的 return 现在也算 ✓，见上面的深扫 ✓）
TypeInfo* infer_return_type_from_body(Semantic* s, Ast* body) {
    if (!body) return NULL;

    TypeInfo* inferred_type = NULL;
    merge_return_expr_types(s, body, &inferred_type);
    return inferred_type;
}

// ============================================================================
// 「成员方法当一等函数值」的类型（2026-10-28，LenoDocsSrc/site/待修_编译与语义问题.html §3）
// ----------------------------------------------------------------------------
// 用途：`hk.onTrack = track_row_like`（方法体内裸名）与 `h.track_row_like`（显式路径）的
//   **静态类型** —— 返回 TYPE_FUNCTION，**参数表不含 self**：运行期 VM 取到的
//   bound closure 已经把接收者绑好了（见 vm/vminc/run/07_collections.inc 的 struct 分支），
//   调用点只传业务实参 ✓（与 face 约束那条 `T.compare` 的既有口径一致，见 infer_expr_type
//   的 TYPE_GENERIC_PARAM 分支）。
// 来源：func_table 的 "Struct::method" 键（与 infer_method_return_type 同一条通道）⇒
//   "声明即所得"，天然支持跨模块方法（导入时已按同一键注册占位符）。
// 返回：新分配的 TYPE_FUNCTION（调用方 type_free）；找不到方法 ⇒ NULL（调用方保持原兜底）。
// ============================================================================
// 「这个 struct 有没有这个方法」的**唯一判据**（编译期，跨模块也成立）
//   ① func_table 的 "Struct::method" 键 —— 本文件的方法与**导入模块的占位符**都按同一键注册
//      （见 visit_type_def.inc / semantic_register_struct_from_module）✓
//   ② struct 定义 AST 的 methods[] —— 兜住"方法还没注册进 func_table"的早期阶段 ✓
// 为什么单拎出来：`h.track_row_like` 这类**取方法值**的检查在两条路上都要判
//   （访问器 visit_field_access.inc 与推断 semantic_type.c），此前只查 ② ⇒ **跨模块**时
//   struct 的 type_decl_ast 不是本编译单元的 AST_STRUCT_DEF ⇒ 判不出方法 ⇒ 误报"没有字段"✗
int semantic_struct_has_method(Semantic* s, const char* struct_name, const char* method_name) {
    if (!s || !struct_name || !method_name || !method_name[0]) return 0;
    char key[256];
    snprintf(key, sizeof(key), "%s::%s", struct_name, method_name);
    Ast* def = func_table_find(&s->func_table, key);
    if (def && def->kind == AST_FUNC_DEF) return 1;
    Symbol* tsym = scope_resolve(s->current, struct_name);
    if (tsym) {
        Ast* sd = (Ast*)tsym->type_decl_ast;
        if (sd && sd->kind == AST_STRUCT_DEF) {
            for (int mi = 0; mi < sd->u.struct_def.method_count; mi++) {
                Ast* m = sd->u.struct_def.methods[mi];
                if (m && m->kind == AST_FUNC_DEF && m->u.func.name &&
                    strcmp(m->u.func.name, method_name) == 0) {
                    return 1;
                }
            }
        }
    }
    return 0;
}

// 报错增强用：`name` 是否是**本编译单元**里某个 struct 的方法名 ⇒ 返回那个 struct 名，否则 NULL。
//   场景：顶层（非方法体）裸写方法名 —— 没有接收者，无法绑定 self ⇒ 仍是错误，但
//   「未定义的变量: track_row_like」看不出"它其实是方法"（用户为定位这条花了 20 分钟）。
//   有了它就能直接说清两条出路（见 visit_var.inc 的调用点）。
//   ⚠ 只看当前编译单元的顶层 struct 定义：跨模块 struct 的方法在这里看不到，但那种写法
//     一定是 `obj.名字`（走别的诊断）✓ —— 宁漏勿误报。
const char* semantic_method_owner(Semantic* s, const char* name) {
    if (!s || !s->root || !name || !name[0]) return NULL;
    Ast* root = s->root;
    if (root->kind != AST_BLOCK) return NULL;
    for (int i = 0; i < root->u.block.count; i++) {
        Ast* st = root->u.block.items[i];
        if (!st || st->kind != AST_STRUCT_DEF) continue;
        for (int mi = 0; mi < st->u.struct_def.method_count; mi++) {
            Ast* m = st->u.struct_def.methods[mi];
            if (m && m->kind == AST_FUNC_DEF && m->u.func.name &&
                strcmp(m->u.func.name, name) == 0) {
                return st->u.struct_def.name;
            }
        }
    }
    return NULL;
}

static TypeInfo* infer_method_value_type(Semantic* s, const char* struct_name, const char* method_name) {
    if (!s || !struct_name || !method_name || !method_name[0]) return NULL;
    char key[256];
    snprintf(key, sizeof(key), "%s::%s", struct_name, method_name);
    Ast* def = func_table_find(&s->func_table, key);
    if (!def || def->kind != AST_FUNC_DEF) return NULL;

    // self 占形参第 0 位（脚本方法一律如此，见 transform_method_body 的 self 约定）；
    // 判据与别处一致：看形参名，而不是"无脑减 1"（模块级函数也可能被注册进来 ✓）
    int self_off = 0;
    if (def->u.func.pcnt > 0 && def->u.func.params && def->u.func.params[0] &&
        strcmp(def->u.func.params[0], "self") == 0) {
        self_off = 1;
    } else if (def->u.func.pcnt > 0 && def->u.func.param_types && def->u.func.param_types[0] &&
               def->u.func.param_types[0]->kind == TYPE_STRUCT &&
               def->u.func.param_types[0]->struct_name &&
               strcmp(def->u.func.param_types[0]->struct_name, struct_name) == 0) {
        // ★ 跨模块**占位符**（导入时按 "Struct::method" 注册的那份）形参名不叫 "self"
        //   —— 符号表只存类型、不存形参名 ⇒ 上面那条判据失效，会把 self 当成业务实参，
        //   得到 `func(struct Player, struct Song):void` 这种"多一个参数"的签名 ✗（实测 p5）。
        //   ⇒ 再认一条：第 0 个形参类型**就是这个 struct 自己** ⇒ 它就是 self ✓
        self_off = 1;
    }
    int n = def->u.func.pcnt - self_off;
    if (n < 0) n = 0;

    // 逐参复制：缺注解的形参按 any 处理（宁松不误报 ✓）
    TypeInfo** params = NULL;
    if (n > 0) {
        params = (TypeInfo**)malloc(sizeof(TypeInfo*) * n);
        if (!params) return NULL;
        for (int i = 0; i < n; i++) {
            TypeInfo* pt = (def->u.func.param_types && def->u.func.param_types[i + self_off])
                               ? def->u.func.param_types[i + self_off] : NULL;
            params[i] = pt ? type_copy(pt) : type_new(TYPE_ANY);
        }
    }

    TypeInfo* ret = NULL;
    if (def->u.func.return_type && def->u.func.return_type->kind != TYPE_INFER) {
        ret = type_copy(def->u.func.return_type);
    } else if (def->u.func.body) {
        ret = infer_return_type_from_body(s, def->u.func.body);   // 无注解 ⇒ 推函数体
    }
    // 推不出 ⇒ **void**（TYPE_NULL），不是 any：无 `:返回值` 注解的方法在本语言里就是 void
    //   （教程的写法是 `func f(x) { … }`），而字段/形参写 `func(Song):void` 时 void 也落成
    //   TYPE_NULL。标成 any 会与 `func(Song):void` **签名不等** ⇒ 明明对得上却报类型不匹配 ✗
    //   （实测 p1：`func(struct Song):any` vs 期望 `func(struct Song):void`）
    if (!ret) ret = type_new(TYPE_NULL);
    if (def->u.func.is_async) ret = type_future_generic(ret);     // async 方法取到的是 Future ✓

    // ⚠ type_function 的所有权口径**不对称**：返回类型是**直接接管**（不拷贝）、
    //   参数表却会深拷贝 ⇒ 只释放参数表，`ret` 绝不能 free（否则 fn->return_type 悬空，
    //   实测表现为类型被打印成 `func(struct Song):func(struct Song):func()` 这种套娃 ✗）
    TypeInfo* fn = type_function(ret, params, n);
    for (int i = 0; i < n; i++) type_free(params[i]);
    free(params);
    return fn;
}

// ★ 2026-12-02（parser 造错）：`sort` 比较器的**返回类型**必须是数字。
//   此前只判"实参是函数"（形参 TYPE_FUNCTION），不判返回类型 ⇒
//       a.sort(func(int x, int y) { return x < y })
//   编译通过，运行到 sort 才抛「比较器必须返回数字」。这里在返回类型静态可见时提前拦住。
//   推断复用既有助手：内联闭包 ⇒ 推函数体；命名函数 / 函数值 ⇒ 取其 TYPE_FUNCTION 的返回类型。
//   推不出来（any / 泛型 / infer）⇒ 不判（宁漏勿误报）。
void semantic_check_sort_comparator(Semantic* s, Ast* cb_ast, int line, int column) {
    if (!cb_ast) return;
    TypeInfo* ret = NULL;
    if (cb_ast->kind == AST_FUNC_DEF) {
        ret = infer_return_type_from_body(s, cb_ast->u.func.body);
    } else {
        TypeInfo* ft = infer_expr_type(s, cb_ast);
        if (ft) {
            if (ft->kind == TYPE_FUNCTION && ft->return_type) {
                ret = type_copy(ft->return_type);
            }
            type_free(ft);
        }
    }
    if (!ret) return;
    TypeKind rk = ret->kind;
    int numeric = (rk == TYPE_INT || rk == TYPE_FLOAT || rk == TYPE_BIGINT ||
                   rk == TYPE_I8 || rk == TYPE_U8 || rk == TYPE_I16 || rk == TYPE_U16 ||
                   rk == TYPE_I32 || rk == TYPE_U32 || rk == TYPE_I64 || rk == TYPE_U64 ||
                   rk == TYPE_F32 || rk == TYPE_F64);
    if (rk != TYPE_ANY && rk != TYPE_GENERIC_PARAM && rk != TYPE_INFER && !numeric) {
        char buf[128];
        snprintf(buf, sizeof(buf), "%s", type_to_string(ret));
        error_add_at_fmt(ERR_SEMANTIC, line, column,
            "sort 的比较器必须返回**数字**（负数 ⇒ 排前、0 ⇒ 相等、正数 ⇒ 排后），"
            "当前返回 %s —— 返回 bool/string 会让排序运行期才报错；"
            "请写 `return if a < b then -1 else (if a > b then 1 else 0)`", buf);
    }
    type_free(ret);
}

// ============================================================================
// 回调返回类型推断（**唯一实现**：map / reduce 的实例形态与模块形态共用）
// ============================================================================// 为什么需要这个助手（v3.2.8）：`map` / `reduce` 的返回类型都取决于**回调的返回类型**，
//   而这件事有**四种写法**：`arr.map(fn)` / `arr.reduce(fn, init)`（实例形态）与
//   `arrays.map(arr, fn)` / `arrays.reduce(arr, fn, init)`（模块形态）。
//   此前实例形态有一条"类型守卫"实现、模块形态**没有** ⇒ 同一操作两种写法精度不一致
//   （实测：`Array[int] m = arrays.map(xs, fn)` 报 `Array[any]`，而 `xs.map(fn)` 是 `Array[int]`）。
//   各自修一份就等于把守卫逻辑抄两遍（参数符号的保存/恢复最容易抄漏）⇒ 收敛到这一个函数。
//
// 做法：临时把回调的**参数符号**类型设成实际类型（数组元素 / 累加器），推完函数体返回类型再恢复。
//   · acc_type == NULL（map 语义）：只守第 0 个参数 = 元素类型，其余参数保持原样；
//   · acc_type != NULL（reduce 语义）：第 0 个 = 累加器（拿不到就用元素类型兜底）、第 1 个 = 元素类型。
//   ⚠ 守卫只改写**符号类型**：回调若把形参写成 `any`，函数体表达式的类型可能已被更早的遍历
//     缓存（`ast->cached_type`）⇒ 拿不到结果（返回 any / NULL）。实用建议：回调把形参类型写出来。
//
// 参数：elem_type 数组元素类型（只读，内部复制）；acc_type 可为 NULL；cb 回调 AST。
// 返回：回调返回类型的**新副本**（调用方 type_free）；推不出返回 NULL。
static TypeInfo* infer_callback_ret_type(Semantic* s, TypeInfo* elem_type,
                                         TypeInfo* acc_type, Ast* cb) {
    if (!s || !elem_type || !elem_type->element_type) return NULL;
    if (!cb || cb->kind != AST_FUNC_DEF || cb->u.func.pcnt < 1) return NULL;

    TypeInfo* guard_type = type_copy(elem_type->element_type);
    TypeInfo* orig_types[8] = {NULL};   // 保存原始类型（恢复时用）
    int guard_count = cb->u.func.pcnt < 8 ? cb->u.func.pcnt : 8;
    for (int gi = 0; gi < guard_count; gi++) {
        Symbol* param_sym = scope_resolve(s->current, cb->u.func.params[gi]);
        if (!param_sym) continue;
        orig_types[gi] = param_sym->type;
        if (gi == 0) {
            param_sym->type = (acc_type && acc_type->kind != TYPE_ANY)
                ? type_copy(acc_type) : type_copy(guard_type);
        } else if (gi == 1 && acc_type) {
            param_sym->type = type_copy(guard_type);
        } else {
            param_sym->type = type_copy(orig_types[gi]);
        }
    }
    TypeInfo* inferred = infer_return_type_from_body(s, cb->u.func.body);
    for (int gi = 0; gi < guard_count; gi++) {
        Symbol* param_sym = scope_resolve(s->current, cb->u.func.params[gi]);
        if (param_sym && orig_types[gi]) {
            type_free(param_sym->type);
            param_sym->type = orig_types[gi];
        }
    }
    type_free(guard_type);
    return inferred;
}

// ============================================================================
// ⓪ 族通用推断点（**语义侧唯一实现**，2026-09-28 声明化）
// ============================================================================
// 规格（含 NTYPE_ARG_CB_RET 节点）+ 调用实参 ⇒ 推回调返回类型并代回规格形状。
//   此前 map（模块/实例两条路径各一份）、reduce、threads.start 各自硬编码 if 链
//  （最多时四份手写守卫拷贝、精度互不一致）⇒ 收敛后**注册即数据**：
//     arrays.map    = Array[ARG_CB_RET(1)]      threads.start = Thread[ARG_CB_RET(0)]
//     arrays.reduce = ARG_CB_RET(1, acc=2)      （实例形态下标同：接收者 = 0）
//   推断规则：内联闭包（AST_FUNC_DEF）⇒ infer_callback_ret_type（有 acc ⇒ reduce 守卫；
//   无 acc 但 arg0 是带元素的 Array ⇒ map 守卫；否则直推体）；命名函数 ⇒ TYPE_FUNCTION 的
//   return_type。推不出 ⇒ NULL（调用方回落 Kind 槽，宁漏勿误报 ✓）。
// 参数：arg0_type = 接收者/首实参的类型（ARG0 约定，map/reduce 的容器就是它）；
//   args/arg_count = **实参 AST 数组**（模块形态不含接收者；实例形态下标 - has_receiver 对齐）；
//   has_receiver = 1 ⇒ 实例形态（下标 0 是接收者，不在 args 里）。
static const NativeTypeSpec* spec_find_cb_ret(const NativeTypeSpec* spec) {
    if (!spec) return NULL;
    if (spec->tag == NTYPE_ARG_CB_RET) return spec;
    const NativeTypeSpec* f = spec_find_cb_ret(spec->sub);
    return f ? f : spec_find_cb_ret(spec->sub2);
}

static TypeInfo* spec_resolve_with_cb_ret(Semantic* s, const NativeTypeSpec* spec,
                                          TypeInfo* arg0_type,
                                          Ast* const* args, int arg_count, int has_receiver) {
    const NativeTypeSpec* cb_node = spec_find_cb_ret(spec);
    if (!cb_node) return NULL;
    int cb_i = cb_node->arg_index - has_receiver;
    if (cb_i < 0 || cb_i >= arg_count) return NULL;
    Ast* cb_ast = args[cb_i];

    TypeInfo* acc_type = NULL;
    if (cb_node->acc_index >= 0) {
        int acc_i = cb_node->acc_index - has_receiver;
        if (acc_i >= 0 && acc_i < arg_count) {
            acc_type = infer_expr_type(s, args[acc_i]);
        }
    }

    TypeInfo* ret = NULL;
    if (cb_ast && cb_ast->kind == AST_FUNC_DEF) {
        bool guarded = false;
        if (acc_type) {
            ret = infer_callback_ret_type(s, arg0_type, acc_type, cb_ast);   // reduce 守卫 ✓
            guarded = true;
        } else if (arg0_type && arg0_type->kind == TYPE_ARRAY &&
                   arg0_type->element_type && arg0_type->element_type->kind != TYPE_ANY) {
            ret = infer_callback_ret_type(s, arg0_type, NULL, cb_ast);       // map 守卫 ✓
            guarded = true;
        }
        if (!guarded || !ret) {
            // 无容器可守（threads.start）或守卫路径没推出来 ⇒ 直推函数体 ✓
            ret = infer_return_type_from_body(s, cb_ast->u.func.body);
        }
    } else {
        // 命名函数等：取其函数类型的 return_type（声明即所得 ✓）
        TypeInfo* ft = infer_expr_type(s, cb_ast);
        if (ft) {
            if (ft->kind == TYPE_FUNCTION && ft->return_type) {
                ret = type_copy(ft->return_type);
            }
            type_free(ft);
        }
    }
    if (acc_type) type_free(acc_type);
    if (!ret || ret->kind == TYPE_ANY) {
        if (ret) type_free(ret);
        return NULL;
    }
    TypeInfo* out = native_type_spec_to_info_with_cb(spec, arg0_type, ret);   // T 代回规格形状
    type_free(ret);
    return out;
}

// ----------------------------------------------------------------------------
// Dict.get 返回类型推断（**两条调用路径共享**，2026-09-28 收敛）：
//   2 参形态 d.get(k, def) ⇒ 第 2 实参（默认值）的类型
//     （opts.get("x", 0) → int / ("x", 0.0) → float / ("z", true) → bool / ("name", "") → string）；
//   1 参形态 d.get(k)      ⇒ 字典值类型 V（`Dict[string,string].get("k")` ⇒ string）。
//   ⚠ 诚实性说明：1 参形态在**键不存在**时返回 null ⇒ 严格说该是 `V?`；但本语言的 null 可
//     隐式赋给具体类型，且 2 参形态（返回默认值类型）同样是这个口径 ⇒ 与 2 参一致取 V。
//   命中并推出 ⇒ 返回 TypeInfo（**所有权转移给调用方**）；推不出/非 get ⇒ NULL。
//   receiver_type 不夺取所有权。此前 AST_CALL / obj_sym 两条路径各留一份拷贝、且 obj_sym
//   缺 1 参形态 ⇒ 同一语法两处深度不一致（arity 分支逻辑规格词汇表表达不了，收敛为函数共享）。
// Dict.get 的返回类型 —— **唯一判定点**（方法名判断也在这里，调用点不做名字分支 ✓）
//   · 2 参形态：按**默认值实参**的类型（`get("y", 0.0)` ⇒ float ✓）
//   · 1 参形态：字典的值类型 V ✓（缺键时运行期给 null ⇒ 沿用 d4c3e0e 的"乐观"口径 ✓）
//   ⚠ **只对 `get` 成立**：别的 Dict 方法（`len` ⇒ int、`has` ⇒ bool）在编译期元信息表里
//     本来就有正确类型（注册桥接见 method_table.c:108 ✓）⇒ 必须在这里**留空**，
//     让它们落到元信息表 ✓；否则会被本函数返回的 V 覆盖 ✗ ——
//     LenoWeb `web_html.leno:26 return attrs.has(name)` 正是被推成 string 而编译不过，
//     导致该包 35 个文件连锁失败 ✓（2026-09-28 修 LenoWeb）
//   名字判断放这里的理由：与 83ff614「Dict.get 三处特判收敛为共享 infer_dict_get_return」
//     同一路数 ✓ —— 保持**单一判定点**，别在各调用点又长出 if 链 ✗
static TypeInfo* infer_dict_get_return(Semantic* s, TypeInfo* receiver_type, const char* method_name,
                                       Ast* const* args, int arg_count) {
    if (!method_name || strcmp(method_name, "get") != 0) return NULL;
    if (!receiver_type || receiver_type->kind != TYPE_DICT) return NULL;
    if (arg_count >= 2) {
        TypeInfo* default_type = infer_expr_type(s, args[1]);
        if (default_type && default_type->kind != TYPE_ANY && default_type->kind != TYPE_NULL) {
            return default_type;
        }
        if (default_type) type_free(default_type);
        // ★ 2026-11-08：默认值是 `null`（`d.get(k, null)`）时不能把返回值推成 TYPE_NULL ✗
        //   —— 那会让 `var v = d.get(k, null)` 的 v 类型变成 null，后续 `v is T`
        //   / `v.as` 全被当成 null 处理；而实际运行期返回的是字典里的值。
        //   ⇒ 与 1 参形态同口径，回落字典值类型 V（V 是 any 时交给调用方兜底 ANY ✓）。
        //   实测触发：Aria 的 store/library + SDL3 里共 10 处 `get(key, null)`。
        if (receiver_type->value_type && receiver_type->value_type->kind != TYPE_ANY) {
            return type_copy(receiver_type->value_type);
        }
        return NULL;
    }
    if (receiver_type->value_type && receiver_type->value_type->kind != TYPE_ANY) {
        return type_copy(receiver_type->value_type);
    }
    return NULL;
}

// ============================================================================
// 类型推断辅助函数
// ============================================================================

// 推断 struct/cstruct/face 对象调用 method_name 的返回类型
// 包含完整的 6 步查找 + 泛型替换 + return_type_info 回退
// 返回推断出的类型（需调用者 type_free），未找到返回 NULL
// 注意：不设置 ast->cached_type，不 type_free(obj_type)，均由调用方管理
TypeInfo* infer_method_return_type(Semantic* s, TypeInfo* obj_type, const char* method_name,
                                   TypeInfo** call_type_args, int call_type_arg_count,
                                   AstList* call_args, int line, int column) {
    if (!obj_type || !method_name) return NULL;

    if (obj_type->kind != TYPE_STRUCT && obj_type->kind != TYPE_CSTRUCT && obj_type->kind != TYPE_FACE) {
        return NULL;
    }

    // 1. 检查函数类型字段（如 func(int,int):int op）
    if (obj_type->struct_name && (obj_type->kind == TYPE_STRUCT || obj_type->kind == TYPE_CSTRUCT)) {
        Symbol* struct_sym = scope_resolve(s->current, obj_type->struct_name);
        if (struct_sym && struct_sym->struct_field_names && struct_sym->struct_field_types) {
            for (int fi = 0; fi < struct_sym->struct_field_count; fi++) {
                if (strcmp(struct_sym->struct_field_names[fi], method_name) == 0 &&
                    struct_sym->struct_field_types[fi]->kind == TYPE_FUNCTION &&
                    struct_sym->struct_field_types[fi]->return_type) {
                    // ★ 2026-12-02（压测）：**函数类型字段**的调用此前只推返回类型、
                    //   实参一个都不比 ⇒ `s.cb("hello")` 编过、运行期把 string 塞进
                    //   `func(int):int` 的回调（静默错值）。
                    if (call_args) {
                        char fn_label[256];
                        snprintf(fn_label, sizeof(fn_label), "函数类型字段 '%s'", method_name);
                        semantic_check_callable_value_args(s, struct_sym->struct_field_types[fi],
                                                           fn_label, call_args, line, column);
                    }
                    return type_copy(struct_sym->struct_field_types[fi]->return_type);
                }
            }
        }
    }

    // 2. Face 本地定义
    if (obj_type->kind == TYPE_FACE) {
        ObjFaceDef* fdef = face_def_find(obj_type->struct_name);
        if (fdef) {
            for (int mi = 0; mi < fdef->method_count; mi++) {
                if (strcmp(fdef->methods[mi].name, method_name) == 0) {
                    if (fdef->methods[mi].return_type) {
                        return type_copy(fdef->methods[mi].return_type);
                    } else {
                        return type_new(TYPE_ANY);
                    }
                }
            }
        }
        // 3. Face 可能定义在导入的模块中
        for (int mi = 0; mi < s->imported_module_count; mi++) {
            ImportedModuleInfo* m = &s->imported_modules[mi];
            if (m && m->sym_table) {
                ModuleFaceSymbol* face_sym = module_symbol_table_find_face(m->sym_table, obj_type->struct_name);
                if (face_sym) {
                    for (int fi = 0; fi < face_sym->method_count; fi++) {
                        if (strcmp(face_sym->methods[fi].name, method_name) == 0) {
                            TypeInfo* ret_type = type_new(face_sym->methods[fi].return_type);
                            if (face_sym->methods[fi].return_type == TYPE_STRUCT && face_sym->methods[fi].return_struct_name) {
                                ret_type->struct_name = strdup(face_sym->methods[fi].return_struct_name);
                            }
                            // 检查返回类型是否是 face
                            if (face_sym->methods[fi].return_struct_name) {
                                ModuleFaceSymbol* ret_face = module_symbol_table_find_face(m->sym_table, face_sym->methods[fi].return_struct_name);
                                if (ret_face) {
                                    ret_type->kind = TYPE_FACE;
                                    ret_type->struct_name = strdup(ret_face->name);
                                }
                            }
                            return ret_type;
                        }
                    }
                }
            }
        }
        return NULL;
    }

    // 4. 从函数表查找方法定义（struct_name::method_name）
    // ★ 2026-12-04（压测）：接收者类型可能带模块前缀（`m.W`）⇒ 查函数表 / 模块符号表用**裸名**
    char recv_bare_buf[256];
    const char* recv_name = obj_type->struct_name;
    if (recv_name) {
        const char* last_dot = strrchr(recv_name, '.');
        if (last_dot && last_dot[1]) {
            snprintf(recv_bare_buf, sizeof(recv_bare_buf), "%s", last_dot + 1);
            recv_name = recv_bare_buf;
        }
    }
    // 接收者名（≤255）+ "::" + 方法名（≤255）⇒ 520 足够，避免 -Wformat-truncation
    char method_key[520];
    if (recv_name) {
        snprintf(method_key, sizeof(method_key), "%s::%s", recv_name, method_name);
    } else {
        strncpy(method_key, method_name, sizeof(method_key) - 1);
        method_key[sizeof(method_key) - 1] = '\0';
    }
    Ast* func_def = func_table_find(&s->func_table, method_key);
    if (func_def && func_def->kind == AST_FUNC_DEF) {
        TypeInfo* ret = NULL;
        if (func_def->u.func.return_type && func_def->u.func.return_type->kind != TYPE_INFER) {
            ret = type_copy(func_def->u.func.return_type);
            // ★ 2026-12-29：前向引用同一 struct 里**定义在后面**的方法时，该方法的签名还没
            //   走过归一化（visit_type_def 尚未访问到它）⇒ 注解里的 face/alias 名还停在
            //   TYPE_STRUCT + 名字（parser 口径）。这里补一次归一化，否则推断出的返回类型是
            //   `Array[struct W]`，与声明的 `Array[face W]` 报"声明类型与初始化值类型不匹配" ✗
            //   （最小复现：struct A { func run() { Array[W] a = make() }  func make(): Array[W] {…} }）
            resolve_type_names(s, &ret);
            fix_struct_to_face(ret);
        } else if (func_def->u.func.body) {
            ret = infer_return_type_from_body(s, func_def->u.func.body);
        }
        if (!ret) {
            ret = type_new(TYPE_ANY);
        }

        // 泛型参数替换：如果 obj_type 有具体泛型参数，替换返回类型中的泛型参数
        // ★ 2026-12-02（压测）：**同文件**的泛型 struct 此前整段漏掉 —— 原来只查
        //   `s->imported_modules`，而本地 struct 不在导入模块里 ⇒ `Box[int].get(): T`
        //   的静态返回类型停在 `T`（跨模块反而正常）。后果：
        //     · `string s = b.get()` 静默通过、运行期把 int 塞进 string；
        //     · `bb.get().get()` 链式调用报「泛型参数 'T' 没有约束」的**假错**（合法代码被拒）。
        //   修法：导入模块查不到时回落到当前作用域的 struct 符号（struct_type_params 与
        //   infer_field_type 的字段泛型替换**同一来源**）。
        //   ⚠ **影子**：方法自己声明了同名类型形参（`Box[T] { func conv[T](T): T }`）时，
        //     方法级的 T 优先 ⇒ 接收者这层**跳过**该名字（与参数检查路径同一口径）。
        if (obj_type->generic_count > 0 && obj_type->generic_args && obj_type->struct_name) {
            char** mtp_names = NULL;
            int mtp_count = 0;
            sem_method_own_type_params(func_def, &mtp_names, &mtp_count);
            char** sp_names = NULL;
            int sp_count = 0;
            for (int mi = 0; mi < s->imported_module_count && !sp_names; mi++) {
                ImportedModuleInfo* info = &s->imported_modules[mi];
                if (!info->sym_table) continue;
                ModuleStructSymbol* ssym = module_symbol_table_find_struct(info->sym_table, recv_name);
                if (ssym && ssym->type_param_count > 0 && ssym->type_param_names) {
                    sp_names = ssym->type_param_names;
                    sp_count = ssym->type_param_count;
                }
            }
            // 同文件（本编译单元）的 struct：作用域符号里带着类型形参名
            if (!sp_names) {
                Symbol* local_ssym = scope_resolve(s->current, obj_type->struct_name);
                if (local_ssym && local_ssym->struct_type_param_count > 0 &&
                    local_ssym->struct_type_params) {
                    sp_names = local_ssym->struct_type_params;
                    sp_count = local_ssym->struct_type_param_count;
                }
            }
            if (sp_names) {
                TypeInfo* substituted = ret;
                for (int gi = 0; gi < sp_count && gi < obj_type->generic_count; gi++) {
                    if (!sp_names[gi] || !obj_type->generic_args[gi]) continue;
                    // 方法级同名类型形参 ⇒ 影子，接收者的实参不能代入
                    if (sem_name_in_list(sp_names[gi], mtp_names, mtp_count)) continue;
                    TypeInfo* new_ret = type_substitute(substituted, sp_names[gi], obj_type->generic_args[gi]);
                    type_free(substituted);
                    substituted = new_ret;
                }
                ret = substituted;
            }
        }

        // ★ 2026-12-02（v55）：调用点的**显式类型实参**也要代入方法自己的类型形参 ——
        //   `func idf[U](U x): U` 调 `u.idf[SongRow](new SongRow())` 的静态返回类型应成
        //   SongRow；修前停在未约束的 `U`（type_is_compatible 对泛型参数放行）⇒
        //   `string s = ...` 静默通过、运行期把 SongRow 塞进 string。
        if (call_type_args && call_type_arg_count > 0) {
            char** mtp_names = NULL;
            int mtp_count = 0;
            // 优先：导入模块里的方法符号（跨模块；v55 存了方法自己的类型形参名）
            if (obj_type->struct_name) {
                for (int mi = 0; mi < s->imported_module_count && !mtp_names; mi++) {
                    ImportedModuleInfo* info = &s->imported_modules[mi];
                    if (!info->sym_table) continue;
                    ModuleStructMethod* mm = module_symbol_table_find_struct_method(
                        info->sym_table, recv_name, method_name);
                    if (mm && mm->type_param_count > 0 && mm->type_param_names) {
                        mtp_names = mm->type_param_names;
                        mtp_count = mm->type_param_count;
                    }
                }
            }
            // 回退：本地方法 AST（**方法自己声明**的类型形参；struct 注入的那份不算）
            if (!mtp_names) sem_method_own_type_params(func_def, &mtp_names, &mtp_count);
            int n = mtp_count < call_type_arg_count ? mtp_count : call_type_arg_count;
            for (int gi = 0; gi < n; gi++) {
                if (!mtp_names[gi] || !call_type_args[gi]) continue;
                TypeInfo* nr = type_substitute(ret, mtp_names[gi], call_type_args[gi]);
                type_free(ret);
                ret = nr;
            }
        }
        // ★ 2026-12-02（压测）：**没写显式类型实参**时，从实参推断方法自己的类型形参
        //   （与自由泛型函数同一套 infer_generic_bindings）。修前 `u.idf(new SongRow())`
        //   的静态返回类型停在未约束的 `U`（type_is_compatible 对泛型参数一律放行）⇒
        //   `string s = ...` 静默通过、运行期把 struct 塞进 string。
        if (!call_type_args || call_type_arg_count == 0) {
            ret = sem_infer_method_type_args_from_call(s, ret, func_def,
                                                       recv_name, method_name, call_args);
        }
        // 如果返回类型缺少泛型信息，从模块符号表的 return_type_info 补充
        if (obj_type->struct_name &&
            ((ret->kind == TYPE_DICT && !ret->value_type) ||
             (ret->kind == TYPE_ARRAY && !ret->element_type) ||
             (ret->kind == TYPE_PTR_GENERIC && !ret->element_type) ||
             (ret->kind == TYPE_STRUCT && !ret->struct_name))) {
            for (int mi = 0; mi < s->imported_module_count; mi++) {
                ImportedModuleInfo* info = &s->imported_modules[mi];
                if (info->sym_table) {
                    ModuleStructMethod* mod_method = module_symbol_table_find_struct_method(
                        info->sym_table, recv_name, method_name);
                    if (mod_method && mod_method->return_type_info) {
                        type_free(ret);
                        ret = type_copy(mod_method->return_type_info);
                        break;
                    }
                }
            }
        }

        // ★ T3（2026-10-12）：**async 方法 ⇒ Future[声明的返回类型]** ——
        //   原来是直接给"声明的返回类型"（`go(): int` ⇒ `int`）⇒ `w?.go()` 的静态类型成了
        //   `int?`，于是 `asyncs.is_done(w?.go())` 报「可空值不能直接传」（T3 的 C3 ✗）。
        //   运行期本来就是 Future（实测 `w?.go()` 确实建协程 ✓）⇒ 这里修的是**静态类型** ✓
        if (func_def->u.func.is_async) {
            ret = type_future_generic(ret);
        }
        return ret;
    }

    // 5. 原生方法
    {
        int arity;
        const char* type_name = (obj_type->kind == TYPE_CSTRUCT) ? "cstruct" : "struct";
        TypeKind return_type = native_get_instance_method_return_type(type_name, method_name, &arity);

        if ((return_type == TYPE_STRUCT || return_type == TYPE_CSTRUCT) &&
            (obj_type->kind == TYPE_STRUCT || obj_type->kind == TYPE_CSTRUCT)) {
            return type_copy(obj_type);
        }
        if (return_type != TYPE_ANY) {
            return type_new(return_type);
        }
    }

    // 6. 从导入模块的符号表查找
    if (obj_type->struct_name) {
        for (int i = 0; i < s->imported_module_count; i++) {
            ImportedModuleInfo* info = &s->imported_modules[i];
            if (info->sym_table) {
                ModuleStructMethod* method = module_symbol_table_find_struct_method(
                    info->sym_table, recv_name, method_name);
                if (method) {
                    TypeInfo* result = NULL;
                    // 如果返回类型是泛型参数，用 type_substitute 替换
                    //   ⚠ **影子**：同名形参是方法自己声明的（`func conv[T](T): T`）时
                    //   不能用接收者的实参代 —— 方法级优先（由下面的显式实参/推断那段处理）。
                    if (method->return_type == TYPE_GENERIC_PARAM && method->return_type_param_name &&
                        !sem_name_in_list(method->return_type_param_name, method->type_param_names,
                                          method->type_param_count) &&
                        obj_type->generic_count > 0 && obj_type->generic_args) {
                        ModuleStructSymbol* ssym = module_symbol_table_find_struct(info->sym_table, obj_type->struct_name);
                        if (ssym && ssym->type_param_names) {
                            for (int gi = 0; gi < ssym->type_param_count && gi < obj_type->generic_count; gi++) {
                                if (strcmp(ssym->type_param_names[gi], method->return_type_param_name) == 0) {
                                    result = type_copy(obj_type->generic_args[gi]);
                                    break;
                                }
                            }
                        }
                    }
                    if (!result) {
                        if (method->return_type_info) {
                            result = type_copy(method->return_type_info);
                        } else {
                            result = type_new(method->return_type);
                        }
                        if (method->return_type == TYPE_STRUCT && method->return_struct_name) {
                            result->struct_name = strdup(method->return_struct_name);
                        }
                    }
                    // ★ v55：调用点显式类型实参 ⇒ 方法自己的类型形参代入返回类型
                    //   （本地方法已在函数表那支处理；这里兜"只从导入符号表查"的路径）
                    if (result && call_type_args && call_type_arg_count > 0 &&
                        method->type_param_count > 0 && method->type_param_names) {
                        int n = method->type_param_count < call_type_arg_count
                                    ? method->type_param_count : call_type_arg_count;
                        for (int gi = 0; gi < n; gi++) {
                            if (!method->type_param_names[gi] || !call_type_args[gi]) continue;
                            TypeInfo* nr = type_substitute(result, method->type_param_names[gi],
                                                           call_type_args[gi]);
                            type_free(result);
                            result = nr;
                        }
                    }
                    // ★ 2026-12-02（压测）：**没写显式类型实参** ⇒ 从实参推断方法自己的类型形参
                    //   （跨模块符号表这条路径同样要推；否则 `u.idf(new RowX())` 的静态返回类型
                    //   停在未约束的 U ⇒ `string s = ...` 静默通过）。
                    if (result && (!call_type_args || call_type_arg_count == 0)) {
                        result = sem_infer_method_type_args_from_call(s, result, NULL,
                                                                      obj_type->struct_name,
                                                                      method_name, call_args);
                    }
                    return result;
                }
            }
        }
    }

    return NULL;
}

// 泛型形参替换：**唯一实现是 type_substitute**（2026-10-03 收编，本函数退化为转发）。
//
// 历史：本函数原先是 type_substitute 的一份**副本**，差别只在于它额外认一种**占位表示**
//   （注解 `T` 被建成 `TYPE_STRUCT + struct_name="T"`）。同一规则两处写 ⇒ 已踩两个坑：
//     ① 少了 return_type / param_types 的递归 ✗
//     ② 用 type_copy 造出来的子类型**没释放**就被覆盖 ✗（泄漏）
//   而"为什么需要这份副本"的前提也已消除：产生端（parser 的 func/struct/face 三处声明）
//   现在统一把类型参数转成 TYPE_GENERIC_PARAM（连带约束 ✓），占位表示不再从 AST 路径漏出 ✓
//   （实测：examples 抽样 + 断言套件 + 探针文件，占位分支命中 = 0 ✓）
//   type_substitute 自身同样认两种表示 ⇒ 留作兜住**跨模块缓存/外部符号表**旧内容的安全网 ✓
//
// 语义不变：**不释放输入**（输入可能是方法 AST 拥有的 param_types[]），返回的新类型由调用方释放 ✓
TypeInfo* semantic_substitute_generic_param(TypeInfo* type, const char* param_name, TypeInfo* concrete) {
    return type_substitute(type, param_name, concrete);
}

// ============================================================================
// 多类型 case（`case is A, B { … }`）里访问字段 ⇒ **编译期拦下**（2026-10-16）
// ----------------------------------------------------------------------------
// 用在两处：① 字段访问的 visit 路径（visit_field_access.inc）
//           ② 表达式侧的类型推断路径（下面 AST_FIELD_ACCESS 那一支）
//   两处**都调**才不会漏：字段下标有两条赋值路径（见那里的注释"同族第 5 例"✓）。
//   文案在两处**完全一致** ⇒ 编译器按文案合并重复 ⇒ 用户只看到一条 ✓
//
// 判据：`x` 正被某个 `case is T0, T1, … { … }` 窄化，且 ast 是 `x.f`：
//   · 逐个候选类型求 `f` 的下标（复用 infer_field_type ⇒ 与正式解析**同源** ✓）
//   · 与**第一个类型**（= 窄化真正采用的那个，见 parser 的 `match_type = mt_arr[0]`）不一致
//     ⇒ 报错并给出"一个类型写一条"的修法 ✓
// ⚠ 保守起见只在**所有**候选类型都是 struct/cstruct 时才判（其余形态如
//   `case is Array[int], Array[string]` 的下标语义与字段无关 ⇒ 不插手，免得误报 ✗）
// ⚠ 第一个类型就没有该字段时不报（那是普通的"没有字段"错，由正式路径报 ✓）—— 不叠加噪音 ✓
void semantic_check_union_field(Semantic* s, Ast* ast) {
    if (!s || !ast || s->union_narrow_count <= 0) return;
    if (ast->kind != AST_FIELD_ACCESS) return;

    Ast* obj = ast->u.field_access.obj;
    if (!obj || obj->kind != AST_VAR || !obj->u.var.name) return;   // 只管最朴素的 `x.f` ✓
    const char* field = ast->u.field_access.field_name;
    if (!field) return;

    // 取**最内层**匹配的上下文（嵌套时内层更具体 ✓）
    for (int k = s->union_narrow_count - 1; k >= 0; k--) {
        const SemUnionNarrow* uc = &s->union_narrow[k];
        if (!uc->var || strcmp(uc->var, obj->u.var.name) != 0) continue;
        if (uc->type_count < 2) return;

        // 先决条件：候选类型**全是** struct/cstruct（否则不插手 ✓）
        for (int i = 0; i < uc->type_count; i++) {
            TypeInfo* t = uc->types[i];
            if (!t) return;
            if (t->kind != TYPE_STRUCT && t->kind != TYPE_CSTRUCT) return;
        }

        int first_idx = -2;
        char first_name[96] = "";
        int bad_idx = -2;
        char bad_name[96] = "";
        for (int i = 0; i < uc->type_count; i++) {
            TypeInfo* t = uc->types[i];
            TypeInfo* cp = type_copy(t);            // infer_field_type 不动入参，但拷贝一份更稳 ✓
            int idx = -1;
            TypeInfo* ft = infer_field_type(s, cp, field, &idx);
            if (ft) type_free(ft);
            type_free(cp);
            const char* nm = (t->struct_name && t->struct_name[0])
                             ? t->struct_name : type_kind_to_string(t->kind);
            if (i == 0) {
                first_idx = idx;
                snprintf(first_name, sizeof(first_name), "%s", nm);
                if (idx < 0) return;                // 首类型都没这个字段 ⇒ 交给普通路径报 ✓
            } else if (idx != first_idx) {
                bad_idx = idx;
                snprintf(bad_name, sizeof(bad_name), "%s", nm);
                break;                              // 报一条就够（不刷重复 ✓）
            }
        }
        if (bad_idx == -2) return;

        if (bad_idx < 0) {
            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                "多类型 case（变量 '%s'）里访问字段 '%s' ✗ —— `case is %s, %s, …` **只按第一个类型 '%s' "
                "窄化**，而 '%s' 里**没有**这个字段（'%s' 里在第 %d 个）⇒ 运行期必然崩。"
                "要访问字段请**一个类型写一条**：`case is %s { … }` / `case is %s { … }`；"
                "共享的合并写法只适合**调方法**（方法按名动态派发 ✓）",
                obj->u.var.name, field, first_name, bad_name, first_name,
                bad_name, first_name, first_idx, first_name, bad_name);
        } else {
            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                "多类型 case（变量 '%s'）里访问字段 '%s' ✗ —— `case is %s, %s, …` **只按第一个类型 '%s' "
                "窄化**，而该字段在两个类型里的下标不同（'%s' = 第 %d 个 / '%s' = 第 %d 个）"
                "⇒ 运行期会**越界崩溃**或**静默读到别的字段**。"
                "要访问字段请**一个类型写一条**：`case is %s { … }` / `case is %s { … }`；"
                "共享的合并写法只适合**调方法**（方法按名动态派发 ✓）",
                obj->u.var.name, field, first_name, bad_name, first_name,
                first_name, first_idx, bad_name, bad_idx, first_name, bad_name);
        }
        return;
    }
}

// 推断 struct/cstruct/clib/dict 对象访问 field_name 的字段类型
// 包含泛型替换、cstruct 特殊处理（c_layout_type_to_leno）、变量符号回退、全局 cstruct 表查找
// out_field_index: 输出字段索引（可为 NULL 表示不需要）
// 返回推断出的类型（需调用者 type_free），未找到返回 NULL
// 注意：不设置 ast 字段，不 type_free(obj_type)，均由调用方管理
// ============================================================================
// native struct 兜底（v3.2.5）：让 `DirEntry` / `DirInfo` 这类名字能当**类型标注**
// ----------------------------------------------------------------------------
// 为什么需要：native 模块用 `native_register_struct_spec()` 声明字段表，但这些名字
//   **不在符号表里**（native 模块没有 sym_table）⇒ 类型名校验四处都判"未定义的类型"
//   （实测：`DirInfo d = dirs.stat(p)` 报 `[语义错误] 未定义的类型: DirInfo`，还建议一个
//   native 根本不存在的 `use module.DirInfo`），只写 `var d = ...` 才躲得过。
// 判据来源与其它环节**同源**：`native_find_struct_spec()` —— 编译期字段解析
//   （下面 infer_field_type 的 native 分支）与运行期 `ObjStructDef`（native_struct_def_for）
//   用的都是这份规格 ⇒ 这里认了它，字段访问与运行期就一定对得上。
// ⚠ 只判"合法性"，不改 kind：它本来就是普通 struct（face/enum 由 resolve_type_names 纠正）。
// ============================================================================
int semantic_native_struct_known(const char* name) {
    if (!name || !name[0]) return 0;
    return native_find_struct_spec(name) != NULL;
}

TypeInfo* infer_field_type(Semantic* s, TypeInfo* obj_type, const char* field_name, int* out_field_index) {
    if (!obj_type || !field_name) return NULL;
    if (out_field_index) *out_field_index = -1;

    if (obj_type->kind == TYPE_STRUCT) {
        // 从对象类型获取 struct 类型名称，查找 struct 定义
        if (obj_type->struct_name) {
            Symbol* struct_def_sym = scope_resolve(s->current, obj_type->struct_name);
            if (struct_def_sym && struct_def_sym->struct_field_count > 0) {
                for (int i = 0; i < struct_def_sym->struct_field_count; i++) {
                    if (strcmp(struct_def_sym->struct_field_names[i], field_name) == 0) {
                        TypeInfo* result = type_copy(struct_def_sym->struct_field_types[i]);
                        if (out_field_index) *out_field_index = i;

                        // 泛型参数替换
                        if (obj_type->generic_count > 0 && obj_type->generic_args &&
                            struct_def_sym->struct_type_param_count > 0 && struct_def_sym->struct_type_params) {
                            for (int j = 0; j < struct_def_sym->struct_type_param_count && j < obj_type->generic_count; j++) {
                                TypeInfo* substituted = semantic_substitute_generic_param(result,
                                    struct_def_sym->struct_type_params[j], obj_type->generic_args[j]);
                                type_free(result);
                                result = substituted;
                            }
                        }
                        return result;
                    }
                }
            }

            // native 结构体兜底（v3.2.3）：native 模块用 NativeStructSpec 声明字段表
            //   ⇒ 既不在作用域（不是脚本符号）、也没有符号表（native 模块 sym_table 恒 NULL），
            //   只能查这份规格。字段顺序与运行期 ObjStructDef **同源**（同一 spec）✓
            {
                const NativeStructSpec* nss = native_find_struct_spec(obj_type->struct_name);
                if (nss) {
                    for (int fi = 0; fi < nss->field_count; fi++) {
                        if (strcmp(nss->field_names[fi], field_name) == 0) {
                            if (out_field_index) *out_field_index = fi;
                            return native_type_spec_to_info(nss->field_types[fi]);
                        }
                    }
                }
            }

            // 跨模块 struct 查找：当 struct 定义在导入模块中时（如 use SDL3.Font），
            // scope_resolve 可能找不到（或找到的符号没有字段信息），需要从导入模块的符号表查找。
            // 这与 TYPE_CSTRUCT 分支的跨模块查找逻辑一致。
            for (int mi = 0; mi < s->imported_module_count; mi++) {
                ImportedModuleInfo* mod = &s->imported_modules[mi];
                if (mod->sym_table) {
                    ModuleStructSymbol* ssym = module_symbol_table_find_struct(mod->sym_table, obj_type->struct_name);
                    if (ssym && !ssym->is_cstruct && ssym->field_count > 0) {
                        for (int fi = 0; fi < ssym->field_count; fi++) {
                            if (strcmp(ssym->fields[fi].name, field_name) == 0) {
                                if (out_field_index) *out_field_index = fi;
                                // 从模块符号表的字段类型构建 TypeInfo
                                // ★ pri：跨模块私有字段的检查**不在这里** —— 本函数拿不到
                    //   使用位置（AST），此前硬用字段声明行 + 当前文件名 ⇒ 指向**错文件**
                    //   且行号对不上，同一次访问还会被多个调用点各报一遍 ✗
                    //   ⇒ 统一由 pri_check_field_access（拿得到 ast）在字段访问/赋值/下标
                    //   各条路径上报 ✓（2026-11-08）
                    // ★ 2026-11-11：**优先用 type_info**（与 semantic_type_utils.c 的同名搬运用
                    //   同一口径）。只拿扁平三元组（type / struct_name / element_type）会丢
                    //   TYPE_GENERIC_PARAM 的**形参名** —— 那个名字只存在 type_info 里（
                    //   `type_generic_param("T")`），而 `type_new(TYPE_GENERIC_PARAM)` 的
                    //   type_param_name 是 NULL ⇒ 下面的 type_substitute 按名字匹配失败 ⇒
                    //   字段类型停在"没有名字的泛型参数"⇒ 消费方按 any 处理 ✗
                    //   实测：跨模块 `Result[Pay].val.token.len()` / `Box[Pay].v` 报
                    //   「不能在 any 类型上调用方法 'len'」，而同模块内完全正常。
                    TypeInfo* result = ssym->fields[fi].type_info
                        ? type_copy(ssym->fields[fi].type_info)
                        : type_new(ssym->fields[fi].type);
                    if (!ssym->fields[fi].type_info) {
                                if (ssym->fields[fi].struct_name) {
                                    result->struct_name = strdup(ssym->fields[fi].struct_name);
                                }
                                // 如果字段有元素类型（如 Array[T], Ptr[T]），构建 element_type
                                if (ssym->fields[fi].element_type != TYPE_ANY && ssym->fields[fi].element_type != 0) {
                                    result->element_type = type_new(ssym->fields[fi].element_type);
                                    if (ssym->fields[fi].element_struct_name) {
                                        result->element_type->struct_name = strdup(ssym->fields[fi].element_struct_name);
                                    }
                                }
                    }
                                // 泛型参数替换
                                if (obj_type->generic_count > 0 && obj_type->generic_args &&
                                    ssym->type_param_count > 0 && ssym->type_param_names) {
                                    for (int j = 0; j < ssym->type_param_count && j < obj_type->generic_count; j++) {
                                        TypeInfo* substituted = type_substitute(result,
                                            ssym->type_param_names[j], obj_type->generic_args[j]);
                                        type_free(result);
                                        result = substituted;
                                    }
                                }
                                return result;
                            }
                        }
                    }
                }
            }
        }
        // 变量符号回退查找
        return NULL;
    }
    else if (obj_type->kind == TYPE_CSTRUCT) {
        if (obj_type->struct_name) {
            Symbol* cstruct_def_sym = scope_resolve(s->current, obj_type->struct_name);
            if (cstruct_def_sym && cstruct_def_sym->struct_field_count > 0) {
                for (int i = 0; i < cstruct_def_sym->struct_field_count; i++) {
                    if (strcmp(cstruct_def_sym->struct_field_names[i], field_name) == 0) {
                        TypeInfo* result = type_copy(cstruct_def_sym->struct_field_types[i]);
                        // cstruct 字段类型从 C 布局类型映射为 Leno 类型
                        TypeKind leno_kind = c_layout_type_to_leno(result->kind);
                        if (leno_kind != result->kind) {
                            result->kind = leno_kind;
                        }
                        if (out_field_index) *out_field_index = i;
                        return result;
                    }
                }
            }

            // 从全局 cstruct 定义表查找（跨模块导入的 cstruct）
            ObjCStructDef* cdef = cstruct_def_find(obj_type->struct_name);
            if (cdef) {
                int idx = cstruct_get_field_index(cdef, field_name);
                if (idx >= 0) {
                    if (out_field_index) *out_field_index = idx;
                    return type_new(c_layout_type_to_leno(cdef->fields[idx].type));
                }
            } else {
                // 全局表可能还没注册，从导入模块的符号表查找
                for (int mi = 0; mi < s->imported_module_count; mi++) {
                    ImportedModuleInfo* mod = &s->imported_modules[mi];
                    if (mod->sym_table) {
                        ModuleStructSymbol* ssym = module_symbol_table_find_struct(mod->sym_table, obj_type->struct_name);
                        if (ssym && ssym->is_cstruct) {
                            for (int fi = 0; fi < ssym->field_count; fi++) {
                                if (strcmp(ssym->fields[fi].name, field_name) == 0) {
                                    if (out_field_index) *out_field_index = fi;
                                    return type_new(c_layout_type_to_leno(ssym->fields[fi].type));
                                }
                            }
                            break;
                        }
                    }
                }
            }
        }
        return NULL;
    }
    else if (obj_type->kind == TYPE_CLIB) {
        if (obj_type->struct_name) {
            Symbol* clib_sym = scope_resolve(s->current, obj_type->struct_name);
            if (clib_sym && clib_sym->clib_func_count > 0) {
                for (int i = 0; i < clib_sym->clib_func_count; i++) {
                    if (strcmp(clib_sym->clib_func_names[i], field_name) == 0) {
                        TypeInfo* ret_type = clib_sym->clib_func_return_types[i];
                        TypeKind rk = ret_type ? ret_type->kind : TYPE_NULL;
                        TypeKind leno_rk = c_layout_type_to_leno(rk);
                        if (leno_rk != rk) {
                            return type_new(leno_rk);
                        }
                        switch (rk) {
                            case TYPE_PTR:
                                { TypeInfo* t = type_new(TYPE_PTR); t->struct_name = strdup("Ptr"); return t; }
                            case TYPE_PTR_GENERIC:
                                if (ret_type && ret_type->element_type) {
                                    return type_ptr_generic(type_copy(ret_type->element_type));
                                } else {
                                    TypeInfo* t = type_new(TYPE_PTR); t->struct_name = strdup("Ptr"); return t;
                                }
                            case TYPE_BOOL:
                                return type_new(TYPE_BOOL);
                            case TYPE_NULL:
                                return type_new(TYPE_NULL);
                            default:
                                return ret_type ? type_copy(ret_type) : type_new(TYPE_ANY);
                        }
                    }
                }
            }
        }
        return NULL;
    }
    else if (obj_type->kind == TYPE_DICT) {
        return obj_type->value_type ? type_copy(obj_type->value_type) : type_new(TYPE_ANY);
    }

    return NULL;
}

// ============================================================================
// 辅助：检查 nullable 值类型是否参与算术运算（发出警告）
// nullable 的值类型（如 int?, float?, bool?, bigint?, **枚举?**）参与算术运算时，
// 运行时可能为 null 导致错误，编译时发出警告提醒用户先做 null 检查
// ============================================================================
// ★ 判据**只有这一份**（2026-10-12 收）：原先 4 个调用点（加/减乘/除/位运算）各自抄了一遍
//   `left->nullable && (kind == INT|FLOAT|BOOL|BIGINT)`，而本函数内又抄了一遍 ⇒ 5 份清单；
//   加枚举时改错了地方都不生效 ✗（实测：只改本函数 ⇒ `E? v; v + 1` 仍然无警告，
//   因为调用点的 guard 先把这次调用挡掉了 ✗）⇒ 收成一个谓词，调用点只问它 ✓
//   口径：**枚举 = int**（成员折叠成 int、`type(E.X)` == "int"）⇒ `E?` 与 `int?` 同坑 ✓
static int is_nullable_value_kind(TypeInfo* t) {
    return t && t->nullable &&
           (t->kind == TYPE_INT || t->kind == TYPE_FLOAT || t->kind == TYPE_BOOL ||
            t->kind == TYPE_BIGINT || t->kind == TYPE_ENUM);
}

// 位运算 / 取模这一组算子的**统一称谓**（只用于报错文案）。
//   ★ 2026-10-24（round7 反馈）：`true & 1` 原来报「bool 类型不能参与**算术**运算」——
//     可源码里根本没有算术，写的人会去找"哪儿做了算术"✗。按实际算子说清：
//     `%` 是取模，其余（& | ^ << >> >>>）是位运算 ✓
static const char* bitop_group_name(LenoTokenType op) {
    return op == TOK_MOD ? "取模" : "位运算";
}

// ★ 2026-11-03：这个操作数是否来自一个**已确定非空**的变量（`x ??= v` 之后）。
//   只认"裸变量"形态 —— `a.b`、`f()` 之类不追。
static int ast_var_is_nonnull(Semantic* s, Ast* node) {
    if (!node || node->kind != AST_VAR || !node->u.var.name) return 0;
    // ⚠ 这里必须用**栈上清零的** SymRef + raw 版本：
    //   resolve_* 会 `free(ref->name)` 再赋值 ⇒ 不初始化就是 free 野指针（实测堆损坏崩溃）；
    //   用 raw 是为了不改 is_read（否则"只写不读"的未使用变量警告会被这里洗掉）。
    SymRef ref;
    memset(&ref, 0, sizeof(ref));
    Symbol* sym = resolve_variable_with_upvalue_raw(s, node->u.var.name, &ref);
    int nonnull = (sym && sym->is_nonnull);
    symref_dispose(&ref);
    return nonnull;
}

// 该变量是否**在别处**用 `??=` 初始化过（但当前直线路径上没保证）
static int ast_var_coalesce_inited(Semantic* s, Ast* node) {
    if (!node || node->kind != AST_VAR || !node->u.var.name) return 0;
    SymRef ref;
    memset(&ref, 0, sizeof(ref));
    Symbol* sym = resolve_variable_with_upvalue_raw(s, node->u.var.name, &ref);
    int inited = (sym && sym->coalesce_inited);
    symref_dispose(&ref);
    return inited;
}

// 发一条"可空参与算术"的警告，**文案按场景选**：
//   · 用户在某个分支里 `??=` 过 ⇒ 告诉他"提到分支外 / 在本行前再写一次"，
//     比泛泛的"请先判空"有用得多（实测这类写法最容易被当成误报）；
//   · 其它情况仍是原口径。
static void warn_nullable_arith_site(Semantic* s, Ast* node, int line, int column) {
    if (ast_var_coalesce_inited(s, node)) {
        warning_add_at_fmt(WARN_NULLABLE_ARITH, line, column,
            // ⚠ 操作符拆成两段字面量：连写的 `?` `?` `=` 会被三字符组替换成 '#'
            "nullable 值类型参与算术运算，运行时可能为 null —— 这个变量**用 `?" "?=` 初始化过**，"
            "但那条 `?" "?=` 不在本行之前的直线路径上（在别的分支里、或已被后续赋值覆盖）。"
            "把 `?" "?=` 提到本行之前（最好提到所有分支之前），或在这里再写一次 "
            "`x ?" "?= 默认值`，编译器就能确认非空");
    } else {
        warning_add_at_fmt(WARN_NULLABLE_ARITH, line, column,
            "nullable 值类型参与算术运算，运行时可能为 null，请先检查变量是否为 null（如 if a != null）");
    }
}

// ★ 2026-11-21：该操作数是不是"**确定为 null**"的普通变量（T11 的 `is_null_value`）？
//   用途：同一行**已经**要报「变量 'n' 的值确定为 null」这条**错误**时，别再叠一条
//   「可空类型运算」**警告** —— 实测 `int? n = null` + `n + 1` 会同时给两条，
//   同一个问题两种严重度，读者会以为是两件事 ✗（本项目"不静默"≠"多报一遍"）
static int ast_var_is_known_null(Semantic* s, Ast* node) {
    if (!node || node->kind != AST_VAR || !node->u.var.name) return 0;
    Symbol* sym = scope_resolve(s->current, node->u.var.name);
    return (sym && sym->is_null_value) ? 1 : 0;
}

static void check_nullable_arith(Semantic* s, Ast* lhs, Ast* rhs,
                                 TypeInfo* left, TypeInfo* right, int line, int column) {
    if (is_nullable_value_kind(left) && !ast_var_is_nonnull(s, lhs) &&
        !ast_var_is_known_null(s, lhs)) {
        warn_nullable_arith_site(s, lhs, line, column);
    } else if (is_nullable_value_kind(right) && !ast_var_is_nonnull(s, rhs) &&
               !ast_var_is_known_null(s, rhs)) {
        warn_nullable_arith_site(s, rhs, line, column);
    }
}

// ============================================================================
// 类型推断
// ============================================================================

// ★ T11：「确定是 null」的操作数 ⇒ **编译错误**（教程明写「null 不能参与算术运算」）
// ----------------------------------------------------------------------------
// `null + 1`（字面量）一直是编译错误 —— 操作数类型就是 TYPE_NULL。但另两种写法在
// **编译期同样能确定**是 null，此前只能等运行期才报错：
//   ① `var a = null`     —— 未锁定类型的变量，初值是 null 字面量
//   ② `int? a = null`    —— 可空值类型变量，初值是 null 字面量
// 只要该变量**此后没被写过**（任何写操作都会清掉 Symbol.is_null_value），
// 用到它时值就确定为 null ⇒ 直接报错，不必等到运行期（那里报的是同一句话的运行时版本）。
// 教程对 `int? a = null; a + 1` 的承诺原本只是"编译警告 + 运行时报错"，这里把它提到编译期。
//
// ⚠ 判据是「**宁漏勿误报**」：误报会让本来能跑的程序编译不过，比漏报严重得多。
//   ⇒ 只在**能确定**时置位（见 visit_var.inc 的置位点，以及每个写变量的清位点）；
//     拿不准（被别处赋过值、字段、全局、参数…）一律不报，
//     由 VM 的运行期检查兜底（src/vm/vminc/run/03_arith.inc 的 OP_ADD_INT 等）。
void report_known_null_name(Semantic* s, const char* name, int line, int column) {
    (void)s; // 避免未使用警告
    if (!name) return;
    error_add_at_fmt(ERR_TYPE_MISMATCH, line, column,
             "变量 '%s' 的值确定为 null（声明为 null 之后未重新赋值），不能参与算术运算"
             " —— 请先赋初值，或在 `if %s != null` 分支内使用",
             name, name);
}

// 表达式形态的入口：只有**普通变量**才可能带这个标志（见 Symbol.is_null_value 的说明）
static void report_known_null_operand(Semantic* s, Ast* operand, Ast* report_at) {
    if (!operand || operand->kind != AST_VAR || !operand->u.var.name) return;
    Symbol* sym = scope_resolve(s->current, operand->u.var.name);
    if (!sym || !sym->is_null_value) return;
    report_known_null_name(s, operand->u.var.name, report_at->line, report_at->column);
}

// 与下面各分支里 `TYPE_NULL ⇒ 报错` 的那组运算符**严格同集**（多/少一个都会跟既有口径打架）
static int is_arith_or_bitop_for_null_check(LenoTokenType op) {
    switch (op) {
        case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_SLASH: case TOK_MOD:
        case TOK_BITAND: case TOK_BITOR: case TOK_BITXOR:
        case TOK_SHL: case TOK_SHR: case TOK_USHR:
            return 1;
        default:
            return 0;
    }
}

// ★ 2026-11-22（压测）：`format` 的转换符对账 —— **裸调与模块调共用这一份**。
//   此前只有裸调 `format(...)`（AST_CALL 的 callee 是 AST_VAR）挂了检查，
//   而 `strings.format(...)`（AST_MODULE_CALL）**一条警告都没有** ⇒ 文档里写着
//   "四种都会在编译期给警告"，实际模块式写法（LenoSDL3 里最常见的形态）全静默 ✗
//   （实测 `strings.format("%d")` / `strings.format("%d","s")` 零警告）。
//   `args->items[0]` 是格式串字面量、其余是实参；不是字面量就整条放弃（不猜）。
void semantic_check_format_literal(Semantic* s, AstList* args, int line, int column) {
    if (!args || args->count < 1 || !args->items[0] ||
        args->items[0]->kind != AST_STRING) {
        return;
    }
    const char* fmt = args->items[0]->u.string.value;
    char convs[16];
    int conv_count = 0;
    int dyn_width = 0;      // `%*d` 会多吃一个实参 ⇒ 位置映射不可靠，放弃结构检查
    for (const char* q = fmt; q && *q; q++) {
        if (*q != '%') continue;
        if (*(q + 1) == '%') { q++; continue; }     // %% 只是输出百分号 ✓
        const char* r = q + 1;
        while (*r && !((*r >= 'a' && *r <= 'z') || (*r >= 'A' && *r <= 'Z')) && *r != '%') {
            if (*r == '*') dyn_width = 1;
            r++;
        }
        // ★ 2026-11-23（压测）：**末尾裸 `%`**（`format("100%")` / `format("%5")`）——
        //   运行期把 `%` 原样输出、不报错，而写的人多半是想输出百分号（该写 `%%`）。
        //   这是文档里列的四种之外唯一剩下的形态（其余四种已在 2026-11-22 补齐）⇒ 补一条提示，
        //   **只警告不拦**（原样输出不算错，可能有人就想要这个字面量）。
        if (*r == 0) {
            // ⚠ 消息里的 `%` 必须写成 `%%`：`warning_add_at_fmt` 自己走的是 printf 语义，
            //   不转义时实参会被吞掉，输出成 "``"（实测第一版就是这样 ✗）
            warning_add_at_fmt(WARN_FORMAT_SPEC, line, column,
                "format：格式串末尾的 `%%` 后面没有转换符 —— 运行期会把 `%%` 原样输出；"
                "要输出百分号请写 `%%%%`（写成 `%%%%` 才不会被当成转换符开头）");
            break;
        }
        if (*r == '%') continue;
        if (conv_count < 16) convs[conv_count] = *r;
        conv_count++;
        q = r;
    }
    int nargs = args->count - 1;
    if (dyn_width) return;
    if (conv_count > nargs) {
        warning_add_at_fmt(WARN_FORMAT_SPEC, line, column,
            "format：格式串里有 %d 个转换符，但只给了 %d 个实参 —— "
            "缺的位置运行期会静默输出 `<missing>`；请补齐实参",
            conv_count, nargs);
    } else if (conv_count < nargs) {
        warning_add_at_fmt(WARN_FORMAT_SPEC, line, column,
            "format：格式串里只有 %d 个转换符，却给了 %d 个实参 —— "
            "多出来的 %d 个运行期会被**静默忽略**；检查是否漏写了转换符",
            conv_count, nargs, nargs - conv_count);
    }
    int check_n = conv_count < nargs ? conv_count : nargs;
    for (int ci = 0; ci < check_n && ci < 16; ci++) {
        char conv = convs[ci];
        TypeInfo* at = infer_expr_type(s, args->items[ci + 1]);
        if (!at) continue;
        if (!strchr("sdiuoxXbfeEgGct", conv)) {
            warning_add_at_fmt(WARN_FORMAT_SPEC, line, column,
                "format：未知的格式转换符 `%%%c`（运行期会把 `%%%c` 原样输出）—— "
                "常用：%%s 字符串 / %%d 整数 / %%f 浮点 / %%x 十六进制 / %%b 二进制 / "
                "%%c 字符 / %%t 布尔；要输出百分号请写 %%%%",
                conv, conv);
        } else {
            int is_num = (at->kind == TYPE_INT || at->kind == TYPE_FLOAT ||
                          at->kind == TYPE_BIGINT || at->kind == TYPE_ENUM ||
                          at->kind == TYPE_ANY);
            int warns = 0;
            if (strchr("diuoxXb", conv) || strchr("eEfgG", conv)) {
                warns = !is_num;
            } else if (conv == 'c') {
                warns = !(at->kind == TYPE_INT || at->kind == TYPE_BIGINT ||
                          at->kind == TYPE_ANY);
            } else if (conv == 't') {
                warns = !(at->kind == TYPE_BOOL || at->kind == TYPE_ANY);
            }
            if (warns) {
                warning_add_at_fmt(WARN_FORMAT_TYPE, line, column,
                    "格式说明符 `%%%c` 需要%s，但实参类型是 '%s' —— "
                    "运行期会静默输出 `<type_error>` / 0.00（不报错）；"
                    "请改用匹配的转换符，或先转成数字（_int / _str）",
                    conv,
                    (conv == 'c' ? "字符码（int）" :
                     conv == 't' ? "bool" : "数字"),
                    type_to_string(at));
            }
        }
        type_free(at);
    }
}

// ★ 2026-12-02（parser 造错）：大小比较（< > <= >=）的操作数**两边**都要"可比"。
//   旧判据是"只要有一边是数值或字符串就放行"⇒ `true < 1`、`[1] < 2`、`new S() < 2`、
//   `f < 2`（函数值）、`ch < 2`（Channel）全部编译通过，运行期才报「LT 操作数类型不对」。
//   这里统一列出可比较大小的数值类 kind（含 enum 与 C 布局数值：enum 运行期就是 int）。
static int order_comparable_kind(TypeKind k) {
    switch (k) {
        case TYPE_INT: case TYPE_FLOAT: case TYPE_BIGINT:
        case TYPE_ENUM:
        case TYPE_I8: case TYPE_U8: case TYPE_I16: case TYPE_U16:
        case TYPE_I32: case TYPE_U32: case TYPE_I64: case TYPE_U64:
        case TYPE_F32: case TYPE_F64:
        case TYPE_C_INT: case TYPE_C_UINT: case TYPE_C_LONG: case TYPE_C_ULONG:
        case TYPE_C_LONGLONG: case TYPE_C_ULONGLONG: case TYPE_C_SIZE: case TYPE_C_SSIZE:
            return 1;
        default:
            return 0;
    }
}

TypeInfo* infer_expr_type(Semantic* s, Ast* ast) {
    if (!ast) return type_new(TYPE_ANY);
    
    // 检查类型缓存，避免重复推断同一表达式
    if (ast->cached_type) {
        // clib 调用的 cached_type 是 TYPE_CLIB（供 codegen 识别），
        // 但表达式实际类型应该是映射后的 Leno 类型（零摩擦）
        if (ast->kind == AST_MODULE_CALL && ast->cached_type->kind == TYPE_CLIB && ast->cached_type->struct_name) {
            // 优先使用 visit 阶段缓存的 clib 返回类型（已映射为 Leno 类型）
            if (ast->u.module_call.clib_return_type) {
                return type_copy(ast->u.module_call.clib_return_type);
            }
            // 降级：从作用域查找 clib 符号（可能函数信息为空，因为 clib 定义在其他模块中）
            Symbol* clib_sym = scope_resolve(s->root_scope, ast->cached_type->struct_name);
            if (!clib_sym) {
                clib_sym = scope_resolve(s->current, ast->cached_type->struct_name);
            }
            // 如果作用域中的符号没有函数信息，从导入模块的符号表查找
            if (!clib_sym || clib_sym->clib_func_count == 0) {
                const char* clib_name = ast->cached_type->struct_name;
                for (int mi = 0; mi < s->imported_module_count; mi++) {
                    ImportedModuleInfo* info = &s->imported_modules[mi];
                    if (info->sym_table) {
                        ModuleClibSymbol* mod_clib = module_symbol_table_find_clib(info->sym_table, clib_name);
                        if (mod_clib && mod_clib->func_count > 0) {
                            const char* func_name = ast->u.module_call.method_name;
                            for (int fi = 0; fi < mod_clib->func_count; fi++) {
                                if (strcmp(mod_clib->funcs[fi].name, func_name) == 0) {
                                    TypeKind rk = mod_clib->funcs[fi].return_type;
                                    // C 类型 → Leno 类型映射
                                    TypeKind leno_rk = c_layout_type_to_leno(rk);
                                    if (leno_rk != rk) {
                                        return type_new(leno_rk);
                                    }
                                    switch (rk) {
                                        case TYPE_PTR: {
                                            TypeInfo* t = type_new(TYPE_PTR);
                                            t->struct_name = strdup("Ptr");
                                            return t;
                                        }
                                        case TYPE_PTR_GENERIC: {
                                            if (mod_clib->funcs[fi].return_element_type != TYPE_UNKNOWN) {
                                                return type_ptr_generic(type_new(mod_clib->funcs[fi].return_element_type));
                                            } else {
                                                TypeInfo* t = type_new(TYPE_PTR);
                                                t->struct_name = strdup("Ptr");
                                                return t;
                                            }
                                        }
                                        case TYPE_BOOL:
                                            return type_new(TYPE_BOOL);
                                        case TYPE_NULL:
                                            return type_new(TYPE_NULL);
                                        default:
                                            return type_new(rk);
                                    }
                                }
                            }
                            break; // 找到了 clib 但没有匹配的函数，不需要继续搜索其他模块
                        }
                    }
                }
            }
            if (clib_sym && clib_sym->clib_func_count > 0) {
                const char* func_name = ast->u.module_call.method_name;
                for (int i = 0; i < clib_sym->clib_func_count; i++) {
                    if (strcmp(clib_sym->clib_func_names[i], func_name) == 0) {
                        TypeInfo* ret_type = clib_sym->clib_func_return_types[i];
                        TypeKind rk = ret_type ? ret_type->kind : TYPE_NULL;
                        // C 类型 → Leno 类型映射（使用 c_layout_type_to_leno 统一处理）
                        TypeKind leno_rk = c_layout_type_to_leno(rk);
                        if (leno_rk != rk) {
                            return type_new(leno_rk);
                        }
                        switch (rk) {
                            case TYPE_PTR: {
                                TypeInfo* t = type_new(TYPE_PTR);
                                t->struct_name = strdup("Ptr");
                                return t;
                            }
                            case TYPE_PTR_GENERIC: {
                                // 保留元素类型信息，使类型安全检查生效
                                if (ret_type->element_type) {
                                    return type_ptr_generic(type_copy(ret_type->element_type));
                                } else {
                                    TypeInfo* t = type_new(TYPE_PTR);
                                    t->struct_name = strdup("Ptr");
                                    return t;
                                }
                            }
                            case TYPE_BOOL:
                                return type_new(TYPE_BOOL);
                            case TYPE_NULL:
                                return type_new(TYPE_NULL);
                            default:
                                return type_copy(ret_type);
                        }
                    }
                }
            }
        }
        // AST_INDEX 的 TYPE_ANY 缓存可能被类型守卫收窄，需要重新检查
        if (ast->cached_type && ast->cached_type->kind != TYPE_ANY) {
            return type_copy(ast->cached_type);
        }
        if (ast->cached_type && ast->kind != AST_INDEX) {
            return type_copy(ast->cached_type);
        }
    }
    
    TypeInfo* result = NULL;
    
    switch (ast->kind) {
        case AST_NUM: {
            if (ast->u.num.is_bigint) {
                ast->cached_type = type_new(TYPE_BIGINT);
                return type_copy(ast->cached_type);
            }
            // 根据原始字面量是否有小数点来判断类型
            if (ast->u.num.is_float) {
                ast->cached_type = type_new(TYPE_FLOAT);
            } else {
                ast->cached_type = type_new(TYPE_INT);
            }
            return type_copy(ast->cached_type);
        }
        case AST_STRING:
            ast->cached_type = type_new(TYPE_STRING);
            return type_copy(ast->cached_type);
        case AST_INTERP_STRING:
            for (int i = 0; i < ast->u.interp_string.count - 1; i++) {
                if (ast->u.interp_string.exprs[i]) {
                    TypeInfo* expr_type = infer_expr_type(s, ast->u.interp_string.exprs[i]);
                    if (expr_type) {
                        // 检查插值表达式类型是否可转换为字符串
                        // 允许：string, int, float, bool, null, bigint, array, dict
                        // 所有类型都可以通过运行时 toString 转换为字符串
                        (void)expr_type; // 避免未使用警告
                        type_free(expr_type);
                    }
                }
            }
            ast->cached_type = type_new(TYPE_STRING);
            return type_copy(ast->cached_type);
        case AST_BOOL:
            ast->cached_type = type_new(TYPE_BOOL);
            return type_copy(ast->cached_type);
        case AST_NULL:
            ast->cached_type = type_new(TYPE_NULL);
            return type_copy(ast->cached_type);
        case AST_ARRAY: {
            TypeInfo* result = NULL;
            if (ast->u.array.count == 0) {
                // 空数组推断为 Array（元素类型未指定）
                result = type_array(NULL);
            } else {
                TypeInfo* element_type = NULL;
                // 记录当前元素类型已知的公共 face 名称（用于 struct 类型推断）
                char* common_face_name = NULL;
                for (int i = 0; i < ast->u.array.count; i++) {
                    TypeInfo* elem_type = infer_expr_type(s, ast->u.array.items[i]);
                    if (!element_type) {
                        element_type = elem_type;
                        // 如果第一个元素是 struct，初始化公共 face 集合
                        if (element_type && element_type->kind == TYPE_STRUCT && element_type->struct_name) {
                            ObjStructDef* sdef = struct_def_find(element_type->struct_name);
                            if (sdef && sdef->impl_count > 0) {
                                common_face_name = strdup(sdef->impl_names[0]);
                            }
                        }
                    } else if (type_equals(element_type, elem_type)) {
                        // 类型相同，继续
                        type_free(elem_type);
                    } else {
                        // 类型不同，尝试类型提升
                        int promoted = 0;

                        // ---- 枚举按 int 参与统一（2026-10-12 补）----
                        //   口径「枚举 = int」：**枚举变量**与（已折叠成 int 的）枚举成员/普通数值
                        //   混在一根字面量里是常见写法（`[m, ScaleMode.NEAREST]`），此前没有规则
                        //   ⇒ 落到本段末尾的 `!promoted` 分支，整根字面量退化 `Array[any]` ✗
                        //   （实测：`Array[ScaleMode] a = [m, ScaleMode.NEAREST]` 报「实际 Array[any]」，
                        //     而同义的 `[m, m]` / `[E.A, E.B]` 都 ✓ —— 只有"混合"这一种形状炸）
                        //   ⇒ 先把"一侧是枚举、另一侧不是"的那个枚举归一成 int，后面的原链照跑
                        //     （于是能自然升到 float / bigint ✓）
                        //   ⚠ 两侧都是枚举时不改写：`type_equals` 对 TYPE_ENUM 落到 default ⇒ 判等
                        //     （有意不查枚举名，见 type.c 的说明）⇒ 根本走不到这里 ✓
                        if (element_type->kind == TYPE_ENUM && elem_type->kind != TYPE_ENUM) {
                            type_free(element_type);
                            element_type = type_new(TYPE_INT);
                        } else if (elem_type->kind == TYPE_ENUM && element_type->kind != TYPE_ENUM) {
                            type_free(elem_type);
                            elem_type = type_new(TYPE_INT);
                        }
                        // 归一后两边都是 int（枚举变量 + 枚举成员）：保留 element_type(int) ✓
                        //   注：这一支必须显式给，字面量这里没有 `kind 相同就取该类型` 的兜底 ✗
                        //   ★ 2026-10-30：这里 free 掉 elem_type 后必须**结束判断链**（下面的
                        //     int+float 分支还会读 elem_type->kind）—— 原来它是独立 if，
                        //     会继续往下读到已释放内存（ASAN 实测 heap-use-after-free）。
                        if (element_type->kind == TYPE_INT && elem_type->kind == TYPE_INT) {
                            type_free(elem_type);
                            promoted = 1;
                        }
                        // int + float -> float
                        else if ((element_type->kind == TYPE_INT && elem_type->kind == TYPE_FLOAT) ||
                                 (element_type->kind == TYPE_FLOAT && elem_type->kind == TYPE_INT)) {
                            TypeInfo* new_type = type_new(TYPE_FLOAT);
                            type_free(element_type);
                            type_free(elem_type);
                            element_type = new_type;
                            promoted = 1;
                        }
                        // int/float + bigint -> bigint
                        else if ((element_type->kind == TYPE_INT && elem_type->kind == TYPE_BIGINT) ||
                                 (element_type->kind == TYPE_BIGINT && elem_type->kind == TYPE_INT) ||
                                 (element_type->kind == TYPE_FLOAT && elem_type->kind == TYPE_BIGINT) ||
                                 (element_type->kind == TYPE_BIGINT && elem_type->kind == TYPE_FLOAT)) {
                            TypeInfo* new_type = type_new(TYPE_BIGINT);
                            type_free(element_type);
                            type_free(elem_type);
                            element_type = new_type;
                            promoted = 1;
                        }
                        // float/bigint + bigint/float 已经是 BIGINT
                        else if (element_type->kind == TYPE_BIGINT && elem_type->kind == TYPE_BIGINT) {
                            type_free(elem_type);
                            promoted = 1;
                        }
                        // struct + struct：查找公共 face
                        else if (element_type->kind == TYPE_STRUCT && elem_type->kind == TYPE_STRUCT
                                 && element_type->struct_name && elem_type->struct_name) {
                            ObjStructDef* cur_sdef = struct_def_find(elem_type->struct_name);
                            if (cur_sdef && cur_sdef->impl_count > 0 && common_face_name) {
                                // 检查当前 struct 是否也实现了公共 face
                                int found = 0;
                                for (int fi = 0; fi < cur_sdef->impl_count; fi++) {
                                    if (strcmp(cur_sdef->impl_names[fi], common_face_name) == 0) {
                                        found = 1;
                                        break;
                                    }
                                }
                                if (found) {
                                    // 公共 face 仍有效，提升为 face 类型
                                    type_free(element_type);
                                    type_free(elem_type);
                                    element_type = type_new(TYPE_FACE);
                                    element_type->struct_name = strdup(common_face_name);
                                    promoted = 1;
                                } else {
                                    // 公共 face 不匹配，尝试找新的公共 face
                                    // 遍历当前 struct 的 impl，看是否与之前所有 struct 都匹配
                                    free(common_face_name);
                                    common_face_name = NULL;
                                }
                            } else {
                                // 没有 impl 或没有公共 face，无法提升
                                free(common_face_name);
                                common_face_name = NULL;
                            }
                        }
                        // face + struct：检查 struct 是否实现该 face
                        else if (element_type->kind == TYPE_FACE && elem_type->kind == TYPE_STRUCT
                                 && element_type->struct_name && elem_type->struct_name) {
                            ObjStructDef* cur_sdef = struct_def_find(elem_type->struct_name);
                            if (cur_sdef && struct_implements_face(cur_sdef, face_def_find(element_type->struct_name))) {
                                type_free(elem_type);
                                promoted = 1;
                            } else {
                                free(common_face_name);
                                common_face_name = NULL;
                            }
                        }
                        // struct + face：检查 struct 是否实现该 face，提升为 face 类型
                        else if (element_type->kind == TYPE_STRUCT && elem_type->kind == TYPE_FACE
                                 && element_type->struct_name && elem_type->struct_name) {
                            ObjStructDef* cur_sdef = struct_def_find(element_type->struct_name);
                            ObjFaceDef* fdef = face_def_find(elem_type->struct_name);
                            if (cur_sdef && struct_implements_face(cur_sdef, fdef)) {
                                free(common_face_name);
                                common_face_name = strdup(elem_type->struct_name);
                                type_free(element_type);
                                type_free(elem_type);
                                element_type = type_new(TYPE_FACE);
                                element_type->struct_name = strdup(common_face_name);
                                promoted = 1;
                            } else {
                                free(common_face_name);
                                common_face_name = NULL;
                            }
                        }
                        // face + face：检查是否同一个 face
                        else if (element_type->kind == TYPE_FACE && elem_type->kind == TYPE_FACE
                                 && element_type->struct_name && elem_type->struct_name) {
                            if (strcmp(element_type->struct_name, elem_type->struct_name) == 0) {
                                type_free(elem_type);
                                promoted = 1;
                            } else {
                                free(common_face_name);
                                common_face_name = NULL;
                            }
                        }
                        
                        if (!promoted) {
                            // 无法类型提升，返回 any[]
                            type_free(elem_type);
                            type_free(element_type);
                            free(common_face_name);
                            common_face_name = NULL;
                            result = type_array(type_new(TYPE_ANY));
                            break;
                        }
                    }
                }
                if (!result) {
                    // ⚠ 数组**不**把全 null 推成 any（与字典不同）：
                    //   `Array[int?] arr = [null, null]` 是合法写法，推成 `Array[any]` 会因为
                    //   "数组类型不变"而报不匹配（实测回归）。`[null]` 的"待填"需求改由
                    //   下标赋值检查放行（元素类型是 null ⇒ 允许赋任何值，见 check_index_assign）。
                    if (!element_type) {
                        element_type = type_new(TYPE_ANY);
                    }
                    result = type_array(element_type);
                }
                free(common_face_name);
            }
            ast->cached_type = type_copy(result);
            return result;
        }
        case AST_DICT: {
            TypeInfo* result = NULL;
            if (ast->u.dict.count == 0) {
                // 空字典返回 NULL 键值类型（类似空数组），允许后续类型推断
                result = type_dict(NULL, NULL);
            } else {
                TypeInfo* key_type = NULL;
                TypeInfo* value_type = NULL;
                for (int i = 0; i < ast->u.dict.count; i++) {
                    // 推断键类型
                    Ast* key_ast = ast->u.dict.entries[i].key;
                    TypeInfo* curr_key = NULL;
                    if (key_ast->kind == AST_NUM) {
                        curr_key = type_new(TYPE_INT);
                    } else {
                        // AST_STRING（标识符也转为字符串）或其他
                        curr_key = type_new(TYPE_STRING);
                    }
                    if (!key_type) {
                        key_type = curr_key;
                    } else if (!type_equals(key_type, curr_key)) {
                        type_free(key_type);
                        type_free(curr_key);
                        key_type = type_new(TYPE_ANY);
                    } else {
                        type_free(curr_key);
                    }

                    // 推断值类型
                    TypeInfo* curr_value = infer_expr_type(s, ast->u.dict.entries[i].value);
                    if (!value_type) {
                        value_type = curr_value;
                    } else {
                        if (!type_equals(value_type, curr_value)) {
                            type_free(value_type);
                            value_type = type_new(TYPE_ANY);
                        }
                        type_free(curr_value);
                    }
                }
                if (!key_type) key_type = type_new(TYPE_STRING);
                if (!value_type) value_type = type_new(TYPE_ANY);
                // ★ 2026-11-03：**值类型是 null 字面量 ⇒ 用 any**。
                //   `{"k": null}` 的本意是"这个键现在是空的、以后可能填任何东西"，
                //   而推断成 `Dict[string, null]` 会让 `d["k"] = 6` 报
                //   「期望类型: null，实际类型: int」——用户会以为"字典不能存别的值"
                //   （实测踩到过：必须先写 `Dict[string, any] d = {...}` 才行）。
                //   null 字面量不携带元素类型信息，取 any 才符合直觉。
                if (value_type->kind == TYPE_NULL) {
                    type_free(value_type);
                    value_type = type_new(TYPE_ANY);
                }
                result = type_dict(key_type, value_type);
            }
            ast->cached_type = type_copy(result);
            return result;
        }
        case AST_VAR: {
            if (ast->cached_type) {
                return type_copy(ast->cached_type);
            }
            Symbol* sym = scope_resolve(s->current, ast->u.var.name);
            if (sym && sym->type) {
                ast->cached_type = type_copy(sym->type);
                return type_copy(sym->type);
            }
            // 函数名引用：从函数表构造 TYPE_FUNCTION 类型
            if (sym && (sym->kind == SYM_GLOBAL_FUNC || sym->kind == SYM_LOCAL)) {
                Ast* func_def = func_table_find(&s->func_table, ast->u.var.name);
                if (func_def && func_def->kind == AST_FUNC_DEF) {
                    TypeInfo* ret_type = func_def->u.func.return_type ? type_copy(func_def->u.func.return_type) : type_new(TYPE_ANY);
                    TypeInfo* func_type = type_function(ret_type, func_def->u.func.param_types, func_def->u.func.pcnt);
                    ast->cached_type = func_type;
                    return type_copy(func_type);
                }
            }
            if (ast->u.var.ref.type_kind != TYPE_ANY && ast->u.var.ref.type_kind != TYPE_INFER) {
                ast->cached_type = type_new(ast->u.var.ref.type_kind);
                if (ast->u.var.ref.struct_name &&
                    (ast->u.var.ref.type_kind == TYPE_STRUCT ||
                     ast->u.var.ref.type_kind == TYPE_FACE ||
                     ast->u.var.ref.type_kind == TYPE_CSTRUCT ||
                     ast->u.var.ref.type_kind == TYPE_ENUM)) {
                    ast->cached_type->struct_name = strdup(ast->u.var.ref.struct_name);
                }
            } else {
                ast->cached_type = type_new(TYPE_ANY);
            }
            return type_copy(ast->cached_type);
        }
        case AST_BINOP: {
            TypeInfo* left = infer_expr_type(s, ast->u.binop.l);
            TypeInfo* right = infer_expr_type(s, ast->u.binop.r);
            TypeInfo* result = NULL;

            // ★ 枚举按 int 参与本 case 的**全部**推导（口径「枚举 = int」，2026-10-12 补）
            //   枚举在语义期就是整数（成员折叠成 int、`type(E.X)` == "int"），但下面的数值推导链
            //   只认 TYPE_INT ⇒ 枚举型**变量**（`E?` 与 `E` 都算）会落到两个末尾兜底上 ✗：
            //     · 普通支末尾 `else ⇒ result = FLOAT` ⇒ `int n = 枚举变量 + 1` 报「期望 int，实际 float」✗
            //     · nullable 支末尾 `else ⇒ result = ANY`  ⇒ 赋值/返回处再报「实际 any」✗
            //   ⇒ 进 case 时把枚举归一成 int（**保留 nullable** —— 下面 is_nullable_value_kind
            //     就靠它判可空警告 ✓；丢掉枚举名 —— 数值推导用不到，且 int ↔ 枚举本就不查名 ✓）
            if (left && left->kind == TYPE_ENUM) {
                TypeInfo* conv = type_new(TYPE_INT);
                conv->nullable = left->nullable;
                type_free(left);
                left = conv;
            }
            if (right && right->kind == TYPE_ENUM) {
                TypeInfo* conv = type_new(TYPE_INT);
                conv->nullable = right->nullable;
                type_free(right);
                right = conv;
            }

            // ★ 2026-11-11（压测）：**C 布局整型**（i8..u64 / c_int..c_size）同样归一成 int。
            //   它们来自 cstruct 字段（`arr[i].id`）或类型方法（`V3.size()` /`offset_of`），
            //   而下方的数值推导链只认 TYPE_INT ⇒ `int * 字面量` 一路落到末尾兜底
            //   `result = FLOAT`：实测 `int a = V3.size() * 3`、`int t = arr[i].id + 1`
            //   都报「期望 int，实际 float」（值本身是对的，只是**类型**错）。
            //   口径与 `type_is_integer_kind` 一致（枚举 / C 布局整型都算整数）。
            if (left && left->kind != TYPE_INT && left->kind != TYPE_BIGINT &&
                type_is_integer_kind(left->kind)) {
                TypeInfo* conv = type_new(TYPE_INT);
                conv->nullable = left->nullable;
                type_free(left);
                left = conv;
            }
            if (right && right->kind != TYPE_INT && right->kind != TYPE_BIGINT &&
                type_is_integer_kind(right->kind)) {
                TypeInfo* conv = type_new(TYPE_INT);
                conv->nullable = right->nullable;
                type_free(right);
                right = conv;
            }

            // ★ T11：**确定是 null** 的操作数 ⇒ 编译错误
            //   （`var a = null; a + 1` / `int? a = null; a + 1`；不确定的走下面的警告 + VM 运行期检查）
            if (is_arith_or_bitop_for_null_check(ast->u.binop.op)) {
                report_known_null_operand(s, ast->u.binop.l, ast);
                report_known_null_operand(s, ast->u.binop.r, ast);
            }

            switch (ast->u.binop.op) {
                case TOK_PLUS: {
                    // 字符串拼接：任一操作数是 string 时结果为 string
                    if (left && right &&
                        (left->kind == TYPE_STRING || right->kind == TYPE_STRING)) {
                        result = type_new(TYPE_STRING);
                    }
                    // null 参与加法 -> 编译错误
                    else if (left && right &&
                        (left->kind == TYPE_NULL || right->kind == TYPE_NULL)) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "null 类型不能参与算术运算，请先检查变量是否为 null");
                        result = type_new(TYPE_ANY);
                    }
                    // nullable 值类型参与算术运算 -> 警告
                    else if (is_nullable_value_kind(left) || is_nullable_value_kind(right)) {
                        check_nullable_arith(s, ast->u.binop.l, ast->u.binop.r, left, right, ast->line, ast->column);
                        // 继续走数值类型推导
                        if (left->kind == TYPE_GENERIC_PARAM) {
                            result = type_copy(left);
                        } else if (right->kind == TYPE_GENERIC_PARAM) {
                            result = type_copy(left);
                        } else if (left->kind == TYPE_BIGINT || right->kind == TYPE_BIGINT) {
                            result = type_new(TYPE_BIGINT);
                        } else if (left->kind == TYPE_INT && right->kind == TYPE_INT) {
                            result = type_new(TYPE_INT);
                        } else if (left->kind == TYPE_FLOAT || right->kind == TYPE_FLOAT) {
                            result = type_new(TYPE_FLOAT);
                        } else {
                            result = type_new(TYPE_ANY);
                        }
                    }
                    // 如果任一操作数是 ANY，结果是 ANY
                    else if (left && right &&
                        (left->kind == TYPE_ANY || right->kind == TYPE_ANY)) {
                        result = type_new(TYPE_ANY);
                    }
                    // bool 参与加法 -> 编译错误
                    else if (left && right &&
                        (left->kind == TYPE_BOOL || right->kind == TYPE_BOOL)) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "bool 类型不能参与算术运算");
                        result = type_new(TYPE_ANY);
                    }
                    // ★ 2026-11-07：**非数值类型之间（或数值与对象之间）的 `+`**
                    //   此前静默通过：VM 的 OP_ADD 对非数值一律退化成"转字符串拼接"
                    //   ⇒ `[1] + [2]` 静态类型被推导为 Array[int]，运行时却得到字符串
                    //   "[1][2]"（len=6）—— 类型系统与实际值不一致，后患极大 ✗
                    //   这里在编译期拦住；字符串拼接（任一侧 string）、any / 泛型 / 多返回值
                    //   （多返回值按文档自动取第一个）仍照旧放行 ✓
                    else if (left && right &&
                             left->kind != TYPE_CLIB && right->kind != TYPE_CLIB &&
                             ((left->kind != TYPE_GENERIC_PARAM &&
                               left->kind != TYPE_MULTI_RET &&
                               left->kind != TYPE_POISON &&
                               !plus_operand_is_numeric(left->kind)) ||
                              (right->kind != TYPE_GENERIC_PARAM &&
                               right->kind != TYPE_MULTI_RET &&
                               right->kind != TYPE_POISON &&
                               !plus_operand_is_numeric(right->kind)))) {
                        char lbuf[128], rbuf[128];
                        snprintf(lbuf, sizeof(lbuf), "%s", type_to_string(left));
                        snprintf(rbuf, sizeof(rbuf), "%s", type_to_string(right));
                        // ★ 2026-11-11：漏 `await` 是最常见的 async 手误 —— 直接把话说明白
                        const char* future_hint = "";
                        if (left->kind == TYPE_FUTURE || right->kind == TYPE_FUTURE) {
                            future_hint =
                                "\n  提示: 这是 async 调用返回的 Future —— 需要 `await` 才能取值；"
                                "建议先 `var v = await 任务()`，再参与运算";
                        }
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                            "类型 '%s' 与 '%s' 不能相加 —— `+` 只支持数值与字符串拼接；"
                            "数组追加元素请用 `a.add(x)`（批量可写循环），"
                            "其它类型请用 `_str(...)` 显式转字符串%s",
                            lbuf, rbuf, future_hint);
                        // 毒值：根因已报过 ⇒ 下游（声明/调用/方法查找）静默，避免级联
                        result = type_new(TYPE_POISON);
                    }
                    // 数值类型推导：int + int = int, int + float = float, float + float = float
                    // bigint + int/float/bigint = bigint
                    // 泛型参数：T + T = T（运行时确定具体类型）
                    else if (left && right) {
                        // 泛型参数参与运算：T + 1 = T（保持泛型类型）
                        if (left->kind == TYPE_GENERIC_PARAM) {
                            result = type_copy(left);
                        } else if (right->kind == TYPE_GENERIC_PARAM) {
                            result = type_copy(left);
                        } else if (left->kind == TYPE_BIGINT || right->kind == TYPE_BIGINT) {
                            result = type_new(TYPE_BIGINT);
                        } else if (left->kind == TYPE_INT && right->kind == TYPE_INT) {
                            result = type_new(TYPE_INT);
                        } else if (type_equals(left, right)) {
                            // 相同类型（包括泛型参数 TYPE_GENERIC_PARAM），结果保持该类型
                            result = type_copy(left);
                        } else if (left->kind == TYPE_CLIB || right->kind == TYPE_CLIB) {
                            // clib 类型：返回的是 C 类型（i32/i64/f32 等），需要 as int/as float 显式转换
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "clib 返回的 C 类型不能直接参与运算，请用 as int 或 as float 显式转换");
                            result = type_new(TYPE_ANY);
                        } else {
                            result = type_new(TYPE_FLOAT);
                        }
                    } else {
                        result = type_new(TYPE_ANY);
                    }
                    break;
                }
                case TOK_MINUS:
                case TOK_STAR: {
                    // null 参与减法/乘法 -> 编译错误
                    if (left && right &&
                        (left->kind == TYPE_NULL || right->kind == TYPE_NULL)) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "null 类型不能参与算术运算，请先检查变量是否为 null");
                        result = type_new(TYPE_ANY);
                    }
                    // nullable 值类型参与算术运算 -> 警告
                    else if (is_nullable_value_kind(left) || is_nullable_value_kind(right)) {
                        check_nullable_arith(s, ast->u.binop.l, ast->u.binop.r, left, right, ast->line, ast->column);
                        if (left->kind == TYPE_GENERIC_PARAM) {
                            result = type_copy(left);
                        } else if (right->kind == TYPE_GENERIC_PARAM) {
                            result = type_copy(left);
                        } else if (left->kind == TYPE_BIGINT || right->kind == TYPE_BIGINT) {
                            result = type_new(TYPE_BIGINT);
                        } else if (left->kind == TYPE_INT && right->kind == TYPE_INT) {
                            result = type_new(TYPE_INT);
                        } else if (left->kind == TYPE_FLOAT || right->kind == TYPE_FLOAT) {
                            result = type_new(TYPE_FLOAT);
                        } else {
                            result = type_new(TYPE_ANY);
                        }
                    }
                    // 如果任一操作数是 ANY，结果是 ANY
                    else if (left && right &&
                        (left->kind == TYPE_ANY || right->kind == TYPE_ANY)) {
                        result = type_new(TYPE_ANY);
                    }
                    // bool 参与减法/乘法 -> 编译错误
                    else if (left && right &&
                        (left->kind == TYPE_BOOL || right->kind == TYPE_BOOL)) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "bool 类型不能参与算术运算");
                        result = type_new(TYPE_ANY);
                    }
                    // string 参与减法/乘法 -> 编译错误
                    else if (left && right &&
                        (left->kind == TYPE_STRING || right->kind == TYPE_STRING)) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "string 类型不能参与算术运算");
                        result = type_new(TYPE_ANY);
                    }
                    // ★ 2026-12-03（压测）：容器/struct 等**确定非数值**的操作数也编译期拦
                    //   （此前 `[1] * 2` / `new S() - 1` 编过、运行期才报「操作数必须是数字」；
                    //    与 `+` 的口径对齐 —— 泛型/any/多返回值/clib/毒值放行，宁漏不误报）。
                    else if (left && right &&
                             (!binop_operand_maybe_numeric(left->kind) ||
                              !binop_operand_maybe_numeric(right->kind))) {
                        char lbuf[128], rbuf[128];
                        snprintf(lbuf, sizeof(lbuf), "%s", type_to_string(left));
                        snprintf(rbuf, sizeof(rbuf), "%s", type_to_string(right));
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                            "类型 '%s' 与 '%s' 不能参与%s —— 只支持数值操作数；"
                            "容器/struct 等请先取元素，或 `_int(...)` / 显式转换",
                            lbuf, rbuf, ast->u.binop.op == TOK_MINUS ? "减法" : "乘法");
                        result = type_new(TYPE_POISON);
                    }
                    // 数值类型推导
                    else if (left && right) {
                        // 泛型参数参与运算：T - 1 = T, T * 2 = T（保持泛型类型）
                        if (left->kind == TYPE_GENERIC_PARAM) {
                            result = type_copy(left);
                        } else if (right->kind == TYPE_GENERIC_PARAM) {
                            result = type_copy(left);
                        } else if (left->kind == TYPE_BIGINT || right->kind == TYPE_BIGINT) {
                            result = type_new(TYPE_BIGINT);
                        } else if (left->kind == TYPE_INT && right->kind == TYPE_INT) {
                            result = type_new(TYPE_INT);
                        } else if (type_equals(left, right)) {
                            result = type_copy(left);
                        } else if (left->kind == TYPE_CLIB || right->kind == TYPE_CLIB) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "clib 返回的 C 类型不能直接参与运算，请用 as int 或 as float 显式转换");
                            result = type_new(TYPE_ANY);
                        } else {
                            result = type_new(TYPE_FLOAT);
                        }
                    } else {
                        result = type_new(TYPE_ANY);
                    }
                    break;
                }
                case TOK_SLASH:
                    // null 参与除法 -> 编译错误
                    if (left && right &&
                        (left->kind == TYPE_NULL || right->kind == TYPE_NULL)) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "null 类型不能参与算术运算，请先检查变量是否为 null");
                        result = type_new(TYPE_ANY);
                    }
                    // nullable 值类型参与算术运算 -> 警告
                    else if (is_nullable_value_kind(left) || is_nullable_value_kind(right)) {
                        check_nullable_arith(s, ast->u.binop.l, ast->u.binop.r, left, right, ast->line, ast->column);
                        if (left->kind == TYPE_INT && right->kind == TYPE_INT) {
                            result = type_new(TYPE_INT);
                        } else if (left->kind == TYPE_FLOAT || right->kind == TYPE_FLOAT) {
                            result = type_new(TYPE_FLOAT);
                        } else if (left->kind == TYPE_BIGINT || right->kind == TYPE_BIGINT) {
                            result = type_new(TYPE_BIGINT);
                        } else {
                            result = type_new(TYPE_ANY);
                        }
                    }
                    // 如果任一操作数是 ANY，结果是 ANY
                    else if (left && right &&
                        (left->kind == TYPE_ANY || right->kind == TYPE_ANY)) {
                        result = type_new(TYPE_ANY);
                    }
                    // bool 参与除法 -> 编译错误
                    else if (left && right &&
                        (left->kind == TYPE_BOOL || right->kind == TYPE_BOOL)) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "bool 类型不能参与算术运算");
                        result = type_new(TYPE_ANY);
                    }
                    // string 参与除法 -> 编译错误
                    else if (left && right &&
                        (left->kind == TYPE_STRING || right->kind == TYPE_STRING)) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "string 类型不能参与算术运算");
                        result = type_new(TYPE_ANY);
                    }
                    // ★ 2026-12-03（压测）：容器/struct 等确定非数值 ⇒ 编译期拦（同 `+` 口径）
                    else if (left && right &&
                             (!binop_operand_maybe_numeric(left->kind) ||
                              !binop_operand_maybe_numeric(right->kind))) {
                        char lbuf[128], rbuf[128];
                        snprintf(lbuf, sizeof(lbuf), "%s", type_to_string(left));
                        snprintf(rbuf, sizeof(rbuf), "%s", type_to_string(right));
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                            "类型 '%s' 与 '%s' 不能参与除法 —— 只支持数值操作数；"
                            "容器/struct 等请先取元素，或 `_int(...)` / 显式转换",
                            lbuf, rbuf);
                        result = type_new(TYPE_POISON);
                    }
                    // 泛型参数参与运算：T / 1 = T（保持泛型类型）
                    else if (left && right &&
                             (left->kind == TYPE_GENERIC_PARAM || right->kind == TYPE_GENERIC_PARAM)) {
                        result = (left->kind == TYPE_GENERIC_PARAM) ? type_copy(left) : type_copy(left);
                    }
                    // int / int = int
                    else if (left && right &&
                             (left->kind == TYPE_INT && right->kind == TYPE_INT)) {
                        result = type_new(TYPE_INT);
                    }
                    // float involved → float (int/float, bigint/float, etc.)
                    else if (left && right &&
                             (left->kind == TYPE_FLOAT || right->kind == TYPE_FLOAT)) {
                        result = type_new(TYPE_FLOAT);
                    }
                    // bigint involved → bigint (bigint/int, bigint/bigint)
                    else if (left && right &&
                             (left->kind == TYPE_BIGINT || right->kind == TYPE_BIGINT)) {
                        result = type_new(TYPE_BIGINT);
                    }
                    // 相同类型（包括泛型参数），结果保持该类型
                    else if (left && right && type_equals(left, right)) {
                        result = type_copy(left);
                    }
                    else if (left && right &&
                             (left->kind == TYPE_CLIB || right->kind == TYPE_CLIB)) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "clib 返回的 C 类型不能直接参与运算，请用 as int 或 as float 显式转换");
                        result = type_new(TYPE_ANY);
                    }
                    else {
                        result = type_new(TYPE_FLOAT);
                    }
                    break;
                case TOK_MOD:
                case TOK_BITAND:
                case TOK_BITOR:
                case TOK_BITXOR:
                case TOK_SHL:
                case TOK_SHR:
                case TOK_USHR:
                    // null 参与位运算/取模 -> 编译错误
                    //   ★ 2026-10-24：文案按**实际算子**分组（见 bitop_group_name 的说明）
                    if (left && right &&
                        (left->kind == TYPE_NULL || right->kind == TYPE_NULL)) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                            "null 类型不能参与%s，请先检查变量是否为 null",
                            bitop_group_name(ast->u.binop.op));
                        result = type_new(TYPE_ANY);
                    }
                    // nullable 值类型参与位运算/取模 -> 警告
                    else if (is_nullable_value_kind(left) || is_nullable_value_kind(right)) {
                        check_nullable_arith(s, ast->u.binop.l, ast->u.binop.r, left, right, ast->line, ast->column);
                        if (left->kind == TYPE_BIGINT || right->kind == TYPE_BIGINT) {
                            result = type_new(TYPE_BIGINT);
                        } else {
                            result = type_new(TYPE_INT);
                        }
                    }
                    // bool 参与位运算/取模 -> 编译错误
                    //   ★ 2026-10-24：文案改成"位运算/取模"（原来一律说"算术运算"，
                    //     可 `true & 1` 里根本没有算术）＋ 给逻辑运算的正确写法（`and`/`or`/`not`）
                    else if (left && right &&
                        (left->kind == TYPE_BOOL || right->kind == TYPE_BOOL)) {
                        // 取模没有"布尔版"，别再提 and/or/not（那是位运算的替代写法）
                        if (ast->u.binop.op == TOK_MOD) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                "bool 类型不能参与取模（`%%` 需要整数操作数，bool 请先 _int(b)）");
                        } else {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                "bool 类型不能参与位运算（它需要整数操作数；布尔运算请用 and / or / not）");
                        }
                        result = type_new(TYPE_ANY);
                    }
                    // string 参与位运算/取模 -> 编译错误
                    else if (left && right &&
                        (left->kind == TYPE_STRING || right->kind == TYPE_STRING)) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                            "string 类型不能参与%s（它需要整数操作数）",
                            bitop_group_name(ast->u.binop.op));
                        result = type_new(TYPE_ANY);
                    }
                    // ★ 2026-10-24：float 参与**位运算** -> 编译错误（取模除外！）
                    //   原来这一整组（MOD/BITAND/BITOR/BITXOR/SHL/SHR/USHR）共用一条链，
                    //   没有 float 分支 ⇒ 掉进最后的 else 当 int 处理：
                    //     · `1 & 2.5`  编译通过，运行时才报「位与运算: 操作数必须是整数」✗
                    //       而 `"a" & 1` / `true & 1` 编译期就能拦住 ⇒ 三个口径不一致
                    //     · `1.5 << 1` 更糟：运行时把 float 静默截断成 1 再移位，给出 2、零提示
                    //   ⚠ 必须排除 TOK_MOD：`7.5 % 3 = 1.5` 是**合法**的浮点取模，不能误伤。
                    else if (ast->u.binop.op != TOK_MOD && left && right &&
                        (left->kind == TYPE_FLOAT || right->kind == TYPE_FLOAT)) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                            "float 类型不能参与位运算（请先转成整数：_int(x) 或 x as int；"
                            "取模 %% 是允许的）");
                        result = type_new(TYPE_ANY);
                    }
                    // ★ 2026-12-03（压测）：容器/struct 等确定非数值 ⇒ 编译期拦
                    //   （此前 `[1] % 2` / `[1] & 2` 编过、运行期才报「操作数必须是整数」；
                    //    与 `+`/`-`/`*` 口径对齐，泛型/any/多返回值/clib/毒值放行，宁漏不误报）。
                    else if (left && right &&
                             (!binop_operand_maybe_numeric(left->kind) ||
                              !binop_operand_maybe_numeric(right->kind))) {
                        char lbuf[128], rbuf[128];
                        snprintf(lbuf, sizeof(lbuf), "%s", type_to_string(left));
                        snprintf(rbuf, sizeof(rbuf), "%s", type_to_string(right));
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                            "类型 '%s' 与 '%s' 不能参与%s（它需要数值操作数）",
                            lbuf, rbuf, bitop_group_name(ast->u.binop.op));
                        result = type_new(TYPE_POISON);
                    }
                    // 位运算和取模：如果任一操作数是 bigint，返回 bigint
                    else if (left && right &&
                        (left->kind == TYPE_BIGINT || right->kind == TYPE_BIGINT)) {
                        result = type_new(TYPE_BIGINT);
                    }
                    // 否则返回整数
                    else {
                        result = type_new(TYPE_INT);
                    }
                    break;
                case TOK_LT:
                case TOK_GT:
                case TOK_LE:
                case TOK_GE:
                    // 大小比较：**两边都必须可比**（旧判据"只要有一边是数值/字符串就放行"
                    // 会让 `true < 1` / `[1] < 2` / struct/函数值/Channel < 数字 编过、运行期才炸）
                    if (left && right &&
                        left->kind != TYPE_ANY && right->kind != TYPE_ANY) {
                        int left_is_num = order_comparable_kind(left->kind);
                        int right_is_num = order_comparable_kind(right->kind);
                        int left_is_string = (left->kind == TYPE_STRING);
                        int right_is_string = (right->kind == TYPE_STRING);
                        // 泛型参数参与比较：具体类型要到实例化后才知道 ⇒ 放行
                        int any_generic = (left->kind == TYPE_GENERIC_PARAM ||
                                           right->kind == TYPE_GENERIC_PARAM);
                        // 多返回值：与 `+` 的既有口径一致（按文档自动取第一个），放行
                        int any_multi_ret = (left->kind == TYPE_MULTI_RET ||
                                             right->kind == TYPE_MULTI_RET);
                        if ((left_is_num && right_is_num) ||
                            (left_is_string && right_is_string) ||
                            any_generic || any_multi_ret) {
                            // 合法：数值↔数值 / string↔string / 含泛型参数 / 多返回值
                        } else if ((left_is_num && right_is_string) ||
                                   (left_is_string && right_is_num)) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "数值类型不能和 string 类型进行大小比较");
                        } else {
                            char lbuf[128];
                            char rbuf[128];
                            snprintf(lbuf, sizeof(lbuf), "%s", type_to_string(left));
                            snprintf(rbuf, sizeof(rbuf), "%s", type_to_string(right));
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                "不兼容的类型不能进行大小比较：%s 与 %s —— 只有"
                                "数值↔数值、string↔string、enum↔数值 才能比较大小"
                                "（bool 的真假判断请直接用条件，如 `if flag`）",
                                lbuf, rbuf);
                        }
                    }
                    // any 类型不能参与大小比较（如无类型参数的 Array 元素）：
                    // 编译期能确定的类型问题不放过到运行时
                    else if (left && right &&
                               (left->kind == TYPE_ANY || right->kind == TYPE_ANY)) {
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                            "any 类型不能参与大小比较，请指定数组元素类型（如 Array[int]）");
                    }
                    result = type_new(TYPE_BOOL);
                    break;
                case TOK_EQEQ:
                case TOK_NEQ:
                    result = type_new(TYPE_BOOL);
                    break;
                case TOK_AND:
                case TOK_OR: {
                    // ★ 2026-12-02（压测）：`and` / `or` 是 **Python 式返回操作数**
                    //   （运行期实测：`1 and 2` = 2、`"" or "hello"` = "hello"），
                    //   静态类型却**写死 bool** ⇒ `bool b = "" or "hello"` 编译通过、
                    //   运行期把 string 存进 bool（`type(b)` 是 string）。
                    //   改为：两侧类型相同 ⇒ 该类型；不同 ⇒ any（运行期可能是任一侧，
                    //   要类型安全就让两边一致）。
                    if (left && right && left->kind == TYPE_POISON) {
                        result = type_new(TYPE_POISON);
                    } else if (right && right->kind == TYPE_POISON) {
                        result = type_new(TYPE_POISON);
                    } else if (left && right && left->kind == right->kind &&
                               left->kind != TYPE_ANY && left->kind != TYPE_UNKNOWN) {
                        result = type_copy(left);
                    } else {
                        result = type_new(TYPE_ANY);
                    }
                    break;
                }
                case TOK_IN:
                case TOK_NOT_IN: {
                    // ★ 2026-10-24：**`in` / `not in` 的类型检查**
                    //   原来和 == / and / or 共用一条"直接返回 bool"，什么都不查 ⇒
                    //   下面三种写法全部静默 false，用户以为"没匹配到"，实际类型写错了：
                    //       3 in "hello"      （拿 int 去 string 里找子串）
                    //       2.5 in [1, 2, 3]  （float 找 int 数组，永远匹配不到）
                    //       3 in 5            （右边根本不是容器）
                    //   （第四轮报告 B4）
                    if (right) {
                        TypeKind rk = right->kind;
                        int rk_container = (rk == TYPE_ARRAY || rk == TYPE_DICT ||
                                            rk == TYPE_STRING || rk == TYPE_ANY || rk == TYPE_UNKNOWN);
                        if (!rk_container) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                "`in` 的右边必须是容器（Array / Dict / string），实际是 %s",
                                type_kind_to_string(rk));
                        }
                        // ★ 2026-11-07：`3 in "hello"` 此前**静默恒 false** ✗
                        //   对 string 来说 `in` 是**子串查找** ⇒ 左值必须是 string；
                        //   左边是 int/float/对象等永远找不到（实测 3 in "hello" = false）。
                        if (rk == TYPE_STRING && left &&
                            left->kind != TYPE_STRING &&
                            left->kind != TYPE_ANY && left->kind != TYPE_UNKNOWN &&
                            left->kind != TYPE_INFER && left->kind != TYPE_POISON &&
                            left->kind != TYPE_MULTI_RET) {
                            error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                                "`in` 对 string 是**子串查找**，左边必须是 string（实际是 %s）"
                                "—— 否则结果恒为 false；想找数字/字符请先转成字符串（如 `_str(x) in s`）",
                                type_kind_to_string(left->kind));
                        }
                        // ⚠ 2026-10-24：**不查"左边与元素/键类型"**（曾试过，回退了）。
                        //   test_dict_int_keys:130 里有 `"5" in dict[int, ...]` —— 元素/键类型
                        //   检查会把它当错误，但那是合法的动态用法（dict 的键在运行时按值比）。
                        //   ⇒ 只保留"右边必须是容器"这一条（`3 in 5` 那种确实该拦）。
                    }
                    result = type_new(TYPE_BOOL);
                    break;
                }
                case TOK_NULL_COALESCE: {
                    // left ?? right → 结果类型 = left 去可空化
                    //   ★ 2026-10-22 修：left 是 **any/unknown**（拿不到确定类型，如 `opts["w"]`
                    //     这类字典取值）时，**退用 right 的类型**。
                    //     语义依据：right 是"左为空时的默认值"，通常就代表调用方期望的类型
                    //     ⇒ `opts["w"] ?? 360` 应推 int。原来一律用 left ⇒ 得到 any，
                    //     于是 `int w = opts["w"] ?? 360` 编译失败，只能写 `_int(...)` 中转 ✗
                    int from_left = 0;
                    if (left && left->kind != TYPE_ANY && left->kind != TYPE_UNKNOWN) {
                        result = type_copy(left);
                        // ★ 2026-12-03（压测）：**两侧都可能为空**时结果仍可能为 null ⇒ 保留可空性。
                        //   此前一律把结果去可空化 ⇒ `int? a; int? b; int c = a ?? b` 里 c 静态是
                        //   int、运行期却是 null（`type(c)` 实测 "null"，静默空值流入非空）。
                        //   只有「左侧可空 且（右侧可空 或 右侧就是字面量 null）」才可能为 null。
                        result->nullable = (left->nullable && right &&
                                            (right->nullable || right->kind == TYPE_NULL)) ? 1 : 0;
                        from_left = 1;
                    } else if (right && right->kind != TYPE_ANY && right->kind != TYPE_UNKNOWN) {
                        result = type_copy(right);
                    } else if (left) {
                        result = type_copy(left);
                    } else {
                        result = type_new(TYPE_ANY);
                    }
                    // ★ 2026-12-03（压测）：右侧默认值的类型必须能赋给**左侧非空类型** ——
                    //   此前完全忽略右侧类型 ⇒ `int? x; int z = x ?? "str"` 编译全绿、
                    //   运行期 z 实际是 string（`type(z)` 实测 "string"，静默破坏静态类型）；
                    //   `int? y; var v = y ?? 1.5` 的 v 静态 int、实际 float。
                    //   只查「左侧非空类型具体 + 右侧非空且具体」：右侧可空/any/泛型/null 一律放过
                    //   （`a ?? b` 两侧都可空这类合法写法不能误报；宁漏不误报）。
                    if (from_left && result &&
                        result->kind != TYPE_ANY && result->kind != TYPE_UNKNOWN &&
                        result->kind != TYPE_INFER && result->kind != TYPE_NULL &&
                        result->kind != TYPE_GENERIC_PARAM &&
                        right && right->kind != TYPE_NULL && right->kind != TYPE_ANY &&
                        right->kind != TYPE_UNKNOWN && right->kind != TYPE_INFER &&
                        right->kind != TYPE_GENERIC_PARAM && !right->nullable &&
                        !type_is_compatible(result, right)) {
                        char lbuf[128], rbuf[128];
                        snprintf(lbuf, sizeof(lbuf), "%s", type_to_string(result));
                        snprintf(rbuf, sizeof(rbuf), "%s", type_to_string(right));
                        error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column,
                            "`??` 右侧默认值的类型不匹配：左侧非空类型是 '%s'，右侧是 '%s' —— "
                            "左侧为空时这个默认值会**原样流入**，而静态类型仍是 '%s'"
                            "（运行期真实值会与之不符）✗。请让两侧类型一致，或显式转换"
                            "（_int / _str / as）", lbuf, rbuf, lbuf);
                    }
                    // ★ 2026-12-03：两侧都可空 ⇒ 结果按可空推断（上面）；`int c = a ?? b`
                    //   这类"可空结果接进非空变量"的漏 null，由声明/赋值/返回处的
                    //   warn_nullable_expr_flow 统一覆盖（原 ??-站点临时警告已撤，避免双报）。
                    break;
                }
                default:
                    result = type_new(TYPE_ANY);
                    break;
            }
            type_free(left);
            type_free(right);
            ast->cached_type = type_copy(result);
            return result;
        }
        case AST_UNARY: {
            TypeInfo* operand = infer_expr_type(s, ast->u.unary.operand);
            TypeInfo* result = NULL;
            if (ast->u.unary.op == TOK_NOT) {
                type_free(operand);
                result = type_new(TYPE_BOOL);
            } else if (ast->u.unary.op == TOK_MINUS) {
                report_known_null_operand(s, ast->u.unary.operand, ast);   // ★ T11：同口径
                // 负号：bool 参与 -> 编译错误
                if (operand && operand->kind == TYPE_BOOL) {
                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "bool 类型不能参与算术运算");
                    type_free(operand);
                    result = type_new(TYPE_ANY);
                }
                // 负号：string 参与 -> 编译错误
                else if (operand && operand->kind == TYPE_STRING) {
                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "string 类型不能参与算术运算");
                    type_free(operand);
                    result = type_new(TYPE_ANY);
                }
                // 负号：null 参与 -> 编译错误
                else if (operand && operand->kind == TYPE_NULL) {
                    error_add_at_fmt(ERR_TYPE_MISMATCH, ast->line, ast->column, "null 类型不能参与算术运算，请先检查变量是否为 null");
                    type_free(operand);
                    result = type_new(TYPE_ANY);
                }
                // 负号：nullable 值类型参与 -> 警告
                else if (operand && operand->nullable &&
                    (operand->kind == TYPE_INT || operand->kind == TYPE_FLOAT ||
                     operand->kind == TYPE_BOOL || operand->kind == TYPE_BIGINT ||
                     operand->kind == TYPE_ENUM)) {   // 枚举 = int（2026-10-12 补，同上）
                    warning_add_at_fmt(WARN_NULLABLE_ARITH, ast->line, ast->column,
                        "nullable 值类型参与算术运算，运行时可能为 null，请先检查变量是否为 null（如 if a != null）");
                    result = operand;
                }
                // 保持原有数值类型
                else {
                    result = operand;
                }
            } else {
                result = operand;
            }
            ast->cached_type = type_copy(result);
            return result;
        }
        case AST_CALL: {
            // 先对所有参数进行类型推断（触发参数中的类型检查）
            for (int i = 0; i < ast->u.call.args.count; i++) {
                TypeInfo* arg_type = infer_expr_type(s, ast->u.call.args.items[i]);
                if (arg_type) type_free(arg_type);
            }

            // ★ 2026-11-08：format / 插值字符串的「转换符 vs 实参类型」编译期提醒。
            //   `$"{字符串:d}"` 运行期**静默**输出字面量 `<type_error>`；
            //   `$"{字符串:.2f}"` 更隐蔽 —— 输出 0.00 ✗。能静态看出来就先提醒（any 不猜）。
            // ★ 2026-11-15 扩展（压测发现的三条静默）：原来只处理"恰好 2 个实参"的那一个转换符 ⇒
            //   · 转换符比实参多（`format("%d")`）⇒ 运行期静默输出 `<missing>`
            //   · 实参比转换符多（`format("%s","a","b")`）⇒ 多余实参被静默忽略
            //   · 未知转换符（`format("%q",1)` 拼错）⇒ 运行期把 `%q` 原样输出
            //   现在：逐位对照**每个**转换符；结构不匹配与未知符走 WARN_FORMAT_SPEC，
            //   类型不匹配仍走 WARN_FORMAT_TYPE（两条互补）。
            // ★ 2026-11-22（压测）：对账逻辑已抽成 `semantic_check_format_literal`，
            //   裸调与模块调（`strings.format`）**共用同一份** —— 见下方函数定义
            if (ast->u.call.callee && ast->u.call.callee->kind == AST_VAR &&
                ast->u.call.callee->u.var.name &&
                strcmp(ast->u.call.callee->u.var.name, "format") == 0) {
                semantic_check_format_literal(s, &ast->u.call.args, ast->line, ast->column);
            }

            // ★ 2026-11-03（fuzz 发现）：**立即调用的箭头函数** `((int n) => n * 3)(4)`。
            //   箭头脱糖成 AST_FUNC_DEF 后，下面的分支只处理 callee 是变量 / 模块访问的情形，
            //   于是一个字面量函数调用的结果被算成 any（实测 `int b = (...)（4)` 报"实际 any"、
            //   传给 int 形参也报不匹配）。这里按它的 return 表达式补一条推断。
            if (ast->u.call.callee && ast->u.call.callee->kind == AST_FUNC_DEF) {
                Ast* cfd = ast->u.call.callee;
                TypeInfo* crt = NULL;
                if (cfd->u.func.return_type && cfd->u.func.return_type->kind != TYPE_INFER &&
                    cfd->u.func.return_type->kind != TYPE_ANY) {
                    crt = type_copy(cfd->u.func.return_type);
                } else if (cfd->u.func.body && cfd->u.func.body->kind == AST_BLOCK) {
                    AstList* cblk = &cfd->u.func.body->u.block;
                    for (int ci = 0; ci < cblk->count; ci++) {
                        Ast* cst = cblk->items[ci];
                        if (cst && cst->kind == AST_RETURN && cst->u.ret) {
                            crt = infer_expr_type(s, cst->u.ret);
                            break;
                        }
                    }
                }
                if (crt) {
                    ast->cached_type = type_copy(crt);
                    return crt;
                }
            }

            if (ast->u.call.callee && ast->u.call.callee->kind == AST_VAR) {
                const char* func_name = ast->u.call.callee->u.var.name;

                // 首先检查变量符号的类型（可能是函数类型）
                // 同时检查是否是 async 函数（async 函数返回 Future）
                Ast* func_def_for_async = func_table_find(&s->func_table, func_name);
                Symbol* sym = scope_resolve(s->current, func_name);

                // ★ 2026-11-22（压测）：`x(2)` 而 x 是**普通值**（int / string / struct …）⇒
                //   编译期报错。此前只有运行期那句「只能调用函数（不是对象类型）」（可 catch，
                //   但要跑到那行才知道，且 `try` 没包住就直接终止）。静态类型已经明确不是函数
                //   ⇒ 零误报，提前拦 ✓
                //   ⚠ 只拦"类型**确定**不是函数"的：any / 泛型参数 / 毒值 / null 全部放过
                //     （any 里可能真装着函数值；null 有自己的"函数未定义"文案）
                if (sym && sym->type) {
                    TypeKind ck = sym->type->kind;
                    //   ⚠ 没有 TYPE_VOID：源码里的 `void` 就是 TYPE_NULL（见 vm.c 的
                    //     type_spec_render 注释），所以下面只排 TYPE_NULL 即可
                    if (ck != TYPE_FUNCTION && ck != TYPE_ANY && ck != TYPE_INFER &&
                        ck != TYPE_POISON && ck != TYPE_GENERIC_PARAM && ck != TYPE_NULL) {
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                            "不能调用 '%s' —— 它是 %s 类型的**值**，不是函数；"
                            "调用函数要写成 `函数名(参数)`；若是「字段里存的函数值」，"
                            "先确认该字段确实被赋成了函数（类型别写成了普通字段类型）",
                            func_name, type_to_string(sym->type));
                        semantic_poison_expr(ast);
                        return type_new(TYPE_POISON);
                    }
                }
                if (sym && sym->type && sym->type->kind == TYPE_FUNCTION && sym->type->return_type) {
                    TypeInfo* ret = type_copy(sym->type->return_type);

                    // ★ 2026-11-08：**函数值变量**的调用按静态签名校验实参；
                    //   2026-12-02 收进唯一实现（字段里的函数值也走它）。
                    if (sym->kind == SYM_LOCAL || sym->kind == SYM_PARAM ||
                        sym->kind == SYM_UPVALUE || sym->kind == SYM_GLOBAL) {
                        char fn_label[256];
                        snprintf(fn_label, sizeof(fn_label), "函数值 '%s'", func_name);
                        semantic_check_callable_value_args(s, sym->type, fn_label,
                                                           &ast->u.call.args, ast->line, ast->column);
                    }
                    
                    // async 函数返回 Future 而非声明的返回类型
                    //   ★ T3（2026-10-12）：现在**带上元素类型** —— Future[声明的返回类型] ✓。
                    //     原先是 `type_free(ret); ret = type_new(TYPE_FUTURE);` ⇒ 信息在这里被**丢掉**，
                    //     于是只能靠 AST_AWAIT 里"表达式恰好是调用"的启发式去重新挖回来 ✗
                    //     （Future 一旦来自变量 / 形参 / 字段 / `w?.go()` 就挖不到 ⇒ T3 的 C3 / C6 ✓）
                    //     `ret` 直接**成为元素类型**（不 free ✓），wrap 一层即可 ✓
                    if (func_def_for_async && func_def_for_async->kind == AST_FUNC_DEF &&
                        func_def_for_async->u.func.is_async) {
                        ret = type_future_generic(ret);
                    }
                    
                    // 泛型函数调用：用推断的类型参数替换泛型参数
                    if (ast->u.call.generic_type_count > 0 && ast->u.call.generic_type_names && ast->u.call.generic_type_args) {
                        for (int p = 0; p < ast->u.call.generic_type_count; p++) {
                            TypeInfo* sub = type_substitute(ret,
                                ast->u.call.generic_type_names[p],
                                ast->u.call.generic_type_args[p]);
                            if (sub != ret) {
                                type_free(ret);
                                ret = sub;
                            }
                        }
                    }
                    
                    ast->cached_type = type_copy(ret);
                    return ret;
                }

                // 使用哈希表 O(1) 查找函数定义
                Ast* func_def = func_table_find(&s->func_table, func_name);

                if (func_def && func_def->kind == AST_FUNC_DEF) {
                    TypeInfo* ret = NULL;
                    // async 函数返回 Future 而非声明的返回类型（★ T3：带元素类型 ✓，同上）
                    if (func_def->u.func.is_async) {
                        if (func_def->u.func.return_type &&
                            func_def->u.func.return_type->kind != TYPE_INFER) {
                            ret = type_future_generic(type_copy(func_def->u.func.return_type));
                        } else {
                            ret = type_new(TYPE_FUTURE);   // 无注解 ⇒ 元素未知（退回启发式 ✓）
                        }
                    } else if (func_def->u.func.return_type &&
                               func_def->u.func.return_type->kind != TYPE_INFER) {
                        ret = type_copy(func_def->u.func.return_type);
                    } else {
                        // 无返回类型注解（TYPE_INFER）或无返回类型：统一返回 any
                        ret = type_new(TYPE_ANY);
                    }

                    // 泛型函数调用：用推断的类型参数替换泛型参数
                    if (ast->u.call.generic_type_count > 0 && ast->u.call.generic_type_names && ast->u.call.generic_type_args) {
                        for (int p = 0; p < ast->u.call.generic_type_count; p++) {
                            TypeInfo* sub = type_substitute(ret,
                                ast->u.call.generic_type_names[p],
                                ast->u.call.generic_type_args[p]);
                            type_free(ret);
                            ret = sub;
                        }
                    }

                    ast->cached_type = type_copy(ret);
                    return ret;
                }

                // 找不到函数定义时，检查变量符号的类型
                if (sym && sym->type) {
                    ast->cached_type = type_copy(sym->type);
                    return type_copy(ast->cached_type);
                }

                // ① 完整规格优先（v3.2.8）：内置函数通道此前只有 Kind 槽，表达不了
                //    `ExecResult{...}` 这类**带名字/带字段**的返回类型（`_exec` 的
                //    `[output, code]` 只能表达成 `Array[any]`）⇒ 有规格就用规格
                //    （与模块方法的 return_spec 同一优先级规则）。
                //    NTYPE_BY_ARITY（双形态内置，如 `_env` 读/写返回不同类型）按
                //    **实参个数**先定型（2026-09-28，注册即数据，语义侧无名字特判）。
                {
                    const NativeTypeSpec* fn_spec = native_get_return_spec(func_name);
                    if (fn_spec) {
                        fn_spec = native_type_spec_resolve_for_call(fn_spec, ast->u.call.args.count);
                        // ★ 2026-11-27：关系型规格（返回类型跟随实参，如 `_freeze` / `_thaw`）
                        //   必须把第 0 个实参的**推断类型**代入，否则 `Frozen[Array[int]]`
                        //   推不出来（会退化成 Kind 槽的 any，编译期只读检查全丢）。
                        TypeInfo* spec_ret = NULL;
                        if (native_type_spec_has_arg_ref(fn_spec) && ast->u.call.args.count > 0) {
                            TypeInfo* a0 = infer_expr_type(s, ast->u.call.args.items[0]);
                            spec_ret = native_type_spec_to_info_with_args(fn_spec, a0);
                        } else {
                            spec_ret = native_type_spec_to_info(fn_spec);
                        }
                        if (spec_ret) {
                            ast->cached_type = type_copy(spec_ret);
                            return spec_ret;
                        }
                    }
                }

                TypeKind return_type = native_get_return_type(func_name);
                TypeInfo* ret_type = type_new(return_type);
                // 如果是数组类型，补充元素类型信息
                if (return_type == TYPE_ARRAY) {
                    TypeKind elem = native_get_return_element_type(func_name);
                    if (elem != TYPE_UNKNOWN) {
                        ret_type->element_type = type_new(elem);
                    }
                }
                ast->cached_type = type_copy(ret_type);
                return ret_type;
            }
            // 处理实例方法调用：obj.method()
            if (ast->u.call.callee && ast->u.call.callee->kind == AST_INDEX) {
                Ast* index_ast = ast->u.call.callee;
                if (index_ast->u.index.index && index_ast->u.index.index->kind == AST_STRING) {
                    const char* method_name = index_ast->u.index.index->u.string.value;
                    
                    // 推断对象类型
                    TypeInfo* obj_type = infer_expr_type(s, index_ast->u.index.obj);
                    if (obj_type) {
                        // ★ 2026-12-03（压测）：**容器/字段里存的函数值被直接调用** ——
                        //   `Dict[string, func(int):int] d; d["f"]("hello")` 此前落进"按名分发"
                        //   ⇒ 直接返回 any：实参一个都不比，运行期把 string 塞进 int 回调（静默错值）。
                        //   判据：名字**不是**该类型的原生方法，且下标取出的静态类型确实是
                        //   TYPE_FUNCTION ⇒ 按函数值校验实参并返回其返回类型。
                        //   （原生方法优先 ⇒ `d.get("k")` 不会被误当成"调用键 get 的函数值"。）
                        {
                            const char* tn = native_get_type_name(obj_type->kind);
                            int is_native_method = (tn && native_find_instance_method(tn, method_name)) ? 1 : 0;
                            // ⚠ 只在"**容器/字段里确实存着函数值**"时才走这条：
                            //   普通 struct 方法调用（`u.take(...)` 在 visit 后也是 INDEX 形态）
                            //   的下标推断也可能给出函数类型 —— 若也拦，会把方法调用
                            //   提前 return、跳过泛型返回类型代入（实测 90 个用例回归）。
                            int is_callable_value = 0;
                            if (obj_type->kind == TYPE_DICT) {
                                is_callable_value = (obj_type->value_type &&
                                                     obj_type->value_type->kind == TYPE_FUNCTION);
                            } else if ((obj_type->kind == TYPE_STRUCT || obj_type->kind == TYPE_CSTRUCT) &&
                                       obj_type->struct_name) {
                                Symbol* fsym = scope_resolve(s->current, obj_type->struct_name);
                                if (fsym && fsym->struct_field_names && fsym->struct_field_types) {
                                    for (int fi = 0; fi < fsym->struct_field_count; fi++) {
                                        if (strcmp(fsym->struct_field_names[fi], method_name) == 0 &&
                                            fsym->struct_field_types[fi] &&
                                            fsym->struct_field_types[fi]->kind == TYPE_FUNCTION) {
                                            is_callable_value = 1;
                                            break;
                                        }
                                    }
                                }
                            }
                            if (!is_native_method && is_callable_value) {
                                TypeInfo* idx_ft = infer_expr_type(s, index_ast);
                                if (idx_ft && idx_ft->kind == TYPE_FUNCTION && idx_ft->return_type) {
                                    char fn_label[256];
                                    if (obj_type->kind == TYPE_STRUCT || obj_type->kind == TYPE_CSTRUCT) {
                                        snprintf(fn_label, sizeof(fn_label),
                                                 "函数类型字段 '%s'", method_name);
                                    } else {
                                        snprintf(fn_label, sizeof(fn_label),
                                                 "下标取出的函数值 '%s'", method_name);
                                    }
                                    semantic_check_callable_value_args(s, idx_ft, fn_label,
                                                                       &ast->u.call.args,
                                                                       ast->line, ast->column);
                                    TypeInfo* ret = type_copy(idx_ft->return_type);
                                    ast->cached_type = type_copy(ret);
                                    type_free(idx_ft);
                                    type_free(obj_type);
                                    return ret;
                                }
                                if (idx_ft) type_free(idx_ft);
                            }
                        }
                        // ★ 2026-11-04：跨模块 extend 里**裸写 pri 方法名**的调用也要拦。
                        //   transform_method_body 会把裸调用改写成 `self["方法名"](self, ...)`，
                        //   走的是"按名分发"这条路径，而点号调用那条（visit_module / 下面的
                        //   AST_FIELD_ACCESS）根本看不到它 ⇒ 跨模块扩展能静默调用 pri 方法
                        //   （实测 `extend b.PM { func tryPri(): int { return pv() } }` 直接返回 3 ✗）。
                        //   ⚠ 只在跨模块 extend 上下文里查：用户手写 `obj["方法名"]()` 的
                        //     "运行期按名分发"是既有口径（v1 不拦）；同文件 extend / 自己的方法
                        //     本来也应当放行 ✓
                        if (s->in_cross_module_extend && obj_type->kind == TYPE_STRUCT &&
                            obj_type->struct_name) {
                            pri_check_method_access(s, ast, obj_type, method_name);
                        }
                        // 处理 clib 方法调用
                        if (obj_type->kind == TYPE_CLIB && obj_type->struct_name) {
                            Symbol* clib_sym = scope_resolve(s->current, obj_type->struct_name);
                            if (clib_sym && clib_sym->clib_func_count > 0) {
                                for (int ci = 0; ci < clib_sym->clib_func_count; ci++) {
                                    if (strcmp(clib_sym->clib_func_names[ci], method_name) == 0) {
                                        TypeInfo* ret_type = clib_sym->clib_func_return_types[ci];
                                        TypeInfo* result2 = NULL;
                                        if (ret_type) {
                                            TypeKind rk = ret_type->kind;
                                            switch (rk) {
                                                case TYPE_I8: case TYPE_U8:
                                                case TYPE_I16: case TYPE_U16:
                                                case TYPE_I32: case TYPE_U32:
                                                case TYPE_I64: case TYPE_U64:
                                                    result2 = type_new(TYPE_INT); break;
                                                case TYPE_F32: case TYPE_F64:
                                                    result2 = type_new(TYPE_FLOAT); break;
                                                case TYPE_STR8: case TYPE_STR16:
                                                    result2 = type_new(TYPE_STRING); break;
                                                case TYPE_PTR:
                                                    result2 = type_new(TYPE_PTR);
                                                    result2->struct_name = strdup("Ptr"); break;
                                                case TYPE_PTR_GENERIC:
                                                    // 保留元素类型信息
                                                    if (ret_type->element_type) {
                                                        result2 = type_ptr_generic(type_copy(ret_type->element_type));
                                                    } else {
                                                        result2 = type_new(TYPE_PTR);
                                                        result2->struct_name = strdup("Ptr");
                                                    }
                                                    break;
                                                case TYPE_BOOL:
                                                    result2 = type_new(TYPE_BOOL); break;
                                                case TYPE_NULL:
                                                    result2 = type_new(TYPE_NULL); break;
                                                default:
                                                    result2 = type_copy(ret_type); break;
                                            }
                                        } else {
                                            result2 = type_new(TYPE_ANY);
                                        }
                                        ast->cached_type = type_copy(result2);
                                        type_free(obj_type);
                                        return result2;
                                    }
                                }
                            }
                            type_free(obj_type);
                            return type_new(TYPE_ANY);
                        }
                        // 处理泛型约束类型参数的方法调用（如 T: Printable，调用 T.format()）
                        if (obj_type->kind == TYPE_GENERIC_PARAM && obj_type->constraint_name) {
                            ObjFaceDef* constraint_face = face_def_find(obj_type->constraint_name);
                            if (constraint_face) {
                                for (int mi = 0; mi < constraint_face->method_count; mi++) {
                                    if (strcmp(constraint_face->methods[mi].name, method_name) == 0) {
                                        if (constraint_face->methods[mi].return_type) {
                                            ast->cached_type = type_copy(constraint_face->methods[mi].return_type);
                                        } else {
                                            ast->cached_type = type_new(TYPE_ANY);
                                        }
                                        type_free(obj_type);
                                        return type_copy(ast->cached_type);
                                    }
                                }
                            }
                            // 约束 face 可能在导入的模块中
                            for (int mi = 0; mi < s->imported_module_count; mi++) {
                                ImportedModuleInfo* m = &s->imported_modules[mi];
                                if (m && m->sym_table) {
                                    ModuleFaceSymbol* face_sym = module_symbol_table_find_face(m->sym_table, obj_type->constraint_name);
                                    if (face_sym) {
                                        for (int fi = 0; fi < face_sym->method_count; fi++) {
                                            if (strcmp(face_sym->methods[fi].name, method_name) == 0) {
                                                TypeInfo* ret_type = type_new(face_sym->methods[fi].return_type);
                                                if (face_sym->methods[fi].return_type == TYPE_STRUCT && face_sym->methods[fi].return_struct_name) {
                                                    ret_type->struct_name = strdup(face_sym->methods[fi].return_struct_name);
                                                }
                                                ast->cached_type = ret_type;
                                                type_free(obj_type);
                                                return type_copy(ast->cached_type);
                                            }
                                        }
                                    }
                                }
                            }
                            type_free(obj_type);
                            return type_new(TYPE_ANY);
                        }

                        // 处理 struct/cstruct/face 类型的方法调用
                        if (obj_type->kind == TYPE_STRUCT || obj_type->kind == TYPE_CSTRUCT || obj_type->kind == TYPE_FACE) {
                            TypeInfo* ret = infer_method_return_type(s, obj_type, method_name,
                                                                    ast->u.call.generic_type_args,
                                                                    ast->u.call.generic_type_count,
                                                                    &ast->u.call.args,
                                                                    ast->line, ast->column);
                            if (ret) {
                                ast->cached_type = type_copy(ret);
                                type_free(obj_type);
                                return ret;
                            }
                            type_free(obj_type);
                            return type_new(TYPE_ANY);
                        }
                        
                        const char* type_name = native_get_type_name(obj_type->kind);
                        
                        // 特殊处理 cstruct 数组类型
                        if (obj_type->kind == TYPE_CSTRUCT && obj_type->struct_name && 
                            strcmp(obj_type->struct_name, "__CSTRUCT_ARRAY__") == 0) {
                            // cstruct 数组类型使用 cstruct 的方法表
                            type_name = "cstruct";
                        }
                        
                        if (type_name) {
                            // ① 规格优先（2026-09-27）：规格里可以含**关系型标签**，实例形式下
                            //    "第 0 个实参"就是**接收者** —— `Array[ARG0_ELEM]` = 元素类型跟接收者
                            //    走（copy/clear/reverse/sort/filter）、裸 `ARG0_ELEM` = pop/remove、
                            //    Dict 的 `Array[ARG0_KEY]` / `Array[ARG0_VALUE]` = keys/values。
                            //    规格是**声明式**的唯一来源 ⇒ 优先于下面按 Kind 猜的老规则。
                            //    ⚠ `NTYPE_ARG_CB_RET`（map/reduce，2026-09-28 声明化）需要**推函数体**
                            //    ⇒ 走语义侧通用推断点 spec_resolve_with_cb_ret（下标 0 = 接收者 ✓）
                            {
                                const NativeTypeSpec* inst_spec =
                                    native_get_instance_method_return_spec(type_name, method_name);
                                if (inst_spec) {
                                    TypeInfo* spec_ret = NULL;
                                    if (spec_find_cb_ret(inst_spec)) {
                                        spec_ret = spec_resolve_with_cb_ret(s, inst_spec, obj_type,
                                            ast->u.call.args.items, ast->u.call.args.count, 1);
                                        if (spec_ret) {
                                            ast->cached_type = type_copy(spec_ret);
                                            type_free(obj_type);
                                            return spec_ret;
                                        }
                                    } else {
                                        spec_ret = native_type_spec_to_info_with_args(inst_spec, obj_type);
                                        if (spec_ret) {
                                            ast->cached_type = type_copy(spec_ret);
                                            type_free(obj_type);
                                            return spec_ret;
                                        }
                                    }
                                }
                            }

                            // 获取实例方法的返回类型（毯式「ARRAY ⇒ 照抄接收者」规则已删：
                            //   meta 表里返回 TYPE_ARRAY 的 Array 方法全部已声明规格，
                            //   规格路径在上面先命中 ✓）
                            int arity;
                            TypeKind return_type = native_get_instance_method_return_type(type_name, method_name, &arity);

                            // 如果返回类型是数组，从元信息获取元素类型（规格缺失时的兜底）
                            if (return_type == TYPE_ARRAY) {
                                TypeKind elem_type = native_get_instance_method_return_element_type(type_name, method_name);
                                if (elem_type != TYPE_UNKNOWN) {
                                    type_free(obj_type);
                                    TypeInfo* arr_type = type_new(TYPE_ARRAY);
                                    arr_type->element_type = type_new(elem_type);
                                    return arr_type;
                                }
                            }

                            //（map/reduce 的推断特判已删：⓪ 族声明化后走上面的实例规格路径 ✓）

                            // ★ 2026-11-08：Dict 方法的**键类型**提醒（2026-11-11 收编为共享实现）。
                            //   `has` 的元信息只有"1 个参数"、没有键类型 ⇒
                            //   `Dict[string,int].has(1)` 编译通过、运行期静默 false ✗；
                            //   get/set/remove/setdefault 同理（键都在第 1 个实参）。
                            //   ⚠ 语句位置的调用走 visit_module 的变量方法分支，那边也调同一个
                            //     函数（此前只有这里 ⇒ `d.set(1, 2)` 作为语句时完全不查）。
                            semantic_check_dict_method_key(s, obj_type, method_name,
                                                           &ast->u.call.args,
                                                           ast->line, ast->column);

                            // Dict.get 返回类型：2 参 ⇒ 默认值类型、1 参 ⇒ 值类型 V
                            //（与 obj_sym 路径共享 infer_dict_get_return ✓）
                            // ⚠ 方法名判断**已收敛进 infer_dict_get_return 内部**（唯一判定点 ✓）
                            //   —— 别的 Dict 方法（len ⇒ int / has ⇒ bool）在元信息表里本就有
                            //   正确类型，必须让它们跳过本块 ✓（2026-09-28 修 LenoWeb）
                            {
                                TypeInfo* get_ret = infer_dict_get_return(s, obj_type, method_name,
                                    ast->u.call.args.items, ast->u.call.args.count);
                                if (get_ret) {
                                    type_free(obj_type);
                                    ast->cached_type = type_copy(get_ret);
                                    return get_ret;
                                }
                            }

                            type_free(obj_type);
                            return type_new(return_type);
                        }
                        type_free(obj_type);
                    }
                }
            }
            // 处理函数类型字段调用：self["op"](a, b)（callee 是 AST_INDEX，且推断类型为 TYPE_FUNCTION）
            if (ast->u.call.callee && ast->u.call.callee->kind == AST_INDEX) {
                TypeInfo* callee_type = infer_expr_type(s, ast->u.call.callee);
                TypeInfo* fn_type = callee_type;
                if (fn_type && fn_type->kind != TYPE_FUNCTION &&
                    fn_type->value_type && fn_type->value_type->kind == TYPE_FUNCTION) {
                    fn_type = fn_type->value_type;   // 可空函数字段 ⇒ 签名在 value_type 里
                }
                if (fn_type && fn_type->kind == TYPE_FUNCTION && fn_type->return_type) {
                    // ★ 2026-12-02（压测）：**函数类型字段**的调用此前只推返回类型、
                    //   实参一个都不比 ⇒ `s.cb("hello")` 编过、运行期把 string 塞进
                    //   `func(int):int` 的回调（静默错值）；`s.cb()` 也照收。
                    Ast* idx = ast->u.call.callee;
                    const char* fname = (idx->u.index.index && idx->u.index.index->kind == AST_STRING &&
                                         idx->u.index.index->u.string.value)
                                            ? idx->u.index.index->u.string.value : "?";
                    char fn_label[256];
                    snprintf(fn_label, sizeof(fn_label), "函数类型字段 '%s'", fname);
                    semantic_check_callable_value_args(s, fn_type, fn_label,
                                                       &ast->u.call.args, ast->line, ast->column);
                    TypeInfo* ret = type_copy(fn_type->return_type);
                    ast->cached_type = type_copy(ret);
                    if (callee_type) type_free(callee_type);
                    return ret;
                }
                if (callee_type) type_free(callee_type);
            }
            // ★ M2（2026-10-11，见 LenoDocsSrc/site/语言摩擦与隐式契约清单.html）：**函数类型字段**的调用
            //   按**声明签名**推返回类型 ✓ —— 信息是现成的：字段声明写着 `func():string outdirOf`
            //   ✓，此前却退化成 `any` ✗ ⇒ 调用点必须手写 `var d = f()  return d as string` 收窄 ✗，
            //   而且报错只说"实际 any"、看不出"明明声明了返回类型" ✗（拆分 LenoMusic 时真撞 ✓）。
            //   手法与上面 AST_INDEX 那条（`self["op"](…)` ✓）完全一致 ✓；
            //   另外两种形态一直是对的 ✓：具名函数（func_table ✓）与**变量**装函数
            //   （semantic_type.c:1608 那条 ✓）⇒ 本次只补"字段"这一种 ✗。
            //   ⚠ 顺序：必须放在下面"实例方法（obj.method()）"分支**之前** —— 函数类型字段不是
            //     方法 ✓，让方法那条先跑去查 `S::名字` 只会白查一轮再落回 any ✗。
            if (ast->u.call.callee && ast->u.call.callee->kind == AST_FIELD_ACCESS) {
                // ★ 2026-12-04（压测）：先排除**真正的 struct 方法调用**（`v.get()`）。
                //   方法引用在静态推断里会被当成 `TYPE_FUNCTION`（签名里的返回类型是 `T`），
                //   而本块直接把签名返回类型交出去、**不做接收者泛型代入** ⇒ 跨模块
                //   `var v = m.mkW(2); v.get()` 的类型停在 `T`（`string s = v.get()`
                //   静默通过、运行期装着 int；显式 `m.W[int] v` 反而正常）。方法交给
                //   下面的实例方法分支（它会按接收者实参代入）。
                int is_struct_method = 0;
                {
                    TypeInfo* robj = infer_expr_type(s, ast->u.call.callee->u.field_access.obj);
                    if (robj && (robj->kind == TYPE_STRUCT || robj->kind == TYPE_CSTRUCT ||
                                 robj->kind == TYPE_FACE) && robj->struct_name) {
                        const char* fname = ast->u.call.callee->u.field_access.field_name;
                        const char* rdot = strrchr(robj->struct_name, '.');
                        const char* rbare = (rdot && rdot[1]) ? rdot + 1 : robj->struct_name;
                        if (semantic_struct_has_method(s, robj->struct_name, fname) ||
                            (rbare != robj->struct_name &&
                             semantic_struct_has_method(s, rbare, fname))) {
                            is_struct_method = 1;
                        }
                    }
                    if (robj) type_free(robj);
                }
                if (is_struct_method) goto not_a_function_field;
                TypeInfo* callee_type = infer_expr_type(s, ast->u.call.callee);
                TypeInfo* fn_type = callee_type;
                if (fn_type && fn_type->kind != TYPE_FUNCTION &&
                    fn_type->value_type && fn_type->value_type->kind == TYPE_FUNCTION) {
                    fn_type = fn_type->value_type;   // 可空函数类型 ⇒ 签名在 value_type 里 ✓
                }
                if (fn_type && fn_type->kind == TYPE_FUNCTION && fn_type->return_type) {
                    // ★ 2026-12-02（压测）：字段里的函数值被调用 ⇒ 实参也要按签名校验
                    char fn_label[256];
                    snprintf(fn_label, sizeof(fn_label), "函数类型字段 '%s'",
                             ast->u.call.callee->u.field_access.field_name
                                 ? ast->u.call.callee->u.field_access.field_name : "?");
                    semantic_check_callable_value_args(s, fn_type, fn_label,
                                                       &ast->u.call.args, ast->line, ast->column);
                    TypeInfo* ret = type_copy(fn_type->return_type);
                    ast->cached_type = type_copy(ret);
                    if (callee_type) type_free(callee_type);
                    return ret;
                }
                if (callee_type) type_free(callee_type);
            }
            not_a_function_field: ;
            // 处理实例方法调用：obj.method()（callee 是 AST_FIELD_ACCESS）
            if (ast->u.call.callee && ast->u.call.callee->kind == AST_FIELD_ACCESS) {
                Ast* field_access = ast->u.call.callee;
                const char* method_name = field_access->u.field_access.field_name;
                TypeInfo* obj_type = infer_expr_type(s, field_access->u.field_access.obj);
                if (obj_type) {
                    // 处理 struct/cstruct/face 类型的方法调用
                    if (obj_type->kind == TYPE_STRUCT || obj_type->kind == TYPE_CSTRUCT || obj_type->kind == TYPE_FACE) {
                        // ★ pri：私有方法检查（表达式侧 `obj.method()` 的唯一必经点 ✓）
                        //   与字段侧同理：放在这里表已懒加载 ✓（visit_module 里查得太早会拿到 NULL ✗）
                        pri_check_method_access(s, ast, obj_type, method_name);
                        // ★ 2026-12-04（压测）：接收者类型可能带**模块前缀**（`m.W`）——
                        //   函数表 / 模块符号表都按**裸名**登记（占位符 `W::get`、`find_struct("W")`）
                        //   ⇒ 不剥前缀就查不到方法，返回类型退化成声明的 `T`，
                        //   `var v = m.mkW(2); v.get()` 于是停在 T（显式 `m.W[int] v` 反而正常）。
                        char recv_bare_buf[256];
                        const char* recv_name = obj_type->struct_name;
                        if (recv_name) {
                            const char* last_dot = strrchr(recv_name, '.');
                            if (last_dot && last_dot[1]) {
                                snprintf(recv_bare_buf, sizeof(recv_bare_buf), "%s", last_dot + 1);
                                recv_name = recv_bare_buf;
                            }
                        }
                        // 从函数表查找方法定义（520 = 255 + "::" + 255，防 -Wformat-truncation）
                        char method_key[520];
                        if (recv_name) {
                            snprintf(method_key, sizeof(method_key), "%s::%s", recv_name, method_name);
                        } else {
                            strncpy(method_key, method_name, sizeof(method_key) - 1);
                            method_key[sizeof(method_key) - 1] = '\0';
                        }
                        Ast* func_def = func_table_find(&s->func_table, method_key);
                        if (func_def && func_def->kind == AST_FUNC_DEF) {
                            TypeInfo* ret = NULL;
                            if (func_def->u.func.return_type && func_def->u.func.return_type->kind != TYPE_INFER) {
                                ret = type_copy(func_def->u.func.return_type);
                            } else if (func_def->u.func.body) {
                                ret = infer_return_type_from_body(s, func_def->u.func.body);
                            }
                            if (!ret) ret = type_new(TYPE_ANY);
                            // 泛型参数替换
                            if (obj_type->generic_count > 0 && obj_type->generic_args && recv_name) {
                                for (int mi = 0; mi < s->imported_module_count; mi++) {
                                    ImportedModuleInfo* info = &s->imported_modules[mi];
                                    if (info->sym_table) {
                                        ModuleStructSymbol* ssym = module_symbol_table_find_struct(info->sym_table, recv_name);
                                        if (ssym && ssym->type_param_count > 0 && ssym->type_param_names) {
                                            TypeInfo* substituted = ret;
                                            for (int gi = 0; gi < ssym->type_param_count && gi < obj_type->generic_count; gi++) {
                                                TypeInfo* new_ret = type_substitute(substituted, ssym->type_param_names[gi], obj_type->generic_args[gi]);
                                                type_free(substituted);
                                                substituted = new_ret;
                                            }
                                            ret = substituted;
                                            break;
                                        }
                                    }
                                }
                            }
                            ast->cached_type = type_copy(ret);
                            type_free(obj_type);
                            return ret;
                        }
                        // 检查是否是原生方法
                        int arity;
                        const char* type_name = (obj_type->kind == TYPE_CSTRUCT) ? "cstruct" : "struct";
                        TypeKind native_ret = native_get_instance_method_return_type(type_name, method_name, &arity);
                        if (native_ret != TYPE_ANY) {
                            type_free(obj_type);
                            return type_new(native_ret);
                        }
                        // 检查是否是从模块导入的 struct 的方法
                        if (recv_name) {
                            for (int i = 0; i < s->imported_module_count; i++) {
                                ImportedModuleInfo* info = &s->imported_modules[i];
                                if (info->sym_table) {
                                    ModuleStructMethod* method = module_symbol_table_find_struct_method(
                                        info->sym_table, recv_name, method_name);
                                    if (method) {
                                        TypeInfo* result = NULL;
                                        // 如果返回类型是泛型参数，用 type_substitute 替换
                                        if (method->return_type == TYPE_GENERIC_PARAM && method->return_type_param_name &&
                                            obj_type->generic_count > 0 && obj_type->generic_args) {
                                            ModuleStructSymbol* ssym = module_symbol_table_find_struct(info->sym_table, recv_name);
                                            if (ssym && ssym->type_param_names) {
                                                for (int gi = 0; gi < ssym->type_param_count && gi < obj_type->generic_count; gi++) {
                                                    if (strcmp(ssym->type_param_names[gi], method->return_type_param_name) == 0) {
                                                        result = type_copy(obj_type->generic_args[gi]);
                                                        break;
                                                    }
                                                }
                                            }
                                        }
                                        if (!result) {
                                            if (method->return_type_info) {
                                                result = type_copy(method->return_type_info);
                                            } else {
                                                result = type_new(method->return_type);
                                            }
                                            if (method->return_type == TYPE_STRUCT && method->return_struct_name) {
                                                result->struct_name = strdup(method->return_struct_name);
                                            }
                                        }
                                        // ★ 2026-12-04（压测）：上面那条"返回类型就是裸泛型形参"
                                        //   的快路径只认 `return_type == TYPE_GENERIC_PARAM`；当符号表里
                                        //   留下历史形态 `TYPE_STRUCT("T")`（或返回类型是 `W[T]` 这种
                                        //   带泛型实参的 struct）时会落到 return_type_info 分支，**没有
                                        //   代入接收者实参** ⇒ `var v = m.mkW(2); v.get()` 静态类型停在
                                        //   `T`（`string s = v.get()` 静默通过、运行期装着 int）。统一补代。
                                        if (result && obj_type->generic_count > 0 &&
                                            obj_type->generic_args && recv_name) {
                                            ModuleStructSymbol* ssym = module_symbol_table_find_struct(
                                                info->sym_table, recv_name);
                                            if (ssym && ssym->type_param_count > 0 && ssym->type_param_names) {
                                                TypeInfo* sub = result;
                                                for (int gi = 0; gi < ssym->type_param_count &&
                                                                 gi < obj_type->generic_count; gi++) {
                                                    if (!ssym->type_param_names[gi] || !obj_type->generic_args[gi]) continue;
                                                    TypeInfo* nr = type_substitute(sub, ssym->type_param_names[gi],
                                                                                   obj_type->generic_args[gi]);
                                                    type_free(sub);
                                                    sub = nr;
                                                }
                                                result = sub;
                                            }
                                        }
                                        type_free(obj_type);
                                        return result;
                                    }
                                }
                            }
                        }
                    }
                    // 处理 clib 类型的方法调用
                    else if (obj_type->kind == TYPE_CLIB && obj_type->struct_name) {
                        Symbol* clib_sym = scope_resolve(s->current, obj_type->struct_name);
                        if (clib_sym && clib_sym->clib_func_count > 0) {
                            for (int ci = 0; ci < clib_sym->clib_func_count; ci++) {
                                if (strcmp(clib_sym->clib_func_names[ci], method_name) == 0) {
                                    TypeInfo* ret_type = clib_sym->clib_func_return_types[ci];
                                    TypeInfo* result2 = NULL;
                                    if (ret_type) {
                                        TypeKind rk = ret_type->kind;
                                        switch (rk) {
                                            case TYPE_I8: case TYPE_U8:
                                            case TYPE_I16: case TYPE_U16:
                                            case TYPE_I32: case TYPE_U32:
                                            case TYPE_I64: case TYPE_U64:
                                                result2 = type_new(TYPE_INT); break;
                                            case TYPE_F32: case TYPE_F64:
                                                result2 = type_new(TYPE_FLOAT); break;
                                            case TYPE_STR8: case TYPE_STR16:
                                                result2 = type_new(TYPE_STRING); break;
                                            case TYPE_PTR:
                                                result2 = type_new(TYPE_PTR);
                                                result2->struct_name = strdup("Ptr"); break;
                                            case TYPE_PTR_GENERIC:
                                                // 保留元素类型信息
                                                if (ret_type->element_type) {
                                                    result2 = type_ptr_generic(type_copy(ret_type->element_type));
                                                } else {
                                                    result2 = type_new(TYPE_PTR);
                                                    result2->struct_name = strdup("Ptr");
                                                }
                                                break;
                                            case TYPE_BOOL:
                                                result2 = type_new(TYPE_BOOL); break;
                                            case TYPE_NULL:
                                                result2 = type_new(TYPE_NULL); break;
                                            default:
                                                result2 = type_copy(ret_type); break;
                                        }
                                    } else {
                                        result2 = type_new(TYPE_ANY);
                                    }
                                    type_free(obj_type);
                                    return result2;
                                }
                            }
                        }
                    }
                    type_free(obj_type);
                }
            }
            return type_new(TYPE_ANY);
        }
        
        case AST_MODULE_CALL: {
            // 注解 @optkeys（2026-10-31）：**跨模块**选项键检查
            //   为什么在这里：`var x = SDL3.createHBox({...})` 的右值是**表达式**，
            //   走 infer_expr_type 而不走 visit 的 AST_MODULE_CALL 分支（实测 visit 那条收不到）
            //   只查字面量 Dict、只警告不中断 ✓
            // 注解 @optkeys 的检查**不在这里** —— 实测控件的构造调用走的是
            //   `visit_expr.inc` 的参数个数检查处（那里 `func_def` 已解析到被调函数，跨模块也拿得到）
            // ★ 2026-11-22（压测）：`strings.format(...)` 的转换符对账挂**这里**，不能挂 visit 侧 ——
            //   与上面 @optkeys 那条注释同源：嵌套在别的表达式里的模块调用（如
            //   `print("[" + strings.format("%d") + "]")`）**只走 infer、不走 visit** ✗
            //   （实测：挂 visit 侧时赋值形态有警告、嵌套形态一条没有）。
            if (ast->u.module_call.module_name &&
                strcmp(ast->u.module_call.module_name, "strings") == 0 &&
                ast->u.module_call.method_name &&
                strcmp(ast->u.module_call.method_name, "format") == 0) {
                semantic_check_format_literal(s, &ast->u.module_call.args,
                                              ast->line, ast->column);
            }
            const char* actual_module = native_resolve_module_alias(ast->u.module_call.module_name);

            // 检查是否是原生模块
            //   ★ 2026-11-28：被变量遮蔽的名字不算模块（判据见 semantic_native_module_shadowed）
            int is_native_module = native_is_module(actual_module) &&
                                   !semantic_native_module_shadowed(s, ast->u.module_call.module_name);

            if (is_native_module) {
                const char* method_name = ast->u.module_call.method_name;

                // ⓪ 族（map/reduce/threads.start 的回调返回类型）已**声明化**（2026-09-28）：
                //   注册规格带 NTYPE_ARG_CB_RET 节点 ⇒ 下面的规格解析路径经
                //   spec_resolve_with_cb_ret（语义侧唯一通用推断点）解析，特判 if 链已删 ✓

                // ① 优先用**完整返回类型规格**：它才能表达 `Array[DirEntry]` / `Dict[string,string]`
                //    这类参数化、带名字的类型（Kind 槽表达不了，见 leno_types.h 的 NativeTypeSpec）。
                //    ⚠ 规格里可能有**关系型标签**（`NTYPE_ARG0_ELEM` / `NTYPE_ARG_CB_RET`）——
                //    例如 `arrays.copy(xs)` 的真实类型是 `Array[T]`（T = xs 的元素类型）、
                //    `arrays.map(xs, fn)` 是 `Array[回调返回]` ⇒ 这类规格必须拿实参来解析。
                //    只为"带实参引用"的规格去推实参：另外 230+ 个方法的规格与实参无关，
                //    不该为它们白推一遍。返回的 TypeInfo 归调用方释放 ✓
                const NativeTypeSpec* ret_spec =
                    native_get_module_method_return_spec(actual_module, method_name);
                if (ret_spec) {
                    TypeInfo* arg0_type = NULL;
                    if (native_type_spec_has_arg_ref(ret_spec) && ast->u.module_call.args.count > 0) {
                        arg0_type = infer_expr_type(s, ast->u.module_call.args.items[0]);
                    }
                    TypeInfo* spec_type = NULL;
                    if (spec_find_cb_ret(ret_spec)) {
                        // ⓪ 族：回调返回类型需要**推函数体** ⇒ 语义侧通用推断点 ✓
                        spec_type = spec_resolve_with_cb_ret(s, ret_spec, arg0_type,
                            ast->u.module_call.args.items, ast->u.module_call.args.count, 0);
                        if (spec_type) {
                            ast->cached_type = type_copy(spec_type);
                        }
                    } else {
                        spec_type = native_type_spec_to_info_with_args(ret_spec, arg0_type);
                    }
                    if (arg0_type) type_free(arg0_type);
                    if (spec_type) return spec_type;
                }

                TypeKind return_type = native_get_module_method_return_type(
                    actual_module,
                    method_name);
                
                // 如果返回类型是数组，从元信息获取元素类型
                if (return_type == TYPE_ARRAY) {
                    TypeKind elem_type = native_get_module_method_return_element_type(actual_module, method_name);
                    if (elem_type != TYPE_UNKNOWN) {
                        TypeInfo* arr_type = type_new(TYPE_ARRAY);
                        arr_type->element_type = type_new(elem_type);
                        return arr_type;
                    }
                }
                
                return type_new(return_type);
            }

            // 检查是否是导入的用户模块
            ImportedModuleInfo* module_info = find_imported_module(s, ast->u.module_call.module_name);
            if (module_info && module_info->file_path && module_info->sym_table) {
                // 模块加载失败时，错误已注册，返回 NULL 避免下游误报 any 错误
                if (module_info->load_failed) return NULL;
                const char* method_name = ast->u.module_call.method_name;

                ModuleFuncSymbol* func = module_symbol_table_find_func(module_info->sym_table, method_name);
                if (func) {
                    TypeInfo* type;
                    if (func->return_type_info) {
                        // 有完整类型信息（如 Dict[string,int]），直接使用
                        type = type_copy(func->return_type_info);
                    } else {
                        type = type_new(func->return_type);
                    }
                    if (func->return_struct_name) {
                        // 检查返回类型是否是模块中定义的 face
                        ModuleFaceSymbol* face_sym = module_symbol_table_find_face(module_info->sym_table, func->return_struct_name);
                        if (face_sym) {
                            type->kind = TYPE_FACE;
                            type->struct_name = strdup(face_sym->name);
                        } else if (func->return_type == TYPE_STRUCT) {
                            type->struct_name = strdup(func->return_struct_name);
                        }
                    }
                    return type;
                }

                // 检查是否是 struct 初始化（如 new module.Point()）
                ModuleStructSymbol* struct_sym = module_symbol_table_find_struct(module_info->sym_table, method_name);
                if (struct_sym) {
                    TypeInfo* type = type_new(TYPE_STRUCT);
                    type->struct_name = strdup(struct_sym->name);
                    return type;
                }

                // 如果没有找到，返回 TYPE_ANY
                return type_new(TYPE_ANY);
            }

            // 不是模块调用，可能是实例方法调用（如 arr1.copy()）
            // 查找变量
            Symbol* obj_sym = scope_resolve(s->current, ast->u.module_call.module_name);
            if (obj_sym && obj_sym->type) {
                // clib 类型实例方法调用（如 ttf.TTF_OpenFont(...)）
                // native_get_type_name 不支持 TYPE_CLIB，需专用路径处理
                if (obj_sym->type->kind == TYPE_CLIB && obj_sym->type->struct_name) {
                    Symbol* clib_sym = scope_resolve(s->current, obj_sym->type->struct_name);
                    if (clib_sym && clib_sym->clib_func_count > 0) {
                        const char* method_name = ast->u.module_call.method_name;
                        for (int ci = 0; ci < clib_sym->clib_func_count; ci++) {
                            if (strcmp(clib_sym->clib_func_names[ci], method_name) == 0) {
                                TypeInfo* ret_type = clib_sym->clib_func_return_types[ci];
                                TypeInfo* result2 = NULL;
                                if (ret_type) {
                                    TypeKind rk = ret_type->kind;
                                    switch (rk) {
                                        case TYPE_I8: case TYPE_U8:
                                        case TYPE_I16: case TYPE_U16:
                                        case TYPE_I32: case TYPE_U32:
                                        case TYPE_I64: case TYPE_U64:
                                            result2 = type_new(TYPE_INT); break;
                                        case TYPE_F32: case TYPE_F64:
                                            result2 = type_new(TYPE_FLOAT); break;
                                        case TYPE_STR8: case TYPE_STR16:
                                            result2 = type_new(TYPE_STRING); break;
                                        case TYPE_PTR:
                                            result2 = type_new(TYPE_PTR);
                                            result2->struct_name = strdup("Ptr"); break;
                                        case TYPE_PTR_GENERIC:
                                            // 保留元素类型信息
                                            if (ret_type->element_type) {
                                                result2 = type_ptr_generic(type_copy(ret_type->element_type));
                                            } else {
                                                result2 = type_new(TYPE_PTR);
                                                result2->struct_name = strdup("Ptr");
                                            }
                                            break;
                                        case TYPE_BOOL:
                                            result2 = type_new(TYPE_BOOL); break;
                                        case TYPE_NULL:
                                            result2 = type_new(TYPE_NULL); break;
                                        case TYPE_C_INT: case TYPE_C_UINT:
                                        case TYPE_C_LONG: case TYPE_C_ULONG:
                                        case TYPE_C_LONGLONG: case TYPE_C_ULONGLONG:
                                        case TYPE_C_SIZE: case TYPE_C_SSIZE:
                                            result2 = type_new(TYPE_INT); break;
                                        default:
                                            result2 = type_copy(ret_type); break;
                                    }
                                } else {
                                    result2 = type_new(TYPE_ANY);
                                }
                                ast->cached_type = type_copy(result2);
                                return result2;
                            }
                        }
                    }
                    return type_new(TYPE_ANY);
                }

                const char* type_name = native_get_type_name(obj_sym->type->kind);
                if (type_name) {
                    const char* method_name = ast->u.module_call.method_name;

                    // ① 规格优先（与 AST_CALL 实例路径**同一实现**）：关系型标签 + CB_RET
                    //    都由规格声明；接收者 = obj_sym->type（下标 0）。毯式「ARRAY/STRUCT
                    //    ⇒ 照抄接收者」老规则已删——meta 表里返回 TYPE_ARRAY 的 Array 方法
                    //    （copy/clear/reverse/sort/map/filter）全部已声明规格 ✓
                    {
                        const NativeTypeSpec* inst_spec =
                            native_get_instance_method_return_spec(type_name, method_name);
                        if (inst_spec) {
                            TypeInfo* spec_ret = NULL;
                            if (spec_find_cb_ret(inst_spec)) {
                                spec_ret = spec_resolve_with_cb_ret(s, inst_spec, obj_sym->type,
                                    ast->u.module_call.args.items, ast->u.module_call.args.count, 1);
                            } else {
                                spec_ret = native_type_spec_to_info_with_args(inst_spec, obj_sym->type);
                            }
                            if (spec_ret) {
                                ast->cached_type = type_copy(spec_ret);
                                return spec_ret;
                            }
                            // 推不出 ⇒ 落到下面的 Kind 槽兜底（宁漏勿误报）
                        }
                    }

                    int arity;
                    TypeKind return_type = native_get_instance_method_return_type(type_name, method_name, &arity);

                    // Dict.get 返回类型：2 参 ⇒ 默认值类型、1 参 ⇒ 值类型 V
                    //（与 AST_CALL 路径共享 infer_dict_get_return；此前这里只有 2 参拷贝、
                    //  缺 1 参形态 ⇒ `string s = d.get("k")` 在此路径推不出 ✗ 已统一 ✓）
                    // 方法名判断已收敛进 infer_dict_get_return 内部（唯一判定点 ✓，2026-09-28）
                    {
                        TypeInfo* get_ret = infer_dict_get_return(s, obj_sym->type, method_name,
                            ast->u.module_call.args.items, ast->u.module_call.args.count);
                        if (get_ret) {
                            ast->cached_type = type_copy(get_ret);
                            return get_ret;
                        }
                    }

                    return type_new(return_type);
                }
            }

            return type_new(TYPE_ANY);
        }
        case AST_MODULE_ACCESS: {
            // 模块成员访问：尝试查找导入的模块
            ImportedModuleInfo* module_info = find_imported_module(s, ast->u.module_access.module_name);
            if (module_info) {
                // 模块加载失败时，错误已注册，返回 NULL 避免下游误报 any 错误
                if (module_info->load_failed) return NULL;
                // 检查是否是 enum 成员访问（如 math_enum.Color.RED）
                // module_name 是模块别名，member_name 是 enum 名或函数名
                if (module_info->sym_table) {
                    // 检查是否是 enum 名
                    ModuleEnumSymbol* enum_sym = module_symbol_table_find_enum(module_info->sym_table, ast->u.module_access.member_name);
                    if (enum_sym) {
                        // ★ 2026-11-28（压测续）：非导出 enum 不能跨模块引用（`m.Secret` / `m.Secret.A`）。
                        //   与 struct/alias 同口径，判据用符号表 is_exported（.lenosymc v49）。
                        if (!enum_sym->is_exported) {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                             "'%s.%s' 存在，但没有 **export** —— Leno 模块默认文件私有，"
                                             "跨模块不能引用；请在模块里写成 `export enum %s`",
                                             ast->u.module_access.module_name,
                                             ast->u.module_access.member_name,
                                             ast->u.module_access.member_name);
                            return NULL;
                        }
                        // 这是 enum 名，返回 enum 类型
                        // 实际的成员访问会通过 AST_INDEX 处理
                        TypeInfo* enum_type = type_new(TYPE_ENUM);
                        enum_type->struct_name = strdup(enum_sym->name);
                        ast->cached_type = enum_type;
                        return type_copy(ast->cached_type);
                    }

                    // 检查是否是变量名
                    ModuleVarSymbol* var_sym = module_symbol_table_find_var(module_info->sym_table, ast->u.module_access.member_name);
                    if (var_sym) {
                        // ★ 优先使用完整类型信息（支持 Array[int] 等泛型变量）
                        if (var_sym->type_info) {
                            ast->cached_type = type_copy(var_sym->type_info);
                            return type_copy(ast->cached_type);
                        }
                        // 向后兼容：从扁平字段重建类型
                        TypeInfo* var_type = type_new(var_sym->type);
                        if (var_sym->type == TYPE_STRUCT && var_sym->struct_name) {
                            var_type->struct_name = strdup(var_sym->struct_name);
                        } else if (var_sym->type == TYPE_CSTRUCT && var_sym->struct_name) {
                            var_type->struct_name = strdup(var_sym->struct_name);
                        }
                        ast->cached_type = var_type;
                        return type_copy(ast->cached_type);
                    }

                    // 检查是否是 struct 名（如 cs.Point）
                    ModuleStructSymbol* struct_sym = module_symbol_table_find_struct(module_info->sym_table, ast->u.module_access.member_name);
                    if (struct_sym) {
                        TypeInfo* st_type = type_new(struct_sym->is_cstruct ? TYPE_CSTRUCT : TYPE_STRUCT);
                        st_type->struct_name = strdup(ast->u.module_access.member_name);
                        ast->cached_type = st_type;
                        return type_copy(ast->cached_type);
                    }

                    // 检查是否是 face 名（如 cs.Shape）
                    ModuleFaceSymbol* face_sym = module_symbol_table_find_face(module_info->sym_table, ast->u.module_access.member_name);
                    if (face_sym) {
                        TypeInfo* face_type = type_new(TYPE_FACE);
                        face_type->struct_name = strdup(ast->u.module_access.member_name);
                        ast->cached_type = face_type;
                        return type_copy(ast->cached_type);
                    }
                }
                // 用户模块的其他成员，无法静态推导类型，返回 ANY
                return type_new(TYPE_ANY);
            }
            // 原生模块的成员访问
            const char* actual_module = native_resolve_module_alias(ast->u.module_access.module_name);
            if (native_is_module(actual_module)) {
                // 原生模块成员（如 maths.PI），返回 ANY（无法静态确定）
                return type_new(TYPE_ANY);
            }
            // 检查是否是当前文件中定义的 enum 访问（如 Color.green）
            Symbol* enum_type_sym = scope_resolve(s->current, ast->u.module_access.module_name);
            if (enum_type_sym && enum_type_sym->kind == SYM_ENUM) {
                // 这是当前文件中定义的 enum 类型，enum 成员值是 int 类型
                // 检查 member_name 是否是该 enum 的有效成员
                TypeInfo* enum_type = type_new(TYPE_ENUM);
                enum_type->struct_name = strdup(ast->u.module_access.module_name);
                ast->cached_type = enum_type;
                return type_copy(ast->cached_type);
            }
            // 可能是变量属性访问
            Symbol* var_sym = scope_resolve(s->current, ast->u.module_access.module_name);
            if (var_sym && var_sym->type) {
                // 检查 any 类型：需要类型守卫收窄后才能访问字段
                if (var_sym->type->kind == TYPE_ANY) {
                    // 尝试查找类型守卫（如 if v is Dict { v.field }）
                    const char* var_name = ast->u.module_access.module_name;
                    const char* member_name = ast->u.module_access.member_name;
                    char guard_name[256];
                    snprintf(guard_name, sizeof(guard_name), "%s.%s", var_name, member_name);
                    Symbol* guard_sym = scope_resolve(s->current, guard_name);
                    if (guard_sym && guard_sym->type) {
                        ast->cached_type = type_copy(guard_sym->type);
                        return type_copy(ast->cached_type);
                    }
                    // 无类型守卫，报错（但如果已有模块加载失败，抑制级联 any 错误）
                    if (!s->has_module_load_failure) {
                        // ★ 2026-09-18（P1）：原提示只说"用 if x is Type 收窄"，但**收窄到裸容器**
                        //   （如 Dict）取元素仍是 any ⇒ 照提示改完还是失败（实测 5~6 轮编译失败）。
                        //   补两句关键：① 容器要**带泛型参数**；② 语言既有 `x as T` **安全转换**
                        //   （不匹配返回 null、静态类型即目标类型）—— 这才是最省事的那条路 ✓。
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                            "不能在 any 类型 '%s' 上直接访问字段 '%s'\n"
                            "  提示: 用 if %s is Type { %s.%s } 收窄，"
                            "或用 x as T 安全转换（如 raw as Dict[string, any]，不匹配给 null）\n"
                            "  注意: 收窄到**裸**容器（如 Dict）取出的元素仍是 any；"
                            "要按类型取元素请收窄到带泛型参数的容器（如 Dict[string, any]、Array[string]），"
                            "见 LenoDocsSrc/site/类型收窄与绑定语法改进.html",
                            var_name, member_name, var_name, var_name, member_name);
                    }
                    ast->cached_type = type_new(TYPE_ANY);
                    return type_copy(ast->cached_type);
                }
                if (var_sym->type->kind == TYPE_DICT && var_sym->type->value_type) {
                    return type_copy(var_sym->type->value_type);
                }
            }
            return type_new(TYPE_ANY);
        }
        case AST_INDEX: {
            // ★ 2026-11-11（压测缺口）：cstruct **数组字段**的下标 —— `buf.data[i]`、
            //   `m[0].cols[i]`。字段的静态类型只是元素类型（u8 → int），"它是数组"
            //   只写在 cstruct 定义里 ⇒ 这里否则推断成 any（实测 `int v = buf.data[i]`
            //   报「期望 int，实际 any」）。元素类型走 sem_cstruct_array_field 同一份实现。
            //   ⚠ 元素是**嵌套 cstruct** 时交给下面原有逻辑（要带 struct_name，不能只给 kind）。
            {
                TypeKind elem_kind = TYPE_UNKNOWN;
                if (sem_cstruct_array_field(s, ast->u.index.obj, &elem_kind, NULL, NULL) > 0 &&
                    elem_kind != TYPE_UNKNOWN && elem_kind != TYPE_CSTRUCT &&
                    elem_kind != TYPE_FACE && elem_kind != TYPE_STRUCT) {
                    if (ast->cached_type) { type_free(ast->cached_type); ast->cached_type = NULL; }
                    ast->cached_type = type_new(elem_kind);
                    return type_copy(ast->cached_type);
                }
            }

            // ★★ 字面量键 + struct 接收者 ⇒ 编译期就能查字段表（2026-09-30 补 ✓✓）
            //   为什么必须放这里：方法体里的**裸字段名**成员访问（`b.no_such_field` ✓
            //   —— file_manager:346 `btnBack._loaded` 的形态 ✓）实测**走的就是这条索引路**
            //   ⇒ 上面 AST_FIELD_ACCESS 那段永远看不到它 ✗ ⇒ 编译期一句不报 ✗
            //     ⇒ 一路漏到**运行期**才炸 ✗（"struct 不存在字段 '_loaded'" + 调用栈 ✗）
            //   判定保守（宁少报、不误报 ✓）：
            //     · 键是**字符串字面量** ✓（动态键一律不管 ✓）
            //     · 接收者静态类型是 TYPE_STRUCT ✓
            //     · 能在作用域里**确知字段表** ✓
            //     · 名字既不是字段、也不是同名方法 ⇒ 才报 ✓
            if (ast->u.index.obj && ast->u.index.index &&
                ast->u.index.index->kind == AST_STRING) {
                const char* key = ast->u.index.index->u.string.value;
                if (key) {
                    TypeInfo* recv = infer_expr_type(s, ast->u.index.obj);
                    if (recv && recv->kind == TYPE_STRUCT && recv->struct_name) {
                        Symbol* def_sym = scope_resolve(s->current, recv->struct_name);
                        if (def_sym && def_sym->struct_field_count > 0) {
                            int known = 0;
                            for (int fi = 0; fi < def_sym->struct_field_count; fi++) {
                                if (def_sym->struct_field_names[fi] &&
                                    strcmp(def_sym->struct_field_names[fi], key) == 0) {
                                    known = 1;
                                    break;
                                }
                            }
                            // 同名方法也算存在（方法调用另有语法 ✓；这里只兜"名字写错" ✓）
                            //   走**统一判据**（含跨模块占位符）—— 2026-10-28：此前只查本编译单元的
                            //   AST_STRUCT_DEF ⇒ 跨模块 struct 取方法值时误报"没有字段"✗
                            if (!known) known = semantic_struct_has_method(s, recv->struct_name, key);
                            if (!known) {
                                // 同样先去重再报 ✓（与上面 AST_FIELD_ACCESS 那条同一理由 ✓）——
                                //   走**谓词去重版**入口，不必自己开缓冲 ✓
                                // ★ 2026-11-11：字段名拼错给相似名提示（与访问器那条**逐字一致**，
                                //   否则两处文案不同 ⇒ 同一次错会显示两条 ✗）
                                const char** fnames = (const char**)malloc(
                                    sizeof(char*) * def_sym->struct_field_count);
                                for (int fi = 0; fi < def_sym->struct_field_count; fi++) {
                                    fnames[fi] = def_sym->struct_field_names[fi];
                                }
                                const char* fhint = get_similar_in_names(fnames,
                                    def_sym->struct_field_count, key);
                                error_add_at_fmt_dedup(ERR_SEMANTIC, ast->line, ast->column,
                                                       "struct '%s' 没有字段 '%s'%s",
                                                       recv->struct_name, key, fhint);
                                free(fnames);
                            }

                            // ★ 顺带把 **pri 私有** 也在索引路上拦住（2026-09-30 ✓）
                            //   同一条根因：裸字段名的成员访问走索引路 ✗ ⇒ 访问器那条的 pri
                            //   检查也看不到它 ✗ ⇒ 私有成员能被裸名读走 ⇒ 只剩运行期才炸 ✗
                            //   实测（assert/test_pri_cross_module.leno 的 bare_pri_field 一例）：
                            //   裸名读 pri 字段**编译通过并成功打印出私密值** ✗
                            //   两个来源都查：同文件看 struct AST 的 field_private[] ✓、
                            //   跨模块看导入模块符号表（v32 起带 is_private ✓）；都不知道就沉默 ✓
                            int priv = -1;   // -1 = 拿不到信息 ✓（一律不动 ✓）
                            Ast* sd3 = (Ast*)def_sym->type_decl_ast;
                            if (sd3 && sd3->kind == AST_STRUCT_DEF &&
                                sd3->u.struct_def.field_private) {
                                for (int fi = 0; fi < sd3->u.struct_def.field_count; fi++) {
                                    if (sd3->u.struct_def.field_names[fi] &&
                                        strcmp(sd3->u.struct_def.field_names[fi], key) == 0) {
                                        priv = sd3->u.struct_def.field_private[fi] ? 1 : 0;
                                        break;
                                    }
                                }
                            }
                            if (priv < 0) {
                                for (int mi = 0; mi < s->imported_module_count && priv < 0; mi++) {
                                    ImportedModuleInfo* mod = &s->imported_modules[mi];
                                    if (!mod->sym_table) continue;
                                    ModuleStructSymbol* ssym =
                                        module_symbol_table_find_struct(mod->sym_table, recv->struct_name);
                                    if (!ssym || ssym->is_cstruct) continue;
                                    for (int fi = 0; fi < ssym->field_count; fi++) {
                                        if (ssym->fields[fi].name &&
                                            strcmp(ssym->fields[fi].name, key) == 0) {
                                            priv = ssym->fields[fi].is_private ? 1 : 0;
                                            break;
                                        }
                                    }
                                }
                            }
                            // 自己方法内部访问自己的私有成员是合法的 ✓（与访问器那条同一判定 ✓）
                            if (priv == 1) {
                                int own = 0;
                                Symbol* self_sym2 = scope_resolve(s->current, "self");
                                if (self_sym2 && self_sym2->type && self_sym2->type->struct_name &&
                                    strcmp(self_sym2->type->struct_name, recv->struct_name) == 0) {
                                    own = 1;
                                }
                                if (!own) {
                                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                        "'%s.%s' 是 pri 私有字段 —— 只有 %s 自己的方法内部可以访问它；"
                                        "要对外开放就把 'pri' 去掉（默认全公有）",
                                        recv->struct_name, key, recv->struct_name);
                                }
                            }
                        } else {
                            // ★ 2026-11-20：**native struct**（`regexs.RegexMatch`、`dirs.DirEntry` …）
                            //   的字段表。这条"索引路"此前只认 `def_sym`（脚本 struct 的符号）⇒
                            //   native 类型**整块跳过** ⇒ `ms[0].end` / `ms[0].nope` 编译期**零诊断**，
                            //   运行期才报「struct 不存在字段 'x'」（实测：`find_all(...)[0].end`
                            //   就是这么漏过去的 ✗ —— 而它正是最容易写的一种形态）。
                            //   判据与访问器那条、以及上面的脚本分支**逐字一致** ⇒ 去重命中 ✓
                            const NativeStructSpec* nss = native_find_struct_spec(recv->struct_name);
                            if (nss) {
                                int known = 0;
                                for (int fi = 0; fi < nss->field_count; fi++) {
                                    if (nss->field_names[fi] &&
                                        strcmp(nss->field_names[fi], key) == 0) {
                                        known = 1;
                                        break;
                                    }
                                }
                                if (!known) {
                                    const char* renamed =
                                        semantic_renamed_field_hint(recv->struct_name, key);
                                    if (renamed) {
                                        error_add_at_fmt_dedup(ERR_SEMANTIC, ast->line, ast->column,
                                                               "%s", renamed);
                                    } else {
                                        const char* fhint = (nss->field_count > 0)
                                            ? get_similar_in_names((const char**)nss->field_names,
                                                                   nss->field_count, key)
                                            : "";
                                        error_add_at_fmt_dedup(ERR_SEMANTIC, ast->line, ast->column,
                                                               "struct '%s' 没有字段 '%s'%s",
                                                               recv->struct_name, key, fhint);
                                    }
                                }
                            }
                        }
                    }
                    if (recv) type_free(recv);
                }
            }

            // 如果有缓存的类型且不是 any，直接返回（any 可能被守卫收窄，需要重新检查）
            if (ast->cached_type && ast->cached_type->kind != TYPE_ANY) {
                return type_copy(ast->cached_type);
            }
            // ★ 走到这里 ⇒ 旧缓存（只可能是 ANY）之后必被下面的赋值覆盖 ⇒ 先释放。
            //   否则 AST_INDEX 每次重复推断（语义遍历 + codegen 各一次）都会漏掉上一轮的 ANY。
            if (ast->cached_type) {
                type_free(ast->cached_type);
                ast->cached_type = NULL;
            }
            // 检查是否有索引类型守卫收窄（如 if arr[0] is int）
            // 支持任意深度连续索引：a[0]["key"] → "a[0][key]"，config["items"][0]["url"] → "config[items][0][url]"
            // 递归收集所有索引键，构造完整守卫符号名
            if (ast->u.index.obj && ast->u.index.index) {
                // 递归收集变量名和索引键链
                char* keys[16];   // 最多支持 16 层嵌套
                int key_count = 0;
                const char* root_var_name = NULL;
                Ast* cur = ast;
                while (cur && cur->kind == AST_INDEX && key_count < 16) {
                    Ast* idx = cur->u.index.index;
                    char* key = NULL;
                    if (idx) {
                        if (idx->kind == AST_NUM) {
                            if (idx->u.num.is_bigint && idx->u.num.bigint_str) {
                                key = strdup(idx->u.num.bigint_str);
                            } else if (idx->u.num.is_float) {
                                char buf[32];
                                snprintf(buf, sizeof(buf), "%g", idx->u.num.value);
                                key = strdup(buf);
                            } else {
                                char buf[32];
                                snprintf(buf, sizeof(buf), "%d", (int)idx->u.num.value);
                                key = strdup(buf);
                            }
                        } else if (idx->kind == AST_STRING && idx->u.string.value) {
                            key = strdup(idx->u.string.value);
                        } else if (idx->kind == AST_VAR && idx->u.var.name) {
                            key = strdup(idx->u.var.name);
                        }
                    }
                    if (key) {
                        keys[key_count++] = key;
                    } else {
                        break;  // 无法识别的索引类型，停止
                    }
                    cur = cur->u.index.obj;
                    if (cur && cur->kind == AST_VAR) {
                        root_var_name = cur->u.var.name;
                        break;
                    }
                }
                // 如果找到了根变量名和至少一个索引键，构造守卫符号名查找
                if (root_var_name && key_count > 0) {
                    // keys[0] 是最外层，keys[key_count-1] 是最内层
                    // 守卫符号格式: "var[innermost][...][outermost]"
                    // 构造方式：var + [ + innermost + ] + [ + ... + [ + outermost + ]
                    int total_len = strlen(root_var_name) + 1;  // "var" + null
                    for (int i = 0; i < key_count; i++) {
                        total_len += strlen(keys[i]) + 2;  // "[key]"
                    }
                    char* guard_name = (char*)malloc(total_len + 1);
                    guard_name[0] = '\0';
                    strcat(guard_name, root_var_name);
                    // 从最内层(key_count-1)到最外层(0)拼接 "[key]"
                    for (int i = key_count - 1; i >= 0; i--) {
                        strcat(guard_name, "[");
                        strcat(guard_name, keys[i]);
                        strcat(guard_name, "]");
                    }
                    Symbol* guard_sym = scope_resolve(s->current, guard_name);
                    free(guard_name);
                    for (int i = 0; i < key_count; i++) free(keys[i]);
                    if (guard_sym && guard_sym->type) {
                        if (ast->cached_type) type_free(ast->cached_type);
                        ast->cached_type = type_copy(guard_sym->type);
                        return type_copy(ast->cached_type);
                    }
                } else {
                    for (int i = 0; i < key_count; i++) free(keys[i]);
                }
            }

            // 简单索引守卫查找：arr[0] 或 d["name"]（上面的递归已覆盖，但保留作为回退）
            if (ast->u.index.obj && ast->u.index.obj->kind == AST_VAR &&
                ast->u.index.index) {
                const char* var_name = ast->u.index.obj->u.var.name;
                Ast* idx = ast->u.index.index;
                char* idx_key_str = NULL;  // 动态分配的索引键字符串
                if (idx->kind == AST_NUM) {
                    if (idx->u.num.is_bigint && idx->u.num.bigint_str) {
                        idx_key_str = strdup(idx->u.num.bigint_str);
                    } else if (idx->u.num.is_float) {
                        char buf[32];
                        snprintf(buf, sizeof(buf), "%g", idx->u.num.value);
                        idx_key_str = strdup(buf);
                    } else {
                        char buf[32];
                        snprintf(buf, sizeof(buf), "%d", (int)idx->u.num.value);
                        idx_key_str = strdup(buf);
                    }
                } else if (idx->kind == AST_STRING && idx->u.string.value) {
                    idx_key_str = strdup(idx->u.string.value);
                } else if (idx->kind == AST_VAR && idx->u.var.name) {
                    idx_key_str = strdup(idx->u.var.name);
                }
                if (idx_key_str) {
                    int guard_name_len = strlen(var_name) + strlen(idx_key_str) + 4;
                    char* guard_name = (char*)malloc(guard_name_len);
                    snprintf(guard_name, guard_name_len, "%s[%s]", var_name, idx_key_str);
                    Symbol* guard_sym = scope_resolve(s->current, guard_name);
                    free(guard_name);
                    free(idx_key_str);
                    if (guard_sym && guard_sym->type) {
                        if (ast->cached_type) type_free(ast->cached_type);
                        ast->cached_type = type_copy(guard_sym->type);
                        return type_copy(ast->cached_type);
                    }
                }
            }

            // 检查是否有字段类型守卫收窄（如 if s.age is int）
            // dict 的 s.age 语法被解析为 AST_INDEX（obj=AST_VAR("s"), index=AST_STRING("age")）
            if (ast->u.index.obj && ast->u.index.obj->kind == AST_VAR &&
                ast->u.index.index && ast->u.index.index->kind == AST_STRING) {
                const char* var_name = ast->u.index.obj->u.var.name;
                const char* field_name = ast->u.index.index->u.string.value;
                int guard_name_len = strlen(var_name) + strlen(field_name) + 2;
                char* guard_name = (char*)malloc(guard_name_len);
                snprintf(guard_name, guard_name_len, "%s.%s", var_name, field_name);
                Symbol* guard_sym = scope_resolve(s->current, guard_name);
                free(guard_name);
                if (guard_sym && guard_sym->type) {
                    if (ast->cached_type) type_free(ast->cached_type);
                    ast->cached_type = type_copy(guard_sym->type);
                    return type_copy(ast->cached_type);
                }
            }

            TypeInfo* obj_type = infer_expr_type(s, ast->u.index.obj);
            if (obj_type) {
                // 检查 any 类型：需要类型守卫收窄后才能访问字段/索引
                if (obj_type->kind == TYPE_ANY) {
                    const char* field_name = NULL;
                    if (ast->u.index.index && ast->u.index.index->kind == AST_STRING) {
                        field_name = ast->u.index.index->u.string.value;
                    }
                    const char* var_name = NULL;
                    if (ast->u.index.obj && ast->u.index.obj->kind == AST_VAR) {
                        var_name = ast->u.index.obj->u.var.name;
                    }
                    // 如果已有模块加载失败，抑制级联 any 错误
                    if (!s->has_module_load_failure) {
                        // ★ 2026-09-18（P1）：同上一处 —— 补"裸容器收窄后取元素仍是 any"这句，
                        //   否则用户照提示改完仍然失败（这是本次 TraeSign 移植最费时的一处 ✗）。
                        const char* caveat =
                            "\n  提示: 也可用 x as T **安全转换**（不匹配给 null、静态类型即目标类型），"
                            "如 raw as Dict[string, any]\n"
                            "  注意: 收窄到**裸**容器（如 Dict/Array）取出的元素仍是 any；"
                            "要按类型取元素请收窄到带泛型参数的容器（如 Dict[string, any]、Array[string]），"
                            "见 LenoDocsSrc/site/类型收窄与绑定语法改进.html";
                        if (var_name && field_name) {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                "不能在 any 类型 '%s' 上直接访问字段 '%s'\n"
                                "  提示: 使用 if %s is Type { %s.%s } 进行类型收窄%s",
                                var_name, field_name, var_name, var_name, field_name, caveat);
                        } else if (field_name) {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                "不能在 any 类型上直接访问字段 '%s'\n"
                                "  提示: 使用 if x is Type { x.%s } 进行类型收窄%s",
                                field_name, field_name, caveat);
                        } else {
                            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                                "不能在 any 类型上进行索引访问\n"
                                "  提示: 使用 if x is Array { x[i] } 进行类型收窄%s",
                                caveat);
                        }
                    }
                    type_free(obj_type);
                    ast->cached_type = type_new(TYPE_ANY);
                    return type_copy(ast->cached_type);
                }
                // 检查：基础类型不支持属性访问（如 float.w）
                if (ast->u.index.index && ast->u.index.index->kind == AST_STRING) {
                    TypeKind ok = obj_type->kind;
                    if (ok != TYPE_ARRAY && ok != TYPE_DICT && ok != TYPE_STRING &&
                        ok != TYPE_STRUCT && ok != TYPE_CSTRUCT && ok != TYPE_FACE &&
                        ok != TYPE_ENUM && ok != TYPE_CLIB && ok != TYPE_PTR_GENERIC &&
                        ok != TYPE_ANY && ok != TYPE_INFER && ok != TYPE_UNKNOWN &&
                        ok != TYPE_GENERIC_PARAM && ok != TYPE_MULTI_RET && ok != TYPE_POISON) {
                        const char* field_name = ast->u.index.index->u.string.value;
                        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                            "类型 '%s' 不支持属性访问 '.%s'（只有 struct、dict、array 等类型才能访问属性）",
                            type_kind_to_string(ok), field_name);
                    }
                }
                if (obj_type->kind == TYPE_ARRAY) {
                    // 返回数组的元素类型
                    if (obj_type->element_type) {
                        fix_struct_to_face(obj_type->element_type);
                        ast->cached_type = type_copy(obj_type->element_type);
                        type_free(obj_type);
                        return type_copy(ast->cached_type);
                    } else {
                        // 数组没有指定元素类型，返回 any
                        type_free(obj_type);
                        ast->cached_type = type_new(TYPE_ANY);
                        return type_copy(ast->cached_type);
                    }
                } else if (obj_type->kind == TYPE_DICT && obj_type->value_type) {
                    ast->cached_type = type_copy(obj_type->value_type);
                    type_free(obj_type);
                    return type_copy(ast->cached_type);
                } else if (obj_type->kind == TYPE_PTR_GENERIC && obj_type->element_type) {
                    // 泛型指针 Ptr[T] 的索引访问返回元素类型 T
                    // 例如 Cv.malloc_array(3) 返回 Ptr[Cv]，v[0] 返回 Cv
                    fix_struct_to_face(obj_type->element_type);
                    ast->cached_type = type_copy(obj_type->element_type);
                    type_free(obj_type);
                    return type_copy(ast->cached_type);
                } else if (obj_type->kind == TYPE_STRING) {
                    type_free(obj_type);
                    ast->cached_type = type_new(TYPE_STRING);
                    return type_copy(ast->cached_type);
                } else if ((obj_type->kind == TYPE_STRUCT || obj_type->kind == TYPE_CSTRUCT) && obj_type->struct_name) {
                    // 处理 struct/cstruct 字段访问：走**统一**的字段类型推断（infer_field_type）
                    // ⚠ 2026-09-18 修：此前这里只用 `scope_resolve(struct_name)` **一级**查找
                    //   ⇒ 消费方没有 use 该 struct/cstruct 类型名时（如 `h.v.x`，h.v 是别的模块
                    //   的 cstruct）取不到字段、**静默返回 any**；而同一件事在 AST_FIELD_ACCESS
                    //   那条路（infer_field_type）是**三级**查找：作用域 → 全局定义表 →
                    //   导入模块的符号表。两处深度不一致 ⇒ 同一个表达式仅因写法不同得到不同结论
                    //   （实测：`h.v.x` 在没 use `Vec` 时是 any、use 了才是 int）。
                    //   顺带对齐 cstruct 字段的 C 布局类型映射（i32→int，见 c_layout_type_to_leno）。
                    if (ast->u.index.index && ast->u.index.index->kind == AST_STRING) {
                        const char* field_name = ast->u.index.index->u.string.value;
                        TypeInfo* field_type = infer_field_type(s, obj_type, field_name, NULL);
                        // ★ pri：`p["secret"]` 与 `p.secret` 是同一种访问 ⇒ 同样要拦
                        //   （2026-11-08 起检查统一走 pri_check_field_access，能报在使用处 ✓）
                        if (obj_type->kind == TYPE_STRUCT) {
                            pri_check_field_access(s, ast, obj_type, field_name);
                        }
                        if (field_type) {
                            ast->cached_type = field_type;   // 所有权转移（调用方负责 type_free）
                            fix_struct_to_face(ast->cached_type);
                            type_free(obj_type);
                            return type_copy(ast->cached_type);
                        }
                    }

                    // cstruct 数组索引：cstruct 指针可通过整数索引访问数组元素
                    // 例如 Cv.malloc_array(3) 返回的指针可通过 v[0], v[1] 等访问
                    if (obj_type->kind == TYPE_CSTRUCT && ast->u.index.index &&
                        ast->u.index.index->kind != AST_STRING) {
                        ast->cached_type = type_copy(obj_type);
                        type_free(obj_type);
                        return type_copy(ast->cached_type);
                    }

                    // ★ 成员方法当**函数值**取（2026-10-28，LenoDocsSrc/site/待修_编译与语义问题.html §3）：
                    //   `h.track_row_like` / 方法体内裸名（前处理已改写成 `self["方法名"]`）
                    //   在字段表里查不到 ⇒ 再看是不是本 struct 的方法。
                    //   类型 = **不含 self** 的函数签名（bound method 已绑接收者 ✓）；
                    //   codegen 侧因 field_index 解析不出 ⇒ 走通用 OP_INDEX，
                    //   运行期 VM 对 struct + 字符串下标本来就会返回 bound closure ✓
                    if (obj_type->kind == TYPE_STRUCT && obj_type->struct_name &&
                        ast->u.index.index && ast->u.index.index->kind == AST_STRING) {
                        TypeInfo* mv = infer_method_value_type(s, obj_type->struct_name,
                                                              ast->u.index.index->u.string.value);
                        if (mv) {
                            ast->cached_type = mv;
                            type_free(obj_type);
                            return type_copy(ast->cached_type);
                        }
                    }

                    type_free(obj_type);
                    ast->cached_type = type_new(TYPE_ANY);
                    return type_copy(ast->cached_type);
                } else if (obj_type->kind == TYPE_ENUM) {
                    // enum 成员访问返回 int 或 bigint（根据值的大小）
                    // 这里我们统一返回 int，因为大多数 enum 值都在 int 范围内
                    // 如果值超过 int 范围，运行时会自动处理为 bigint
                    type_free(obj_type);
                    ast->cached_type = type_new(TYPE_INT);
                    return type_copy(ast->cached_type);
                } else if (obj_type->kind == TYPE_CLIB && ast->u.index.index && ast->u.index.index->kind == AST_STRING) {
                    // clib 方法调用：obj.method()
                    const char* func_name = ast->u.index.index->u.string.value;
                    if (obj_type->struct_name) {
                        Symbol* clib_sym = scope_resolve(s->current, obj_type->struct_name);
                        if (clib_sym && clib_sym->clib_func_count > 0) {
                            for (int i = 0; i < clib_sym->clib_func_count; i++) {
                                if (strcmp(clib_sym->clib_func_names[i], func_name) == 0) {
                                    TypeInfo* ret_type = clib_sym->clib_func_return_types[i];
                                    TypeKind rk = ret_type ? ret_type->kind : TYPE_NULL;
                                    switch (rk) {
                                        case TYPE_I8: case TYPE_U8:
                                        case TYPE_I16: case TYPE_U16:
                                        case TYPE_I32: case TYPE_U32:
                                        case TYPE_I64: case TYPE_U64:
                                            result = type_new(TYPE_INT); break;
                                        case TYPE_F32: case TYPE_F64:
                                            result = type_new(TYPE_FLOAT); break;
                                        case TYPE_STR8: case TYPE_STR16:
                                            result = type_new(TYPE_STRING); break;
                                        case TYPE_PTR:
                                            result = type_new(TYPE_PTR);
                                            result->struct_name = strdup("Ptr"); break;
                                        case TYPE_PTR_GENERIC:
                                            // 保留元素类型信息
                                            if (ret_type && ret_type->element_type) {
                                                result = type_ptr_generic(type_copy(ret_type->element_type));
                                            } else {
                                                result = type_new(TYPE_PTR);
                                                result->struct_name = strdup("Ptr");
                                            }
                                            break;
                                        case TYPE_BOOL:
                                            result = type_new(TYPE_BOOL); break;
                                        case TYPE_NULL:
                                            result = type_new(TYPE_NULL); break;
                                        default:
                                            result = ret_type ? type_copy(ret_type) : type_new(TYPE_ANY); break;
                                    }
                                    type_free(obj_type);
                                    return result;
                                }
                            }
                        }
                    }
                    type_free(obj_type);
                    ast->cached_type = type_new(TYPE_ANY);
                    return type_copy(ast->cached_type);
                } else if (obj_type->kind == TYPE_GENERIC_PARAM && obj_type->constraint_name
                           && ast->u.index.index && ast->u.index.index->kind == AST_STRING) {
                    // 泛型约束类型参数的方法引用（如 T: Comparable，T.compare 作为值）
                    // 返回绑定方法类型（不含 self，因为 self 已绑定到 receiver）
                    const char* method_name = ast->u.index.index->u.string.value;
                    ObjFaceDef* constraint_face = face_def_find(obj_type->constraint_name);
                    if (constraint_face) {
                        for (int mi = 0; mi < constraint_face->method_count; mi++) {
                            if (strcmp(constraint_face->methods[mi].name, method_name) == 0) {
                                // 绑定方法类型：func(param1, ...) -> returnType（不含 self）
                                TypeInfo* func_type = type_new(TYPE_FUNCTION);
                                func_type->param_count = constraint_face->methods[mi].param_count;
                                func_type->param_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * (func_type->param_count > 0 ? func_type->param_count : 1));
                                for (int pi = 0; pi < constraint_face->methods[mi].param_count; pi++) {
                                    if (constraint_face->methods[mi].param_types && constraint_face->methods[mi].param_types[pi]) {
                                        func_type->param_types[pi] = type_copy(constraint_face->methods[mi].param_types[pi]);
                                    } else {
                                        // 参数类型未指定时，使用约束名称作为 struct 类型
                                        // （face 名称在函数签名中被解析为 TYPE_STRUCT）
                                        func_type->param_types[pi] = type_new(TYPE_STRUCT);
                                        func_type->param_types[pi]->struct_name = strdup(obj_type->constraint_name);
                                    }
                                }
                                func_type->return_type = constraint_face->methods[mi].return_type
                                    ? type_copy(constraint_face->methods[mi].return_type)
                                    : type_new(TYPE_ANY);
                                ast->cached_type = func_type;
                                type_free(obj_type);
                                return type_copy(ast->cached_type);
                            }
                        }
                    }
                    type_free(obj_type);
                    if (ast->cached_type) type_free(ast->cached_type);
                    ast->cached_type = type_new(TYPE_ANY);
                    return type_copy(ast->cached_type);
                }
                type_free(obj_type);
            }
            if (ast->cached_type) type_free(ast->cached_type);
            ast->cached_type = type_new(TYPE_ANY);
            return type_copy(ast->cached_type);
        }
        case AST_SLICE: {
            // 切片操作：数组切片返回数组类型，字符串切片返回字符串类型
            TypeInfo* obj_type = infer_expr_type(s, ast->u.slice.obj);
            TypeInfo* result = NULL;
            if (obj_type && obj_type->kind == TYPE_ARRAY) {
                // 返回相同类型的数组
                result = type_copy(obj_type);
            } else if (obj_type && obj_type->kind == TYPE_STRING) {
                // 字符串切片返回字符串类型
                result = type_new(TYPE_STRING);
            } else {
                result = type_new(TYPE_ANY);
            }
            if (obj_type) type_free(obj_type);
            ast->cached_type = type_copy(result);
            return result;
        }
        case AST_COMPOUND_ASSIGN: {
            // 使用resolve_variable_with_upvalue处理复合赋值，支持闭包
            SymRef ref;
            memset(&ref, 0, sizeof(ref));
            Symbol* sym = resolve_variable_with_upvalue(s, ast->u.compound_assign.name, &ref);
            // ★ T11：**确定是 null** 的变量做复合赋值（`int? a = null; a += 1`）⇒ 同一口径的编译错误
            //   ⚠ 空值合并赋值豁免（B1）：`int? a = null; a ?? = 3` 的 a 本来就该是 null，
            //     读的这一刻是 null 恰恰是特性生效的前提，不能按"确定是 null 还参与运算"报错。
            if (sym && sym->is_null_value &&
                ast->u.compound_assign.op != TOK_COALESCE_ASSIGN) {
                report_known_null_name(s, ast->u.compound_assign.name, ast->line, ast->column);
            }
            if (sym && sym->type) {
                // type_new 默认 nullable = 0 ⇒ 空值合并赋值的结果天然是"去掉可空"的那一侧
                result = type_new(sym->type->kind);
            } else {
                result = infer_expr_type(s, ast->u.compound_assign.value);
            }
            symref_dispose(&ref);
            break;
        }
        case AST_ASSIGN: {
            // 赋值表达式返回被赋值的类型
            // 对于连续赋值如 x = y = 0，需要推断赋值目标的类型
            if (ast->u.assign.name_count > 0 && ast->u.assign.names[0]) {
                Symbol* sym = scope_resolve(s->current, ast->u.assign.names[0]);
                if (sym && sym->type) {
                    result = type_copy(sym->type);
                } else {
                    result = infer_expr_type(s, ast->u.assign.value);
                }
            } else {
                // 如果无法确定目标类型，返回右侧表达式的类型
                result = infer_expr_type(s, ast->u.assign.value);
            }
            break;
        }
        case AST_INDEX_ASSIGN: {
            // 索引赋值表达式返回被赋值的类型
            // 例如 self["y"] = 0，返回字段 y 的类型
            TypeInfo* obj_type = infer_expr_type(s, ast->u.index_assign.obj);
            if (obj_type && obj_type->kind == TYPE_STRUCT && obj_type->struct_name) {
                // 获取字段名
                if (ast->u.index_assign.index->kind == AST_STRING) {
                    const char* field_name = ast->u.index_assign.index->u.string.value;
                    // 查找 struct 定义
                    Symbol* struct_sym = scope_resolve(s->current, obj_type->struct_name);
                    if (struct_sym && struct_sym->struct_field_count > 0) {
                        for (int i = 0; i < struct_sym->struct_field_count; i++) {
                            if (strcmp(struct_sym->struct_field_names[i], field_name) == 0) {
                                result = type_copy(struct_sym->struct_field_types[i]);
                                fix_struct_to_face(result);
                                type_free(obj_type);
                                break;
                            }
                        }
                    }
                }
            }
            if (!result) {
                if (obj_type) type_free(obj_type);
                // 如果无法确定字段类型，返回右侧表达式的类型
                result = infer_expr_type(s, ast->u.index_assign.value);
            }
            break;
        }
        case AST_IF: {
            // if 表达式类型推断：根据 then 和 else 分支推断
            //   ★ 2026-10-24：分支里写**跳转语句**时（`if c then return 1 else 2`）它不是
            //     if 表达式而是语句 ⇒ 不参与类型推断、也不该发「两分支类型不一致」警告
            //     （那条警告是给 `var v = if c then 1 else "x"` 用的，套到语句上纯噪音 ✗）
            Ast* if_then = ast->u.if_.then;
            Ast* if_else = ast->u.if_.else_;
            int then_is_stmt = if_then && (if_then->kind == AST_RETURN ||
                                           if_then->kind == AST_RETURN_MULTI ||
                                           if_then->kind == AST_THROW ||
                                           if_then->kind == AST_BREAK ||
                                           if_then->kind == AST_CONTINUE);
            int else_is_stmt = if_else && (if_else->kind == AST_RETURN ||
                                           if_else->kind == AST_RETURN_MULTI ||
                                           if_else->kind == AST_THROW ||
                                           if_else->kind == AST_BREAK ||
                                           if_else->kind == AST_CONTINUE);
            if (then_is_stmt || else_is_stmt) {
                result = type_new(TYPE_ANY);
                break;
            }
            TypeInfo* then_type = infer_expr_type(s, ast->u.if_.then);
            TypeInfo* else_type = infer_expr_type(s, ast->u.if_.else_);

            if (then_type && else_type) {
                if (type_equals(then_type, else_type)) {
                    // 两个分支类型相同，直接返回该类型
                    result = type_copy(then_type);
                } else {
                    // 类型不同，尝试类型提升（复用数组推断中的逻辑）
                    int promoted = 0;

                    // 枚举按 int 参与（2026-10-12 补，口径「枚举 = int」，同上面数组字面量那段 ✓）：
                    //   `var x = if c then 枚举变量 else 1` 此前判成两个不同 kind ⇒ 兜底 TYPE_ANY ✗
                    //   ⇒ 一侧枚举、另一侧不是 ⇒ 把枚举那侧归一成 int，后面原链 + same-kind 兜底照跑 ✓
                    if (then_type->kind == TYPE_ENUM && else_type->kind != TYPE_ENUM) {
                        type_free(then_type);
                        then_type = type_new(TYPE_INT);
                    } else if (else_type->kind == TYPE_ENUM && then_type->kind != TYPE_ENUM) {
                        type_free(else_type);
                        else_type = type_new(TYPE_INT);
                    }

                    // int + float -> float
                    if ((then_type->kind == TYPE_INT && else_type->kind == TYPE_FLOAT) ||
                        (then_type->kind == TYPE_FLOAT && else_type->kind == TYPE_INT)) {
                        result = type_new(TYPE_FLOAT);
                        promoted = 1;
                    }
                    // int/float + bigint -> bigint
                    else if ((then_type->kind == TYPE_INT && else_type->kind == TYPE_BIGINT) ||
                             (then_type->kind == TYPE_BIGINT && else_type->kind == TYPE_INT) ||
                             (then_type->kind == TYPE_FLOAT && else_type->kind == TYPE_BIGINT) ||
                             (then_type->kind == TYPE_BIGINT && else_type->kind == TYPE_FLOAT)) {
                        result = type_new(TYPE_BIGINT);
                        promoted = 1;
                    }
                    // bigint + bigint
                    else if (then_type->kind == TYPE_BIGINT && else_type->kind == TYPE_BIGINT) {
                        result = type_new(TYPE_BIGINT);
                        promoted = 1;
                    }

                    if (!promoted) {
                        // 兜底：如果 kind 相同，直接取该类型（如两个 bool、两个 int）
                        if (then_type->kind == else_type->kind) {
                            // ★ N9（2026-10-24，round8）：**同 kind 不代表同类型** ——
                            //   `Array[int]` vs `Array[string]`、不同 struct、不同 func 签名
                            //   原来一律静默取第一分支（类型安全靠"具体类型"兜住，但用户
                            //   完全看不到两个分支根本不是一回事）⇒ 补一条警告，行为不变。
                            //   ⚠ type_to_string 用**同一个** TLS 缓冲 ⇒ 两次调用会互相覆盖，
                            //     所以左边那个先拷进局部缓冲 ✓
                            if (!type_equals(then_type, else_type)) {
                                char tbuf[BUFFER_SMALL];
                                snprintf(tbuf, sizeof(tbuf), "%s", type_to_string(then_type));
                                warning_add_at_fmt(WARN_IF_BRANCH_TYPE_MISMATCH, ast->line, ast->column,
                                    "if 表达式两个分支类型不同（%s / %s）⇒ 结果按**第一个分支**的类型处理，"
                                    "另一个分支的值可能与该类型不符；需要类型安全就让两边类型一致",
                                    tbuf, type_to_string(else_type));
                            }
                            result = type_copy(then_type);
                        } else {
                            // ★ 2026-10-24：分支类型不一致 ⇒ 结果退化成 any，**加警告**
                            //   原来完全静默。实测语义是"any 首次赋非 null 时锁定类型"：
                            //       var v = if c then 1 else "str"   // any
                            //       v = 2.5                          // 锁定 float
                            //       v = "hello"                      // 报错（期望 float）
                            //   ⇒ 类型安全没丢，只是**推迟到首次赋值**。对新手来说
                            //     "为什么这里能赋任何类型"很难理解，给条提示即可。
                            //   ⚠ 只警告不改行为：现有代码里两分支返回不同类型很常见
                            //     （尤其一边返回 null 表示"没有值"），不能收紧成错误。
                            warning_add_at_fmt(WARN_IF_BRANCH_TYPE_MISMATCH, ast->line, ast->column,
                                "if 表达式两个分支类型不同（%s / %s）⇒ 结果是 any，"
                                "类型检查推迟到首次赋值；需要类型安全就让两边类型一致",
                                type_kind_to_string(then_type->kind),
                                type_kind_to_string(else_type->kind));
                            result = type_new(TYPE_ANY);
                        }
                    }
                }
            } else {
                result = type_new(TYPE_ANY);
            }

            if (then_type) type_free(then_type);
            if (else_type) type_free(else_type);
            break;
        }
        case AST_AWAIT: {
            // await 表达式：解包 Future 类型，返回内部类型
            // 例如 await async_func() → async_func 返回 Future[T]，await 返回 T
            if (ast->u.await.expr) {
                TypeInfo* inner_type = infer_expr_type(s, ast->u.await.expr);
                if (inner_type) {
                    if (inner_type->kind == TYPE_FUTURE) {
                        // ★ T3（2026-10-12）：**元素类型优先** —— `Future` 现在带 element_type
                        //   （async 调用 / `w?.go()` / `Future[int]` 标注都会填上 ✓）
                        //   ⇒ 任何"静态类型是 Future"的表达式都能直接解包 ✓
                        //   原来只有下面那条启发式（要求"被等待的表达式**恰好是个调用**"）
                        //   ⇒ Future 来自 变量 / 形参 / 字段 / 安全访问时全都推不出来（C3 / C6 ✗）
                        if (inner_type->element_type) {
                            result = type_copy(inner_type->element_type);
                            type_free(inner_type);
                            break;
                        }
                        type_free(inner_type);
                        // 元素未知（裸 `Future` / 非 async 来源）：退回启发式 —— 从调用点挖声明返回类型
                        // 例如 await inner_task(x) → inner_task 声明返回 int → await 返回 int
                        if (ast->u.await.expr->kind == AST_CALL &&
                            ast->u.await.expr->u.call.callee &&
                            ast->u.await.expr->u.call.callee->kind == AST_VAR) {
                            const char* fn = ast->u.await.expr->u.call.callee->u.var.name;
                            Ast* fdef = func_table_find(&s->func_table, fn);
                            if (fdef && fdef->kind == AST_FUNC_DEF && fdef->u.func.is_async && fdef->u.func.return_type) {
                                result = type_copy(fdef->u.func.return_type);
                            } else {
                                result = type_new(TYPE_ANY);
                            }
                        } else if (ast->u.await.expr->kind == AST_CALL &&
                                   ast->u.await.expr->u.call.callee &&
                                   ast->u.await.expr->u.call.callee->kind == AST_INDEX &&
                                   ast->u.await.expr->u.call.callee->u.index.obj &&
                                   ast->u.await.expr->u.call.callee->u.index.obj->kind == AST_VAR &&
                                   ast->u.await.expr->u.call.callee->u.index.index &&
                                   ast->u.await.expr->u.call.callee->u.index.index->kind == AST_STRING) {
                            // await obj.method() — AST_MODULE_CALL 已被 visit_module.inc 转为 AST_CALL(INDEX(obj, "method"))
                            Ast* index_node = ast->u.await.expr->u.call.callee;
                            const char* obj_name = index_node->u.index.obj->u.var.name;
                            const char* method_name = index_node->u.index.index->u.string.value;
                            // 查找变量以获取对象类型
                            Symbol* obj_sym = scope_resolve(s->current, obj_name);
                            TypeInfo* obj_type = NULL;
                            int obj_type_owned = 0;
                            if (obj_sym && obj_sym->type) {
                                obj_type = obj_sym->type;
                            } else {
                                obj_type = infer_expr_type(s, index_node->u.index.obj);
                                obj_type_owned = 1;
                            }
                            if (obj_type) {
                                const char* type_name = NULL;
                                if (obj_type->kind == TYPE_CSTRUCT) {
                                    type_name = "cstruct";
                                } else if (obj_type->kind == TYPE_STRUCT) {
                                    type_name = "struct";
                                } else {
                                    type_name = native_get_type_name(obj_type->kind);
                                }
                                if (type_name) {
                                    int arity;
                                    TypeKind ret = native_get_instance_method_return_type(type_name, method_name, &arity);
                                    if (ret == TYPE_FUTURE) {
                                        TypeKind elem = native_get_instance_method_return_element_type(type_name, method_name);
                                        if (elem != TYPE_UNKNOWN && elem != TYPE_ANY) {
                                            result = type_new(elem);
                                            if (elem == TYPE_STRUCT) {
                                                result->struct_name = strdup("Socket");
                                            }
                                        } else {
                                            result = type_new(TYPE_ANY);
                                        }
                                    } else if (ret != TYPE_UNKNOWN) {
                                        result = type_new(ret);
                                    }
                                }
                                if (obj_type_owned) type_free(obj_type);
                            }
                            if (!result) result = type_new(TYPE_ANY);
                        } else if (ast->u.await.expr->kind == AST_MODULE_CALL) {
                            // 兼容旧版：模块实例方法调用（不应到达此分支）
                            const char* method_name = ast->u.await.expr->u.module_call.method_name;
                            Symbol* obj_sym = scope_resolve(s->current, ast->u.await.expr->u.module_call.module_name);
                            if (obj_sym && obj_sym->type && (obj_sym->type->kind == TYPE_STRUCT || obj_sym->type->kind == TYPE_CSTRUCT || obj_sym->type->kind == TYPE_FACE)) {
                                const char* type_name = (obj_sym->type->kind == TYPE_CSTRUCT) ? "cstruct" : "struct";
                                int arity;
                                TypeKind ret = native_get_instance_method_return_type(type_name, method_name, &arity);
                                if (ret == TYPE_FUTURE) {
                                    TypeKind elem = native_get_instance_method_return_element_type(type_name, method_name);
                                    if (elem != TYPE_UNKNOWN && elem != TYPE_ANY) {
                                        result = type_new(elem);
                                        if (elem == TYPE_STRUCT) {
                                            result->struct_name = strdup("Socket");
                                        }
                                    } else {
                                        result = type_new(TYPE_ANY);
                                    }
                                } else {
                                    result = type_new(ret);
                                }
                            } else {
                                result = type_new(TYPE_ANY);
                            }
                            if (!result) result = type_new(TYPE_ANY);
                        } else {
                            result = type_new(TYPE_ANY);
                        }
                    } else {
                        // 非 Future 类型（直接返回值），保持原类型
                        result = inner_type;
                    }
                } else {
                    result = type_new(TYPE_ANY);
                }
            } else {
                result = type_new(TYPE_ANY);
            }
            break;
        }
        case AST_SAFE_ACCESS: {
            // 安全访问：expr?.field / expr?.method()
            // 结果类型为字段/方法的类型，但总是可空的
            TypeInfo* obj_type = infer_expr_type(s, ast->u.safe_access.obj);
            const char* safe_name = ast->u.safe_access.name;

            if (ast->u.safe_access.is_call && obj_type &&
                (obj_type->kind == TYPE_STRUCT || obj_type->kind == TYPE_CSTRUCT || obj_type->kind == TYPE_FACE)) {
                // 方法调用：复用统一的方法返回类型推断
                result = infer_method_return_type(s, obj_type, safe_name,
                                                  ast->u.safe_access.generic_type_args,
                                                  ast->u.safe_access.generic_type_count,
                                                  &ast->u.safe_access.args,
                                                  ast->line, ast->column);
            } else if (obj_type) {
                // 字段访问：复用统一的字段类型推断
                result = infer_field_type(s, obj_type, safe_name, NULL);
                // ★ pri：`p?.secret` 与 `p.secret` 是同一种字段访问 ⇒ 同样要拦（2026-11-08）
                if (obj_type->kind == TYPE_STRUCT && ast->u.safe_access.is_call == 0) {
                    pri_check_field_access(s, ast, obj_type, safe_name);
                }
            }
            if (!result) result = type_new(TYPE_ANY);
            // 安全访问的结果可空性**跟接收者一致**（★ T3，2026-10-12 收敛）——
            //   原口径是"**总是可空**"✗：`w?.go()`（w 非空）也被标成可空 ⇒ 传给要非空 Future 的
            //   `asyncs.is_done(...)` 时假报「可空值不能直接传」✗（T3 的 C3）。
            //   规矩：`a?.b` 的结果"可能为 null"**当且仅当** a 可能为 null（a 非空 ⇒ `?.` 是空操作 ✓）；
            //   至于 b 自身可不可空，由 infer_field_type / infer_method_return_type 给的结果类型带上来 ✓
            if (obj_type && obj_type->nullable) result->nullable = 1;
            if (obj_type) type_free(obj_type);
            break;
        }
        case AST_TYPE_CHECK:
            // is 表达式返回 bool
            result = type_new(TYPE_BOOL);
            break;
        case AST_AS_CAST: {
            // as 转型表达式：匹配时返回目标类型，不匹配时返回 null
            // 类型推断返回目标类型（与 is 不同，as 的结果类型是目标类型）
            if (ast->u.type_check.type) {
                result = type_copy(ast->u.type_check.type);
                // ★ 2026-12-03（压测）：**源是可空值**、目标是非空值类型 ⇒ `as` 在源为 null 时
                //   返回 null，但结果按非空用 ⇒ 静默空值流入（实测 `int? a=null; int y=a as int`
                //   得到 y=null、type(y)="null"）。这里给**定向警告**而不改结果类型 ——
                //   `as` 的"可失败也按目标类型用"是既有设计，改类型会级联误伤大量代码。
                //   目标天然接受 null（可空/any/泛型/句柄）时本就不成问题 ⇒ type_null_literal_ok 放行。
                if (ast->u.type_check.expr && !type_null_literal_ok(ast->u.type_check.type)) {
                    TypeInfo* src_asn = infer_expr_type(s, ast->u.type_check.expr);
                    if (src_asn && src_asn->nullable &&
                        src_asn->kind != TYPE_ANY && src_asn->kind != TYPE_UNKNOWN &&
                        src_asn->kind != TYPE_INFER && src_asn->kind != TYPE_NULL &&
                        src_asn->kind != TYPE_GENERIC_PARAM) {
                        char tbuf[128];
                        snprintf(tbuf, sizeof(tbuf), "%s", type_to_string(result));
                        warning_add_at_fmt(WARN_NULLABLE_FLOW, ast->line, ast->column,
                            "`as` 的源是可空值（可能为 null）—— 源为 null 时 as 返回 null，"
                            "但结果按非空 '%s' 使用 ✗；请用 '%s?' 接、先判空，或确保源非空",
                            tbuf, tbuf);
                    }
                    if (src_asn) type_free(src_asn);
                }
            } else {
                result = type_new(TYPE_ANY);
            }
            break;
        }
        case AST_STRUCT_INIT: {
            // struct 构造函数调用返回对应的 struct 类型
            TypeInfo* struct_type = type_new(TYPE_STRUCT);
            // 处理模块限定的 struct 名称（如 "math.Point"），提取实际的 struct 名称
            const char* dot_pos = strchr(ast->u.struct_init.struct_name, '.');
            struct_type->struct_name = strdup(dot_pos ? dot_pos + 1 : ast->u.struct_init.struct_name);
            // 携带泛型类型参数（如 Box[int] 的 int）
            if (ast->u.struct_init.generic_type_count > 0 && ast->u.struct_init.generic_type_args) {
                struct_type->generic_count = ast->u.struct_init.generic_type_count;
                struct_type->generic_args = (TypeInfo**)malloc(sizeof(TypeInfo*) * struct_type->generic_count);
                if (struct_type->generic_args) {
                    for (int i = 0; i < struct_type->generic_count; i++) {
                        struct_type->generic_args[i] = type_copy(ast->u.struct_init.generic_type_args[i]);
                    }
                }
            }
            result = struct_type;
            break;
        }
        case AST_FIELD_ACCESS: {
            // 字段访问：需要知道对象的类型和字段的类型
            TypeInfo* obj_type = infer_expr_type(s, ast->u.field_access.obj);

            // ★ 2026-10-16：多类型 case（`case is A, B { … }`）里访问字段 ⇒ 编译期拦下 ✓
            //   推断这条路**也要调**：字段下标有两条赋值路径（见下面那条"来访器那条看不见
            //   裸字段名"的注释 ✓），漏一边就会漏报 ✗；文案与访问器那条**完全一致**
            //   ⇒ 编译器按文案去重 ⇒ 用户只看到一条 ✓
            semantic_check_union_field(s, ast);

            // ★★ 字段存在性检查（2026-09-30 补 ✓）—— 放在**推断这条路**上，而不是只在
            //   visit_field_access.inc（访问器那条 ✗）
            //   为什么：实测方法体里的**裸字段名**成员访问（`b.no_such_field` ✓ —— 前处理会把它
            //   换成 `self.b.no_such_field` ✓）只走推断这条路 ✓，访问器那条覆盖不到 ⇒
            //   编译期**一句不报** ✗ ⇒ 一路漏到运行期才炸 ✗（file_manager:346 `btnBack._loaded`
            //   就是这么炸的 ✓ —— 那句在运行期才报"struct 不存在字段 '_loaded'" ✗）
            //   判定保守（宁少报、不误报 ✓）：
            //     · 接收者是 **TYPE_STRUCT** 且结构体名已知 ✓
            //     · 能在当前作用域**确知字段表**（struct_field_count > 0 ✓）
            //     · 名字既不是字段、也不是同名方法 ⇒ 才报 ✓
            //     · 拿不到字段表（跨模块没符号 ✓、泛型 any ✓）⇒ 一律沉默 ✓
            if (obj_type && obj_type->kind == TYPE_STRUCT && obj_type->struct_name &&
                ast->u.field_access.field_name) {
                const char* fname = ast->u.field_access.field_name;
                Symbol* def_sym = scope_resolve(s->current, obj_type->struct_name);
                if (def_sym && def_sym->struct_field_count > 0) {
                    int known = 0;
                    for (int fi = 0; fi < def_sym->struct_field_count; fi++) {
                        if (def_sym->struct_field_names[fi] &&
                            strcmp(def_sym->struct_field_names[fi], fname) == 0) {
                            known = 1;
                            break;
                        }
                    }
                    if (!known) {
                        // 同名方法也算存在（方法调用另有语法 ✓；这里只兜"名字写错" ✓）
                        //   走**统一判据**（含跨模块占位符，2026-10-28）—— 此前只查本编译单元
                        //   的 AST_STRUCT_DEF ⇒ 跨模块 struct 取方法值时误报"没有字段"✗
                        known = semantic_struct_has_method(s, obj_type->struct_name, fname);
                    }
                    if (!known) {
                        // ★ 先去重再报 ✓：显式 `self.b.xxx` 形态会被**访问器那条**先报一遍
                        //   （visit_field_access.inc ✓）⇒ 这里再报就是同一处、同一句话的第二遍 ✗
                        //   （实测：不去重会显示 "(重复 2 次)" ✗ —— 那只是计数不是折叠 ✓）
                        //   ⇒ 走**谓词去重版**入口（不必自己开缓冲 ✓）
                        // ★ 2026-11-11：相似名提示与访问器那条**逐字一致**（同一份字段表 + 同一个
                        //   提示函数 ⇒ 文案相同 ⇒ 去重仍然命中 ✓）
                        // ★ 2026-11-20：**改名过**的字段（如 RegexMatch.end ⇒ last）先报迁移提示 ——
                        //   与访问器那条（visit_field_access.inc）**逐字相同** ⇒ 去重仍然命中 ✓
                        const char* renamed2 = semantic_renamed_field_hint(obj_type->struct_name, fname);
                        if (renamed2) {
                            error_add_at_fmt_dedup(ERR_SEMANTIC, ast->line, ast->column, "%s", renamed2);
                        } else {
                        const char** fnames2 = (const char**)malloc(
                            sizeof(char*) * def_sym->struct_field_count);
                        for (int fi = 0; fi < def_sym->struct_field_count; fi++) {
                            fnames2[fi] = def_sym->struct_field_names[fi];
                        }
                        const char* fhint2 = get_similar_in_names(fnames2,
                            def_sym->struct_field_count, fname);
                        error_add_at_fmt_dedup(ERR_SEMANTIC, ast->line, ast->column,
                                               "struct '%s' 没有字段 '%s'%s",
                                               obj_type->struct_name, fname, fhint2);
                        free(fnames2);
                        }
                    }
                }
            }

            // 检查：基础类型不支持点号属性访问（如 float.w）
            if (obj_type) {
                TypeKind ok = obj_type->kind;
                if (ok != TYPE_ARRAY && ok != TYPE_DICT && ok != TYPE_STRING &&
                    ok != TYPE_STRUCT && ok != TYPE_CSTRUCT && ok != TYPE_FACE &&
                    ok != TYPE_ENUM && ok != TYPE_CLIB && ok != TYPE_PTR_GENERIC &&
                    ok != TYPE_ANY && ok != TYPE_INFER && ok != TYPE_UNKNOWN &&
                    ok != TYPE_GENERIC_PARAM && ok != TYPE_MULTI_RET && ok != TYPE_POISON) {
                    const char* field_name = ast->u.field_access.field_name;
                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                        "类型 '%s' 不支持属性访问 '.%s'（只有 struct、dict、array 等类型才能访问属性）",
                        type_kind_to_string(ok), field_name);
                }
            }

            // 初始化字段索引为 -1（未确定）
            ast->u.field_access.field_index = -1;

            // 检查是否有字段类型守卫收窄（如 if s.age is int）
            if (ast->u.field_access.obj->kind == AST_VAR) {
                const char* var_name = ast->u.field_access.obj->u.var.name;
                const char* field_name = ast->u.field_access.field_name;
                int guard_name_len = strlen(var_name) + strlen(field_name) + 2;
                char* guard_name = (char*)malloc(guard_name_len);
                snprintf(guard_name, guard_name_len, "%s.%s", var_name, field_name);
                Symbol* guard_sym = scope_resolve(s->current, guard_name);
                free(guard_name);
                if (guard_sym && guard_sym->type) {
                    result = type_copy(guard_sym->type);
                    if (obj_type) type_free(obj_type);
                    break;
                }
            }

            // 使用统一的字段类型推断
            if (obj_type) {
                const char* field_name = ast->u.field_access.field_name;
                result = infer_field_type(s, obj_type, field_name, &ast->u.field_access.field_index);

                // ★ pri：私有字段检查**不在这里**（2026-11-08 统一）
                //   此前这里查一遍、visit_field_access 再查一遍 ⇒ 同一次访问报两次
                //   （输出里带「(重复 2 次)」✗）。现在统一由 pri_check_field_access 在
                //   visit_field_access / 赋值 / 下标各**唯一入口**上报，且能报在使用处 ✓

                // struct 类型：infer_field_type 可能未找到，尝试从变量符号回退查找
                if (!result && obj_type->kind == TYPE_STRUCT && ast->u.field_access.obj->kind == AST_VAR) {
                    const char* var_name = ast->u.field_access.obj->u.var.name;
                    Symbol* var_sym = scope_resolve(s->current, var_name);
                    if (var_sym && var_sym->struct_field_count > 0) {
                        for (int i = 0; i < var_sym->struct_field_count; i++) {
                            if (strcmp(var_sym->struct_field_names[i], field_name) == 0) {
                                result = type_copy(var_sym->struct_field_types[i]);
                                ast->u.field_access.field_index = i;
                                break;
                            }
                        }
                    }
                }
                // cstruct 类型：infer_field_type 可能未找到，尝试从变量符号回退查找
                if (!result && obj_type->kind == TYPE_CSTRUCT && ast->u.field_access.field_index < 0 && ast->u.field_access.obj->kind == AST_VAR) {
                    const char* var_name = ast->u.field_access.obj->u.var.name;
                    Symbol* var_sym = scope_resolve(s->current, var_name);
                    if (var_sym && var_sym->struct_field_count > 0) {
                        for (int i = 0; i < var_sym->struct_field_count; i++) {
                            if (strcmp(var_sym->struct_field_names[i], field_name) == 0) {
                                result = type_copy(var_sym->struct_field_types[i]);
                                TypeKind leno_kind = c_layout_type_to_leno(result->kind);
                                if (leno_kind != result->kind) {
                                    result->kind = leno_kind;
                                }
                                ast->u.field_access.field_index = i;
                                break;
                            }
                        }
                    }
                }
                // ★ 成员方法当函数值（2026-10-28，§3）：既不是字段、也不是上面的回退命中
                //   ⇒ 再看是不是本 struct 的方法（`h.track_row_like` 这条显式写法走这里）。
                //   类型 = 不含 self 的函数签名；`field_index` 保持 -1 ⇒ codegen 发通用 OP_INDEX
                //   ⇒ 运行期拿到已绑定接收者的 bound closure ✓
                if (!result && obj_type->kind == TYPE_STRUCT && obj_type->struct_name) {
                    result = infer_method_value_type(s, obj_type->struct_name, field_name);
                }
            }

            if (!result) result = type_new(TYPE_ANY);
            if (obj_type) type_free(obj_type);
            // 修正：如果字段类型被误推断为 struct 但实际是 face，修正为 face
            fix_struct_to_face(result);
            break;
        }
        case AST_ADDRESS_OF: {
            // &expr 取地址，结果类型为 TYPE_PTR
            // 尝试推断 element_type：如果操作数是 cstruct 字段访问，取字段类型
            result = type_new(TYPE_PTR);
            if (ast->u.address_of.operand && ast->u.address_of.operand->kind == AST_FIELD_ACCESS) {
                Ast* fa = ast->u.address_of.operand;
                TypeInfo* field_type = infer_expr_type(s, fa);
                if (field_type) {
                    result->element_type = field_type;  // 转移所有权，不 type_free
                }
            }
            break;
        }
        case AST_FUNC_DEF: {
            // 匿名函数表达式：根据返回类型注解构建函数类型
            TypeInfo* return_type;
            if (ast->u.func.return_type && ast->u.func.return_type->kind != TYPE_INFER) {
                return_type = type_copy(ast->u.func.return_type);
            } else {
                // 无显式返回类型注解 ⇒ **按函数体推断**（深扫，含嵌套分支里的 return ✓）
                //   ★ 2026-09-30 修正：推不出（函数体里没有任何"带值 return"）时按 **void** 处理。
                //     以前回落 `TYPE_ANY` ✗ ⇒ 回调字面量被当成 `func():any`，而 `func():void`
                //     形参/变量是 `TYPE_NULL` ⇒ `type_equals` 两侧都非空时走严格比 ⇒ 不相等 ⇒
                //     `func():void f = func() { ... }` 编译期报"声明类型与初始化值类型不匹配" ✗
                //     （实测：`Button.on_click(func(){...})` 这类日常回调最常踩；当时只能绕成
                //      `func():any f = func(){...}` 再包一层字面量喂进去 ✗）
                //   ⚠ 这不等于"宽松放行"：`func():int f = func() { }` 照样报错（void ≠ int ✓）
                TypeInfo* inferred = infer_return_type_from_body(s, ast->u.func.body);
                return_type = inferred ? inferred : type_new(TYPE_NULL);
            }
            
            // 构建参数类型数组
            TypeInfo** param_types = NULL;
            if (ast->u.func.pcnt > 0) {
                param_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * ast->u.func.pcnt);
                for (int i = 0; i < ast->u.func.pcnt; i++) {
                    if (ast->u.func.param_types && ast->u.func.param_types[i]) {
                        param_types[i] = type_copy(ast->u.func.param_types[i]);
                    } else {
                        param_types[i] = type_new(TYPE_ANY);
                    }
                }
            }
            
            result = type_function(return_type, param_types, ast->u.func.pcnt);
            // type_function 深拷贝参数表 ⇒ 自己这份（含每个元素）必须释放
            if (param_types) {
                for (int i = 0; i < ast->u.func.pcnt; i++) type_free(param_types[i]);
                free(param_types);
            }
            break;
        }
        case AST_CLIB_DEF:
        default:
            result = type_new(TYPE_ANY);
            break;
    }
    
    // 缓存推断结果（简单类型直接缓存，复杂类型不缓存以避免内存问题）
    if (result && ast->kind != AST_CALL && ast->kind != AST_INDEX && ast->kind != AST_SLICE) {
        ast->cached_type = type_copy(result);
    }

    return result;
}
