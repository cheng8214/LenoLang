#include "semantic_internal.h"

// ============================================================================
// 类型推断工具函数
// ============================================================================

// ============================================================================
// 把模块符号表里的一条 struct/cstruct 符号，按**完整精度**搬进当前作用域的符号
// ----------------------------------------------------------------------------
// 这是"怎么把模块里的 struct 字段搬进当前作用域"的**唯一实现**。此前有两份：
//   · visit_module.inc 的 AST_USE  —— 优先用 type_info（正确）
//   · semantic_visit_ast.c 的 import_type_deps —— 只用扁平字段重建（**丢嵌套泛型**）
// 实测差异（assert/test_alias_type_deps_struct_fields.leno）：声明方 `Array[Array[int]] grid`
//   经 import_type_deps 进来 → `Array[Array]`，取一层元素后更是**裸 Array**；
//   经 AST_USE 进来          → `Array[Array[int]]` / `Array[int]` ✓
// ⇒ 同一个类型因"怎么被导入"得到不同精度，且丢失方向是**静默变粗**。
//
// 规则：字段类型优先用 type_info（扫描器对含 `[` 的类型会存完整 TypeInfo，支持
// Array[Array[int]] / Dict[K,V] / Ptr[T] 等嵌套）；没有 type_info 时才按扁平字段重建
// （此时才用得上 element_type/element_struct_name）。nullable 必须单独传播 ——
// type_info 里可能没带（另一处漏过这一条，见 visit_module.inc 的注释）。
//
// 不负责：把 struct_def / 方法占位符注册到全局表与 func_table —— 那部分两个调用点
// 各有差异（dup 处理、错误分支不同），属另一轮收敛；本函数只填"符号自己的类型与字段"。
// ============================================================================
void semantic_attach_struct_fields(Symbol* sym, const ModuleStructSymbol* ssym) {
    if (!sym || !ssym) return;

    // 该符号可能是先前 import 已建过的一份 ⇒ 覆盖前释放旧的类型与字段元数据
    if (sym->type) type_free(sym->type);
    symbol_release_type_meta(sym);

    TypeKind tk = ssym->is_cstruct ? TYPE_CSTRUCT : TYPE_STRUCT;
    sym->type = type_new(tk);
    sym->type->struct_name = strdup(ssym->name ? ssym->name : "");

    sym->struct_field_count = ssym->field_count;
    sym->struct_field_names = (char**)malloc(sizeof(char*) * ssym->field_count);
    sym->struct_field_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * ssym->field_count);
    for (int i = 0; i < ssym->field_count; i++) {
        sym->struct_field_names[i] = strdup(ssym->fields[i].name);
        // ★ 优先完整类型信息（嵌套泛型靠它）
        if (ssym->fields[i].type_info) {
            sym->struct_field_types[i] = type_copy(ssym->fields[i].type_info);
            if (ssym->fields[i].nullable) {
                sym->struct_field_types[i]->nullable = 1;
            }
        } else {
            // 向后兼容：从扁平字段重建类型
            sym->struct_field_types[i] = type_new(ssym->fields[i].type);
            if (ssym->fields[i].struct_name) {
                sym->struct_field_types[i]->struct_name = strdup(ssym->fields[i].struct_name);
            }
            if (ssym->fields[i].nullable) {
                sym->struct_field_types[i]->nullable = 1;
            }
            // 重建 Array[T]/Dict[K,V] 的**第一层**元素类型（嵌套层靠上面的 type_info）
            if ((ssym->fields[i].type == TYPE_ARRAY || ssym->fields[i].type == TYPE_DICT)
                && ssym->fields[i].element_type != TYPE_PTR) {
                TypeInfo* elem_type = type_new(ssym->fields[i].element_type);
                if (ssym->fields[i].element_struct_name) {
                    elem_type->struct_name = strdup(ssym->fields[i].element_struct_name);
                }
                sym->struct_field_types[i]->element_type = elem_type;
            }
        }
    }

    // 泛型类型参数（如 Box[T] 的 [T]）
    sym->struct_type_param_count = ssym->type_param_count;
    if (ssym->type_param_count > 0 && ssym->type_param_names) {
        sym->struct_type_params = (char**)malloc(sizeof(char*) * ssym->type_param_count);
        for (int i = 0; i < ssym->type_param_count; i++) {
            sym->struct_type_params[i] = strdup(ssym->type_param_names[i]);
        }
    }
    // ★ 2026-11-07：泛型约束名一并导入（`new Box[int]` 校验用；NULL 项 = 无约束）
    if (ssym->type_param_count > 0 && ssym->type_param_constraints) {
        sym->struct_type_param_constraints =
            (char**)calloc((size_t)ssym->type_param_count, sizeof(char*));
        for (int i = 0; i < ssym->type_param_count; i++) {
            if (ssym->type_param_constraints[i]) {
                sym->struct_type_param_constraints[i] = strdup(ssym->type_param_constraints[i]);
            }
        }
    }
}

// ============================================================================
// 把模块符号表里的一条 struct/cstruct 符号，**完整注册**进当前编译
// ----------------------------------------------------------------------------
// 与 semantic_attach_struct_fields 的分工：那个只管"符号自己的类型与字段"；这里管两件事：
//   ① 全局 struct_def 注册（类型检查 / face 实现检查用；cstruct 有自己的表，不注册）
//   ② 方法占位符注册到 func_table（方法调用解析用）
//
// 这是这件事的**唯一实现**。此前 visit_module.inc 的 AST_USE 与
// semantic_visit_ast.c 的 import_type_deps 各写一份，**后者贫**：
//   方法占位符只填 name / pcnt / 返回类型，**不填 param_types 与 type_params，
//   也不带返回类型的泛型实参** ⇒ 泛型方法经那条路进来时 resolve_generic_in_type 拿不到
//   类型参数表 ⇒ 返回类型停在**未替换的 `T`**，而未约束的泛型参数与任何类型都兼容
//   ⇒ 类型检查被**静默跳过**。
// 实测（assert/test_generic_type_param_paths.leno 判据 3）：
//   `func probe(Box[int] b): string { return b.get() }`
//     直接 `use m.Box`   ⇒ 正确报「返回类型不匹配：期望 string，实际 int」
//     经 `use m.F`（alias）⇒ **什么都不报**、exit 0
// ============================================================================
// ============================================================================
// 把 native 类型规格导入当前作用域 —— 语义上的 `use <module>.<Type>`（2026-09-27）
// ----------------------------------------------------------------------------
// 与 semantic_attach_struct_fields 的分工：那个搬的是**源码模块**（.lenomc 符号表）里的条目；
//   这个搬的是 native 注册表里的 NativeStructSpec —— native 模块**没有 sym_table**
//   （它就是 `use dirs.DirEntry` 过去只会得到"模块 'dirs' 没有符号表"的原因）。
// 做三件事：① 定义 SYM_STRUCT 符号；② sym->type = TYPE_STRUCT + 规格名（与运行期
//   ObjStructDef 同名 ⇒ 一定对得上）；③ 字段表按规格逐条 native_type_spec_to_info() 转 TypeInfo
//   ⇒ 之后字段解析走**普通符号路径**，不再依赖 semantic_native_struct_known 的兜底。
// 不做：全局 struct_def 注册 / 方法占位符注册 —— native 结构体没有脚本方法，运行期定义由
//   native_struct_def_for() 按**同一份规格**造（见 native.c）。注册一份同名脚本 struct_def
//   反而可能把"同形才复用"的检查搅乱。
// 返回 1 = 已导入（含"同名同类型 ⇒ 静默跳过"）；0 = 同名冲突（文案由调用方决定，两处不同）。
// ============================================================================
int semantic_import_native_type(Semantic* s, const NativeStructSpec* spec) {
    if (!s || !spec || !spec->name) return 0;

    Symbol* existing = scope_resolve_local(s->current, spec->name);
    if (existing) {
        // 同一个 native 类型重复 use ⇒ 静默跳过（与源码模块那条的既有口径一致）
        if (existing->type && existing->type->kind == TYPE_STRUCT &&
            existing->type->struct_name && strcmp(existing->type->struct_name, spec->name) == 0) {
            return 1;
        }
        return 0;   // 同名但不同物（脚本 struct / 别的模块的类型）⇒ 冲突
    }

    Symbol* sym = scope_define(s->current, spec->name, SYM_STRUCT);
    if (!sym) return 0;

    sym->type = type_new(TYPE_STRUCT);
    sym->type->struct_name = strdup(spec->name);

    int n = spec->field_count > 0 ? spec->field_count : 0;
    sym->struct_field_count = n;
    if (n > 0) {
        sym->struct_field_names = (char**)malloc(sizeof(char*) * n);
        sym->struct_field_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * n);
        for (int i = 0; i < n; i++) {
            sym->struct_field_names[i] = strdup(spec->field_names[i] ? spec->field_names[i] : "");
            TypeInfo* ft = native_type_spec_to_info(spec->field_types[i]);
            sym->struct_field_types[i] = ft ? ft : type_new(TYPE_ANY);
        }
    }
    return 1;
}

void semantic_register_struct_from_module(Semantic* s, const ModuleStructSymbol* ssym) {
    if (!s || !ssym || !ssym->name) return;
    const char* symbol_name = ssym->name;

    // ---- ① 全局 struct_def（用于类型检查 / face 实现检查）----
    if (!ssym->is_cstruct && !struct_def_find(symbol_name)) {
        ObjStructDef* sdef = struct_def_new(symbol_name, ssym->field_count, ssym->method_count);
        if (sdef) {
            // 泛型类型参数数量与名称
            sdef->type_param_count = ssym->type_param_count;
            if (ssym->type_param_count > 0 && ssym->type_param_names) {
                sdef->type_param_names = (char**)malloc(sizeof(char*) * ssym->type_param_count);
                for (int tpi = 0; tpi < ssym->type_param_count; tpi++) {
                    sdef->type_param_names[tpi] = strdup(ssym->type_param_names[tpi]);
                }
            }
            // 方法名（模块符号表里是 "StructName::method_name" 格式 ⇒ 剥成纯方法名）
            for (int i = 0; i < ssym->method_count; i++) {
                const char* full_method_name = ssym->methods[i].name;
                const char* method_name = full_method_name;
                const char* sep = strstr(full_method_name, "::");
                if (sep) method_name = sep + 2;
                sdef->methods[i].name = strdup(method_name);
            }
            // impl 信息（face 实现）
            if (ssym->impl_count > 0) {
                sdef->impl_count = ssym->impl_count;
                sdef->impl_names = (char**)malloc(sizeof(char*) * ssym->impl_count);
                for (int i = 0; i < ssym->impl_count; i++) {
                    sdef->impl_names[i] = strdup(ssym->impl_names[i]);
                }
            }
            // ★ 2026-11-26（v45）：跨模块的 `mut` 方法名（WARN_ITER_MUTATE 判据）。
            //   ⚠ 这一步**必须**在这里做：导入模块的 struct_def 是本函数建的
            //   （`visit_module.inc` 那条只在特定路径上跑，实测容器走的是本路径 ⇒
            //    漏了这里就是"同名跨模块永远不报警告"）。
            if (ssym->method_count > 0 && ssym->methods) {
                int mcnt = 0;
                for (int mi = 0; mi < ssym->method_count; mi++) {
                    if (ssym->methods[mi].is_mut) mcnt++;
                }

                if (mcnt > 0) {
                    sdef->mut_names = (char**)malloc(sizeof(char*) * mcnt);
                    int kk = 0;
                    for (int mi = 0; mi < ssym->method_count; mi++) {
                        if (!ssym->methods[mi].is_mut || !ssym->methods[mi].name) continue;
                        const char* mnm = ssym->methods[mi].name;
                        const char* sep2 = strstr(mnm, "::");
                        if (sep2) mnm = sep2 + 2;
                        sdef->mut_names[kk++] = strdup(mnm);
                    }
                    sdef->mut_count = kk;
                }
            }
            struct_def_register(sdef);
        }
    }

    // ---- ② 方法占位符 → func_table（即使 struct_def 已存在也要注册方法）----
    for (int mi = 0; mi < ssym->method_count; mi++) {
        const char* full_method_name = ssym->methods[mi].name;
        Ast* existing = func_table_find(&s->func_table, full_method_name);
        if (existing) continue;
        Ast* placeholder = ast_new(AST_FUNC_DEF, 0);
        if (!placeholder) continue;
        placeholder->u.func.name = strdup(full_method_name);
        // pcnt 含 self
        placeholder->u.func.pcnt = 1 + ssym->methods[mi].param_count;
        // 返回类型：优先完整 return_type_info（支持 TYPE_MULTI_RET 等复杂类型）
        if (ssym->methods[mi].return_type_info) {
            placeholder->u.func.return_type = type_copy(ssym->methods[mi].return_type_info);
        } else {
            placeholder->u.func.return_type = type_new(ssym->methods[mi].return_type);
            if (ssym->methods[mi].return_struct_name) {
                placeholder->u.func.return_type->struct_name = strdup(ssym->methods[mi].return_struct_name);
            }
            if (ssym->methods[mi].return_type == TYPE_GENERIC_PARAM && ssym->methods[mi].return_type_param_name) {
                placeholder->u.func.return_type->type_param_name = strdup(ssym->methods[mi].return_type_param_name);
            }
            // 返回类型的泛型实参（如 Holder[K] 里的 [K]）
            if (ssym->methods[mi].return_generic_count > 0 && ssym->methods[mi].return_generic_param_names) {
                placeholder->u.func.return_type->generic_count = ssym->methods[mi].return_generic_count;
                placeholder->u.func.return_type->generic_args = (TypeInfo**)malloc(sizeof(TypeInfo*) * ssym->methods[mi].return_generic_count);
                for (int gi = 0; gi < ssym->methods[mi].return_generic_count; gi++) {
                    // 是类型参数名（K/V/T）还是具体类型（int/string…）
                    int is_type_param = 0;
                    for (int tpi = 0; tpi < ssym->type_param_count; tpi++) {
                        if (ssym->type_param_names[tpi] &&
                            strcmp(ssym->methods[mi].return_generic_param_names[gi], ssym->type_param_names[tpi]) == 0) {
                            is_type_param = 1;
                            placeholder->u.func.return_type->generic_args[gi] = type_new(TYPE_GENERIC_PARAM);
                            placeholder->u.func.return_type->generic_args[gi]->type_param_name =
                                strdup(ssym->methods[mi].return_generic_param_names[gi]);
                            break;
                        }
                    }
                    if (!is_type_param) {
                        // 具体类型（简单判断）
                        TypeInfo* arg_type = type_new(TYPE_ANY);
                        if (strcmp(ssym->methods[mi].return_generic_param_names[gi], "int") == 0) arg_type = type_new(TYPE_INT);
                        else if (strcmp(ssym->methods[mi].return_generic_param_names[gi], "float") == 0) arg_type = type_new(TYPE_FLOAT);
                        else if (strcmp(ssym->methods[mi].return_generic_param_names[gi], "string") == 0) arg_type = type_new(TYPE_STRING);
                        else if (strcmp(ssym->methods[mi].return_generic_param_names[gi], "bool") == 0) arg_type = type_new(TYPE_BOOL);
                        placeholder->u.func.return_type->generic_args[gi] = arg_type;
                    }
                }
            }
        }
        // 参数类型（self + 各参数，含泛型参数名）
        int total_pcnt = 1 + ssym->methods[mi].param_count;
        placeholder->u.func.param_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * total_pcnt);
        placeholder->u.func.param_types[0] = type_new(TYPE_STRUCT);
        placeholder->u.func.param_types[0]->struct_name = strdup(ssym->name);
        if (ssym->type_param_count > 0 && ssym->type_param_names) {
            placeholder->u.func.param_types[0]->generic_count = ssym->type_param_count;
            placeholder->u.func.param_types[0]->generic_args = (TypeInfo**)malloc(sizeof(TypeInfo*) * ssym->type_param_count);
            for (int tpi = 0; tpi < ssym->type_param_count; tpi++) {
                placeholder->u.func.param_types[0]->generic_args[tpi] = type_new(TYPE_GENERIC_PARAM);
                placeholder->u.func.param_types[0]->generic_args[tpi]->type_param_name = strdup(ssym->type_param_names[tpi]);
            }
        }
        for (int pi = 0; pi < ssym->methods[mi].param_count; pi++) {
            // ★ 2026-12-02（v52，M15 第二段）：有**完整**参数类型就直接用 ——
            //   `Array[SongRow]` 的元素类型只有它带得过来（下面那条只给裸 `Array` +
            //   聚合名 ⇒ 检查点只能整类跳过）。泛型形参位在符号表里存 NULL ⇒ 落到下面的
            //   占位符分支（保持既有行为）✓
            TypeInfo* full = (ssym->methods[mi].param_type_infos &&
                              pi < ssym->methods[mi].param_count)
                                 ? ssym->methods[mi].param_type_infos[pi] : NULL;
            if (full) {
                placeholder->u.func.param_types[1 + pi] = type_copy(full);
                continue;
            }
            if (ssym->methods[mi].param_generic_names && ssym->methods[mi].param_generic_names[pi]) {
                placeholder->u.func.param_types[1 + pi] = type_new(TYPE_GENERIC_PARAM);
                placeholder->u.func.param_types[1 + pi]->type_param_name = strdup(ssym->methods[mi].param_generic_names[pi]);
            } else {
                placeholder->u.func.param_types[1 + pi] = type_new(ssym->methods[mi].param_types[pi]);
                // ⑯：聚合类型（struct/face/cstruct/clib）参数带上名字 —— 此前扫描器算出了名字
                // 却没处存（ModuleStructMethod 没有该字段）⇒ 跨模块方法的聚合参数不可判，只能跳过。
                if (ssym->methods[mi].param_struct_names && ssym->methods[mi].param_struct_names[pi]) {
                    placeholder->u.func.param_types[1 + pi]->struct_name =
                        strdup(ssym->methods[mi].param_struct_names[pi]);
                }
            }
        }
        // 泛型类型参数表（供 resolve_generic_in_type 用）—— 缺了它泛型替换就做不了
        if (ssym->type_param_count > 0 && ssym->type_param_names) {
            placeholder->u.func.type_param_count = ssym->type_param_count;
            placeholder->u.func.type_params = (char**)malloc(sizeof(char*) * ssym->type_param_count);
            for (int tpi = 0; tpi < ssym->type_param_count; tpi++) {
                placeholder->u.func.type_params[tpi] = strdup(ssym->type_param_names[tpi]);
            }
            // ★ 2026-12-02：这是 **struct** 的类型形参（不是方法自己声明的）⇒ 标记为注入，
            //   供 sem_method_own_type_params 排除（影子判定/类型实参个数校验都靠它）。
            placeholder->u.func.type_params_from_struct = 1;
        }
        // ★ 2026-12-03（压测）：struct 方法的默认值个数也要带过来 —— 此前硬编码 0，
        //   导致跨模块"参数不足"检查无法启用（`s.set()` 缺必填参数会静默把 null 传进去）。
        //   v36 起符号表本来就记了 default_count（module_ast_exports 从方法 AST 填）。
        placeholder->u.func.default_count = ssym->methods[mi].default_count;
        // ★ C2：把扫描器记下的 async 标记带到占位 AST 上 —— gen_method_call 就是靠
        //   `mdef->u.func.is_async` 决定发 OP_ASYNC_CALL 的（跨模块 struct 的 async 方法
        //   否则会退化成同步 CALL；虽然有运行期兜底，静态发出更明确）。
        placeholder->u.func.is_async = ssym->methods[mi].is_async;
        func_table_add(&s->func_table, full_method_name, placeholder);
        // 记录所有权：这个占位 AST 不在任何 AST 树里，只有语义层能释放它
        if (s->owned_placeholder_count >= s->owned_placeholder_capacity) {
            int new_cap = s->owned_placeholder_capacity == 0 ? 8 : s->owned_placeholder_capacity * 2;
            Ast** grown = (Ast**)realloc(s->owned_placeholders, sizeof(Ast*) * new_cap);
            if (grown) {
                s->owned_placeholders = grown;
                s->owned_placeholder_capacity = new_cap;
            }
        }
        if (s->owned_placeholder_count < s->owned_placeholder_capacity) {
            s->owned_placeholders[s->owned_placeholder_count++] = placeholder;
        }
    }
}

// ============================================================================
// 跨模块 extend 的方法占位符（2026-11-02，设计见 LenoDocsSrc/site/struct_extend_设计草案.html 第 12 节）
// ----------------------------------------------------------------------------
// 场景：`lib/page_download.leno` 里 `extend player.Player { func paint_dl }`，
//   主程序 import 了 page_download，要能 `p.paint_dl()`。
// 做法：把扩展方法登记成 `"Player::paint_dl"` 占位符 —— 与导入模块 struct 方法**同一套键**，
//   所以 `semantic_struct_has_method` / 调用检查 / 参数检查全都自动认得 ✓
//   运行期由 `OP_STRUCT_EXTEND` 真正把方法挂到 class 上（按名字查表，不需要索引）。
// ⚠ 只登记**方法存在性 + 签名**；方法体在扩展模块里编译，本模块不碰。
// ============================================================================
// 把一棵类型树里「与目标 struct 的类型形参同名」的 `TYPE_STRUCT` 占位改成
// `TYPE_GENERIC_PARAM`（递归：Array / Dict / Ptr / Thread / Channel / Future / func / 泛型实参）。
//   为什么需要（2026-12-02，M15 的 extend 收尾）：扩展模块里的 `T` 在**它的** AST/符号表里
//   只是 `TYPE_STRUCT("T")`（那个模块不知道目标类型带参数）⇒ 直接拿去比较会误判
//   「期望 struct T, 实际 int」；改成 GENERIC_PARAM 后，检查点
//   `semantic_type_has_placeholder_param()` 会**跳过该位**（宁漏不误报），
//   而同一签名里不含 T 的位（如 `Array[SongRow]`）仍然按完整类型检查 ✓
static void extend_mark_target_generic(TypeInfo* t, char** tparams, int tpc, int depth) {
    if (!t || tpc <= 0 || !tparams || depth > 8) return;
    if (t->kind == TYPE_STRUCT && t->struct_name) {
        for (int i = 0; i < tpc; i++) {
            if (tparams[i] && strcmp(t->struct_name, tparams[i]) == 0) {
                t->kind = TYPE_GENERIC_PARAM;
                if (!t->type_param_name) t->type_param_name = strdup(t->struct_name);
                return;
            }
        }
    }
    switch (t->kind) {
        case TYPE_ARRAY:
        case TYPE_PTR_GENERIC:
        case TYPE_THREAD:
        case TYPE_CHANNEL:
        case TYPE_FUTURE:
            extend_mark_target_generic(t->element_type, tparams, tpc, depth + 1);
            break;
        case TYPE_DICT:
            extend_mark_target_generic(t->key_type, tparams, tpc, depth + 1);
            extend_mark_target_generic(t->value_type, tparams, tpc, depth + 1);
            break;
        case TYPE_FUNCTION:
        case TYPE_MULTI_RET:
            extend_mark_target_generic(t->return_type, tparams, tpc, depth + 1);
            for (int i = 0; i < t->param_count; i++) {
                extend_mark_target_generic(t->param_types[i], tparams, tpc, depth + 1);
            }
            break;
        default:
            break;
    }
    for (int i = 0; i < t->generic_count; i++) {
        extend_mark_target_generic(t->generic_args[i], tparams, tpc, depth + 1);
    }
}

void semantic_register_extends_from_module(Semantic* s, const ModuleSymbolTable* table,
                                          int line, int column) {
    if (!s || !table || table->extend_count <= 0) return;
    for (int ei = 0; ei < table->extend_count; ei++) {
        const ModuleExtendSymbol* ex = &table->extends[ei];
        if (!ex->type_name || !ex->methods || ex->method_count <= 0) continue;

        // ★ 2026-11-04：目标 struct 的**类型参数名**（从定义模块的符号表取）。
        //   扩展模块里的 `T` 在符号表里只是 TYPE_STRUCT("T")（扫描器不知道目标类型的参数表）
        //   ⇒ 占位符若照抄就会把泛型形参当"真 struct"检查：`wrap(T x)` 在调用点
        //   被误判成「期望 struct, 实际 int」（实测 ✗）。这里按名对照后转成 TYPE_GENERIC_PARAM ✓
        char** target_tparams = NULL;
        int target_tpc = 0;
        for (int im2 = 0; im2 < s->imported_module_count; im2++) {
            ModuleSymbolTable* t2 = s->imported_modules[im2].sym_table;
            if (!t2) continue;
            ModuleStructSymbol* ss2 = module_symbol_table_find_struct(t2, ex->type_name);
            if (ss2 && ss2->type_param_count > 0 && ss2->type_param_names) {
                target_tparams = ss2->type_param_names;
                target_tpc = ss2->type_param_count;
                break;
            }
        }

        for (int mi = 0; mi < ex->method_count; mi++) {
            const ModuleStructMethod* m = &ex->methods[mi];
            if (!m->name || !m->name[0]) continue;

            char key[256];
            snprintf(key, sizeof(key), "%s::%s", ex->type_name, m->name);
            // ★ 2026-11-03：**跨模块**的 extend 同名方法此前完全静默 —— 先导入的那个占住
            //   func_table，后导入的 `continue` 掉（编译期按先到先得，运行期 OP_STRUCT_EXTEND
            //   又按模块初始化顺序追加，两边不一定一致）⇒ "我改的方法怎么没生效" 极难查。
            //   这里扫描已导入的其它模块符号表，发现同一 `类型::方法` 就报错。
            //   （同文件内的重名由 semantic.c 的 extend_merge_into_block 负责）
            int dup = 0;
            for (int im = 0; im < s->imported_module_count && !dup; im++) {
                ModuleSymbolTable* ot = s->imported_modules[im].sym_table;
                if (!ot || ot == table) continue;   // 同一个表（重复 import 同模块）不算冲突
                for (int oi = 0; oi < ot->extend_count && !dup; oi++) {
                    const ModuleExtendSymbol* oex = &ot->extends[oi];
                    if (!oex->type_name || strcmp(oex->type_name, ex->type_name) != 0) continue;
                    for (int om = 0; om < oex->method_count; om++) {
                        const ModuleStructMethod* om2 = &oex->methods[om];
                        if (!om2->name || strcmp(om2->name, m->name) != 0) continue;
                        error_add_at_fmt(ERR_SEMANTIC, line, column,
                            "extend 方法 '%s::%s' 在多个模块里重复定义：%s 与 %s —— "
                            "先导入的那个会生效、另一个被静默忽略；请只保留一处",
                            ex->type_name, m->name,
                            ot->module_path ? ot->module_path : "?",
                            table->module_path ? table->module_path : "?");
                        dup = 1;
                        break;
                    }
                }
            }
            if (dup) continue;
            if (func_table_find(&s->func_table, key)) continue;   // 先到先得（本模块或别的扩展模块已登记）

            Ast* ph = ast_new(AST_FUNC_DEF, 0);
            if (!ph) continue;
            ph->u.func.name = strdup(key);
            ph->u.func.pcnt = 1 + m->param_count;                  // 与导入模块方法同口径：pcnt 含 self
            ph->u.func.param_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * (size_t)(1 + m->param_count));
            if (ph->u.func.param_types) {
                ph->u.func.param_types[0] = type_new(TYPE_STRUCT);
                if (ph->u.func.param_types[0]) {
                    ph->u.func.param_types[0]->struct_name = strdup(ex->type_name);
                }
                for (int pi = 0; pi < m->param_count; pi++) {
                    TypeKind pt = m->param_types ? m->param_types[pi] : TYPE_ANY;
                    // 聚合名：是目标类型的类型参数（如 T）⇒ TYPE_GENERIC_PARAM；
                    //   否则按普通 struct 名（调用点要能查字段/方法 ✓）
                    const char* psn = (m->param_struct_names && m->param_struct_names[pi])
                                          ? m->param_struct_names[pi] : NULL;
                    int is_gp = 0;
                    if (psn) {
                        for (int tp = 0; tp < target_tpc; tp++) {
                            if (target_tparams[tp] && strcmp(psn, target_tparams[tp]) == 0) {
                                is_gp = 1;
                                break;
                            }
                        }
                    }
                    if (is_gp) {
                        ph->u.func.param_types[1 + pi] = type_new(TYPE_GENERIC_PARAM);
                        if (ph->u.func.param_types[1 + pi]) {
                            ph->u.func.param_types[1 + pi]->type_param_name = strdup(psn);
                        }
                    } else {
                        // ★ 2026-12-02（v52，M15 同款）：有**完整**参数类型就用它 ——
                        //   `Array[SongRow]` 的元素类型只有它带得过来（下面那条只有裸 Kind + 名字）。
                        //   目标 struct **带类型参数**时，先把树里与类型形参同名的 `T` 占位
                        //   改成 TYPE_GENERIC_PARAM（见 extend_mark_target_generic）——
                        //   含 T 的位由检查点跳过，其余位（`Array[SongRow]`）照常检查 ✓
                        TypeInfo* full = m->param_type_infos ? m->param_type_infos[pi] : NULL;
                        if (full) {
                            TypeInfo* cp = type_copy(full);
                            if (cp) extend_mark_target_generic(cp, target_tparams, target_tpc, 0);
                            ph->u.func.param_types[1 + pi] = cp;
                        } else {
                            ph->u.func.param_types[1 + pi] = type_new(pt);
                            if (ph->u.func.param_types[1 + pi] && psn) {
                                ph->u.func.param_types[1 + pi]->struct_name = strdup(psn);
                            }
                        }
                    }
                }
            } else {
                ph->u.func.param_types = NULL;
            }
            ph->u.func.return_type = type_new(m->return_type);
            if (ph->u.func.return_type && m->return_struct_name) {
                ph->u.func.return_type->struct_name = strdup(m->return_struct_name);
            }
            ph->u.func.is_async = m->is_async;
            // ★ 2026-11-04：带上默认值个数 —— 跨模块调用省略默认参数时，"至少需要几个"
            //   的判据（expected_arity - default_count）才不会把带默认值的形参算成必填。
            //   真实的默认值表达式不在本编译单元（在扩展模块源码里）⇒ 占位符只记个数，
            //   调用点的值由 codegen 从符号表的 param_default_texts 补 ✓
            ph->u.func.default_count = m->default_count;

            func_table_add(&s->func_table, key, ph);

            // 所有权登记：占位 AST 不在任何 AST 树里，只有语义层能释放（与上面同一套 ✓）
            if (s->owned_placeholder_count >= s->owned_placeholder_capacity) {
                int new_cap = s->owned_placeholder_capacity == 0 ? 8 : s->owned_placeholder_capacity * 2;
                Ast** grown = (Ast**)realloc(s->owned_placeholders, sizeof(Ast*) * (size_t)new_cap);
                if (grown) {
                    s->owned_placeholders = grown;
                    s->owned_placeholder_capacity = new_cap;
                }
            }
            if (s->owned_placeholder_count < s->owned_placeholder_capacity) {
                s->owned_placeholders[s->owned_placeholder_count++] = ph;
            }
        }
    }
}

