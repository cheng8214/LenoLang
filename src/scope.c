#include "include/lenolang.h"
#include <stdlib.h>
#include <string.h>

// 全局作用域ID计数器
static int scope_id_counter = 0;

// 内部函数：添加子作用域到父作用域
static void scope_add_child(Scope* parent, Scope* child) {
    if (!parent || !child) return;
    
    // 扩容检查
    if (parent->child_count >= parent->child_capacity) {
        int new_capacity = parent->child_capacity == 0 ? 8 : parent->child_capacity * 2;
        Scope** new_children = (Scope**)realloc(parent->children, sizeof(Scope*) * new_capacity);
        if (!new_children) {
            error_add_at_fmt(ERR_RUNTIME, 0, 0, "子作用域数组扩容失败");
            return;
        }
        // 初始化新分配的内存
        for (int i = parent->child_capacity; i < new_capacity; i++) {
            new_children[i] = NULL;
        }
        parent->children = new_children;
        parent->child_capacity = new_capacity;
    }
    
    parent->children[parent->child_count++] = child;
}

Scope* scope_new(Scope* parent, int is_func) {
    Scope* scope = (Scope*)calloc(1, sizeof(Scope));
    if (!scope) {
        error_add_at_fmt(ERR_RUNTIME, 0, 0, "内存分配失败");
        return NULL;
    }

    scope->parent = parent;
    scope->is_func = is_func;
    scope->depth = parent ? parent->depth + 1 : 0;
    scope->sym_cnt = 0;
    scope->sym_capacity = 8;  // 初始容量
    scope->local_count = 0;
    scope->param_count = 0;
    
    // 作用域树初始化
    scope->children = NULL;
    scope->child_count = 0;
    scope->child_capacity = 0;
    scope->id = scope_id_counter++;

    // 分配动态符号表数组
    scope->syms = (Symbol**)calloc(scope->sym_capacity, sizeof(Symbol*));
    if (!scope->syms) {
        free(scope);
        error_add_at_fmt(ERR_RUNTIME, 0, 0, "符号表内存分配失败");
        return NULL;
    }

    // 如果是子作用域，添加到父作用域的 children 列表
    if (parent) {
        scope_add_child(parent, scope);
    }

    return scope;
}

