#include "include/lenolang.h"
#ifndef LENO_VM_ONLY
#include "include/leno_ast.h"
#endif
#include <stdlib.h>
#include <string.h>

// 创建基本类型
TypeInfo* type_new(TypeKind kind) {
    TypeInfo* type = (TypeInfo*)calloc(1, sizeof(TypeInfo));
    if (!type) {
        error_add_at_fmt(ERR_RUNTIME, 0, 0, "内存分配失败");
        return NULL;
    }
    type->kind = kind;
    type->element_type = NULL;
    type->key_type = NULL;
    type->value_type = NULL;
    type->return_type = NULL;
    type->param_types = NULL;
    type->param_count = 0;
    return type;
}

// 创建数组类型
TypeInfo* type_array(TypeInfo* element_type) {
    TypeInfo* type = type_new(TYPE_ARRAY);
    if (type) {
        type->element_type = element_type;
    }
    return type;
}

// 获取驻留的数组类型 Array[elem_kind]：
// OP_ARRAY 每个数组字面量都要设置 type_info，若每次都 type_new+type_array
// 会产生 2 次裸 calloc（不走 GC），导致内存随数组字面量数量线性膨胀（约 3 倍）。
// 这里按元素 TypeKind 驻留缓存，同一线程内重复使用同一实例，零分配。
// GC 是线程局部的，缓存也用 THREAD_LOCAL 隔离，避免跨线程竞争。
TypeInfo* type_get_array_cached(TypeKind elem_kind) {
    // 仅缓存 OP_ARRAY 会产生的基础元素类型
    if (elem_kind < 0 || elem_kind >= TYPE_KIND_COUNT) return NULL;
    static THREAD_LOCAL TypeInfo* cache[TYPE_KIND_COUNT];
    if (!cache[elem_kind]) {
        TypeInfo* elem_type = type_new(elem_kind);
        if (!elem_type) return NULL;
        TypeInfo* arr_type = type_array(elem_type);
        if (!arr_type) {
            type_free(elem_type);
            return NULL;
        }
        // 驻留类型标记为不可释放（type_free 跳过），生命周期与线程相同
        elem_type->interned = 1;
        arr_type->interned = 1;
        cache[elem_kind] = arr_type;
    }
    return cache[elem_kind];
}

// 创建字典类型
TypeInfo* type_dict(TypeInfo* key_type, TypeInfo* value_type) {
    TypeInfo* type = type_new(TYPE_DICT);
    if (type) {
        type->key_type = key_type;
        type->value_type = value_type;
    }
    return type;
}

// 创建泛型指针类型 Ptr[T]
TypeInfo* type_ptr_generic(TypeInfo* element_type) {
    TypeInfo* type = type_new(TYPE_PTR_GENERIC);
    if (type) {
        type->element_type = element_type;
    }
    return type;
}

// 创建 Channel[T]（TH4，2026-10-12）：T = `receive()` 的返回类型
//   与 Thread[T] 同口径：**不是新的 kind**，就在 TYPE_CHANNEL 的 element_type 槽上挂 ✓
//   （`element_type == NULL` = 裸 `Channel`，即"元素类型未知" —— 与 Array/Ptr 同口径 ✓）
TypeInfo* type_channel_generic(TypeInfo* element_type) {
    TypeInfo* type = type_new(TYPE_CHANNEL);
    if (type) {
        type->element_type = element_type;
    }
    return type;
}

// ★ 2026-11-27：`Frozen[T]` —— 冻结/只读视图。**不新增 TypeKind**，只给底层类型打 frozen 位。
//   为什么先深拷贝再释放：inner 可能是驻留实例（`type_get_array_cached`）或被别处共享的
//   TypeInfo，就地置位会污染它们 ⇒ 必须"复制一份 + 改名"。interned 的 type_free 是空操作，
//   不会破坏缓存 ✓
TypeInfo* type_frozen(TypeInfo* inner) {
    if (!inner) {
        TypeInfo* t = type_new(TYPE_ANY);
        if (t) t->frozen = 1;
        return t;
    }
    TypeInfo* copy = type_copy(inner);
    if (!copy) return inner;          // 分配失败：退化成"没打标记"（不会更糟）
    type_free(inner);
    copy->frozen = 1;
    return copy;
}

// 创建 Thread[T]（TH4 顺带：解析器现在能吃 `Thread[T]` 标注了 —— 之前只能由原生规格内部构造）
TypeInfo* type_thread_generic(TypeInfo* element_type) {
    TypeInfo* type = type_new(TYPE_THREAD);
    if (type) {
        type->element_type = element_type;
    }
    return type;
}

// ★ T3（2026-10-12，见 LenoDocsSrc/site/待办与路线图.html 的 §T3）：`Future[T]` —— T = `await` 解包出来的类型。
//   与 type_channel_generic / type_thread_generic 同形（同一范式：`element_type` 槽 ✓）。
//   为什么需要：此前 `Future` **不带元素类型** ⇒ `await X` 只能靠"被等待的表达式恰好是个调用"
//   再去挖声明返回类型的启发式（semantic_type.c 的 AST_AWAIT）⇒ 只要 Future 来自
//   **变量 / 形参 / 字段 / `w?.go()`**，就推不出来（T3 的 C3 / C6）✗
TypeInfo* type_future_generic(TypeInfo* element_type) {
    TypeInfo* type = type_new(TYPE_FUTURE);
    if (type) {
        type->element_type = element_type;
    }
    return type;
}

// 创建函数类型
TypeInfo* type_function(TypeInfo* return_type, TypeInfo** param_types, int param_count) {
    TypeInfo* type = type_new(TYPE_FUNCTION);
    if (type) {
        type->return_type = return_type;
        if (param_count > 0 && param_types) {
            type->param_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * param_count);
            if (type->param_types) {
                for (int i = 0; i < param_count; i++) {
                    type->param_types[i] = type_copy(param_types[i]);
                }
                type->param_count = param_count;
            }
        } else {
            type->param_types = NULL;
            type->param_count = 0;
        }
    }
    return type;
}

// 创建泛型类型参数 (如 T, U)
TypeInfo* type_generic_param(const char* name) {
    TypeInfo* type = type_new(TYPE_GENERIC_PARAM);
    if (type && name) {
        type->type_param_name = strdup(name);
    }
    return type;
}

// 创建带约束的泛型类型参数 (如 T: Comparable)
TypeInfo* type_generic_param_constrained(const char* name, const char* constraint) {
    TypeInfo* type = type_new(TYPE_GENERIC_PARAM);
    if (type) {
        if (name) type->type_param_name = strdup(name);
        if (constraint) type->constraint_name = strdup(constraint);
    }
    return type;
}

// 创建多返回值类型 [T1, T2, ...]
// 复用 param_types/param_count 字段存储返回值类型列表
TypeInfo* type_multi_ret(TypeInfo** ret_types, int count) {
    TypeInfo* type = type_new(TYPE_MULTI_RET);
    if (type && count > 0 && ret_types) {
        type->param_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * count);
        if (type->param_types) {
            for (int i = 0; i < count; i++) {
                type->param_types[i] = type_copy(ret_types[i]);
            }
            type->param_count = count;
        }
    }
    return type;
}

// 释放类型信息
void type_free(TypeInfo* type) {
    if (!type) return;
    // 驻留类型（如 OP_ARRAY 缓存的 Array[int]）被多个对象共享，不可释放
    if (type->interned) return;
    type_free(type->element_type);
    type_free(type->key_type);
    type_free(type->value_type);
    type_free(type->return_type);
    if (type->param_types) {
        for (int i = 0; i < type->param_count; i++) {
            type_free(type->param_types[i]);
        }
        free(type->param_types);
    }
    if (type->struct_name) {
        free(type->struct_name);
    }
    if (type->module_qualifier) {
        // US1：解析阶段的模块前缀（`m.Pt` 的 `m`）—— 归一化后通常是 NULL，但报错早退时会有值 ✓
        free(type->module_qualifier);
    }
    if (type->type_param_name) {
        free(type->type_param_name);
    }
    if (type->constraint_name) {
        free(type->constraint_name);
    }
    if (type->generic_args) {
        for (int i = 0; i < type->generic_count; i++) {
            type_free(type->generic_args[i]);
        }
        free(type->generic_args);
    }
    free(type);
}

// 类型相等检查
int type_equals(TypeInfo* a, TypeInfo* b) {
    if (!a || !b) return a == b;
    if (a->kind != b->kind) return 0;
    if (a->nullable != b->nullable) return 0;
    // frozen 是类型的一部分：`Frozen[Array[int]]` ≠ `Array[int]`（2026-11-27）
    if (a->frozen != b->frozen) return 0;
    
    switch (a->kind) {
        case TYPE_ARRAY:
            return type_equals(a->element_type, b->element_type);
        case TYPE_DICT:
            return type_equals(a->key_type, b->key_type) &&
                   type_equals(a->value_type, b->value_type);
        case TYPE_PTR_GENERIC:
            return type_equals(a->element_type, b->element_type);
        case TYPE_CHANNEL:
            // Channel[T]（TH4，2026-10-12）：元素槽参与相等判断 ✓
            //   ⚠ 裸 `Channel`（element_type = NULL）与 `Channel[int]` **不相等** ⇒ 赋值兼容
            //     由 type_is_compatible 里的专门规则放行（见那里的 TYPE_CHANNEL 段 ✓）
            return type_equals(a->element_type, b->element_type);
        case TYPE_THREAD:
            // ★ 2026-12-02（压测发现）：Thread[T] 的元素槽也必须参与相等判断。
            //   此前这里**没有** TYPE_THREAD 分支 ⇒ 掉进 `default: return 1` ⇒
            //   `Thread[SongRow]` 与 `Thread[string]` 被判"相等"，而 type_is_compatible
            //   开头又有 `if (type_equals(...)) return 1;` 的短路 ⇒ 整类元素类型不匹配
            //   静默放行（赋值 / 传参 / 返回全中）。口径与 Channel/Future 一致 ✓
            return type_equals(a->element_type, b->element_type);
        case TYPE_FUTURE:
            // Future[T]（T3，2026-10-12）：同 Channel/Thread 口径 —— 元素槽参与相等判断 ✓
            //   ⚠ 裸 `Future` 与 `Future[int]` **不相等** ⇒ 赋值兼容由 type_is_compatible 放行 ✓
            //     （native 形参规格基本都是裸 `Future`，靠那条规则收下 `Future[int]` ✓）
            return type_equals(a->element_type, b->element_type);
        case TYPE_FUNCTION: {
            // 处理 return_type：NULL 指针等同于 TYPE_NULL（void 返回）
            // 无显式返回类型的函数 return_type=NULL，func(...):void 的 return_type=TYPE_NULL
            int ret_equal;
            if (!a->return_type && !b->return_type) {
                ret_equal = 1;
            } else if (!a->return_type || !b->return_type) {
                // 一个 NULL 指针一个非 NULL：NULL 指针视为 void（TYPE_NULL）
                TypeInfo* non_null = a->return_type ? a->return_type : b->return_type;
                ret_equal = (non_null->kind == TYPE_NULL || non_null->kind == TYPE_ANY);
            } else {
                ret_equal = type_equals(a->return_type, b->return_type);
            }
            if (!ret_equal) return 0;
            if (a->param_count != b->param_count) return 0;
            for (int i = 0; i < a->param_count; i++) {
                if (!type_equals(a->param_types[i], b->param_types[i])) return 0;
            }
            return 1;
        }
        case TYPE_STRUCT:
        case TYPE_CSTRUCT:
        case TYPE_FACE:
        case TYPE_CLIB:
        case TYPE_CFUNC:
            // ⚠ `module_qualifier`（US1 的 `m.Pt` 前缀）**故意不参与比较** —— 它是**解析阶段
            //   的临时标记**，`resolve_alias_in_type` 见到它就做一次隐式 use 然后清空 ⇒
            //   走到相等判断时通常已经是 NULL 了 ✓。若把它算进来，`m.Pt` 与 `Pt` 会被判成
            //   不同类型 ⇒ 赋值/传参处冒出一堆假的不匹配报错 ✗（名字本来就是这套类型系统的
            //   唯一身份，两个模块的同名 struct 在本仓本来就不可共存 ✓）。
            if (a->struct_name && b->struct_name) {
                if (strcmp(a->struct_name, b->struct_name) != 0) return 0;
            } else if (a->struct_name != b->struct_name) {
                return 0;
            }
            // 比较泛型参数
            if (a->generic_count != b->generic_count) return 0;
            for (int i = 0; i < a->generic_count; i++) {
                if (!type_equals(a->generic_args[i], b->generic_args[i])) return 0;
            }
            return 1;
        case TYPE_GENERIC_PARAM:
            if (a->type_param_name && b->type_param_name) {
                return strcmp(a->type_param_name, b->type_param_name) == 0;
            }
            return a->type_param_name == b->type_param_name;
        case TYPE_MULTI_RET: {
            if (a->param_count != b->param_count) return 0;
            for (int i = 0; i < a->param_count; i++) {
                if (!type_equals(a->param_types[i], b->param_types[i])) return 0;
            }
            return 1;
        }
        default:
            return 1;
    }
}