// ============================================================================
// 「未定义的类型」提示（**唯一实现**，2026-10-10 加 / A 组第 4 条）
// ----------------------------------------------------------------------------
// 症状（速查 §一③ / §二②）：`use M.(A, B)` **漏列一个类型**时，报的是
//   「未定义的类型: Label（请检查是否已通过 use 语句导入该类型，如 use module.Label）」
//   ✗ —— 把"到底该写 use 哪个模块"留给人猜 ✗。而这条**最容易吃亏**：
//   · 报错点在**使用那一行**（不是 use / import 那行 ✓）；
//   · 只出现在**泛型参数 / 返回类型**里的类型也要列（`Array[Button]` 里的 `Button` ✗ 最容易漏）；
//   · lint 常抓不到（它不跑完整模块符号表 ✓）⇒ 只有编译才炸 ✓。
// 修法：报错时**直接去已导入模块的符号表里按名字找**（struct/face/enum/别名/clib 五类 ✓）
//   ⇒ 命中就写清「它其实是模块 'SDL3' 导出的 struct ⇒ 请补 `use SDL3.Label`」✓；
//   一个都没命中才退回原来那句泛泛提示 ✓（少说不误说 ✓）。
// 为什么必须做成共享函数：这句话在本仓有**七处拷贝** ✗（实测 grep：visit_var.inc 四处、
//   visit_type_def.inc 一处、semantic_visit_func.c 一处、visit_module.inc 一处 ✓）
//   ——「各写各的必然改漏」是与"方法/实参检查只留一份实现"同一条教训 ✓。
//   ⚠ 找全它们靠的是 **grep 报错文案本身** ✓：第九处藏在"类型 'X' 没有方法 'Y'"里
//     （它把"类型未定义"当括号里的补充 ✗）⇒ 按"功能"找会漏 ✓ 按"文案"找才找得全 ✓。
void semantic_undefined_type_hint(Semantic* s, const char* type_name, char* buf, size_t size) {
    if (!buf || size == 0) return;
    buf[0] = '\0';
    if (!type_name) return;

    // `double`：从别的语言带过来的错名字里最常见的一个 ⇒ 专门话术 ✓（原来是各处 if 判 ✓）
    if (strcmp(type_name, "double") == 0) {
        snprintf(buf, size,
                 "（Leno 中使用 float 代替 double，Leno 的 float 是 64 位双精度浮点数）");
        return;
    }

    if (s) {
        for (int i = 0; i < s->imported_module_count; i++) {
            ImportedModuleInfo* im = &s->imported_modules[i];
            if (!im->sym_table || !im->alias) continue;
            ModuleSymbolTable* t = im->sym_table;
            const char* kind = NULL;
            if (module_symbol_table_find_struct(t, type_name)) kind = "struct";
            else if (module_symbol_table_find_face(t, type_name)) kind = "face";
            else if (module_symbol_table_find_enum(t, type_name)) kind = "enum";
            else if (module_symbol_table_find_alias(t, type_name)) kind = "别名";
            else if (module_symbol_table_find_clib(t, type_name)) kind = "clib";
            if (kind) {
                snprintf(buf, size,
                         "（它其实是模块 '%s' 导出的 %s ⇒ 请补一句 `use %s.%s` ✓；"
                         "源码里**出现它的每一处**都要在 use 列表里 —— 泛型参数里（如 Array[%s]）也算 ✓）",
                         im->alias, kind, im->alias, type_name, type_name);
                return;
            }
        }
    }
    snprintf(buf, size, "（请检查是否已通过 use 语句导入该类型，如 use module.%s）", type_name);
}

// ============================================================================
// 跨线程传值：**编译期拦截"确定是 cstruct"的实参**（2026-10-10 加 / 2026-10-12 收窄）
// ----------------------------------------------------------------------------
// 背景（速查 §三 ②）：`threads.start(f, a1, a2, …)` 的实参要**跨线程** ✓，实现是
//   `value_clone_for_channel` **深克隆** ✓。它支持的集合（2026-10-12 起）：
//     `null / int / float / bool`（按值 ✓）、`string`（复制 ✓）、`Array`（深克隆 ✓）、
//     `Dict`（深克隆 ✓ 连键一起 ✓）、**`struct`（深克隆 + 接收侧按定义重建 ✓ —— TH1 ✓）**、
//     `Channel`（按引用 ✓ —— 同步句柄本就该共享 ✓）；
//   其余一律走 `default:` ⇒ 运行期抛「不能跨线程传递此类型」✗。
//   ⚠ 这条拦截**必须**留着 ✗：跨堆引用会让收尾时同一块内存被两个堆各释放一次 ⇒
//     `0xC0000374` **堆损坏**（object_thread.c 的 dict 键那处自带实测 ✓）。
// ★ 2026-10-12（TH1，见 LenoDocsSrc/site/线程并发能力修复追踪.html）：**struct 已从拦截名单摘掉** ✓
//   —— 运行期那条闸门已能为 struct 深克隆 ✓（`channel_clone_struct`），静态拦截反而成了
//   拦正确代码的误报 ✗。**cstruct 仍然拦** ✓：cstruct 实例是**裸 C 内存**（里面可能是
//   指针 / 句柄 / 别人 malloc 的缓冲区 ✓），没有可安全克隆的语义 ⇒ 只能拦 ✓。
// 判据（**少报不误报** ✓ —— 本仓口径 ✓）：
//   · 只拦静态类型**确定为** TYPE_CSTRUCT 的实参 ✓
//     （`any` / 泛型 / unknown / struct / face ⇒ **放行** ✓：face 的运行期表示就是
//      struct 实例（`declared_face` ✓，克隆时一并带上 ✓）；真不可克隆时运行期仍然兜底 ✓）；
//   · **跳过第 1 个实参**（那是被调函数本身 ✓ 不是跨线程数据 ✓）；
//   · 只在 `threads.start` 这条通道上挂 ✓（`Channel.send` 那条**不改语义** ✓
//     运行期照样拦 ✓ 见文档 ✓）。
// 返回：报了几处（便于将来收紧/放宽时做判据 ✓）。
int semantic_check_cross_thread_args(Semantic* s, AstList* args, int line, int column) {
    if (!s || !args || args->count <= 1) return 0;
    int reported = 0;
    for (int i = 1; i < args->count; i++) {
        Ast* arg = args->items[i];
        if (!arg) continue;
        TypeInfo* at = infer_expr_type(s, arg);
        if (!at) continue;
        if (at->kind == TYPE_CSTRUCT) {
            // 文案较长 + 类型名 ⇒ BUFFER_MEDIUM(256) 会截断（GCC 判 -Wformat-truncation）⇒ LARGE ✓
            error_add_at_fmt(ERR_SEMANTIC, line, column,
                     "跨线程不能传 cstruct —— 第 %d 个实参的类型是 '%s' ✓：cstruct 是**裸 C 内存**"
                     "（字段里可能有指针 / 句柄 / 外部缓冲区 ✓），没有可安全克隆的语义 ✗ ⇒ 运行期会报"
                     "「不能跨线程传递此类型」✗。跨线程请传**纯数据**：标量 / string / Array / Dict / "
                     "**struct**（这些会深克隆 ✓）、Channel（按引用共享 ✓）——"
                     "在接收侧用数据重建 cstruct 即可 ✓（见速查 §三 ②）",
                     i + 1, type_to_string(at));
            reported++;
        }
        type_free(at);   // infer_expr_type 归调用方释放（本仓口径 ✓）
    }
    return reported;
}

// ============================================================================
// `not` 的优先级陷阱（WARN_NOT_PRECEDENCE）—— **唯一实现**（2026-10-10 加 / A 组 ①(a)）
// ----------------------------------------------------------------------------
// 形状：**表达式**里写 `not x is T`（或 `not x in arr` / `not x not in arr`）。
//   `not` 在本语言里是**前缀一元**运算符 ⇒ `not x is T` 被解析成 `(not x) is T` ✗
//   ⇒ 实测（x = 42）：`not x is string` = **false** ✗、`not (x is string)` = **true** ✓
//     —— **结论正好相反** ✓ 而且编译期一声不吭 ✗（典型"静默给错值" ✓）。
//   为什么从 Python 过来必踩：那边 `not` 的优先级**低于** `is` / `in` ⇒ `not x is T`
//     就等于 `not (x is T)` ✓（两个语言的"同一句话"意思相反 ✗）。
// 判据（宁漏勿误报 ✓）：操作数**正是** `AST_UNARY(TOK_NOT)` ✓ —— 也就是"这个 is / in 的
//   左边就是个 not 表达式" ✓ 不会误伤 `not (x is T)`（那边左操作数是括号里的 is ✓）。
//   ⚠ 只查 `is`（kind = 0）与 `in` / `not in`（kind = 1）两类 ✗：`not a == b` 那种
//     偶尔是**有意**写法（少数人真会写 `not flag == true` ✓）⇒ 不碰 ✓。
// ⚠ 为什么放在**语义 visit** 而不是 infer_expr_type ✗：infer 会被反复调用 ⇒ 同一条
//   警告会重复喷 ✗（本仓踩过这类坑 ✓）；visit 每个 AST 节点只走一次 ✓。
void semantic_check_not_precedence(Ast* operand, int line, int column, int kind) {
    if (!operand) return;
    if (operand->kind != AST_UNARY) return;
    if (operand->u.unary.op != TOK_NOT) return;

    // 文案 383 字节 ⇒ BUFFER_MEDIUM(256) 会截断（GCC 判 -Wformat-truncation）⇒ LARGE ✓
    if (kind == 0) {
        warning_add_at_fmt(WARN_NOT_PRECEDENCE, line, column,
                 "这一处看起来是 `not x is T` ✗ —— `not` 比 `is` **先算** ⇒ 它其实等价于 "
                 "`(not x) is T` ✓，结果常与你想要的**相反** ✗（实测：x = 42 时 "
                 "`not x is string` = false ✗，而 `not (x is string)` = true ✓）。"
                 "取反请写 `not (x is T)` ✓（表达式里）；if / for **条件位置**还可以写 "
                 "`x not is T` ✓（否定类型守卫 ✓）");
    } else {
        warning_add_at_fmt(WARN_NOT_PRECEDENCE, line, column,
                 "这一处看起来是 `not x in arr` ✗ —— `not` 比 `in` **先算** ⇒ 它其实等价于 "
                 "`(not x) in arr` ✓（`not x` 是个 bool ⇒ 几乎恒 false ✗）。"
                 "要判「不在里面」请写 `x not in arr` ✓ 或 `not (x in arr)` ✓");
    }
}

// ============================================================================
// ============================================================================
// ★ M4（2026-10-11，见 LenoDocsSrc/site/语言摩擦与隐式契约清单.html）：**模块别名 vs 同名符号**的遮蔽告警
//   —— **单一实现**（struct 字段与变量声明两个登记点共用 ✓）
// ----------------------------------------------------------------------------
// 实测（拆分 LenoMusic 当天 ✓）：入口脚本里
//     import "./bang_page.leno" as bang      // 模块别名
//     struct App { BangPage? bang = null }   // 恰好也有个字段叫 bang
//   方法里裸写 `bang = bang.create_bang_page(...)` ⇒ 后一个 `bang` 被解析成**字段** ✗，
//   报错是"在字段 bang 上找不到方法 create_bang_page" ✗ —— **看不出是遮蔽** ✗
//   ⇒ 排查烧掉好几轮编译循环 ✓（改名 `as bangpg` 后当场通过 ✓）。
// 为什么值得报：这种冲突**几乎从不合法** ✓（模块别名与字段/局部量同名 ⇒ 模块成员在该位置
//   不可达 ✗），报出来没有误伤成本 ✓
// ★ 2026-11-29 升级为**编译错误**：此前只报 warning，于是 Aria 的 `pw` / LenoMusic 的 `bang`
//   都不是被编译器拦下、而是靠人肉排查才发现的（编译能过、行为变了）。显式别名是作者自己
//   起的名字，撞名 100% 是笔误 ⇒ 直接报错，改一个名字的成本远低于排查一次"方法找不到"。
// who/what：中文名词（"字段" / "局部变量" ✓），用来把句子说成"又是这里的字段" ✓
// 这个导入的别名是不是"默认别名"（没写 `as`，名字由模块名/文件名推出来）
//   ★ 2026-11-29：升级成编译错误时要放过这一类 —— `import bytes` 的别名天然就叫 `bytes`，
//   而 `bytes` 又是极常见的变量名（Aria / 本仓模块里都有）。真正的坑是**作者自己起的**
//   别名被遮蔽（`import … as pw` 之后又来个局部 `pw`）⇒ 默认别名只保留 warning ✓
static int alias_is_default_name(const ImportedModuleInfo* im) {
    if (!im || !im->alias) return 1;
    const char* base = NULL;
    if (im->real_name && im->real_name[0]) {
        base = im->real_name;                       // 原生模块：`import maths as m` ⇒ "maths"
    } else if (im->file_path && im->file_path[0]) {
        const char* p = im->file_path;              // 用户模块：取文件名去掉 .leno
        const char* slash = strrchr(p, '/');
        const char* bslash = strrchr(p, '\\');
        if (slash && (!bslash || slash > bslash)) p = slash + 1;
        else if (bslash) p = bslash + 1;
        base = p;
    }
    if (!base) return 0;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", base);
    char* dot = strrchr(buf, '.');
    if (dot && (strcmp(dot, ".leno") == 0 || strcmp(dot, ".lenosymc") == 0)) *dot = '\0';
    return strcmp(im->alias, buf) == 0;
}

void semantic_check_alias_shadow(Semantic* s, const char* name, const char* what, int line, int column) {
    if (!s || !name || !what) return;
    for (int i = 0; i < s->imported_module_count; i++) {
        ImportedModuleInfo* im = &s->imported_modules[i];
        if (!im->alias || strcmp(im->alias, name) != 0) continue;
        if (alias_is_default_name(im)) {
            // 默认别名（`import bytes` 这种）⇒ 只警告，不打断编译（见上面函数注释 ✓）
            warning_add_at_fmt(WARN_MODULE_ALIAS_SHADOWED, line, column,
                     "「%s」是**模块的默认别名**，这里又拿它当%s —— 名字解析优先给%s，"
                     "所以在本作用域里 `%s.某方法(...)` 会被当成%s的实例方法调用，模块用不了。"
                     "两个都要用就给%s换个名（如 my_%s）",
                     name, what, what, name, what, what, name);
            return;
        }
        error_add_at_fmt(ERR_SEMANTIC, line, column,
                 "「%s」既是**模块别名**（import … as %s ✓）又是这里的%s —— 名字解析优先给%s，"
                 "**模块成员在这个位置不可达**（症状：`%s.某方法(...)` 报「在该对象上找不到方法」，"
                 "看不出是遮蔽）。改法二选一：给模块别名改名（如 `as %spg` ✓），或给这处%s改名 ✓",
                 name, name, what, what, name, name, what);
        return;
    }
}

// 内置模块名被同名变量遮蔽（WARN_BUILTIN_MODULE_SHADOWED，2026-11-28 加）
// ----------------------------------------------------------------------------
// 现场：加内置 `bytes` 模块时，`func bytes_to_hex(Array[int] bytes) { … bytes.len() … }`
//   直接编译失败（「模块 'bytes' 未导入」）—— 因为 `x.方法(...)` 在语法上一律是
//   "模块调用"（见 parse_dot），而 `bytes` 又是内置模块名 ✗。
//   语义层已改成"局部变量优先"（semantic_native_module_shadowed），**行为**对了；
//   但撞名本身仍是坑：这段作用域里 `bytes.read_u32(...)` 用不了（变量挡着，
//   `import bytes` 也救不回来）⇒ 报一条 warning 把话说清，不改语义 ✓。
// 少报不误报：只对"名字 == 内置模块名"的变量/形参报，其它一律不报 ✓
void semantic_check_builtin_shadow(Semantic* s, const char* name, const char* what, int line, int column) {
    (void)s;
    if (!name || !what || !name[0]) return;
    extern bool native_is_builtin_module(const char* name);
    if (!native_is_builtin_module(name)) return;
    warning_add_at_fmt(WARN_BUILTIN_MODULE_SHADOWED, line, column,
             "「%s」既是**内置模块名**，这里又拿它当%s —— 名字解析优先给%s，"
             "所以在本作用域里 `%s.某方法(...)` 会被当成对%s的实例方法调用，"
             "内置模块 `%s` **用不了**（写 `import %s` 也救不回来）。"
             "两个都要用就给%s换个名（如 `my_%s` / `%s2`）；这里就是普通变量则忽略本条",
             name, what, what, name, what, name, name, what, name, name);
}

// ★ 2026-11-29：给「类型 'X' 没有方法 'y'」**追加"名字被遮蔽"的说明**（单一实现 ✓）
//   现场（用户实测）：`import bytes` 之后又写了 `Array[int] bytes = …`，
//   于是 `bytes.read_u32(...)` 报「类型 'Array[int]' 没有方法 'read_u32'」——
//   完全看不出真因是"模块被变量挡住"（写 `import bytes` 也救不回来）。
//   这里在**同一句错误**后面补明原因，位置就在报错行上，不用去翻声明 ✓
//   判据：调用点已经确认"这个名字被当成变量用了"（否则走不到实例方法分支）
//         ⇒ 只判断它是否命中某个导入别名 / 内置模块名，命中才追加 ✓
//   宁漏勿误报：没有遮蔽就一个字都不加（out 原样返回 ✓）
void semantic_append_shadow_hint(Semantic* s, const char* name, char* out, size_t cap) {
    if (!s || !name || !name[0] || !out || cap == 0) return;
    size_t used = strlen(out);
    if (used + 16 >= cap) return;
    int is_alias = 0;
    for (int i = 0; i < s->imported_module_count; i++) {
        ImportedModuleInfo* im = &s->imported_modules[i];
        if (im->alias && strcmp(im->alias, name) == 0) { is_alias = 1; break; }
    }
    extern bool native_is_builtin_module(const char* name);
    if (!is_alias && !native_is_builtin_module(name)) return;
    if (is_alias) {
        snprintf(out + used, cap - used,
                 "（注：'%s' 在这里是**变量/字段**，模块别名被遮蔽 ⇒ `%s.方法(...)` 不指向模块；"
                 "给这个变量改名（如 my_%s）后再把模块别名写回来）",
                 name, name, name);
    } else {
        snprintf(out + used, cap - used,
                 "（注：'%s' 在这里是**变量**，内置模块 '%s' 被遮蔽 ⇒ 模块成员不可达；"
                 "给这个变量改名（如 my_%s）后 `%s.方法(...)` 才指向模块）",
                 name, name, name, name);
    }
}

// printf 名字骗人（WARN_PRINTF_NO_FORMAT）—— **唯一实现**（2026-10-10 加）
// ----------------------------------------------------------------------------
// 症状（速查 §三 ㉖ 实测）：`printf("%d = %s\n", 3, "x")` **一声不吭** ✗ —— `%d`/`%s`
//   原样打出来、后面实参只是按空格拼在末尾 ✓。名字叫 printf ✗ 但语义只有"**不换行打印**"
//   （不是格式化函数 ✓，`io.c` 的 `native_printf` 里根本不做 % 替换）⇒ 从 C/Python
//   过来的人**第一眼必踩** ✓，而编译器不报错 ⇒ 最难查的一类 ✓。
// 判据（宁漏勿误报 ✓，两种形状之外的都不报）：
//   · 实参 < 2 ⇒ 不报（没有"要替换的实参"⇒ 谈不上误解 ✓）；
//   · 首参不是 **字符串字面量** ⇒ 不报（变量里装的格式串无从判断 ✓ 不猜 ✓）；
//   · 首参字面量里**不含 '%'** ⇒ 不报（`printf("a")` 是正常用法 ✓）。
// 两条通道共用本函数（与"方法是唯一实现"的既有口径一致 ✓）：
//   · 全局 `printf(...)`      ⇒ visit_expr.inc 的 SYM_NATIVE 分支 ✓
//   · `io.printf(...)`        ⇒ visit_module.inc 的原生模块方法分支 ✓
void semantic_check_printf_style(const char* callee, AstList* args, int line, int column) {
    if (!callee || !args) return;
    if (args->count < 2) return;
    Ast* first = args->items[0];
    if (!first || first->kind != AST_STRING) return;
    const char* fmt = first->u.string.value;
    if (!fmt || !strchr(fmt, '%')) return;

    warning_add_at_fmt(WARN_PRINTF_NO_FORMAT, line, column,
             "%s 只做「**不换行打印**」，**不做 %% 格式化** ✗ —— 这里的 %% 会**原样打出来**，"
             "后面几个实参只是按空格拼在末尾 ✓。要格式化请用 format(\"…%%d…\", n) ✓"
             "（与 printf 同族的**真格式化**函数，支持 %%s/%%d/%%f/%%e/%%g/%%c ✓）；"
             "也可以用插值 $\"…{n}\" ✓ 或拼串 \"…\" + _str(n) ✓；"
             "只想「打印并换行」就用 print ✓",
             callee);
}

// ============================================================================
// 「函数类型的**值**被调用」的实参校验（唯一实现；2026-12-02 压测）
// ----------------------------------------------------------------------------
// 背景：变量装函数（`var g = f; g(1)`）早已校验；但**函数类型字段**的调用
//   （`s.cb("hello")`）只推了返回类型、实参一个都不比 ⇒ 编译全绿、运行期把
//   string 塞进 `func(int):int` 的回调（静默错值）。
//   `s.cb()`（少传）也照收 —— 运行期形参是 null。
// 判据：只拦**多传**（少传可能是默认参数，函数值类型不带默认值信息）；
//   逐位按签名比（命名实参另有重排路径，这里遇到 AST_ASSIGN 就停）。
void semantic_check_callable_value_args(Semantic* s, TypeInfo* fn_type, const char* label,
                                        AstList* args, int line, int column) {
    if (!s || !fn_type || fn_type->kind != TYPE_FUNCTION || !args) return;
    if (args->count > fn_type->param_count) {
        error_add_at_fmt(ERR_SEMANTIC, line, column,
            "%s 的签名最多 %d 个参数，实际传入 %d 个 —— 多余的实参会被静默忽略；请删掉多余的实参",
            label, fn_type->param_count, args->count);
        return;
    }
    if (!fn_type->param_types) return;
    for (int ai = 0; ai < args->count; ai++) {
        Ast* aarg = args->items[ai];
        if (!aarg || aarg->kind == AST_ASSIGN) break;
        TypeInfo* want = fn_type->param_types[ai];
        if (!want || want->kind == TYPE_ANY || want->kind == TYPE_INFER) continue;
        TypeInfo* got = infer_expr_type(s, aarg);
        if (got && got->kind != TYPE_ANY && !type_is_compatible(want, got)) {
            char wbuf[128], gbuf[128];
            snprintf(wbuf, sizeof(wbuf), "%s", type_to_string(want));
            snprintf(gbuf, sizeof(gbuf), "%s", type_to_string(got));
            error_add_at_fmt(ERR_SEMANTIC, line, column,
                "%s 第 %d 个参数类型不匹配：期望 '%s'，实际 '%s'",
                label, ai + 1, wbuf, gbuf);
        }
        if (got) type_free(got);
    }
}

// ============================================================================
// `threads.start(f, a1, …)` / `threads.parallel_for(n, f)` 的**回调实参类型**校验
//   （唯一实现；2026-12-03 压测）
// ----------------------------------------------------------------------------
// 症状：`threads.start(worker, "hello")`（worker 声明 `func worker(int x)`）编译全绿，
//   运行期把 string 原样塞进 int 形参（实测 `type(x)` 是 "string"）⇒ 函数体里的算术
//   全在错的类型上跑，**一声不吭** ✗。此前这条通道只查了「跨线程 cstruct」与运行期
//   arity，唯独漏了「实参类型对不对」。
// 判据（宁漏不误报）：
//   · 函数签名推不出（不是 TYPE_FUNCTION / 没有 param_types）⇒ 不查；
//   · 逐位按签名比，形参是 any / 泛型 / infer ⇒ 该位跳过；
//   · **只比两边都有的位置** —— arity 不符由运行期 threads_check_entry 大声报，编译期不重复。
void semantic_check_thread_start_args(Semantic* s, AstList* call_args, int line, int column) {
    if (!s || !call_args || call_args->count < 2) return;
    Ast* fn_ast = call_args->items[0];
    if (!fn_ast) return;
    TypeInfo* fn = infer_expr_type(s, fn_ast);
    if (!fn || fn->kind != TYPE_FUNCTION || !fn->param_types || fn->param_count <= 0) {
        if (fn) type_free(fn);
        return;
    }
    int n = call_args->count - 1;
    int lim = n < fn->param_count ? n : fn->param_count;
    for (int i = 0; i < lim; i++) {
        Ast* a = call_args->items[i + 1];
        if (!a || a->kind == AST_ASSIGN) break;
        TypeInfo* want = fn->param_types[i];
        if (!want || want->kind == TYPE_ANY || want->kind == TYPE_INFER ||
            want->kind == TYPE_GENERIC_PARAM) continue;
        TypeInfo* got = infer_expr_type(s, a);
        if (got && got->kind != TYPE_ANY && !type_is_compatible(want, got)) {
            char wb[128], gb[128];
            snprintf(wb, sizeof(wb), "%s", type_to_string(want));
            snprintf(gb, sizeof(gb), "%s", type_to_string(got));
            error_add_at_fmt(ERR_SEMANTIC, line, column,
                "threads.start() 入口函数的第 %d 个参数类型不匹配：期望 '%s'，实际 '%s'"
                "（线程入口按你声明的参数类型使用它；实参会先深拷贝再跨线程传入）",
                i + 1, wb, gb);
        }
        if (got) type_free(got);
    }
    type_free(fn);
}

// `threads.parallel_for(n, f)`：回调 `f(index)` 收到的是 **int** 循环下标 ⇒
//   第 1 个形参必须能接收 int（写成 string 会把下标当字符串用，静默错值）。
void semantic_check_parallel_for_cb(Semantic* s, AstList* call_args, int line, int column) {
    if (!s || !call_args || call_args->count < 2) return;
    Ast* fn_ast = call_args->items[1];
    if (!fn_ast) return;
    TypeInfo* fn = infer_expr_type(s, fn_ast);
    if (!fn || fn->kind != TYPE_FUNCTION || !fn->param_types || fn->param_count <= 0) {
        if (fn) type_free(fn);
        return;
    }
    TypeInfo* want = fn->param_types[0];
    if (want && want->kind != TYPE_ANY && want->kind != TYPE_INFER &&
        want->kind != TYPE_GENERIC_PARAM) {
        TypeInfo* want_int = type_new(TYPE_INT);
        if (!type_is_compatible(want, want_int)) {
            char wb[128];
            snprintf(wb, sizeof(wb), "%s", type_to_string(want));
            error_add_at_fmt(ERR_SEMANTIC, line, column,
                "threads.parallel_for() 回调的第 1 个参数类型不匹配：期望能接收 int（循环下标），"
                "实际声明为 '%s'", wb);
        }
        type_free(want_int);
    }
    type_free(fn);
}

// ============================================================================
// 泛型 struct 的 `is` / `as` **静默陷阱**判定（唯一实现；2026-12-03 压测）
// ----------------------------------------------------------------------------
// 症状：运行期 struct 只按**名字**比对，**不区分泛型实参** ——
//   `emit_type_spec` 对 TYPE_STRUCT 只写 base 名，`type_needs_spec` 也不给 struct 走规格版；
//   对象本身（ObjInstance）也不带类型实参 ⇒
//     `Box[int] 的值 is Box[string]` 恒为 true、`as Box[string]` 恒成功（原值原样带过）✗。
//   实测：`if b is Box[string]`（b 声明 Box[int]）进分支、`b as Box[string]` 非 null ✗。
// 判据（**宁漏不误报**）：仅当
//   · 源/目标都是 TYPE_STRUCT、base 名相同；
//   · 两者 generic_count 相等且 > 0；
//   · 每一对实参在两边都是**具体**类型（非泛型参数 / any / infer / unknown / poison）；
//   · 且至少一位不等（type_equals）。
//   返回 1 = 静态可判定的"类型实参冲突"（is 恒真 / as 恒成功）。
//   Array / Dict 不走这里 —— 它们的元素类型运行期**确实**会比对（已验证），不是陷阱。
int semantic_generic_struct_args_conflict(TypeInfo* a, TypeInfo* b) {
    if (!a || !b) return 0;
    if (a->kind != TYPE_STRUCT || b->kind != TYPE_STRUCT) return 0;
    if (!a->struct_name || !b->struct_name) return 0;
    if (strcmp(a->struct_name, b->struct_name) != 0) return 0;
    if (a->generic_count <= 0 || a->generic_count != b->generic_count) return 0;
    if (!a->generic_args || !b->generic_args) return 0;
    int differ = 0;
    for (int i = 0; i < a->generic_count; i++) {
        TypeInfo* ga = a->generic_args[i];
        TypeInfo* gb = b->generic_args[i];
        if (!ga || !gb) return 0;
        TypeKind ka = ga->kind, kb = gb->kind;
        if (ka == TYPE_GENERIC_PARAM || ka == TYPE_ANY || ka == TYPE_INFER ||
            ka == TYPE_UNKNOWN || ka == TYPE_POISON) return 0;
        if (kb == TYPE_GENERIC_PARAM || kb == TYPE_ANY || kb == TYPE_INFER ||
            kb == TYPE_UNKNOWN || kb == TYPE_POISON) return 0;
        if (!type_equals(ga, gb)) differ = 1;
    }
    return differ;
}

// cstruct 窄整数类型的合法范围（**唯一实现**，2026-12-03 压测）。
//   `t.a = 300`（标量字段）与 `buf.data[0] = 300`（数组字段元素）两处写越界检查共用；
//   只覆盖 8/16/32 位 —— i64/u64 的字面量不可能越过 long long 的范围（更宽的走 bigint），
//   返回 0 = 不检查。tn 给源码里的类型名（"u8" 等），供报错直接使用。
int sem_cstruct_int_range(TypeKind k, long long* lo, long long* hi, const char** tn) {
    switch (k) {
        case TYPE_I8:  *lo = -128;         *hi = 127;          *tn = "i8";  return 1;
        case TYPE_U8:  *lo = 0;            *hi = 255;          *tn = "u8";  return 1;
        case TYPE_I16: *lo = -32768;       *hi = 32767;        *tn = "i16"; return 1;
        case TYPE_U16: *lo = 0;            *hi = 65535;        *tn = "u16"; return 1;
        case TYPE_I32: *lo = -2147483648LL; *hi = 2147483647LL; *tn = "i32"; return 1;
        case TYPE_U32: *lo = 0;            *hi = 4294967295LL; *tn = "u32"; return 1;
        default: return 0;
    }
}

// `Array.sum()` 的元素类型必须是数字（2026-12-03 压测）。
//   arr_sum 只接受 int / bigint / float；struct / string / bool / Array / Dict 等
//   会在运行期抛「sum 只能用于数字数组（第 N 个元素不是数字）」⇒ 编译期先拦下。
//   数值容器（int/float/bigint/enum 与所有 C 数值）、any / 泛型一律放行（宁漏不误报）。
void semantic_check_array_sum(Semantic* s, TypeInfo* elem_type, int line, int column) {
    (void)s;
    if (!elem_type) return;
    switch (elem_type->kind) {
        case TYPE_ANY:
        case TYPE_GENERIC_PARAM:
        case TYPE_UNKNOWN:
        case TYPE_POISON:
        case TYPE_INFER:
        case TYPE_INT:
        case TYPE_FLOAT:
        case TYPE_BIGINT:
        case TYPE_ENUM:
        case TYPE_I8: case TYPE_U8: case TYPE_I16: case TYPE_U16:
        case TYPE_I32: case TYPE_U32: case TYPE_I64: case TYPE_U64:
        case TYPE_F32: case TYPE_F64:
        case TYPE_C_INT: case TYPE_C_UINT:
        case TYPE_C_LONG: case TYPE_C_ULONG:
        case TYPE_C_LONGLONG: case TYPE_C_ULONGLONG:
        case TYPE_C_SIZE: case TYPE_C_SSIZE:
            return;
        default:
            break;
    }
    char elem_buf[128];
    snprintf(elem_buf, sizeof(elem_buf), "%s", type_to_string(elem_type));
    error_add_at_fmt(ERR_TYPE_MISMATCH, line, column,
        "Array.sum() 只能用于数字数组，但元素类型是 %s —— 运行期会对第一个非数字元素"
        "抛「sum 只能用于数字数组」；请先 map 成数字，或用 reduce 自己实现",
        elem_buf);
}

