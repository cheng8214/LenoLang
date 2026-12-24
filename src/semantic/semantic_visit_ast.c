#include "semantic_internal.h"

// 注解（2026-10-31）：收集 @optkeys + 在调用点检查未知键，实现在 semantic_annotations.c
//   ⚠ 一期只管**同模块**的直接调用、只查**字面量 Dict**、只警告不中断 ✓
extern void annos_reset_all(void);
extern void annos_collect_func(Ast* ast);
// 跨模块（`SDL3.createHBox({...})`）也在里面处理 —— 键表来自模块符号表
//   ⚠ 必须在 AST_CALL 阶段查：改写成 AST_MODULE_CALL 之后实参已不是原始字面量 ✗
extern void annos_check_call(Semantic* s, Ast* ast);
extern void annos_check_module(Ast* ast, const char* keys_csv, const char* mod_path, Semantic* s);
// 从被调函数的 AST 直接取注解 —— 同模块 / 跨模块通用（见 visit_expr.inc 的参数检查处 ✓）
//   Semantic* 用于值类型检查（infer_expr_type，2026-11-01）
extern void annos_check_call_def(Ast* call_ast, Ast* func_def, Semantic* s);

// ============================================================================
// 泛型类型推断辅助
// ============================================================================
#include "visitinc/visit_generic.inc"

// ★ 2026-11-10（P4 enum 载荷 步 3/6 + 4/6）：带载荷 enum 的构造/匹配改写
//   （依赖上面的泛型工具与 visit；必须在 visit_control / visit_expr 之前包含）
#include "visitinc/enum_payload.inc"

// ============================================================================
// ★ pri：成员私有的编译期检查（默认全公有 ✓）
// ============================================================================
// 语义（2026-09-29 定稿）：
//   · 默认**全部公有** ⇒ 只有显式写了 `pri` 的成员才拦 ✓（定稿前全仓无一处 pri ⇒ 零影响 ✓）
//   · `_` 前缀**不是**规则 ✗ —— 它只是书写者的命名习惯（全仓大量在用），编译器不看它 ✓
//   · 允许：该 struct **自己的方法内部**访问（含 self.xxx ✓，靠 self 的类型判定 ✓）
//   · 拦住：其他任何地方（同文件别的 struct ✓、应用 ✓、别的模块 ✓）
//   · 报错进 ERR_SEMANTIC ⇒ `-c` 下非零退出 ✓（可进 CI ✓）
//
// ⚠ 已知边界（v1，写在这个注释里免得被误以为"全拦住了" ✗）：
//   运行期**按名字**找成员的通路拦不住 —— obj["字段名"]（vm 的 struct_get_field_index ✓）、
//   静态类型是 any/Dict（codegen 故意走运行期按名分发 ✓）、泛型回落成 any ✓。
//   要拦得把可见性编进 StructFieldInfo/StructMethodInfo 并在运行期 lookup 里校验（v2 ✓）。
// ⚠ 拿不到 struct 定义 AST 时**放行** ✗（宁可漏报，不可误报 ✓）；跨模块导入的 struct 目前
//   多数取不到 AST ⇒ 走放行 ✅（v1 的已知缺口，v2 用模块符号表补 ✓）

// 在当前文件里找 struct 定义（含 `export struct` ✓ —— 与 visit_expr.inc 里前向查找同款 ✓）
static Ast* pri_find_struct_def(Semantic* s, const char* struct_name) {
    if (!s || !struct_name || !s->root) return NULL;
    for (int i = 0; i < s->root->u.block.count; i++) {
        Ast* st = s->root->u.block.items[i];
        if (!st) continue;
        if (st->kind == AST_STRUCT_DEF && st->u.struct_def.name &&
            strcmp(st->u.struct_def.name, struct_name) == 0) {
            return st;
        }
        if (st->kind == AST_EXPORT && st->u.export.decl &&
            st->u.export.decl->kind == AST_STRUCT_DEF &&
            st->u.export.decl->u.struct_def.name &&
            strcmp(st->u.export.decl->u.struct_def.name, struct_name) == 0) {
            return st->u.export.decl;
        }
    }
    return NULL;
}

// 当前是否在 `struct_name` 自己的方法内部（看 `self` 的静态类型 ✓ —— 只有方法里才有 self ✓）
static int pri_inside_own_method(Semantic* s, const char* struct_name) {
    if (!s || !struct_name) return 0;
    // 跨模块 extend 的方法体：self 的类型虽然等于目标 struct，但代码不在定义模块里 ⇒
    //   不能算"自己的方法内部"（否则 pri 检查被整体绕过，实测能读到私有字段 ✗）
    if (s->in_cross_module_extend) return 0;
    Symbol* self_sym = scope_resolve(s->current, "self");
    if (!self_sym || !self_sym->type || !self_sym->type->struct_name) return 0;
    return strcmp(self_sym->type->struct_name, struct_name) == 0;
}

// 该字段是否私有；命中时用 out_line 带回声明行（struct 定义行 ✓；0 = 信息不可得 ✓）
static int pri_field_is_private(Semantic* s, const char* struct_name, const char* field_name, int* out_line) {
    Ast* def = pri_find_struct_def(s, struct_name);
    if (!def || !def->u.struct_def.field_private) return 0;
    for (int i = 0; i < def->u.struct_def.field_count; i++) {
        if (def->u.struct_def.field_names[i] &&
            strcmp(def->u.struct_def.field_names[i], field_name) == 0) {
            if (def->u.struct_def.field_private[i]) {
                if (out_line) *out_line = def->line;
                return 1;
            }
            return 0;   // 找到字段但没标 pri ⇒ 公有 ✓
        }
    }
    return 0;
}

// 该方法是否私有（同上 ✓）
static int pri_method_is_private(Semantic* s, const char* struct_name, const char* method_name, int* out_line) {
    Ast* def = pri_find_struct_def(s, struct_name);
    if (!def) return 0;
    for (int i = 0; i < def->u.struct_def.method_count; i++) {
        Ast* m = def->u.struct_def.methods[i];
        if (m && m->kind == AST_FUNC_DEF && m->u.func.name &&
            strcmp(m->u.func.name, method_name) == 0) {
            if (m->u.func.is_private) {
                if (out_line) *out_line = m->line;
                return 1;
            }
            return 0;
        }
    }
    return 0;
}

// ============ 跨模块：从**导入模块的符号表**里查私有位 ============
// 为什么必须有这一支：导入方**拿不到被导入 struct 的定义 AST** ✗
//   ⇒ 只靠 AST 判私有会静默放行 ✗（实测：应用 use 框架模块后碰 pri 成员，一条报错都没有 ✓）
// 数据来源：文本扫描器剥掉 `pri` 时写进 ModuleStructField/Method.is_private ✓，
//   再随 .lenosymc 缓存往返（缓存版本已升到 v32 ✓）
static int pri_imported_field_private(Semantic* s, const char* struct_name,
                                      const char* field_name, int* out_line,
                                      const char** out_file) {
    if (!s || !struct_name || !field_name) return 0;
    for (int mi = 0; mi < s->imported_module_count; mi++) {
        ModuleSymbolTable* t = s->imported_modules[mi].sym_table;
        if (!t) continue;
        ModuleStructSymbol* ss = module_symbol_table_find_struct(t, struct_name);
        if (!ss) continue;
        for (int j = 0; j < ss->field_count; j++) {
            if (ss->fields[j].name && strcmp(ss->fields[j].name, field_name) == 0) {
                if (ss->fields[j].is_private) {
                    if (out_line) *out_line = ss->fields[j].line;
                    // ★ 2026-11-04：声明**不在当前编译单元**里 ⇒ 报错文案必须用模块文件路径，
                    //   此前一律套 error_get_filename()（= 调用方文件）⇒ 指向错文件且行号对不上 ✗
                    if (out_file) *out_file = s->imported_modules[mi].file_path;
                    return 1;
                }
                return 0;   // 找到但没标 pri ⇒ 公有 ✓
            }
        }
    }
    return 0;
}

static int pri_imported_method_private(Semantic* s, const char* struct_name,
                                       const char* method_name, int* out_line,
                                       const char** out_file) {
    if (!s || !struct_name || !method_name) return 0;
    for (int mi = 0; mi < s->imported_module_count; mi++) {
        ModuleSymbolTable* t = s->imported_modules[mi].sym_table;
        if (!t) continue;
        ModuleStructMethod* m = module_symbol_table_find_struct_method(t, struct_name, method_name);
        if (m) {
            if (m->is_private) {
                if (out_line) *out_line = m->line;
                if (out_file) *out_file = s->imported_modules[mi].file_path;
                return 1;
            }
            return 0;
        }
    }
    // ★ 2026-11-04：**扩展方法**不在目标 struct 的 methods 里，而在各模块符号表的
    //   extends 段 ⇒ 同口径再扫一遍。缺了这段，`pri func` 写在跨模块 extend 里等于
    //   完全公开：主程序能 `p.helper()`、另一个扩展模块里的裸调用也能进去（实测都能跑 ✗）。
    //   语义按设计 §5.4 补齐："同一模块内的其它文件可调，模块外不可调" ——
    //   本模块自己的 extend 方法不在**导入**表里（不会命中这里）⇒ 自己调自己仍然放行 ✓
    for (int mi = 0; mi < s->imported_module_count; mi++) {
        ModuleSymbolTable* t = s->imported_modules[mi].sym_table;
        if (!t) continue;
        for (int ei = 0; ei < t->extend_count; ei++) {
            ModuleExtendSymbol* ex = &t->extends[ei];
            if (!ex->type_name || strcmp(ex->type_name, struct_name) != 0) continue;
            for (int k = 0; k < ex->method_count; k++) {
                ModuleStructMethod* em = &ex->methods[k];
                if (!em->name || strcmp(em->name, method_name) != 0) continue;
                if (em->is_private) {
                    if (out_line) *out_line = em->line;
                    if (out_file) *out_file = s->imported_modules[mi].file_path;
                    return 1;
                }
                return 0;
            }
        }
    }
    return 0;
}

// 统一的报错文案（字段/方法共用 ✓ —— 这套东西值钱的地方就在这句话 ✓）
// decl_file = 声明所在文件（NULL ⇒ 当前编译单元，**本地**声明就是这样）
static void pri_report(Semantic* s, Ast* ast, const char* kind, const char* struct_name,
                       const char* member, int decl_line, const char* decl_file) {
    (void)s;
    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
        "'%s.%s' 是 pri 私有%s（%s 第 %d 行）—— 只有 %s 自己的方法内部可以访问它；"
        "要对外开放就把 'pri' 去掉（默认全公有）",
        struct_name, member, kind, decl_file ? decl_file : error_get_filename(),
        decl_line, struct_name);
}

// 字段访问检查（读 ✓ 写 ✓ 都走 AST_FIELD_ACCESS ✓ ⇒ 一处即可 ✓）
// ⚠ 非 static：semantic_type.c 的 infer_expr_type 里也要用（跨模块的表那时才加载好 ✓）
void pri_check_field_access(Semantic* s, Ast* ast, TypeInfo* obj_type, const char* field_name) {
    if (!obj_type || obj_type->kind != TYPE_STRUCT || !obj_type->struct_name) return;
    if (pri_inside_own_method(s, obj_type->struct_name)) return;
    int line = 0;
    const char* decl_file = NULL;
    if (pri_field_is_private(s, obj_type->struct_name, field_name, &line)) {
        pri_report(s, ast, "字段", obj_type->struct_name, field_name, line, NULL);
        return;
    }
    // 本文件里没有这个 struct 的定义（= 它是**导入**进来的 ✓）⇒ 查模块符号表 ✓
    if (pri_find_struct_def(s, obj_type->struct_name) == NULL &&
        pri_imported_field_private(s, obj_type->struct_name, field_name, &line, &decl_file)) {
        pri_report(s, ast, "字段", obj_type->struct_name, field_name, line, decl_file);
    }
}

// 方法调用检查（obj.method() ✓）
// ⚠ 非 static：semantic_type.c 的表达式侧方法解析里也要用（同字段侧的理由 ✓）
void pri_check_method_access(Semantic* s, Ast* ast, TypeInfo* obj_type, const char* method_name) {
    if (!obj_type || obj_type->kind != TYPE_STRUCT || !obj_type->struct_name) return;
    if (pri_inside_own_method(s, obj_type->struct_name)) return;
    int line = 0;
    const char* decl_file = NULL;
    if (pri_method_is_private(s, obj_type->struct_name, method_name, &line)) {
        pri_report(s, ast, "方法", obj_type->struct_name, method_name, line, NULL);
        return;
    }
    // 跨模块兜底（同字段侧 ✓）
    if (pri_find_struct_def(s, obj_type->struct_name) == NULL &&
        pri_imported_method_private(s, obj_type->struct_name, method_name, &line, &decl_file)) {
        pri_report(s, ast, "方法", obj_type->struct_name, method_name, line, decl_file);
    }
}

// ============================================================================
// use 导入 alias 时，递归导入底层类型依赖
// 当 use 导入 alias（如 EventHandler = func(Event):bool）时，
// alias 底层类型引用的其他类型（如 Event）不会自动带入当前作用域。
// 此函数递归扫描 TypeInfo，将引用的 struct/cstruct/face/enum/alias 自动导入。
// ============================================================================
static void import_type_deps(Semantic* s, ImportedModuleInfo* module_info, TypeInfo* type_info) {
    if (!type_info || !module_info || !module_info->sym_table) return;

    // 递归处理子类型
    switch (type_info->kind) {
        case TYPE_FUNCTION:
            // 函数类型：递归处理参数类型和返回类型
            if (type_info->param_types) {
                for (int i = 0; i < type_info->param_count; i++) {
                    import_type_deps(s, module_info, type_info->param_types[i]);
                }
            }
            if (type_info->return_type) {
                import_type_deps(s, module_info, type_info->return_type);
            }
            break;
        case TYPE_ARRAY:
            if (type_info->element_type) {
                import_type_deps(s, module_info, type_info->element_type);
            }
            break;
        case TYPE_DICT:
            if (type_info->key_type) {
                import_type_deps(s, module_info, type_info->key_type);
            }
            if (type_info->value_type) {
                import_type_deps(s, module_info, type_info->value_type);
            }
            break;
        case TYPE_PTR_GENERIC:
            if (type_info->element_type) {
                import_type_deps(s, module_info, type_info->element_type);
            }
            break;
        case TYPE_STRUCT:
        case TYPE_CSTRUCT:
        case TYPE_FACE:
        case TYPE_ENUM: {
            // 这些类型有 struct_name，需要检查是否已在当前作用域
            if (!type_info->struct_name) break;
            // 如果当前作用域已有该类型，无需重复导入
            Symbol* existing = scope_resolve_local(s->current, type_info->struct_name);
            if (existing) break;

            // 从源模块符号表中查找并导入
            const char* dep_name = type_info->struct_name;

            // 尝试 struct/cstruct
            ModuleStructSymbol* ssym = module_symbol_table_find_struct(module_info->sym_table, dep_name);
            if (ssym) {
                SymKind kind = ssym->is_cstruct ? SYM_CSTRUCT : SYM_STRUCT;
                Symbol* sym = scope_define(s->current, dep_name, kind);
                if (sym) {
                    // 字段与泛型参数：走**唯一实现**（此前这份只按扁平字段重建 ⇒ 丢嵌套泛型，
                    // 与 AST_USE 那份不一致；实测 Array[Array[int]] → Array[Array]。
                    // 详见 assert/test_alias_type_deps_struct_fields.leno 与
                    // semantic_type_utils.c 里 semantic_attach_struct_fields 的说明）
                    semantic_attach_struct_fields(sym, ssym);
                    // 全局 struct_def 注册 + 方法占位符注册：走**唯一实现**
                    // （此前这里那份贫：方法占位符不填 param_types / type_params ⇒ 泛型方法经
                    //   alias 这条导入路时返回类型停在未替换的 `T`、类型检查被静默跳过。
                    //   见 assert/test_generic_type_param_paths.leno 判据 3）
                    semantic_register_struct_from_module(s, ssym);
                }
                break;
            }
            // 尝试 enum
            ModuleEnumSymbol* esym = module_symbol_table_find_enum(module_info->sym_table, dep_name);
            if (esym) {
                Symbol* sym = scope_define(s->current, dep_name, SYM_TYPE);
                if (sym) {
                    sym->type = type_new(TYPE_ENUM);
                    sym->type->struct_name = strdup(dep_name);
                    sym->enum_value_count = esym->member_count;
                    sym->enum_value_names = (char**)malloc(sizeof(char*) * esym->member_count);
                    sym->enum_values = (int64_t*)malloc(sizeof(int64_t) * esym->member_count);
                    for (int mi = 0; mi < esym->member_count; mi++) {
                        sym->enum_value_names[mi] = strdup(esym->member_names[mi]);
                        sym->enum_values[mi] = esym->member_values[mi];
                    }
                }
                break;
            }
            // 尝试 face
            ModuleFaceSymbol* fsym = module_symbol_table_find_face(module_info->sym_table, dep_name);
            if (fsym) {
                Symbol* sym = scope_define(s->current, dep_name, SYM_TYPE);
                if (sym) {
                    sym->type = type_new(TYPE_FACE);
                    sym->type->struct_name = strdup(dep_name);
                }
                if (!face_def_find(dep_name)) {
                    ObjFaceDef* fdef = face_def_new(dep_name, fsym->method_count);
                    if (fdef) {
                        for (int mi = 0; mi < fsym->method_count; mi++) {
                            fdef->methods[mi].name = strdup(fsym->methods[mi].name);
                            fdef->methods[mi].return_type = type_new(fsym->methods[mi].return_type);
                            fdef->methods[mi].param_count = 0;
                            fdef->methods[mi].param_types = NULL;
                        }
                        face_def_register(fdef);
                    }
                }
                break;
            }
            // 尝试 alias（依赖也可能是另一个 alias）
            ModuleAliasSymbol* asym = module_symbol_table_find_alias(module_info->sym_table, dep_name);
            if (asym) {
                Symbol* sym = scope_define(s->current, dep_name, SYM_TYPE);
                if (sym && asym->type_info) {
                    sym->type = type_copy(asym->type_info);
                    // 递归导入 alias 的底层类型依赖
                    import_type_deps(s, module_info, asym->type_info);
                }
                break;
            }
            // clib 类型
            ModuleClibSymbol* csym = module_symbol_table_find_clib(module_info->sym_table, dep_name);
            if (csym) {
                Symbol* sym = scope_define(s->current, dep_name, SYM_TYPE);
                if (sym) {
                    sym->type = type_new(TYPE_CLIB);
                    sym->type->struct_name = strdup(dep_name);
                }
                break;
            }
            break;
        }
        default:
            break;
    }
}