// 复制类型信息（深拷贝）
TypeInfo* type_copy(TypeInfo* type) {
    if (!type) return NULL;
    
    TypeInfo* copy = type_new(type->kind);
    if (!copy) return NULL;
    // ★ 2026-11-27：frozen 位必须跟着复制 —— 漏了它，形参/字段/表达式缓存里的
    //   `Frozen[Array[int]]` 会悄悄退化成 `Array[int]`，编译期的只读保证就没了。
    copy->frozen = type->frozen;
    
    switch (type->kind) {
        case TYPE_ARRAY:
            copy->element_type = type_copy(type->element_type);
            break;
        case TYPE_PTR_GENERIC:
            copy->element_type = type_copy(type->element_type);
            break;
        case TYPE_THREAD:
            // Thread[T]（T = join 的返回类型，2026-09-28）：T 存 element_type 槽 ⇒
            // 复制/释放/渲染都要带上（type_free 是全槽释放 ✓ 无需改）
            copy->element_type = type_copy(type->element_type);
            break;
        case TYPE_CHANNEL:
            // Channel[T]（TH4，2026-10-12）：T = `receive()` 的返回类型，同用 element_type 槽 ✓
            copy->element_type = type_copy(type->element_type);
            break;
        case TYPE_FUTURE:
            // Future[T]（T3，2026-10-12）：T = `await` 解包出来的类型。
            //   ⚠ 这里**必须**带上 —— 语义层到处 type_copy（表达式类型的 cached_type、符号类型 …），
            //     漏了就是把元素类型悄悄丢掉 ⇒ `await` 又退回"挖调用点"的启发式（T3 的 C3/C6 复发）✗
            copy->element_type = type_copy(type->element_type);
            break;
        case TYPE_DICT:
            copy->key_type = type_copy(type->key_type);
            copy->value_type = type_copy(type->value_type);
            break;
        case TYPE_FUNCTION:
            copy->return_type = type_copy(type->return_type);
            if (type->param_count > 0 && type->param_types) {
                copy->param_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * type->param_count);
                if (copy->param_types) {
                    for (int i = 0; i < type->param_count; i++) {
                        copy->param_types[i] = type_copy(type->param_types[i]);
                    }
                    copy->param_count = type->param_count;
                }
            }
            break;
        case TYPE_STRUCT:
        case TYPE_FACE:
        case TYPE_CSTRUCT:
        case TYPE_CLIB:
        case TYPE_CFUNC:
        case TYPE_ENUM:
            if (type->struct_name) {
                copy->struct_name = strdup(type->struct_name);
            }
            if (type->module_qualifier) {
                // US1：模块前缀也一起带走 —— 拷贝出来的类型（如泛型实参传递路径）同样需要被
                //   解析成"隐式 use"（谁先解析谁清空，见 resolve_alias_in_type ✓）
                copy->module_qualifier = strdup(type->module_qualifier);
            }
            // 深拷贝泛型参数
            if (type->generic_count > 0 && type->generic_args) {
                copy->generic_args = (TypeInfo**)malloc(sizeof(TypeInfo*) * type->generic_count);
                if (copy->generic_args) {
                    for (int i = 0; i < type->generic_count; i++) {
                        copy->generic_args[i] = type_copy(type->generic_args[i]);
                    }
                    copy->generic_count = type->generic_count;
                }
            }
            break;
        case TYPE_GENERIC_PARAM:
            if (type->type_param_name) {
                copy->type_param_name = strdup(type->type_param_name);
            }
            if (type->constraint_name) {
                copy->constraint_name = strdup(type->constraint_name);
            }
            break;
        case TYPE_MULTI_RET:
            if (type->param_count > 0 && type->param_types) {
                copy->param_types = (TypeInfo**)malloc(sizeof(TypeInfo*) * type->param_count);
                if (copy->param_types) {
                    for (int i = 0; i < type->param_count; i++) {
                        copy->param_types[i] = type_copy(type->param_types[i]);
                    }
                    copy->param_count = type->param_count;
                }
            }
            break;
        default:
            break;
    }

    copy->nullable = type->nullable;
    copy->line = type->line;
    copy->column = type->column;
    return copy;
}