// ============================================================================
// 无比较器的 `sort()`：元素是"对象类"时必须是**编译错误**（2026-12-03 压测）
// ----------------------------------------------------------------------------
// arrays.c 的 value_compare_for_sort 只对「数字 / 字符串 / 跨类型（按类型 tag）」给出顺序；
// 同类对象（struct / face / Array / Dict / 函数 / 指针 / bool）落到最后的 `return 0`
// ⇒ **所有比较都判相等，数组原样不动**。实测：
//   `Array[P] a=[3,1,2]; a.sort()` → 仍是 3,1,2（不报错、也不排序）；
//   `Array[Array[int]]` / `Array[bool]` 同样。
// 这类"静默无操作"没有任何合理用途（要排序就得给比较器）⇒ 静态拦下，
// 与"比较器返回 bool 会被静默当相等"（已改成运行时错误）同一口径。
// 判据用白名单太宽（枚举运行期是 int、C 数值也是数字），这里只列**确定无法排序**的
// 对象类 kind；any / 泛型 / unknown 一律放行（宁漏不误报）。
void semantic_check_bare_sort(Semantic* s, TypeInfo* elem_type, int line, int column) {
    (void)s;
    if (!elem_type) return;
    switch (elem_type->kind) {
        case TYPE_STRUCT:
        case TYPE_FACE:
        case TYPE_ARRAY:
        case TYPE_DICT:
        case TYPE_FUNCTION:
        case TYPE_PTR:
        case TYPE_PTR_GENERIC:
        case TYPE_BOOL:
        case TYPE_CSTRUCT:
        case TYPE_STR8:
        case TYPE_STR16:
            break;
        default:
            return;
    }
    char elem_buf[128];
    snprintf(elem_buf, sizeof(elem_buf), "%s", type_to_string(elem_type));
    error_add_at_fmt(ERR_TYPE_MISMATCH, line, column,
        "sort() 不带比较器无法给 %s 元素排序 —— 运行期对所有同类元素都判「相等」，"
        "数组会原样不动（静默无操作）；请传比较器：`a.sort(func(x, y) { return ... })`"
        "（形参写具体类型，返回负数/0/正数）",
        elem_buf);
}

// ============================================================================
// Array 风格回调（map / filter / sort / reduce）的**回调签名**校验（唯一实现）
// ----------------------------------------------------------------------------
// 为什么需要：这些内建方法的回调形参在原生表里只登记成裸 `TYPE_FUNCTION`（没有签名）
//   ⇒ 实参只要"是个函数"就放过。实测（2026-12-02 压测）：
//     `Array[int].map(func(string s) { return s + "!" })`
//   编译全绿、运行期把 int 当 string 拼接（**不报错**，静默产出错误数据）；
//   `Array[int].sort(func(string a, string b) …)` 同理。
// 判据（宁漏不误报）：
//   · 只查**元素位置**：map/filter 第 1 位、sort 第 1/2 位、reduce 第 2 位；
//   · reduce 的**累加器位置**（第 1 位）要能接收初始值（无初始值 ⇒ 要能接收元素）；
//   · 回调该位声明成 any / 泛型参数 ⇒ 不查；
//   · face / enum 这类"名字/实现关系"判不清的 ⇒ 不查（enum 与 int 运行期同值）；
//   · index 位置（map/filter 第 2 位、reduce 第 3 位）必须能收 int；
//   · **filter 的回调必须返回 bool**（2026-12-03 压测）：arr_filter 只认
//     `val_is_bool(pred) && val_as_bool(pred)`，返回 int 1 / 非空 string 时运行期
//     **静默当 false**，结果恒为空数组 —— 而 `if 1` / `while 5` 又走真值判断，
//     同一份"真值"直觉在 filter 里失效。文档示例也一律写 `func(int x): bool`。
//   · map 的返回类型不限（就是结果元素类型，已由返回规格推断）；sort 比较器
//     返回类型有单独检查（必须是数字）。
void semantic_check_array_callback_params(Semantic* s, const char* method_name,
                                          TypeInfo* elem_type, AstList* call_args,
                                          int cb_index, int line, int column) {
    if (!s || !method_name || !elem_type || !call_args) return;
    if (cb_index < 0 || cb_index >= call_args->count) return;
    Ast* arg_ast = call_args->items[cb_index];
    if (!arg_ast) return;
    if (elem_type->kind == TYPE_ANY || elem_type->kind == TYPE_GENERIC_PARAM ||
        elem_type->kind == TYPE_UNKNOWN || elem_type->kind == TYPE_POISON) return;

    int elem_pos[2] = { -1, -1 };
    int elem_n = 0;
    int index_pos = -1;
    int is_reduce = 0;
    if (strcmp(method_name, "map") == 0 || strcmp(method_name, "filter") == 0) {
        elem_pos[elem_n++] = 0;
        index_pos = 1;
    } else if (strcmp(method_name, "sort") == 0) {
        elem_pos[elem_n++] = 0;
        elem_pos[elem_n++] = 1;
    } else if (strcmp(method_name, "reduce") == 0) {
        elem_pos[elem_n++] = 1;
        index_pos = 2;
        is_reduce = 1;
    } else {
        return;
    }

    TypeInfo* fn = infer_expr_type(s, arg_ast);
    if (!fn || fn->kind != TYPE_FUNCTION || !fn->param_types || fn->param_count <= 0) {
        if (fn) type_free(fn);
        return;
    }

    // ★ 2026-12-03（压测）：map 的回调必须**有返回值**。
    //   无 return 时回调返回类型是 null ⇒ 返回规格回落成「与接收者同元素类型」，
    //   于是 `Array[int] b = a.map(func(int x) { print(x) })` 编译全绿，
    //   运行期 b 的每个元素都是 null（类型谎报）。
    if (strcmp(method_name, "map") == 0 && fn->return_type &&
        fn->return_type->kind == TYPE_NULL) {
        error_add_at_fmt(ERR_TYPE_MISMATCH, line, column,
            "方法 'map' 的回调必须返回非 null 的值，但当前返回类型是 null"
            "（没有 return，或只返回了 null）—— 运行期每个元素都是 null；"
            "要遍历副作用请改用 for 循环，要过滤请用 filter");
    }

    // ★ 2026-12-03（压测）：filter 的回调必须返回 bool。
    //   arr_filter 的命中判据是 `val_is_bool(pred) && val_as_bool(pred)`（arrays.c）
    //   ⇒ 回调 `return 1` / `return "x"` 时运行期**静默当 false**，结果恒为空数组；
    //   而 `if 1` / `while 5` 走真值判断（非 0 为真）⇒ 同一份直觉在 filter 里失效。
    //   文档示例一律写 `func(int x): bool` ⇒ 静态拦下，避免"编译全绿、结果莫名空"。
    if (strcmp(method_name, "filter") == 0 && fn->return_type) {
        TypeInfo* rt = fn->return_type;
        if (rt->kind != TYPE_BOOL && rt->kind != TYPE_ANY &&
            rt->kind != TYPE_GENERIC_PARAM && rt->kind != TYPE_UNKNOWN &&
            rt->kind != TYPE_POISON) {
            error_add_at_fmt(ERR_TYPE_MISMATCH, line, column, "%s",
                format_type_error_text(
                    "方法 'filter' 的回调必须返回 bool，实际返回 %s1 —— "
                    "运行期只把 bool true 当命中，其它值（如 int 1）会被静默当作 false，结果恒为空数组",
                    rt, NULL, NULL, NULL, NULL));
        }
    }

    // ★ 2026-12-03（压测）：回调声明了**多于运行期实际传入**的形参 ⇒ 多出来的恒为 null。
    //   实测 `map(func(int x, int i, string z) { return z + "!" })` 静默产出 "null!"。
    //   map / filter / sort 传 2 个，reduce 传 3 个；用警告（不打断既有代码）。
    {
        int max_params = (strcmp(method_name, "reduce") == 0) ? 3 : 2;
        if (fn->param_count > max_params) {
            warning_add_at_fmt(WARN_CALLBACK_EXTRA_PARAM, line, column,
                "方法 '%s' 的回调只接收 %d 个参数（%s），实际声明了 %d 个 —— "
                "第 %d 个及之后的形参运行期恒为 null；请删掉多余的形参",
                method_name, max_params,
                (max_params == 3) ? "累加器、元素、索引"
                                  : ((strcmp(method_name, "sort") == 0) ? "a、b" : "元素、索引"),
                fn->param_count, max_params + 1);
        }
    }

    // ★ 2026-12-03（压测）：sort 比较器必须能收 **(a, b)** 两个参数；只声明 1 个时
    //   运行期第二个形参是 null（比较器拿不到 b，排序结果无意义），静态却零诊断。
    if (strcmp(method_name, "sort") == 0 && fn->param_count < 2) {
        error_add_at_fmt(ERR_TYPE_MISMATCH, line, column,
            "方法 'sort' 的比较器需要 2 个参数（a, b），实际只声明了 %d 个 —— "
            "运行期会传两个元素，缺的那个形参是 null", fn->param_count);
    }

    // reduce 的**累加器**：有初始值 ⇒ 必须是初始值能流进去的类型；没有 ⇒ 要能接元素
    if (is_reduce) {
        TypeInfo* acc_expected = NULL;       // 借指针或独立副本（need_free 区分）
        int need_free = 0;
        Ast* init_ast = (cb_index + 1 < call_args->count) ? call_args->items[cb_index + 1] : NULL;
        if (init_ast && init_ast->kind != AST_ASSIGN) {
            acc_expected = infer_expr_type(s, init_ast);
            need_free = 1;
        }
        if (!acc_expected) acc_expected = elem_type;
        TypeInfo* declared_acc = fn->param_types[0];
        if (declared_acc && acc_expected &&
            declared_acc->kind != TYPE_ANY && declared_acc->kind != TYPE_GENERIC_PARAM &&
            declared_acc->kind != TYPE_UNKNOWN && declared_acc->kind != TYPE_POISON &&
            acc_expected->kind != TYPE_ANY && acc_expected->kind != TYPE_GENERIC_PARAM &&
            acc_expected->kind != TYPE_UNKNOWN && acc_expected->kind != TYPE_POISON &&
            declared_acc->kind != TYPE_FACE && declared_acc->kind != TYPE_ENUM &&
            acc_expected->kind != TYPE_FACE && acc_expected->kind != TYPE_ENUM &&
            !type_is_compatible(declared_acc, acc_expected)) {
            error_add_at_fmt(ERR_TYPE_MISMATCH, line, column, "%s",
                format_type_error_text(
                    "方法 '%s3' 的回调第 1 个参数（累加器）类型不匹配: "
                    "期望能接收 %s1（初始值/元素类型）, 实际 %s2",
                    acc_expected, declared_acc, method_name, NULL, NULL));
        }
        if (need_free && acc_expected) type_free(acc_expected);

        // ★ 2026-12-03（压测）：回调的**返回类型**必须能流回累加器形参 —— 下一次迭代
        //   会把这个返回值当 acc 传回来。此前只查"形参能收初始值"，返回类型完全不看：
        //   `a.reduce(func(int acc, int x) { return "s" }, 0)` 编译全绿，
        //   运行期第二次调用把 string 塞进 int 形参（`_int(acc)` 才炸）✗。
        //   face / enum / any / 泛型判不清的一律跳过（宁漏不误报）。
        TypeInfo* rt = fn->return_type;
        TypeInfo* acc_decl = fn->param_count > 0 ? fn->param_types[0] : NULL;
        if (rt && acc_decl &&
            rt->kind != TYPE_ANY && rt->kind != TYPE_GENERIC_PARAM &&
            rt->kind != TYPE_UNKNOWN && rt->kind != TYPE_POISON &&
            rt->kind != TYPE_FACE && rt->kind != TYPE_ENUM &&
            acc_decl->kind != TYPE_ANY && acc_decl->kind != TYPE_GENERIC_PARAM &&
            acc_decl->kind != TYPE_UNKNOWN && acc_decl->kind != TYPE_POISON &&
            acc_decl->kind != TYPE_FACE && acc_decl->kind != TYPE_ENUM &&
            !type_is_compatible(acc_decl, rt)) {
            error_add_at_fmt(ERR_TYPE_MISMATCH, line, column, "%s",
                format_type_error_text(
                    "方法 'reduce' 的回调返回类型 %s2 要能赋给累加器形参 %s1 —— "
                    "下一次迭代会把这个返回值当累加器传回来",
                    acc_decl, rt, NULL, NULL, NULL));
        }
    }

    for (int k = 0; k < elem_n; k++) {
        int p = elem_pos[k];
        if (p < 0 || p >= fn->param_count) continue;
        TypeInfo* declared = fn->param_types[p];
        if (!declared) continue;
        if (declared->kind == TYPE_ANY || declared->kind == TYPE_GENERIC_PARAM ||
            declared->kind == TYPE_UNKNOWN || declared->kind == TYPE_POISON) continue;
        if (elem_type->kind == TYPE_FACE || elem_type->kind == TYPE_ENUM ||
            declared->kind == TYPE_FACE || declared->kind == TYPE_ENUM) continue;
        if (type_is_compatible(declared, elem_type)) continue;
        char idx_str[16];
        snprintf(idx_str, sizeof(idx_str), "%d", p + 1);
        error_add_at_fmt(ERR_TYPE_MISMATCH, line, column, "%s",
            format_type_error_text(
                "方法 '%s3' 的回调第 %s4 个参数类型不匹配: 期望元素类型 %s1, 实际 %s2"
                "（回调会收到数组元素，按声明的参数类型使用它）",
                elem_type, declared, method_name, idx_str, NULL));
    }

    if (index_pos >= 0 && index_pos < fn->param_count) {
        TypeInfo* declared = fn->param_types[index_pos];
        if (declared && declared->kind != TYPE_ANY &&
            declared->kind != TYPE_GENERIC_PARAM &&
            declared->kind != TYPE_UNKNOWN && declared->kind != TYPE_POISON) {
            TypeInfo index_ti;
            memset(&index_ti, 0, sizeof(index_ti));
            index_ti.kind = TYPE_INT;
            if (!type_is_compatible(&index_ti, declared)) {
                char idx_str[16];
                snprintf(idx_str, sizeof(idx_str), "%d", index_pos + 1);
                error_add_at_fmt(ERR_TYPE_MISMATCH, line, column, "%s",
                    format_type_error_text(
                        "方法 '%s3' 的回调第 %s4 个参数（索引）必须能接收 int, 实际是 %s2",
                        NULL, declared, method_name, idx_str, NULL));
            }
        }
    }

    type_free(fn);
}

// ============================================================================
// 跨模块 struct 方法的实参检查（**唯一实现**）
// ----------------------------------------------------------------------------
// 为什么需要它：方法调用的实参检查在本仓有**两份拷贝**，而且两份犯**同一个**错 ——
//   都去**本编译单元的 root AST** 里找 struct 声明：
//     · visit_expr.inc（AST_CALL 形态）
//     · visit_module.inc（MODULE_CALL 形态 —— 实测 `pa.set(...)` 走的是这条）
//   而跨模块的 struct **不在本文件里** ⇒ struct_def_ast 恒为 NULL ⇒ 整块检查被跳过
//   ⇒ 跨模块方法的实参个数与类型**完全不检查**（而且与是否 use 无关）。
//   实测：`pa.set("oops")`（`set(int v)`）零诊断、exit=0，还照跑打印 `R=oops`；
//   而同文件同写法**会**报「set 第 1 个参数类型不匹配: 期望 int, 实际 string」。
// 数据来源 = semantic_register_struct_from_module 注册的**方法占位符**（key = "Struct::method"）：
//   pcnt = 1 + 参数数、param_types[0] = self、param_types[1+i] = 第 i 个参数 ⇒ 跨模块也拿得到。
// 查"参数过多 / **不足**"与"逐参类型"。不足的判据用占位符的 default_count
//   （v36 起扫描器会记方法默认值，见 semantic_type_utils.c 的 placeholders 构造）：
//   required = 参数总数 - 默认值个数。此前因 default_count 曾在占位符上固定为 0
//   而整块跳过，导致 `s.set()`（跨模块、缺必填参数）编译全绿、运行期形参是 null。
// 泛型参数（TYPE_GENERIC_PARAM，未约束）与 any 一律跳过 ⇒ 不误报。
// 返回：1 = 找到占位符并已按它检查；0 = 没有占位符（无从检查）。
// ★ 2026-12-02（M15 同款收尾）：把方法形参类型里与**接收者泛型实参**对应的类型形参代入。
//   `Box[SongRow]` 调 `put(Array[T] xs)` ⇒ `Array[T]` 代入成 `Array[SongRow]` 再判；
//   返回**独立副本**（调用方 type_free）；没有可代入的形参或参数为 NULL ⇒ 返回 NULL（表示原样用）。
//   ⚠ 代入后仍可能含占位符（接收者自己就是 `Box[T]`、T 未实例化）⇒ 调用方照旧用
//     semantic_type_has_placeholder_param 跳过，不会误报。
static TypeInfo* method_param_substitute_generics(TypeInfo* t, char** names,
                                                  TypeInfo** args, int n,
                                                  char** shadow_names, int shadow_count) {
    if (!t || n <= 0 || !names || !args) return NULL;
    TypeInfo* cur = type_copy(t);
    if (!cur) return NULL;
    int changed = 0;
    for (int i = 0; i < n; i++) {
        if (!names[i] || !args[i]) continue;
        // ★ 2026-12-02（影子）：方法自己声明了同名类型形参 ⇒ 接收者这层不代（方法级优先）
        if (shadow_names && sem_name_in_list(names[i], shadow_names, shadow_count)) continue;
        TypeInfo* next = type_substitute(cur, names[i], args[i]);
        type_free(cur);
        cur = next;
        changed = 1;
    }
    if (!changed) { type_free(cur); return NULL; }
    return cur;
}

// ★ 2026-12-04（压测）：方法自己的类型形参**约束**校验（`func id[U: Named](U x)`）。
//   此前同文件 / 跨模块都只推断返回类型、**不校验约束** ⇒ `s.id(123)` 编译通过，
//   运行期才炸「类型 object 上不存在方法 name」（函数侧 v57 已修，方法侧补齐）。
//   数据来源与调用点无关：constraints/names 由调用方从符号表或本地方法 AST 取；
//   类型实参优先用**显式** `[T]`，否则从实参按形参类型树绑定（裸泛型 + 容器都能绑）。
void semantic_check_method_type_arg_constraints(Semantic* s, char** constraints, char** names,
                                              int count, TypeInfo** param_types,
                                              char** param_generic_names, int self_off,
                                              AstList* args, TypeInfo** explicit_args,
                                              int explicit_n, int line, int column) {
    if (!constraints || count <= 0 || !names) return;
    TypeInfo** binds = (TypeInfo**)calloc((size_t)count, sizeof(TypeInfo*));
    if (!binds) return;
    if (explicit_args && explicit_n > 0) {
        int n = count < explicit_n ? count : explicit_n;
        for (int i = 0; i < n; i++) {
            if (explicit_args[i]) binds[i] = type_copy(explicit_args[i]);
        }
    } else if (args) {
        int lim = (int)args->count;
        for (int i = 0; i < lim; i++) {
            TypeInfo* pt = (param_types && param_types[i + self_off])
                               ? param_types[i + self_off] : NULL;
            TypeInfo* at = infer_expr_type(s, args->items[i]);
            if (!at) continue;
            if (pt) {
                infer_generic_bindings(pt, at, names, binds, count);
            } else if (param_generic_names && param_generic_names[i]) {
                // 裸泛型形参槽位（`func id[U](U x)` 的 param_type_infos 是 NULL）
                for (int gi = 0; gi < count; gi++) {
                    if (names[gi] && strcmp(names[gi], param_generic_names[i]) == 0) {
                        if (!binds[gi]) binds[gi] = type_copy(at);
                        break;
                    }
                }
            }
            type_free(at);
        }
    }
    semantic_check_inferred_type_arg_constraints(s, constraints, count, binds, line, column);
    for (int i = 0; i < count; i++) {
        if (binds[i]) type_free(binds[i]);
    }
    free(binds);
}