// ★ 守卫影子的 kind：**只收窄类型，绝不改寻址方式**（2026-11-09）
// ----------------------------------------------------------------------------
// 收窄/类型守卫都是"建一个同名影子符号、复用原 index"的手法。这里的 index 含义**随 kind 变**：
//   局部/参数 ⇒ 寄存器号；SYM_GLOBAL ⇒ 全局槽位号；SYM_MODULE ⇒ 模块槽位号；SYM_UPVALUE ⇒ upvalue 号。
// 所以影子符号的 kind 必须与原符号一致，否则 codegen 会拿"模块/全局槽位号"当寄存器号发指令。
//   实测代价（Aria，2026-11-09）：`Font? _font` 是模块级变量，进入 `if _font != null and ...` 后
//   被收窄成 SYM_LOCAL(index=22) ⇒ 运行期读 22 号寄存器，报「类型 string 上不存在方法 'setSSAA'」，
//   跟"变量明明是 Font"完全对不上，查了很久 ✗。
// ⇒ 六处建影子的地方（apply_null_narrowing / if-is 的 then+else / 旧单条件守卫 / switch-is /
//   `and` 链里的 is 守卫）**统一走这个函数**，别再各自写三元/if-else —— 漏一支就等于埋一个坑。
static SymKind guard_shadow_kind(SymKind k) {
    switch (k) {
        case SYM_UPVALUE: return SYM_UPVALUE;
        case SYM_GLOBAL:  return SYM_GLOBAL;
        case SYM_MODULE:  return SYM_MODULE;   // 模块级变量：index 是模块槽位号
        default:          return SYM_LOCAL;    // 局部/参数：影子复用同一寄存器槽位
    }
}

// ★ T27：`if a != null` 的空窄化 —— 进入对应分支后，让 `a` 不再被判为「确定为 null」。
// ----------------------------------------------------------------------------
// T11 的 `Symbol.is_null_value` 只认「声明即 null、此后未赋值」，没把 `if a != null` 的窄化
// 当豁免路径 ⇒ `int? a = null; if a != null { a + 1 }` 被误报成编译错误（而报错提示推荐的
// 正是这种写法）。这里把窄化补上：为分支内出现的 `a` 建一个同名影子符号（复用原槽位 index），
// 其 is_null_value 为 0 —— 之后 `a` 解析到影子符号，算术守卫就不会再报「确定为 null」。
//   narrow_on_ne：then 分支传 1（条件 `a != null` 成立 ⇒ 非空）；
//                 else 分支传 0（条件 `a == null` 不成立 ⇒ 非空）。
// ⚠ 只认 `VAR != null` / `VAR == null`，且只沿 `and` 链（or 有短路语义，不收窄）；
//   ★ 2026-11-08：除"确定为 null"（is_null_value）外，**可空类型**也要收窄 ——
//   此前 `int? a = 1; if a != null { a + 1 }` 仍报「可空类型运算」警告，而文案推荐的
//   正是这种写法（实测 n19 误报 ✗）⇒ 分支内影子符号的 type 清掉 nullable ✓。
//   类型非空的变量不建影子（收紧改动面 ✓）。
static void apply_null_narrowing(Semantic* s, Ast* cond, int narrow_on_ne) {
    if (!cond) return;
    Ast* stack[32];
    int top = 0;
    stack[top++] = cond;
    while (top > 0) {
        Ast* node = stack[--top];
        if (!node) continue;
        if (node->kind == AST_BINOP && node->u.binop.op == TOK_AND) {
            if (top < 31) stack[top++] = node->u.binop.r;
            if (top < 31) stack[top++] = node->u.binop.l;
            continue;
        }
        if (node->kind != AST_BINOP) continue;
        // then 分支认 `!=`，else 分支认 `==`（两者成立时都意味着变量非空）
        if ((node->u.binop.op == TOK_NEQ) != narrow_on_ne) continue;
        Ast* var_side = NULL;
        if (node->u.binop.l && node->u.binop.r) {
            if (node->u.binop.l->kind == AST_VAR && node->u.binop.r->kind == AST_NULL) {
                var_side = node->u.binop.l;
            } else if (node->u.binop.r->kind == AST_VAR && node->u.binop.l->kind == AST_NULL) {
                var_side = node->u.binop.r;
            }
        }
        if (!var_side || !var_side->u.var.name) continue;

        SymRef ref;
        memset(&ref, 0, sizeof(ref));
        Symbol* original_sym = resolve_variable_with_upvalue(s, var_side->u.var.name, &ref);
        if (!original_sym ||
            (!original_sym->is_null_value &&
             !(original_sym->type && original_sym->type->nullable))) {
            symref_dispose(&ref);
            continue;
        }
        if (!ref.name) { symref_dispose(&ref); continue; }

        // ★ 2026-11-09：**模块级变量（SYM_MODULE）必须原样保留 kind** ——
        //   影子符号只是"类型收窄视图"，取值的**寻址方式**不能变。
        //   漏掉这一支会退化成 SYM_LOCAL：codegen 见 SYM_LOCAL 就发 `MOV dst, index`，
        //   而 module 变量的 index 是**模块全局槽位号**、不是寄存器号 ⇒ 读到一个没赋过值的
        //   寄存器。实测（Aria，2026-11-09）：sdl_tooltip 的
        //     `Font? _font`（模块级）
        //     `if _font != null and _font.ok { _font.setSSAA(r.getSSAA()) }`
        //   进守卫分支后 `_font` 被收窄成 SYM_LOCAL(index=22) ⇒ 运行期 22 号寄存器里是别的东西，
        //   报「类型 string 上不存在方法 'setSSAA'」（换了语句切分就变成「类型 object」），
        //   跟 _font 明明是 Font、且上一行刚打印过 type=Font 完全对不上 ✗。
        //   引入 commit：0af3cccb（11-08 让"可空类型"也收窄）—— 之前只有 is_null_value 的
        //   变量才建影子，模块级可空变量不会走到这里，所以直到这次才炸出来。
        SymKind kind = guard_shadow_kind(ref.kind);   // 见上面的说明：kind 决定 index 的口径
        // 已有同名守卫符号（如 `a != null and a is Point` 的 is 守卫）⇒ scope_define 返回 NULL，
        // 复用即可 —— 那种影子符号的 is_null_value 本就是 0。
        Symbol* shadow = scope_define(s->current, var_side->u.var.name, kind);
        if (shadow) {
            if (original_sym->type) {
                shadow->type = type_copy(original_sym->type);
                shadow->type->nullable = 0;   // 分支内已确定非空 ⇒ 可空运算不再提醒 ✓
            }
            shadow->index = ref.index;      // 复用原槽位，代码生成读写的是同一个变量
            shadow->is_null_value = 0;
            shadow->is_initialized = 1;
        }
        symref_dispose(&ref);
    }
}

// ============================================================================
// 访问者模式 - 单遍处理
// ============================================================================
void visit_list(Semantic* s, AstList* list);

// 「as 恒失败」诊断用：TypeKind → 短名（只覆盖本诊断会涉及的标量；其余回「该类型」）
//   见 visit_type_check.inc 里 AST_AS_CAST 的两条静态诊断（string→数值/bool、数值→bool）
static const char* sem_as_kind_name(TypeKind k) {
    switch (k) {
        case TYPE_INT:    return "int";
        case TYPE_FLOAT:  return "float";
        case TYPE_BOOL:   return "bool";
        case TYPE_BIGINT: return "bigint";
        case TYPE_STRING: return "string";
        case TYPE_I8:  return "i8";
        case TYPE_U8:  return "u8";
        case TYPE_I16: return "i16";
        case TYPE_U16: return "u16";
        case TYPE_I32: return "i32";
        case TYPE_U32: return "u32";
        case TYPE_I64: return "i64";
        case TYPE_U64: return "u64";
        case TYPE_F32: return "f32";
        case TYPE_F64: return "f64";
        default: return "该类型";
    }
}