// 辅助函数：构建泛型类型字符串（递归）
static void build_generic_type_string(TypeInfo* type, char* buf, size_t buf_size, size_t* offset) {
    if (!type) {
        const char* str = "unknown";
        size_t len = strlen(str);
        if (*offset + len < buf_size - 1) {
            memcpy(buf + *offset, str, len);
            *offset += len;
            buf[*offset] = '\0';
        }
        return;
    }
    
    // ★ 2026-11-27：frozen 在**渲染**上包一层（`Frozen[Array[int]]`），
    //   内部实现仍是底层 kind。用栈上浅拷贝去掉标记再递归，避免"无限包自己"。
    if (type->frozen) {
        const char* fp = "Frozen[";
        size_t fl = strlen(fp);
        if (*offset + fl < buf_size - 1) {
            memcpy(buf + *offset, fp, fl);
            *offset += fl;
        }
        TypeInfo inner = *type;
        inner.frozen = 0;
        build_generic_type_string(&inner, buf, buf_size, offset);
        if (*offset + 1 < buf_size) {
            buf[*offset] = ']';
            (*offset)++;
            buf[*offset] = '\0';
        }
        return;
    }

    switch (type->kind) {
        case TYPE_ARRAY: {
            // Array[ElementType] 或 Array（元素类型未指定）
            const char* prefix = "Array";
            size_t prefix_len = strlen(prefix);
            if (*offset + prefix_len < buf_size - 1) {
                memcpy(buf + *offset, prefix, prefix_len);
                *offset += prefix_len;
            }
            // 如果有元素类型，输出 [ElementType]
            if (type->element_type) {
                if (*offset + 1 < buf_size) {
                    buf[*offset] = '[';
                    (*offset)++;
                }
                // 递归输出元素类型
                build_generic_type_string(type->element_type, buf, buf_size, offset);
                // 闭合 ]
                if (*offset + 1 < buf_size) {
                    buf[*offset] = ']';
                    (*offset)++;
                    buf[*offset] = '\0';
                }
            }
            break;
        }
        case TYPE_DICT: {
            // Dict[KeyType, ValueType]
            // ⚠ 源码只写 `Dict`（没给键值实参）时 key_type / value_type 都是 NULL ⇒ 应当显示**裸
            //   `Dict`**（与上面 Array 在 element_type 为 NULL 时同口径），而不是
            //   `Dict[unknown, unknown]` —— 后者看着像"类型信息丢了"，实际是源码本来就没写
            //   （实测 LSP 悬停：`func createTitleBar(Dict[unknown, unknown] opts)` 很唬人）✓
            if (!type->key_type && !type->value_type) {
                const char* only = "Dict";
                size_t only_len = strlen(only);
                if (*offset + only_len < buf_size - 1) {
                    memcpy(buf + *offset, only, only_len);
                    *offset += only_len;
                    buf[*offset] = '\0';
                }
                break;
            }
            const char* prefix = "Dict[";
            size_t prefix_len = strlen(prefix);
            if (*offset + prefix_len < buf_size - 1) {
                memcpy(buf + *offset, prefix, prefix_len);
                *offset += prefix_len;
            }
            // 键类型
            build_generic_type_string(type->key_type, buf, buf_size, offset);
            // 逗号和空格
            if (*offset + 2 < buf_size) {
                buf[*offset] = ',';
                buf[*offset + 1] = ' ';
                *offset += 2;
            }
            // 值类型
            build_generic_type_string(type->value_type, buf, buf_size, offset);
            // 闭合 ]
            if (*offset + 1 < buf_size) {
                buf[*offset] = ']';
                (*offset)++;
                buf[*offset] = '\0';
            }
            break;
        }
        case TYPE_PTR_GENERIC: {
            // Ptr[ElementType]
            const char* prefix = "Ptr";
            size_t prefix_len = strlen(prefix);
            if (*offset + prefix_len < buf_size - 1) {
                memcpy(buf + *offset, prefix, prefix_len);
                *offset += prefix_len;
            }
            if (type->element_type) {
                if (*offset + 1 < buf_size) {
                    buf[*offset] = '[';
                    (*offset)++;
                }
                build_generic_type_string(type->element_type, buf, buf_size, offset);
                if (*offset + 1 < buf_size) {
                    buf[*offset] = ']';
                    (*offset)++;
                    buf[*offset] = '\0';
                }
            }
            break;
        }
        case TYPE_THREAD: {
            // Thread[T]（T = join 的返回类型；无 T = 裸 Thread —— 与 Array/Ptr 同口径）
            const char* tprefix = "Thread";
            size_t tprefix_len = strlen(tprefix);
            if (*offset + tprefix_len < buf_size - 1) {
                memcpy(buf + *offset, tprefix, tprefix_len);
                *offset += tprefix_len;
            }
            if (type->element_type) {
                if (*offset + 1 < buf_size) {
                    buf[*offset] = '[';
                    (*offset)++;
                }
                build_generic_type_string(type->element_type, buf, buf_size, offset);
                if (*offset + 1 < buf_size) {
                    buf[*offset] = ']';
                    (*offset)++;
                    buf[*offset] = '\0';
                }
            }
            break;
        }
        case TYPE_FUTURE: {
            // Future[T]（T3，2026-10-12）：T = `await` 解包出来的类型；无 T = 裸 Future
            //   （报错/hover 里能看到元素类型 —— 否则 `Future[int]` 会被写成 `Future` ✓）
            const char* fprefix = "Future";
            size_t fprefix_len = strlen(fprefix);
            if (*offset + fprefix_len < buf_size - 1) {
                memcpy(buf + *offset, fprefix, fprefix_len);
                *offset += fprefix_len;
            }
            if (type->element_type) {
                if (*offset + 1 < buf_size) {
                    buf[*offset] = '[';
                    (*offset)++;
                }
                build_generic_type_string(type->element_type, buf, buf_size, offset);
                if (*offset + 1 < buf_size) {
                    buf[*offset] = ']';
                    (*offset)++;
                    buf[*offset] = '\0';
                }
            }
            break;
        }
        case TYPE_CHANNEL: {
            // Channel[T]（TH4，2026-10-12）：T = `receive()` 的返回类型；无 T = 裸 Channel
            //   （诊断 / hover 里能看到元素类型 —— 否则 `Channel[int]` 的报错会写成 `Channel` ✗）
            const char* cprefix = "Channel";
            size_t cprefix_len = strlen(cprefix);
            if (*offset + cprefix_len < buf_size - 1) {
                memcpy(buf + *offset, cprefix, cprefix_len);
                *offset += cprefix_len;
            }
            if (type->element_type) {
                if (*offset + 1 < buf_size) {
                    buf[*offset] = '[';
                    (*offset)++;
                }
                build_generic_type_string(type->element_type, buf, buf_size, offset);
                if (*offset + 1 < buf_size) {
                    buf[*offset] = ']';
                    (*offset)++;
                    buf[*offset] = '\0';
                }
            }
            break;
        }
        case TYPE_FUNCTION: {
            // func():ReturnType 或 func(ParamType1, ParamType2):ReturnType
            const char* prefix = "func(";
            size_t prefix_len = strlen(prefix);
            if (*offset + prefix_len < buf_size - 1) {
                memcpy(buf + *offset, prefix, prefix_len);
                *offset += prefix_len;
            }
            // 参数类型
            for (int i = 0; i < type->param_count; i++) {
                if (i > 0) {
                    if (*offset + 2 < buf_size) {
                        buf[*offset] = ',';
                        buf[*offset + 1] = ' ';
                        *offset += 2;
                    }
                }
                build_generic_type_string(type->param_types[i], buf, buf_size, offset);
            }
            // 闭合参数列表和返回类型
            if (type->return_type) {
                const char* sep = "):";
                size_t sep_len = strlen(sep);
                if (*offset + sep_len < buf_size - 1) {
                    memcpy(buf + *offset, sep, sep_len);
                    *offset += sep_len;
                }
                // void 返回类型（TYPE_NULL）显示为 "void"
                if (type->return_type->kind == TYPE_NULL) {
                    const char* void_str = "void";
                    size_t void_len = strlen(void_str);
                    if (*offset + void_len < buf_size - 1) {
                        memcpy(buf + *offset, void_str, void_len);
                        *offset += void_len;
                    }
                } else {
                    build_generic_type_string(type->return_type, buf, buf_size, offset);
                }
            } else {
                if (*offset + 1 < buf_size) {
                    buf[*offset] = ')';
                    (*offset)++;
                    buf[*offset] = '\0';
                }
            }
            break;
        }
        case TYPE_STRUCT: {
            // struct TypeName 或 struct（无名称）或 TypeName[int]（有泛型参数时省略 struct 前缀）
            if (type->generic_count > 0 && type->struct_name) {
                // 有泛型参数时直接输出 TypeName[int, string]
                size_t name_len = strlen(type->struct_name);
                if (*offset + name_len < buf_size - 1) {
                    memcpy(buf + *offset, type->struct_name, name_len);
                    *offset += name_len;
                }
                if (*offset + 1 < buf_size) {
                    buf[*offset] = '[';
                    (*offset)++;
                }
                for (int i = 0; i < type->generic_count; i++) {
                    if (i > 0) {
                        if (*offset + 2 < buf_size) {
                            buf[*offset] = ',';
                            buf[*offset + 1] = ' ';
                            *offset += 2;
                        }
                    }
                    build_generic_type_string(type->generic_args[i], buf, buf_size, offset);
                }
                if (*offset + 1 < buf_size) {
                    buf[*offset] = ']';
                    (*offset)++;
                    buf[*offset] = '\0';
                }
            } else {
                const char* prefix = "struct";
                size_t prefix_len = strlen(prefix);
                if (*offset + prefix_len < buf_size - 1) {
                    memcpy(buf + *offset, prefix, prefix_len);
                    *offset += prefix_len;
                }
                if (type->struct_name) {
                    if (*offset + 1 < buf_size) {
                        buf[*offset] = ' ';
                        (*offset)++;
                    }
                    size_t name_len = strlen(type->struct_name);
                    if (*offset + name_len < buf_size - 1) {
                        memcpy(buf + *offset, type->struct_name, name_len);
                        *offset += name_len;
                        buf[*offset] = '\0';
                    }
                }
            }
            break;
        }
        case TYPE_FACE: {
            const char* prefix = "face";
            size_t prefix_len = strlen(prefix);
            if (*offset + prefix_len < buf_size - 1) {
                memcpy(buf + *offset, prefix, prefix_len);
                *offset += prefix_len;
            }
            if (type->struct_name) {
                if (*offset + 1 < buf_size) {
                    buf[*offset] = ' ';
                    (*offset)++;
                }
                size_t name_len = strlen(type->struct_name);
                if (*offset + name_len < buf_size - 1) {
                    memcpy(buf + *offset, type->struct_name, name_len);
                    *offset += name_len;
                    buf[*offset] = '\0';
                }
            }
            break;
        }
        case TYPE_CSTRUCT: {
            // cstruct TypeName 或 cstruct（无名称）
            const char* prefix = "cstruct";
            size_t prefix_len = strlen(prefix);
            if (*offset + prefix_len < buf_size - 1) {
                memcpy(buf + *offset, prefix, prefix_len);
                *offset += prefix_len;
            }
            // 如果有 struct 名称，输出名称
            if (type->struct_name) {
                if (*offset + 1 < buf_size) {
                    buf[*offset] = ' ';
                    (*offset)++;
                }
                size_t name_len = strlen(type->struct_name);
                if (*offset + name_len < buf_size - 1) {
                    memcpy(buf + *offset, type->struct_name, name_len);
                    *offset += name_len;
                    buf[*offset] = '\0';
                }
            }
            break;
        }
        case TYPE_CLIB:
        case TYPE_CFUNC: {
            // clib/cfunc TypeName
            const char* prefix = (type->kind == TYPE_CFUNC) ? "cfunc" : "clib";
            size_t prefix_len = strlen(prefix);
            if (*offset + prefix_len < buf_size - 1) {
                memcpy(buf + *offset, prefix, prefix_len);
                *offset += prefix_len;
            }
            if (type->struct_name) {
                if (*offset + 1 < buf_size) {
                    buf[*offset] = ' ';
                    (*offset)++;
                }
                size_t name_len = strlen(type->struct_name);
                if (*offset + name_len < buf_size - 1) {
                    memcpy(buf + *offset, type->struct_name, name_len);
                    *offset += name_len;
                    buf[*offset] = '\0';
                }
            }
            break;
        }
        case TYPE_GENERIC_PARAM: {
            // 输出泛型参数名 (T, U 等)
            const char* name = type->type_param_name ? type->type_param_name : "T";
            size_t len = strlen(name);
            if (*offset + len < buf_size - 1) {
                memcpy(buf + *offset, name, len);
                *offset += len;
                buf[*offset] = '\0';
            }
            break;
        }
        case TYPE_MULTI_RET: {
            // 输出 [T1, T2, ...]
            if (*offset + 1 < buf_size) {
                buf[*offset] = '[';
                (*offset)++;
            }
            for (int i = 0; i < type->param_count; i++) {
                if (i > 0) {
                    if (*offset + 2 < buf_size) {
                        buf[*offset] = ',';
                        buf[*offset + 1] = ' ';
                        *offset += 2;
                    }
                }
                build_generic_type_string(type->param_types[i], buf, buf_size, offset);
            }
            if (*offset + 1 < buf_size) {
                buf[*offset] = ']';
                (*offset)++;
                buf[*offset] = '\0';
            }
            break;
        }
        default: {
            // 基础类型
            const char* type_str = type_kind_to_string(type->kind);
            size_t len = strlen(type_str);
            if (*offset + len < buf_size - 1) {
                memcpy(buf + *offset, type_str, len);
                *offset += len;
                buf[*offset] = '\0';
            }
            break;
        }
    }

    // 可空类型后缀
    if (type->nullable) {
        if (*offset + 1 < buf_size - 1) {
            buf[*offset] = '?';
            (*offset)++;
            buf[*offset] = '\0';
        }
    }

    // 统一终结（2026-09-18 修）：各分支**只在"追加名字/闭合括号"时补 '\0'**，只写前缀就
    // break 的分支（如元素类型未指定的 Array、无名 struct/face/cstruct/clib、无返回类型的
    // func(...)）不会终结 ⇒ 把**上一次调用**留在 thread-local 缓冲区里的尾巴带出来。
    // 实测：struct 字段 `Array items` 报错时输出 `实际 Arrayg` —— "Array"(5) 覆写到上一轮的
    // "string" 上、第 6 位留下 'g'。这一行放在函数末尾，一次覆盖所有分支（各分支自己的终结
    // 保留不动：递归调用途中也需要终止符，缺了会读到上一层的残留）。
    // 守这个行为的用例：assert/test_type_to_string_termination.leno
    if (*offset < buf_size) buf[*offset] = '\0';
}

// 类型转字符串（使用线程本地存储，确保线程安全）
const char* type_to_string(TypeInfo* type) {
    if (!type) return "unknown";

    // 使用线程本地存储缓冲区，每个线程有独立的缓冲区
    #ifdef _MSC_VER
        static __declspec(thread) char buf[BUFFER_MEDIUM];
    #else
        static __thread char buf[BUFFER_MEDIUM];
    #endif

    size_t offset = 0;
    buf[0] = '\0';
    build_generic_type_string(type, buf, BUFFER_MEDIUM, &offset);
    return buf;
}

// 整数类判定（口径：**枚举 = int**）——「必须是整数」的地方统一走这里，别各写一份小判据：
//   枚举成员在语义期就折叠成 int、`type(E.X)` == "int"，所以**枚举类型**的变量/形参同样是整数；
//   C 布局整型（i8..c_ssize）与 bigint 也属整数（前者与 int 双向兼容、后者与 int 互通 ✓）。
//   为什么要有它：历史上多处写 `kind == TYPE_INT` 的小判据，抄漏枚举 ⇒ 出现
//     · 数组下标：`a[枚举变量]` 报「数组索引必须是整数类型，实际为 int」（自相矛盾 ✗）
//     · 原生形参：`a.insert(枚举变量, v)` 报「期望 'int'，但传入 'int'」✗
//   （2026-10-12 修复的那批）
int type_is_integer_kind(TypeKind kind) {
    return kind == TYPE_INT || kind == TYPE_BIGINT || kind == TYPE_ENUM ||
           (kind >= TYPE_I8 && kind <= TYPE_C_SSIZE);
}

