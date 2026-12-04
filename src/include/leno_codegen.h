#ifndef LENO_CODEGEN_H
#define LENO_CODEGEN_H

#include "leno_ast.h"
#include "leno_semantic.h"
#include "leno_vm.h"

// ============================================================================
// 循环上下文（用于 break 和 continue）
// ============================================================================

typedef struct {
    // ★ 2026-10-30：由固定 [256] 改成**按需增长**。固定数组在"一个循环里超过 256 条
    //   break/continue"时会越界写（ASAN 实测 heap-buffer-overflow），而这类代码完全
    //   能由生成器/宏展开写出来。容量上限不再是语言限制。
    int* break_jumps;        // break 跳转位置数组（需要回填）
    int break_count;
    int break_cap;
    int* continue_jumps;     // continue 跳转位置数组（需要回填）
    int continue_count;
    int continue_cap;
    int continue_target;      // continue 跳转目标位置（用于简单循环）
    // ★ 2026-10-30：switch 也压入一层循环上下文（只为 `break` 跳出 switch），
    //   但 `continue` 不该以它为目标 —— 必须继续向外找**真正的循环**，
    //   否则 continue_jumps 挂在这层 switch 上、永远不会被回填（字节码偏移保持 0
    //   ⇒ 运行期等同"什么都不跳"，continue 静默退化成 fall through ✗）。见 gen_stmt。
    int is_switch;
    // ★ 建该循环时 CodeGen.finally_depth 的值：`break`/`continue` 在 finally 体内时，
    //   `finally_depth - ctx.finally_depth` = **要跨出几层 finally** ⇒ 需要补几条
    //   "离开 finally"的清理（OP_END_TRY A=2）。见 gen_stmt 的 AST_BREAK/AST_CONTINUE。
    int finally_depth;
    // ★ 建该循环时的循环嵌套深度（= 外层循环数）：判断某个活动 try-finally 是否在
    //   本循环内部（`break` 要跨过它）—— 见 CodeGen.try_fin_head 与 AST_BREAK。
    int loop_depth;
} LoopContext;

// 循环上下文链表节点（堆分配，无嵌套深度限制，不占栈空间）
typedef struct LoopContextNode {
    LoopContext ctx;
    struct LoopContextNode* prev;
} LoopContextNode;

// ============================================================================
// try-finally 活动区域（用于 break/continue 跨出时先跑 finally）
// ----------------------------------------------------------------------------
// 只在生成 try 体 / catch 体期间入栈（生成 finally 体时已出栈：finally 体内的
// break/continue 由 finally_depth 那一套清理，见 emit_leave_finally）。
// loop_depth = 进入该 try 时的外层循环数 ⇒ 与 LoopContext.loop_depth 比较可判断
// "这个 try 是否在目标循环内部（break 必须跨过它）"。
// ============================================================================
typedef struct TryFinNode {
    int loop_depth;
    struct TryFinNode* prev;
} TryFinNode;

// ============================================================================
// 析构追踪条目（用于在作用域结束/return 时调用析构函数）
// ============================================================================

typedef struct {
    int local_slot;    // 局部变量槽位索引（= 寄存器号）
} DtorEntry;

// ============================================================================
// 寄存器式字节码生成器
// ============================================================================
// 寄存器文件 = CallFrame.locals：
//   R0..arity-1     = 函数参数
//   R[arity..n-1]   = 声明的局部变量
//   R[n..max-1]     = 临时寄存器（空闲栈管理）
// local_count = 寄存器高水位（GC 依赖）
// ============================================================================

#define MAX_REG 256  // 单字节寄存器号上限（超过需 EXTEND 前缀）
#define MAX_MOD_ALIASES 64  // import 别名登记上限（区分原生模块与 .leno 模块）

