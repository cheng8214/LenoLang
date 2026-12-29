#include "../include/lenolang.h"
#include "../include/native.h"
#include "../include/leno_hash.h"
#include "../include/platform.h"
#include "../include/platform_thread.h"
#include "../include/method_table.h"
#include <string.h>

// ============================================================================
// C 布局结构体定义表（全局共享）- 动态数组实现
// 注意：cstruct 定义是编译期只读的类型元数据，所有线程共享
// ============================================================================

#define CSTRUCT_DEF_INITIAL_CAPACITY 256
#define CSTRUCT_DEF_GROW_FACTOR 2

// 全局共享的 cstruct 定义表 - 只读访问，无需锁保护
static ObjCStructDef** cstruct_def_table = NULL;
static int cstruct_def_count = 0;
static int cstruct_def_capacity = 0;

// 确保表容量足够
static int cstruct_def_ensure_capacity(int needed) {
    if (needed <= cstruct_def_capacity) {
        return 1;  // 容量足够
    }
    
    // 计算新容量
    int new_capacity = cstruct_def_capacity == 0 ? 
        CSTRUCT_DEF_INITIAL_CAPACITY : cstruct_def_capacity;
    while (new_capacity < needed) {
        new_capacity *= CSTRUCT_DEF_GROW_FACTOR;
    }
    
    // 重新分配内存
    ObjCStructDef** new_table = (ObjCStructDef**)realloc(
        cstruct_def_table, new_capacity * sizeof(ObjCStructDef*));
    
    if (!new_capacity) {
        return 0;  // 内存分配失败
    }
    
    cstruct_def_table = new_table;
    cstruct_def_capacity = new_capacity;
    return 1;
}

// ============================================================================
// 字段名哈希表实现（O(1) 查找）
// ============================================================================

#define FIELD_HASH_INITIAL_CAPACITY 16
#define FIELD_HASH_LOAD_FACTOR 0.75

// 初始化字段哈希表
static void cstruct_def_init_hash_table(ObjCStructDef* def) {
    def->field_hash_capacity = FIELD_HASH_INITIAL_CAPACITY;
    def->field_hash_table = (CStructFieldHashEntry**)calloc(
        def->field_hash_capacity, sizeof(CStructFieldHashEntry*));
}

// 扩容哈希表
static void cstruct_def_resize_hash_table(ObjCStructDef* def) {
    int old_capacity = def->field_hash_capacity;
    CStructFieldHashEntry** old_table = def->field_hash_table;
    
    // 计算新容量
    int new_capacity = old_capacity * 2;
    if (new_capacity <= 0) new_capacity = FIELD_HASH_INITIAL_CAPACITY;
    
    // 创建新表
    CStructFieldHashEntry** new_table = (CStructFieldHashEntry**)calloc(
        new_capacity, sizeof(CStructFieldHashEntry*));
    
    // 重新哈希所有条目
    for (int i = 0; i < old_capacity; i++) {
        CStructFieldHashEntry* entry = old_table[i];
        while (entry) {
            CStructFieldHashEntry* next = entry->next;
            
            // 计算新位置
            uint32_t hash = leno_fnv1a(entry->name);
            int index = hash & (new_capacity - 1);
            
            // 插入新表
            entry->next = new_table[index];
            new_table[index] = entry;
            
            entry = next;
        }
    }
    
    // 释放旧表
    free(old_table);
    
    def->field_hash_capacity = new_capacity;
    def->field_hash_table = new_table;
}