int semantic_check_method_args_from_placeholder(Semantic* s, const char* struct_name,
                                                const char* method_name, AstList* args,
                                                int line, int column, TypeInfo* receiver_type,
                                                TypeInfo** explicit_type_args,
                                                int explicit_type_arg_count) {
    if (!s || !struct_name || !method_name || !args) return 0;

    char method_key[BUFFER_MEDIUM];
    snprintf(method_key, sizeof(method_key), "%s::%s", struct_name, method_name);
    Ast* ph = func_table_find(&s->func_table, method_key);
    int arity = args->count;

    // ★ 2026-12-02（v55）：**方法自己**的类型形参名（声明顺序）+ 调用点显式实参 ⇒ 按名代入。
    //   修前符号表只存 `param_generic_names`（每个参数用到哪个泛型名），没有**声明顺序**
    //   ⇒ `u.idf[SongRow](...)` 的 `[SongRow]` 无处可代 ⇒ 形参 `U` 整位跳过、静默通过。
    // ★ 2026-12-02（压测补）：**不再只在"有显式实参"时查** —— 影子判定（方法级同名类型形参
    //   遮蔽 struct 级）与类型实参个数校验都需要它；并补**同文件方法 AST** 的回退来源
    //   （此前只查导入符号表 ⇒ 链式/安全访问调**同文件**泛型方法时 `[SongRow]` 无处可代，
    //   `mkBox().putarr[int](["a"])` 静默通过）。
    char** mp_names = NULL;
    char** mp_constraints = NULL;   // ★ 2026-12-04（v58）：方法自己的类型形参约束名
    int mp_count = 0;
    int declared_tp_count = 0;   // 方法声明的类型形参个数（个数校验用；-1 = 没找到声明）
    int method_decl_found = 0;
    for (int mi = 0; mi < s->imported_module_count; mi++) {
        ImportedModuleInfo* mod = &s->imported_modules[mi];
        if (!mod->sym_table) continue;
        // ① struct 自己声明的方法（名字存成 "Struct::method"）
        ModuleStructSymbol* ss = module_symbol_table_find_struct(mod->sym_table, struct_name);
        if (ss && ss->methods) {
            for (int k = 0; k < ss->method_count; k++) {
                const char* fullname = ss->methods[k].name;
                const char* sep = fullname ? strstr(fullname, "::") : NULL;
                const char* bare = sep ? sep + 2 : fullname;
                if (!bare || strcmp(bare, method_name) != 0) continue;
                method_decl_found = 1;
                if (ss->methods[k].type_param_count > 0 && ss->methods[k].type_param_names) {
                    mp_names = ss->methods[k].type_param_names;
                    mp_constraints = ss->methods[k].type_param_constraints;
                    mp_count = ss->methods[k].type_param_count;
                    declared_tp_count = mp_count;
                }
                break;
            }
        }
        // ② 跨模块 **extend** 登记（扩展方法不在 ss->methods 里，名字存裸名）
        if (!mp_names) {
            ModuleSymbolTable* st = mod->sym_table;
            for (int ei = 0; ei < st->extend_count && !mp_names; ei++) {
                ModuleExtendSymbol* ex = &st->extends[ei];
                if (!ex->type_name || strcmp(ex->type_name, struct_name) != 0) continue;
                for (int k = 0; k < ex->method_count; k++) {
                    const char* nm = ex->methods[k].name;
                    if (!nm || strcmp(nm, method_name) != 0) continue;
                    method_decl_found = 1;
                    if (ex->methods[k].type_param_count > 0 && ex->methods[k].type_param_names) {
                        mp_names = ex->methods[k].type_param_names;
                        mp_constraints = ex->methods[k].type_param_constraints;
                        mp_count = ex->methods[k].type_param_count;
                        declared_tp_count = mp_count;
                    }
                    break;
                }
            }
        }
        if (mp_names) break;
    }
    // 同文件（本编译单元）的方法 AST（含 extend 的 `Struct::method`）
    if (!mp_names && ph && ph->kind == AST_FUNC_DEF &&
        ph->u.func.name && strcmp(ph->u.func.name, method_name) == 0) {
        method_decl_found = 1;
        // ⚠ 只认**方法自己声明**的类型形参 —— `Box[T].get()` 的 [T] 是 struct 注入的，
        //   不算方法泛型（占位 AST 同理，已按注入标记）。
        if (sem_method_own_type_params(ph, &mp_names, &mp_count)) {
            declared_tp_count = mp_count;
            mp_constraints = ph->u.func.type_param_constraints;
        }
    }
    // 类型实参**个数**校验（与自由函数的 "泛型函数 'f' 需要 N 个类型参数" 同一口径）
    if (explicit_type_args && explicit_type_arg_count > 0 && method_decl_found) {
        if (declared_tp_count == 0) {
            error_add_at_fmt(ERR_SEMANTIC, line, column,
                     "方法 '%s' 不是泛型方法，不能写类型参数", method_name);
        } else if (explicit_type_arg_count != declared_tp_count) {
            error_add_at_fmt(ERR_SEMANTIC, line, column,
                     "方法 '%s' 需要 %d 个类型参数，实际写了 %d 个",
                     method_name, declared_tp_count, explicit_type_arg_count);
        }
    }
    if (mp_count > explicit_type_arg_count) mp_count = explicit_type_arg_count;

    // 接收者的泛型实参 + struct 定义里的类型形参名（借指针，不分配）
    char** gp_names = NULL;
    TypeInfo** gp_types = NULL;
    int gp_count = 0;
    if (receiver_type && receiver_type->generic_count > 0 && receiver_type->generic_args) {
        for (int mi = 0; mi < s->imported_module_count; mi++) {
            ImportedModuleInfo* mod = &s->imported_modules[mi];
            if (!mod->sym_table) continue;
            ModuleStructSymbol* ss = module_symbol_table_find_struct(mod->sym_table, struct_name);
            if (ss && ss->type_param_count > 0 && ss->type_param_names &&
                ss->type_param_count == receiver_type->generic_count) {
                gp_names = ss->type_param_names;
                gp_types = receiver_type->generic_args;
                gp_count = ss->type_param_count;
                break;
            }
        }
        // ★ 2026-12-02（压测）：**同文件**的泛型 struct 也要代入（原来只查导入模块 ⇒
        //   `Box[int]? b; b?.put("hello")` 的 `put(T)` 停在 T ⇒ 静默收下 string）。
        if (!gp_names) {
            Symbol* lsym = scope_resolve(s->current, struct_name);
            if (lsym && lsym->struct_type_param_count > 0 && lsym->struct_type_params &&
                lsym->struct_type_param_count == receiver_type->generic_count) {
                gp_names = lsym->struct_type_params;
                gp_types = receiver_type->generic_args;
                gp_count = lsym->struct_type_param_count;
            }
        }
    }

    if (ph && ph->u.func.param_types) {

    int param_count = ph->u.func.pcnt - 1;   // 去掉 self

    if (arity > param_count) {
        error_add_at_fmt(ERR_SEMANTIC, line, column,
                 "方法 '%s' 参数过多: 最多 %d 个, 实际 %d",
                 method_name, param_count, arity);
        return 1;
    }
    // ★ 2026-12-03（压测）：跨模块方法**少传必填实参**此前零诊断（占位符不查不足）：
    //   `s.set()`（`set(int v)`）编译全绿，运行期形参 v 是 null（`x = v` 静默写 null）。
    //   required = 参数总数 - 默认值个数（v36 起占位符已带 default_count）。
    {
        int required = param_count - ph->u.func.default_count;
        if (required < 0) required = 0;
        if (arity < required) {
            error_add_at_fmt(ERR_SEMANTIC, line, column,
                     "方法 '%s' 参数不足: 至少需要 %d 个, 实际 %d",
                     method_name, required, arity);
            return 1;
        }
    }
    // ★ 2026-12-04（压测）：方法自己的类型形参**约束**（`func id[U: Named](U x)`）。
    //   用 declared_tp_count（不因显式实参个数被截断）；显式实参优先，否则从实参绑定。
    semantic_check_method_type_arg_constraints(s, mp_constraints, mp_names, declared_tp_count,
                                      ph->u.func.param_types, NULL, 1,
                                      args, explicit_type_args, explicit_type_arg_count,
                                      line, column);
    // ★ 2026-12-04（压测）：方法自己的类型形参从多个实参推断出矛盾绑定 ⇒ 报错。
    //   ⚠ 用 declared_tp_count（`mp_count` 在没写显式实参时已被上一行截成 0）。
    if (declared_tp_count > 0 && mp_names && explicit_type_arg_count <= 0) {
        char callee_buf[192];
        snprintf(callee_buf, sizeof(callee_buf), "%s.%s", struct_name, method_name);
        semantic_check_method_generic_conflict(s, mp_names, declared_tp_count,
                                               ph->u.func.param_types, NULL,
                                               param_count, 1, args, callee_buf, line, column);
    }

    for (int i = 0; i < arity; i++) {
        TypeInfo* expected_raw = ph->u.func.param_types[i + 1];   // +1 跳过 self
        // ★ 2026-12-02：**裸泛型形参**（`func put(K k, V v)`）不再提前跳过 ——
        //   接收者 `Pair[string, SongRow]` 已给出 K/V 的具体类型，代入后就能判；
        //   只有代入后仍是占位符（接收者自身是 `Pair[K,V]`）才跳过（见下面那条）。
        if (!expected_raw || expected_raw->kind == TYPE_ANY) continue;
        // ★ 2026-12-02（M15 同款）：接收者带泛型实参（`Box[SongRow]`）时把形参里的
        //   `Array[T]` 代入成 `Array[SongRow]` 再判 —— 否则含 T 的位整位跳过，
        //   `b.put([row])`（row 是 Array[string]）编过、运行期才炸。
        TypeInfo* substituted = method_param_substitute_generics(expected_raw, gp_names,
                                                                 gp_types, gp_count,
                                                                 mp_names, mp_count);
        TypeInfo* expected_type = substituted ? substituted : expected_raw;
        // ★ v55：再代入**方法自己的**类型形参（`func idf[U](U x)` 的 U → 调用点 [SongRow]）
        if (mp_count > 0) {
            TypeInfo* sub2 = method_param_substitute_generics(expected_type, mp_names,
                                                              explicit_type_args, mp_count,
                                                              NULL, 0);
            if (sub2) {
                if (substituted) type_free(substituted);
                substituted = sub2;
                expected_type = sub2;
            }
        }
        // ★ v52：代入后仍有未代入的类型形参（接收者自身是 `Box[T]`）⇒ 跳过该位 ——
        //   占位符里的 `T` 占位与真类型比必然误报（与 face 那支 face_param_placeholder_unresolved
        //   同一口径：判不了就不报）✓
        if (semantic_type_has_placeholder_param(expected_type)) {
            if (substituted) type_free(substituted);
            continue;
        }

        // ---- 保守闸门：宁漏不误报（误报会破坏合法代码）----
        // 占位符的参数类型来自扫描器，**聚合类型（struct/face/cstruct/clib）的名字常不全**
        // （实测：`期望 struct`（无名） vs `实际 struct TreeNode`；`期望 face` vs 实现该 face 的
        //  `struct WidgetA`）—— 这类比较会造出一批**假报错**（套件里 7 个用例被误伤）。
        // 故：两边都是聚合类型时，只判"kind 相同 + 名字都齐"；否则（跨 kind 或名字缺失）跳过。
        int exp_agg = (expected_type->kind == TYPE_STRUCT || expected_type->kind == TYPE_FACE ||
                       expected_type->kind == TYPE_CSTRUCT || expected_type->kind == TYPE_CLIB);
        if (exp_agg) {
            TypeInfo* probe_type = infer_expr_type(s, args->items[i]);
            int arg_agg = probe_type && (probe_type->kind == TYPE_STRUCT || probe_type->kind == TYPE_FACE ||
                                         probe_type->kind == TYPE_CSTRUCT || probe_type->kind == TYPE_CLIB);
            // ★ 只在"**两边都是聚合**"时保守：那种情况下名字可能缺失或带模块前缀，比不出来会假报错。
            //   而"一边聚合、一边是基本类型"（如把 1 传给 Pair 参数）是**真**不符，必须报
            //   （第一版闸门把这类也跳过了 ⇒ 判据 ⑦ 实测静默）。
            if (arg_agg) {
                if (probe_type->kind != expected_type->kind ||
                    !expected_type->struct_name || !probe_type->struct_name ||
                    strchr(expected_type->struct_name, '.') || strchr(probe_type->struct_name, '.')) {
                    type_free(probe_type);
                    if (substituted) type_free(substituted);
                    continue;
                }
            }
            if (probe_type) type_free(probe_type);
        }

        TypeInfo* arg_type = infer_expr_type(s, args->items[i]);
        // ★ v52：用**宽松**判据（任一位置是 any 即放行）—— 占位符里的完整类型来自
        //   生产端符号表，而实参类型来自本地 AST 推断（闭包返回常退化成 any）⇒
        //   严格比较会误报合法代码（与模块函数那条同一理由，见 semantic_type_compatible_loose）
        if (arg_type && arg_type->kind != TYPE_ANY &&
            !semantic_type_compatible_loose(expected_type, arg_type)) {
            char idx_str[16];
            snprintf(idx_str, sizeof(idx_str), "%d", i + 1);
            error_add_at_fmt(ERR_SEMANTIC, line, column, "%s",
                format_type_error_text("%s3 第 %s4 个参数类型不匹配: 期望 %s1, 实际 %s2",
                    expected_type, arg_type, method_name, idx_str, NULL));
        } else if (arg_type && arg_type->kind != TYPE_ANY &&
                   semantic_generic_to_concrete(expected_type, arg_type)) {
            // ★ 2026-12-04（压测）：泛型值传进具体形参（跨模块方法·占位符版）——
            //   `func f[T](T x) { s.setVal(x) }`（Sink 在另一个模块）实例化成 string 时
            //   真的把 string 交给 int 形参（静默错值）。
            char gsc_eb[128], gsc_ab[128];
            snprintf(gsc_eb, sizeof(gsc_eb), "%s", type_to_string(expected_type));
            snprintf(gsc_ab, sizeof(gsc_ab), "%s", type_to_string(arg_type));
            warning_add_at_fmt(WARN_GENERIC_TO_CONCRETE, line, column,
                "%s.%s 第 %d 个参数是具体类型 '%s'，实参类型 '%s' 含类型参数 —— "
                "实例化成别的类型时会静默传入不匹配的值；请显式转换",
                struct_name ? struct_name : "?", method_name, i + 1, gsc_eb, gsc_ab);
        }
        if (arg_type) type_free(arg_type);
        if (substituted) type_free(substituted);
    }
        return 1;
    }

    // ---- 没有占位符时（典型：只 `import ... as a`、**没** use ⇒ 谁都没注册占位符）----
    // 直接查**导入模块的符号表**（同一份扫描器数据的源头）。注意 `ModuleStructMethod` **没有
    // `param_struct_names`**（clib 那边有）⇒ 聚合类型参数的 struct 名拿不到，那类一律跳过
    // （保守闸门：宁漏不误报）；C 布局类型也跳过 —— Leno 侧的隐式转换规则这里没重建。
    for (int mi = 0; mi < s->imported_module_count; mi++) {
        ImportedModuleInfo* mod = &s->imported_modules[mi];
        if (!mod->sym_table) continue;
        ModuleStructSymbol* ssym = module_symbol_table_find_struct(mod->sym_table, struct_name);
        if (!ssym) continue;

        for (int k = 0; k < ssym->method_count; k++) {
            const char* full = ssym->methods[k].name;
            const char* sep = full ? strstr(full, "::") : NULL;
            const char* bare = sep ? sep + 2 : full;
            if (!bare || strcmp(bare, method_name) != 0) continue;

            int m_param_count = ssym->methods[k].param_count;
            if (arity > m_param_count) {
                error_add_at_fmt(ERR_SEMANTIC, line, column,
                         "方法 '%s' 参数过多: 最多 %d 个, 实际 %d",
                         method_name, m_param_count, arity);
                return 1;
            }
            // ★ 2026-12-04（压测）：无占位符这条分支此前只查"过多"，**不查"不足"** ⇒
            //   `new m.S(); s.set()`（`set(int v)`）编译全绿，运行期 v 是 null。
            //   占位符那条（`use m.S` → func_table 注册）已查；限定名 `new m.S()` 不注册
            //   占位符、落到这里 ⇒ 两处漏一处。required = 参数总数 - 默认值个数。
            {
                int m_required = m_param_count - ssym->methods[k].default_count;
                if (m_required < 0) m_required = 0;
                if (arity < m_required) {
                    error_add_at_fmt(ERR_SEMANTIC, line, column,
                             "方法 '%s' 参数不足: 至少需要 %d 个, 实际 %d",
                             method_name, m_required, arity);
                    return 1;
                }
            }
            // ★ 2026-12-04（压测）：方法自己的类型形参约束（无占位符这条分支）
            semantic_check_method_type_arg_constraints(s, ssym->methods[k].type_param_constraints,
                                              ssym->methods[k].type_param_names,
                                              ssym->methods[k].type_param_count,
                                              ssym->methods[k].param_type_infos,
                                              ssym->methods[k].param_generic_names, 0,
                                              args, explicit_type_args, explicit_type_arg_count,
                                              line, column);
            // ★ 2026-12-04（压测）：方法自己的类型形参从多个实参推断出矛盾绑定 ⇒ 报错
            if (ssym->methods[k].type_param_count > 0 && ssym->methods[k].type_param_names &&
                explicit_type_arg_count <= 0) {
                char callee_buf[192];
                snprintf(callee_buf, sizeof(callee_buf), "%s.%s", struct_name, method_name);
                semantic_check_method_generic_conflict(s, ssym->methods[k].type_param_names,
                                                       ssym->methods[k].type_param_count,
                                                       ssym->methods[k].param_type_infos,
                                                       ssym->methods[k].param_generic_names,
                                                       m_param_count, 0, args,
                                                       callee_buf, line, column);
            }

            for (int i = 0; i < arity; i++) {
                // ★ v52（M15 第二段）：有**完整**参数类型就按它判（能覆盖 `Array[SongRow]`
                //   的元素类型）—— 下面那条只有裸 Kind + 聚合名，元素/键值类型判不了 ✓
                TypeInfo* full_raw = (ssym->methods[k].param_type_infos)
                                     ? ssym->methods[k].param_type_infos[i] : NULL;
                // ★ 2026-12-02：接收者带泛型实参时先代入 `Array[T]` → `Array[SongRow]`
                TypeInfo* full_sub = method_param_substitute_generics(full_raw, gp_names,
                                                                      gp_types, gp_count,
                                                                      mp_names, mp_count);
                TypeInfo* full = full_sub ? full_sub : full_raw;
                // ★ v55：再代入**方法自己的**类型形参（覆盖 `Array[U]` 这类嵌套形态；
                //   裸 `U x` 的 param_type_infos 为 NULL，走下面 param_generic_names 那支）
                if (mp_count > 0 && full) {
                    TypeInfo* sub2 = method_param_substitute_generics(
                        full, mp_names, explicit_type_args, mp_count, NULL, 0);
                    if (sub2) {
                        if (full_sub) type_free(full_sub);
                        full_sub = sub2;
                        full = sub2;
                    }
                }
                if (full && !semantic_type_has_placeholder_param(full)) {
                    TypeInfo* at = infer_expr_type(s, args->items[i]);
                    if (at && at->kind != TYPE_ANY &&
                        !semantic_type_compatible_loose(full, at)) {
                        char idx_full[16];
                        snprintf(idx_full, sizeof(idx_full), "%d", i + 1);
                        error_add_at_fmt(ERR_SEMANTIC, line, column, "%s",
                            format_type_error_text("%s3 第 %s4 个参数类型不匹配: 期望 %s1, 实际 %s2",
                                full, at, method_name, idx_full, NULL));
                    } else if (at && at->kind != TYPE_ANY &&
                               semantic_generic_to_concrete(full, at)) {
                        // ★ 2026-12-04（压测）：泛型值传进具体形参（跨模块方法·符号表版）
                        char gsc_eb[128], gsc_ab[128];
                        snprintf(gsc_eb, sizeof(gsc_eb), "%s", type_to_string(full));
                        snprintf(gsc_ab, sizeof(gsc_ab), "%s", type_to_string(at));
                        warning_add_at_fmt(WARN_GENERIC_TO_CONCRETE, line, column,
                            "%s.%s 第 %d 个参数是具体类型 '%s'，实参类型 '%s' 含类型参数 —— "
                            "实例化成别的类型时会静默传入不匹配的值；请显式转换",
                            struct_name ? struct_name : "?", method_name, i + 1, gsc_eb, gsc_ab);
                    }
                    if (at) type_free(at);
                    if (full_sub) type_free(full_sub);
                    continue;
                }
                if (full_sub) type_free(full_sub);
                if (!ssym->methods[k].param_types) break;
                TypeKind ek = ssym->methods[k].param_types[i];
                if (ek == TYPE_ANY) continue;
                // ⑯：聚合类型现在带名字了（param_struct_names）⇒ 可以判；只有"聚合类型但没名字"才跳过。
                //    模块限定名（含 '.'）也跳过 —— 期望侧是裸名、实际侧可能是 `a.TreeNode`，
                //    两边字符串不等但其实是同一类型 ⇒ 直接比会假报错。
                char* ek_name = ssym->methods[k].param_struct_names ? ssym->methods[k].param_struct_names[i] : NULL;
                int ek_agg = (ek == TYPE_STRUCT || ek == TYPE_FACE || ek == TYPE_CSTRUCT || ek == TYPE_CLIB);
                if (ek_agg && (!ek_name || strchr(ek_name, '.'))) continue;
                if ((ek >= TYPE_I8 && ek <= TYPE_C_SSIZE) || ek == TYPE_F32 || ek == TYPE_F64 ||
                    ek == TYPE_STR8 || ek == TYPE_STR16) continue;
                if (ssym->methods[k].param_generic_names && ssym->methods[k].param_generic_names[i]) {
                    // ★ 2026-12-02：裸泛型形参 —— 接收者给了具体实参时就按它判
                    const char* pgn = ssym->methods[k].param_generic_names[i];
                    TypeInfo* concrete = NULL;
                    for (int gi = 0; gi < gp_count; gi++) {
                        if (gp_names[gi] && strcmp(gp_names[gi], pgn) == 0) {
                            concrete = gp_types[gi];
                            break;
                        }
                    }
                    // ★ v55：接收者泛型里没有 ⇒ 再看是不是**方法自己的**类型形参
                    //   （`func idf[U](U x)` + 调用点 `[SongRow]`）
                    if (!concrete) {
                        for (int gi = 0; gi < mp_count; gi++) {
                            if (mp_names[gi] && strcmp(mp_names[gi], pgn) == 0) {
                                concrete = explicit_type_args[gi];
                                break;
                            }
                        }
                    }
                    if (concrete && concrete->kind != TYPE_GENERIC_PARAM) {
                        TypeInfo* arg_t = infer_expr_type(s, args->items[i]);
                        if (arg_t && arg_t->kind != TYPE_ANY &&
                            !semantic_type_compatible_loose(concrete, arg_t)) {
                            char idx_g[16];
                            snprintf(idx_g, sizeof(idx_g), "%d", i + 1);
                            error_add_at_fmt(ERR_SEMANTIC, line, column, "%s",
                                format_type_error_text("%s3 第 %s4 个参数类型不匹配: 期望 %s1, 实际 %s2",
                                    concrete, arg_t, method_name, idx_g, NULL));
                        }
                        if (arg_t) type_free(arg_t);
                    }
                    continue;
                }

                TypeInfo* expected_type = type_new(ek);
                if (ek_agg && ek_name) expected_type->struct_name = strdup(ek_name);
                TypeInfo* arg_type = infer_expr_type(s, args->items[i]);
                if (arg_type && arg_type->kind != TYPE_ANY &&
                    !type_is_compatible(expected_type, arg_type)) {
                    char idx_str[16];
                    snprintf(idx_str, sizeof(idx_str), "%d", i + 1);
                    error_add_at_fmt(ERR_SEMANTIC, line, column, "%s",
                        format_type_error_text("%s3 第 %s4 个参数类型不匹配: 期望 %s1, 实际 %s2",
                            expected_type, arg_type, method_name, idx_str, NULL));
                } else if (arg_type && arg_type->kind != TYPE_ANY &&
                           semantic_generic_to_concrete(expected_type, arg_type)) {
                    // ★ 2026-12-04（压测）：泛型值传进具体形参（跨模块方法·裸 Kind 版）
                    char gsc_eb[128], gsc_ab[128];
                    snprintf(gsc_eb, sizeof(gsc_eb), "%s", type_to_string(expected_type));
                    snprintf(gsc_ab, sizeof(gsc_ab), "%s", type_to_string(arg_type));
                    warning_add_at_fmt(WARN_GENERIC_TO_CONCRETE, line, column,
                        "%s.%s 第 %d 个参数是具体类型 '%s'，实参类型 '%s' 含类型参数 —— "
                        "实例化成别的类型时会静默传入不匹配的值；请显式转换",
                        struct_name ? struct_name : "?", method_name, i + 1, gsc_eb, gsc_ab);
                }
                if (arg_type) type_free(arg_type);
                type_free(expected_type);
            }
            return 1;
        }
    }
    return 0;
}

// ============================================================================
// face 方法的实参检查（唯一实现）
// ----------------------------------------------------------------------------
// 位置由来（2026-09-18 打点定位，不靠猜）：`an.feed("oops")` 走的是 visit_module.inc 的
//   MODULE_CALL 那条路，且实测 `is_struct_method == 1`（`obj_kind == 14 == TYPE_FACE`）——
//   ⇒ 它被带进 struct 那套逻辑（按 "Animal::feed" 找占位符 ⇒ 找不到 ⇒ **整块跳过**）⇒
//   实参个数/类型全不检查（同文件也静默）。
// 数据来源：
//   · 同文件：**解析器的 face AST 有 `method_param_types`** ⇒ 可判逐参类型；
//   · 跨模块：`ModuleFaceMethodSymbol` 现在有 `param_types` / `param_struct_names`（⑰-2 补的，
//     同一次 `.lenosymc` bump：v27 → v28）⇒ 类型也判得动；旧缓存里没有这段 ⇒ 只判个数。
// 返回：1 = 找到该 face 并已判；0 = 没有该 face 的信息。
// 该类型是不是 face 声明的某个类型形参的**占位**（如 `T` 被解析成 TYPE_STRUCT "T"）？
//   v3.2.8：用于"代入不了就跳过"的判断 —— 与 struct 方法那支的 is_generic 特判同款
//   （宁漏不误报：判不了就不要报"类型不匹配"）。
static int face_param_placeholder_unresolved(TypeInfo* t, char** type_params, int type_param_count) {
    if (!t || t->kind != TYPE_STRUCT || !t->struct_name || !type_params) return 0;
    for (int i = 0; i < type_param_count; i++) {
        if (type_params[i] && strcmp(type_params[i], t->struct_name) == 0) return 1;
    }
    return 0;
}

int semantic_check_face_method_args(Semantic* s, const char* face_name, const char* method_name,
                                    AstList* args, int line, int column, TypeInfo* obj_type) {
    if (!s || !face_name || !method_name || !args) return 0;
    int arity = args->count;

    // ① 同文件：face AST 里有每个方法的参数个数与类型
    if (s->root && s->root->kind == AST_BLOCK) {
        for (int i = 0; i < s->root->u.block.count; i++) {
            Ast* stmt = s->root->u.block.items[i];
            if (stmt->kind != AST_FACE_DEF || !stmt->u.face_def.name ||
                strcmp(stmt->u.face_def.name, face_name) != 0) continue;
            for (int j = 0; j < stmt->u.face_def.method_count; j++) {
                if (!stmt->u.face_def.method_names || !stmt->u.face_def.method_names[j]) continue;
                if (strcmp(stmt->u.face_def.method_names[j], method_name) != 0) continue;
                int pc = stmt->u.face_def.method_param_counts ? stmt->u.face_def.method_param_counts[j] : -1;
                if (pc >= 0 && arity > pc) {
                    error_add_at_fmt(ERR_SEMANTIC, line, column,
                             "方法 '%s' 参数过多: 最多 %d 个, 实际 %d",
                             method_name, pc, arity);
                    return 1;
                }
                // ★ 2026-12-03（压测）：**少传**此前零诊断 —— face 方法声明不支持默认值
                //   ⇒ param_count 就是必填数。缺参会把 self / 错位槽当成实参传进去
                //   （实测 `f.run()`（run(int x)）竟然返回接收者对象、静态却标成 int）。
                if (pc >= 0 && arity < pc) {
                    error_add_at_fmt(ERR_SEMANTIC, line, column,
                             "方法 '%s' 参数不足: 至少需要 %d 个, 实际 %d",
                             method_name, pc, arity);
                    return 1;
                }
                TypeInfo*** pts = stmt->u.face_def.method_param_types;
                if (!pts || !pts[j]) return 1;
                for (int ai = 0; ai < arity; ai++) {
                    TypeInfo* expected_type = pts[j][ai];
                    if (!expected_type || expected_type->kind == TYPE_ANY) continue;
                    // ★ v3.2.8：泛型 face 的**类型实参**要先代入方法形参里的占位符。
                    //   实测误报：`face Comparable[T] { func compareTo(T other): int }` +
                    //   `Comparable[int] a = ...` ⇒ `a.compareTo(5)` 报
                    //   「compareTo 第 1 个参数类型不匹配: 期望 struct T, 实际 int」——
                    //   `T` 在 face AST 里被解析成 **TYPE_STRUCT 占位**（struct_name="T"），
                    //   而这里原先**只跳过 TYPE_GENERIC_PARAM** ⇒ 占位被当成真类型比对。
                    //   ★ 2026-10-03 产生端根治后：AST 路径只产生 TYPE_GENERIC_PARAM ✓ ⇒ 下面的
                    //     占位兜底只用于**跨模块缓存 / 外部符号表**里的旧内容 ✓
                    //   代入源 = **接收者的类型实参**（`Comparable[int]` 的 [int]），与 face 声明的
                    //   形参**按位置**对应（`Comparable[T]` ⇒ generic_args[0] ↔ T）。
                    TypeInfo* expected_owned = NULL;
                    if (obj_type && obj_type->generic_count > 0 && obj_type->generic_args &&
                        stmt->u.face_def.type_param_count > 0 && stmt->u.face_def.type_params) {
                        expected_owned = type_copy(expected_type);
                        int gp_n = stmt->u.face_def.type_param_count < obj_type->generic_count
                                   ? stmt->u.face_def.type_param_count : obj_type->generic_count;
                        for (int gi = 0; gi < gp_n; gi++) {
                            if (!stmt->u.face_def.type_params[gi] || !obj_type->generic_args[gi]) continue;
                            TypeInfo* sub = semantic_substitute_generic_param(expected_owned,
                                stmt->u.face_def.type_params[gi], obj_type->generic_args[gi]);
                            type_free(expected_owned);
                            expected_owned = sub;
                        }
                        expected_type = expected_owned;
                    }
                    // 代入后仍是占位（TYPE_GENERIC_PARAM，或未代入的"形参名" TYPE_STRUCT 占位）
                    // ⇒ 判不了，宁漏不误报
                    if (expected_type->kind == TYPE_GENERIC_PARAM ||
                        face_param_placeholder_unresolved(expected_type, stmt->u.face_def.type_params,
                                                          stmt->u.face_def.type_param_count)) {
                        if (expected_owned) type_free(expected_owned);
                        continue;
                    }
                    TypeInfo* arg_type = infer_expr_type(s, args->items[ai]);
                    if (!arg_type || arg_type->kind == TYPE_ANY) {
                        if (arg_type) type_free(arg_type);
                        if (expected_owned) type_free(expected_owned);
                        continue;
                    }
                    // 聚合类型保守（与 struct 那支同规矩：kind 不同 / 名字缺 / 含模块限定名 ⇒ 不判）
                    int exp_agg = (expected_type->kind == TYPE_STRUCT || expected_type->kind == TYPE_FACE ||
                                   expected_type->kind == TYPE_CSTRUCT || expected_type->kind == TYPE_CLIB);
                    int arg_agg = (arg_type->kind == TYPE_STRUCT || arg_type->kind == TYPE_FACE ||
                                   arg_type->kind == TYPE_CSTRUCT || arg_type->kind == TYPE_CLIB);
                    if (exp_agg && arg_agg &&
                        (expected_type->kind != arg_type->kind ||
                         !expected_type->struct_name || !arg_type->struct_name ||
                         strchr(expected_type->struct_name, '.') || strchr(arg_type->struct_name, '.'))) {
                        type_free(arg_type);
                        if (expected_owned) type_free(expected_owned);
                        continue;
                    }
                    if (!type_is_compatible(expected_type, arg_type)) {
                        char idx_str[16];
                        snprintf(idx_str, sizeof(idx_str), "%d", ai + 1);
                        error_add_at_fmt(ERR_SEMANTIC, line, column, "%s",
                            format_type_error_text("%s3 第 %s4 个参数类型不匹配: 期望 %s1, 实际 %s2",
                                expected_type, arg_type, method_name, idx_str, NULL));
                    }
                    type_free(arg_type);
                    if (expected_owned) type_free(expected_owned);
                }
                return 1;
            }
            return 0;
        }
    }

    // ② 跨模块：模块符号表里的 face 方法符号
    //    ⑰-2 之前它只有 param_count ⇒ 只判"参数过多"；现在扫描器补上了 param_types /
    //    param_struct_names（同样一次 `.lenosymc` bump，v27 → v28）⇒ 类型也判得动了。
    for (int i = 0; i < s->imported_module_count; i++) {
        ImportedModuleInfo* m = &s->imported_modules[i];
        if (!m->sym_table) continue;
        ModuleFaceSymbol* fs = module_symbol_table_find_face(m->sym_table, face_name);
        if (!fs) continue;
        for (int fi = 0; fi < fs->method_count; fi++) {
            if (!fs->methods[fi].name || strcmp(fs->methods[fi].name, method_name) != 0) continue;
            if (arity > fs->methods[fi].param_count) {
                error_add_at_fmt(ERR_SEMANTIC, line, column,
                         "方法 '%s' 参数过多: 最多 %d 个, 实际 %d",
                         method_name, fs->methods[fi].param_count, arity);
                return 1;
            }
            // ★ 2026-12-03（压测）：跨模块 face 方法同样补「少传」（face 无默认值）。
            if (arity < fs->methods[fi].param_count) {
                error_add_at_fmt(ERR_SEMANTIC, line, column,
                         "方法 '%s' 参数不足: 至少需要 %d 个, 实际 %d",
                         method_name, fs->methods[fi].param_count, arity);
                return 1;
            }
            if (!fs->methods[fi].param_types) return 1;   // 旧缓存/未记录 ⇒ 只判个数
            for (int ai = 0; ai < arity; ai++) {
                // ★ 2026-12-02（v53，M15 第三段）：有**完整**参数类型就按它判 ——
                //   下面那条只有裸 Kind + 聚合名，`Array[SongRow]` 的元素类型判不了 ⇒ 整类跳过 ✗
                //   带未代入类型形参（`Array[T]`）的位仍走下面（`has_placeholder` 已挡在这里）
                TypeInfo* full = (fs->methods[fi].param_type_infos)
                                     ? fs->methods[fi].param_type_infos[ai] : NULL;
                if (full && !semantic_type_has_placeholder_param(full)) {
                    TypeInfo* at = infer_expr_type(s, args->items[ai]);
                    if (at && at->kind != TYPE_ANY &&
                        !semantic_type_compatible_loose(full, at)) {
                        char idx_full[16];
                        snprintf(idx_full, sizeof(idx_full), "%d", ai + 1);
                        error_add_at_fmt(ERR_SEMANTIC, line, column, "%s",
                            format_type_error_text("%s3 第 %s4 个参数类型不匹配: 期望 %s1, 实际 %s2",
                                full, at, method_name, idx_full, NULL));
                    }
                    if (at) type_free(at);
                    continue;
                }
                TypeKind ek = fs->methods[fi].param_types[ai];
                if (ek == TYPE_ANY || ek == TYPE_UNKNOWN) continue;
                // C 布局类型：Leno 侧的隐式转换规则不在此重建 ⇒ 跳过（宁漏不误报）
                if ((ek >= TYPE_I8 && ek <= TYPE_C_SSIZE) || ek == TYPE_F32 || ek == TYPE_F64 ||
                    ek == TYPE_STR8 || ek == TYPE_STR16) continue;
                char* ek_name = (fs->methods[fi].param_struct_names)
                                ? fs->methods[fi].param_struct_names[ai] : NULL;
                int exp_agg = (ek == TYPE_STRUCT || ek == TYPE_FACE ||
                               ek == TYPE_CSTRUCT || ek == TYPE_CLIB);
                // 聚合类型但名字缺/含模块限定名 ⇒ 判不准，跳过
                if (exp_agg && (!ek_name || strchr(ek_name, '.'))) continue;

                TypeInfo* expected_type = type_new(ek);
                if (exp_agg && ek_name) expected_type->struct_name = strdup(ek_name);
                TypeInfo* arg_type = infer_expr_type(s, args->items[ai]);
                if (arg_type && arg_type->kind != TYPE_ANY) {
                    int arg_agg = (arg_type->kind == TYPE_STRUCT || arg_type->kind == TYPE_FACE ||
                                   arg_type->kind == TYPE_CSTRUCT || arg_type->kind == TYPE_CLIB);
                    int skip = 0;
                    if (exp_agg && arg_agg &&
                        (arg_type->kind != expected_type->kind ||
                         !arg_type->struct_name || strchr(arg_type->struct_name, '.'))) {
                        skip = 1;   // 两边都是聚合：保守（与同文件那支同规矩）
                    }
                    // 宽松判据（任一位置是 any 即放行）：实参侧推断常退化（闭包返回 any）
                    if (!skip && !semantic_type_compatible_loose(expected_type, arg_type)) {
                        char idx_str[16];
                        snprintf(idx_str, sizeof(idx_str), "%d", ai + 1);
                        error_add_at_fmt(ERR_SEMANTIC, line, column, "%s",
                            format_type_error_text("%s3 第 %s4 个参数类型不匹配: 期望 %s1, 实际 %s2",
                                expected_type, arg_type, method_name, idx_str, NULL));
                    }
                }
                if (arg_type) type_free(arg_type);
                type_free(expected_type);
            }
            return 1;
        }
    }
    return 0;
}

// 检查方法名是否是数组元素修改方法
// 返回：1 = 是，0 = 否
int type_utils_is_array_element_mutator(const char* method_name) {
    return (strcmp(method_name, "add") == 0 ||
            strcmp(method_name, "insert") == 0 ||
            strcmp(method_name, "pop") == 0 ||
            strcmp(method_name, "remove") == 0 ||
            strcmp(method_name, "clear") == 0 ||
            strcmp(method_name, "reverse") == 0 ||
            strcmp(method_name, "sort") == 0);
}

// 获取数组元素修改方法中，元素参数的位置
// 参数：
//   method_name - 方法名
//   is_module_call - 是否是模块调用（arrays.add）还是实例调用（arr.add）
// 返回：元素参数的索引，-1 表示不是元素修改方法
int type_utils_get_array_element_param_index(const char* method_name, int is_module_call) {
    if (strcmp(method_name, "add") == 0) {
        // add(arr, value) 或 arr.add(value)
        // value 是最后一个参数
        return is_module_call ? 1 : 0;
    }
    if (strcmp(method_name, "insert") == 0) {
        // insert(arr, index, value) 或 arr.insert(index, value)
        // value 是最后一个参数
        return is_module_call ? 2 : 1;
    }
    return -1;
}

// 尝试更新空数组的元素类型
// 当向 Array（元素类型未指定）添加第一个具体类型元素时，更新数组类型
// 注意：Array[any]（明确指定为 any）不会更新，保持 any 类型
//
// 参数：
//   s - 语义分析器
//   arr_sym - 数组变量符号
//   elem_type - 要设置的元素类型
// 返回：
//   1 = 更新了类型，0 = 未更新（数组已有具体类型或不是数组）
int type_utils_try_update_array_element_type(Symbol* arr_sym, TypeInfo* elem_type) {
    if (!arr_sym || !arr_sym->type || arr_sym->type->kind != TYPE_ARRAY) {
        return 0;
    }
    
    TypeInfo* current_elem = arr_sym->type->element_type;
    
    // 只有当前元素类型为空（未指定）时才更新
    // Array[any]（明确指定为 any）保持 any 类型，不更新
    if (!current_elem) {
        if (elem_type && elem_type->kind != TYPE_ANY) {
            arr_sym->type->element_type = type_copy(elem_type);
            return 1;
        }
    }
    
    return 0;
}

// 尝试更新嵌套数组的元素类型（递归版本）
// 用于 arr[0].add(1)、arr[0][0].add(1) 等任意层级嵌套情况
//
// 参数：
//   arr_sym - 外层数组变量符号
//   depth - 嵌套深度（arr[0] 是 1，arr[0][0] 是 2）
//   elem_type - 要设置的最内层元素类型
// 返回：
//   1 = 更新了类型，0 = 未更新
static int type_utils_try_update_nested_array_element_type_recursive(Symbol* arr_sym, int depth, TypeInfo* elem_type) {
    if (!arr_sym || !arr_sym->type || arr_sym->type->kind != TYPE_ARRAY) {
        return 0;
    }
    
    TypeInfo* current_type = arr_sym->type;
    
    // 根据深度逐层进入嵌套数组类型
    for (int i = 0; i < depth; i++) {
        if (!current_type->element_type || current_type->element_type->kind != TYPE_ARRAY) {
            return 0;
        }
        current_type = current_type->element_type;
    }
    
    // 现在 current_type 是最内层的数组类型，更新其元素类型
    TypeInfo* inner_elem = current_type->element_type;
    if (!inner_elem || inner_elem->kind == TYPE_ANY) {
        if (elem_type && elem_type->kind != TYPE_ANY) {
            if (current_type->element_type) {
                type_free(current_type->element_type);
            }
            current_type->element_type = type_copy(elem_type);
            return 1;
        }
    }
    
    return 0;
}

// 计算索引表达式的嵌套深度
// arr[0] -> 1, arr[0][0] -> 2, arr[0][0][0] -> 3
static int type_utils_get_index_depth(Ast* ast) {
    if (!ast || ast->kind != AST_INDEX) {
        return 0;
    }
    
    // 递归计算深度
    // 如果 obj 也是索引表达式，继续深入
    int parent_depth = type_utils_get_index_depth(ast->u.index.obj);
    
    // 检查当前索引是否是整数（数组访问）还是字符串（方法名）
    // 对于 arr[0][0].add() 这种情况，我们只计算整数索引
    if (ast->u.index.index && ast->u.index.index->kind == AST_NUM) {
        return parent_depth + 1;
    }
    
    return parent_depth;
}

// 尝试更新嵌套数组的元素类型（对外接口）
// 用于 arr[0].add(1) 这种情况，自动计算嵌套深度
//
// 参数：
//   arr_sym - 外层数组变量符号
//   index_ast - 索引表达式 AST（用于计算嵌套深度）
//   elem_type - 要设置的内部元素类型
// 返回：
//   1 = 更新了类型，0 = 未更新
int type_utils_try_update_nested_array_element_type_ex(Symbol* arr_sym, Ast* index_ast, TypeInfo* elem_type) {
    int depth = type_utils_get_index_depth(index_ast);
    if (depth <= 0) {
        return 0;
    }
    return type_utils_try_update_nested_array_element_type_recursive(arr_sym, depth, elem_type);
}

