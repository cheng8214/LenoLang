// modules —— 运行期动态加载模块包（.lenm / .lenb 模块包）—— ★ 2026-12-30
// ============================================================================
// 为什么要有
// ----------------------------------------------------------------------------
// 此前所有 import 都是编译期静态解析的：要替换某个模块只能重新编译/打包整个程序。
// 本模块把「加载一个已编译模块包 → 初始化它 → 按名字调它的导出函数」开放出来：
//   · 插件/热更新（如 LenoMusic 音源包）：发一个小 .lenm 就能换实现，主程序不重发；
//   · LenoIDE 插件、用户脚本扩展同理。
//
// API（全部是动态调用，编译期不知道导出名 ⇒ 运行时查 exports 表）
// ----------------------------------------------------------------------------
//   modules.load_bytes(string data)            → any（模块句柄）
//   modules.load_file(string path)             → any
//   modules.verify(string data)                → bool（只校验格式/版本/字节码，不注册不执行）
//   modules.call(any mod, string name, Array[any] args) → any
//   modules.get(any mod, string name)          → any（读导出值；不存在给 null）
//   modules.has(any mod, string name)          → bool
//   modules.exports(any mod)                   → Array[string]
//   modules.meta(any mod)                      → Dict{name, version, exports}（导出签名 manifest）
//   modules.version(any mod)                   → string（header 版本字符串，旧包给 ""）
//   modules.unload(any mod)                    → bool（从缓存移除，解除 GC 根引用）
//   modules.abi()                              → int
//
// 设计边界
// ----------------------------------------------------------------------------
// · 模块包格式见 leno_serialize.h（LENM 头 + CONST_TAG_MODULE body），反序列化复用现有
//   代码并强制走 bytecode_verify（坏字节码在 chunk 反序列化阶段就被拒）✓
// · 加载/初始化必须在**主线程**（init_chunk 走 vm_run_chunk，内部使用全局 vm）；
//   加载完成后的 modules.call 可在任意线程调用（worker 线程很常见）✓
// · 同一份字节（按 FNV-1a 64 哈希）重复 load 直接返回已加载模块，不会重复反序列化 ✓
//   （缓存里的模块被 GC 标成根 ⇒ 只要不 unload、进程不结束就一直在；要释放请调 unload ✓）
// · ★ 线程安全契约：模块**全局变量**是同一份共享可变状态。modules.call 本身不加锁——
//   多线程并发调同一个「会写全局变量」的导出存在数据竞争。约定：导出函数应是**纯函数
//   或只读全局**；确需跨线程共享可变状态，请在模块内自行用 Atomic / 锁保护。
// · 跨模块 ABI：LENO_MODULE_ABI_VERSION 变化 ⇒ 旧 .lenm 一律拒载（fail-closed）；
//   LENO_BIN_VERSION 变化同理（字节码/序列化格式变了必须重编 ✓）。
// ============================================================================

#include "include/native.h"
#include "include/leno_value.h"
#include "include/leno_vm.h"
#include "include/leno_serialize.h"
#include "include/platform.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern VM vm;   // 主 VM（modules.load_* 只允许在主线程执行，见 vm_ensure_module_initialized）

// ---------------- 已加载模块包缓存（按内容哈希） ----------------
typedef struct {
    uint64_t hash;
    ObjModule* mod;
    char* version;      // .lenm header 里的版本字符串（malloc，unload/覆盖时释放）
} LoadedBundle;
// 按需扩容（不再写死 16）：同一份字节重复 load 必须稳定命中同一模块（状态延续）——
// 固定上限会**静默**丢弃缓存，第 17 个包起「同一字节 → 不同模块」，状态悄悄重置 ✗。
static LoadedBundle* g_bundles = NULL;
static int g_bundle_count = 0;
static int g_bundle_cap = 0;

static uint64_t fnv1a64(const unsigned char* data, size_t len) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static ObjModule* find_cached_bundle(uint64_t hash) {
    for (int i = 0; i < g_bundle_count; i++) {
        if (g_bundles[i].hash == hash) return g_bundles[i].mod;
    }
    return NULL;
}

static int find_bundle_index(ObjModule* mod) {
    for (int i = 0; i < g_bundle_count; i++) {
        if (g_bundles[i].mod == mod) return i;
    }
    return -1;
}

