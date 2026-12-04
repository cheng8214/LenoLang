#include "include/native.h"
#include "include/leno_value.h"
#include <string.h>

// 前向声明：结构体实例方法支持函数（定义在 object_struct.c）
extern void struct_init_methods(void);
extern void struct_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);

// ==================== 深拷贝实现 ====================

// 递归深拷贝结构体实例
Value struct_copy_recursive(ObjStruct* source) {
    if (!source) return val_null();

    ObjStructDef* def = source->def;

    // 创建新的结构体实例
    ObjStruct* copy = struct_instance_new(def);
    if (!copy) return val_null();

    // 深拷贝每个字段值
    for (int i = 0; i < def->field_count; i++) {
        copy->field_values[i] = value_copy(source->field_values[i]);
    }

    // ★ 2026-12-04（压测）：**元数据也要带上** —— 此前只拷字段值，`Box[int].copy()`
    //   拷出来丢了 `generic_type_args` ⇒ 之后 `jsons.fill` 把字段 `T` 当"未知"、
    //   原样塞入（静态类型说 int，实际装着 string）；`reflect.field_type` 也退化。
    //   跨线程克隆（object_thread.c）一直都拷这两项，这里补成同一口径。
    if (source->generic_type_args && source->generic_type_arg_count > 0) {
        int n = source->generic_type_arg_count;
        char** args = (char**)malloc(sizeof(char*) * (size_t)n);
        if (args) {
            for (int i = 0; i < n; i++) {
                args[i] = source->generic_type_args[i] ? strdup(source->generic_type_args[i]) : NULL;
            }
            copy->generic_type_args = args;
            copy->generic_type_arg_count = n;
        }
    }
    if (source->declared_face) {
        copy->declared_face = str_copy(source->declared_face->chars, source->declared_face->len);
    }

    return val_obj((Object*)copy);
}

// ==================== 核心方法实现 ====================

static Value struct_method_copy(int argc, Value* args) {
    (void)argc;
    ObjStruct* source = (ObjStruct*)val_as_obj(args[0]);

    // 使用深拷贝
    return struct_copy_recursive(source);
}

static Value struct_method_len(int argc, Value* args) {
    (void)argc;
    ObjStruct* source = (ObjStruct*)val_as_obj(args[0]);
    return val_int(source->def->field_count);
}

// ==================== 初始化 ====================

void structs_init_instance_methods(void) {
    struct_init_methods();

    // 注册 copy 方法
    struct_register_method("copy", make_native(struct_method_copy, 1, "copy"), TYPE_STRUCT, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));

    // 注册 len 方法（迭代器协议：返回字段数量）
    struct_register_method("len", make_native(struct_method_len, 1, "len"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
}