typedef struct {
    Chunk* chunk;
    Semantic* sem;
    int scope_depth;
    LoopContextNode* loop_head;    // 链表头（当前最内层循环），使用链式堆分配避免栈溢出
    int loop_count;                 // 循环嵌套深度
    // 当前正在生成的 try/catch 体所属的 try-with-finally 链（见 TryFinNode）
    TryFinNode* try_fin_head;
    int try_fin_depth;              // 活动 try-with-finally 层数（不含 finally 体本身）
    // 当前正在生成的位置在**第几层 finally 体**里（0 = 不在 finally 里）。
    //   gen_try 生成 finally 体前后 ++/--；`break`/`continue` 据此补"离开 finally"清理。
    int finally_depth;
    ObjFunction* current_func;     // 当前正在生成的函数（用于更新 local_count）
    Ast* current_func_ast;         // 当前函数的 **AST**（gen_return 要用它取声明的返回类型做
                                   //   返回值规范化 —— ObjFunction 上的 return_types 在寄存器式
                                   //   里从未被填过，不能依赖）
    // --- 寄存器分配器 ---
    int next_reg;           // 下一个可分配的寄存器号（= 参数+声明变量数量）
    int max_reg;            // 寄存器高水位（临时寄存器峰值，写回 local_count）
    int free_regs[MAX_REG]; // 空闲寄存器栈
    int freetop;            // 空闲栈顶
    int scope_base;         // 当前作用域起始寄存器（作用域退出时回退到此）
    // ★ 2026-11-12：局部槽位的**声明类型**（NULL = 不是 Ptr[T]）。
    //   用途：赋值处补发 Ptr 元素类型标注时，元素是 **cstruct / 嵌套指针** 需要
    //   `TypeInfo`（要类型名的定义），而 `SymRef.element_type_kind` 只有一个 TypeKind
    //   —— 实测 `Ptr[V3] p = ffi.malloc(12); p = ffi.malloc(12); p[0].x`
    //   报「Ptr[cstruct] 缺少元素类型信息」。这里记的是 AST 里的 TypeInfo（生命周期够长）。
    //   ⚠ 每函数入口清零（槽位会在函数间复用）。
    TypeInfo* ptr_decl_local[MAX_REG];
    // ★ 2026-12-04（压测）：每个局部/形参槽位的**声明类型**（AST 持有，不释放）。
    //   用途：`arr.add(x)` / `arr[i] = x` 这类"写进已声明容器"的位置，要按**元素类型**
    //   补 bool→int 等隐式加宽 CAST；而 `infer_expr_type` 对局部数组有时只给出**裸 Array**
    //   （element_type 为 NULL）—— 实测 `Array[int] a; a.add(true)` 因此漏转。
    //   ⚠ 每函数入口清零（槽位在函数间复用），与 ptr_decl_local 同步维护。
    TypeInfo* decl_local_type[MAX_REG];
    // --- 析构追踪 ---
    DtorEntry* dtor_entries;
    int dtor_count;
    int dtor_capacity;
    int dtor_temp_slot;     // return 时保存返回值的临时寄存器（-1=未分配）
    // --- 多返回值 / 解构 ---
    int suppress_multi_pop;  // 解构声明上下文标记
    // --- import 别名表：区分「原生模块」与「.leno 源码模块」 ---
    //   两者的 AST_MODULE_CALL 长得一模一样（module_name 是别名、lib_ref 无信息、
    //   全局符号都是 SYM_GLOBAL），只能在 import 时登记，调用点回查。
    char* mod_aliases[MAX_MOD_ALIASES];
    char* mod_real_names[MAX_MOD_ALIASES];  // 真实模块名（native 方法表按它注册）
    unsigned char mod_alias_native[MAX_MOD_ALIASES];
    int mod_alias_count;
    // --- T33：字符串自追加特化 ---
    //   按寄存器槽位标记"该槽位可以安全原地追加"（1 = 可），由 str_append_analyze()
    //   在**每个函数体生成之前**重填（嵌套函数会覆盖 ⇒ codegen_func.c 里保存/恢复）。
    //   判据与 fail-safe 保证见 codegen.c 的说明。
    unsigned char str_append_ok[MAX_REG];
} CodeGen;

// 登记 import：别名 → 真实模块名 + 是否原生模块
//   别名（如 `import times as ti` 的 ti）与真实模块名（times）都要记住：
//   AST_MODULE_CALL 里只有别名，而 native 方法表是按真实名注册的。
static inline void codegen_record_module_alias(CodeGen* gen, const char* alias,
                                               const char* real_name, int is_native) {
    if (!alias || !alias[0]) return;
    for (int i = 0; i < gen->mod_alias_count; i++) {
        if (gen->mod_aliases[i] && strcmp(gen->mod_aliases[i], alias) == 0) {
            gen->mod_alias_native[i] = (unsigned char)(is_native ? 1 : 0);
            if (real_name) {
                free(gen->mod_real_names[i]);
                gen->mod_real_names[i] = strdup(real_name);
            }
            return;
        }
    }
    if (gen->mod_alias_count >= MAX_MOD_ALIASES) return;
    int i = gen->mod_alias_count++;
    gen->mod_aliases[i] = strdup(alias);
    gen->mod_real_names[i] = strdup(real_name ? real_name : alias);
    gen->mod_alias_native[i] = (unsigned char)(is_native ? 1 : 0);
}

