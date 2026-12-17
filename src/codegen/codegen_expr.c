// ============================================================================
// 寄存器式 codegen：表达式生成
// 核心接口：gen_expr_to(gen, ast, dst) → 结果写入 R[dst]
//           gen_expr(gen, ast) → 借临时寄存器，返回寄存器号
// ============================================================================

#include "codegen.h"
#include "include/leno_dce.h"

// 前向声明（语句相关，定义在 codegen_stmt.c）
extern void gen_default_value(CodeGen* gen, Ast* default_expr);
// 语义侧：按别名查导入模块信息（跨模块调用的默认参数补齐要用，见 gen_module_call）
extern ImportedModuleInfo* find_imported_module(Semantic* s, const char* alias);

// maths.* 纯数值函数的编译期内联（定义在本文件 gen_module_call_prep 之前）
static int try_gen_maths_fast(CodeGen* gen, Ast* ast, int dst);

// ============================================================================
// 从"默认参数文本"求值到 R[dst]
// ----------------------------------------------------------------------------
// 跨模块调用专用：被调函数的 AST 在**另一个模块**里，本模块只有符号表里记的
// `param_default_texts`（源码文本），所以只能按字面量解析（口径沿用原栈式的
// gen_default_value_from_text —— 栈式已弃用，此处只作来源注记）：数字 / "字符串"
//（含转义）/ true / false / null。
// 认不出的（常量表达式、别的模块的标识符…）退回 null —— 跨模块拿不到求值环境；
// 至少不会往实参寄存器里塞垃圾。
// ============================================================================
static void gen_default_value_from_text_to(CodeGen* gen, int dst, const char* text, int line) {
    if (!text) { emit_loadnil_to(gen, dst, line); return; }
    while (*text == ' ' || *text == '\t' || *text == '\n' || *text == '\r') text++;
    if (!*text) { emit_loadnil_to(gen, dst, line); return; }

    if (strcmp(text, "null") == 0)  { emit_loadnil_to(gen, dst, line); return; }
    if (strcmp(text, "true") == 0)  { emit_loadtrue_to(gen, dst, line); return; }
    if (strcmp(text, "false") == 0) { emit_loadfalse_to(gen, dst, line); return; }

    // 字符串字面量（文本自带引号）
    size_t tlen = strlen(text);
    if (text[0] == '"' && tlen >= 2 && text[tlen - 1] == '"') {
        char* buf = (char*)malloc(tlen);   // 反转义只会变短
        if (!buf) { emit_loadnil_to(gen, dst, line); return; }
        int bi = 0;
        for (size_t i = 1; i + 1 < tlen; i++) {
            char ch = text[i];
            if (ch == '\\' && i + 2 < tlen) {
                char nx = text[++i];
                switch (nx) {
                    case 'n':  buf[bi++] = '\n'; break;
                    case 't':  buf[bi++] = '\t'; break;
                    case 'r':  buf[bi++] = '\r'; break;
                    case '"':  buf[bi++] = '"';  break;
                    case '\\': buf[bi++] = '\\'; break;
                    default:   buf[bi++] = nx;   break;
                }
            } else {
                buf[bi++] = ch;
            }
        }
        ObjString* s = str_copy(buf, bi);
        free(buf);
        emit_loadk_to(gen, dst, make_constant(gen, val_obj((Object*)s)), line);
        return;
    }

    // 数字（带符号/小数/科学计数）
    char* endp = NULL;
    double d = strtod(text, &endp);
    if (endp && endp != text) {
        int is_float = (strchr(text, '.') != NULL || strchr(text, 'e') != NULL ||
                        strchr(text, 'E') != NULL);
        Value v = is_float ? val_float(d) : val_int((int64_t)d);
        emit_loadk_to(gen, dst, make_constant(gen, v), line);
        return;
    }
    emit_loadnil_to(gen, dst, line);
}

// ============================================================================
// 泛型实参 → **递归类型规格**（type spec）
// ----------------------------------------------------------------------------
// 背景：紧凑指令只带得动**一个** TypeKind（"元素类型"那一字节）⇒ `Dict[K,V]` 的 K/V
//   没有通道、`Array[Array[int]]` 只能看一层、`Array[Rect]` 丢掉 struct 名字。
//   带实参的类型改走 OP_TYPE_CHECK_SPEC / OP_AS_CAST_SPEC：把整棵类型树写进指令尾随
//   字节（格式见 leno_vm.h 的 OP_TYPE_CHECK_SPEC 说明；长度由 vm.c 的 type_spec_size 算）。
// 判据（type_needs_spec）：**泛型实参带约束**或**目标类型是函数**时才走规格版 ——
//   `Array[int]` / `Dict[string,string]` / `Array[Array[int]]` / `Array[Rect]` / `Ptr[u8]` /
//   `func(int):void`… 走规格版；裸 `Array` / `Dict` / `Ptr` 与带名字的 struct·face·enum
//   **顶层**仍走紧凑版 ⇒ 热路径（`case is Rect` 之类）与旧版**逐字节一致**，零额外开销。
//   `Array[any]` / `Dict[any,any]` 的实参没有约束 ⇒ 同样走紧凑版（语义等价且更省）。
// ⚠ **格式的唯一认知在读侧**（vm.c 的 type_spec_size_impl / type_spec_verify /
//   type_spec_render 共用同一次遍历）。这里只是**写侧**，每发完一条规格都会调
//   `type_spec_verify` 自检（见 emit_type_spec_op）⇒ 两侧一旦不一致，编译当场报内部错误，
//   不会拖到运行期变成"内存反序列化失败(6)"。2026-11-17 之前这里有"三处必须同构"的说法，
//   而校验器确实藏了第三份实现（加 TYPE_FUNCTION 时漏改）⇒ 已收敛。
// ============================================================================

// 该类型作为**嵌套成员**时是否带来约束（ANY/UNKNOWN/INFER = "没有要求"）
static int type_is_constraining(TypeInfo* t) {
    if (!t) return 0;
    if (t->kind == TYPE_ANY || t->kind == TYPE_UNKNOWN || t->kind == TYPE_INFER) return 0;
    return 1;
}

// 顶层类型是否需要"规格版"指令（即：泛型实参是否带约束）
static int type_needs_spec(TypeInfo* t) {
    if (!t) return 0;
    switch (t->kind) {
        // ★ 2026-11-17（F1 第二步）：函数类型的 `as` / `is` 一律走规格版 —— 形参**类型**
        //   才带得动（紧凑版只有一个 C 字节，装不下签名）。
        //   裸 `func`（无返回类型、无形参表）也走规格版，用 "255 = 不校验" 表达"任意函数"。
        case TYPE_FUNCTION:
            return 1;
        case TYPE_ARRAY:
            return type_is_constraining(t->element_type);
        case TYPE_DICT:
            return type_is_constraining(t->key_type) || type_is_constraining(t->value_type);
        case TYPE_PTR_GENERIC:
            return type_is_constraining(t->element_type);
        default:
            return 0;
    }
}

// 写出一棵类型规格（递归）
static void emit_type_spec(CodeGen* gen, TypeInfo* t, int line) {
    TypeKind kind = t ? t->kind : TYPE_ANY;
    // UNKNOWN / INFER 归一为 ANY（"无约束"，与 VM 侧 value_matches_kind 的放行口径一致）
    if (kind == TYPE_UNKNOWN || kind == TYPE_INFER) kind = TYPE_ANY;

    chunk_write(gen->chunk, (uint8_t)kind, line);

    if (kind == TYPE_STRUCT || kind == TYPE_FACE || kind == TYPE_ENUM) {
        const char* nm = (t && t->struct_name) ? t->struct_name : "";
        int nc = make_constant(gen, val_obj((Object*)str_copy(nm, (int)strlen(nm))));
        chunk_write(gen->chunk, (uint8_t)((nc >> 8) & 0xFF), line);
        chunk_write(gen->chunk, (uint8_t)(nc & 0xFF), line);
    } else if (kind == TYPE_ARRAY) {
        emit_type_spec(gen, t ? t->element_type : NULL, line);
    } else if (kind == TYPE_DICT) {
        emit_type_spec(gen, t ? t->key_type : NULL, line);     // K
        emit_type_spec(gen, t ? t->value_type : NULL, line);   // V（紧跟 K）
    } else if (kind == TYPE_PTR_GENERIC) {
        emit_type_spec(gen, t ? t->element_type : NULL, line);
    } else if (kind == TYPE_FUNCTION) {
        // ★ 2026-11-17（F1 第二步）：函数签名规格 —— 形参个数(u8) + 每个形参的类型规格 + 返回类型规格。
        //   255 = **不校验形参**（裸 `func` / 形参超过 254 个）：此时不写任何形参规格，
        //   紧接着写返回类型规格 ⇒ 长度仍然自定界（读侧同源，见 vm.c 的 type_spec_size_impl）。
        //   返回类型：`func():void` 是 TYPE_NULL，无标注（`func()`）是 NULL ⇒ 归一成 ANY（不校验）。
        int pc = 0;
        int bare = 1;
        if (t) {
            if (t->param_types && t->param_count > 0) { pc = t->param_count; bare = 0; }
            if (t->return_type) bare = 0;
        }
        if (bare || pc > 254) pc = 255;
        chunk_write(gen->chunk, (uint8_t)pc, line);
        if (pc != 255) {
            for (int i = 0; i < pc; i++) emit_type_spec(gen, t->param_types[i], line);
        }
        emit_type_spec(gen, t ? t->return_type : NULL, line);
    }
}

// 发射"规格版"指令：4 字节头（B/C 保留 0）+ 类型规格
//   （非 static：`emit_decl_runtime_type` 也要用它发 OP_SET_PTR_SPEC，见 codegen_stmt.c）
void emit_type_spec_op(CodeGen* gen, OpCode op, int reg, TypeInfo* t, int line) {
    reg_encode_iABC(gen->chunk, op, reg, 0, 0, line);
    int spec_start = gen->chunk->len;
    emit_type_spec(gen, t, line);
    // ★ 2026-11-17（单源化自检）：**发射端写完就让读侧校验一遍**。
    //   为什么：规格是自定界的变长尾随字节，写错一个字节不会当场报错 —— 而是运行期把签名/
    //   元素类型当成下一条指令（"内存反序列化失败(6)"，`--check` 却是绿的 ✗）。
    //   历史上发射端/执行端/校验器各有一份格式认知，2026-11-17 加 TYPE_FUNCTION 时校验器那份
    //   漏改 ⇒ 合法字节码被判损坏。现在读侧只有 vm.c 一处，这里再兜一道"两侧是否一致"。
    int wrote = gen->chunk->len - spec_start;
    int read_back = type_spec_verify(gen->chunk->code + spec_start,
                                     gen->chunk->code + gen->chunk->len,
                                     gen->chunk);
    if (read_back <= 0 || read_back != wrote) {
        error_add_at_fmt(ERR_SEMANTIC, line, 1,
            "内部错误：类型规格自检失败（写入 %d 字节，校验器读出 %d 字节）"
            "—— codegen 与 vm.c 的规格格式不一致，请同时修改两处",
            wrote, read_back);
    }
}

// ★ 2026-11-15：只写规格本身（不带指令头）。OP_STRUCT_DEF 的 ARRAY/DICT 字段用，
//   让运行时拿到**完整声明类型树**（容器套容器）；格式与上面同一份实现，读取侧长度用
//   vm.c 的 type_spec_size（自定界）⇒ 不会出现"第二份格式认知"。
void cg_emit_type_spec(CodeGen* gen, TypeInfo* t, int line) {
    emit_type_spec(gen, t, line);
}

// Ptr[T] 的元素类型标注 —— **唯一发射点**（var_decl / 变量赋值 / 字段 / 返回 / 实参都走它）。
//   标量元素 → OP_SET_PTR_ELEM_TYPE（紧凑：一个 TypeKind，既有字节码不变）
//   复合元素 → OP_SET_PTR_SPEC（带完整类型子树：`Ptr[Ptr[u8]]` 的第二层要留住）
// `Ptr[T][i]` / `p[i] = v` 的特化指令选择（元素宽度在**编译期**就定死）。
//   只给真正常见的三类开特化：f32（顶点/坐标）、i32/int（C 的 int 数组）、u8（字节/像素）。
//   其余（f64/u16/i64…）继续走通用 OP_INDEX 的内联快路径 —— 那条也不慢，且不用吃 opcode 预算。
OpCode ptr_index_op_for_kind(TypeKind elem) {
    switch (elem) {
        case TYPE_F32:                                return OP_INDEX_PTR_F32;
        case TYPE_I32: case TYPE_INT:                 return OP_INDEX_PTR_I32;
        case TYPE_U8:                                 return OP_INDEX_PTR_U8;
        default:                                      return (OpCode)-1;
    }
}

OpCode ptr_index_set_op_for_kind(TypeKind elem) {
    switch (elem) {
        case TYPE_F32:                                return OP_INDEX_SET_PTR_F32;
        case TYPE_I32: case TYPE_INT:                 return OP_INDEX_SET_PTR_I32;
        case TYPE_U8:                                 return OP_INDEX_SET_PTR_U8;
        default:                                      return (OpCode)-1;
    }
}

void emit_ptr_elem_annotation(CodeGen* gen, int reg, TypeInfo* elem, int line) {
    if (!elem) return;
    // 元素是 **cstruct**：名字要在 VM 侧解析成 ObjCStructDef（ffi.read_at 没有 chunk
    // 上下文，算不了元素大小）⇒ 走专门的 OP_SET_PTR_CDEF（iABx + 名字常量）。
    if (elem->kind == TYPE_CSTRUCT && elem->struct_name) {
        int nc = make_constant(gen, val_obj((Object*)str_copy(elem->struct_name,
                                                             (int)strlen(elem->struct_name))));
        emit_reg_iABx(gen, OP_SET_PTR_CDEF, reg, nc, line);
        return;
    }
    // `Ptr[Ptr[cstruct]]`：一条指令同时记下"元素是指针" + 内层 cstruct 定义
    if (elem->kind == TYPE_PTR_GENERIC && elem->element_type &&
        elem->element_type->kind == TYPE_CSTRUCT && elem->element_type->struct_name) {
        const char* nm = elem->element_type->struct_name;
        int nc = make_constant(gen, val_obj((Object*)str_copy(nm, (int)strlen(nm))));
        emit_reg_iABx(gen, OP_SET_PTR_INNER_CDEF, reg, nc, line);
        return;
    }
    int composite = (elem->kind == TYPE_PTR_GENERIC || elem->kind == TYPE_ARRAY ||
                     elem->kind == TYPE_DICT || elem->kind == TYPE_STRUCT ||
                     elem->kind == TYPE_FACE || elem->kind == TYPE_ENUM);
    if (composite) {
        emit_type_spec_op(gen, OP_SET_PTR_SPEC, reg, elem, line);
    } else {
        reg_encode_iABC(gen->chunk, OP_SET_PTR_ELEM_TYPE, reg, (int)elem->kind, 0, line);
    }
}

// ============================================================================
// 类型检查 / 安全转换（就地作用于 R[reg]）
//   需要名字的类别（struct/face/enum、struct/face/cstruct）在指令后附 2 字节名字常量
// ============================================================================
static void emit_type_op(CodeGen* gen, OpCode op, int reg, TypeInfo* t, int with_enum, int line) {
    TypeKind kind = t ? t->kind : TYPE_ANY;
    TypeKind elem = (t && t->element_type) ? t->element_type->kind : TYPE_ANY;

    // ★ 2026-11-17（F1 第二步）：函数类型走**规格版**（下面 type_needs_spec 那一支），
    //   签名（形参类型）随指令尾随字节走；紧凑版不再承载函数签名 ⇒ 这里不做特殊处理。
    if (type_needs_spec(t)) {
        emit_type_spec_op(gen, (op == OP_TYPE_CHECK) ? OP_TYPE_CHECK_SPEC : OP_AS_CAST_SPEC,
                          reg, t, line);
        return;
    }

    int need_name = 0;
    if (op == OP_TYPE_CHECK) {
        need_name = (kind == TYPE_STRUCT || kind == TYPE_FACE || kind == TYPE_ENUM);
    } else {
        need_name = (kind == TYPE_STRUCT || kind == TYPE_FACE || kind == TYPE_CSTRUCT);
    }
    (void)with_enum;

    if (need_name) {
        const char* nm = (t && t->struct_name) ? t->struct_name : "";
        int nc = make_constant(gen, val_obj((Object*)str_copy(nm, (int)strlen(nm))));
        reg_encode_iABC(gen->chunk, op, reg, kind, elem, line);
        chunk_write(gen->chunk, (uint8_t)((nc >> 8) & 0xFF), line);
        chunk_write(gen->chunk, (uint8_t)(nc & 0xFF), line);
    } else {
        reg_encode_iABC(gen->chunk, op, reg, kind, elem, line);
    }
}

void emit_type_check_to(CodeGen* gen, int reg, TypeInfo* t, int line) {
    emit_type_op(gen, OP_TYPE_CHECK, reg, t, 1, line);
}

void emit_as_cast_to(CodeGen* gen, int reg, TypeInfo* t, int line) {
    emit_type_op(gen, OP_AS_CAST, reg, t, 0, line);
}

// ============================================================================
// 表达式入口
// ============================================================================

// ============================================================================
// 「比较 + 条件跳转」融合（T10-①）
// ----------------------------------------------------------------------------
// `if x <= 1 {` / `while i < n {` 原先要两条指令：`*_INT[_IMM]` 比较 + `JMP_IF_FALSE`。
// 这里在**条件位置**直接把比较合进跳转（与栈式 codegen 的 try_emit_cmpjmp 对齐）：
// 省掉的是一条 OP_JMP_IF_FALSE 的**派发**（取指 + 行号写回 + 间接跳转），
// 而且不占结果寄存器（原路径要先算进一个临时寄存器）。
// 只处理**有序比较**（< <= > >=）且满足：
//   ① 两侧静态类型都是 int —— 与 `*_INT / *_INT_IMM` 的发射条件完全一致，
//      所以语义等价（int 快路径只排除 null、不做类型检查，见 VM 侧说明）；
//   ② 两侧操作数都"能落进一个寄存器"：普通局部变量/参数直接用它自己的寄存器
//      （SYM_LOCAL / SYM_PARAM ⇒ 就是寄存器 R[index]；upvalue / 全局 / 模块、
//      以及下标 `arr[j]`、字段、算术子表达式这类**非变量形态**由 gen_expr 求值到
//      临时寄存器后再让融合指令读它 —— ⑤-ad 放宽，见下面的实现说明）；
//   ③ 右操作数是 int 字面量（∈[-128,127] ⇒ int8 立即数形式，省掉装寄存器那条 LOADI）。
// 成功返回跳转偏移的回填位置（供 patch_jmp 用），失败返回 -1（调用方走原路径）。
int try_emit_cmpjmp(CodeGen* gen, Ast* cond, int want_true, int line) {
    // 诊断 / 基准开关：`LENO_NO_CMPJMP=1` 关掉融合 —— **同一份二进制**里就能做 A/B，
    // 不必重新构建两次（跨构建比较会被机器频率漂移污染，实测被误导过一次）。
    // 与栈式的 `LENO_NO_CMPJMP` 同名同义（见其 codegen_stmt.c 的 try_emit_cmpjmp）。
    static int disabled = -1;
    if (disabled < 0) disabled = getenv("LENO_NO_CMPJMP") ? 1 : 0;
    if (disabled) return -1;


    if (!cond || cond->kind != AST_BINOP) return -1;
    Ast* l = cond->u.binop.l;
    Ast* r = cond->u.binop.r;
    if (!l || !r) return -1;
    if (!l->cached_type || !r->cached_type) return -1;
    if (l->cached_type->kind != TYPE_INT || r->cached_type->kind != TYPE_INT) return -1;

    OpCode op;
    switch (cond->u.binop.op) {
        case TOK_LT: op = OP_CMPJMP_LT; break;
        case TOK_LE: op = OP_CMPJMP_LE; break;
        case TOK_GT: op = OP_CMPJMP_GT; break;
        case TOK_GE: op = OP_CMPJMP_GE; break;
        // T31：`==` / `!=` 也进融合族 —— 与上面四条**同判据**（本函数开头已确认两侧
        //   cached_type 都是 TYPE_INT ⇒ 不可能是 null ⇒ 融合指令的语义与 OP_EQ_INT 等价 ✓）。
        //   `!=` 只是把极性位翻过来，**不需要新 opcode** ✓
        //   动机（dump 实证的不对称）：`if i < 500` 2 条，而 `if i == 500` 3 条 ✗
        case TOK_EQEQ: op = OP_CMPJMP_EQ; break;
        case TOK_NEQ:  op = OP_CMPJMP_EQ; want_true = !want_true; break;
        default: return -1;
    }


    // 左操作数：普通局部变量 / 参数 ⇒ 直接用它的寄存器（既有快路，一个寄存器都不分配）。
    //   ★ ⑤-ad 放宽：其余形态（下标 `arr[j]`、字段访问、`right-left` 这类算术子表达式、
    //     upvalue / 全局…）**按原路径求值到一个临时寄存器**，再让融合指令读它 ——
    //     该有的求值指令一条不少，省掉的正是"比较结果写回寄存器 + OP_JMP_IF_FALSE"。
    //   放宽的合法性来自判据 ①：两侧静态类型都是 int ⇒ 原路径一定会发 `*_INT[_IMM]`，
    //   而 `OP_CMPJMP_*` 与它的运行期语义逐条等价（都只排除 null、都不做类型检查）。
    //   实测（⑤-ad）：分区内层 `while a[i] < pivot` 由 4 条/轮降到 3 条/轮。
    //   注意求值顺序仍是"先左后右"，与 gen_binop 的通用路径一致（下标求值有越界检查，
    //   顺序不能换）。
    int a = -1;
    int a_is_temp = 0;
    if (l->kind == AST_VAR) {
        SymRef* lref = &l->u.var.ref;
        if ((lref->kind == SYM_LOCAL || lref->kind == SYM_PARAM) && lref->index >= 0) {
            a = lref->index;
        }
    }
    if (a < 0) {
        a = gen_expr(gen, l);
        a_is_temp = 1;
    }

    // 右操作数：int 字面量（立即数形式，省掉把常量装进寄存器的那条 LOADI）；
    //   超出 int8 的整数字面量**不再回退**，落到下面按普通表达式装进临时寄存器
    //   （与原来的"LOADI + *_INT"相比少一条 JMP_IF_FALSE，语义不变）。
    int b = 0;
    int b_is_temp = 0;
    int b_is_imm = 0;
    int b_ready = 0;
    if (r->kind == AST_NUM && !r->u.num.is_float && !r->u.num.is_bigint) {
        double dv = r->u.num.value;
        // T32：立即数上限从 int8 放宽到 **int16**（立即数改放在第二个 4 字节字的后 2 字节，
        //   见 04_compare_bit_cast.inc 的说明）⇒ `== 500`、`< 40000` 这类也能单条搞定 ✓
        if (dv >= -32768.0 && dv <= 32767.0) {
            b = (int)dv;
            b_is_imm = 1;
            b_ready = 1;
        }
    }

    // 右操作数：另一个局部变量 / 参数（寄存器形式）
    if (!b_ready && r->kind == AST_VAR) {
        SymRef* rref = &r->u.var.ref;
        if ((rref->kind == SYM_LOCAL || rref->kind == SYM_PARAM) && rref->index >= 0) {
            b = rref->index;
            b_ready = 1;
        }
    }
    // 其余形态（含 upvalue/全局、下标、字段…）：同左操作数，求值到临时寄存器
    if (!b_ready) {
        b = gen_expr(gen, r);
        b_is_temp = 1;
    }

    int pos = emit_cmpjmp(gen, op, a, b, b_is_imm, want_true, line);
    // 求值用的临时寄存器用完即还（融合指令已发出，运行期先于任何复用者读到它们）
    if (b_is_temp) reg_free(gen, b);
    if (a_is_temp) reg_free(gen, a);
    return pos;
}

// ============================================================================
// 「and 链」条件的逐侧融合（⑤-ae）
// ----------------------------------------------------------------------------
// `while j >= left and arr[j] > key {` 这类条件原先被当作**值表达式**求值：gen_binop 的
// 短路生成把整条链算进一个 bool 临时寄存器（每侧一条自己的 `比较 + JMP_IF_FALSE`），
// 链尾再跟一条 `JMP_IF_FALSE` 决定分支 —— 2 侧的链一共 3 条跳转，其中 2 条是白付的。
// 这里改成**逐侧**发"假则跳"：每侧的比较直接融进它自己的跳转（复用 ⑤-ad 放宽后的
// try_emit_cmpjmp ⇒ 下标/算术操作数也能融合），假标签就是链尾那条跳转的目标，
// 于是每侧那条 JMP 与链尾那条 JMP 一起消失（整条指令削减，唯一被证明有效的杠杆）。
// 语义与原短路形态**逐条等价**：
//   · 任一侧为假 ⇒ 后面各侧**不再求值**（跳转跨过它们），与 `&&` 短路完全一致；
//   · 求值顺序仍是"先左后右"（摊平后按求值顺序发指令）；
//   · 侧条件不是"两侧静态 int 的有序比较"（如 `p and q` 这种真值判断、`or` 子链）时，
//     该侧退回 `gen_expr + JMP_IF_FALSE`，指令数与原来相同（不亏）。
// 只在条件位置用（if / while 入口 / while 回边），跳转回填由 codegen_stmt.c 负责。
// ============================================================================

// 把 and 链摊平成**求值顺序**的侧列表（`(a and b) and c` 与 `a and (b and c)` 都给 a,b,c）。
// 纯 AST 遍历、不发任何指令；成功返回侧数，结构异常或超过 max 返回 0。
static int flatten_and_sides(Ast* cond, Ast** sides, int max) {
    if (max < 1) return 0;
    if (!cond || cond->kind != AST_BINOP || cond->u.binop.op != TOK_AND) {
        sides[0] = cond;
        return 1;
    }
    Ast* l = cond->u.binop.l;
    Ast* r = cond->u.binop.r;
    if (!l || !r) return 0;
    int n = flatten_and_sides(l, sides, max);
    if (n == 0 || n >= max) return 0;
    int m = flatten_and_sides(r, sides + n, max - n);
    if (m == 0) return 0;
    return n + m;
}