static void remember_bundle(uint64_t hash, ObjModule* mod, char* version) {
    if (g_bundle_count >= g_bundle_cap) {
        int nc = g_bundle_cap ? g_bundle_cap * 2 : 16;
        LoadedBundle* nb = (LoadedBundle*)realloc(g_bundles, (size_t)nc * sizeof(LoadedBundle));
        if (!nb) return;   // 内存不足：这轮不缓存（下次重载重新反序列化，正确性不受影响）
        g_bundles = nb;
        g_bundle_cap = nc;
    }
    g_bundles[g_bundle_count].hash = hash;
    g_bundles[g_bundle_count].mod = mod;
    g_bundles[g_bundle_count].version = version;
    g_bundle_count++;
}

// GC 标记钩子：g_bundles 里存的是**裸 ObjModule\* 指针**，本身不是 GC 根。
// 若不把它们标成根，用户丢弃句柄（m = null）后模块会被回收，缓存留下悬空指针，
// 下一次 load_bytes 命中缓存时就是 use-after-free（★ 2026-12-31 修复）。
void modules_mark_bundles(void) {
    for (int i = 0; i < g_bundle_count; i++) {
        if (g_bundles[i].mod) {
            gc_mark_object((Object*)g_bundles[i].mod);
        }
    }
}

static void bundle_error_text(SerializeResult r, char* out, size_t osz) {
    const char* base = "模块包格式错误";
    switch (r) {
        case SERIALIZE_ERR_FILE:    base = "文件打不开"; break;
        case SERIALIZE_ERR_MAGIC:   base = "不是有效的模块包（魔数不符）"; break;
        case SERIALIZE_ERR_VERSION: base = "模块包版本/ABI 与当前运行时不一致（请重编）"; break;
        case SERIALIZE_ERR_FORMAT:  base = "模块包结构损坏"; break;
        case SERIALIZE_ERR_MEMORY:  base = "内存不足"; break;
        case SERIALIZE_ERR_READ:    base = "读取文件失败"; break;
        default: break;
    }
    const char* v = serialize_last_verify_error();
    if (v && v[0]) {
        snprintf(out, osz, "%s（%s）", base, v);
    } else {
        snprintf(out, osz, "%s", base);
    }
}

// 核心：反序列化 + 初始化（返回 NULL 时异常已抛）
static ObjModule* load_bundle_bytes(const unsigned char* data, size_t size, const char* who) {
    uint64_t hash = fnv1a64(data, size);
    ObjModule* cached = find_cached_bundle(hash);
    if (cached) return cached;

    ObjModule* mod = NULL;
    char* version = NULL;
    SerializeResult r = module_bundle_deserialize_from_memory(data, size, &mod, &version);
    if (r != SERIALIZE_OK || !mod) {
        free(version);
        char msg[512];
        char detail[320];
        bundle_error_text(r != SERIALIZE_OK ? r : SERIALIZE_ERR_FORMAT, detail, sizeof(detail));
        snprintf(msg, sizeof(msg), "%s: %s", who, detail);
        native_throw_error(msg);
        return NULL;
    }
    if (vm_ensure_module_initialized(mod) != 0) {
        // 初始化异常已挂在当前 VM 上（native_throw_error / 运行期异常）
        free(version);
        return NULL;
    }
    remember_bundle(hash, mod, version);
    return mod;
}

static int as_binary_string(Value v, const char** chars, int* len) {
    if (!val_is_obj(v) || val_as_obj(v)->type != OBJ_STRING) return 0;
    ObjString* s = (ObjString*)val_as_obj(v);
    *chars = s->chars;
    *len = s->len;
    return 1;
}

// modules.load_bytes(data) -> 模块句柄（any）
static Value modules_load_bytes_func(int argc, Value* args) {
    (void)argc;
    const char* chars = NULL;
    int len = 0;
    if (!as_binary_string(args[0], &chars, &len)) {
        native_throw_error("modules.load_bytes: 需要字节串参数");
        return val_null();
    }
    if (current_exec_vm && current_exec_vm != &vm) {
        native_throw_error("modules.load_bytes: 只能在主线程加载模块包");
        return val_null();
    }
    ObjModule* mod = load_bundle_bytes((const unsigned char*)chars, (size_t)len, "modules.load_bytes");
    if (!mod) return val_null();
    return val_obj((Object*)mod);
}