// 旧的接口，保持兼容性（只处理一层嵌套）
int type_utils_try_update_nested_array_element_type(Symbol* arr_sym, TypeInfo* elem_type) {
    return type_utils_try_update_nested_array_element_type_recursive(arr_sym, 1, elem_type);
}

// 从 AST 节点解析变量符号
// 支持：AST_VAR（变量名）、AST_INDEX（数组索引，返回数组变量）
// 返回：符号指针，未找到返回 NULL
Symbol* type_utils_resolve_var_symbol(Semantic* s, Ast* ast) {
    if (!ast) return NULL;
    
    if (ast->kind == AST_VAR) {
        return scope_resolve(s->current, ast->u.var.name);
    }
    
    // 对于索引表达式 arr[0]，返回 arr 的符号
    if (ast->kind == AST_INDEX) {
        return type_utils_resolve_var_symbol(s, ast->u.index.obj);
    }
    
    return NULL;
}

// ============================================================================
// 字典类型检查工具函数
// ============================================================================

// 检查方法名是否是字典元素修改方法
// 返回：1 = 是，0 = 否
int type_utils_is_dict_element_mutator(const char* method_name) {
    return (strcmp(method_name, "set") == 0 ||
            strcmp(method_name, "remove") == 0 ||
            strcmp(method_name, "clear") == 0);
}



// 获取字典元素修改方法中，元素参数的位置
// 参数：
//   method_name - 方法名
// 返回：元素参数的索引，-1 表示不是元素修改方法
int type_utils_get_dict_element_param_index(const char* method_name) {
    if (strcmp(method_name, "set") == 0) {
        // set(key, value) - value 是第2个参数，索引1
        return 1;
    }
    return -1;
}

// 尝试更新空字典的值类型
// 当向 Dict（值类型未指定）添加第一个具体类型值时，更新字典值类型
// 注意：Dict[string, any]（明确指定为 any）保持 any 类型
//
// 参数：
//   dict_sym - 字典变量符号
//   value_type - 要设置的值类型
//   line/column - 本次写入的位置（2026-10-14 加）⇒ 成功"锁定"时记到 Symbol 上 ✓
// 返回：
//   1 = 更新了类型，0 = 未更新（字典已有具体类型或不是字典）
int type_utils_try_update_dict_value_type(Symbol* dict_sym, TypeInfo* value_type, int line, int column) {
    if (!dict_sym || !dict_sym->type || dict_sym->type->kind != TYPE_DICT) {
        return 0;
    }
    
    TypeInfo* current_value = dict_sym->type->value_type;
    
    // 只有当前值类型为空（未指定）时才更新
    // Dict[string, any]（明确指定为 any）保持 any 类型，不更新
    if (!current_value) {
        if (value_type && value_type->kind != TYPE_ANY) {
            dict_sym->type->value_type = type_copy(value_type);
            // ★ 2026-10-14：记下"锁定点" ⇒ 之后在这个变量上写别的类型时，
            //   报错能回溯指到**这里**，而不是让用户对着第二处 set 发懵 ✓
            //   （背景与最小复现见 leno_vm.h 的 Symbol.dict_value_lock_* 注释）
            dict_sym->dict_value_lock_line = line;
            dict_sym->dict_value_lock_column = column;
            return 1;
        }
    }

    return 0;
}

// 「字典值类型被锁定」的回溯提示（2026-10-14）
//   为什么需要：元素类型是在**第一次写入**时被静默定死的（见上），而类型不匹配的报错
//   落在**第二处**，字面完全不提"是谁定的" ✗（实录：写 LenoWordBuddy 时对着
//   「参数 2 期望 'string'，但传入 'bool'」查不出所以然 —— 真正的源头在 20 行之前的
//   一个 `var out = mk()`（mk 返回裸 Dict）+ 第一次 `set` 上 ✓）。
//   这里把锁定点（行/列）附到消息尾部。
//   ⚠ 只在**报错路径**调用（不进热路径 ✓）；符号不是字典 / 没锁过 ⇒ 原样不动 ✓。
//   ⚠ msg 是调用方的栈缓冲（BUFFER_MEDIUM）⇒ 只做"够不够长"的判断，不做任何分配 ✓
// ★ 2026-10-14：改为**返回串**（单一原则）——
//   原来它是「往调用方的 msg 缓冲尾部追加」⇒ 调用点必须先 `char msg[..]` + snprintf +
//   再 append（6~8 处样板 ✗，尺寸还散在各处）。
//   现在返回一段能直接当 `%s` 用的文本（**无锁定时是空串** ⇒ 拼上去无影响 ✓）：
//     error_add_at_fmt(ERR_SEMANTIC, line, col, "%s%s",
//                      format_detailed_type_error_text(...), type_utils_dict_lock_hint(sym));
//   ⚠ 返回**静态缓冲**（一次调用有效 ✓，与 format_*_text 同口径 ✓）。
//   ⚠ 尺寸用 `BUFFER_MSG` ✓ ⇒ 文案可以写全（上一版为适配调用方的 256 缓冲硬压到 140 字节 ✗）。
const char* type_utils_dict_lock_hint(Symbol* dict_sym) {
    static char hint[BUFFER_MSG];
    hint[0] = '\0';
    if (!dict_sym) return hint;
    if (!dict_sym->type || dict_sym->type->kind != TYPE_DICT) return hint;
    if (dict_sym->dict_value_lock_line <= 0) return hint;

    snprintf(hint, sizeof(hint),
        "\n提示：'%s' 的元素类型 '%s' 是**第 %d 行第 %d 列**那次写入定下的 —— "
        "裸 Dict 的元素类型会被**第一次写入**定死（之后写别的类型就报这条）；"
        "要同时装多种类型，把接收者声明成 `Dict[..., any]` ✓",
        dict_sym->name ? dict_sym->name : "?",
        dict_sym->type->value_type ? type_to_string(dict_sym->type->value_type) : "?",
        dict_sym->dict_value_lock_line, dict_sym->dict_value_lock_column);
    return hint;
}

// ============================================================================
// 安全格式化类型错误信息（避免 type_to_string 缓冲区覆盖）
// ============================================================================

// 安全格式化类型错误信息
// 参数：
//   buf - 输出缓冲区
//   buf_size - 缓冲区大小
//   fmt - 格式字符串，支持 %s 占位符（会被替换为 type1/type2/str1/str2）
//   type1, type2 - 要格式化的类型（可为 NULL）
//   str1, str2 - 额外的字符串参数（可为 NULL）
// ★ 2026-10-15：**buf 版收为本文件内部实现**（对外只有 `format_type_error_text` ✓）——
//   理由同下面那对 `format_detailed_type_error*`：调用点已全走统一入口 ✗
static void format_type_error(char* buf, size_t buf_size, const char* fmt,
                       TypeInfo* type1, TypeInfo* type2,
                       const char* str1, const char* str2, const char* str3) {
    char type1_buf[128] = "";
    char type2_buf[128] = "";

    // 先保存 type1 的字符串表示
    if (type1) {
        const char* type1_str = type_to_string(type1);
        strncpy(type1_buf, type1_str, sizeof(type1_buf) - 1);
        type1_buf[sizeof(type1_buf) - 1] = '\0';
    }

    // 再获取 type2 的字符串表示（避免覆盖 type1 的缓冲区）
    if (type2) {
        const char* type2_str = type_to_string(type2);
        strncpy(type2_buf, type2_str, sizeof(type2_buf) - 1);
        type2_buf[sizeof(type2_buf) - 1] = '\0';
    }

    // 使用 snprintf 格式化输出
    // 简单的占位符替换：%s1 -> type1_buf, %s2 -> type2_buf, %s3 -> str1, %s4 -> str2
    const char* p = fmt;
    size_t offset = 0;
    buf[0] = '\0';

    while (*p && offset < buf_size - 1) {
        if (*p == '%' && *(p + 1) == 's') {
            // 检查是否有数字后缀
            if (*(p + 2) == '1') {
                // %s1 -> type1_buf
                size_t len = strlen(type1_buf);
                if (offset + len < buf_size - 1) {
                    memcpy(buf + offset, type1_buf, len);
                    offset += len;
                }
                p += 3;
            } else if (*(p + 2) == '2') {
                // %s2 -> type2_buf
                size_t len = strlen(type2_buf);
                if (offset + len < buf_size - 1) {
                    memcpy(buf + offset, type2_buf, len);
                    offset += len;
                }
                p += 3;
            } else if (*(p + 2) == '3') {
                // %s3 -> str1
                if (str1) {
                    size_t len = strlen(str1);
                    if (offset + len < buf_size - 1) {
                        memcpy(buf + offset, str1, len);
                        offset += len;
                    }
                }
                p += 3;
            } else if (*(p + 2) == '4') {
                // %s4 -> str2
                if (str2) {
                    size_t len = strlen(str2);
                    if (offset + len < buf_size - 1) {
                        memcpy(buf + offset, str2, len);
                        offset += len;
                    }
                }
                p += 3;
            } else if (*(p + 2) == '5') {
                // ★ 2026-10-15：%s5 -> str3（第 5 槽，供\"clib 参数检查\"那条用 ——
                //   它要 5 个替换位：期望/实际两个类型 + 结构名 + 方法名 + 参数序号 ✓
                //   有了这一槽，那两处调用点就不必\"先出模板、再 snprintf 填 %d\"了 ✓）
                if (str3) {
                    size_t len = strlen(str3);
                    if (offset + len < buf_size - 1) {
                        memcpy(buf + offset, str3, len);
                        offset += len;
                    }
                }
                p += 3;
            } else {
                // 普通的 %s，使用 type1_buf
                size_t len = strlen(type1_buf);
                if (offset + len < buf_size - 1) {
                    memcpy(buf + offset, type1_buf, len);
                    offset += len;
                }
                p += 2;
            }
        } else {
            buf[offset++] = *p++;
        }
    }
    buf[offset] = '\0';
}

// ============================================================================
// 生成详细的类型错误提示（包含转换建议）
// ============================================================================

// 获取类型转换建议
// 根据期望类型和实际类型，返回转换建议字符串
// 简单编辑距离（Levenshtein），用于拼写建议
static int levenshtein(const char* a, const char* b) {
    int la = (int)strlen(a), lb = (int)strlen(b);
    if (la > 50 || lb > 50) return 999;
    int d[51][51];
    for (int i = 0; i <= la; i++) d[i][0] = i;
    for (int j = 0; j <= lb; j++) d[0][j] = j;
    for (int i = 1; i <= la; i++)
        for (int j = 1; j <= lb; j++)
            d[i][j] = (a[i-1] == b[j-1]) ? d[i-1][j-1]
                     : 1 + ((d[i-1][j] < d[i][j-1]) ?
                        (d[i-1][j] < d[i-1][j-1] ? d[i-1][j] : d[i-1][j-1]) :
                        (d[i][j-1] < d[i-1][j-1] ? d[i][j-1] : d[i-1][j-1]));
    return d[la][lb];
}

// ============================================================================
// 大小写不敏感比较的跨平台封装
// ----------------------------------------------------------------------------
// `_stricmp` 是 MSVC / MinGW 专有的：MinGW 里有，所以 Windows 本地构建一直正常；
// glibc 与 macOS 的 libSystem 都不提供它（POSIX 对应物是 `strcasecmp`，声明在
// <strings.h>）。后果是同一份源码在 CI 上：Linux 链接报
//   undefined reference to `_stricmp'
// macOS 编译报
//   error: call to undeclared function '_stricmp'
// 差异收在这一处，调用点保持可读。
// ============================================================================
#ifndef _WIN32
#include <strings.h>   // strcasecmp
#endif

static int leno_stricmp(const char* a, const char* b) {
#ifdef _WIN32
    return _stricmp(a, b);
#else
    return strcasecmp(a, b);
#endif
}

// G2: Python 习惯的大写首字面量（True/False/Null）——true/false/null 是关键字
// 不在任何符号表，符号表扫描给不出候选；大小写不敏感比对直接给出写法提示。
// 命中且大小写不一致时返回提示串，否则返回空串。
static const char* literal_case_hint(const char* name) {
    static char hint[128];
    hint[0] = '\0';
    if (!name || !name[0]) return hint;
    static const char* literal_keywords[] = {"true", "false", "null"};
    for (int i = 0; i < 3; i++) {
        if (leno_stricmp(name, literal_keywords[i]) == 0 && strcmp(name, literal_keywords[i]) != 0) {
            snprintf(hint, sizeof(hint),
                     "\n  提示: 字面量写法是小写 '%s'（Leno 大小写敏感）", literal_keywords[i]);
            return hint;
        }
    }
    return hint;
}

// 在当前作用域查找最相似的变量名，返回提示字符串（静态缓冲区）
const char* get_similar_name_hint(Scope* scope, const char* name) {
    static char hint[256];
    hint[0] = '\0';
    if (!scope || !name || !name[0]) return hint;

    // G2: 大写首字面量优先提示（True/False/Null → true/false/null）
    {
        const char* kw = literal_case_hint(name);
        if (kw[0]) return kw;
    }

    // ★ M3（2026-10-11，见 LenoDocsSrc/site/语言摩擦与隐式契约清单.html）：`this` 是**最常见的顺手词**
    //   （C++/Java/C# 习惯 ✓），而 Leno 的实例自引用叫 **`self`** ⇒ 专门给一条提示 ✓。
    //   必须放在"相似名搜索"**之前** ✗：`this` 与作用域里任何变量都不像（编辑距离 ≥3）
    //   ⇒ 走相似名那条路永远给不出提示 ✓（实测：方法里写 `return this` 只报
    //   "未定义的变量: this"、一个字不提 self ✗ —— 与"contains() 提示 has()"同类的洞 ✓）。
    //   顺带把**大小写写错**的 `Self`/`SELF` 也收进来（同一个洞的另一种踩法 ✓）。
    if (strcmp(name, "this") == 0 || strcmp(name, "This") == 0 || strcmp(name, "THIS") == 0) {
        snprintf(hint, sizeof(hint),
                 "\n  提示: Leno 里没有 `this` 这个关键字 —— 方法内的实例自引用写 **`self`** ✓"
                 "（把 `this.x` 改成 `self.x` ✓；`return self` 也合法，返回的就是该对象本身 ✓）");
        return hint;
    }
    if (strcmp(name, "Self") == 0 || strcmp(name, "SELF") == 0) {
        snprintf(hint, sizeof(hint),
                 "\n  提示: 实例自引用要写**小写** `self` ✓（大小写敏感 ⇒ `%s` 是未定义的名字 ✗）",
                 name);
        return hint;
    }

    // ★ 2026-11-07：其它语言的"空值"写法 ⇒ 指向 Leno 的 `null`
    //   （此前只报「未定义的变量: nil」，看不出"该写 null" ✗）
    if (strcmp(name, "nil") == 0 || strcmp(name, "Nil") == 0 || strcmp(name, "NIL") == 0 ||
        strcmp(name, "None") == 0 || strcmp(name, "undefined") == 0 ||
        strcmp(name, "nullptr") == 0 || strcmp(name, "NULL") == 0) {
        snprintf(hint, sizeof(hint),
                 "\n  提示: Leno 的空值字面量是 **`null`** ✓（没有 nil / None / undefined）"
                 " —— 把 `%s` 改成 `null` ✓", name);
        return hint;
    }

    // ★ 2026-11-07：`raise "xxx"`（Python 习惯）⇒ 指向 `throw`
    if (strcmp(name, "raise") == 0) {
        snprintf(hint, sizeof(hint),
                 "\n  提示: Leno 抛异常用 **`throw 表达式`** ✓（没有 `raise`）—— "
                 "如 `throw \"出错了\"`");
        return hint;
    }

    const char* best = NULL;
    int best_dist = 3;  // 最多允许 3 个编辑距离

    for (Scope* s = scope; s; s = s->parent) {
        for (int i = 0; i < s->sym_cnt; i++) {
            Symbol* sym = s->syms[i];
            if (!sym || !sym->name) continue;
            int dist = levenshtein(name, sym->name);
            if (dist < best_dist) {
                best_dist = dist;
                best = sym->name;
                if (dist == 0) break;
            }
        }
        if (best_dist == 0) break;
    }

    if (best && strcmp(best, name) != 0) {
        snprintf(hint, sizeof(hint), "\n  提示: 是否想输入 '%s'？", best);
    }
    return hint;
}

// s 是否以 suffix 结尾
static int str_ends_with_n(const char* s, const char* suffix) {
    size_t ls = strlen(s), lf = strlen(suffix);
    if (lf == 0 || lf >= ls) return 0;
    return strcmp(s + (ls - lf), suffix) == 0;
}

// s 是否以 prefix 开头
static int str_starts_with_n(const char* s, const char* prefix) {
    size_t lf = strlen(prefix);
    if (lf == 0) return 0;
    return strncmp(s, prefix, lf) == 0;
}

// 在给定名字集合中找最相似的（C1 struct 方法提示用），返回提示串（静态缓冲区）
const char* get_similar_in_names(const char** names, int count, const char* name) {
    static char hint[160];
    hint[0] = '\0';
    if (!names || count <= 0 || !name || !name[0]) return hint;
    const char* best = NULL;
    int best_dist = 3;
    for (int i = 0; i < count; i++) {
        if (!names[i]) continue;
        int dist = levenshtein(name, names[i]);
        if (dist < best_dist) {
            best_dist = dist;
            best = names[i];
            if (dist == 0) break;
        }
    }
    // ★ 2026-11-23（写 bench 脚本时撞到）：**词缀规则**。
    //   `strings.upper` 明明有 `to_upper`（标准库的前缀约定），但编辑距离是 3 > 阈值 2
    //   ⇒ 一条提示都不给，用户只能把 43 个方法名逐个看 ✗（实测）。
    //   同理 `strings.repeat` ↔ `strings.rep`（只差后缀）。
    //   规则刻意窄：**同一词根、只差 `to_`/`_all` 这类前缀或 ≤3 字符的后缀**才提示，
    //   避免把 `len` 提示成 `byte_len` 之外的一堆无关名字。
    if (!best) {
        for (int i = 0; i < count; i++) {
            if (!names[i]) continue;
            const char* cand = names[i];
            size_t lc = strlen(cand), ln = strlen(name);
            int diff = (int)lc - (int)ln;
            if (diff < 0) diff = -diff;
            if (diff > 3) continue;
            // **两个方向都查**：`upper`→`to_upper`（候选比输入长），`repeat`→`rep`（候选更短）。
            // 候选短于 3 字符时不提示（`rep` 是 3、`len` 也是 3，都保留 ⇒ 阈值取 3 不再收紧）
            if (str_ends_with_n(cand, name) || str_starts_with_n(cand, name) ||
                (strlen(cand) >= 3 && (str_starts_with_n(name, cand) || str_ends_with_n(name, cand)))) {
                best = cand;
                break;
            }
        }
    }
    if (best && strcmp(best, name) != 0) {
        snprintf(hint, sizeof(hint), "\n  提示: 是否想用 '%s'？", best);
    }
    return hint;
}

// C2：未定义函数的相似名提示——依次在 函数表（用户函数）/ 内置 native 函数 /
// 作用域变量 中找最相似的名字（变量兜底覆盖"把变量当函数调用"的手误）
const char* get_undefined_func_hint(Semantic* s, const char* name) {
    static char hint[192];
    hint[0] = '\0';
    if (!s || !name || !name[0]) return hint;

    // G2: Python 习惯的大写首字面量（True/False/Null）优先提示
    {
        const char* kw = literal_case_hint(name);
        if (kw[0]) return kw;
    }

    const char* best = NULL;
    int best_dist = 3;  // 最多允许 2 次编辑距离

    // 1. 用户函数表
    if (s->func_table.entries) {
        for (int i = 0; i < s->func_table.capacity; i++) {
            for (FuncEntry* e = s->func_table.entries[i]; e; e = e->next) {
                if (!e->name) continue;
                int dist = levenshtein(name, e->name);
                if (dist < best_dist) {
                    best_dist = dist;
                    best = e->name;
                    if (dist == 0) break;
                }
            }
            if (best_dist == 0) break;
        }
    }

    // 2. 内置 native 函数（print/len/str 等）
    if (best_dist > 0) {
        int nc = native_get_name_count();
        for (int i = 0; i < nc; i++) {
            const char* nn = native_get_name(i);
            if (!nn) continue;
            int dist = levenshtein(name, nn);
            if (dist < best_dist) {
                best_dist = dist;
                best = nn;
                if (dist == 0) break;
            }
        }
    }

    // 3. 作用域变量（把变量当函数调用的手误）
    if (best_dist > 0) {
        for (Scope* sc = s->current; sc; sc = sc->parent) {
            for (int i = 0; i < sc->sym_cnt; i++) {
                Symbol* sym = sc->syms[i];
                if (!sym || !sym->name) continue;
                int dist = levenshtein(name, sym->name);
                if (dist < best_dist) {
                    best_dist = dist;
                    best = sym->name;
                    if (dist == 0) break;
                }
            }
            if (best_dist == 0) break;
        }
    }

    if (best && strcmp(best, name) != 0) {
        snprintf(hint, sizeof(hint), "\n  提示: 是否想输入 '%s'？", best);
    }
    return hint;
}

// C1：用户 struct 方法的相似名提示——扫函数表里 "Struct::method" 方法占位符。
// 前向定义的 struct（定义在使用点之后）占位符尚未注册，返回空串（优雅降级）
const char* get_similar_struct_method_hint(Semantic* s, const char* struct_name, const char* method_name) {
    static char hint[160];
    hint[0] = '\0';
    if (!s || !struct_name || !struct_name[0] || !method_name || !method_name[0]) return hint;
    char prefix[128];
    snprintf(prefix, sizeof(prefix), "%s::", struct_name);
    int plen = (int)strlen(prefix);
    const char* best = NULL;
    int best_dist = 3;
    if (s->func_table.entries) {
        for (int i = 0; i < s->func_table.capacity; i++) {
            for (FuncEntry* e = s->func_table.entries[i]; e; e = e->next) {
                if (!e->name || strncmp(e->name, prefix, plen) != 0) continue;
                const char* mname = e->name + plen;
                int dist = levenshtein(method_name, mname);
                if (dist < best_dist) {
                    best_dist = dist;
                    best = mname;
                    if (dist == 0) break;
                }
            }
            if (best_dist == 0) break;
        }
    }
    if (best && strcmp(best, method_name) != 0) {
        snprintf(hint, sizeof(hint), "\n  提示: 是否想用 '%s'？", best);
    }
    return hint;
}

// C1：内置类型方法调用的相似名提示——TypeKind 映射为注册表类型名（native_get_type_name
// 即注册时使用的名字），委托编译期实例方法元信息表
const char* semantic_method_hint(TypeInfo* type, const char* method_name) {
    if (!type || !method_name) return "";
    const char* tn = native_get_type_name(type->kind);
    if (!tn && type->kind == TYPE_BIGINT) tn = "number";
    if (!tn) return "";
    return native_instance_method_hint(tn, method_name);
}

// 方法不存在时的**分级提示**（**唯一实现**，2026-10-10 加 / A 组第 7 条）
// ----------------------------------------------------------------------------
// 背景：「类型 'X' 没有方法 'Y'」这句报错在本仓有**好几处**落点 ✗（visit_expr.inc /
//   visit_module.inc …✓），原来它们**各给各的提示**：
//     · 一处**写死**了"如果是数组切片，请使用 arr[start:end]" ✗ ⇒ `"a".startsWith("a")`
//       这种**方法名拼错**也收到切片提示 ✗（**完全误导** ✓ 该处注释早就承认过 ✓）；
//     · 另一处会给相似名提示 ✓（`d.hass` ⇒ `has` ✓）。
//   ⇒ 收口成一份 ✓，顺序（**实测踩过** ✗）：
//     ① `slice*` 系列 ⇒ **切片提示** —— 它代表"把切片当方法调"这个**语言级**混淆 ✓
//        而表里存在与 "slice" 编辑距离 ≤2 的名字 ⇒ 若把相似名排前面，这条永远轮不到 ✗
//        （第一版就是这么写的 ✓ 实测 `arr.slice(0,1)` 的提示**消失** ✗）；
//     ② 否则问相似名（`startsWith` ⇒ `starts_with` ✓ `aad` ⇒ `add` ✓）；
//     ③ 都没有 ⇒ 空串（调用方只报事实 ✓ 不编建议 ✗）。
const char* semantic_no_such_method_hint(TypeInfo* type, const char* method_name) {
    static char hint[192];
    hint[0] = '\0';
    if (!method_name || !method_name[0]) return hint;

    if (strncmp(method_name, "slice", 5) == 0) {
        snprintf(hint, sizeof(hint),
                 "\n  提示: 如果是数组切片，请使用 arr[start:end] 语法而非 .slice()");
        return hint;
    }
    if (type) {
        const char* mh = semantic_method_hint(type, method_name);
        if (mh && mh[0]) {
            snprintf(hint, sizeof(hint), "%s", mh);
        }
    }
    return hint;
}

// E5：未定义的 struct 类型若是某**已导入模块**的导出类型，提示先 use 导入
// （漏 use 是最高频的跨模块手误：模块里有 Point，宿主直接 new Point()）
const char* get_module_with_struct_hint(Semantic* s, const char* struct_name) {
    static char hint[192];
    hint[0] = '\0';
    if (!s || !struct_name || !struct_name[0]) return hint;
    for (int i = 0; i < s->imported_module_count; i++) {
        ImportedModuleInfo* mi = &s->imported_modules[i];
        if (!mi->alias || !mi->sym_table) continue;
        if (module_symbol_table_find_struct(mi->sym_table, struct_name)) {
            snprintf(hint, sizeof(hint),
                     "\n  提示: 模块 '%s' 中存在类型 '%s'，请先 'use %s.%s' 导入后裸名使用",
                     mi->alias, struct_name, mi->alias, struct_name);
            return hint;
        }
    }
    return hint;
}

const char* get_type_conversion_hint(TypeKind expected, TypeKind actual) {
    // any 转具体类型
    if (actual == TYPE_ANY) {
        // ★ 两种写法都点名，并说清**失败语义**（实测 2026-09-28 ✓）：
        //   `_int(v)` 失败 ⇒ **抛异常**（"无法将字符串转换为整数"）；`v as int` 失败 ⇒ **得到 null**。
        //   用途不同：前者适合"这里必须是数字，坏了就该报"；后者适合"拿不准就给 null 兜底" ✓
        //   ⚠ 长度约束见上：这条要追加进定长缓冲 ⇒ 保持短 ✓
        switch (expected) {
            case TYPE_INT: return "提示：用 _int(value)（失败抛异常）或 x as int（失败给 null）";
            case TYPE_FLOAT: return "提示：用 _float(value)（失败抛异常）或 x as float（失败给 null）";
            case TYPE_STRING: return "提示：用 _str(value)（失败抛异常）或 x as string（失败给 null）";
            case TYPE_BOOL: return "提示：用 _bool(value)（失败抛异常）或 x as bool（失败给 null）";
            // ⚠ 这条会被追加进调用方的 msg 缓冲（BUFFER_MEDIUM 级）⇒ 必须**短**：
            //   第一版写长了，实测被截断成"…（如" ✗（报文尾部丢字比没有提示更糟）。
            // ★ P1 的要点：**把用户引到语言既有的 `x as T` 安全转换**（`leno_ast.h` 原话：
            //   "安全类型转换" —— 匹配返回目标类型、**不匹配返回 null**、静态类型即目标类型）。
            //   此前只说"需要显式转换"却没点名语法 ⇒ 用户只能自己猜（本次移植最费时的一处 ✗）。
            case TYPE_DICT: return "提示：用 x as Dict[string, any] 安全转换（不匹配给 null），"
                                   "或 if x is Dict[string, any] => d {} 收窄";
            case TYPE_ARRAY: return "提示：用 x as Array[any] 安全转换（不匹配给 null），"
                                    "或 if x is Array[any] => a {} 收窄";
            default: return "提示：用 x as T 安全转换（不匹配给 null），或 if x is T => v {} 收窄";
        }
    }
    
    // float 转 int（需要截断）
    if (actual == TYPE_FLOAT && expected == TYPE_INT) {
        return "提示：float 转 int 会截断小数部分，使用 _int(value) 显式转换";
    }

    // bool 转 int/float（自动提升，但这里报错说明可能需要显式处理）
    if (actual == TYPE_BOOL && (expected == TYPE_INT || expected == TYPE_FLOAT || expected == TYPE_BIGINT)) {
        return "提示：bool 可以自动升级为 int/float，检查是否有其他类型问题";
    }

    // int 转 float（自动升级，但这里报错说明可能需要显式处理）
    if (actual == TYPE_INT && expected == TYPE_FLOAT) {
        return "提示：int 可以自动升级为 float，检查是否有其他类型问题";
    }
    
    // string 转数值
    if (actual == TYPE_STRING) {
        if (expected == TYPE_INT) return "提示：字符串转 int 使用 _int(value)，失败会报错";
        if (expected == TYPE_FLOAT) return "提示：字符串转 float 使用 _float(value)，失败会报错";
    }
    
    // 数组类型不匹配
    if (expected == TYPE_ARRAY && actual == TYPE_ARRAY) {
        return "提示：数组类型是不变的，Array[int] 不能赋给 Array 或其他元素类型的数组";
    }
    
    // Dict 类型不匹配
    if (expected == TYPE_DICT && actual == TYPE_DICT) {
        return "提示：字典类型是不变的，确保键值类型完全匹配";
    }
    
    return NULL;  // 没有特定提示
}

// ★ 2026-10-15：**buf 版收为本文件的内部实现**（对外只剩 `*_text` 返回串版 ✓）。
//   为什么收：全仓调用点已全走统一入口（`error_add_at_fmt(.., "%s", xxx_text(..))`）
//   ⇒ 这两个 buf 版除了被下面的 `_text` 包装调用，**再没有别的调用者** ✗；
//   留在公共头里只会让人照旧写出"自开缓冲"的写法 ✗ —— 那正是本次要杜绝的。
//   前置声明：`format_detailed_type_error` 要先调 `_ex`，而 `_ex` 的定义在它后面 ✓
static void format_detailed_type_error_ex(char* buf, size_t buf_size,
                                          TypeInfo* expected, TypeInfo* actual,
                                          const char* context, const char* var_name);

// 生成详细的类型错误信息
// 参数：
//   buf - 输出缓冲区
//   buf_size - 缓冲区大小
//   expected - 期望类型
//   actual - 实际类型
//   context - 错误上下文（如"变量赋值"、"函数参数"等）
//   var_name - 相关变量名（可为NULL，用于在错误信息中显示具体变量名）
static void format_detailed_type_error(char* buf, size_t buf_size,
                                TypeInfo* expected, TypeInfo* actual,
                                const char* context) {
    format_detailed_type_error_ex(buf, buf_size, expected, actual, context, NULL);
}

