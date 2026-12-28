/* Leno FFI 模块 - 简化外部函数接口
 * 灵感来源于 LuaJIT FFI 和 Python ctypes
 * 无外部依赖，跨平台支持 (Windows/Linux)
 *
 * 提供的功能:
 *   ffi.load(path)                  - 加载动态链接库
 *   ffi.free(x)                    - 统一释放 FFI 资源（指针/库/回调）
 *   ffi.call(lib, name, ...)        - 调用函数（返回 any，实际为 int，需转换）
 *   ffi.call_int(lib, name, ...)    - 调用函数（明确返回 int）
 *   ffi.call_double(lib, name, ...) - 调用函数（返回 double）
 *   ffi.call_void(lib, name, ...)   - 调用函数（无返回值）
 *   ffi.call_ptr(lib, name, ...)    - 调用函数（返回指针）
 *   ffi.call_bool(lib, name, ...)   - 调用函数（返回布尔值）
 *   ffi.alloc(type_name, value)    - 分配指定类型内存并初始化（value 可选）
 *   ffi.malloc(size)                - 分配内存
 *   ffi.calloc(count, size)         - 分配并清零内存
 *   ffi.realloc(ptr, size)          - 重新分配内存
 *   ffi.free(ptr)                   - 释放内存
 *   ffi.memcpy(dest, src, size)     - 内存拷贝
 *   ffi.memset(ptr, value, size)    - 内存填充
 *   ffi.sizeof(ptr)                 - 获取指针指向的内存大小
 *   ffi.nullptr()                   - 返回空指针
 *   ffi.read_byte(ptr, off)         - 读取 uint8
 *   ffi.read_int8(ptr, off)         - 读取 int8
 *   ffi.read_int16(ptr, off)        - 读取 int16
 *   ffi.read_uint16(ptr, off)       - 读取 uint16
 *   ffi.read_int(ptr, off)          - 读取 int32
 *   ffi.read_uint(ptr, off)         - 读取 uint32
 *   ffi.read_int64(ptr, off)        - 读取 int64
 *   ffi.read_uint64(ptr, off)       - 读取 uint64
 *   ffi.read_float(ptr, off)        - 读取 float
 *   ffi.read_double(ptr, off)       - 读取 double
 *   ffi.read_ptr(ptr, off)          - 读取指针
 *   ffi.read_bool(ptr, off)         - 读取布尔值
 *   ffi.read_string(ptr, off)       - 读取字符串
 *   ffi.read_string_n(ptr, off, len)- 读取指定长度字符串
 *   ffi.write_byte(ptr, off, val)   - 写入 uint8
 *   ffi.write_int8(ptr, off, val)   - 写入 int8
 *   ffi.write_int16(ptr, off, val)  - 写入 int16
 *   ffi.write_int(ptr, off, val)    - 写入 int32
 *   ffi.write_uint(ptr, off, val)   - 写入 uint32
 *   ffi.write_int64(ptr, off, val)  - 写入 int64
 *   ffi.write_uint64(ptr, off, val) - 写入 uint64
 *   ffi.write_float(ptr, off, val)  - 写入 float
 *   ffi.write_double(ptr, off, val) - 写入 double
 *   ffi.write_ptr(ptr, off, val)    - 写入指针
 *   ffi.write_string(ptr, off, str) - 写入字符串
 *   ffi.offset(ptr, off)           - 指针偏移（返回新指针）
 *   ffi.ptr_from_int(address)      - 从整数地址创建指针
 *   ffi.ptr_to_int(ptr)            - 将指针地址值转换为整数
 *   ffi.string_bytes(str)          - 获取字符串字节长度
 *   ffi.utf8_to_utf16(str)         - UTF-8 转 UTF-16（Windows）
 *   ffi.utf16_to_utf8(ptr)         - UTF-16 转 UTF-8（Windows）
 *   ffi.alignof(type_name)          - 获取类型对齐要求
 *   ffi.sizeof_type(type_name)      - 获取 C 类型大小
 */

#include "include/native.h"
#include "include/leno_vm.h"
#include "include/leno_value.h"
#include "include/platform.h"
#include "include/platform_thread.h"
// 单文件打包（-p --onefile）下，动态库解包到用户缓存目录 ⇒ 搜索链要能找到那里
#include "include/leno_vm_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>

#include "leno_ffi.h"
#include <sys/types.h>
#include <sys/stat.h>

#ifdef _WIN32
/* Windows 上 S_ISREG 未定义，自行补充 */
#ifndef S_ISREG
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#endif
#else
#include <unistd.h>
#endif

/* ★ 2026-10-31：256 → 1024。为什么是**固定数组**而不是动态增长：
 *
 *   槽位里存着 GC 根（见 FFICallbackEntry 的说明），注册的是**数组元素的地址**
 *   （`gc_push_root(&entry->obj)`）⇒ 一旦 realloc 让数组搬家，此前注册的根全变野指针，
 *   GC 会往已释放的内存写标记（内存破坏级错误，且只在 GC 触发后才炸）。
 *
 *   真要动态得改成"指针数组 + 每项单独 malloc"（地址永久稳定），
 *   为省 30KB 静态内存引入扩容/状态机/并发三处复杂度，不值。
 *
 *   成本核算：每项 ≈40 字节 ⇒ 1024 项 = 40KB 静态区；
 *   trampoline 是**按需分配**的（`create_callback_trampoline` 时才 alloc 256B），
 *   与上限无关 ⇒ 提高上限不增加启动开销。
 *
 *   为什么提高：GUI 应用可能给每个动画元素/定时器挂一个回调，
 *   256 对"同时存活"偏紧；但也不能无限提（65536 会让真泄漏跑一整天才发现，
 *   且数组涨到 2.6MB）——1024 是平衡点。 */
#define MAX_FFI_CALLBACKS 1024

/* ===== 尾部哨兵的读写（对齐安全） =====
 * 分配大小可以是任意字节数 ⇒ `(char*)ptr + size` 未必 8 字节对齐，
 * 直接 `*(uint64_t*)` 写/读是 UB（UBSAN 实测 `store to misaligned address`；
 * 在严格对齐的架构上会直接报错）。用 memcpy 表达"未对齐的 8 字节读写"。 */
static inline void ffi_sentinel_write(void* base, size_t size) {
    uint64_t v = 0xDEADBEEFDEADBEEFULL;
    memcpy((char*)base + size, &v, sizeof(v));
}

static inline uint64_t ffi_sentinel_read(void* base, size_t size) {
    uint64_t v;
    memcpy(&v, (char*)base + size, sizeof(v));
    return v;
}

/* ===== 函数地址缓存（避免每次调用都 GetProcAddress/dlsym） ===== */
#define FFI_FUNC_CACHE_SIZE 32
#define FFI_FUNC_NAME_MAX 63

typedef struct {
    char name[FFI_FUNC_NAME_MAX + 1];  /* 函数名（截断至 63 字符） */
    void* addr;                         /* 函数地址（NULL 表示未解析） */
    int valid;                          /* 槽位是否有效 */
} FFIFuncCacheEntry;

typedef struct {
    Value func_val;
    FFISignature* sig;
    int active;
    /* ★ 2026-10-25：**回调对象本身要当 GC 根**（否则 trampoline 被提前释放 ⇒ 野指针崩溃）
     *
     * 背景（实测崩溃）：`ffi.callback(...)` 返回的是**裸 `Ptr`**（NATIVE_T_PTR）——
     *   裸指针不是 GC 能追踪的引用，而 trampoline 是 `ObjFFICallback` 的资源
     *   ⇒ 一旦 Leno 侧只剩 Ptr、对象不可达，GC 就 `ffi_callback_free_resources` 把
     *   trampoline 的**可执行内存释放掉**；C 库随后回调这个地址 ⇒ 0xC0000005。
     *   实测现场：`LenoWeb` 的 `HttpClient` 在 init 里存了 writeCb/headerCb 两个 Ptr，
     *   第一次 `client.get()` 就在 `curl_easy_perform` 里崩（curl 调写回调那一刻）；
     *   而从 `main` 里先跑一次就不崩 —— 纯粹是 GC 时机差异 ⇒ 典型的"偶发野指针"。
     *
     * 修法：槽位里保存 `obj`（回调对象），把它的地址注册成**额外根**
     *   （`gc_push_root`，每个槽位只注册一次、地址永久有效）⇒ 只要槽位还 active，
     *   对象就不会被回收。释放用新增的 `ffi.free_callback(trampoline)`（长期存活的应用
     *   应当显式释放；槽位上限 256，泄漏是有界的）。
     */
    Value obj;         /* ObjFFICallback（GC 根，见上） */
    void* trampoline;  /* 对应的可执行 trampoline（free_callback 用它反查槽位） */
    int rooted;        /* obj 的地址是否已注册进 GC 额外根（每槽只注册一次） */
} FFICallbackEntry;

static FFICallbackEntry g_callback_registry[MAX_FFI_CALLBACKS];
static int g_callback_count = 0;

/* ★ 回调槽位锁（2026-10-06 修）：g_callback_registry 是**进程级共享**的普通全局数组，
 *   而 `ffi.callback` 在多个线程里并发调用时，"找空槽 → 写槽位" 不是原子操作
 *   ⇒ 两个线程会挑中**同一个 cb_id**，后写者覆盖先写者：先者的 trampoline 分发到
 *   别人的闭包 ⇒ 回调结果丢失 / 串台（实测：8 线程并发抓取时约 1/3 的响应正文为空或错）。
 *   实测证据：修前 `8 线程 × 6 轮` 失败 11/18/2 项，修后为 0。 */
static PlatformMutex g_callback_mutex;
static int g_callback_mutex_ready = 0;

/* 预留一个回调槽位（线程安全）；成功返回 id，失败返回 -1。
 * 只把 active 置 1 占位，sig/func_val 由调用方随后填充 —— 此时该槽位已被本线程独占，
 * 且它的 trampoline 还没交给任何 C 库，故不存在"分发到半初始化槽位"的窗口。 */
static int callback_registry_reserve(void) {
    int id = -1;
    if (g_callback_mutex_ready) platform_mutex_lock(&g_callback_mutex);
    for (int i = 0; i < MAX_FFI_CALLBACKS; i++) {
        if (!g_callback_registry[i].active) {
            g_callback_registry[i].active = 1;
            g_callback_registry[i].sig = NULL;
            g_callback_registry[i].func_val = val_null();
            g_callback_registry[i].obj = val_null();
            g_callback_registry[i].trampoline = NULL;
            id = i;
            break;
        }
    }
    if (g_callback_mutex_ready) platform_mutex_unlock(&g_callback_mutex);
    return id;
}

/* 释放一个回调槽位（线程安全）。清 sig/func_val 是为了不让"已死"的槽位
 * 继续被 gc_scan_children 之外的路径读到悬空指针。 */
static void callback_registry_release(int cb_id) {
    if (cb_id < 0 || cb_id >= MAX_FFI_CALLBACKS) return;
    if (g_callback_mutex_ready) platform_mutex_lock(&g_callback_mutex);
    g_callback_registry[cb_id].active = 0;
    g_callback_registry[cb_id].sig = NULL;
    g_callback_registry[cb_id].func_val = val_null();
    // ★ 2026-10-25：只把对象引用置空（根地址仍保留，见 FFICallbackEntry 的说明）
    //   ⇒ 槽位一旦释放，对象重新变成可回收，trampoline 也就能安全释放了 ✓
    g_callback_registry[cb_id].obj = val_null();
    g_callback_registry[cb_id].trampoline = NULL;
    if (g_callback_mutex_ready) platform_mutex_unlock(&g_callback_mutex);
}

/* ★ 2026-11-12 修：**按身份**释放回调槽位（只清"确实还属于这个 trampoline"的槽）。
 *
 * 为什么需要：槽位是**进程级共享**的，而 `callback_id` 存在回调对象上。旧对象在
 * GC 回收 / `ffi.free` 时按 id 无条件 release ⇒ 如果该 id 已被**别的线程**的回调复用，
 * 就会把**别人的槽**清掉（active=0）。
 * 实测现场（Aria，2026-11-12）：主线程关闭 HttpClient 之后，子线程 reserve 到同一批 id，
 * 紧接着主线程旧对象的释放把它们清了 ⇒ libcurl 的写回调分发时 `active==0` 直接返回 0
 * ⇒ `curl=23 (Failed writing received data)`、响应正文恒为空 ⇒ 首页「为你推荐 / 最近添加」
 * 时有时无（竞态）。
 * 修法：释放时比对槽位里登记的 trampoline —— 不匹配就是陈旧对象的二次释放，**忽略**。
 * ⚠ 宁可漏释放一个槽（能在 `ffi.callbackCount()` 里看出来）也不能误伤别的线程的活槽。 */
static void callback_registry_release_if_owned(int cb_id, void* trampoline) {
    if (cb_id < 0 || cb_id >= MAX_FFI_CALLBACKS) return;
    if (!trampoline) return;
    if (g_callback_mutex_ready) platform_mutex_lock(&g_callback_mutex);
    if (g_callback_registry[cb_id].trampoline != trampoline ||
        !g_callback_registry[cb_id].active) {
        if (g_callback_mutex_ready) platform_mutex_unlock(&g_callback_mutex);
        return;
    }
    g_callback_registry[cb_id].active = 0;
    g_callback_registry[cb_id].sig = NULL;
    g_callback_registry[cb_id].func_val = val_null();
    g_callback_registry[cb_id].obj = val_null();
    g_callback_registry[cb_id].trampoline = NULL;
    if (g_callback_mutex_ready) platform_mutex_unlock(&g_callback_mutex);
}

/* ===== 上次 FFI 调用的错误码缓存 ===== */
static int64_t g_last_error = 0;

static void free_executable_memory(void* ptr, size_t size);

/* ===== 平台相关头文件 ===== */
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

/* ===== FFI 库对象类型 ===== */
/* ObjType 枚举值在 leno_value.h 中定义: OBJ_FFI_LIBRARY, OBJ_FFI_POINTER */

typedef struct {
    Object header;
    char* path;       /* 库文件路径（strdup 分配） */
    int freed;        /* 是否已释放（防止 use-after-free） */
#ifdef _WIN32
    HMODULE handle;   /* Windows: 模块句柄 */
#else
    void* handle;     /* Linux: dlopen 句柄 */
#endif
    FFIFuncCacheEntry func_cache[FFI_FUNC_CACHE_SIZE];  /* 函数地址缓存 */
    int func_cache_count;                                /* 已缓存函数数 */
} ObjFFILibrary;

/* ===== 辅助函数：类型判断 ===== */

static ObjFFILibrary* val_as_ffi_lib(Value v) {
    return (ObjFFILibrary*)val_as_obj(v);
}

/* ===== 函数地址缓存：查找 ===== */
static void* ffi_cache_lookup(ObjFFILibrary* lib, const char* name) {
    for (int i = 0; i < FFI_FUNC_CACHE_SIZE; i++) {
        if (lib->func_cache[i].valid && strcmp(lib->func_cache[i].name, name) == 0)
            return lib->func_cache[i].addr;
    }
    return NULL;
}

/* ===== 函数地址缓存：插入（满了就丢弃，不报错） ===== */
static void ffi_cache_insert(ObjFFILibrary* lib, const char* name, void* addr) {
    /* 先找空槽 */
    for (int i = 0; i < FFI_FUNC_CACHE_SIZE; i++) {
        if (!lib->func_cache[i].valid) {
            strncpy(lib->func_cache[i].name, name, FFI_FUNC_NAME_MAX);
            lib->func_cache[i].name[FFI_FUNC_NAME_MAX] = '\0';
            lib->func_cache[i].addr = addr;
            lib->func_cache[i].valid = 1;
            lib->func_cache_count++;
            return;
        }
    }
    /* 全满：覆盖第一个（LRU 简化版） */
    strncpy(lib->func_cache[0].name, name, FFI_FUNC_NAME_MAX);
    lib->func_cache[0].name[FFI_FUNC_NAME_MAX] = '\0';
    lib->func_cache[0].addr = addr;
    lib->func_cache[0].valid = 1;
}

static int val_is_ffi_ptr(Value v) {
    return val_is_obj(v) && val_as_obj(v)->type == OBJ_FFI_POINTER;
}

void ffi_library_free_resources(Object* obj) {
    ObjFFILibrary* lib = (ObjFFILibrary*)obj;
    free(lib->path);
    lib->path = NULL;
    /* ★ 2026-11-07：**不再 FreeLibrary / dlclose**
     *   同一份 DLL 句柄可能被多个线程的模块全局变量引用（模块表是进程级共享的），
     *   任何一个线程的 GC/VM 销毁都不该把它卸掉 —— 否则别的线程下一次调用就崩
     *   （`ffi_library_free_resources` 置 `freed=1` 后，`CHECK_LIB_FREED` 会直接抛
     *   「库对象已释放，不能再使用」）。
     *   交给进程退出由 OS 统一释放；`LoadLibrary` 对同路径只增引用计数，
     *   而 `ffi.load` 每个线程只调一次（配合 `threads.local_*` 缓存）⇒ 计数很小 ✓
     *   配合 gc.c 的 sweep：`OBJ_FFI_LIBRARY` 永不回收，避免 UAF。 */
    lib->handle = NULL;
    lib->freed = 1;
}

char* ffi_library_get_path(Object* obj) {
    ObjFFILibrary* lib = (ObjFFILibrary*)obj;
    return lib->path;
}

void ffi_pointer_free_resources(Object* obj) {
    ObjFFIPointer* ptr = (ObjFFIPointer*)obj;
    if (ptr->owned && !ptr->freed && ptr->ptr) {
        free(ptr->ptr);
        ptr->freed = 1;
    }
    // ★ 2026-11-11：元素类型规格是 malloc 的一份拷贝（见 vm.c 的 ptr_annotate_elem）⇒
    //   随对象一起释放，否则每个带嵌套元素类型的指针都漏一小块。
    if (ptr->elem_spec) {
        free(ptr->elem_spec);
        ptr->elem_spec = NULL;
    }
}

size_t ffi_pointer_get_data_size(Object* obj) {
    ObjFFIPointer* ptr = (ObjFFIPointer*)obj;
    if (ptr->owned && !ptr->freed) return ptr->size;
    return 0;
}

static ObjFFIPointer* val_as_ffi_ptr(Value v) {
    return (ObjFFIPointer*)val_as_obj(v);
}

static int val_is_cstruct(Value v) {
    return val_is_obj(v) && val_as_obj(v)->type == OBJ_CSTRUCT;
}

static ObjCStruct* val_as_cstruct(Value v) {
    return (ObjCStruct*)val_as_obj(v);
}

/* ===== 引用 gc.c 中的内存分配函数 ===== */
extern Object* gc_alloc(size_t size, ObjType type);

/* ===== 运行时安全检查宏 ===== */
/* 注意: 参数类型和数量由编译器和 VM 保证，这里只检查运行时才能判断的情况 */

/* 空指针 / 已释放指针检查
 * ★ 2026-12-04（压测）：非拥有指针（cstruct.to_ptr()/字段地址）要看**宿主是否还活着**。
 *   宿主 free()/free_all() 只置自己的 data=NULL，这个 Ptr 的 ptr 依旧指向那块内存 ⇒
 *   `var raw = p.to_ptr(); p.free(); ffi.read_int(raw, 0)` 此前**静默读到垃圾**（实测）。
 *   owner_kind：1=ObjCStruct（含视图链，走 cstruct_is_alive），2=ObjCStructArray（data==NULL 即释放）。 */
#define CHECK_NULL_PTR(p) \
    do { \
        if (!(p)->ptr || (p)->freed) { \
            native_throw_error("空指针引用或指针已释放"); \
            return val_null(); \
        } \
        if ((p)->owner_obj) { \
            int _owner_alive = 1; \
            if ((p)->owner_kind == 1) { \
                _owner_alive = cstruct_is_alive((ObjCStruct*)(p)->owner_obj); \
            } else if ((p)->owner_kind == 2) { \
                _owner_alive = ((ObjCStructArray*)(p)->owner_obj)->data != NULL; \
            } \
            if (!_owner_alive) { \
                native_throw_error("空指针引用或指针已释放"); \
                return val_null(); \
            } \
        } \
    } while(0)

/* 已释放的库对象检查 */
#define CHECK_LIB_FREED(lib) \
    do { \
        if ((lib)->freed || !(lib)->handle) { \
            native_throw_error("库对象已释放，不能再使用"); \
            return val_null(); \
        } \
    } while(0)

/* 边界检查宏（**只要 size 已知就查**，不再要求 owned）
 * ★ 2026-11-11（P1 附带发现）：**必须先判 offset < 0**。
 *   原实现只判 `(size_t)offset + access_size > size` —— 而负偏移转 size_t 会变成
 *   巨大的数，再 + access_size 就**回绕**：`q[-1] = v`（offset = -4, size = 16）
 *   得到 (size_t)(-4)+4 == 0，`0 > 16` 为假 ⇒ **检查静默放行**，于是往 ptr-4 写。
 *   实测：`Ptr[f32] q = ffi.malloc(16); q[-1] = 1.0` 直接 0xC0000005 崩溃。
 *   负下标现在与正向越界走同一条报错（"内存访问越界"）。
 *
 * ★ 2026-11-12（待办 ①）：条件从 `owned && size > 0` 改成 **`size > 0`**。
 *   为什么：`cstruct.to_ptr()` 已经把 size 填成"实例大小 / 数组总字节数"，
 *   但 owned=0 ⇒ 原来的判据把这份**已知的大小完全忽略**，
 *   `Ptr[V3] p = arr.to_ptr(); p[999].x` 照样越界读（实测）。
 *   现在：size 已知（含非拥有指针）就查；size == 0（C 侧返回的裸指针）**无从可查**，
 *   维持裸指针语义 —— 需要保护时用 `ffi.bind_size(p, n)` 显式挂上大小。 */
#define CHECK_BOUNDS(ptr, offset, access_size) \
    do { \
        if ((ptr)->size > 0) { \
            if ((offset) < 0 || (size_t)(offset) + (access_size) > (ptr)->size) { \
                native_throw_error("内存访问越界"); \
                return val_null(); \
            } \
        } \
    } while(0)

/* 辅助函数：解析偏移参数
 * ★ 2026-11-30：返回 int64_t（原 int）。int48 的偏移 > INT32_MAX 时，收进 `int`
 *   会**静默截断**：实测 `ffi.read_int(buf, 4294967296)`（= 2^32）截成 0 ⇒ 读的是
 *   offset 0 的内容、且绕过越界检查（本该"内存访问越界"）。改为 int64_t 后由
 *   CHECK_BOUNDS 按真实值判越界。 */
static int64_t parse_offset(int argc, Value* args, int idx) {
    if (argc > idx && val_is_int(args[idx]))
        return val_as_int(args[idx]);
    return 0;
}

/* ==================== FFI 库操作函数 ==================== */

/* 辅助函数：判断路径是否为绝对路径 */
static int is_absolute_path(const char* path) {
#ifdef _WIN32
    /* Windows: C:\, \\, 或 X: 开头 */
    if (path[0] && path[1] == ':') return 1;
    if (path[0] == '\\' && path[1] == '\\') return 1;
#else
    /* Linux/macOS: / 开头 */
    if (path[0] == '/') return 1;
#endif
    return 0;
}

/* 辅助函数：从路径中提取目录部分（含末尾分隔符） */
static void extract_dir(const char* path, char* dir, int dir_size) {
    strncpy(dir, path, dir_size - 1);
    dir[dir_size - 1] = '\0';
    int len = (int)strlen(dir);
    /* 查找最后一个路径分隔符 */
    for (int i = len - 1; i >= 0; i--) {
        if (dir[i] == '/' || dir[i] == '\\') {
            dir[i + 1] = '\0';
            return;
        }
    }
    /* 没有分隔符，返回当前目录 */
    dir[0] = '.'; dir[1] = '/'; dir[2] = '\0';
}

/* 辅助函数：跨平台检查文件是否存在（支持中文路径） */
static int file_exists_utf8(const char* path) {
#ifdef _WIN32
    wchar_t* wpath = utf8_to_utf16(path);
    if (!wpath) return 0;
    DWORD attrs = GetFileAttributesW(wpath);
    free(wpath);
    return (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY));
#else
    struct stat st;
    return (stat(path, &st) == 0 && S_ISREG(st.st_mode));
#endif
}

/* 辅助函数：跨平台加载动态库（Windows 使用 LoadLibraryW 支持中文路径） */
static void* load_library_utf8(const char* path) {
#ifdef _WIN32
    wchar_t* wpath = utf8_to_utf16(path);
    if (!wpath) return NULL;
    HMODULE handle = LoadLibraryW(wpath);
    free(wpath);
    return (void*)handle;
#else
    return dlopen(path, RTLD_LAZY);
#endif
}

/* 辅助函数：获取 exe 所在目录（含末尾分隔符） */
static void get_exe_dir(char* dir, int dir_size) {
#ifdef _WIN32
    wchar_t wexe[MAX_PATH_LEN];
    GetModuleFileNameW(NULL, wexe, MAX_PATH_LEN);
    /* 转为 UTF-8 */
    char utf8_exe[MAX_PATH_LEN];
    int conv = WideCharToMultiByte(CP_UTF8, 0, wexe, -1, utf8_exe, MAX_PATH_LEN, NULL, NULL);
    if (conv > 0) {
        extract_dir(utf8_exe, dir, dir_size);
    } else {
        dir[0] = '\0';
    }
#else
    /* Linux/macOS 取自身路径统一走 platform_self_exe_path
     * （实现与"readlink 不补 '\0'"/"macOS 没有 /proc"两个坑见 src/platform/platform_path.c） */
    char exe_path[MAX_PATH_LEN];
    if (platform_self_exe_path(exe_path, sizeof(exe_path))) {
        extract_dir(exe_path, dir, dir_size);
    } else {
        dir[0] = '\0';
    }
#endif
}