int gen_and_cond_jumps(CodeGen* gen, Ast* cond, int want_true, int* pos, int line) {
    // 不是 and 链 ⇒ 不处理（单侧条件由 try_emit_cmpjmp 那条路管）
    if (!cond || cond->kind != AST_BINOP || cond->u.binop.op != TOK_AND) return 0;
    // ⚠ 先摊平、后发指令：侧数超上限在这里就返回 0，**不会**留下半截字节码
    //   （否则调用方回退到原路径时会重复发出整条链）
    Ast* sides[MAX_COND_JUMPS];
    int n = flatten_and_sides(cond, sides, MAX_COND_JUMPS);
    if (n < 2) return 0;

    for (int i = 0; i < n; i++) {
        // want_true = 1（while 回边）：只让**最后一侧**"真则跳回循环体"，其余各侧"假则跳出"；
        // want_true = 0（if / while 入口）：全部"假则跳假标签"。
        int want = (want_true && i == n - 1) ? 1 : 0;
        int p = try_emit_cmpjmp(gen, sides[i], want, line);
        if (p < 0) {
            int r = gen_expr(gen, sides[i]);
            p = want ? emit_jmp_if_true(gen, r, line) : emit_jmp_if_false(gen, r, line);
            reg_free(gen, r);
        }
        pos[i] = p;
    }
    return n;
}

// ============================================================================
// 语句位置的 `arr.add(x)`（T10-②）
// ----------------------------------------------------------------------------
// 作为**独立语句**时结果没人要：通用路径要 `MOV 接收者 + GET_METHOD + CALL`，
// 表达式位置的融合还要多一次"把新长度搬回 dst"的 MOV。这里直接发
// `OP_ARRAY_APPEND(..., need_result=0)` —— 既不写回长度也不搬寄存器（VM 侧按 C 位跳过
// 写回），等价于栈式的 `OP_ARRAY_APPEND_NOPUSH`，而且不必新增 opcode。
// 只处理本引擎 `a.add(x)` 的两种 AST 形态（与 gen_method_call 的两个调用点同源）：
//   AST_CALL + callee = AST_FIELD_ACCESS（字段名 "add"）
//   AST_CALL + callee = AST_INDEX（字符串下标 "add"）
// 且接收者静态类型必须是数组、实参恰 1 个；否则返回 0，交回原路径（语义不变）。
int try_emit_stmt_array_add(CodeGen* gen, Ast* e) {
    if (!e || e->kind != AST_CALL) return 0;
    Ast* callee = e->u.call.callee;
    if (!callee || e->u.call.args.count != 1) return 0;
    Ast* obj = NULL;
    if (callee->kind == AST_FIELD_ACCESS) {
        const char* nm = callee->u.field_access.field_name;
        if (!nm || strcmp(nm, "add") != 0) return 0;
        obj = callee->u.field_access.obj;
    } else if (callee->kind == AST_INDEX && callee->u.index.index &&
               callee->u.index.index->kind == AST_STRING) {
        const char* nm = callee->u.index.index->u.string.value;
        if (!nm || strcmp(nm, "add") != 0) return 0;
        obj = callee->u.index.obj;
    } else {
        return 0;
    }
    if (!obj) return 0;
    TypeInfo* rt = infer_expr_type(gen->sem, obj);
    int is_arr = (rt && rt->kind == TYPE_ARRAY);
    if (rt) type_free(rt);
    if (!is_arr) return 0;
    gen_array_add(gen, obj, e->u.call.args.items[0], 0, e->line);
    return 1;
}

int gen_expr(CodeGen* gen, Ast* ast) {
    int r = reg_alloc(gen);
    gen_expr_to(gen, ast, r);
    return r;
}

// ============================================================================
// 数组 / 字典字面量的生成（可带"声明元素类型"，逐元素做隐式加宽规范化）
// ----------------------------------------------------------------------------
// 大数组字面量的兜底路径（R[dst] = 空数组，再逐个 APPEND）为什么需要：
//   连号块（R[base+1 .. base+n] + NEWARRAY count）有两个硬上限 ——
//   ① count 只在 iABC 的 C 字段（8 位）：n ≥ 256 被截断成 n & 0xFF。
//      实测 `Array[int] SBOX = [256 项]` 得到一个 **空数组**，AES 用例里
//      `SBOX[t0]` 直接报「数组索引越界: 索引 207, 长度 0」；
//   ② 寄存器号是 8 位（MAX_REG = 256）：base + n 越过 255 时，后面的元素会被
//      截断写到**别的槽位**（静默踩变量，比报错更难查）。
//   增量路径只需 1 个临时寄存器、指令数与元素数同阶，任意长度都成立；
//   由于数组始终在 R[dst]（GC 可见的寄存器）里，也不必担心 GC 半成品。
//
// ★ 2026-12-04（压测）：`elem_type` 非空时（来自 `Array[int] a = [...]` 的**声明类型**），
//   每个元素按声明类型补 CAST。此前这条完全没有 ⇒ `Array[int] a = [true]` 里真的躺着
//   bool（静态类型却说是 int）：`print` 出 "true"、`a[0] > 0` 运行期报「不可比较」✗。
//   嵌套容器（`Array[Array[int]]`）会递归带类型。
// ============================================================================
static void gen_array_literal_ex(CodeGen* gen, Ast* ast, int dst, TypeInfo* elem_type);
static void gen_dict_literal_ex(CodeGen* gen, Ast* ast, int dst, TypeInfo* key_type, TypeInfo* val_type);

// 生成一个"带目标声明类型"的值：容器字面量递归带类型；标量按目标类型补 CAST
static void gen_typed_value_to(CodeGen* gen, Ast* item, int reg, TypeInfo* want, int line) {
    if (item && want) {
        if (want->kind == TYPE_ARRAY && item->kind == AST_ARRAY) {
            gen_array_literal_ex(gen, item, reg, want->element_type);
            return;
        }
        if (want->kind == TYPE_DICT && item->kind == AST_DICT) {
            gen_dict_literal_ex(gen, item, reg, want->key_type, want->value_type);
            return;
        }
    }
    gen_expr_to(gen, item, reg);
    if (want) cg_cast_value_to(gen, want->kind, item, reg, line);
}

static void gen_array_literal_ex(CodeGen* gen, Ast* ast, int dst, TypeInfo* elem_type) {
    int n = ast->u.array.count;
    if (n == 0) {
        reg_encode_iABC(gen->chunk, OP_NEWARRAY, dst, 0, 0, ast->line);
        return;
    }
    if (n > 255 || gen->next_reg + n + 1 > MAX_REG) {
        reg_encode_iABC(gen->chunk, OP_NEWARRAY, dst, 0, 0, ast->line);
        for (int i = 0; i < n; i++) {
            int r = reg_alloc(gen);
            gen_typed_value_to(gen, ast->u.array.items[i], r, elem_type, ast->line);
            // ARRAY_APPEND: 把 R[A] 追加到 R[B]；R[A] 会被写成长度（用完即弃，随即释放）
            reg_encode_iABC(gen->chunk, OP_ARRAY_APPEND, r, dst, 0, ast->line);
            reg_free(gen, r);
        }
        return;
    }
    int base = reg_alloc_block(gen, n + 1);
    for (int i = 0; i < n; i++) {
        gen_typed_value_to(gen, ast->u.array.items[i], base + 1 + i, elem_type, ast->line);
    }
    // NEWARRAY: R[A] = new array(R[A+1..A+C-1]), C = count
    reg_encode_iABC(gen->chunk, OP_NEWARRAY, base, 0, n, ast->line);
    if (base != dst) emit_mov(gen, dst, base, ast->line);
    reg_free_block(gen, base);
}

static void gen_dict_literal_ex(CodeGen* gen, Ast* ast, int dst, TypeInfo* key_type, TypeInfo* val_type) {
    int n = ast->u.dict.count;
    if (n == 0) {
        reg_encode_iABC(gen->chunk, OP_NEWDICT, dst, 0, 0, ast->line);
        return;
    }
    if (n > 255 || gen->next_reg + n * 2 + 1 > MAX_REG) {
        reg_encode_iABC(gen->chunk, OP_NEWDICT, dst, 0, 0, ast->line);
        for (int i = 0; i < n; i++) {
            int kreg = reg_alloc(gen);
            gen_typed_value_to(gen, ast->u.dict.entries[i].key, kreg, key_type, ast->line);
            int vreg = reg_alloc(gen);
            gen_typed_value_to(gen, ast->u.dict.entries[i].value, vreg, val_type, ast->line);
            // DICT_SET: R[B][R[C]] = R[A]
            reg_encode_iABC(gen->chunk, OP_DICT_SET, vreg, dst, kreg, ast->line);
            reg_free(gen, vreg);
            reg_free(gen, kreg);
        }
        return;
    }
    int base = reg_alloc_block(gen, n * 2 + 1);
    for (int i = 0; i < n; i++) {
        int kr = base + 1 + i * 2;
        int vr = base + 2 + i * 2;
        gen_typed_value_to(gen, ast->u.dict.entries[i].key, kr, key_type, ast->line);
        gen_typed_value_to(gen, ast->u.dict.entries[i].value, vr, val_type, ast->line);
    }
    reg_encode_iABC(gen->chunk, OP_NEWDICT, base, 0, n, ast->line);
    if (base != dst) emit_mov(gen, dst, base, ast->line);
    reg_free_block(gen, base);
}

// 公开：按声明类型生成初始化表达式（数组/字典字面量逐元素转换；其余照常）
void cg_gen_typed_initializer(CodeGen* gen, Ast* init, int dst, TypeInfo* vt) {
    if (vt && init) {
        if (vt->kind == TYPE_ARRAY && init->kind == AST_ARRAY) {
            gen_array_literal_ex(gen, init, dst, vt->element_type);
            return;
        }
        if (vt->kind == TYPE_DICT && init->kind == AST_DICT) {
            gen_dict_literal_ex(gen, init, dst, vt->key_type, vt->value_type);
            return;
        }
    }
    gen_expr_to(gen, init, dst);
}