// TypeKind 转字符串
const char* type_kind_to_string(TypeKind kind) {
    switch (kind) {
        case TYPE_INFER:    return "var";  // 推断类型显示为 var（与 any 区分）
        case TYPE_INT:      return "int";
        case TYPE_FLOAT:    return "float";
        case TYPE_STRING:   return "string";
        case TYPE_BOOL:     return "bool";
        case TYPE_ARRAY:    return "Array";
        case TYPE_DICT:     return "Dict";
        case TYPE_BIGINT:   return "int";  // 对外统一为 int
        case TYPE_NULL:     return "null";
        case TYPE_FILE:     return "File";
        case TYPE_SOCKET:   return "Socket";
        case TYPE_CHANNEL:  return "Channel";
        case TYPE_ATOMIC:   return "Atomic";
        case TYPE_THREAD:   return "Thread";
        case TYPE_FUTURE:   return "Future";
        case TYPE_PTR:      return "Ptr";
        case TYPE_PTR_GENERIC: return "Ptr";
        case TYPE_ANY:      return "any";
        case TYPE_FUNCTION: return "func";
        case TYPE_STRUCT:   return "struct";
        case TYPE_FACE:     return "face";
        // 枚举对外统一为 int（同下面 TYPE_BIGINT 的处理）：成员折叠成 int、运行期
        // `type(E.X)` 与 `type(枚举变量)` 都是 "int" ⇒ 报错文本里也该是 int ✓
        // ⚠ 缺这一支时，默认落到 `default: return "unknown"`，于是出现
        //   「期望 'i32', 实际 'unknown'」这种**看着像类型丢了**的误导性报文（2026-10-12 修 ✓）
        case TYPE_ENUM:     return "int";
        // C 布局类型
        case TYPE_I8:       return "i8";
        case TYPE_U8:       return "u8";
        case TYPE_I16:      return "i16";
        case TYPE_U16:      return "u16";
        case TYPE_I32:      return "i32";
        case TYPE_U32:      return "u32";
        case TYPE_I64:      return "i64";
        case TYPE_U64:      return "u64";
        case TYPE_F32:      return "f32";
        case TYPE_F64:      return "f64";
        case TYPE_C_INT:    return "c_int";
        case TYPE_C_UINT:   return "c_uint";
        case TYPE_C_LONG:   return "c_long";
        case TYPE_C_ULONG:  return "c_ulong";
        case TYPE_C_LONGLONG:  return "c_longlong";
        case TYPE_C_ULONGLONG: return "c_ulonglong";
        case TYPE_C_SIZE:   return "c_size";
        case TYPE_C_SSIZE:  return "c_ssize";
        case TYPE_CSTRUCT:  return "cstruct";
        case TYPE_CLIB:     return "clib";
        case TYPE_CFUNC:    return "cfunc";
        case TYPE_STR8:     return "str8";
        case TYPE_STR16:    return "str16";
        case TYPE_GENERIC_PARAM: return "generic";
        case TYPE_MULTI_RET: return "multi-ret";
        case TYPE_POISON:   return "any";   // 兜底显示（正常已被级联抑制挡住，不会进诊断）
        default:            return "unknown";
    }
}

// 从Value推断类型
TypeInfo* type_infer_from_value(Value* v) {
    if (!v) return type_new(TYPE_ANY);

    switch (val_get_type(*v)) {
        case VAL_INT:
            return type_new(TYPE_INT);
        case VAL_FLOAT:
            return type_new(TYPE_FLOAT);
        case VAL_BOOL:
            return type_new(TYPE_BOOL);
        case VAL_NULL:
            return type_new(TYPE_NULL);
        case VAL_OBJ:
            if (val_as_obj(*v)->type == OBJ_STRING) {
                return type_new(TYPE_STRING);
            } else if (val_as_obj(*v)->type == OBJ_ARRAY) {
                ObjArray* arr = (ObjArray*)val_as_obj(*v);
                if (arr->count == 0) {
                    return type_array(type_new(TYPE_ANY));
                }
                TypeInfo* elem_type = type_infer_from_value(&arr->elements[0]);
                for (int i = 1; i < arr->count; i++) {
                    TypeInfo* curr = type_infer_from_value(&arr->elements[i]);
                    if (!type_equals(elem_type, curr)) {
                        type_free(elem_type);
                        type_free(curr);
                        return type_array(type_new(TYPE_ANY));
                    }
                    type_free(curr);
                }
                return type_array(elem_type);
            } else if (val_as_obj(*v)->type == OBJ_DICT) {
                return type_new(TYPE_DICT);
            } else if (val_as_obj(*v)->type == OBJ_STRUCT) {
                ObjStruct* struct_obj = (ObjStruct*)val_as_obj(*v);
                TypeInfo* type = type_new(TYPE_STRUCT);
                if (type && struct_obj->def && struct_obj->def->name) {
                    type->struct_name = strdup(struct_obj->def->name);
                }
                return type;
            } else if (val_as_obj(*v)->type == OBJ_CSTRUCT) {
                ObjCStruct* cstruct_obj = (ObjCStruct*)val_as_obj(*v);
                TypeInfo* type = type_new(TYPE_CSTRUCT);
                if (type && cstruct_obj->def && cstruct_obj->def->name) {
                    type->struct_name = strdup(cstruct_obj->def->name);
                }
                return type;
            } else if (val_as_obj(*v)->type == OBJ_FILE) {
                return type_new(TYPE_FILE);
            } else if (val_as_obj(*v)->type == OBJ_DICT) {
                return type_new(TYPE_DICT);
            } else if (val_as_obj(*v)->type == OBJ_FFI_POINTER) {
                ObjFFIPointer* ffi_ptr = (ObjFFIPointer*)val_as_obj(*v);
                if (ffi_ptr->element_type != TYPE_PTR && ffi_ptr->element_type != TYPE_INFER) {
                    // Ptr[T] - 带有具体元素类型的指针
                    return type_ptr_generic(type_new(ffi_ptr->element_type));
                }
                return type_new(TYPE_PTR);
            } else if (val_as_obj(*v)->type == OBJ_FFI_LIBRARY) {
                return type_new(TYPE_PTR);
            } else if (val_as_obj(*v)->type == OBJ_FFI_CALLBACK) {
                return type_new(TYPE_PTR);
            } else if (val_as_obj(*v)->type == OBJ_SOCKET) {
                return type_new(TYPE_SOCKET);
            } else if (val_as_obj(*v)->type == OBJ_FUTURE) {
                return type_new(TYPE_FUTURE);
            }
            return type_new(TYPE_ANY);
        default:
            return type_new(TYPE_ANY);
    }
}

#ifndef LENO_VM_ONLY
// 从AST推断类型
TypeInfo* type_infer_from_ast(Ast* ast) {
    if (!ast) return type_new(TYPE_ANY);

    switch (ast->kind) {
        case AST_NUM:
            // 检查是否是整数
            if (ast->u.num.is_bigint) {
                return type_new(TYPE_BIGINT);
            }
            if (ast->u.num.value == (int)ast->u.num.value) {
                return type_new(TYPE_INT);
            }
            return type_new(TYPE_FLOAT);
        case AST_STRING:
            return type_new(TYPE_STRING);
        case AST_BOOL:
            return type_new(TYPE_BOOL);
        case AST_NULL:
            return type_new(TYPE_NULL);
        default:
            return type_new(TYPE_ANY);
    }
}

#endif // LENO_VM_ONLY

// 检查类型是否可空
int type_is_nullable(TypeInfo* type) {
    return type && type->nullable;
}

// 哪些 kind 允许 null（引用语义：GC 托管对象 / 句柄 / 函数引用）
//   ★ 2026-11-08：补 CHANNEL / THREAD / FUTURE / SOCKET / FILE。
//     这五个此前只在"struct 字段默认值"那条局部判据里被放行（visit_type_def.inc），
//     于是 `struct A { Channel c = null }` 合法、而 `Channel c = null`（局部变量）、
//     `a.c = null`（赋值）、`f(null)`（实参）全报「类型不匹配」——
//     同一个 null 换个位置就换答案。规则收到这里 ⇒ 一处定义、四处一致。
//   ⚠ 值类型（int / float / bool / bigint）不在此列：它们要 null 必须写 `int?`。
static int kind_accepts_null_ref(TypeKind k) {
    switch (k) {
        case TYPE_PTR: case TYPE_PTR_GENERIC: case TYPE_CSTRUCT:
        case TYPE_STR8: case TYPE_STR16: case TYPE_CLIB: case TYPE_FACE:
        case TYPE_STRUCT: case TYPE_STRING: case TYPE_ARRAY: case TYPE_DICT:
        case TYPE_FUNCTION: case TYPE_ENUM:
        case TYPE_CHANNEL: case TYPE_THREAD: case TYPE_FUTURE:
        case TYPE_ATOMIC:   // 2026-11-26：`Atomic?` 可以接受 null（判空是合法用法）
        case TYPE_SOCKET: case TYPE_FILE:
            return 1;
        default:
            return 0;
    }
}

// clib 调用实参的兼容性：比脚本函数之间的赋值**宽一档** —— `Ptr[T]` ↔ `Ptr[U]` 放行。
// ----------------------------------------------------------------------------
// 为什么必须宽：clib 是用户手写的 C 原型，实参直接进 C，**不存在"函数体里按元素类型
//   解引用"** ⇒ 元素的字面宽度不影响 ABI（两者传进去都是 void*）。
//   而既存代码大量拿 `Ptr[u8]` 当"不透明句柄"传给 `int*` 形参 —— 实测 LenoWeb 的
//   `multiPerform(Ptr[u8] multi, Ptr[u8] running)` 直接喂给 `curl_multi_perform(CURLM*, int*)`
//   ⇒ 若照脚本函数的严格口径（`type_is_compatible`）判，LenoWeb 66 个文件全红。
//   反过来，**脚本函数**之间仍然严格：那边函数体里 `p[0]` 真的按元素类型解引用，
//   而 element_type 是对象上的就地位段 ⇒ `Ptr[i8] b = a` 会把 a 的读法一起改掉
//   （实测 200 → -56，静默错值）。
int type_is_clib_arg_compatible(TypeInfo* expected, TypeInfo* actual) {
    if (!expected || !actual) return 1;
    if (expected->kind == TYPE_PTR_GENERIC && actual->kind == TYPE_PTR_GENERIC) return 1;
    return type_is_compatible(expected, actual);
}