void scope_free(Scope* scope) {
    if (!scope) return;

    // ★★ 2026-10-10：未使用局部量诊断（WARN_UNUSED_VAR）的**唯一报告点**就在这里 ✓
    //   为什么是这里：这是所有作用域销毁的必经之路 ✓（块体 / 循环体 / if 体 / 函数体
    //     各自收尾时都会走到 ✓），而"到底读没读过"必须等这条作用域**整个扫完**才能定 ✓。
    //   怎么判"该不该查"：**只看声明点打的 `track_unused` 标记** ✓ ——
    //     ⚠ 不能用 `scope->parent == NULL` 判"是不是模块/全局作用域" ✗：本函数在递归前
    //       会把 `child->parent` 置空（见下面那个循环 ✓）⇒ 子作用域进来时 parent 已是 NULL ✗
    //       （这条我第一版就写错过 ✓）。
    //     声明点只对"用户代码里的局部量"打标记 ✓ ⇒ 模块级/全局量、LSP 模式、形参、
    //     解构名、编译期合成的作用域（for 头守卫等）自动豁免 ✓。
    for (int w = 0; w < scope->sym_cnt; w++) {
        Symbol* wsym = scope->syms[w];
        if (!wsym || !wsym->track_unused) continue;
        if (wsym->is_read) continue;
        // 被闭包捕获的量跳过：真正的读取发生在闭包体里（走 upvalue 路径 ✓），
        // 从外层看"没读过"⇒ 判它未使用**不安全** ✗（宁漏勿误报 ✓）。
        if (wsym->is_captured) continue;
        if (!wsym->name || wsym->name[0] == '\0') continue;
        // `_x` 是本仓的"我知道它没用到，别报我"约定 ✓
        if (wsym->name[0] == '_') continue;
        // 编译期合成的名字（作用域守卫会造出 `s.age` / `d[key]` 这类 ✗）不查 ✓
        if (strchr(wsym->name, '.') || strchr(wsym->name, '[')) continue;

        warning_add_at_fmt(WARN_UNUSED_VAR, wsym->decl_line, 1,
                 "局部变量 '%s' 声明后从未被使用（名字此后再没出现过）—— 删掉它，"
                 "或若是有意保留占位请改名为 '_%s'", wsym->name, wsym->name);
    }

    // 递归释放所有子作用域
    for (int i = 0; i < scope->child_count; i++) {
        if (scope->children[i]) {
            // 先断开与父作用域的连接，避免重复释放
            scope->children[i]->parent = NULL;
            scope_free(scope->children[i]);
        }
    }

    // 释放 children 数组并置空
    free(scope->children);
    scope->children = NULL;
    scope->child_count = 0;
    scope->child_capacity = 0;

    for (int i = 0; i < scope->sym_cnt; i++) {
        Symbol* sym = scope->syms[i];
        if (sym) {
            free(sym->name);
            // 释放类型信息
            if (sym->type) {
                type_free(sym->type);
                sym->type = NULL;
            }
            // 释放字典键集合
            if (sym->dict_keys) {
                for (int j = 0; j < sym->dict_key_count; j++) {
                    free(sym->dict_keys[j]);
                }
                free(sym->dict_keys);
            }
            // 释放 cfunc 签名信息
            if (sym->cfunc_param_types) {
                for (int j = 0; j < sym->cfunc_param_count; j++) {
                    type_free(sym->cfunc_param_types[j]);
                }
                free(sym->cfunc_param_types);
            }
            if (sym->cfunc_return_type) {
                type_free(sym->cfunc_return_type);
            }
            // 释放 enum 成员信息
            if (sym->enum_value_names) {
                for (int j = 0; j < sym->enum_value_count; j++) {
                    free(sym->enum_value_names[j]);
                }
                free(sym->enum_value_names);
            }
            if (sym->enum_values) {
                free(sym->enum_values);
            }
            // ★ 2026-11-10（P4 enum 载荷 跨模块）：use 导入带载荷 enum 时的成员参数个数表
            if (sym->enum_payload_counts) {
                free(sym->enum_payload_counts);
            }
            // 释放 struct / cstruct 字段元数据（都是本符号独占的副本）
            if (sym->struct_type_name) free(sym->struct_type_name);
            // ★ 2026-11-29：use 导入来源（`use a.Box` 的 "a"），用于同裸名冲突诊断
            if (sym->imported_from_module) free(sym->imported_from_module);
            if (sym->struct_field_names) {
                for (int j = 0; j < sym->struct_field_count; j++) {
                    free(sym->struct_field_names[j]);
                }
                free(sym->struct_field_names);
            }
            if (sym->struct_field_types) {
                for (int j = 0; j < sym->struct_field_count; j++) {
                    if (sym->struct_field_types[j]) type_free(sym->struct_field_types[j]);
                }
                free(sym->struct_field_types);
            }
            if (sym->struct_field_null_default) free(sym->struct_field_null_default);
            if (sym->struct_type_params) {
                for (int j = 0; j < sym->struct_type_param_count; j++) {
                    free(sym->struct_type_params[j]);
                }
                free(sym->struct_type_params);
            }
            if (sym->struct_type_param_constraints) {
                for (int j = 0; j < sym->struct_type_param_count; j++) {
                    free(sym->struct_type_param_constraints[j]);
                }
                free(sym->struct_type_param_constraints);
            }
            if (sym->cstruct_field_offsets) free(sym->cstruct_field_offsets);
            // 释放 clib 函数签名（名称/返回类型/参数类型全部是独立副本）
            if (sym->clib_func_names) {
                for (int j = 0; j < sym->clib_func_count; j++) {
                    free(sym->clib_func_names[j]);
                }
                free(sym->clib_func_names);
            }
            if (sym->clib_func_return_types) {
                for (int j = 0; j < sym->clib_func_count; j++) {
                    if (sym->clib_func_return_types[j]) type_free(sym->clib_func_return_types[j]);
                }
                free(sym->clib_func_return_types);
            }
            if (sym->clib_func_param_types) {
                for (int j = 0; j < sym->clib_func_count; j++) {
                    TypeInfo** row = sym->clib_func_param_types[j];
                    if (!row) continue;
                    for (int k = 0; k < sym->clib_func_param_counts[j]; k++) {
                        if (row[k]) type_free(row[k]);
                    }
                    free(row);
                }
                free(sym->clib_func_param_types);
            }
            if (sym->clib_func_param_counts) free(sym->clib_func_param_counts);
            // 函数别名信息
            if (sym->alias_module_name) free(sym->alias_module_name);
            if (sym->alias_func_name) free(sym->alias_func_name);
            free(sym);
        }
    }

    // 释放符号表数组
    free(scope->syms);
    free(scope);
}