void gen_expr_to(CodeGen* gen, Ast* ast, int dst) {
    if (!ast) {
        emit_loadnil_to(gen, dst, 0);
        return;
    }


    switch (ast->kind) {
        // --- 字面量 ---
        case AST_NUM:
            if (ast->u.num.is_bigint) {
                // BigInt：存常量表
                // TODO: bigint 字面量处理
                ObjBigInt* bi = bigint_from_string(ast->u.num.bigint_str);
                int idx = make_constant(gen, val_obj((Object*)bi));
                emit_loadk_to(gen, dst, idx, ast->line);
            } else if (ast->u.num.is_float) {
                int idx = make_constant(gen, val_float(ast->u.num.value));
                emit_loadk_to(gen, dst, idx, ast->line);
            } else {
                // 整数立即数：小数用 LOADI，大数用 LOADK
                int64_t v = (int64_t)ast->u.num.value;
                if (v >= -32767 && v <= 32767) {
                    emit_loadi_to(gen, dst, (int)v, ast->line);
                } else {
                    int idx = make_constant(gen, val_int(v));
                    emit_loadk_to(gen, dst, idx, ast->line);
                }
            }
            break;

        case AST_STRING:
        {
            ObjString* s = str_copy(ast->u.string.value, ast->u.string.len);
            int idx = make_constant(gen, val_obj((Object*)s));
            emit_loadk_to(gen, dst, idx, ast->line);
            break;
        }

        case AST_BOOL:
            if (ast->u.boolean) {
                emit_loadtrue_to(gen, dst, ast->line);
            } else {
                emit_loadfalse_to(gen, dst, ast->line);
            }
            break;

        case AST_NULL:
            emit_loadnil_to(gen, dst, ast->line);
            break;

        // --- 变量引用 ---
        // 符号解析结果由语义分析阶段写入 AST（u.var.ref），codegen 直接使用。
        // 不再用 scope_resolve(sem->current, name)：codegen 阶段 current 作用域
        // 已不对应声明点，而且语义阶段早有精确结果。
        case AST_VAR:
        {
            SymRef* ref = &ast->u.var.ref;
            if (!ref->name) {
                emit_loadnil_to(gen, dst, ast->line);
                break;
            }
            switch (ref->kind) {
                case SYM_LOCAL:
                case SYM_PARAM:
                    // 局部变量就是寄存器，直接 MOV
                    // ⚠ 先自检槽位号：kind 若被降级（模块变量 → SYM_LOCAL），下面的 MOV 会把
                    //   "模块槽位号"当寄存器号读 ⇒ 运行期报一个毫不相干的类型错误（见 cg_check_local_slot）
                    cg_check_local_slot(gen, ref, ast);
                    if (ref->index != dst) {
                        emit_mov(gen, dst, ref->index, ast->line);
                    }
                    break;
                case SYM_GLOBAL:
                    emit_getglobal_to(gen, dst, ref->index, ast->line);
                    break;
                case SYM_GLOBAL_FUNC:
                    emit_getglobalfunc_to(gen, dst, ref->index, ast->line);
                    break;
                case SYM_UPVALUE:
                    emit_getupval_to(gen, dst, ref->index, ast->line);
                    break;
                case SYM_MODULE:
                    // 模块变量：索引是 16 位 Bx（与 VM 的 READ_Bx 一致）
                    // DCE：模块槽位里放的是**函数**时（模块函数当值用）就是一次函数引用；
                    //   是普通变量时槽位表里没有 def ⇒ 自然什么都不命中（安全）
                    dce_note_slot_ref(ref->index);
                    reg_encode_iABx(gen->chunk, OP_GET_MODULE_VAR, dst, ref->index, ast->line);
                    break;
                case SYM_TYPE:
                case SYM_STRUCT:
                case SYM_ENUM:
                {
                    // 类型名作为值使用：加载类型名字符串常量。
                    // 枚举成员访问 `Color.RED` 就是靠它 —— 语义分析把它编译成
                    // obj["RED"]，obj 即这里的类型名字符串，运行期再查全局枚举表。
                    // 此前一律发 nil，于是 `Color.RED` 变成 nil["RED"]，整类枚举
                    // 测试失败。
                    // DCE：类型名当值使用 = 一次类型引用（名字通配的方法靠它过滤）
                    dce_note_type_ref(ref->name);
                    ObjString* tn = str_copy(ref->name, (int)strlen(ref->name));
                    int c = make_constant(gen, val_obj((Object*)tn));
                    emit_loadk_to(gen, dst, c, ast->line);
                    break;
                }
                case SYM_CSTRUCT:
                {
                    // cstruct 类型名 → 运行期 cstruct 定义对象（malloc/size/... 由它分发）
                    // 之前落进 default 发 nil，`TestColor.malloc()` 就变成 nil 上取方法 ✗
                    ObjString* tn = str_copy(ref->name, (int)strlen(ref->name));
                    int c = make_constant(gen, val_obj((Object*)tn));
                    reg_encode_iABx(gen->chunk, OP_GET_CSTRUCT_DEF, dst, c, ast->line);
                    break;
                }
                case SYM_NATIVE:
                case SYM_CLIB:
                case SYM_CFUNC:
                case SYM_FUNC_ALIAS:
                default:
                    // 其余（原生函数引用等）：作为值使用时是 null 占位
                    emit_loadnil_to(gen, dst, ast->line);
                    break;
            }
            break;
        }

        // --- 二元运算 ---
        case AST_BINOP:
            gen_binop(gen, ast, dst);
            break;

        // --- 一元运算 ---
        case AST_UNARY:
            gen_unary(gen, ast, dst);
            break;

        // --- 函数调用 ---
        case AST_CALL:
            gen_call(gen, ast, dst);
            break;

        // --- 匿名函数表达式（闭包工厂返回值等）：创建闭包写到 dst ---
        case AST_FUNC_DEF: {
            ObjFunction* fn = gen_func_proto(gen, ast);
            if (fn) {
                gen_func_closure(gen, ast, fn);
                // DCE：**匿名闭包的创建点就是它唯一的一次引用**（没有槽位、没有名字 ——
                //   赋值给变量/字段后再调用，静态追不到那个变量）。漏了这里 ⇒ 闭包被剪 ⇒
                //   调用处静默返回 null（实测 test_func_type_field / test_use_alias_dep）。
                dce_note_func_value(fn);
                int cidx = make_constant(gen, val_obj((Object*)fn));
                emit_closure_upvals(gen, dst, cidx, ast);
            } else {
                emit_loadnil_to(gen, dst, ast->line);
            }
            break;
        }

        // --- 索引访问 ---
        case AST_INDEX:
        {
            // ★ 对象/下标是**普通局部变量/参数**时不必搬进临时寄存器（与字段访问、右值直取同一手法：
            //   实测光线追踪 Phase A 的 `spheres[si]` 每轮白搬一次下标）。安全性：OP_INDEX 是
            //   "先读 R[B]、R[C]，再写 R[A]"，即使 dst 恰好是对象或下标自己（`x = a[x]`）也安全。
            Ast* iobj = ast->u.index.obj;
            Ast* iidx = ast->u.index.index;
            int obj_reg, idx_reg;
            int obj_is_temp = 1, idx_is_temp = 1;
            // ★ 2026-11-11（P0）：`a[i].x`（cstruct 数组 + 字面量字段名）融合成 **一条**指令。
            //   原先 = `a[i]`（OP_INDEX，每次 **gc_alloc 一个视图对象**）+ 字符串下标取字段
            //   （OP_INDEX 的 cstruct 分支，再做一次字段名比较）。实测 20 万顶点 × 4 字段
            //   **52 ms**，而手写 ffi.write_float 只要 9 ms ⇒「用连续 cstruct 数组代替手工偏移」
            //   反而慢 5.8 倍。根因与实测见 LenoDocsSrc/site/archive/密集数据与FFI能力评估_2026-11-11.html。
            //   ⚠ 必须放在**求值 obj_reg 之前**：obj_reg 一旦生成，视图分配就已经发生了。
            //   判据（任一不满足 ⇒ 走原路径，字节码与语义都不变）：
            //     ① 接收者是 AST_INDEX 且下标非字符串（`a[0]` / `a[i]`）
            //     ② `a[i]` 的静态类型是 cstruct，且 `a` 的静态类型也是 cstruct
            //        （malloc_array 返回 TYPE_CSTRUCT；单实例也是 TYPE_CSTRUCT ⇒ VM 侧再判型回退）
            //     ③ 字段名是字面量且能在 cstruct 定义里解析出字段索引
            if (iobj && iobj->kind == AST_INDEX && iidx && iidx->kind == AST_STRING &&
                iidx->u.string.value && iidx->u.string.value[0] &&
                iobj->u.index.obj && iobj->u.index.index &&
                iobj->u.index.index->kind != AST_STRING) {
                TypeInfo* et = infer_expr_type(gen->sem, iobj);
                TypeInfo* rt = infer_expr_type(gen->sem, iobj->u.index.obj);
                // ★ 2026-11-13：`Ptr[cstruct]` 也走这条融合指令（`p[i].x`）—— 明细见 VM 的
            //   OP_CSTRUCT_ARR_GETF 里那段说明；判据只是"接收者静态类型是 cstruct 或 Ptr[cstruct]"。
            int is_cs_arr = (et && et->kind == TYPE_CSTRUCT && rt &&
                             (rt->kind == TYPE_CSTRUCT ||
                              (rt->kind == TYPE_PTR_GENERIC && rt->element_type &&
                               rt->element_type->kind == TYPE_CSTRUCT)));
                int cs_fi = -1;
                if (is_cs_arr) {
                    TypeInfo* ft = infer_field_type(gen->sem, et, iidx->u.string.value, &cs_fi);
                    if (ft) type_free(ft);
                }
                if (et) type_free(et);
                if (rt) type_free(rt);
                // ⚠ 排除「a 本身是**字段访问**」的形态（`m[0].cols[1].x`）：
                //   `m[0].cols` 的静态类型同样是 TYPE_CSTRUCT（类型系统不区分"cstruct 实例"
                //   与"数组字段视图"），但它运行期是 **OBJ_CSTRUCT_ARRAY_VIEW**，不是
                //   OBJ_CSTRUCT_ARRAY ⇒ 融合指令会把 VIEW 当数组解释（字段错位）。
                //   实测：`m[0].cols[1].x = 7.5` 报「下标赋值: 对象不支持索引」。
                int a_is_field = (iobj->u.index.obj->kind == AST_INDEX &&
                                  iobj->u.index.obj->u.index.index &&
                                  iobj->u.index.obj->u.index.index->kind == AST_STRING);
                if (is_cs_arr && cs_fi >= 0 && !a_is_field) {
                    int cs_arr = direct_local_reg(iobj->u.index.obj);
                    int cs_arr_tmp = 0;
                    if (cs_arr < 0) { cs_arr = gen_expr(gen, iobj->u.index.obj); cs_arr_tmp = 1; }
                    int cs_idx = direct_local_reg(iobj->u.index.index);
                    int cs_idx_tmp = 0;
                    if (cs_idx < 0) { cs_idx = gen_expr(gen, iobj->u.index.index); cs_idx_tmp = 1; }
                    reg_encode_iABC(gen->chunk, OP_CSTRUCT_ARR_GETF, dst, cs_arr, cs_idx, ast->line);
                    reg_encode_iAx(gen->chunk, OP_EXTRAARG, cs_fi, ast->line);
                    if (cs_idx_tmp) reg_free(gen, cs_idx);
                    if (cs_arr_tmp) reg_free(gen, cs_arr);
                    break;
                }
            }
            if (iobj && iobj->kind == AST_VAR) {
                SymRef* r0 = &iobj->u.var.ref;
                if ((r0->kind == SYM_LOCAL || r0->kind == SYM_PARAM) && r0->index >= 0) {
                    obj_reg = r0->index; obj_is_temp = 0;
                } else { obj_reg = gen_expr(gen, iobj); }
            } else { obj_reg = gen_expr(gen, iobj); }
            // INDEX: R[A] = R[B][R[C]]
            // ★ 静态类型特化：R[B] 是 Array[int]/Array[float] 且 R[C] 是 int48 时，
            //   直接发 OP_INDEX_ARRAY_INT/FLOAT（信任静态类型，跳过运行期 obj/下标判型）。
            //   数组被 ROTASET 改结构、或静态类型推断不到 → 回落通用 OP_INDEX 兜底。
            TypeInfo* ot = infer_expr_type(gen->sem, iobj);
            TypeInfo* it = infer_expr_type(gen->sem, iidx);
            // ★★ struct 字段读（第五例"同一件事两处深度不一致"）：
            //   解析器把**非变量接收者**的 `.name` 编成 `["name"]`（实测 `ps[i].x` 的 AST 是
            //   AST_INDEX + AST_STRING 下标，obj 静态类型已明确是 struct），于是它走的是这条
            //   索引分支，而这里原先**只看数组/dict** ⇒ 落到通用 OP_INDEX：运行期要
            //   `val_is_string` + `struct_get_field_index`（**逐字段 strcmp 线性扫**，无 IC）。
            //   而字段名是**字面量**、接收者类型**已知是 struct** ⇒ 字段索引完全可以在编译期
            //   定死，直接发 OP_GET_FIELD_FAST（一条指令、直取 field_values[idx]）。
            //   ⚠ 安全前提：只在 `infer_field_type` 真的解析出**字段**索引（≥0）时才走 ——
            //     这同时守住了通用路径的**方法名兜底**（泛型 face 的 `a.compareTo(b)` 靠它，
            //     那种情况解析不出字段索引 ⇒ 仍走通用 OP_INDEX，语义一字不变）。
            //   ⚠ DCE：仍按原口径记一次"方法名通配引用"（见本分支末尾那段的理由），
            //     不做节省 —— 宁可多留方法，也不冒剪错的风险。
            if (ot && ot->kind == TYPE_STRUCT && iidx && iidx->kind == AST_STRING &&
                iidx->u.string.value && iidx->u.string.value[0]) {
                int fi = -1;
                TypeInfo* ft = infer_field_type(gen->sem, ot, iidx->u.string.value, &fi);
                if (ft) type_free(ft);
                if (fi >= 0) {
                    dce_note_method_ref(NULL, iidx->u.string.value);
                    emit_field_op(gen, OP_GET_FIELD_FAST, dst, obj_reg, fi, ast->line);
                    if (obj_is_temp) reg_free(gen, obj_reg);
                    if (ot) type_free(ot);
                    if (it) type_free(it);
                    break;
                }
            }
            int arr_spec = (ot && ot->kind == TYPE_ARRAY && ot->element_type &&
                            it && it->kind == TYPE_INT);
            // ★ 2026-10-03 字典特化：接收者静态已知是 Dict、下标静态已知是 int ⇒ 发
            //   OP_INDEX_DICT_INT（省掉运行期判型与 val_is_int；同数组特化精神 ✓）
            //   与数组特化互斥（Dict / Array 不同 kind ✓）
            //   ⚠ 加 `!ot->nullable`：可空 Dict（`Dict? d`）运行期可能是 null，而特化指令
            //     信任静态类型、不做 null/判型检查 ⇒ 必须回落通用路径 ✓
            int dict_spec = (ot && ot->kind == TYPE_DICT && !ot->nullable && it && it->kind == TYPE_INT);
            // ★ 立即数下标：数组已特化 + 下标是 **[0,255] 整数字面量** ⇒ **不必求值下标**，
            //   也不必为它分配/装载一个寄存器（Lua 的 GETI 就是把这个小下标编在指令里）。
            //   动机：`arr[0]` 原是「LOADI tmp,0 + INDEX_ARRAY_INT」两条派发，现为一条。
            //   ★ 口径对齐 Lua 5.5：`lcode.c:isCint()` 同样是**无符号** 0..255
            //   （`l_castS2U(ival) <= MAXARG_C`）—— 负字面量下标两侧都不走立即数。
            //   对 Leno 而言负下标本就必然越界（见 VM 侧该 handler 的说明），不支持零损失。
            //   超出 [0,255] 的字面量（如 `arr[300]`）照旧回退到 LOADI + 寄存器版，行为不变。
            int idx_imm = 0, idx_imm_val = 0;
            if (arr_spec && iidx && iidx->kind == AST_NUM && !iidx->u.num.is_float &&
                !iidx->u.num.is_bigint) {
                double dv = iidx->u.num.value;
                if (dv >= 0.0 && dv <= 255.0 && dv == (double)(int)dv) {
                    idx_imm = 1;
                    idx_imm_val = (int)dv;
                }
            }
            if (idx_imm) {
                // 没求值 ⇒ 没分配 ⇒ 下面**不能** reg_free（沿用 gen_binary 立即数路径的约定：
                // 跳过求值就必须跳过释放，否则会去 free 一个不属于本表达式的寄存器）
                idx_reg = 0;
                idx_is_temp = 0;
            } else if (iidx && iidx->kind == AST_VAR) {
                SymRef* r1 = &iidx->u.var.ref;
                if ((r1->kind == SYM_LOCAL || r1->kind == SYM_PARAM) && r1->index >= 0) {
                    idx_reg = r1->index; idx_is_temp = 0;
                } else { idx_reg = gen_expr(gen, iidx); }
            } else { idx_reg = gen_expr(gen, iidx); }
            if (arr_spec) {
                if (idx_imm) {
                    reg_encode_iABC(gen->chunk, OP_INDEX_ARRAY_IMM, dst, obj_reg,
                                    (int)(uint8_t)idx_imm_val, ast->line);
                } else {
                    int op = (ot->element_type->kind == TYPE_FLOAT) ? OP_INDEX_ARRAY_FLOAT : OP_INDEX_ARRAY_INT;
                    reg_encode_iABC(gen->chunk, op, dst, obj_reg, idx_reg, ast->line);
                }
                if (idx_is_temp) reg_free(gen, idx_reg);
                if (obj_is_temp) reg_free(gen, obj_reg);
                if (ot) type_free(ot);
                if (it) type_free(it);
                break;
            }
            if (dict_spec) {
                reg_encode_iABC(gen->chunk, OP_INDEX_DICT_INT, dst, obj_reg, idx_reg, ast->line);
                if (idx_is_temp) reg_free(gen, idx_reg);
                if (obj_is_temp) reg_free(gen, obj_reg);
                if (ot) type_free(ot);
                if (it) type_free(it);
                break;
            }
            // DCE：通用 `obj["名字"]` 在 struct 实例上运行期会**按方法名兜底分发**
            //   （vm 的 OP_INDEX struct 分支 → struct_method_lookup，泛型函数里
            //   `a.compareTo(b)` 就是这条路径）——静态类型看不出来 ⇒ 只要接收者不是
            //   已知容器、下标又是字符串字面量，一律记成**方法名通配引用**。
            //   漏了它 = 活方法被当死代码剪掉（调用处静默返回 null）。
            if (iidx && iidx->kind == AST_STRING && iidx->u.string.value &&
                iidx->u.string.value[0] &&
                !(ot && (ot->kind == TYPE_ARRAY || ot->kind == TYPE_DICT ||
                         ot->kind == TYPE_STRING))) {
                dce_note_method_ref(NULL, iidx->u.string.value);
            }
            // ★ 2026-11-12：`Ptr[f32]` 下标特化 —— 元素宽度编译期已知（4 字节），
            //   运行期不必再判 element_type 走 switch（见 VM 的 OP_INDEX_PTR_F32）。
            //   只认 **静态类型明确是 Ptr[f32]、下标是 int** 的情况；其余（可空性、
            //   复合元素、下标是 float…）一律落回下面通用 OP_INDEX，语义不变。
            if (ot && ot->kind == TYPE_PTR_GENERIC && ot->element_type &&
                it && it->kind == TYPE_INT) {
                OpCode pop = ptr_index_op_for_kind(ot->element_type->kind);
                if (pop != (OpCode)-1) {
                    reg_encode_iABC(gen->chunk, pop, dst, obj_reg, idx_reg, ast->line);
                    if (idx_is_temp) reg_free(gen, idx_reg);
                    if (obj_is_temp) reg_free(gen, obj_reg);
                    type_free(ot);
                    type_free(it);
                    break;
                }
            }
            reg_encode_iABC(gen->chunk, OP_INDEX, dst, obj_reg, idx_reg, ast->line);
            if (idx_is_temp) reg_free(gen, idx_reg);
            if (obj_is_temp) reg_free(gen, obj_reg);
            if (ot) type_free(ot);
            if (it) type_free(it);
            break;
        }

        // --- 字段访问 ---
        // 两条完全不同的运行期语义，必须按**对象的静态类型**分流：
        //   struct/cstruct 实例 → OP_GET_FIELD（按编译期确定的字段索引）
        //   其它（Dict / any / 收窄后的容器）→ obj["字段名"] 通用索引
        // 此前一律发 OP_GET_FIELD，字典字段访问（`d.field`）就会撞上
        // 「字段访问需要结构体对象」而整类收窄/守卫测试失败。
        case AST_FIELD_ACCESS:
        {
            // ★ 对象是**普通局部变量/参数**时不必搬进临时寄存器：原先每个字段访问都先来一条
            //   `OP_MOV`（实测光线追踪 Phase A 的 `s.cx + s.cy + s.cz + s.r` 每轮白搬 4 次，
            //   是我们比栈式慢 1.31x 的主因之一）。与 gen_binop 的 rl_direct / 右值直取同一手法：
            //   对象表达式只读、无副作用，且该寄存器在 next_reg 之下（分配器不会当临时寄存器复用）。
            Ast* obj_ast = ast->u.field_access.obj;
            int obj_reg;
            int obj_is_temp = 1;
            if (obj_ast && obj_ast->kind == AST_VAR) {
                SymRef* oref = &obj_ast->u.var.ref;
                if ((oref->kind == SYM_LOCAL || oref->kind == SYM_PARAM) && oref->index >= 0) {
                    obj_reg = oref->index;
                    obj_is_temp = 0;
                } else {
                    obj_reg = gen_expr(gen, obj_ast);
                }
            } else {
                obj_reg = gen_expr(gen, obj_ast);
            }
            TypeInfo* ot = infer_expr_type(gen->sem, ast->u.field_access.obj);
            int field_idx = ast->u.field_access.field_index;
            int use_field_op = (ot && (ot->kind == TYPE_STRUCT || ot->kind == TYPE_CSTRUCT)
                                && field_idx >= 0);

            if (use_field_op) {
                if (ot->kind == TYPE_STRUCT) {
                    // GET_FIELD_FAST: R[A] = R[B].field(C)
                    // ★ 静态类型已是 struct（**非** cstruct）⇒ 走特化版：省掉 cstruct 分流
                    //   与 struct_get_field() 的跨 TU 调用（其内部还重复一次越界检查）。
                    //   ⚠ 只在静态类型确定是 struct 时发；cstruct 必须走通用版（数组/嵌套字段
                    //   要返回视图），静态类型存疑（any/face/收窄后）也一律走通用版。
                    emit_field_op(gen, OP_GET_FIELD_FAST, dst, obj_reg, field_idx, ast->line);
                } else {
                    // GET_FIELD: R[A] = R[B].field(C)
                    emit_field_op(gen, OP_GET_FIELD, dst, obj_reg, field_idx, ast->line);
                }
            } else {
                const char* fname = ast->u.field_access.field_name;
                // DCE：与上面 AST_INDEX 通用路径那条**同一理由**（`obj["方法名"]`）——
                //   接收者是 struct 时，这个"字段名"还可能是**方法名**（`h.track_row_like`
                //   取方法值，2026-10-28 §3）⇒ 记一次方法名通配引用；不记则活方法被当死代码
                //   剪掉，取到的是 null（静默错值 ✗）。
                if (fname && fname[0] &&
                    !(ot && (ot->kind == TYPE_ARRAY || ot->kind == TYPE_DICT ||
                             ot->kind == TYPE_STRING))) {
                    dce_note_method_ref(NULL, fname);
                }
                int ireg = reg_alloc(gen);
                int c = make_constant(gen, val_obj((Object*)str_copy(
                                          fname ? fname : "", fname ? (int)strlen(fname) : 0)));
                emit_loadk_to(gen, ireg, c, ast->line);
                reg_encode_iABC(gen->chunk, OP_INDEX, dst, obj_reg, ireg, ast->line);
                reg_free(gen, ireg);
            }
            if (obj_is_temp) reg_free(gen, obj_reg);
            if (ot) type_free(ot);
            break;
        }

        // --- 数组字面量 ---
        // ★ 元素必须落在 R[base+1 .. base+n]（NEWARRAY 按 A+i 读取），
        //   而 base **绝不能直接取 dst** —— dst 常常是**变量槽**（`loopArr = [s]`），
        //   那样元素就会写进**相邻变量**的槽里 ✗（实测 `int acc` 紧邻 `loopArr` 时
        //   被 `loopArr = [s]` 踩成那个 struct）。一律在**临时块**里拼，再 MOV 回 dst。
        //
        // ★★ 连号块有两个硬上限，越界必须换路子（见 gen_array_literal_ex）：
        //   ① NEWARRAY 的 count 编在 iABC 的 C 字段（**8 位**）⇒ n ≥ 256 时被截断，
        //      实测 256 元素的 `Array[int] SBOX = [..256 项..]` 直接变成**空数组**
        //      （test_gc_safepoint 的 AES 表全废 ⇒ `SBOX[t0]` 报"索引越界: 索引 207, 长度 0"）；
        //   ② 元素寄存器号是 8 位（MAX_REG=256）⇒ base+n ≥ 256 时后面的元素写到了别的槽位。
        case AST_ARRAY:
            // 无声明类型上下文（var 声明那条会走 cg_gen_typed_initializer 带元素类型）
            gen_array_literal_ex(gen, ast, dst, NULL);
            break;

        // --- 字典字面量 ---
        // 键值对交替落在 R[base+1 .. base+2n]（同 NEWARRAY 的连号约定）；
        // 同样必须用临时块，不能拿 dst 当 base（理由见上）
        case AST_DICT:
            gen_dict_literal_ex(gen, ast, dst, NULL, NULL);
            break;

        // --- 切片：arr[start:end] ---
        // OP_SLICE 约定：A = 结果，B = 对象，start/end 固定在 R[A+1] / R[A+2]
        case AST_SLICE: {
            int base = reg_alloc_block(gen, 3);
            gen_expr_to(gen, ast->u.slice.obj, base);
            if (ast->u.slice.start) gen_expr_to(gen, ast->u.slice.start, base + 1);
            else emit_loadnil_to(gen, base + 1, ast->line);
            if (ast->u.slice.end) gen_expr_to(gen, ast->u.slice.end, base + 2);
            else emit_loadnil_to(gen, base + 2, ast->line);
            reg_encode_iABC(gen->chunk, OP_SLICE, base, base, 0, ast->line);
            if (base != dst) emit_mov(gen, dst, base, ast->line);
            reg_free_block(gen, base);
            break;
        }

        // --- 范围 ---
        case AST_RANGE:
        {
            int start_reg = gen_expr(gen, ast->u.range.start);
            int end_reg = gen_expr(gen, ast->u.range.end);
            // RANGE: R[A] = Range(R[B], R[C])
            reg_encode_iABC(gen->chunk, OP_RANGE, dst, start_reg, end_reg, ast->line);
            reg_free(gen, end_reg);
            reg_free(gen, start_reg);
            break;
        }

        // --- 插值字符串 ---
        case AST_INTERP_STRING:
            gen_interp_string(gen, ast, dst);
            break;

        // --- 模块访问 ---
        case AST_MODULE_ACCESS:
            gen_module_access(gen, ast, dst);
            break;

        // --- 模块方法调用 ---
        case AST_MODULE_CALL:
            // ★ 2026-11-01：maths.* 的纯数值函数在编译期展开成一条 OP_MATH_FAST
            //   （省掉「取模块对象 → 装方法名 → OP_INDEX 查表 → native 调用」；
            //     不适用时返回 0，原路走 gen_module_call，行为不变 ✓）
            if (!try_gen_maths_fast(gen, ast, dst)) gen_module_call(gen, ast, dst);
            break;

        // --- if 表达式（三元 / 表达式位置的 if）---
        // 结果必须写在调用方给的 dst 上；gen_if_ex 内部自分配 dst 时，
        // 三元表达式的结果会凭空落在别的寄存器里 ⇒ 变量拿到 null ✗
        case AST_IF:
            gen_if_ex(gen, ast, 1, dst);
            break;

        // --- 类型检查：x is T ---
        case AST_TYPE_CHECK:
        {
            gen_expr_to(gen, ast->u.type_check.expr, dst);
            emit_type_check_to(gen, dst, ast->u.type_check.type, ast->line);
            break;
        }

        // --- 安全类型转换：x as T ---
        case AST_AS_CAST:
        {
            gen_expr_to(gen, ast->u.type_check.expr, dst);
            emit_as_cast_to(gen, dst, ast->u.type_check.type, ast->line);
            break;
        }

        // --- await ---
        case AST_AWAIT:
        {
            int src_reg = gen_expr(gen, ast->u.await.expr);
            // AWAIT: R[A] = await R[B]
            reg_encode_iABC(gen->chunk, OP_AWAIT, dst, src_reg, 0, ast->line);
            reg_free(gen, src_reg);
            break;
        }

        // --- 安全访问 ---
        case AST_SAFE_ACCESS:
            gen_safe_access(gen, ast, dst);
            break;

        // --- 取地址 ---
        case AST_ADDRESS_OF:
        {
            // &obj.field → GET_FIELD_ADDR
            Ast* field_ast = ast->u.address_of.operand;
            int obj_reg = gen_expr(gen, field_ast->u.field_access.obj);
            emit_field_op(gen, OP_GET_FIELD_ADDR, dst, obj_reg,
                          field_ast->u.field_access.field_index, ast->line);
            reg_free(gen, obj_reg);
            break;
        }

        // --- struct 初始化 ---
        case AST_STRUCT_INIT:
            gen_struct_init(gen, ast, dst);
            break;

        // --- 索引赋值作为表达式（`c["k"] = v` / 复合赋值脱糖）---
        case AST_INDEX_ASSIGN:
            gen_index_assign(gen, ast, dst);
            break;

        // --- 复合赋值作为表达式：`var d = (c += 5)` ---
        //   ★ 2026-10-24 修（第四轮报告 B2，P0）：原来 `gen_expr` 没有这个分支，
        //   落进 default ⇒ **只发一条 nil**，`+=` 的副作用和返回值双双丢失：
        //       var c = 1
        //       var d = (c += 5)     // 修前：c 仍是 1、d 是 null（一声不吭）
        //                            // 修后：c = 6、d = 6
        //   为什么是 bug 而不是"设计上不支持"：普通赋值 `(a = 5)` 在表达式位置
        //   **是能用的**（返回 5），复合赋值没有理由例外。
        //   实现：直接复用语句级的 gen_compound_assign（它负责算 + 写回槽位），
        //   再按 AST_ASSIGN 的口径把"写入后的新值"取到 dst。
        case AST_COMPOUND_ASSIGN: {
            gen_compound_assign(gen, ast);

            SymRef* cref = &ast->u.compound_assign.ref;
            if (!cref->name) {
                emit_loadnil_to(gen, dst, ast->line);
            } else if (cref->kind == SYM_LOCAL || cref->kind == SYM_PARAM) {
                if (cref->index != dst) emit_mov(gen, dst, cref->index, ast->line);
            } else if (cref->kind == SYM_GLOBAL) {
                emit_getglobal_to(gen, dst, cref->index, ast->line);
            } else if (cref->kind == SYM_UPVALUE) {
                emit_getupval_to(gen, dst, cref->index, ast->line);
            } else if (cref->kind == SYM_MODULE) {
                // 模块变量：索引是 16 位 Bx（与 VM 的 READ_Bx 一致，见上面 AST_VAR 分支）
                reg_encode_iABx(gen->chunk, OP_GET_MODULE_VAR, dst, cref->index, ast->line);
            } else {
                emit_loadnil_to(gen, dst, ast->line);
            }
            break;
        }

        // --- 赋值作为表达式（parser 会把赋值语句包成表达式语句）---
        case AST_ASSIGN: {
            gen_assign(gen, ast);
            // 表达式结果 = 被赋的值
            if (ast->u.assign.name_count >= 1 && ast->u.assign.targets) {
                Ast* t = ast->u.assign.targets[0];
                SymRef* ref = (ast->u.assign.refs && ast->u.assign.refs[0].name)
                                  ? &ast->u.assign.refs[0] : &t->u.var.ref;
                if (t->kind == AST_VAR) {
                    if (ref->kind == SYM_LOCAL || ref->kind == SYM_PARAM) {
                        if (ref->index != dst) emit_mov(gen, dst, ref->index, ast->line);
                    } else if (ref->kind == SYM_GLOBAL) {
                        emit_getglobal_to(gen, dst, ref->index, ast->line);
                    } else if (ref->kind == SYM_UPVALUE) {
                        emit_getupval_to(gen, dst, ref->index, ast->line);
                    } else if (ref->kind == SYM_MODULE) {
                        reg_encode_iABx(gen->chunk, OP_GET_MODULE_VAR, dst, ref->index, ast->line);
                    } else {
                        emit_loadnil_to(gen, dst, ast->line);
                    }
                } else {
                    emit_loadnil_to(gen, dst, ast->line);
                }
            } else {
                emit_loadnil_to(gen, dst, ast->line);
            }
            break;
        }

        default:
            emit_loadnil_to(gen, dst, ast->line);
            break;
    }
}

// ============================================================================
// 二元运算
// ============================================================================

// dst 是否可能被 rhs 的求值读到（"别名风险"探测）
// ----------------------------------------------------------------------------
// 背景：gen_binop 的惯用写法是"**先把 lhs 写进 dst**，再求 rhs，最后把结果写回 dst"，
//   而 dst 常常就是**赋值目标的变量槽位**（gen_assign → gen_expr_to(value, 目标槽位)）。
//   于是 rhs 里若读到同一个变量，读到的就是刚写进去的 lhs：
//     `b = a % b` → 5 % 5 = 0（应为 5）
//     `k = j + k` → 5 + 5 = 10（应为 31）
//     `n = m - n` → 10 - 10 = 0（应为 7）
//   全是**静默错值**（栈式按压栈求值天然没有这个问题，所以差分对照才暴露出来）。
//
// 探测口径：表达式只会读**变量槽位**（自己的临时寄存器由 reg_alloc 保证不与人冲突），
//   所以只需看 rhs 子树里有没有"索引等于 slot 的局部/参数引用"。
//   认得的节点精确递归；认不得的节点一律返回 1（保守 → 走安全路径，只多占一个临时寄存器）。
static int ast_may_read_slot(Ast* ast, int slot) {
    if (!ast) return 0;
    switch (ast->kind) {
        case AST_NUM: case AST_STRING: case AST_BOOL: case AST_NULL:
            return 0;                       // 常量叶子：不读变量
        case AST_VAR: {
            SymRef* r = &ast->u.var.ref;
            return (r->kind == SYM_LOCAL || r->kind == SYM_PARAM) && r->index == slot;
        }
        case AST_BINOP:
            return ast_may_read_slot(ast->u.binop.l, slot) ||
                   ast_may_read_slot(ast->u.binop.r, slot);
        case AST_UNARY:
            return ast_may_read_slot(ast->u.unary.operand, slot);
        case AST_INDEX:
            return ast_may_read_slot(ast->u.index.obj, slot) ||
                   ast_may_read_slot(ast->u.index.index, slot);
        case AST_SLICE:
            return ast_may_read_slot(ast->u.slice.obj, slot) ||
                   ast_may_read_slot(ast->u.slice.start, slot) ||
                   ast_may_read_slot(ast->u.slice.end, slot);
        case AST_FIELD_ACCESS:
            return ast_may_read_slot(ast->u.field_access.obj, slot);
        case AST_TYPE_CHECK:
            return ast_may_read_slot(ast->u.type_check.expr, slot);
        case AST_ADDRESS_OF:
            return ast_may_read_slot(ast->u.address_of.operand, slot);
        case AST_EXPR_STMT:
            return ast_may_read_slot(ast->u.expr_stmt.expr, slot);
        case AST_CALL: {
            if (ast_may_read_slot(ast->u.call.callee, slot)) return 1;
            for (int i = 0; i < ast->u.call.args.count; i++) {
                if (ast_may_read_slot(ast->u.call.args.items[i], slot)) return 1;
            }
            return 0;
        }
        case AST_MODULE_CALL: {
            for (int i = 0; i < ast->u.module_call.args.count; i++) {
                if (ast_may_read_slot(ast->u.module_call.args.items[i], slot)) return 1;
            }
            return 0;
        }
        case AST_ARRAY: {
            for (int i = 0; i < ast->u.array.count; i++) {
                if (ast_may_read_slot(ast->u.array.items[i], slot)) return 1;
            }
            return 0;
        }
        case AST_DICT: {
            for (int i = 0; i < ast->u.dict.count; i++) {
                if (ast_may_read_slot(ast->u.dict.entries[i].key, slot)) return 1;
                if (ast_may_read_slot(ast->u.dict.entries[i].value, slot)) return 1;
            }
            return 0;
        }
        case AST_INTERP_STRING: {
            for (int i = 0; i < ast->u.interp_string.count; i++) {
                if (ast_may_read_slot(ast->u.interp_string.exprs[i], slot)) return 1;
            }
            return 0;
        }
        case AST_STRUCT_INIT: {
            for (int i = 0; i < ast->u.struct_init.field_count; i++) {
                if (ast_may_read_slot(ast->u.struct_init.field_values[i], slot)) return 1;
            }
            return 0;
        }
        default:
            return 1;                       // 保守：认不出就当作"会读"
    }
}

// ============================================================================
// 「这个表达式会不会**改写**槽位 slot」—— `ast_may_read_slot` 的写侧对偶
// ----------------------------------------------------------------------------
// 用途：写路径（`arr[i] = v` / `obj.f = v`）想把 obj / 下标 / 接收者**直取其变量寄存器**
//   而不搬进临时寄存器（省 1~2 条 MOV）。但 rhs 的求值发生在派发 INDEX_SET/SET_FIELD
//   **之前** —— 若 rhs 会改写那个变量，直取就会读到**新值**：
//       `arr[i] = f()`，而 f 内部把 i 改了 ⇒ 直取版写到 arr[新 i]，快照版写到 arr[旧 i]。
//   故必须先在编译期排除这种可能。
// 口径与读侧一致：认得的节点精确递归；**认不出的、含调用/赋值的一律返回 1**
//   （保守 → 回退到"先搬进临时寄存器"的老路径，只是多占一个寄存器，语义不变）。
//   ⚠ 调用一律返回 1：闭包可以**捕获**这个局部量当 upvalue 并在被调函数里改写它，
//     编译期看不出来 ⇒ 宁可放弃优化。
// ============================================================================
int ast_may_write_slot(Ast* ast, int slot) {
    if (!ast) return 0;
    switch (ast->kind) {
        case AST_NUM: case AST_STRING: case AST_BOOL: case AST_NULL:
            return 0;                       // 常量叶子：不写变量
        case AST_VAR:
            return 0;                       // 只读，不改写
        case AST_BINOP:
            return ast_may_write_slot(ast->u.binop.l, slot) ||
                   ast_may_write_slot(ast->u.binop.r, slot);
        case AST_UNARY: {
            // `i++` / `--i` 是**就地改写**（codegen 的 gen_unary 直接写变量自己的槽位）
            if (ast->u.unary.op == TOK_INC || ast->u.unary.op == TOK_DEC) {
                Ast* op = ast->u.unary.operand;
                if (op && op->kind == AST_VAR) {
                    SymRef* r = &op->u.var.ref;
                    if ((r->kind == SYM_LOCAL || r->kind == SYM_PARAM) && r->index == slot) return 1;
                }
                return 1;                   // 目标不是普通变量（如 pa.x++）：保守
            }
            return ast_may_write_slot(ast->u.unary.operand, slot);
        }
        case AST_INDEX:
            return ast_may_write_slot(ast->u.index.obj, slot) ||
                   ast_may_write_slot(ast->u.index.index, slot);
        case AST_SLICE:
            return ast_may_write_slot(ast->u.slice.obj, slot) ||
                   ast_may_write_slot(ast->u.slice.start, slot) ||
                   ast_may_write_slot(ast->u.slice.end, slot);
        case AST_FIELD_ACCESS:
            return ast_may_write_slot(ast->u.field_access.obj, slot);
        case AST_TYPE_CHECK:
            return ast_may_write_slot(ast->u.type_check.expr, slot);
        case AST_AS_CAST:
            return ast_may_write_slot(ast->u.type_check.expr, slot);  // 与 TYPE_CHECK 共用 union 成员
        case AST_ADDRESS_OF:
            return ast_may_write_slot(ast->u.address_of.operand, slot);
        case AST_EXPR_STMT:
            return ast_may_write_slot(ast->u.expr_stmt.expr, slot);
        case AST_CALL:                          // 闭包可能改写捕获的局部量 ⇒ 一律保守
        case AST_MODULE_CALL:
        case AST_AWAIT:
        case AST_ASSIGN:                        // 任何赋值：目标可能就是这个槽位
        case AST_COMPOUND_ASSIGN:
        case AST_INDEX_ASSIGN:
            return 1;
        case AST_ARRAY: {
            for (int i = 0; i < ast->u.array.count; i++) {
                if (ast_may_write_slot(ast->u.array.items[i], slot)) return 1;
            }
            return 0;
        }
        case AST_DICT: {
            for (int i = 0; i < ast->u.dict.count; i++) {
                if (ast_may_write_slot(ast->u.dict.entries[i].key, slot)) return 1;
                if (ast_may_write_slot(ast->u.dict.entries[i].value, slot)) return 1;
            }
            return 0;
        }
        case AST_INTERP_STRING: {
            for (int i = 0; i < ast->u.interp_string.count; i++) {
                if (ast_may_write_slot(ast->u.interp_string.exprs[i], slot)) return 1;
            }
            return 0;
        }
        case AST_STRUCT_INIT: {
            for (int i = 0; i < ast->u.struct_init.field_count; i++) {
                if (ast_may_write_slot(ast->u.struct_init.field_values[i], slot)) return 1;
            }
            return 0;
        }
        default:
            return 1;                       // 保守：认不出就当作"会写"
    }
}