// 向哈希表添加字段
static void cstruct_def_hash_add_field(ObjCStructDef* def, const char* name, int field_index) {
    // 检查是否需要扩容
    int entry_count = 0;
    for (int i = 0; i < def->field_hash_capacity; i++) {
        CStructFieldHashEntry* entry = def->field_hash_table[i];
        while (entry) {
            entry_count++;
            entry = entry->next;
        }
    }
    
    if ((double)entry_count / def->field_hash_capacity > FIELD_HASH_LOAD_FACTOR) {
        cstruct_def_resize_hash_table(def);
    }
    
    // 创建新条目
    CStructFieldHashEntry* entry = (CStructFieldHashEntry*)malloc(sizeof(CStructFieldHashEntry));
    entry->name = strdup(name);
    entry->field_index = field_index;
    
    // 计算哈希位置
    uint32_t hash = leno_fnv1a(name);
    int index = hash & (def->field_hash_capacity - 1);
    
    // 插入链表头部
    entry->next = def->field_hash_table[index];
    def->field_hash_table[index] = entry;
}

// 从哈希表查找字段
static int cstruct_def_hash_find_field(ObjCStructDef* def, const char* name) {
    if (!def->field_hash_table || def->field_hash_capacity == 0) {
        return -1;
    }
    
    uint32_t hash = leno_fnv1a(name);
    int index = hash & (def->field_hash_capacity - 1);
    
    CStructFieldHashEntry* entry = def->field_hash_table[index];
    while (entry) {
        if (strcmp(entry->name, name) == 0) {
            return entry->field_index;
        }
        entry = entry->next;
    }
    
    return -1;
}

// ============================================================================
// C 布局结构体定义操作
// ============================================================================

ObjCStructDef* cstruct_def_new(const char* name, int field_count, int total_size, int alignment) {
    ObjCStructDef* def = (ObjCStructDef*)gc_alloc(sizeof(ObjCStructDef), OBJ_CSTRUCT_DEF);
    def->name = strdup(name);
    def->owner = NULL;   // 声明来源：由 OP_DEFINE_CSTRUCT 从 module frame 补上（见 S2）
    def->field_count = field_count;
    def->fields = (CStructFieldInfo*)calloc(field_count, sizeof(CStructFieldInfo));
    def->total_size = total_size;
    def->alignment = alignment;
    // 初始化字段哈希表（O(1) 查找）
    def->field_hash_table = NULL;
    def->field_hash_capacity = 0;
    cstruct_def_init_hash_table(def);

    // 追踪 fields 数组和哈希表的内存
    gc_track_memory((Object*)def, 0,
        (size_t)field_count * sizeof(CStructFieldInfo) +
        (size_t)def->field_hash_capacity * sizeof(CStructFieldHashEntry*));

    return def;
}

void cstruct_def_set_field(ObjCStructDef* def, int index, const char* name, TypeKind type, int offset, int size, int array_dim, const char* struct_name, TypeKind element_type) {
    if (index < 0 || index >= def->field_count) return;

    def->fields[index].name = strdup(name);
    def->fields[index].type = type;
    def->fields[index].offset = offset;
    def->fields[index].size = size;
    def->fields[index].array_dim = array_dim;
    def->fields[index].struct_name = struct_name ? strdup(struct_name) : NULL;
    def->fields[index].element_type = element_type;
    
    // 添加到哈希表（O(1) 查找）
    cstruct_def_hash_add_field(def, name, index);
}

CStructFieldInfo* cstruct_def_find_field(ObjCStructDef* def, const char* name) {
    // 先尝试哈希表查找（O(1)）
    int index = cstruct_def_hash_find_field(def, name);
    if (index >= 0 && index < def->field_count) {
        return &def->fields[index];
    }
    // 哈希表未找到，回退到线性扫描（保险）
    for (int i = 0; i < def->field_count; i++) {
        if (strcmp(def->fields[i].name, name) == 0) {
            return &def->fields[i];
        }
    }
    return NULL;
}