// 释放符号上"类型定义元数据"的副本（struct 字段 / 泛型参数 / cstruct 布局）。
// 用途：同一符号被预扫描注册后，主阶段会用新的数组再次填充 ⇒ 覆盖前必须先释放旧的，
// 否则每预注册一次就漏一份（LeakSanitizer 实测：semantic 预注册 + visit_type_def 覆盖）。
void symbol_release_type_meta(Symbol* sym) {
    if (!sym) return;
    free(sym->struct_type_name);
    sym->struct_type_name = NULL;
    if (sym->struct_field_names) {
        for (int i = 0; i < sym->struct_field_count; i++) free(sym->struct_field_names[i]);
        free(sym->struct_field_names);
        sym->struct_field_names = NULL;
    }
    if (sym->struct_field_types) {
        for (int i = 0; i < sym->struct_field_count; i++) {
            if (sym->struct_field_types[i]) type_free(sym->struct_field_types[i]);
        }
        free(sym->struct_field_types);
        sym->struct_field_types = NULL;
    }
    free(sym->struct_field_null_default);
    sym->struct_field_null_default = NULL;
    if (sym->struct_type_params) {
        for (int i = 0; i < sym->struct_type_param_count; i++) free(sym->struct_type_params[i]);
        free(sym->struct_type_params);
        sym->struct_type_params = NULL;
    }
    if (sym->struct_type_param_constraints) {
        for (int i = 0; i < sym->struct_type_param_count; i++) free(sym->struct_type_param_constraints[i]);
        free(sym->struct_type_param_constraints);
        sym->struct_type_param_constraints = NULL;
    }
    sym->struct_type_param_count = 0;
    free(sym->cstruct_field_offsets);
    sym->cstruct_field_offsets = NULL;
    sym->struct_field_count = 0;
}

// 释放"语义阶段临时造的虚拟符号"（专属释放器，见 leno_vm.h 的说明）。
// 只用于 visit_struct_init.inc 里"模块限定的 new a.Point()"分支：那里为了让字段检查跑起来，
// 会 calloc 一个 Symbol 并从模块符号表复制字段/泛型信息 —— 这些指针是它独占的，
// 用完必须整份释放（此前从不释放 ⇒ 每次模块限定实例化漏一份）。
void symbol_free_virtual(Symbol* sym) {
    if (!sym) return;
    free(sym->name);
    if (sym->type) type_free(sym->type);
    if (sym->struct_field_names) {
        for (int i = 0; i < sym->struct_field_count; i++) free(sym->struct_field_names[i]);
        free(sym->struct_field_names);
    }
    if (sym->struct_field_types) {
        for (int i = 0; i < sym->struct_field_count; i++) {
            if (sym->struct_field_types[i]) type_free(sym->struct_field_types[i]);
        }
        free(sym->struct_field_types);
    }
    if (sym->struct_type_params) {
        for (int i = 0; i < sym->struct_type_param_count; i++) free(sym->struct_type_params[i]);
        free(sym->struct_type_params);
    }
    free(sym);
}

// 添加字典键到符号
void symbol_add_dict_key(Symbol* sym, const char* key) {
    if (!sym || !key) return;
    
    // 检查是否已存在
    for (int i = 0; i < sym->dict_key_count; i++) {
        if (strcmp(sym->dict_keys[i], key) == 0) {
            return;  // 已存在，不重复添加
        }
    }
    
    // 扩容
    if (sym->dict_key_count >= sym->dict_key_capacity) {
        int new_capacity = sym->dict_key_capacity == 0 ? 8 : sym->dict_key_capacity * 2;
        char** new_keys = (char**)realloc(sym->dict_keys, sizeof(char*) * new_capacity);
        if (!new_keys) return;
        sym->dict_keys = new_keys;
        sym->dict_key_capacity = new_capacity;
    }
    
    sym->dict_keys[sym->dict_key_count++] = strdup(key);
}

// 检查字典键是否存在
int symbol_has_dict_key(Symbol* sym, const char* key) {
    if (!sym || !key) return 0;
    
    for (int i = 0; i < sym->dict_key_count; i++) {
        if (strcmp(sym->dict_keys[i], key) == 0) {
            return 1;
        }
    }
    return 0;
}