// 普通局部变量/参数 → 它**自己的**寄存器号（可直取，无需搬进临时寄存器）；否则 -1
int direct_local_reg(Ast* e) {
    if (e && e->kind == AST_VAR) {
        SymRef* r = &e->u.var.ref;
        if ((r->kind == SYM_LOCAL || r->kind == SYM_PARAM) && r->index >= 0) return r->index;
    }
    return -1;
}

// ============================================================================
// 多字段累加融合（对齐栈式 OP_ACC_FIELDS）
// ----------------------------------------------------------------------------
// `s.cx + s.cy + s.cz + s.r` 原路径是 GET_FIELD×4 + ADD_F×3 = 7 条派发
// （实测 examples/性能测试/光线追踪对象版.leno 的 Phase A 内层循环一共只有 12 条指令，
//  其中 7 条都是它），栈式一条 OP_ACC_FIELDS 就够。
//
// 判据（全部编译期可判定，任一不满足就走原路径）：
//   ① 整棵子树是一串 `+`，叶子**全部**是字段访问（不含 `sum` 这类其它项）；
//   ② 所有字段访问的对象是**同一个**局部变量/参数槽位；
//   ③ 每个字段的静态类型都是 float ⇒ 原路径必然是 ADD_F 连加 ⇒ 融合版用
//      「double 左到右累加 + val_float」与之**逐位等价**（见 VM 的 OP_ACC_FIELDS）；
//   ④ 字段数 2..MAX_ACC_FIELDS、字段索引 0..255。
//   ⚠ int 字段/混合类型**绝不能**融合：原路径走 ADD_INT（结果是 int），
//     而融合版结果恒为 float ⇒ 会改变语义。
//   ★ 2026-11-11（cstruct 压测）：**cstruct 与 struct 都覆盖**（判据不看接收者的
//     struct/cstruct 种类，只看字段静态类型）。VM 侧原先只认 OBJ_STRUCT ⇒
//     `func addv(V3 v): float { return v.x + v.y + v.z }`（V3 是 cstruct）能编译、
//     必然运行期报「字段访问需要结构体对象」。已让 OP_ACC_FIELDS 也认 OBJ_CSTRUCT
//     （按 C 布局读 f32/f64），两边判据自此一致。
// ============================================================================
#define MAX_ACC_FIELDS 32

// 把 `+` 链摊平成叶子列表（左叶子在前＝保持原有的左结合求值顺序）；
// 遇到非 `+` 节点即当作叶子。返回 0 表示超出容量（放弃融合）。
static int flatten_plus_chain(Ast* ast, Ast** leaves, int* n, int max) {
    if (!ast) return 0;
    if (ast->kind == AST_BINOP && ast->u.binop.op == TOK_PLUS) {
        if (!flatten_plus_chain(ast->u.binop.l, leaves, n, max)) return 0;
        return flatten_plus_chain(ast->u.binop.r, leaves, n, max);
    }
    if (*n >= max) return 0;
    leaves[(*n)++] = ast;
    return 1;
}

// 成功（已发射 OP_ACC_FIELDS）返回 1；不满足判据返回 0，调用方继续走原路径。
int try_emit_acc_fields(CodeGen* gen, Ast* ast, int dst) {
    if (!ast || ast->kind != AST_BINOP || ast->u.binop.op != TOK_PLUS) return 0;

    Ast* leaves[MAX_ACC_FIELDS];
    int n = 0;
    if (!flatten_plus_chain(ast, leaves, &n, MAX_ACC_FIELDS)) return 0;
    if (n < 2) return 0;            // 单字段融合反而更贵（原路径就是一条 GET_FIELD）

    int obj_index = -1, obj_kind = -1;
    uint8_t idx[MAX_ACC_FIELDS];
    for (int i = 0; i < n; i++) {
        Ast* f = leaves[i];
        if (!f || f->kind != AST_FIELD_ACCESS) return 0;
        int fi = f->u.field_access.field_index;
        if (fi < 0 || fi > 255) return 0;
        Ast* o = f->u.field_access.obj;
        if (!o || o->kind != AST_VAR) return 0;    // 只处理"对象是变量"（与栈式同口径）
        SymRef* r = &o->u.var.ref;
        if (!((r->kind == SYM_LOCAL || r->kind == SYM_PARAM) && r->index >= 0)) return 0;
        if (i == 0) {
            obj_index = r->index;
            obj_kind = (int)r->kind;
        } else if (r->index != obj_index || (int)r->kind != obj_kind) {
            return 0;
        }
        TypeInfo* ft = infer_expr_type(gen->sem, f);
        int is_float = (ft && ft->kind == TYPE_FLOAT);
        if (ft) type_free(ft);
        if (!is_float) return 0;
        idx[i] = (uint8_t)fi;
    }

    // `dst` 与对象槽位相同也安全：ACC_FIELDS 是"先把字段全读出来、再写 dst"。
    reg_encode_iABC(gen->chunk, OP_ACC_FIELDS, dst, obj_index, n, ast->line);
    for (int i = 0; i < n; i++) chunk_write(gen->chunk, idx[i], ast->line);
    return 1;
}

void gen_binop(CodeGen* gen, Ast* ast, int dst) {
    Ast* lhs = ast->u.binop.l;
    Ast* rhs = ast->u.binop.r;
    LenoTokenType op = ast->u.binop.op;

    // 短路运算
    if (op == TOK_AND) {
        // R[dst] = R[lhs] && R[rhs]
        if (ast_may_read_slot(rhs, dst)) {
            // 别名风险：lhs 先落临时寄存器 —— 否则"先写 dst"会把 rhs 要读的原值覆盖掉
            // （`x = y && x` 会变成 y && y）
            int rl = gen_expr(gen, lhs);
            int jmp_false = emit_jmp_if_false(gen, rl, ast->line);
            gen_expr_to(gen, rhs, dst);
            int jmp_end = emit_jmp(gen, ast->line);
            patch_jmp(gen, jmp_false);
            emit_mov(gen, dst, rl, ast->line);
            patch_jmp(gen, jmp_end);
            reg_free(gen, rl);
            return;
        }
        gen_expr_to(gen, lhs, dst);
        int jmp_false = emit_jmp_if_false(gen, dst, ast->line);
        gen_expr_to(gen, rhs, dst);
        patch_jmp(gen, jmp_false);
        return;
    }
    if (op == TOK_OR) {
        if (ast_may_read_slot(rhs, dst)) {
            int rl = gen_expr(gen, lhs);
            int jmp_true = emit_jmp_if_true(gen, rl, ast->line);
            gen_expr_to(gen, rhs, dst);
            int jmp_end = emit_jmp(gen, ast->line);
            patch_jmp(gen, jmp_true);
            emit_mov(gen, dst, rl, ast->line);
            patch_jmp(gen, jmp_end);
            reg_free(gen, rl);
            return;
        }
        gen_expr_to(gen, lhs, dst);
        int jmp_true = emit_jmp_if_true(gen, dst, ast->line);
        gen_expr_to(gen, rhs, dst);
        patch_jmp(gen, jmp_true);
        return;
    }

    // 空合并 a ?? b：只有 a **是 null** 才求值 b（0 / false / "" 都要保留）
    // ⚠ 不能用 JMP_IF_TRUE（那是真值语义）—— 否则 `0 ?? 99` 会得 99 ✗
    if (op == TOK_NULL_COALESCE) {
        if (ast_may_read_slot(rhs, dst)) {
            int rl = gen_expr(gen, lhs);       // 同上：先落临时寄存器避开别名
            int isnull = reg_alloc(gen);
            emit_is_null(gen, isnull, rl, ast->line);
            int jmp = emit_jmp_if_false(gen, isnull, ast->line);  // 非 null → 跳过右侧
            reg_free(gen, isnull);
            gen_expr_to(gen, rhs, dst);
            int jmp_end = emit_jmp(gen, ast->line);
            patch_jmp(gen, jmp);
            emit_mov(gen, dst, rl, ast->line);
            patch_jmp(gen, jmp_end);
            reg_free(gen, rl);
            return;
        }
        gen_expr_to(gen, lhs, dst);
        int isnull = reg_alloc(gen);
        emit_is_null(gen, isnull, dst, ast->line);
        int jmp = emit_jmp_if_false(gen, isnull, ast->line);  // 非 null → 跳过右侧
        reg_free(gen, isnull);
        gen_expr_to(gen, rhs, dst);
        patch_jmp(gen, jmp);
        return;
    }

    // ★ 多字段累加融合：整棵 `+` 子树都是「同一对象的 float 字段访问」时合成一条
    //   OP_ACC_FIELDS（对齐栈式；实测光线追踪 Phase A 内层 7 条派发 → 1 条）。
    if (op == TOK_PLUS && try_emit_acc_fields(gen, ast, dst)) return;

    // 普通二元运算：求 lhs → dst（有别名风险时 → 临时寄存器），求 rhs → 临时寄存器，
    //   运算把这两个寄存器合到 dst。求值顺序保持"先左后右"不变。
    // ★ 立即数快速路径（与栈式的 SUB_INT_IMM / ADD_INT_IMM 同思路）：
    //   右操作数是 -128..127 的**整数字面量**时，不必先把它求值到寄存器，
    //   直接编成一条立即数指令 —— 省掉「求右值 → LOADI → *_INT」两条指令。
    //   实测 examples/性能测试/经典斐波那契数列测试_int.leno：`n-2` / `n-1` 各 3 条指令，
    //   栈式只要 1 条，这一段是递归基准上指令数差距的一部分。
    int rhs_imm = 0;
    int rhs_imm_val = 0;
    // ⚠ 触发条件必须与"真的会用立即数指令"完全一致，否则会**跳过右值求值却走通用路径**：
    //   ① 只有下面这些运算符有立即数形式（乘除/位运算等仍要按老路把右值求进寄存器 ——
    //      否则 `n <= 1` 会被编成 `OP_LE_INT A=1 B=1 C=0`＝`n <= n` 恒真，fib 直接返回 n）；
    //   ② 左操作数也必须是 int（`big1 + 100` 里左是 bigint ⇒ 只有通用 ADD 能算，
    //      若此时跳过右值求值，通用 ADD 会拿到一个空寄存器 ⇒ 实测 `+100` 静默失效）。
    // ★ TOK_STAR 也走立即数路径（T10-③）：`x * 2` 这类下标/偏移计算很常见，
    //   有 OP_MUL_INT_IMM 后能省掉把字面量装进寄存器的那条 LOADI。
    //   ⚠ 前提仍是"左操作数是 int"（与其它立即数运算同一条件，见上面 ② 的说明：
    //   `big1 * 100` 这类左值是 bigint 的必须走通用 MUL，否则通用路径会读到空寄存器）。
    int imm_ok_op = (op == TOK_PLUS || op == TOK_MINUS || op == TOK_STAR ||
                     op == TOK_LT || op == TOK_GT || op == TOK_LE || op == TOK_GE);
    if (imm_ok_op && lhs && lhs->cached_type &&
        lhs->cached_type->kind == TYPE_INT && rhs && rhs->kind == AST_NUM &&
        !rhs->u.num.is_float && !rhs->u.num.is_bigint) {
        double dv = rhs->u.num.value;
        if (dv >= -128.0 && dv <= 127.0) {
            rhs_imm_val = (int)dv;
            rhs_imm = 1;
        }
    }

    // ★ 位运算/移位的**常量化**（T14）：右操作数是整数字面量时把常量编进指令的 C 字段
    //   （`inp & 7` / `inp >> 8`），省掉原先"LOADI 装常量 + 通用位运算"里的那条 LOADI。
    //   与上面的 rhs_imm 有两点不同：
    //     ① **不限幅度**（走常量表，`x & 1135` 这种超 int8 的照样吃得到）；
    //     ② **不要求左值是 int** —— K 版 handler 与寄存器版**同体**（同一个宏实例化两个 opcode），
    //        唯一差异是右操作数取自常量表 ⇒ 左值是 bigint/null/任何类型时行为一字不差。
    //        （因此也不存在 rhs_imm 注释 ② 那个"通用路径读到空寄存器"的风险：K 版不读右值寄存器。）
    //   可交换的位运算（AND/OR/XOR）额外支持**字面量在左边**（`1125 ^ inp`）：
    //   把常量放 C、变量放 B（交换律保证等价）。被换的只有"字面量那一侧"，
    //   字面量无副作用、另一侧又限定为普通局部变量 ⇒ 求值顺序不可观测。
    int rhs_bit_k = 0, rhs_bit_k_cidx = -1;
    int lhs_bit_k = 0, lhs_bit_k_cidx = -1;
    int bitop_commutative = (op == TOK_BITAND || op == TOK_BITOR || op == TOK_BITXOR);
    int bitop_any = bitop_commutative || op == TOK_SHL || op == TOK_SHR || op == TOK_USHR;
    if (bitop_any && rhs && rhs->kind == AST_NUM &&
        !rhs->u.num.is_float && !rhs->u.num.is_bigint) {
        rhs_bit_k_cidx = make_constant(gen, val_int((int64_t)rhs->u.num.value));
        rhs_bit_k = 1;
    } else if (bitop_commutative && lhs && lhs->kind == AST_NUM &&
               !lhs->u.num.is_float && !lhs->u.num.is_bigint &&
               rhs && rhs->kind == AST_VAR) {
        // 另一侧必须是普通局部量/参数：保证下面的 r 直接取它自己的寄存器（不额外搬运一条 MOV）
        SymRef* rref = &rhs->u.var.ref;
        if ((rref->kind == SYM_LOCAL || rref->kind == SYM_PARAM) && rref->index >= 0) {
            lhs_bit_k_cidx = make_constant(gen, val_int((int64_t)lhs->u.num.value));
            lhs_bit_k = 1;
        }
    }

    // ★ 左操作数是**普通局部变量/参数**时不必把它搬进 dst：运算指令本来就能
    //   "读 R[B]、写 R[A]"（下面所有 *_INT / *_INT_IMM / 立即数比较都是这个形状）。
    //   原先一律 `gen_expr_to(lhs, dst)` 生成一条多余的 OP_MOV ——
    //   实测 fib 每次递归有 3 次这种搬运（比较 `n <= 1`、两个实参表达式 `n-2`/`n-1`）。
    //   安全性：变量无副作用，且它的寄存器在 next_reg 之下（分配器不会当临时寄存器复用）；
    //   SYM_UPVALUE / SYM_GLOBAL / SYM_MODULE 仍走原路（它们需要真正的取值指令）。
    int rl_direct = -1;
    if (lhs && lhs->kind == AST_VAR) {
        SymRef* lref = &lhs->u.var.ref;
        if ((lref->kind == SYM_LOCAL || lref->kind == SYM_PARAM) && lref->index >= 0) {
            rl_direct = lref->index;
        }
    }
    int rl;
    int rl_is_temp = 0;   // 只有"别名安全路径"借来的寄存器才归本函数释放
    if (lhs_bit_k) {
        // 字面量在左边、走常量化位运算：左值**不物化**（常量直接编进指令 C 字段）。
        // 与下面的 rhs_imm 同理，仍要补一个占位临时寄存器 —— 否则收尾会去 free 寄存器 0
        // ⇒ 整个分配器错乱（本轮改动前那个坑的记录见下）。
        rl = reg_alloc(gen);
        rl_is_temp = 1;
    } else if (rl_direct >= 0) {
        rl = rl_direct;               // 变量自己的寄存器：**绝不能** free
    } else if (ast_may_read_slot(rhs, dst)) {
        rl = gen_expr(gen, lhs);
        rl_is_temp = 1;
    } else {
        gen_expr_to(gen, lhs, dst);
        rl = dst;
    }
    // ⚠ 收尾按 `r_is_temp` 决定要不要 free：立即数路径虽然不求右值、不发指令，
    //   也必须补一个占位临时寄存器，否则会去 free 寄存器 0 ⇒ 整个分配器错乱
    //   （表现：单跑测试都过，但 runner 里 351 个用例全挂）。
    // ★ 右操作数是**普通局部变量/参数**时也不必搬进临时寄存器（与左操作数的 rl_direct 同理）：
    //   原先 `a < b` 会多一条 `OP_MOV`（把 b 搬到临时寄存器）。安全性：
    //   ① 变量无副作用，且取值发生在左值求值**之后**（与原来"先左后右"的求值顺序一致）；
    //   ② 运算/比较指令都是"先读两个操作数、再写结果"，即使目标寄存器就是变量自己
    //      （`x = y < x`）也安全；
    //   ③ 该寄存器的生命周期在 next_reg 之下，分配器不会把它当临时寄存器复用
    //      （与 rl_direct 同一论证）。
    int r = 0;
    int r_is_temp = 1;
    if (rhs_imm || rhs_bit_k) {
        r = reg_alloc(gen);          // 占位（收尾按 r_is_temp 释放）
    } else if (rhs && rhs->kind == AST_VAR) {
        SymRef* rref = &rhs->u.var.ref;
        if ((rref->kind == SYM_LOCAL || rref->kind == SYM_PARAM) && rref->index >= 0) {
            r = rref->index;
            r_is_temp = 0;
        } else {
            r = gen_expr(gen, rhs);
        }
    } else {
        r = gen_expr(gen, rhs);
    }

    // ★ 类型特化（与栈式 codegen_expr.c 口径一致）：两侧静态类型都是 int 时走 int 专用指令。
    //   这**只是性能差异**，语义与通用指令完全一致 —— 包括 null 的处理：
    //   特化指令的运行期守卫同样是「两侧都是 int48」才走快路径，null 一律报
    //   「null 不能参与运算」（T11，见 src/vm/vminc/run/03_arith.inc 的 OP_ADD_INT）。
    //   ⚠ 历史：此前特化指令把 null 静默读成 0（`val_as_int(NULL_VAL) == 0`，TAG_NULL = 0），
    //     于是 `merge(o){ return x + o.x }` 里未赋值的 int 字段 x 会静默算 0 —— 与教程
    //     「null 不能参与算术运算」冲突，2026-09-22 按作者决定统一改成报错：
    //     值类型字段因此**必须写默认值**（文档本来就这么要求）。
    TypeKind lt = (lhs && lhs->cached_type) ? lhs->cached_type->kind : TYPE_UNKNOWN;
    TypeKind rt = (rhs && rhs->cached_type) ? rhs->cached_type->kind : TYPE_UNKNOWN;
    int both_int = (lt == TYPE_INT && rt == TYPE_INT);
    // 两侧都是 float ⇒ 有序比较可以走浮点特化（T10-④，省掉 value_compare_stdlib 调用）
    // 诊断/基准开关：`LENO_NO_FLOAT_CMP=1` 关掉它（**同一份二进制**做 A/B，避免重建两次）
    static int float_cmp_disabled = -1;
    if (float_cmp_disabled < 0) float_cmp_disabled = getenv("LENO_NO_FLOAT_CMP") ? 1 : 0;
    int both_float = (!float_cmp_disabled && lt == TYPE_FLOAT && rt == TYPE_FLOAT);

    switch (op) {
        case TOK_PLUS:
            if (both_int && rhs_imm) emit_add_int_imm(gen, dst, rl, rhs_imm_val, ast->line);
            else if (both_int) emit_add_int(gen, dst, rl, r, ast->line);
            else if (both_float) emit_add_f(gen, dst, rl, r, ast->line);
            else emit_add(gen, dst, rl, r, ast->line);
            break;
        case TOK_MINUS:
            if (both_int && rhs_imm) emit_sub_int_imm(gen, dst, rl, rhs_imm_val, ast->line);
            else if (both_int) emit_sub_int(gen, dst, rl, r, ast->line);
            else if (both_float) emit_sub_f(gen, dst, rl, r, ast->line);
            else emit_sub(gen, dst, rl, r, ast->line);
            break;
        case TOK_STAR:
            if (both_int && rhs_imm) emit_mul_int_imm(gen, dst, rl, rhs_imm_val, ast->line);
            else if (both_int) emit_mul_int(gen, dst, rl, r, ast->line);
            else if (both_float) emit_mul_f(gen, dst, rl, r, ast->line);
            else emit_mul(gen, dst, rl, r, ast->line);
            break;
        case TOK_SLASH:
            if (both_float) emit_div_f(gen, dst, rl, r, ast->line);
            else emit_div(gen, dst, rl, r, ast->line);
            break;
        case TOK_MOD:      emit_mod(gen, dst, rl, r, ast->line); break;
        case TOK_EQEQ:     emit_eq(gen, dst, rl, r, ast->line); break;
        case TOK_NEQ:      emit_neq(gen, dst, rl, r, ast->line); break;
        // 有序比较同样按静态类型特化（与栈式一致）：两侧都是 int 走 int 专用比较。
        //   ⚠ 与算术同理，这不只是性能 —— 泛型约束方法 `compareTo(T other)` 在
        //   T=OrdInt 时实参**是 struct**，通用比较会报「操作数类型不可比较」✗，
        //   而 int 专用比较按栈式口径直接比位模式（test_generic_face_impl）。
        case TOK_LT:
            if (both_int && rhs_imm) emit_lt_int_imm(gen, dst, rl, rhs_imm_val, ast->line);
            else if (both_int) emit_lt_int(gen, dst, rl, r, ast->line);
            else if (both_float) emit_lt_f(gen, dst, rl, r, ast->line);
            else emit_lt(gen, dst, rl, r, ast->line);
            break;
        case TOK_GT:
            if (both_int && rhs_imm) emit_gt_int_imm(gen, dst, rl, rhs_imm_val, ast->line);
            else if (both_int) emit_gt_int(gen, dst, rl, r, ast->line);
            else if (both_float) emit_gt_f(gen, dst, rl, r, ast->line);
            else emit_gt(gen, dst, rl, r, ast->line);
            break;
        case TOK_LE:
            if (both_int && rhs_imm) emit_le_int_imm(gen, dst, rl, rhs_imm_val, ast->line);
            else if (both_int) emit_le_int(gen, dst, rl, r, ast->line);
            else if (both_float) emit_le_f(gen, dst, rl, r, ast->line);
            else emit_le(gen, dst, rl, r, ast->line);
            break;
        case TOK_GE:
            if (both_int && rhs_imm) emit_ge_int_imm(gen, dst, rl, rhs_imm_val, ast->line);
            else if (both_int) emit_ge_int(gen, dst, rl, r, ast->line);
            else if (both_float) emit_ge_f(gen, dst, rl, r, ast->line);
            else emit_ge(gen, dst, rl, r, ast->line);
            break;
        // 位运算 / 移位：右操作数是整数字面量 ⇒ 走**常量化**形式（T14，省掉"装常量"那条 LOADI）。
        //   AND/OR/XOR 可交换，字面量在左边时把右值寄存器放 B、常量放 C（见上面的 lhs_bit_k）。
        //   位移类不可交换 ⇒ 只处理右操作数是字面量（移位量）的情形。
        case TOK_BITAND:
            if (rhs_bit_k)      emit_bitop_k(gen, OP_BITAND_K, dst, rl, rhs_bit_k_cidx, ast->line);
            else if (lhs_bit_k) emit_bitop_k(gen, OP_BITAND_K, dst, r,  lhs_bit_k_cidx, ast->line);
            else                emit_bitand(gen, dst, rl, r, ast->line);
            break;
        case TOK_BITOR:
            if (rhs_bit_k)      emit_bitop_k(gen, OP_BITOR_K, dst, rl, rhs_bit_k_cidx, ast->line);
            else if (lhs_bit_k) emit_bitop_k(gen, OP_BITOR_K, dst, r,  lhs_bit_k_cidx, ast->line);
            else                emit_bitor(gen, dst, rl, r, ast->line);
            break;
        case TOK_BITXOR:
            if (rhs_bit_k)      emit_bitop_k(gen, OP_BITXOR_K, dst, rl, rhs_bit_k_cidx, ast->line);
            else if (lhs_bit_k) emit_bitop_k(gen, OP_BITXOR_K, dst, r,  lhs_bit_k_cidx, ast->line);
            else                emit_bitxor(gen, dst, rl, r, ast->line);
            break;
        case TOK_SHL:
            if (rhs_bit_k)      emit_bitop_k(gen, OP_SHL_K, dst, rl, rhs_bit_k_cidx, ast->line);
            else                emit_shl(gen, dst, rl, r, ast->line);
            break;
        case TOK_SHR:
            if (rhs_bit_k)      emit_bitop_k(gen, OP_SHR_K, dst, rl, rhs_bit_k_cidx, ast->line);
            else                emit_shr(gen, dst, rl, r, ast->line);
            break;
        case TOK_USHR:
            if (rhs_bit_k)      emit_bitop_k(gen, OP_USHR_K, dst, rl, rhs_bit_k_cidx, ast->line);
            else                emit_ushr(gen, dst, rl, r, ast->line);
            break;
        case TOK_IN:       reg_encode_iABC(gen->chunk, OP_IN, dst, rl, r, ast->line); break;
        // not in = in + not（此前完全没处理 ⇒ 结果直接是左操作数本身 ✗）
        case TOK_NOT_IN:
            reg_encode_iABC(gen->chunk, OP_IN, dst, rl, r, ast->line);
            emit_not(gen, dst, dst, ast->line);
            break;
        default:
            // 字符串拼接用 STRCAT
            if (op == TOK_PLUS) {
                emit_strcat(gen, dst, rl, r, ast->line);
            }
            break;
    }
    if (r_is_temp) reg_free(gen, r);
    // ⚠ 只释放**借来的**临时寄存器。原先写的是 `if (rl != dst) reg_free(gen, rl)` ——
    //   那在"左值是变量、rl 就是变量自己寄存器"的新路径上会把**活着的变量槽**释放掉，
    //   之后分配器把这个槽当临时寄存器复用 ⇒ 变量被就地覆盖。
    //   实测后果：`args[idx]` 里 args 被搬进 idx 所在的 R0 ⇒ 索引变成数组
    //   （「数组索引必须是数字」），连 assert/run_tests.leno 这个 runner 都跑不起来。
    if (rl_is_temp && rl != dst) reg_free(gen, rl);
}