// 扩展版本：支持变量名
static void format_detailed_type_error_ex(char* buf, size_t buf_size,
                                TypeInfo* expected, TypeInfo* actual,
                                const char* context, const char* var_name) {
    char expected_buf[128] = "";
    char actual_buf[128] = "";
    
    if (expected) {
        const char* str = type_to_string(expected);
        strncpy(expected_buf, str, sizeof(expected_buf) - 1);
        expected_buf[sizeof(expected_buf) - 1] = '\0';
    }
    
    if (actual) {
        const char* str = type_to_string(actual);
        strncpy(actual_buf, str, sizeof(actual_buf) - 1);
        actual_buf[sizeof(actual_buf) - 1] = '\0';
    }
    
    // 构建基础错误信息（包含变量名）
    int offset;
    if (var_name) {
        offset = snprintf(buf, buf_size, "类型错误：%s '%s'\n  期望类型: %s\n  实际类型: %s",
                          context ? context : "类型不匹配", var_name,
                          expected_buf, actual_buf);
    } else {
        offset = snprintf(buf, buf_size, "类型错误：%s\n  期望类型: %s\n  实际类型: %s",
                          context ? context : "类型不匹配",
                          expected_buf, actual_buf);
    }
    
    // ★ 2026-11-27：**frozen 与可变双向不兼容** ⇒ 用专用提示，别落进通用建议。
    //   为什么单列：通用路径会给出「数组类型是不变的」这类**误导**建议，
    //   而 face 分支更糟 —— 会说「struct 'P' 未实现 face 'Named'」（明明实现了，
    //   真正原因是"只读视图不能当可变 face 用"）。实测 `Named nn = _freeze(p)` 就撞这个。
    if (expected && actual && expected->frozen != actual->frozen) {
        const char* fz_hint = actual->frozen
            ? "Frozen[...] 是只读视图，不能当可变值用：要改请 `_thaw()` 深拷贝一份，"
              "或把目标声明成 `Frozen[...]`"
            : "可变值不能当只读保证用：请先 `_freeze()` 得到 `Frozen[...]`"
              "（直接把可变值标成只读会让静态保证变假）";
        if ((size_t)offset < buf_size - 1) {
            snprintf(buf + offset, buf_size - offset, "\n  %s", fz_hint);
        }
        return;
    }
    // 说明：face「实现了但类型实参不一致」的定向提示在**调用点**（visit_var.inc /
    //   visit_expr.inc 的 face_hint 尾串）区分 —— 那里已经能拿到 struct/face 名，
    //   放在这里会和尾串**重复两遍**（实测）✓
    // 添加转换建议
    if (expected && actual) {
        const char* hint = get_type_conversion_hint(expected->kind, actual->kind);
        if (hint && (size_t)offset < buf_size - 1) {
            snprintf(buf + offset, buf_size - offset, "\n  %s", hint);
        }
    }
}

// ============================================================================
// ★ 2026-10-14：上面几个格式化函数的**返回串**版本
// ----------------------------------------------------------------------------
// 为什么要它们：调用点原本是「char msg[..] → format_xxx(msg, ..) → error_add_at(.., msg)」
//   三行样板（本仓 24 处 ✗）。有了返回串版就能一行收尾：
//     error_add_at_fmt(ERR_TYPE_MISMATCH, line, col, "%s",
//                      format_detailed_type_error_text(expected, actual, "字段赋值类型不匹配"));
//   ⚠ 返回的是**静态缓冲**（与 native_instance_method_hint 同一口径 ✓）：只保证"一次调用
//     有效"，不要把两次调用的结果同时拿着用（会互相覆盖 ✗）——本文件的调用点都是
//     "立刻作为 %s 传走" ✓。
//   ⚠ 缓冲尺寸用 `BUFFER_MSG`（报错文案的统一尺寸 ✓）；超长时的**安全截断**由
//     `error_add_at_fmt` 内部兜底 ✓。
// ============================================================================
const char* format_type_error_text(const char* fmt, TypeInfo* type1, TypeInfo* type2,
                                   const char* str1, const char* str2, const char* str3) {
    static char buf[BUFFER_MSG];
    format_type_error(buf, sizeof(buf), fmt, type1, type2, str1, str2, str3);
    return buf;
}

const char* format_detailed_type_error_text(TypeInfo* expected, TypeInfo* actual,
                                            const char* context) {
    static char buf[BUFFER_MSG];
    format_detailed_type_error(buf, sizeof(buf), expected, actual, context);
    return buf;
}

const char* format_detailed_type_error_ex_text(TypeInfo* expected, TypeInfo* actual,
                                               const char* context, const char* var_name) {
    static char buf[BUFFER_MSG];
    format_detailed_type_error_ex(buf, sizeof(buf), expected, actual, context, var_name);
    return buf;
}

// ★ 2026-11-11：Dict 方法的**键类型**提醒（唯一实现）——
//   `has / get / set / remove / setdefault` 的第 1 个实参是键。
//   ⚠ 用**警告**不用错误（沿用 2026-11-08 的口径）：键类型不匹配在运行期只是"查不到"，
//     不崩；而 `IntDict.get("x")` 这类探测写法可能是有意的。
//   ⚠ 两个调用点必须都接：infer_expr_type（表达式位置）与 visit_module 的变量方法调用
//     （语句位置）。此前只有前者 ⇒ `d.set(1, 2)` 作为**语句**时完全不查（实测静默通过）。
void semantic_check_dict_method_key(Semantic* s, TypeInfo* obj_type, const char* method_name,
                                    AstList* args, int line, int column) {
    if (!s || !obj_type || obj_type->kind != TYPE_DICT || !method_name || !args) return;
    if (!obj_type->key_type || obj_type->key_type->kind == TYPE_ANY) return;
    if (args->count < 1 || !args->items[0]) return;
    if (!(strcmp(method_name, "has") == 0 || strcmp(method_name, "get") == 0 ||
          strcmp(method_name, "set") == 0 || strcmp(method_name, "remove") == 0 ||
          strcmp(method_name, "setdefault") == 0)) {
        return;
    }

    TypeInfo* kt = infer_expr_type(s, args->items[0]);
    if (kt && kt->kind != TYPE_ANY && !type_is_compatible(obj_type->key_type, kt)) {
        // ⚠ type_to_string 是**共享静态缓冲** ⇒ 两个类型名先各拷一份
        char kbuf[128], abuf[128];
        snprintf(kbuf, sizeof(kbuf), "%s", type_to_string(obj_type->key_type));
        snprintf(abuf, sizeof(abuf), "%s", type_to_string(kt));
        warning_add_at_fmt(WARN_DICT_KEY_TYPE, line, column,
            "方法 '%s' 的键类型不匹配：字典键类型是 '%s'，实参是 '%s' —— "
            "运行期会把它们当成不同的键（查不到 / 静默 false）；请用匹配的键类型",
            method_name, kbuf, abuf);
    }
    if (kt) type_free(kt);
}

// ============================================================================
// Channel[T] 发送值类型检查（2026-11-14）—— **唯一实现**
// ----------------------------------------------------------------------------
// 由来：`send / try_send / send_for` 的参数规格是 `any` ⇒
//   `Channel[int] ch; ch.send("s")` **静默通过**（实测 exit=0、只打印 ok），
//   接收侧按 int 用，最后在别处炸 —— 典型的"静默错值"✗。
// 口径与 `Array[T].add` 一致：T 已知就按 T 判；裸 Channel / Channel[any] 不判
//   （元素类型未知，本身就允许存任何值）。
// ⚠ 两个调用点必须都接（与 semantic_check_dict_method_key 同款）：
//   ① 表达式位置（visit_expr.inc 的 AST_INDEX → 方法调用）
//   ② 语句位置（visit_module.inc 的 `ch.send(x)` ⇒ AST_MODULE_CALL → AST_CALL）
//   —— 只接一个的话，`var r = ch.send(x)` 会报、而 `ch.send(x)` 作为语句仍然静默 ✗
// ============================================================================
void semantic_check_channel_send_type(Semantic* s, TypeInfo* obj_type, const char* method_name,
                                      AstList* args, int line, int column) {
    if (!s || !obj_type || obj_type->kind != TYPE_CHANNEL || !method_name || !args) return;
    TypeInfo* elem = obj_type->element_type;
    if (!elem || elem->kind == TYPE_ANY || elem->kind == TYPE_NULL) return;
    if (!(strcmp(method_name, "send") == 0 || strcmp(method_name, "try_send") == 0 ||
          strcmp(method_name, "send_for") == 0)) {
        return;
    }
    if (args->count < 1 || !args->items[0]) return;

    TypeInfo* at = infer_expr_type(s, args->items[0]);
    if (at && at->kind != TYPE_ANY && at->kind != TYPE_INFER &&
        !type_is_compatible(elem, at)) {
        char context[192];
        snprintf(context, sizeof(context),
                 "Channel 的元素类型是 %s，方法 '%s' 的参数 1 类型不对",
                 type_to_string(elem), method_name);
        error_add_at_fmt(ERR_SEMANTIC, line, column, "%s",
                         format_detailed_type_error_text(elem, at, context));
    }
    if (at) type_free(at);
}

// ============================================================================
// 数组索引赋值类型检查工具函数
// ============================================================================

// 检查数组索引赋值的元素类型兼容性
// 参数：
//   obj_type - 数组对象的类型
//   value_type - 要赋值的类型
//   line - 行号（用于错误报告）
// 返回：
//   1 = 类型兼容，0 = 类型不兼容（已报告错误）
int type_utils_check_array_index_assignment(TypeInfo* obj_type, TypeInfo* value_type, int line, int column) {
    // ★ 2026-12-04（压测）：除 Array 外，**Typed Ptr[T]** 的下标写也要校验元素类型。
    //   此前只判 TYPE_ARRAY ⇒ `Ptr[int] p; p[0] = "s"` / `= new S()` 静默写 0（值丢失），
    //   `Ptr[f32] p; p[0] = "x"` 静默写 0.0 —— 不报错、读回来就是 0。
    const char* what = NULL;
    TypeInfo* elem_type = NULL;
    if (obj_type && obj_type->kind == TYPE_ARRAY) {
        what = "数组元素类型不匹配";
        elem_type = obj_type->element_type;
    } else if (obj_type && obj_type->kind == TYPE_PTR_GENERIC) {
        // ★ Ptr[T] 的元素是 **C 类型**（i8..u64 / f32/f64 / c_*）。只拦"明显不是数字"的写入
        //   （string / struct / 容器 → 数字元素，否则静默写 0）；**数字之间一律放行**
        //   （C 指针本来就有隐式数值转换，严格比会误报 `Ptr[f32]; p[0] = 1`）。
        TypeInfo* pe = obj_type->element_type;
        if (!pe || pe->kind == TYPE_ANY || pe->kind == TYPE_GENERIC_PARAM ||
            pe->kind == TYPE_INFER || pe->kind == TYPE_UNKNOWN || !value_type) return 1;
        TypeKind pk = pe->kind;
        TypeKind vk = value_type->kind;
        if (vk == TYPE_ANY) return 1;   // 值类型不定 ⇒ 不拦
        int elem_numeric = (pk == TYPE_INT || pk == TYPE_FLOAT || pk == TYPE_BIGINT ||
                            pk == TYPE_F32 || pk == TYPE_F64 ||
                            (pk >= TYPE_I8 && pk <= TYPE_U64) ||
                            (pk >= TYPE_C_INT && pk <= TYPE_C_SSIZE));
        int val_numeric = (vk == TYPE_INT || vk == TYPE_FLOAT || vk == TYPE_BIGINT ||
                           vk == TYPE_BOOL || vk == TYPE_F32 || vk == TYPE_F64);
        if (elem_numeric) {
            if (!val_numeric) {
                error_add_at_fmt(ERR_SEMANTIC, line, column, "%s",
                    format_detailed_type_error_text(pe, value_type, "Ptr 元素类型不匹配"));
                return 0;
            }
            return 1;   // 数字 ↔ 数字：C 侧隐式转换，放行
        }
        // 非数字元素（指针 / struct / string …）：null 与指针值都合法；同名同 kind 也放行
        if (vk == TYPE_NULL || vk == TYPE_PTR || vk == TYPE_PTR_GENERIC || vk == pk) return 1;
        error_add_at_fmt(ERR_SEMANTIC, line, column, "%s",
            format_detailed_type_error_text(pe, value_type, "Ptr 元素类型不匹配"));
        return 0;
    } else {
        return 1;  // 其它类型不在此检查范围
    }

    if (!elem_type || elem_type->kind == TYPE_ANY ||
        elem_type->kind == TYPE_GENERIC_PARAM || elem_type->kind == TYPE_INFER ||
        elem_type->kind == TYPE_UNKNOWN) {
        return 1;  // 元素类型未指定 / 泛型形参 / 推断中 ⇒ 判不了，不检查
    }

    // ★ 2026-11-03：元素类型是 **null** ⇒ 这个数组是"全 null 字面量"建的
    //   （`Array a = [null]` / `[null, null]`），它本来就是"待填"的占位。
    //   这类数组允许被赋任何值 —— 否则用户只能先改写成 `Array[any]`，纯噪音；
    //   而 `Array[int?] arr = [null, null]` 不受影响（元素类型是 int?，kind 仍是 INT）。
    if (elem_type->kind == TYPE_NULL) {
        return 1;
    }
    
    if (!value_type) {
        return 1;  // 无法推断类型，不检查
    }
    
    // any 不能赋值给具体类型（从不确定到确定需要显式转换）
    if (value_type->kind == TYPE_ANY) {
        error_add_at_fmt(ERR_SEMANTIC, line, column, "%s",
            format_detailed_type_error_text(elem_type, value_type, what));
        return 0;
    }
    
    if (value_type->kind == elem_type->kind) {
        return 1;  // 类型相同，允许
    }

    // int 可以隐式转为 float，但 float 不能转为 int
    if (elem_type->kind == TYPE_FLOAT && value_type->kind == TYPE_INT) {
        return 1;  // int -> float 允许
    }

    // bool 可以隐式转为 int/float/bigint
    if ((elem_type->kind == TYPE_INT || elem_type->kind == TYPE_FLOAT || elem_type->kind == TYPE_BIGINT) &&
        value_type->kind == TYPE_BOOL) {
        return 1;
    }

    // 类型不兼容，报告错误
    error_add_at_fmt(ERR_SEMANTIC, line, column, "%s",
        format_detailed_type_error_text(elem_type, value_type, what));
    
    return 0;
}

// ============================================================================
// 字典索引赋值类型检查工具函数
// ============================================================================

// ★ 2026-12-04（压测）：字典值写入的**表达式接收者**版本（见 semantic_internal.h）。
//   直接按 obj_type（如 `Array[Dict[string,int]]` 的 `a[0]`）判，不依赖符号。
int type_utils_check_dict_value_write(TypeInfo* dict_type, TypeInfo* assign_type,
                                      int line, int column) {
    if (!dict_type || dict_type->kind != TYPE_DICT || !assign_type) return 1;
    TypeInfo* value_type = dict_type->value_type;
    if (!value_type || value_type->kind == TYPE_ANY) return 1;

    if (assign_type->kind == TYPE_ANY) {
        error_add_at_fmt(ERR_SEMANTIC, line, column, "%s",
            format_detailed_type_error_text(value_type, assign_type, "字典值类型不匹配"));
        return 0;
    }
    if (assign_type->kind == value_type->kind) return 1;
    // impl face 的 struct 赋给 face 值
    if (value_type->kind == TYPE_FACE && assign_type->kind == TYPE_STRUCT &&
        assign_type->struct_name && value_type->struct_name) {
        ObjFaceDef* fdef = face_def_find(value_type->struct_name);
        ObjStructDef* sdef = struct_def_find(assign_type->struct_name);
        if (fdef && sdef && struct_implements_face(sdef, fdef)) return 1;
    }
    // int → float；bool → 数字（与变量接收者那条同一口径）
    if (value_type->kind == TYPE_FLOAT && assign_type->kind == TYPE_INT) return 1;
    if ((value_type->kind == TYPE_INT || value_type->kind == TYPE_FLOAT ||
         value_type->kind == TYPE_BIGINT) && assign_type->kind == TYPE_BOOL) return 1;

    error_add_at_fmt(ERR_SEMANTIC, line, column, "%s",
        format_detailed_type_error_text(value_type, assign_type, "字典值类型不匹配"));
    return 0;
}

// 检查字典索引赋值的值类型兼容性
// 参数：
//   dict_sym - 字典变量符号
//   assign_type - 要赋值的类型
//   line - 行号（用于错误报告）
// 返回：
//   1 = 类型兼容或已更新类型，0 = 类型不兼容（已报告错误）
int type_utils_check_dict_index_assignment(Symbol* dict_sym, TypeInfo* assign_type, int line, int column) {
    if (!dict_sym || !dict_sym->type || dict_sym->type->kind != TYPE_DICT) {
        return 1;  // 不是字典，不检查
    }
    
    if (!assign_type) {
        return 1;  // 无法推断类型，不检查
    }
    
    // 首先尝试更新字典值类型（如果是第一次赋值）
    int type_updated = type_utils_try_update_dict_value_type(dict_sym, assign_type, line, column);
    if (type_updated) {
        return 1;  // 类型已更新，不需要进一步检查
    }
    
    // 检查字典值类型
    TypeInfo* value_type = dict_sym->type->value_type;
    if (!value_type || value_type->kind == TYPE_ANY) {
        return 1;  // 字典值类型未指定或为 any，不检查
    }
    
    // any 不能赋值给具体类型（从不确定到确定需要显式转换）
    if (assign_type->kind == TYPE_ANY) {
        error_add_at_fmt(ERR_SEMANTIC, line, column, "%s%s",
            format_detailed_type_error_text(value_type, assign_type, "字典值类型不匹配"),
            type_utils_dict_lock_hint(dict_sym));
        return 0;
    }
    
    if (assign_type->kind == value_type->kind) {
        return 1;  // 类型相同，允许
    }

    // 允许 impl face 的 struct 赋给 face 类型的 Dict 值
    if (value_type->kind == TYPE_FACE && assign_type->kind == TYPE_STRUCT && assign_type->struct_name) {
        ObjFaceDef* fdef = face_def_find(value_type->struct_name);
        ObjStructDef* sdef = struct_def_find(assign_type->struct_name);
        if (fdef && sdef && struct_implements_face(sdef, fdef)) {
            return 1;
        }
    }

    // int 可以隐式转为 float
    if (value_type->kind == TYPE_FLOAT && assign_type->kind == TYPE_INT) {
        return 1;  // int -> float 允许
    }

    // bool 可以隐式转为 int/float/bigint
    if ((value_type->kind == TYPE_INT || value_type->kind == TYPE_FLOAT || value_type->kind == TYPE_BIGINT) &&
        assign_type->kind == TYPE_BOOL) {
        return 1;
    }

    // 类型不兼容，报告错误
    error_add_at_fmt(ERR_SEMANTIC, line, column, "%s%s",
        format_detailed_type_error_text(value_type, assign_type, "字典值类型不匹配"),
        type_utils_dict_lock_hint(dict_sym));

    return 0;
}

// 约束名 → 内建**具体类型** kind（不是具体类型名 ⇒ TYPE_UNKNOWN，交给 face 那条路 ✓）
//   2026-10-03：`[T: FaceName]` 之外放开 `[T: string / int / float / bool]`
//   —— 泛型体里把 T 用在 native 形参上时，写清约束就能在**定义处**判定，而不必等调用点推断 ✓
TypeKind semantic_constraint_builtin_kind(const char* name) {
    if (!name) return TYPE_UNKNOWN;
    if (strcmp(name, "int") == 0)    return TYPE_INT;
    if (strcmp(name, "float") == 0)  return TYPE_FLOAT;
    if (strcmp(name, "string") == 0) return TYPE_STRING;
    if (strcmp(name, "bool") == 0)   return TYPE_BOOL;
    if (strcmp(name, "bigint") == 0) return TYPE_BIGINT;
    return TYPE_UNKNOWN;
}

// ★ 2026-11-07：校验泛型 struct 的**类型实参**是否满足声明处的约束。
//   现场：`struct Box[T: Comparable]` 写 `new Box[int](…)` 此前**零诊断** ✗
//   （函数调用点已校验，但 struct 侧没有符号携带约束 ⇒ 这条路径一直是空的）。
//   判据与函数调用点同口径：具体类型约束直接比 kind（int 也接受 bigint）；
//   face 约束要求实参是**显式 impl** 该 face 的 struct；any/infer/泛型参数/face 值不猜。
void semantic_check_struct_type_arg_constraint(const char* struct_name, const char* param_name,
                                               const char* constraint, TypeInfo* arg,
                                               int line, int column) {
    if (!constraint || !arg) return;
    if (arg->kind == TYPE_ANY || arg->kind == TYPE_INFER ||
        arg->kind == TYPE_GENERIC_PARAM || arg->kind == TYPE_FACE ||
        arg->kind == TYPE_POISON) {
        return;   // 无法静态确定 / 运行期派发 ⇒ 不猜 ✓
    }
    TypeKind ck = semantic_constraint_builtin_kind(constraint);
    if (ck != TYPE_UNKNOWN) {
        int ok = (arg->kind == ck) || (ck == TYPE_INT && arg->kind == TYPE_BIGINT);
        if (!ok) {
            error_add_at_fmt(ERR_SEMANTIC, line, column,
                "struct '%s' 的类型参数 '%s' 传入 '%s' 不满足约束 '%s'（该参数被约束为具体类型）",
                struct_name ? struct_name : "?",
                param_name ? param_name : "?",
                type_kind_to_string(arg->kind), constraint);
        }
        return;
    }
    ObjFaceDef* fdef = face_def_find(constraint);
    if (!fdef) return;   // 约束名不是已知 face（例如已删除/拼错由别处报）⇒ 不猜 ✓
    if (arg->kind != TYPE_STRUCT || !arg->struct_name) {
        error_add_at_fmt(ERR_SEMANTIC, line, column,
            "struct '%s' 的类型参数 '%s' 传入 '%s' 不满足约束 '%s': 需要实现 face '%s'",
            struct_name ? struct_name : "?",
            param_name ? param_name : "?",
            type_kind_to_string(arg->kind), constraint, constraint);
        return;
    }
    ObjStructDef* sdef = struct_def_find(arg->struct_name);
    if (sdef && !struct_implements_face(sdef, fdef)) {
        error_add_at_fmt(ERR_SEMANTIC, line, column,
            "struct '%s' 的类型参数 '%s' 传入 '%s' 不满足约束 '%s': 需要实现 face '%s'",
            struct_name ? struct_name : "?", param_name ? param_name : "?",
            arg->struct_name, constraint, constraint);
    }
}

// ★ 2026-12-03（压测，v57）：校验**一组已推断好的泛型实参**是否满足约束（跨模块调用点用）。
//   与函数体内那条（visit_expr.inc 的同文件调用）同口径：具体类型约束比 kind（int 接受 bigint）；
//   face 约束要求实参是**显式 impl** 该 face 的 struct；any/infer/泛型参数/face 值不猜。
//   concrete[i] 对应 constraints[i]（下标 = 声明顺序）；缺项 / NULL ⇒ 跳过该位（宁漏不误报）。
void semantic_check_inferred_type_arg_constraints(Semantic* s, char** constraints,
                                                  int count, TypeInfo** concrete,
                                                  int line, int column) {
    (void)s;
    if (!constraints || count <= 0) return;
    for (int i = 0; i < count; i++) {
        const char* constraint = constraints[i];
        if (!constraint || !constraint[0]) continue;
        TypeInfo* inferred = concrete ? concrete[i] : NULL;
        if (!inferred) continue;
        if (inferred->kind == TYPE_ANY || inferred->kind == TYPE_INFER ||
            inferred->kind == TYPE_POISON) continue;
        TypeKind ck = semantic_constraint_builtin_kind(constraint);
        if (ck != TYPE_UNKNOWN) {
            int ok = (inferred->kind == ck) ||
                     (ck == TYPE_INT && inferred->kind == TYPE_BIGINT);
            if (!ok) {
                error_add_at_fmt(ERR_SEMANTIC, line, column,
                    "类型 '%s' 不满足约束 '%s'（该泛型参数被约束为具体类型）",
                    type_kind_to_string(inferred->kind), constraint);
            }
            continue;
        }
        if (inferred->kind == TYPE_FACE || inferred->kind == TYPE_GENERIC_PARAM) continue;
        ObjFaceDef* fdef = face_def_find(constraint);
        if (!fdef) continue;   // 约束名不是已知 face（拼错由别处报）⇒ 不猜
        if (inferred->kind != TYPE_STRUCT || !inferred->struct_name) {
            error_add_at_fmt(ERR_SEMANTIC, line, column,
                "类型 '%s' 不满足约束 '%s': 需要实现 face '%s'",
                type_kind_to_string(inferred->kind), constraint, constraint);
            continue;
        }
        ObjStructDef* sdef = struct_def_find(inferred->struct_name);
        if (sdef && !struct_implements_face(sdef, fdef)) {
            error_add_at_fmt(ERR_SEMANTIC, line, column,
                "类型 '%s' 不满足约束 '%s': 需要实现 face '%s'",
                inferred->struct_name, constraint, constraint);
        }
    }
}

// ============================================================================
// 遍历中修改容器（WARN_ITER_MUTATE，2026-11-15）
// ----------------------------------------------------------------------------
// 实测（都在 build/leno.exe 上跑过）：
//   · `for a to v { a.remove(...) }` —— [1,2,3,4,5] 删掉 2 之后，**3 再也不会被访问**
//     （遍历按"当前下标 +1"推进，删除把后面的元素整体前移 ⇒ 跳过一位）
//   · `for d to k { d.remove(k) }` —— 同样跳键（{"a","b","c"} 只删掉 a、b，c 留在里面）
//   · `for d to k { d["x"+…] = 1 }` —— **边加边遍历**（实测循环了 11 次、字典涨到 11 个键）
// 三者在编译期一声不吭，症状是"循环少跑一轮 / 结果看着像数据不全"，极难倒查 ✗
//
// 判据刻意**收窄**（少报不误报）：
//   · 只认"**同一个变量名**"的容器的**结构性**修改（增 / 删 / 清 / 排序）；
//   · `arr[i] = v`（改元素）、`s.field = v`（改字段）**都不报**；
//   · 只下探语句层（block / if / while / for / switch / try），**不进** lambda 与函数体
//     （那里可能是"稍后再改"，报了就是噪音）。
// ============================================================================
// ⚠ 这张表里**只能放内置类型的方法名**（Array / Dict / string —— 它们是语言的一部分，
//   名字由语言规范定义）。曾经往里加过 LenoContainers 的方法名（`push_back` / `put` /
//   `drain_sorted` …）—— 那是让编译器认识**某个扩展模块的 API**，属名字特判，已撤掉：
//     ① 模块改个方法名，警告就静默失效；
//     ② 用户结构体里一个无关的 `put()` 会被误报。
//   容器遍历中改容器**目前不报**（宁缺勿误）；要覆盖它，正确做法是让"这是结构性修改"
//   成为**声明**（方法上的 `@mutates` 注解 + 随符号表导出），而不是编译器背一张模块词表。
// 从 struct 定义 AST 收集 `mut` 方法名到 ObjStructDef（WARN_ITER_MUTATE 判据）。
//   为什么要有这个"到处都要调"的辅助：语义期建 early_def 的地方有 5 处以上
//   （visit_block 预扫描、semantic.c 的模块级几条、visit_type_def 的主阶段），
//   每处都手写一遍收集逻辑 ⇒ 必然漏（实测第一版就漏了模块级，导致同文件 struct 也不生效）。
//   幂等：已经填过就跳过。
void semantic_fill_struct_mut_names(ObjStructDef* def, Ast* struct_ast) {
    if (!def || !struct_ast || struct_ast->kind != AST_STRUCT_DEF) return;
    if (def->mut_count > 0) return;
    int mc = 0;
    for (int j = 0; j < struct_ast->u.struct_def.method_count; j++) {
        if (struct_ast->u.struct_def.methods[j] &&
            struct_ast->u.struct_def.methods[j]->u.func.is_mut) {
            mc++;
        }
    }
    if (mc <= 0) return;
    def->mut_names = (char**)malloc(sizeof(char*) * mc);
    if (!def->mut_names) return;
    int k = 0;
    for (int j = 0; j < struct_ast->u.struct_def.method_count; j++) {
        Ast* fn = struct_ast->u.struct_def.methods[j];
        if (fn && fn->u.func.is_mut && fn->u.func.name) {
            def->mut_names[k++] = strdup(fn->u.func.name);
        }
    }
    def->mut_count = k;
}

// 当前正在检查的**接收者 struct 名**（NULL = 内置类型/未知）。
//   语义期是单线程顺序执行的，用这个静态上下文避免给扫描函数逐个加参数（递归点有 20 多个）。
static const char* g_iter_mut_struct = NULL;

// ★ 2026-11-27：`_freeze(x)` 的**类型面**在编译期就拒（能判的全在编译期，别等运行期）。
//   判据只看静态类型：Ptr / cstruct / Channel / Atomic / 函数 / 闭包 / 句柄类 一律不行。
//   `any` / `var`（infer）/ 泛型参数 编译期看不见 ⇒ 留运行期检查（object_frozen.c 的 fz_check_value）。
//   为什么这条值得单列：这些类型全是"裸内存/句柄/共享可变"，冻了会给用户一个假的安全感
//   （以为跨线程零拷贝是安全的），实际是指针被共享到别的线程。
// 不可冻结类型的**短名**（递归扫描字段/元素时点名用；0 = 可冻结）
static const char* freeze_forbidden_short(TypeKind k) {
    switch (k) {
        case TYPE_PTR:
        case TYPE_PTR_GENERIC: return "Ptr";
        case TYPE_CSTRUCT:     return "cstruct";
        case TYPE_CHANNEL:     return "Channel";
        case TYPE_ATOMIC:      return "Atomic";
        case TYPE_FUNCTION:    return "闭包/函数";
        case TYPE_FILE:        return "File";
        case TYPE_SOCKET:      return "Socket";
        case TYPE_THREAD:      return "Thread";
        case TYPE_FUTURE:      return "Future";
        case TYPE_CLIB:        return "clib";
        case TYPE_CFUNC:       return "cfunc";
        default:               return NULL;
    }
}

// ★ 2026-12-04（压测）：**递归**找 struct 字段 / 容器元素里的不可冻结类型。
//   文档承诺"含 Ptr / cstruct / File / Channel / Atomic / 闭包的数据在编译期就拒"，
//   但原实现只看**顶层**类型 ⇒ `struct H { Ptr[u8] p }` 上 `_freeze(h)` 静默通过
//   （冻结图里仍有一块可写原生内存，跨线程共享就绕过了只读保证）。
//   返回命中的 TypeKind（0 = 没找到）；深度/自引用有上限，宁漏不误报。
static TypeKind freeze_scan_bad_kind(Semantic* s, TypeInfo* t, int depth) {
    if (!t || depth > 16) return TYPE_UNKNOWN;
    if (freeze_forbidden_short(t->kind)) return t->kind;
    switch (t->kind) {
        case TYPE_ARRAY:
            return freeze_scan_bad_kind(s, t->element_type, depth + 1);
        case TYPE_DICT: {
            TypeKind k = freeze_scan_bad_kind(s, t->key_type, depth + 1);
            if (k) return k;
            return freeze_scan_bad_kind(s, t->value_type, depth + 1);
        }
        case TYPE_STRUCT: {
            if (!t->struct_name) return TYPE_UNKNOWN;
            Symbol* sym = s ? scope_resolve(s->current, t->struct_name) : NULL;
            if (!sym && s) sym = scope_resolve_tree_bfs(s->root_scope, t->struct_name);
            if (!sym || !sym->struct_field_types) return TYPE_UNKNOWN;
            for (int i = 0; i < sym->struct_field_count; i++) {
                TypeKind k = freeze_scan_bad_kind(s, sym->struct_field_types[i], depth + 1);
                if (k) return k;
            }
            return TYPE_UNKNOWN;
        }
        default:
            return TYPE_UNKNOWN;
    }
}