// modules.load_file(path) -> 模块句柄（any）
static Value modules_load_file_func(int argc, Value* args) {
    (void)argc;
    if (!val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_STRING) {
        native_throw_error("modules.load_file: 需要文件路径字符串");
        return val_null();
    }
    const char* path = ((ObjString*)val_as_obj(args[0]))->chars;
    if (current_exec_vm && current_exec_vm != &vm) {
        native_throw_error("modules.load_file: 只能在主线程加载模块包");
        return val_null();
    }
#ifdef _WIN32
    wchar_t* wp = utf8_to_utf16(path);
    if (!wp) {
        native_throw_error("modules.load_file: 路径编码转换失败");
        return val_null();
    }
    FILE* f = _wfopen(wp, L"rb");
    free(wp);
#else
    FILE* f = fopen(path, "rb");
#endif
    if (!f) {
        native_throw_error("modules.load_file: 文件打不开");
        return val_null();
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) {
        fclose(f);
        native_throw_error("modules.load_file: 文件大小无效");
        return val_null();
    }
    unsigned char* buf = (unsigned char*)malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        native_throw_error("modules.load_file: 内存不足");
        return val_null();
    }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (rd != (size_t)sz) {
        free(buf);
        native_throw_error("modules.load_file: 读取文件不完整");
        return val_null();
    }
    ObjModule* mod = load_bundle_bytes(buf, (size_t)sz, "modules.load_file");
    free(buf);
    if (!mod) return val_null();
    return val_obj((Object*)mod);
}

// modules.verify(data) -> bool
static Value modules_verify_func(int argc, Value* args) {
    (void)argc;
    const char* chars = NULL;
    int len = 0;
    if (!as_binary_string(args[0], &chars, &len)) {
        native_throw_error("modules.verify: 需要字节串参数");
        return val_bool(false);
    }
    SerializeResult r = module_bundle_verify_from_memory((const uint8_t*)chars, (size_t)len);
    return val_bool(r == SERIALIZE_OK);
}

// 取模块对象（不是模块 ⇒ 抛错返回 NULL）
static ObjModule* as_module(Value v, const char* who) {
    if (!val_is_obj(v) || val_as_obj(v)->type != OBJ_MODULE) {
        char msg[160];
        snprintf(msg, sizeof(msg), "%s: 参数不是模块句柄（请用 modules.load_* 的返回值）", who);
        native_throw_error(msg);
        return NULL;
    }
    return (ObjModule*)val_as_obj(v);
}

// modules.call(mod, name, args) -> any
static Value modules_call_func(int argc, Value* args) {
    (void)argc;
    ObjModule* mod = as_module(args[0], "modules.call");
    if (!mod) return val_null();
    if (!val_is_obj(args[1]) || val_as_obj(args[1])->type != OBJ_STRING) {
        native_throw_error("modules.call: 第 2 个参数需要字符串（导出名）");
        return val_null();
    }
    const char* name = ((ObjString*)val_as_obj(args[1]))->chars;

    int nargs = 0;
    Value* argv = NULL;
    if (!val_is_obj(args[2]) || val_as_obj(args[2])->type != OBJ_ARRAY) {
        native_throw_error("modules.call: 第 3 个参数需要 Array（实参列表）");
        return val_null();
    }
    ObjArray* arr = (ObjArray*)val_as_obj(args[2]);
    nargs = arr->count;
    if (nargs > 0) {
        argv = (Value*)malloc(sizeof(Value) * (size_t)nargs);
        if (!argv) {
            native_throw_error("modules.call: 内存不足");
            return val_null();
        }
        for (int i = 0; i < nargs; i++) argv[i] = arr->elements[i];
    }

    Value out = val_null();
    int ok = vm_call_module_export(mod, name, nargs, argv, &out);
    free(argv);
    if (!ok) return val_null();   // 异常已挂起，由原生边界统一派发
    return out;
}

// 查导出值（要求模块已初始化；找不到返回 null）
static Value module_export_value(ObjModule* mod, const char* name) {
    if (vm_ensure_module_initialized(mod) != 0) return val_null();
    ObjString* key = str_copy(name, (int)strlen(name));
    if (!key) return val_null();
    Value kv = val_obj((Object*)key);
    gc_push_root(&kv);
    Value v = dict_get(mod->exports, kv);
    gc_pop_root();
    return v;
}