// 获取字段索引
int cstruct_get_field_index(ObjCStructDef* def, const char* name) {
    // 先尝试哈希表查找（O(1)）
    int index = cstruct_def_hash_find_field(def, name);
    if (index >= 0) {
        return index;
    }
    // 哈希表未找到，回退到线性扫描（保险）
    for (int i = 0; i < def->field_count; i++) {
        if (strcmp(def->fields[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

// OP_GET_FIELD_ADDR 的"字段地址指针"构造 —— **语义唯一来源**（§8.84）
// 从 vm/vminc/op_struct.inc 的 OP_GET_FIELD_ADDR 主体抽出（那里只留校验 + 报错）。
// 前置条件（调用方负责校验，两处都做同一套检查）：
//   obj 必须是 ObjCStruct；0 <= field_idx < obj->def->field_count。
// 返回指向 obj->data + fields[field_idx].offset 的 **非拥有** ObjFFIPointer
//   （owned = 0：内存归 cstruct 所有，指针只是视图）；
// 分配失败返回 NULL —— 调用方各自报"内存不足"（解释器 runtime_error）。
ObjFFIPointer* cstruct_field_addr_new(ObjCStruct* obj, int field_idx) {
    CStructFieldInfo* field = &obj->def->fields[field_idx];
    void* addr = obj->data + field->offset;

    ObjFFIPointer* ffi_ptr = (ObjFFIPointer*)gc_alloc(sizeof(ObjFFIPointer), OBJ_FFI_POINTER);
    if (!ffi_ptr) return NULL;
    ffi_ptr->ptr = addr;
    ffi_ptr->size = (size_t)field->size;
    ffi_ptr->owned = 0;   // 不拥有内存（cstruct 拥有）
    ffi_ptr->freed = 0;
    ffi_ptr->element_type = field->type;
    // ★ 2026-12-04（压测）：字段地址指针同样回指宿主 —— cstruct free() 后 `&f` 必须失效，
    //   否则又是"指针在 free 之后继续用"的静默 UAF。
    ffi_ptr->owner_obj = (Object*)obj;
    ffi_ptr->owner_kind = 1;
    return ffi_ptr;
}

// 注册 C 布局结构体定义
// 两个 cstruct 定义的形状是否一致（字段名/类型/偏移 + 布局参数）
static int cstruct_def_same_shape(ObjCStructDef* a, ObjCStructDef* b) {
    if (a->field_count != b->field_count) return 0;
    if (a->total_size != b->total_size) return 0;
    if (a->alignment != b->alignment) return 0;
    if (a->is_packed != b->is_packed) return 0;
    if (a->explicit_align != b->explicit_align) return 0;
    for (int i = 0; i < a->field_count; i++) {
        if (!def_str_eq(a->fields[i].name, b->fields[i].name)) return 0;
        if (a->fields[i].type != b->fields[i].type) return 0;
        if (a->fields[i].offset != b->fields[i].offset) return 0;
    }
    return 1;
}

void cstruct_def_register(ObjCStructDef* def) {
    // 确保容量足够（需要 count + 1 个位置）
    if (!cstruct_def_ensure_capacity(cstruct_def_count + 1)) {
        error_add_at_fmt(ERR_RUNTIME, 0, 0, "C 布局结构体定义表内存分配失败");
        return;
    }

    // 检查是否已存在同名结构体
    for (int i = 0; i < cstruct_def_count; i++) {
        if (strcmp(cstruct_def_table[i]->name, def->name) == 0) {
            ObjCStructDef* old_def = cstruct_def_table[i];
            if (old_def->owner == def->owner) {
                if (old_def == def) return;
                cstruct_def_table[i] = def;
                return;
            }
            // ★ 2026-12-30：动态模块包的类型是隔离副本 ⇒ 与宿主同名类型共存（跳过）✓
            if (def_owner_is_bundle(old_def->owner) || def_owner_is_bundle(def->owner)) continue;
            // 跨模块同名：拦住，别覆盖（否则就是 S2 那个静默错值）
            if (def_owner_conflict("cstruct", def->name,
                                   old_def->owner, def->owner,
                                   cstruct_def_same_shape(old_def, def))) {
                return;
            }
            // 覆盖旧定义：**不要**把旧定义的字段置 NULL —— 旧定义对象仍由 GC 管理，
            // gc_free_all/sweep 会负责释放这些字段；置 NULL 只会让那次释放被跳过 ⇒ 泄漏。
            cstruct_def_table[i] = def;
            return;
        }
    }

    cstruct_def_table[cstruct_def_count++] = def;
}

// 查找 C 布局结构体定义
ObjCStructDef* cstruct_def_find(const char* name) {
    for (int i = 0; i < cstruct_def_count; i++) {
        if (strcmp(cstruct_def_table[i]->name, name) == 0) {
            return cstruct_def_table[i];
        }
    }
    return NULL;
}

// ============================================================================
// C 布局结构体实例操作
// ============================================================================

ObjCStruct* cstruct_new(ObjCStructDef* def) {
    ObjCStruct* obj = (ObjCStruct*)gc_alloc(sizeof(ObjCStruct), OBJ_CSTRUCT);
    if (!obj) return NULL;
    
    obj->def = def;
    obj->data = (uint8_t*)calloc(1, def->total_size);  // 零初始化
    if (!obj->data) {
        // calloc 失败，清理已分配的 obj
        return NULL;
    }
    obj->owns_memory = 1;

    // 追踪 data 缓冲区的内存
    gc_track_memory((Object*)obj, 0, def->total_size);

    return obj;
}

ObjCStruct* cstruct_from_ptr(ObjCStructDef* def, void* ptr) {
    ObjCStruct* obj = (ObjCStruct*)gc_alloc(sizeof(ObjCStruct), OBJ_CSTRUCT);
    obj->def = def;
    obj->data = (uint8_t*)ptr;
    obj->owns_memory = 0;  // 不拥有内存，不需要 free
    return obj;
}

// 获取字段值的辅助函数
// ----------------------------------------------------------------------------
// ★ 2026-11-12：**位域**（`u32 a : 3`）统一在这里处理（读/写各一段，放在 switch 之前）：
//   存储单元 = 声明类型的宽度（field->size），位偏移从 LSB 起 —— 与 C 的常见实现
//   （x86/ARM 小端）一致。⚠ 只支持小端；大端平台会取反字节序（本仓目前只跑 LE）。
static uint64_t cstruct_load_unit(const uint8_t* p, int size) {
    uint64_t v = 0;
    if (size > 0 && size <= 8) memcpy(&v, p, (size_t)size);
    return v;
}

static void cstruct_store_unit(uint8_t* p, int size, uint64_t v) {
    if (size > 0 && size <= 8) memcpy(p, &v, (size_t)size);
}

static int cstruct_type_is_signed_bits(TypeKind k) {
    switch (k) {
        case TYPE_I8: case TYPE_I16: case TYPE_I32: case TYPE_I64:
        case TYPE_C_INT: case TYPE_C_LONG: case TYPE_C_LONGLONG: case TYPE_C_SSIZE:
            return 1;
        default:
            return 0;
    }
}

Value cstruct_get_field_value(ObjCStruct* obj, int field_index) {
    if (field_index < 0 || field_index >= obj->def->field_count) {
        return val_null();
    }

    CStructFieldInfo* field = &obj->def->fields[field_index];
    uint8_t* field_addr = obj->data + field->offset;

    if (field->bit_width > 0) {
        uint64_t unit = cstruct_load_unit(field_addr, field->size);
        int w = field->bit_width;
        uint64_t mask = (w >= 64) ? ~0ULL : ((1ULL << w) - 1ULL);
        uint64_t v = (unit >> field->bit_offset) & mask;
        if (cstruct_type_is_signed_bits(field->type) && w < 64 &&
            (v & (1ULL << (w - 1)))) {
            v |= ~mask;                    // 符号扩展（C 的有符号位域就是有符号的）
        }
        return val_num((double)(int64_t)v);
    }

    switch (field->type) {
        // ⚠ packed cstruct 的字段地址**不保证自然对齐**（结构体本身就是紧凑排布）。
        //   直接 `*(int32_t*)field_addr` 是未定义行为：UBSAN 报 "store/load to
        //   misaligned address"，ARM 等严格对齐平台会 SIGBUS。统一用 memcpy 做
        //   类型化读写（编译器会折成单条 load/store，不引入额外开销）。
        case TYPE_I8: {
            int8_t v; memcpy(&v, field_addr, sizeof(v));
            return val_num((double)v);
        }
        case TYPE_U8: {
            uint8_t v; memcpy(&v, field_addr, sizeof(v));
            return val_num((double)v);
        }
        case TYPE_I16: {
            int16_t v; memcpy(&v, field_addr, sizeof(v));
            return val_num((double)v);
        }
        case TYPE_U16: {
            uint16_t v; memcpy(&v, field_addr, sizeof(v));
            return val_num((double)v);
        }
        case TYPE_I32: {
            int32_t v; memcpy(&v, field_addr, sizeof(v));
            return val_num((double)v);
        }
        case TYPE_U32: {
            uint32_t v; memcpy(&v, field_addr, sizeof(v));
            return val_num((double)v);
        }
        case TYPE_I64: {
            int64_t v; memcpy(&v, field_addr, sizeof(v));
            return val_int_safe(v);
        }
        case TYPE_U64: {
            uint64_t v; memcpy(&v, field_addr, sizeof(v));
            // ★ 2026-11-11（cstruct 压测发现）：原来 `val_int_safe((int64_t)v)` 对
            //   > INT64_MAX 的值会**变成负数**（静默错值）。与 ffi.read_at 同口径：
            //   能装进 int64 就走 int48（必要时自动装箱），否则造 uint64 bigint。
            if (v <= (uint64_t)INT64_MAX) return val_int_safe((int64_t)v);
            return val_bigint_from_uint64(v);
        }
        case TYPE_F32: {
            float v; memcpy(&v, field_addr, sizeof(v));
            return val_num((double)v);
        }
        case TYPE_F64: {
            double v; memcpy(&v, field_addr, sizeof(v));
            return val_num(v);
        }
        case TYPE_BOOL: {
            uint8_t v; memcpy(&v, field_addr, sizeof(v));
            return val_bool(v != 0);
        }
        case TYPE_C_INT: {
            int v; memcpy(&v, field_addr, sizeof(v));
            return val_num((double)v);
        }
        case TYPE_C_UINT: {
            unsigned int v; memcpy(&v, field_addr, sizeof(v));
            return val_num((double)v);
        }
        case TYPE_C_LONG: {
            long v; memcpy(&v, field_addr, sizeof(v));
            return val_num((double)v);
        }
        case TYPE_C_ULONG: {
            unsigned long v; memcpy(&v, field_addr, sizeof(v));
            return val_num((double)v);
        }
        case TYPE_C_LONGLONG: {
            long long v; memcpy(&v, field_addr, sizeof(v));
            return val_int_safe((int64_t)v);
        }
        case TYPE_C_ULONGLONG: {
            unsigned long long v; memcpy(&v, field_addr, sizeof(v));
            return val_int_safe((int64_t)v);
        }
        case TYPE_C_SIZE: {
            size_t v; memcpy(&v, field_addr, sizeof(v));
            return val_int_safe((int64_t)v);
        }
        case TYPE_C_SSIZE: {
            ssize_t v; memcpy(&v, field_addr, sizeof(v));
            return val_int_safe((int64_t)v);
        }
        case TYPE_PTR:
        case TYPE_PTR_GENERIC: {
            void* ptr; memcpy(&ptr, field_addr, sizeof(ptr));
            if (ptr) {
                ObjFFIPointer* ffi_ptr = (ObjFFIPointer*)gc_alloc(sizeof(ObjFFIPointer), OBJ_FFI_POINTER);
                ffi_ptr->ptr = ptr;
                ffi_ptr->size = 0;
                ffi_ptr->owned = 0;
                ffi_ptr->freed = 0;
                // 传递元素类型信息
                ffi_ptr->element_type = (field->type == TYPE_PTR_GENERIC) ? field->element_type : TYPE_PTR;
                return val_obj((Object*)ffi_ptr);
            }
            return val_null();
        }
        case TYPE_STR16: {
            // str16 类型：将 UTF-16 数组转换为 UTF-8 字符串（跨平台）
            if (field->array_dim <= 0) {
                return val_null();
            }
            
            wchar_t* wstr = (wchar_t*)field_addr;
            // 确保以 null 结尾（逐元素 memcpy：packed 下 wchar_t* 也可能未对齐）
            int max_len = field->array_dim;
            int len = 0;
            while (len < max_len) {
                wchar_t ch;
                memcpy(&ch, field_addr + (size_t)len * sizeof(wchar_t), sizeof(ch));
                if (ch == L'\0') break;
                len++;
            }
            
            // 创建临时 wchar_t 数组（确保 null 结尾）
            wchar_t* temp = (wchar_t*)malloc((len + 1) * sizeof(wchar_t));
            if (!temp) return val_null();
            memcpy(temp, wstr, (size_t)len * sizeof(wchar_t));
            temp[len] = L'\0';
            
            char* utf8 = utf16_to_utf8(temp);
            free(temp);
            
            if (utf8) {
                ObjString* str = str_new(utf8, strlen(utf8));
                free(utf8);
                return val_obj((Object*)str);
            }
            return val_null();
        }
        default:
            return val_null();
    }
}

// 设置字段值的辅助函数
void cstruct_set_field_value(ObjCStruct* obj, int field_index, Value value) {
    if (field_index < 0 || field_index >= obj->def->field_count) {
        return;
    }

    CStructFieldInfo* field = &obj->def->fields[field_index];
    uint8_t* field_addr = obj->data + field->offset;

    if (field->bit_width > 0) {
        int w = field->bit_width;
        uint64_t mask = (w >= 64) ? ~0ULL : ((1ULL << w) - 1ULL);
        // bool 是 tagged value（val_as_num 得到 0）⇒ 单独判一下，其余按数值
        uint64_t nv = val_is_bool(value)
                          ? (uint64_t)(val_is_truthy(value) ? 1 : 0)
                          : (uint64_t)(int64_t)val_as_num(value);
        nv &= mask;
        uint64_t unit = cstruct_load_unit(field_addr, field->size);
        unit = (unit & ~(mask << field->bit_offset)) | (nv << field->bit_offset);
        cstruct_store_unit(field_addr, field->size, unit);
        return;
    }

    // ★ 2026-11-22（压测发现）：窄整数字段的写入**必须统一先落到 int64 再截断**。
    //   此前每个分支直接 `(int8_t)val_as_num(value)` —— 那是 **double → 窄整数** 的转换，
    //   超出目标范围时是 **C 的未定义行为**（实测 x86 上 `(int32_t)3000000000.0` 得
    //   INT32_MIN = **饱和**，而 `(uint8_t)300.0` 得 44 = **截断**）⇒ 同一个 cstruct 里
    //   `i32` 和 `u8` 的越界行为**不一致**，而且都没诊断（静默错值）。
    //   现在统一 `(int64_t)` 中转：Leno 的 int 是 int48、必在 int64 内（溢出自提升 bigint）
    //   ⇒ 中转无损，再窄化就是**确定的补码截断**（3000000000 → -1294967296，与 u8/u16 同口径）✓
    switch (field->type) {
        // 同 cstruct_get_field_value：packed 字段地址可能未对齐，统一走 memcpy
        case TYPE_I8: {
            int8_t v = (int8_t)(int64_t)val_as_num(value); memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_U8: {
            uint8_t v = (uint8_t)(int64_t)val_as_num(value); memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_I16: {
            int16_t v = (int16_t)(int64_t)val_as_num(value); memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_U16: {
            uint16_t v = (uint16_t)(int64_t)val_as_num(value); memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_I32: {
            int32_t v = (int32_t)(int64_t)val_as_num(value); memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_U32: {
            uint32_t v = (uint32_t)(int64_t)val_as_num(value); memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_I64: {
            // ★ 2026-11-11（cstruct 压测发现）：原来只走 `val_as_num` ⇒ **bigint 写进来变 0**。
            //   Leno 的 int 是 int48，超过 2^47 会自动装箱成 bigint：
            //   实测 `a[0].i64v = -9007199254740993`（9e15，必然 bigint）读回 **0**。
            //   bigint 走 bigint_to_int64，与 ffi.write_at 的 TYPE_I64 分支同口径。
            int64_t v = val_is_bigint(value)
                        ? bigint_to_int64(val_as_bigint(value))
                        : (int64_t)val_as_num(value);
            memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_U64: {
            // 同上（bigint ⇒ bigint_to_int64 再转无符号，与 ffi.write_at 一致）
            uint64_t v = val_is_bigint(value)
                         ? (uint64_t)bigint_to_int64(val_as_bigint(value))
                         : (uint64_t)val_as_num(value);
            memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_F32: {
            float v = (float)val_as_num(value); memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_F64: {
            double v = (double)val_as_num(value); memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_BOOL: {
            // ★ 2026-11-11（cstruct 压测发现）：`val_as_num(true)` **不是 1**（bool 是
            //   NaN-boxing 的 tagged value，不是数字）⇒ 原来写 bool 字段**永远得到 0**：
            //   实测 `a[0].bv = true` 读回 false。读侧 (v != 0) 是对的，只有写侧错。
            uint8_t v = val_is_bool(value)
                        ? (val_as_bool(value) ? 1 : 0)
                        : (val_as_num(value) != 0 ? 1 : 0);
            memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_C_INT: {
            int v = (int)val_as_num(value); memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_C_UINT: {
            unsigned int v = (unsigned int)val_as_num(value); memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_C_LONG: {
            long v = (long)val_as_num(value); memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_C_ULONG: {
            unsigned long v = (unsigned long)val_as_num(value); memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_C_LONGLONG: {
            long long v = (long long)val_as_num(value); memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_C_ULONGLONG: {
            unsigned long long v = (unsigned long long)val_as_num(value); memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_C_SIZE: {
            size_t v = (size_t)val_as_num(value); memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_C_SSIZE: {
            ssize_t v = (ssize_t)val_as_num(value); memcpy(field_addr, &v, sizeof(v));
            break;
        }
        case TYPE_PTR:
        case TYPE_PTR_GENERIC:
            if (val_is_obj(value) && val_as_obj(value)->type == OBJ_FFI_POINTER) {
                void* p = ((ObjFFIPointer*)val_as_obj(value))->ptr;
                memcpy(field_addr, &p, sizeof(p));
            } else if (val_is_obj(value) && val_as_obj(value)->type == OBJ_FFI_CALLBACK) {
                void* p = ((ObjFFICallback*)val_as_obj(value))->trampoline;
                memcpy(field_addr, &p, sizeof(p));
            }
            break;
        case TYPE_STR16: {
            // str16 类型：将 UTF-8 字符串转换为 UTF-16 数组（跨平台）
            if (field->array_dim <= 0) {
                break;
            }
            if (!val_is_obj(value) || val_as_obj(value)->type != OBJ_STRING) {
                break;
            }
            
            ObjString* str = (ObjString*)val_as_obj(value);
            wchar_t* wstr = utf8_to_utf16(str->chars);
            if (wstr) {
                size_t wlen = wcslen(wstr);
                size_t max_len = field->array_dim;
                // 复制 UTF-16 字符到字段（确保不越界，并 null 结尾）
                wchar_t* dest = (wchar_t*)field_addr;
                if (wlen >= max_len) {
                    wlen = max_len - 1; // 留一个位置给 null 终止符
                }
                memcpy(dest, wstr, wlen * sizeof(wchar_t));
                wchar_t nul = L'\0';
                memcpy(field_addr + wlen * sizeof(wchar_t), &nul, sizeof(nul));
                free(wstr);
            }
            break;
        }
        default:
            break;
    }
}

// 标记所有 C 布局结构体定义（供 GC 使用）
void cstruct_def_mark_all(void) {
    extern void gc_mark_object(Object* obj);
    for (int i = 0; i < cstruct_def_count; i++) {
        gc_mark_object((Object*)cstruct_def_table[i]);
    }
}

// ============================================================================
// cstruct 方法表（运行时 - 使用通用 MethodTable）
// ============================================================================

#define CSTRUCT_METHOD_TABLE_INITIAL_CAPACITY 16

static THREAD_LOCAL MethodTable cstructMethodTable = {NULL, 0, 0};

// 2026-10-19：线程退出清理（见 object_array.c 的同名函数说明）
void cstruct_method_table_cleanup(void) { method_table_free(&cstructMethodTable); }

// 注册 cstruct 方法（带参数类型）
void cstruct_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params) {
    method_table_register_method(&cstructMethodTable, "cstruct", name, method, return_type, return_element_type, params);
}

// 查找 cstruct 方法
ObjNative* cstruct_find_method(const char* name) {
    return method_table_find(&cstructMethodTable, name);
}

// 查找 cstruct 方法的元信息（用于 LSP 悬停）

// 标记 cstruct 方法表中的所有方法（供 GC 使用）
void cstruct_mark_methods(void) {
    method_table_mark(&cstructMethodTable);
}

void cstruct_init_methods(void) {
    method_table_init_methods(&cstructMethodTable, CSTRUCT_METHOD_TABLE_INITIAL_CAPACITY);
}

// ============================================================================
// C 布局结构体数组操作（批量操作）
// ============================================================================

// 创建 C 布局结构体数组
ObjCStructArray* cstruct_array_new(ObjCStructDef* def, int count) {
    if (count < 0) return NULL;

    ObjCStructArray* array = (ObjCStructArray*)gc_alloc(sizeof(ObjCStructArray), OBJ_CSTRUCT_ARRAY);
    if (!array) return NULL;
    array->def = def;
    array->count = count;
    array->element_size = def->total_size;

    // 分配连续内存
    // ★ 2026-11-11（cstruct 压测发现）：count == 0 以前直接返回 NULL ⇒ `malloc_array(0)`
    //   拿不到数组。现在允许"空数组"：data 仍给一块**非 NULL** 的 1 字节（很多地方只判
    //   data 非空），count = 0 让所有下标在边界检查处越界。
    size_t total_size = (size_t)array->element_size * (size_t)count;
    array->data = (uint8_t*)calloc(1, total_size ? total_size : 1);
    if (!array->data) {
        // 内存分配失败
        return NULL;
    }

    // 追踪 data 缓冲区的内存
    gc_track_memory((Object*)array, 0, total_size);

    return array;
}

// 从 cstruct 数组获取指定索引的元素（返回临时 cstruct 实例，不拥有内存）
ObjCStruct* cstruct_array_get(ObjCStructArray* array, int index) {
    if (!array || index < 0 || index >= array->count) {
        return NULL;
    }
    
    // 创建临时 cstruct 实例（不拥有内存）
    ObjCStruct* obj = (ObjCStruct*)gc_alloc(sizeof(ObjCStruct), OBJ_CSTRUCT);
    obj->def = array->def;
    obj->data = array->data + (index * array->element_size);
    obj->owns_memory = 0;  // 不拥有内存，由数组管理
    // ★ 2026-11-11（压测）：回指父数组 —— 数组 free 后 data 置 NULL，视图据此判定
    //   "父已释放"（否则 `var e = a[0]; a.free_all(); e.x` 会静默读到已释放内存）
    obj->owner_arr = array;

    return obj;
}

// 释放 C 布局结构体数组
void cstruct_array_free(ObjCStructArray* array) {
    if (!array) return;
    
    if (array->data) {
        free(array->data);
        array->data = NULL;
    }
    array->count = 0;
    array->element_size = 0;
}