void semantic_check_freeze_arg_type(Semantic* s, TypeInfo* t, int line, int column) {
    if (!t) return;
    const char* why = NULL;
    switch (t->kind) {
        case TYPE_PTR:
        case TYPE_PTR_GENERIC:
        case TYPE_CSTRUCT:
            why = "裸内存/原生指针 —— 冻结后别的线程会拿到同一块内存，没有所有权可言";
            break;
        case TYPE_CHANNEL:
            why = "Channel 本来就是跨线程共享的可变通道；请传冻结后的数据本身";
            break;
        case TYPE_ATOMIC:
            why = "Atomic 是唯一允许共享的可变值，与不可变语义冲突";
            break;
        case TYPE_FUNCTION:
            why = "函数对象挂在创建线程的堆上（S4 之前无法保证生命周期）";
            break;
        case TYPE_FILE:
        case TYPE_SOCKET:
            why = "这是句柄，不是数据；跨线程共享句柄另有规则";
            break;
        case TYPE_THREAD:
        case TYPE_FUTURE:
            why = "这是并发控制对象，不能冻结";
            break;
        case TYPE_CLIB:
        case TYPE_CFUNC:
            why = "C 库/回调句柄，不能冻结";
            break;
        default:
            break;   // 常见类型 / any / var / 泛型参数 ⇒ 继续看字段/元素（any 由运行期兜底）
    }
    if (!why) {
        // ★ 2026-12-04（压测）：`struct H { Ptr[u8] p }` 这类"含不可冻结成员的数据"——
        //   原实现只看顶层 ⇒ `_freeze(h)` 静默通过（冻结图里仍有一块可写原生内存）。
        TypeKind bad = freeze_scan_bad_kind(s, t, 0);
        if (!bad) return;
        const char* bn = freeze_forbidden_short(bad);
        error_add_at_fmt(ERR_SEMANTIC, line, column,
            "不能冻结 '%s'：它（或其字段/元素）包含不可冻结的 %s —— 冻结图里仍有一块"
            "可变/可写的东西，跨线程共享就绕过了只读保证。冻结只支持 纯数据"
            "（标量 / string / Array / Dict / struct），这些类型在**编译期**就拒",
            type_to_string(t), bn ? bn : "类型");
        return;
    }
    error_add_at_fmt(ERR_SEMANTIC, line, column,
        "不能冻结 '%s'：%s。冻结只支持 标量 / string / Array / Dict / struct —— "
        "这些类型在**编译期**就拒，不等运行期",
        type_to_string(t), why);
}

// ★ 2026-11-27：**frozen 的编译期拦截**用 —— 这个方法会不会改容器/结构？
//   判据与 WARN_ITER_MUTATE 同一套：内置类型用名字表，struct 用声明里的 `mut`（mut_names）。
//   为什么要独立一个函数：`Frozen[P] p; p.setX(1)` 这种必须在**编译期**报，
//   不能等运行期 FROZEN 位（那要等到真写进去那一刻，而且只在 `any` 路径才拦不住时兜底）。
int semantic_is_mutating_method(const char* struct_name, const char* method_name) {
    if (!method_name) return 0;
    if (type_utils_is_array_element_mutator(method_name) ||
        type_utils_is_dict_element_mutator(method_name)) {
        return 1;
    }
    if (struct_name && struct_name[0]) {
        ObjStructDef* sd = struct_def_find(struct_name);
        if (sd) {
            for (int i = 0; i < sd->mut_count; i++) {
                if (sd->mut_names && sd->mut_names[i] && strcmp(sd->mut_names[i], method_name) == 0) {
                    return 1;
                }
            }
        }
    }
    return 0;
}

static int iter_mut_is_structural(const char* name) {
    static const char* const kNames[] = {
        "add", "insert", "remove", "clear", "pop", "sort", "set", "setdefault"
    };
    for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); i++) {
        if (strcmp(name, kNames[i]) == 0) return 1;
    }
    // ★ 2026-11-26：struct 的"会改结构"方法由**声明**决定（`mut func push(...)`），
    //   不再靠编译器背各模块的方法名表。名字来自 AST/符号表，不来自猜测。
    if (g_iter_mut_struct && g_iter_mut_struct[0]) {
        ObjStructDef* sd = struct_def_find(g_iter_mut_struct);
        if (sd) {
            for (int i = 0; i < sd->mut_count; i++) {
                if (sd->mut_names && sd->mut_names[i] && strcmp(sd->mut_names[i], name) == 0) return 1;
            }
        }
    }
    return 0;
}

static void iter_mut_scan_expr(Ast* e, const char* cname, int is_dict);
static void iter_mut_scan_stmt(Ast* st, const char* cname, int is_dict);

static void iter_mut_warn(Ast* at, const char* cname, const char* what) {
    // 文案与 2026-11-26 的语义变更对齐（旧文案说"边加边遍历"，那是**旧**行为）：
    //   现在循环边界在进入时确定 ⇒ 新增本轮看不到；删除会让后续取元素越界报错。
    warning_add_at_fmt(WARN_ITER_MUTATE, at->line, at->column,
        "for 循环体里对正在遍历的容器 '%s' 做了**结构性修改**（%s）—— "
        "循环边界在**进入时**已确定：新增的元素本轮**看不到**，删除会让后续取元素"
        "**越界报错**（\"遍历中容器被改短了？\"）；"
        "请先把要删/要加的收进临时数组，循环结束后再统一处理",
        cname, what);
}

static void iter_mut_scan_expr(Ast* e, const char* cname, int is_dict) {
    if (!e) return;
    switch (e->kind) {
        case AST_CALL:
            // 实例方法：`容器.remove(...)`（callee 是字段访问，obj 是变量）
            if (e->u.call.callee && e->u.call.callee->kind == AST_FIELD_ACCESS) {
                Ast* obj = e->u.call.callee->u.field_access.obj;
                const char* fn = e->u.call.callee->u.field_access.field_name;
                if (obj && obj->kind == AST_VAR && obj->u.var.name && fn &&
                    strcmp(obj->u.var.name, cname) == 0 && iter_mut_is_structural(fn)) {
                    iter_mut_warn(e, cname, fn);
                }
            }
            for (int i = 0; i < e->u.call.args.count; i++) {
                iter_mut_scan_expr(e->u.call.args.items[i], cname, is_dict);
            }
            return;
        case AST_MODULE_CALL: {
            // ⚠ 两种形状都要认：
            //   ① `容器.remove(...)`（接收者是**变量**）在解析阶段就是 AST_MODULE_CALL，
            //      `module_name` 就是那个变量名、接收者**不占实参位**（见 parser_expr.c 的
            //      parse_dot：变量方法调用"统一创建为 MODULE_CALL，由语义阶段确定具体类型"）；
            //   ② 真模块调用 `arrays.remove(容器, …)`（接收者在第 0 个实参）。
            if (iter_mut_is_structural(e->u.module_call.method_name)) {
                const char* mn = e->u.module_call.module_name;
                int hit = 0;
                if (mn && strcmp(mn, cname) == 0) {
                    hit = 1;
                } else if (e->u.module_call.args.count > 0) {
                    Ast* a0 = e->u.module_call.args.items[0];
                    if (a0 && a0->kind == AST_VAR && a0->u.var.name &&
                        strcmp(a0->u.var.name, cname) == 0) {
                        hit = 1;
                    }
                }
                if (hit) iter_mut_warn(e, cname, e->u.module_call.method_name);
            }
            for (int i = 0; i < e->u.module_call.args.count; i++) {
                iter_mut_scan_expr(e->u.module_call.args.items[i], cname, is_dict);
            }
            return;
        }
        case AST_BINOP:
            iter_mut_scan_expr(e->u.binop.l, cname, is_dict);
            iter_mut_scan_expr(e->u.binop.r, cname, is_dict);
            return;
        case AST_UNARY:
            iter_mut_scan_expr(e->u.unary.operand, cname, is_dict);
            return;
        case AST_INDEX: {
            // ⚠ 这里**只下探、不报警**：`d["k"]` 绝大多数是**读**（`_str(d[k])`）。
            //   字典加键只在"赋值目标"位置才算结构性修改 ⇒ 见 AST_ASSIGN 那两支。
            iter_mut_scan_expr(e->u.index.obj, cname, is_dict);
            iter_mut_scan_expr(e->u.index.index, cname, is_dict);
            return;
        }
        case AST_INDEX_ASSIGN: {
            Ast* obj = e->u.index_assign.obj;
            if (is_dict && obj && obj->kind == AST_VAR && obj->u.var.name &&
                strcmp(obj->u.var.name, cname) == 0) {
                iter_mut_warn(e, cname, "字典新增键");
            }
            iter_mut_scan_expr(e->u.index_assign.value, cname, is_dict);
            return;
        }
        case AST_ASSIGN: {
            // `d["k"] = v`（字典加键）在"表达式语句"里就是 AST_EXPR_STMT → AST_ASSIGN，
            //   目标在 targets[0]（AST_INDEX）⇒ 要单独判"目标"，**读**不报警。
            for (int i = 0; i < e->u.assign.name_count; i++) {
                Ast* tgt = e->u.assign.targets ? e->u.assign.targets[i] : NULL;
                if (is_dict && tgt && tgt->kind == AST_INDEX && tgt->u.index.obj &&
                    tgt->u.index.obj->kind == AST_VAR && tgt->u.index.obj->u.var.name &&
                    strcmp(tgt->u.index.obj->u.var.name, cname) == 0) {
                    iter_mut_warn(tgt, cname, "字典新增键");
                }
                iter_mut_scan_expr(tgt, cname, is_dict);
            }
            iter_mut_scan_expr(e->u.assign.value, cname, is_dict);
            return;
        }
        case AST_TYPE_CHECK:
            iter_mut_scan_expr(e->u.type_check.expr, cname, is_dict);
            return;
        default:
            return;
    }
}

static void iter_mut_scan_stmt(Ast* st, const char* cname, int is_dict) {
    if (!st) return;
    switch (st->kind) {
        case AST_BLOCK:
            for (int i = 0; i < st->u.block.count; i++) {
                iter_mut_scan_stmt(st->u.block.items[i], cname, is_dict);
            }
            return;
        case AST_IF:
            iter_mut_scan_expr(st->u.if_.cond, cname, is_dict);
            iter_mut_scan_stmt(st->u.if_.then, cname, is_dict);
            iter_mut_scan_stmt(st->u.if_.else_, cname, is_dict);
            return;
        case AST_WHILE:
            iter_mut_scan_expr(st->u.while_.cond, cname, is_dict);
            iter_mut_scan_stmt(st->u.while_.body, cname, is_dict);
            return;
        case AST_FOR:
            iter_mut_scan_stmt(st->u.for_.body, cname, is_dict);
            return;
        case AST_SWITCH:
            for (int i = 0; i < st->u.switch_.case_count; i++) {
                iter_mut_scan_stmt(st->u.switch_.cases[i].body, cname, is_dict);
            }
            iter_mut_scan_stmt(st->u.switch_.default_body, cname, is_dict);
            return;
        case AST_TRY:
            iter_mut_scan_stmt(st->u.try_.try_body, cname, is_dict);
            iter_mut_scan_stmt(st->u.try_.catch_body, cname, is_dict);
            iter_mut_scan_stmt(st->u.try_.finally_body, cname, is_dict);
            return;
        case AST_EXPR_STMT:
            iter_mut_scan_expr(st->u.expr_stmt.expr, cname, is_dict);
            return;
        case AST_VAR_DECL:
            iter_mut_scan_expr(st->u.var_decl.init, cname, is_dict);
            return;
        case AST_ASSIGN:
            // 交给表达式侧的统一实现（它同时处理"目标里带字典下标"的那种）
            iter_mut_scan_expr(st, cname, is_dict);
            return;
        case AST_COMPOUND_ASSIGN:
            iter_mut_scan_expr(st->u.compound_assign.value, cname, is_dict);
            return;
        case AST_INDEX_ASSIGN:
            iter_mut_scan_expr(st, cname, is_dict);
            return;
        case AST_RETURN:
            iter_mut_scan_expr(st->u.ret, cname, is_dict);
            return;
        case AST_THROW:
            iter_mut_scan_expr(st->u.throw_.expr, cname, is_dict);
            return;
        default:
            return;   // ⚠ 刻意不下探 FUNC_DEF / 其它：lambda 里可能是"稍后再改"
    }
}

// 对外入口：容器遍历（`for 容器 to x`）时检查循环体里有没有对**同一个变量**的结构性修改。
//   is_dict = 1 时把"索引赋值"也当作结构性修改（字典加键）；数组的 `arr[i]=v` 不报。
void semantic_check_iter_mutation(const char* container_name, Ast* body, int is_dict,
                                  const char* struct_name) {
    if (!container_name || !body) return;
    const char* saved = g_iter_mut_struct;
    g_iter_mut_struct = (struct_name && struct_name[0]) ? struct_name : NULL;
    iter_mut_scan_stmt(body, container_name, is_dict);
    g_iter_mut_struct = saved;
}

// ============================================================================
// 泛型参数 → native 形参：**两段式需求推断**（B 方案，2026-10-02）
// ----------------------------------------------------------------------------
// 为什么不干脆在 `type_is_compatible` 里全局收紧 `source == GENERIC_PARAM`：
//   · 本编译器**不做实例化后复查**泛型函数体 ⇒ 定义处一刀切会拒掉大量合法泛型代码
//     （实测误伤 4 个用例：`identity[T](v)`、`new Result[T](data=val)`、
//      `Array[int] out = stack.pop()`、struct 内 `value = v`）
//   · 用户层"传错类型"只是**动态行为**（Value 自带 tag，且赋值/实参/返回会插**运行期转换**：
//     实测 `to_str(42)` → "42"、`int y = "中"` 是可捕获抛错）⇒ 不构成 UB
//   · 真正会**访存越界**的只有 native 边界：C 侧 `val_as_obj / val_as_int` 是无校验盲转 ✗
// 实测（洞）：`func hexit[T](T x):string { return strings.to_hex(x) }` + `hexit(42)`
//   ⇒ 编译通过、运行期 exit=0xC0000005 ✗
// 两段式：
//   ① 收集（本函数）：定义处把 native 形参的具体类型要求记到**当前泛型函数**头上，不报错
//   ② 校验（semantic_check_generic_requirements）：调用点用推断出的类型实参判
//   ⇒ `hexit("中")` 合法 ✓、`hexit(42)` 编译期报错 ✓（既准又不误伤）
// 调用约定：容器的**元素 mutator**（add/insert/set）不要调用本函数 —— 那是"存入"（Value 带 tag、
//   不越界），且泛型 push 是合法写法（`func push[T](Array[T] a, T v) { a.add(v) }` ✓）
// ⚠ 返回 1 时调用方**必须跳过后续的常规类型比较**：泛型参数存在"两种表示"的可能（TYPE_GENERIC_PARAM，
//   或历史遗留的"TYPE_STRUCT + struct_name=T"占位），而 `type_is_compatible` 的兜底只认前者
//   ⇒ 不跳过就会在"记了需求"之后再报一遍常规错（实测：实例式 `s.eq_ignore_case(x)` ✗）
//   ★ 2026-10-03 产生端根治后：**AST 路径只产生 TYPE_GENERIC_PARAM**（parser 的 func/struct/face
//     三处声明统一转换 ✓）；下面兼容占位的那条分支保留，只为兜住**跨模块缓存/外部符号表**里的旧内容 ✓
// 返回：1 = 本实参已由需求机制接管（记了需求，或已就地兜底报错）⇒ 跳过常规比较
//       0 = 不归本判据管（不是泛型参数 / 形参没声明类型 / "struct T" 但不是本函数的参数）⇒ 照常比较
int semantic_check_native_arg(Semantic* s, Ast* ast, TypeInfo* arg_type, TypeKind expected,
                              const char* callee_desc, int arg_index) {
    if (!ast || !arg_type || expected == TYPE_ANY) return 0;

    // ② **可空值 → 非可空 native 形参**：与泛型同族，必须拦（2026-10-02）
    //   实测：`string? s = null; strings.to_hex(s)` ⇒ 编译通过、运行期 exit=0xC0000005 ✗
    //   （native 侧 `val_as_obj(args[0])` 对 null 直接解引用；`_uint8`/`val_as_int` 之类则拿到垃圾值）
    //   口径：native 形参**没有可空标记** ⇒ 静态可空类型一律不许直传（要传就先收窄：x as T / _str(x) ✓）
    if (arg_type->nullable) {
        // ★ 2026-11-18（F2·L2）：**早退收窄**之后不报 —— `if s == null { return }` 保证
        //   本行之后的 s 一定非空（否则执行不到这里）。收窄集合由 visit_control 维护。
        //   ⚠ 分支内的 `if s != null { … }` 走的是影子符号（nullable 已清），不经过这里 ✓
        if (ast->kind == AST_VAR && ast->u.var.name && sem_null_narrowed(s, ast->u.var.name)) {
            return 0;   // 按"已收窄"处理：跳过可空拦截，继续走后面的常规检查
        }
        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                 "可空值不能直接传给 %s 的第 %d 个参数（期望非可空的具体类型 '%s'）\n"
                 "  提示: native 侧**没有 null 校验**（盲转会崩）⇒ 请先收窄：`if x is %s { ... }`（is 收窄对可空类型有效 ✓），\n"
                 "        或显式转换 `x as %s` / `_str(x)` / `_int(x)`（⚠ `if x != null` 不构成收窄 ✗）",
                 callee_desc ? callee_desc : "native 方法", arg_index + 1,
                 type_kind_to_string(expected),      // 「期望非可空的具体类型 '%s'」
                 type_kind_to_string(expected),      // 「if x is %s { ... }」
                 type_kind_to_string(expected));     // 「x as %s」
        return 1;
    }

    // ★ 2026-11-15：**null 字面量** → 具体类型形参 ⇒ 拦
    //   上面那一关拦得住"可空类型"，但 null **字面量**的静态类型是 TYPE_NULL（非可空），
    //   会一路走到 type_is_compatible（null 与谁都兼容）⇒ 实测 `times.format(0, null)`
    //   编译通过、运行期 native 侧 `(ObjString*)val_as_obj(args[1])->chars` 直接 0xC0000005 ✗
    if (arg_type->kind == TYPE_NULL && expected != TYPE_ANY && expected != TYPE_NULL
        && expected != TYPE_UNKNOWN) {
        error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                 "null 不能传给 %s 的第 %d 个参数（期望 '%s'）\n"
                 "  提示: native 侧**不做 null 校验**（盲转会崩）⇒ 请声明成 '%s?' 并先用 is 收窄，或给个默认值",
                 callee_desc ? callee_desc : "native 方法", arg_index + 1,
                 type_kind_to_string(expected), type_kind_to_string(expected));
        return 1;
    }

    // 只认"泛型参数"：主路径是 TYPE_GENERIC_PARAM ✓；另兼容历史遗留的
    // TYPE_STRUCT + struct_name="T" 占位 —— 2026-10-03 产生端根治后 **AST 路径不再产生它**，
    // 这条兼容只为兜住**跨模块缓存/外部符号表**里的旧内容（见 type_substitute 同处说明 ✓）
    int looks_generic = (arg_type->kind == TYPE_GENERIC_PARAM) ||
                        (arg_type->kind == TYPE_STRUCT && arg_type->struct_name != NULL);
    if (!looks_generic) return 0;

    const char* nm = (arg_type->kind == TYPE_GENERIC_PARAM) ? arg_type->type_param_name
                                                           : arg_type->struct_name;
    if (!nm) return 0;

    // ① 是**当前泛型函数**（或**当前泛型 struct 的方法体**）声明的类型参数 ⇒ 记需求，交给调用点判
    //    （本函数不报错，并**接管**该实参：调用方跳过常规比较 ✓）
    //    ⚠ 若该类型参数写了**具体类型约束**（`[T: string]`）⇒ **定义处**就能判、不用等调用点 ✓
    //      （约束与 native 形参相容 ⇒ 直接放行 ✓；不相容 ⇒ 定义处报错，意图写清了不该有歧义 ✗）
    if (s && s->cur_generic_func) {
        Ast* f = s->cur_generic_func;
        for (int i = 0; i < f->u.func.type_param_count; i++) {
            if (f->u.func.type_params[i] && strcmp(f->u.func.type_params[i], nm) == 0) {
                // 约束**优先从实参类型自身读**（`resolve_generic_in_type` 会把约束写进
                //   TypeInfo.constraint_name ✓，字段/方法签名/函数参数都生效）；
                //   读不到再按所有者（当前函数）的声明表找 ✓
                const char* cons = arg_type->constraint_name
                                       ? arg_type->constraint_name
                                       : (f->u.func.type_param_constraints ? f->u.func.type_param_constraints[i] : NULL);
                // ★ struct 方法体的兜底（2026-10-03 实测）：方法 AST **不携带**接收者 struct 的约束 ✗，
                //   实参类型（如 `self.value`）也没有 constraint_name ✗ —— 约束只在 `cur_generic_struct`
                //   的声明表里（调试打印：arg_cons=null、method_cons0=null、cur_struct=int ✓）⇒ 回查它 ✓
                if (!cons && s->cur_generic_struct &&
                    s->cur_generic_struct->u.struct_def.type_param_constraints &&
                    i < s->cur_generic_struct->u.struct_def.type_param_count) {
                    cons = s->cur_generic_struct->u.struct_def.type_param_constraints[i];
                }
                TypeKind ck = semantic_constraint_builtin_kind(cons);
                if (ck != TYPE_UNKNOWN) {
                    if (expected == ck) return 1;   // 约束已保证 native 形参相容 ✓（无需记需求）
                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                             "泛型参数 '%s' 约束为 '%s'，但 %s 的第 %d 个参数期望 '%s' —— 两者不相容",
                             nm, cons, callee_desc ? callee_desc : "native 方法", arg_index + 1,
                             type_kind_to_string(expected));
                    return 1;
                }
                semantic_record_generic_requirement(s, nm, expected, ast->line, callee_desc);
                return 1;
            }
        }
    }
    // 泛型 struct 的方法体：T 是**接收者 struct** 的类型参数（本字段由 visit_type_def 设置 ✓）
    if (s && s->cur_generic_struct && s->cur_struct_method_name) {
        Ast* sd = s->cur_generic_struct;
        for (int i = 0; i < sd->u.struct_def.type_param_count; i++) {
            if (sd->u.struct_def.type_params && sd->u.struct_def.type_params[i] &&
                strcmp(sd->u.struct_def.type_params[i], nm) == 0) {
                // 同函数侧：**优先读实参类型自身**的 constraint_name（struct 字段/方法签名里的 T
                //   在 resolve_generic_in_type 时就被写上了 ✓，比回查 struct 声明表更可靠）
                const char* cons = arg_type->constraint_name
                                       ? arg_type->constraint_name
                                       : (sd->u.struct_def.type_param_constraints
                                              ? sd->u.struct_def.type_param_constraints[i] : NULL);
                TypeKind ck = semantic_constraint_builtin_kind(cons);
                if (ck != TYPE_UNKNOWN) {
                    if (expected == ck) return 1;   // 约束已保证 ✓
                    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
                             "泛型参数 '%s' 约束为 '%s'，但 %s 的第 %d 个参数期望 '%s' —— 两者不相容",
                             nm, cons, callee_desc ? callee_desc : "native 方法", arg_index + 1,
                             type_kind_to_string(expected));
                    return 1;
                }
                semantic_record_generic_requirement(s, nm, expected, ast->line, callee_desc);
                return 1;
            }
        }
    }

    // 兜底：不是当前泛型函数的类型参数（例如来自**泛型 struct 的方法体** / 外层闭包）⇒ 就地报错，
    //   比"静默放过去"好（这类路径在调用点查不到 —— struct 泛型参数的绑定来自接收者，B 暂不覆盖 ✓）
    if (arg_type->kind != TYPE_GENERIC_PARAM) return 0;   // "struct T" 但不是本函数的参数 ⇒ 交给常规比较

    error_add_at_fmt(ERR_SEMANTIC, ast->line, ast->column,
             "泛型参数 '%s' 的类型在编译期未知，不能直接传给 %s 的第 %d 个参数（期望具体类型 '%s'）\n"
             "  提示: 先显式转换（_str() / _int() / as 具体类型），或把该调用放到具体类型上再做",
             nm, callee_desc ? callee_desc : "native 方法", arg_index + 1,
             type_kind_to_string(expected));
    return 1;
}

// ① 收集：记一条需求（按 函数+参数+期望类型 去重）
void semantic_record_generic_requirement(Semantic* s, const char* param_name, TypeKind expected,
                                         int line, const char* callee) {
    if (!s || !param_name) return;
    // 所有者二选一：**泛型函数**（cur_generic_func）或 **泛型 struct 的方法**（cur_generic_struct
    //   + cur_struct_method_name）。方法需求的 func_name 存**方法名**、owner_struct 存 struct 名 ✓
    const char* fname = NULL;
    const char* owner = NULL;
    // ⚠ **方法优先**：泛型 struct 的方法 AST 也带 struct 的 type_params（type_param_count > 0）
    //   ⇒ `cur_generic_func` 在方法体里**也会**被设上（visit 路径自己设的）✗。若先判函数分支，
    //   方法需求就会被记成"自由函数 bad"（owner=NULL）⇒ 调用点（owner=Cell）永远对不上 ✗（实测）
    if (s->cur_generic_struct && s->cur_struct_method_name) {
        fname = s->cur_struct_method_name;
        owner = s->cur_generic_struct->u.struct_def.name;
    } else if (s->cur_generic_func) {
        fname = s->cur_generic_func->u.func.name;
    }
    if (!fname) return;

    for (int i = 0; i < s->req_count; i++) {
        GenericRequirement* r = &s->reqs[i];
        if (r->func_name && strcmp(r->func_name, fname) == 0 &&
            r->param_name && strcmp(r->param_name, param_name) == 0 &&
            r->expected == expected &&
            ((!r->owner_struct && !owner) ||
             (r->owner_struct && owner && strcmp(r->owner_struct, owner) == 0))) {
            return;   // 已有同一条需求 ✓
        }
    }
    if (s->req_count >= s->req_capacity) {
        int cap = s->req_capacity ? s->req_capacity * 2 : 16;
        GenericRequirement* nr = (GenericRequirement*)realloc(s->reqs, sizeof(GenericRequirement) * cap);
        if (!nr) return;   // 分配失败：静默跳过（后续调用点不校验 ⇒ 退回旧行为，不致命）
        s->reqs = nr;
        s->req_capacity = cap;
    }
    GenericRequirement* r = &s->reqs[s->req_count++];
    r->func_name = strdup(fname);
    r->owner_struct = owner ? strdup(owner) : NULL;
    r->param_name = strdup(param_name);
    r->expected = expected;
    r->line = line;
    r->callee = callee ? strdup(callee) : NULL;
}

// ② 校验：调用点用推断出的类型实参逐条校验需求（func_name/param_name 精确匹配）
void semantic_check_generic_requirements(Semantic* s, const char* owner_struct, const char* func_name,
                                         const char* param_name, TypeInfo* actual, Ast* call_ast) {
    if (!s || !func_name || !param_name || !actual || !call_ast) return;
    if (actual->kind == TYPE_ANY) return;   // 推断不出来 ⇒ 不判（与 face 约束校验同一口径 ✓）

    for (int i = 0; i < s->req_count; i++) {
        GenericRequirement* r = &s->reqs[i];
        if (!r->func_name || !r->param_name) continue;
        // 所有者必须同类同源：自由函数（两边都无 owner）或同一个 struct 的方法 ✓
        int owner_match = ((!r->owner_struct && !owner_struct) ||
                           (r->owner_struct && owner_struct &&
                            strcmp(r->owner_struct, owner_struct) == 0));
        if (!owner_match) continue;
        if (strcmp(r->func_name, func_name) != 0) continue;
        if (strcmp(r->param_name, param_name) != 0) continue;

        TypeInfo expected_ti;
        memset(&expected_ti, 0, sizeof(expected_ti));
        expected_ti.kind = r->expected;
        int ok = (actual->kind == r->expected) ||
                 (type_is_compatible(&expected_ti, actual) != 0);
        if (ok) continue;

        error_add_at_fmt(ERR_SEMANTIC, call_ast->line, call_ast->column,
                 "泛型参数 '%s' 的需求不满足: %s 要求它兼容 '%s'"
                 "（定义处第 %d 行把它用在了 %s 的 native 形参上），但这里推断出的是 '%s'\n"
                 "  提示: 换满足该需求的类型实参，或先显式转换（_str() / _int() / as 具体类型）",
                 param_name, func_name, type_kind_to_string(r->expected), r->line,
                 r->callee ? r->callee : "native", type_kind_to_string(actual->kind));
    }
}

// **登记**一个待复查的调用点（顺序无关的关键；见 leno_semantic.h 的 PendingReqCheck 说明）
//   ⚠ 只存 actual 的 **kind**（需求侧比较用的就是 kind ✓）⇒ 原 TypeInfo 之后被释放也不影响 ✓
void semantic_record_pending_req_check(Semantic* s, const char* owner_struct, const char* func_name,
                                       const char* param_name, TypeInfo* actual, Ast* call_ast) {
    if (!s || !func_name || !param_name || !actual || !call_ast) return;
    if (s->pending_count >= s->pending_capacity) {
        int cap = s->pending_capacity ? s->pending_capacity * 2 : 32;
        PendingReqCheck* np = (PendingReqCheck*)realloc(s->pending, sizeof(PendingReqCheck) * cap);
        if (!np) return;   // 分配失败：跳过（最坏情况退回"当场判"的旧行为，不致命 ✓）
        s->pending = np;
        s->pending_capacity = cap;
    }
    PendingReqCheck* p = &s->pending[s->pending_count++];
    p->call_ast = call_ast;
    p->owner_struct = owner_struct ? strdup(owner_struct) : NULL;
    p->func_name = strdup(func_name);
    p->param_name = strdup(param_name);
    p->actual = type_new(actual->kind);
    p->re_infer = 0;
}

// 登记"**收尾重新推断**的泛型调用"（调用点那一刻函数定义还没解析完 ⇒ 推断退化成 any ✗）
void semantic_record_pending_generic_call(Semantic* s, const char* callee_name, Ast* call_ast) {
    if (!s || !callee_name || !call_ast) return;
    for (int i = 0; i < s->pending_count; i++) {   // 同一调用点只登记一次 ✓
        if (s->pending[i].re_infer && s->pending[i].call_ast == call_ast) return;
    }
    if (s->pending_count >= s->pending_capacity) {
        int cap = s->pending_capacity ? s->pending_capacity * 2 : 32;
        PendingReqCheck* np = (PendingReqCheck*)realloc(s->pending, sizeof(PendingReqCheck) * cap);
        if (!np) return;
        s->pending = np;
        s->pending_capacity = cap;
    }
    PendingReqCheck* p = &s->pending[s->pending_count++];
    p->call_ast = call_ast;
    p->owner_struct = NULL;
    p->func_name = strdup(callee_name);
    p->param_name = NULL;
    p->actual = NULL;
    p->re_infer = 1;
}

// **收尾复查**（semantic_analyze / _module 末尾调用）：此时所有定义体都访问完 ⇒ 需求表完整 ✓
void semantic_flush_pending_req_checks(Semantic* s) {
    if (!s) return;
    for (int i = 0; i < s->pending_count; i++) {
        PendingReqCheck* p = &s->pending[i];

        // 调用点推不出类型实参的（"调用在前、定义在后"）⇒ 这里用**已完整**的定义重新推断 ✓
        if (p->re_infer) {
            Ast* fd = func_table_find(&s->func_table, p->func_name);
            if (!fd || fd->kind != AST_FUNC_DEF || !fd->u.func.body) continue;
            int n = fd->u.func.type_param_count;
            if (n <= 0) continue;

            TypeInfo** binds = (TypeInfo**)calloc((size_t)n, sizeof(TypeInfo*));
            if (!binds) continue;
            for (int a = 0; a < p->call_ast->u.call.args.count && a < fd->u.func.pcnt; a++) {
                TypeInfo* pt = fd->u.func.param_types[a];
                TypeInfo* at = infer_expr_type(s, p->call_ast->u.call.args.items[a]);
                if (pt && at) infer_generic_bindings(pt, at, fd->u.func.type_params, binds, n);
                if (at) type_free(at);
            }
            for (int k = 0; k < n; k++) {
                if (!binds[k]) continue;
                semantic_check_generic_requirements(s, NULL, p->func_name,
                                                    fd->u.func.type_params[k], binds[k], p->call_ast);
                type_free(binds[k]);
            }
            free(binds);
            continue;
        }

        semantic_check_generic_requirements(s, p->owner_struct, p->func_name, p->param_name,
                                            p->actual, p->call_ast);
    }
}