// 检查类型是否兼容（用于赋值）
int type_is_compatible(TypeInfo* target, TypeInfo* source) {
    if (!target || !source) return 1;  // 任意类型都可以
    // 语义错误占位：根因已报过 ⇒ 不再衍生"声明/返回/实参类型不匹配"等级联诊断
    if (target->kind == TYPE_POISON || source->kind == TYPE_POISON) return 1;
    if (target->kind == TYPE_ANY) return 1;  // any 可以接受任何类型
    if (target->kind == TYPE_INFER) return 1;  // 推断类型接受任何值
    // 泛型类型参数：兼容任何类型（用于泛型函数体内部和类型推断）
    // ⚠ 这里的 `source == GENERIC_PARAM ⇒ 1` **故意保留**（2026-10-02 试过收紧，误伤 4 个合法用例）：
    //   本编译器**不做实例化后复查**，所以在定义处一刀切会拒掉大量合法泛型代码
    //   （用户泛型函数实参、struct 泛型字段初始化、`Array[int] x = stack.pop()` 等）。
    //   而用户层传错类型只是**动态行为**（Value 自带 tag，不会越界）⇒ 不需要在此处拦。
    //   真正会**访存越界**的只有 **native 边界**（C 侧 `val_as_obj/val_as_int` 是无校验盲转）
    //   ⇒ 严格判据加在 native 实参的检查点（见 visit_module.inc 的模块通道循环与
    //   visit_expr.inc 的实例通道分支）：泛型参数传给**具体类型**的 native 形参 ⇒ 报错 ✓
    if (target->kind == TYPE_GENERIC_PARAM) return 1;
    if (source->kind == TYPE_GENERIC_PARAM) return 1;

    // ★ 2026-11-27：**frozen ↔ 可变 双向不兼容**。
    //   为什么要拦：`Frozen[Array[int]] f = ...; Array[int] a = f;` 之后 a 就能写，
    //   而 f 的对象是堆外共享图 ⇒ 一条赋值就把"不可变"变成假的（还可能跨线程踩同一块内存）。
    //   正确写法：要可变就 `_thaw(f)`（深拷贝一份）。
    //   ⚠ 排除宽口径来源：null / any / var（infer）/ 泛型参数 —— 它们本来就不携带 frozen 信息，
    //     在它们身上拦会让 `Array[int]? a = null` 这类合法代码报错（口径与 TYPE_ATOMIC 那条一致）。
    if (target->frozen != source->frozen) {
        if (target->kind != TYPE_ANY && target->kind != TYPE_INFER &&
            target->kind != TYPE_GENERIC_PARAM && target->kind != TYPE_NULL &&
            source->kind != TYPE_ANY && source->kind != TYPE_INFER &&
            source->kind != TYPE_GENERIC_PARAM && source->kind != TYPE_NULL) {
            return 0;
        }
    }


    // ★ 2026-11-11（Ptr 设计复查）：**`Ptr[T]` 与 `Ptr[U]` 只有 T == U 才兼容**
    //   （任一侧元素未知/any 则放行；裸 `Ptr` 与本类型之间照旧双向兼容，走后面的原判据）。
    //   为什么必须拦：`element_type` 是 **ObjFFIPointer 上的就地位段**，而 `Ptr[i8] b = a`
    //   只复制引用 ⇒ 标注会把 a、b 共用的那个对象的读法一并改掉。实测：
    //     Ptr[u8] a = ffi.malloc(4); a[0] = 200
    //     Ptr[i8] b = a            // 此刻 a 的 element_type 被改成 i8
    //     a[0]                     // 200 → -56  ← **静默错值**
    //   这不是"类型放宽"，是别名污染；C 里 `unsigned char*` → `signed char*` 同样要警告。
    if (target->kind == TYPE_PTR_GENERIC && source->kind == TYPE_PTR_GENERIC) {
        // ★ 2026-12-02（压测发现）：此前只比**元素 kind** ⇒ `Ptr[A]` 与 `Ptr[B]`
        //   （不同 struct）被判兼容，运行期按错误布局读同序字段 —— 与上面"T == U"的
        //   设计意图自相矛盾。改为：kind 必须一致，且同 kind 时元素**严格判等**
        //   （名字 / 泛型实参 / 嵌套容器都算上；`type_equals` 不做数值提升，
        //    所以 `Ptr[int]` 与 `Ptr[float]` 仍被拒 ✓）。任一侧元素未知 / any ⇒ 放行。
        if (!target->element_type || !source->element_type) return 1;   // 元素未知 ⇒ 不判
        TypeKind te = target->element_type->kind;
        TypeKind se = source->element_type->kind;
        if (te == TYPE_ANY || se == TYPE_ANY) return 1;                  // any = 未知 ⇒ 放行
        if (te != se) return 0;
        return type_equals(target->element_type, source->element_type);
    }

    // ★ 2026-11-10（载荷 enum 跨模块）：**同名 STRUCT ↔ ENUM 视为兼容**。
    //   载荷 enum 在生产端降级成**同名 struct**，但导出的函数签名里那一位可能仍是
    //   TYPE_ENUM（`export func make(): Res[int]` 就是这样）⇒ 消费端写
    //     `Res[int] r = m.make(5)`
    //   会报「期望 Res[int]，实际 int」（TYPE_ENUM 的显示名就是 int，看不出真因）。
    //   两者运行期是**同一个对象**（enum 名 == 合成 struct 名），只是类型标签不同 ⇒ 放行。
    //   ⚠ 只在**同名**时放行：不同名的 struct/enum 仍然不兼容（不放大兼容面）。
    if ((target->kind == TYPE_STRUCT && source->kind == TYPE_ENUM) ||
        (target->kind == TYPE_ENUM && source->kind == TYPE_STRUCT)) {
        if (target->struct_name && source->struct_name &&
            strcmp(target->struct_name, source->struct_name) == 0) return 1;
    }

    // null 赋值规则：
    // - nullable 类型（如 int?, string?）可以接受 null
    // - 引用类型（struct, cstruct, face, string, array, dict, func, clib, ptr 等）可以为 null
    // - 值类型（int, float, bool, bigint）不接受 null 赋值（需使用 int? 等可空类型）
    if (source->kind == TYPE_NULL) {
        // ★ 2026-12-02（M15）：**两侧都是 TYPE_NULL ⇒ 相同类型，必须兼容**。
        //   此前直接掉进下面"null → 引用类型"的判据 ⇒ `kind_accepts_null_ref(NULL)` = 0
        //   ⇒ `type_is_compatible(TYPE_NULL, TYPE_NULL)` 返回 **0**（同一类型不兼容，自相矛盾）。
        //   实测后果：跨模块比较函数签名 `func():void` 与 `func():void` 时，
        //   返回类型那一层判不兼容 ⇒ 报「期望 func():void, 实际 func():void」（两端一模一样）。
        //   `func():void` 的返回类型就是 TYPE_NULL（见 type_equals 的 TYPE_FUNCTION 分支口径）✓
        if (target->kind == TYPE_NULL) return 1;
        // nullable 类型（如 int?, string?）可以接受 null
        if (target->nullable) return 1;
        // any/infer 类型可以接受 null（用于 var a = null 的类型推断）
        if (target->kind == TYPE_ANY || target->kind == TYPE_INFER) return 1;
        // 泛型类型参数可以接受 null
        if (target->kind == TYPE_GENERIC_PARAM) return 1;
        // 引用类型可以为 null（指针 / C 布局 / 句柄 / GC 托管对象 / 函数引用）
        //   值类型（int, float, bool, bigint）不接受 null 赋值 ⇒ 需要可空就写 `int?`
        return kind_accepts_null_ref(target->kind);
    }

    // ★ 2026-11-26：`Atomic` **只与 Atomic 兼容**（放行 null/any/泛型由上面的分支处理过）。
    //   为什么必须拦：`Atomic a = threads.atomic(0); a == 0` 此前编译通过、运行期恒 false
    //   （对象与数字比较）—— 典型**静默错值**；正确写法是 `a.load() == 0`。
    //   ⚠ 必须排在 **null / any / 泛型分支之后**，否则 `Atomic? a = null` 会被这条拦住（实测踩过）。
    if (target->kind == TYPE_ATOMIC || source->kind == TYPE_ATOMIC) {
        return target->kind == source->kind;
    }

    // ★ 2026-11-16：**两侧都是多返回值**时逐项（按位置）比较。
    //   ⚠ 这段**必须排在下面"退化成第一个值"之前** —— 否则 `return 另一个多返回函数()`
    //     （函数转发）会先把实际类型降成首元素（int），再拿 `[int,int]` 去比 int ⇒
    //     报「返回类型不匹配：期望 [int, int]，实际 [int, int]」：两端打印**一模一样**，
    //     谁也看不出真因（实测 2026-11-16，用户在 Aria 的 LenoSDL3 里踩到 ✗）
    //   语义：`[int, string]` 与 `[int, int]` 是不同类型（第 2 位不同）；个数也要相等。
    if (target->kind == TYPE_MULTI_RET && source->kind == TYPE_MULTI_RET) {
        if (target->param_count != source->param_count) return 0;
        if (!target->param_types || !source->param_types) return 1;   // 没带明细 ⇒ 只能放行
        for (int i = 0; i < target->param_count; i++) {
            if (!type_is_compatible(target->param_types[i], source->param_types[i])) return 0;
        }
        return 1;
    }

    // 多返回值类型在非解构上下文中自动退化为第一个返回值类型
    //   （只在 target **不是**多返回值时走到这里：`int a = two()` 取第一个 ✓；
    //     两侧都是多返回值的已在上面逐项比过 ✓）
    if (source->kind == TYPE_MULTI_RET && source->param_count > 0 && source->param_types) {
        return type_is_compatible(target, source->param_types[0]);
    }

    // nullable 类型兼容性：Type 可赋值给 Type?（非空→可空，安全）
    if (target->nullable && !source->nullable) {
        TypeInfo target_stripped = *target;
        target_stripped.nullable = 0;
        return type_is_compatible(&target_stripped, source);
    }
    // Type? 可隐式赋值给 Type（剥离 nullable 后检查基础类型兼容性）
    // 运行时若传 null 给非空参数，由 VM 自然报错（如空指针访问）
    // 这样避免了 `is` 窄化对 struct 字段不生效导致的样板代码爆炸
    if (!target->nullable && source->nullable) {
        TypeInfo source_stripped = *source;
        source_stripped.nullable = 0;
        return type_is_compatible(target, &source_stripped);
    }

    // 相同类型肯定兼容
    if (type_equals(target, source)) return 1;

    // int 可以隐式转换为 float（类型提升）
    if (target->kind == TYPE_FLOAT && source->kind == TYPE_INT) {
        return 1;
    }
    // 枚举 → float 的同一提升（2026-10-12 补）：口径「枚举 = int」⇒ 枚举变量必须与 int 同权。
    //   此前只有 int 那一半 ⇒ `float f = 枚举变量` / `takesFloat(枚举变量)` 报
    //   「期望 float, 实际 int」✗，而同义的 `float f = E.A`（字面成员，已折叠成 int）却能过
    //   —— 同一语义两副面孔。反向**不补**：float → 枚举（等价 float → int）本就不允许隐式转换 ✓
    if (target->kind == TYPE_FLOAT && source->kind == TYPE_ENUM) {
        return 1;
    }

    // ---- enum 与 int 互通（2026-10-02 补）----
    // 为什么必须互通：枚举成员的**编译期折叠**（visit_expr 的关联常量/enum 成员折叠）把
    //   `Color.green` 直接变成 int 字面量（cached_type = TYPE_INT）⇒ 形参那边无论记成
    //   TYPE_ENUM 还是（迁移期）TYPE_STRUCT + 名字，跟"实际类型 int"都必须能对上；
    //   反向（枚举值赋给 int）本来就是既有语义（examples/enum/test_enum.leno 的
    //   `int color = Color.green` ✓）。
    //   注意这里**不做同名检查**：折叠后根本没有枚举名可比（成员值就是 int），
    //   加名字比较只会造出"名字对不上就报错"的假报错。
    if (target->kind == TYPE_ENUM &&
        (source->kind == TYPE_INT || source->kind == TYPE_ENUM)) {
        return 1;
    }
    if (target->kind == TYPE_INT && source->kind == TYPE_ENUM) {
        return 1;
    }
    // ---- enum 与 **C 布局整型**互通（2026-10-12 补）----
    //   口径同上（枚举 = int，成员折叠成 int、`type(E.X)` == "int"）：上面两条只覆盖了
    //   TYPE_INT，漏了 i8/u8/…/i32/u32/…（TYPE_I8..TYPE_C_SSIZE）⇒ clib 形参写 `i32`
    //   （= TYPE_I32）时被判不兼容 ✗
    //   实测（sdl3 的 `SDL_SetTextureScaleMode(Ptr[u8], i32)`）：
    //     `ScaleMode m = ScaleMode.LINEAR;  _lib.SDL_SetTextureScaleMode(tex, m)` ✗ 报
    //         「clib 'sdl3' 函数 'SDL_SetTextureScaleMode' 参数 2 类型不匹配: 期望 'i32', 实际 'unknown'」
    //     `int m = ScaleMode.LINEAR;        _lib.SDL_SetTextureScaleMode(tex, m)` ✓
    //     `_lib.SDL_SetTextureScaleMode(tex, ScaleMode.NEAREST)` ✓（字面成员已折叠成 TYPE_INT）
    //   （报文后半截写 'unknown' 是 type_kind_to_string 缺 TYPE_ENUM 分支的老毛病，已一并补 ✓）
    if (target->kind == TYPE_ENUM &&
        source->kind >= TYPE_I8 && source->kind <= TYPE_C_SSIZE) return 1;
    if (source->kind == TYPE_ENUM &&
        target->kind >= TYPE_I8 && target->kind <= TYPE_C_SSIZE) return 1;

    // （2026-10-02 说明）`clib → Ptr` 的规则在下面"clib 类型与 Ptr 的兼容性"一段里**本来就有**
    //   （target == TYPE_PTR && source == TYPE_CLIB ⇒ 1 ✓）⇒ 无需在这里重复一遍；
    //   上一轮误以为缺这条、在此加过一次重复规则，已删 ✓。真正缺它的是 visit_module.inc 那条
    //   **独立判据链**（已合并到本函数，见那里的注释）。

    // bool 可以隐式转换为 int（true→1, false→0）
    // 这是 bool vs int 的核心修复：bool 是 int 的子集语义
    if (target->kind == TYPE_INT && source->kind == TYPE_BOOL) {
        return 1;
    }

    // bool 可以隐式转换为 float（true→1.0, false→0.0）
    if (target->kind == TYPE_FLOAT && source->kind == TYPE_BOOL) {
        return 1;
    }

    // bool 可以隐式转换为 bigint
    if (target->kind == TYPE_BIGINT && source->kind == TYPE_BOOL) {
        return 1;
    }

    // int 和 bigint 之间允许双向隐式转换
    // int48 与 Bint 互相兼容（int 内联值 → Bint 堆值）
    if ((target->kind == TYPE_BIGINT && source->kind == TYPE_INT) ||
        (target->kind == TYPE_INT && source->kind == TYPE_BIGINT)) {
        return 1;
    }

    // Bint 可以隐式转换为 float
    if (target->kind == TYPE_FLOAT && source->kind == TYPE_BIGINT) {
        return 1;
    }

    // clib 类型与 Ptr 的兼容性
    // ffi.load() 返回 Ptr，可以赋值给 clib 变量（Ptr → clib）
    // clib 变量也可以赋值给 Ptr（clib → Ptr，向下兼容）
    // 不同名的 clib 类型之间禁止互转，防止加载错误的库后调用不存在的函数
    if (target->kind == TYPE_CLIB && source->kind == TYPE_PTR) {
        return 1;
    }
    if (target->kind == TYPE_PTR && source->kind == TYPE_CLIB) {
        return 1;
    }
    if (target->kind == TYPE_CLIB && source->kind == TYPE_CLIB) {
        // 同名 clib 兼容，不同名不兼容
        if (target->struct_name && source->struct_name) {
            return strcmp(target->struct_name, source->struct_name) == 0;
        }
        return 1;
    }

    // 数组类型兼容性检查
    if (target->kind == TYPE_ARRAY && source->kind == TYPE_ARRAY) {
        // ★ 目标没写元素类型（裸 `Array` / `Array` 形参）⇒ **无约束**，接受任何源数组 ✓
        //   必须放在"源是 any[]"那条**之前**：否则 `Array[any]` 实参传裸 `Array` 形参会被拒
        //   （实测：跨模块 `struct H { func take(Array xs) }` 配 `take([1, "x"])` 报
        //     「take 第 1 个参数类型不匹配: 期望 Array, 实际 Array[any]」✗）；
        //   下面的 Dict 分支本来就是"裸目标先判"⇒ 这里对齐它，消除两处口径不一致 ✓
        if (!target->element_type) {
            return 1;
        }

        // 如果源是空数组（元素类型未指定），可以接受任何目标类型
        // 这允许 Array[int] arr = [] 这样的初始化
        if (!source->element_type) {
            return 1;
        }
        
        // 如果源是 any[]（元素类型为 any），只能赋值给 any[] 目标
        // 不能赋值给具体类型的数组如 int[]
        if (source->element_type->kind == TYPE_ANY) {
            // 源是 any[]，只有当目标也是 any[] 时才兼容
            return (target->element_type && target->element_type->kind == TYPE_ANY);
        }
        
        // 如果目标是 any[]，禁止接受具体元素类型的数组
        // 防止类型约束丢失（如 Array[int] 赋值给 Array[any] 后添加字符串）
        if (target->element_type && target->element_type->kind == TYPE_ANY) {
            return 0;
        }
        
        // 否则需要元素类型具体兼容
        return type_is_compatible(target->element_type, source->element_type);
    }
    
    // 字典类型兼容性检查
    if (target->kind == TYPE_DICT && source->kind == TYPE_DICT) {
        // 如果目标没有指定键/值类型（如 Dict），接受任何 Dict 赋值
        if (!target->key_type && !target->value_type) {
            return 1;
        }
        
        // 如果源是空字典（没有指定键/值类型），可以接受任何目标类型
        // 这允许 Dict[string, int] d = {} 这样的初始化
        if (!source->key_type && !source->value_type) {
            return 1;
        }
        
        // 如果源有部分类型信息，检查兼容性
        if (!source->key_type || !source->value_type) {
            return 0;
        }
        
        // 检查键类型兼容性
        if (target->key_type && !type_is_compatible(target->key_type, source->key_type)) {
            return 0;
        }
        
        // 检查值类型兼容性
        if (target->value_type && !type_is_compatible(target->value_type, source->value_type)) {
            return 0;
        }
        
        return 1;
    }

    // 函数类型兼容性检查
    // 函数类型只能赋值给函数类型，不能赋值给其他类型
    if (source->kind == TYPE_FUNCTION) {
        // 源是函数类型，目标必须是函数类型或 any
        if (target->kind == TYPE_FUNCTION) {
            // 允许"具体 → 通用"的单向赋值
            // 即 func(int):int 可以赋值给 func（无签名）
            // 但 func(int):int 不能赋值给 func(string):int
            
            // 如果目标是无签名的 func（无参数类型、无返回类型），接受任何函数
            if (!target->return_type && !target->param_types && target->param_count == 0) {
                return 1;  // 具体 → 通用，安全
            }
            
            // 如果目标有签名，要求完全匹配
            return type_equals(target, source);
        }
        // 函数类型不能赋值给非函数类型（如 int）
        return 0;
    }

    // struct 类型兼容性检查
    if (target->kind == TYPE_STRUCT && source->kind == TYPE_STRUCT) {
        if (target->struct_name && source->struct_name) {
            if (strcmp(target->struct_name, source->struct_name) != 0) return 0;
        } else if (target->struct_name != source->struct_name) {
            return 0;
        }
        // ★ 2026-12-02（压测发现）：**泛型实参也要比**。
        //   此前这里只按 `struct_name` 比 ⇒ 下面这种静默通过：
        //     struct Box[T] { ... }
        //     Box[Array[string]] b = ...;  Box[SongRow] c = b   // 不报
        //   而同一份类型的 `type_equals`（上面那条分支）**是**比 generic_args 的
        //   ⇒ 同一个问题"严格判等说不等、兼容判据说兼容"，自相矛盾。
        //   保守口径（宁漏不误报）：
        //     · **任一侧没带实参**（裸 `Box` = 类型未知）⇒ 放行；
        //     · 两侧都带 ⇒ 个数必须相同、逐位 `type_is_compatible` 递归
        //       （未约束的类型形参 `TYPE_GENERIC_PARAM` 在函数开头已双向放行 ✓）
        if (target->generic_count > 0 && source->generic_count > 0) {
            if (target->generic_count != source->generic_count) return 0;
            for (int gi = 0; gi < target->generic_count; gi++) {
                TypeInfo* tg = target->generic_args ? target->generic_args[gi] : NULL;
                TypeInfo* sg = source->generic_args ? source->generic_args[gi] : NULL;
                if (!tg || !sg) continue;
                if (!type_is_compatible(tg, sg)) return 0;
            }
        }
        return 1;
    }

    // cstruct 类型兼容性检查
    if (target->kind == TYPE_CSTRUCT && source->kind == TYPE_CSTRUCT) {
        if (target->struct_name && source->struct_name) {
            return strcmp(target->struct_name, source->struct_name) == 0;
        }
        return 0;
    }

    // struct 和 cstruct 之间的交叉兼容性检查
    // 当类型名称相同时，允许 TYPE_STRUCT 和 TYPE_CSTRUCT 互相兼容
    if ((target->kind == TYPE_STRUCT && source->kind == TYPE_CSTRUCT) ||
        (target->kind == TYPE_CSTRUCT && source->kind == TYPE_STRUCT)) {
        if (target->struct_name && source->struct_name) {
            return strcmp(target->struct_name, source->struct_name) == 0;
        }
        return 0;
    }

    // struct 目标 + face 源同名时兼容（用于泛型约束方法引用类型推断，如 func(Comparable):int 中的 Comparable 是 struct 类型）
    if (target->kind == TYPE_STRUCT && source->kind == TYPE_FACE) {
        if (target->struct_name && source->struct_name) {
            return strcmp(target->struct_name, source->struct_name) == 0;
        }
        return 0;
    }

    // face 类型兼容性检查
    if (target->kind == TYPE_FACE) {
        if (source->kind == TYPE_FACE) {
            if (target->struct_name && source->struct_name) {
                return strcmp(target->struct_name, source->struct_name) == 0;
            }
            return 0;
        }
        if (source->kind == TYPE_STRUCT && target->struct_name) {
            ObjFaceDef* fdef = face_def_find(target->struct_name);
            if (fdef) {
                ObjStructDef* sdef = struct_def_find(source->struct_name);
                if (sdef) {
                    if (!struct_implements_face(sdef, fdef)) return 0;
                    // ★ 2026-12-04（压测发现）：impl 声明的**泛型实参**也要对得上 ——
                    //   `Cmp[string] c = new IntCmp()`（`IntCmp impl Cmp[int]`）此前只比
                    //   face 名 ⇒ 静默通过，运行期 `c.cmp("x")` 才炸。数据来自语义层登记的
                    //   旁路表（只有**本模块** AST 有；跨模块查不到 ⇒ 返回 1 放行，宁漏不误报）
                    return face_impl_args_compatible(source->struct_name, target->struct_name, target);
                }
            }
            return 0;
        }
        return 0;
    }

    // Ptr 类型兼容性检查
    // FFI 指针和 FFI 库对象都可以赋值给 Ptr 类型
    if (target->kind == TYPE_PTR) {
        if (source->kind == TYPE_PTR) {
            return 1;
        }
        // Ptr[u8] 可以赋值给 Ptr（向上兼容）
        if (source->kind == TYPE_PTR_GENERIC) {
            return 1;
        }
        // cstruct 可以隐式转换为 Ptr（cstruct 实例可传给期望 Ptr 的 clib 参数）
        if (source->kind == TYPE_CSTRUCT) {
            return 1;
        }
        // null 可以赋值给 Ptr（指针可以为 NULL）
        if (source->kind == TYPE_NULL) {
            return 1;
        }
        // clib 可以赋值给 Ptr
        if (source->kind == TYPE_CLIB) {
            return 1;
        }
        return 0;
    }

    // Thread[T] 类型兼容性检查（2026-12-02 压测补）—— 与 Channel[T] / Future[T] **同口径**：
    //   **元素类型未知的一侧一律放行** ✓（运行期本来就不携带元素类型，写窄了只会误报 ✗）
    //   ① 目标裸 `Thread` ⇒ 任何 `Thread[…]` 都能赋给它
    //   ② 源裸 `Thread` ⇒ 能赋给 `Thread[T]`（`Thread[int] t = threads.start(...)` 靠这条 ✓；
    //      native 规格 `NATIVE_T_THREAD_CB_RET0` 给的是 `Thread[回调返回]`，回调无返回时接近裸 Thread）
    //   ③ 两侧都有元素 ⇒ 逐元素走 type_is_compatible
    //   ⚠ 缺这条时 `Thread[SongRow]` 与 `Thread[string]` 会被 `type_equals` 的短路放行
    //     （已同步修 type_equals 的 TYPE_THREAD 分支）；两条必须成对存在。
    if (target->kind == TYPE_THREAD) {
        if (source->kind != TYPE_THREAD) return 0;
        if (!target->element_type) return 1;   // ①
        if (!source->element_type) return 1;   // ②
        return type_is_compatible(target->element_type, source->element_type);   // ③
    }

    // Channel[T] 类型兼容性检查（TH4，2026-10-12）—— 口径照抄下面的 Ptr[T]：
    //   **元素类型未知的一侧一律放行** ✓（运行期本来就不携带元素类型，写窄了只会误报 ✗）
    //   ① 目标裸 `Channel` ⇒ 任何 `Channel[…]` 都能赋给它（当成"不关心的通道"看 ✓）
    //   ② 源裸 `Channel` ⇒ 能赋给 `Channel[T]`（`Channel[int] ch = threads.channel(1)` 靠这条 ✓）
    //   ③ 两侧都有元素 ⇒ 逐元素走 type_is_compatible
    if (target->kind == TYPE_CHANNEL) {
        if (source->kind != TYPE_CHANNEL) return 0;
        if (!target->element_type) return 1;   // ①
        if (!source->element_type) return 1;   // ②
        return type_is_compatible(target->element_type, source->element_type);   // ③
    }

    // Future[T] 的兼容性（T3，2026-10-12）—— 与上面的 Channel[T] **同口径** ✓
    //   为什么必须有一条：`asyncs.is_done(f)` 这类 native 形参的规格是**裸 `Future`**，
    //   而我们传进去的是 `w?.go()` 的 `Future[int]` ⇒ 没有这条规则就会被判"类型不匹配" ✗
    //   （T3 的 C3 想修的就是它；判据是 `is_done(...)` 能编译 ✓）
    if (target->kind == TYPE_FUTURE) {
        if (source->kind != TYPE_FUTURE) return 0;
        if (!target->element_type) return 1;   // ① 目标裸 Future ⇒ 任何 Future[…] 都收 ✓
        if (!source->element_type) return 1;   // ② 源裸 Future ⇒ 放行（元素未知不猜 ✓）
        return type_is_compatible(target->element_type, source->element_type);   // ③
    }

    // Ptr[T] 类型兼容性检查
    if (target->kind == TYPE_PTR_GENERIC) {
        if (source->kind == TYPE_PTR) {
            // Ptr 可以赋值给 Ptr[T]（向下兼容，运行时不检查元素类型）
            return 1;
        }
        if (source->kind == TYPE_PTR_GENERIC) {
            // Ptr[T] 之间：如果目标元素类型未指定，接受任何源
            if (!target->element_type) return 1;
            // 如果源元素类型未指定，只能赋值给未指定的目标
            if (!source->element_type) return 0;
            // 两个都有元素类型，检查兼容性
            return type_is_compatible(target->element_type, source->element_type);
        }
        // cstruct 可以隐式转换为 Ptr[T]
        if (source->kind == TYPE_CSTRUCT) {
            return 1;
        }
        return 0;
    }

    // float 不能直接赋值给 int（需要显式转换）
    // if (target->kind == TYPE_INT && source->kind == TYPE_FLOAT) {
    //     return 0;  // 不允许隐式转换
    // }

    // Leno 基本类型与 C 布局类型的兼容性
    // int 与 C 整数类型互通
    if (target->kind == TYPE_INT && source->kind >= TYPE_I8 && source->kind <= TYPE_C_SSIZE) return 1;
    if (source->kind == TYPE_INT && target->kind >= TYPE_I8 && target->kind <= TYPE_C_SSIZE) return 1;
    // float 与 C 浮点类型互通
    if (target->kind == TYPE_FLOAT && (source->kind == TYPE_F32 || source->kind == TYPE_F64)) return 1;
    if (source->kind == TYPE_FLOAT && (target->kind == TYPE_F32 || target->kind == TYPE_F64)) return 1;
    // string 与 C 字符串类型互通
    if (target->kind == TYPE_STRING && (source->kind == TYPE_STR8 || source->kind == TYPE_STR16)) return 1;
    if (source->kind == TYPE_STRING && (target->kind == TYPE_STR8 || target->kind == TYPE_STR16)) return 1;
    // C 整数类型之间互通（i32 ↔ u32, i64 ↔ u64 等）
    if (target->kind >= TYPE_I8 && target->kind <= TYPE_C_SSIZE &&
        source->kind >= TYPE_I8 && source->kind <= TYPE_C_SSIZE) return 1;
    // C 浮点类型之间互通（f32 ↔ f64）
    if ((target->kind == TYPE_F32 || target->kind == TYPE_F64) &&
        (source->kind == TYPE_F32 || source->kind == TYPE_F64)) return 1;
    // C 字符串类型之间互通（str8 ↔ str16）
    if ((target->kind == TYPE_STR8 || target->kind == TYPE_STR16) &&
        (source->kind == TYPE_STR8 || source->kind == TYPE_STR16)) return 1;

    // cstruct ← Ptr 交叉兼容（Ptr 可以赋值给 cstruct 变量）
    if (target->kind == TYPE_CSTRUCT && source->kind == TYPE_PTR) return 1;
    // null 可赋值给 str8/str16/cstruct（指针可以为 NULL）
    if ((target->kind == TYPE_STR8 || target->kind == TYPE_STR16) && source->kind == TYPE_NULL) return 1;
    if (target->kind == TYPE_CSTRUCT && source->kind == TYPE_NULL) return 1;

    return 0;  // 默认不兼容
}

