#include "include/lenolang.h"

// ★ 2026-12-13：face 定义表改动态扩容（原固定 256）
static THREAD_LOCAL ObjFaceDef** face_def_table = NULL;
static THREAD_LOCAL int face_def_count = 0;
static THREAD_LOCAL int face_def_capacity = 0;

ObjFaceDef* face_def_new(const char* name, int method_count) {
    ObjFaceDef* def = (ObjFaceDef*)gc_alloc(sizeof(ObjFaceDef), OBJ_FACE_DEF);
    if (!def) return NULL;

    def->name = strdup(name);
    def->owner = NULL;   // 声明来源：由 OP_DEFINE_FACE 从 module frame 补上（见 S2）
    def->method_count = method_count;
    def->type_param_count = 0;
    def->type_param_names = NULL;
    def->type_param_constraints = NULL;

    if (method_count > 0) {
        def->methods = (FaceMethodInfo*)calloc(method_count, sizeof(FaceMethodInfo));
    } else {
        def->methods = NULL;
    }

    return def;
}

void face_def_set_type_params(ObjFaceDef* def, int count, char** names, char** constraints) {
    if (!def || count <= 0) return;
    def->type_param_count = count;
    def->type_param_names = (char**)malloc(sizeof(char*) * count);
    def->type_param_constraints = (char**)calloc(count, sizeof(char*));
    for (int i = 0; i < count; i++) {
        def->type_param_names[i] = strdup(names[i]);
        if (constraints && constraints[i]) {
            def->type_param_constraints[i] = strdup(constraints[i]);
        }
    }
}

// 两个 face 定义的形状是否一致（方法名 + 参数个数 + 泛型参数个数）
static int face_def_same_shape(ObjFaceDef* a, ObjFaceDef* b) {
    if (a->method_count != b->method_count) return 0;
    if (a->type_param_count != b->type_param_count) return 0;
    for (int i = 0; i < a->method_count; i++) {
        if (!def_str_eq(a->methods[i].name, b->methods[i].name)) return 0;
        if (a->methods[i].param_count != b->methods[i].param_count) return 0;
    }
    return 1;
}

// 扩容 face 定义表（翻倍）
static int face_def_ensure_capacity(int need) {
    if (need <= face_def_capacity) return 1;
    int cap = face_def_capacity > 0 ? face_def_capacity : 16;
    while (cap < need) cap *= 2;
    ObjFaceDef** grown = (ObjFaceDef**)realloc(
        face_def_table, sizeof(ObjFaceDef*) * (size_t)cap);
    if (!grown) return 0;
    face_def_table = grown;
    face_def_capacity = cap;
    return 1;
}

void face_def_register(ObjFaceDef* def) {
    if (!face_def_ensure_capacity(face_def_count + 1)) {
        error_add_at_fmt(ERR_RUNTIME, 0, 0, "face 定义表扩容失败");
        return;
    }

    for (int i = 0; i < face_def_count; i++) {
        if (face_def_table[i]->name && strcmp(face_def_table[i]->name, def->name) == 0) {
            ObjFaceDef* old_def = face_def_table[i];
            if (old_def->owner == def->owner) {
                if (old_def == def) return;
                face_def_table[i] = def;
                return;
            }
            // ★ 2026-12-30：动态模块包的类型是隔离副本 ⇒ 与宿主同名类型共存（跳过）✓
            if (def_owner_is_bundle(old_def->owner) || def_owner_is_bundle(def->owner)) continue;
            // 跨模块同名：拦住，别覆盖（否则就是 S2 那个静默错值）
            if (def_owner_conflict("face", def->name,
                                   old_def->owner, def->owner,
                                   face_def_same_shape(old_def, def))) {
                return;
            }
            // 覆盖旧定义：**不要**把旧定义的字段置 NULL —— 旧定义对象仍由 GC 管理，
            // gc_free_all/sweep 会负责释放这些字段；置 NULL 只会让那次释放被跳过 ⇒ 泄漏。
            face_def_table[i] = def;
            return;
        }
    }

    face_def_table[face_def_count++] = def;
}