// ============================================================================
// 一元运算
// ============================================================================

// ============================================================================
// 语句位置的 `i++` / `++i` / `i--`（T10 后续，对齐栈式的 OP_INC_LOCAL_NOPUSH）
// ----------------------------------------------------------------------------
// 作为**独立语句**时结果没人要，而通用路径（gen_unary）会先把**旧值**搬进 dst 再自增：
//     `i++` ⇒ [MOV dst, slot] + [INC slot, slot]
// 那条 MOV 纯属浪费 —— 实测 `examples/性能测试/空调用与自增隔离微基准.leno` 的
// `i++` 循环每轮就是这 2 条指令，而栈式语句位置只发 1 条 OP_INC_LOCAL_NOPUSH。
// 省掉后 `i++` 的指令数与 `i = i + 1` 持平（此前 `i++` 反而更慢 13%）。
// 边界：只处理**变量**操作数、且必须是局部量/参数（全局/upvalue 的通用路径要
// get→自增→set 三条配对，不在本快路径内）；其余形态返回 0，原样交回 gen_expr。
// 语义等价：被省掉的那条 MOV 的目标是临时寄存器，随后立刻被丢弃（语句位置无消费者）。
// ============================================================================
int try_emit_stmt_incdec(CodeGen* gen, Ast* e) {
    if (!e || e->kind != AST_UNARY) return 0;
    LenoTokenType op = e->u.unary.op;
    if (op != TOK_INC && op != TOK_DEC) return 0;
    Ast* operand = e->u.unary.operand;
    if (!operand || operand->kind != AST_VAR) return 0;   // 非变量：交回 gen_unary（会报语义错）
    SymRef* ref = &operand->u.var.ref;
    if (!((ref->kind == SYM_LOCAL || ref->kind == SYM_PARAM) && ref->index >= 0)) return 0;
    int slot = ref->index;
    if (op == TOK_INC) emit_inc(gen, slot, slot, e->line);
    else emit_dec(gen, slot, slot, e->line);
    return 1;
}

void gen_unary(CodeGen* gen, Ast* ast, int dst) {
    LenoTokenType op = ast->u.unary.op;
    Ast* operand_ast = ast->u.unary.operand;

    // ++ / -- 必须就地作用于变量的寄存器 —— 否则只改了副本，变量本身不变。
    if (op == TOK_INC || op == TOK_DEC) {
        // 索引目标 `arr[i]++`：读 → ±1 → 写回；后缀返旧值、前缀返新值
        if (operand_ast && operand_ast->kind == AST_INDEX) {
            int i_obj = gen_expr(gen, operand_ast->u.index.obj);
            int i_idx = gen_expr(gen, operand_ast->u.index.index);
            int i_old = reg_alloc(gen);
            reg_encode_iABC(gen->chunk, OP_INDEX, i_old, i_obj, i_idx, ast->line);
            int i_new = reg_alloc(gen);
            if (op == TOK_INC) emit_inc(gen, i_new, i_old, ast->line);
            else               emit_dec(gen, i_new, i_old, ast->line);
            reg_encode_iABC(gen->chunk, OP_INDEX_SET, i_new, i_obj, i_idx, ast->line);
            int i_res = ast->u.unary.is_postfix ? i_old : i_new;
            if (dst != i_res) emit_mov(gen, dst, i_res, ast->line);
            reg_free(gen, i_new);
            reg_free(gen, i_old);
            reg_free(gen, i_idx);
            reg_free(gen, i_obj);
            return;
        }
        // 字段目标 `obj.x++` / `this.x++` / 方法体内裸字段 `x++`（语义已改写成 self.x）：
        // 读 → ±1 → 写回；对象只求值一次（带副作用的 obj 不会被重复求值）
        if (operand_ast && operand_ast->kind == AST_FIELD_ACCESS) {
            Ast* obj_ast = operand_ast->u.field_access.obj;
            int obj_reg;
            int obj_is_temp = 0;
            if (obj_ast && obj_ast->kind == AST_VAR) {
                SymRef* oref = &obj_ast->u.var.ref;
                if ((oref->kind == SYM_LOCAL || oref->kind == SYM_PARAM) && oref->index >= 0) {
                    obj_reg = oref->index;
                } else {
                    obj_reg = gen_expr(gen, obj_ast);
                    obj_is_temp = 1;
                }
            } else {
                obj_reg = gen_expr(gen, obj_ast);
                obj_is_temp = 1;
            }
            TypeInfo* ot = infer_expr_type(gen->sem, obj_ast);
            int field_idx = operand_ast->u.field_access.field_index;
            int use_field_op = (ot && (ot->kind == TYPE_STRUCT || ot->kind == TYPE_CSTRUCT)
                                && field_idx >= 0);
            int i_old = reg_alloc(gen);
            int i_key = -1;
            if (use_field_op) {
                if (ot->kind == TYPE_STRUCT) {
                    emit_field_op(gen, OP_GET_FIELD_FAST, i_old, obj_reg, field_idx, ast->line);
                } else {
                    emit_field_op(gen, OP_GET_FIELD, i_old, obj_reg, field_idx, ast->line);
                }
            } else {
                const char* fname = operand_ast->u.field_access.field_name;
                int c = make_constant(gen, val_obj((Object*)str_copy(
                                          fname ? fname : "", fname ? (int)strlen(fname) : 0)));
                i_key = reg_alloc(gen);
                emit_loadk_to(gen, i_key, c, ast->line);
                reg_encode_iABC(gen->chunk, OP_INDEX, i_old, obj_reg, i_key, ast->line);
            }
            int i_new = reg_alloc(gen);
            if (op == TOK_INC) emit_inc(gen, i_new, i_old, ast->line);
            else               emit_dec(gen, i_new, i_old, ast->line);
            if (use_field_op) {
                emit_field_op(gen, OP_SET_FIELD, i_new, obj_reg, field_idx, ast->line);
            } else {
                reg_encode_iABC(gen->chunk, OP_INDEX_SET, i_new, obj_reg, i_key, ast->line);
            }
            int i_res = ast->u.unary.is_postfix ? i_old : i_new;
            if (dst != i_res) emit_mov(gen, dst, i_res, ast->line);
            reg_free(gen, i_new);
            if (i_key >= 0) reg_free(gen, i_key);
            reg_free(gen, i_old);
            if (ot) type_free(ot);
            if (obj_is_temp) reg_free(gen, obj_reg);
            return;
        }
        if (!operand_ast || operand_ast->kind != AST_VAR) {
            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                             "++ 和 -- 只能用于变量、字段或索引（如 i++ / obj.x++ / arr[i]++）");
            emit_loadnil_to(gen, dst, ast->line);
            return;
        }
        {
            SymRef* ref = &operand_ast->u.var.ref;
            int is_local = (ref->kind == SYM_LOCAL || ref->kind == SYM_PARAM);
            int slot;

            if (is_local) {
                slot = ref->index;
            } else {
                slot = reg_alloc(gen);
                if (ref->kind == SYM_GLOBAL) {
                    emit_getglobal_to(gen, slot, ref->index, ast->line);
                } else if (ref->kind == SYM_UPVALUE) {
                    emit_getupval_to(gen, slot, ref->index, ast->line);
                } else if (ref->kind == SYM_MODULE) {
                    reg_encode_iABx(gen->chunk, OP_GET_MODULE_VAR, slot, ref->index, ast->line);
                } else {
                    emit_loadnil_to(gen, slot, ast->line);
                }
            }

            if (ast->u.unary.is_postfix) {
                // 后缀：表达式取旧值，变量随后自增/自减
                if (dst != slot) emit_mov(gen, dst, slot, ast->line);
                if (op == TOK_INC) emit_inc(gen, slot, slot, ast->line);
                else emit_dec(gen, slot, slot, ast->line);
            } else {
                // 前缀：先自增/自减，表达式取新值
                if (op == TOK_INC) emit_inc(gen, slot, slot, ast->line);
                else emit_dec(gen, slot, slot, ast->line);
                if (dst != slot) emit_mov(gen, dst, slot, ast->line);
            }

            if (!is_local) {
                if (ref->kind == SYM_GLOBAL) {
                    emit_setglobal(gen, slot, ref->index, ast->line);
                } else if (ref->kind == SYM_UPVALUE) {
                    emit_setupval(gen, slot, ref->index, ast->line);
                } else if (ref->kind == SYM_MODULE) {
                    reg_encode_iABx(gen->chunk, OP_SET_MODULE_VAR, slot, ref->index, ast->line);
                }
                reg_free(gen, slot);
            }
            return;
        }
    }

    // ★ 操作数是**普通局部变量/参数**时不必先搬进临时寄存器（与 gen_binop 的 rl_direct 同一手法）：
    //   一元指令都是 iABC「A = 目标、B = 源」，**B 可以直接是变量自己的寄存器**（dst≠src 是允许的，
    //   handler 也是"先读 R[B] 再写 R[A]"）⇒ 省掉原先那条多余的 OP_MOV。
    //   实测（⑤-ag，光线追踪）：`var t = -b - sq` 原编成 `MOV r15,b + NEG r14,r15 + SUB_F` 三条，
    //   现在是 `NEG r14,b + SUB_F` 两条 —— 与 Lua 的 `UNM + SUB` 条数持平；
    //   `hit`/`hitSingle` 各有 2 处（两个函数是全样例最热的），每次调用省 2 条派发。
    //   安全性：变量无副作用；dst 恰好是变量自己（`x = -x`）也安全（先读后写）。
    //   非普通局部量（全局/upvalue）仍走 gen_expr —— 它们需要真正的取值指令。
    int operand = -1;
    int operand_is_temp = 0;
    if (operand_ast && operand_ast->kind == AST_VAR) {
        SymRef* oref = &operand_ast->u.var.ref;
        if ((oref->kind == SYM_LOCAL || oref->kind == SYM_PARAM) && oref->index >= 0) {
            operand = oref->index;
        }
    }
    if (operand < 0) {
        operand = gen_expr(gen, operand_ast);
        operand_is_temp = 1;
    }

    switch (op) {
        case TOK_MINUS:    emit_neg(gen, dst, operand, ast->line); break;
        case TOK_NOT:       emit_not(gen, dst, operand, ast->line); break;
        case TOK_BITNOT:    emit_bitnot(gen, dst, operand, ast->line); break;
        default:            emit_mov(gen, dst, operand, ast->line); break;
    }
    // 只有"借来的临时寄存器"才归还（变量自己的槽位绝不能 free，见 reg_free 的说明）
    if (operand_is_temp) reg_free(gen, operand);
}

// ============================================================================
// 函数调用
// ============================================================================

// 调用点补齐默认参数（与栈式实现同一口径）。
//   fdef：被调函数的 AST_FUNC_DEF（可为 NULL）
//   self_offset：params[0] 是否是隐式 self（方法 1，普通函数 0）
//   缺失的默认值依次求值写入 R[base+1+provided ..]；返回实际应传的参数个数。
static int fill_default_args(CodeGen* gen, Ast* fdef, int self_offset,
                             int nargs, int base, int line) {
    if (!fdef || fdef->kind != AST_FUNC_DEF) return nargs;
    int pcnt = fdef->u.func.pcnt;
    int expected = pcnt - self_offset;
    if (expected <= nargs) return nargs;
    for (int i = nargs; i < expected; i++) {
        int pi = i + self_offset;
        Ast* d = (fdef->u.func.param_defaults && pi < pcnt) ? fdef->u.func.param_defaults[pi] : NULL;
        if (d) {
            gen_expr_to(gen, d, base + 1 + i);
        } else {
            emit_loadnil_to(gen, base + 1 + i, line);
        }
    }
    return expected;
}

// clib 方法调用 → OP_CLIB_CALL（成功返回 1）。
//   寄存器布局（VM 直接把 &R[A] 当 Value* 传给 FFI）：
//     R[A]   = clib 库对象
//     R[A+1] = 函数名字符串
//     R[A+2..A+1+nargs] = 实参
//   指令后紧跟：ret_type_kind(1) + arg_types[nargs](1 each)
//   —— 与栈式 op_clib_call.inc 的语义一致（类型用于 str8/str16 自动转换与参数窄化）
#define CLIB_CALL_MAX_ARGS 12   // 与 FFI_MAX_ARGS 口径一致（Win64/AAPCS64 上限）

static int gen_clib_call(CodeGen* gen, Ast* obj_ast, const char* fname,
                         AstList* args, int nargs, int dst, int line) {
    TypeInfo* ot = infer_expr_type(gen->sem, obj_ast);
    if (!ot || ot->kind != TYPE_CLIB || !ot->struct_name) {
        if (ot) type_free(ot);
        return 0;
    }
    char sname[BUFFER_SMALL];
    snprintf(sname, sizeof(sname), "%s", ot->struct_name);
    type_free(ot);
    // ★ 2026-12-14：超限时**不能**继续生成 —— 原来 C 操作数写真实 nargs、尾部类型只写
    //   min(nargs,12) 个字节 ⇒ 字节码自相矛盾，序列化往返被 verifier 拒绝，外层报
    //   「内存反序列化失败(6)」（语义阶段另有同口径报错，这里是兜底，防畸形字节码落盘）。
    //   ⚠ 必须在确认「确实是 clib 调用」之后检查：gen_method_call 对**所有**方法调用/
    //   隐式 self 调用都会先调本函数（edgeAA/triFillAA 等 16~20 实参的普通调用曾在此误报）
    if (nargs > CLIB_CALL_MAX_ARGS) {
        error_add_fmt(ERR_SEMANTIC, line,
                      "clib 调用参数过多：最多 %d 个（FFI 调用上限），实际 %d 个",
                      CLIB_CALL_MAX_ARGS, nargs);
        return 1;
    }

    Symbol* clib_sym = scope_resolve(gen->sem->root_scope, sname);
    if (!clib_sym) clib_sym = scope_resolve(gen->sem->current, sname);
    if (!clib_sym) return 0;

    // 查函数签名（导入的 clib 也已由语义阶段填好签名；查不到才退化为 I32）
    int ret_kind = TYPE_I32;
    int arg_kinds[CLIB_CALL_MAX_ARGS];
    int lim = nargs < CLIB_CALL_MAX_ARGS ? nargs : CLIB_CALL_MAX_ARGS;
    for (int i = 0; i < CLIB_CALL_MAX_ARGS; i++) arg_kinds[i] = TYPE_I32;
    for (int i = 0; i < clib_sym->clib_func_count; i++) {
        if (clib_sym->clib_func_names[i] && strcmp(clib_sym->clib_func_names[i], fname) == 0) {
            TypeInfo* rt = clib_sym->clib_func_return_types
                               ? clib_sym->clib_func_return_types[i] : NULL;
            ret_kind = rt ? (int)rt->kind : (int)TYPE_I32;
            if (clib_sym->clib_func_param_types && clib_sym->clib_func_param_types[i]) {
                for (int j = 0; j < lim; j++) {
                    TypeInfo* pt = clib_sym->clib_func_param_types[i][j];
                    if (pt) arg_kinds[j] = (int)pt->kind;
                }
            }
            break;
        }
    }

    int base = reg_alloc_block(gen, 2 + nargs);
    gen_expr_to(gen, obj_ast, base);                       // 库对象
    int nc = make_constant(gen, val_obj((Object*)str_copy(fname, (int)strlen(fname))));
    emit_loadk_to(gen, base + 1, nc, line);                // 函数名
    for (int i = 0; i < nargs; i++) {
        gen_expr_to(gen, args->items[i], base + 2 + i);
    }

    reg_encode_iABC(gen->chunk, OP_CLIB_CALL, base, 0, nargs, line);
    chunk_write(gen->chunk, (uint8_t)(ret_kind & 0xFF), line);
    for (int i = 0; i < lim; i++) {
        chunk_write(gen->chunk, (uint8_t)(arg_kinds[i] & 0xFF), line);
    }

    if (base != dst) emit_mov(gen, dst, base, line);
    reg_free_block(gen, base);
    return 1;
}

// 两个表达式是否"显然是同一个对象引用"（只认**无副作用**的形态：变量 / 字段链）。
// 用途：判断方法调用的 args[0] 是不是语义分析插进来的**接收者副本**（见 gen_method_call
//   里 self_in_args 的说明）。必须**保守**：不确定就返回 0 —— 返回 0 的后果只是多补一条
//   self 副本 MOV（布局反而更稳），而误判成 1 会让实参整体错位一格 ✗。
//   `a.add(a)` 这种"第一个实参恰好和接收者同名"的情形返回 1 也是对的：那正是语义分析把
//   receiver 插进 args[0] 的形态（真要多传一份同名实参，args[0] 才是它）。
static int expr_same_ref(Ast* a, Ast* b) {
    if (!a || !b) return 0;
    if (a == b) return 1;
    if (a->kind != b->kind) return 0;
    if (a->kind == AST_VAR) {
        return a->u.var.name && b->u.var.name && strcmp(a->u.var.name, b->u.var.name) == 0;
    }
    if (a->kind == AST_FIELD_ACCESS) {
        const char* fa = a->u.field_access.field_name;
        const char* fb = b->u.field_access.field_name;
        if (!fa || !fb || strcmp(fa, fb) != 0) return 0;
        return expr_same_ref(a->u.field_access.obj, b->u.field_access.obj);
    }
    return 0;
}

// 跨模块 struct 方法的符号表条目（补齐默认参数用）。
//   为什么不能只查 func_table：那张表是**本编译单元**的（键 "Struct::method"），
//   跨模块时被调方法的 AST 在别的模块里 ⇒ 只能查导入模块的符号表。
//   与 infer_field_type 的"跨模块 struct"那一级查找（遍历 imported_modules 查 find_struct）同一口径。
static ModuleStructMethod* find_imported_struct_method(Semantic* sem, const char* struct_name,
                                                      const char* method_name) {
    if (!sem || !struct_name || !method_name || !method_name[0]) return NULL;
    char key[BUFFER_SMALL];
    snprintf(key, sizeof(key), "%s::%s", struct_name, method_name);
    for (int mi = 0; mi < sem->imported_module_count; mi++) {
        ImportedModuleInfo* mod = &sem->imported_modules[mi];
        if (!mod->sym_table) continue;
        ModuleStructSymbol* ss = module_symbol_table_find_struct(mod->sym_table, struct_name);
        if (!ss || !ss->methods) continue;
        for (int k = 0; k < ss->method_count; k++) {
            if (ss->methods[k].name && strcmp(ss->methods[k].name, key) == 0) {
                return &ss->methods[k];
            }
        }
    }
    // ★ 2026-11-04：跨模块 **extend** 的方法不在目标 struct 的 methods 里，而在扩展模块
    //   符号表的 extends 段 ⇒ 同口径再扫一遍。缺了这段，`extend` 方法的默认参数永远补不上：
    //   实测 `extend` 的 `func dmg(int n = 5)`，`p.dmg()` 在方法体里报
    //   「减法: null 不能参与运算」（--check 却是过的 ✗）。
    for (int mi = 0; mi < sem->imported_module_count; mi++) {
        ImportedModuleInfo* mod = &sem->imported_modules[mi];
        if (!mod->sym_table) continue;
        ModuleSymbolTable* t = mod->sym_table;
        for (int ei = 0; ei < t->extend_count; ei++) {
            ModuleExtendSymbol* ex = &t->extends[ei];
            if (!ex->type_name || strcmp(ex->type_name, struct_name) != 0) continue;
            for (int k = 0; k < ex->method_count; k++) {
                if (ex->methods[k].name && strcmp(ex->methods[k].name, method_name) == 0) {
                    return &ex->methods[k];
                }
            }
        }
    }
    return NULL;
}