Symbol* scope_define(Scope* s, const char* name, SymKind kind) {
    if (!s) {
        error_add_at_fmt(ERR_SEMANTIC, 0, 0, "作用域为空");
        return NULL;
    }
    
    if (!name) {
        error_add_at_fmt(ERR_SEMANTIC, 0, 0, "符号名称为空");
        return NULL;
    }

    // 检查重复定义（只在当前作用域）
    for (int i = 0; i < s->sym_cnt; i++) {
        if (strcmp(s->syms[i]->name, name) == 0) {
            // 重复定义错误由调用方报告，以便提供更准确的上下文信息
            return NULL;
        }
    }

    // 动态扩容符号表
    if (s->sym_cnt >= s->sym_capacity) {
        int new_capacity = s->sym_capacity * 2;
        Symbol** new_syms = (Symbol**)realloc(s->syms, sizeof(Symbol*) * new_capacity);
        if (!new_syms) {
            error_add_at_fmt(ERR_RUNTIME, 0, 0, "符号表扩容失败");
            return NULL;
        }
        // 初始化新分配的内存
        for (int i = s->sym_capacity; i < new_capacity; i++) {
            new_syms[i] = NULL;
        }
        s->syms = new_syms;
        s->sym_capacity = new_capacity;
    }

    Symbol* sym = (Symbol*)calloc(1, sizeof(Symbol));
    if (!sym) {
        error_add_at_fmt(ERR_RUNTIME, 0, 0, "内存分配失败");
        return NULL;
    }

    sym->name = strdup(name);
    sym->kind = kind;
    sym->scope = s;
    sym->is_captured = 0;
    sym->next = NULL;

    // 分配索引
    if (kind == SYM_LOCAL) {
        sym->index = s->local_count++;
    } else if (kind == SYM_PARAM) {
        sym->index = s->param_count++;
    } else if (kind == SYM_GLOBAL || kind == SYM_MODULE) {
        // 全局变量和模块变量使用独立的索引
        sym->index = s->global_var_index++;
    } else if (kind == SYM_GLOBAL_FUNC) {
        // 全局函数使用独立的索引
        sym->index = s->global_func_index++;
    } else if (kind == SYM_NATIVE || kind == SYM_TYPE || kind == SYM_STRUCT || kind == SYM_CSTRUCT || kind == SYM_ENUM || kind == SYM_FUNC_ALIAS) {
        // native 函数和类型定义不占用运行时索引
        sym->index = -1;
    } else {
        sym->index = s->sym_cnt;
    }

    s->syms[s->sym_cnt++] = sym;
    return sym;
}

Symbol* scope_resolve_local(Scope* s, const char* name) {
    if (!s) return NULL;
    
    for (int i = 0; i < s->sym_cnt; i++) {
        if (strcmp(s->syms[i]->name, name) == 0) {
            return s->syms[i];
        }
    }
    return NULL;
}

Symbol* scope_resolve(Scope* s, const char* name) {
    if (!s) return NULL;
    
    // 先在当前作用域查找
    Symbol* sym = scope_resolve_local(s, name);
    if (sym) return sym;
    
    // 向上查找（闭包处理）
    if (s->parent) {
        sym = scope_resolve(s->parent, name);
        if (sym) {
            // 标记为被捕获，但排除全局变量、native 函数和模块变量
            // 全局变量通过全局变量表访问，模块变量通过模块变量表访问，都不需要 upvalue
            // 类型定义也不需要 upvalue
            if (sym->kind != SYM_GLOBAL && sym->kind != SYM_NATIVE && sym->kind != SYM_GLOBAL_FUNC && sym->kind != SYM_MODULE &&
                sym->kind != SYM_TYPE && sym->kind != SYM_STRUCT && sym->kind != SYM_CSTRUCT && sym->kind != SYM_ENUM) {
                sym->is_captured = 1;
            }
        }
        return sym;
    }
    
    return NULL;
}

// ============================================================================
// 作用域树遍历 API
// ============================================================================

// 获取根作用域
Scope* scope_get_root(Scope* s) {
    if (!s) return NULL;
    while (s->parent) {
        s = s->parent;
    }
    return s;
}

// 获取第 n 个子作用域
Scope* scope_get_child(Scope* s, int index) {
    if (!s || index < 0 || index >= s->child_count) return NULL;
    return s->children[index];
}

// 遍历作用域树（前序遍历）
void scope_traverse_preorder(Scope* s, void (*callback)(Scope* scope, void* userdata), void* userdata) {
    if (!s || !callback) return;
    
    callback(s, userdata);
    
    for (int i = 0; i < s->child_count; i++) {
        scope_traverse_preorder(s->children[i], callback, userdata);
    }
}

// 遍历作用域树（后序遍历）
void scope_traverse_postorder(Scope* s, void (*callback)(Scope* scope, void* userdata), void* userdata) {
    if (!s || !callback) return;
    
    for (int i = 0; i < s->child_count; i++) {
        scope_traverse_postorder(s->children[i], callback, userdata);
    }
    
    callback(s, userdata);
}