/* 单文件打包（-p --onefile）：把资源释放目录挂进 Windows 的 DLL 搜索路径。
 *
 * 为什么必须做：库（如 SDL3_image.dll）和它的**兄弟依赖**（SDL3.dll）一起被解包到
 * 同一个缓存目录，而 Windows 解析"某个 DLL 自身的导入表"时**不会去看那个 DLL 所在的目录**
 * （只搜主 exe 目录 / SetDllDirectory 指定的目录 / 系统目录 / PATH）
 * ⇒ 不加这一句，SDL3_image→SDL3 这条链就断。
 *
 * 只在打包模式（vm_res_dir() 非空）下设置一次；未打包时该函数等于空操作，
 * 因此不会改变原有（非打包）行为。
 * Linux/macOS：dlopen 给绝对路径即可；兄弟依赖由系统加载器按 soname 解析
 * （libSDL3.so 一般已装在系统里），此处不需要额外处理。 */
static void ensure_res_dll_dir(void) {
#ifdef _WIN32
    static int done = 0;
    if (done) return;
    const char* rdir = vm_res_dir();
    if (!rdir || !rdir[0]) return;   /* 未打包：保持原样，什么都不做 */
    wchar_t* w = utf8_to_utf16(rdir);
    if (w) {
        SetDllDirectoryW(w);
        free(w);
    }
    done = 1;
#else
    (void)0;
#endif
}

/* 辅助函数：获取当前模块目录（含末尾分隔符） */
static void get_current_module_dir(char* dir, int dir_size) {
    dir[0] = '\0';
    VM* vm_ptr = current_exec_vm;
    if (!vm_ptr) return;
    ModuleFrame* mf = vm_ptr->current_module_frame;
    if (!mf || !mf->module || !mf->module->source_path) return;
    const char* src = mf->module->source_path;
    extract_dir(src, dir, dir_size);
}

/* ffi.load(path) - 加载动态链接库
 * 自动搜索顺序（仅对相对路径/纯文件名生效）：
 *   1) 给定路径直接加载
 *   2) 当前模块目录/bin/<文件名>
 *   3) 当前模块目录/<文件名>
 *   4) 所有已加载模块目录/<文件名>（DLL 与 .leno 同目录，包自包含）
 *   5) 单文件打包的资源释放目录/<文件名>（-p --onefile：库与资源都解包到这里）
 *   6) exe 所在目录/<文件名>
 *   7) 系统PATH（交给系统加载器处理）
 * Windows 使用 LoadLibraryW 支持中文路径
 */
static Value ffi_load_func(int argc, Value* args) {
    (void)argc;
    ObjString* path_str = (ObjString*)val_as_obj(args[0]);
    const char* path = path_str->chars;
    char* resolved_path = NULL;  /* 自动搜索时分配，需在最后释放 */

    /* 打包模式：先把资源释放目录挂进 DLL 搜索路径（否则兄弟依赖 SDL3_image→SDL3 会断） */
    ensure_res_dll_dir();

    /* 是否单文件打包态：vm_res_dir() 非空即打包。打包包里只有"资源释放目录"，
     * 源码模块目录（构建机上的 /home/.../build/leno_module/... 绝对路径）**不该再参与搜索**
     * —— 否则"漏内嵌某库"会被构建机上恰好存在的源码目录兜底掩盖，换到用户机器才暴露。
     * 见 2026-12 的 image_native.so 漏带事故。 */
    const char* ffi_res_probe = vm_res_dir();
    int ffi_packaged = (ffi_res_probe && ffi_res_probe[0] != '\0');

    /* 1) 直接尝试加载给定路径 */
    void* handle = load_library_utf8(path);

    /* 2) 加载失败且为相对路径时，自动搜索 */
    if (!handle && !is_absolute_path(path)) {
        /* 提取纯文件名（去掉可能的目录前缀） */
        const char* filename = path;
        const char* last_sep = strrchr(path, '/');
        const char* last_sep2 = strrchr(path, '\\');
        if (last_sep2 && (!last_sep || last_sep2 > last_sep)) last_sep = last_sep2;
        if (last_sep) filename = last_sep + 1;

        char search_path[MAX_PATH_LEN];

        /* 打包态：跳过下面 2a/2a-2/2b/2c 这几条"源码模块目录"搜索（构建机绝对路径），
         * 只认 2d 资源释放目录 / 2e exe 目录 / 2f 系统 PATH —— 与用户机器完全一致。 */
        if (!ffi_packaged) {
        /* 2a) 当前模块目录/bin/<文件名> */
        char mod_dir[MAX_PATH_LEN];
        get_current_module_dir(mod_dir, sizeof(mod_dir));
        if (mod_dir[0] != '\0') {
            snprintf(search_path, sizeof(search_path), "%sbin%c%s", mod_dir,
#ifdef _WIN32
                     '\\',
#else
                     '/',
#endif
                     filename);
            if (file_exists_utf8(search_path)) {
                handle = load_library_utf8(search_path);
                if (handle) resolved_path = strdup(search_path);
            }
        }

        /* 2a-2) 当前模块目录/<完整相对路径>
         *   给"模块内部按平台/ABI 分目录"用：`ffi.load("android/arm64-v8a/libfoo.so")`。
         *   为什么必须单独一步：下面的 2b 只拼**纯文件名**（filename = last_sep + 1），
         *   带子目录的写法会被剥掉前缀 ⇒ 永远命中不了子目录里的文件。
         *   （2026-11-18 实测：LenoSqlite 想把 win/linux/android 分开放，卡在这里。） */
        if (!handle && last_sep && mod_dir[0] != '\0') {
            snprintf(search_path, sizeof(search_path), "%s%s", mod_dir, path);
#ifndef _WIN32
            /* 调用方可能按 Windows 习惯写反斜杠；非 Windows 的分隔符必须是 '/' */
            { char* q; for (q = search_path; *q; q++) if (*q == '\\') *q = '/'; }
#endif
            if (file_exists_utf8(search_path)) {
                handle = load_library_utf8(search_path);
                if (handle) resolved_path = strdup(search_path);
            }
        }

        /* 2b) 当前模块目录/<文件名> */
        if (!handle && mod_dir[0] != '\0') {
            snprintf(search_path, sizeof(search_path), "%s%s", mod_dir, filename);
            if (file_exists_utf8(search_path)) {
                handle = load_library_utf8(search_path);
                if (handle) resolved_path = strdup(search_path);
            }
        }

        /* 2c) 所有已加载模块目录/<文件名>（DLL 与 .leno 同目录，包自包含）
         *   同时支持 <完整相对路径>：模块把库按平台/ABI 分目录存放时，
         *   `win/sqlite3.dll` 这类写法要能在每个候选目录里都试一遍。
         *   为什么不能只靠上面的 2a-2：`mod_dir` 依赖 current_module_frame 的
         *   source_path，而**编译期内联的模块**（典型：`import "X/lib/x.leno"` 后
         *   打进 .lenb）这一项可能为空 ⇒ 2a-2 整段跳过，只剩这里能命中。
         *   2026-11-18 实测就是这条把 LenoSqlite 的 win/linux/android 分目录救回来的。 */
        if (!handle) {
            extern int loaded_modules_get_count(void);
            extern ObjModule* loaded_modules_get(int index);
            int mod_count = loaded_modules_get_count();
            for (int mi = 0; mi < mod_count && !handle; mi++) {
                ObjModule* m = loaded_modules_get(mi);
                if (!m || !m->source_path) continue;
                char mdir[MAX_PATH_LEN];
                extract_dir(m->source_path, mdir, sizeof(mdir));
                /* 跳过与当前模块目录相同的（2a-2 / 2b 已搜索过） */
                if (mod_dir[0] != '\0' && strcmp(mdir, mod_dir) == 0) continue;

                /* 先试带子目录的完整相对路径 */
                if (last_sep) {
                    snprintf(search_path, sizeof(search_path), "%s%s", mdir, path);
#ifndef _WIN32
                    { char* q; for (q = search_path; *q; q++) if (*q == '\\') *q = '/'; }
#endif
                    if (file_exists_utf8(search_path)) {
                        handle = load_library_utf8(search_path);
                        if (handle) resolved_path = strdup(search_path);
                    }
                }
                /* 再试纯文件名 */
                if (!handle) {
                    snprintf(search_path, sizeof(search_path), "%s%s", mdir, filename);
                    if (file_exists_utf8(search_path)) {
                        handle = load_library_utf8(search_path);
                        if (handle) resolved_path = strdup(search_path);
                    }
                }
            }
        }
        }  /* end if (!ffi_packaged) —— 打包态不搜索源码模块目录 */

        /* 2d) 单文件打包的资源释放目录/<文件名>（vm_res_dir() 未打包时为空串 ⇒ 自动跳过） */
        if (!handle) {
            const char* res_dir = vm_res_dir();
            if (res_dir && res_dir[0] != '\0') {
                snprintf(search_path, sizeof(search_path), "%s%s", res_dir, filename);
                if (file_exists_utf8(search_path)) {
                    handle = load_library_utf8(search_path);
                    if (handle) resolved_path = strdup(search_path);
                }
            }
        }

        /* 2e) exe 所在目录/<文件名> */
        if (!handle) {
            char exe_dir[MAX_PATH_LEN];
            get_exe_dir(exe_dir, sizeof(exe_dir));
            if (exe_dir[0] != '\0') {
                snprintf(search_path, sizeof(search_path), "%s%s", exe_dir, filename);
                if (file_exists_utf8(search_path)) {
                    handle = load_library_utf8(search_path);
                    if (handle) resolved_path = strdup(search_path);
                }
            }
        }

        /* 2f) 系统PATH（交给系统加载器处理，传入纯文件名） */
        if (!handle) {
            handle = load_library_utf8(filename);
            if (handle) resolved_path = strdup(filename);
        }
    }

    if (!handle) {
        free(resolved_path);
        char msg[512];
#ifdef _WIN32
        DWORD error = GetLastError();
        snprintf(msg, sizeof(msg), "加载库 '%s' 失败，错误码: %lu（已搜索: 模块目录/bin、模块目录、已导入模块目录、资源目录、exe目录、系统PATH）",
                     path_str->chars, error);
#else
        const char* dl_err = dlerror();
        snprintf(msg, sizeof(msg), "加载库 '%s' 失败: %s（已搜索: 模块目录/bin、模块目录、已导入模块目录、资源目录、exe目录、系统PATH）",
                     path_str->chars, dl_err ? dl_err : "未知错误");
#endif
        native_throw_error(msg);
        return val_null();
    }

    ObjFFILibrary* lib = (ObjFFILibrary*)gc_alloc(sizeof(ObjFFILibrary), OBJ_FFI_LIBRARY);
    if (!lib) {
#ifdef _WIN32
        FreeLibrary((HMODULE)handle);
#else
        dlclose(handle);
#endif
        free(resolved_path);
        native_throw_error("内存不足");
        return val_null();
    }

    lib->path = strdup(resolved_path ? resolved_path : path);
    lib->handle = handle;
    lib->freed = 0;
    memset(lib->func_cache, 0, sizeof(lib->func_cache));
    lib->func_cache_count = 0;
    free(resolved_path);

    return val_obj((Object*)lib);
}

Value ffi_reload_library(const char* path) {
    void* handle = load_library_utf8(path);
    if (!handle) {
        return val_null();
    }

    ObjFFILibrary* lib = (ObjFFILibrary*)gc_alloc(sizeof(ObjFFILibrary), OBJ_FFI_LIBRARY);
    if (!lib) {
#ifdef _WIN32
        FreeLibrary(handle);
#else
        dlclose(handle);
#endif
        return val_null();
    }

    lib->path = strdup(path);
    lib->handle = handle;
    lib->freed = 0;
    memset(lib->func_cache, 0, sizeof(lib->func_cache));
    lib->func_cache_count = 0;

    return val_obj((Object*)lib);
}

/* ffi.dlsym(lib, name) - 显式解析符号地址，返回 Ptr 或 null */
static Value ffi_dlsym_func(int argc, Value* args) {
    (void)argc;
    if (val_is_null(args[0]) || !val_is_obj(args[0])) {
        native_throw_error("dlsym: 库对象为空");
        return val_null();
    }
    ObjFFILibrary* lib = val_as_ffi_lib(args[0]);
    CHECK_LIB_FREED(lib);

    if (!val_is_obj(args[1]) || val_as_obj(args[1])->type != OBJ_STRING) {
        native_throw_error("dlsym: 函数名参数必须是字符串");
        return val_null();
    }
    const char* func_name = ((ObjString*)val_as_obj(args[1]))->chars;

    /* 先查缓存 */
    void* func = ffi_cache_lookup(lib, func_name);
    if (!func) {
#ifdef _WIN32
        func = (void*)GetProcAddress(lib->handle, func_name);
#else
        func = (void*)dlsym(lib->handle, func_name);
#endif
        if (func) ffi_cache_insert(lib, func_name, func);
    }

    if (!func) return val_null();

    ObjFFIPointer* ptr = (ObjFFIPointer*)gc_alloc(sizeof(ObjFFIPointer), OBJ_FFI_POINTER);
    if (!ptr) { native_throw_error("内存不足"); return val_null(); }
    ptr->ptr = func;
    ptr->size = 0;
    ptr->owned = 0;
    ptr->freed = 0;
    ptr->element_type = TYPE_PTR;
    return val_obj((Object*)ptr);
}

/* ==================== FFI 函数调用 ==================== */

/* TypeKind → FFIType 映射（用于 clib 调用时推导 libffi 签名） */
static FFIType typekind_to_ffitype(TypeKind tk) {
    switch (tk) {
        case TYPE_NULL:      return FFI_TYPE_VOID;
        case TYPE_BOOL:      return FFI_TYPE_BOOL;
        case TYPE_I8:        return FFI_TYPE_INT8;
        case TYPE_U8:        return FFI_TYPE_UINT8;
        case TYPE_I16:       return FFI_TYPE_INT16;
        case TYPE_U16:       return FFI_TYPE_UINT16;
        case TYPE_I32:       return FFI_TYPE_INT32;
        case TYPE_U32:       return FFI_TYPE_UINT32;
        case TYPE_I64:       return FFI_TYPE_INT;     /* int64_t */
        case TYPE_U64:       return FFI_TYPE_INT;     /* uint64_t 用 int64_t 传递 */
        case TYPE_F32:       return FFI_TYPE_FLOAT;
        case TYPE_F64:       return FFI_TYPE_DOUBLE;
        case TYPE_FLOAT:     return FFI_TYPE_DOUBLE;
        case TYPE_PTR:       return FFI_TYPE_POINTER;
        case TYPE_PTR_GENERIC: return FFI_TYPE_POINTER;
        case TYPE_STR8:      return FFI_TYPE_POINTER;
        case TYPE_STR16:     return FFI_TYPE_POINTER;
        default:             return FFI_TYPE_INT;
    }
}

/* ffi.call 的核心实现 - ret_type 指定返回值类型
 * 所有 ffi.call/ffi.call_double/ffi.call_void/ffi.call_ptr/ffi.call_bool 共用此函数
 * ret_type_kind: TypeKind 枚举值（clib 路径），-1 表示旧路径（使用 ret_ffitype）
 */
/* 前置声明：ffi_pump_callbacks_func 定义在 callback_dispatch 之后 */
static Value ffi_pump_callbacks_func(int argc, Value* args);

/* 前置声明：跨线程回调编组全局变量，定义在 CallbackRegState 之后
 * g_pending_count 使用 volatile：工作线程在 mutex 内修改它，
 * 主线程在 ffi_call_impl 的自动泵送中无 mutex 读取它。
 * 不加 volatile 时 GCC -O2 可能将读取优化掉，导致主线程永远看不到
 * 工作线程的更新，从而永远不触发泵送 → 程序卡死。 */
static int g_callback_marshal_initialized;
static volatile int g_pending_count;

static Value ffi_call_impl_ex(int argc, Value* args, int ret_type_kind, const int* arg_types, int arg_start, int fixed_args) {
    // 库对象为空检查：避免 null.bl_xxx() 触发 0xC0000005 访问违规崩溃
    // 常见原因：ffi.load 失败返回 null，或 clib 实例未正确持有（如跨模块/模块级变量初始化失败）
    if (val_is_null(args[0]) || !val_is_obj(args[0])) {
        const char* fname = (argc > 1 && val_is_obj(args[1]) && val_as_obj(args[1])->type == OBJ_STRING)
                          ? ((ObjString*)val_as_obj(args[1]))->chars : "?";
        char msg[512];
        snprintf(msg, sizeof(msg),
                 "clib 库对象为空（null），无法调用函数 '%s'。\n"
                 "  可能原因：\n"
                 "  - ffi.load 失败返回了 null（库未找到或加载失败）\n"
                 "  - clib 实例未正确持有（如模块级变量初始化失败、或 clib 被用作 struct 字段/函数返回值）\n"
                 "  建议：用模块级变量持有 ffi.load 的结果，并在调用前用 'if 变量 == null' 检查",
                 fname);
        native_throw_error(msg);
        return val_null();
    }
    ObjFFILibrary* lib = val_as_ffi_lib(args[0]);
    CHECK_LIB_FREED(lib);

    ObjString* name_str = (ObjString*)val_as_obj(args[1]);
    const char* func_name = name_str->chars;

    /* 获取函数地址（先查缓存，未命中再调 OS） */
    void* func = ffi_cache_lookup(lib, func_name);
    if (!func) {
#ifdef _WIN32
        func = (void*)GetProcAddress(lib->handle, func_name);
#else
        func = (void*)dlsym(lib->handle, func_name);
#endif
        if (func) ffi_cache_insert(lib, func_name, func);
    }
    if (!func) {
        char msg[256];
#ifdef _WIN32
        snprintf(msg, sizeof(msg), "在库 '%s' 中找不到函数 '%s'，错误码: %lu",
                 lib->path ? lib->path : "未知", func_name, GetLastError());
#else
        snprintf(msg, sizeof(msg), "在库 '%s' 中找不到函数 '%s': %s",
                 lib->path ? lib->path : "未知", func_name, dlerror());
#endif
        native_throw_error(msg);
        return val_null();
    }

    /* 推导 FFI 返回类型 */
    FFIType ffi_ret_type = typekind_to_ffitype((TypeKind)ret_type_kind);

    /* 构建 FFI 签名和参数 */
    FFISignature sig;
    memset(&sig, 0, sizeof(sig));
    sig.ret_type = ffi_ret_type;
    sig.nargs = argc - arg_start;
    sig.fixed_args = fixed_args;
    if (sig.nargs > FFI_MAX_ARGS) sig.nargs = FFI_MAX_ARGS;

    FFIArg ffi_args[FFI_MAX_ARGS];
    memset(ffi_args, 0, sizeof(ffi_args));

    /* 将 Leno 值转换为 FFI 参数（根据 arg_types 做窄化和类型感知转换） */
    for (int i = 0; i < sig.nargs; i++) {
        Value arg = args[i + arg_start];
        TypeKind param_tk = (arg_types && i < FFI_MAX_ARGS) ? (TypeKind)arg_types[i] : TYPE_UNKNOWN;

        if (val_is_int(arg) || val_is_bigint(arg)) {
            int64_t ival = val_is_int(arg) ? (int64_t)val_as_int(arg) : bigint_to_int64(val_as_bigint(arg));

            /* 参数窄化：根据 clib 声明的参数类型做范围检查和 FFI 签名设置 */
            switch (param_tk) {
                case TYPE_I8:
                    if (ival < INT8_MIN || ival > INT8_MAX) {
                        char msg[128]; snprintf(msg, sizeof(msg), "参数 %d 值 %lld 超出 i8 范围 [-128, 127]", i+1, (long long)ival);
                        native_throw_error(msg); return val_null();
                    }
                    sig.arg_types[i] = FFI_TYPE_INT8; ffi_args[i].type = FFI_TYPE_INT8;
                    ffi_args[i].value.i = (int64_t)(int8_t)ival;
                    break;
                case TYPE_U8:
                    if (ival < 0 || ival > UINT8_MAX) {
                        char msg[128]; snprintf(msg, sizeof(msg), "参数 %d 值 %lld 超出 u8 范围 [0, 255]", i+1, (long long)ival);
                        native_throw_error(msg); return val_null();
                    }
                    sig.arg_types[i] = FFI_TYPE_UINT8; ffi_args[i].type = FFI_TYPE_UINT8;
                    ffi_args[i].value.i = (int64_t)(uint8_t)ival;
                    break;
                case TYPE_I16:
                    if (ival < INT16_MIN || ival > INT16_MAX) {
                        char msg[128]; snprintf(msg, sizeof(msg), "参数 %d 值 %lld 超出 i16 范围 [-32768, 32767]", i+1, (long long)ival);
                        native_throw_error(msg); return val_null();
                    }
                    sig.arg_types[i] = FFI_TYPE_INT16; ffi_args[i].type = FFI_TYPE_INT16;
                    ffi_args[i].value.i = (int64_t)(int16_t)ival;
                    break;
                case TYPE_U16:
                    if (ival < 0 || ival > UINT16_MAX) {
                        char msg[128]; snprintf(msg, sizeof(msg), "参数 %d 值 %lld 超出 u16 范围 [0, 65535]", i+1, (long long)ival);
                        native_throw_error(msg); return val_null();
                    }
                    sig.arg_types[i] = FFI_TYPE_UINT16; ffi_args[i].type = FFI_TYPE_UINT16;
                    ffi_args[i].value.i = (int64_t)(uint16_t)ival;
                    break;
                case TYPE_I32:
                    if (ival < INT32_MIN || ival > INT32_MAX) {
                        char msg[128]; snprintf(msg, sizeof(msg), "参数 %d 值 %lld 超出 i32 范围", i+1, (long long)ival);
                        native_throw_error(msg); return val_null();
                    }
                    sig.arg_types[i] = FFI_TYPE_INT32; ffi_args[i].type = FFI_TYPE_INT32;
                    ffi_args[i].value.i = (int64_t)(int32_t)ival;
                    break;
                case TYPE_U32:
                    if (ival < 0 || (uint64_t)ival > UINT32_MAX) {
                        char msg[128]; snprintf(msg, sizeof(msg), "参数 %d 值 %lld 超出 u32 范围", i+1, (long long)ival);
                        native_throw_error(msg); return val_null();
                    }
                    sig.arg_types[i] = FFI_TYPE_UINT32; ffi_args[i].type = FFI_TYPE_UINT32;
                    ffi_args[i].value.i = (int64_t)(uint32_t)ival;
                    break;
                case TYPE_I64:
                    sig.arg_types[i] = FFI_TYPE_INT; ffi_args[i].type = FFI_TYPE_INT;
                    ffi_args[i].value.i = ival;
                    break;
                case TYPE_U64:
                    if (ival < 0) {
                        char msg[128]; snprintf(msg, sizeof(msg), "参数 %d 负值 %lld 不能传给 u64", i+1, (long long)ival);
                        native_throw_error(msg); return val_null();
                    }
                    sig.arg_types[i] = FFI_TYPE_INT; ffi_args[i].type = FFI_TYPE_INT;
                    ffi_args[i].value.i = ival;
                    break;
                case TYPE_BOOL:
                    sig.arg_types[i] = FFI_TYPE_INT; ffi_args[i].type = FFI_TYPE_INT;
                    ffi_args[i].value.i = ival ? 1 : 0;
                    break;
                default: {
                    /* ---- 声明为浮点的形参收到整数：必须走浮点通道（XMM）----
                     * 否则会被当整数塞进 GPR，而被调方按 ABI 从 XMM 里读它的参数
                     * ⇒ 拿到**陈旧值** ⇒ 静默错值（不报错、不崩，最难查）✗
                     * 为什么会发生：调用方手里可能只留下**裸位型**（例如 double 0.0 的
                     * 位型就是 0x0），单看位型分不出"int 0"与"double 0.0" ⇒ 一旦按整数
                     * 交付给 FFI，被调方就拿不到那个 0.0。
                     * ★ 2026-10-01：旧注释里的另一条后果「① Win64 精确分发的浮点计数
                     *   对不上 ⇒ 直接抛『超过 Win64 精确分发上限』」（飞机大战卡死的触发点）
                     *   已随 Windows 侧改用汇编调用桩而**消失**（那段拦载已删除 ✓）⇒
                     *   这里一旦漏判，就只剩"静默错值"一条路 ⇒ 更要走对通道 ✓
                     * 判据复用 `typekind_to_ffitype`（与返回类型同一处语义来源）。 */
                    FFIType ft = typekind_to_ffitype(param_tk);
                    if (ft == FFI_TYPE_FLOAT || ft == FFI_TYPE_DOUBLE) {
                        sig.arg_types[i] = ft;
                        ffi_args[i].type = ft;
                        if (ft == FFI_TYPE_FLOAT) ffi_args[i].value.f = (float)ival;
                        else                      ffi_args[i].value.d = (double)ival;
                        break;
                    }
                    /* 旧路径或未知类型，默认 FFI_TYPE_INT */
                    sig.arg_types[i] = FFI_TYPE_INT; ffi_args[i].type = FFI_TYPE_INT;
                    ffi_args[i].value.i = ival;
                    break;
                }
            }
        }
        else if (val_is_float(arg)) {
            double dval = val_as_num(arg);
            switch (param_tk) {
        case TYPE_F32:
            sig.arg_types[i] = FFI_TYPE_FLOAT; ffi_args[i].type = FFI_TYPE_FLOAT;
            ffi_args[i].value.f = (float)dval;
            break;
                default:
                    sig.arg_types[i] = FFI_TYPE_DOUBLE; ffi_args[i].type = FFI_TYPE_DOUBLE;
                    ffi_args[i].value.d = dval;
                    break;
            }
        }
        else if (val_is_string(arg)) {
            sig.arg_types[i] = FFI_TYPE_POINTER;
            ffi_args[i].type = FFI_TYPE_POINTER;
            /* clib 声明为 str16 时，自动将 UTF-8 字符串转为 UTF-16 */
            if (arg_types && arg_types[i] == TYPE_STR16) {
#ifdef _WIN32
                wchar_t* wstr = utf8_to_utf16(((ObjString*)val_as_obj(arg))->chars);
                if (wstr) {
                    ffi_args[i].value.p = wstr;
                    ffi_args[i].owned = 1;  /* 标记需要释放 */
                } else {
                    ffi_args[i].value.p = NULL;
                    ffi_args[i].owned = 0;
                }
#else
                /* Linux/macOS: str16 按 UTF-8 传递 */
                ffi_args[i].value.p = ((ObjString*)val_as_obj(arg))->chars;
                ffi_args[i].owned = 0;
#endif
            } else {
                ffi_args[i].value.p = ((ObjString*)val_as_obj(arg))->chars;
                ffi_args[i].owned = 0;
            }
        }
        else if (val_is_ffi_ptr(arg)) {
            ObjFFIPointer* p = val_as_ffi_ptr(arg);
            sig.arg_types[i] = FFI_TYPE_POINTER;
            ffi_args[i].type = FFI_TYPE_POINTER;
            ffi_args[i].value.p = p->freed ? NULL : p->ptr;
        }
        else if (val_is_obj(arg) && val_as_obj(arg)->type == OBJ_FFI_CALLBACK) {
            ObjFFICallback* cb = (ObjFFICallback*)val_as_obj(arg);
            sig.arg_types[i] = FFI_TYPE_POINTER;
            ffi_args[i].type = FFI_TYPE_POINTER;
            ffi_args[i].value.p = cb->trampoline;
        }
        /* 自动转换 cstruct 实例为指针 */
        else if (val_is_cstruct(arg)) {
            ObjCStruct* cstruct = val_as_cstruct(arg);
            sig.arg_types[i] = FFI_TYPE_POINTER;
            ffi_args[i].type = FFI_TYPE_POINTER;
            ffi_args[i].value.p = (cstruct && cstruct->data) ? cstruct->data : NULL;
        }
        else if (val_is_null(arg)) {
            sig.arg_types[i] = FFI_TYPE_POINTER;
            ffi_args[i].type = FFI_TYPE_POINTER;
            ffi_args[i].value.p = NULL;
        }
        else if (val_is_bool(arg)) {
            sig.arg_types[i] = FFI_TYPE_INT;
            ffi_args[i].type = FFI_TYPE_INT;
            ffi_args[i].value.i = val_is_truthy(arg) ? 1 : 0;
        }
        else {
            sig.arg_types[i] = FFI_TYPE_INT;
            ffi_args[i].type = FFI_TYPE_INT;
            ffi_args[i].value.i = 0;
        }
    }

    /* ★ 2026-10-01：删掉了「>4 参数且前 4 位含浮点就抛错」的调用前拦截。
     *
     *   它原本是给 Win64 的"枚举 + 位模式回退"兜底用的：老回退路径把浮点当 int64
     *   塞进整数寄存器，而被调方按 ABI 在 XMM 里等 ⇒ 必然错，所以宁可抛。
     *   现在三个平台都改成"按 ABI 精确分类 + 汇编调用桩"
     *   （leno_ffi_win64.c / leno_ffi_linux.c / leno_ffi_arm64.c ✓）
     *   ⇒ 任意整数/浮点混合组合都正确，这条限制整体不再需要 ✓
     *
     *   ⚠ 顺带修掉一处**本就存在的不一致**：这段拦截没有平台条件，连 Linux 也一起拦了
     *     （实测：`(i32,f32,i32,f32,i32)` 在 Linux 上也报「超过 Win64 精确分发上限」✗）
     *     —— 而 SysV 有 XMM0-7、AAPCS64 有 V0-V7，本不该受限 ✓
     */

    /* 调用函数 */
    FFIValue result = ffi_call(func, &sig, ffi_args);

    /* 立即缓存错误码（在 Leno 内部操作覆盖之前） */
#ifdef _WIN32
    g_last_error = (int64_t)GetLastError();
#else
    g_last_error = (int64_t)errno;
#endif

    /* 释放 str16 自动转换分配的临时 UTF-16 内存 */
    for (int i = 0; i < sig.nargs; i++) {
        if (ffi_args[i].owned && ffi_args[i].value.p) {
            free(ffi_args[i].value.p);
            ffi_args[i].value.p = NULL;
            ffi_args[i].owned = 0;
        }
    }

    /* 自动泵送跨线程回调：每次 clib 调用后检查是否有待处理的回调，
     * 如有则立即在主线程 VM 上执行。零开销（仅 int 比较）当无待处理回调时。
     * 这样用户不需要在事件循环中手动调用 ffi.pump_callbacks()。 */
    if (g_callback_marshal_initialized && g_pending_count > 0) {
        Value dummy;
        ffi_pump_callbacks_func(0, &dummy);
    }

    /* 根据返回类型自动展开（C → Leno 零摩擦） */
    if (ret_type_kind >= 0) {
        /* clib 路径：根据 TypeKind 做精确转换 */
        switch ((TypeKind)ret_type_kind) {
            case TYPE_NULL:   return val_null();  /* void */
            case TYPE_BOOL:   return val_bool(result.i != 0);
            case TYPE_I8:     return val_int_safe((int64_t)(int8_t)result.i);
            case TYPE_U8:     return val_int_safe((int64_t)(uint8_t)result.i);
            case TYPE_I16:    return val_int_safe((int64_t)(int16_t)result.i);
            case TYPE_U16:    return val_int_safe((int64_t)(uint16_t)result.i);
            case TYPE_I32:    return val_int_safe((int64_t)(int32_t)result.i);
            case TYPE_U32:    return val_int_safe((int64_t)(uint32_t)result.i);
            case TYPE_I64:    return val_int_safe(result.i);
            case TYPE_U64: {
                uint64_t uval = (uint64_t)result.i;
                if (uval <= INT64_MAX) return val_int_safe((int64_t)uval);
                return val_bigint_from_uint64(uval);
            }
            case TYPE_F32:    return val_float((double)result.f);
            case TYPE_F64:
            case TYPE_FLOAT:  return val_float(result.d);
            case TYPE_PTR:
            case TYPE_PTR_GENERIC: {
                if (result.p == NULL) return val_null();
                ObjFFIPointer* ret_ptr = (ObjFFIPointer*)gc_alloc(sizeof(ObjFFIPointer), OBJ_FFI_POINTER);
                if (!ret_ptr) { native_throw_error("内存不足"); return val_null(); }
                ret_ptr->ptr = result.p; ret_ptr->size = 0; ret_ptr->owned = 0; ret_ptr->freed = 0;
                ret_ptr->element_type = TYPE_PTR;
                return val_obj((Object*)ret_ptr);
            }
            case TYPE_STR8: {
                /* char* → string 自动转换 */
                if (result.p == NULL) return val_null();
                return val_obj((Object*)str_copy((const char*)result.p, (int)strlen((const char*)result.p)));
            }
            case TYPE_STR16: {
                /* wchar_t* → string 自动转换（UTF-16 → UTF-8） */
                if (result.p == NULL) return val_null();
#ifdef _WIN32
                char* utf8 = utf16_to_utf8((const wchar_t*)result.p);
                if (utf8) {
                    Value ret = val_obj((Object*)str_copy(utf8, (int)strlen(utf8)));
                    free(utf8);
                    return ret;
                }
#endif
                return val_null();
            }
            default:
                return val_int_safe(result.i);
        }
    }

    /* 不会到达这里：ret_type_kind 现在总是 >= 0 */
    return val_int_safe(result.i);
}