// 生成 obj.name(实参...) 的方法调用：
//   R[base] = R[base].name    （OP_GET_METHOD，产出绑定方法 / native）
//   R[base+1..] = 实参（不足的按默认参数补齐）
//   CALL R[base], nargs, 1
static void gen_method_call(CodeGen* gen, Ast* obj_ast, const char* mname,
                            AstList* args, int nargs, int dst, int line) {
    // clib 库对象的方法调用（`lib.strerror(2)`）走 FFI 专用指令
    if (gen_clib_call(gen, obj_ast, mname, args, nargs, dst, line)) return;

    // ★ 融合：`arr.add(x)` → OP_ARRAY_APPEND（一条指令，省掉方法派发）
    // ----------------------------------------------------------------------------
    // 通用路径要发 4 条指令：MOV(接收者) + MOV(实参) + GET_METHOD("add") + CALL，
    // 走完整的方法查找/绑定/调用；而 add 是数组的**内建方法**，语义与 OP_ARRAY_APPEND
    // 完全一致（都是"追加 + 返回新长度"，已实测两侧都是 3/1 ✓），所以直接发融合指令。
    // 栈式 codegen 早就有这个融合（OP_ARRAY_APPEND_NOPUSH），我们一直没有 ⇒
    // `arr.add(x)` 密集的代码（如"原始快速排序"）因此慢：30 万次 add 我们 4.91ms vs 栈式 3.99ms。
    // 安全性：仅当接收者**静态类型是数组**时才融合（`.add` 也只有数组有）；
    // 实参恰 1 个（数组内建方法不插隐式 self，与 struct 方法不同）。
    if (nargs == 1 && mname && strcmp(mname, "add") == 0) {
        TypeInfo* recv_type = cg_decl_type_of(gen, obj_ast);   // 借用，勿释放
        int recv_owned = 0;
        if (!recv_type) { recv_type = infer_expr_type(gen->sem, obj_ast); recv_owned = 1; }
        int is_array_recv = (recv_type && recv_type->kind == TYPE_ARRAY);
        if (is_array_recv) {
            int obj_reg = gen_expr(gen, obj_ast);
            int val_reg = reg_alloc(gen);
            // ★ 2026-12-04（压测）：容器字面量按元素类型逐项转换（`Array[Array[int]] a; a.add([true])`）
            cg_gen_typed_initializer(gen, args->items[0], val_reg, recv_type->element_type);
            if (recv_type->element_type) {
                cg_cast_value_to(gen, recv_type->element_type->kind, args->items[0], val_reg, line);
            }
            // ARRAY_APPEND: append R[val] to R[obj]；R[val] 被写成长度（need_result=1）
            reg_encode_iABC(gen->chunk, OP_ARRAY_APPEND, val_reg, obj_reg, 1, line);
            if (val_reg != dst) emit_mov(gen, dst, val_reg, line);
            reg_free(gen, val_reg);
            reg_free(gen, obj_reg);
            if (recv_owned) type_free(recv_type);
            return;
        }
        if (recv_owned) type_free(recv_type);
    }

    // 查方法定义（语义分析按 "Struct::method" 注册），用于补齐默认参数
    Ast* mdef = NULL;
    // 接收者的静态 struct 名（ot 下一行就被释放，先拷出来给后面的融合指令用）
    char recv_struct_name[BUFFER_SMALL];
    recv_struct_name[0] = '\0';
    TypeInfo* ot = infer_expr_type(gen->sem, obj_ast);
    if (ot && ot->kind == TYPE_STRUCT && ot->struct_name && mname) {
        snprintf(recv_struct_name, sizeof(recv_struct_name), "%s", ot->struct_name);
        char key[BUFFER_SMALL];
        snprintf(key, sizeof(key), "%s::%s", ot->struct_name, mname);
        mdef = func_table_find(&gen->sem->func_table, key);
    }
    if (ot) type_free(ot);

    // DCE：方法引用 —— 接收者静态类型已知 ⇒ (类型,名) 精确命中；未知（face / 泛型 / any）
    //   或不是 struct ⇒ 名字通配（再由"所属类型是否被引用"过滤，见 leno_dce.h）
    dce_note_method_ref(recv_struct_name[0] ? recv_struct_name : NULL, mname);

    // ⚠ 方法调用的实参列表**已含隐式 self**（语义分析插入，args[0] = self），
    //   所以这里按 self_offset=0 补齐：缺失的默认值对应 params[i]（i = nargs..pcnt-1）
    //
    // ★ 跨模块 struct 方法：上面那条 `func_table_find` 只查**本编译单元**的表 ⇒ 被调方法
    //   在别的模块里时 mdef 恒为 NULL ⇒ 缺失的默认值没人补、expected 停在 nargs ⇒
    //   VM 按未初始化槽位读形参（实测 `s.get()` 得 `<object>`、`s.sum(10)` 得随机整数，
    //   且**完全不报错**）✗。回落到导入模块的符号表（`ModuleStructMethod::param_count` /
    //   `param_default_texts`，与 gen_module_call_prep 同一口径）。
    ModuleStructMethod* msm = NULL;
    // ⚠ 不能只查 `!mdef`：`use mod.(StructType)` 导入类型时，本编译单元的 func_table 里会留下
    //   一个**非 AST** 的 "Struct::method" 条目 ⇒ mdef 非 NULL 但 `kind != AST_FUNC_DEF`，
    //   于是旧的 `if (!mdef && ...)` 既不查符号表、`fill_default_args` 又立刻返回 nargs
    //   ⇒ 省略的实参仍是 null（实测：`use m.(Counter)` 后 `c.add(1)` 报「null 不能参与运算」，
    //   而用限定名 `new m.Counter()` 正常）。这里改成"只要拿得到符号表就查"，
    //   真正决定用哪条路的是下面的 mdef_usable。
    if (recv_struct_name[0] && mname) {
        msm = find_imported_struct_method(gen->sem, recv_struct_name, mname);
    }
    // 只有**真 AST** 才拿得到默认值表达式（gen_expr 求值）；否则交给符号表文本路径
    int mdef_usable = (mdef && mdef->kind == AST_FUNC_DEF);
    // 符号表的 param_count **不含 self**，而调用点 args 含 ⇒ 两者都换算成"含 self 的口径"再比
    int expected = nargs;
    if (mdef_usable && mdef->u.func.pcnt > expected) {
        expected = mdef->u.func.pcnt;
    } else if (msm && msm->param_count + 1 > expected) {
        expected = msm->param_count + 1;
    }

    // ★★ args 是否含**隐式 self** —— 槽位布局的分水岭。
    //   语义分析只对"接收者是变量/字段链"的形态把 receiver 插进 args[0]（`a.f(x)` ⇒ args=[a,x]）；
    //   **链式接收者**（`m.mk().f(x)`、`new T().f(x)`、`f().g()`）不会插。
    //   而下面补默认值原先一律按"含 self"的坐标写槽位 ⇒ 链式形态整体错一格：
    //   `m.mkCalc().plus()` 会先把 nil 填到 `plus` 的形参槽、真默认值填到**没人读的**下一格 ⇒
    //   运行期形参是 null（静默错值 ✗，见 LenoDocsSrc/site/archive/多线程struct与模块全局变量问题记录.html §9.3）。
    //   这里先归一化：不含 self 时**补一个 self 副本**（一条 MOV，不重复求值接收者），
    //   使布局恒为 `R[base]=receiver、R[base+1]=self、R[base+2..]=实参`
    //   —— 正是 VM 侧 OP_INVOKE_METHOD_TYPED 的口径（R[A]=receiver、实参在 R[A+1..A+B]，
    //     且运行期它自己用 `R(A+1)==receiver` 判断 self 在不在实参里）。
    int self_in_args = 0;
    if (nargs > 0 && args->items[0]) {
        self_in_args = (args->items[0] == obj_ast) || expr_same_ref(args->items[0], obj_ast);
    }
    int param_total = -1;                 // 形参总数（**不含** self）
    if (mdef_usable) {
        param_total = mdef->u.func.pcnt - 1;
    } else if (msm) {
        param_total = msm->param_count;
    }
    int provided = nargs;                 // 已提供的**真实**参数个数（不含 self）
    if (self_in_args && provided > 0) provided--;
    // 实参起始槽（相对 base）：**只对 struct 方法**做"补 self 副本"的归一化 ——
    //   非 struct 接收者（dict / native / 一等函数字段…）走的不是 OP_INVOKE_METHOD_TYPED
    //   那套布局（args[0] 从来不是 receiver），挪槽位会把它们的实参整体错位 ✗
    int arg_slot0 = 1;
    if (param_total >= 0 && !self_in_args) arg_slot0 = 2;
    // B 操作数要覆盖到最高的实参槽（base+B）——补 nil/默认值的槽可能比 nargs 更靠后
    if (param_total >= 0 && 1 + param_total > expected) expected = 1 + param_total;
    if (nargs > 0 && arg_slot0 + nargs - 1 > expected) expected = arg_slot0 + nargs - 1;

    // 基址寄存器：dst 恰好是"刚分配的临时寄存器"（或已在临时区之上）时直接用它，
    //   这样结果天然落在 dst，省掉收尾的 MOV（与全局函数直呼 OP_CALL_GLOBAL_FUNC 同一手法）。
    int dst_safe = (dst + 1 == gen->next_reg || dst >= gen->next_reg);
    int base = dst_safe ? dst : reg_alloc_block(gen, expected + 1);
    // ★ 抬高寄存器高水位**并**丢掉落在 [base, base+expected] 里的陈旧空闲槽位：
    //   dst_safe 分支不经过 reg_alloc_block（不会清空闲栈），陈旧槽位若落在实参区
    //   就会被求值实参时的 reg_alloc 发出去、把实参盖掉（见 reg_reserve_call_block）。
    reg_reserve_call_block(gen, base, expected + 1);

    // ★ 求值顺序：**先实参（含默认值）后接收者**。
    //   原先"先接收者、后实参"会让实参的取值指令夹在 OP_GET_METHOD 与 OP_CALL 之间，
    //   而 OP_GET_METHOD 里那个"下一条是 CALL 就不分配绑定方法、直接调原生"的窥孔
    //   要求两者**紧邻** —— 隔着一条 LOADK 就不生效，于是每次方法调用都要
    //   bound_method_new() 分配一个绑定方法。实测 `d.has("key1")`（带实参）
    //   因此比栈式慢 4 倍（100 万次 89ms vs 22ms），而 `.len()`（无实参）反而更快。
    //   安全性：接收者只写到 base（不碰 base+1..base+expected），实参区已用
    //   next_reg 预留（上面的 need），所以先后求值互不影响。
    for (int i = 0; i < nargs; i++) {
        gen_expr_to(gen, args->items[i], base + arg_slot0 + i);
    }
    // ★ 2026-12-04（压测）：内建容器方法（`insert` / `set` / `remove` / `has` …）的实参按
    //   **元素/值的声明类型**补 CAST。它们是 native 方法，参数原样进 C 侧（不做隐式加宽）
    //   ⇒ `Array[int] b; b.insert(0, true)` 此前把 bool 直接存进数组（静态类型却说是 int）✗
    if (mname && (strcmp(mname, "add") == 0 || strcmp(mname, "insert") == 0 ||
                  strcmp(mname, "set") == 0 || strcmp(mname, "remove") == 0 ||
                  strcmp(mname, "has") == 0 || strcmp(mname, "index_of") == 0)) {
        TypeInfo* rt = cg_decl_type_of(gen, obj_ast);
        int owned = 0;
        if (!rt) { rt = infer_expr_type(gen->sem, obj_ast); owned = 1; }
        if (rt) {
            int aidx = -1;
            TypeInfo* target_t = NULL;
            if (rt->kind == TYPE_ARRAY && rt->element_type) {
                target_t = rt->element_type;
                if (strcmp(mname, "add") == 0) aidx = 0;
                else if (strcmp(mname, "insert") == 0) aidx = 1;
                // ⚠ `remove(i)` 的参数是**下标 int**，不是元素 ⇒ 绝不能按元素类型转！
                else if (strcmp(mname, "has") == 0 || strcmp(mname, "index_of") == 0) aidx = 0;
            } else if (rt->kind == TYPE_DICT) {
                if (strcmp(mname, "set") == 0 && rt->value_type) {
                    target_t = rt->value_type; aidx = 1;
                } else if (strcmp(mname, "has") == 0 && rt->key_type) {
                    target_t = rt->key_type; aidx = 0;
                }
            }
            if (target_t && aidx >= 0 && aidx < nargs) {
                Ast* av = args->items[aidx];
                int slot = base + arg_slot0 + aidx;
                if ((target_t->kind == TYPE_ARRAY || target_t->kind == TYPE_DICT) && av &&
                    (av->kind == AST_ARRAY || av->kind == AST_DICT)) {
                    // 容器字面量：重新按声明元素/值类型生成（覆盖刚才的裸生成）
                    cg_gen_typed_initializer(gen, av, slot, target_t);
                } else {
                    cg_cast_value_to(gen, target_t->kind, av, slot, line);
                }
            }
            if (owned) type_free(rt);
        }
    }
    // 缺失形参补齐：**只按"不含 self"的形参下标 k 走一遍**，槽位恒为 `base + 2 + k`。
    //   · mdef 有默认值表达式 ⇒ 直接求值（AST 口径最准；param_defaults 的下标**含 self** ⇒ k+1）
    //   · 否则用导入模块符号表的**文本**（跨模块 + `use` 留下的桩都靠它；下标不含 self ⇒ k）
    //   · 都没有 ⇒ 发 nil（与旧行为一致，不再无声无息）
    // 这样"含 self / 不含 self"两种形态的坐标就统一了（见上面 self_in_args 那段注释）。
    if (param_total >= 0) {
        for (int k = provided; k < param_total; k++) {
            int slot = base + 2 + k;
            int done = 0;
            if (mdef_usable && mdef->u.func.param_defaults) {
                int pi = k + 1;
                if (pi < mdef->u.func.pcnt && mdef->u.func.param_defaults[pi]) {
                    gen_expr_to(gen, mdef->u.func.param_defaults[pi], slot);
                    done = 1;
                }
            }
            if (!done && msm && msm->param_default_texts && k < msm->param_count &&
                msm->param_default_texts[k]) {
                gen_default_value_from_text_to(gen, slot, msm->param_default_texts[k], line);
                done = 1;
            }
            if (!done) emit_loadnil_to(gen, slot, line);
        }
    }

    gen_expr_to(gen, obj_ast, base);
    // 不含 self 的形态：补 self 副本（放在接收者求值**之后** ⇒ 只是寄存器复制，
    // 不会把 `m.mk()` 这类有副作用的接收者表达式求值两次）
    if (!self_in_args && param_total >= 0) {
        emit_mov(gen, base + 1, base, line);
    }

    int mlen = (int)strlen(mname);
    ObjString* nameStr = str_copy(mname, mlen);
    int name_const = make_constant(gen, val_obj((Object*)nameStr));

    // ★ struct 方法调用融合（对齐栈式 OP_INVOKE_METHOD_TYPED）：
    //   「取方法 + 调用」合成一条 ⇒ 省 1 次指令派发 + 每次调用一次 ObjBoundMethod 分配
    //   + OP_CALL 里"receiver 是否在实参首位"的去重判断。
    //   只在编译期**已确证**「接收者静态类型是 struct，且该 struct 有这个方法」时发：
    //   mdef 来自 func_table 的 "<Struct>::<method>" 键（即脚本方法）、且非 async。
    //   运行期仍按**实际类型**分发 ⇒ 语义与老路径一致；`t.cb()` 这类**函数类型字段**
    //   调用因为没有 mdef，照旧走 OP_GET_METHOD 的"退化为取字段"分支，不受影响。
    int can_fuse = (recv_struct_name[0] != '\0' && mdef && mdef->kind == AST_FUNC_DEF &&
                    !mdef->u.func.is_async && expected >= 0 && expected <= 255);
    if (can_fuse) {
        int type_const = make_constant(gen, val_obj((Object*)str_copy(
                                                  recv_struct_name,
                                                  (int)strlen(recv_struct_name))));
        reg_encode_iABC(gen->chunk, OP_INVOKE_METHOD_TYPED, base, expected, 0, line);
        chunk_write(gen->chunk, (uint8_t)((name_const >> 8) & 0xFF), line);
        chunk_write(gen->chunk, (uint8_t)(name_const & 0xFF), line);
        chunk_write(gen->chunk, (uint8_t)((type_const >> 8) & 0xFF), line);
        chunk_write(gen->chunk, (uint8_t)(type_const & 0xFF), line);
    }
    // C 为 0 或超 8 位 → 紧随一条 EXTRAARG 携带 24 位常量索引
    else if (name_const == 0 || name_const > 255) {
        reg_encode_iABC(gen->chunk, OP_GET_METHOD, base, base, 0, line);
        reg_encode_iAx(gen->chunk, OP_EXTRAARG, name_const, line);
    } else {
        reg_encode_iABC(gen->chunk, OP_GET_METHOD, base, base, name_const, line);
    }

    // ★ async 方法（`async func wait()`）必须和全局/局部 async 函数一样走
    //   **协程创建**路径（OP_ASYNC_CALL），不能直接 CALL：
    //   直接 CALL 会让方法体在**调用者帧**里同步执行、`vm.current_coroutine` 为 NULL，
    //   方法体里第一句 `await asyncs.sleep(...)` 就报「async.sleep 只能在 async 函数中
    //   调用」（examples/async await/struct 方法 + async.leno 整段不执行，
    //   栈式正常输出两行 Timer 完成）。与栈式 codegen 同口径
    //   （D:\CLeno\Leno 的 codegen_expr.c：method_def->u.func.is_async → OP_ASYNC_CALL）。
    if (can_fuse) {
        // 调用已由上面的 OP_INVOKE_METHOD_TYPED 完成 —— **不再发** OP_CALL。
        // （B 操作数用的就是这里的 expected，与实参布局一致：R[base]=receiver、
        //   R[base+1]=self 副本、R[base+2..base+expected]=实参。）
    } else if (mdef && mdef->kind == AST_FUNC_DEF && mdef->u.func.is_async) {
        reg_encode_iABC(gen->chunk, OP_ASYNC_CALL, base, expected, 0, line);
    } else {
        emit_call(gen, base, expected, 1, line);
    }
    // base == dst 时结果已就位、且**不能释放 dst**（那是调用方的目标寄存器，
    // 释放掉会被分配器当临时寄存器复用 —— 与前面全局函数直呼同一处陷阱）
    if (base != dst) {
        emit_mov(gen, dst, base, line);
        reg_free_block(gen, base);
    }
    }

// 被调函数是不是 async？
// ----------------------------------------------------------------------------
// 两个来源取**或**（与栈式 codegen 同口径）：
//   ① func_table 里的函数定义 —— 只是"表里这个名字没被同名局部函数覆盖"时才可靠；
//   ② 语义遍**当场**捕获的 `ast->u.call.callee_is_async`。
// 为什么必须看 ②：func_table 是**按名字**的全局表（无作用域信息），局部函数会覆盖
// 同名全局条目，而 codegen 在整个语义遍**之后**才查表 ⇒ ① 可能拿到被污染的定义。
// 实测（examples/async await/test_edge_async.leno）：closure_capture 里的局部
// `func inner()` 覆盖了顶层 `async func inner()`，于是 outer 里的 `await inner()`
// 被编成**同步 CALL**（那个 inner 不是 async），await 拿到张冠李戴的结果、
// triple 的返回值变成 `triple_inner_result`（期望 `triple_outer_inner_result`）。
// 语义遍是按源码顺序单遍走的：捕获时点早于后续同名局部函数的登记，所以 ② 是对的。
static int is_async_callee(Ast* ast, Ast* fdef) {
    if (fdef && fdef->kind == AST_FUNC_DEF && fdef->u.func.is_async) return 1;
    return ast && ast->u.call.callee_is_async;
}

// ----------------------------------------------------------------------------
// 求值调用实参到 R[base+1 + 形参槽]
//   ★ 2026-11-03：命名实参在语义阶段被按形参名**重排**（args 列表 = 形参顺序），
//    但用户书写的顺序可能不同 —— 有副作用时按重排后的顺序求值会静默换序 ✗。
//    ast->u.call.arg_eval 记录了**书写顺序**的 (节点, 目标槽)，这里照它求值；
//   没有命名实参时为 NULL ⇒ 退回原位顺序循环（零行为变化）。
// ----------------------------------------------------------------------------
static void gen_call_args_to(CodeGen* gen, Ast* ast, int base, Ast* fdef) {
    if (ast->u.call.arg_eval && ast->u.call.arg_eval_slots &&
        ast->u.call.arg_eval_count > 0) {
        for (int e = 0; e < ast->u.call.arg_eval_count; e++) {
            int slot = ast->u.call.arg_eval_slots[e];
            TypeInfo* pt = (fdef && fdef->kind == AST_FUNC_DEF && fdef->u.func.param_types &&
                            slot >= 0 && slot < fdef->u.func.pcnt)
                               ? fdef->u.func.param_types[slot] : NULL;
            // ★ 2026-12-04（压测）：`take([true])`（形参 Array[int]）也要逐元素转换
            cg_gen_typed_initializer(gen, ast->u.call.arg_eval[e], base + 1 + slot, pt);
        }
    } else {
        for (int i = 0; i < ast->u.call.args.count; i++) {
            TypeInfo* pt = (fdef && fdef->kind == AST_FUNC_DEF && fdef->u.func.param_types &&
                            i < fdef->u.func.pcnt)
                               ? fdef->u.func.param_types[i] : NULL;
            cg_gen_typed_initializer(gen, ast->u.call.args.items[i], base + 1 + i, pt);
        }
    }

    // ★ 2026-11-11（奇葩组合压测）：形参是 `Ptr[T]` 时给实参补发 element_type 标注。
    //   裸 `void*` 自己不带元素类型：`useBuf(ffi.malloc(8))`（形参 `Ptr[u8]`）在函数体里
    //   `p[0]` 会报「需要 Ptr[T] 类型指针」—— 而先把实参存进 `Ptr[u8]` 变量再传就正常。
    //   标注点与 var_decl / 变量赋值 / 函数返回同源（值落到静态类型已知的位置）。
    //   命名实参已由语义阶段按形参名重排（args / arg_eval_slots 都是形参序）⇒ 按槽位对齐。
    if (fdef && fdef->kind == AST_FUNC_DEF && fdef->u.func.param_types) {
        int pc = fdef->u.func.pcnt;
        int na = (int)ast->u.call.args.count;
        for (int i = 0; i < pc && i < na; i++) {
            TypeInfo* pt = fdef->u.func.param_types[i];
            if (pt && pt->kind == TYPE_PTR_GENERIC && pt->element_type) {
                emit_ptr_elem_annotation(gen, base + 1 + i, pt->element_type, ast->line);
            }
        }
    }
}

void gen_call(CodeGen* gen, Ast* ast, int dst) {
    Ast* callee = ast->u.call.callee;
    int nargs = ast->u.call.args.count;

    // --- 方法调用：obj.name(args) ---
    //   语义分析对 `s.len()` 这类会给出 AST_FIELD_ACCESS 或 AST_INDEX("len")，
    //   两种形态都走同一套：GET_METHOD 得到绑定方法后再 CALL。
    // 注：`t.cb()`（func 类型字段）与 `self.on_click()` 也走 gen_method_call ——
    //   运行期 OP_GET_METHOD 找不到同名方法时会退化为"取同名字段"，
    //   字段里就是一等函数值，随后的 CALL 直接调它（见 vm_run.inc 的 OP_GET_METHOD）。
    if (callee && callee->kind == AST_FIELD_ACCESS) {
        gen_method_call(gen, callee->u.field_access.obj, callee->u.field_access.field_name,
                        &ast->u.call.args, nargs, dst, ast->line);
        return;
    }
    if (callee && callee->kind == AST_INDEX && callee->u.index.index &&
        callee->u.index.index->kind == AST_STRING) {
        gen_method_call(gen, callee->u.index.obj, callee->u.index.index->u.string.value,
                        &ast->u.call.args, nargs, dst, ast->line);
        return;
    }

    // 调用约定：R[base] = callee，R[base+1 .. base+nargs] = 实参。
    // 必须整块连续分配，否则实参之间会被临时寄存器隔开（VM 按 A+i 取参）。
    if (callee && callee->kind == AST_VAR) {
        SymRef* ref = &callee->u.var.ref;

        // --- native 直接调用（CALL_NATIVE）：省掉"取函数值 + CALL" ---
        if (ref->kind == SYM_NATIVE) {
            // 加宽落地：与 gen_module_call 同一口径（见该处注释）—— 内置通道的语义
            // 白名单（visit_expr.inc 的 SYM_NATIVE 分支）同样放行 bool/bigint→int/float，
            // 这里此前也裸传 ⇒ `sleep(true)` 靠 bool 载荷碰巧=1 才没出错，bigint 进
            // val_as_int 同样是指针垃圾位。按内置函数的形参声明补发 cast。
            extern TypeKind native_get_global_function_param_type(const char* name, int param_index);
            int dst_safe = (dst >= 0) &&
                           ((dst >= gen->next_reg) ||
                            regs_available(gen, dst + 1, dst + 1 + nargs));
            int base = dst_safe ? dst : reg_alloc_block(gen, nargs + 1);
            reg_reserve_call_block(gen, base, nargs + 1);
            for (int i = 0; i < nargs; i++) {
                gen_expr_to(gen, ast->u.call.args.items[i], base + 1 + i);
                TypeInfo* widen_at = infer_expr_type(gen->sem, ast->u.call.args.items[i]);
                if (widen_at && (widen_at->kind == TYPE_BOOL || widen_at->kind == TYPE_BIGINT)) {
                    TypeKind pk = native_get_global_function_param_type(ref->name, i);
                    if (pk == TYPE_FLOAT) {
                        reg_encode_iABC(gen->chunk, OP_CAST_FLOAT, base + 1 + i, base + 1 + i, 0, ast->line);
                    } else if (pk == TYPE_INT) {
                        reg_encode_iABC(gen->chunk, OP_CAST_INT, base + 1 + i, base + 1 + i, 0, ast->line);
                    }
                }
                // infer_expr_type 返回调用方拥有的副本（唯一来源口径，见 semantic_type_utils.c）
                if (widen_at) type_free(widen_at);
            }
            ObjString* nameStr = str_copy(ref->name, (int)strlen(ref->name));
            int name_const = make_constant(gen, val_obj((Object*)nameStr));
            emit_call_native(gen, base, name_const, nargs, ast->line);
            if (base != dst) {
                emit_mov(gen, dst, base, ast->line);
                reg_free_block(gen, base);
            }
            return;
        }

        // --- 全局函数直接调用（含默认参数补齐）---
        if (ref->kind == SYM_GLOBAL_FUNC) {
            Ast* fdef = ref->name ? func_table_find(&gen->sem->func_table, ref->name) : NULL;
            int expected = (fdef && fdef->kind == AST_FUNC_DEF && fdef->u.func.pcnt > nargs)
                               ? fdef->u.func.pcnt : nargs;
            // ★ 直呼优化（OP_CALL_GLOBAL_FUNC）：省掉「GETGLOBALFUNC 取函数值 → CALL」
            //   里的取函数那条；且当 dst 正好是刚分配的临时寄存器（或已在临时区之上）时
            //   直接以 dst 为基址放实参 ⇒ 结果天然落在 dst，连结果 MOV 也省掉。
            //   保守条件：槽位/实参个数都能编进 8 位、不是 async（async 走协程路径）、
            //   且 func_table 里能查到定义（拿得到 pcnt，保证默认参数补齐正确）。
            if (fdef && fdef->kind == AST_FUNC_DEF && ref->index >= 0 && ref->index <= 255 &&
                expected <= 255 && !is_async_callee(ast, fdef)) {
                // 判据见 regs_available：原式只看「dst 是不是最后一个分配的」，
                // 漏掉了另一种也能省 MOV 的情形 —— 它之后的实参区**整段都空闲**
                // （例如刚从空闲栈复用的 dst，其后若干号同样空闲）。
                // 实测 pbkdf2：这类命中让主耗时 9.10ms → 8.74ms（min，5 轮 4 胜）。
                // ⚠ 对「dst 是变量槽」的形态依然判不中（槽位既不在空闲栈、号又 <
                //   next_reg），那需要变量活跃性分析才能证明"该槽此刻已死"。
                // ★ T16 修正：上面那条"实参区整段空闲"只能证明**实参槽**可用，不足以证明
                //   dst 之上没有活寄存器 —— 而 base = dst 时，被调方的寄存器窗口是
                //   [dst+1, dst+1 + 被调方 local_count)，**比实参区长**，会伸到实参区之上；
                //   0 参调用时那个区间更是**空的**（regs_available 空区间恒真）⇒ base 直接
                //   落在活变量槽上。实测最小复现：`s = f0()`（0 参）+ 被调方体内有空体
                //   `for 1 {}` + 循环前一个活着的局部量 ⇒ 被调方的窗口踩掉调用方 `for` 的
                //   计数槽（`OP_FOR_LOOP` 每轮回边都要读它）⇒ 调用方循环**永不终止**；
                //   被调方循环体非空时则"只踩成错值"（那个局部量打印成 1，应为 7）。
                //   改判「dst 之上没有活寄存器」，两条**健全**的形态：
                //     ① dst 就在高水位之下一个（dst+1 == next_reg）或之上 ⇒ dst+1 起全是死槽；
                //     ② 实参区**一直顶到高水位**（dst+1+expected >= next_reg）—— 此时
                //        [dst+1, next_reg) 整段都在实参区里（调用方自己会写实参把它盖掉），
                //        next_reg 之上的槽未分配 ⇒ 被调方窗口覆盖不到任何活值。
                //        （实参区仍要 regs_available 校验：否则求值实参时会盖掉活槽。）
                //   regs_available 对不在空闲栈里的槽位一律当占用（保守方向）⇒ 健全。
                int dst_safe = (dst + 1 == gen->next_reg || dst >= gen->next_reg ||
                                (dst + 1 + expected >= gen->next_reg &&
                                 regs_available(gen, dst + 1, dst + 1 + expected)));
                int base = dst_safe ? dst : reg_alloc_block(gen, expected + 1);
                // 先把实参区（base+1 .. base+expected）抬进临时区，免得求值实参时
                // 分配的临时寄存器把实参槽盖掉。
                // ★ 只抬 next_reg 还不够：空闲栈里的**陈旧槽位**同样会被 reg_alloc 发出，
                //   所以要把落在实参区里的空闲槽位一并丢掉（见 reg_reserve_call_block）。
                reg_reserve_call_block(gen, base, expected + 1);
                // ★ typed 版（T10-⑤）：实参静态类型与形参声明类型**逐个相同**且都限定在
                //   {int, float} —— 这正好是建帧时那套转换**唯一**会动的两种类型 ⇒ 可以
                //   跳过逐参数转换循环（每参数省 4–6 个判断/转换）。
                //   保守条件（缺一不可）：形参类型表齐全、实参个数 == 形参个数（无默认值补齐）、
                //   两侧 kind 相同。其余情况（any / null / int 传进 float 形参等）仍走非 typed 版。
                // 诊断/基准开关：LENO_NO_TYPED_CALL=1 关闭 typed 直呼（同二进制 A/B，避免重建两次）
                static int typed_call_disabled = -1;
                if (typed_call_disabled < 0) typed_call_disabled = getenv("LENO_NO_TYPED_CALL") ? 1 : 0;
                int typed_ok = (!typed_call_disabled &&
                                fdef->u.func.param_types != NULL &&
                                nargs == fdef->u.func.pcnt && nargs > 0);
                for (int i = 0; typed_ok && i < nargs; i++) {
                    TypeInfo* pt = fdef->u.func.param_types[i];
                    TypeInfo* at = ast->u.call.args.items[i]->cached_type;
                    if (!pt || !at || pt->kind != at->kind) { typed_ok = 0; break; }
                    if (pt->kind != TYPE_INT && pt->kind != TYPE_FLOAT) { typed_ok = 0; break; }
                }

                gen_call_args_to(gen, ast, base, fdef);
                expected = fill_default_args(gen, fdef, 0, nargs, base, ast->line);
                if (typed_ok) {
                    dce_note_slot_ref(ref->index);   // DCE：typed 直呼同样是对槽位的引用
                    reg_encode_iABC(gen->chunk, OP_CALL_GLOBAL_FUNC_TYPED, base, expected,
                                    ref->index, ast->line);
                } else {
                    emit_call_global(gen, base, expected, ref->index, ast->line);
                }
                if (base != dst) {
                    emit_mov(gen, dst, base, ast->line);
                    reg_free_block(gen, base);
                }
                return;
            }
            int base = reg_alloc_block(gen, expected + 1);
            emit_getglobalfunc_to(gen, base, ref->index, ast->line);
            gen_call_args_to(gen, ast, base, fdef);
            expected = fill_default_args(gen, fdef, 0, nargs, base, ast->line);
            // ★ async 函数：调用不直接执行函数体，而是建协程并立刻返回 Future
            if (is_async_callee(ast, fdef)) {
                reg_encode_iABC(gen->chunk, OP_ASYNC_CALL, base, expected, 0, ast->line);
            } else {
                emit_call(gen, base, expected, 1, ast->line);
            }
            if (base != dst) emit_mov(gen, dst, base, ast->line);
            reg_free_block(gen, base);
            return;
        }
    }

    // --- 通用调用（局部函数 / 闭包 / 一等函数值）---
    // 具名局部函数同样要补默认参数：func_table 里局部函数会覆盖同名全局定义
    Ast* fdef = NULL;
    if (callee && callee->kind == AST_VAR && callee->u.var.ref.name) {
        fdef = func_table_find(&gen->sem->func_table, callee->u.var.ref.name);
    }
    int expected = (fdef && fdef->kind == AST_FUNC_DEF && fdef->u.func.pcnt > nargs)
                       ? fdef->u.func.pcnt : nargs;

    int base = reg_alloc_block(gen, expected + 1);
    gen_expr_to(gen, callee, base);
    gen_call_args_to(gen, ast, base, fdef);
    expected = fill_default_args(gen, fdef, 0, nargs, base, ast->line);
    // async 函数（含局部 async 函数）：走协程创建路径，返回 Future
    if (is_async_callee(ast, fdef)) {
        reg_encode_iABC(gen->chunk, OP_ASYNC_CALL, base, expected, 0, ast->line);
    } else {
        emit_call(gen, base, expected, 1, ast->line);
    }
    if (base != dst) emit_mov(gen, dst, base, ast->line);
    reg_free_block(gen, base);
}