#ifndef LENO_VM_ONLY
// 从token类型获取TypeKind
TypeKind token_to_type_kind(LenoTokenType token) {
    switch (token) {
        case TOK_INT_TYPE:      return TYPE_INT;
        case TOK_FLOAT_TYPE:    return TYPE_FLOAT;
        case TOK_STRING_TYPE:   return TYPE_STRING;
        case TOK_BOOL_TYPE:     return TYPE_BOOL;
        case TOK_ARRAY_TYPE:    return TYPE_ARRAY;
        case TOK_DICT_TYPE:     return TYPE_DICT;
        // case TOK_BINT:          return TYPE_BIGINT;  // 已移除：对外统一用 int
        case TOK_ANY_TYPE:      return TYPE_ANY;
        case TOK_FILE_TYPE:     return TYPE_FILE;
        case TOK_SOCKET_TYPE:   return TYPE_SOCKET;
        case TOK_CHANNEL_TYPE:  return TYPE_CHANNEL;
        case TOK_THREAD_TYPE:   return TYPE_THREAD;
        case TOK_FUTURE_TYPE:   return TYPE_FUTURE;
        case TOK_PTR_TYPE:      return TYPE_PTR;
        case TOK_VAR:           return TYPE_INFER;
        // C 布局类型
        case TOK_I8:            return TYPE_I8;
        case TOK_U8:            return TYPE_U8;
        case TOK_I16:           return TYPE_I16;
        case TOK_U16:           return TYPE_U16;
        case TOK_I32:           return TYPE_I32;
        case TOK_U32:           return TYPE_U32;
        case TOK_I64:           return TYPE_I64;
        case TOK_U64:           return TYPE_U64;
        case TOK_F32:           return TYPE_F32;
        case TOK_F64:           return TYPE_F64;
        case TOK_C_INT:         return TYPE_C_INT;
        case TOK_C_UINT:        return TYPE_C_UINT;
        case TOK_C_LONG:        return TYPE_C_LONG;
        case TOK_C_ULONG:       return TYPE_C_ULONG;
        case TOK_C_LONGLONG:    return TYPE_C_LONGLONG;
        case TOK_C_ULONGLONG:   return TYPE_C_ULONGLONG;
        case TOK_C_SIZE:        return TYPE_C_SIZE;
        case TOK_C_SSIZE:       return TYPE_C_SSIZE;
        case TOK_STR8:          return TYPE_STR8;
        case TOK_STR16:         return TYPE_STR16;
        default:                return TYPE_INFER;
    }
}