// modules.get(mod, name) -> any（读导出值：常量/变量/函数值；不存在给 null）
static Value modules_get_func(int argc, Value* args) {
    (void)argc;
    ObjModule* mod = as_module(args[0], "modules.get");
    if (!mod) return val_null();
    if (!val_is_obj(args[1]) || val_as_obj(args[1])->type != OBJ_STRING) {
        native_throw_error("modules.get: 第 2 个参数需要字符串（导出名）");
        return val_null();
    }
    const char* name = ((ObjString*)val_as_obj(args[1]))->chars;
    Value v = module_export_value(mod, name);
    if ((current_exec_vm ? current_exec_vm : &vm)->has_exception) return val_null();
    return v;
}

// modules.has(mod, name) -> bool
static Value modules_has_func(int argc, Value* args) {
    (void)argc;
    ObjModule* mod = as_module(args[0], "modules.has");
    if (!mod) return val_bool(false);
    if (!val_is_obj(args[1]) || val_as_obj(args[1])->type != OBJ_STRING) {
        native_throw_error("modules.has: 第 2 个参数需要字符串（导出名）");
        return val_bool(false);
    }
    const char* name = ((ObjString*)val_as_obj(args[1]))->chars;
    Value v = module_export_value(mod, name);
    if ((current_exec_vm ? current_exec_vm : &vm)->has_exception) return val_bool(false);
    return val_bool(!val_is_null(v));
}

// 往数组尾部追加（写屏障与 object_array.c 同口径 ✓）
static void mb_arr_push(ObjArray* arr, Value v) {
    if (arr->count >= arr->capacity) {
        if (!arr_grow(arr)) return;
    }
    arr->elements[arr->count++] = v;
    gc_write_barrier((Object*)arr, v);
}

// modules.exports(mod) -> Array[string]
static Value modules_exports_func(int argc, Value* args) {
    (void)argc;
    ObjModule* mod = as_module(args[0], "modules.exports");
    if (!mod) return val_null();
    if (vm_ensure_module_initialized(mod) != 0) return val_null();

    ObjArray* arr = arr_new(8);
    if (!arr) {
        native_throw_error("modules.exports: 内存不足");
        return val_null();
    }
    Value av = val_obj((Object*)arr);
    gc_push_root(&av);
    ObjDict* d = mod->exports;
    if (d) {
        for (int i = 0; i < d->order_count; i++) {
            Value key = d->order[i];
            if (val_is_null(key)) continue;
            if (val_is_null(dict_get(d, key))) continue;   // 未补填占位（初始化未完成/非导出）
            if (val_is_obj(key) && val_as_obj(key)->type == OBJ_STRING) {
                ObjString* s = (ObjString*)val_as_obj(key);
                ObjString* cp = str_new(s->chars, s->len);
                if (cp) mb_arr_push(arr, val_obj((Object*)cp));
            }
        }
    }
    gc_pop_root();
    return av;
}

// 运行期值 → 类型名（meta 的值导出用，尽力而为）
static const char* meta_value_type_name(Value v) {
    if (val_is_null(v)) return "null";
    if (val_is_bool(v)) return "bool";
    if (val_is_int(v)) return "int";
    if (val_is_float(v)) return "float";
    if (val_is_string(v)) return "string";
    if (val_is_obj(v)) {
        switch (val_as_obj(v)->type) {
            case OBJ_BIGINT:   return "bigint";
            case OBJ_ARRAY:    return "array";
            case OBJ_DICT:     return "dict";
            case OBJ_FUNCTION: case OBJ_CLOSURE: return "function";
            case OBJ_NATIVE:   return "native";
            case OBJ_BOUND_METHOD: return "method";
            case OBJ_STRUCT:   return "struct";
            case OBJ_STRUCT_DEF: return "struct_type";
            case OBJ_ENUM_DEF: return "enum_type";
            default: return "object";
        }
    }
    return "any";
}