static Value ffi_call_impl(int argc, Value* args, int ret_type_kind, const int* arg_types) {
    return ffi_call_impl_ex(argc, args, ret_type_kind, arg_types, 2, -1);
}

static Value ffi_call_variadic_dispatch(int argc, Value* args, int ret_type_kind) {
    if (argc < 3 || !val_is_int(args[2])) {
        native_throw_error("ffi.call_variadic_* 需要第 3 个参数 fixed_args 为非负整数");
        return val_null();
    }
    int fixed_args = (int)val_as_int(args[2]);
    if (fixed_args < 0) {
        native_throw_error("ffi.call_variadic_* 的 fixed_args 不能为负数");
        return val_null();
    }
    return ffi_call_impl_ex(argc, args, ret_type_kind, NULL, 3, fixed_args);
}

/* ffi.call(lib, name, ...) - 调用库中的函数（返回 int） */
static Value ffi_call_func(int argc, Value* args) {
    fprintf(stderr, "[FFI Deprecation] ffi.call() 已弃用，请使用 ffi.call_int() 等明确返回类型的函数。\n");
    return ffi_call_impl(argc, args, TYPE_I32, NULL);
}

/* ffi.call_int(lib, name, ...) - 调用库中的函数（明确返回 int） */
static Value ffi_call_int_func(int argc, Value* args) {
    return ffi_call_impl(argc, args, TYPE_I32, NULL);
}

/* ffi.call_variadic_int(lib, name, fixed_args, ...) - 调用 C 变参函数（Apple ARM64 等平台必需） */
static Value ffi_call_variadic_int_func(int argc, Value* args) {
    return ffi_call_variadic_dispatch(argc, args, TYPE_I32);
}

static Value ffi_call_variadic_double_func(int argc, Value* args) {
    return ffi_call_variadic_dispatch(argc, args, TYPE_F64);
}

static Value ffi_call_variadic_ptr_func(int argc, Value* args) {
    return ffi_call_variadic_dispatch(argc, args, TYPE_PTR);
}

static Value ffi_call_variadic_void_func(int argc, Value* args) {
    return ffi_call_variadic_dispatch(argc, args, TYPE_NULL);
}

/* ffi.call_double(lib, name, ...) - 调用库中的函数（返回 double） */
static Value ffi_call_double_func(int argc, Value* args) {
    return ffi_call_impl(argc, args, TYPE_F64, NULL);
}

/* ffi.call_void(lib, name, ...) - 调用库中的函数（无返回值） */
static Value ffi_call_void_func(int argc, Value* args) {
    return ffi_call_impl(argc, args, TYPE_NULL, NULL);
}

/* ffi.call_ptr(lib, name, ...) - 调用库中的函数（返回指针） */
static Value ffi_call_ptr_func(int argc, Value* args) {
    return ffi_call_impl(argc, args, TYPE_PTR, NULL);
}

/* ffi.call_bool(lib, name, ...) - 调用库中的函数（返回布尔值） */
static Value ffi_call_bool_func(int argc, Value* args) {
    return ffi_call_impl(argc, args, TYPE_BOOL, NULL);
}

/* ffi.last_error() - 获取上次 FFI 调用后的错误码
 * Windows: 返回 GetLastError() 的缓存值
 * Linux:   返回 errno 的缓存值
 * 在每次 ffi.call_xxx 或 clib 调用后立即缓存，避免 Leno 内部操作覆盖
 */
static Value ffi_last_error_func(int argc, Value* args) {
    (void)argc;
    (void)args;
    return val_int_safe(g_last_error);
}

/* ==================== FFI 内存操作函数 ==================== */

/* ffi.malloc(size) - 分配指定大小的内存 */
static Value ffi_malloc_func(int argc, Value* args) {
    (void)argc;
    // ★ 2026-11-16：负数/溢出此前**直接落到 malloc 与 memset**
    //   实测 `ffi.malloc(-1)` ⇒ `(size_t)-1 = SIZE_MAX` ⇒ `malloc(SIZE_MAX + 8)` 回绕成 7 字节、
    //   随后 `memset(ptr, 0, SIZE_MAX)` 写穿整片地址空间 ⇒ 0xC0000005 崩溃（try/catch 接不住）。
    //   参数写错要当场说，别让它变成"野指针崩溃"。
    int64_t req_size = val_as_int(args[0]);
    if (req_size < 0) {
        native_throw_error("malloc: 大小不能为负数");
        return val_null();
    }
    size_t size = (size_t)req_size;

    // 多分配 8 字节放哨兵值，用于 free 时检测堆溢出
    void* ptr = malloc(size + 8);
    if (!ptr) {
        native_throw_error("内存不足");
        return val_null();
    }
    memset(ptr, 0, size);
    // 尾部哨兵: 0xDEADBEEFDEADBEEF，被覆盖说明溢出
    ffi_sentinel_write(ptr, size);

    ObjFFIPointer* ffi_ptr = (ObjFFIPointer*)gc_alloc(sizeof(ObjFFIPointer), OBJ_FFI_POINTER);
    if (!ffi_ptr) {
        free(ptr);
        native_throw_error("内存不足");
        return val_null();
    }

    ffi_ptr->ptr = ptr;
    ffi_ptr->size = size;
    ffi_ptr->owned = 1;
    ffi_ptr->freed = 0;
    ffi_ptr->element_type = TYPE_PTR;

    return val_obj((Object*)ffi_ptr);
}

/* ffi.calloc(count, size) - 分配并清零内存 */
static Value ffi_calloc_func(int argc, Value* args) {
    (void)argc;
    // 同 malloc：负数 / 乘积溢出都要拦住（`calloc(-2, 4)` 与 `calloc(2^32, 2^32)` 都会走到
    // `malloc(total + 8)` + `memset` ⇒ 崩溃 / 写穿）
    int64_t req_count = val_as_int(args[0]);
    int64_t req_elem  = val_as_int(args[1]);
    if (req_count < 0 || req_elem < 0) {
        native_throw_error("calloc: 元素数量与元素大小都不能为负数");
        return val_null();
    }
    if (req_count != 0 && (uint64_t)req_elem > (uint64_t)SIZE_MAX / (uint64_t)req_count) {
        native_throw_error("calloc: 元素数量 × 元素大小 超出可分配上限");
        return val_null();
    }
    size_t count = (size_t)req_count;
    size_t size  = (size_t)req_elem;
    size_t total = count * size;

    void* ptr = malloc(total + 8);
    if (!ptr) {
        native_throw_error("内存不足");
        return val_null();
    }
    memset(ptr, 0, total);
    ffi_sentinel_write(ptr, total);

    ObjFFIPointer* ffi_ptr = (ObjFFIPointer*)gc_alloc(sizeof(ObjFFIPointer), OBJ_FFI_POINTER);
    if (!ffi_ptr) {
        free(ptr);
        native_throw_error("内存不足");
        return val_null();
    }

    ffi_ptr->ptr = ptr;
    ffi_ptr->size = total;
    ffi_ptr->owned = 1;
    ffi_ptr->freed = 0;
    ffi_ptr->element_type = TYPE_PTR;

    return val_obj((Object*)ffi_ptr);
}

/* ffi.realloc(ptr, new_size) - 重新分配内存 */
static Value ffi_realloc_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ffi_ptr = val_as_ffi_ptr(args[0]);

    if (ffi_ptr->freed) {
        native_throw_error("指针已释放");
        return val_null();
    }

    // 同 malloc：负数会经 (size_t) 变成巨大值
    int64_t req_new = val_as_int(args[1]);
    if (req_new < 0) {
        native_throw_error("realloc: 大小不能为负数");
        return val_null();
    }
    size_t new_size = (size_t)req_new;

    void* new_ptr = realloc(ffi_ptr->ptr, new_size + 8);
    if (!new_ptr && new_size > 0) {
        native_throw_error("内存不足");
        return val_null();
    }

    ffi_ptr->ptr = new_ptr;
    ffi_ptr->size = new_size;
    // 重置哨兵
    ffi_sentinel_write(new_ptr, new_size);

    return val_obj((Object*)ffi_ptr);
}

/* ffi.free(x) - 统一释放 FFI 资源（指针/库/回调） */
static Value ffi_free_func(int argc, Value* args) {
    (void)argc;
    if (!val_is_obj(args[0])) return val_null();

    Object* obj = val_as_obj(args[0]);
    switch (obj->type) {
    case OBJ_FFI_POINTER: {
        ObjFFIPointer* ptr = (ObjFFIPointer*)obj;
        if (ptr->freed) return val_null();
        if (ptr->owned && ptr->ptr) {
            // 检查尾部哨兵，检测堆溢出
            //   ⚠ 用 **alloc_size**（真实分配大小）而不是 size —— `ffi.bind_size` 会把
            //   size 改成用户声明的大小，按它定位哨兵会读到缓冲区中间（误报溢出）。
            size_t ssz = ptr->alloc_size ? ptr->alloc_size : ptr->size;
            if (ssz > 0) {
                uint64_t sentinel = ffi_sentinel_read(ptr->ptr, ssz);
                if (sentinel != 0xDEADBEEFDEADBEEFULL) {
                    native_throw_error("堆缓冲区溢出！尾部哨兵被破坏。请用 ffi.assert_size() 检查缓冲区大小");
                    ptr->freed = 1;  // 标记已释放，避免重复检测
                    return val_null();
                }
            }
            free(ptr->ptr);
            ptr->ptr = NULL;
            ptr->size = 0;
            ptr->owned = 0;
            ptr->freed = 1;
        }
        break;
    }
    case OBJ_FFI_LIBRARY: {
        ObjFFILibrary* lib = (ObjFFILibrary*)obj;
        if (lib->freed) return val_null();
        if (lib->handle) {
#ifdef _WIN32
            FreeLibrary((HMODULE)lib->handle);
#else
            dlclose(lib->handle);
#endif
            lib->handle = NULL;
        }
        if (lib->path) {
            free(lib->path);
            lib->path = NULL;
        }
        lib->freed = 1;
        break;
    }
    case OBJ_FFI_CALLBACK: {
        ObjFFICallback* cb = (ObjFFICallback*)obj;
        callback_registry_release_if_owned(cb->callback_id, cb->trampoline);
        if (cb->trampoline) {
            free_executable_memory(cb->trampoline, 256);
            cb->trampoline = NULL;
        }
        if (cb->sig) {
            free(cb->sig);
            cb->sig = NULL;
        }
        cb->callback_id = -1;
        break;
    }
    default:
        break;
    }

    return val_null();
}

/* ffi.sizeof(ptr) - 获取指针指向的内存大小 */
static Value ffi_sizeof_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    /* ⚠ `ptr->size` 是 `size_t`，而 `ffi.malloc` 的长度来自 int48 ⇒ 不能 `val_int((int)…)`
     *   （2026-10-12 修：>2GB 缓冲会给出截断后的错值）⇒ 走 val_int_safe ✓ */
    return val_int_safe((int64_t)ptr->size);
}

/* ffi.assert_size(ptr, min_bytes) - 运行时断言缓冲区足够大
 * 如果 ptr 大小未知(size=0)或不足 min_bytes，抛出明确错误。
 * 用于在调用 clib 函数前验证输出缓冲区，避免堆溢出后崩溃。
 */
static Value ffi_assert_size_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    size_t min_bytes = (size_t)val_as_int(args[1]);

    if (ptr->size == 0) {
        native_throw_error("缓冲区大小未知（非 ffi.malloc/calloc 分配），无法验证");
        return val_null();
    }
    if (ptr->size < min_bytes) {
        char msg[128];
        snprintf(msg, sizeof(msg), "缓冲区溢出！需要 %zu 字节，实际只有 %zu 字节", min_bytes, ptr->size);
        native_throw_error(msg);
        return val_null();
    }
    return val_bool(1);
}

/* ffi.nullptr() - 返回一个空指针值（可用于传参） */
static Value ffi_nullptr_func(int argc, Value* args) {
    (void)argc; (void)args;
    ObjFFIPointer* ffi_ptr = (ObjFFIPointer*)gc_alloc(sizeof(ObjFFIPointer), OBJ_FFI_POINTER);
    if (!ffi_ptr) {
        native_throw_error("内存不足");
        return val_null();
    }
    ffi_ptr->ptr = NULL;
    ffi_ptr->size = 0;
    ffi_ptr->owned = 0;
    ffi_ptr->freed = 0;
    ffi_ptr->element_type = TYPE_PTR;
    return val_obj((Object*)ffi_ptr);
}

/* ffi.ptr_from_int(address) - 从整数地址创建一个指针对象（用于传递 HANDLE/HKEY 等） */
static Value ffi_ptr_from_int_func(int argc, Value* args) {
    (void)argc;
    // 支持 int 和 float 类型的整数值（如 0x80000000）
    int64_t addr;
    if (val_is_int(args[0])) {
        addr = (int64_t)val_as_int(args[0]);
    } else if (val_is_float(args[0])) {
        addr = (int64_t)val_as_num(args[0]);
    } else if (val_is_bigint(args[0])) {
        addr = bigint_to_int64(val_as_bigint(args[0]));
    } else {
        native_throw_error("ptr_from_int 参数必须是数字类型");
        return val_null();
    }
    ObjFFIPointer* ffi_ptr = (ObjFFIPointer*)gc_alloc(sizeof(ObjFFIPointer), OBJ_FFI_POINTER);
    if (!ffi_ptr) {
        native_throw_error("内存不足");
        return val_null();
    }
    ffi_ptr->ptr = (void*)addr;
    ffi_ptr->size = 0;
    ffi_ptr->owned = 0;
    ffi_ptr->freed = 0;
    ffi_ptr->element_type = TYPE_PTR;
    return val_obj((Object*)ffi_ptr);
}

/* ffi.ptr_to_int(ptr) - 将 FFI 指针的地址值转换为整数（用于比较句柄、调试打印等） */
static Value ffi_ptr_to_int_func(int argc, Value* args) {
    (void)argc;
    if (val_is_ffi_ptr(args[0])) {
        ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
        if (ptr->freed) {
            native_throw_error("指针已释放");
            return val_null();
        }
        int64_t addr = (int64_t)(intptr_t)ptr->ptr;
        return val_int_safe(addr);
    } else if (val_is_obj(args[0]) && val_as_obj(args[0])->type == OBJ_FFI_CALLBACK) {
        ObjFFICallback* cb = (ObjFFICallback*)val_as_obj(args[0]);
        int64_t addr = (int64_t)(intptr_t)cb->trampoline;
        return val_int_safe(addr);
    }
    native_throw_error("ptr_to_int 参数必须是 FFI 指针或回调对象");
    return val_null();
}

/* ffi.is_ptr(value) - 检查值是否是 FFI 指针或回调对象
 * 返回: bool - true 如果是 FFIPointer 或 FFICallback 对象，否则 false
 */
static Value ffi_is_ptr_func(int argc, Value* args) {
    (void)argc;
    if (val_is_obj(args[0])) {
        ObjType t = val_as_obj(args[0])->type;
        return val_bool(t == OBJ_FFI_POINTER || t == OBJ_FFI_CALLBACK);
    }
    return val_bool(false);
}

/* ffi.offset(ptr, offset) - 指针偏移，返回新的指针对象
 * 新指针与原指针共享底层内存（非拥有）
 */
static Value ffi_offset_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* src = val_as_ffi_ptr(args[0]);

    if (src->freed || !src->ptr) {
        native_throw_error("空指针引用或指针已释放");
        return val_null();
    }

    int64_t offset = val_as_int(args[1]);

    /* ★ 2026-11-30：负偏移一律拒绝（原实现只对 `owned && size>0` 判
     *   `(size_t)offset >= src->size`；负偏移转 size_t 是巨大数虽会走到这条报错，
     *   但**非 owned** 指针 size==0 ⇒ 完全不查 ⇒ `new_ptr->ptr` 落到 buffer 之前）。 */
    if (offset < 0) {
        native_throw_error("指针偏移越界");
        return val_null();
    }

    /* 边界检查 */
    if (src->owned && src->size > 0) {
        if ((size_t)offset >= src->size) {
            native_throw_error("指针偏移越界");
            return val_null();
        }
    }

    ObjFFIPointer* new_ptr = (ObjFFIPointer*)gc_alloc(sizeof(ObjFFIPointer), OBJ_FFI_POINTER);
    if (!new_ptr) {
        native_throw_error("内存不足");
        return val_null();
    }

    new_ptr->ptr = (char*)src->ptr + offset;
    new_ptr->size = (src->size > (size_t)offset) ? (src->size - offset) : 0;
    new_ptr->owned = 0;  /* 非拥有，由原指针管理生命周期 */
    new_ptr->freed = 0;

    return val_obj((Object*)new_ptr);
}

/* ==================== FFI 读取函数 ==================== */

/* ffi.read_byte(ptr, off) - 读取 uint8 */
static Value ffi_read_byte_func(int argc, Value* args) {
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = parse_offset(argc, args, 1);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(uint8_t));
    return val_int((int)*((uint8_t*)((char*)ptr->ptr + offset)));
}