// 检查类型中是否存在 TYPE_INFER 被用作类型参数的情况（如 Array[var]、Dict[string, var]）
// TYPE_INFER 只允许出现在变量声明的顶层（var x = ...），不允许作为复合类型的类型参数
// 返回：1 表示存在非法的 TYPE_INFER 用法，0 表示合法
// out_parent_kind：如果发现非法用法，输出父类型的 kind（用于构造报错信息）
int type_has_infer_as_param(TypeInfo* type, TypeKind* out_parent_kind) {
    if (!type) return 0;

    // 检查 Array 的元素类型
    if (type->kind == TYPE_ARRAY && type->element_type) {
        if (type->element_type->kind == TYPE_INFER) {
            if (out_parent_kind) *out_parent_kind = TYPE_ARRAY;
            return 1;
        }
        // 递归检查元素类型内部的嵌套
        if (type_has_infer_as_param(type->element_type, out_parent_kind)) return 1;
    }

    // 检查 Dict 的键类型和值类型
    if (type->kind == TYPE_DICT) {
        if (type->key_type && type->key_type->kind == TYPE_INFER) {
            if (out_parent_kind) *out_parent_kind = TYPE_DICT;
            return 1;
        }
        if (type->value_type && type->value_type->kind == TYPE_INFER) {
            if (out_parent_kind) *out_parent_kind = TYPE_DICT;
            return 1;
        }
        if (type->key_type && type_has_infer_as_param(type->key_type, out_parent_kind)) return 1;
        if (type->value_type && type_has_infer_as_param(type->value_type, out_parent_kind)) return 1;
    }

    // 检查 Ptr[T] 的元素类型
    if (type->kind == TYPE_PTR_GENERIC && type->element_type) {
        if (type->element_type->kind == TYPE_INFER) {
            if (out_parent_kind) *out_parent_kind = TYPE_PTR_GENERIC;
            return 1;
        }
        if (type_has_infer_as_param(type->element_type, out_parent_kind)) return 1;
    }

    // 检查函数类型的参数类型和返回类型
    if (type->kind == TYPE_FUNCTION) {
        if (type->return_type && type->return_type->kind == TYPE_INFER) {
            if (out_parent_kind) *out_parent_kind = TYPE_FUNCTION;
            return 1;
        }
        if (type->param_types) {
            for (int i = 0; i < type->param_count; i++) {
                if (type->param_types[i] && type->param_types[i]->kind == TYPE_INFER) {
                    if (out_parent_kind) *out_parent_kind = TYPE_FUNCTION;
                    return 1;
                }
                if (type_has_infer_as_param(type->param_types[i], out_parent_kind)) return 1;
            }
        }
        if (type->return_type && type_has_infer_as_param(type->return_type, out_parent_kind)) return 1;
    }

    // 检查带泛型参数的 struct 类型（如 MyStruct[var]）
    if (type->kind == TYPE_STRUCT && type->generic_count > 0 && type->generic_args) {
        for (int i = 0; i < type->generic_count; i++) {
            if (type->generic_args[i] && type->generic_args[i]->kind == TYPE_INFER) {
                if (out_parent_kind) *out_parent_kind = TYPE_STRUCT;
                return 1;
            }
            if (type_has_infer_as_param(type->generic_args[i], out_parent_kind)) return 1;
        }
    }

    return 0;
}

