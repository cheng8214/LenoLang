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
//   modules.load_pkg(name, dir, version_req)   → any（按包名+版本在目录选 .lenm）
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
#ifndef _WIN32
#include <dirent.h>   // load_pkg 目录扫描（POSIX）
#endif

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
        case SERIALIZE_ERR_CHECKSUM: base = "模块包校验和不符（下载不完整/磁盘损坏/被篡改）"; break;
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

// 从磁盘路径读 .lenm 并加载（load_file / load_pkg 共用）
static Value load_file_by_path(const char* path) {
    if (current_exec_vm && current_exec_vm != &vm) {
        native_throw_error("只能在主线程加载模块包（modules.load_*）");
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

// modules.load_file(path) -> 模块句柄（any）
static Value modules_load_file_func(int argc, Value* args) {
    (void)argc;
    if (!val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_STRING) {
        native_throw_error("modules.load_file: 需要文件路径字符串");
        return val_null();
    }
    const char* path = ((ObjString*)val_as_obj(args[0]))->chars;
    return load_file_by_path(path);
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

// 签名拼接：安全追加（截断时不越界；off 始终 clamp 在 [0, cap-1]）
// ★ 2026-12-31：原实现用 `off += snprintf(buf+off, sizeof(buf)-off, ...)` —— snprintf 返回
//   "本该写入的长度"，一旦截断 off 会超过 sizeof(buf)，下一轮 `sizeof - off` 无符号下溢
//   成巨大 size ⇒ buf+off 越界写（导出名/参数很多或畸形元数据时崩溃）。
static void meta_cat(char* buf, int cap, int* off, const char* s) {
    if (!s) s = "";
    int cur = *off;
    if (cur < 0) cur = 0;
    if (cur >= cap - 1) { *off = cap - 1; return; }
    size_t avail = (size_t)(cap - cur);
    size_t n = strlen(s);
    if (n >= avail) n = avail - 1;
    if (n > 0) memcpy(buf + cur, s, n);
    buf[cur + (int)n] = '\0';
    *off = cur + (int)n;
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
        meta_cat(buf, (int)sizeof(buf), &off, name);
        meta_cat(buf, (int)sizeof(buf), &off, "(");
        // ★ 2026-12-31：正常包 arity ≤ MAX_ARITY（反序列化已校验），这里再兜一层，
        //   防止异常 arity（如被变异的 .lenm）带着循环跑到 param_types 之外
        int np = fn->arity;
        if (np > MAX_ARITY) np = MAX_ARITY;
        if (fn->param_types) {
            for (int i = 0; i < np; i++) {
                if (i > 0) meta_cat(buf, (int)sizeof(buf), &off, ", ");
                meta_cat(buf, (int)sizeof(buf), &off, type_kind_to_string(fn->param_types[i]));
            }
        }
        meta_cat(buf, (int)sizeof(buf), &off, ")");
        if (fn->return_count == 0) {
            meta_cat(buf, (int)sizeof(buf), &off, ": void");
        } else if (fn->return_count >= 1 && fn->return_types) {
            meta_cat(buf, (int)sizeof(buf), &off, ": ");
            meta_cat(buf, (int)sizeof(buf), &off, type_kind_to_string(fn->return_types[0]));
        } else {
            meta_cat(buf, (int)sizeof(buf), &off, ": any");
        }
    } else if (is_native_like) {
        meta_cat(buf, (int)sizeof(buf), &off, name);
        meta_cat(buf, (int)sizeof(buf), &off, "(...)");
    } else {
        meta_cat(buf, (int)sizeof(buf), &off, name);
        meta_cat(buf, (int)sizeof(buf), &off, " = ");
        meta_cat(buf, (int)sizeof(buf), &off, meta_value_type_name(ev));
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

// ---------------- modules.load_pkg：按包名 + 版本在目录里选 .lenm ----------------
// 目录里放 `<name>@<version>.lenm`，load_pkg 按 version_req 挑一个加载。
//   version_req: "" / "*" = 最新；"1.2.3" = 精确；">=1.2.3" = 最低。
// 加载后核对 meta.name / meta.version 与请求一致（fail-closed）。

#ifdef _WIN32
#define PKG_PATH_SEP '\\'
#else
#define PKG_PATH_SEP '/'
#endif

typedef struct {
    char* path;      // 完整路径（malloc）
    char* version;   // 从文件名解析出的版本（malloc）
} PkgCandidate;

// 数字点分版本比较：a<b → -1，a==b → 0，a>b → 1。
// 只比较数字段（缺失段按 0）；遇 '-'（预发布）或结尾即停 —— 预发布后缀不参与数值比较。
// ★ 2026-12-31 修复：版本串含非数字非 '.' 非 '-' 的字符（如 `ver@1.a.lenm`）时，
//   旧实现两边指针都不前进 ⇒ 死循环（`load_pkg(name, dir, ">=1.b")` 直接挂死）。
//   现在遇到非法字符按剩余串字典序定序并返回，保证每轮要么前进、要么返回。
//   同时数字段累加做饱和（≥1e15 后不再放大），避免超长数字版本触发 long 溢出 UB。
static int pkg_ver_cmp(const char* a, const char* b) {
    while (1) {
        long na = 0, nb = 0;
        while (*a >= '0' && *a <= '9') {
            if (na < 100000000000000L) na = na * 10 + (long)(*a - '0');
            a++;
        }
        while (*b >= '0' && *b <= '9') {
            if (nb < 100000000000000L) nb = nb * 10 + (long)(*b - '0');
            b++;
        }
        if (na < nb) return -1;
        if (na > nb) return 1;
        int a_end = (*a == '\0' || *a == '-');
        int b_end = (*b == '\0' || *b == '-');
        if (a_end && b_end) return 0;
        if (a_end) return -1;   // a 已结束 / 预发布，b 还有数字段 → a < b
        if (b_end) return 1;
        int a_dot = (*a == '.');
        int b_dot = (*b == '.');
        if (a_dot) a++;
        if (b_dot) b++;
        if (!a_dot && !b_dot) {
            int c = strcmp(a, b);
            return c < 0 ? -1 : (c > 0 ? 1 : 0);
        }
    }
}

// version_req 是否接受 ver："" / "*" = 任意；">=x" = 最低；否则精确相等
static int pkg_req_ok(const char* req, const char* ver) {
    if (!req || !req[0] || strcmp(req, "*") == 0) return 1;
    if (strncmp(req, ">=", 2) == 0) return pkg_ver_cmp(ver, req + 2) >= 0;
    return strcmp(req, ver) == 0;
}

// 扫描 dir 下 `<name>@*.lenm`，收集候选（返回 1 = 有候选；候选数组由调用方释放）
static int pkg_collect(const char* dir, const char* name, PkgCandidate** out, int* out_count) {
    *out = NULL; *out_count = 0;
    int cap = 0, cnt = 0;
    PkgCandidate* arr = NULL;

    size_t dlen = strlen(dir);
    int has_sep = (dlen > 0 && (dir[dlen-1] == '/' || dir[dlen-1] == '\\'));
    char sep[2] = { (char)PKG_PATH_SEP, '\0' };
    const char* seps = has_sep ? "" : sep;
    char pattern[MAX_PATH_LEN];
    snprintf(pattern, sizeof(pattern), "%s%s%s@*.lenm", dir, seps, name);

#ifdef _WIN32
    wchar_t* wp = utf8_to_utf16(pattern);
    if (!wp) return 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wp, &fd);
    free(wp);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char fname[MAX_PATH_LEN];
        WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, fname, sizeof(fname), NULL, NULL);
        const char* at = strchr(fname, '@');
        if (!at) continue;
        const char* vstart = at + 1;
        size_t vlen = strlen(vstart);
        if (vlen > 5 && strcmp(vstart + vlen - 5, ".lenm") == 0) vlen -= 5;
        if (vlen == 0) continue;
        if (cnt >= cap) {
            int nc = cap ? cap * 2 : 8;
            PkgCandidate* na = (PkgCandidate*)realloc(arr, (size_t)nc * sizeof(PkgCandidate));
            if (!na) break;
            arr = na; cap = nc;
        }
        char full[MAX_PATH_LEN];
        snprintf(full, sizeof(full), "%s%s%s", dir, seps, fname);
        arr[cnt].path = strdup(full);
        arr[cnt].version = (char*)malloc(vlen + 1);
        if (arr[cnt].version) { memcpy(arr[cnt].version, vstart, vlen); arr[cnt].version[vlen] = '\0'; }
        cnt++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
#else
    DIR* d = opendir(dir);
    if (!d) return 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        const char* at = strchr(ent->d_name, '@');
        if (!at) continue;
        const char* vstart = at + 1;
        size_t vlen = strlen(vstart);
        if (vlen > 5 && strcmp(vstart + vlen - 5, ".lenm") == 0) vlen -= 5;
        if (vlen == 0) continue;
        if (cnt >= cap) {
            int nc = cap ? cap * 2 : 8;
            PkgCandidate* na = (PkgCandidate*)realloc(arr, (size_t)nc * sizeof(PkgCandidate));
            if (!na) break;
            arr = na; cap = nc;
        }
        char full[MAX_PATH_LEN];
        snprintf(full, sizeof(full), "%s%s%s", dir, seps, ent->d_name);
        arr[cnt].path = strdup(full);
        arr[cnt].version = (char*)malloc(vlen + 1);
        if (arr[cnt].version) { memcpy(arr[cnt].version, vstart, vlen); arr[cnt].version[vlen] = '\0'; }
        cnt++;
    }
    closedir(d);
#endif
    *out = arr; *out_count = cnt;
    return cnt > 0;
}

static void pkg_candidates_free(PkgCandidate* arr, int cnt) {
    for (int i = 0; i < cnt; i++) { free(arr[i].path); free(arr[i].version); }
    free(arr);
}

// 从候选里挑最合适的版本（返回下标；-1 = 没有满足 req 的）
static int pkg_select(PkgCandidate* arr, int cnt, const char* req) {
    int best = -1;
    for (int i = 0; i < cnt; i++) {
        if (!pkg_req_ok(req, arr[i].version)) continue;
        if (best < 0 || pkg_ver_cmp(arr[i].version, arr[best].version) > 0) best = i;
    }
    return best;
}

// modules.load_pkg(name, dir, version_req) -> any
static Value modules_load_pkg_func(int argc, Value* args) {
    (void)argc;
    if (!val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_STRING ||
        !val_is_obj(args[1]) || val_as_obj(args[1])->type != OBJ_STRING ||
        !val_is_obj(args[2]) || val_as_obj(args[2])->type != OBJ_STRING) {
        native_throw_error("modules.load_pkg: 需要 (name, dir, version_req) 三个字符串参数");
        return val_null();
    }
    const char* name = ((ObjString*)val_as_obj(args[0]))->chars;
    const char* dir  = ((ObjString*)val_as_obj(args[1]))->chars;
    const char* req  = ((ObjString*)val_as_obj(args[2]))->chars;

    PkgCandidate* arr = NULL;
    int cnt = 0;
    if (!pkg_collect(dir, name, &arr, &cnt)) {
        char msg[320];
        snprintf(msg, sizeof(msg), "modules.load_pkg: 目录 '%s' 下找不到包 '%s' 的 .lenm（需形如 %s@<version>.lenm）",
                 dir, name, name);
        native_throw_error(msg);
        return val_null();
    }
    int idx = pkg_select(arr, cnt, req);
    if (idx < 0) {
        char msg[320];
        snprintf(msg, sizeof(msg), "modules.load_pkg: 包 '%s' 没有满足版本要求 '%s' 的版本（可用: ",
                 name, req);
        size_t off = strlen(msg);
        for (int i = 0; i < cnt && off + 32 < sizeof(msg); i++) {
            off += (size_t)snprintf(msg + off, sizeof(msg) - off, "%s%s", i ? "," : "", arr[i].version);
        }
        off += (size_t)snprintf(msg + off, sizeof(msg) - off, "）");
        pkg_candidates_free(arr, cnt);
        native_throw_error(msg);
        return val_null();
    }
    char* chosen = arr[idx].path;
    char* ver = arr[idx].version;
    arr[idx].path = NULL; arr[idx].version = NULL;   // 借出，稍后自释放
    pkg_candidates_free(arr, cnt);

    Value h = load_file_by_path(chosen);
    free(chosen);
    if (val_is_null(h)) { free(ver); return val_null(); }   // 异常已挂起

    // 核对 name / version 与请求一致（fail-closed）
    ObjModule* mod = (ObjModule*)val_as_obj(h);
    if (mod->name && strcmp(mod->name, name) != 0) {
        char msg[320];
        snprintf(msg, sizeof(msg), "modules.load_pkg: 包 '%s' 的模块名是 '%s'，与请求不符",
                 name, mod->name ? mod->name : "?");
        free(ver);
        native_throw_error(msg);
        return val_null();
    }
    int bidx = find_bundle_index(mod);
    const char* bver = (bidx >= 0 && g_bundles[bidx].version) ? g_bundles[bidx].version : "";
    if (strcmp(bver, ver) != 0) {
        char msg[320];
        snprintf(msg, sizeof(msg), "modules.load_pkg: 包 '%s' 的版本 '%s' 与文件名版本 '%s' 不符",
                 name, bver, ver);
        free(ver);
        native_throw_error(msg);
        return val_null();
    }
    free(ver);
    return h;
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
    // ★ 2027-01-01：卸载钩子 —— 模块导出了 `_unload()` 就先调用（清理 listener/线程/临时文件）。
    //   钩子自己抛错**不阻断卸载**（清掉异常继续）：坏插件的清理失败不能卡死宿主的资源回收；
    //   反过来，宿主也不该在钩子里做强同步等待（钩子应尽快返回）。
    {
        Value hook_out = val_null();
        if (!vm_call_module_export(mod, "_unload", 0, NULL, &hook_out)) {
            VM* vm_ptr = current_exec_vm ? current_exec_vm : &vm;
            vm_ptr->has_exception = 0;
            vm_ptr->exception = val_null();
            vm_ptr->exception_line = 0;
        }
    }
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
    TypeKind pkg_t[] = { TYPE_STRING, TYPE_STRING, TYPE_STRING };

    native_register_module_method("modules", "load_bytes", modules_load_bytes_func,
                                  &NATIVE_T_ANY, NATIVE_FIXED(str_t));
    native_register_module_method("modules", "load_file", modules_load_file_func,
                                  &NATIVE_T_ANY, NATIVE_FIXED(str_t));
    native_register_module_method("modules", "load_pkg", modules_load_pkg_func,
                                  &NATIVE_T_ANY, NATIVE_FIXED(pkg_t));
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