// ============================================================================
// `use` 的类型/符号导入 —— **唯一实现**（US1，2026-10-12，见 LenoDocsSrc/site/类型可见性与use逃生阀修复追踪.html）
// ----------------------------------------------------------------------------
// 两个调用方（必须同口径 ⇒ 共用同一份代码，而不是两份分派 ✗）：
//   ① 源码里的 `use m.Pt`      —— visitinc/visit_module.inc 的 case AST_USE
//   ② 类型位置写限定名 `m.Pt`   —— semantic_visit_func.c 的 resolve_alias_in_type
//      （US1：`m.Pt` 等价于**隐式 use m.Pt** ⇒ 报错文案 / 可用性判据 / 重复导入的宽容度
//        三条都不可能与 ① 漂移 ✓ —— 本仓纪律：单一事实来源 ✓）
// ★ 文案前缀用「类型导入失败：」而不是「use 语句错误：」（2026-10-12 随 US1 改）——
//   同一个实现现在也被**类型位置的限定名**（`m.Pt`）调用，那里源码里根本没有 `use` 语句
//   ⇒ 原文案会让人去找一条不存在的语句 ✗（实测 `m.Nope x` 报"use 语句错误"）
// 返回：1 = 导入成功（含"同一类型重复导入 ⇒ 静默跳过"，故**幂等** ✓）；0 = 已报错
//   ⚠ 幂等必须守住：类型归一化会对同一个类型跑不止一遍（函数签名在 visit_func 与符号
//     登记处各归一化一次 ✓）⇒ 第二遍必须无害通过 ✓
// ============================================================================
int semantic_import_use_symbol(Semantic* s, const char* module_name, const char* symbol_name,
                               int line, int column) {
            // use 语句：将模块中的 struct 类型导入到当前作用域
            // 注意：use 只支持 struct 类型，不支持 func、var 和 enum
            // - struct：编译时类型，需要用于变量声明（如 Point p）
            // - func/var：运行时实体，必须通过模块名访问（如 module.func()）
            // - enum：成员访问通过模块名（如 module.enum.member），不需要 use

            // 查找导入的模块
            ImportedModuleInfo* module_info = find_imported_module(s, module_name);
            if (!module_info) {
                // E2: 模块名拼错提示——在已导入模块的别名里找相似（use md.Point，别名是 m）
                const char* alias_names[64];
                int alias_count = 0;
                for (int i = 0; i < s->imported_module_count && alias_count < 64; i++) {
                    if (s->imported_modules[i].alias) {
                        alias_names[alias_count++] = s->imported_modules[i].alias;
                    }
                }
                const char* hint = get_similar_in_names(alias_names, alias_count, module_name);
                if (!hint[0]) hint = native_builtin_module_hint(module_name);
                if (hint[0]) {
                    error_add_at_fmt(ERR_SEMANTIC, line, column,
                                     "类型导入失败：模块 '%s' 未导入%s", module_name, hint);
                } else {
                    error_add_at_fmt(ERR_SEMANTIC, line, column,
                                     "类型导入失败：模块 '%s' 未导入", module_name);
                }
            return 0;
            }

            // ★ native 模块的类型（2026-09-27）—— 走**独立通道**，且必须在下面的"没有符号表"检查之前：
            //   native 模块的字段表在 native 类型规格注册表里，`sym_table` 恒为 NULL
            //   ⇒ 过去 `use dirs.DirEntry` 只会得到"模块 'dirs' 没有符号表"这句废话。
            //   位置放在"模块已导入"检查之后 ⇒ 与源码模块**同一规矩**：use 之前先 import ✓
            {
                const char* actual_module = native_resolve_module_alias(module_name);
                if (native_is_module(actual_module)) {
                    const NativeStructSpec* nss =
                        native_find_module_struct_spec(actual_module, symbol_name);
                    if (!nss) {
                        // 模块是 native，但没这个类型 ⇒ 把**可用类型**列出来（照 builtin 模块提示的风格）
                        const char* names[16];
                        int n = native_list_module_struct_specs(actual_module, names, 16);
                        if (n > 0) {
                            char list[192];
                            int off = 0;
                            list[0] = '\0';
                            for (int i = 0; i < n; i++) {
                                int w = snprintf(list + off, sizeof(list) - (size_t)off,
                                                 "%s%s", i == 0 ? "" : " / ", names[i]);
                                if (w <= 0) break;
                                off += (w < (int)sizeof(list) - off) ? w : (int)sizeof(list) - off - 1;
                                if (off >= (int)sizeof(list) - 1) break;
                            }
                            error_add_at_fmt(ERR_SEMANTIC, line, column,
                                     "类型导入失败：native 模块 '%s' 没有类型 '%s'（可用类型: %s）",
                                     module_name, symbol_name, list);
                        } else {
                            // ★ 2026-10-10 文案修正：原来只说"没有导出任何类型" ✗ ——
                            //   实测 `use maths.not_a_real_func` 报的就是这句 ✗，而 maths 明明
                            //   导出了一堆**函数** ✓ ⇒ 写的人以为是 maths 有问题，其实是用法不对 ✓：
                            //   `use` 只能导入**类型** ✓（本仓既有写法 `use SDL3.(Event, Renderer, …)` ✓）。
                            error_add_at_fmt(ERR_SEMANTIC, line, column,
                                     "类型导入失败：native 模块 '%s' 里没有类型 '%s'，而且它一个类型都没导出"
                                     "（use 只能导入**类型** ✓；模块里的函数/常量请直接写 '%s.名字(...)' 调用 ✓）",
                                     module_name, symbol_name, module_name);
                        }
            return 0;
                    }
                    // ⚠ 这里的 return 值分两种（**抽取函数时踩过坑**，见下）：
                    //   成功 ⇒ 1（原 case 级 `break` = 正常结束本 case ✓）
                    //   失败 ⇒ 0（原代码也是 break 出去，但那时错误已经报过 ⇒ 0 让 US1 侧去毒化 ✓）
                    //   抽取时的教训：原 case 里这一句 `break;` 位于 `if (!…)` **之外**（是成功出口 ✓），
                    //     我一开始当成"失败分支"改成了 `return 0` ⇒ 所有 native 限定名（`d.DirEntry`）
                    //     都被判成"导入失败"、**静默毒化成 any** ✗（局部变量/形参位置因为 any 合法
                    //     而看不出来，只有 struct 字段位置报"字段不能使用 any"才暴露 ✓）
                    int native_ok = semantic_import_native_type(s, nss);
                    if (!native_ok) {
                        error_add_at_fmt(ERR_SEMANTIC, line, column,
                                 "类型导入失败：'%s' 已在当前作用域中定义（与 native 类型同名）"
                                 "—— 请改用别的名字，或直接用该 native 类型",
                                 symbol_name);
                    }
                    return native_ok ? 1 : 0;
                }
            }

            if (!module_info->sym_table) {
                error_add_at_fmt(ERR_SEMANTIC, line, column,
                                 "类型导入失败：模块 '%s' 没有符号表", module_name);
            return 0;
            }

            // ★ 2026-11-10（P4 enum 载荷 跨模块）：**带载荷 enum** 走独立通道。
            //   必须排在 struct/enum 两个分支**之前**：符号表里叫什么、哪条分支先命中
            //   取决于填充器，不在这里定死就会出现"跨模块和同文件表现不同"这种最难查的错 ✗
            //   判据只在模块符号表上（ModuleEnumSymbol.member_param_counts），不看 AST ——
            //   消费端本来就没有那个 AST ✓
            {
                ModuleEnumSymbol* pe = module_symbol_table_find_enum(module_info->sym_table,
                                                                     symbol_name);
                if (pe && module_symbol_table_enum_is_payload(pe)) {
                    // ★ 2026-11-28（压测续）：非导出**带载荷 enum** 也不能跨模块 `use`。
                    //   原来这条通道排在 struct/enum 门禁**之前**且自身不查 is_exported ⇒
                    //   `use m.Secret` 直接绕过封装（实测编译 0 错）。与 int enum 同口径。
                    if (!pe->is_exported) {
                        error_add_at_fmt(ERR_SEMANTIC, line, column,
                                         "模块 '%s' 里有带载荷 enum '%s'，但它**没有 export** —— "
                                         "Leno 模块默认文件私有，跨模块不能导入；请在模块里写成 "
                                         "`export enum %s`",
                                         module_name, symbol_name, symbol_name);
                        return 0;
                    }
                    return semantic_import_payload_enum(s, symbol_name, pe, line, column);
                }
            }

            // 尝试查找 struct 定义
            ModuleStructSymbol* struct_sym = module_symbol_table_find_struct(module_info->sym_table, symbol_name);
            if (struct_sym) {
                // ★ 2026-11-28（压测续）：非导出 struct 不能跨模块 `use` / 当类型名引用。
                //   否则 `use m.Secret` 之后 `new Secret()` 就能绕过 m.Secret 的实例化校验
                //   （**非限定名**不走 new 的 module-qualified 那道门 ⇒ 漏网）。函数/变量早已
                //   在各自的 use 路径拦得住，唯独 struct 分支此前不查 —— 这里补同口径。
                //   判据用符号表自带的 is_exported（.lenosymc v47），与 new 的校验同一份数据 ✓
                if (!struct_sym->is_exported) {
                    const char* kw = struct_sym->is_cstruct ? "cstruct" : "struct";
                    error_add_at_fmt(ERR_SEMANTIC, line, column,
                                     "模块 '%s' 里有 %s '%s'，但它**没有 export** —— Leno 模块默认文件私有，"
                                     "跨模块不能导入；请在模块里写成 `export %s %s`",
                                     module_name, kw, symbol_name, kw, symbol_name);
                    return 0;
                }
                // 将 struct/cstruct 定义注册到当前作用域
                // cstruct 使用 SYM_CSTRUCT，struct 使用 SYM_STRUCT，以便 codegen 生成正确的指令
                SymKind kind;
                if (struct_sym->is_cstruct) {
                    kind = SYM_CSTRUCT;
                } else {
                    kind = SYM_STRUCT;
                }
                Symbol* sym = scope_define(s->current, symbol_name, kind);
                if (!sym) {
                    // scope_define 返回 NULL 可能是因为同名冲突
                    Symbol* existing = scope_resolve_local(s->current, symbol_name);
                    if (existing && existing->type && (existing->type->kind == TYPE_STRUCT || existing->type->kind == TYPE_CSTRUCT)) {
                        // 是否"同一个类型的重复导入"（隐式依赖导入 + 显式 use / 两个别名指向同一文件）
                        //   ★ 2026-11-29：必须连带比**来源模块**。原来只比裸名（struct_name）⇒
                        //   `use a.Box` 之后 `use b.Box` 被判成"重复导入"**静默放行**，第一个赢、
                        //   第二个模块的类型彻底不可达（实测：--check 通过，运行时才报且无行号；
                        //   两份形状/默认值一致时连运行时都不报 ✗）。
                        const char* prev_src = existing->imported_from_module;
                        int same_source = (prev_src == NULL) || (strcmp(prev_src, module_name) == 0);
                        if (existing->type->struct_name && strcmp(existing->type->struct_name, symbol_name) == 0
                            && same_source) {
                            // 同一类型、同一来源的重复导入，静默跳过
            return 1;
                        }
                        error_add_at_fmt(ERR_SEMANTIC, line, column,
                                 "类型导入失败：裸名 '%s' 已被模块 '%s' 的导入占用，这次又要从 '%s' 导入 —— "
                                 "裸名只代表一个类型（第二个会静默不可达）。请改用全限定写法 '%s.%s'，"
                                 "或给其中一个类型改名（export struct 名建议带模块语义前缀）",
                                 symbol_name, prev_src ? prev_src : "(隐式依赖)", module_name,
                                 module_name, symbol_name);
                    }
            return 0;
                }
                if (sym) {
                    // ★ 2026-11-29：记来源模块别名（见 leno_vm.h 的 imported_from_module 说明 ✓）
                    sym->imported_from_module = strdup(module_name);
                    // 字段与泛型参数：走**唯一实现**（与 import_type_deps 那份收成一份 ——
                    // 此前两份的字段重建深度不同：那份**不用 type_info**，实测把
                    // Array[Array[int]] 搬成 Array[Array]。见 semantic_type_utils.c 的
                    // semantic_attach_struct_fields 说明与
                    // assert/test_alias_type_deps_struct_fields.leno）
                    semantic_attach_struct_fields(sym, struct_sym);
                }
                // 全局 struct_def 注册 + 方法占位符注册：走**唯一实现**
                // （此前这里与 import_type_deps 那份各写一遍，那份**不填 param_types /
                //   type_params** ⇒ 泛型方法经 alias 那条路静默跳过类型检查。
                //   见 semantic_type_utils.c 的 semantic_register_struct_from_module 说明
                //   与 assert/test_generic_type_param_paths.leno）
                semantic_register_struct_from_module(s, struct_sym);
            return 1;
            }

            // 尝试查找 clib 类型（优先查符号表，再查函数返回类型）
            {
                int clib_found = 0;
                // 先尝试从模块符号表的 clibs 中查找
                ModuleClibSymbol* clib_sym_tbl = NULL;
                if (module_info->sym_table) {
                    clib_sym_tbl = module_symbol_table_find_clib(module_info->sym_table, symbol_name);
                }
                if (clib_sym_tbl) {
                    clib_found = 1;
                    SymKind kind = s->is_module ? SYM_MODULE : SYM_GLOBAL;
                    Symbol* sym = scope_define(s->current, symbol_name, kind);
                    if (sym) {
                        sym->kind = SYM_TYPE;
                        sym->type = type_new(TYPE_CLIB);
                        sym->type->struct_name = strdup(symbol_name);
                        // 填充 clib 函数签名
                        sym->clib_func_count = clib_sym_tbl->func_count;
                        sym->clib_func_names = (char**)malloc(sizeof(char*) * clib_sym_tbl->func_count);
                        sym->clib_func_return_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * clib_sym_tbl->func_count);
                        sym->clib_func_param_counts = (int*)malloc(sizeof(int) * clib_sym_tbl->func_count);
                        sym->clib_func_param_types = (TypeInfo***)malloc(sizeof(TypeInfo**) * clib_sym_tbl->func_count);
                        for (int fi = 0; fi < clib_sym_tbl->func_count; fi++) {
                            sym->clib_func_names[fi] = strdup(clib_sym_tbl->funcs[fi].name);
                            // 构造返回类型：Ptr[T] 需要 element_type
                            if (clib_sym_tbl->funcs[fi].return_type == TYPE_PTR_GENERIC
                                && clib_sym_tbl->funcs[fi].return_element_type != TYPE_PTR) {
                                sym->clib_func_return_types[fi] = type_ptr_generic(
                                    type_new(clib_sym_tbl->funcs[fi].return_element_type));
                            } else {
                                sym->clib_func_return_types[fi] = type_new(clib_sym_tbl->funcs[fi].return_type);
                            }
                            sym->clib_func_param_counts[fi] = clib_sym_tbl->funcs[fi].param_count;
                            sym->clib_func_param_types[fi] = (TypeInfo**)malloc(sizeof(TypeInfo*) * clib_sym_tbl->funcs[fi].param_count);
                            for (int pi = 0; pi < clib_sym_tbl->funcs[fi].param_count; pi++) {
                                // 构造参数类型：Ptr[T] 需要 element_type
                                if (clib_sym_tbl->funcs[fi].param_types[pi] == TYPE_PTR_GENERIC
                                    && clib_sym_tbl->funcs[fi].param_element_types
                                    && clib_sym_tbl->funcs[fi].param_element_types[pi] != TYPE_PTR) {
                                    sym->clib_func_param_types[fi][pi] = type_ptr_generic(
                                        type_new(clib_sym_tbl->funcs[fi].param_element_types[pi]));
                                } else {
                                    sym->clib_func_param_types[fi][pi] = type_new(clib_sym_tbl->funcs[fi].param_types[pi]);
                                }
                            }
                        }
                    }
                }
                // 回退：通过检查函数返回类型
                if (!clib_found) {
                    for (int fi = 0; fi < module_info->sym_table->func_count && !clib_found; fi++) {
                        ModuleFuncSymbol* func = &module_info->sym_table->funcs[fi];
                        if (func->return_type == TYPE_CLIB && func->return_struct_name &&
                            strcmp(func->return_struct_name, symbol_name) == 0) {
                            clib_found = 1;
                            SymKind kind = s->is_module ? SYM_MODULE : SYM_GLOBAL;
                            Symbol* sym = scope_define(s->current, symbol_name, kind);
                            if (sym) {
                                sym->kind = SYM_TYPE;
                                sym->type = type_new(TYPE_CLIB);
                                sym->type->struct_name = strdup(symbol_name);
                                // 从源模块符号表复制 clib 函数签名，实现编译期参数检查
                                ModuleClibSymbol* src_clib = module_symbol_table_find_clib(module_info->sym_table, symbol_name);
                                if (src_clib && src_clib->func_count > 0) {
                                    sym->clib_func_count = src_clib->func_count;
                                    sym->clib_func_names = (char**)malloc(sizeof(char*) * src_clib->func_count);
                                    sym->clib_func_return_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * src_clib->func_count);
                                    sym->clib_func_param_counts = (int*)malloc(sizeof(int) * src_clib->func_count);
                                    sym->clib_func_param_types = (TypeInfo***)malloc(sizeof(TypeInfo**) * src_clib->func_count);
                                    for (int ci = 0; ci < src_clib->func_count; ci++) {
                                        sym->clib_func_names[ci] = strdup(src_clib->funcs[ci].name);
                                        if (src_clib->funcs[ci].return_type == TYPE_PTR_GENERIC
                                            && src_clib->funcs[ci].return_element_type != TYPE_PTR) {
                                            sym->clib_func_return_types[ci] = type_ptr_generic(
                                                type_new(src_clib->funcs[ci].return_element_type));
                                        } else {
                                            sym->clib_func_return_types[ci] = type_new(src_clib->funcs[ci].return_type);
                                        }
                                        sym->clib_func_param_counts[ci] = src_clib->funcs[ci].param_count;
                                        sym->clib_func_param_types[ci] = (TypeInfo**)malloc(sizeof(TypeInfo*) * src_clib->funcs[ci].param_count);
                                        for (int pi = 0; pi < src_clib->funcs[ci].param_count; pi++) {
                                            if (src_clib->funcs[ci].param_types[pi] == TYPE_PTR_GENERIC
                                                && src_clib->funcs[ci].param_element_types
                                                && src_clib->funcs[ci].param_element_types[pi] != TYPE_PTR) {
                                                sym->clib_func_param_types[ci][pi] = type_ptr_generic(
                                                    type_new(src_clib->funcs[ci].param_element_types[pi]));
                                            } else {
                                                sym->clib_func_param_types[ci][pi] = type_new(src_clib->funcs[ci].param_types[pi]);
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                // ⚠ 这一句原来写成 `if (clib_found) break;` —— 它是 **case 级** break（成功路径），
                //   不是循环内的 break ⇒ 抽取函数时**必须**改成 `return 1` ✓
                //   （2026-10-12 抽取时正是漏了它，编译器报 "break statement not within loop or switch"）
                if (clib_found) return 1;
            }

            // 尝试查找 enum 定义
            if (module_info->sym_table) {
                ModuleEnumSymbol* enum_sym = module_symbol_table_find_enum(module_info->sym_table, symbol_name);
                if (enum_sym) {
                    // ★ 2026-11-28（压测续）：非导出 enum 同样不能跨模块 `use` / 当类型名引用。
                    //   否则 `use m.Secret` 之后就能用私有枚举，绕过模块封装（struct/alias 已拦，enum 此前漏）。
                    if (!enum_sym->is_exported) {
                        error_add_at_fmt(ERR_SEMANTIC, line, column,
                                         "模块 '%s' 里有 enum '%s'，但它**没有 export** —— Leno 模块默认文件私有，"
                                         "跨模块不能导入；请在模块里写成 `export enum %s`",
                                         module_name, symbol_name, symbol_name);
                        return 0;
                    }
                    Symbol* sym = scope_define(s->current, symbol_name, SYM_TYPE);
                    if (sym) {
                        sym->type = type_new(TYPE_ENUM);
                        sym->type->struct_name = strdup(symbol_name);
                        // 存储 enum 成员信息到 symbol，用于 AST_NUM 转换
                        sym->enum_value_count = enum_sym->member_count;
                        sym->enum_value_names = (char**)malloc(sizeof(char*) * enum_sym->member_count);
                        sym->enum_values = (int64_t*)malloc(sizeof(int64_t) * enum_sym->member_count);
                        for (int mi = 0; mi < enum_sym->member_count; mi++) {
                            sym->enum_value_names[mi] = strdup(enum_sym->member_names[mi]);
                            sym->enum_values[mi] = enum_sym->member_values[mi];
                        }
                    }
            return 1;
                }
            }

            // 尝试查找 face 定义
            ModuleFaceSymbol* face_sym = module_symbol_table_find_face(module_info->sym_table, symbol_name);
            if (face_sym) {
                // ★ 2026-11-28（压测续）：非导出 face 不能跨模块 `use` / 当类型名引用。
                //   否则私有 face 就能被外部模块拿去当参数类型/约束，绕过封装（struct/enum/alias 已拦）。
                if (!face_sym->is_exported) {
                    error_add_at_fmt(ERR_SEMANTIC, line, column,
                                     "模块 '%s' 里有 face '%s'，但它**没有 export** —— Leno 模块默认文件私有，"
                                     "跨模块不能导入；请在模块里写成 `export face %s`",
                                     module_name, symbol_name, symbol_name);
                    return 0;
                }
                // 将 face 定义注册到当前作用域
                // face 类型使用 SYM_TYPE，不占用运行时索引
                Symbol* sym = scope_define(s->current, symbol_name, SYM_TYPE);
                if (sym) {
                    sym->type = type_new(TYPE_FACE);
                    sym->type->struct_name = strdup(symbol_name);
                }
                // 同时注册 face 定义到全局表，用于类型检查
                if (!face_def_find(symbol_name)) {
                    ObjFaceDef* fdef = face_def_new(symbol_name, face_sym->method_count);
                    if (fdef) {
                        for (int i = 0; i < face_sym->method_count; i++) {
                            fdef->methods[i].name = strdup(face_sym->methods[i].name);
                            fdef->methods[i].return_type = type_new(face_sym->methods[i].return_type);
                            fdef->methods[i].param_count = 0;
                            fdef->methods[i].param_types = NULL;
                        }
                        face_def_register(fdef);
                    }
                }
            return 1;
            }

            // 尝试查找 alias 定义
            ModuleAliasSymbol* alias_sym = module_symbol_table_find_alias(module_info->sym_table, symbol_name);
            if (alias_sym) {
                // ★ 2026-11-28（压测续）：非导出 alias 同样不能跨模块 `use` / 当类型名引用。
                //   否则 `use m.SecretAlias` 之后就能用私有别名，绕过模块封装（struct 已拦，alias 此前漏）。
                if (!alias_sym->is_exported) {
                    error_add_at_fmt(ERR_SEMANTIC, line, column,
                                     "模块 '%s' 里有别名 '%s'，但它**没有 export** —— Leno 模块默认文件私有，"
                                     "跨模块不能导入；请在模块里写成 `export alias %s`",
                                     module_name, symbol_name, symbol_name);
                    return 0;
                }
                // 将 alias 注册为类型符号，让后续类型解析能识别
                // 注：import 时已将模块的 export alias 注册到解析器别名表，
                // 这里只需注册到语义作用域即可
                Symbol* sym = scope_define(s->current, symbol_name, SYM_TYPE);
                if (sym && alias_sym->type_info) {
                    sym->type = type_copy(alias_sym->type_info);
                    // ★ 2026-11-25：别名标记 + 形参名一起搬（否则 `new Stack[int]()` 会被当成
                    //   "非泛型 struct" 报错 —— 形参名此前压根没导出）
                    sym->is_type_alias = 1;
                    if (alias_sym->type_params && alias_sym->type_param_count > 0) {
                        sym->alias_type_param_count = alias_sym->type_param_count;
                        sym->alias_type_params = (char**)calloc(
                            (size_t)alias_sym->type_param_count, sizeof(char*));
                        for (int tpi = 0; tpi < alias_sym->type_param_count; tpi++) {
                            sym->alias_type_params[tpi] = alias_sym->type_params[tpi]
                                ? strdup(alias_sym->type_params[tpi]) : NULL;
                        }
                    }
                    // 递归导入 alias 底层类型依赖（如 EventHandler = func(Event):bool 中的 Event）
                    import_type_deps(s, module_info, alias_sym->type_info);
                }
            return 1;
            }

            // 尝试查找函数定义（use module.funcName 导入函数）
            ModuleFuncSymbol* func_sym = module_symbol_table_find_func(module_info->sym_table, symbol_name);
            if (func_sym) {
                Symbol* sym = scope_define(s->current, symbol_name, SYM_FUNC_ALIAS);
                if (sym) {
                    sym->alias_module_name = strdup(module_name);
                    sym->alias_func_name = strdup(symbol_name);
                    // 设置返回类型信息，用于类型推断
                    if (func_sym->return_type != TYPE_ANY && func_sym->return_type != TYPE_INFER) {
                        if (func_sym->return_type_info) {
                            sym->type = type_copy(func_sym->return_type_info);
                        } else {
                            sym->type = type_new(func_sym->return_type);
                            if (func_sym->return_struct_name) {
                                sym->type->struct_name = strdup(func_sym->return_struct_name);
                            }
                        }
                    } else {
                        sym->type = type_new(TYPE_ANY);
                    }
                }
            return 1;
            }

            // 尝试查找 const 常量定义
            if (module_info->sym_table) {
                ModuleVarSymbol* var_sym = module_symbol_table_find_var(module_info->sym_table, symbol_name);
                if (var_sym && var_sym->is_const) {
                    error_add_at_fmt(ERR_SEMANTIC, line, column,
                                     "use 语句不能导入常量 '%s'，请使用 %s.%s 访问", symbol_name, module_name, symbol_name);
            return 0;
                }
            }

            // 尝试查找 cfunc 定义（C 回调函数签名）
            if (module_info->sym_table) {
                ModuleCfuncSymbol* cfunc_sym = module_symbol_table_find_cfunc(module_info->sym_table, symbol_name);
                if (cfunc_sym) {
                    // 注册为 SYM_CFUNC 符号
                    Symbol* sym = scope_define(s->current, symbol_name, SYM_CFUNC);
                    if (sym) {
                        TypeInfo* cfunc_type = type_new(TYPE_CFUNC);
                        cfunc_type->struct_name = strdup(symbol_name);
                        sym->type = cfunc_type;

                        // 存储 cfunc 签名信息（从 TypeKind 重建 TypeInfo*）
                        sym->cfunc_param_count = cfunc_sym->param_count;
                        if (cfunc_sym->param_count > 0) {
                            sym->cfunc_param_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * cfunc_sym->param_count);
                            for (int pi = 0; pi < cfunc_sym->param_count; pi++) {
                                // Ptr[T] 需要 element_type
                                if (cfunc_sym->param_types[pi] == TYPE_PTR_GENERIC
                                    && cfunc_sym->param_element_types
                                    && cfunc_sym->param_element_types[pi] != TYPE_PTR) {
                                    sym->cfunc_param_types[pi] = type_ptr_generic(
                                        type_new(cfunc_sym->param_element_types[pi]));
                                } else {
                                    sym->cfunc_param_types[pi] = type_new(cfunc_sym->param_types[pi]);
                                }
                            }
                        } else {
                            sym->cfunc_param_types = NULL;
                        }

                        // 构造返回类型
                        if (cfunc_sym->return_type == TYPE_PTR_GENERIC
                            && cfunc_sym->return_element_type != TYPE_PTR) {
                            sym->cfunc_return_type = type_ptr_generic(
                                type_new(cfunc_sym->return_element_type));
                        } else {
                            sym->cfunc_return_type = type_new(cfunc_sym->return_type);
                        }
                    }
            return 1;
                }
            }

            // 没有找到 struct、clib、cfunc、face、alias 或函数
            // E1: 符号名拼错提示——在模块符号表所有名字桶里找最相似的候选
            const char* hint = module_symbol_table_hint(module_info->sym_table, symbol_name);
            if (hint[0]) {
                error_add_at_fmt(ERR_SEMANTIC, line, column,
                         "类型导入失败：模块 '%s' 中没有类型或函数 '%s'%s",
                         module_name, symbol_name, hint);
            } else {
                error_add_at_fmt(ERR_SEMANTIC, line, column,
                         "类型导入失败：模块 '%s' 中没有类型或函数 '%s'",
                         module_name, symbol_name);
            }
            return 0;   // 落到这里 = 模块里没有这个类型/符号（错误已由上面各分支报出 ✓）
}

// 常量整数求值：字面量 + **负数字面量**（`-1` 在 AST 里是 AST_UNARY(TOK_MINUS, AST_NUM)，
//   不是 AST_NUM ✓）。只服务"两端都是编译期常量才下判断"的检查（如 for 空区间）——
//   变量边界无法静态确定 ⇒ 返回 0（调用方不猜 ✓）
static int ast_const_int(Ast* e, long long* out) {
    if (!e || !out) return 0;
    if (e->kind == AST_NUM && !e->u.num.is_float && !e->u.num.is_bigint) {
        *out = (long long)e->u.num.value;
        return 1;
    }
    if (e->kind == AST_UNARY && !e->u.unary.is_postfix && e->u.unary.operand &&
        e->u.unary.operand->kind == AST_NUM && !e->u.unary.operand->u.num.is_float &&
        !e->u.unary.operand->u.num.is_bigint) {
        long long v = (long long)e->u.unary.operand->u.num.value;
        if (e->u.unary.op == TOK_MINUS) { *out = -v; return 1; }
        if (e->u.unary.op == TOK_PLUS)  { *out = v;  return 1; }
    }
    return 0;
}

// ============================================================================
// 模块级变量初始化顺序检查（2026-10-23）
// ----------------------------------------------------------------------------
// 背景：模块变量会被"前向引用预扫描"注册进符号表，于是
//         var B = A + 1        （A 在后面才声明）
//   能通过类型检查 —— 但顶层执行**严格按源码顺序**，B 初始化时 A 还是 null，
//   运行时报的是「加法运算: null 不能参与运算」，看着像"这个值恰好是 null"，
//   指不到真因（顺序）。
//
// 做法：顶层（ast == s->root）visit 完之后再走一遍，按源码顺序维护
//       "已声明变量"集合，拦截 init 表达式里引用了后面才声明的模块变量。
//   ⚠ 只看顶层：函数体里引用后面的变量是**合法**的（调用时机不定），不能误伤
//   ⚠ 只查 SYM_MODULE / SYM_GLOBAL：局部变量天然按顺序
//   ⚠ 递归只覆盖几种确定存在的 AST 节点，遇到别的就停 —— 少报比误报安全
// ============================================================================

static int mv_in_set(char** names, int n, const char* name) {
    for (int i = 0; i < n; i++) {
        if (names[i] && strcmp(names[i], name) == 0) return 1;
    }
    return 0;
}

// mv_check_expr 的"是否真的属于本模块的变量"判据靠这张**全量清单**：
//   `all_vars` = 本文件顶层**所有** var/const/解构声明的名字（含 export 包裹的）。
//   ⚠ 为什么需要它：模块级**函数**的符号 kind 也是 SYM_MODULE（与模块变量同一种），
//     AST_VAR 上分不出来 ⇒ 只看 kind 会把"函数当值用"全判成"变量在声明前使用" ✗
//     实测两处（都是合法写法）：
//        export var absFunc = localAbs     // 把函数重导出成变量
//        export int fromFunc = helper()    // 调用后面/前面定义的函数
//     ⇒ 只有"名字确实是本模块的模块变量、且还没走到它的声明"才报 ✓
static void mv_check_expr(Semantic* s, Ast* e, char** declared, int n,
                          char** all_vars, int all_n) {
    (void)s;
    if (!e) return;
    switch (e->kind) {
        case AST_VAR: {
            SymRef* r = &e->u.var.ref;
            if ((r->kind == SYM_MODULE || r->kind == SYM_GLOBAL) && r->name &&
                mv_in_set(all_vars, all_n, r->name) &&
                !mv_in_set(declared, n, r->name)) {
                error_add_at_fmt(ERR_SEMANTIC, e->line, e->column,
                    "变量 '%s' 在声明前使用（模块级变量按源码顺序初始化，此刻它还是 null）\n"
                    "  提示: 把它挪到这个变量之前声明；函数不受此限制（调用可以写在定义之前）",
                    r->name);
            }
            return;
        }
        case AST_BINOP:
            mv_check_expr(s, e->u.binop.l, declared, n, all_vars, all_n);
            mv_check_expr(s, e->u.binop.r, declared, n, all_vars, all_n);
            return;
        case AST_UNARY:
            mv_check_expr(s, e->u.unary.operand, declared, n, all_vars, all_n);
            return;
        case AST_CALL:
            mv_check_expr(s, e->u.call.callee, declared, n, all_vars, all_n);
            for (int i = 0; i < (int)e->u.call.args.count; i++) {
                mv_check_expr(s, e->u.call.args.items[i], declared, n, all_vars, all_n);
            }
            return;
        case AST_INDEX:      // A[0]
            mv_check_expr(s, e->u.index.obj, declared, n, all_vars, all_n);
            mv_check_expr(s, e->u.index.index, declared, n, all_vars, all_n);
            return;
        case AST_SLICE:      // A[1:2]
            mv_check_expr(s, e->u.slice.obj, declared, n, all_vars, all_n);
            mv_check_expr(s, e->u.slice.start, declared, n, all_vars, all_n);
            mv_check_expr(s, e->u.slice.end, declared, n, all_vars, all_n);
            return;
        default:
            return;     // 其它节点不深入（少报不误报）
    }
}

// `export` 会把声明**包一层** AST_EXPORT ⇒ 判定"这是什么声明"之前先剥包装层。
//   ★ 2026-10-24：原来直接看 stmt->kind，`export var/const` 整个被跳过 ⇒ 两个 bug：
//     ① 这些名字从没进"已声明"集合 ⇒ `export const LEVEL_INFO = 1` 之后的
//        `int _logLevel = LEVEL_INFO` 被误报「在声明前使用」✗（LenoHack/lib/hack_log.leno:32，
//        连带 3 个文件编不过）；
//     ② 它们的 init 也没被检查（真·前向引用漏报）。
//   export 只影响**可见性**，不影响**初始化顺序** ✓
static Ast* mv_unwrap_export(Ast* stmt) {
    if (stmt && stmt->kind == AST_EXPORT && stmt->u.export.decl) return stmt->u.export.decl;
    return stmt;
}

// ============================================================================
// 同一语句列表内的**重名定义**检查（2026-11-05）
// ----------------------------------------------------------------------------
// 此前已经查过：模块级变量（mv_check_top）、struct 重名/重复字段、extend 重名。
// 唯独**函数**没查：`func f(){}` + `func f(){}` 两个定义都"成功"，
// 函数表（func_table_add）与符号表都由后者**静默覆盖**前者 ⇒
//   ① 调用点永远只看到第二个（实测 `func dup` 返回 "second"，一个字都不报 ✗）；
//   ② 同名但签名不同也不会被当成重载（Leno 没有重载），调用第一个的签名反而报
//     「参数类型不匹配」—— 看着像调用点写错，实际是定义被顶掉。
// 这里按**同一语句列表**扫（块内同名函数 / 函数与 struct、clib、cfunc 同名）：
//   · 只比同一列表 ⇒ 合法的"局部函数遮蔽外层函数"不受影响 ✓
//   · 顶层由 semantic.c 的两个入口调用（顶层不走 AST_BLOCK 分支）；
//     嵌套块由 visit_block.inc 的 AST_BLOCK 分支调用 ✓
// ============================================================================
static Ast* dup_unwrap_export(Ast* stmt) {
    if (stmt && stmt->kind == AST_EXPORT && stmt->u.export.decl) return stmt->u.export.decl;
    return stmt;
}

// 取本列表里"会占用同名符号"的声明名（目前只认会与函数撞车的几种）
static const char* dup_decl_name(Ast* d) {
    if (!d) return NULL;
    switch (d->kind) {
        case AST_STRUCT_DEF: return d->u.struct_def.name;
        case AST_CLIB_DEF:   return d->u.clib_def.name;
        case AST_CFUNC_DECL: return d->u.cfunc_decl.name;
        default:             return NULL;
    }
}

static const char* dup_decl_kind_name(Ast* d) {
    if (!d) return "声明";
    switch (d->kind) {
        case AST_STRUCT_DEF: return "struct";
        case AST_CLIB_DEF:   return "clib";
        case AST_CFUNC_DECL: return "cfunc";
        default:             return "声明";
    }
}

void semantic_check_dup_funcs(Ast* block) {
    if (!block || block->kind != AST_BLOCK) return;
    AstList* list = &block->u.block;
    for (int i = 0; i < list->count; i++) {
        Ast* cur = dup_unwrap_export(list->items[i]);
        if (!cur || cur->kind != AST_FUNC_DEF || !cur->u.func.name) continue;

        for (int j = 0; j < i; j++) {
            Ast* prev = dup_unwrap_export(list->items[j]);
            if (!prev) continue;

            if (prev->kind == AST_FUNC_DEF && prev->u.func.name &&
                strcmp(prev->u.func.name, cur->u.func.name) == 0) {
                error_add_at_fmt(ERR_SEMANTIC, cur->line, cur->column,
                    "重复的函数定义 '%s'（第一次定义在第 %d 行）—— 此前第二个定义会**静默覆盖**"
                    "第一个，调用点永远只看到后者；Leno 没有同名重载，请改名或删掉其中一个",
                    cur->u.func.name, prev->line);
                break;
            }

            const char* dname = dup_decl_name(prev);
            if (dname && strcmp(dname, cur->u.func.name) == 0) {
                error_add_at_fmt(ERR_SEMANTIC, cur->line, cur->column,
                    "函数 '%s' 与第 %d 行的 %s 同名 —— 两者共用同一个名字，"
                    "实际只有一个能被解析到（另一个静默失效）；请给函数换个名字",
                    cur->u.func.name, prev->line, dup_decl_kind_name(prev));
                break;
            }
        }
    }
}

// ============================================================================
// 导出签名不得引用本模块**未导出**的类型（2026-11-28）
// ----------------------------------------------------------------------------
// 现象：`struct Hidden { int a }` + `export func make(): Hidden` 能编过，
//   消费端 `var h = m.make()` 后 `h.a` 直接读到私有字段（`type(h)` 还带出类型名）。
//   根因：所有模块的结构定义共享同一个根作用域，字段访问只按 struct 名查，
//   不区分"这个名字是不是本模块私有的" ⇒ 隐私只能靠**生产侧**不把私有类型写进导出签名。
// 口径（保守，宁漏勿误报）：
//   · 只收集**本文件顶层声明**的类型（struct/cstruct/enum/face）及其是否 export；
//   · 只有当一个类型名既在本文件声明、又**没有 export**，且出现在导出声明的签名/字段里才报；
//   · 引用了"从别的模块 import 来的类型"（本文件没声明）一律放行 —— 那属于对方模块的可见性；
//   · 未导出声明内部随便用私有类型 ✓（只有 export 才检查）；
//   · 返回值/参数/字段/载荷/method 签名都查；导出变量（export X g = …）也查；容器递归进去查。
// ============================================================================
typedef struct {
    char** names;
    int* exported;
    int count;
    int cap;
} ExportLocalTypeSet;

static void elts_add(ExportLocalTypeSet* t, const char* name, int exported) {
    if (!t || !name || !name[0]) return;
    for (int i = 0; i < t->count; i++) {
        if (strcmp(t->names[i], name) == 0) {
            if (exported) t->exported[i] = 1;   // 同名只要有一次 export 就算可见
            return;
        }
    }
    if (t->count >= t->cap) {
        int nc = t->cap ? t->cap * 2 : 16;
        char** nn = (char**)realloc(t->names, sizeof(char*) * (size_t)nc);
        if (!nn) return;
        t->names = nn;
        int* ne = (int*)realloc(t->exported, sizeof(int) * (size_t)nc);
        if (!ne) return;
        t->exported = ne;
        t->cap = nc;
    }
    t->names[t->count] = strdup(name);
    t->exported[t->count] = exported;
    t->count++;
}

static void elts_free(ExportLocalTypeSet* t) {
    if (!t) return;
    for (int i = 0; i < t->count; i++) free(t->names[i]);
    free(t->names);
    free(t->exported);
    t->names = NULL;
    t->exported = NULL;
    t->count = 0;
    t->cap = 0;
}

// 取"本文件声明的类型名"：只认会进入类型系统的四种
static int elts_decl_name(Ast* d, const char** name) {
    if (!d) return 0;
    switch (d->kind) {
        case AST_STRUCT_DEF:  *name = d->u.struct_def.name;  return 1;
        case AST_CSTRUCT_DEF: *name = d->u.cstruct_def.name; return 1;
        case AST_ENUM_DEF:    *name = d->u.enum_def.name;    return 1;
        case AST_FACE_DEF:    *name = d->u.face_def.name;    return 1;
        default: return 0;
    }
}

static const char* elt_type_kind_word(TypeKind k) {
    switch (k) {
        case TYPE_FACE:    return "face";
        case TYPE_ENUM:    return "enum";
        case TYPE_CSTRUCT: return "cstruct";
        default:           return "struct";
    }
}

// 递归检查一个 TypeInfo 里出现的类型名是否命中"本文件私有类型"
static void elt_walk_type(ExportLocalTypeSet* t, TypeInfo* ty, int line, int col,
                          const char* decl_kind, const char* decl_name, const char* where) {
    if (!t || !ty) return;
    if ((ty->kind == TYPE_STRUCT || ty->kind == TYPE_FACE ||
         ty->kind == TYPE_ENUM || ty->kind == TYPE_CSTRUCT) &&
        ty->struct_name && ty->struct_name[0]) {
        for (int i = 0; i < t->count; i++) {
            if (strcmp(t->names[i], ty->struct_name) == 0) {
                if (!t->exported[i]) {
                    error_add_at_fmt(ERR_SEMANTIC, line, col,
                        "导出%s '%s' 的%s引用了本模块未导出的类型 '%s' —— "
                        "别的模块拿到这个值就能直接读它的字段/调用它的方法，等于把私有类型泄漏出去；"
                        "请写 `export %s %s`，或改用公有类型",
                        decl_kind, decl_name, where, ty->struct_name,
                        elt_type_kind_word(ty->kind), ty->struct_name);
                }
                break;
            }
        }
    }
    if (ty->element_type) elt_walk_type(t, ty->element_type, line, col, decl_kind, decl_name, where);
    if (ty->key_type)     elt_walk_type(t, ty->key_type,     line, col, decl_kind, decl_name, where);
    if (ty->value_type)   elt_walk_type(t, ty->value_type,   line, col, decl_kind, decl_name, where);
    if (ty->return_type)  elt_walk_type(t, ty->return_type,  line, col, decl_kind, decl_name, where);
    for (int i = 0; i < ty->param_count; i++)
        elt_walk_type(t, ty->param_types[i], line, col, decl_kind, decl_name, where);
    for (int i = 0; i < ty->generic_count; i++)
        elt_walk_type(t, ty->generic_args[i], line, col, decl_kind, decl_name, where);
}

// 检查一个导出 func 的签名（参数 + 返回）
static void elt_check_func(ExportLocalTypeSet* t, Ast* f, const char* decl_kind, const char* decl_name) {
    if (!f || f->kind != AST_FUNC_DEF) return;
    char where[192];
    for (int k = 0; k < f->u.func.pcnt; k++) {
        const char* pn = (f->u.func.params && f->u.func.params[k]) ? f->u.func.params[k] : "?";
        snprintf(where, sizeof(where), "参数 '%s' 的类型", pn);
        elt_walk_type(t, (f->u.func.param_types ? f->u.func.param_types[k] : NULL),
                      f->line, f->column, decl_kind, decl_name, where);
    }
    elt_walk_type(t, f->u.func.return_type, f->line, f->column, decl_kind, decl_name, "返回类型");
}

// 供 semantic.c 的两个入口调用（顶层不走 AST_BLOCK 分支 ⇒ 挂在这里）
void semantic_check_export_private_types(Semantic* s, Ast* block) {
    (void)s;
    if (!block || block->kind != AST_BLOCK || block->u.block.count <= 0) return;

    // 第一遍：本文件顶层声明的类型名 + 是否 export
    ExportLocalTypeSet t;
    memset(&t, 0, sizeof(t));
    for (int i = 0; i < block->u.block.count; i++) {
        Ast* st = block->u.block.items[i];
        if (!st) continue;
        int is_exp = (st->kind == AST_EXPORT && st->u.export.decl) ? 1 : 0;
        Ast* d = is_exp ? st->u.export.decl : st;
        const char* nm = NULL;
        if (elts_decl_name(d, &nm)) elts_add(&t, nm, is_exp);
    }
    if (t.count == 0) { elts_free(&t); return; }   // 本文件没有类型声明 ⇒ 无从泄漏

    // 第二遍：只看导出声明，检查其签名/字段/载荷/方法
    char qual[192];
    char where[192];
    for (int i = 0; i < block->u.block.count; i++) {
        Ast* st = block->u.block.items[i];
        if (!st || st->kind != AST_EXPORT || !st->u.export.decl) continue;
        Ast* d = st->u.export.decl;
        switch (d->kind) {
            case AST_FUNC_DEF:
                elt_check_func(&t, d, "函数", d->u.func.name ? d->u.func.name : "?");
                break;
            case AST_VAR_DECL:
                // `export Hidden g = ...`：导出变量同样会把私有类型借给消费端（`m.g.a`）
                elt_walk_type(&t, d->u.var_decl.type, d->line, d->column,
                              "变量", d->u.var_decl.name ? d->u.var_decl.name : "?", "类型");
                break;
            case AST_STRUCT_DEF: {
                const char* sn = d->u.struct_def.name ? d->u.struct_def.name : "?";
                for (int k = 0; k < d->u.struct_def.field_count; k++) {
                    // `pri` 字段外部访问会被私有成员检查拦住 ⇒ 不构成"私有类型外泄"，跳过
                    if (d->u.struct_def.field_private && d->u.struct_def.field_private[k]) continue;
                    const char* fname = (d->u.struct_def.field_names && d->u.struct_def.field_names[k])
                                        ? d->u.struct_def.field_names[k] : "?";
                    int fline = (d->u.struct_def.field_lines && d->u.struct_def.field_lines[k] > 0)
                                ? d->u.struct_def.field_lines[k] : d->line;
                    snprintf(where, sizeof(where), "字段 '%s' 的类型", fname);
                    elt_walk_type(&t,
                        (d->u.struct_def.field_types ? d->u.struct_def.field_types[k] : NULL),
                        fline, d->column, "struct", sn, where);
                }
                // 公有方法也属于导出 API：其签名同样不能泄漏私有类型
                for (int k = 0; k < d->u.struct_def.method_count; k++) {
                    Ast* m = d->u.struct_def.methods[k];
                    if (!m || m->kind != AST_FUNC_DEF || m->u.func.is_private) continue;
                    snprintf(qual, sizeof(qual), "%s.%s", sn,
                             m->u.func.name ? m->u.func.name : "?");
                    elt_check_func(&t, m, "方法", qual);
                }
            } break;
            case AST_CSTRUCT_DEF: {
                const char* sn = d->u.cstruct_def.name ? d->u.cstruct_def.name : "?";
                for (int k = 0; k < d->u.cstruct_def.field_count; k++) {
                    const char* fname = (d->u.cstruct_def.field_names && d->u.cstruct_def.field_names[k])
                                        ? d->u.cstruct_def.field_names[k] : "?";
                    snprintf(where, sizeof(where), "字段 '%s' 的类型", fname);
                    elt_walk_type(&t,
                        (d->u.cstruct_def.field_types ? d->u.cstruct_def.field_types[k] : NULL),
                        d->line, d->column, "cstruct", sn, where);
                }
            } break;
            case AST_ENUM_DEF: {
                const char* en = d->u.enum_def.name ? d->u.enum_def.name : "?";
                for (int m = 0; m < d->u.enum_def.member_count; m++) {
                    int pc = d->u.enum_def.member_param_counts ? d->u.enum_def.member_param_counts[m] : 0;
                    const char* mname = (d->u.enum_def.member_names && d->u.enum_def.member_names[m])
                                        ? d->u.enum_def.member_names[m] : "?";
                    for (int k = 0; k < pc; k++) {
                        const char* pn = (d->u.enum_def.member_param_names &&
                                          d->u.enum_def.member_param_names[m] &&
                                          d->u.enum_def.member_param_names[m][k])
                                         ? d->u.enum_def.member_param_names[m][k] : "?";
                        snprintf(where, sizeof(where), "成员 '%s' 的参数 '%s' 的类型", mname, pn);
                        elt_walk_type(&t,
                            (d->u.enum_def.member_param_types && d->u.enum_def.member_param_types[m])
                                ? d->u.enum_def.member_param_types[m][k] : NULL,
                            d->line, d->column, "enum", en, where);
                    }
                }
            } break;
            case AST_FACE_DEF: {
                const char* fn = d->u.face_def.name ? d->u.face_def.name : "?";
                for (int m = 0; m < d->u.face_def.method_count; m++) {
                    const char* mname = (d->u.face_def.method_names && d->u.face_def.method_names[m])
                                        ? d->u.face_def.method_names[m] : "?";
                    int pc = d->u.face_def.method_param_counts ? d->u.face_def.method_param_counts[m] : 0;
                    for (int k = 0; k < pc; k++) {
                        snprintf(where, sizeof(where), "方法 '%s' 的参数 #%d 的类型", mname, k + 1);
                        elt_walk_type(&t,
                            (d->u.face_def.method_param_types && d->u.face_def.method_param_types[m])
                                ? d->u.face_def.method_param_types[m][k] : NULL,
                            d->line, d->column, "face", fn, where);
                    }
                    snprintf(where, sizeof(where), "方法 '%s' 的返回类型", mname);
                    elt_walk_type(&t,
                        d->u.face_def.method_return_types ? d->u.face_def.method_return_types[m] : NULL,
                        d->line, d->column, "face", fn, where);
                }
            } break;
            // 注：`export alias Pub = Hidden` **不在这里**报 —— 消费端 `new m.Pub()` 已有
            //   "目标是未导出 struct" 的拦截（见 test_cross_module_struct_export ⑭），
            //   生产侧的签名检查只管 func/struct/enum/face 的签名与公有字段。
            default:
                break;
        }
    }
    elts_free(&t);
}

// ============================================================================
// 跨模块同名类型（struct / enum / face）的**编译期**冲突检测（2026-11-28）
// ----------------------------------------------------------------------------
// 背景：struct/cstruct/face/enum 四张类型表在**运行期**全局只按名字索引，同名即"后注册覆盖
//   先注册"。两个模块各定义一份同名类型且形状不同时，运行期 `def_owner_conflict`
//   （src/object/object_struct.c）会响亮报错 —— 但那要等程序**跑起来**才触发，
//   `--check` / 编译阶段一声不吭（见 AGENTS.md 第 13 条的真实案例：过渡动画内核 `Anim`
//   撞了框架播放器 `Anim`）。
//
// 本函数把该判定前移到**编译期**，口径与运行期对齐、且更保守（只认"形状确实不同"才报）：
//   对当前编译单元**直接 import** 的每一对模块，逐一比对同名导出类型的"形状指纹"：
//     · 形状完全相同 ⇒ 放行（等价再导出 / 恰好同形的纯数据 struct，覆盖是空操作）；
//     · 形状不同     ⇒ 编译期报错（运行期同样会报，这里提前到写代码时）。
//   为什么用"形状指纹"而不是"来源追踪"：符号表**没有**记录每个类型由哪个模块定义
//   （`use` 再导出与本地定义在表里长得一样）⇒ 按名判重会把"再导出"误报。而两个模块
//   再导出**同一来源**时形状必然相同、不同来源时形状几乎必不同 —— 用形状比对既能放过
//   合法的再导出，又能抓住真实冲突，且**不会**比运行期更激进（形状相同的一律放行）。
//
// 局限（运行期仍是兜底）：只看当前单元**直接** import 的模块两两之间；不覆盖"当前文件
//   自己定义的类型 vs 导入类型"以及"经多层传递才共同加载"的情形 —— 那些情况若真冲突，
//   运行期 `def_owner_conflict` 仍会响亮报错。
// ============================================================================

static int xsym_str_eq(const char* a, const char* b) {
    if (!a || !b) return a == b;
    return strcmp(a, b) == 0;
}

// struct 形状指纹一致？（字段 / 方法签名 / impl / 关联常量 / 泛型参数全同）
static int xsym_struct_same_shape(const ModuleStructSymbol* a, const ModuleStructSymbol* b) {
    if (a->field_count != b->field_count) return 0;
    if (a->method_count != b->method_count) return 0;
    if (a->impl_count != b->impl_count) return 0;
    if (a->const_count != b->const_count) return 0;
    if (a->type_param_count != b->type_param_count) return 0;
    for (int i = 0; i < a->field_count; i++) {
        const ModuleStructField* fa = &a->fields[i];
        const ModuleStructField* fb = &b->fields[i];
        if (fa->type != fb->type || fa->element_type != fb->element_type) return 0;
        if (fa->nullable != fb->nullable) return 0;
        if (!xsym_str_eq(fa->name, fb->name)) return 0;
        if (!xsym_str_eq(fa->struct_name, fb->struct_name)) return 0;
        if (!xsym_str_eq(fa->element_struct_name, fb->element_struct_name)) return 0;
    }
    for (int i = 0; i < a->method_count; i++) {
        const ModuleStructMethod* ma = &a->methods[i];
        const ModuleStructMethod* mb = &b->methods[i];
        if (!xsym_str_eq(ma->name, mb->name)) return 0;
        if (ma->return_type != mb->return_type) return 0;
        if (!xsym_str_eq(ma->return_struct_name, mb->return_struct_name)) return 0;
        if (ma->param_count != mb->param_count) return 0;
    }
    for (int i = 0; i < a->impl_count; i++) {
        if (!xsym_str_eq(a->impl_names ? a->impl_names[i] : NULL,
                         b->impl_names ? b->impl_names[i] : NULL)) return 0;
    }
    for (int i = 0; i < a->const_count; i++) {
        if (!xsym_str_eq(a->const_names ? a->const_names[i] : NULL,
                         b->const_names ? b->const_names[i] : NULL)) return 0;
        if (!xsym_str_eq(a->const_value_strs ? a->const_value_strs[i] : NULL,
                         b->const_value_strs ? b->const_value_strs[i] : NULL)) return 0;
    }
    return 1;
}

// enum 形状指纹一致？（成员名 + 成员值 + 载荷参数个数）
static int xsym_enum_same_shape(const ModuleEnumSymbol* a, const ModuleEnumSymbol* b) {
    if (a->member_count != b->member_count) return 0;
    for (int i = 0; i < a->member_count; i++) {
        if (a->member_values[i] != b->member_values[i]) return 0;
        if (!xsym_str_eq(a->member_names[i], b->member_names[i])) return 0;
        int ca = a->member_param_counts ? a->member_param_counts[i] : 0;
        int cb = b->member_param_counts ? b->member_param_counts[i] : 0;
        if (ca != cb) return 0;
    }
    return 1;
}

// face 形状指纹一致？（方法名 + 返回类型 + 参数个数 + 泛型参数个数）
static int xsym_face_same_shape(const ModuleFaceSymbol* a, const ModuleFaceSymbol* b) {
    if (a->method_count != b->method_count) return 0;
    if (a->type_param_count != b->type_param_count) return 0;
    for (int i = 0; i < a->method_count; i++) {
        const ModuleFaceMethodSymbol* ma = &a->methods[i];
        const ModuleFaceMethodSymbol* mb = &b->methods[i];
        if (!xsym_str_eq(ma->name, mb->name)) return 0;
        if (ma->return_type != mb->return_type) return 0;
        if (ma->param_count != mb->param_count) return 0;
    }
    return 1;
}

static const char* xsym_mod_label(const ImportedModuleInfo* im) {
    if (im->file_path) return im->file_path;
    if (im->real_name) return im->real_name;
    return im->alias ? im->alias : "?";
}

// 供 semantic.c 的两个入口调用（在 import 全部登记之后）
void semantic_check_cross_module_type_collisions(Semantic* s) {
    if (!s || s->imported_module_count < 2) return;
    int n = s->imported_module_count;
    for (int i = 0; i < n; i++) {
        const ImportedModuleInfo* mi = &s->imported_modules[i];
        ModuleSymbolTable* ti = mi->sym_table;
        if (!ti || mi->load_failed) continue;
        for (int j = i + 1; j < n; j++) {
            const ImportedModuleInfo* mj = &s->imported_modules[j];
            ModuleSymbolTable* tj = mj->sym_table;
            if (!tj || mj->load_failed) continue;
            if (ti == tj) continue;   // 同一物理文件（两个别名）⇒ 必然同形，跳过

            const char* li = xsym_mod_label(mi);
            const char* lj = xsym_mod_label(mj);

            // struct（跳过 cstruct：C 布局形状另算，运行期仍兜底）
            for (int k = 0; k < ti->struct_count; k++) {
                ModuleStructSymbol* a = &ti->structs[k];
                if (a->is_cstruct || !a->is_exported) continue;
                ModuleStructSymbol* b = module_symbol_table_find_struct(tj, a->name);
                if (!b || b->is_cstruct || !b->is_exported) continue;
                if (!xsym_struct_same_shape(a, b)) {
                    error_add_at_fmt(ERR_SEMANTIC, 0, 0,
                        "跨模块同名struct '%s'：%s 与 %s 各定义了一份且成员不完全相同 —— "
                        "类型表全局只按名字索引、运行期只能保留一份，混用会静默读到错误字段、"
                        "或跑到另一份的方法体。请给其中一个改名（export struct 名建议带模块语义前缀）",
                        a->name, li, lj);
                }
            }
            // enum
            for (int k = 0; k < ti->enum_count; k++) {
                ModuleEnumSymbol* a = &ti->enums[k];
                if (!a->is_exported) continue;
                ModuleEnumSymbol* b = module_symbol_table_find_enum(tj, a->name);
                if (!b || !b->is_exported) continue;
                if (!xsym_enum_same_shape(a, b)) {
                    error_add_at_fmt(ERR_SEMANTIC, 0, 0,
                        "跨模块同名enum '%s'：%s 与 %s 各定义了一份且成员/值不完全相同 —— "
                        "运行期 enum 表只按名字索引，同名会互相覆盖。请给其中一个改名",
                        a->name, li, lj);
                }
            }
            // face
            for (int k = 0; k < ti->face_count; k++) {
                ModuleFaceSymbol* a = &ti->faces[k];
                if (!a->is_exported) continue;
                ModuleFaceSymbol* b = module_symbol_table_find_face(tj, a->name);
                if (!b || !b->is_exported) continue;
                if (!xsym_face_same_shape(a, b)) {
                    error_add_at_fmt(ERR_SEMANTIC, 0, 0,
                        "跨模块同名face '%s'：%s 与 %s 各定义了一份且方法签名不完全相同 —— "
                        "运行期 face 表只按名字索引，同名会互相覆盖。请给其中一个改名",
                        a->name, li, lj);
                }
            }
        }
    }
}

// 供 semantic.c 的两个入口调用（它们直接 visit_list 顶层块，不走 AST_BLOCK 分支）
void mv_check_top(Semantic* s, Ast* block) {
    int total = (int)block->u.block.count;
    // 全量清单（见 mv_check_expr 上面那段说明）：本文件顶层所有 var/const/解构声明的名字
    int all_cap = total * 2 + 8;
    char** all_vars = (char**)calloc((size_t)all_cap, sizeof(char*));
    if (!all_vars) return;
    int all_n = 0;
    for (int i = 0; i < total; i++) {
        Ast* decl = mv_unwrap_export(block->u.block.items[i]);
        if (decl->kind == AST_VAR_DECL) {
            if (all_n >= all_cap) {
                all_cap *= 2;
                all_vars = (char**)realloc(all_vars, sizeof(char*) * (size_t)all_cap);
                if (!all_vars) return;
            }
            // ★ 2026-10-24（round8 N12）：**顶层重复声明** ⇒ 报错。
            //   原来顶层脚本块不建作用域 ⇒ `var d = 1` + `var d = 2` 静默后者覆盖前者
            //   （而 main(){} 块内同样的写法会报「重复定义」✗ 两处口径不一致）。
            //   在这里判是顺手的：本次扫描本来就把顶层所有声明名收集了一遍 ✓
            if (decl->u.var_decl.name &&
                mv_in_set(all_vars, all_n, decl->u.var_decl.name)) {
                error_add_at_fmt(ERR_SEMANTIC, decl->line, decl->column,
                    "重复的模块级变量 '%s'（同一文件顶层只能声明一次；原来的行为是"
                    "**后者静默覆盖前者**）—— 想改值请写 `%s = 新值`（不带 var/const），"
                    "或给其中一个换名字",
                    decl->u.var_decl.name, decl->u.var_decl.name);
            }
            all_vars[all_n++] = decl->u.var_decl.name;
        } else if (decl->kind == AST_DESTRUCT_DECL) {
            for (int k = 0; k < decl->u.destruct_decl.slot_count; k++) {
                if (all_n >= all_cap) {
                    all_cap *= 2;
                    all_vars = (char**)realloc(all_vars, sizeof(char*) * (size_t)all_cap);
                    if (!all_vars) return;
                }
                all_vars[all_n++] = decl->u.destruct_decl.names[k];
            }
        }
    }

    int cap = 16, n = 0;
    char** declared = (char**)calloc(cap, sizeof(char*));
    if (!declared) { free(all_vars); return; }

    for (int i = 0; i < total; i++) {
        Ast* decl = mv_unwrap_export(block->u.block.items[i]);

        if (decl->kind == AST_VAR_DECL) {
            // 先查 init（此时它引用的模块变量必须已经在集合里）
            if (decl->u.var_decl.init) {
                mv_check_expr(s, decl->u.var_decl.init, declared, n, all_vars, all_n);
            }
            if (n >= cap) {
                cap *= 2;
                declared = (char**)realloc(declared, sizeof(char*) * cap);
                if (!declared) { free(all_vars); return; }
            }
            declared[n++] = decl->u.var_decl.name;
        } else if (decl->kind == AST_DESTRUCT_DECL) {
            if (decl->u.destruct_decl.init) {
                mv_check_expr(s, decl->u.destruct_decl.init, declared, n, all_vars, all_n);
            }
            for (int k = 0; k < decl->u.destruct_decl.slot_count; k++) {
                if (n >= cap) {
                    cap *= 2;
                    declared = (char**)realloc(declared, sizeof(char*) * cap);
                    if (!declared) { free(all_vars); return; }
                }
                declared[n++] = decl->u.destruct_decl.names[k];
            }
        }
        // 其余语句（函数定义 / import / 表达式语句）不登记
    }
    free(declared);
    free(all_vars);
}

// ----------------------------------------------------------------------------
// switch 重复 case 值检查（2026-11-05）
//   此前 `case 1 { … } case 1 { … }` 静默通过，第二个 case 永远不可能命中，
//   但编译器一声不吭（与"case 类型不可达"那条同族的静默坑）。
//   这里只比**编译期可确定的常量**（整数 / 浮点 / 字符串 / bool / null，含负数字面量）；
//   区间 case（AST_RANGE）与运行期表达式跳过 —— 不做猜测，宁漏勿误报。
//   用**警告**而非错误：与 WARN_SWITCH_CASE_TYPE 同口径，不打断既有代码。
// ----------------------------------------------------------------------------
typedef struct {
    int kind;       // 1=整数(含枚举/bigint) 2=浮点 3=字符串 4=bool 5=null
    long long iv;
    double fv;
    const char* sv; // 字符串正文 / bigint 字符串
    int line;
    int col;
} SwCaseKey;

static int sw_case_key(Ast* v, SwCaseKey* k) {
    if (!v || !k) return 0;
    memset(k, 0, sizeof(*k));
    k->line = v->line;
    k->col = v->column;
    if (v->kind == AST_UNARY) {
        long long iv = 0;
        if (ast_const_int(v, &iv)) { k->kind = 1; k->iv = iv; return 1; }
        return 0;
    }
    if (v->kind == AST_NUM) {
        if (v->u.num.is_bigint) {
            if (!v->u.num.bigint_str) return 0;
            k->kind = 1;
            k->sv = v->u.num.bigint_str;
            return 1;
        }
        if (v->u.num.is_float) { k->kind = 2; k->fv = v->u.num.value; return 1; }
        k->kind = 1;
        k->iv = (long long)v->u.num.value;
        return 1;
    }
    if (v->kind == AST_STRING) {
        if (!v->u.string.value) return 0;
        k->kind = 3;
        k->sv = v->u.string.value;
        return 1;
    }
    if (v->kind == AST_BOOL) { k->kind = 4; k->iv = v->u.boolean; return 1; }
    if (v->kind == AST_NULL) { k->kind = 5; return 1; }
    return 0;
}

static int sw_key_same(const SwCaseKey* a, const SwCaseKey* b) {
    if (a->kind != b->kind) return 0;
    switch (a->kind) {
        case 1:   // 整数 / bigint
            if (a->sv || b->sv) return a->sv && b->sv && strcmp(a->sv, b->sv) == 0;
            return a->iv == b->iv;
        case 2: return a->fv == b->fv;
        case 3: return a->sv && b->sv && strcmp(a->sv, b->sv) == 0;
        case 4: return a->iv == b->iv;
        case 5: return 1;   // null
        default: return 0;
    }
}

static void sw_check_dup_cases(Ast* sw) {
    if (!sw || sw->kind != AST_SWITCH) return;
    int cap = 64, n = 0;
    SwCaseKey* seen = (SwCaseKey*)calloc((size_t)cap, sizeof(SwCaseKey));
    if (!seen) return;
    // 区间 case 的去重：只比**两端都是整数字面量**的区间（变量端点无法静态确定 ⇒ 不猜 ✓）
    typedef struct { long long lo, hi; int inclusive; int line; } SwRangeKey;
    int rcap = 32, rn = 0;
    SwRangeKey* rseen = (SwRangeKey*)calloc((size_t)rcap, sizeof(SwRangeKey));
    for (int i = 0; i < sw->u.switch_.case_count; i++) {
        for (int j = 0; j < sw->u.switch_.cases[i].values.count; j++) {
            Ast* v = sw->u.switch_.cases[i].values.items[j];
            if (!v) continue;
            if (v->kind == AST_RANGE && rseen) {
                // ★ 2026-11-07：重复的**区间** case（`case 1:3` 写两遍）此前零诊断 ✗
                long long lo = 0, hi = 0;
                if (ast_const_int(v->u.range.start, &lo) &&
                    ast_const_int(v->u.range.end, &hi)) {
                    int hit = -1;
                    for (int p = 0; p < rn; p++) {
                        if (rseen[p].lo == lo && rseen[p].hi == hi &&
                            rseen[p].inclusive == v->u.range.inclusive) { hit = p; break; }
                    }
                    if (hit >= 0) {
                        warning_add_at_fmt(WARN_DUPLICATE_CASE, v->line, v->column,
                            "重复的区间 case（与第 %d 行的 case 相同）—— switch 命中前面的分支后即跳出，"
                            "这个分支**永远不会执行**；删掉重复项", rseen[hit].line);
                    } else {
                        // ★ 2026-11-07：区间**部分重叠**此前也零诊断 ✗
                        //   `case 1:4 { } case 3:6 { }` ⇒ 3、4 会被前一个分支先命中，
                        //   后一个分支在这段区间内不可达。switch 区间是闭区间（`tmp >= lo && tmp <= hi`）。
                        for (int p = 0; p < rn; p++) {
                            if (lo <= rseen[p].hi && rseen[p].lo <= hi) {
                                warning_add_at_fmt(WARN_OVERLAP_CASE, v->line, v->column,
                                    "case 区间 %lld:%lld 与第 %d 行的区间重叠 —— switch 按顺序匹配，"
                                    "重叠部分会被前面的分支先命中，后一个分支在这段区间内**永远不会执行**；"
                                    "请把两个区间改成互不重叠，或合并成一个",
                                    lo, hi, rseen[p].line);
                                break;
                            }
                        }
                    }
                    if (rn >= rcap) {
                        rcap *= 2;
                        SwRangeKey* grown = (SwRangeKey*)realloc(rseen, sizeof(SwRangeKey) * (size_t)rcap);
                        if (grown) rseen = grown;
                    }
                    if (rn < rcap) {
                        rseen[rn].lo = lo; rseen[rn].hi = hi;
                        rseen[rn].inclusive = v->u.range.inclusive;
                        rseen[rn].line = v->line;
                        rn++;
                    }
                }
                continue;
            }
            SwCaseKey k;
            if (!sw_case_key(v, &k)) continue;
            int hit = -1;
            for (int p = 0; p < n; p++) {
                if (sw_key_same(&seen[p], &k)) { hit = p; break; }
            }
            if (hit >= 0) {
                if (seen[hit].line == k.line) {
                    warning_add_at_fmt(WARN_DUPLICATE_CASE, k.line, k.col,
                        "同一个 case 的取值列表里重复了相同的值 —— 一个 case 只匹配一次，"
                        "重复项没有意义；删掉重复项");
                } else {
                    warning_add_at_fmt(WARN_DUPLICATE_CASE, k.line, k.col,
                        "重复的 case 值（与第 %d 行的 case 相同）—— switch 命中前面的分支后即跳出，"
                        "这个 case **永远不会执行**；删掉重复项，或合并成 `case a, b { … }`",
                        seen[hit].line);
                }
            }
            if (n >= cap) {
                cap *= 2;
                SwCaseKey* grown = (SwCaseKey*)realloc(seen, sizeof(SwCaseKey) * (size_t)cap);
                if (!grown) { free(seen); return; }
                seen = grown;
            }
            seen[n++] = k;
        }
    }
    free(seen);
    free(rseen);

    // ★ 2026-11-06：`case is Type` 的重复分支同样不可达（此前只查了值 case ✗）
    //   `case is P { … } case is P { … }` 实测静默取第一个、第二个永远不执行。
    //   与值 case 同口径：用警告（不打断既有代码），只比**编译期类型名**。
    typedef struct { char name[128]; int line; } SwSeenType;
    int tcap = 32, tn = 0;
    SwSeenType* tseen = (SwSeenType*)calloc((size_t)tcap, sizeof(SwSeenType));
    if (!tseen) return;
    for (int i = 0; i < sw->u.switch_.case_count; i++) {
        struct SwitchCase* c = &sw->u.switch_.cases[i];
        if (!c->is_type_match) continue;
        for (int t = 0; t < c->match_type_count; t++) {
            TypeInfo* ti = (c->match_types && t < c->match_type_count)
                               ? c->match_types[t]
                               : (t == 0 ? c->match_type : NULL);
            if (!ti || ti->kind == TYPE_ANY || ti->kind == TYPE_INFER) continue;
            char nm[128];
            // 诊断里用**源码里的写法**（struct 用 struct_name，如 `P`）；
            //   type_to_string 对 struct 会加 "struct " 前缀，出现在 `case is …` 里反而不像源码。
            if (ti->kind == TYPE_STRUCT && ti->struct_name) {
                snprintf(nm, sizeof(nm), "%s", ti->struct_name);
            } else {
                snprintf(nm, sizeof(nm), "%s", type_to_string(ti));
            }
            int hit = -1;
            for (int p = 0; p < tn; p++) {
                if (strcmp(tseen[p].name, nm) == 0) { hit = p; break; }
            }
            if (hit >= 0) {
                int line = c->line > 0 ? c->line : sw->line;
                int col = c->column > 0 ? c->column : sw->column;
                if (tseen[hit].line == line) {
                    warning_add_at_fmt(WARN_DUPLICATE_CASE, line, col,
                        "同一个 case 的类型列表里重复了 '%s' —— 同一分支只匹配一次，"
                        "重复项没有意义；删掉重复项",
                        nm);
                } else {
                    warning_add_at_fmt(WARN_DUPLICATE_CASE, line, col,
                        "重复的 case 类型 '%s'（与第 %d 行的 case 相同）—— switch 命中前面的分支后即跳出，"
                        "这个分支**永远不会执行**；删掉重复项，或合并成 `case is %s, …`",
                        nm, tseen[hit].line, nm);
                }
            }
            if (tn >= tcap) {
                tcap *= 2;
                SwSeenType* grown = (SwSeenType*)realloc(tseen, sizeof(SwSeenType) * (size_t)tcap);
                if (!grown) { free(tseen); return; }
                tseen = grown;
            }
            snprintf(tseen[tn].name, sizeof(tseen[tn].name), "%s", nm);
            tseen[tn].line = c->line > 0 ? c->line : sw->line;
            tn++;
        }
    }
    free(tseen);
}

// ----------------------------------------------------------------------------
// 递归深度守护（2026-10-30）
//   超长表达式（`a + b + …` 几千项）会让 AST 深度线性增长；visit 是纯递归，
//   实测 ~4800 项时默认 8MB 栈被耗尽 ⇒ SIGSEGV（不是错误诊断）。
//   超过上限：报一条明确诊断并停止下探；调用方仍会正常收尾/退出，不会崩溃。
//   2000 层远高于真实代码（现有全部用例远低于它），同时低于实测崩溃阈值。
// ----------------------------------------------------------------------------
// ★ 2026-11-22（压测）：2000 太深了 —— 实测**还没走到这个上限**递归栈就已经爆了
//   （1500 层嵌套 `if` / 2 万项二元链都是 `0xC00000FD`）⇒ 守卫形同虚设 ✗。
//   收到 400：正常代码远小于它（本仓最深也在 30 层内），而栈余量足够。
//   另外解析器侧也加了硬上限（长二元链 400 项、语法嵌套 256 层），这里是**兜底**。
#define SEM_MAX_AST_DEPTH 400

// cstruct 字段的**位域宽度**（0 = 非位域）—— 2026-12-03 压测。
//   位域宽度只存在 AST 的 cstruct 定义里（Symbol.struct_field_types 只剩 u32/i32 宽类型，
//   宽度已丢）⇒ 字面量写越界检查必须回 AST 找。找到定义返回 1，*out_width 为宽度。
int sem_cstruct_field_bit_width(Semantic* s, const char* cstruct_name,
                                const char* field_name, int* out_width) {
    if (!s || !s->root || !cstruct_name || !field_name) return 0;
    for (int si = 0; si < s->root->u.block.count; si++) {
        Ast* stmt = s->root->u.block.items[si];
        Ast* cdef_ast = NULL;
        if (!stmt) continue;
        if (stmt->kind == AST_CSTRUCT_DEF) {
            cdef_ast = stmt;
        } else if (stmt->kind == AST_EXPORT && stmt->u.export.decl &&
                   stmt->u.export.decl->kind == AST_CSTRUCT_DEF) {
            cdef_ast = stmt->u.export.decl;
        }
        if (!cdef_ast || !cdef_ast->u.cstruct_def.name) continue;
        if (strcmp(cdef_ast->u.cstruct_def.name, cstruct_name) != 0) continue;
        for (int fi = 0; fi < cdef_ast->u.cstruct_def.field_count; fi++) {
            const char* fn = cdef_ast->u.cstruct_def.field_names
                                 ? cdef_ast->u.cstruct_def.field_names[fi] : NULL;
            if (!fn || strcmp(fn, field_name) != 0) continue;
            int w = cdef_ast->u.cstruct_def.field_bit_widths
                        ? cdef_ast->u.cstruct_def.field_bit_widths[fi] : 0;
            *out_width = w;
            return 1;
        }
        return 0;
    }
    return 0;
}

// 表达式里是否含函数调用 —— 给"把纯读操作折叠成常量"的地方做**安全前提**判断
//   （唯一用户：cstruct 数组字段的 `.len()`，长度编译期已知 ⇒ 折成 int 字面量；
//     若接收者表达式里有调用 `f().data.len()`，折叠会把 f() 的副作用一起丢掉）。
//   判据保守：认不出的 kind 一律当"可能有调用"（返回 1 ⇒ 不折叠）。
static int sem_ast_has_call(Ast* a) {
    if (!a) return 0;
    switch (a->kind) {
        case AST_CALL:
        case AST_MODULE_CALL:
            return 1;
        case AST_INDEX:
            return sem_ast_has_call(a->u.index.obj) || sem_ast_has_call(a->u.index.index);
        case AST_FIELD_ACCESS:
            return sem_ast_has_call(a->u.field_access.obj);
        case AST_BINOP:
            return sem_ast_has_call(a->u.binop.l) || sem_ast_has_call(a->u.binop.r);
        case AST_UNARY:
            return sem_ast_has_call(a->u.unary.operand);
        case AST_VAR:
        case AST_NUM:
        case AST_STRING:
        case AST_BOOL:
        case AST_NULL:
            return 0;
        default:
            return 1;
    }
}

// cstruct 数组字段查询（定义见 semantic_internal.h）—— **唯一实现**：
//   `.len()` 折叠与"数组字段下标推断"都调它，避免两处各写一份 AST 查找。
//   ★ 2026-12-03（压测）：多给 out_raw / out_dim —— 元素写越界检查需要**原始窄 kind**
//     （u8/i8/…）；out_elem 是给类型推断用的、已被映射成 Leno 的 int ✗。
int sem_cstruct_array_field(Semantic* s, Ast* expr, TypeKind* out_elem,
                            TypeKind* out_raw, int* out_dim) {
    if (!s || !expr || !s->root) return 0;

    const char* fname = NULL;
    Ast* base = NULL;
    TypeInfo* bt = NULL;      // ★ 2026-12-03：`buf.data` 形态（模块访问）直接查符号
    if (expr->kind == AST_INDEX && expr->u.index.index &&
        expr->u.index.index->kind == AST_STRING) {
        fname = expr->u.index.index->u.string.value;
        base = expr->u.index.obj;
    } else if (expr->kind == AST_FIELD_ACCESS) {
        fname = expr->u.field_access.field_name;
        base = expr->u.field_access.obj;
    } else if (expr->kind == AST_MODULE_ACCESS) {
        // parser 把 `裸变量.字段` 编成 MODULE_ACCESS（见 visit_var.inc 的说明）；
        //   这里不再另外造 AST_VAR，直接按名字查接收者类型（只认 CSTRUCT，别的一律放弃）。
        fname = expr->u.module_access.member_name;
        const char* recv = expr->u.module_access.module_name;
        Symbol* rsym = recv ? scope_resolve(s->current, recv) : NULL;
        if (rsym && rsym->type) bt = type_copy(rsym->type);
        if (!bt) return 0;
    }
    if (!fname) return 0;
    if (!bt) {
        if (!base) return 0;
        bt = infer_expr_type(s, base);
    }
    if (!bt || bt->kind != TYPE_CSTRUCT || !bt->struct_name) {
        if (bt) type_free(bt);
        return 0;
    }

    int dim = 0;
    for (int si = 0; si < s->root->u.block.count && dim == 0; si++) {
        Ast* stmt = s->root->u.block.items[si];
        Ast* cdef_ast = NULL;
        if (stmt->kind == AST_CSTRUCT_DEF) {
            cdef_ast = stmt;
        } else if (stmt->kind == AST_EXPORT && stmt->u.export.decl &&
                   stmt->u.export.decl->kind == AST_CSTRUCT_DEF) {
            cdef_ast = stmt->u.export.decl;
        }
        if (!cdef_ast || !cdef_ast->u.cstruct_def.name) continue;
        if (strcmp(cdef_ast->u.cstruct_def.name, bt->struct_name) != 0) continue;

        for (int fi = 0; fi < cdef_ast->u.cstruct_def.field_count; fi++) {
            const char* fn = cdef_ast->u.cstruct_def.field_names
                                 ? cdef_ast->u.cstruct_def.field_names[fi] : NULL;
            if (!fn || strcmp(fn, fname) != 0) continue;
            dim = cdef_ast->u.cstruct_def.field_array_dims
                      ? cdef_ast->u.cstruct_def.field_array_dims[fi] : 0;
            if (dim > 0) {
                TypeInfo* ft = cdef_ast->u.cstruct_def.field_types
                                   ? cdef_ast->u.cstruct_def.field_types[fi] : NULL;
                TypeKind k = ft ? ft->kind : TYPE_UNKNOWN;
                if (out_elem) {
                    TypeKind lk = c_layout_type_to_leno(k);
                    *out_elem = (lk != k) ? lk : k;   // C 标量 → Leno 类型；cstruct 保持原样
                }
                if (out_raw) *out_raw = k;            // 原始窄 kind（u8/i8/…）
                if (out_dim) *out_dim = dim;
            }
            break;
        }
    }
    // ★ 2026-12-04（压测）：跨模块 cstruct —— 定义 AST 不在本文件里 ⇒ 走导入模块符号表。
    //   此前只扫 s->root 的本地 AST ⇒ `buf.data[0]`（data 是 `u8 data[32]`）被当标量 int，
    //   报「类型 'int' 不支持下标赋值」✗。符号表里现在带 `array_dim`（`.lenosymc` v59）。
    if (dim == 0) {
        for (int mi = 0; mi < s->imported_module_count && dim == 0; mi++) {
            ImportedModuleInfo* mod = &s->imported_modules[mi];
            if (!mod->sym_table) continue;
            ModuleStructSymbol* ssym =
                module_symbol_table_find_struct(mod->sym_table, bt->struct_name);
            if (!ssym || !ssym->is_cstruct) continue;
            for (int fi = 0; fi < ssym->field_count; fi++) {
                if (!ssym->fields[fi].name || strcmp(ssym->fields[fi].name, fname) != 0) continue;
                if (ssym->fields[fi].array_dim > 0) {
                    dim = ssym->fields[fi].array_dim;
                    TypeKind k = ssym->fields[fi].type;
                    if (out_elem) {
                        TypeKind lk = c_layout_type_to_leno(k);
                        *out_elem = (lk != k) ? lk : k;
                    }
                    if (out_raw) *out_raw = k;
                    if (out_dim) *out_dim = dim;
                }
                break;
            }
        }
    }
    type_free(bt);
    return dim;
}

static void visit_node(Semantic* s, Ast* ast);

// ★ 2026-11-22（压测）：实参位置的可空检查（定义见 warn_nullable_flow 之后）
static void check_nullable_call_args(Semantic* s, Ast* call);

void visit(Semantic* s, Ast* ast) {
    if (!ast) return;
    if (s->ast_depth >= SEM_MAX_AST_DEPTH) {
        // 只在刚越过上限时报一次（外层每层都会走到这里，不抑制会刷屏）
        if (s->ast_depth == SEM_MAX_AST_DEPTH) {
            error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                             "表达式/语句嵌套过深（超过 %d 层）：请把超长表达式拆成多个中间变量",
                             SEM_MAX_AST_DEPTH);
        }
        return;
    }
    s->ast_depth++;
    visit_node(s, ast);
    s->ast_depth--;
    // ★ 2026-11-22（压测）：实参位置的可空检查 —— **必须后置**（先让它自己的实参被访问完）。
    //   前置试过：`infer_expr_type` 在"实参还没 visit"时会把一堆 any 推断出来，
    //   实测给 test_cross_module 等 11 个用例刷出「不能在 any 类型上进行索引访问」的误报 ✗
    //   （与之前 cstruct 字面量检查踩的是同一个坑：推断有副作用，只能在节点就绪后用）。
    if (ast->kind == AST_CALL) check_nullable_call_args(s, ast);
}

// ============================================================================
// 「这个 struct 操作数可能为 null 吗」—— 抑制 WARN_STRUCT_EQ_NULL 的误报（2026-11-08）
// ----------------------------------------------------------------------------
// 原来只要「struct 且非 nullable + 对面是 null 字面量」就警告，但下列来源**真的能为 null**：
//   · `x as P`            —— 转型不匹配 ⇒ null
//   · `a?.field`          —— 目标为空 ⇒ null
//   · 函数调用            —— `func f(): P { return null }` 合法
//   · 形参 / 无初值的变量 —— 调用方传 null 也合法
// 判据取「宁漏勿误报」（与 Symbol.is_null_value 同一取舍）：拿不准就当"可能为 null"，
// 少报一条警告，也绝不吓唬本来能跑的程序。
static int sem_expr_maybe_null(Semantic* s, Ast* e, int depth) {
    if (!s || !e) return 1;
    if (depth > 4) return 1;
    switch (e->kind) {
        case AST_AS_CAST:
        case AST_SAFE_ACCESS:
        case AST_CALL:
        // ★ 2026-11-08：**字段访问**也要算"可能为 null" —— 结构体字段的默认值就是 null
        //   （标量字段亦然，见 WARN_FIELD_NO_INIT 的文案）⇒ `if node.next == null`、
        //   `while current.next != null` 这类链表写法完全合法。实测 examples/struct 下的
        //   链表用例被这条警告误报 ✗
        case AST_FIELD_ACCESS:
        // 容器取出来的值同样可能是 null（`d["k"]` / `arr[i]`）
        case AST_INDEX:
            return 1;
        case AST_VAR: {
            if (!e->u.var.name) return 1;
            Symbol* sym = scope_resolve(s->current, e->u.var.name);
            if (!sym) return 1;
            if (sym->is_null_value) return 1;
            if (!sym->decl_init) return 1;   // 形参 / 无初值 ⇒ 上游可以传 null
            return sem_expr_maybe_null(s, sym->decl_init, depth + 1);
        }
        // ★ 2026-11-17（F2）：初值**就是 `null` 字面量**的变量，比较 null 当然有意义
        //   （`P g = null` 之后 `g == null` 运行期是 true）。此前 AST_NULL 落 default ⇒
        //   被判成"不为 null" ⇒ WARN_STRUCT_EQ_NULL 在**本来正确**的代码上报警告（实测误报）。
        case AST_NULL:
            return 1;
        default:
            return 0;   // new X() / struct 字面量 / 字段访问：按"不为 null"处理（保持原判据）
    }
}

// ============================================================================
// F2·L1（2026-11-18）：**非可空类型 ← `null` 字面量** ⇒ 警告
// ----------------------------------------------------------------------------
// 现场：`Window dlWin = null` 之后 `dlWin != null` 走 false（值就是 null），
//   "有没有"只能靠人手维护一个 `bool dlOpen` 伴生字段 —— 忘同步就静默错
//   （Aria 桌面歌词 / 托盘两个真 bug 都是它）。
// 判据（宁漏勿误报，命中才报）：
//   ① 值的形态必须是 **`null` 字面量**（AST_NULL）：变量 / 调用结果 / `x as T` 一律不判；
//   ② 目标类型必须**显式可判定**且**不天然可空**：
//        · `T?`（TypeInfo.nullable）/ `any` / 未标注 ⇒ 放行
//        · **句柄类**（Ptr / Ptr[T] / cstruct 指针 / cLib / Channel / Thread / Future /
//          File / Socket / func）⇒ 放行 —— 它们的存在意义就是"可能还没准备"，
//          实测这类存量 82 处（`kernel32 _krnl = null` / `sdl3 g_lib = null` …），判红是错的 ✗
//        · 值类型（int/float/bool/bigint）/ string / Array / Dict / struct / face / enum ⇒ 报
//   ③ 本版只报**警告**（L1）；升错误是 L3 的事，期间用户照文案改成 `T?` 即可 ✓
// ============================================================================
int type_null_literal_ok(TypeInfo* t) {
    if (!t) return 1;                       // 没标注 ⇒ 不判
    if (t->kind < 0 || t->kind >= TYPE_KIND_COUNT) return 1;   // 认不出的类型 ⇒ 放行（宁漏勿误报）
    if (t->nullable) return 1;              // T?
    switch (t->kind) {
        case TYPE_ANY:
        case TYPE_UNKNOWN:
        case TYPE_INFER:
        // ★ 泛型形参（`struct Container[T] { T data = null }`）：T 可能是 int，判不了 ⇒ 放行
        //   （实测这类写法在 examples 里有 16 处，且都配着 `bool hasData` 伴生字段 ——
        //    属于"泛型容器 + 哨兵"，L2 的收窄也管不到，宁漏勿误报 ✓）
        case TYPE_GENERIC_PARAM:
            return 1;
        // 句柄类：天然可空（见上面 ②）
        case TYPE_PTR:
        case TYPE_PTR_GENERIC:
        case TYPE_CSTRUCT:
        case TYPE_STR8:
        case TYPE_STR16:
        case TYPE_CLIB:
        case TYPE_FUNCTION:
        case TYPE_CHANNEL:
        case TYPE_THREAD:
        case TYPE_FUTURE:
        case TYPE_SOCKET:
        case TYPE_FILE:
            return 1;
        default:
            return 0;
    }
}

// 报错文案里的类型名：有 struct_name 就用它（`Window` / `Tray`），否则用 kind 名
static const char* type_show_name(TypeInfo* t, char* buf, size_t n) {
    if (!t) return "?";
    // ⚠ kind 可能越界（合成类型/已释放的类型）⇒ 先兜住；`type_kind_to_string` 越界会返回 NULL，
    //   而 `%s` 收 NULL 在 mingw 下不一定安全（实测这类地方会崩 0xC0000005 ✗）
    if (t->kind < 0 || t->kind >= TYPE_KIND_COUNT) {
        snprintf(buf, n, "%s", "type");
        return buf;
    }
    // ⚠ 不再直接返回 `t->struct_name`：它在某些时机可能已随 AST 释放 ⇒ `%s` 会崩
    //   （实测 0xC0000005）。拷进调用方的缓冲区，且**限长**，把风险压到最低。
    if (t->struct_name && t->struct_name[0] && n > 4) {
        size_t want = strlen(t->struct_name);
        if (want > n - 1) want = n - 1;
        memcpy(buf, t->struct_name, want);
        buf[want] = '\0';
        return buf;
    }
    const char* kn = type_kind_to_string(t->kind);
    snprintf(buf, n, "%s", kn ? kn : "type");
    return buf;
}

// what：位置描述（"变量" / "形参" / "返回值" / "字段"）；name：实体名（可空）
// ★ 2026-11-18（F2·L3）：**升为错误**（此前是 WARN_NULL_LITERAL 警告）。
//   理由：L1 的警告跑了一整轮、仓内 1313 文件 + 5 个同级项目（Aria / LenoTrae / LenoDumate /
//   LenoWorkBuddy / AriaDeployd）的 25 处存量已全部按 `T?` / `Dict?` 迁移干净 ⇒
//   这时再允许"非可空 ← null"就等于把 L2 的收窄保证漏回一个口子。
//   `T?` / any / 未标注 / 泛型形参 / 句柄类仍照放行（type_null_literal_ok）。
static void check_null_literal(Ast* null_ast, TypeInfo* target, const char* what, const char* name) {
    if (!null_ast || null_ast->kind != AST_NULL) return;
    if (type_null_literal_ok(target)) return;
    char kbuf[32];
    const char* tn = type_show_name(target, kbuf, sizeof(kbuf));
    char subj[192];
    if (name && name[0]) snprintf(subj, sizeof(subj), "%s '%s'", what, name);
    else snprintf(subj, sizeof(subj), "%s", what);
    const char* var = (name && name[0]) ? name : "x";
    error_add_at_fmt(ERR_TYPE_MISMATCH, null_ast->line, null_ast->column,
        "%s 是 %s（非可空），不能赋 null\n"
        "  提示: 要表达「可能没有」请把类型写成 `%s? %s`，"
        "再用 `if %s != null { … }` 收窄后取字段/调方法\n"
        "  提示: 刚赋 null 时 `%s != null` 为 false，"
        "\"有没有\"靠人手维护另一个 bool 很容易忘同步 ✗\n"
        "  提示: 句柄类（Ptr / cLib / Channel / File / Socket / func …）天然可空，不受此限",
        subj, tn, tn, var, var, var);
}

// ============================================================================
// F2·L2（2026-11-18）：`T?` → `T` 的**隐式流失** ⇒ 警告
// ----------------------------------------------------------------------------
// 为什么必须有这一层：`P? q = null; P w = q;` 两行就把 null 洗回"非可空"
// ⇒ 只禁 `T x = null`（L1）是纸糊的。四条通路：变量声明 / 赋值 / 实参 / `return`。
// 判据（宁漏勿误报）：
//   ① 目标必须**非可空且非句柄类**（同一份 `type_null_literal_ok` 判据）；
//   ② 值只认**裸变量**（`AST_VAR`），且该变量静态类型带 `?`；
//      `obj.field` / `f()` / `x as P` 一律不判（字段类型/返回类型这里拿不全）；
//   ③ **收窄**：在 `if q != null { … }` 的 then 分支、以及 `if q == null { return }`
//      之后的代码里，q 视作非空 ⇒ 不报（否则"先判空再用"这种最常见、最正确的写法会挨骂 ✗）
// ============================================================================
// 早退收窄：把 name 对应的**原符号**临时标成非空（块体结束时由 visit_list 回滚）
static void sem_narrow_nonnull(Semantic* s, const char* name) {
    if (!s || !name || !name[0]) return;
    int cap = (int)(sizeof(s->null_narrow_names) / sizeof(s->null_narrow_names[0]));
    if (s->null_narrow_count >= cap) return;   // 超界：不收窄（退化成不认，宁漏勿误报）
    s->null_narrow_names[s->null_narrow_count++] = name;
}

// 供 native 形参检查（semantic_type_utils.c）与 L2 共用：这个名字当前是否已被收窄成非空
int sem_null_narrowed(Semantic* s, const char* name) {
    if (!s || !name) return 0;

    // 防御：`Semantic` 是栈变量、`semantic_init` 不 memset ⇒ 计数一旦是垃圾就会越界读。
    //   semantic_init 已显式清零（根因），这里再夹一道，保证"坏状态最多退化成不收窄" ✓
    int n = s->null_narrow_count;
    int cap = (int)(sizeof(s->null_narrow_names) / sizeof(s->null_narrow_names[0]));
    if (n < 0 || n > cap) return 0;
    for (int i = 0; i < n; i++) {
        if (s->null_narrow_names[i] && strcmp(s->null_narrow_names[i], name) == 0) return 1;
    }
    return 0;
}

// 回滚：只把计数退回去（名字是一份"当前生效的收窄集合"，不持有任何符号指针）
static void sem_narrow_restore(Semantic* s, int count) {
    if (!s) return;
    s->null_narrow_count = (count < 0) ? 0 : count;
}

// 条件形如 `x != null` / `null != x` ⇒ 返回 x（*eq = 0）；`x == null` ⇒ 返回 x（*eq = 1）
//   只认**单个比较**（`and` 链 / `or` 链一律不认：or 下收窄不安全，与 `is` 守卫同口径 ✓）
static const char* sem_null_cmp_var(Ast* cond, int* eq) {
    if (!cond || cond->kind != AST_BINOP) return NULL;
    int op = cond->u.binop.op;
    if (op != TOK_EQEQ && op != TOK_NEQ) return NULL;
    Ast* l = cond->u.binop.l;
    Ast* r = cond->u.binop.r;
    if (!l || !r) return NULL;
    if (l->kind == AST_NULL && r->kind == AST_VAR) {
        if (eq) *eq = (op == TOK_EQEQ);
        return r->u.var.name;
    }
    if (r->kind == AST_NULL && l->kind == AST_VAR) {
        if (eq) *eq = (op == TOK_EQEQ);
        return l->u.var.name;
    }
    return NULL;
}

// 块体是否"必定离开"（末条是 return / throw / break / continue）—— 用于早退收窄
static int sem_body_always_exits(Ast* body) {
    if (!body) return 0;
    // ⚠ 必须同时判 `items != NULL`：语法糖造出来的块可能 count > 0 但 items 没填
    //   （实测漏这一条 → 读 `items[-1]` 直接 0xC0000005 ✗）
    if (body->kind == AST_BLOCK && body->u.block.count > 0 && body->u.block.items) {
        Ast* last = body->u.block.items[body->u.block.count - 1];
        if (!last) return 0;
        switch (last->kind) {
            case AST_RETURN: case AST_RETURN_MULTI: case AST_THROW:
            case AST_BREAK: case AST_CONTINUE:
                return 1;
            default:
                return 0;
        }
    }
    switch (body->kind) {
        case AST_RETURN: case AST_RETURN_MULTI: case AST_THROW:
        case AST_BREAK: case AST_CONTINUE:
            return 1;
        default:
            return 0;
    }
}

// ★ 2026-12-24：`=>` 绑定变量的来源类型。
//   按 guard_bind_expr 指针在条件树里定位对应的 AST_TYPE_CHECK：
//   ① cond 本身就是类型检查（`if make() is T => v`）；
//   ② 前置绑定 + and 链（`if x is T => v and rest`，检查在 and 左侧）；
//   ③ 尾置绑定（`if cond and x is T => v`，检查在 and 链的最右）。
//   只沿 and 链递归 —— or/not 里的检查不是绑定来源（与 parser 的 find_bind_type_check 同口径）。
//   bind_expr 为空时退回旧口径（cond 本身或 and 左侧），保持已有行为。
static TypeInfo* sem_guard_bind_type(Ast* cond, Ast* bind_expr) {
    if (!cond) return NULL;
    if (bind_expr) {
        if (cond->kind == AST_TYPE_CHECK) {
            return cond->u.type_check.expr == bind_expr ? cond->u.type_check.type : NULL;
        }
        // 遍历两侧（不止 and）：前置绑定 + or 链（`if x is T => v or cond`）也要保留旧行为，
        // 绑定表达式指针只会指向 parser 选中的那个检查节点，不会误绑 or 里的其它检查。
        if (cond->kind == AST_BINOP) {
            TypeInfo* r = sem_guard_bind_type(cond->u.binop.r, bind_expr);
            if (r) return r;
            return sem_guard_bind_type(cond->u.binop.l, bind_expr);
        }
        return NULL;
    }
    if (cond->kind == AST_TYPE_CHECK) return cond->u.type_check.type;
    if (cond->kind == AST_BINOP &&
        cond->u.binop.l && cond->u.binop.l->kind == AST_TYPE_CHECK) {
        return cond->u.binop.l->u.type_check.type;
    }
    return NULL;
}

// 表达式是不是"一个可能为 null 的裸变量"（收窄过的不算）
static const char* sem_nullable_var_name(Semantic* s, Ast* e) {
    if (!s || !e || e->kind != AST_VAR || !e->u.var.name) return NULL;
    // ⚠ `s->current` 可能为 NULL（模块顶层/某些合成节点）⇒ 不判，直接放行。
    //   漏这一条实测 0xC0000005（leno_gui 的 IDE 布局）。
    if (!s->current) return NULL;
    // 用 `infer_expr_type` 而不是 `scope_resolve`：前者是语义分析里到处在用的入口
    //   （可空检查、native 实参检查都走它），不碰"作用域链当前状态"。
    //   ⚠ 直接用 scope_resolve 在这里实测会崩 0xC0000005（个别节点走到时作用域链不正）✗
    // 早退收窄：`if q == null { return }` 之后的 q 视作非空（名字集合）
    if (sem_null_narrowed(s, e->u.var.name)) return NULL;
    // ⚠ 分支内的 `if q != null { … }` 不用另外判断：`apply_null_narrowing` 会在作用域里
    //   放一个 nullable=0 的影子符号，`infer_expr_type` 拿到就是它 ⇒ 这里自然返回 NULL ✓
    TypeInfo* it = infer_expr_type(s, e);
    if (!it) return NULL;
    int nl = it->nullable;
    type_free(it);
    if (!nl) return NULL;
    return e->u.var.name;
}

// what/name：目标位置（"变量" / "形参" / "返回值"）
static void warn_nullable_flow(Semantic* s, Ast* value, TypeInfo* target,
                               const char* what, const char* name) {
    // ⚠ 2026-11-18 踩过的坑（别再犯）：这条警告打开后一度让 **391 个文件编译期崩溃**
    //   （0xC0000005）。根因不是这里，而是 `semantic_init()` **没有清 `null_narrow_count`**
    //   （Semantic 是 main.c 的栈变量、该函数不 memset）⇒ `sem_null_narrowed()` 拿着 29 万
    //   级的垃圾计数越界读 `null_narrow_names[]`，在 strcmp 上炸。已在 semantic_init 里清零 ✓
    if (!value || value->kind != AST_VAR) return;        // 只判裸变量（见 ②）
    if (type_null_literal_ok(target)) return;            // 目标可空 / 句柄类 / 未标注 ⇒ 放行
    const char* vn = sem_nullable_var_name(s, value);
    if (!vn) return;
    char kbuf[32];
    const char* tn = type_show_name(target, kbuf, sizeof(kbuf));
    char subj[192];
    if (name && name[0]) snprintf(subj, sizeof(subj), "%s '%s'", what, name);
    else snprintf(subj, sizeof(subj), "%s", what);
    warning_add_at_fmt(WARN_NULLABLE_FLOW, value->line, value->column,
        "%s 是 %s（非可空），这里接的是可空变量 '%s' —— 它可能是 null，会**静默流进去**\n"
        "  提示: 三种写法 —— ① `if %s != null { … }`（分支内自动视作非空）\n"
        "        ② `… %s ?? 默认值`；③ 把这个位置也改成 `%s?`\n"
        "  提示: 句柄类（Ptr / cLib / Channel / File / Socket / func …）天然可空，不受此限",
        subj, tn, vn, vn, vn, tn);
}

// ★ 2026-12-03（压测）：**可空表达式**流入非空 变量/赋值/返回值 ⇒ 警告。
//   原 warn_nullable_flow 只认裸变量（`value->kind != AST_VAR` 直接 return）⇒ 这些写法
//   静默漏 null（实测）：`int x = s?.n`（s: S?）得到 x=null、静态却 int；
//   `int c = a ?? b`（两侧 int?）同理。这里对**非裸变量**用推断（缓存）类型判可空，
//   与 check_nullable_call_args 的实参口径一致（任何"可能是 null 的表达式"都算）。
//   目标可空 / 句柄类 / 未标注 ⇒ 放行（type_null_literal_ok，宁漏不误报）。
static void warn_nullable_expr_flow(Semantic* s, Ast* value, TypeInfo* target,
                                    const char* what, const char* name) {
    if (!value) return;
    if (value->kind == AST_VAR) {          // 裸变量：沿用原实现（文案带变量名）
        warn_nullable_flow(s, value, target, what, name);
        return;
    }
    if (type_null_literal_ok(target)) return;   // 目标可空 / 句柄类 / 未标注 ⇒ 放行
    TypeInfo* got = value->cached_type ? type_copy(value->cached_type) : infer_expr_type(s, value);
    if (!got) return;
    if (got->nullable &&
        got->kind != TYPE_ANY && got->kind != TYPE_UNKNOWN && got->kind != TYPE_INFER &&
        got->kind != TYPE_NULL && got->kind != TYPE_POISON && got->kind != TYPE_GENERIC_PARAM) {
        char tbuf[128], gbuf[128], subj[192];
        snprintf(tbuf, sizeof(tbuf), "%s", type_to_string(target));
        snprintf(gbuf, sizeof(gbuf), "%s", type_to_string(got));
        if (name && name[0]) snprintf(subj, sizeof(subj), "%s '%s'", what, name);
        else snprintf(subj, sizeof(subj), "%s", what);
        warning_add_at_fmt(WARN_NULLABLE_FLOW, value->line, value->column,
            "%s 是非空 '%s'，这里接的是**可能为 null 的表达式**（'%s'）—— 它会静默流进去；"
            "请先判空、用 `?? 默认值`，或把目标改成可空类型",
            subj, tbuf, gbuf);
    }
    type_free(got);
}

// ★ 2026-11-22（压测）：**可空表达式流入非可空形参** ⇒ 警告。
//   此前 `warn_nullable_flow()` 只挂了变量声明 / 赋值 / `return` 三处，**实参位置一处都没有**；
//   而且它内部 `if (value->kind != AST_VAR) return;` 只认裸变量 ⇒ `need(p?.v)`（安全访问）
//   连裸变量都不是。实测后果：`func need(int x)` 收到 null，函数声明 `: int` 成了假话，
//   后续算术全按 null 走（又是静默错值）。
//   判据用 **infer_expr_type(arg)->nullable**（不看 AST 形状）⇒ 一次覆盖 `p?.v` / `arr[i]` /
//   返回可空的函数……；any / 泛型参数 / 毒值 / null 字面量 / 句柄类目标 / 目标本身可空
//   全部放行（宁漏勿误报）。
static void check_nullable_call_args(Semantic* s, Ast* call) {
    if (!s || !call || call->kind != AST_CALL) return;
    Ast* callee = call->u.call.callee;
    if (!callee || callee->kind != AST_VAR || !callee->u.var.name) return;
    if (call->u.call.args.count == 0) return;

    TypeInfo** params = NULL;
    int pcnt = 0;
    Ast* fd = func_table_find(&s->func_table, callee->u.var.name);
    if (fd && fd->kind == AST_FUNC_DEF && fd->u.func.param_types) {
        params = fd->u.func.param_types;
        pcnt = fd->u.func.pcnt;
    } else {
        Symbol* sym = s->current ? scope_resolve(s->current, callee->u.var.name) : NULL;
        if (sym && sym->type && sym->type->kind == TYPE_FUNCTION &&
            sym->type->param_types) {
            params = sym->type->param_types;
            pcnt = sym->type->param_count;
        }
    }
    if (!params || pcnt <= 0) return;

    for (int i = 0; i < call->u.call.args.count && i < pcnt; i++) {
        Ast* a = call->u.call.args.items[i];
        if (!a || a->kind == AST_ASSIGN) continue;      // 命名实参：位置对不上，放过
        TypeInfo* want = params[i];
        if (!want || want->kind == TYPE_ANY || want->kind == TYPE_INFER) continue;
        if (want->nullable) continue;                    // 目标可空 ⇒ 本就该收
        if (type_null_literal_ok(want)) continue;        // 句柄类（Ptr/Channel/File/func…）放行
        // ⚠ "早退收窄"要认：`if p == null { return }` 之后 `p` 已经**确定非空**，
        //   而 AST 上的 cached_type 仍是 `P?`（收窄记在作用域影子符号里，不改缓存）
        //   ⇒ 裸变量先问一下 `sem_null_narrowed`，否则会误报（实测 test_nullable_flow ✗）
        if (a->kind == AST_VAR && a->u.var.name && sem_null_narrowed(s, a->u.var.name)) continue;
        // 优先用**已经算好**的缓存类型（本函数是后置调用）⇒ 不触发新的推断副作用
        TypeInfo* got = a->cached_type ? type_copy(a->cached_type) : infer_expr_type(s, a);
        if (!got) continue;
        int bad = (got->kind != TYPE_ANY && got->kind != TYPE_INFER &&
                   got->kind != TYPE_POISON && got->kind != TYPE_NULL && got->nullable);
        if (bad) {
            char wbuf[64], gbuf[64];
            type_show_name(want, wbuf, sizeof(wbuf));
            type_show_name(got, gbuf, sizeof(gbuf));
            // ⚠ `type_show_name` **不打印可空标记** —— 不补这句时两侧都显示 `int`，
            //   读起来像"int 传给 int 还报警"（实测第一版就是这样 ✗）⇒ 手动补一个 `?`
            if (got->nullable) {
                size_t gl = strlen(gbuf);
                if (gl + 1 < sizeof(gbuf)) { gbuf[gl] = '?'; gbuf[gl + 1] = '\0'; }
            }
            warning_add_at_fmt(WARN_NULLABLE_FLOW, a->line, a->column,
                "参数 %d 是 '%s'（非可空），这里传入的表达式是 '%s' —— 它**可能是 null**，"
                "会静默流进去（函数里拿到的就是 null，声明里的非可空等于没说）\n"
                "  提示: ① 调用前判空 `if x != null { … }`；② 传 `x ?? 默认值`；"
                "③ 把这个形参的类型改成可空（`%s?`）并在函数里处理 null",
                i + 1, wbuf, gbuf, wbuf);
        }
        type_free(got);
    }
}

// ★ 2026-12-02（parser 造错）：**可空索引会被静默当成 0**。
//   `int? n = null; a[n]` 实测编译通过、运行期取到 a[0] —— 索引是 null 时 VM 按 0 处理，
//   于是"没判空"变成"读了第 0 个元素"，是最典型的静默错值。这里发 WARN_NULLABLE_FLOW。
//   已收窄（`if n != null { a[n] }`）与 `n ?? 0` 都放行（后者推断结果非可空）。
static void warn_nullable_index(Semantic* s, Ast* idx_ast, TypeInfo* idx_type,
                                int line, int column, const char* what) {
    if (!idx_type || !idx_type->nullable) return;
    if (idx_ast && idx_ast->kind == AST_VAR && idx_ast->u.var.name &&
        sem_null_narrowed(s, idx_ast->u.var.name)) return;
    warning_add_at_fmt(WARN_NULLABLE_FLOW, line, column,
        "%s索引是可空值（可能是 null）—— null 会被**静默当成 0**（取到第 0 个）；"
        "请先判空，或写成 `[n ?? 0]`", what);
}

static void visit_node(Semantic* s, Ast* ast) {
    if (!ast) return;

    switch (ast->kind) {
        // 块处理
        #include "visitinc/visit_block.inc"

        // 函数定义
        #include "visitinc/visit_func_def.inc"

        // 变量和赋值
        #include "visitinc/visit_var.inc"

        // 控制流语句
        #include "visitinc/visit_control.inc"

        // 表达式
        #include "visitinc/visit_expr.inc"

        // 简单语句
        #include "visitinc/visit_stmt.inc"

        // 模块相关
        #include "visitinc/visit_module.inc"

        // 异常处理
        #include "visitinc/visit_exception.inc"

        // 类型检查
        #include "visitinc/visit_type_check.inc"

        // 类型定义
        #include "visitinc/visit_type_def.inc"

        // FFI 相关
        #include "visitinc/visit_ffi.inc"

        // 枚举和别名
        #include "visitinc/visit_enum.inc"

        // struct 初始化
        #include "visitinc/visit_struct_init.inc"

        // await
        #include "visitinc/visit_await.inc"

        // 字段访问
        #include "visitinc/visit_field_access.inc"

        default:
            break;
    }
}

// ============================================================================
// visit_list 函数
// ============================================================================
#include "visitinc/visit_list.inc"