// 把一个导出值渲染成签名串：函数 → `name(t1, t2): ret`，原生/绑定 → `name(...)`，
// 值导出 → `name = type`。（param_types / return_types 已随 .lenm 序列化 ✓）
static ObjString* meta_signature(const char* name, Value ev) {
    char buf[512];
    int off = 0;
    ObjFunction* fn = NULL;
    int is_native_like = 0;
    if (val_is_obj(ev)) {
        ObjType t = val_as_obj(ev)->type;
        if (t == OBJ_FUNCTION) fn = (ObjFunction*)val_as_obj(ev);
        else if (t == OBJ_CLOSURE) fn = ((ObjClosure*)val_as_obj(ev))->function;
        else if (t == OBJ_NATIVE || t == OBJ_BOUND_METHOD) is_native_like = 1;
    }

    if (fn) {
        off += snprintf(buf + off, sizeof(buf) - (size_t)off, "%s(", name);
        if (fn->param_types) {
            for (int i = 0; i < fn->arity; i++) {
                off += snprintf(buf + off, sizeof(buf) - (size_t)off, "%s%s",
                                i > 0 ? ", " : "", type_kind_to_string(fn->param_types[i]));
            }
        }
        off += snprintf(buf + off, sizeof(buf) - (size_t)off, ")");
        if (fn->return_count == 0) {
            off += snprintf(buf + off, sizeof(buf) - (size_t)off, ": void");
        } else if (fn->return_count >= 1 && fn->return_types) {
            off += snprintf(buf + off, sizeof(buf) - (size_t)off, ": %s",
                            type_kind_to_string(fn->return_types[0]));
        } else {
            off += snprintf(buf + off, sizeof(buf) - (size_t)off, ": any");
        }
    } else if (is_native_like) {
        off += snprintf(buf, sizeof(buf), "%s(...)", name);
    } else {
        off += snprintf(buf, sizeof(buf), "%s = %s", name, meta_value_type_name(ev));
    }
    return str_new(buf, off);
}

// modules.meta(mod) -> Dict{ name:string, exports:Array[string] }
// 导出签名 manifest（运行时从已加载模块的函数 param_types/return_types 提取，
// **不改 .lenm 格式**）。给 IDE / 静态检查 / 未来的 load_pkg 版本协商用。
static Value modules_meta_func(int argc, Value* args) {
    (void)argc;
    ObjModule* mod = as_module(args[0], "modules.meta");
    if (!mod) return val_null();
    if (vm_ensure_module_initialized(mod) != 0) return val_null();

    // 先建好要用的键/值，全部挂根，再组装 dict（dict_set 扩容 malloc 失败会触发 GC）
    ObjString* k_name = str_new("name", 4);
    ObjString* k_exports = str_new("exports", 7);
    ObjString* k_version = str_new("version", 7);
    Value namev = val_obj((Object*)str_copy(mod->name ? mod->name : "",
                                           (int)(mod->name ? strlen(mod->name) : 0)));
    int bidx = find_bundle_index(mod);
    const char* bver = (bidx >= 0 && g_bundles[bidx].version) ? g_bundles[bidx].version : "";
    Value versionv = val_obj((Object*)str_copy(bver, (int)strlen(bver)));
    ObjArray* arr = arr_new(8);
    Value arrv = val_obj((Object*)arr);
    gc_push_root(&arrv);
    gc_push_root(&namev);
    gc_push_root(&versionv);

    ObjDict* d = mod->exports;
    if (d) {
        for (int i = 0; i < d->order_count; i++) {
            Value key = d->order[i];
            if (val_is_null(key)) continue;
            Value ev = dict_get(d, key);
            if (val_is_null(ev)) continue;
            if (!val_is_obj(key) || val_as_obj(key)->type != OBJ_STRING) continue;
            const char* ename = ((ObjString*)val_as_obj(key))->chars;
            ObjString* sig = meta_signature(ename, ev);
            if (sig) mb_arr_push(arr, val_obj((Object*)sig));
        }
    }
    // 组装 dict：meta、键都先 root 再 dict_set（dict_set 扩容 malloc 失败会触发 GC）
    ObjDict* meta = dict_new(4);
    Value metav = val_obj((Object*)meta);
    Value k_name_v = val_obj((Object*)k_name);
    Value k_exports_v = val_obj((Object*)k_exports);
    Value k_version_v = val_obj((Object*)k_version);
    gc_push_root(&metav);
    gc_push_root(&k_name_v);
    gc_push_root(&k_exports_v);
    gc_push_root(&k_version_v);
    dict_set(meta, k_name_v, namev);
    dict_set(meta, k_exports_v, arrv);
    dict_set(meta, k_version_v, versionv);
    gc_pop_root();   // k_version_v
    gc_pop_root();   // k_exports_v
    gc_pop_root();   // k_name_v
    gc_pop_root();   // metav
    gc_pop_root();   // versionv
    gc_pop_root();   // namev
    gc_pop_root();   // arrv
    return metav;
}