// 查别名：返回是否原生模块，*real_name 回填真实模块名（未登记则回退为别名本身）
static inline int codegen_module_lookup(CodeGen* gen, const char* alias,
                                        const char** real_name, int* found) {
    if (found) *found = 0;
    if (real_name) *real_name = alias;
    if (!alias) return 0;
    for (int i = 0; i < gen->mod_alias_count; i++) {
        if (gen->mod_aliases[i] && strcmp(gen->mod_aliases[i], alias) == 0) {
            if (found) *found = 1;
            if (real_name) *real_name = gen->mod_real_names[i];
            return gen->mod_alias_native[i];
        }
    }
    return 0;
}

void codegen_init(CodeGen* gen, Chunk* chunk, Semantic* sem);
void codegen_cleanup(CodeGen* gen);
void codegen(CodeGen* gen, Ast* ast);
void codegen_module(CodeGen* gen, Ast* ast);
// --- T33：字符串自追加特化（定义在 codegen.c）---
//   `s = s + <expr>` 形态判定（codegen.c 与 codegen_stmt.c 共用，避免两处判据分叉）。
//   ⚠ target_ref 必须是**语义阶段解析后**的目标引用（assign_target_ref / u.assign.refs[i]）；
//     赋值目标位置的 AST_VAR 自带的 ref 没被解析（kind 仍是默认 SYM_GLOBAL），不能用。
int ast_is_self_append(SymRef* target_ref, Ast* value);
//   分析一个函数体，重填 gen->str_append_ok（判据与 fail-safe 见 codegen.c 的说明）
void str_append_analyze(CodeGen* gen, Ast* func_body);

// （原 codegen_set_func_dict：dead API，2026-09-25 随模块编译第 4 步一并删除）
void codegen_set_module(ObjModule* module);
void codegen_add_dtor_entry(CodeGen* gen, int local_slot);

// 函数生成（供 codegen_stmt.c 使用）
ObjFunction* gen_func_proto(CodeGen* gen, Ast* ast);
void gen_func_closure(CodeGen* gen, Ast* ast, ObjFunction* func);
// 发射 OP_CLOSURE + upvalue 捕获描述（定义在 codegen_func.c）
void emit_closure_upvals(CodeGen* gen, int dst, int const_idx, Ast* ast);

// ============================================================================
// 寄存器分配 API
// ============================================================================

// 借一个临时寄存器
// 注意：free 栈里可能出现 >= next_reg 的号（调用点整块回退 next_reg 后，
// 块内被 free 的号就"悬空"了）——这类号必须丢弃，否则会与块内已占用的寄存器撞车。
static inline int reg_alloc(CodeGen* gen) {
    while (gen->freetop > 0) {
        int r = gen->free_regs[--gen->freetop];
        if (r < gen->next_reg) return r;
    }
    int r = gen->next_reg++;
    if (gen->next_reg > gen->max_reg) gen->max_reg = gen->next_reg;
    return r;
}

// 归还一个临时寄存器
// 只接受"确实是本函数临时区内的号"（r < next_reg），否则会把变量槽位（0/1 等）
// 混进 free 栈，后续临时寄存器分配就会覆盖变量。
static inline void reg_free(CodeGen* gen, int r) {
    // ★ 2026-10-24：**必须挡住 freetop 越界**。
    //   free_regs[] 只有 MAX_REG(256) 个槽；原来只判了 r，没判 freetop ⇒
    //   一旦压栈次数超过容量就是**堆越界写**，症状是进程以 0xC0000374
    //   （STATUS_HEAP_CORRUPTION）静默退出、无任何输出 —— 实测只有
    //   "被 Leno 父进程用 _exec 拉起 + 全新编译"时才暴露（堆布局不同）。
    //   越界时丢弃即可：丢一个可复用号只会多占一个寄存器，不会生成错代码。
    if (r >= 0 && r < MAX_REG && r < gen->next_reg && gen->freetop < MAX_REG) {
        gen->free_regs[gen->freetop++] = r;
    }
}

// 连续分配 n 个寄存器（调用点 / 多返回值等需要"实参紧随 callee"的场景）
// 会把 free 栈清空：块内号码不能被复用，否则实参会被后续分配覆盖。
static inline int reg_alloc_block(CodeGen* gen, int n) {
    gen->freetop = 0;
    int base = gen->next_reg;
    gen->next_reg += n;
    if (gen->next_reg > gen->max_reg) gen->max_reg = gen->next_reg;
    return base;
}

// 整块归还：回退 next_reg 到 base
static inline void reg_free_block(CodeGen* gen, int base) {
    if (base >= 0 && base < gen->next_reg) {
        gen->next_reg = base;
        if (gen->freetop > 0) {
            int keep = 0;
            while (keep < gen->freetop && gen->free_regs[keep] < base) keep++;
            gen->freetop = keep;
        }
    }
}