/* ffi.read_int8(ptr, off) - 读取 int8 */
static Value ffi_read_int8_func(int argc, Value* args) {
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = parse_offset(argc, args, 1);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(int8_t));
    int8_t val;
    memcpy(&val, (char*)ptr->ptr + offset, sizeof(val));
    return val_int((int)val);
}

/* ffi.read_int16(ptr, off) - 读取 int16 */
static Value ffi_read_int16_func(int argc, Value* args) {
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = parse_offset(argc, args, 1);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(int16_t));
    int16_t val;
    memcpy(&val, (char*)ptr->ptr + offset, sizeof(val));
    return val_int((int)val);
}

/* ffi.read_uint16(ptr, off) - 读取 uint16 */
static Value ffi_read_uint16_func(int argc, Value* args) {
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = parse_offset(argc, args, 1);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(uint16_t));
    uint16_t val;
    memcpy(&val, (char*)ptr->ptr + offset, sizeof(val));
    return val_int((int)val);
}

/* ffi.read_int(ptr, off) - 读取 int32 */
static Value ffi_read_int_func(int argc, Value* args) {
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = parse_offset(argc, args, 1);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(int32_t));
    int32_t val;
    memcpy(&val, (char*)ptr->ptr + offset, sizeof(val));
    return val_int((int)val);
}

/* ffi.read_uint(ptr, off) - 读取 uint32
 * 使用 int64_t 保留无符号值（0x80000000 等值不会被解释为负数）
 */
static Value ffi_read_uint_func(int argc, Value* args) {
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = parse_offset(argc, args, 1);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(uint32_t));
    uint32_t val;
    memcpy(&val, (char*)ptr->ptr + offset, sizeof(val));
    return val_int_safe((int64_t)val);
}

/* ffi.read_int64(ptr, off) - 读取 int64
 * 使用 val_int_safe 支持完整的 64 位范围
 */
static Value ffi_read_int64_func(int argc, Value* args) {
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = parse_offset(argc, args, 1);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(int64_t));
    int64_t val;
    memcpy(&val, (char*)ptr->ptr + offset, sizeof(val));
    return val_int_safe(val);
}

/* ffi.read_uint64(ptr, off) - 读取 uint64
 * 使用 val_bigint_from_uint64 保留无符号值（0x8000000000000000 等值显示为正数）
 */
static Value ffi_read_uint64_func(int argc, Value* args) {
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = parse_offset(argc, args, 1);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(uint64_t));
    uint64_t val;
    memcpy(&val, (char*)ptr->ptr + offset, sizeof(val));
    /* ⚠ 判界口径（2026-10-12 统一）：按 **int48/int64** 判，不再按 INT32_MAX ——
     *   修前 `if (val <= INT32_MAX) val_int((int)val); else BigInt` ⇒ 2^32 会变成内部 BigInt，
     *   而 `ffi.read_int64`（同文件 ffi_read_int64_func，走 val_int_safe）同值给 int：
     *   同一个数值两种内部型别（语言层看不出 —— `type()` 一律 "int" ✓ —— 但属无谓的不一致 ✗）。
     *   超 INT64_MAX 才需要 `val_bigint_from_uint64` 保留无符号值 ✓ */
    if (val <= (uint64_t)INT64_MAX) {
        return val_int_safe((int64_t)val);
    }
    return val_bigint_from_uint64(val);
}

/* ffi.read_float(ptr, off) - 读取 float */
static Value ffi_read_float_func(int argc, Value* args) {
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = parse_offset(argc, args, 1);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(float));
    float val;
    memcpy(&val, (char*)ptr->ptr + offset, sizeof(val));
    return val_float((double)val);
}

/* ffi.read_double(ptr, off) - 读取 double */
static Value ffi_read_double_func(int argc, Value* args) {
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = parse_offset(argc, args, 1);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(double));
    double val;
    memcpy(&val, (char*)ptr->ptr + offset, sizeof(val));
    return val_float(val);
}

/* ffi.read_ptr(ptr, off) - 读取指针值 */
static Value ffi_read_ptr_func(int argc, Value* args) {
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = parse_offset(argc, args, 1);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(void*));
    void* val;
    memcpy(&val, (char*)ptr->ptr + offset, sizeof(val));
    if (val == NULL) return val_null();
    ObjFFIPointer* ret_ptr = (ObjFFIPointer*)gc_alloc(sizeof(ObjFFIPointer), OBJ_FFI_POINTER);
    if (!ret_ptr) {
        native_throw_error("内存不足");
        return val_null();
    }
    ret_ptr->ptr = val;
    ret_ptr->size = 0;
    ret_ptr->owned = 0;
    ret_ptr->freed = 0;
    return val_obj((Object*)ret_ptr);
}

/* ffi.read_bool(ptr, off) - 读取布尔值 */
static Value ffi_read_bool_func(int argc, Value* args) {
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = parse_offset(argc, args, 1);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(int));
    int val;
    memcpy(&val, (char*)ptr->ptr + offset, sizeof(val));
    return val_bool(val != 0);
}

/* ffi.read_at(ptr, index) - 根据元素类型按索引读取（Ptr[T] 专用）
 * byte_offset = index * sizeof(T)
 * 要求 ptr 必须有 element_type（即 Ptr[T] 而非裸 Ptr）
 */
static Value ffi_read_at_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t index = val_as_int(args[1]);
    CHECK_NULL_PTR(ptr);

    TypeKind et = ptr->element_type;
    if (et == TYPE_PTR || et == TYPE_ANY || et == TYPE_UNKNOWN) {
        native_throw_error(
            "read_at 需要 Ptr[T] 类型指针（如 Ptr[u32]），当前是**无类型 Ptr** —— "
            "常见于嵌套指针的下标（如 `pp[0]`）或 C 函数返回的裸指针；"
            "请显式标注一次元素类型：`Ptr[u8] x = pp[0]`");
        return val_null();
    }

    /* 根据元素类型计算大小和偏移 */
    size_t elem_size = 0;
    switch (et) {
        case TYPE_U8:    case TYPE_I8:    case TYPE_BOOL:   elem_size = 1; break;
        case TYPE_U16:   case TYPE_I16:                    elem_size = 2; break;
        case TYPE_U32:   case TYPE_I32:   case TYPE_INT:   elem_size = 4; break;
        case TYPE_U64:   case TYPE_I64:                    elem_size = 8; break;
        case TYPE_F32:                                     elem_size = 4; break;
        case TYPE_F64:   case TYPE_FLOAT:                  elem_size = 8; break;
        case TYPE_PTR_GENERIC: case TYPE_PTR: case TYPE_STR8: case TYPE_STR16:
            elem_size = sizeof(void*); break;
        // ★ 2026-11-11（Ptr[cstruct]）：元素是 cstruct ⇒ 大小由定义决定（C 布局）
        case TYPE_CSTRUCT:
            if (!ptr->elem_cdef) {
                native_throw_error(
                    "Ptr[cstruct] 缺少元素类型信息：这一级指针不知道自己指向哪个 cstruct"
                    "（常见于**深度 ≥3 的指针**，如 `ppp[0]` 的结果）—— "
                    "请显式标注一次元素类型：`Ptr[V3] x = ppp[0]`");
                return val_null();
            }
            elem_size = (size_t)ptr->elem_cdef->total_size;
            if (elem_size == 0) {
                native_throw_error("Ptr[cstruct] 的元素类型大小为 0");
                return val_null();
            }
            break;
        // 普通 struct / face / enum 是 **GC 引用**，不是 C 布局 ⇒ 不能当指针元素
        case TYPE_STRUCT: case TYPE_FACE: case TYPE_ENUM:
            native_throw_error(
                "Ptr[普通 struct] 不支持：普通 struct/face/enum 是 GC 引用、不是 C 布局。"
                "要按连续内存访问请改用 cstruct（`cstruct V3 { f32 x f32 y f32 z }` + `Ptr[V3]`）");
            return val_null();
        default:
            native_throw_error("read_at 不支持的元素类型");
            return val_null();
    }

    int64_t offset = index * (int64_t)elem_size;
    CHECK_BOUNDS(ptr, offset, elem_size);

    /* 根据元素类型读取 */
    char* addr = (char*)ptr->ptr + offset;
    switch (et) {
        case TYPE_U8: {
            uint8_t val; memcpy(&val, addr, sizeof(val));
            return val_int((int)val);
        }
        case TYPE_I8: {
            int8_t val; memcpy(&val, addr, sizeof(val));
            return val_int((int)val);
        }
        case TYPE_U16: {
            uint16_t val; memcpy(&val, addr, sizeof(val));
            return val_int((int)val);
        }
        case TYPE_I16: {
            int16_t val; memcpy(&val, addr, sizeof(val));
            return val_int((int)val);
        }
        case TYPE_U32: {
            uint32_t val; memcpy(&val, addr, sizeof(val));
            return val_int_safe((int64_t)val);
        }
        case TYPE_I32: case TYPE_INT: {
            int32_t val; memcpy(&val, addr, sizeof(val));
            return val_int((int)val);
        }
        case TYPE_U64: {
            uint64_t val; memcpy(&val, addr, sizeof(val));
            // 与 read_uint64 / TYPE_I64（下一分支）统一：int64 内走 val_int_safe ✓（见 read_uint64 的说明）
            if (val <= (uint64_t)INT64_MAX) return val_int_safe((int64_t)val);
            return val_bigint_from_uint64(val);
        }
        case TYPE_I64: {
            int64_t val; memcpy(&val, addr, sizeof(val));
            return val_int_safe(val);
        }
        case TYPE_F32: {
            float val; memcpy(&val, addr, sizeof(val));
            return val_float((double)val);
        }
        case TYPE_F64: case TYPE_FLOAT: {
            double val; memcpy(&val, addr, sizeof(val));
            return val_float(val);
        }
        case TYPE_BOOL: {
            int val; memcpy(&val, addr, sizeof(int));
            return val_bool(val != 0);
        }
        case TYPE_PTR_GENERIC: case TYPE_PTR: case TYPE_STR8: case TYPE_STR16: {
            void* val; memcpy(&val, addr, sizeof(void*));
            if (val == NULL) return val_null();
            ObjFFIPointer* ret_ptr = (ObjFFIPointer*)gc_alloc(sizeof(ObjFFIPointer), OBJ_FFI_POINTER);
            if (!ret_ptr) { native_throw_error("内存不足"); return val_null(); }
            ret_ptr->ptr = val;
            ret_ptr->size = 0;
            ret_ptr->owned = 0;
            ret_ptr->freed = 0;
            ret_ptr->element_type = TYPE_PTR;
            ret_ptr->elem_spec = NULL;
            // ★ 2026-11-11（Ptr 设计复查）：**剥一层**规格。
            //   `pp`（Ptr[Ptr[u8]]）的 elem_spec 描述"元素类型"= Ptr[u8]；
            //   读出来的这个指针**本身就是那个 Ptr[u8]** ⇒ 它的元素类型 = spec 的第二层
            //   （u8），若还有更深的就挂在自己的 elem_spec 上。
            //   这一步让 `var x = pp[0]; x[0]` 不依赖任何 codegen 标注就能用。
            // ★ 2026-11-12（Ptr[Ptr[cstruct]]）：内层定义已由 OP_SET_PTR_INNER_CDEF
            //   在 VM 侧解析好（ffi 层没有 chunk，解析不了规格里的常量索引）⇒
            //   读出来的这个指针本身就是 `Ptr[V3]`，直接带上 elem_cdef。
            if (ptr->inner_cdef) {
                // ⚠ 新对象是 **`Ptr[V3]`**（pp 的元素），不是 `Ptr[Ptr[V3]]` ⇒
                //   它的元素类型是 **CSTRUCT**（配 elem_cdef），不是 PTR_GENERIC；
                //   写成 PTR_GENERIC 会让 `auto[0]` 去读 8 字节指针而不是 V3。
                ret_ptr->element_type = TYPE_CSTRUCT;
                ret_ptr->elem_cdef = ptr->inner_cdef;
                return val_obj((Object*)ret_ptr);
            }
            if (ptr->elem_spec) {
                const uint8_t* s = ptr->elem_spec;
                if (s[0] == TYPE_PTR_GENERIC || s[0] == TYPE_ARRAY) {
                    const uint8_t* sub = s + 1;
                    TypeKind sk = (TypeKind)sub[0];
                    int composite = (sk == TYPE_ARRAY || sk == TYPE_DICT ||
                                     sk == TYPE_PTR_GENERIC || sk == TYPE_STRUCT ||
                                     sk == TYPE_FACE || sk == TYPE_ENUM);
                    ret_ptr->element_type = sk;
                    if (composite) {
                        int sz = type_spec_size(sub);
                        if (sz > 0) {
                            uint8_t* copy = (uint8_t*)malloc((size_t)sz);
                            if (copy) {
                                memcpy(copy, sub, (size_t)sz);
                                ret_ptr->elem_spec = copy;
                            }
                        }
                    }
                }
            }
            return val_obj((Object*)ret_ptr);
        }
        // ★ 2026-11-11（Ptr[cstruct]）：返回**非拥有视图**（直接指向那元素内存），
        //   可以继续 `p[0].字段名` 读写。生命周期挂在指针上（owner_ptr）：ffi.free 之后
        //   vm_cstruct_alive 会判定失效 ⇒ 明确报错，不静默读写野内存。
        case TYPE_CSTRUCT: {
            ObjCStruct* view = (ObjCStruct*)gc_alloc(sizeof(ObjCStruct), OBJ_CSTRUCT);
            if (!view) { native_throw_error("内存不足"); return val_null(); }
            view->def = ptr->elem_cdef;
            view->data = (uint8_t*)ptr->ptr + offset;
            view->owns_memory = 0;
            view->owner_ptr = ptr;
            return val_obj((Object*)view);
        }
        default:
            native_throw_error("read_at 不支持的元素类型");
            return val_null();
    }
}

/* Value → uint64 的**原始位模式**（写入 u64 槽用；int / bigint 都吃）
 *   ⚠ 不能走 `bigint_to_int64`：它对 [2^63, 2^64) 的值会**饱和**成 INT64_MAX
 *      （实测 `p[0] = 18446744073709551615`（UINT64_MAX）写进去读回 9223372036854775807）。
 *      u64 要的是**无符号位模式** ⇒ 直接抽 limb（与 ffi.write_uint64 同口径，单一实现）。 */
static uint64_t ffi_value_to_uint64_bits(Value v) {
    if (val_is_int(v)) return (uint64_t)(int64_t)val_as_int(v);
    ObjBigInt* bi = val_as_bigint(v);
    uint64_t value;
    if (bi->limb_count == 0) {
        value = 0;
    } else if (bi->limb_count == 1) {
        value = (uint64_t)bi->limbs[0];
        if (bi->is_negative) value = (uint64_t)(-(int64_t)value);
    } else if (bi->limb_count == 2) {
        value = ((uint64_t)bi->limbs[1] << 32) | (uint64_t)bi->limbs[0];
        if (bi->is_negative) value = (uint64_t)(-(int64_t)value);
    } else {
        value = UINT64_MAX;   // 超出 64 位 ⇒ 按无符号饱和（截断到 64 位全 1）
    }
    return value;
}

/* 写入**整型槽**时的位模式（int / bigint / 浮点都吃）
 *   ⚠ 不能直接 `val_as_int(args[2])`：args[2] 若是 bigint（超出 int48 的值，如 2^47），
 *      `val_as_int` 取的是**对象指针低 48 位** ⇒ 写进去的是指针垃圾
 *      （实测 `Ptr[i32] si; si[0] = 140737488355328` 读回 -1652607792）。
 *   按槽宽度截断由调用方 cast 完成；这里统一给"值的低 64 位两补位模式"。 */
static uint64_t ffi_int_slot_bits(Value v) {
    if (val_is_bigint(v)) return ffi_value_to_uint64_bits(v);
    if (val_is_int(v)) return (uint64_t)(int64_t)val_as_int(v);
    return (uint64_t)(int64_t)val_as_num(v);   // 浮点等：数值截断（保留既有语义）
}

/* ffi.write_at(ptr, index, value) - 根据元素类型按索引写入（Ptr[T] 专用）
 * byte_offset = index * sizeof(T)
 * 要求 ptr 必须有 element_type（即 Ptr[T] 而非裸 Ptr）
 */
static Value ffi_write_at_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t index = val_as_int(args[1]);
    CHECK_NULL_PTR(ptr);

    TypeKind et = ptr->element_type;
    if (et == TYPE_PTR || et == TYPE_ANY || et == TYPE_UNKNOWN) {
        native_throw_error(
            "write_at 需要 Ptr[T] 类型指针（如 Ptr[u32]），当前是**无类型 Ptr** —— "
            "常见于嵌套指针的下标（如 `pp[0]`）或 C 函数返回的裸指针；"
            "请显式标注一次元素类型：`Ptr[u8] x = pp[0]`");
        return val_null();
    }

    /* 根据元素类型计算大小和偏移 */
    size_t elem_size = 0;
    switch (et) {
        case TYPE_U8:    case TYPE_I8:    case TYPE_BOOL:   elem_size = 1; break;
        case TYPE_U16:   case TYPE_I16:                    elem_size = 2; break;
        case TYPE_U32:   case TYPE_I32:   case TYPE_INT:   elem_size = 4; break;
        case TYPE_U64:   case TYPE_I64:                    elem_size = 8; break;
        case TYPE_F32:                                     elem_size = 4; break;
        case TYPE_F64:   case TYPE_FLOAT:                  elem_size = 8; break;
        case TYPE_PTR_GENERIC: case TYPE_PTR: case TYPE_STR8: case TYPE_STR16:
            elem_size = sizeof(void*); break;
        // ★ 2026-11-11（Ptr[cstruct]）：元素是 cstruct ⇒ 大小由定义决定（C 布局）
        case TYPE_CSTRUCT:
            if (!ptr->elem_cdef) {
                native_throw_error(
                    "Ptr[cstruct] 缺少元素类型信息：这一级指针不知道自己指向哪个 cstruct"
                    "（常见于**深度 ≥3 的指针**，如 `ppp[0]` 的结果）—— "
                    "请显式标注一次元素类型：`Ptr[V3] x = ppp[0]`");
                return val_null();
            }
            elem_size = (size_t)ptr->elem_cdef->total_size;
            if (elem_size == 0) {
                native_throw_error("Ptr[cstruct] 的元素类型大小为 0");
                return val_null();
            }
            break;
        // 同 read_at：普通 struct/face/enum 是 GC 引用，不是 C 布局
        case TYPE_STRUCT: case TYPE_FACE: case TYPE_ENUM:
            native_throw_error(
                "Ptr[普通 struct] 不支持：普通 struct/face/enum 是 GC 引用、不是 C 布局。"
                "要按连续内存访问请改用 cstruct（`cstruct V3 { f32 x f32 y f32 z }` + `Ptr[V3]`）");
            return val_null();
        default:
            native_throw_error("write_at 不支持的元素类型");
            return val_null();
    }

    int64_t offset = index * (int64_t)elem_size;
    CHECK_BOUNDS(ptr, offset, elem_size);

    /* 根据元素类型写入 */
    char* addr = (char*)ptr->ptr + offset;
    switch (et) {
        case TYPE_U8: {
            uint8_t val = (uint8_t)ffi_int_slot_bits(args[2]);
            memcpy(addr, &val, sizeof(val)); break;
        }
        case TYPE_I8: {
            int8_t val = (int8_t)(uint8_t)ffi_int_slot_bits(args[2]);
            memcpy(addr, &val, sizeof(val)); break;
        }
        case TYPE_U16: {
            uint16_t val = (uint16_t)ffi_int_slot_bits(args[2]);
            memcpy(addr, &val, sizeof(val)); break;
        }
        case TYPE_I16: {
            int16_t val = (int16_t)(uint16_t)ffi_int_slot_bits(args[2]);
            memcpy(addr, &val, sizeof(val)); break;
        }
        case TYPE_U32: {
            uint32_t val = (uint32_t)ffi_int_slot_bits(args[2]);
            memcpy(addr, &val, sizeof(val)); break;
        }
        case TYPE_I32: case TYPE_INT: {
            int32_t val = (int32_t)(uint32_t)ffi_int_slot_bits(args[2]);
            memcpy(addr, &val, sizeof(val)); break;
        }
        case TYPE_U64: {
            uint64_t val;
            if (val_is_int(args[2])) val = (uint64_t)(int64_t)val_as_int(args[2]);
            else if (val_is_bigint(args[2])) val = ffi_value_to_uint64_bits(args[2]);
            else { native_throw_error("write_at: 需要 int 或 bigint"); return val_null(); }
            memcpy(addr, &val, sizeof(val)); break;
        }
        case TYPE_I64: {
            int64_t val;
            if (val_is_int(args[2])) val = (int64_t)val_as_int(args[2]);
            else if (val_is_bigint(args[2])) val = bigint_to_int64(val_as_bigint(args[2]));
            else { native_throw_error("write_at: 需要 int 或 bigint"); return val_null(); }
            memcpy(addr, &val, sizeof(val)); break;
        }
        case TYPE_F32: {
            float val = (float)val_as_num(args[2]);
            memcpy(addr, &val, sizeof(val)); break;
        }
        case TYPE_F64: case TYPE_FLOAT: {
            double val = val_as_num(args[2]);
            memcpy(addr, &val, sizeof(val)); break;
        }
        case TYPE_BOOL: {
            int val = val_is_truthy(args[2]) ? 1 : 0;
            memcpy(addr, &val, sizeof(int)); break;
        }
        case TYPE_PTR_GENERIC: case TYPE_PTR: case TYPE_STR8: case TYPE_STR16: {
            void* val = NULL;
            if (val_is_ffi_ptr(args[2])) {
                ObjFFIPointer* p = val_as_ffi_ptr(args[2]);
                val = p->freed ? NULL : p->ptr;
            } else if (val_is_null(args[2])) {
                val = NULL;
            }
            memcpy(addr, &val, sizeof(void*)); break;
        }
        // ★ 2026-11-11（Ptr[cstruct]）：整元素拷贝（写入对象本身的 C 布局数据）
        case TYPE_CSTRUCT: {
            Value nv = args[2];
            if (!val_is_obj(nv) || val_as_obj(nv)->type != OBJ_CSTRUCT) {
                native_throw_error("Ptr[cstruct] 的元素赋值需要同类型的 cstruct 值");
                return val_null();
            }
            ObjCStruct* src = (ObjCStruct*)val_as_obj(nv);
            if (!src->data) {
                native_throw_error("源 cstruct 已释放，不能赋值");
                return val_null();
            }
            if (src->def != ptr->elem_cdef) {
                native_throw_error("Ptr[cstruct] 的元素赋值类型不一致");
                return val_null();
            }
            memcpy(addr, src->data, elem_size);
            break;
        }
        default:
            native_throw_error("write_at 不支持的元素类型");
            return val_null();
    }
    return val_null();
}

/* ===== Ptr[T] 下标（`p[i]`）的 VM 入口（2026-11-11，P1）=====
 * 为什么是"薄包装"而不是另写一份分派：`p[i]` 与 `ffi.read_at / write_at` **必须是同一份
 * 语义** —— 元素宽度（element_type → sizeof(T)）、越界口径（owned 指针按 size 判）、
 * 类型装箱/拆箱，三件事任何一处漂移都会变成"同一个下标，read_at 报越界、p[i] 不报"
 * 这种最难查的错。报错文案也一律沿用上面两个实现（native_throw_error）。
 *
 * 调用约定：VM 侧调用后**必须**检查 vm.has_exception，并按 throw_pending_exception
 * 统一转成 VM 异常（与 OP_CALL_NATIVE 那条路径同口径，见 06_call.inc）。
 * 为什么不在 VM 里复制一段 switch：同上 —— 复制一份就等于埋一份"改一处漏三处"。
 */
Value ffi_vm_index_read(Value ptr_val, Value idx_val) {
    Value args[2];
    args[0] = ptr_val;
    args[1] = idx_val;
    return ffi_read_at_func(2, args);
}

Value ffi_vm_index_write(Value ptr_val, Value idx_val, Value val) {
    Value args[3];
    args[0] = ptr_val;
    args[1] = idx_val;
    args[2] = val;
    return ffi_write_at_func(3, args);
}

/* ffi.read_string(ptr, off) - 读取以 null 结尾的字符串 */
static Value ffi_read_string_func(int argc, Value* args) {
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = parse_offset(argc, args, 1);
    CHECK_NULL_PTR(ptr);

    /* ★ 2026-11-30：负偏移一律拒绝（原判据 `(size_t)offset >= size` 对负偏移虽会命中，
     *   但**非 owned** 指针 size==0 ⇒ 完全不查 ⇒ 从 buffer 之前开始扫描）。 */
    if (offset < 0) {
        native_throw_error("读取偏移越界");
        return val_null();
    }

    char* str_ptr = (char*)ptr->ptr + offset;

    /* size 已知（含非 owned，如 cstruct.to_ptr）就确认 offset 在范围内 */
    if (ptr->size > 0 && (size_t)offset >= ptr->size) {
        native_throw_error("读取偏移越界");
        return val_null();
    }

    /* 安全长度检测：size 已知时限制到内存边界，否则默认 4096 */
    size_t max_len = (ptr->size > 0) ? (ptr->size - (size_t)offset) : 4096;
    size_t len = 0;
    while (len < max_len && str_ptr[len] != '\0') len++;

    if (len >= max_len && str_ptr[len] != '\0') {
        native_throw_error("字符串未以 null 结尾或超出安全长度");
        return val_null();
    }

    ObjString* str = str_copy(str_ptr, (int)len);
    return val_obj((Object*)str);
}