// ============================================================================
// 多返回值调用（解构声明 `var[...](a, b) = f()` 用）
// ----------------------------------------------------------------------------
// 与 gen_call 的唯一区别：CALL 的 nresults = 调用方要的槽位数，结果落在
// R[base .. base+n-1]；返回 base（调用方用 reg_free_block(base) 释放）。
// ⚠ 必须复用同一套「方法调用走 GET_METHOD」「默认参数补齐」逻辑：
//   之前解构路径把 `mrp.two(i)` 的 callee 当普通表达式求值 ⇒ 对 struct 退化成
//   obj["two"] ⇒ 报「struct 不存在字段 'two'」；少参调用也不补默认值 ⇒ 得 null ✗
// ============================================================================
int gen_call_multi(CodeGen* gen, Ast* ast, int nresults, int line) {
    Ast* callee = ast->u.call.callee;
    int nargs = ast->u.call.args.count;

    // --- 方法调用：obj.name(args)（callee 可能是 FIELD_ACCESS 或 INDEX("name")）---
    Ast* obj_ast = NULL;
    const char* mname = NULL;
    if (callee && callee->kind == AST_FIELD_ACCESS) {
        obj_ast = callee->u.field_access.obj;
        mname = callee->u.field_access.field_name;
    } else if (callee && callee->kind == AST_INDEX && callee->u.index.index &&
               callee->u.index.index->kind == AST_STRING) {
        obj_ast = callee->u.index.obj;
        mname = callee->u.index.index->u.string.value;
    }

    if (obj_ast && mname) {
        Ast* mdef = NULL;
        TypeInfo* ot = infer_expr_type(gen->sem, obj_ast);
        if (ot && ot->kind == TYPE_STRUCT && ot->struct_name && mname) {
            char key[BUFFER_SMALL];
            snprintf(key, sizeof(key), "%s::%s", ot->struct_name, mname);
            mdef = func_table_find(&gen->sem->func_table, key);
        }
        // DCE：与 gen_method_call 同口径（多返回值调用也是方法调用的一处发射点）
        {
            char rsn[BUFFER_SMALL];
            rsn[0] = '\0';
            if (ot && ot->kind == TYPE_STRUCT && ot->struct_name) {
                snprintf(rsn, sizeof(rsn), "%s", ot->struct_name);
            }
            dce_note_method_ref(rsn[0] ? rsn : NULL, mname);
        }
        if (ot) type_free(ot);

        int expected = (mdef && mdef->kind == AST_FUNC_DEF && mdef->u.func.pcnt > nargs)
                           ? mdef->u.func.pcnt : nargs;
        // ⚠ 块必须同时容纳「callee + 实参」与「nresults 个结果」：
        //   结果写在 R[base .. base+nresults-1]，只按 expected+1 分配会让结果越界
        //   写到块外（8 返回值实测直接把 VM 的 locals 数组写爆 → 退出时堆损坏 ✗）
        int block = expected + 1;
        if (nresults > block) block = nresults;
        int base = reg_alloc_block(gen, block);
        gen_expr_to(gen, obj_ast, base);
        int nc = make_constant(gen, val_obj((Object*)str_copy(mname, (int)strlen(mname))));
        if (nc == 0 || nc > 255) {
            reg_encode_iABC(gen->chunk, OP_GET_METHOD, base, base, 0, line);
            reg_encode_iAx(gen->chunk, OP_EXTRAARG, nc, line);
        } else {
            reg_encode_iABC(gen->chunk, OP_GET_METHOD, base, base, nc, line);
        }
        // 方法调用：形参表含 self（param_types[0]），而实参从 base+1 起、不含 self
        // ⇒ 槽位与形参索引**错开一位**，这里不补 Ptr[T] 标注（传 NULL），避免标错位置。
        gen_call_args_to(gen, ast, base, NULL);
        expected = fill_default_args(gen, mdef, 0, nargs, base, line);
        emit_call(gen, base, expected, nresults, line);
        return base;
    }

    // --- 普通函数 / 全局函数 / 局部函数 ---
    Ast* fdef = NULL;
    if (callee && callee->kind == AST_VAR && callee->u.var.ref.name) {
        fdef = func_table_find(&gen->sem->func_table, callee->u.var.ref.name);
    }
    int expected = (fdef && fdef->kind == AST_FUNC_DEF && fdef->u.func.pcnt > nargs)
                       ? fdef->u.func.pcnt : nargs;
    int block = expected + 1;
    if (nresults > block) block = nresults;   // 同上：结果区必须落在块内
    int base = reg_alloc_block(gen, block);
    gen_expr_to(gen, callee, base);
    gen_call_args_to(gen, ast, base, fdef);
    expected = fill_default_args(gen, fdef, 0, nargs, base, line);
    emit_call(gen, base, expected, nresults, line);
    return base;
}

// ============================================================================
// 插值字符串
// ============================================================================

void gen_interp_string(CodeGen* gen, Ast* ast, int dst) {
    int count = ast->u.interp_string.count;
    // 交替：字符串片段 + 表达式
    // ★ 必须先在**临时寄存器**里拼，最后才 MOV 到 dst：
    //   dst 常常就是被插值表达式读的那个变量槽（`acc = $"{acc}ab"`），
    //   直接往 dst 写第一个片段会先把变量清空 ⇒ 读到的永远是空串 ✗
    int first = 1;
    int cur = reg_alloc(gen);

    for (int i = 0; i < count; i++) {
        // 字符串片段
        if (ast->u.interp_string.parts[i]) {
            ObjString* s = str_copy(ast->u.interp_string.parts[i],
                                    (int)strlen(ast->u.interp_string.parts[i]));
            int idx = make_constant(gen, val_obj((Object*)s));
            if (first) {
                emit_loadk_to(gen, cur, idx, ast->line);
                first = 0;
            } else {
                int tmp = reg_alloc(gen);
                emit_loadk_to(gen, tmp, idx, ast->line);
                emit_strcat(gen, cur, cur, tmp, ast->line);
                reg_free(gen, tmp);
            }
        }
        // 表达式
        // ⚠ 上界必须是 count-1：约定是 `count = 表达式个数 + 1`，最后一格（parts[count-1]）
        //   只有尾随文本、没有对应表达式。写 `i < count` 会读 exprs[count-1] ——
        //   解析器收尾那段曾经只扩容 parts、不扩容 exprs，于是 exprs 只有 count-1 个槽，
        //   这一读就是**堆越界**：4 段以上插值（`$"{a}{b}{c}{d}"`）编译期直接段错误
        //   （exit=0xC0000005，--debug 一行都打不出来）。栈式消费端同此边界。
        if (i < count - 1 && ast->u.interp_string.exprs[i]) {
            if (first) {
                gen_expr_to(gen, ast->u.interp_string.exprs[i], cur);
                first = 0;
            } else {
                int tmp = gen_expr(gen, ast->u.interp_string.exprs[i]);
                emit_strcat(gen, cur, cur, tmp, ast->line);
                reg_free(gen, tmp);
            }
        }
    }

    if (first) {
        // 全空插值串（理论上不该出现）：给一个空串，避免 cur 是未初始化寄存器
        int e = make_constant(gen, val_obj((Object*)str_new("", 0)));
        emit_loadk_to(gen, cur, e, ast->line);
    }
    if (cur != dst) emit_mov(gen, dst, cur, ast->line);
    reg_free(gen, cur);
}

// ============================================================================
// 模块访问 / 模块调用
// ============================================================================

// 取「别名变量持有的模块对象」到 dst（mod.member 的 mod 部分）。
//   语义分析把别名符号写在 ast->u.module_access.ref：
//     SYM_GLOBAL  （主文件里的 import 别名 → 全局变量）
//     SYM_MODULE  （模块内 import 别的模块 → 本模块的全局槽）
//     SYM_LOCAL / SYM_UPVALUE
static void emit_module_object(CodeGen* gen, Ast* ast, int dst) {
    SymRef* ref = &ast->u.module_access.ref;

    if (ref->name) {
        switch (ref->kind) {
            case SYM_LOCAL:
            case SYM_PARAM:
                if (ref->index != dst) emit_mov(gen, dst, ref->index, ast->line);
                return;
            case SYM_GLOBAL:
                emit_getglobal_to(gen, dst, ref->index, ast->line);
                return;
            case SYM_UPVALUE:
                emit_getupval_to(gen, dst, ref->index, ast->line);
                return;
            case SYM_MODULE:
                reg_encode_iABx(gen->chunk, OP_GET_MODULE_VAR, dst, ref->index, ast->line);
                return;
            default:
                break;
        }
    }

    // 兜底：按别名在全局作用域查
    const char* alias = ast->u.module_access.module_name;
    Symbol* sym = alias ? scope_resolve(gen->sem->root_scope, alias) : NULL;
    if (sym) {
        if (sym->kind == SYM_GLOBAL) {
            emit_getglobal_to(gen, dst, sym->index, ast->line);
            return;
        }
        if (sym->kind == SYM_MODULE) {
            reg_encode_iABx(gen->chunk, OP_GET_MODULE_VAR, dst, sym->index, ast->line);
            return;
        }
        if (sym->kind == SYM_LOCAL || sym->kind == SYM_PARAM) {
            if (sym->index != dst) emit_mov(gen, dst, sym->index, ast->line);
            return;
        }
    }
    emit_loadnil_to(gen, dst, ast->line);
}

// mod.member：取模块对象后按成员名查 exports。
//   ⚠ AST_MODULE_ACCESS 表示的是**成员访问**（不是"模块对象表达式"）——
//     只取模块对象会把整个模块对象当成结果（曾表现为 assert_eq(mod.value, 100)
//     实际得到 [object]）。模块成员（变量/函数/类型）都统一放在 exports 字典里。
// 模块对象 → R[dst]（跨模块 .leno 调用用）
// ----------------------------------------------------------------------------
// 模块别名在不同上下文里是不同的符号种类：局部/参数（函数参数传进来的模块）、
// 全局（主程序 import 的）、upvalue（闭包捕获的）、模块级变量（**模块自己 import 的**，
// 即"模块的模块"）。
// ⚠ 别名解析必须按 **当前作用域 → 根作用域 → 整棵作用域树** 逐级兜底：
//   模块里 import 的别名挂在**模块自己的作用域**，root_scope 里根本查不到 ——
//   LenoSDL3 的 sdl_titlebar.leno 就是个模块，它 `import "sdl_core.leno" as core`，
//   解析不到就发 nil，随后的 `nil["getWindowSize"]` 运行期报
//   「下标访问: 对象不支持索引」（sdl_titlebar.leno:331）。
void emit_module_object_to(CodeGen* gen, Ast* mcall, int dst, int line) {
    SymRef* lib = &mcall->u.module_call.lib_ref;
    if (lib->name && lib->name[0]) {
        switch (lib->kind) {
            case SYM_LOCAL:
            case SYM_PARAM:   emit_mov(gen, dst, lib->index, line); return;
            case SYM_GLOBAL:  emit_getglobal_to(gen, dst, lib->index, line); return;
            case SYM_UPVALUE: emit_getupval_to(gen, dst, lib->index, line); return;
            case SYM_MODULE:  reg_encode_iABx(gen->chunk, OP_GET_MODULE_VAR, dst, lib->index, line); return;
            default: break;
        }
    }
    const char* alias = mcall->u.module_call.module_name;
    Symbol* sym = alias ? scope_resolve(gen->sem->current, alias) : NULL;
    if (!sym && alias) sym = scope_resolve(gen->sem->root_scope, alias);
    if (!sym && alias) sym = scope_resolve_tree_bfs(gen->sem->root_scope, alias);
    if (sym) {
        if (sym->kind == SYM_LOCAL || sym->kind == SYM_PARAM) {
            emit_mov(gen, dst, sym->index, line); return;
        }
        if (sym->kind == SYM_GLOBAL) {
            emit_getglobal_to(gen, dst, sym->index, line); return;
        }
        if (sym->kind == SYM_MODULE) {
            reg_encode_iABx(gen->chunk, OP_GET_MODULE_VAR, dst, sym->index, line); return;
        }
        if (sym->kind == SYM_UPVALUE) {
            emit_getupval_to(gen, dst, sym->index, line); return;
        }
    }
    emit_loadnil_to(gen, dst, line);
}

// 跨模块 .leno 调用的公共准备（gen_module_call 与解构多返回值**共用**）：
//   ① 模块对象 → R[base]（见 emit_module_object_to）
//   ② callee = R[base] = R[base][方法名]
//   ③ 用户实参 → R[base+1 .. base+nargs]
//   ④ 补齐跨模块**默认参数**（被调函数 AST 在别的模块，只能读符号表里的
//      param_count / param_default_texts，与栈式同一口径）
//   返回 base（块大小 = max(expected+1, nresults)），*out_expected 回填实参个数。
//   调用方随后自己发 emit_call(gen, base, expected, nresults, line) 并 reg_free_block。
// ⚠ 这两条路径此前各写一份，解构那份漏了 ①②④ 的完整口径 ⇒ 见 emit_module_object_to 注释。
// 跨模块被调函数是不是 async？
// ----------------------------------------------------------------------------
// 与本地路径同口径：`export async func work()` / `export struct` 的 async 方法 →
// 扫描器把标记记进模块符号表（ModuleFuncSymbol.is_async / ModuleStructMethod.is_async），
// 这里据此发 OP_ASYNC_CALL（调用即建协程、返回 Future）。
// 注：即便这一步漏了，VM 在 OP_CALL 里也有运行期兜底（按 ObjFunction.is_async），
//   但**静态**发出 ASYNC_CALL 更明确、也少一次运行期判断。
int module_call_is_async(CodeGen* gen, Ast* mcall) {
    if (!gen || !mcall || mcall->kind != AST_MODULE_CALL) return 0;
    const char* methname = mcall->u.module_call.method_name;
    if (!methname || !methname[0]) return 0;
    ImportedModuleInfo* mi = find_imported_module(gen->sem, mcall->u.module_call.module_name);
    if (!mi || !mi->sym_table) return 0;
    ModuleFuncSymbol* mfs = module_symbol_table_find_func(mi->sym_table, methname);
    return (mfs && mfs->is_async) ? 1 : 0;
}

// ============================================================================
// maths.* 纯数值函数的编译期内联（2026-11-01）
// ----------------------------------------------------------------------------
// 为什么：`maths.clamp(a, b, c)` 常规路径要四步 —— 取模块对象到寄存器、把方法名装成常量、
//   OP_INDEX 查表取出方法、再走 native 调用协议。实测单次比手写内联贵 2~4ns
//   （tools/bench_maths_native.leno），而这类函数**无副作用、不分配、不抛异常**（mod 除零除外），
//   编译期直接发一条 OP_MATH_FAST 即可，实参也只求值一次 ✓
// 认什么：① 模块别名就是 maths ② 它是**原生模块**（file_path == NULL，见
//   semantic/visitinc/visit_module.inc 的原生模块登记）③ 方法名在下面的表里
//   ④ 实参个数**正好**匹配（这批函数都没有默认参数/可变参数，不匹配就说明写法不同，
//   交给常规路径去报错或补默认值）。
// 不认什么：`import maths as m` 这类改名（module_name 就不是 maths 了）、
//   ease_* / remap / inverse_lerp / approx_eq（参数多、分支多，内联收益不明显）。
// ============================================================================
static int math_fast_op_of(const char* name, int* out_nargs) {
    if (!name) return -1;
    if (strcmp(name, "abs") == 0)        { *out_nargs = 1; return MATHF_ABS; }
    if (strcmp(name, "clamp") == 0)      { *out_nargs = 3; return MATHF_CLAMP; }
    if (strcmp(name, "min") == 0)        { *out_nargs = 2; return MATHF_MIN; }
    if (strcmp(name, "max") == 0)        { *out_nargs = 2; return MATHF_MAX; }
    if (strcmp(name, "lerp") == 0)       { *out_nargs = 3; return MATHF_LERP; }
    if (strcmp(name, "smoothstep") == 0) { *out_nargs = 1; return MATHF_SMOOTHSTEP; }
    if (strcmp(name, "saturate") == 0)   { *out_nargs = 1; return MATHF_SATURATE; }
    if (strcmp(name, "fract") == 0)      { *out_nargs = 1; return MATHF_FRACT; }
    if (strcmp(name, "roundi") == 0)     { *out_nargs = 1; return MATHF_ROUNDI; }
    if (strcmp(name, "absi") == 0)       { *out_nargs = 1; return MATHF_ABSI; }
    if (strcmp(name, "clampi") == 0)     { *out_nargs = 3; return MATHF_CLAMPI; }
    if (strcmp(name, "mini") == 0)       { *out_nargs = 2; return MATHF_MINI; }
    if (strcmp(name, "maxi") == 0)       { *out_nargs = 2; return MATHF_MAXI; }
    if (strcmp(name, "mod") == 0)        { *out_nargs = 2; return MATHF_MOD; }
    return -1;
}

static int try_gen_maths_fast(CodeGen* gen, Ast* ast, int dst) {
    if (!gen || !ast || ast->kind != AST_MODULE_CALL) return 0;
    const char* mod = ast->u.module_call.module_name;
    const char* mth = ast->u.module_call.method_name;
    if (!mod || !mth) return 0;
    ImportedModuleInfo* mi = find_imported_module(gen->sem, mod);
    if (!mi || mi->file_path != NULL) return 0;      // 只认原生模块（file_path == NULL）
    // ★ 2026-11-01：比**真实模块名**，不比别名。
    //   原来写死 `strcmp(别名, "maths")` ⇒ `import maths as m` 后 `m.clamp(...)` 白白
    //   丢掉内联（实测走 OP_MODULE_CALL，比内联慢 5ns/次），而别名是用户随便起的。
    //   real_name 由语义侧填（visit_module.inc 的原生模块分支），与别名无关 ✓
    if (!mi->real_name || strcmp(mi->real_name, "maths") != 0) return 0;
    int nargs = 0;
    int op = math_fast_op_of(mth, &nargs);
    if (op < 0) return 0;
    if (ast->u.module_call.args.count != nargs) return 0;   // 个数不符 ⇒ 交给常规路径（含报错）

    int line = ast->line;
    int base = reg_alloc_block(gen, nargs);
    for (int i = 0; i < nargs; i++) {
        gen_expr_to(gen, ast->u.module_call.args.items[i], base + i);
    }
    reg_encode_iABC(gen->chunk, OP_MATH_FAST, dst, base, op, line);
    reg_free_block(gen, base);
    return 1;
}

int gen_module_call_prep(CodeGen* gen, Ast* mcall, int nresults, int* out_expected) {
    const char* modname = mcall->u.module_call.module_name;
    const char* methname = mcall->u.module_call.method_name ? mcall->u.module_call.method_name : "";
    int nargs = mcall->u.module_call.args.count;
    // DCE：跨模块调用在运行期是 `模块对象["方法名"]` ⇒ 静态只有**名字**。
    //   口径取最保守的一档：该名字命中的**顶层函数全部保活**（模块身份不可靠 ——
    //   ObjModule.name 是"首次加载时的别名"，与调用点的别名并不总相等）。
    dce_note_name_ref(methname);
    int line = mcall->line;

    int expected = nargs;
    ModuleFuncSymbol* mfs = NULL;
    {
        ImportedModuleInfo* mod_info = find_imported_module(gen->sem, modname);
        if (mod_info && mod_info->sym_table && methname[0]) {
            mfs = module_symbol_table_find_func(mod_info->sym_table, methname);
            if (mfs && mfs->param_count > expected) expected = mfs->param_count;
        }
    }

    // 块要同时容纳「模块对象 + 实参」与「nresults 个结果」：结果写在 R[base..]
    int block = expected + 1;
    if (nresults > block) block = nresults;
    int base = reg_alloc_block(gen, block);

    emit_module_object_to(gen, mcall, base, line);

    int ireg = reg_alloc(gen);
    int cidx = make_constant(gen, val_obj((Object*)str_copy(methname, (int)strlen(methname))));
    emit_loadk_to(gen, ireg, cidx, line);
    reg_encode_iABC(gen->chunk, OP_INDEX, base, base, ireg, line);
    reg_free(gen, ireg);

    for (int i = 0; i < nargs; i++) {
        gen_expr_to(gen, mcall->u.module_call.args.items[i], base + 1 + i);
    }
    // 缺失的默认参数按符号表里的**文本**求值（跨模块只有文本，没有 AST）
    if (expected > nargs && mfs) {
        for (int i = nargs; i < expected; i++) {
            const char* dtext = (mfs->param_default_texts && i < mfs->param_count)
                                    ? mfs->param_default_texts[i] : NULL;
            gen_default_value_from_text_to(gen, base + 1 + i, dtext, line);
        }
    }
    if (out_expected) *out_expected = expected;
    return base;
}

void gen_module_access(CodeGen* gen, Ast* ast, int dst) {
    const char* member = ast->u.module_access.member_name;
    if (!member || !member[0]) {
        emit_module_object(gen, ast, dst);
        return;
    }
    // DCE：`mod.member` 取值同样走 exports 按名字查（函数/变量都可能）⇒ 记名字引用
    dce_note_name_ref(member);

    int mreg = reg_alloc(gen);
    emit_module_object(gen, ast, mreg);

    int ireg = reg_alloc(gen);
    int cidx = make_constant(gen, val_obj((Object*)str_copy(member, (int)strlen(member))));
    emit_loadk_to(gen, ireg, cidx, ast->line);

    reg_encode_iABC(gen->chunk, OP_INDEX, dst, mreg, ireg, ast->line);

    reg_free(gen, ireg);
    reg_free(gen, mreg);
}

// ★ 2026-10-25：**跨模块写导出变量**（N1 写侧）—— `m.x = v` 的代码生成。
//   形态与读对称：取别名持有的模块对象 → 常量表取成员名 → `OP_INDEX_SET R[A]=值, R[B]=模块, R[C]=名字`。
//   VM 侧（07_collections.inc 里 OP_INDEX_SET 的 OBJ_MODULE 分支）按 module->export_mappings
//   写穿到 `module->globals[槽位]`，并顺手同步 exports（读路径因此立刻看到新值 ✓）。
//   ⚠ value_reg < 0 表示"值尚未求值"，由本函数自己求；并行赋值（`a, m.x = 1, 2`）时调用方
//     传来已求好的临时寄存器，绝不能再求第二遍（否则右侧表达式副作用执行两次 ✗）。
void gen_module_member_set(CodeGen* gen, Ast* target, Ast* value, int value_reg, int line) {
    const char* member = target->u.module_access.member_name;
    if (!member || !member[0]) return;
    // DCE：`m.x = v` 的成员名同样是"按名字引用导出的变量" ⇒ 记一笔（与读路径一致）
    dce_note_name_ref(member);

    int mreg = reg_alloc(gen);
    emit_module_object(gen, target, mreg);

    int ireg = reg_alloc(gen);
    int cidx = make_constant(gen, val_obj((Object*)str_copy(member, (int)strlen(member))));
    emit_loadk_to(gen, ireg, cidx, line);

    int vreg = value_reg;
    int vtemp = 0;
    if (vreg < 0) {
        vreg = gen_expr(gen, value);
        vtemp = 1;
    }

    reg_encode_iABC(gen->chunk, OP_INDEX_SET, vreg, mreg, ireg, line);

    if (vtemp) reg_free(gen, vreg);
    reg_free(gen, ireg);
    reg_free(gen, mreg);
}