// 检查类型是否包含泛型参数（递归）
int type_has_generic(TypeInfo* type) {
    if (!type) return 0;
    if (type->kind == TYPE_GENERIC_PARAM) return 1;
    if (type_has_generic(type->element_type)) return 1;
    if (type_has_generic(type->key_type)) return 1;
    if (type_has_generic(type->value_type)) return 1;
    if (type_has_generic(type->return_type)) return 1;
    if (type->param_types) {
        for (int i = 0; i < type->param_count; i++) {
            if (type_has_generic(type->param_types[i])) return 1;
        }
    }
    return 0;
}

// 类型替换：将泛型参数替换为具体类型（深拷贝后替换，不修改原类型）
TypeInfo* type_substitute(TypeInfo* type, const char* param_name, TypeInfo* concrete) {
    if (!type) return NULL;
    
    // 如果是泛型参数且名字匹配，返回具体类型的拷贝
    if (type->kind == TYPE_GENERIC_PARAM && type->type_param_name &&
        strcmp(type->type_param_name, param_name) == 0) {
        TypeInfo* replaced = type_copy(concrete);
        // ★ 别丢**占位符自身**的可空标记：`T?` 代入 `int` 之后必须仍是"可空 int"，
        //   否则 `func f[T](T? a)` 调 `f[int](null)` 会被判"期望 int，实际 null" ✗
        //   （实测：非泛型的 `int? a` 收 null 是好的 ⇒ 差别只在这条代入路径）。
        if (replaced && type->nullable) replaced->nullable = 1;
        // ★ 2026-11-11：**约束也不能丢**。典型路径：泛型 struct 的方法体里
        //   `infer_field_type` 拿字段 `Array[T]`（T 带 `T: Comparable`），再用**接收者**
        //   的泛型实参（`Box[T]` 里的那个裸 `T`，不带约束）做代入 ⇒ 元素的
        //   constraint_name 被换成 NULL ⇒ `items[0].compare(...)` 误报"any 不能调方法"/"T 没有方法"。
        //   口径：占位符**自己带约束**、代入值却没有（且还是泛型参数）⇒ 保留占位符的约束 ✓
        if (replaced && type->constraint_name &&
            replaced->kind == TYPE_GENERIC_PARAM && !replaced->constraint_name) {
            replaced->constraint_name = strdup(type->constraint_name);
        }
        return replaced;
    }
    
    // ★ 第二种表示：把注解 `T` 建成 TYPE_STRUCT + struct_name="T" 的**占位形式**。
    //   ⚠ 2026-10-03 **产生端根治**后，AST 路径不再产生它 —— parser 的 func / struct / face
    //     三处声明会统一把类型参数转成 TYPE_GENERIC_PARAM（连带约束 ✓，见 parser_func.c 的
    //     convert_to_generic_params 说明）；这里保留只为兜住**跨模块缓存 / 外部符号表**里的旧内容 ✓
    //   历史（为什么必须有这条）：本编译器曾有多条构造路径产生占位，而语义侧同一件事早有一份
    //   "两种都认"的副本 semantic_substitute_generic_param ⇒ 同一规则两处写 ⇒ 已踩两次坑：
    //     ① visit_struct_init 的字段检查 ⇒ 合法代码被拒：
    //        `new Cell[int](value=1)` 报「字段 value 类型不匹配: 期望 struct T，实际 int」✗
    //     ② B 方案里判断"实参是否已由需求机制接管"
    //   （那份副本已收编为本函数的转发 ✓，见 semantic_substitute_generic_param）
    if (type->kind == TYPE_STRUCT && type->struct_name &&
        strcmp(type->struct_name, param_name) == 0) {
        TypeInfo* replaced = type_copy(concrete);
        if (replaced && type->nullable) replaced->nullable = 1;   // 同上面那条：别丢占位符的可空标记 ✓
        return replaced;
    }

    // 递归替换子类型
    TypeInfo* result = type_copy(type);
    if (result->element_type) {
        TypeInfo* substituted = type_substitute(result->element_type, param_name, concrete);
        type_free(result->element_type);
        result->element_type = substituted;
    }
    if (result->key_type) {
        TypeInfo* substituted = type_substitute(result->key_type, param_name, concrete);
        type_free(result->key_type);
        result->key_type = substituted;
    }
    if (result->value_type) {
        TypeInfo* substituted = type_substitute(result->value_type, param_name, concrete);
        type_free(result->value_type);
        result->value_type = substituted;
    }
    if (result->return_type) {
        TypeInfo* substituted = type_substitute(result->return_type, param_name, concrete);
        type_free(result->return_type);
        result->return_type = substituted;
    }
    if (result->param_types) {
        for (int i = 0; i < result->param_count; i++) {
            TypeInfo* substituted = type_substitute(result->param_types[i], param_name, concrete);
            type_free(result->param_types[i]);
            result->param_types[i] = substituted;
        }
    }
    // 替换泛型参数中的类型（如 Box[T] 的 T 被替换后，generic_args 中的 T 也需要替换）
    if (result->generic_args) {
        for (int i = 0; i < result->generic_count; i++) {
            TypeInfo* substituted = type_substitute(result->generic_args[i], param_name, concrete);
            type_free(result->generic_args[i]);
            result->generic_args[i] = substituted;
        }
    }
    return result;
}

#endif // LENO_VM_ONLY

// ============================================================================
// C 布局类型大小和对齐查询
// ============================================================================

// 获取 C 布局类型的大小（字节）
int c_layout_type_size(TypeKind kind) {
    switch (kind) {
        // 固定大小类型
        case TYPE_I8:       return 1;
        case TYPE_U8:       return 1;
        case TYPE_I16:      return 2;
        case TYPE_U16:      return 2;
        case TYPE_I32:      return 4;
        case TYPE_U32:      return 4;
        case TYPE_I64:      return 8;
        case TYPE_U64:      return 8;
        case TYPE_F32:      return 4;
        case TYPE_F64:      return 8;
        case TYPE_BOOL:     return 1;
        // C 平台相关类型
        case TYPE_C_INT:    return 4;
        case TYPE_C_UINT:   return 4;
        case TYPE_C_LONG:   return sizeof(long);        // Windows: 4, Linux/macOS: 8
        case TYPE_C_ULONG:  return sizeof(unsigned long);
        case TYPE_C_LONGLONG:   return 8;
        case TYPE_C_ULONGLONG:  return 8;
        case TYPE_C_SIZE:   return sizeof(size_t);      // 32位: 4, 64位: 8
        case TYPE_C_SSIZE:  return sizeof(ssize_t);
        case TYPE_PTR:      return sizeof(void*);       // 32位: 4, 64位: 8
        case TYPE_PTR_GENERIC: return sizeof(void*);    // 与 TYPE_PTR 相同
        case TYPE_STR8:     return sizeof(void*);       // str8 是 char* 指针
        case TYPE_STR16:    return 2;                   // str16 是 u16 数组，基本元素大小为 2
        default:            return 0;  // 未知类型
    }
}

// 获取 C 布局类型的对齐要求（字节）
int c_layout_type_align(TypeKind kind) {
    // 对齐要求通常等于类型大小（对于基本类型）
    return c_layout_type_size(kind);
}

// 向上对齐到指定边界
int c_layout_align_up(int offset, int alignment) {
    if (alignment <= 0) return offset;
    return (offset + alignment - 1) & ~(alignment - 1);
}

// 检查类型是否是有效的 C 布局字段类型
int c_layout_is_valid_field_type(TypeKind kind) {
    switch (kind) {
        case TYPE_I8: case TYPE_U8:
        case TYPE_I16: case TYPE_U16:
        case TYPE_I32: case TYPE_U32:
        case TYPE_I64: case TYPE_U64:
        case TYPE_F32: case TYPE_F64:
        case TYPE_BOOL:
        case TYPE_C_INT: case TYPE_C_UINT:
        case TYPE_C_LONG: case TYPE_C_ULONG:
        case TYPE_C_LONGLONG: case TYPE_C_ULONGLONG:
        case TYPE_C_SIZE: case TYPE_C_SSIZE:
        case TYPE_PTR:
        case TYPE_PTR_GENERIC:
        case TYPE_CSTRUCT:
        case TYPE_STR8:            // str8 - C char* 字符串指针
        case TYPE_STR16:           // str16 - UTF-16 字符串数组
            return 1;
        default:
            return 0;
    }
}

// 判断 TypeKind 是否为 C 布局类型（i32/u8/f32 等）
// 这些类型只能在 clib 声明、cstruct 字段、Ptr[T] 中使用
// 在普通变量声明和函数参数/返回值中使用应报错
int is_c_layout_type(TypeKind kind) {
    switch (kind) {
        case TYPE_I8: case TYPE_U8:
        case TYPE_I16: case TYPE_U16:
        case TYPE_I32: case TYPE_U32:
        case TYPE_I64: case TYPE_U64:
        case TYPE_F32: case TYPE_F64:
        case TYPE_C_INT: case TYPE_C_UINT:
        case TYPE_C_LONG: case TYPE_C_ULONG:
        case TYPE_C_LONGLONG: case TYPE_C_ULONGLONG:
        case TYPE_C_SIZE: case TYPE_C_SSIZE:
        case TYPE_STR8: case TYPE_STR16:
            return 1;
        default:
            return 0;
    }
}

// 将 C 布局 TypeKind 映射为 Leno 等价 TypeKind
// cstruct 字段类型推断使用此函数，使 i32/u8 等自动映射为 int，无需 as int
TypeKind c_layout_type_to_leno(TypeKind kind) {
    switch (kind) {
        // C 整数类型 → int
        case TYPE_I8: case TYPE_U8:
        case TYPE_I16: case TYPE_U16:
        case TYPE_I32: case TYPE_U32:
        case TYPE_I64: case TYPE_U64:
        case TYPE_C_INT: case TYPE_C_UINT:
        case TYPE_C_LONG: case TYPE_C_ULONG:
        case TYPE_C_LONGLONG: case TYPE_C_ULONGLONG:
        case TYPE_C_SIZE: case TYPE_C_SSIZE:
            return TYPE_INT;
        // C 浮点类型 → float
        case TYPE_F32: case TYPE_F64:
            return TYPE_FLOAT;
        // C 字符串类型 → string
        case TYPE_STR8: case TYPE_STR16:
            return TYPE_STRING;
        // 其他类型保持不变
        default:
            return kind;
    }
}