/* ffi.read_string_n(ptr, off, len) - 读取指定长度的字符串 */
static Value ffi_read_string_n_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    int64_t len = val_as_int(args[2]);

    CHECK_NULL_PTR(ptr);

    if (len <= 0) {
        native_throw_error("读取长度必须为正整数");
        return val_null();
    }

    CHECK_BOUNDS(ptr, offset, (size_t)len);

    char* str_ptr = (char*)ptr->ptr + offset;
    ObjString* str = str_copy(str_ptr, len);
    return val_obj((Object*)str);
}

/* ==================== FFI 写入函数 ==================== */

/* ffi.write_byte(ptr, off, val) - 写入 uint8 */
static Value ffi_write_byte_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    uint8_t value = (uint8_t)val_as_int(args[2]);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(uint8_t));
    *((uint8_t*)((char*)ptr->ptr + offset)) = value;
    return val_null();
}

/* ffi.write_int8(ptr, off, val) - 写入 int8 */
static Value ffi_write_int8_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    int8_t value = (int8_t)val_as_int(args[2]);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(int8_t));
    *((int8_t*)((char*)ptr->ptr + offset)) = value;
    return val_null();
}

/* ffi.write_int16(ptr, off, val) - 写入 int16 */
static Value ffi_write_int16_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    int16_t value = (int16_t)val_as_int(args[2]);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(int16_t));
    memcpy((char*)ptr->ptr + offset, &value, sizeof(value));
    return val_null();
}

/* ffi.write_uint16(ptr, off, val) - 写入 uint16 */
static Value ffi_write_uint16_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    uint16_t value = (uint16_t)val_as_int(args[2]);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(uint16_t));
    memcpy((char*)ptr->ptr + offset, &value, sizeof(value));
    return val_null();
}

/* ffi.write_int(ptr, off, val) - 写入 int32 */
static Value ffi_write_int_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    int32_t value = (int32_t)val_as_int(args[2]);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(int32_t));
    memcpy((char*)ptr->ptr + offset, &value, sizeof(value));
    return val_null();
}

/* ffi.copy4(dst_ptr, dst_off, src_ptr, src_off) - 高速 4 字节拷贝
 * 一次调用完成 read+write，等价于 write_int(dst, dst_off, read_int(src, src_off))
 * 用于像素密集型场景，减少一半 module call 次数
 */
static Value ffi_copy4_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* dst = val_as_ffi_ptr(args[0]);
    int64_t dst_off = val_as_int(args[1]);
    ObjFFIPointer* src = val_as_ffi_ptr(args[2]);
    int64_t src_off = val_as_int(args[3]);
    CHECK_NULL_PTR(dst);
    CHECK_NULL_PTR(src);
    CHECK_BOUNDS(dst, dst_off, 4);
    CHECK_BOUNDS(src, src_off, 4);
    /* 直接 memcpy 4 字节，一次调用完成读写 */
    memcpy((char*)dst->ptr + dst_off, (char*)src->ptr + src_off, 4);
    return val_null();
}

/* ffi.write_uint(ptr, off, val) - 写入 uint32
 * 支持 int 和 bigint 输入（如 0x80000000 等超过 2^31 的值）
 */
static Value ffi_write_uint_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(uint32_t));

    uint32_t value;
    if (val_is_int(args[2])) {
        value = (uint32_t)(uint64_t)val_as_int(args[2]);
    } else if (val_is_bigint(args[2])) {
        ObjBigInt* bi = val_as_bigint(args[2]);
        uint64_t raw = 0;
        if (bi->limb_count >= 1) raw = (uint64_t)bi->limbs[0];
        if (bi->limb_count >= 2) raw |= (uint64_t)bi->limbs[1] << 32;
        value = (uint32_t)raw;
    } else {
        native_throw_error("write_uint 需要 int 或 bigint 类型的值");
        return val_null();
    }

    memcpy((char*)ptr->ptr + offset, &value, sizeof(value));
    return val_null();
}

/* ffi.write_int64(ptr, off, val) - 写入 int64
 * 支持 int 和 bigint 输入
 */
static Value ffi_write_int64_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(int64_t));
    
    int64_t value;
    if (val_is_int(args[2])) {
        value = (int64_t)val_as_int(args[2]);
    } else if (val_is_bigint(args[2])) {
        value = bigint_to_int64(val_as_bigint(args[2]));
    } else {
        native_throw_error("write_int64 需要 int 或 bigint 类型的值");
        return val_null();
    }
    
    memcpy((char*)ptr->ptr + offset, &value, sizeof(value));
    return val_null();
}

/* ffi.write_uint64(ptr, off, val) - 写入 uint64
 * 支持 int 和 bigint 输入
 * bigint 直接提取位模式（不做溢出饱和处理）
 */
static Value ffi_write_uint64_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(uint64_t));

    uint64_t value;
    if (val_is_int(args[2])) {
        value = (uint64_t)(int64_t)val_as_int(args[2]);
    } else if (val_is_bigint(args[2])) {
        value = ffi_value_to_uint64_bits(args[2]);
    } else {
        native_throw_error("write_uint64 需要 int 或 bigint 类型的值");
        return val_null();
    }

    memcpy((char*)ptr->ptr + offset, &value, sizeof(value));
    return val_null();
}

/* ffi.write_float(ptr, off, val) - 写入 float */
static Value ffi_write_float_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    float value = (float)val_as_num(args[2]);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(float));
    memcpy((char*)ptr->ptr + offset, &value, sizeof(value));
    return val_null();
}

/* ffi.write_double(ptr, off, val) - 写入 double */
static Value ffi_write_double_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    double value = val_as_num(args[2]);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(double));
    memcpy((char*)ptr->ptr + offset, &value, sizeof(value));
    return val_null();
}

/* ffi.write_ptr(ptr, off, value_ptr) - 写入指针值 */
static Value ffi_write_ptr_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);

    void* value = NULL;
    if (val_is_ffi_ptr(args[2])) {
        ObjFFIPointer* src = val_as_ffi_ptr(args[2]);
        value = src->freed ? NULL : src->ptr;
    } else if (val_is_null(args[2])) {
        value = NULL;
    } else if (val_is_int(args[2])) {
        value = (void*)(intptr_t)val_as_int(args[2]);
    }

    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(void*));
    memcpy((char*)ptr->ptr + offset, &value, sizeof(value));
    return val_null();
}

/* ffi.write_bool(ptr, off, val) - 写入 bool（1 字节，0 或 1） */
static Value ffi_write_bool_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    uint8_t value = val_is_truthy(args[2]) ? 1 : 0;
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, sizeof(uint8_t));
    *((uint8_t*)((char*)ptr->ptr + offset)) = value;
    return val_null();
}

/* ffi.write_string(ptr, off, string) - 向指针写入字符串（含末尾 '\0'） */
static Value ffi_write_string_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);

    int64_t offset = val_as_int(args[1]);
    ObjString* str = (ObjString*)val_as_obj(args[2]);

    CHECK_NULL_PTR(ptr);

    /* ★ 2026-11-30：负偏移一律拒绝。原实现只在 `owned && size>0` 时判
     *   `(size_t)offset + str_len > size` —— 而负偏移转 size_t 后是巨大数，
     *   再加 str_len 会**回绕**成小值 ⇒ 检查静默放行、`memcpy` 写到 ptr 之前
     *   （实测 `ffi.write_string(malloc(16), -8, "abcd")` 直接堆损坏崩溃）。
     *   与 CHECK_BOUNDS 同口径：负偏移 = "内存访问越界"。 */
    if (offset < 0) {
        native_throw_error("内存访问越界");
        return val_null();
    }

    size_t str_len = (size_t)str->len + 1;  /* +1 为末尾 '\0' */
    char* dest = (char*)ptr->ptr + offset;

    /* 只要 size 已知（含非 owned，如 cstruct.to_ptr）就查边界 */
    if (ptr->size > 0) {
        if ((size_t)offset >= ptr->size) {
            native_throw_error("内存访问越界");
            return val_null();
        }
        if ((size_t)offset + str_len > ptr->size) {
            /* 截断写入，但保证 null 终止 */
            size_t avail = ptr->size - (size_t)offset;
            memcpy(dest, str->chars, avail - 1);
            dest[avail - 1] = '\0';
            return val_null();
        }
    }

    memcpy(dest, str->chars, str_len);
    return val_null();
}

/* ffi.write_bytes(ptr, off, str) - 批量写入字符串的原始字节（不含 '\0' 终止符） */
static Value ffi_write_bytes_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    ObjString* str = (ObjString*)val_as_obj(args[2]);

    CHECK_NULL_PTR(ptr);

    size_t str_len = (size_t)str->len;
    char* dest = (char*)ptr->ptr + offset;

    CHECK_BOUNDS(ptr, offset, str_len);
    if (str_len > 0)
        memcpy(dest, str->chars, str_len);
    return val_null();
}

/* ffi.read_bytes(ptr, off, len) - 批量读取 len 字节，返回字符串 */
static Value ffi_read_bytes_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    int64_t length = val_as_int(args[2]);

    CHECK_NULL_PTR(ptr);
    if (length < 0) {
        native_throw_error("read_bytes: 长度不能为负数");
        return val_null();
    }

    CHECK_BOUNDS(ptr, offset, (size_t)length);

    char* src = (char*)ptr->ptr + offset;
    ObjString* str = str_copy(src, length);
    return val_obj((Object*)str);
}

/* ffi.compare_bytes(ptr, off, len, str) - 直接把裸内存和字符串的字节内容比较，**零分配、零拷贝**
 *
 * 为什么补它（2026-11-28，内存压力测试的速度瓶颈）：
 *   校验"这块内存是不是这个图案"的写法一直是
 *       `var s = ffi.read_bytes(p, off, n)   // malloc + memcpy 一遍
 *        if s != pat { ... }                 // memcmp 一遍`
 *   ⇒ 同一块数据要读两遍（冷内存里没有任何缓存收益），4GB 区间实测只有 ~2 GB/s；
 *   而调用方**根本不需要那个字符串**，只是要一个"是不是一样"的答案。
 *   本函数直接 memcmp：一遍读数、零分配（同场景实测 ~8 GB/s，见 mem_check_window.leno）。
 *
 * 返回：0 = 完全一致；1 = 内容不同；-1 = 长度不一致（str 的字节数 != len ⇒ 直接判"不同"，
 *       不做逐字节比较 —— 要定位坏字节数目就自己再 read_bytes + 数，那是错误路径，慢无所谓）
 */
static Value ffi_compare_bytes_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    int64_t length = val_as_int(args[2]);

    CHECK_NULL_PTR(ptr);
    if (!val_is_string(args[3])) {
        native_throw_error("compare_bytes: 第 4 个参数必须是字符串");
        return val_null();
    }
    if (length < 0) {
        native_throw_error("compare_bytes: 长度不能为负数");
        return val_null();
    }
    CHECK_BOUNDS(ptr, offset, (size_t)length);

    ObjString* str = (ObjString*)val_as_obj(args[3]);
    if (str->len != length) return val_int(-1);
    if (length == 0) return val_int(0);
    return val_int(memcmp((char*)ptr->ptr + offset, str->chars, (size_t)length) == 0 ? 0 : 1);
}

/* ===== 显式字节序读写函数 ===== */

/* 小端 16 位写入 */
static Value ffi_write_le_i16_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    int16_t val = (int16_t)val_as_int(args[2]);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, 2);
    uint8_t* p = (uint8_t*)ptr->ptr + offset;
    p[0] = (uint8_t)(val & 0xFF);
    p[1] = (uint8_t)((val >> 8) & 0xFF);
    return val_null();
}

/* 大端 16 位写入 */
static Value ffi_write_be_i16_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    int16_t val = (int16_t)val_as_int(args[2]);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, 2);
    uint8_t* p = (uint8_t*)ptr->ptr + offset;
    p[0] = (uint8_t)((val >> 8) & 0xFF);
    p[1] = (uint8_t)(val & 0xFF);
    return val_null();
}

/* 小端 32 位写入 */
static Value ffi_write_le_i32_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    int32_t val = (int32_t)val_as_int(args[2]);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, 4);
    uint8_t* p = (uint8_t*)ptr->ptr + offset;
    p[0] = (uint8_t)(val & 0xFF);
    p[1] = (uint8_t)((val >> 8) & 0xFF);
    p[2] = (uint8_t)((val >> 16) & 0xFF);
    p[3] = (uint8_t)((val >> 24) & 0xFF);
    return val_null();
}

/* 大端 32 位写入 */
static Value ffi_write_be_i32_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = val_as_int(args[1]);
    int32_t val = (int32_t)val_as_int(args[2]);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, 4);
    uint8_t* p = (uint8_t*)ptr->ptr + offset;
    p[0] = (uint8_t)((val >> 24) & 0xFF);
    p[1] = (uint8_t)((val >> 16) & 0xFF);
    p[2] = (uint8_t)((val >> 8) & 0xFF);
    p[3] = (uint8_t)(val & 0xFF);
    return val_null();
}

/* 小端 16 位读取 */
static Value ffi_read_le_i16_func(int argc, Value* args) {
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = parse_offset(argc, args, 1);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, 2);
    uint8_t* p = (uint8_t*)ptr->ptr + offset;
    return val_int((int)(int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)));
}

/* 大端 16 位读取 */
static Value ffi_read_be_i16_func(int argc, Value* args) {
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = parse_offset(argc, args, 1);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, 2);
    uint8_t* p = (uint8_t*)ptr->ptr + offset;
    return val_int((int)(int16_t)((uint16_t)p[1] | ((uint16_t)p[0] << 8)));
}

/* 小端 32 位读取 */
static Value ffi_read_le_i32_func(int argc, Value* args) {
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = parse_offset(argc, args, 1);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, 4);
    uint8_t* p = (uint8_t*)ptr->ptr + offset;
    return val_int((int)(int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                     ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24)));
}

/* 大端 32 位读取 */
static Value ffi_read_be_i32_func(int argc, Value* args) {
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int64_t offset = parse_offset(argc, args, 1);
    CHECK_NULL_PTR(ptr);
    CHECK_BOUNDS(ptr, offset, 4);
    uint8_t* p = (uint8_t*)ptr->ptr + offset;
    return val_int((int)(int32_t)((uint32_t)p[3] | ((uint32_t)p[2] << 8) |
                     ((uint32_t)p[1] << 16) | ((uint32_t)p[0] << 24)));
}

static Value ffi_string_bytes_func(int argc, Value* args) {
    (void)argc;
    ObjString* str = (ObjString*)val_as_obj(args[0]);

    size_t byte_len = (size_t)str->len;
    return val_int((int)byte_len);
}

/* ffi.memcpy(dest, src, size) - 内存拷贝
 * 参数: dest - 目标指针, src - 源指针, size - 拷贝字节数
 * 返回: null
 */
static Value ffi_memcpy_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* dest = val_as_ffi_ptr(args[0]);
    ObjFFIPointer* src = val_as_ffi_ptr(args[1]);
    int64_t size = val_as_int(args[2]);
    
    if (!dest || !src) {
        native_throw_error("memcpy 参数不能为 null");
        return val_null();
    }
    
    if (size < 0) {
        native_throw_error("memcpy 大小不能为负数");
        return val_null();
    }

    CHECK_BOUNDS(dest, 0, (size_t)size);
    CHECK_BOUNDS(src, 0, (size_t)size);
    
    memcpy(dest->ptr, src->ptr, (size_t)size);
    return val_null();
}

/* ffi.memset(ptr, value, size) - 内存填充
 * 参数: ptr - 目标指针, value - 填充值(0-255), size - 填充字节数
 * 返回: null
 */
static Value ffi_memset_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    int value = val_as_int(args[1]);
    int64_t size = val_as_int(args[2]);

    CHECK_NULL_PTR(ptr);

    if (size < 0) {
        native_throw_error("memset 大小不能为负数");
        return val_null();
    }

    CHECK_BOUNDS(ptr, 0, (size_t)size);

    memset(ptr->ptr, value, (size_t)size);
    return val_null();
}

/* ---- UTF-16 转换的 POSIX 侧可移植实现（不依赖 wchar_t）----
 * Windows 的 wchar_t 是 2 字节 UTF-16，而 POSIX 的 wchar_t 是 4 字节（UTF-32）
 * ⇒ 与 kernel32 的 W 版 API 配套的转换**不能**照搬 wchar_t 版本：这里按 UTF-16 码元
 * （uint16_t）实现，代理对（surrogate pair）成对处理。
 *
 * ★ 为什么 POSIX 也必须提供这两个函数（2026-10-01）：LenoWin32 这类 Windows 专用模块
 *   在**被 import 时会被整份编译**（平台判断只影响运行期分支，不影响编译）⇒ 只要它们
 *   引用了 `ffi.utf16_to_utf8`，非 Windows 平台就必须能解析到，否则整个模块编译不过：
 *   实测 assert/test_lenosys.leno（Sys.leno 无条件 import ./sys_win.leno）与
 *   assert/test_sdl_capture.leno（直接 import "Win32"）都因此报
 *   「未找到模块方法: ffi.utf16_to_utf8」✗
 */