// [from, to) 里的寄存器是否**全部**可当临时寄存器用
// ----------------------------------------------------------------------------
// 判据与 reg_alloc 完全一致：号 >= next_reg（还没分配过）或**当前在空闲栈里**（已归还）。
// 用途：调用点判定「能否直接以 dst 为基址」—— 成立时结果天然落在 dst，
//   可省掉结尾那条"结果 MOV"。
// 实测（pbkdf2）：本判据让主耗时 9.10ms → 8.74ms（min，交替 5 轮 4 胜）。
// ⚠ 但**对"dst 是变量槽"的形态判不中** —— 诊断（`R55/R56 不可用, freetop=0`）显示：
//   槽位既不在空闲栈、号又 < next_reg ⇒ 一律判"已分配未归还"。
//   而 SHA-256 轮体里那 4 条结果 MOV 恰好全是这种（`T1/T2/e/a` 变量槽）。
//   要救它们必须引入**变量活跃性分析**（证明"该槽此刻已死"），那是另一个量级的工程。
//   ⚠ 另注：`reg_alloc_block` 开头会清空空闲栈 ⇒ freetop 常年为 0，
//     "在空闲栈里"这条不常成立；真正让本判据生效的是**号 >= next_reg**的情形。
static inline int regs_available(CodeGen* gen, int from, int to) {
    for (int r = from; r < to; r++) {
        if (r >= gen->next_reg) continue;          // 尚未分配 ⇒ 可用
        int found = 0;
        for (int i = 0; i < gen->freetop; i++) {
            if (gen->free_regs[i] == r) { found = 1; break; }
        }
        if (!found) return 0;                      // 已分配且未归还 ⇒ 不可用
    }
    return 1;
}

// 丢掉空闲栈里 >= base 的条目（保留 base 以下的，它们仍然可安全复用）
// ----------------------------------------------------------------------------
// 为什么必须有这一步：`reg_alloc_block` 会 `freetop = 0`，但**调用点取 dst 为基址**
// 的那条路径（`base = dst`，为省一条结果 MOV）**不经过**它。于是"更早的语句/变量声明"
// 留在空闲栈里的陈旧槽位会一直有效，只要它落在**新预留的实参区**（base+1..）里，
// 求值实参时的 reg_alloc 就会把它当临时寄存器发出去，把实参盖掉。
// 实测（pvz.leno 植物大战僵尸 render 路径崩溃的真凶）：
//     updatePlants 里 `spawnSunAt(g, p.x - 6.0, p.y - 60.0, false, p.y - 8.0)`
//     ⇒ 实参0 `g` 落在 R20，随后 `p.x - 6.0` 的 float 常量临时寄存器也拿到 R20
//       （`reg_alloc` 弹到了那个陈旧槽位）⇒ R20 变成 6.0
//     ⇒ 被调方 spawnSunAt 的局部 0（参数 g）是 float ⇒ 343 行 `g.suns` 报
//        「字段访问需要结构体对象」，游戏直接退出。
// 同一论证也适用于"新局部变量的槽位"：那个槽位从此属于变量，绝不能当临时寄存器发出去。
static inline void reg_prune_free_from(CodeGen* gen, int base) {
    if (gen->freetop > 0) {
        int keep = 0;
        for (int i = 0; i < gen->freetop; i++) {
            if (gen->free_regs[i] < base) gen->free_regs[keep++] = gen->free_regs[i];
        }
        gen->freetop = keep;
    }
}

// 预留调用块 [base, base+n)：抬高寄存器高水位 + 丢掉落在块内的空闲槽位。
// 收尾用 reg_free_block(gen, base)（已含同样的修剪）。
static inline void reg_reserve_call_block(CodeGen* gen, int base, int n) {
    int need = base + n;
    if (need > gen->next_reg) gen->next_reg = need;
    if (need > gen->max_reg) gen->max_reg = need;
    reg_prune_free_from(gen, base);
}

// 进入作用域：记录当前 next_reg 为 scope_base
static inline void reg_scope_enter(CodeGen* gen) {
    // 保存当前 scope_base，push 到 next_reg 之前的位置
    // 简化版：scope_base = next_reg，退出时 next_reg 回退到 scope_base
    gen->scope_base = gen->next_reg;
    gen->scope_depth++;
}

// 退出作用域：临时寄存器回退到 scope_base
static inline void reg_scope_exit(CodeGen* gen) {
    gen->next_reg = gen->scope_base;
    gen->freetop = 0;  // 空闲栈清空（所有临时寄存器失效）
    gen->scope_depth--;
}

#endif // LENO_CODEGEN_H