void gen_module_call(CodeGen* gen, Ast* ast, int dst) {
    // 两类模块调用：
    //   原生模块（io / jsons / strings ...）→ OP_MODULE_CALL（按名字查 native 方法表）
    //   .leno 源码模块（别名）→ 取模块对象 → exports[方法名] → 普通 CALL
    // 用「该名字能否被原生模块机制识别」区分；lib_ref 对 .leno 模块没有有效信息。
    extern int native_init_module(const char* name);
    extern TypeKind native_get_module_method_param_type(const char* module_name,
                                                        const char* method_name, int param_index);

    int nargs = ast->u.module_call.args.count;
    const char* modname = ast->u.module_call.module_name ? ast->u.module_call.module_name : "";
    const char* methname = ast->u.module_call.method_name ? ast->u.module_call.method_name : "";

    // ★ clib 库变量的成员调用（`lib.strerror(2)`）：
    //   parser 对 `标识符.方法(...)` 一律产出 AST_MODULE_CALL，语义阶段识别出这是
    //   clib 调用时会打上 cached_type = TYPE_CLIB（struct_name = clib 类型名）并
    //   记录 lib_ref / clib_return_type。必须走 FFI 专用指令，
    //   否则会被当成 "模块对象[方法名]" → OP_INDEX → 「下标访问: 对象不支持索引」✗
    //   判别：语义阶段只在**真的**是 clib 调用时填 lib_ref.name（lib 变量的符号）。
    //   `base.loadCore()` 这类 .leno 模块调用虽然返回 clib，但 lib_ref.name 为空 ⇒ 走普通路径。
    if (ast->cached_type && ast->cached_type->kind == TYPE_CLIB && ast->cached_type->struct_name &&
        ast->u.module_call.lib_ref.name) {
        // ★ 2026-12-14：与 gen_clib_call 同口径兜底（超过 12 个实参不得生成畸形 OP_CLIB_CALL）
        if (nargs > CLIB_CALL_MAX_ARGS) {
            error_add_fmt(ERR_SEMANTIC, ast->line,
                          "clib 调用参数过多：最多 %d 个（FFI 调用上限），实际 %d 个",
                          CLIB_CALL_MAX_ARGS, nargs);
            return;
        }
        const char* clib_name = ast->cached_type->struct_name;
        Symbol* clib_sym = scope_resolve(gen->sem->root_scope, clib_name);
        if (!clib_sym) clib_sym = scope_resolve(gen->sem->current, clib_name);

        int ret_kind = TYPE_I32;
        int arg_kinds[CLIB_CALL_MAX_ARGS];
        int lim = nargs < CLIB_CALL_MAX_ARGS ? nargs : CLIB_CALL_MAX_ARGS;
        for (int i = 0; i < CLIB_CALL_MAX_ARGS; i++) arg_kinds[i] = TYPE_I32;
        if (clib_sym) {
            for (int i = 0; i < clib_sym->clib_func_count; i++) {
                if (clib_sym->clib_func_names[i] &&
                    strcmp(clib_sym->clib_func_names[i], methname) == 0) {
                    TypeInfo* rt = clib_sym->clib_func_return_types
                                       ? clib_sym->clib_func_return_types[i] : NULL;
                    ret_kind = rt ? (int)rt->kind : (int)TYPE_I32;
                    if (clib_sym->clib_func_param_types && clib_sym->clib_func_param_types[i]) {
                        for (int j = 0; j < lim; j++) {
                            TypeInfo* pt = clib_sym->clib_func_param_types[i][j];
                            if (pt) arg_kinds[j] = (int)pt->kind;
                        }
                    }
                    break;
                }
            }
        }

        int base = reg_alloc_block(gen, 2 + nargs);
        SymRef* lib = &ast->u.module_call.lib_ref;
        if (lib->name && (lib->kind == SYM_LOCAL || lib->kind == SYM_PARAM)) {
            emit_mov(gen, base, lib->index, ast->line);
        } else if (lib->name && lib->kind == SYM_GLOBAL) {
            emit_getglobal_to(gen, base, lib->index, ast->line);
        } else if (lib->name && lib->kind == SYM_UPVALUE) {
            emit_getupval_to(gen, base, lib->index, ast->line);
        } else if (lib->name && lib->kind == SYM_MODULE) {
            reg_encode_iABx(gen->chunk, OP_GET_MODULE_VAR, base, lib->index, ast->line);
        } else {
            emit_loadnil_to(gen, base, ast->line);
        }
        int nc = make_constant(gen, val_obj((Object*)str_copy(methname, (int)strlen(methname))));
        emit_loadk_to(gen, base + 1, nc, ast->line);
        for (int i = 0; i < nargs; i++) {
            gen_expr_to(gen, ast->u.module_call.args.items[i], base + 2 + i);
        }

        reg_encode_iABC(gen->chunk, OP_CLIB_CALL, base, 0, nargs, ast->line);
        chunk_write(gen->chunk, (uint8_t)(ret_kind & 0xFF), ast->line);
        for (int i = 0; i < lim; i++) {
            chunk_write(gen->chunk, (uint8_t)(arg_kinds[i] & 0xFF), ast->line);
        }
        if (base != dst) emit_mov(gen, dst, base, ast->line);
        reg_free_block(gen, base);
        return;
    }

    // 先查 import 登记表（编译期 gen_import 记下的"别名 → 真实名 + 是否原生"）；
    // 没有登记（例如模块内 use 来的）再探测原生模块注册表。
    int alias_found = 0;
    const char* real_name = modname;
    int is_native_mod = codegen_module_lookup(gen, modname, &real_name, &alias_found);
    if (!alias_found) {
        is_native_mod = (native_init_module(modname) == 0);
        real_name = modname;
    }


    if (!is_native_mod) {
        // --- .leno 模块成员调用 ---
        int expected = 0;
        int base = gen_module_call_prep(gen, ast, 1, &expected);
        // ★ 跨模块的 async 函数：同样"调用即建协程、返回 Future"（C2）
        if (module_call_is_async(gen, ast)) {
            reg_encode_iABC(gen->chunk, OP_ASYNC_CALL, base, expected, 0, ast->line);
        } else {
            emit_call(gen, base, expected, 1, ast->line);
        }
        if (base != dst) emit_mov(gen, dst, base, ast->line);
        reg_free_block(gen, base);
        return;
    }

    // --- ffi.callback(func, CfuncName)：用 cfunc 声明式签名创建 FFI 回调 ---
    //   第二个实参是**类型名**（cfunc 声明），不是值 ⇒ 不能当普通实参求值。
    if (strcmp(real_name, "ffi") == 0 && strcmp(methname, "callback") == 0 && nargs == 2) {
        Ast* second = ast->u.module_call.args.items[1];
        Symbol* cfunc_sym = NULL;
        if (second && second->kind == AST_VAR && second->u.var.name) {
            cfunc_sym = scope_resolve(gen->sem->current, second->u.var.name);
            if (!cfunc_sym) cfunc_sym = scope_resolve(gen->sem->root_scope, second->u.var.name);
        }
        if (cfunc_sym && cfunc_sym->type && cfunc_sym->type->kind == TYPE_CFUNC) {
            // FFIType 编码（与栈式 op_cfunc_callback.inc / ffi 模块口径一致）
            #define CFUNC_FFI_TYPE(_t) \
                ((_t)->kind == TYPE_NULL ? 0 : \
                 (_t)->kind == TYPE_F32 ? 10 : \
                 ((_t)->kind == TYPE_F64 || (_t)->kind == TYPE_FLOAT) ? 2 : \
                 ((_t)->kind == TYPE_PTR || (_t)->kind == TYPE_PTR_GENERIC || \
                  (_t)->kind == TYPE_STR8 || (_t)->kind == TYPE_STR16) ? 3 : \
                 (_t)->kind == TYPE_BOOL ? 11 : \
                 (_t)->kind == TYPE_I8 ? 5 : (_t)->kind == TYPE_U8 ? 4 : \
                 (_t)->kind == TYPE_I16 ? 7 : (_t)->kind == TYPE_U16 ? 6 : \
                 (_t)->kind == TYPE_I32 ? 9 : (_t)->kind == TYPE_U32 ? 8 : 1)
            int ffi_ret_type = cfunc_sym->cfunc_return_type
                                   ? CFUNC_FFI_TYPE(cfunc_sym->cfunc_return_type) : 0;
            int pcnt = cfunc_sym->cfunc_param_count;
            if (pcnt > 12) pcnt = 12;

            int base = reg_alloc(gen);
            gen_expr_to(gen, ast->u.module_call.args.items[0], base);
            reg_encode_iABC(gen->chunk, OP_CFUNC_CALLBACK, base, 0, 0, ast->line);
            chunk_write(gen->chunk, (uint8_t)ffi_ret_type, ast->line);
            chunk_write(gen->chunk, (uint8_t)pcnt, ast->line);
            for (int i = 0; i < pcnt; i++) {
                TypeInfo* pt = cfunc_sym->cfunc_param_types ? cfunc_sym->cfunc_param_types[i] : NULL;
                chunk_write(gen->chunk, (uint8_t)(pt ? CFUNC_FFI_TYPE(pt) : 1), ast->line);
            }
            if (base != dst) emit_mov(gen, dst, base, ast->line);
            reg_free(gen, base);
            #undef CFUNC_FFI_TYPE
            return;
        }
    }

    // --- 原生模块调用 ---
    int base = reg_alloc_block(gen, nargs + 1);

    // ★ 必须先求值实参，再发射 OP_MODULE_CALL —— 指令在执行期直接从
    //   R[base+1..] 取参，若指令先发射、实参后写入，读到的是上一轮的旧值。
    for (int i = 0; i < nargs; i++) {
        gen_expr_to(gen, ast->u.module_call.args.items[i], base + 1 + i);
        // ★ 白名单放行的「加宽」必须落地成真转换（T26 探针抓到的洞，2026-09-28）：
        //   语义层允许 bool→int/float、bigint→int/float 进 native 形参
        //   （visit_module.inc 的隐式转换表），但这里此前只裸传 Value —— 而模块侧
        //   转换器（value_to_double / 各模块本地副本）只认 int/float/bigint ⇒
        //   bool 被读成 0（实测 maths.cos(true)==1.0=cos(0)、
        //   strings.take("hello",true,3)=="hel"=起点 0 —— 两通道全坏），
        //   bigint 进 val_as_int 读到的是指针垃圾位。
        //   口径对齐**赋值通道**（OP_CAST_FLOAT/INT 的 bool/bigint 分支，true→1 ✓）：
        //   按形参声明补发 cast；查询越界/ANY 形参原样返回 ⇒ 不发（零影响）。
        TypeInfo* widen_at = infer_expr_type(gen->sem, ast->u.module_call.args.items[i]);
        if (widen_at && (widen_at->kind == TYPE_BOOL || widen_at->kind == TYPE_BIGINT)) {
            TypeKind pk = native_get_module_method_param_type(real_name, methname, i);
            if (pk == TYPE_FLOAT) {
                reg_encode_iABC(gen->chunk, OP_CAST_FLOAT, base + 1 + i, base + 1 + i, 0, ast->line);
            } else if (pk == TYPE_INT) {
                reg_encode_iABC(gen->chunk, OP_CAST_INT, base + 1 + i, base + 1 + i, 0, ast->line);
            }
        }
        if (widen_at) type_free(widen_at);
    }

    // ★ 用**真实模块名**（别名可能被 as 改过，而 native 方法表按注册名查找）
    const char* mod = real_name;
    const char* meth = methname;
    int mlen = (int)strlen(mod);
    int flen = (int)strlen(meth);

    ObjString* combo = str_alloc(mlen + 1 + flen);
    if (combo) {
        memcpy(combo->chars, mod, (size_t)mlen);
        combo->chars[mlen] = '\0';
        memcpy(combo->chars + mlen + 1, meth, (size_t)flen);
        combo->chars[mlen + 1 + flen] = '\0';
        combo->len = mlen + 1 + flen;
        combo->char_len = combo->len;   // 全是 ASCII ⇒ 字符数 == 字节数（str_alloc 只留 0）
        combo->hash = hash_string(combo->chars, combo->len);
    }
    int cidx = make_constant(gen, val_obj((Object*)combo));

    if (cidx == 0 || cidx > 255) {
        reg_encode_iABC(gen->chunk, OP_MODULE_CALL, base, 0, nargs, ast->line);
        reg_encode_iAx(gen->chunk, OP_EXTRAARG, cidx, ast->line);
    } else {
        reg_encode_iABC(gen->chunk, OP_MODULE_CALL, base, cidx, nargs, ast->line);
    }

    if (base != dst) emit_mov(gen, dst, base, ast->line);
    reg_free_block(gen, base);
}

// ============================================================================
// struct 初始化
// ============================================================================

// TypeInfo → 泛型实参名（与栈式 value_to_generic_type_name 的口径一致）
//   ⚠ 聚合/嵌套类型必须走**唯一的渲染实现** type_to_string：
//     手写 `TYPE_STRUCT → struct_name` 会把 `Box[int]` 打成 `Box`，
//     `new Box[Box[int]]` 的外层实参于是丢掉内层 int（type(outer) 输出 Box[Box]，
//     栈式是 Box[Box[int]] —— 泛型结构体 / 跨模块泛型两个样例都是这条）。
//     Array/Dict/Ptr 同理，此前直接落到 default 变成 "unknown"。
//   注：type_to_string 对**无泛型**的 struct 会渲染成 "struct Point"（带前缀），
//   与实参名口径不一致，所以那种情况仍用 struct_name。
static const char* typeinfo_to_name(TypeInfo* t) {
    if (!t) return "unknown";
    switch (t->kind) {
        case TYPE_INT:    return "int";
        case TYPE_FLOAT:  return "float";
        case TYPE_STRING: return "string";
        case TYPE_BOOL:   return "bool";
        case TYPE_ANY:    return "any";
        case TYPE_STRUCT:
            if (t->generic_count > 0 && t->struct_name) return type_to_string(t);  // Box[int]
            return t->struct_name ? t->struct_name : "struct";
        case TYPE_ARRAY:      // Array[int]
        case TYPE_DICT:       // Dict[string, int]
        case TYPE_PTR_GENERIC: // Ptr[u32]
            return type_to_string(t);
        default:          return "unknown";
    }
}

void gen_struct_init(CodeGen* gen, Ast* ast, int dst) {
    int n = ast->u.struct_init.field_count;
    // ★ 2026-10-03（T30）：dst 处在**分配前沿/之上**时，直接把对象放在 dst ——
    //   为什么之前做不到：`OP_STRUCT_INIT` 要求字段值紧邻在 A+1..A+n，所以原先只能自己
    //   `reg_alloc_block` 拿一块（base），末尾再 `MOV dst, base` 搬一次 ✗。
    //   判据与 `gen_call` 的 `dst_safe` **逐字同口径**（含 `regs_available` 兜底）：
    //   只要 dst 就是下一个空槽、或 dst+1..dst+n 整段可安全占用，A 就可以取 dst ✓
    //   ⇒ 末尾那条 MOV **整条消失**（`base == dst` ⇒ `if (base != dst)` 不成立）。
    //   实测靶子：光追 `hit()` 的 4 处 `return new Hit(...)`（Phase B 3M 次调用），
    //   每处 `STRUCT_INIT A=17` 后面都白跟一条 `MOV A=15 B=17` ✗
    int dst_safe = (dst + 1 == gen->next_reg || dst >= gen->next_reg ||
                    (dst + 1 + n >= gen->next_reg &&
                     regs_available(gen, dst + 1, dst + 1 + n)));
    int base = dst_safe ? dst : reg_alloc_block(gen, n + 1);
    // 与 gen_call 同一处理：把字段值区抬进临时区，免得求值字段时分配的临时把字段槽盖掉
    if (dst_safe) reg_reserve_call_block(gen, base, n + 1);

    // 构造实参 → R[base+1 .. base+n]
    // ★ 2026-12-04（压测）：每个字段值按**字段声明类型**补 CAST —— `new S(n = true)`
    //   （n 是 int 字段）此前把 bool 原样存进字段，静态类型却说是 int ✗。
    //   字段名在 parser 里总是有的（`new S(...)` 只接受命名实参）。
    TypeInfo* sit = infer_expr_type(gen->sem, ast);
    for (int i = 0; i < n; i++) {
        Ast* fv = ast->u.struct_init.field_values[i];
        TypeInfo* ft = NULL;
        if (sit && ast->u.struct_init.field_names) {
            const char* fname = ast->u.struct_init.field_names[i];
            if (fname && fname[0]) {
                int fi = -1;
                ft = infer_field_type(gen->sem, sit, fname, &fi);
            }
        }
        // ★ 2026-12-04（压测）：`new S(arr = [true])`（字段是 Array[int]）逐元素转换
        cg_gen_typed_initializer(gen, fv, base + 1 + i, ft);
        if (ft) {
            cg_cast_value_to(gen, ft->kind, fv, base + 1 + i, ast->line);
            type_free(ft);
        }
    }
    if (sit) type_free(sit);

    // DCE：`new T(...)` = 一次类型引用（也是 ctor 唯一被隐式调用的入口）
    dce_note_type_ref(ast->u.struct_init.struct_name);
    ObjString* sname = str_copy(ast->u.struct_init.struct_name,
                                (int)strlen(ast->u.struct_init.struct_name));
    int name_const = make_constant(gen, val_obj((Object*)sname));

    reg_encode_iABC(gen->chunk, OP_STRUCT_INIT, base, n, 0, ast->line);

    // --- 紧随数据 ---
    // 名字常量
    chunk_write(gen->chunk, (uint8_t)((name_const >> 8) & 0xFF), ast->line);
    chunk_write(gen->chunk, (uint8_t)(name_const & 0xFF), ast->line);

    // 泛型实参
    int gc = ast->u.struct_init.generic_type_count;
    chunk_write(gen->chunk, (uint8_t)(gc & 0xFF), ast->line);
    for (int i = 0; i < gc; i++) {
        const char* tn = typeinfo_to_name(ast->u.struct_init.generic_type_args
                                              ? ast->u.struct_init.generic_type_args[i] : NULL);
        int tc = make_constant(gen, val_obj((Object*)str_copy(tn, (int)strlen(tn))));
        chunk_write(gen->chunk, (uint8_t)((tc >> 8) & 0xFF), ast->line);
        chunk_write(gen->chunk, (uint8_t)(tc & 0xFF), ast->line);
    }

    // 每个实参对应字段名（0 = 按位置 i 赋值）
    for (int i = 0; i < n; i++) {
        const char* fname = ast->u.struct_init.field_names ? ast->u.struct_init.field_names[i] : NULL;
        int fc = 0;
        if (fname && fname[0]) {
            fc = make_constant(gen, val_obj((Object*)str_copy(fname, (int)strlen(fname))));
        }
        chunk_write(gen->chunk, (uint8_t)((fc >> 8) & 0xFF), ast->line);
        chunk_write(gen->chunk, (uint8_t)(fc & 0xFF), ast->line);
    }

    // ---- 模块限定解析操作数（S2/2b-2，追加在字段名数据之后）：mod_space8 + mod_slot16 ----
    // 运行期据它取出**导入模块对象**（不是名字！），再精确取回该模块声明的那份定义。
    // 为什么不能发名字：别名与运行期 ObjModule.name 并不总相等 —— 模块按路径去重，
    //   "首次加载用什么名字就一直是那个名字"（实测：p.leno 先被 `as first` 加载，
    //   入口 `new p2.Point()` 就永远比不中 owner->name）⇒ 只能回退裸名、拿到先注册的那份。
    //   空间：0 = 无；1 = vm.globals[]（入口程序的 import 别名是 SYM_GLOBAL）；
    //        2 = frame->module->globals[]（模块文件里是 SYM_MODULE）。
    // 符号来源与 codegen_import.c"把模块对象存进别名槽位"用的是同一个 ⇒ 槽位必然对得上。
    {
        uint8_t mod_space = 0;
        int mod_slot = 0;
        const char* sn = ast->u.struct_init.struct_name;
        const char* sn_dot = sn ? strchr(sn, '.') : NULL;
        if (sn_dot && sn_dot != sn) {
            size_t alias_len = (size_t)(sn_dot - sn);
            char alias[BUFFER_MEDIUM];
            if (alias_len < sizeof(alias)) {
                memcpy(alias, sn, alias_len);
                alias[alias_len] = '\0';
                Symbol* alias_sym = scope_resolve(gen->sem->root_scope, alias);
                if (!alias_sym) alias_sym = scope_resolve(gen->sem->current, alias);
                if (alias_sym) {
                    if (alias_sym->kind == SYM_GLOBAL) {
                        mod_space = 1;
                        mod_slot = alias_sym->index;
                    } else if (alias_sym->kind == SYM_MODULE) {
                        mod_space = 2;
                        mod_slot = alias_sym->index;
                    }
                }
            }
        }
        chunk_write(gen->chunk, mod_space, ast->line);
        chunk_write(gen->chunk, (uint8_t)((mod_slot >> 8) & 0xFF), ast->line);
        chunk_write(gen->chunk, (uint8_t)(mod_slot & 0xFF), ast->line);
    }

    if (base != dst) emit_mov(gen, dst, base, ast->line);
    // base == dst 时那是**调用方**要的槽（不是我们分配的块）⇒ 不能 free ✓（见函数开头 T30 说明）
    if (!dst_safe) reg_free_block(gen, base);
}

// ============================================================================
// 安全访问（?.）
// ============================================================================

void gen_safe_access(CodeGen* gen, Ast* ast, int dst) {
    // obj?.field / obj?.method(args)
    //   R[obj]    = 求值对象
    //   R[isnull] = IS_NULL R[obj]
    //   JMP_IF_TRUE R[isnull] → null 路径
    //   非 null 路径：GET_FIELD（或 GET_METHOD + 实参 + CALL）→ R[dst]
    //   JMP → end
    //   null 路径：R[dst] = null
    //   end:
    int line = ast->line;
    int obj_reg = gen_expr(gen, ast->u.safe_access.obj);

    int isnull = reg_alloc(gen);
    emit_is_null(gen, isnull, obj_reg, line);
    int jmp_null = emit_jmp_if_true(gen, isnull, line);
    reg_free(gen, isnull);

    // --- 非 null 路径 ---
    if (!ast->u.safe_access.is_call) {
        int field_idx = ast->u.safe_access.field_index;
        TypeInfo* ot = infer_expr_type(gen->sem, ast->u.safe_access.obj);
        int use_field_op = (ot && (ot->kind == TYPE_STRUCT || ot->kind == TYPE_CSTRUCT)
                            && field_idx >= 0);
        if (use_field_op) {
            emit_field_op(gen, OP_GET_FIELD, dst, obj_reg, field_idx, line);
        } else {
            const char* fname = ast->u.safe_access.name;
            int ireg = reg_alloc(gen);
            int c = make_constant(gen, val_obj((Object*)str_copy(
                                      fname ? fname : "", fname ? (int)strlen(fname) : 0)));
            emit_loadk_to(gen, ireg, c, line);
            reg_encode_iABC(gen->chunk, OP_INDEX, dst, obj_reg, ireg, line);
            reg_free(gen, ireg);
        }
        if (ot) type_free(ot);
    } else {
        int nargs = ast->u.safe_access.args.count;
        const char* mname = ast->u.safe_access.name ? ast->u.safe_access.name : "";
        // DCE：`obj?.m(...)` 也是 OP_GET_METHOD 的一处发射点（同样要记方法引用）
        {
            TypeInfo* sot = infer_expr_type(gen->sem, ast->u.safe_access.obj);
            dce_note_method_ref((sot && sot->kind == TYPE_STRUCT) ? sot->struct_name : NULL, mname);
            if (sot) type_free(sot);
        }
        // callee + 实参必须连号（VM 按 A+i 取参），整块分配后把对象搬进来
        int base = reg_alloc_block(gen, nargs + 1);
        if (base != obj_reg) emit_mov(gen, base, obj_reg, line);

        int name_const = make_constant(gen, val_obj((Object*)str_copy(mname, (int)strlen(mname))));
        if (name_const == 0 || name_const > 255) {
            reg_encode_iABC(gen->chunk, OP_GET_METHOD, base, base, 0, line);
            reg_encode_iAx(gen->chunk, OP_EXTRAARG, name_const, line);
        } else {
            reg_encode_iABC(gen->chunk, OP_GET_METHOD, base, base, name_const, line);
        }
        for (int i = 0; i < nargs; i++) {
            gen_expr_to(gen, ast->u.safe_access.args.items[i], base + 1 + i);
        }
        emit_call(gen, base, nargs, 1, line);
        if (base != dst) emit_mov(gen, dst, base, line);
        reg_free_block(gen, base);
    }

    int jmp_end = emit_jmp(gen, line);

    // --- null 路径 ---
    patch_jmp(gen, jmp_null);
    emit_loadnil_to(gen, dst, line);

    patch_jmp(gen, jmp_end);
    reg_free(gen, obj_reg);
}

// ============================================================================
// 辅助：非 null 跳转（用于空合并）
// ============================================================================

// 临时实现：JMP_IF_TRUE
int emit_jmp_if_true_ex(CodeGen* gen, int a, int line) {
    return emit_jmp_if_true(gen, a, line);
}