#ifndef _WIN32
/* UTF-8 → UTF-16（含结尾 NUL）；失败返回 NULL。返回块用 free() 释放 */
static uint16_t* leno_utf8_to_utf16(const char* s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    uint16_t* out = (uint16_t*)malloc((n + 1) * sizeof(uint16_t));
    if (!out) return NULL;
    size_t w = 0;
    for (size_t i = 0; i < n; ) {
        unsigned char c = (unsigned char)s[i];
        uint32_t cp;
        int extra;
        if (c < 0x80)              { cp = c;        extra = 0; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
        else { free(out); return NULL; }                    /* 非法起始字节 */
        if (i + (size_t)extra >= n) { free(out); return NULL; }  /* 截断序列 */
        for (int k = 1; k <= extra; k++) {
            unsigned char cc = (unsigned char)s[i + (size_t)k];
            if ((cc & 0xC0) != 0x80) { free(out); return NULL; }
            cp = (cp << 6) | (uint32_t)(cc & 0x3F);
        }
        i += (size_t)extra + 1;
        if (cp <= 0xFFFF) {
            if (cp >= 0xD800 && cp <= 0xDFFF) { free(out); return NULL; }  /* 落在代理区 */
            out[w++] = (uint16_t)cp;
        } else if (cp <= 0x10FFFF) {
            cp -= 0x10000;
            out[w++] = (uint16_t)(0xD800 + (cp >> 10));
            out[w++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
        } else { free(out); return NULL; }
    }
    out[w] = 0;
    return out;
}

/* UTF-16（含结尾 NUL）→ UTF-8；失败返回 NULL。返回块用 free() 释放 */
static char* leno_utf16_to_utf8(const uint16_t* w) {
    if (!w) return NULL;
    size_t cap = 64, len = 0;
    char* out = (char*)malloc(cap);
    if (!out) return NULL;
    for (size_t i = 0; w[i] != 0; i++) {
        uint32_t cp = w[i];
        if (cp >= 0xD800 && cp <= 0xDBFF) {                 /* 高代理 ⇒ 必须配低代理 */
            uint16_t lo = w[i + 1];
            if (lo < 0xDC00 || lo > 0xDFFF) { free(out); return NULL; }
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            i++;
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) { free(out); return NULL; }  /* 孤立低代理 */
        char b[4];
        int n;
        if (cp < 0x80)         { b[0] = (char)cp; n = 1; }
        else if (cp < 0x800)   { b[0] = (char)(0xC0 | (cp >> 6));  b[1] = (char)(0x80 | (cp & 0x3F)); n = 2; }
        else if (cp < 0x10000) { b[0] = (char)(0xE0 | (cp >> 12)); b[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); b[2] = (char)(0x80 | (cp & 0x3F)); n = 3; }
        else                   { b[0] = (char)(0xF0 | (cp >> 18)); b[1] = (char)(0x80 | ((cp >> 12) & 0x3F)); b[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); b[3] = (char)(0x80 | (cp & 0x3F)); n = 4; }
        if (len + (size_t)n + 1 > cap) {
            cap = (len + (size_t)n + 1) * 2;
            char* nw = (char*)realloc(out, cap);
            if (!nw) { free(out); return NULL; }
            out = nw;
        }
        memcpy(out + len, b, (size_t)n);
        len += (size_t)n;
    }
    out[len] = '\0';
    return out;
}
#endif /* !_WIN32 */

/* ffi.utf8_to_utf16(str) - 将 UTF-8 字符串转换为 UTF-16（跨平台：
 *   Windows 走 platform.h 的 wchar_t(=UTF-16) 版本，POSIX 走上面的 uint16_t 版本）
 * 返回: FFI 指针对象，包含 UTF-16 编码的宽字符数据
 * 使用完后需要用 ffi.free() 释放
 */
static Value ffi_utf8_to_utf16_func(int argc, Value* args) {
    (void)argc;
    ObjString* str = (ObjString*)val_as_obj(args[0]);

    // Windows：platform.h 的 wchar_t(=UTF-16) 转换；POSIX：本地 uint16_t 实现
#ifdef _WIN32
    wchar_t* wstr = utf8_to_utf16(str->chars);
#else
    uint16_t* wstr = leno_utf8_to_utf16(str->chars);
#endif
    if (!wstr) {
        native_throw_error("UTF-8 到 UTF-16 转换失败");
        return val_null();
    }
    
    // 计算宽字符长度（包含 null 终止符）
#ifdef _WIN32
    size_t wlen = wcslen(wstr) + 1;
    size_t byte_size = wlen * sizeof(wchar_t);
#else
    size_t wlen = 0;
    while (wstr[wlen] != 0) wlen++;
    wlen += 1;                                    /* 含结尾 NUL，与 Windows 侧同口径 */
    size_t byte_size = wlen * sizeof(uint16_t);
#endif
    
    // 重新分配内存，加上 8 字节哨兵（与 ffi.malloc 一致，用于 ffi.free 溢出检测）
    void* buf = malloc(byte_size + 8);
    if (!buf) {
        free(wstr);
        native_throw_error("内存分配失败");
        return val_null();
    }
    memcpy(buf, wstr, byte_size);
    ffi_sentinel_write(buf, byte_size);
    free(wstr);
    
    // 使用 GC 分配 ObjFFIPointer
    ObjFFIPointer* ptr = (ObjFFIPointer*)gc_alloc(sizeof(ObjFFIPointer), OBJ_FFI_POINTER);
    if (!ptr) {
        free(buf);
        native_throw_error("内存分配失败");
        return val_null();
    }
    
    ptr->ptr = buf;
    ptr->size = byte_size;
    ptr->owned = 1;   // 标记为 owned，ffi.free 时会释放
    ptr->freed = 0;
    
    return val_obj((Object*)ptr);
}

/* ffi.utf16_to_utf8(ptr) - 将 UTF-16 宽字符指针转换为 UTF-8 字符串 (Windows)
 * 参数: FFI 指针，指向以 null 结尾的 UTF-16 宽字符数据
 * 返回: UTF-8 编码的字符串
 */
static Value ffi_utf16_to_utf8_func(int argc, Value* args) {
    (void)argc;
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    CHECK_NULL_PTR(ptr);
    
    // Windows：platform.h 的 wchar_t(=UTF-16) 转换；POSIX：本地 uint16_t 实现
#ifdef _WIN32
    char* str = utf16_to_utf8((wchar_t*)ptr->ptr);
#else
    char* str = leno_utf16_to_utf8((const uint16_t*)ptr->ptr);
#endif
    if (!str) {
        native_throw_error("UTF-16 到 UTF-8 转换失败");
        return val_null();
    }
    
    ObjString* result = str_new(str, strlen(str));
    free(str);
    return val_obj((Object*)result);
}

/* ffi.alloc(type_name, value) - 分配指定类型的内存并初始化
 * 简化语法：ffi.alloc("int", 42) 等价于 ffi.malloc(4) + ffi.write_int(ptr, 0, 42)
 * value 可选，不传则清零初始化
 */
static Value ffi_new_func(int argc, Value* args) {
    const char* name = ((ObjString*)val_as_obj(args[0]))->chars;

    /* 获取类型大小 */
    size_t size = 0;
    int type_kind = 0;  /* 0=other, 1=int, 2=uint, 3=float, 4=ptr, 5=bool, 6=int8, 7=uint8, 8=int16, 9=uint16, 10=int64, 11=uint64 */

    if (strcmp(name, "int8")    == 0) { size = 1; type_kind = 6; }
    else if (strcmp(name, "uint8")   == 0 || strcmp(name, "byte") == 0) { size = 1; type_kind = 7; }
    else if (strcmp(name, "int16")   == 0) { size = 2; type_kind = 8; }
    else if (strcmp(name, "uint16")  == 0) { size = 2; type_kind = 9; }
    else if (strcmp(name, "int")     == 0 || strcmp(name, "int32") == 0) { size = 4; type_kind = 1; }
    else if (strcmp(name, "uint32")  == 0) { size = 4; type_kind = 2; }
    else if (strcmp(name, "int64")   == 0) { size = 8; type_kind = 10; }
    else if (strcmp(name, "uint64")  == 0) { size = 8; type_kind = 11; }
    else if (strcmp(name, "float")   == 0) { size = 4; type_kind = 3; }
    else if (strcmp(name, "double")  == 0) { size = 8; type_kind = 3; }
    else if (strcmp(name, "pointer") == 0 || strcmp(name, "ptr") == 0) { size = sizeof(void*); type_kind = 4; }
    else if (strcmp(name, "bool")    == 0) { size = sizeof(int); type_kind = 5; }
    else if (strcmp(name, "long")    == 0) { size = sizeof(long); type_kind = 1; }
    else if (strcmp(name, "size_t")  == 0) { size = sizeof(size_t); type_kind = 2; }
    else {
        char msg[128];
        snprintf(msg, sizeof(msg), "ffi.alloc 不支持的类型: '%s'", name);
        native_throw_error(msg);
        return val_null();
    }

    /* 分配内存 +8 哨兵 */
    void* ptr = malloc(size + 8);
    if (!ptr) {
        native_throw_error("内存不足");
        return val_null();
    }
    memset(ptr, 0, size);
    ffi_sentinel_write(ptr, size);

    /* 如果提供了初始值，写入 */
    if (argc >= 2 && !val_is_null(args[1])) {
        Value val = args[1];
        switch (type_kind) {
            case 6: { /* int8 */
                int8_t v = (int8_t)val_as_int(val);
                memcpy(ptr, &v, sizeof(v));
                break;
            }
            case 7: { /* uint8 */
                uint8_t v = (uint8_t)val_as_int(val);
                memcpy(ptr, &v, sizeof(v));
                break;
            }
            case 8: { /* int16 */
                int16_t v = (int16_t)val_as_int(val);
                memcpy(ptr, &v, sizeof(v));
                break;
            }
            case 9: { /* uint16 */
                uint16_t v = (uint16_t)val_as_int(val);
                memcpy(ptr, &v, sizeof(v));
                break;
            }
            case 1: { /* int32 */
                int32_t v;
                if (val_is_int(val)) {
                    v = (int32_t)val_as_int(val);
                } else if (val_is_bigint(val)) {
                    v = (int32_t)bigint_to_int64(val_as_bigint(val));
                } else {
                    v = 0;
                }
                memcpy(ptr, &v, sizeof(v));
                break;
            }
            case 2: { /* uint32 */
                uint32_t v;
                if (val_is_int(val)) {
                    v = (uint32_t)(uint64_t)val_as_int(val);
                } else if (val_is_bigint(val)) {
                    v = (uint32_t)bigint_to_int64(val_as_bigint(val));
                } else {
                    v = 0;
                }
                memcpy(ptr, &v, sizeof(v));
                break;
            }
            case 10: { /* int64 */
                int64_t v;
                if (val_is_int(val)) {
                    v = (int64_t)val_as_int(val);
                } else if (val_is_bigint(val)) {
                    v = bigint_to_int64(val_as_bigint(val));
                } else {
                    v = 0;
                }
                memcpy(ptr, &v, sizeof(v));
                break;
            }
            case 11: { /* uint64 */
                uint64_t v;
                if (val_is_int(val)) {
                    v = (uint64_t)(int64_t)val_as_int(val);
                } else if (val_is_bigint(val)) {
                    ObjBigInt* bi = val_as_bigint(val);
                    if (bi->limb_count == 0) v = 0;
                    else if (bi->limb_count == 1) v = (uint64_t)bi->limbs[0];
                    else if (bi->limb_count >= 2) v = ((uint64_t)bi->limbs[1] << 32) | (uint64_t)bi->limbs[0];
                    else v = 0;
                } else {
                    v = 0;
                }
                memcpy(ptr, &v, sizeof(v));
                break;
            }
            case 3: { /* float/double */
                if (strcmp(name, "float") == 0) {
                    float v = (float)val_as_num(val);
                    memcpy(ptr, &v, sizeof(v));
                } else {
                    double v = val_as_num(val);
                    memcpy(ptr, &v, sizeof(v));
                }
                break;
            }
            case 4: { /* pointer */
                void* v = NULL;
                if (val_is_ffi_ptr(val)) {
                    ObjFFIPointer* p = val_as_ffi_ptr(val);
                    v = p->freed ? NULL : p->ptr;
                } else if (val_is_null(val)) {
                    v = NULL;
                } else if (val_is_int(val)) {
                    v = (void*)(intptr_t)val_as_int(val);
                }
                memcpy(ptr, &v, sizeof(v));
                break;
            }
            case 5: { /* bool */
                int v = val_is_truthy(val) ? 1 : 0;
                memcpy(ptr, &v, sizeof(v));
                break;
            }
        }
    }

    /* 创建 FFI 指针对象 */
    ObjFFIPointer* ffi_ptr = (ObjFFIPointer*)gc_alloc(sizeof(ObjFFIPointer), OBJ_FFI_POINTER);
    if (!ffi_ptr) {
        free(ptr);
        native_throw_error("内存不足");
        return val_null();
    }
    ffi_ptr->ptr = ptr;
    ffi_ptr->size = size;
    ffi_ptr->owned = 1;
    ffi_ptr->freed = 0;
    ffi_ptr->element_type = TYPE_PTR;

    return val_obj((Object*)ffi_ptr);
}

/* ==================== 类型信息函数 ==================== */

/* ffi.sizeof_type(type_name) - 获取 C 类型的大小（字节） */
static Value ffi_sizeof_type_func(int argc, Value* args) {
    (void)argc;
    const char* name = ((ObjString*)val_as_obj(args[0]))->chars;

    if (strcmp(name, "void")    == 0) return val_int(0);
    if (strcmp(name, "bool")    == 0) return val_int(sizeof(int));
    if (strcmp(name, "int8")    == 0) return val_int(1);
    if (strcmp(name, "uint8")   == 0) return val_int(1);
    if (strcmp(name, "byte")    == 0) return val_int(1);
    if (strcmp(name, "int16")   == 0) return val_int(2);
    if (strcmp(name, "uint16")  == 0) return val_int(2);
    if (strcmp(name, "short")   == 0) return val_int(2);
    if (strcmp(name, "int")     == 0) return val_int(4);
    if (strcmp(name, "int32")   == 0) return val_int(4);
    if (strcmp(name, "uint32")  == 0) return val_int(4);
    if (strcmp(name, "int64")   == 0) return val_int(8);
    if (strcmp(name, "uint64")  == 0) return val_int(8);
    if (strcmp(name, "long")    == 0) return val_int(sizeof(long));
    if (strcmp(name, "float")   == 0) return val_int(4);
    if (strcmp(name, "double")  == 0) return val_int(8);
    if (strcmp(name, "pointer") == 0) return val_int(sizeof(void*));
    if (strcmp(name, "ptr")     == 0) return val_int(sizeof(void*));
    if (strcmp(name, "size_t")  == 0) return val_int(sizeof(size_t));

    char msg[128];
    snprintf(msg, sizeof(msg), "未知类型: '%s'", name);
    native_throw_error(msg);
    return val_null();
}

/* ffi.alignof(type_name) - 获取 C 类型的对齐要求 */
static Value ffi_alignof_func(int argc, Value* args) {
    (void)argc;
    const char* name = ((ObjString*)val_as_obj(args[0]))->chars;

    /* 使用偏移技巧计算对齐值 */
    #define ALIGNOF(type) ((size_t)&((struct { char c; type d; }*)0)->d)

    if (strcmp(name, "int8")   == 0 || strcmp(name, "uint8") == 0 || strcmp(name, "byte") == 0) return val_int((int)ALIGNOF(int8_t));
    if (strcmp(name, "int16")  == 0 || strcmp(name, "uint16") == 0 || strcmp(name, "short") == 0) return val_int((int)ALIGNOF(int16_t));
    if (strcmp(name, "int")    == 0 || strcmp(name, "int32") == 0 || strcmp(name, "uint32") == 0) return val_int((int)ALIGNOF(int32_t));
    if (strcmp(name, "int64")  == 0 || strcmp(name, "uint64") == 0) return val_int((int)ALIGNOF(int64_t));
    if (strcmp(name, "float")  == 0) return val_int((int)ALIGNOF(float));
    if (strcmp(name, "double") == 0) return val_int((int)ALIGNOF(double));
    if (strcmp(name, "pointer") == 0 || strcmp(name, "ptr") == 0) return val_int((int)ALIGNOF(void*));

    char msg[128];
    snprintf(msg, sizeof(msg), "未知类型: '%s'", name);
    native_throw_error(msg);
    return val_null();

    #undef ALIGNOF
}

/* ==================== FFI 回调机制 ==================== */

typedef struct {
    int64_t int_args[8];    // Windows: RCX,RDX,R8,R9; Linux: RDI-R9; ARM64: X0-X7
    double float_args[8];   // Windows: XMM0-XMM3; Linux/macOS: XMM0-XMM7; ARM64: V0-V7
} CallbackRegState;

/* 全局变量用于传递浮点返回值 */
static double g_callback_float_result = 0.0;

/* ===== 跨线程回调编组（marshalling） ===== */
/* 当 C 库在工作线程触发 FFI 回调时（如 SDL3 对话框），Leno VM 不可跨线程重入。
 * 此机制将回调参数打包到线程安全队列，阻塞工作线程等待，
 * 由主线程通过 ffi.pump_callbacks() 取出并在主线程 VM 上执行回调，
 * 完成后唤醒工作线程放行。
 */
#define MAX_PENDING_CALLBACKS 64

typedef struct {
    int cb_id;                    /* 回调 ID */
    CallbackRegState regs;        /* 寄存器参数快照 */
    FFIValue result;              /* 主线程执行后的返回值 */
    double float_result;          /* 浮点返回值 */
    int completed;                /* 主线程是否已执行完（0=等待，1=完成） */
    int in_use;                   /* 槽位是否被占用（0=空闲，1=占用） */
    int processing;               /* 正在主线程执行中（防止重入） */
} PendingCallback;

static PendingCallback g_pending_queue[MAX_PENDING_CALLBACKS];
/* g_pending_count 和 g_callback_marshal_initialized 前置声明在 ffi_call_impl 之前 */

static PlatformMutex g_pending_mutex;      /* 队列互斥锁（非递归！） */
static PlatformCondVar g_pending_cond;     /* 队列有新项/有空位条件变量 */
static PlatformCondVar g_complete_cond;    /* 单项完成条件变量 */
/* g_callback_marshal_initialized 前置声明在 ffi_call_impl 之前 */

/* 记录主线程 ID（在 ffi_callback_marshal_init 中由主线程设置） */
static PlatformThreadID g_main_thread_id;
static int g_main_thread_id_set = 0;

/* 泵送重入标志：防止 ffi_pump_callbacks_func 在回调执行期间被
 * 嵌套的 ffi_call_impl 自动泵送再次调用。虽然 processing 标志已能
 * 防止同一回调被重入执行，但此标志可完全跳过不必要的 mutex 操作。 */
static volatile int g_pump_in_progress = 0;

static void ffi_callback_marshal_init(void) {
    if (g_callback_marshal_initialized) return;
    platform_mutex_init(&g_pending_mutex);
    platform_cond_init(&g_pending_cond);
    platform_cond_init(&g_complete_cond);
    /* 回调槽位锁：在主线程、任何线程启动之前初始化（ffi_init_module 由主线程调用） */
    platform_mutex_init(&g_callback_mutex);
    g_callback_mutex_ready = 1;
    g_pending_count = 0;
    memset(g_pending_queue, 0, sizeof(g_pending_queue));
    /* 在主线程初始化时记录主线程 ID（ffi_init_module 由主线程调用） */
    g_main_thread_id = platform_thread_self();
    g_main_thread_id_set = 1;
    g_callback_marshal_initialized = 1;
}

/* ===== 同线程直接执行回调（原有逻辑） ===== */
static FFIValue callback_dispatch_direct(int cb_id, CallbackRegState* regs) {
    FFIValue result = {0};
    if (cb_id < 0 || cb_id >= MAX_FFI_CALLBACKS || !g_callback_registry[cb_id].active) {
        return result;
    }

    FFICallbackEntry* entry = &g_callback_registry[cb_id];
    FFISignature* sig = entry->sig;
    int total = sig->nargs > FFI_MAX_ARGS ? FFI_MAX_ARGS : sig->nargs;

    FFIArg ffi_args[FFI_MAX_ARGS];
    memset(ffi_args, 0, sizeof(ffi_args));

    // 参数提取：根据平台不同，寄存器映射不同
    // Windows:  int_args[0]=RCX, [1]=RDX, [2]=R8, [3]=R9; float_args[0-3]=XMM0-XMM3
    // Linux:    int_args[0]=RDI, [1]=RSI, [2]=RDX, [3]=RCX, [4]=R8, [5]=R9; float_args[0-7]=XMM0-XMM7
    // ARM64:    int_args[0-7]=X0-X7; float_args[0-7]=V0-V7
    int int_idx = 0, float_idx = 0;
    for (int i = 0; i < total; i++) {
        FFIType atype = sig->arg_types[i];
        ffi_args[i].type = atype;
        if (atype == FFI_TYPE_DOUBLE || atype == FFI_TYPE_FLOAT) {
            // Windows 支持 4 个浮点寄存器，Linux/macOS/ARM64 支持 8 个
            int max_float_regs = 4;
            #ifndef _WIN32
            max_float_regs = 8;
            #endif
            if (float_idx < max_float_regs)
                ffi_args[i].value.d = regs->float_args[float_idx++];
            else
                ffi_args[i].value.d = 0.0;
        } else {
            // Windows 支持 4 个整数寄存器，Linux 支持 6 个，ARM64 支持 8 个
            int max_int_regs = 4;
            #ifndef _WIN32
            #if defined(__arm64__) || defined(__aarch64__)
            max_int_regs = 8;
            #else
            max_int_regs = 6;
            #endif
            #endif
            if (int_idx < max_int_regs)
                ffi_args[i].value.i = regs->int_args[int_idx++];
            else
                ffi_args[i].value.i = 0;
        }
    }

    VM* vm_ptr = current_exec_vm;
    if (!vm_ptr) vm_ptr = &vm;
    if (!vm_initialized) return result;

    int saved_sp = vm_ptr->sp;

    // 先推送参数（按照 Leno 调用约定，参数在函数值之前）
    for (int i = 0; i < total; i++) {
        Value leno_arg;
        switch (ffi_args[i].type) {
            case FFI_TYPE_INT:
            case FFI_TYPE_INT8:
            case FFI_TYPE_INT16:
            case FFI_TYPE_INT32:
            case FFI_TYPE_UINT8:
            case FFI_TYPE_UINT16:
            case FFI_TYPE_UINT32:
            case FFI_TYPE_BOOL:
                /* ⚠⚠ 这里**不能**写 `val_int((int)ffi_args[i].value.i)`：
                 *   `(int)` 是 32 位 ⇒ 回调的 64 位实参被**截断成低 32 位** ✗
                 *   （指针类实参最致命）。实测（2026-10-12，Trae签到 的托盘窗口过程）：
                 *     ffi.callback 收到 lp=0x1234567890ABCDEF，回调里读到的却是
                 *     0xFFFFFFFF90ABCDEF（低 32 位符号扩展）✓
                 *   ⇒ 站在 SDL 前的那层子类化窗口过程（sdl_tray.leno 的 _trayWndProc）
                 *     把**截断后的 lParam** 转交回 SDL ⇒ 系统托盘窗口收到
                 *     WM_SETTINGCHANGE 时，SDL 拿 lParam 当字符串比较（SDL_wcscmp）
                 *     ⇒ 0xC0000005 崩在 SDL3.dll（本机 10-03~10-11 共 5 次，
                 *     现场 RCX=0x3C1FA238 正是栈地址 0x0000005C_3C1FA238 的低 32 位 ✓）。
                 *   注意"只是偶尔崩"：只有当指针高于 4GB（如落在**线程栈**上的封送缓冲）
                 *   时截断才会把它变成不可读地址；低地址堆上的封送缓冲被截断后值不变 ⇒ 不崩 ✓
                 *   `val_int_safe` 与本文件返回类型路径（见下面的 TYPE_I64 分支）同口径：
                 *   留在 int48 内 ⇒ 普通 int；超出 ⇒ BigInt ✓ */
                leno_arg = val_int_safe(ffi_args[i].value.i);
                break;
            case FFI_TYPE_DOUBLE:
            case FFI_TYPE_FLOAT:
                leno_arg = val_float(ffi_args[i].value.d);
                break;
            case FFI_TYPE_POINTER:
                if (ffi_args[i].value.i == 0) {
                    leno_arg = val_null();
                } else {
                    ObjFFIPointer* p = (ObjFFIPointer*)gc_alloc(sizeof(ObjFFIPointer), OBJ_FFI_POINTER);
                    if (!p) { leno_arg = val_null(); break; }
                    p->ptr = (void*)(intptr_t)ffi_args[i].value.i;
                    p->size = 0;
                    p->owned = 0;
                    p->freed = 0;
                    p->element_type = TYPE_PTR;
                    leno_arg = val_obj((Object*)p);
                }
                break;
            default:
                /* 同上面那条：i64/u64（含 FFI_TYPE_SINT64/UINT64）也走 64 位全宽 ✓ */
                leno_arg = val_int_safe(ffi_args[i].value.i);
                break;
        }
        vm_stack_push(vm_ptr, leno_arg);
    }

    // 最后推送函数值（callee 必须在栈顶）
    vm_stack_push(vm_ptr, entry->func_val);

    // 保存 frame_cnt 以便在失败时恢复
    int saved_frame_cnt = vm_ptr->frame_cnt;

    // 使用 vm_call_value 调用函数
    // 注意：vm_call_value 内部会调用 call_value，它会从栈上获取 callee
    // ★ 2026-10-02 统一：同 arrays.c 的回调调用点 —— line 传真值（触发回调的脚本行），
    //   写死 0 会让回调里抛的裸消息异常位置成 "file:0:"
    int call_result = vm_call_value(entry->func_val, total, native_get_current_line());
    Value ret_val = vm_ptr->last_return_value;
    if (call_result != 1) {  // vm_call_value 返回 1 表示成功
        // 回调里抛了异常（帧没按正常返回路径回退）⇒ 恢复帧数，但**保留 has_exception**：
        //   C 侧拿不到 Leno 异常、只能给个默认返回值，异常交给**外层**原生边界
        //   （OP_CLIB_CALL 的 throw_pending_exception）再统一派发。
        //   ⚠ 修前这里 `has_exception = 0; exception = null;` ⇒ 异常被静默吞掉
        //     （调用方什么都看不到）；而且这次的"不许跨宿主边界展开异常"（host_floor）
        //     也要求这里别把异常清掉，否则外层就没有东西可派发了 ✗
        vm_ptr->frame_cnt = saved_frame_cnt;  // 恢复 frame_cnt
        ret_val = val_int(0);  // 默认返回 0
    }
    vm_ptr->sp = saved_sp;
    switch (sig->ret_type) {
        case FFI_TYPE_DOUBLE:
        case FFI_TYPE_FLOAT:
            if (val_is_float(ret_val)) result.d = val_as_num(ret_val);
            else if (val_is_int(ret_val)) result.d = (double)val_as_int(ret_val);
            else result.d = 0.0;
            break;
        case FFI_TYPE_POINTER:
            if (val_is_ffi_ptr(ret_val)) {
                ObjFFIPointer* p = (ObjFFIPointer*)val_as_obj(ret_val);
                result.p = p->freed ? NULL : p->ptr;
            } else if (val_is_null(ret_val)) {
                result.p = NULL;
            } else if (val_is_int(ret_val)) {
                result.p = (void*)(intptr_t)val_as_int(ret_val);
            }
            break;
        case FFI_TYPE_BOOL:
            result.i = val_is_truthy(ret_val) ? 1 : 0;
            break;
        case FFI_TYPE_VOID:
            break;
        default:
            if (val_is_int(ret_val)) result.i = (int64_t)val_as_int(ret_val);
            else if (val_is_float(ret_val)) result.i = (int64_t)val_as_num(ret_val);
            else result.i = 0;
            break;
    }

    /* 同时设置浮点返回值全局变量，供 trampoline 使用 */
    g_callback_float_result = result.d;

    return result;
}

/* ===== 跨线程回调编组：工作线程侧 ===== */
/* 工作线程将回调参数打包到槽位，阻塞等待主线程执行完成 */
static FFIValue callback_dispatch_marshal(int cb_id, CallbackRegState* regs) {
    FFIValue result = {0};

    platform_mutex_lock(&g_pending_mutex);

    /* 查找空闲槽位；**没有就等空位**（★ TH7，2026-10-12） */
    int slot = -1;
    while (slot < 0) {
        for (int i = 0; i < MAX_PENDING_CALLBACKS; i++) {
            if (!g_pending_queue[i].in_use) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            /* ★ 队列满（64 个外部线程**同时**在回调里等主线程）：
             *   原先这里是「直接返回 `result`」—— 而 `result = {0}` ⇒ 静默返回全 0 ✗
             *   （比较函数返回 0 = "相等" ⇒ `qsort` 之类会**静默给出错序** ✗，
             *    正是本仓最想消灭的"静默错值"✓）。
             *   改成**等一个空位**：空位由"某次回调完成后 signal"（见本函数尾部 ✓）。
             *   ⚠ 这不会引入新的失败模式：本路径本来就要求"主线程会 pump 回调"
             *     （否则下面等 `completed` 同样会永久阻塞 ✓）⇒ 只是别撒谎 ✓
             *   ⚠ 未覆盖自动化测试：造 64 个无 VM 的外部线程需要 C 侧线程池
             *     （见 examples/ffi/test_callback_threadpool.leno 的路子 ✓） */
            platform_cond_wait(&g_pending_cond, &g_pending_mutex);
        }
    }

    /* 填入参数 */
    g_pending_queue[slot].cb_id = cb_id;
    g_pending_queue[slot].regs = *regs;      /* 拷贝寄存器快照 */
    g_pending_queue[slot].result = result;
    g_pending_queue[slot].float_result = 0.0;
    g_pending_queue[slot].completed = 0;
    g_pending_queue[slot].in_use = 1;
    g_pending_count++;

    /* 通知主线程有新的待处理回调 */
    platform_cond_signal(&g_pending_cond);

    /* 阻塞等待自己的槽位完成 */
    while (!g_pending_queue[slot].completed) {
        platform_cond_wait(&g_complete_cond, &g_pending_mutex);
    }

    /* 取回结果 */
    result = g_pending_queue[slot].result;
    g_callback_float_result = g_pending_queue[slot].float_result;

    /* 释放槽位 */
    g_pending_queue[slot].in_use = 0;
    g_pending_count--;

    /* 通知其他等待空位的线程 */
    platform_cond_signal(&g_pending_cond);

    platform_mutex_unlock(&g_pending_mutex);

    return result;
}

/* ===== callback_dispatch 入口：线程检测 + 调度 ===== */
static FFIValue callback_dispatch(int cb_id, CallbackRegState* regs) {
    /* 跨线程检测：g_main_thread_id 在 ffi_callback_marshal_init 中已由主线程设置 */
    if (g_main_thread_id_set && !platform_thread_equal(platform_thread_self(), g_main_thread_id)) {
        /* 非主线程：如果该线程有有效的 VM（如 Leno 语言级线程），可直接执行；
         * 只有 current_exec_vm==NULL 的 C 库工作线程（如 SDL3 对话框线程）
         * 才需要 marshal 到主线程，因为它们没有 VM，直接执行会崩溃。 */
        if (current_exec_vm) {
            return callback_dispatch_direct(cb_id, regs);
        }
        return callback_dispatch_marshal(cb_id, regs);
    }

    /* 主线程：直接执行 */
    return callback_dispatch_direct(cb_id, regs);
}

/* ===== 主线程泵送：ffi.pump_callbacks() ===== */
/* 主线程在事件循环中调用，处理所有排队的跨线程回调
 *
 * ★ 关键设计：不在持有 g_pending_mutex 时执行回调！
 *
 * 原因：callback_dispatch_direct → vm_call_value 会运行任意 Leno 字节码。
 * 如果 Leno 代码中调用了 clib 函数，ffi_call_impl 末尾的自动泵送会
 * 尝试再次锁定 g_pending_mutex。由于 pthread_mutex 默认非递归，这会导致
 * 死锁（程序卡死）。
 *
 * 解决方案：在 mutex 内仅查找待处理槽位并拷贝必要数据，
 * 然后释放 mutex 再执行回调，执行完毕后重新加锁写回结果。
 */
static Value ffi_pump_callbacks_func(int argc, Value* args) {
    (void)argc;
    (void)args;

    if (!g_callback_marshal_initialized) return val_null();

    /* 重入保护：如果已经在泵送中（回调代码触发了嵌套 clib 调用），
     * 直接返回，避免不必要的 mutex 操作。processing 标志已确保
     * 当前回调不会被重复执行。 */
    if (g_pump_in_progress) return val_null();
    g_pump_in_progress = 1;

    while (true) {
        /* ---- 阶段 1：加锁，查找待处理回调 ---- */
        platform_mutex_lock(&g_pending_mutex);

        int slot = -1;
        for (int i = 0; i < MAX_PENDING_CALLBACKS; i++) {
            if (g_pending_queue[i].in_use && !g_pending_queue[i].completed &&
                !g_pending_queue[i].processing) {
                slot = i;
                break;
            }
        }

        if (slot < 0) {
            /* 没有待处理的回调 */
            platform_mutex_unlock(&g_pending_mutex);
            break;
        }

        /* 拷贝回调数据（在 mutex 内安全读取） */
        int cb_id = g_pending_queue[slot].cb_id;
        CallbackRegState regs_copy = g_pending_queue[slot].regs;
        /* 标记为正在处理，防止重入：回调执行期间如果触发了 clib 调用，
         * ffi_call_impl 的自动泵送会再次调用本函数，但会跳过此槽位 */
        g_pending_queue[slot].processing = 1;

        /* ---- 阶段 2：解锁，执行回调（不持有 mutex） ---- */
        platform_mutex_unlock(&g_pending_mutex);

        /* 在主线程上执行回调 */
        FFIValue cb_result = callback_dispatch_direct(cb_id, &regs_copy);
        double float_result = g_callback_float_result;

        /* ---- 阶段 3：重新加锁，写回结果 ---- */
        platform_mutex_lock(&g_pending_mutex);

        /* 槽位可能在此期间被其他线程修改（极端情况），
         * 但 in_use 由工作线程设置，completed 由我们设置，
         * 只要 in_use 仍为 1 就安全写入 */
        if (g_pending_queue[slot].in_use && !g_pending_queue[slot].completed) {
            g_pending_queue[slot].result = cb_result;
            g_pending_queue[slot].float_result = float_result;
            g_pending_queue[slot].completed = 1;
            g_pending_queue[slot].processing = 0;

            /* 唤醒等待的工作线程 */
            platform_cond_broadcast(&g_complete_cond);
        }

        platform_mutex_unlock(&g_pending_mutex);
    }

    g_pump_in_progress = 0;
    return val_null();
}

#ifdef _WIN32
#include <windows.h>

#define CALLBACK_TRAMPOLINE_SIZE 512

static void* alloc_executable_memory(size_t size) {
    return VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
}

static void free_executable_memory(void* ptr, size_t size) {
    (void)size;
    VirtualFree(ptr, 0, MEM_RELEASE);
}
#else
#include <sys/mman.h>
#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif

#define CALLBACK_TRAMPOLINE_SIZE 512

static void* alloc_executable_memory(size_t size) {
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#if defined(__APPLE__) && defined(MAP_JIT)
    flags |= MAP_JIT;
#endif
    void* ptr = mmap(NULL, size, PROT_EXEC | PROT_READ | PROT_WRITE,
                     flags, -1, 0);
    return (ptr == MAP_FAILED) ? NULL : ptr;
}

static void free_executable_memory(void* ptr, size_t size) {
    munmap(ptr, size);
}
#endif

void ffi_callback_free_resources(Object* obj) {
    ObjFFICallback* cb = (ObjFFICallback*)obj;
    /* 走线程安全的释放：GC 可能在别的线程正在 ffi.callback 时被触发。
     * ★ 必须按身份释放（见 callback_registry_release_if_owned）：cb->callback_id 可能
     *   早已被别的线程复用，无条件 release 会把**活槽**清掉 ⇒ C 库回调返回 0（curl 23）。 */
    callback_registry_release_if_owned(cb->callback_id, cb->trampoline);
    if (cb->trampoline) {
        free_executable_memory(cb->trampoline, CALLBACK_TRAMPOLINE_SIZE);
        cb->trampoline = NULL;
    }
    if (cb->sig) {
        free(cb->sig);
        cb->sig = NULL;
    }
}

static void* create_callback_trampoline(int cb_id, FFIType ret_type) {
    uint8_t* code = (uint8_t*)alloc_executable_memory(CALLBACK_TRAMPOLINE_SIZE);
    if (!code) return NULL;

#if defined(__APPLE__) && (defined(__arm64__) || defined(__aarch64__))
    pthread_jit_write_protect_np(0);
#endif

    int pos = 0;

#if defined(__arm64__) || defined(__aarch64__)
    // ========== AAPCS64 (AArch64) Trampoline ==========
    //
    // AAPCS64 ABI:
    //   Integer args: X0-X7 (8 registers)
    //   Float args:   V0-V7 / D0-D7 (8 registers, 64-bit)
    //   Return:       X0 (int/ptr), V0/D0 (float/double)
    //   SP must be 16-byte aligned at all public interfaces
    //   No shadow space
    //
    // CallbackRegState layout on stack (at [sp, #0]):
    //   offset 0:    int_args[0] = X0
    //   offset 8:    int_args[1] = X1
    //   ...
    //   offset 56:   int_args[7] = X7
    //   offset 64:   float_args[0] = D0
    //   offset 72:   float_args[1] = D1
    //   ...
    //   offset 120:  float_args[7] = D7
    //   Total: 128 bytes
    //
    // Stack layout:
    //   [sp, #0..127]  = CallbackRegState (128 bytes)
    //   [sp, #128]     = saved X29 (frame pointer)
    //   [sp, #136]     = saved X30 (link register)
    //   (allocated by stp x29, x30, [sp, #-16]! then sub sp, #128)

    /* Helper: emit a 32-bit AArch64 instruction in little-endian */
    #define EMIT32(instr) do { \
        uint32_t _instr = (instr); \
        code[pos++] = (_instr) & 0xFF; \
        code[pos++] = ((_instr) >> 8) & 0xFF; \
        code[pos++] = ((_instr) >> 16) & 0xFF; \
        code[pos++] = ((_instr) >> 24) & 0xFF; \
    } while (0)

    /* Helper: load a 64-bit address/constant into a register using MOVZ+MOVK */
    #define EMIT_LOAD_ADDR64(reg, addr) do { \
        uint64_t _val = (uint64_t)(addr); \
        uint16_t _i0 = _val & 0xFFFF; \
        uint16_t _i1 = (_val >> 16) & 0xFFFF; \
        uint16_t _i2 = (_val >> 32) & 0xFFFF; \
        uint16_t _i3 = (_val >> 48) & 0xFFFF; \
        EMIT32(0xD2800000 | ((uint32_t)_i0 << 5) | (reg));       /* movz xN, #i0 */ \
        EMIT32(0xF2A00000 | ((uint32_t)_i1 << 5) | (reg));       /* movk xN, #i1, lsl #16 */ \
        EMIT32(0xF2C00000 | ((uint32_t)_i2 << 5) | (reg));       /* movk xN, #i2, lsl #32 */ \
        EMIT32(0xF2E00000 | ((uint32_t)_i3 << 5) | (reg));       /* movk xN, #i3, lsl #48 */ \
    } while (0)

    // ---- Prologue ----
    // stp x29, x30, [sp, #-16]!  (push fp, lr; SP -= 16)
    EMIT32(0xA9BF7BFD);
    // mov x29, sp  (set frame pointer)
    EMIT32(0x910003FD);
    // sub sp, sp, #128  (allocate CallbackRegState on stack)
    EMIT32(0xD10203FF);

    // ---- Save integer argument registers X0-X7 ----
    // str xN, [sp, #(N*8)]
    EMIT32(0xF90003E0);  // str x0, [sp, #0]
    EMIT32(0xF90007E1);  // str x1, [sp, #8]
    EMIT32(0xF9000BE2);  // str x2, [sp, #16]
    EMIT32(0xF9000FE3);  // str x3, [sp, #24]
    EMIT32(0xF90013E4);  // str x4, [sp, #32]
    EMIT32(0xF90017E5);  // str x5, [sp, #40]
    EMIT32(0xF9001BE6);  // str x6, [sp, #48]
    EMIT32(0xF9001FE7);  // str x7, [sp, #56]

    // ---- Save float argument registers D0-D7 ----
    // str dN, [sp, #(64 + N*8)]
    EMIT32(0xFD0023E0);  // str d0, [sp, #64]
    EMIT32(0xFD0027E1);  // str d1, [sp, #72]
    EMIT32(0xFD002BE2);  // str d2, [sp, #80]
    EMIT32(0xFD002FE3);  // str d3, [sp, #88]
    EMIT32(0xFD0033E4);  // str d4, [sp, #96]
    EMIT32(0xFD0037E5);  // str d5, [sp, #104]
    EMIT32(0xFD003BE6);  // str d6, [sp, #112]
    EMIT32(0xFD003FE7);  // str d7, [sp, #120]

    // ---- Set up callback_dispatch arguments ----
    // movz x0, #cb_id  (first arg: callback ID)
    EMIT32(0xD2800000 | ((uint32_t)(cb_id & 0xFFFF) << 5));

    // mov x1, sp  (second arg: pointer to CallbackRegState)
    // This is: add x1, sp, #0
    EMIT32(0x910003E1);

    // ---- Load callback_dispatch address into x16 (IP0) ----
    EMIT_LOAD_ADDR64(16, (void*)callback_dispatch);

    // ---- Call callback_dispatch ----
    // blr x16
    EMIT32(0xD63F0200);

    // ---- Float return handling ----
    // X0 now contains the integer/pointer return value.
    // For float return types, load g_callback_float_result into D0.
    // Note: on AAPCS64, float returns go in V0/D0, integer returns in X0.
    // We load D0 after the call returns; X0 is already set by callback_dispatch.
    if (ret_type == FFI_TYPE_DOUBLE || ret_type == FFI_TYPE_FLOAT) {
        // Load &g_callback_float_result into x16
        EMIT_LOAD_ADDR64(16, (void*)&g_callback_float_result);
        // ldr d0, [x16]  (load double from address)
        EMIT32(0xFD400200);
    }

    // ---- Epilogue ----
    // add sp, sp, #128  (deallocate CallbackRegState)
    EMIT32(0x910203FF);
    // ldp x29, x30, [sp], #16  (pop fp, lr; SP += 16)
    EMIT32(0xA8C17BFD);
    // ret  (return via x30)
    EMIT32(0xD65F03C0);

    #undef EMIT32
    #undef EMIT_LOAD_ADDR64

#else
    // ========== x86_64 Trampoline (Windows x64 / System V AMD64) ==========

    // push rbp
    code[pos++] = 0x55;
    // mov rbp, rsp
    code[pos++] = 0x48; code[pos++] = 0x89; code[pos++] = 0xE5;
    // sub rsp, 0x88 (128 + 8 for alignment, must maintain 16-byte alignment)
    code[pos++] = 0x48; code[pos++] = 0x81; code[pos++] = 0xEC;
    code[pos++] = 0x88; code[pos++] = 0x00; code[pos++] = 0x00; code[pos++] = 0x00;

#ifdef _WIN32
    // Windows x64 调用约定：
    //   整数参数寄存器：RCX, RDX, R8, R9
    //   浮点参数寄存器：XMM0-XMM3
    //   调用 callback_dispatch 前需预留 32 字节 shadow space
    //
    // 在栈上构造 CallbackRegState，基址选在 rbp-0x80，不跨越 rbp 保存的帧指针和返回地址：
    //   [rbp-0x80] = int_args[0] = RCX
    //   [rbp-0x78] = int_args[1] = RDX
    //   [rbp-0x70] = int_args[2] = R8
    //   [rbp-0x68] = int_args[3] = R9
    //   [rbp-0x60] .. [rbp-0x50]  int_args[4..5]（保留，Windows 不用）
    //   [rbp-0x48] = float_args[0] = XMM0
    //   [rbp-0x40] = float_args[1] = XMM1
    //   [rbp-0x38] = float_args[2] = XMM2
    //   [rbp-0x30] = float_args[3] = XMM3
    // 之后把 regs 指针（= rbp-0x80）传给 callback_dispatch。
    code[pos++] = 0x48; code[pos++] = 0x89; code[pos++] = 0x4D; code[pos++] = 0x80; // mov [rbp-0x80], rcx
    code[pos++] = 0x48; code[pos++] = 0x89; code[pos++] = 0x55; code[pos++] = 0x88; // mov [rbp-0x78], rdx
    code[pos++] = 0x4C; code[pos++] = 0x89; code[pos++] = 0x45; code[pos++] = 0x90; // mov [rbp-0x70], r8
    code[pos++] = 0x4C; code[pos++] = 0x89; code[pos++] = 0x4D; code[pos++] = 0x98; // mov [rbp-0x68], r9

    code[pos++] = 0xF2; code[pos++] = 0x0F; code[pos++] = 0x11; code[pos++] = 0x45; code[pos++] = 0xB8; // movsd [rbp-0x48], xmm0
    code[pos++] = 0xF2; code[pos++] = 0x0F; code[pos++] = 0x11; code[pos++] = 0x4D; code[pos++] = 0xC0; // movsd [rbp-0x40], xmm1
    code[pos++] = 0xF2; code[pos++] = 0x0F; code[pos++] = 0x11; code[pos++] = 0x55; code[pos++] = 0xC8; // movsd [rbp-0x38], xmm2
    code[pos++] = 0xF2; code[pos++] = 0x0F; code[pos++] = 0x11; code[pos++] = 0x5D; code[pos++] = 0xD0; // movsd [rbp-0x30], xmm3

    // mov rcx, cb_id
    code[pos++] = 0x48; code[pos++] = 0xB9;
    int64_t cb_id_ext = (int64_t)cb_id;
    memcpy(code + pos, &cb_id_ext, sizeof(int64_t));
    pos += 8;

    // lea rdx, [rbp-0x80]
    code[pos++] = 0x48; code[pos++] = 0x8D; code[pos++] = 0x55; code[pos++] = 0x80;

    // sub rsp, 0x28 (32 bytes shadow space + 8 bytes for alignment = 40)
    // This ensures stack is 16-byte aligned before call (RSP will be 16-byte aligned after push return address)
    code[pos++] = 0x48; code[pos++] = 0x83; code[pos++] = 0xEC; code[pos++] = 0x28;

    // mov rax, callback_dispatch
    code[pos++] = 0x48; code[pos++] = 0xB8;
    void* dispatch_addr = (void*)callback_dispatch;
    memcpy(code + pos, &dispatch_addr, sizeof(void*));
    pos += 8;

    // call rax
    code[pos++] = 0xFF; code[pos++] = 0xD0;

    // add rsp, 0x28 (remove shadow space + alignment)
    code[pos++] = 0x48; code[pos++] = 0x83; code[pos++] = 0xC4; code[pos++] = 0x28;

#else
    // ========== System V AMD64 ABI (Linux/macOS x86_64) ==========
    // Integer args: RDI, RSI, RDX, RCX, R8, R9
    // Float args: XMM0-XMM7
    // No shadow space required
    //
    // CallbackRegState layout (C struct, addresses grow upward):
    //   offset 0:  int_args[0]  (RDI)
    //   offset 8:  int_args[1]  (RSI)
    //   offset 16: int_args[2]  (RDX)
    //   offset 24: int_args[3]  (RCX)
    //   offset 32: int_args[4]  (R8)
    //   offset 40: int_args[5]  (R9)
    //   offset 48: float_args[0] (XMM0)
    //   ...
    //   offset 104: float_args[7] (XMM7)
    //   Total: 112 bytes
    //
    // Strategy: use [rbp-0x78] as the base of CallbackRegState.
    //   [rbp-0x78+0]  = [rbp-0x78] = int_args[0] = RDI
    //   [rbp-0x78+8]  = [rbp-0x70] = int_args[1] = RSI
    //   [rbp-0x78+16] = [rbp-0x68] = int_args[2] = RDX
    //   [rbp-0x78+24] = [rbp-0x60] = int_args[3] = RCX
    //   [rbp-0x78+32] = [rbp-0x58] = int_args[4] = R8
    //   [rbp-0x78+40] = [rbp-0x50] = int_args[5] = R9
    //   [rbp-0x78+48] = [rbp-0x48] = float_args[0] = XMM0
    //   [rbp-0x78+56] = [rbp-0x40] = float_args[1] = XMM1
    //   [rbp-0x78+64] = [rbp-0x38] = float_args[2] = XMM2
    //   [rbp-0x78+72] = [rbp-0x30] = float_args[3] = XMM3
    //   [rbp-0x78+80] = [rbp-0x28] = float_args[4] = XMM4
    //   [rbp-0x78+88] = [rbp-0x20] = float_args[5] = XMM5
    //   [rbp-0x78+96] = [rbp-0x18] = float_args[6] = XMM6
    //   [rbp-0x78+104]=[rbp-0x10] = float_args[7] = XMM7
    //   [rbp-0x08] = free (used for alignment)

    // Save integer argument registers to CallbackRegState layout
    code[pos++] = 0x48; code[pos++] = 0x89; code[pos++] = 0x7D; code[pos++] = 0x88; // mov [rbp-0x78], rdi
    code[pos++] = 0x48; code[pos++] = 0x89; code[pos++] = 0x75; code[pos++] = 0x90; // mov [rbp-0x70], rsi
    code[pos++] = 0x48; code[pos++] = 0x89; code[pos++] = 0x55; code[pos++] = 0x98; // mov [rbp-0x68], rdx
    code[pos++] = 0x48; code[pos++] = 0x89; code[pos++] = 0x4D; code[pos++] = 0xA0; // mov [rbp-0x60], rcx
    code[pos++] = 0x4C; code[pos++] = 0x89; code[pos++] = 0x45; code[pos++] = 0xA8; // mov [rbp-0x58], r8
    code[pos++] = 0x4C; code[pos++] = 0x89; code[pos++] = 0x4D; code[pos++] = 0xB0; // mov [rbp-0x50], r9

    // Save float argument registers to CallbackRegState layout
    code[pos++] = 0xF2; code[pos++] = 0x0F; code[pos++] = 0x11; code[pos++] = 0x45; code[pos++] = 0xB8; // movsd [rbp-0x48], xmm0
    code[pos++] = 0xF2; code[pos++] = 0x0F; code[pos++] = 0x11; code[pos++] = 0x4D; code[pos++] = 0xC0; // movsd [rbp-0x40], xmm1
    code[pos++] = 0xF2; code[pos++] = 0x0F; code[pos++] = 0x11; code[pos++] = 0x55; code[pos++] = 0xC8; // movsd [rbp-0x38], xmm2
    code[pos++] = 0xF2; code[pos++] = 0x0F; code[pos++] = 0x11; code[pos++] = 0x5D; code[pos++] = 0xD0; // movsd [rbp-0x30], xmm3
    code[pos++] = 0xF2; code[pos++] = 0x0F; code[pos++] = 0x11; code[pos++] = 0x65; code[pos++] = 0xD8; // movsd [rbp-0x28], xmm4
    code[pos++] = 0xF2; code[pos++] = 0x0F; code[pos++] = 0x11; code[pos++] = 0x6D; code[pos++] = 0xE0; // movsd [rbp-0x20], xmm5
    code[pos++] = 0xF2; code[pos++] = 0x0F; code[pos++] = 0x11; code[pos++] = 0x75; code[pos++] = 0xE8; // movsd [rbp-0x18], xmm6
    code[pos++] = 0xF2; code[pos++] = 0x0F; code[pos++] = 0x11; code[pos++] = 0x7D; code[pos++] = 0xF0; // movsd [rbp-0x10], xmm7

    // mov rdi, cb_id (immediate) - first arg for callback_dispatch
    code[pos++] = 0x48; code[pos++] = 0xBF;
    int64_t cb_id_ext_linux = (int64_t)cb_id;
    memcpy(code + pos, &cb_id_ext_linux, sizeof(int64_t));
    pos += 8;

    // lea rsi, [rbp-0x78]  (pointer to CallbackRegState) - second arg
    code[pos++] = 0x48; code[pos++] = 0x8D; code[pos++] = 0x75; code[pos++] = 0x88;

    // No shadow space needed for System V AMD64 ABI
    // But we need to maintain 16-byte stack alignment
    // sub rsp, 0x08 (8 bytes for alignment)
    code[pos++] = 0x48; code[pos++] = 0x83; code[pos++] = 0xEC; code[pos++] = 0x08;

    // mov rax, callback_dispatch
    code[pos++] = 0x48; code[pos++] = 0xB8;
    void* dispatch_addr_linux = (void*)callback_dispatch;
    memcpy(code + pos, &dispatch_addr_linux, sizeof(void*));
    pos += 8;

    // call rax
    code[pos++] = 0xFF; code[pos++] = 0xD0;

    // add rsp, 0x08 (remove alignment padding)
    code[pos++] = 0x48; code[pos++] = 0x83; code[pos++] = 0xC4; code[pos++] = 0x08;
#endif

    // RAX now contains the FFIValue result (integer/pointer part)
    // For float return types, we need to load the float result from g_callback_float_result into XMM0

    if (ret_type == FFI_TYPE_DOUBLE || ret_type == FFI_TYPE_FLOAT) {
        // Save RAX (integer return value) to stack before loading float
        // push rax
        code[pos++] = 0x50;

        // mov rax, g_callback_float_result (address)
        code[pos++] = 0x48; code[pos++] = 0xB8;
        memcpy(code + pos, &g_callback_float_result, sizeof(void*));
        pos += 8;

        // movsd xmm0, [rax]
        code[pos++] = 0xF2; code[pos++] = 0x0F; code[pos++] = 0x10; code[pos++] = 0x00;

        // pop rax (restore integer return value)
        code[pos++] = 0x58;
    }

    // add rsp, 0x88
    code[pos++] = 0x48; code[pos++] = 0x81; code[pos++] = 0xC4;
    code[pos++] = 0x88; code[pos++] = 0x00; code[pos++] = 0x00; code[pos++] = 0x00;
    // pop rbp
    code[pos++] = 0x5D;
    // ret
    code[pos++] = 0xC3;
#endif

#if defined(__APPLE__) && (defined(__arm64__) || defined(__aarch64__))
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(code, (size_t)pos);
#elif defined(__arm64__) || defined(__aarch64__)
    __builtin___clear_cache((char*)code, (char*)code + pos);
#endif

    return (void*)code;
}