ObjFaceDef* face_def_find(const char* name) {
    for (int i = 0; i < face_def_count; i++) {
        if (strcmp(face_def_table[i]->name, name) == 0) {
            return face_def_table[i];
        }
    }
    return NULL;
}

// 注：这里原本还有一个"内置 face Iterable"的注册函数（方法名 `each` 写死在 C 里）。
//   被否掉了 —— 那只是把"写死"从 for 的改写处搬到了这里，编译器仍然内置了
//   `Iterable` / `each` 两个名字。现在的做法是**纯结构判定**（见 visit_control.inc）：
//   struct 恰好实现 1 个 face、该 face 恰好 1 个方法、且返回类型是 Array ⇒ 就遍历那个方法。
//   编译器不认识任何具体名字；`Iterable` 只是 LenoContainers 里声明的一个普通 face。

int struct_implements_face(ObjStructDef* struct_def, ObjFaceDef* face_def) {
    if (!struct_def || !face_def) return 0;

    // 名义类型检查：必须通过 impl 显式声明实现 face
    for (int i = 0; i < struct_def->impl_count; i++) {
        if (strcmp(struct_def->impl_names[i], face_def->name) == 0) {
            return 1;
        }
    }

    return 0;
}

int struct_def_has_face_method(const char* struct_name, const char* method_name, int* out_param_count, TypeKind* out_return_type) {
    if (!struct_name || !method_name) return 0;

    ObjStructDef* sdef = struct_def_find(struct_name);
    if (!sdef || sdef->impl_count <= 0) return 0;

    for (int i = 0; i < sdef->impl_count; i++) {
        ObjFaceDef* fdef = face_def_find(sdef->impl_names[i]);
        if (fdef) {
            for (int j = 0; j < fdef->method_count; j++) {
                if (strcmp(fdef->methods[j].name, method_name) == 0) {
                    if (out_param_count) *out_param_count = fdef->methods[j].param_count;
                    if (out_return_type) *out_return_type = fdef->methods[j].return_type ? fdef->methods[j].return_type->kind : TYPE_ANY;
                    return 1;
                }
            }
        }
    }

    return 0;
}

void face_def_mark_all(void) {
    extern void gc_mark_object(Object* obj);
    for (int i = 0; i < face_def_count; i++) {
        gc_mark_object((Object*)face_def_table[i]);
    }
}

// ============================================================================
// impl 声明的 face **类型实参**（2026-12-04，压测发现）
// ----------------------------------------------------------------------------
// 为什么要有这张表：`struct_implements_face` 只按**名字**判断"这个 struct 实现了该 face"
//   ⇒ `Cmp[string] c = new IntCmp()`（`IntCmp impl Cmp[int]`）静默通过，运行期
//   `c.cmp("x")` 进 `cmp(int)` 才炸（同文件也一样）。
// 为什么放旁路表而不是 ObjStructDef：TypeInfo 的所有权/释放要接进 GC（obj 是 GC 对象，
//   而 TypeInfo 是 malloc 的树），接错就是泄漏或双重释放；且这份数据**只有编译期用**
//   （运行期不校验 face 实参）。旁路表由本文件独占，`type_copy` / `type_free` 自己管。
// ⚠ 只登记**本模块** AST 上的 impl（跨模块符号表目前不存 impl 实参）⇒ 消费方"查不到就放行"。
// ============================================================================
typedef struct {
    char* struct_name;
    char* face_name;
    TypeInfo** args;    // 深拷贝（type_copy），本表拥有
    int arg_count;
} FaceImplArgsEntry;

#define FACE_IMPL_ARGS_MAX 512
static THREAD_LOCAL FaceImplArgsEntry face_impl_args_tbl[FACE_IMPL_ARGS_MAX];
static THREAD_LOCAL int face_impl_args_count = 0;

static void face_impl_args_free_entry(FaceImplArgsEntry* e) {
    if (!e) return;
    free(e->struct_name);
    free(e->face_name);
    if (e->args) {
        for (int i = 0; i < e->arg_count; i++) {
            if (e->args[i]) type_free(e->args[i]);
        }
        free(e->args);
    }
    e->struct_name = NULL;
    e->face_name = NULL;
    e->args = NULL;
    e->arg_count = 0;
}