// modules.version(mod) -> string（.lenm header 里的版本字符串；旧包/未缓存给 ""）
static Value modules_version_func(int argc, Value* args) {
    (void)argc;
    if (!val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_MODULE) {
        native_throw_error("modules.version: 参数不是模块句柄（请用 modules.load_* 的返回值）");
        return val_null();
    }
    ObjModule* mod = (ObjModule*)val_as_obj(args[0]);
    int idx = find_bundle_index(mod);
    const char* v = (idx >= 0 && g_bundles[idx].version) ? g_bundles[idx].version : "";
    return val_obj((Object*)str_copy(v, (int)strlen(v)));
}

// modules.unload(mod) -> bool
// 从缓存移除并解除对该模块的 GC 根引用。语义：
//   · 之后同一份字节再 load_bytes/load_file 会**重新反序列化**（新模块、新状态）；
//   · 若调用方也不再持有句柄，模块对象可被 GC 回收（否则缓存会一直 root 住它，
//     长驻进程热更新会只涨不降 ✗ —— 这是本接口存在的原因）。
static Value modules_unload_func(int argc, Value* args) {
    (void)argc;
    if (!val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_MODULE) {
        native_throw_error("modules.unload: 参数不是模块句柄（请用 modules.load_* 的返回值）");
        return val_bool(false);
    }
    ObjModule* mod = (ObjModule*)val_as_obj(args[0]);
    int idx = find_bundle_index(mod);
    if (idx < 0) return val_bool(false);
    // 释放版本字符串，再用最后一个元素填补，保持数组紧凑
    free(g_bundles[idx].version);
    g_bundles[idx] = g_bundles[g_bundle_count - 1];
    g_bundle_count--;
    return val_bool(true);
}

// modules.abi() -> int
static Value modules_abi_func(int argc, Value* args) {
    (void)argc; (void)args;
    return val_int(LENO_MODULE_ABI_VERSION);
}

void modules_init_module(void) {
    TypeKind str_t[] = { TYPE_STRING };
    TypeKind any_t[] = { TYPE_ANY };
    TypeKind any_str_t[] = { TYPE_ANY, TYPE_STRING };
    TypeKind call_t[] = { TYPE_ANY, TYPE_STRING, TYPE_ANY };

    native_register_module_method("modules", "load_bytes", modules_load_bytes_func,
                                  &NATIVE_T_ANY, NATIVE_FIXED(str_t));
    native_register_module_method("modules", "load_file", modules_load_file_func,
                                  &NATIVE_T_ANY, NATIVE_FIXED(str_t));
    native_register_module_method("modules", "verify", modules_verify_func,
                                  &NATIVE_T_BOOL, NATIVE_FIXED(str_t));
    native_register_module_method("modules", "call", modules_call_func,
                                  &NATIVE_T_ANY, NATIVE_FIXED(call_t));
    native_register_module_method("modules", "get", modules_get_func,
                                  &NATIVE_T_ANY, NATIVE_FIXED(any_str_t));
    native_register_module_method("modules", "has", modules_has_func,
                                  &NATIVE_T_BOOL, NATIVE_FIXED(any_str_t));
    native_register_module_method("modules", "exports", modules_exports_func,
                                  &NATIVE_T_ARR_STRING, NATIVE_FIXED(any_t));
    native_register_module_method("modules", "meta", modules_meta_func,
                                  &NATIVE_T_ANY, NATIVE_FIXED(any_t));
    native_register_module_method("modules", "version", modules_version_func,
                                  &NATIVE_T_STRING, NATIVE_FIXED(any_t));
    native_register_module_method("modules", "unload", modules_unload_func,
                                  &NATIVE_T_BOOL, NATIVE_FIXED(any_t));
    native_register_module_method("modules", "abi", modules_abi_func,
                                  &NATIVE_T_INT, NATIVE_FIXED_NONE(0));
}