/* ==================== 兼容函数（语义分析需要，运行时报错） ==================== */

static Value ffi_callback_compat_func(int argc, Value* args) {
    (void)argc;
    (void)args;
    native_throw_error("ffi.callback 必须使用 cfunc 声明式回调，例如: cfunc Compare(Ptr a, Ptr b): i32; ffi.callback(func, Compare)");
    return val_null();
}

/* ==================== cfunc 回调创建（编译期签名） ==================== */

Value ffi_callback_create_with_sig(Value func_val, int ret_type, int param_count, const uint8_t* param_types) {
    if (!val_is_obj(func_val) ||
        (val_as_obj(func_val)->type != OBJ_CLOSURE &&
         val_as_obj(func_val)->type != OBJ_FUNCTION)) {
        native_throw_error("ffi.callback 第一个参数必须是函数");
        return val_null();
    }

    /* 槽位分配必须**原子**：多线程并发 ffi.callback 时若各自"找空槽再写入"，
     * 两个线程会选中同一个 cb_id（后写者覆盖先写者）⇒ 回调分发到别人的闭包。
     * 见 g_callback_mutex 处的说明。 */
    int cb_id = callback_registry_reserve();
    if (cb_id < 0) {
        /* ★ 2026-10-31：报错要**指向病因**。原来只有一句「回调数量已达上限」，
         *   会让人以为是"上限不够"，实际多半是**漏调 free_callback**（甚至调错 API）。
         *   实测教训：`ffi.free_callback` 自身类型判断写错、成了空操作，
         *   从报错完全看不出来，白查了两轮。 */
        char cb_msg[512];
        snprintf(cb_msg, sizeof(cb_msg),
                 "ffi.callback: 同时存活的回调已达上限 %d 个\n"
                 "  提示: 这个数只统计「仍然活着」的回调 —— 反复创建时请确认每次都调了 ffi.free_callback\n"
                 "  提示: ffi.callback 返回的是 trampoline，ffi.free 对它无效（必须用 ffi.free_callback）",
                 MAX_FFI_CALLBACKS);
        native_throw_error(cb_msg);
        return val_null();
    }

    FFISignature* sig = (FFISignature*)malloc(sizeof(FFISignature));
    if (!sig) {
        callback_registry_release(cb_id);
        native_throw_error("内存不足");
        return val_null();
    }
    memset(sig, 0, sizeof(FFISignature));
    sig->ret_type = (FFIType)ret_type;
    sig->nargs = param_count;
    sig->fixed_args = -1;
    for (int i = 0; i < param_count; i++) {
        sig->arg_types[i] = (FFIType)param_types[i];
    }

    void* trampoline = create_callback_trampoline(cb_id, (FFIType)ret_type);
    if (!trampoline) {
        callback_registry_release(cb_id);
        free(sig);
        native_throw_error("无法分配可执行内存");
        return val_null();
    }

    /* active 已由 reserve() 置 1（占位）；这里只填 sig/func_val。
     * 此刻 trampoline 还没交给任何 C 库 ⇒ 不存在"分发到半初始化槽位"的窗口。 */
    g_callback_registry[cb_id].func_val = func_val;
    g_callback_registry[cb_id].sig = sig;
    g_callback_count++;

    ObjFFICallback* cb = (ObjFFICallback*)gc_alloc(sizeof(ObjFFICallback), OBJ_FFI_CALLBACK);
    if (!cb) {
        callback_registry_release(cb_id);
        free(sig);
        free_executable_memory(trampoline, CALLBACK_TRAMPOLINE_SIZE);
        native_throw_error("内存不足");
        return val_null();
    }
    cb->callback_id = cb_id;
    cb->sig = sig;
    cb->trampoline = trampoline;
    cb->func_val = func_val;

    /* ★ 2026-10-25：把回调对象登记为 **GC 根**（返回值是裸 Ptr，GC 追不到它）——
     *   不这么做，trampoline 会被提前释放，C 库一回调就 0xC0000005（详见 FFICallbackEntry）。
     *   根地址是静态数组元素 ⇒ 永久有效；每个槽位只 push 一次，释放时只清 `obj`。 */
    {
        FFICallbackEntry* entry = &g_callback_registry[cb_id];
        entry->trampoline = trampoline;
        entry->obj = val_obj((Object*)cb);
        if (!entry->rooted) {
            gc_push_root(&entry->obj);
            entry->rooted = 1;
        }
    }

    return val_obj((Object*)cb);
}