// 在作用域树中查找符号（广度优先）
Symbol* scope_resolve_tree_bfs(Scope* root, const char* name) {
    if (!root || !name) return NULL;

    // 动态队列初始容量
    int queue_capacity = 256;
    Scope** queue = (Scope**)malloc(sizeof(Scope*) * queue_capacity);
    if (!queue) return NULL;

    int front = 0, rear = 0;
    queue[rear++] = root;

    while (front < rear) {
        Scope* current = queue[front++];

        // 在当前作用域查找
        Symbol* sym = scope_resolve_local(current, name);
        if (sym) {
            free(queue);
            return sym;
        }

        // 将子作用域加入队列（动态扩容）
        for (int i = 0; i < current->child_count; i++) {
            // 检查是否需要扩容
            if (rear >= queue_capacity) {
                int new_capacity = queue_capacity * 2;
                Scope** new_queue = (Scope**)realloc(queue, sizeof(Scope*) * new_capacity);
                if (!new_queue) {
                    free(queue);
                    return NULL;
                }
                queue = new_queue;
                queue_capacity = new_capacity;
            }
            queue[rear++] = current->children[i];
        }
    }

    free(queue);
    return NULL;
}

// 获取作用域的完整路径（用于调试）
char* scope_get_path(Scope* s) {
    if (!s) return strdup("<null>");

    // 先计算深度
    int depth = 0;
    Scope* current = s;
    while (current) {
        depth++;
        current = current->parent;
    }

    // 分配足够空间：每个ID最多20位数字 + "/" + \0
    int len = depth * 32;

    char* path = (char*)malloc(len);
    if (!path) return strdup("<error>");

    path[0] = '\0';
    current = s;
    char temp[32];

    // 构建路径（从根到当前）
    while (current) {
        snprintf(temp, sizeof(temp), "%d", current->id);
        // 在当前路径前插入
        char* new_path = (char*)malloc(len);
        if (current->parent) {
            snprintf(new_path, len, "%s/%s", temp, path);
        } else {
            snprintf(new_path, len, "/%s", temp);
        }
        free(path);
        path = new_path;
        current = current->parent;
    }

    return path;
}

// 打印作用域树（用于调试）
void scope_print_tree(Scope* s, int indent) {
    if (!s) return;
    
    // 打印缩进
    for (int i = 0; i < indent; i++) {
        printf("  ");
    }
    
    // 打印作用域信息
    printf("Scope #%d (depth=%d, is_func=%d, symbols=%d, children=%d)\n",
           s->id, s->depth, s->is_func, s->sym_cnt, s->child_count);
    
    // 打印符号
    for (int i = 0; i < s->sym_cnt; i++) {
        for (int j = 0; j < indent + 1; j++) {
            printf("  ");
        }
        Symbol* sym = s->syms[i];
        const char* kind_str = "UNKNOWN";
        switch (sym->kind) {
            case SYM_GLOBAL: kind_str = "GLOBAL"; break;
            case SYM_GLOBAL_FUNC: kind_str = "GLOBAL_FUNC"; break;
            case SYM_LOCAL: kind_str = "LOCAL"; break;
            case SYM_PARAM: kind_str = "PARAM"; break;
            case SYM_UPVALUE: kind_str = "UPVALUE"; break;
            case SYM_NATIVE: kind_str = "NATIVE"; break;
            case SYM_MODULE: kind_str = "MODULE"; break;
            case SYM_TYPE: kind_str = "TYPE"; break;
            case SYM_STRUCT: kind_str = "STRUCT"; break;
            case SYM_CSTRUCT: kind_str = "CSTRUCT"; break;
            case SYM_CLIB: kind_str = "CLIB"; break;
            case SYM_CFUNC: kind_str = "CFUNC"; break;
            case SYM_ENUM: kind_str = "ENUM"; break;
            case SYM_FUNC_ALIAS: kind_str = "FUNC_ALIAS"; break;
        }
        printf("- %s [%s, idx=%d, captured=%d]\n", 
               sym->name, kind_str, sym->index, sym->is_captured);
    }
    
    // 递归打印子作用域
    for (int i = 0; i < s->child_count; i++) {
        scope_print_tree(s->children[i], indent + 1);
    }
}

// 从父作用域中移除子作用域（不释放子作用域）
// 用于临时作用域，避免递归释放时重复释放
void scope_detach_child(Scope* parent, Scope* child) {
    if (!parent || !child) return;
    
    // 在 children 数组中查找并移除
    for (int i = 0; i < parent->child_count; i++) {
        if (parent->children[i] == child) {
            // 将后面的元素前移
            for (int j = i; j < parent->child_count - 1; j++) {
                parent->children[j] = parent->children[j + 1];
            }
            parent->child_count--;
            // 清除 parent 指针
            child->parent = NULL;
            return;
        }
    }
}