void face_impl_args_register(const char* struct_name, const char* face_name,
                             TypeInfo* const* args, int arg_count) {
    if (!struct_name || !face_name) return;

    // 同 (struct, face) 覆盖（多轮 visit / 重复编译同一文件 ⇒ 幂等）
    for (int i = 0; i < face_impl_args_count; i++) {
        FaceImplArgsEntry* e = &face_impl_args_tbl[i];
        if (e->struct_name && e->face_name &&
            strcmp(e->struct_name, struct_name) == 0 && strcmp(e->face_name, face_name) == 0) {
            face_impl_args_free_entry(e);
            break;
        }
    }

    if (arg_count <= 0 || !args) return;   // 非泛型 face ⇒ 不需要登记（也不占位）
    if (face_impl_args_count >= FACE_IMPL_ARGS_MAX) return;   // 表满：静默放弃（宁漏）

    // 找空槽（覆盖后可能留下空洞）或追加
    int slot = -1;
    for (int i = 0; i < face_impl_args_count; i++) {
        if (!face_impl_args_tbl[i].struct_name) { slot = i; break; }
    }
    if (slot < 0) slot = face_impl_args_count++;

    FaceImplArgsEntry* e = &face_impl_args_tbl[slot];
    e->struct_name = strdup(struct_name);
    e->face_name = strdup(face_name);
    e->arg_count = arg_count;
    e->args = (TypeInfo**)calloc((size_t)arg_count, sizeof(TypeInfo*));
    if (!e->args) {
        e->arg_count = 0;
        return;
    }
    for (int i = 0; i < arg_count; i++) {
        e->args[i] = type_copy(args[i]);
    }
}

// want 的某一层是否"未知"（any / 未约束形参 / 缺元素）⇒ 该位不判
static int face_arg_unknown(TypeInfo* t, int depth) {
    if (!t || depth > 6) return 1;
    if (t->kind == TYPE_ANY || t->kind == TYPE_INFER || t->kind == TYPE_GENERIC_PARAM) return 1;
    switch (t->kind) {
        case TYPE_ARRAY:
        case TYPE_PTR_GENERIC:
        case TYPE_THREAD:
        case TYPE_CHANNEL:
        case TYPE_FUTURE:
            return face_arg_unknown(t->element_type, depth + 1);
        case TYPE_DICT:
            return face_arg_unknown(t->key_type, depth + 1) ||
                   face_arg_unknown(t->value_type, depth + 1);
        default:
            break;
    }
    for (int i = 0; i < t->generic_count; i++) {
        if (face_arg_unknown(t->generic_args ? t->generic_args[i] : NULL, depth + 1)) return 1;
    }
    return 0;
}

int face_impl_args_compatible(const char* struct_name, const char* face_name, TypeInfo* want_face) {
    if (!struct_name || !face_name || !want_face) return 1;
    // 裸 face 名（`Cmp c`）⇒ 不约束实参
    if (want_face->generic_count <= 0 || !want_face->generic_args) return 1;

    FaceImplArgsEntry* e = NULL;
    for (int i = 0; i < face_impl_args_count; i++) {
        FaceImplArgsEntry* c = &face_impl_args_tbl[i];
        if (c->struct_name && c->face_name &&
            strcmp(c->struct_name, struct_name) == 0 && strcmp(c->face_name, face_name) == 0) {
            e = c;
            break;
        }
    }
    if (!e || e->arg_count <= 0 || !e->args) return 1;   // 未登记（跨模块/未泛型）⇒ 放行

    if (e->arg_count != want_face->generic_count) return 0;
    for (int i = 0; i < e->arg_count; i++) {
        TypeInfo* w = want_face->generic_args[i];
        TypeInfo* got = e->args[i];
        if (!w || !got) return 1;
        if (face_arg_unknown(w, 0)) return 1;
        // 双向兼容才算一致（别名/可空两边口径都收）
        if (!type_is_compatible(w, got) || !type_is_compatible(got, w)) return 0;
    }
    return 1;
}