// 清理需求表（语义分析收尾时调用）
void semantic_free_generic_requirements(Semantic* s) {
    if (!s) return;
    for (int i = 0; i < s->req_count; i++) {
        free(s->reqs[i].func_name);
        free(s->reqs[i].owner_struct);
        free(s->reqs[i].param_name);
        free(s->reqs[i].callee);
    }
    free(s->reqs);
    s->reqs = NULL;
    s->req_count = 0;
    s->req_capacity = 0;

    // 待复查表（B 方案 · 顺序无关）
    for (int i = 0; i < s->pending_count; i++) {
        free(s->pending[i].owner_struct);
        free(s->pending[i].func_name);
        free(s->pending[i].param_name);
        if (s->pending[i].actual) type_free(s->pending[i].actual);
    }
    free(s->pending);
    s->pending = NULL;
    s->pending_count = 0;
    s->pending_capacity = 0;
}

// ============================================================================
// 字段"改过名"的迁移提示（2026-11-20）
// ----------------------------------------------------------------------------
// 为什么单独一张表：字段不存在时编译器只会说「struct 'X' 没有字段 'y'」+ 相似名建议，
//   而"这个字段是**改名**了、新名字是什么、旧值怎么换算"只有编译器知道。少这一句，用户
//   要么猜名字，要么把旧语义的 `-1` 留在原地 ⇒ **静默差一格**（最坏的那种）。
// 记录：`RegexMatch.end`（半开，v3.2.7～v3.2.43）⇒ `RegexMatch.last`（闭区间末位，v3.2.44 起）
//   —— 语言口径统一成闭区间，见 LenoDocsSrc/site/区间口径约定.html ✓
// ⚠ 报错入口有两处（visit_field_access.inc 与 semantic_type.c 的推断分支）⇒ 都先问这里，
//   文案**逐字一致** ⇒ 编译器按文案去重，用户只看到一条 ✓
// ⚠ 仓内 + 下游项目都迁移完成后这条可删（删之前 grep 一遍 `\.end\b` 确认没人再写）✓
// ============================================================================
const char* semantic_renamed_field_hint(const char* type_name, const char* field_name) {
    if (!type_name || !field_name) return NULL;
    static const struct { const char* type_name; const char* old_name; const char* msg; } TBL[] = {
        { "RegexMatch", "end",
          "struct 'RegexMatch' 没有字段 'end' —— 它**改名**了：2026-11-20 起下标口径统一成"
          "**闭区间**，闭区间末位叫 'last'（== 旧 end - 1）。切片写 `s[m.start : m.last]`；"
          "确实要\"不含末尾\"的旧值请写 `m.last + 1`" },
    };
    for (size_t i = 0; i < sizeof(TBL) / sizeof(TBL[0]); i++) {
        if (strcmp(TBL[i].type_name, type_name) == 0 && strcmp(TBL[i].old_name, field_name) == 0) {
            return TBL[i].msg;
        }
    }
    return NULL;
}

// 类型树里含未约束的类型形参（TYPE_GENERIC_PARAM）？
//   ★ 2026-12-02（M15，`.lenosymc` v51）：跨模块函数调用的实参检查改为优先按符号表里的
//   **完整**参数类型（`ModuleFuncSymbol::param_type_infos`）判定 —— 这是唯一能覆盖
//   `Array[SongRow]` 元素类型的数据来源。但泛型函数的形参（`Array[T]`、`Dict[K,V]`）
//   在调用点没有做类型实参代入 ⇒ 拿占位符比真类型必然误报 ⇒ 整位跳过（宁漏不误报）。
//   递归覆盖 Array / Dict / Ptr / Thread / func / 泛型实参。
int semantic_type_has_placeholder_param(TypeInfo* t) {
    if (!t) return 0;
    if (t->kind == TYPE_GENERIC_PARAM) return 1;
    switch (t->kind) {
        case TYPE_ARRAY:
        case TYPE_PTR_GENERIC:
        case TYPE_THREAD:
        case TYPE_CHANNEL:   // ★ 2026-12-02：与 Thread 同槽，元素里可能藏未代入的 T
        case TYPE_FUTURE:
            return semantic_type_has_placeholder_param(t->element_type);
        case TYPE_DICT:
            return semantic_type_has_placeholder_param(t->key_type) ||
                   semantic_type_has_placeholder_param(t->value_type);
        case TYPE_FUNCTION:
        case TYPE_MULTI_RET:
            if (semantic_type_has_placeholder_param(t->return_type)) return 1;
            for (int i = 0; i < t->param_count; i++) {
                if (semantic_type_has_placeholder_param(t->param_types[i])) return 1;
            }
            return 0;
        default:
            break;
    }
    for (int i = 0; i < t->generic_count; i++) {
        if (semantic_type_has_placeholder_param(t->generic_args[i])) return 1;
    }
    return 0;
}

// 跨模块实参检查专用的宽松兼容判据（见 semantic_internal.h 的说明）
//   与 type_is_compatible 的差异：**任一位置是 any ⇒ 视为未知、放行**（含函数类型内部）。
//   Array / Dict 的元素按 type_is_compatible 的既有口径（`Array[any]` 不接受具体元素数组），
//   只在**递归到元素之后**才放宽 any —— 这样 `Array[func(...):any]` 与
//   `Array[func(...):void]` 能对上，而 `Array[any]` vs `Array[SongRow]` 仍然照旧。
int semantic_type_compatible_loose(TypeInfo* want, TypeInfo* got) {
    if (!want || !got) return 1;                    // 一侧没有信息 ⇒ 不判
    if (want->kind == TYPE_ANY || got->kind == TYPE_ANY) return 1;
    if (want->kind == TYPE_GENERIC_PARAM || got->kind == TYPE_GENERIC_PARAM) return 1;

    if (want->kind == TYPE_ARRAY && got->kind == TYPE_ARRAY) {
        if (!want->element_type) return 1;          // 裸 Array 形参 = 无约束 ✓
        if (!got->element_type) return 1;           // `[]` 字面量
        if (got->element_type->kind == TYPE_ANY) {  // 与 type_is_compatible 同口径
            return (want->element_type->kind == TYPE_ANY);
        }
        if (want->element_type->kind == TYPE_ANY) return 0;
        return semantic_type_compatible_loose(want->element_type, got->element_type);
    }
    if (want->kind == TYPE_DICT && got->kind == TYPE_DICT) {
        if (!want->key_type && !want->value_type) return 1;
        if (!got->key_type && !got->value_type) return 1;
        if (!want->key_type || !want->value_type) return 1;
        if (!got->key_type || !got->value_type) return 0;
        return semantic_type_compatible_loose(want->key_type, got->key_type) &&
               semantic_type_compatible_loose(want->value_type, got->value_type);
    }
    if (want->kind == TYPE_FUNCTION && got->kind == TYPE_FUNCTION) {
        int wp = want->param_types ? want->param_count : 0;
        int gp = got->param_types ? got->param_count : 0;
        if (wp != gp) return 0;                     // 参数个数不同 ⇒ 真的不匹配
        for (int i = 0; i < wp; i++) {
            if (!semantic_type_compatible_loose(want->param_types[i], got->param_types[i])) return 0;
        }
        // 返回类型：闭包常被推成 any / void 混淆 ⇒ 交给 loose（any 已放行）
        return semantic_type_compatible_loose(want->return_type, got->return_type);
    }
    return type_is_compatible(want, got);
}

// ============================================================================
// impl 声明的 face **类型实参**登记（2026-12-04，压测发现）
// ----------------------------------------------------------------------------
// 场景：`struct IntCmp impl Cmp[int]` ⇒ `Cmp[string] c = new IntCmp()` 必须报错
//   （运行期 `c.cmp("x")` 会进 `cmp(int)`）。此前 `struct_implements_face` 只比名字 ⇒ 静默通过。
// 做法：把每项实参**先深拷贝、再 resolve_alias_in_type**（别名/模块限定名与检查点同口径），
//   然后交给 object_face.c 的旁路表（type.c 的 struct→face 分支查它）。
// 为什么拷一份：不能改 AST 里的 TypeInfo（同一份 AST 可能被多次读）；旁路表自己要活到
//   编译结束（type_copy + type_free 自管）。
// 只登记**本模块**（跨模块 module_symbol_table 目前不存 impl 实参 ⇒ 那边"未知就放行"）。
// ============================================================================
void semantic_register_struct_impl_args(Semantic* s, Ast* sd) {
    if (!s || !sd || sd->kind != AST_STRUCT_DEF) return;
    if (!sd->u.struct_def.name) return;
    int ic = sd->u.struct_def.impl_count;
    if (ic <= 0 || !sd->u.struct_def.impl_names || !sd->u.struct_def.impl_type_args) return;

    for (int i = 0; i < ic; i++) {
        const char* fname = sd->u.struct_def.impl_names[i];
        TypeInfo** src = sd->u.struct_def.impl_type_args[i];
        int n = sd->u.struct_def.impl_type_arg_counts ? sd->u.struct_def.impl_type_arg_counts[i] : 0;
        if (!fname || n <= 0 || !src) continue;   // 非泛型 face（`impl Speaker`）⇒ 不登记

        TypeInfo** cps = (TypeInfo**)calloc((size_t)n, sizeof(TypeInfo*));
        if (!cps) continue;
        int ok = 1;
        for (int k = 0; k < n; k++) {
            cps[k] = type_copy(src[k]);
            if (!cps[k]) { ok = 0; break; }
            resolve_alias_in_type(s, &cps[k], sd->line);   // 原地替换（可能 type_free 旧值）
        }
        if (ok) {
            face_impl_args_register(sd->u.struct_def.name, fname, cps, n);
        }
        for (int k = 0; k < n; k++) {
            if (cps[k]) type_free(cps[k]);
        }
        free(cps);
    }
}

// ★ 2026-12-04（压测）：泛型字段默认值的两条判据（见 semantic_internal.h 的说明）。
//   为什么需要：`struct Box[T] { T v = 0 }` 的默认值检查走的是 type_is_compatible(T, int)，
//   而 TYPE_GENERIC_PARAM 对任何类型都兼容 ⇒ 零诊断；实例化成 `Box[string]` 后字段里
//   装着 int 0，`string s = b.v` 却按 string 静态通过（实测打出 "0" ✗ 静默错值）。
int type_utils_mentions_generic_param(const TypeInfo* t) {
    if (!t) return 0;
    if (t->kind == TYPE_GENERIC_PARAM) return 1;
    if (type_utils_mentions_generic_param(t->element_type)) return 1;
    if (type_utils_mentions_generic_param(t->key_type)) return 1;
    if (type_utils_mentions_generic_param(t->value_type)) return 1;
    if (type_utils_mentions_generic_param(t->return_type)) return 1;
    for (int i = 0; i < t->param_count; i++) {
        if (type_utils_mentions_generic_param(t->param_types[i])) return 1;
    }
    for (int i = 0; i < t->generic_count; i++) {
        if (type_utils_mentions_generic_param(t->generic_args[i])) return 1;
    }
    return 0;
}

int type_utils_is_generic_default_safe(const TypeInfo* t) {
    if (!t) return 1;                       // 推不出类型 ⇒ 宁漏不误报
    switch (t->kind) {
        case TYPE_ANY:
        case TYPE_NULL:
        case TYPE_UNKNOWN:
        case TYPE_GENERIC_PARAM:
            return 1;
        case TYPE_ARRAY:                    // `[]` ⇒ Array[any] ✓；`[1,2]` ⇒ Array[int] ✗
            return type_utils_is_generic_default_safe(t->element_type);
        case TYPE_DICT:                     // `{}` ✓
            return type_utils_is_generic_default_safe(t->key_type) &&
                   type_utils_is_generic_default_safe(t->value_type);
        case TYPE_PTR_GENERIC:
            return type_utils_is_generic_default_safe(t->element_type);
        default:
            return 0;                       // 具体标量 / struct / 函数 … ⇒ 某个 T 下必错
    }
}

// ★ 2026-12-04（压测）：**具体值流入类型形参 T** 的判据（警告用，见 WARN_GENERIC_CONCRETE_VALUE）。
//   场景：泛型函数/方法体里 `func f[T](...): T { return 0 }`、`self.v = 0`（v 的类型是 T）。
//   T 具体是什么要到调用点才知道 ⇒ 定义处判不了错；但"具体标量写进 T"只对部分类型实参成立，
//   实例化成别的类型时返回值/字段里会静默装着不匹配的值 ⇒ 用警告点名。
//   安全值（null / any / 泛型形参 / 空容器）与"约束为具体内建类型且匹配"的不报。
// ★ 2026-12-04（压测）：收集一棵类型树里**可能是类型参数名**的标识符。
//   为什么要连 TYPE_STRUCT 一起收：显式类型实参写成 `err[U](…)`（U 是外层函数的类型形参）时，
//   解析器/代入链会留下**历史遗留形态** `TYPE_STRUCT("U")`（不是 TYPE_GENERIC_PARAM）⇒
//   `type_utils_mentions_generic_param` 认不出，`Result[U]` 被当成"具体类型"误报。
static int tu_collect_type_names(const TypeInfo* t, const char** out, int max, int n) {
    if (!t || n >= max) return n;
    if (t->kind == TYPE_GENERIC_PARAM || t->kind == TYPE_STRUCT) {
        if (t->type_param_name) out[n++] = t->type_param_name;
        else if (t->struct_name) out[n++] = t->struct_name;
    }
    n = tu_collect_type_names(t->element_type, out, max, n);
    n = tu_collect_type_names(t->key_type, out, max, n);
    n = tu_collect_type_names(t->value_type, out, max, n);
    n = tu_collect_type_names(t->return_type, out, max, n);
    for (int i = 0; i < t->param_count && n < max; i++) {
        n = tu_collect_type_names(t->param_types[i], out, max, n);
    }
    for (int i = 0; i < t->generic_count && n < max; i++) {
        n = tu_collect_type_names(t->generic_args[i], out, max, n);
    }
    return n;
}

static int tu_mentions_named(const TypeInfo* t, const char** names, int n) {
    if (!t) return 0;
    if ((t->kind == TYPE_GENERIC_PARAM || t->kind == TYPE_STRUCT)) {
        const char* nm = t->type_param_name ? t->type_param_name : t->struct_name;
        if (nm) {
            for (int i = 0; i < n; i++) {
                if (names[i] && strcmp(names[i], nm) == 0) return 1;
            }
        }
    }
    if (tu_mentions_named(t->element_type, names, n)) return 1;
    if (tu_mentions_named(t->key_type, names, n)) return 1;
    if (tu_mentions_named(t->value_type, names, n)) return 1;
    if (tu_mentions_named(t->return_type, names, n)) return 1;
    for (int i = 0; i < t->param_count; i++) {
        if (tu_mentions_named(t->param_types[i], names, n)) return 1;
    }
    for (int i = 0; i < t->generic_count; i++) {
        if (tu_mentions_named(t->generic_args[i], names, n)) return 1;
    }
    return 0;
}

int semantic_generic_concrete_value(TypeInfo* declared, TypeInfo* actual) {
    if (!declared || !actual) return 0;
    if (!type_utils_mentions_generic_param(declared)) return 0;
    // ★ 2026-12-04（压测）：历史遗留的 `TYPE_STRUCT("T")` 占位也要按泛型处理 ——
    //   `func errText[T](…): Result[T] { return err[T](…) }` 的实参类型是 `Result[struct T]`。
    {
        const char* gnames[8];
        int gn = tu_collect_type_names(declared, gnames, 8, 0);
        if (gn > 0 && tu_mentions_named(actual, gnames, gn)) return 0;
    }
    // ★ 2026-12-04（压测）：**值本身也含类型参数** ⇒ 不是"具体值流入类型形参"。
    //   典型：`func ok[T](T v): Result[T] { return r }`（r 是 Result[T]）——
    //   `Result[T]` 的 kind 是 TYPE_STRUCT，`is_generic_default_safe` 会判"不安全"，
    //   于是标准库 LenoResult 的正常写法被报「返回具体类型 'Result[T]'」。
    //   两侧泛型结构一致时不存在"只对部分 T 成立"的问题。
    if (type_utils_mentions_generic_param(actual)) return 0;
    if (type_utils_is_generic_default_safe(actual)) return 0;
    if (declared->kind == TYPE_GENERIC_PARAM && declared->constraint_name) {
        TypeKind ck = semantic_constraint_builtin_kind(declared->constraint_name);
        if (ck != TYPE_UNKNOWN &&
            (ck == actual->kind || (ck == TYPE_INT && actual->kind == TYPE_BIGINT))) {
            return 0;
        }
    }
    return 1;
}

// ★ 2026-12-04（压测）：**泛型值流入具体类型**的判据（警告用，见 WARN_GENERIC_TO_CONCRETE）。
//   镜像 semantic_generic_concrete_value：`func f[T](T x) { string s = x }`、
//   `func name(): string { return self.v }`（v 的类型是 T）—— 编译通过，实例化成
//   `f(1)` / `Box[int]` 后局部量/返回值里真的装着 int（静默错值）。
//   两侧都含泛型参数 / 目标 any / var / 约束匹配（`[T: int]` → int）⇒ 不报。
int semantic_generic_to_concrete(TypeInfo* declared, TypeInfo* actual) {
    if (!declared || !actual) return 0;
    if (!type_utils_mentions_generic_param(actual)) return 0;
    if (type_utils_mentions_generic_param(declared)) return 0;
    if (declared->kind == TYPE_ANY || declared->kind == TYPE_INFER) return 0;
    if (actual->kind == TYPE_GENERIC_PARAM && actual->constraint_name) {
        TypeKind ck = semantic_constraint_builtin_kind(actual->constraint_name);
        if (ck != TYPE_UNKNOWN &&
            (ck == declared->kind ||
             (ck == TYPE_INT && (declared->kind == TYPE_FLOAT ||
                                 declared->kind == TYPE_BIGINT)) ||
             (ck == TYPE_BIGINT && declared->kind == TYPE_FLOAT))) {
            return 0;
        }
    }
    return 1;
}

// ★ 2026-12-04（压测）：跨模块泛型函数**未写显式类型实参**时的"返回类型推断"。
//   为什么需要：返回类型代入（visit_module.inc）原先只认 `generic_type_args` ⇒
//   `Wrap[string] w = m.wrap(1)` 的静态类型停在 `Wrap[T]`，而 T 是"什么都收"的泛型形参
//   ⇒ 编译全绿、运行期字段里装 int（静默错值）。同文件调用一直有这条推断。
//
//   口径刻意**窄**（宁漏不误报）：
//     · 裸泛型形参槽位：仅**单类型参数**时按实参兜底（符号表没有逐参的泛型名映射，
//       多类型参数猜不准）；结构化形参走下面的 walk；
//     · `Array[T]` / `Dict[K,V]` / `Ptr[T]` / 同形 struct 的 generic_args 逐层绑定；
//     · **不下钻函数类型**：`flatMap(b, func(int v){ … return res.ok[int](v) })` 这类回调
//       会把 U 推成 int，从而把 `Result[U]` 收成 `Result[int]` —— 实测会误伤依赖
//       "泛型未定 ⇒ 宽松"的既有代码（LenoSys.orDefault 的错配默认值用例）。
//     · 推断不出的槽位用**同名泛型形参**占位（代入是恒等变换，保持原有的宽松行为）。
static void mod_infer_walk(TypeInfo* pt, TypeInfo* at, char** names, TypeInfo** out, int n) {
    if (!pt || !at || !names || !out) return;
    if (pt->kind == TYPE_GENERIC_PARAM && pt->type_param_name) {
        for (int i = 0; i < n; i++) {
            if (names[i] && strcmp(names[i], pt->type_param_name) == 0) {
                if (!out[i]) out[i] = type_copy(at);
                return;
            }
        }
        return;
    }
    if (pt->kind != at->kind) return;
    switch (pt->kind) {
        case TYPE_ARRAY:
        case TYPE_PTR_GENERIC:
            mod_infer_walk(pt->element_type, at->element_type, names, out, n);
            break;
        case TYPE_DICT:
            mod_infer_walk(pt->key_type, at->key_type, names, out, n);
            mod_infer_walk(pt->value_type, at->value_type, names, out, n);
            break;
        case TYPE_STRUCT:
            if (pt->struct_name && at->struct_name &&
                strcmp(pt->struct_name, at->struct_name) == 0 &&
                pt->generic_count == at->generic_count) {
                for (int i = 0; i < pt->generic_count; i++) {
                    mod_infer_walk(pt->generic_args[i], at->generic_args[i], names, out, n);
                }
            }
            break;
        default:
            break;
    }
}

// ★ 2026-12-04（压测）：跨模块泛型函数**未写显式 `[T]`** 时，从多个实参推断出的绑定
//   互相矛盾（`m.pick(Array[int], "x")`：同一个 T 一会儿 int 一会儿 string）——
//   任何实例化都满足不了 ⇒ 静态返回类型是 int、运行期真的返回 string（静默错值）。
//   只报**确定矛盾**：两侧都具体、且双向都不兼容（any / int↔float / 可空差异都放行，
//   "泛型未定 ⇒ 宽松"的既有依赖不受影响）。调用方**只在没有显式类型实参时**调用。
static void mod_infer_walk_conflict(TypeInfo* pt, TypeInfo* at, char** names,
                                    TypeInfo** out, int* out_arg, int arg_idx, int n,
                                    int* conflict_gi, int* conflict_prev_arg,
                                    int* conflict_cur_arg, TypeInfo** conflict_new) {
    if (!pt || !at || !names || !out) return;
    if (pt->kind == TYPE_GENERIC_PARAM && pt->type_param_name) {
        for (int i = 0; i < n; i++) {
            if (names[i] && strcmp(names[i], pt->type_param_name) == 0) {
                if (!out[i]) {
                    out[i] = type_copy(at);
                    out_arg[i] = arg_idx;
                } else if (*conflict_gi < 0 && out[i]->kind != TYPE_ANY &&
                           at->kind != TYPE_ANY &&
                           !type_is_compatible(out[i], at) &&
                           !type_is_compatible(at, out[i])) {
                    *conflict_gi = i;
                    *conflict_prev_arg = out_arg[i];
                    *conflict_cur_arg = arg_idx;
                    if (conflict_new && !*conflict_new) *conflict_new = type_copy(at);
                }
                return;
            }
        }
        return;
    }
    if (pt->kind != at->kind) return;
    switch (pt->kind) {
        case TYPE_ARRAY:
        case TYPE_PTR_GENERIC:
            mod_infer_walk_conflict(pt->element_type, at->element_type, names, out, out_arg,
                                    arg_idx, n, conflict_gi, conflict_prev_arg,
                                    conflict_cur_arg, conflict_new);
            break;
        case TYPE_DICT:
            mod_infer_walk_conflict(pt->key_type, at->key_type, names, out, out_arg,
                                    arg_idx, n, conflict_gi, conflict_prev_arg,
                                    conflict_cur_arg, conflict_new);
            mod_infer_walk_conflict(pt->value_type, at->value_type, names, out, out_arg,
                                    arg_idx, n, conflict_gi, conflict_prev_arg,
                                    conflict_cur_arg, conflict_new);
            break;
        case TYPE_STRUCT:
            if (pt->struct_name && at->struct_name &&
                strcmp(pt->struct_name, at->struct_name) == 0 &&
                pt->generic_count == at->generic_count) {
                for (int i = 0; i < pt->generic_count; i++) {
                    mod_infer_walk_conflict(pt->generic_args[i], at->generic_args[i], names,
                                            out, out_arg, arg_idx, n, conflict_gi,
                                            conflict_prev_arg, conflict_cur_arg, conflict_new);
                }
            }
            break;
        default:
            break;
    }
}

void semantic_check_module_call_generic_conflict(Semantic* s, ModuleFuncSymbol* func_sym,
                                                 const char* callee_name, AstList* args,
                                                 int line, int column) {
    if (!s || !func_sym || !args || func_sym->type_param_count <= 0) return;
    if (!func_sym->param_type_infos) return;   // 旧缓存（<v51）没有逐参完整类型 ⇒ 判不了
    int n = func_sym->type_param_count;
    TypeInfo** bind = (TypeInfo**)calloc((size_t)n, sizeof(TypeInfo*));
    int* bind_arg = (int*)calloc((size_t)n, sizeof(int));
    if (!bind || !bind_arg) { free(bind); free(bind_arg); return; }

    int conflict_gi = -1;
    int prev_arg = -1;
    int cur_arg = -1;
    TypeInfo* conflict_new = NULL;
    int argn = (int)args->count;
    if (argn > func_sym->param_count) argn = func_sym->param_count;
    for (int pi = 0; pi < argn && conflict_gi < 0; pi++) {
        TypeInfo* pt = (func_sym->param_type_infos && pi < func_sym->param_count)
                           ? func_sym->param_type_infos[pi] : NULL;
        if (!pt) continue;
        TypeInfo* at = infer_expr_type(s, args->items[pi]);
        if (!at) continue;
        mod_infer_walk_conflict(pt, at, func_sym->type_param_names, bind, bind_arg, pi, n,
                                &conflict_gi, &prev_arg, &cur_arg, &conflict_new);
        type_free(at);
    }
    if (conflict_gi >= 0 && bind[conflict_gi]) {
        const char* pn = (func_sym->type_param_names && func_sym->type_param_names[conflict_gi])
                             ? func_sym->type_param_names[conflict_gi] : "T";
        char t1[128], t2[128];
        snprintf(t1, sizeof(t1), "%s", type_to_string(bind[conflict_gi]));
        snprintf(t2, sizeof(t2), "%s",
                 conflict_new ? type_to_string(conflict_new) : "?");
        error_add_at_fmt(ERR_SEMANTIC, line, column,
            "泛型函数 '%s' 的类型参数 '%s' 从实参推断出互不兼容的类型："
            "第 %d 个实参 ⇒ %s，第 %d 个实参 ⇒ %s —— 没有哪个类型实参能同时满足；"
            "请显式写类型实参（如 `[%s]`）或统一实参类型",
            callee_name ? callee_name : "?", pn, prev_arg + 1, t1, cur_arg + 1, t2, pn);
    }
    for (int i = 0; i < n; i++) {
        if (bind[i]) type_free(bind[i]);
    }
    if (conflict_new) type_free(conflict_new);
    free(bind);
    free(bind_arg);
}

// ★ 2026-12-04（压测）：上一条的**方法版** —— 方法自己的类型形参
//   （`func merge[T](T a, T b)`）从多个实参推断出互相矛盾的具体类型时同样报错。
//   跨模块方法此前只认显式 `[T]`；不写时两个形参各自"宽松"通过 ⇒ `u.merge(1, "x")`
//   静默编过（返回类型若是 T，还会按第一个绑定成 int，运行期却可能是 string）。
//   裸泛型形参的 param_type_infos 为 NULL（符号表）⇒ 用 param_generic_names 定位。
void semantic_check_method_generic_conflict(Semantic* s, char** names, int n,
                                            TypeInfo** param_types, char** param_generic_names,
                                            int param_count, int self_off, AstList* args,
                                            const char* callee_name, int line, int column) {
    if (!s || !names || n <= 0 || !args || param_count <= 0) return;
    TypeInfo** bind = (TypeInfo**)calloc((size_t)n, sizeof(TypeInfo*));
    int* bind_arg = (int*)calloc((size_t)n, sizeof(int));
    if (!bind || !bind_arg) { free(bind); free(bind_arg); return; }

    int conflict_gi = -1;
    int prev_arg = -1;
    int cur_arg = -1;
    TypeInfo* conflict_new = NULL;
    int argn = (int)args->count;
    if (argn > param_count) argn = param_count;
    for (int pi = 0; pi < argn && conflict_gi < 0; pi++) {
        TypeInfo* pt = param_types ? param_types[pi + self_off] : NULL;
        const char* bare_gen = param_generic_names ? param_generic_names[pi + self_off] : NULL;
        if (!pt && !bare_gen) continue;
        TypeInfo* at = infer_expr_type(s, args->items[pi]);
        if (!at) continue;
        if (pt) {
            // 仅在形参涉及泛型占位时才推断（具体形参与本检查无关）
            if (semantic_type_has_placeholder_param(pt)) {
                mod_infer_walk_conflict(pt, at, names, bind, bind_arg, pi, n,
                                        &conflict_gi, &prev_arg, &cur_arg, &conflict_new);
            }
        } else if (bare_gen) {
            for (int i = 0; i < n; i++) {
                if (!names[i] || strcmp(names[i], bare_gen) != 0) continue;
                if (!bind[i]) {
                    bind[i] = type_copy(at);
                    bind_arg[i] = pi;
                } else if (conflict_gi < 0 && bind[i]->kind != TYPE_ANY &&
                           at->kind != TYPE_ANY &&
                           !type_is_compatible(bind[i], at) &&
                           !type_is_compatible(at, bind[i])) {
                    conflict_gi = i;
                    prev_arg = bind_arg[i];
                    cur_arg = pi;
                    if (!conflict_new) conflict_new = type_copy(at);
                }
                break;
            }
        }
        type_free(at);
    }
    if (conflict_gi >= 0 && bind[conflict_gi]) {
        const char* pn = names[conflict_gi] ? names[conflict_gi] : "T";
        char t1[128], t2[128];
        snprintf(t1, sizeof(t1), "%s", type_to_string(bind[conflict_gi]));
        snprintf(t2, sizeof(t2), "%s", conflict_new ? type_to_string(conflict_new) : "?");
        error_add_at_fmt(ERR_SEMANTIC, line, column,
            "方法 '%s' 的类型参数 '%s' 从实参推断出互不兼容的类型："
            "第 %d 个实参 ⇒ %s，第 %d 个实参 ⇒ %s —— 没有哪个类型实参能同时满足；"
            "请显式写类型实参（如 `[%s]`）或统一实参类型",
            callee_name ? callee_name : "?", pn, prev_arg + 1, t1, cur_arg + 1, t2, pn);
    }
    for (int i = 0; i < n; i++) {
        if (bind[i]) type_free(bind[i]);
    }
    if (conflict_new) type_free(conflict_new);
    free(bind);
    free(bind_arg);
}

TypeInfo** semantic_infer_module_call_type_args(Semantic* s, ModuleFuncSymbol* func_sym, AstList* args) {
    if (!s || !func_sym || func_sym->type_param_count <= 0) return NULL;
    int tpc = func_sym->type_param_count;
    TypeInfo** out = (TypeInfo**)calloc((size_t)tpc, sizeof(TypeInfo*));
    if (!out) return NULL;
    int argn = args ? (int)args->count : 0;
    if (argn > func_sym->param_count) argn = func_sym->param_count;
    for (int pi = 0; pi < argn; pi++) {
        TypeInfo* pt = (func_sym->param_type_infos && pi < func_sym->param_count)
                           ? func_sym->param_type_infos[pi] : NULL;
        TypeInfo* at = infer_expr_type(s, args->items[pi]);
        if (!at) continue;
        if (pt) {
            mod_infer_walk(pt, at, func_sym->type_param_names, out, tpc);
        } else if (tpc == 1 && func_sym->param_types && pi < func_sym->param_count &&
                   func_sym->param_types[pi] == TYPE_GENERIC_PARAM) {
            if (!out[0]) out[0] = type_copy(at);
        }
        type_free(at);
    }
    for (int gi = 0; gi < tpc; gi++) {
        if (!out[gi]) {
            const char* nm = func_sym->type_param_names ? func_sym->type_param_names[gi] : NULL;
            out[gi] = nm ? type_generic_param(nm) : type_new(TYPE_ANY);
        }
    }
    return out;
}