/* ffi.callbackCount()：当前**存活**的回调数（2026-10-31 加，用于排查泄漏）。
 *
 * 为什么需要它：回调泄漏的症状是"跑到上限才报错"，中间完全无声；
 *   LenoMusic 那次（`free_callback` 自身失效）就是靠猜和试才定位的。
 *   有了这个接口，跑一段业务流程前后各取一次，差值就是泄漏量 ✓
 *
 * 直接遍历数 active，不依赖 g_callback_count 的增减维护（那个只在分配时 ++，
 *   归还路径多、容易漏，遍历 1024 项的开销可忽略） */
static Value ffi_callback_count_func(int argc, Value* args) {
    (void)argc; (void)args;
    int n = 0;
    if (g_callback_mutex_ready) platform_mutex_lock(&g_callback_mutex);
    for (int i = 0; i < MAX_FFI_CALLBACKS; i++) {
        if (g_callback_registry[i].active) n++;
    }
    if (g_callback_mutex_ready) platform_mutex_unlock(&g_callback_mutex);
    return val_int(n);
}

/* ffi.free_callback(p)：释放一个回调槽位（让它占的 trampoline 能被 GC 回收）。
 *
 * ★ 2026-10-25：`ffi.callback` 的对象现在是 **GC 根**（否则 trampoline 会被提前释放，
 *   见 FFICallbackEntry 的说明）⇒ 不显式释放就一直活到进程结束。槽位有上限（256），
 *   所以"每个请求都建回调"的用法（如 LenoWeb 的 HttpClient）必须在关掉句柄后调本函数。
 * ⚠ 只有**确定 C 侧不会再回调**时才能释放，否则 C 拿着已释放的 trampoline 一样会崩。 */
static Value ffi_free_callback_func(int argc, Value* args) {
    (void)argc;
    if (!val_is_obj(args[0])) return val_bool(0);
    Object* obj = val_as_obj(args[0]);
    /* ★ 2026-10-31 修：**类型判断写错了，槽位从来没被释放过** ✗
     *
     * `ffi.callback(...)` 返回的是 **ObjFFICallback**（见 ffi_callback_compat_func 末尾的
     * `return val_obj((Object*)cb)`），而这里原来只认 `OBJ_FFI_POINTER`
     * ⇒ 类型对不上、直接 `return false` ⇒ 本函数成了**空操作**。
     *
     * 实测症状：`createClient()` / `close()` 循环 200 轮，第 **128** 轮必报
     * 「回调数量已达上限」（256 个槽位 ÷ 每个 HttpClient 占 2 个回调），
     * 而 `close()` 里明明调了 `ffi.free_callback`。
     *
     * 两种类型都接受：裸 Ptr 形态（历史用法）与回调用对象形态 ✓ */
    void* tramp = NULL;
    ObjFFICallback* cbobj = NULL;
    if (obj->type == OBJ_FFI_POINTER) {
        tramp = ((ObjFFIPointer*)obj)->ptr;
    } else if (obj->type == OBJ_FFI_CALLBACK) {
        cbobj = (ObjFFICallback*)obj;
        tramp = cbobj->trampoline;
    }
    if (!tramp) return val_bool(0);
    for (int i = 0; i < MAX_FFI_CALLBACKS; i++) {
        if (g_callback_registry[i].active && g_callback_registry[i].trampoline == tramp) {
            /* ★ 2026-11-12：按身份释放（槽位可能在这条循环与被抢走之间被别的线程复用），
             *   并把对象上的 callback_id 置 -1 —— 这样 GC 回收该对象时
             *   `ffi_callback_free_resources()` 不会再按旧 id 释放一遍（那会清掉别人的活槽，
             *   见 callback_registry_release_if_owned 的说明）。
             *   ⚠ 不能把 cbobj->trampoline 置 NULL：GC 路径要靠它释放可执行内存。 */
            callback_registry_release_if_owned(i, tramp);
            if (cbobj) cbobj->callback_id = -1;
            return val_bool(1);
        }
    }
    return val_bool(0);
}

/* ==================== FFI Clib 公开接口 ==================== */

#include "ffi_clib.h"

Value ffi_clib_call(int argc, Value* args, int ret_type_kind, const int* arg_types) {
    return ffi_call_impl(argc, args, ret_type_kind, arg_types);
}

/* ffi.bind_size(ptr, n) —— 给指针挂上"已知字节数"，之后下标访问就有越界检查
 * ----------------------------------------------------------------------------
 * 为什么需要：C 侧返回的指针（`size == 0`）无从判断边界，越界只能是未定义行为。
 *   调用方通常知道大小（C 同时给了 count/size），挂上之后 `Ptr[T]` 的 `p[i]`、
 *   `ffi.read_at` / `write_at` 就都走 `CHECK_BOUNDS`（见那里的说明：现在是
 *   **size > 0 就查**，不再要求 owned）。
 *   `cstruct.to_ptr()` 已经自动带上大小（实例大小 / 数组总字节数），不用手动挂。
 * 返回：**同一个指针对象**（可以链式写 `ffi.bind_size(p, 64)` 后继续用 p）。
 */
static Value ffi_bind_size_func(int argc, Value* args) {
    (void)argc;
    if (!val_is_ffi_ptr(args[0])) {
        native_throw_error("ffi.bind_size: 第一个参数必须是 Ptr");
        return val_null();
    }
    ObjFFIPointer* ptr = val_as_ffi_ptr(args[0]);
    CHECK_NULL_PTR(ptr);
    if (!val_is_int(args[1])) {
        native_throw_error("ffi.bind_size: 第二个参数是字节数（整数）");
        return val_null();
    }
    int64_t n = val_as_int(args[1]);
    if (n < 0) {
        native_throw_error("ffi.bind_size: 大小不能为负");
        return val_null();
    }
    // ⚠ 先把"真实分配大小"记下来：`ffi.free` 的尾部哨兵必须按它定位，
    //   否则收紧 size 之后哨兵会读到缓冲区中间 ⇒ 误报「堆缓冲区溢出」。
    if (ptr->alloc_size == 0 && ptr->size > 0) {
        ptr->alloc_size = ptr->size;
    }
    ptr->size = (size_t)n;
    return args[0];
}

/* ==================== 模块初始化 ==================== */

void ffi_init_module(void) {
    /* ===== 库操作函数 ===== */
    TypeKind load_params[] = {TYPE_STRING};
    native_register_module_method("ffi", "load", ffi_load_func, &NATIVE_T_PTR, NATIVE_FIXED(load_params));

    /* ===== 符号解析 ===== */
    TypeKind dlsym_params[] = {TYPE_PTR, TYPE_STRING};  // lib, name
    native_register_module_method("ffi", "dlsym", ffi_dlsym_func, &NATIVE_T_PTR, NATIVE_FIXED(dlsym_params));

    /* ===== 函数调用 ===== */
    /* ffi.call 返回 any 类型，但实际值是 int，需要用 _int()、_ptr() 等转换 */
    // 形参 `{Ptr, string}` = （库句柄，符号名）—— 检查**已启用**（2026-10-02）
    //   ⚠ 让第一参能收 clib 句柄，靠的是 type.c 新增的兼容规则 `clib → Ptr`：
    //     `ffi.call*(lib, "符号", ...)` 里的 lib 全是 `ffi.load(...)` / `clib xxx` 的**句柄**，
    //     它确实就是"库指针"；此前判等直接判不兼容 ⇒ 这 6 处长期只能"不声明"（= 不检查）✗
    TypeKind call_params[] = {TYPE_PTR, TYPE_STRING};
    native_register_module_method("ffi", "call", ffi_call_func, &NATIVE_T_ANY, NATIVE_VARARG(2, NATIVE_ARITY_ANY, 2, call_params, TYPE_ANY));
    native_register_module_method("ffi", "call_int", ffi_call_int_func, &NATIVE_T_INT, NATIVE_VARARG(2, NATIVE_ARITY_ANY, 2, call_params, TYPE_ANY));
    native_register_module_method("ffi", "call_double", ffi_call_double_func, &NATIVE_T_FLOAT, NATIVE_VARARG(2, NATIVE_ARITY_ANY, 2, call_params, TYPE_ANY));
    native_register_module_method("ffi", "call_void", ffi_call_void_func, &NATIVE_T_NULL, NATIVE_VARARG(2, NATIVE_ARITY_ANY, 2, call_params, TYPE_ANY));
    native_register_module_method("ffi", "call_ptr", ffi_call_ptr_func, &NATIVE_T_PTR, NATIVE_VARARG(2, NATIVE_ARITY_ANY, 2, call_params, TYPE_ANY));
    native_register_module_method("ffi", "call_bool", ffi_call_bool_func, &NATIVE_T_BOOL, NATIVE_VARARG(2, NATIVE_ARITY_ANY, 2, call_params, TYPE_ANY));
    TypeKind call_var_params[] = {TYPE_ANY, TYPE_STRING, TYPE_INT};
    native_register_module_method("ffi", "call_variadic_int", ffi_call_variadic_int_func, &NATIVE_T_INT, NATIVE_VARARG(3, NATIVE_ARITY_ANY, 3, call_var_params, TYPE_ANY));
    native_register_module_method("ffi", "call_variadic_double", ffi_call_variadic_double_func, &NATIVE_T_FLOAT, NATIVE_VARARG(3, NATIVE_ARITY_ANY, 3, call_var_params, TYPE_ANY));
    native_register_module_method("ffi", "call_variadic_ptr", ffi_call_variadic_ptr_func, &NATIVE_T_PTR, NATIVE_VARARG(3, NATIVE_ARITY_ANY, 3, call_var_params, TYPE_ANY));
    native_register_module_method("ffi", "call_variadic_void", ffi_call_variadic_void_func, &NATIVE_T_NULL, NATIVE_VARARG(3, NATIVE_ARITY_ANY, 3, call_var_params, TYPE_ANY));

    /* ===== 错误码 ===== */
    native_register_module_method("ffi", "last_error", ffi_last_error_func, &NATIVE_T_INT, NATIVE_FIXED_NONE(0));

    /* ===== 内存操作函数 ===== */
    TypeKind malloc_params[] = {TYPE_INT};
    native_register_module_method("ffi", "malloc", ffi_malloc_func, &NATIVE_T_PTR, NATIVE_FIXED(malloc_params));

    /* ffi.bind_size(ptr, n)：给指针挂上已知大小 ⇒ 之后下标/读写都查越界。
     *   C 侧返回的裸指针（size == 0）本来无从判断边界，调用方知道大小时用它补上。 */
    TypeKind bind_size_params[] = {TYPE_PTR_GENERIC, TYPE_INT};
    native_register_module_method("ffi", "bind_size", ffi_bind_size_func, &NATIVE_T_PTR,
                                  NATIVE_FIXED(bind_size_params));

    // `ffi.alloc("int", 42)`：第一位是**类型名字符串**（"int"/"double"/"ptr"…）⇒ `{string, any}` 正确 ✓
    TypeKind new_params[] = {TYPE_STRING, TYPE_ANY};
    native_register_module_method("ffi", "alloc", ffi_new_func, &NATIVE_T_PTR, NATIVE_VARARG(1, 2, 2, new_params, TYPE_ANY));

    TypeKind calloc_params[] = {TYPE_INT, TYPE_INT};
    native_register_module_method("ffi", "calloc", ffi_calloc_func, &NATIVE_T_PTR, NATIVE_FIXED(calloc_params));

    TypeKind realloc_params[] = {TYPE_PTR, TYPE_INT};
    native_register_module_method("ffi", "realloc", ffi_realloc_func, &NATIVE_T_PTR, NATIVE_FIXED(realloc_params));

    TypeKind free_params[] = {TYPE_ANY};
    native_register_module_method("ffi", "free", ffi_free_func, &NATIVE_T_NULL, NATIVE_FIXED(free_params));

    TypeKind sizeof_params[] = {TYPE_PTR};
    native_register_module_method("ffi", "sizeof", ffi_sizeof_func, &NATIVE_T_INT, NATIVE_FIXED(sizeof_params));

    TypeKind assert_size_params[] = {TYPE_PTR, TYPE_INT};
    native_register_module_method("ffi", "assert_size", ffi_assert_size_func, &NATIVE_T_BOOL, NATIVE_FIXED(assert_size_params));

    native_register_module_method("ffi", "nullptr", ffi_nullptr_func, &NATIVE_T_PTR, NATIVE_FIXED_NONE(0));

    TypeKind ptr_from_int_params[] = {TYPE_INT};
    native_register_module_method("ffi", "ptr_from_int", ffi_ptr_from_int_func, &NATIVE_T_PTR, NATIVE_FIXED(ptr_from_int_params));

    TypeKind ptr_to_int_params[] = {TYPE_PTR};
    native_register_module_method("ffi", "ptr_to_int", ffi_ptr_to_int_func, &NATIVE_T_INT, NATIVE_FIXED(ptr_to_int_params));

    TypeKind is_ptr_params[] = {TYPE_ANY};
    native_register_module_method("ffi", "is_ptr", ffi_is_ptr_func, &NATIVE_T_BOOL, NATIVE_FIXED(is_ptr_params));

    TypeKind offset_params[] = {TYPE_PTR, TYPE_INT};
    native_register_module_method("ffi", "offset", ffi_offset_func, &NATIVE_T_PTR, NATIVE_FIXED(offset_params));

    /* ===== 读取函数 ===== */
    TypeKind read_params[] = {TYPE_PTR, TYPE_INT};  // ptr, offset
    native_register_module_method("ffi", "read_byte", ffi_read_byte_func, &NATIVE_T_INT, NATIVE_FIXED(read_params));
    native_register_module_method("ffi", "read_int8", ffi_read_int8_func, &NATIVE_T_INT, NATIVE_FIXED(read_params));
    native_register_module_method("ffi", "read_int16", ffi_read_int16_func, &NATIVE_T_INT, NATIVE_FIXED(read_params));
    native_register_module_method("ffi", "read_uint16", ffi_read_uint16_func, &NATIVE_T_INT, NATIVE_FIXED(read_params));
    native_register_module_method("ffi", "read_int", ffi_read_int_func, &NATIVE_T_INT, NATIVE_FIXED(read_params));
    native_register_module_method("ffi", "read_uint", ffi_read_uint_func, &NATIVE_T_INT, NATIVE_FIXED(read_params));
    native_register_module_method("ffi", "read_int64", ffi_read_int64_func, &NATIVE_T_INT, NATIVE_FIXED(read_params));
    native_register_module_method("ffi", "read_uint64", ffi_read_uint64_func, &NATIVE_T_INT, NATIVE_FIXED(read_params));
    native_register_module_method("ffi", "read_float", ffi_read_float_func, &NATIVE_T_FLOAT, NATIVE_FIXED(read_params));
    native_register_module_method("ffi", "read_double", ffi_read_double_func, &NATIVE_T_FLOAT, NATIVE_FIXED(read_params));
    native_register_module_method("ffi", "read_ptr", ffi_read_ptr_func, &NATIVE_T_PTR, NATIVE_FIXED(read_params));
    native_register_module_method("ffi", "read_bool", ffi_read_bool_func, &NATIVE_T_BOOL, NATIVE_FIXED(read_params));
    native_register_module_method("ffi", "read_at", ffi_read_at_func, &NATIVE_T_ANY, NATIVE_FIXED(read_params));  // Ptr[T] 按索引读取
    native_register_module_method("ffi", "read_string", ffi_read_string_func, &NATIVE_T_STRING, NATIVE_FIXED(read_params));

    TypeKind read_str_n_params[] = {TYPE_PTR, TYPE_INT, TYPE_INT};  // ptr, offset, length
    native_register_module_method("ffi", "read_string_n", ffi_read_string_n_func, &NATIVE_T_STRING, NATIVE_FIXED(read_str_n_params));

    /* ===== 写入函数 ===== */
    TypeKind write_byte_params[] = {TYPE_PTR, TYPE_INT, TYPE_INT};  // ptr, offset, value
    native_register_module_method("ffi", "write_byte", ffi_write_byte_func, &NATIVE_T_NULL, NATIVE_FIXED(write_byte_params));
    native_register_module_method("ffi", "write_int8", ffi_write_int8_func, &NATIVE_T_NULL, NATIVE_FIXED(write_byte_params));
    native_register_module_method("ffi", "write_int16", ffi_write_int16_func, &NATIVE_T_NULL, NATIVE_FIXED(write_byte_params));
    native_register_module_method("ffi", "write_uint16", ffi_write_uint16_func, &NATIVE_T_NULL, NATIVE_FIXED(write_byte_params));
    native_register_module_method("ffi", "write_int", ffi_write_int_func, &NATIVE_T_NULL, NATIVE_FIXED(write_byte_params));

    /* ===== 高速像素拷贝 ===== */
    TypeKind copy4_params[] = {TYPE_PTR, TYPE_INT, TYPE_PTR, TYPE_INT};  // dst, dst_off, src, src_off
    native_register_module_method("ffi", "copy4", ffi_copy4_func, &NATIVE_T_NULL, NATIVE_FIXED(copy4_params));

    native_register_module_method("ffi", "write_uint", ffi_write_uint_func, &NATIVE_T_NULL, NATIVE_FIXED(write_byte_params));
    native_register_module_method("ffi", "write_int64", ffi_write_int64_func, &NATIVE_T_NULL, NATIVE_FIXED(write_byte_params));
    native_register_module_method("ffi", "write_uint64", ffi_write_uint64_func, &NATIVE_T_NULL, NATIVE_FIXED(write_byte_params));

    TypeKind write_float_params[] = {TYPE_PTR, TYPE_INT, TYPE_FLOAT};  // ptr, offset, value
    native_register_module_method("ffi", "write_float", ffi_write_float_func, &NATIVE_T_NULL, NATIVE_FIXED(write_float_params));
    native_register_module_method("ffi", "write_double", ffi_write_double_func, &NATIVE_T_NULL, NATIVE_FIXED(write_float_params));

    TypeKind write_ptr_params[] = {TYPE_PTR, TYPE_INT, TYPE_PTR};  // ptr, offset, value
    native_register_module_method("ffi", "write_ptr", ffi_write_ptr_func, &NATIVE_T_NULL, NATIVE_FIXED(write_ptr_params));

    TypeKind write_bool_params[] = {TYPE_PTR, TYPE_INT, TYPE_ANY};  // ptr, offset, value (接受 bool 和 int)
    native_register_module_method("ffi", "write_bool", ffi_write_bool_func, &NATIVE_T_NULL, NATIVE_FIXED(write_bool_params));

    TypeKind write_str_params[] = {TYPE_PTR, TYPE_INT, TYPE_STRING};  // ptr, offset, string
    native_register_module_method("ffi", "write_string", ffi_write_string_func, &NATIVE_T_NULL, NATIVE_FIXED(write_str_params));

    /* write_bytes: 和 write_string 类似但不写 '\0' 终止符 */
    native_register_module_method("ffi", "write_bytes", ffi_write_bytes_func, &NATIVE_T_NULL, NATIVE_FIXED(write_str_params));

    /* read_bytes: 批量读取，返回字符串 */
    TypeKind read_bytes_params[] = {TYPE_PTR, TYPE_INT, TYPE_INT};  // ptr, offset, length
    native_register_module_method("ffi", "read_bytes", ffi_read_bytes_func, &NATIVE_T_STRING, NATIVE_FIXED(read_bytes_params));

    /* compare_bytes: 裸内存 vs 字符串，纯 memcmp（不造临时串；校验大块内存用） */
    TypeKind compare_bytes_params[] = {TYPE_PTR, TYPE_INT, TYPE_INT, TYPE_STRING};  // ptr, offset, length, expected
    native_register_module_method("ffi", "compare_bytes", ffi_compare_bytes_func, &NATIVE_T_INT, NATIVE_FIXED(compare_bytes_params));

    /* ===== 显式字节序读写 ===== */
    TypeKind le_be_write_params[] = {TYPE_PTR, TYPE_INT, TYPE_INT};  // ptr, offset, value
    native_register_module_method("ffi", "write_le_i16", ffi_write_le_i16_func, &NATIVE_T_NULL, NATIVE_FIXED(le_be_write_params));
    native_register_module_method("ffi", "write_be_i16", ffi_write_be_i16_func, &NATIVE_T_NULL, NATIVE_FIXED(le_be_write_params));
    native_register_module_method("ffi", "write_le_i32", ffi_write_le_i32_func, &NATIVE_T_NULL, NATIVE_FIXED(le_be_write_params));
    native_register_module_method("ffi", "write_be_i32", ffi_write_be_i32_func, &NATIVE_T_NULL, NATIVE_FIXED(le_be_write_params));

    TypeKind le_be_read_params[] = {TYPE_PTR, TYPE_INT};  // ptr, offset
    native_register_module_method("ffi", "read_le_i16", ffi_read_le_i16_func, &NATIVE_T_INT, NATIVE_FIXED(le_be_read_params));
    native_register_module_method("ffi", "read_be_i16", ffi_read_be_i16_func, &NATIVE_T_INT, NATIVE_FIXED(le_be_read_params));
    native_register_module_method("ffi", "read_le_i32", ffi_read_le_i32_func, &NATIVE_T_INT, NATIVE_FIXED(le_be_read_params));
    native_register_module_method("ffi", "read_be_i32", ffi_read_be_i32_func, &NATIVE_T_INT, NATIVE_FIXED(le_be_read_params));

    /* ===== Ptr[T] 元素级访问 ===== */
    TypeKind at_params[] = {TYPE_PTR, TYPE_INT, TYPE_ANY};  // ptr, index, value
    native_register_module_method("ffi", "write_at", ffi_write_at_func, &NATIVE_T_NULL, NATIVE_FIXED(at_params));

    /* ===== 字符串工具函数 ===== */
    TypeKind string_params[] = {TYPE_STRING};
    native_register_module_method("ffi", "string_bytes", ffi_string_bytes_func, &NATIVE_T_INT, NATIVE_FIXED(string_params));

    TypeKind memcpy_params[] = {TYPE_PTR, TYPE_PTR, TYPE_INT};
    native_register_module_method("ffi", "memcpy", ffi_memcpy_func, &NATIVE_T_NULL, NATIVE_FIXED(memcpy_params));

    TypeKind memset_params[] = {TYPE_PTR, TYPE_INT, TYPE_INT};
    native_register_module_method("ffi", "memset", ffi_memset_func, &NATIVE_T_NULL, NATIVE_FIXED(memset_params));

/* ===== 宽字符转换函数 =====
     * ★ 全平台注册（2026-10-01）：Windows 用 wchar_t(UTF-16)，POSIX 用可移植的
     *   uint16_t 实现。**不能**只在 Windows 注册 —— LenoWin32 这类模块在非 Windows
     *   被 import 时同样会被整份编译，引用不到就会「未找到模块方法」直接编译失败 ✗ */
    native_register_module_method("ffi", "utf8_to_utf16", ffi_utf8_to_utf16_func, &NATIVE_T_PTR, NATIVE_FIXED(string_params));
    TypeKind ptr_params[] = {TYPE_PTR};
    native_register_module_method("ffi", "utf16_to_utf8", ffi_utf16_to_utf8_func, &NATIVE_T_STRING, NATIVE_FIXED(ptr_params));

    /* ===== 类型信息函数 ===== */
    TypeKind type_name_params[] = {TYPE_STRING};
    native_register_module_method("ffi", "sizeof_type", ffi_sizeof_type_func, &NATIVE_T_INT, NATIVE_FIXED(type_name_params));
    native_register_module_method("ffi", "alignof", ffi_alignof_func, &NATIVE_T_INT, NATIVE_FIXED(type_name_params));

    /* ===== 回调函数 ===== */
    // ffi.callback(func, CfuncName) - 第二个参数必须是 cfunc 类型
    TypeKind callback_params[] = {TYPE_ANY, TYPE_CFUNC};
    native_register_module_method("ffi", "callback", ffi_callback_compat_func, &NATIVE_T_PTR, NATIVE_FIXED(callback_params));

    /* 释放一个回调槽位（2026-10-25：回调对象成为 GC 根后，需要显式释放才能回收） */
    TypeKind free_cb_params[] = {TYPE_PTR};
    native_register_module_method("ffi", "free_callback", ffi_free_callback_func, &NATIVE_T_BOOL, NATIVE_FIXED(free_cb_params));

    /* 当前存活的回调数（2026-10-31）：排查泄漏用 —— 跑一段业务流程前后各取一次，差值是泄漏量 */
    native_register_module_method("ffi", "callbackCount", ffi_callback_count_func, &NATIVE_T_INT, NATIVE_FIXED_NONE(0));

    /* ===== 跨线程回调泵送 ===== */
    native_register_module_method("ffi", "pump_callbacks", ffi_pump_callbacks_func, &NATIVE_T_NULL, NATIVE_FIXED_NONE(0));

    /* 初始化跨线程回调编组设施 */
    ffi_callback_marshal_init();
}
