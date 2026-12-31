#include "include/leno_serialize.h"
#include "include/bytecode_verify.h"
#include "include/lenolang.h"
#include "include/module_loader.h"
#include "include/platform.h"
#include "include/leno_dce.h"
#include <string.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/stat.h>

// ============================================================================
// 字节码校验失败的**原因**（2026-11-17，诊断用）
// ----------------------------------------------------------------------------
// deserialize 的四条路径都只返回 SerializeResult（错误码），而错误码表达不了
// "偏移 1289 起的类型规格 kind 非法"这种信息 ⇒ 损坏的 .lenb 只能靠猜（实测手工改一个
// kind 字节，报文只有"结构损坏（错误码 6）"）。
// 做法：留一份文件级静态缓冲 + 访问器，调用方（vm_main 的 report_lenb_failure）多打一行。
// ⚠ 加载是串行路径；万一多线程同时加载，最坏情况是"原因串被后一次覆盖"，不影响正确性。
// ============================================================================
static char g_verify_err[256];

const char* serialize_last_verify_error(void) { return g_verify_err; }

// ★ 2026-12-30：模块包 verify 模式 —— 只反序列化校验，不注册进 loaded_modules、
//   不因 MODULE_REF 找不到而失败（verify 时各模块无先后/全局注册副作用）
static int g_bundle_verify_only = 0;

// 校验一个 chunk；失败时把原因写进 g_verify_err
static int verify_chunk_report(const Chunk* chunk, int local_count) {
    int bad = -1;
    if (bytecode_verify_chunk_ex(chunk, local_count, &bad, g_verify_err, (int)sizeof(g_verify_err))) {
        return 1;
    }
    if (g_verify_err[0] == '\0') {
        snprintf(g_verify_err, sizeof(g_verify_err),
                 "字节码校验失败（首个可疑位置：偏移 %d）", bad);
    }
    return 0;
}

#ifdef _WIN32
#include <windows.h>
#endif

// 跨平台 stat：Windows 上使用 _wstat + UTF-8 转宽字符，解决中文路径问题
static int leno_stat(const char* path, struct stat* st) {
#ifdef _WIN32
    wchar_t* wpath = utf8_to_utf16(path);
    if (!wpath) return -1;
    int ret = _wstat(wpath, (struct _stat*)st);
    free(wpath);
    return ret;
#else
    return stat(path, st);
#endif
}

// 跨平台 fopen：Windows 上使用 _wfopen + UTF-8 转宽字符，解决中文路径问题
static FILE* leno_fopen(const char* path, const char* mode) {
#ifdef _WIN32
    wchar_t* wpath = utf8_to_utf16(path);
    if (!wpath) return NULL;
    wchar_t* wmode = utf8_to_utf16(mode);
    if (!wmode) { free(wpath); return NULL; }
    FILE* fp = _wfopen(wpath, wmode);
    free(wpath);
    free(wmode);
    return fp;
#else
    return fopen(path, mode);
#endif
}

static char** serialized_modules = NULL;
static int serialized_module_count = 0;
static int serialized_module_capacity = 0;

static int is_module_serialized(const char* path) {
    for (int i = 0; i < serialized_module_count; i++) {
        if (serialized_modules[i] && strcmp(serialized_modules[i], path) == 0) return 1;
    }
    return 0;
}

static void mark_module_serialized(const char* path) {
    if (serialized_module_count >= serialized_module_capacity) {
        serialized_module_capacity = serialized_module_capacity == 0 ? 16 : serialized_module_capacity * 2;
        serialized_modules = (char**)realloc(serialized_modules, serialized_module_capacity * sizeof(char*));
    }
    serialized_modules[serialized_module_count++] = strdup(path);
}

static void clear_serialized_modules(void) {
    for (int i = 0; i < serialized_module_count; i++) {
        free(serialized_modules[i]);
    }
    free(serialized_modules);
    serialized_modules = NULL;
    serialized_module_count = 0;
    serialized_module_capacity = 0;
}

// ============================================================================
// 模块缓存依赖收集
// 序列化单个模块到缓存文件时，需记录其常量池中引用的其他模块路径（以
// CONST_TAG_MODULE_REF 形式存储），以便反序列化时先递归 pre-load 依赖。
// ============================================================================
static int cache_serialize_active = 0;
static char** cache_dep_paths = NULL;
static int cache_dep_count = 0;
static int cache_dep_capacity = 0;

static void cache_dep_paths_add(const char* path) {
    if (!path) return;
    // 去重
    for (int i = 0; i < cache_dep_count; i++) {
        if (cache_dep_paths[i] && strcmp(cache_dep_paths[i], path) == 0) return;
    }
    if (cache_dep_count >= cache_dep_capacity) {
        cache_dep_capacity = cache_dep_capacity == 0 ? 16 : cache_dep_capacity * 2;
        cache_dep_paths = (char**)realloc(cache_dep_paths, cache_dep_capacity * sizeof(char*));
    }
    cache_dep_paths[cache_dep_count++] = strdup(path);
}

static void cache_dep_paths_clear(void) {
    for (int i = 0; i < cache_dep_count; i++) {
        free(cache_dep_paths[i]);
    }
    free(cache_dep_paths);
    cache_dep_paths = NULL;
    cache_dep_count = 0;
    cache_dep_capacity = 0;
}

// ============================================================================
// XOR 字符串编码密钥
// ============================================================================

static const uint8_t XOR_KEY[] = {0x4C, 0x45, 0x4E, 0x4F}; // "LENO"
#define XOR_KEY_LEN 4

static void xor_encode_decode(uint8_t* data, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) {
        data[i] ^= XOR_KEY[i % XOR_KEY_LEN];
    }
}

// ============================================================================
// 内部辅助：写入缓冲区
// ============================================================================

// ============================================================================
// 字符串去重（interning）—— T17 ①（2026-10-12，见 LenoDocsSrc/site/待办与路线图.html §T17）
// ============================================================================
// **为什么**：字符串载荷段占 `.lenb` 的 23~33%，而其中**重复的**占 54.7%（minilang）/
//   84.5%（pvz）（2026-09-24 实测 ✓）⇒ 同一个字符串只写一次载荷、后续只写一个 id，
//   就能把这段几乎整体省掉 ✓
//
// **编码**（刻意保持"每个字符串都以 u32 开头" ⇒ 读侧只多一个分支 ✓）：
//   · 新串：`u32 len`（**高位 = 0**）+ XOR 载荷 —— 与旧版**逐字节相同** ✓
//   · 重复：`u32 (len | 0x80000000)` + `u32 id`（id = **第几次出现的"新串"**，从 0 起 ✓）
//   · `len == 0`（空串）与 `len >= 2^31`（借不到高位）：始终按新串写 ✓（省不了字节，也无风险 ✓）
//
// **作用域（两侧必须一致）**：去重表挂在 **WriteBuffer / DeserializeCtx** 上（不是全局 ✓）。
//   两侧只要"调用 `wb_write_string` / `ctx_read_string` 的**顺序**一致"就对得上 ✓
//   ⚠ 与**字节位置无关** —— 所以 `.modc` 那种"body 临时 buffer + 外层 header"的写法要当心：
//     写侧 body 用自己的表（从 0 编号），读侧却是**一个 ctx** ⇒ 读 body 前必须
//     `ctx_intern_reset()` ✓（读侧那一处已按此处理 ✓）
//   ⚠ 哈希只在**写侧**要（读侧按 id 取 ✓）；两侧都不做"字符串内容表" ✓
//
// **失败降级**：内存不足 ⇒ 表退回 NULL / slot_count = 0 ⇒ **只是不去重**，格式与正确性
//   完全不受影响 ✓（宁可不省字节，也不能写坏格式 ✓）
#define INTERN_REF_FLAG 0x80000000u

// **只有 `len >= 5` 才参与去重**（★ 算术理由，别改成"全部参与" ✗）：
//   · 引用记录 = `u32(len|标志) + u32 id` = **8 字节** ✓（载荷不写 ✓）
//   · 原样写   = `u32 len` + **len 字节载荷** = `4 + len` 字节
//   ⇒ 引用更省 **当且仅当** `len > 4` ✓；`len ≤ 4` 时引用反而更大 ✗（如单字母名 `"x"`：
//     原样 5 B → 引用 8 B ✗）。短名在真实产物里数量不小，所以这条阈值不是洁癖 ✓
//   ⚠ **读侧必须用同一个判据**（`ctx_read_string` 里"读侧登记表"那行 ✓）：
//     id 的编号规则是"第几次出现的新串"，两侧**必须同进同退**，规则写在两侧各一次 ✓
#define INTERN_MIN_LEN 5

typedef struct {
    uint32_t hash;      // FNV-1a（与内容一一对应）
    uint32_t id;        // 0 起的"第几次新串"
    uint32_t len;
    uint32_t off;       // 在这张表的 payload 缓冲里的偏移
} InternEntry;

typedef struct {
    uint8_t* data;
    size_t size;
    size_t capacity;
    // ---- 字符串去重（T17 ①）----
    char*        in_payload;      // 所有**首次出现**的字符串载荷（**明文**，便于 memcmp ✓）
    size_t       in_payload_len;
    size_t       in_payload_cap;
    InternEntry* in_slots;        // 开放寻址哈希槽（容量恒为 2 的幂 ✓）
    uint8_t*     in_used;         // 槽占用标记（1 字节/槽 —— 用标记而不用哨兵值 ⇒ 不歧义 ✓）
    uint32_t     in_slot_count;   // 槽数（0 = 表不可用 ⇒ 不去重 ✓）
    uint32_t     in_count;        // 已插入条数（= 下一个要发的 id ✓）
} WriteBuffer;

static void wb_init(WriteBuffer* wb) {
    wb->capacity = 4096;
    wb->data = (uint8_t*)malloc(wb->capacity);
    wb->size = 0;
    wb->in_payload = NULL;
    wb->in_payload_len = 0;
    wb->in_payload_cap = 0;
    wb->in_slots = NULL;
    wb->in_used = NULL;
    wb->in_slot_count = 0;
    wb->in_count = 0;
}

// 去重表用的 FNV-1a（32 位版；与文件里 64 位的 serialize_source_hash 无关，别混用 ✓）
static uint32_t intern_hash(const char* str, uint32_t len) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < len; i++) {
        h ^= (uint8_t)str[i];
        h *= 16777619u;
    }
    return h;
}

// 扩容（容量 0 → 64，之后翻倍并重插）。**分配失败 ⇒ 表整体置空**（= 这轮不去重 ✓）：
//   正确性不依赖去重 ✓（写侧只是"能省就省"，读侧照样能按原样读回来 ✓）
static void intern_grow(WriteBuffer* wb) {
    uint32_t old_count = wb->in_slot_count;
    InternEntry* old_slots = wb->in_slots;
    uint8_t* old_used = wb->in_used;

    uint32_t new_count = old_count ? old_count * 2 : 64;
    InternEntry* new_slots = (InternEntry*)calloc(new_count, sizeof(InternEntry));
    uint8_t* new_used = (uint8_t*)calloc(new_count, 1);
    if (!new_slots || !new_used) {
        free(new_slots);
        free(new_used);
        free(old_slots);
        free(old_used);
        wb->in_slots = NULL;
        wb->in_used = NULL;
        wb->in_slot_count = 0;
        return;
    }

    wb->in_slots = new_slots;
    wb->in_used = new_used;
    wb->in_slot_count = new_count;

    uint32_t mask = new_count - 1;
    for (uint32_t i = 0; i < old_count; i++) {
        if (old_used && old_used[i]) {
            uint32_t idx = old_slots[i].hash & mask;
            while (wb->in_used[idx]) idx = (idx + 1) & mask;
            wb->in_slots[idx] = old_slots[i];
            wb->in_used[idx] = 1;
        }
    }
    free(old_slots);
    free(old_used);
}

// 查：命中返回 id（≥ 0），否则返回 -1
static int32_t intern_find(WriteBuffer* wb, const char* str, uint32_t len, uint32_t hash) {
    if (!wb->in_slots || !wb->in_used || wb->in_slot_count == 0) return -1;
    uint32_t mask = wb->in_slot_count - 1;
    uint32_t idx = hash & mask;
    while (wb->in_used[idx]) {
        InternEntry* e = &wb->in_slots[idx];
        // ⚠ 必须比**内容**（哈希相同 ≠ 字符串相同 ⇒ 不能只比 hash ✗）
        if (e->hash == hash && e->len == len &&
            memcmp(wb->in_payload + e->off, str, len) == 0) {
            return (int32_t)e->id;
        }
        idx = (idx + 1) & mask;
    }
    return -1;
}

// 插入并返回新 id；失败返回 -1（调用方按"未去重"继续 ✓）
static int32_t intern_insert(WriteBuffer* wb, const char* str, uint32_t len, uint32_t hash) {
    // 装载因子 ≥ 70% 就扩容（保持探测链短 ✓）
    if (wb->in_slot_count == 0 ||
        (wb->in_count + 1) * 10 >= wb->in_slot_count * 7) {
        intern_grow(wb);
        if (wb->in_slot_count == 0) return -1;
    }

    if (wb->in_payload_len + len > wb->in_payload_cap) {
        size_t cap = wb->in_payload_cap ? wb->in_payload_cap * 2 : 4096;
        while (cap < wb->in_payload_len + len) cap *= 2;
        char* grown = (char*)realloc(wb->in_payload, cap);
        if (!grown) return -1;
        wb->in_payload = grown;
        wb->in_payload_cap = cap;
    }

    uint32_t off = (uint32_t)wb->in_payload_len;
    memcpy(wb->in_payload + off, str, len);
    wb->in_payload_len += len;

    uint32_t mask = wb->in_slot_count - 1;
    uint32_t idx = hash & mask;
    while (wb->in_used[idx]) idx = (idx + 1) & mask;
    wb->in_slots[idx].hash = hash;
    wb->in_slots[idx].len = len;
    wb->in_slots[idx].off = off;
    wb->in_slots[idx].id = wb->in_count;
    wb->in_used[idx] = 1;
    return (int32_t)wb->in_count++;
}

static void wb_ensure(WriteBuffer* wb, size_t additional) {
    while (wb->size + additional > wb->capacity) {
        wb->capacity *= 2;
        wb->data = (uint8_t*)realloc(wb->data, wb->capacity);
    }
}

static void wb_write(WriteBuffer* wb, const void* data, size_t len) {
    wb_ensure(wb, len);
    memcpy(wb->data + wb->size, data, len);
    wb->size += len;
}

static void wb_write_u8(WriteBuffer* wb, uint8_t val) {
    wb_write(wb, &val, 1);
}

static void wb_write_u32(WriteBuffer* wb, uint32_t val) {
    uint8_t buf[4];
    buf[0] = (val >> 24) & 0xFF;
    buf[1] = (val >> 16) & 0xFF;
    buf[2] = (val >> 8) & 0xFF;
    buf[3] = val & 0xFF;
    wb_write(wb, buf, 4);
}

static void wb_write_i32(WriteBuffer* wb, int32_t val) {
    wb_write_u32(wb, (uint32_t)val);
}

static void wb_write_u64(WriteBuffer* wb, uint64_t val) {
    uint8_t buf[8];
    for (int i = 7; i >= 0; i--) {
        buf[i] = val & 0xFF;
        val >>= 8;
    }
    wb_write(wb, buf, 8);
}

// varint（LEB128 风格：低 7 位/字节，最高位 = 续位）—— 行号表 RLE 的两个字段用它
// （见 serialize_chunk 的行号表编码）。行号与段长都是小整数，实测比定长 u16 小得多。
static void wb_write_varint(WriteBuffer* wb, uint32_t val) {
    while (val >= 0x80) {
        wb_write_u8(wb, (uint8_t)((val & 0x7F) | 0x80));
        val >>= 7;
    }
    wb_write_u8(wb, (uint8_t)val);
}

static void wb_write_double(WriteBuffer* wb, double val) {
    uint8_t buf[8];
    memcpy(buf, &val, 8);
    wb_write(wb, buf, 8);
}

static void wb_write_string(WriteBuffer* wb, const char* str, uint32_t len) {
    // ★ T17 ①（2026-10-12）：**先试去重** —— 命中就只写 `u32(len|标志) + u32 id`，载荷一个字节都不写 ✓
    //   ⚠ 三个前提：① `len < 2^31`（否则借不到高位当标志 ⇒ 走原样 ✓）；
    //     ② `len >= INTERN_MIN_LEN`（引用 8 B vs 原样 4+len B ⇒ 短串引用反而更大 ✗）；
    //     ③ 读侧用**同一条判据**决定要不要登记 ✓（否则 id 编号两侧错位 ✗）
    if (len >= INTERN_MIN_LEN && len < INTERN_REF_FLAG) {
        uint32_t hash = intern_hash(str, len);
        int32_t hit = intern_find(wb, str, len, hash);
        if (hit >= 0) {
            wb_write_u32(wb, len | INTERN_REF_FLAG);
            wb_write_u32(wb, (uint32_t)hit);
            return;
        }
        // 首次出现：记进表（分配失败**不算错** —— 下次仍会当新串写 ✓ 只是这轮没省下 ✓）
        (void)intern_insert(wb, str, len, hash);
    }

    wb_write_u32(wb, len);
    if (len > 0) {
        // XOR 编码字符串
        uint8_t* encoded = (uint8_t*)malloc(len);
        if (encoded) {
            memcpy(encoded, str, len);
            xor_encode_decode(encoded, len);
            wb_write(wb, encoded, len);
            free(encoded);
        } else {
            wb_write(wb, str, len);
        }
    }
}

static void wb_free(WriteBuffer* wb) {
    free(wb->data);
    wb->data = NULL;
    wb->size = 0;
    wb->capacity = 0;
    // 去重表（T17 ①）也一起释放 —— 两个 buffer（body 临时 buffer + 外层）各自持一份 ✓
    free(wb->in_payload);
    wb->in_payload = NULL;
    wb->in_payload_len = 0;
    wb->in_payload_cap = 0;
    free(wb->in_slots);
    wb->in_slots = NULL;
    free(wb->in_used);
    wb->in_used = NULL;
    wb->in_slot_count = 0;
    wb->in_count = 0;
}

// ============================================================================
// 内部辅助：读取缓冲区
// ============================================================================

static int ctx_read(DeserializeCtx* ctx, void* out, size_t len) {
    if (ctx->pos + len > ctx->size) return 0;
    memcpy(out, ctx->data + ctx->pos, len);
    ctx->pos += len;
    return 1;
}

static int ctx_read_u8(DeserializeCtx* ctx, uint8_t* out) {
    return ctx_read(ctx, out, 1);
}

static int ctx_read_u32(DeserializeCtx* ctx, uint32_t* out) {
    uint8_t buf[4];
    if (!ctx_read(ctx, buf, 4)) return 0;
    *out = ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) |
           ((uint32_t)buf[2] << 8) | buf[3];
    return 1;
}

static int ctx_read_i32(DeserializeCtx* ctx, int32_t* out) {
    uint32_t u;
    if (!ctx_read_u32(ctx, &u)) return 0;
    *out = (int32_t)u;
    return 1;
}

static int ctx_read_u64(DeserializeCtx* ctx, uint64_t* out) {
    uint8_t buf[8];
    if (!ctx_read(ctx, buf, 8)) return 0;
    *out = 0;
    for (int i = 0; i < 8; i++) {
        *out = (*out << 8) | buf[i];
    }
    return 1;
}

// varint 读取（与 wb_write_varint 对称）。最多 5 字节；第 5 字节仍在续位 ⇒ 判损坏（返回 0）。
static int ctx_read_varint(DeserializeCtx* ctx, uint32_t* out) {
    uint32_t val = 0;
    for (int shift = 0; shift < 35; shift += 7) {
        uint8_t b;
        if (!ctx_read_u8(ctx, &b)) return 0;
        val |= (uint32_t)(b & 0x7F) << shift;
        if ((b & 0x80) == 0) {
            *out = val;
            return 1;
        }
    }
    return 0;
}

// ----------------------------------------------------------------------------
// 文件内声明的"个数"必须先过这一关，再拿去 malloc
// ----------------------------------------------------------------------------
// `.lenb` 里的 count 是 u32、完全可被改坏。每个条目在文件里至少占 min_bytes 字节，
// 所以 count > 剩余字节数 / min_bytes 一定是损坏文件。不加这一关就会出现
// ASAN 实测的"请求 ~17GB / out-of-memory"（普通构建则可能 malloc 失败后越界写）。
static uint64_t ctx_remaining(const DeserializeCtx* ctx) {
    return ctx->pos < ctx->size ? (uint64_t)(ctx->size - ctx->pos) : 0;
}

static int ctx_count_fits(const DeserializeCtx* ctx, uint32_t count, uint32_t min_bytes) {
    if (min_bytes == 0) min_bytes = 1;
    return (uint64_t)count <= ctx_remaining(ctx) / (uint64_t)min_bytes;
}

static int ctx_read_double(DeserializeCtx* ctx, double* out) {
    return ctx_read(ctx, out, 8);
}

// ---- 字符串去重（interning）读侧的三个小助手 —— T17 ①（2026-10-12）----
//   ⚠ 表里**只存位置**（off/len），不存字符串本身 ⇒ 没有所有权问题、没有额外分配 ✓
//   ⚠ `ctx_intern_reset` 是 `.modc` 那种"一个 ctx 读多个写入 buffer"的唯一解药：
//     写侧 body 用自己的表（从 id 0 开始编号），读侧读 body 前必须把表归零 ⇒ 否则 id 错位 ✗
static void ctx_intern_reset(DeserializeCtx* ctx) {
    ctx->in_ref_count = 0;
}

static void ctx_intern_free(DeserializeCtx* ctx) {
    free(ctx->in_refs);
    ctx->in_refs = NULL;
    ctx->in_ref_count = 0;
    ctx->in_ref_cap = 0;
}

// 登记一条（id = 下标）。返回 0 = 内存不足（调用方判读取失败 ⇒ fail-closed ✓）
static int ctx_intern_add(DeserializeCtx* ctx, uint32_t off, uint32_t len) {
    if (ctx->in_ref_count >= ctx->in_ref_cap) {
        uint32_t cap = ctx->in_ref_cap ? ctx->in_ref_cap * 2 : 256;
        void* grown = realloc(ctx->in_refs, (size_t)cap * sizeof(*ctx->in_refs));
        if (!grown) return 0;
        ctx->in_refs = (void*)grown;
        ctx->in_ref_cap = cap;
    }
    ctx->in_refs[ctx->in_ref_count].off = off;
    ctx->in_refs[ctx->in_ref_count].len = len;
    ctx->in_ref_count++;
    return 1;
}

static char* ctx_read_string(DeserializeCtx* ctx, uint32_t* out_len) {
    uint32_t raw;
    if (!ctx_read_u32(ctx, &raw)) return NULL;

    // ★ T17 ①：**高位 = 引用** ⇒ 只跟一个 id，载荷在文件里**根本没写第二遍** ✓
    //   自校验两道（都指向"文件损坏"⇒ 直接失败，别往下错读 ✗）：
    //     · id 必须**已经出现过**（id < 已登记条数 ✓）
    //     · 引用里带的长度必须与该条目的长度一致 ✓
    if (raw & INTERN_REF_FLAG) {
        uint32_t len = raw & ~INTERN_REF_FLAG;
        uint32_t id;
        if (!ctx_read_u32(ctx, &id)) return NULL;
        if (!ctx->in_refs || id >= ctx->in_ref_count) return NULL;
        uint32_t off = ctx->in_refs[id].off;
        uint32_t rlen = ctx->in_refs[id].len;
        if (rlen != len) return NULL;
        if ((size_t)off + rlen > ctx->size) return NULL;
        char* str = (char*)malloc(rlen + 1);
        if (!str) return NULL;
        memcpy(str, ctx->data + off, rlen);
        str[rlen] = '\0';
        xor_encode_decode((uint8_t*)str, rlen);
        if (out_len) *out_len = rlen;
        return str;
    }

    // 新串：与旧版逐字节相同（`u32 len` + XOR 载荷 ✓）
    uint32_t len = raw;
    if (out_len) *out_len = len;
    if (len == 0) return strdup("");
    if (ctx->pos + len > ctx->size) return NULL;
    uint32_t payload_off = (uint32_t)ctx->pos;   // ★ 记**载荷位置**（未解码 ⇒ 以后现场解 ✓）
    char* str = (char*)malloc(len + 1);
    if (!str) return NULL;
    memcpy(str, ctx->data + ctx->pos, len);
    str[len] = '\0';
    ctx->pos += len;
    // XOR 解码字符串
    xor_encode_decode((uint8_t*)str, len);
    // ★ 登记（id = 下标；写侧编号规则 = "第几次出现的新串"，与该登记顺序一一对应 ✓）
    //   ⚠ **判据必须与写侧逐字一致**（`len >= INTERN_MIN_LEN` + 高位判定隐含 len < 2^31 ✓）：
    //     写侧只给"够长的串"发 id ⇒ 读侧也只给"够长的串"登记 ⇒ 两侧 id 序列才对齐 ✓
    //     （空串已在上面提前返回 ⇒ 不占 id ✓ 与写侧一致 ✓）
    if (len >= INTERN_MIN_LEN && !ctx_intern_add(ctx, payload_off, len)) return NULL;
    return str;
}

// ============================================================================
// FNV-1a 哈希
// ============================================================================

uint64_t serialize_source_hash(const char* source, size_t len) {
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        hash ^= (uint8_t)source[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

// ============================================================================
// 前向声明
// ============================================================================

static int serialize_constant(WriteBuffer* wb, Value val);
static int deserialize_constant(DeserializeCtx* ctx, Value* out_val);
static int serialize_chunk(WriteBuffer* wb, Chunk* chunk);
static int deserialize_chunk_data(DeserializeCtx* ctx, Chunk* chunk);
static int serialize_scope_data(WriteBuffer* wb, Scope* scope);
static Scope* deserialize_scope_data(DeserializeCtx* ctx);

// ============================================================================
// 常量序列化
// ============================================================================

// ★ 2026-11-15：ARRAY / DICT 字段的**递归声明类型树**（容器套容器）。
//   为什么必须一起序列化：模块缓存 / .lenb 里的 struct 定义若丢掉这棵树，
//   `jsons.fill` 在"从缓存加载的模块"里就会退回单层行为 ⇒ 同一份代码行为随缓存有无而变 ✗
//   写侧格式（自描述递归，与读侧 deserialize_container_meta 对称）：
//     u8 kind；STRUCT/FACE/ENUM ⇒ u8 has_name + 可选 string；ARRAY ⇒ 1 个孩子；DICT ⇒ K、V
static int serialize_container_meta(WriteBuffer* wb, const ContainerTypeMeta* m) {
    if (!m) { wb_write_u8(wb, (uint8_t)TYPE_UNKNOWN); return 1; }
    wb_write_u8(wb, (uint8_t)m->type);
    if (m->type == TYPE_STRUCT || m->type == TYPE_FACE || m->type == TYPE_ENUM) {
        if (m->struct_name) {
            wb_write_u8(wb, 1);
            wb_write_string(wb, m->struct_name, (uint32_t)strlen(m->struct_name));
        } else {
            wb_write_u8(wb, 0);
        }
    } else if (m->type == TYPE_ARRAY) {
        if (!serialize_container_meta(wb, m->element)) return 0;
    } else if (m->type == TYPE_DICT) {
        if (!serialize_container_meta(wb, m->key)) return 0;
        if (!serialize_container_meta(wb, m->value)) return 0;
    } else if (m->type == TYPE_PTR_GENERIC) {
        if (!serialize_container_meta(wb, m->element)) return 0;
    }
    return 1;
}

static int serialize_constant(WriteBuffer* wb, Value val) {
    if (val_is_null(val)) {
        wb_write_u8(wb, CONST_TAG_NULL);
        return 1;
    }
    if (val_is_bool(val)) {
        wb_write_u8(wb, val == TRUE_VAL ? CONST_TAG_TRUE : CONST_TAG_FALSE);
        return 1;
    }
    if (val_is_int(val)) {
        wb_write_u8(wb, CONST_TAG_INT);
        // int48 值范围为 [-2^47, 2^47-1]，必须用 64 位写入；
        // 否则 >= 2^31 的值（如 0x80000000）会被截断为 int32（变成负数）
        wb_write_u64(wb, (uint64_t)val_as_int(val));
        return 1;
    }
    if (val_is_float(val)) {
        wb_write_u8(wb, CONST_TAG_FLOAT);
        wb_write_double(wb, val_as_double(val));
        return 1;
    }
    if (val_is_obj(val)) {
        Object* obj = val_as_obj(val);
        switch (obj->type) {
        case OBJ_STRING: {
            ObjString* str = (ObjString*)obj;
            wb_write_u8(wb, CONST_TAG_STRING);
            wb_write_string(wb, str->chars, (uint32_t)str->len);
            return 1;
        }
        case OBJ_FUNCTION: {
            ObjFunction* func = (ObjFunction*)obj;
            // DCE（方法级死代码消除）：写**入口 .lenb** 时，引用图证明不可达的函数只写
            // 1 字节标签，函数体（含嵌套函数/参数表/名字）全不写 —— 这是本改动体积收益的
            // 唯一来源。只在 dce_active()（= 入口 .lenb）时生效：模块缓存 .lenomc 必须写
            // 完整体（它写在模块编译期间，那时引用图还不完整，且会被反复复用）。
            // 读侧对称：CONST_TAG_DEAD_FUNCTION ⇒ 就地合成"只含一条 OP_RETURN 的最小函数"
            // （真被调到时返回 null，不崩 —— 见 deserialize_constant 里那段的说明）。
            if (dce_active() && !dce_func_is_live(func)) {
                wb_write_u8(wb, CONST_TAG_DEAD_FUNCTION);
                return 1;
            }
            wb_write_u8(wb, CONST_TAG_FUNCTION);
            wb_write_string(wb, func->name, (uint32_t)strlen(func->name));
            wb_write_u32(wb, (uint32_t)func->arity);
            wb_write_u32(wb, (uint32_t)func->upvalue_count);
            wb_write_u32(wb, (uint32_t)func->local_count);
            wb_write_u8(wb, (uint8_t)func->has_try);
            wb_write_u8(wb, (uint8_t)func->is_ctor);
            wb_write_u8(wb, (uint8_t)func->is_async);   // v13：async 标记（运行期判定用）
            wb_write_u32(wb, (uint32_t)func->return_count);
            // 返回值类型数组（编译期已知，供调用点 / 工具链消费）
            uint32_t ret_type_count = 0;
            if (func->return_count > 0 && func->return_types) {
                ret_type_count = (uint32_t)func->return_count;
            }
            wb_write_u32(wb, ret_type_count);
            for (uint32_t i = 0; i < ret_type_count; i++) {
                wb_write_u8(wb, (uint8_t)func->return_types[i]);
            }
            uint32_t param_count = 0;
            if (func->arity > 0 && func->param_types) {
                param_count = (uint32_t)func->arity;
            }
            wb_write_u32(wb, param_count);
            for (uint32_t i = 0; i < param_count; i++) {
                wb_write_u8(wb, (uint8_t)func->param_types[i]);
            }
            // 函数级泛型类型参数
            // ★ 必须**始终**写出 type_param_count 个条目：读端是无条件按个数读取的。
            //   此前多了一个 `&& func->type_param_names` 条件 —— 一旦 type_param_count>0
            //   而 names 数组为空（泛型 struct 的方法就是这样），写端就少写 N 个字符串，
            //   读端却照读，整个流从此错位 ⇒ 反序列化报 FORMAT 错，13 个测试直接失败。
            wb_write_u32(wb, (uint32_t)func->type_param_count);
            for (int i = 0; i < func->type_param_count; i++) {
                const char* tpname = (func->type_param_names && func->type_param_names[i])
                                         ? func->type_param_names[i] : "";
                wb_write_string(wb, tpname, (uint32_t)strlen(tpname));
            }
            // 参数级泛型类型参数名（运行时泛型推断用，如 Ok[T](T val) 的 val）
            // 长度固定为 arity，元素可为 NULL。此前未序列化，导致从 .lenb /
            // 模块缓存加载后 param_generic_names 恒为 NULL，泛型推断静默失效。
            uint32_t pgn_count = 0;
            if (func->arity > 0 && func->param_generic_names) {
                pgn_count = (uint32_t)func->arity;
            }
            wb_write_u32(wb, pgn_count);
            for (uint32_t i = 0; i < pgn_count; i++) {
                if (func->param_generic_names[i]) {
                    wb_write_u8(wb, 1);
                    wb_write_string(wb, func->param_generic_names[i],
                        (uint32_t)strlen(func->param_generic_names[i]));
                } else {
                    wb_write_u8(wb, 0);
                }
            }
            wb_write_u32(wb, (uint32_t)func->param_generic_count);
            if (!serialize_chunk(wb, func->chunk)) return 0;
            return 1;
        }
        case OBJ_BIGINT: {
            ObjBigInt* bigint = (ObjBigInt*)obj;
            wb_write_u8(wb, CONST_TAG_BIGINT);
            wb_write_u32(wb, (uint32_t)bigint->limb_count);
            wb_write_u8(wb, (uint8_t)bigint->is_negative);
            for (int i = 0; i < bigint->limb_count; i++) {
                uint32_t limb = bigint->limbs[i];
                uint8_t buf[4];
                buf[0] = (limb >> 24) & 0xFF;
                buf[1] = (limb >> 16) & 0xFF;
                buf[2] = (limb >> 8) & 0xFF;
                buf[3] = limb & 0xFF;
                wb_write(wb, buf, 4);
            }
            return 1;
        }
        case OBJ_RANGE: {
            ObjRange* range = (ObjRange*)obj;
            wb_write_u8(wb, CONST_TAG_RANGE);
            // start/end 为 int48（int64_t 容器），必须用 64 位写入，否则 >= 2^31 会被截断
            wb_write_u64(wb, (uint64_t)range->start);
            wb_write_u64(wb, (uint64_t)range->end);
            wb_write_u8(wb, (uint8_t)range->inclusive);
            return 1;
        }
        case OBJ_ARRAY: {
            ObjArray* arr = (ObjArray*)obj;
            wb_write_u8(wb, CONST_TAG_ARRAY);
            wb_write_u32(wb, (uint32_t)arr->count);
            for (int i = 0; i < arr->count; i++) {
                if (!serialize_constant(wb, arr->elements[i])) return 0;
            }
            return 1;
        }
        case OBJ_DICT: {
            ObjDict* dict = (ObjDict*)obj;
            wb_write_u8(wb, CONST_TAG_DICT);
            uint32_t entry_count = 0;
            for (int i = 0; i < dict->order_count; i++) {
                if (dict->order[i]) entry_count++;
            }
            wb_write_u32(wb, entry_count);
            for (int i = 0; i < dict->order_count; i++) {
                Value key = dict->order[i];
                if (val_is_null(key)) continue;
                if (!serialize_constant(wb, key)) return 0;
                Value value = dict_get(dict, key);
                if (!serialize_constant(wb, value)) return 0;
            }
            return 1;
        }
        case OBJ_ENUM_DEF: {
            ObjEnumDef* enum_def = (ObjEnumDef*)obj;
            wb_write_u8(wb, CONST_TAG_ENUM_DEF);
            wb_write_string(wb, enum_def->name, (uint32_t)strlen(enum_def->name));
            wb_write_u32(wb, (uint32_t)enum_def->member_count);
            for (int i = 0; i < enum_def->member_count; i++) {
                wb_write_string(wb, enum_def->members[i].name,
                                (uint32_t)strlen(enum_def->members[i].name));
                int64_t val = enum_def->members[i].value;
                uint8_t buf[8];
                for (int j = 7; j >= 0; j--) {
                    buf[j] = val & 0xFF;
                    val >>= 8;
                }
                wb_write(wb, buf, 8);
            }
            return 1;
        }
        case OBJ_STRUCT_DEF: {
            ObjStructDef* struct_def = (ObjStructDef*)obj;
            wb_write_u8(wb, CONST_TAG_STRUCT_DEF);
            wb_write_string(wb, struct_def->name, (uint32_t)strlen(struct_def->name));
            wb_write_u32(wb, (uint32_t)struct_def->field_count);
            for (int i = 0; i < struct_def->field_count; i++) {
                StructFieldInfo* f = &struct_def->fields[i];
                wb_write_string(wb, f->name, (uint32_t)strlen(f->name));
                wb_write_u8(wb, (uint8_t)f->type);
                if (f->struct_type_name) {
                    wb_write_u8(wb, 1);
                    wb_write_string(wb, f->struct_type_name,
                                    (uint32_t)strlen(f->struct_type_name));
                } else {
                    wb_write_u8(wb, 0);
                }
                wb_write_u8(wb, (uint8_t)f->has_default);
                if (f->has_default) {
                    if (!serialize_constant(wb, f->default_value)) return 0;
                }
                wb_write_u8(wb, (uint8_t)f->element_type);
                // ★ 2026-11-09：`Array[T]` 的元素 struct 名（与上面的读侧对称）
                if (f->element_struct_name) {
                    wb_write_u8(wb, 1);
                    wb_write_string(wb, f->element_struct_name,
                                    (uint32_t)strlen(f->element_struct_name));
                } else {
                    wb_write_u8(wb, 0);
                }
                wb_write_u8(wb, (uint8_t)f->nullable);
                // ★ 2026-11-15：`Dict[K,V]` 的键/值类型（+ V 是 struct 时的类型名）
                wb_write_u8(wb, (uint8_t)f->dict_key_type);
                wb_write_u8(wb, (uint8_t)f->dict_value_type);
                if (f->dict_value_struct_name) {
                    wb_write_u8(wb, 1);
                    wb_write_string(wb, f->dict_value_struct_name,
                                    (uint32_t)strlen(f->dict_value_struct_name));
                } else {
                    wb_write_u8(wb, 0);
                }
                // ★ 2026-11-15：ARRAY / DICT 字段的递归声明类型树（读侧对称）
                if (!serialize_container_meta(wb, f->container)) return 0;
            }
            wb_write_u32(wb, (uint32_t)struct_def->method_count);
            for (int i = 0; i < struct_def->method_count; i++) {
                StructMethodInfo* m = &struct_def->methods[i];
                wb_write_string(wb, m->name, (uint32_t)strlen(m->name));
                if (m->func) {
                    if (!serialize_constant(wb, val_obj((Object*)m->func))) return 0;
                } else {
                    wb_write_u8(wb, CONST_TAG_NULL);
                }
            }
            wb_write_u32(wb, (uint32_t)struct_def->impl_count);
            for (int i = 0; i < struct_def->impl_count; i++) {
                wb_write_string(wb, struct_def->impl_names[i],
                                (uint32_t)strlen(struct_def->impl_names[i]));
            }
            // 序列化关联常量
            wb_write_u32(wb, (uint32_t)struct_def->const_count);
            for (int i = 0; i < struct_def->const_count; i++) {
                wb_write_string(wb, struct_def->const_names[i],
                                (uint32_t)strlen(struct_def->const_names[i]));
                if (!serialize_constant(wb, struct_def->const_values[i])) return 0;
            }
            return 1;
        }
        case OBJ_CSTRUCT_DEF: {
            ObjCStructDef* cdef = (ObjCStructDef*)obj;
            wb_write_u8(wb, CONST_TAG_CSTRUCT_DEF);
            wb_write_string(wb, cdef->name, (uint32_t)strlen(cdef->name));
            wb_write_u32(wb, (uint32_t)cdef->field_count);
            wb_write_u32(wb, (uint32_t)cdef->total_size);
            wb_write_u32(wb, (uint32_t)cdef->alignment);
            wb_write_u8(wb, cdef->is_packed ? 1 : 0);
            wb_write_u8(wb, (uint8_t)cdef->explicit_align);
            for (int i = 0; i < cdef->field_count; i++) {
                CStructFieldInfo* f = &cdef->fields[i];
                wb_write_string(wb, f->name, (uint32_t)strlen(f->name));
                wb_write_u8(wb, (uint8_t)f->type);
                wb_write_u32(wb, (uint32_t)f->offset);
                wb_write_u32(wb, (uint32_t)f->size);
                wb_write_u32(wb, (uint32_t)f->array_dim);
                if (f->struct_name) {
                    wb_write_u8(wb, 1);
                    wb_write_string(wb, f->struct_name,
                                    (uint32_t)strlen(f->struct_name));
                } else {
                    wb_write_u8(wb, 0);
                }
                wb_write_u8(wb, (uint8_t)f->element_type);
            }
            return 1;
        }
        case OBJ_FACE_DEF: {
            ObjFaceDef* face = (ObjFaceDef*)obj;
            wb_write_u8(wb, CONST_TAG_FACE_DEF);
            wb_write_string(wb, face->name, (uint32_t)strlen(face->name));
            wb_write_u32(wb, (uint32_t)face->method_count);
            for (int i = 0; i < face->method_count; i++) {
                FaceMethodInfo* m = &face->methods[i];
                wb_write_string(wb, m->name, (uint32_t)strlen(m->name));
                wb_write_u32(wb, (uint32_t)m->param_count);
                if (m->return_type) {
                    wb_write_u8(wb, (uint8_t)m->return_type->kind);
                } else {
                    wb_write_u8(wb, (uint8_t)TYPE_INFER);
                }
                for (int j = 0; j < m->param_count; j++) {
                    if (m->param_types[j]) {
                        wb_write_u8(wb, (uint8_t)m->param_types[j]->kind);
                    } else {
                        wb_write_u8(wb, (uint8_t)TYPE_INFER);
                    }
                }
            }
            return 1;
        }
        case OBJ_MODULE: {
            ObjModule* mod = (ObjModule*)obj;
            if (mod->source_path && is_module_serialized(mod->source_path)) {
                wb_write_u8(wb, CONST_TAG_MODULE_REF);
                wb_write_string(wb, mod->name, (uint32_t)strlen(mod->name));
                if (mod->source_path) {
                    wb_write_u8(wb, 1);
                    wb_write_string(wb, mod->source_path, (uint32_t)strlen(mod->source_path));
                } else {
                    wb_write_u8(wb, 0);
                }
                // 依赖收集 hook：模块缓存序列化时记录被引用的依赖模块路径
                if (cache_serialize_active && mod->source_path) {
                    cache_dep_paths_add(mod->source_path);
                }
                return 1;
            }
            if (mod->source_path) {
                mark_module_serialized(mod->source_path);
            }
            wb_write_u8(wb, CONST_TAG_MODULE);
            wb_write_string(wb, mod->name, (uint32_t)strlen(mod->name));
            if (mod->source_path) {
                wb_write_u8(wb, 1);
                wb_write_string(wb, mod->source_path, (uint32_t)strlen(mod->source_path));
            } else {
                wb_write_u8(wb, 0);
            }
            wb_write_u32(wb, (uint32_t)mod->global_count);
            for (int i = 0; i < mod->global_count; i++) {
                if (!serialize_constant(wb, mod->globals[i])) return 0;
            }
            {
                ObjDict* dict = mod->exports;
                uint32_t entry_count = 0;
                for (int i = 0; i < dict->order_count; i++) {
                    if (dict->order[i]) entry_count++;
                }
                wb_write_u32(wb, entry_count);
                for (int i = 0; i < dict->order_count; i++) {
                    Value key = dict->order[i];
                    if (val_is_null(key)) continue;
                    if (!serialize_constant(wb, key)) return 0;
                    Value value = dict_get(dict, key);
                    if (!serialize_constant(wb, value)) return 0;
                }
            }
            wb_write_u32(wb, (uint32_t)mod->native_import_count);
            for (int i = 0; i < mod->native_import_count; i++) {
                wb_write_string(wb, mod->native_imports[i], (uint32_t)strlen(mod->native_imports[i]));
            }
            // 序列化 init_chunk
            if (mod->init_chunk) {
                wb_write_u8(wb, 1);
                if (!serialize_chunk(wb, mod->init_chunk)) return 0;
            } else {
                wb_write_u8(wb, 0);
            }
            // 序列化 export_mappings
            wb_write_u32(wb, (uint32_t)mod->export_mapping_count);
            for (int i = 0; i < mod->export_mapping_count; i++) {
                wb_write_string(wb, mod->export_mappings[i].name, (uint32_t)strlen(mod->export_mappings[i].name));
                wb_write_u32(wb, (uint32_t)mod->export_mappings[i].global_index);
            }
            // 序列化 use_reexport（use 导入的需要 re-export 的类型）
            wb_write_u32(wb, (uint32_t)mod->use_reexport_count);
            for (int i = 0; i < mod->use_reexport_count; i++) {
                wb_write_string(wb, mod->use_reexport_names[i], (uint32_t)strlen(mod->use_reexport_names[i]));
                wb_write_i32(wb, mod->use_reexport_kinds[i]);
            }
            return 1;
        }
        case OBJ_FFI_POINTER: {
            // 原始指针地址**不能跨进程序列化**：进程一退出，该地址要么已释放、
            // 要么属于别的进程 —— 读回来就是个悬空指针；更糟的是 owned=1 时
            // （cstruct 字段地址、ffi.get_func 得到的函数指针等），下一个进程
            // 会拿这个不属于自己的地址去 free ⇒ 堆破坏。
            // 因此这里直接判「不可序列化」：持有指针的模块不会写进 .lenomc
            // （每次重新编译，慢一点但正确）。模块级全局若持有的是 `ffi.load`
            // 得到的库对象，走的是 CONST_TAG_FFI_LIB（按路径存、读回时重新加载），
            // 那条路径是安全的，不受影响。
            // 明确报出原因：否则上游只会看到「写入二进制文件失败 (错误码 2)」，
            // 无法定位到"产物里有指针"这一点。
            fprintf(stderr, "[序列化] 产物中含原始指针（跨进程地址无效）：拒绝写出，该文件不做缓存\n");
            return 0;
        }
        case OBJ_CLOSURE: {
            ObjClosure* closure = (ObjClosure*)obj;
            wb_write_u8(wb, CONST_TAG_CLOSURE);
            if (!serialize_constant(wb, val_obj((Object*)closure->function))) return 0;
            wb_write_u32(wb, (uint32_t)closure->upvalue_count);
            // 泛型类型参数（运行时传递）
            wb_write_u32(wb, (uint32_t)closure->type_param_count);
            for (int i = 0; i < closure->type_param_count && closure->type_param_args; i++) {
                wb_write_string(wb, closure->type_param_args[i],
                    (uint32_t)strlen(closure->type_param_args[i]));
            }
            return 1;
        }
        case OBJ_FFI_LIBRARY: {
            extern char* ffi_library_get_path(Object* obj);
            char* path = ffi_library_get_path(obj);
            wb_write_u8(wb, CONST_TAG_FFI_LIB);
            if (path) {
                wb_write_u8(wb, 1);
                wb_write_string(wb, path, (uint32_t)strlen(path));
            } else {
                wb_write_u8(wb, 0);
            }
            return 1;
        }
        default:
            return 0;
        }
    }
    return 0;
}

// ============================================================================
// Chunk 序列化
// ============================================================================

static int serialize_chunk(WriteBuffer* wb, Chunk* chunk) {
    if (!chunk) {
        // 空 chunk 的表示必须与 deserialize_chunk_data 的读取**逐字节**对称：
        // 那边依次读 filename_len(u32) + local_count(u32) + const_count(u32)
        // + code_len(u32) + has_lines(u8) = 17 字节。
        // 此前这里写了 5 个 u32（20 字节），一旦真的序列化了 NULL chunk，
        // 后续整个流就会错位 3 字节（把后面的字节当字段解析 ⇒ 静默损坏或缓存
        // 被判为格式错误）。写成与读取端一致的 17 字节：还原为一个空 chunk。
        wb_write_u32(wb, 0);   // filename_len
        wb_write_u32(wb, 0);   // local_count
        wb_write_u32(wb, 0);   // const_count
        wb_write_u32(wb, 0);   // code_len
        wb_write_u8(wb, 0);    // has_lines
        return 1;
    }

    uint32_t filename_len = chunk->filename ? (uint32_t)strlen(chunk->filename) : 0;
    wb_write_string(wb, chunk->filename, filename_len);

    wb_write_u32(wb, (uint32_t)chunk->local_count);
    wb_write_u32(wb, (uint32_t)chunk->const_cnt);

    for (int i = 0; i < chunk->const_cnt; i++) {
        if (!serialize_constant(wb, chunk->constants[i])) return 0;
    }

    wb_write_u32(wb, (uint32_t)chunk->len);
    if (chunk->len > 0) {
        wb_write(wb, chunk->code, (size_t)chunk->len);
    }

    if (chunk->len > 0 && chunk->lines) {
        wb_write_u8(wb, 1);
        // 行号表：行程编码（RLE）+ varint —— 连续相同行号合并成"段长 + 行号"。
        // 编码器给一条指令的 4 个字节写的是同一个 line ⇒ 段长普遍 ≥ 4：
        //   v3.0.2 之前是定长 u16[code_len]（每字节码字节 2 字节行号，占 .lenb 的
        //   大头）；现在按"段"计，同一条语句越长省得越多（实测 ~1 字节/指令）。
        // 读取端按 code_len 展开，**不记录段数**（解满即止，见 deserialize_chunk_data）。
        int i = 0;
        while (i < chunk->len) {
            uint16_t line = (uint16_t)(chunk->lines[i] & 0xFFFF);
            int end = i + 1;
            while (end < chunk->len && (uint16_t)(chunk->lines[end] & 0xFFFF) == line) end++;
            wb_write_varint(wb, (uint32_t)(end - i));
            wb_write_varint(wb, (uint32_t)line);
            i = end;
        }
    } else {
        wb_write_u8(wb, 0);
    }

    return 1;
}

// ============================================================================
// Scope 序列化（仅序列化全局作用域的符号信息）
// ============================================================================

static int serialize_scope_data(WriteBuffer* wb, Scope* scope) {
    if (!scope) {
        wb_write_u32(wb, 0);
        wb_write_u32(wb, 0);
        return 1;
    }

    wb_write_u32(wb, (uint32_t)scope->global_var_index);
    wb_write_u32(wb, (uint32_t)scope->global_func_index);

    int sym_count = 0;
    for (int i = 0; i < scope->sym_cnt; i++) {
        Symbol* sym = scope->syms[i];
        if (sym->kind == SYM_GLOBAL || sym->kind == SYM_GLOBAL_FUNC ||
            sym->kind == SYM_NATIVE || sym->kind == SYM_TYPE ||
            sym->kind == SYM_STRUCT || sym->kind == SYM_CSTRUCT ||
            sym->kind == SYM_ENUM || sym->kind == SYM_CLIB ||
            sym->kind == SYM_CFUNC) {
            sym_count++;
        }
    }
    wb_write_u32(wb, (uint32_t)sym_count);

    for (int i = 0; i < scope->sym_cnt; i++) {
        Symbol* sym = scope->syms[i];
        if (sym->kind != SYM_GLOBAL && sym->kind != SYM_GLOBAL_FUNC &&
            sym->kind != SYM_NATIVE && sym->kind != SYM_TYPE &&
            sym->kind != SYM_STRUCT && sym->kind != SYM_CSTRUCT &&
            sym->kind != SYM_ENUM && sym->kind != SYM_CLIB &&
            sym->kind != SYM_CFUNC) {
            continue;
        }

        wb_write_u8(wb, (uint8_t)sym->kind);
        wb_write_string(wb, sym->name, (uint32_t)strlen(sym->name));
        wb_write_i32(wb, sym->index);
        wb_write_u8(wb, (uint8_t)sym->is_captured);

        if (sym->type) {
            wb_write_u8(wb, (uint8_t)sym->type->kind);
        } else {
            wb_write_u8(wb, (uint8_t)TYPE_INFER);
        }

        if (sym->dict_keys && sym->dict_key_count > 0) {
            wb_write_u8(wb, 1);
            wb_write_u32(wb, (uint32_t)sym->dict_key_count);
            for (int j = 0; j < sym->dict_key_count; j++) {
                wb_write_string(wb, sym->dict_keys[j],
                                (uint32_t)strlen(sym->dict_keys[j]));
            }
        } else {
            wb_write_u8(wb, 0);
        }

        // 序列化 clib 函数签名信息
        if (sym->kind == SYM_CLIB) {
            wb_write_u32(wb, (uint32_t)sym->clib_func_count);
            for (int j = 0; j < sym->clib_func_count; j++) {
                wb_write_string(wb, sym->clib_func_names[j],
                                (uint32_t)strlen(sym->clib_func_names[j]));
                // 返回类型
                if (sym->clib_func_return_types[j]) {
                    wb_write_u8(wb, (uint8_t)sym->clib_func_return_types[j]->kind);
                } else {
                    wb_write_u8(wb, (uint8_t)TYPE_INFER);
                }
                // 参数数量
                wb_write_u32(wb, (uint32_t)sym->clib_func_param_counts[j]);
                // 参数类型
                for (int k = 0; k < sym->clib_func_param_counts[j]; k++) {
                    if (sym->clib_func_param_types[j][k]) {
                        wb_write_u8(wb, (uint8_t)sym->clib_func_param_types[j][k]->kind);
                    } else {
                        wb_write_u8(wb, (uint8_t)TYPE_INFER);
                    }
                }
            }
        }

        // 序列化 cfunc 回调签名信息
        if (sym->kind == SYM_CFUNC) {
            wb_write_u32(wb, (uint32_t)sym->cfunc_param_count);
            // 返回类型
            if (sym->cfunc_return_type) {
                wb_write_u8(wb, (uint8_t)sym->cfunc_return_type->kind);
            } else {
                wb_write_u8(wb, (uint8_t)TYPE_INFER);
            }
            // 参数类型
            for (int j = 0; j < sym->cfunc_param_count; j++) {
                if (sym->cfunc_param_types[j]) {
                    wb_write_u8(wb, (uint8_t)sym->cfunc_param_types[j]->kind);
                } else {
                    wb_write_u8(wb, (uint8_t)TYPE_INFER);
                }
            }
        }
    }

    return 1;
}

// ============================================================================
// 常量反序列化
// ============================================================================

// 释放参数级泛型名数组（元素可能为 NULL）
static void free_pgnames(char** names, int count) {
    if (!names) return;
    for (int i = 0; i < count; i++) {
        free(names[i]);
    }
    free(names);
}

// ★ 2026-11-15：与 serialize_container_meta 对称的读侧（递归声明类型树）。
static ContainerTypeMeta* deserialize_container_meta(DeserializeCtx* ctx) {
    uint8_t kind;
    if (!ctx_read_u8(ctx, &kind)) return NULL;
    ContainerTypeMeta* m = (ContainerTypeMeta*)calloc(1, sizeof(ContainerTypeMeta));
    if (!m) return NULL;
    m->type = (TypeKind)kind;
    if (m->type == TYPE_STRUCT || m->type == TYPE_FACE || m->type == TYPE_ENUM) {
        uint8_t has_name = 0;
        if (!ctx_read_u8(ctx, &has_name)) return m;
        if (has_name) {
            uint32_t len = 0;
            m->struct_name = ctx_read_string(ctx, &len);
        }
    } else if (m->type == TYPE_ARRAY) {
        m->element = deserialize_container_meta(ctx);
    } else if (m->type == TYPE_DICT) {
        m->key = deserialize_container_meta(ctx);
        m->value = deserialize_container_meta(ctx);
    } else if (m->type == TYPE_PTR_GENERIC) {
        m->element = deserialize_container_meta(ctx);
    }
    return m;
}

// ---- 模块包（.lenm）自包含解析的 bundle-local 模块表 —— ★ 2026-12-31 ----
// 与全局 loaded_modules 的区别：这张表挂在 DeserializeCtx 上、随单次 bundle 反序列化生灭，
// 让「两个同名/同路径的不同 bundle」互不复用模块（否则后一个会覆盖前一个的 exports/状态）。
static ObjModule* bundle_local_find(DeserializeCtx* ctx, const char* path) {
    if (!ctx || !path) return NULL;
    for (int i = 0; i < ctx->local_mods.count; i++) {
        if (ctx->local_mods.paths[i] && strcmp(ctx->local_mods.paths[i], path) == 0) {
            return ctx->local_mods.mods[i];
        }
    }
    return NULL;
}

static void bundle_local_add(DeserializeCtx* ctx, const char* path, ObjModule* mod) {
    if (!ctx || !path || !mod) return;
    if (ctx->local_mods.count >= ctx->local_mods.cap) {
        int new_cap = ctx->local_mods.cap ? ctx->local_mods.cap * 2 : 8;
        // 先扩 mods 再扩 paths，两次都成功才提交（realloc 成功后原指针已失效，不能半途提交）
        ObjModule** nm = (ObjModule**)realloc(ctx->local_mods.mods, (size_t)new_cap * sizeof(ObjModule*));
        if (!nm) return;
        char** np = (char**)realloc(ctx->local_mods.paths, (size_t)new_cap * sizeof(char*));
        if (!np) { free(nm); return; }
        ctx->local_mods.mods = nm;
        ctx->local_mods.paths = np;
        ctx->local_mods.cap = new_cap;
    }
    ctx->local_mods.paths[ctx->local_mods.count] = strdup(path);
    ctx->local_mods.mods[ctx->local_mods.count] = mod;
    ctx->local_mods.count++;
}

static void bundle_local_free(DeserializeCtx* ctx) {
    if (!ctx) return;
    for (int i = 0; i < ctx->local_mods.count; i++) {
        free(ctx->local_mods.paths[i]);
    }
    free(ctx->local_mods.paths);
    free(ctx->local_mods.mods);
    ctx->local_mods.paths = NULL;
    ctx->local_mods.mods = NULL;
    ctx->local_mods.count = 0;
    ctx->local_mods.cap = 0;
}

static int deserialize_constant(DeserializeCtx* ctx, Value* out_val) {
    uint8_t tag;
    if (!ctx_read_u8(ctx, &tag)) return 0;

    switch (tag) {
    case CONST_TAG_NULL:
        *out_val = val_null();
        return 1;
    case CONST_TAG_TRUE:
        *out_val = val_bool(1);
        return 1;
    case CONST_TAG_FALSE:
        *out_val = val_bool(0);
        return 1;
    case CONST_TAG_INT: {
        uint64_t uval;
        if (!ctx_read_u64(ctx, &uval)) return 0;
        *out_val = val_int((int64_t)uval);
        return 1;
    }
    case CONST_TAG_FLOAT: {
        double dval;
        if (!ctx_read_double(ctx, &dval)) return 0;
        *out_val = val_float(dval);
        return 1;
    }
    case CONST_TAG_STRING: {
        uint32_t len;
        char* str = ctx_read_string(ctx, &len);
        if (!str) return 0;
        ObjString* obj = str_new(str, (int)len);
        free(str);
        *out_val = val_obj((Object*)obj);
        return 1;
    }
    case CONST_TAG_DEAD_FUNCTION: {
        // DCE 剪掉的函数（写端只有 1 字节标签，无载荷）⇒ 就地合成一个**最小可用**的
        // 函数对象：空常量池 + **一条 OP_RETURN**。
        // 为什么必须能被安全调用：裁剪结论是按引用图推出来的，万一是"图不完整/规则漏了"
        // 导致误剪，调用点拿到的最坏结果是 null（可被断言/对拍发现），而不是崩溃 ——
        // VM 会真的去读 code[ip]，空 chunk（code == NULL）不是可执行状态，所以这一条
        // RETURN 是必需的、不能省。
        // 名字固定成 "<dce-cut>"（写端不写名字是为了省字节：2462 个桩 × 名字 ≈ 48 KB）。
        ObjFunction* func = (ObjFunction*)gc_alloc(sizeof(ObjFunction), OBJ_FUNCTION);
        if (!func) return 0;
        func->arity = 0;
        func->name = strdup("<dce-cut>");
        func->upvalue_count = 0;
        func->local_count = 0;
        func->chunk = (Chunk*)malloc(sizeof(Chunk));
        if (!func->chunk) return 0;
        chunk_init(func->chunk);
        // 编码与 emit_return(gen, r, 0, line) **逐字段一致**：B = nresults + 1
        // （VM 侧是 `nresults = b - 1`，B=1 ⇒ nresults=0 ⇒ `result = val_null()`）。
        // C 特意留 0（非专精）：让 VM 走完整检查路径（is_ctor / try-finally），
        // 万一这个桩确实是构造器（理论上不会 —— ctor/dtor 在 DCE 里无条件保活），
        // 也不会因为"编译期假设"而跳过它该做的事。
        reg_encode_iABC(func->chunk, OP_RETURN, 0, 1, 0, 0);
        func->module = NULL;
        func->has_try = 0;
        func->param_types = NULL;
        func->param_generic_names = NULL;
        func->param_generic_count = 0;
        func->type_param_count = 0;
        func->type_param_names = NULL;
        func->type_param_constraints = NULL;
        func->is_ctor = 0;
        func->is_async = 0;
        func->return_count = 0;
        func->return_types = NULL;
        *out_val = val_obj((Object*)func);
        return 1;
    }
    case CONST_TAG_FUNCTION: {
        uint32_t name_len;
        char* name = ctx_read_string(ctx, &name_len);
        if (!name) return 0;

        uint32_t arity, upvalue_count, local_count, param_count, return_count, ret_type_count;
        uint8_t has_try, is_ctor, is_async;
        if (!ctx_read_u32(ctx, &arity) ||
            !ctx_read_u32(ctx, &upvalue_count) ||
            !ctx_read_u32(ctx, &local_count) ||
            !ctx_read_u8(ctx, &has_try) ||
            !ctx_read_u8(ctx, &is_ctor) ||
            !ctx_read_u8(ctx, &is_async) ||          // v13
            !ctx_read_u32(ctx, &return_count) ||
            !ctx_read_u32(ctx, &ret_type_count)) {
            free(name);
            return 0;
        }

        // ★ 2026-12-31（动态模块压测发现）：合法性检查必须在 gc_alloc 前做（失败时不能留下
        //   半成品对象）；`func->name = name` 推迟到成功返回前 —— 否则中间失败路径的
        //   free(name) 会和 GC 回收 ObjFunction 时的 free(func->name) **双重释放**
        //   （对 .lenm 做 1 字节变异必现：失败后下一次 GC 回收半成品函数时堆损坏/进程静默退出）。
        // upvalue 个数是 ObjClosure.upvalues[MAX_UPVALUES] 的循环上限 ⇒ 超过就会越界写
        if ((int)upvalue_count < 0 || (int)upvalue_count > MAX_UPVALUES) { free(name); return 0; }
        // 寄存器高水位；编译端上限是 256（8 位寄存器号）。损坏的值会让建帧按 8*local_count 巨量 malloc
        if ((int)local_count < 0 || (int)local_count > 256) { free(name); return 0; }
        // ★ 2026-12-31（压测发现）：arity 与 param_count / ret_type_count 必须自洽且受限。
        //   1 字节变异能把 arity 改成 1476395010（实测）→ modules.meta 的
        //   `for (i < fn->arity) fn->param_types[i]` 越界读崩溃；GC 释放按 arity 遍历
        //   param_generic_names 也会越界。合法编译产物：param_types 非空时 param_count==arity，
        //   否则写 0；ret_type_count ∈ {0, return_count}。
        if (arity > MAX_ARITY) { free(name); return 0; }
        if (ret_type_count > 0 && ret_type_count != return_count) { free(name); return 0; }
        // ★ 2026-12-31（压测发现）：布尔标记只能是 0/1。变异成其它字节（如 0x58/0x30）会让
        //   普通函数变成 is_async=1（truthy）⇒ OP_CALL 走 vm_start_async_call，在宿主 VM 里
        //   塞进永远不运行的协程并留下 pending 计数（退时报"还有 N 个协程/异步 IO 未完成"）。
        //   非 0/1 一律按损坏包拒绝。
        if (has_try > 1 || is_ctor > 1 || is_async > 1) { free(name); return 0; }
        ObjFunction* func = (ObjFunction*)gc_alloc(sizeof(ObjFunction), OBJ_FUNCTION);
        if (!func) { free(name); return 0; }
        func->arity = (int)arity;
        func->upvalue_count = (int)upvalue_count;
        func->local_count = (int)local_count;
        func->has_try = has_try;
        func->is_ctor = is_ctor;
        func->is_async = is_async;   // v13
        func->return_count = (int)return_count;
        func->module = NULL;
        func->return_types = NULL;

        // 返回值类型数组
        if (ret_type_count > 0) {
            if (!ctx_count_fits(ctx, ret_type_count, 1)) { free(name); return 0; }
            func->return_types = (TypeKind*)malloc(sizeof(TypeKind) * ret_type_count);
            if (!func->return_types) { free(name); return 0; }
            for (uint32_t i = 0; i < ret_type_count; i++) {
                uint8_t tk;
                if (!ctx_read_u8(ctx, &tk)) {
                    free(func->return_types);
                    func->return_types = NULL;
                    return 0;
                }
                func->return_types[i] = (TypeKind)tk;
            }
        }

        // param_count 在 return_types 之后
        if (!ctx_read_u32(ctx, &param_count)) {
            free(name);
            return 0;
        }
        // ★ 2026-12-31（压测发现）：param_count 必须 == arity 或 0（正常编译产物语义，
        //   见写端 `param_count = (arity > 0 && param_types) ? arity : 0`）——否则
        //   `for (i < arity) param_types[i]` 类遍历越界（meta_signature 等）。
        if (param_count > 0 && param_count != arity) {
            free(name);
            return 0;
        }

        if (param_count > 0) {
            if (!ctx_count_fits(ctx, param_count, 1)) { free(name); return 0; }
            func->param_types = (TypeKind*)malloc(sizeof(TypeKind) * param_count);
            for (uint32_t i = 0; i < param_count; i++) {
                uint8_t tk;
                if (!ctx_read_u8(ctx, &tk)) {
                    free(func->param_types);
                    func->param_types = NULL;
                    return 0;
                }
                func->param_types[i] = (TypeKind)tk;
            }
        } else {
            func->param_types = NULL;
        }

        // 函数级泛型类型参数
        uint32_t tp_count;
        if (!ctx_read_u32(ctx, &tp_count)) {
            free(name);
            return 0;
        }
        func->type_param_count = (int)tp_count;
        func->type_param_names = NULL;
        if (tp_count > MAX_ARITY) { free(name); return 0; }
        if (tp_count > 0) {
            // 每个条目是一个字符串：u32 长度 + 载荷 ⇒ 至少 4 字节
            if (!ctx_count_fits(ctx, tp_count, 4)) { free(name); return 0; }
            func->type_param_names = (char**)malloc(sizeof(char*) * tp_count);
            for (uint32_t i = 0; i < tp_count; i++) {
                uint32_t tp_name_len;
                char* tp_name = ctx_read_string(ctx, &tp_name_len);
                if (!tp_name) {
                    for (uint32_t j = 0; j < i; j++) free(func->type_param_names[j]);
                    free(func->type_param_names);
                    func->type_param_names = NULL;
                    func->type_param_count = 0;
                    free(name);
                    return 0;
                }
                func->type_param_names[i] = tp_name;
            }
        }

        // 反序列化未覆盖的字段必须显式置空（不要依赖分配器的清零行为）
        func->param_generic_names = NULL;
        func->param_generic_count = 0;
        func->type_param_constraints = NULL;

        // 参数级泛型类型参数名
        uint32_t pgn_count;
        if (!ctx_read_u32(ctx, &pgn_count)) {
            free(name);
            return 0;
        }
        if (pgn_count > 0 && pgn_count != arity) {
            free(name);
            return 0;
        }
        if (pgn_count > 0) {
            if (!ctx_count_fits(ctx, pgn_count, 1)) { free(name); return 0; }
            func->param_generic_names = (char**)calloc(pgn_count, sizeof(char*));
            if (!func->param_generic_names) {
                free(name);
                return 0;
            }
            for (uint32_t i = 0; i < pgn_count; i++) {
                uint8_t has_pgn;
                if (!ctx_read_u8(ctx, &has_pgn)) {
                    free_pgnames(func->param_generic_names, (int)pgn_count);
                    func->param_generic_names = NULL;
                    free(name);
                    return 0;
                }
                if (has_pgn) {
                    uint32_t pgn_len;
                    char* pgn = ctx_read_string(ctx, &pgn_len);
                    if (!pgn) {
                        free_pgnames(func->param_generic_names, (int)pgn_count);
                        func->param_generic_names = NULL;
                        free(name);
                        return 0;
                    }
                    func->param_generic_names[i] = pgn;
                }
            }
        }
        uint32_t pgeneric_count;
        if (!ctx_read_u32(ctx, &pgeneric_count)) {
            free_pgnames(func->param_generic_names, (int)pgn_count);
            func->param_generic_names = NULL;
            free(name);
            return 0;
        }
        // 有泛型参数名的参数数量（语义上是 ≤ arity 的计数，不是数组长度）
        if (pgeneric_count > arity) {
            free_pgnames(func->param_generic_names, (int)pgn_count);
            func->param_generic_names = NULL;
            free(name);
            return 0;
        }
        func->param_generic_count = (int)pgeneric_count;

        func->chunk = (Chunk*)malloc(sizeof(Chunk));
        chunk_init(func->chunk);
        if (!deserialize_chunk_data(ctx, func->chunk)) return 0;
        // 函数 chunk 的寄存器容量在 func->local_count（chunk->local_count 恒为 0）
        if (!verify_chunk_report(func->chunk, func->local_count)) return 0;

        func->name = name;   // 到这里才把名字交给 func（失败路径自己 free(name) 才安全）
        *out_val = val_obj((Object*)func);
        return 1;
    }
    case CONST_TAG_BIGINT: {
        uint32_t limb_count;
        uint8_t is_negative;
        if (!ctx_read_u32(ctx, &limb_count) || !ctx_read_u8(ctx, &is_negative)) return 0;
        uint32_t* limbs = NULL;
        if (limb_count > 0) {
            if (!ctx_count_fits(ctx, limb_count, 4)) return 0;   // 每个 limb 4 字节
            limbs = (uint32_t*)malloc(sizeof(uint32_t) * limb_count);
            for (uint32_t i = 0; i < limb_count; i++) {
                uint8_t buf[4];
                if (!ctx_read(ctx, buf, 4)) {
                    free(limbs);
                    return 0;
                }
                limbs[i] = ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) |
                           ((uint32_t)buf[2] << 8) | buf[3];
            }
        }
        ObjBigInt* bigint = bigint_new(limbs, (int)limb_count, is_negative);
        free(limbs);
        *out_val = val_obj((Object*)bigint);
        return 1;
    }
    case CONST_TAG_RANGE: {
        uint64_t start, end;
        uint8_t inclusive;
        if (!ctx_read_u64(ctx, &start) || !ctx_read_u64(ctx, &end) ||
            !ctx_read_u8(ctx, &inclusive)) return 0;
        ObjRange* range = range_new((int64_t)start, (int64_t)end, inclusive);
        *out_val = val_obj((Object*)range);
        return 1;
    }
    case CONST_TAG_ARRAY: {
        uint32_t count;
        if (!ctx_read_u32(ctx, &count)) return 0;
        if (!ctx_count_fits(ctx, count, 1)) return 0;     // 每个元素至少 1 字节（tag）
        ObjArray* arr = arr_new((int)count > 0 ? (int)count : 8);
        arr->count = (int)count;
        for (uint32_t i = 0; i < count; i++) {
            if (!deserialize_constant(ctx, &arr->elements[i])) return 0;
        }
        *out_val = val_obj((Object*)arr);
        return 1;
    }
    case CONST_TAG_DICT: {
        uint32_t entry_count;
        if (!ctx_read_u32(ctx, &entry_count)) return 0;
        // 每个条目是两个常量（键 + 值）⇒ 至少 2 字节
        if (!ctx_count_fits(ctx, entry_count, 2)) return 0;
        ObjDict* dict = dict_new((int)entry_count > 0 ? (int)entry_count * 2 : 8);
        for (uint32_t i = 0; i < entry_count; i++) {
            Value key_val, val;
            if (!deserialize_constant(ctx, &key_val)) return 0;
            if (!deserialize_constant(ctx, &val)) return 0;
            dict_set(dict, key_val, val);
        }
        *out_val = val_obj((Object*)dict);
        return 1;
    }
    case CONST_TAG_ENUM_DEF: {
        uint32_t name_len;
        char* name = ctx_read_string(ctx, &name_len);
        if (!name) return 0;
        uint32_t member_count;
        if (!ctx_read_u32(ctx, &member_count)) { free(name); return 0; }
        // 每个成员 = 字符串（≥4 字节，u32 长度）+ 8 字节值
        if (member_count > 0 && !ctx_count_fits(ctx, member_count, 12)) { free(name); return 0; }
        ObjEnumDef* enum_def = enum_def_new(name, (int)member_count);
        free(name);
        for (uint32_t i = 0; i < member_count; i++) {
            uint32_t mname_len;
            char* mname = ctx_read_string(ctx, &mname_len);
            if (!mname) return 0;
            uint8_t buf[8];
            if (!ctx_read(ctx, buf, 8)) { free(mname); return 0; }
            int64_t val = 0;
            for (int j = 0; j < 8; j++) {
                val = (val << 8) | buf[j];
            }
            enum_def_set_member(enum_def, (int)i, mname, val);
            free(mname);
        }
        *out_val = val_obj((Object*)enum_def);
        return 1;
    }
    case CONST_TAG_STRUCT_DEF: {
        uint32_t name_len;
        char* name = ctx_read_string(ctx, &name_len);
        if (!name) return 0;
        uint32_t field_count;
        if (!ctx_read_u32(ctx, &field_count)) { free(name); return 0; }
        // 每个字段 = 字符串（≥4）+ 至少 4 个标志字节
        if (field_count > 0 && !ctx_count_fits(ctx, field_count, 8)) { free(name); return 0; }

        ObjStructDef* sdef = struct_def_new(name, (int)field_count, 0);
        free(name);

        for (uint32_t i = 0; i < field_count; i++) {
            uint32_t fname_len;
            char* fname = ctx_read_string(ctx, &fname_len);
            if (!fname) return 0;
            uint8_t type_kind;
            if (!ctx_read_u8(ctx, &type_kind)) { free(fname); return 0; }

            uint8_t has_struct_type;
            char* struct_type_name = NULL;
            if (!ctx_read_u8(ctx, &has_struct_type)) { free(fname); return 0; }
            if (has_struct_type) {
                uint32_t stn_len;
                struct_type_name = ctx_read_string(ctx, &stn_len);
                if (!struct_type_name) { free(fname); return 0; }
            }

            uint8_t has_default;
            if (!ctx_read_u8(ctx, &has_default)) { free(fname); free(struct_type_name); return 0; }
            Value default_val = val_null();
            if (has_default) {
                if (!deserialize_constant(ctx, &default_val)) {
                    free(fname); free(struct_type_name); return 0;
                }
            }

            uint8_t element_type;
            if (!ctx_read_u8(ctx, &element_type)) { free(fname); free(struct_type_name); return 0; }

            // ★ 2026-11-09：`Array[T]` 里 T 是 struct 时的类型名（新字段，见 leno_value.h）
            uint8_t has_element_struct;
            char* element_struct_name = NULL;
            if (!ctx_read_u8(ctx, &has_element_struct)) { free(fname); free(struct_type_name); return 0; }
            if (has_element_struct) {
                uint32_t esn_len;
                element_struct_name = ctx_read_string(ctx, &esn_len);
                if (!element_struct_name) { free(fname); free(struct_type_name); return 0; }
            }

            uint8_t is_nullable = 0;
            if (!ctx_read_u8(ctx, &is_nullable)) {
                free(fname); free(struct_type_name); free(element_struct_name); return 0;
            }

            // ★ 2026-11-15：`Dict[K,V]` 的键/值类型（与写侧对称）
            uint8_t dict_key_type = TYPE_UNKNOWN;
            uint8_t dict_value_type = TYPE_UNKNOWN;
            char* dict_value_struct_name = NULL;
            if (!ctx_read_u8(ctx, &dict_key_type) || !ctx_read_u8(ctx, &dict_value_type)) {
                free(fname); free(struct_type_name); free(element_struct_name); return 0;
            }
            uint8_t has_dvsn = 0;
            if (!ctx_read_u8(ctx, &has_dvsn)) {
                free(fname); free(struct_type_name); free(element_struct_name); return 0;
            }
            if (has_dvsn) {
                uint32_t dvsn_len;
                dict_value_struct_name = ctx_read_string(ctx, &dvsn_len);
                if (!dict_value_struct_name) {
                    free(fname); free(struct_type_name); free(element_struct_name); return 0;
                }
            }

            struct_def_set_field(sdef, (int)i, fname, (TypeKind)type_kind,
                                 struct_type_name, default_val, has_default,
                                 (TypeKind)element_type, element_struct_name, is_nullable);
            struct_def_set_field_dict_info(sdef, (int)i, (TypeKind)dict_key_type,
                                           (TypeKind)dict_value_type, dict_value_struct_name);
            // ★ 2026-11-15：递归声明类型树（写侧对称；容器套容器靠它逐层转换）
            ContainerTypeMeta* container = deserialize_container_meta(ctx);
            if (container) struct_def_set_field_container(sdef, (int)i, container);
            free(fname);
            free(struct_type_name);
            free(element_struct_name);
            free(dict_value_struct_name);
        }

        uint32_t method_count;
        if (!ctx_read_u32(ctx, &method_count)) return 0;
        if (method_count > 0) {
            // 每个方法 = 名称字符串（≥4 字节）+ 一个常量
            if (!ctx_count_fits(ctx, method_count, 5)) return 0;
            sdef->methods = (StructMethodInfo*)calloc(method_count, sizeof(StructMethodInfo));
            sdef->method_count = (int)method_count;
        }

        for (uint32_t i = 0; i < method_count; i++) {
            uint32_t mname_len;
            char* mname = ctx_read_string(ctx, &mname_len);
            if (!mname) return 0;

            Value func_val;
            if (!deserialize_constant(ctx, &func_val)) { free(mname); return 0; }

            ObjFunction* func = NULL;
            if (val_is_obj(func_val) && val_as_obj(func_val)->type == OBJ_FUNCTION) {
                func = (ObjFunction*)val_as_obj(func_val);
            }
            sdef->methods[i].name = mname;
            sdef->methods[i].func = func;
            sdef->methods[i].closure = NULL;
            // 预创建闭包（与 OP_STRUCT_DEF 运行时逻辑一致）
            if (func && func->upvalue_count == 0) {
                ObjClosure* closure = (ObjClosure*)gc_alloc(sizeof(ObjClosure), OBJ_CLOSURE);
                if (closure) {
                    closure->function = func;
                    closure->upvalue_count = 0;
                    sdef->methods[i].closure = closure;
                }
            }
        }

        uint32_t impl_count;
        if (!ctx_read_u32(ctx, &impl_count)) return 0;
        sdef->impl_count = (int)impl_count;
        if (impl_count > 0) {
            if (!ctx_count_fits(ctx, impl_count, 4)) return 0;
            sdef->impl_names = (char**)calloc(impl_count, sizeof(char*));
            if (!sdef->impl_names) return 0;
            for (uint32_t i = 0; i < impl_count; i++) {
                uint32_t iname_len;
                sdef->impl_names[i] = ctx_read_string(ctx, &iname_len);
                if (!sdef->impl_names[i]) return 0;
            }
        }

        // 反序列化关联常量
        uint32_t const_count;
        if (!ctx_read_u32(ctx, &const_count)) return 0;
        sdef->const_count = (int)const_count;
        if (const_count > 0) {
            // 每个条目 = 名字字符串（≥4 字节）+ 一个常量
            if (!ctx_count_fits(ctx, const_count, 5)) return 0;
            sdef->const_names = (char**)calloc(const_count, sizeof(char*));
            sdef->const_values = (Value*)calloc(const_count, sizeof(Value));
            if (!sdef->const_names || !sdef->const_values) return 0;
            for (uint32_t i = 0; i < const_count; i++) {
                uint32_t cname_len;
                sdef->const_names[i] = ctx_read_string(ctx, &cname_len);
                if (!sdef->const_names[i]) return 0;
                if (!deserialize_constant(ctx, &sdef->const_values[i])) return 0;
            }
        }

        *out_val = val_obj((Object*)sdef);
        return 1;
    }
    case CONST_TAG_CSTRUCT_DEF: {
        uint32_t name_len;
        char* name = ctx_read_string(ctx, &name_len);
        if (!name) return 0;
        uint32_t field_count, total_size, alignment;
        if (!ctx_read_u32(ctx, &field_count) ||
            !ctx_read_u32(ctx, &total_size) ||
            !ctx_read_u32(ctx, &alignment)) { free(name); return 0; }

        uint8_t is_packed, explicit_align;
        if (!ctx_read_u8(ctx, &is_packed) ||
            !ctx_read_u8(ctx, &explicit_align)) { free(name); return 0; }
        // 每个字段 = 名称字符串（≥4）+ 12 个以上固定字节
        if (field_count > 0 && !ctx_count_fits(ctx, field_count, 9)) { free(name); return 0; }

        ObjCStructDef* cdef = cstruct_def_new(name, (int)field_count,
                                               (int)total_size, (int)alignment);
        cdef->is_packed = (is_packed != 0);
        cdef->explicit_align = (int)explicit_align;
        free(name);

        for (uint32_t i = 0; i < field_count; i++) {
            uint32_t fname_len;
            char* fname = ctx_read_string(ctx, &fname_len);
            if (!fname) return 0;
            uint8_t type_kind;
            uint32_t offset, size, array_dim;
            if (!ctx_read_u8(ctx, &type_kind) ||
                !ctx_read_u32(ctx, &offset) ||
                !ctx_read_u32(ctx, &size) ||
                !ctx_read_u32(ctx, &array_dim)) { free(fname); return 0; }

            uint8_t has_struct_name;
            char* struct_name = NULL;
            if (!ctx_read_u8(ctx, &has_struct_name)) { free(fname); return 0; }
            if (has_struct_name) {
                uint32_t sn_len;
                struct_name = ctx_read_string(ctx, &sn_len);
                if (!struct_name) { free(fname); return 0; }
            }

            uint8_t element_type;
            if (!ctx_read_u8(ctx, &element_type)) { free(fname); free(struct_name); return 0; }

            cstruct_def_set_field(cdef, (int)i, fname, (TypeKind)type_kind,
                                  (int)offset, (int)size, (int)array_dim,
                                  struct_name, (TypeKind)element_type);
            free(fname);
            free(struct_name);
        }

        *out_val = val_obj((Object*)cdef);
        return 1;
    }
    case CONST_TAG_FACE_DEF: {
        uint32_t name_len;
        char* name = ctx_read_string(ctx, &name_len);
        if (!name) return 0;
        uint32_t method_count;
        if (!ctx_read_u32(ctx, &method_count)) { free(name); return 0; }
        // 每个方法 = 名称字符串（≥4）+ param_count u32 + 返回类型 u8
        if (method_count > 0 && !ctx_count_fits(ctx, method_count, 9)) { free(name); return 0; }

        ObjFaceDef* face = face_def_new(name, (int)method_count);
        free(name);

        for (uint32_t i = 0; i < method_count; i++) {
            uint32_t mname_len;
            char* mname = ctx_read_string(ctx, &mname_len);
            if (!mname) return 0;

            uint32_t param_count;
            uint8_t return_type_kind;
            if (!ctx_read_u32(ctx, &param_count) ||
                !ctx_read_u8(ctx, &return_type_kind)) { free(mname); return 0; }

            face->methods[i].name = mname;
            face->methods[i].param_count = (int)param_count;
            if (return_type_kind != TYPE_INFER) {
                face->methods[i].return_type = type_new((TypeKind)return_type_kind);
            } else {
                face->methods[i].return_type = NULL;
            }
            face->methods[i].param_types = NULL;
            if (param_count > 0) {
                if (!ctx_count_fits(ctx, param_count, 1)) return 0;   // mname 已交给 face->methods[i].name，不能 free
                // calloc：读取中途失败时未填槽为 NULL，GC 回收半成品 face 时 type_free(NULL) 安全
                face->methods[i].param_types = (TypeInfo**)calloc(param_count, sizeof(TypeInfo*));
                if (!face->methods[i].param_types) return 0;
                for (uint32_t j = 0; j < param_count; j++) {
                    uint8_t ptk;
                    if (!ctx_read_u8(ctx, &ptk)) return 0;
                    if (ptk != TYPE_INFER) {
                        face->methods[i].param_types[j] = type_new((TypeKind)ptk);
                    } else {
                        face->methods[i].param_types[j] = NULL;
                    }
                }
            }
        }

        *out_val = val_obj((Object*)face);
        return 1;
    }
    case CONST_TAG_MODULE_REF: {
        uint32_t name_len;
        char* name = ctx_read_string(ctx, &name_len);
        if (!name) return 0;
        uint8_t has_source_path;
        if (!ctx_read_u8(ctx, &has_source_path)) { free(name); return 0; }
        char* source_path = NULL;
        if (has_source_path) {
            uint32_t sp_len;
            source_path = ctx_read_string(ctx, &sp_len);
            if (!source_path) { free(name); return 0; }
        }
        ObjModule* mod = NULL;
        if (source_path) {
            mod = ctx->bundle_local ? bundle_local_find(ctx, source_path)
                                    : find_loaded_module(source_path);
        }
        if (source_path && !mod) {
            // verify 模式（g_bundle_verify_only）：只为校验字节流，不注册/不解析跨模块引用 ✓
            if (g_bundle_verify_only) {
                free(name);
                free(source_path);
                *out_val = val_null();
                return 1;
            }
            // 不再造「空壳模块」。空壳的 exports 是空字典、globals 为空、没有 init_chunk，
            // 程序会带着「模块存在但内容为空」静默跑下去；而且空壳会被 add_loaded_module
            // 注册进已加载列表，之后真正要加载该模块时 find_loaded_module 命中的是这个空壳。
            // 返回失败让上层回退（入口缓存 → 回源码编译；模块缓存 → 重新编译该模块）。
            free(name);
            free(source_path);
            return 0;
        }
        free(name);
        free(source_path);
        if (mod) {
            *out_val = val_obj((Object*)mod);
        } else {
            *out_val = val_null();
        }
        return 1;
    }
    case CONST_TAG_MODULE: {
        uint32_t name_len;
        char* name = ctx_read_string(ctx, &name_len);
        if (!name) return 0;
        uint8_t has_source_path;
        if (!ctx_read_u8(ctx, &has_source_path)) { free(name); return 0; }
        char* source_path = NULL;
        if (has_source_path) {
            uint32_t sp_len;
            source_path = ctx_read_string(ctx, &sp_len);
            if (!source_path) { free(name); return 0; }
        }
        ObjModule* mod = NULL;
        if (source_path && !g_bundle_verify_only) {
            mod = ctx->bundle_local ? bundle_local_find(ctx, source_path)
                                    : find_loaded_module(source_path);
        }
        if (!mod) {
            mod = (ObjModule*)gc_alloc(sizeof(ObjModule), OBJ_MODULE);
            mod->name = name;
            mod->source_path = source_path;
            mod->exports = dict_new(4);
            mod->frame = NULL;
            mod->native_imports = NULL;
            mod->native_import_count = 0;
            mod->globals = NULL;
            mod->global_count = 0;
            mod->global_capacity = 0;
            mod->init_chunk = NULL;
            mod->initialized = 0;
            mod->export_mappings = NULL;
            mod->export_mapping_count = 0;
            // ★ 2026-10-24：槽位→导出名反查表（运行时建）+ use 再导出三件套。
            //   ⚠ 后三个以前在这条路径上**没初始化**（只有 module_new 里初始化过）——
            //     靠 gc_alloc 恰好清零才没炸；这里补齐，免得哪天分配器换了就静默读野指针。
            mod->slot_export_names = NULL;
            mod->slot_export_cap = 0;
            mod->use_reexport_names = NULL;
            mod->use_reexport_kinds = NULL;
            mod->use_reexport_count = 0;
            if (source_path && !g_bundle_verify_only) {
                if (ctx->bundle_local) {
                    bundle_local_add(ctx, source_path, mod);
                } else {
                    add_loaded_module_public(source_path, mod);
                }
            }
        } else {
            free(name);
            free(source_path);
        }

        uint32_t global_count;
        if (!ctx_read_u32(ctx, &global_count)) return 0;
        // 命中已加载模块（编译期留下的占位模块）时，这些字段可能已有一份 ⇒ 先释放旧值
        if (mod->globals) {
            free(mod->globals);
            mod->globals = NULL;
        }
        mod->global_count = (int)global_count;
        mod->global_capacity = (int)global_count > 0 ? (int)global_count : 0;
        mod->globals = NULL;
        if (global_count > 0) {
            if (!ctx_count_fits(ctx, global_count, 1)) return 0;
            mod->globals = (Value*)malloc(sizeof(Value) * global_count);
            if (!mod->globals) return 0;
            // ★ 2026-12-31（压测发现）：先整体置 null 再逐项反序列化 —— 中途失败时 mod 是
            //   已在 GC 堆上的半成品对象，未填槽位若保持 malloc 垃圾，GC 标记/验图会把它
            //   当 Value 读（野指针）；失败后 mod 交给 GC 回收，必须保证所有槽位是合法值。
            for (uint32_t i = 0; i < global_count; i++) mod->globals[i] = val_null();
            for (uint32_t i = 0; i < global_count; i++) {
                if (!deserialize_constant(ctx, &mod->globals[i])) return 0;
            }
        }

        uint32_t export_count;
        if (!ctx_read_u32(ctx, &export_count)) return 0;
        if (export_count > 0 && !ctx_count_fits(ctx, export_count, 2)) return 0;
        for (uint32_t i = 0; i < export_count; i++) {
            Value key_val, val;
            if (!deserialize_constant(ctx, &key_val)) return 0;
            if (!deserialize_constant(ctx, &val)) return 0;
            dict_set(mod->exports, key_val, val);
        }

        {
            uint32_t ni_count;
            if (!ctx_read_u32(ctx, &ni_count)) return 0;
            if (mod->native_imports) {
                for (int i = 0; i < mod->native_import_count; i++) free(mod->native_imports[i]);
                free(mod->native_imports);
                mod->native_imports = NULL;
            }
            mod->native_import_count = (int)ni_count;
            mod->native_imports = NULL;
            if (ni_count > 0) {
                if (!ctx_count_fits(ctx, ni_count, 4)) return 0;
                // calloc：失败时未填项为 NULL，GC 回收半成品模块时 free(NULL) 安全
                mod->native_imports = (char**)calloc(ni_count, sizeof(char*));
                if (!mod->native_imports) return 0;
                for (uint32_t i = 0; i < ni_count; i++) {
                    uint32_t name_len;
                    mod->native_imports[i] = ctx_read_string(ctx, &name_len);
                    if (!mod->native_imports[i]) return 0;
                }
            }
        }

        // 反序列化 init_chunk
        {
            uint8_t has_init_chunk;
            if (!ctx_read_u8(ctx, &has_init_chunk)) return 0;
            if (has_init_chunk) {
                Chunk* chunk = (Chunk*)malloc(sizeof(Chunk));
                if (!chunk) return 0;
                chunk_init(chunk);
                if (!deserialize_chunk_data(ctx, chunk)) {
                    chunk_free(chunk);
                    free(chunk);
                    return 0;
                }
                if (!verify_chunk_report(chunk, chunk->local_count)) {
                    chunk_free(chunk);
                    free(chunk);
                    return 0;
                }
                // 命中已加载模块时可能已有编译期留下的 init_chunk ⇒ 先释放旧值
                if (mod->init_chunk) {
                    chunk_free(mod->init_chunk);
                    free(mod->init_chunk);
                }
                mod->init_chunk = chunk;
            }
        }

        // 反序列化 export_mappings
        {
            uint32_t em_count;
            if (!ctx_read_u32(ctx, &em_count)) return 0;
            if (mod->export_mappings) {
                for (int i = 0; i < mod->export_mapping_count; i++) free(mod->export_mappings[i].name);
                free(mod->export_mappings);
                mod->export_mappings = NULL;
            }
            mod->export_mapping_count = (int)em_count;
            mod->export_mappings = NULL;
            if (em_count > 0) {
                // 每个条目 = 名称字符串（≥4）+ global_index u32
                if (!ctx_count_fits(ctx, em_count, 8)) return 0;
                // calloc：失败时未填条目的 name 为 NULL，GC 回收半成品模块时 free(NULL) 安全
                mod->export_mappings = (ExportGlobalMapping*)calloc(em_count, sizeof(ExportGlobalMapping));
                if (!mod->export_mappings) return 0;
                for (uint32_t i = 0; i < em_count; i++) {
                    uint32_t name_len;
                    mod->export_mappings[i].name = ctx_read_string(ctx, &name_len);
                    if (!mod->export_mappings[i].name) return 0;
                    uint32_t gidx;
                    if (!ctx_read_u32(ctx, &gidx)) return 0;
                    mod->export_mappings[i].global_index = (int)gidx;
                }
            }
        }

        // 反序列化 use_reexport（use 导入的需要 re-export 的类型）
        {
            uint32_t ur_count;
            if (!ctx_read_u32(ctx, &ur_count)) return 0;
            if (mod->use_reexport_names) {
                for (int i = 0; i < mod->use_reexport_count; i++) free(mod->use_reexport_names[i]);
                free(mod->use_reexport_names);
                mod->use_reexport_names = NULL;
            }
            free(mod->use_reexport_kinds);
            mod->use_reexport_kinds = NULL;
            mod->use_reexport_count = (int)ur_count;
            mod->use_reexport_names = NULL;
            mod->use_reexport_kinds = NULL;
            if (ur_count > 0) {
                // 每个条目 = 名称字符串（≥4）+ kind i32 ⇒ 至少 8 字节
                if (!ctx_count_fits(ctx, ur_count, 8)) return 0;
                // calloc：失败时未填项为 NULL，GC 回收半成品模块时 free(NULL) 安全
                mod->use_reexport_names = (char**)calloc(ur_count, sizeof(char*));
                mod->use_reexport_kinds = (int*)calloc(ur_count, sizeof(int));
                if (!mod->use_reexport_names || !mod->use_reexport_kinds) return 0;
                for (uint32_t i = 0; i < ur_count; i++) {
                    uint32_t nlen;
                    mod->use_reexport_names[i] = ctx_read_string(ctx, &nlen);
                    if (!mod->use_reexport_names[i]) return 0;
                    int32_t kind;
                    if (!ctx_read_i32(ctx, &kind)) return 0;
                    mod->use_reexport_kinds[i] = kind;
                }
            }
        }

        // 反序列化后，将模块内所有函数/闭包的 module 指针指向此模块
        // 因为序列化时 func->module 未保存，反序列化后为 NULL
        {
            extern void update_module_function_ptrs(ObjModule* src_module, ObjModule* dst_module);
            update_module_function_ptrs(mod, mod);
        }

        *out_val = val_obj((Object*)mod);
        return 1;
    }
    case CONST_TAG_FFI_PTR: {
        uint64_t ptr_val, size_val;
        uint8_t owned, freed, element_type;
        if (!ctx_read_u64(ctx, &ptr_val) ||
            !ctx_read_u64(ctx, &size_val) ||
            !ctx_read_u8(ctx, &owned) ||
            !ctx_read_u8(ctx, &freed) ||
            !ctx_read_u8(ctx, &element_type)) return 0;
        ObjFFIPointer* p = (ObjFFIPointer*)gc_alloc(sizeof(ObjFFIPointer), OBJ_FFI_POINTER);
        p->ptr = (void*)(uintptr_t)ptr_val;
        p->size = (size_t)size_val;
        p->owned = owned;
        p->freed = freed;
        p->element_type = (TypeKind)element_type;
        *out_val = val_obj((Object*)p);
        return 1;
    }
    case CONST_TAG_CLOSURE: {
        Value func_val;
        if (!deserialize_constant(ctx, &func_val)) return 0;
        uint32_t upvalue_count;
        if (!ctx_read_u32(ctx, &upvalue_count)) return 0;
        // 闭包的 upvalues[] 只有 MAX_UPVALUES 个槽：越界会让 GC 遍历/调用时越界读写
        if ((int)upvalue_count < 0 || upvalue_count > MAX_UPVALUES) return 0;
        ObjFunction* func = NULL;
        if (val_is_obj(func_val) && val_as_obj(func_val)->type == OBJ_FUNCTION) {
            func = (ObjFunction*)val_as_obj(func_val);
        }
        ObjClosure* closure = (ObjClosure*)gc_alloc(sizeof(ObjClosure), OBJ_CLOSURE);
        closure->function = func;
        closure->upvalue_count = (int)upvalue_count;
        for (int i = 0; i < (int)upvalue_count && i < MAX_UPVALUES; i++) {
            closure->upvalues[i] = NULL;
        }
        // 泛型类型参数
        uint32_t tp_count;
        if (!ctx_read_u32(ctx, &tp_count)) return 0;
        closure->type_param_count = (int)tp_count;
        closure->type_param_args = NULL;
        if (tp_count > 0) {
            if (!ctx_count_fits(ctx, tp_count, 4)) return 0;
            closure->type_param_args = (char**)malloc(sizeof(char*) * tp_count);
            for (uint32_t i = 0; i < tp_count; i++) {
                uint32_t tp_len;
                char* tp_str = ctx_read_string(ctx, &tp_len);
                if (!tp_str) {
                    for (uint32_t j = 0; j < i; j++) free(closure->type_param_args[j]);
                    free(closure->type_param_args);
                    closure->type_param_args = NULL;
                    closure->type_param_count = 0;
                    return 0;
                }
                closure->type_param_args[i] = tp_str;
            }
        }
        *out_val = val_obj((Object*)closure);
        return 1;
    }
    case CONST_TAG_FFI_LIB: {
        uint8_t has_path;
        if (!ctx_read_u8(ctx, &has_path)) return 0;
        if (has_path) {
            uint32_t path_len;
            char* path = ctx_read_string(ctx, &path_len);
            if (!path) return 0;
            extern Value ffi_reload_library(const char* path);
            Value lib_val = ffi_reload_library(path);
            free(path);
            *out_val = lib_val;
            return 1;
        }
        *out_val = val_null();
        return 1;
    }
    default:
        return 0;
    }
}

// ============================================================================
// Chunk 反序列化
// ============================================================================

static int deserialize_chunk_data(DeserializeCtx* ctx, Chunk* chunk) {
    uint32_t filename_len;
    char* filename = ctx_read_string(ctx, &filename_len);
    if (!filename) return 0;
    if (chunk->filename) free(chunk->filename);
    chunk->filename = filename;

    uint32_t local_count, const_count;
    if (!ctx_read_u32(ctx, &local_count) || !ctx_read_u32(ctx, &const_count)) return 0;
    chunk->local_count = (int)local_count;

    if (const_count > 0) {
        // ★ 2026-10-31：const_count 来自文件、可能被改坏。每个常量至少占 1 字节
        //   ⇒ 大于"剩余字节数"的一定是损坏文件。不先拦就会按 4B 计数 × 2 分配
        //   几十 GB（ASAN 实测 out-of-memory），普通构建则可能 malloc 失败后越界写。
        uint64_t remain = (ctx->pos < ctx->size) ? (uint64_t)(ctx->size - ctx->pos) : 0;
        if ((uint64_t)const_count > remain) return 0;
        chunk->const_capacity = (int)const_count * 2;
        if (chunk->const_capacity < 8) chunk->const_capacity = 8;
        chunk->constants = (Value*)malloc(sizeof(Value) * chunk->const_capacity);
        if (!chunk->constants) return 0;
        chunk->const_cnt = 0;
        for (uint32_t i = 0; i < const_count; i++) {
            if (!deserialize_constant(ctx, &chunk->constants[i])) return 0;
            chunk->const_cnt++;
        }
    }

    uint32_t code_len;
    if (!ctx_read_u32(ctx, &code_len)) return 0;
    chunk->len = 0;
    // ★ 2026-10-31：先校验长度再分配（原来先 malloc、后校验 ⇒ 损坏的 code_len
    //   会直接请求巨大内存）。
    uint64_t remain_code = (ctx->pos < ctx->size) ? (uint64_t)(ctx->size - ctx->pos) : 0;
    if (code_len > 0 && (uint64_t)code_len > remain_code) return 0;
    chunk->code_capacity = (int)code_len > 0 ? (int)code_len * 2 : 8;
    chunk->code = (uint8_t*)malloc(chunk->code_capacity);
    if (!chunk->code) return 0;
    if (code_len > 0) {
        memcpy(chunk->code, ctx->data + ctx->pos, code_len);
        ctx->pos += code_len;
        chunk->len = (int)code_len;
    }

    uint8_t has_lines;
    if (!ctx_read_u8(ctx, &has_lines)) return 0;
    if (has_lines && chunk->len > 0) {
        chunk->lines = (int*)malloc(sizeof(int) * chunk->code_capacity);
        if (!chunk->lines) return 0;
        // RLE 展开（与 serialize_chunk 的编码对称）：读"段长 + 行号"直到铺满 code_len。
        // 段长为 0 或越界 = 文件损坏 ⇒ 直接判错（不截断、不补零，否则行号表会静默错位）。
        int filled = 0;
        while (filled < chunk->len) {
            uint32_t run_len, line;
            if (!ctx_read_varint(ctx, &run_len) || !ctx_read_varint(ctx, &line)) return 0;
            if (run_len == 0 || run_len > (uint32_t)(chunk->len - filled)) return 0;
            for (uint32_t k = 0; k < run_len; k++) {
                chunk->lines[filled + (int)k] = (int)line;
            }
            filled += (int)run_len;
        }
    }

    return 1;
}

// ============================================================================
// Scope 反序列化
// ============================================================================

static Scope* deserialize_scope_data(DeserializeCtx* ctx) {
    uint32_t global_var_count, global_func_count;
    if (!ctx_read_u32(ctx, &global_var_count) ||
        !ctx_read_u32(ctx, &global_func_count)) return NULL;

    Scope* scope = scope_new(NULL, 0);
    if (!scope) return NULL;
    scope->global_var_index = (int)global_var_count;
    scope->global_func_index = (int)global_func_count;

    uint32_t sym_count;
    if (!ctx_read_u32(ctx, &sym_count)) return NULL;

    for (uint32_t i = 0; i < sym_count; i++) {
        uint8_t kind;
        if (!ctx_read_u8(ctx, &kind)) return NULL;

        uint32_t name_len;
        char* name = ctx_read_string(ctx, &name_len);
        if (!name) return NULL;

        int32_t index;
        uint8_t is_captured, type_kind;
        if (!ctx_read_i32(ctx, &index) ||
            !ctx_read_u8(ctx, &is_captured) ||
            !ctx_read_u8(ctx, &type_kind)) { free(name); return NULL; }

        Symbol* sym = scope_define(scope, name, (SymKind)kind);
        free(name);
        if (sym) {
            sym->index = index;
            sym->is_captured = is_captured;
            if ((TypeKind)type_kind != TYPE_INFER) {
                sym->type = type_new((TypeKind)type_kind);
            }
        }

        uint8_t has_dict_keys;
        if (!ctx_read_u8(ctx, &has_dict_keys)) return NULL;
        if (has_dict_keys) {
            uint32_t dk_count;
            if (!ctx_read_u32(ctx, &dk_count)) return NULL;
            for (uint32_t j = 0; j < dk_count; j++) {
                uint32_t dk_len;
                char* dk = ctx_read_string(ctx, &dk_len);
                if (!dk) return NULL;
                if (sym) symbol_add_dict_key(sym, dk);
                free(dk);
            }
        }

        // 反序列化 clib 函数签名信息
        if ((SymKind)kind == SYM_CLIB && sym) {
            uint32_t func_count;
            if (!ctx_read_u32(ctx, &func_count)) return NULL;
            sym->clib_func_count = (int)func_count;
            sym->clib_func_names = (char**)malloc(func_count * sizeof(char*));
            sym->clib_func_return_types = (TypeInfo**)malloc(func_count * sizeof(TypeInfo*));
            sym->clib_func_param_counts = (int*)malloc(func_count * sizeof(int));
            sym->clib_func_param_types = (TypeInfo***)malloc(func_count * sizeof(TypeInfo**));
            for (uint32_t j = 0; j < func_count; j++) {
                uint32_t fname_len;
                char* fname = ctx_read_string(ctx, &fname_len);
                if (!fname) return NULL;
                sym->clib_func_names[j] = fname;
                uint8_t ret_kind;
                if (!ctx_read_u8(ctx, &ret_kind)) return NULL;
                if ((TypeKind)ret_kind != TYPE_INFER) {
                    sym->clib_func_return_types[j] = type_new((TypeKind)ret_kind);
                } else {
                    sym->clib_func_return_types[j] = NULL;
                }
                uint32_t param_count;
                if (!ctx_read_u32(ctx, &param_count)) return NULL;
                sym->clib_func_param_counts[j] = (int)param_count;
                sym->clib_func_param_types[j] = (TypeInfo**)malloc(param_count * sizeof(TypeInfo*));
                for (uint32_t k = 0; k < param_count; k++) {
                    uint8_t pkind;
                    if (!ctx_read_u8(ctx, &pkind)) return NULL;
                    if ((TypeKind)pkind != TYPE_INFER) {
                        sym->clib_func_param_types[j][k] = type_new((TypeKind)pkind);
                    } else {
                        sym->clib_func_param_types[j][k] = NULL;
                    }
                }
            }
        }

        // 反序列化 cfunc 回调签名信息
        if ((SymKind)kind == SYM_CFUNC && sym) {
            uint32_t param_count;
            if (!ctx_read_u32(ctx, &param_count)) return NULL;
            sym->cfunc_param_count = (int)param_count;
            uint8_t ret_kind;
            if (!ctx_read_u8(ctx, &ret_kind)) return NULL;
            if ((TypeKind)ret_kind != TYPE_INFER) {
                sym->cfunc_return_type = type_new((TypeKind)ret_kind);
            } else {
                sym->cfunc_return_type = NULL;
            }
            sym->cfunc_param_types = (TypeInfo**)malloc(param_count * sizeof(TypeInfo*));
            for (uint32_t j = 0; j < param_count; j++) {
                uint8_t pkind;
                if (!ctx_read_u8(ctx, &pkind)) return NULL;
                if ((TypeKind)pkind != TYPE_INFER) {
                    sym->cfunc_param_types[j] = type_new((TypeKind)pkind);
                } else {
                    sym->cfunc_param_types[j] = NULL;
                }
            }
        }
    }

    return scope;
}

// ============================================================================
// 公共 API
// ============================================================================

SerializeResult chunk_serialize(const char* path, Chunk* chunk, Scope* global_scope) {
    // DCE：**只有这里**（入口 .lenb = 随源码分发的产物）开裁剪。其余写出路径
    // （.lenomc 模块缓存、entry_*.lenb 入口缓存走的 chunk_serialize_to_memory）
    // 一律写完整函数体 —— 前者写在模块编译期间（引用图不完整）且会被反复复用，
    // 后者是运行期缓存（裁剪与否不影响分发体积，少一层风险）。
    dce_set_active(dce_enabled());
    clear_serialized_modules();
    WriteBuffer wb;
    wb_init(&wb);

    uint32_t magic = LENO_BIN_MAGIC;
    wb_write_u32(&wb, magic);
    wb_write_u32(&wb, LENO_BIN_VERSION);
    wb_write_u32(&wb, 0);

    uint64_t src_hash = 0;
    if (chunk && chunk->filename) {
#ifdef _WIN32
        int wideLen = MultiByteToWideChar(CP_UTF8, 0, chunk->filename, -1, NULL, 0);
        wchar_t* widePath = (wchar_t*)malloc(wideLen * sizeof(wchar_t));
        MultiByteToWideChar(CP_UTF8, 0, chunk->filename, -1, widePath, wideLen);
        FILE* f = _wfopen(widePath, L"rb");
        free(widePath);
#else
        FILE* f = fopen(chunk->filename, "rb");
#endif
        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            char* src = (char*)malloc(sz + 1);
            if (src) {
                size_t rd = fread(src, 1, sz, f);
                src[rd] = '\0';
                src_hash = serialize_source_hash(src, rd);
                free(src);
            }
            fclose(f);
        }
    }
    wb_write_u64(&wb, src_hash);

    if (!serialize_scope_data(&wb, global_scope)) {
        dce_set_active(0);
        wb_free(&wb);
        return SERIALIZE_ERR_FORMAT;
    }

    if (!serialize_chunk(&wb, chunk)) {
        dce_set_active(0);
        wb_free(&wb);
        return SERIALIZE_ERR_FORMAT;
    }
    dce_set_active(0);   // 入口产物写完 ⇒ 立刻关掉裁剪（后续任何写出都是完整体）

#ifdef _WIN32
    int wideLen = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    wchar_t* widePath = (wchar_t*)malloc(wideLen * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, path, -1, widePath, wideLen);
    FILE* file = _wfopen(widePath, L"wb");
    free(widePath);
#else
    FILE* file = fopen(path, "wb");
#endif

    if (!file) {
        wb_free(&wb);
        return SERIALIZE_ERR_FILE;
    }

    size_t total_size = wb.size;
    size_t written = fwrite(wb.data, 1, total_size, file);
    fclose(file);
    wb_free(&wb);

    if (written != total_size) {
        return SERIALIZE_ERR_WRITE;
    }
    return SERIALIZE_OK;
}

SerializeResult chunk_deserialize(const char* path, Chunk* out_chunk, Scope** out_scope) {
#ifdef _WIN32
    int wideLen = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    wchar_t* widePath = (wchar_t*)malloc(wideLen * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, path, -1, widePath, wideLen);
    FILE* file = _wfopen(widePath, L"rb");
    free(widePath);
#else
    FILE* file = fopen(path, "rb");
#endif

    if (!file) return SERIALIZE_ERR_FILE;

    fseek(file, 0, SEEK_END);
    long file_size = ftell(file);
    fseek(file, 0, SEEK_SET);

    if (file_size < 20) {
        fclose(file);
        return SERIALIZE_ERR_FORMAT;
    }

    uint8_t* data = (uint8_t*)malloc(file_size);
    if (!data) {
        fclose(file);
        return SERIALIZE_ERR_MEMORY;
    }

    size_t read = fread(data, 1, file_size, file);
    fclose(file);

    if ((long)read != file_size) {
        free(data);
        return SERIALIZE_ERR_READ;
    }

    DeserializeCtx ctx;
    ctx.data = data;
    ctx.size = (size_t)file_size;
    ctx.pos = 0;
    // 字符串去重表（T17 ①）：**栈上结构体必须显式清零**（这里不是整体 memset ✓）
    ctx.in_refs = NULL;
    ctx.in_ref_count = 0;
    ctx.in_ref_cap = 0;
    ctx.bundle_local = 0;   // 非 bundle 路径：模块解析走全局 loaded_modules（老行为）

    uint32_t magic, version, flags;
    uint64_t src_hash;
    if (!ctx_read_u32(&ctx, &magic) ||
        !ctx_read_u32(&ctx, &version) ||
        !ctx_read_u32(&ctx, &flags) ||
        !ctx_read_u64(&ctx, &src_hash)) {
        free(data);
        return SERIALIZE_ERR_FORMAT;
    }

    if (magic != LENO_BIN_MAGIC) {
        free(data);
        return SERIALIZE_ERR_MAGIC;
    }

    if (version != LENO_BIN_VERSION) {
        free(data);
        return SERIALIZE_ERR_VERSION;
    }

    Scope* scope = deserialize_scope_data(&ctx);
    if (!scope) {
        free(data);
        return SERIALIZE_ERR_FORMAT;
    }

    chunk_init(out_chunk);
    if (!deserialize_chunk_data(&ctx, out_chunk)) {
        scope_free(scope);
        chunk_free(out_chunk);
        free(data);
        return SERIALIZE_ERR_FORMAT;
    }
    if (!verify_chunk_report(out_chunk, out_chunk->local_count)) {
        scope_free(scope);
        chunk_free(out_chunk);
        free(data);
        return SERIALIZE_ERR_FORMAT;
    }

    *out_scope = scope;
    // 字符串去重表（T17 ①）：只在**成功路径**释放。
    //   错误路径要么在"读任何字符串之前"就返回（magic/版本不符 ⇒ `in_refs` 仍是 NULL ✓），
    //   要么是"文件中途损坏"这类一次性失败（进程随后报错退出 ⇒ 泄漏有界、可接受 ✓）——
    //   为了不在十几处 `return SERIALIZE_ERR_*` 上撒同一个 free，这里明确取这个取舍 ✓
    ctx_intern_free(&ctx);
    free(data);
    return SERIALIZE_OK;
}

SerializeResult chunk_serialize_to_memory(Chunk* chunk, Scope* global_scope,
                                          uint8_t** out_data, size_t* out_size) {
    clear_serialized_modules();
    WriteBuffer wb;
    wb_init(&wb);

    uint32_t magic = LENO_BIN_MAGIC;
    wb_write_u32(&wb, magic);
    wb_write_u32(&wb, LENO_BIN_VERSION);
    wb_write_u32(&wb, 0);

    uint64_t src_hash = 0;
    if (chunk && chunk->filename) {
#ifdef _WIN32
        int wideLen = MultiByteToWideChar(CP_UTF8, 0, chunk->filename, -1, NULL, 0);
        wchar_t* widePath = (wchar_t*)malloc(wideLen * sizeof(wchar_t));
        MultiByteToWideChar(CP_UTF8, 0, chunk->filename, -1, widePath, wideLen);
        FILE* f = _wfopen(widePath, L"rb");
        free(widePath);
#else
        FILE* f = fopen(chunk->filename, "rb");
#endif
        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            char* src = (char*)malloc(sz + 1);
            if (src) {
                size_t rd = fread(src, 1, sz, f);
                src[rd] = '\0';
                src_hash = serialize_source_hash(src, rd);
                free(src);
            }
            fclose(f);
        }
    }
    wb_write_u64(&wb, src_hash);

    if (!serialize_scope_data(&wb, global_scope)) {
        wb_free(&wb);
        return SERIALIZE_ERR_FORMAT;
    }

    if (!serialize_chunk(&wb, chunk)) {
        wb_free(&wb);
        return SERIALIZE_ERR_FORMAT;
    }

    // 转移 WriteBuffer 的**数据**给调用方；但内部去重表（in_payload/in_slots/in_used）
    // 仍归 wb 所有 —— 只把 data 置空再 wb_free，否则每次序列化都会漏掉这三块内存。
    *out_data = wb.data;
    *out_size = wb.size;
    wb.data = NULL;
    wb.size = 0;
    wb.capacity = 0;
    wb_free(&wb);
    return SERIALIZE_OK;
}

SerializeResult chunk_deserialize_from_memory(uint8_t* data, size_t size,
                                              Chunk* out_chunk, Scope** out_scope) {
    if (size < 20) return SERIALIZE_ERR_FORMAT;

    DeserializeCtx ctx;
    ctx.data = data;
    ctx.size = size;
    ctx.pos = 0;
    // 字符串去重表（T17 ①）：栈上结构体必须显式清零（同上面那处 ✓）
    ctx.in_refs = NULL;
    ctx.in_ref_count = 0;
    ctx.in_ref_cap = 0;
    ctx.bundle_local = 0;   // 非 bundle 路径：模块解析走全局 loaded_modules（老行为）

    uint32_t magic, version, flags;
    uint64_t src_hash;
    if (!ctx_read_u32(&ctx, &magic) ||
        !ctx_read_u32(&ctx, &version) ||
        !ctx_read_u32(&ctx, &flags) ||
        !ctx_read_u64(&ctx, &src_hash)) {
        return SERIALIZE_ERR_FORMAT;
    }

    if (magic != LENO_BIN_MAGIC) return SERIALIZE_ERR_MAGIC;
    if (version != LENO_BIN_VERSION) return SERIALIZE_ERR_VERSION;

    Scope* scope = deserialize_scope_data(&ctx);
    if (!scope) return SERIALIZE_ERR_FORMAT;

    chunk_init(out_chunk);
    if (!deserialize_chunk_data(&ctx, out_chunk)) {
        scope_free(scope);
        chunk_free(out_chunk);
        return SERIALIZE_ERR_FORMAT;
    }
    if (!verify_chunk_report(out_chunk, out_chunk->local_count)) {
        scope_free(scope);
        chunk_free(out_chunk);
        return SERIALIZE_ERR_FORMAT;
    }

    *out_scope = scope;
    ctx_intern_free(&ctx);   // 字符串去重表（T17 ①）—— 取舍同上（只在成功路径释放 ✓）
    return SERIALIZE_OK;
}

int serialize_is_binary_file(const char* path) {
    if (!path) return 0;
    size_t len = strlen(path);
    size_t ext_len = strlen(LENO_BIN_EXT);
    if (len < ext_len) return 0;
    return strcmp(path + len - ext_len, LENO_BIN_EXT) == 0;
}

char* serialize_get_bin_path(const char* source_path) {
    if (!source_path) return NULL;

    size_t len = strlen(source_path);
    const char* ext = strrchr(source_path, '.');

    char* bin_path;
    if (ext && (strcmp(ext, ".leno") == 0 || strcmp(ext, ".lenb") == 0)) {
        size_t base_len = ext - source_path;
        bin_path = (char*)malloc(base_len + strlen(LENO_BIN_EXT) + 1);
        memcpy(bin_path, source_path, base_len);
        strcpy(bin_path + base_len, LENO_BIN_EXT);
    } else {
        bin_path = (char*)malloc(len + strlen(LENO_BIN_EXT) + 1);
        strcpy(bin_path, source_path);
        strcat(bin_path, LENO_BIN_EXT);
    }
    return bin_path;
}

int serialize_cache_is_valid(const char* source_path, const char* bin_path) {
    struct stat src_stat, bin_stat;
    if (leno_stat(source_path, &src_stat) != 0 || leno_stat(bin_path, &bin_stat) != 0) return 0;
    return bin_stat.st_mtime >= src_stat.st_mtime;
}

// ============================================================================
// 模块编译缓存（.lenomc）实现
// ============================================================================

// 计算模块缓存文件路径：<cache_dir>/<fnv1a(full_path)>.lenomc
char* module_cache_path_for(const char* full_path, const char* cache_dir) {
    if (!full_path || !cache_dir) return NULL;
    uint64_t hash = serialize_source_hash(full_path, strlen(full_path));
    size_t dir_len = strlen(cache_dir);
    // 确保目录后有路径分隔符
    int need_sep = 0;
    if (dir_len > 0) {
        char last = cache_dir[dir_len - 1];
#ifdef _WIN32
        if (last != '\\' && last != '/') need_sep = 1;
#else
        if (last != '/') need_sep = 1;
#endif
    }
    char sep_buf[2] = {0};
    if (need_sep) {
#ifdef _WIN32
        sep_buf[0] = '\\';
#else
        sep_buf[0] = '/';
#endif
    }
    // 20 位十六进制哈希 + 扩展名 + 分隔符 + \0
    size_t buf_size = dir_len + (need_sep ? 1 : 0) + 20 + strlen(LENO_MODCACHE_EXT) + 1;
    char* path = (char*)malloc(buf_size);
    if (!path) return NULL;
    snprintf(path, buf_size, "%s%s%llx%s",
             cache_dir, sep_buf, (unsigned long long)hash, LENO_MODCACHE_EXT);
    return path;
}

// 读 .lenomc 头（自身快照 + 编译时闭包快照）—— 定义在下方「源码闭包快照」一节，
// 这里前向声明：序列化时要用它把直接依赖的闭包合并进自己的 header。
static int module_cache_read_header(const char* src_path,
                                    uint64_t* out_self_size, uint64_t* out_self_hash,
                                    LenoCacheSourceSnap** out_deps, int* out_dep_count);

// 序列化单个模块到缓存文件
// 依赖的其他模块以 CONST_TAG_MODULE_REF（仅路径）形式存储，路径收集到 header
SerializeResult module_cache_serialize(const char* cache_path, ObjModule* mod, const char* source) {
    if (!cache_path || !mod) return SERIALIZE_ERR_FILE;

    // 计算源文件哈希与大小（用于失效判定）
    // 注意：source 由 read_file 以文本模式读取（Windows 下 CRLF→LF），
    // 哈希基于文本模式内容计算；大小用 stat 取磁盘真实字节数（含 CRLF），
    // 以便反序列化时 O(1) stat 预检能匹配（st_size 与文本模式 strlen 在 Windows 不等）。
    uint64_t src_hash = 0;
    uint64_t src_size = 0;
    if (source) {
        src_hash = serialize_source_hash(source, strlen(source));
    }
    if (mod->source_path) {
        struct stat st;
        if (leno_stat(mod->source_path, &st) == 0) {
            src_size = (uint64_t)st.st_size;
        } else if (source) {
            src_size = (uint64_t)strlen(source);
        }
    } else if (source) {
        src_size = (uint64_t)strlen(source);
    }

    clear_serialized_modules();
    cache_dep_paths_clear();

    // 预标记 loaded_modules 中除目标 mod 外的所有模块为「已序列化」
    // 使目标模块常量池中的依赖模块以 CONST_TAG_MODULE_REF 形式输出
    int total = loaded_modules_get_count();
    for (int i = 0; i < total; i++) {
        ObjModule* m = loaded_modules_get(i);
        if (m && m != mod && m->source_path) {
            mark_module_serialized(m->source_path);
        }
    }

    cache_serialize_active = 1;

    // 先序列化 body 到临时 buffer（同时经 hook 收集依赖路径）
    WriteBuffer wb_body;
    wb_init(&wb_body);
    int ok = serialize_constant(&wb_body, val_obj((Object*)mod));

    cache_serialize_active = 0;

    if (!ok) {
        wb_free(&wb_body);
        cache_dep_paths_clear();
        clear_serialized_modules();
        return SERIALIZE_ERR_FORMAT;
    }

    // ★ 依赖段 = 「编译时看到的整条源码闭包快照」（2026-12-05，格式 v61）
    //   为什么不能只写直接依赖的路径：父缓存校验时必须拿「父模块**编译那一刻**」的依赖
    //   快照去比；现场去读依赖的缓存头会被"依赖本轮先被重编译、头已刷新"污染
    //   （详见 leno_cache_closure_collect 的注释）。这里就地把闭包固化进 header。
    //   直接依赖的缓存头在本轮都已校验/刚写完 ⇒ 它们记录的快照描述的就是当前源码。
    LenoCacheSourceSnap* closure = NULL;
    int closure_count = 0;
    if (cache_dep_count > 0) {
        if (leno_cache_closure_collect((const char* const*)cache_dep_paths, cache_dep_count,
                                      module_cache_read_header, &closure, &closure_count) != 0) {
            wb_free(&wb_body);
            cache_dep_paths_clear();
            clear_serialized_modules();
            return SERIALIZE_ERR_FORMAT;   // fail-closed：依赖快照取不全 ⇒ 不写缓存
        }
    }

    // §8.112：把「运行中 exe 的指纹」写进 header —— 模块字节码里同样烙着**编译期决策**
    // （native 方法签名 / 模块常量 / 实例方法表 / 求值语义），而这些东西**没有源文件**
    // ⇒ 只看 src_hash + dep_hash 会漏掉整类失效输入（实测事故见 §8.111 / §8.112：
    //   `times.ms` 注册由 TYPE_INT 改 TYPE_FLOAT 后，缓存仍被判有效 ⇒ 静默错误代码）。
    // 取不到指纹（返回 0）就不写这份缓存：fail-closed，宁可重编译。
    uint64_t bin_fp = cache_runtime_binary_fingerprint();
    if (bin_fp == 0) {
        leno_cache_closure_free(closure, closure_count);
        wb_free(&wb_body);
        cache_dep_paths_clear();
        clear_serialized_modules();
        return SERIALIZE_ERR_FORMAT;
    }

    // 组装最终文件：header + dep_count + 逐项（路径 + 源大小 + 源哈希） + body
    WriteBuffer wb;
    wb_init(&wb);
    wb_write_u32(&wb, LENO_MODCACHE_MAGIC);
    wb_write_u32(&wb, LENO_MODCACHE_VERSION);
    wb_write_u64(&wb, src_hash);
    wb_write_u64(&wb, src_size);
    wb_write_u64(&wb, bin_fp);
    wb_write_u32(&wb, (uint32_t)closure_count);
    for (int i = 0; i < closure_count; i++) {
        wb_write_string(&wb, closure[i].path, (uint32_t)strlen(closure[i].path));
        wb_write_u64(&wb, closure[i].size);
        wb_write_u64(&wb, closure[i].hash);
    }
    wb_write(&wb, wb_body.data, wb_body.size);

    leno_cache_closure_free(closure, closure_count);
    wb_free(&wb_body);
    cache_dep_paths_clear();
    clear_serialized_modules();

    // 写文件
#ifdef _WIN32
    int wideLen = MultiByteToWideChar(CP_UTF8, 0, cache_path, -1, NULL, 0);
    wchar_t* widePath = (wchar_t*)malloc(wideLen * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, cache_path, -1, widePath, wideLen);
    FILE* file = _wfopen(widePath, L"wb");
    free(widePath);
#else
    FILE* file = fopen(cache_path, "wb");
#endif

    SerializeResult result = SERIALIZE_OK;
    if (!file) {
        result = SERIALIZE_ERR_FILE;
    } else {
        size_t written = fwrite(wb.data, 1, wb.size, file);
        fclose(file);
        if (written != wb.size) result = SERIALIZE_ERR_WRITE;
    }

    wb_free(&wb);
    return result;
}

// 读取整个文件为字符串（用于失效判定的哈希计算）
static char* read_file_for_hash(const char* path) {
#ifdef _WIN32
    int wl = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    if (wl <= 0) return NULL;
    wchar_t* wp = (wchar_t*)malloc(wl * sizeof(wchar_t));
    if (!wp) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, wl);
    FILE* f = _wfopen(wp, L"r");  // 文本模式，与 module_loader.c 的 read_file 一致
    free(wp);
#else
    FILE* f = fopen(path, "r");   // 文本模式，与 module_loader.c 的 read_file 一致
#endif
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return NULL; }
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    buf[rd] = '\0';
    fclose(f);
    return buf;
}

// ============================================================================
// 模块源快照 API —— 唯一实现（LenoDocsSrc/site/单一事实来源与重复实现收敛.html 的 Phase 3 / S8）
//
// 三处缓存产物（.lenomc / .lenosymc / entry_*.lenb.deps）要回答的是同一件事：
// 「这段字节码/符号表当初由哪一版源码编出来，那份源码现在变了没有」。
// 此前三处各写一份（入口那处 2026-09-16 才补上，等于第二份实现），失败方向还一度相反
// （模块缓存 fail-open、符号表 fail-closed）。现在只有下面三个函数，新增缓存产物时只许调它们。
// ============================================================================

int module_source_snapshot_now(const char* src_path, uint64_t* out_size, uint64_t* out_hash) {
    if (!src_path) return -1;
    if (out_size) {
        struct stat st;
        if (leno_stat(src_path, &st) != 0) return -1;
        *out_size = (uint64_t)st.st_size;
    }
    if (!out_hash) return 0;
    char* src = read_file_for_hash(src_path);
    if (!src) return -1;
    *out_hash = serialize_source_hash(src, strlen(src));
    free(src);
    return 0;
}

int module_cache_read_source_snapshot(const char* cache_dir, const char* src_path,
                                      uint64_t* out_size, uint64_t* out_hash) {
    if (!cache_dir || !src_path) return -1;
    char* cache_path = module_cache_path_for(src_path, cache_dir);
    if (!cache_path) return -1;
    FILE* f = leno_fopen(cache_path, "rb");
    free(cache_path);
    if (!f) return -1;
    // header = magic(4) + version(4) + src_hash(8) + src_size(8) + bin_fp(8)，大端序
    // （与 ctx_read_* 一致。§8.112 起末尾多一个 bin_fp ⇒ 少读一个字节即视为格式不符）
    uint8_t h[32];
    int ok = (fread(h, 32, 1, f) == 1);
    fclose(f);
    if (!ok) return -1;
    uint32_t magic = ((uint32_t)h[0] << 24) | ((uint32_t)h[1] << 16) |
                     ((uint32_t)h[2] << 8) | (uint32_t)h[3];
    uint32_t ver = ((uint32_t)h[4] << 24) | ((uint32_t)h[5] << 16) |
                   ((uint32_t)h[6] << 8) | (uint32_t)h[7];
    if (magic != LENO_MODCACHE_MAGIC || ver != LENO_MODCACHE_VERSION) return -1;
    uint64_t hash = 0, size = 0, bin_fp = 0;
    for (int i = 0; i < 8; i++) hash = (hash << 8) | h[8 + i];
    for (int i = 0; i < 8; i++) size = (size << 8) | h[16 + i];
    for (int i = 0; i < 8; i++) bin_fp = (bin_fp << 8) | h[24 + i];
    // §8.112：exe 指纹不符（或当前取不到）一律判失效 —— fail-closed，交调用方重编译
    {
        uint64_t cur_fp = cache_runtime_binary_fingerprint();
        if (cur_fp == 0 || cur_fp != bin_fp) return -1;
    }
    if (out_hash) *out_hash = hash;
    if (out_size) *out_size = size;
    return 0;
}

int module_source_snapshot_matches(const char* src_path, uint64_t size, uint64_t hash,
                                   int check_size) {
    uint64_t cur_size = 0, cur_hash = 0;
    // 读不到源文件（不存在 / 不可访问 / 被独占锁）一律判「不成立」：fail-closed。
    // 方向必须统一 —— 模块缓存那处曾在 stat / 读失败时静默跳过检查（fail-open），
    // 符号表那处判失效，同一件事实两处方向相反（S8-b）。
    if (module_source_snapshot_now(src_path, &cur_size, &cur_hash) != 0) return 0;
    if (check_size && cur_size != size) return 0;
    return cur_hash == hash;
}

// ============================================================================
// 缓存依赖的「源码闭包快照」—— .lenomc / .lenosymc 共用的失效判据（2026-12-05）
//
// 缺陷（实测，LenoIDE）：旧判据是「父缓存校验时，读依赖**当前**的缓存头快照，再拿它
//   和依赖当前源码比」。这中间有个前提 ——「依赖的缓存头还是编译父模块时那份」。
//   前提不成立时整条链失效：
//     · ide.leno 先 import app/app_ctx.leno（IdeApp 中间加了一个 newDialog 字段）
//       ⇒ 本轮先重编译它、缓存头刷成新快照；
//     · 再轮到 ui/*.leno 校验缓存 ⇒ 读到的正是**刚刷新**的 app_ctx 快照 ⇒ 判"成立"
//       ⇒ ui 模块的旧字节码被复用 ⇒ 旧字段索引配新结构体布局 ⇒ 读新字段拿到 console。
//   ⇒ 依赖快照必须是「父模块**编译那一刻**」的事实，不能现场去问依赖（它可能已被刷新）。
//
// 做法：缓存头里直接存编译时看到的**整条源码闭包**（path/size/hash 逐项）。校验时逐项
//   与当前源码比对，任何一项变了就重编 —— 不受 import 顺序影响，也不用递归读别人的头。
//   闭包 = 「直接依赖自身快照」+「直接依赖头里记录的闭包」合并去重（**只展开一层**：
//   每个头里的依赖段本身已经是闭包，不再是直接依赖）。
// 方向仍是 fail-closed：任一依赖的缓存头缺失/版本不符/损坏 ⇒ 父缓存不写、不认。
// ============================================================================

void leno_cache_closure_free(LenoCacheSourceSnap* entries, int count) {
    if (!entries) return;
    for (int i = 0; i < count; i++) free(entries[i].path);
    free(entries);
}

// 追加一项（同名路径只留第一次 = 直接依赖那份，语义相同）
static int closure_append(LenoCacheSourceSnap** list, int* count, int* cap,
                          const char* path, uint64_t size, uint64_t hash) {
    if (!path || !path[0]) return 0;
    for (int i = 0; i < *count; i++) {
        if ((*list)[i].path && strcmp((*list)[i].path, path) == 0) return 0;
    }
    if (*count >= *cap) {
        int ncap = *cap ? *cap * 2 : 16;
        LenoCacheSourceSnap* grown = (LenoCacheSourceSnap*)realloc(
            *list, (size_t)ncap * sizeof(LenoCacheSourceSnap));
        if (!grown) return -1;
        *list = grown;
        *cap = ncap;
    }
    (*list)[*count].path = strdup(path);
    if (!(*list)[*count].path) return -1;
    (*list)[*count].size = size;
    (*list)[*count].hash = hash;
    (*count)++;
    return 0;
}

int leno_cache_closure_collect(const char* const* direct_paths, int direct_count,
                               LenoCacheDepReader reader,
                               LenoCacheSourceSnap** out_entries, int* out_count) {
    *out_entries = NULL;
    *out_count = 0;
    if (!reader) return -1;
    LenoCacheSourceSnap* list = NULL;
    int count = 0, cap = 0;
    for (int i = 0; i < direct_count; i++) {
        const char* p = direct_paths ? direct_paths[i] : NULL;
        if (!p || !p[0]) continue;
        uint64_t self_size = 0, self_hash = 0;
        LenoCacheSourceSnap* deps = NULL;
        int dep_count = 0;
        if (reader(p, &self_size, &self_hash, &deps, &dep_count) != 0) {
            leno_cache_closure_free(list, count);
            return -1;
        }
        int rc = closure_append(&list, &count, &cap, p, self_size, self_hash);
        for (int j = 0; rc == 0 && j < dep_count; j++) {
            rc = closure_append(&list, &count, &cap, deps[j].path, deps[j].size, deps[j].hash);
        }
        leno_cache_closure_free(deps, dep_count);
        if (rc != 0) {
            leno_cache_closure_free(list, count);
            return -1;
        }
    }
    *out_entries = list;
    *out_count = count;
    return 0;
}

int leno_cache_closure_valid(const LenoCacheSourceSnap* entries, int count) {
    for (int i = 0; i < count; i++) {
        const char* p = entries[i].path;
        if (!p || !p[0]) continue;
        // 空文件（size == 0）没法用大小做 O(1) 预检，只比内容哈希
        if (!module_source_snapshot_matches(p, entries[i].size, entries[i].hash,
                                            entries[i].size != 0 ? 1 : 0)) {
            return 0;
        }
    }
    return 1;
}

// 读 .lenomc 的头部：自身源快照 + 编译时闭包快照（LenoCacheDepReader 实现；大端序）
// 返回 0 = 成功；-1 = 文件缺失 / 格式不符 / exe 指纹不符 —— 调用方一律判失效
static int module_cache_read_header(const char* src_path,
                                    uint64_t* out_self_size, uint64_t* out_self_hash,
                                    LenoCacheSourceSnap** out_deps, int* out_dep_count) {
    *out_deps = NULL;
    *out_dep_count = 0;
    const char* cache_dir = module_loader_get_cache_dir();
    if (!cache_dir || !src_path) return -1;
    char* cache_path = module_cache_path_for(src_path, cache_dir);
    if (!cache_path) return -1;
    FILE* f = leno_fopen(cache_path, "rb");
    free(cache_path);
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long file_size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (file_size <= 0) { fclose(f); return -1; }
    uint8_t* data = (uint8_t*)malloc((size_t)file_size);
    if (!data) { fclose(f); return -1; }
    size_t rd = fread(data, 1, (size_t)file_size, f);
    fclose(f);
    if (rd != (size_t)file_size) { free(data); return -1; }

    DeserializeCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.data = data;
    ctx.size = (size_t)file_size;

    uint32_t magic = 0, version = 0, dep_count = 0;
    uint64_t src_hash = 0, src_size = 0, bin_fp = 0;
    int ok = ctx_read_u32(&ctx, &magic) && ctx_read_u32(&ctx, &version) &&
             ctx_read_u64(&ctx, &src_hash) && ctx_read_u64(&ctx, &src_size) &&
             ctx_read_u64(&ctx, &bin_fp);
    if (ok && (magic != LENO_MODCACHE_MAGIC || version != LENO_MODCACHE_VERSION)) ok = 0;
    if (ok) {
        uint64_t cur_fp = cache_runtime_binary_fingerprint();
        if (cur_fp == 0 || cur_fp != bin_fp) ok = 0;
    }
    if (ok) ok = ctx_read_u32(&ctx, &dep_count);
    if (ok && dep_count > 100000u) ok = 0;   // 损坏的计数：别拿它去 calloc

    LenoCacheSourceSnap* deps = NULL;
    if (ok && dep_count > 0) {
        deps = (LenoCacheSourceSnap*)calloc(dep_count, sizeof(LenoCacheSourceSnap));
        if (!deps) ok = 0;
        for (uint32_t i = 0; ok && i < dep_count; i++) {
            uint32_t plen = 0;
            deps[i].path = ctx_read_string(&ctx, &plen);
            if (!deps[i].path) { ok = 0; break; }
            if (!ctx_read_u64(&ctx, &deps[i].size) || !ctx_read_u64(&ctx, &deps[i].hash)) ok = 0;
        }
    }

    ctx_intern_free(&ctx);
    free(data);
    if (!ok) {
        leno_cache_closure_free(deps, (int)dep_count);
        return -1;
    }
    if (out_self_size) *out_self_size = src_size;
    if (out_self_hash) *out_self_hash = src_hash;
    *out_deps = deps;
    *out_dep_count = (int)dep_count;
    return 0;
}

// ④ 运行中可执行文件的指纹（见 leno_serialize.h 的说明 / §8.112）
//    口径：size + mtime + 内容 FNV-1a(64)。返回 0 表示「取不到」——调用方按 fail-closed 处理。
//
// ★ 记忆化（2026-09-25）：结果算一次就够 —— **运行中的 exe 在本进程生命周期内不可能变**
//   （同一个文件、同一份内容；进程不会替换自己脚下的二进制）。而本函数要**读入整个 exe**
//   做逐字节 FNV（leno.exe ≈ 1.4 MB ≈ 1 ms），调用点却远超"一次"：
//   每个模块的 `.lenomc` / `.lenosymc` 缓存的**读与写**各调一次 ⇒ 43~52 个模块就是上百次。
//   实测代价（hello_window，`-c`，5 轮交替取 min）：读模块缓存 763 ms vs 不读 536 ms，
//   那 227 ms 的"负收益"几乎全在这里（同一份指纹被反复重算）。**注意**：本函数原先的注释
//   写"只在入口缓存校验时调用一次"，那早已不成立（模块缓存 / 符号表缓存也要它）。
//   只记忆**成功**结果：0 是"取不到"的哨兵，可能是文件被瞬时占用，下次调用仍应重试。
uint64_t cache_runtime_binary_fingerprint(void) {
    static uint64_t s_cached_fp = 0;
    if (s_cached_fp != 0) return s_cached_fp;

    char path[4096];
    path[0] = '\0';
#ifdef _WIN32
    wchar_t wpath[4096];
    DWORD wn = GetModuleFileNameW(NULL, wpath, 4096);
    if (wn == 0 || wn >= 4096) return 0;
    if (WideCharToMultiByte(CP_UTF8, 0, wpath, -1, path, 4096, NULL, NULL) <= 0) return 0;
#else
    // Linux/macOS 自身路径统一走 platform_self_exe_path（实现见 src/platform/platform_path.c）。
    // 取不到 ⇒ 返回 0 ⇒ 调用方判缓存失效
    // （fail-closed：宁可重编译，也不要拿"不知道是不是自己"的 exe 去认旧字节码）。
    if (!platform_self_exe_path(path, sizeof(path))) return 0;
#endif
    struct stat st;
    if (leno_stat(path, &st) != 0) return 0;

    FILE* f = leno_fopen(path, "rb");
    if (!f) return 0;
    uint64_t h = 1469598103934665603ULL;       // FNV-1a 64 offset basis
    unsigned char buf[65536];
    size_t rd;
    while ((rd = fread(buf, 1, sizeof(buf), f)) > 0) {
        for (size_t i = 0; i < rd; i++) {
            h ^= (uint64_t)buf[i];
            h *= 1099511628211ULL;             // FNV-1a 64 prime
        }
    }
    int read_err = ferror(f);
    fclose(f);
    if (read_err) return 0;                    // 读一半失败：不敢给指纹

    // 混入 size 与 mtime：内容相同但"重新构建/被替换"的二进制也应当让缓存失效 ——
    // 这一步只会**多失效**，不会漏失效（方向安全）。
    uint64_t fp = h;
    fp ^= (uint64_t)st.st_size * 1099511628211ULL;
    fp ^= (uint64_t)st.st_mtime * 0x9E3779B97F4A7C15ULL;
    if (fp == 0) fp = 1;                       // 0 是"取不到"的哨兵，不能与真指纹撞
    s_cached_fp = fp;                          // 记忆化：见函数头的说明（成功结果只算一次）
    return fp;
}

// 从缓存文件反序列化单个模块
ObjModule* module_cache_deserialize(const char* cache_path, const char* full_path) {
    if (!cache_path || !full_path) return NULL;

    // 读缓存文件到内存
#ifdef _WIN32
    int wideLen = MultiByteToWideChar(CP_UTF8, 0, cache_path, -1, NULL, 0);
    if (wideLen <= 0) return NULL;
    wchar_t* widePath = (wchar_t*)malloc(wideLen * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, cache_path, -1, widePath, wideLen);
    FILE* file = _wfopen(widePath, L"rb");
    free(widePath);
#else
    FILE* file = fopen(cache_path, "rb");
#endif
    if (!file) return NULL;
    fseek(file, 0, SEEK_END);
    long file_size = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (file_size <= 0) { fclose(file); return NULL; }
    uint8_t* data = (uint8_t*)malloc((size_t)file_size);
    if (!data) { fclose(file); return NULL; }
    size_t rd = fread(data, 1, (size_t)file_size, file);
    fclose(file);
    if (rd != (size_t)file_size) { free(data); return NULL; }

    DeserializeCtx ctx;
    ctx.data = data;
    ctx.size = (size_t)file_size;
    ctx.pos = 0;
    // 字符串去重表（T17 ①）：栈上结构体必须显式清零（同上面两处 ✓）
    ctx.in_refs = NULL;
    ctx.in_ref_count = 0;
    ctx.in_ref_cap = 0;
    ctx.bundle_local = 0;   // 非 bundle 路径：模块解析走全局 loaded_modules（老行为）

    // 读 header（§8.112 起末尾多一个 bin_fp = 运行中 exe 的指纹）
    uint32_t magic, version;
    uint64_t src_hash, src_size, bin_fp;
    if (!ctx_read_u32(&ctx, &magic) || !ctx_read_u32(&ctx, &version) ||
        !ctx_read_u64(&ctx, &src_hash) || !ctx_read_u64(&ctx, &src_size) ||
        !ctx_read_u64(&ctx, &bin_fp)) {
        free(data);
        return NULL;
    }
    if (magic != LENO_MODCACHE_MAGIC || version != LENO_MODCACHE_VERSION) {
        free(data);
        return NULL;
    }
    // exe 指纹不符（或当前取不到）一律判失效：fail-closed（宁可重编译，不要跑旧码）
    {
        uint64_t cur_fp = cache_runtime_binary_fingerprint();
        if (cur_fp == 0 || cur_fp != bin_fp) {
            free(data);
            return NULL;
        }
    }

    // 失效判定：先比对文件大小（O(1) stat），再比对内容哈希
    struct stat st;
    if (leno_stat(full_path, &st) != 0) {
        free(data); return NULL;
    }
    if ((uint64_t)st.st_size != src_size) {
        free(data); return NULL;
    }
    char* src = read_file_for_hash(full_path);
    if (!src) {
        free(data); return NULL;
    }
    uint64_t cur_hash = serialize_source_hash(src, strlen(src));
    free(src);
    if (cur_hash != src_hash) {
        free(data); return NULL;
    }

    // 读「编译时源码闭包」快照（v61：逐项 = 路径 + 源大小 + 源哈希）
    uint32_t snap_count;
    if (!ctx_read_u32(&ctx, &snap_count)) { free(data); return NULL; }
    LenoCacheSourceSnap* snaps = NULL;
    if (snap_count > 0) {
        snaps = (LenoCacheSourceSnap*)calloc(snap_count, sizeof(LenoCacheSourceSnap));
        if (!snaps) { free(data); return NULL; }
        for (uint32_t i = 0; i < snap_count; i++) {
            uint32_t plen = 0;
            snaps[i].path = ctx_read_string(&ctx, &plen);
            if (!snaps[i].path || !ctx_read_u64(&ctx, &snaps[i].size) ||
                !ctx_read_u64(&ctx, &snaps[i].hash)) {
                leno_cache_closure_free(snaps, (int)snap_count);
                free(data);
                return NULL;
            }
        }
    }

    // 闭包快照逐项与**当前源码**比对（2026-12-05）。快照是「父模块编译那一刻」的事实，
    // 不再现场去读依赖的缓存头 —— 否则依赖本轮先被重编译、头已刷新 ⇒ 旧字节码被判有效
    // （实测：IdeApp 中间加一个字段后，先 import app_ctx 的入口让它的缓存头变新，
    //   ui 模块的旧字节码就被复用，读新字段拿到的却是 console 的 Edit）。
    if (snap_count > 0 && !leno_cache_closure_valid(snaps, (int)snap_count)) {
        leno_cache_closure_free(snaps, (int)snap_count);
        free(data);
        return NULL;
    }

    // 创建占位模块并加入 loaded_modules（防循环依赖）
    // 模块名从 full_path 提取文件名（去扩展名）
    char mod_name[256];
    {
        const char* base = strrchr(full_path, '/');
        if (!base) base = strrchr(full_path, '\\');
        base = base ? base + 1 : full_path;
        const char* dot = strrchr(base, '.');
        int len = dot ? (int)(dot - base) : (int)strlen(base);
        if (len >= (int)sizeof(mod_name)) len = (int)sizeof(mod_name) - 1;
        memcpy(mod_name, base, len);
        mod_name[len] = '\0';
    }

    // load_module_file 在调用本函数前已查 find_loaded_module，理论上不会重复
    // 但防御性检查：若已存在则放弃反序列化（由调用方走编译）
    if (find_loaded_module(full_path)) {
        leno_cache_closure_free(snaps, (int)snap_count);
        free(data);
        return NULL;
    }

    ObjModule* placeholder = module_new(mod_name);
    if (!placeholder) {
        leno_cache_closure_free(snaps, (int)snap_count);
        free(data);
        return NULL;
    }
    placeholder->source_path = strdup(full_path);
    add_loaded_module_public(full_path, placeholder);

    // pre-load 闭包里的模块（load_module_file 会再次走缓存/编译逻辑；已加载的跳过）
    for (uint32_t i = 0; i < snap_count; i++) {
        if (snaps[i].path && !find_loaded_module(snaps[i].path)) {
            load_module_file(snaps[i].path, NULL, NULL);
        }
    }
    leno_cache_closure_free(snaps, (int)snap_count);

    // ★ T17 ①（字符串去重）—— **这里必须把读侧去重表归零** ✓：
    //   写侧 body 是先在**自己的临时 WriteBuffer** 里序列化的（`serialize_constant(&wb_body, …)`
    //   ⇒ id 从 0 开始编号 ✓），随后才被**原样字节拷进**外层 `wb`（`wb_write(&wb, wb_body.data, …)`）。
    //   而读侧只有**一个 ctx** ⇒ 若不清零，前面依赖路径的 `ctx_read_string` 已经占掉了
    //   0..snap_count-1 这些 id ⇒ body 里的"引用 id 0"会被解析成**第一条依赖路径** ✗（错值）。
    //   去重表按"**调用顺序**"编号（与字节位置无关 ✓）⇒ 归零后两侧顺序就一致了 ✓
    ctx_intern_reset(&ctx);

    // 反序列化 body
    // CONST_TAG_MODULE 分支会 find_loaded_module(full_path) 复用占位 placeholder 并填充
    Value val;
    if (!deserialize_constant(&ctx, &val)) {
        free(data);
        return NULL;
    }
    free(data);

    ObjModule* result_mod = NULL;
    if (val_is_obj(val) && val_as_obj(val)->type == OBJ_MODULE) {
        result_mod = (ObjModule*)val_as_obj(val);
    }
    if (!result_mod) return NULL;

    // 反序列化后修复函数 module 指针、注册 struct/face/cstruct/enum 定义
    fix_single_module(result_mod);

    ctx_intern_free(&ctx);   // 字符串去重表（T17 ①）—— 取舍同前（只在成功路径释放 ✓）
    return result_mod;
}

// ============================================================================
// 可加载模块包（.lenm）—— ★ 2026-12-30 动态模块加载
// ----------------------------------------------------------------------------
// 与 .lenb（入口 chunk）的区别：模块包序列化的是一个完整 ObjModule（含 init_chunk /
// exports / export_mappings / native_imports），依赖模块随 CONST_TAG_MODULE 递归内联 ⇒
// 单个文件自包含，运行期由 modules.load_bytes / load_file 反序列化并初始化 ✓
// ============================================================================

// ★ v3（2027-01-01）：header 增加 8 字节 body 校验和（BodyHash @ offset 16）
//   动机（lenm 压测实测）：无校验和时，body 中间某字节翻转（落在字符串常量里）能被
//   静默接受并正常加载——包损坏只能靠运气发现 ✗。FNV-1a64 覆盖 BodyHash 之后全部字节。
#define BUNDLE_HEADER_SIZE 24
#define BUNDLE_HASH_OFFSET 16

static uint32_t bundle_read_be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t bundle_read_be64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v = (v << 8) | (uint64_t)p[i];
    }
    return v;
}

static void bundle_write_be64(uint8_t* p, uint64_t v) {
    for (int i = 7; i >= 0; i--) {
        p[i] = (uint8_t)(v & 0xFF);
        v >>= 8;
    }
}

static uint64_t bundle_fnv1a64(const uint8_t* data, size_t len) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static SerializeResult bundle_check_header(const uint8_t* data, size_t size) {
    if (!data || size < BUNDLE_HEADER_SIZE) return SERIALIZE_ERR_FORMAT;
    if (bundle_read_be32(data) != LENO_BUNDLE_MAGIC) return SERIALIZE_ERR_MAGIC;
    if (bundle_read_be32(data + 4) != LENO_BUNDLE_VERSION) return SERIALIZE_ERR_VERSION;
    if (bundle_read_be32(data + 8) != LENO_BIN_VERSION) return SERIALIZE_ERR_VERSION;
    if (bundle_read_be32(data + 12) != LENO_MODULE_ABI_VERSION) return SERIALIZE_ERR_VERSION;
    // v3：body 校验和（覆盖 BodyHash 之后的版本串 + body）
    uint64_t stored = bundle_read_be64(data + BUNDLE_HASH_OFFSET);
    uint64_t actual = bundle_fnv1a64(data + BUNDLE_HEADER_SIZE, size - BUNDLE_HEADER_SIZE);
    if (stored != actual) return SERIALIZE_ERR_CHECKSUM;
    return SERIALIZE_OK;
}

// 读 header 之后的 version 字符串（[u32 len][bytes]，v2 起）；返回 body 起始偏移（失败 0）。
// out_version 非 NULL 时输出新分配字符串（调用方 free）；长度为 0 时输出空串而非 NULL。
static size_t bundle_read_version(const uint8_t* data, size_t size, char** out_version) {
    if (out_version) *out_version = NULL;
    if (!data || size < BUNDLE_HEADER_SIZE + 4) return 0;
    uint32_t vlen = bundle_read_be32(data + BUNDLE_HEADER_SIZE);
    size_t off = (size_t)BUNDLE_HEADER_SIZE + 4;
    if (off + vlen > size) return 0;
    if (out_version) {
        *out_version = (char*)malloc((size_t)vlen + 1);
        if (!*out_version) return 0;
        if (vlen) memcpy(*out_version, data + off, vlen);
        (*out_version)[vlen] = '\0';
    }
    return off + (size_t)vlen;
}

// 给本包内所有模块的 source_path 加 `bundle://<id>/` 前缀：
//   避免与宿主程序已加载的同名模块（如两处都編了 songrow.leno）在 loaded_modules 相撞 ✗
static void bundle_namespace_module_paths(const char* path) {
    uint64_t h = serialize_source_hash(path ? path : "bundle", path ? strlen(path) : 6);
    char prefix[64];
    snprintf(prefix, sizeof(prefix), "bundle://%08llx/", (unsigned long long)(h & 0xFFFFFFFFu));
    int n = loaded_modules_get_count();
    for (int i = 0; i < n; i++) {
        ObjModule* m = loaded_modules_get(i);
        if (!m || !m->source_path || !m->source_path[0]) continue;
        if (strncmp(m->source_path, "bundle://", 9) == 0) continue;
        size_t plen = strlen(prefix);
        size_t olen = strlen(m->source_path);
        char* np = (char*)malloc(plen + olen + 1);
        if (!np) continue;
        memcpy(np, prefix, plen);
        memcpy(np + plen, m->source_path, olen + 1);
        free(m->source_path);
        m->source_path = np;
    }
}

SerializeResult module_bundle_serialize(const char* path, ObjModule* mod, const char* version) {
    if (!path || !mod) return SERIALIZE_ERR_FILE;
    dce_set_active(0);
    clear_serialized_modules();
    bundle_namespace_module_paths(path);

    WriteBuffer wb_body;
    wb_init(&wb_body);
    if (!serialize_constant(&wb_body, val_obj((Object*)mod))) {
        wb_free(&wb_body);
        return SERIALIZE_ERR_FORMAT;
    }

    WriteBuffer wb;
    wb_init(&wb);
    wb_write_u32(&wb, LENO_BUNDLE_MAGIC);
    wb_write_u32(&wb, LENO_BUNDLE_VERSION);
    wb_write_u32(&wb, LENO_BIN_VERSION);
    wb_write_u32(&wb, LENO_MODULE_ABI_VERSION);
    // v3：BodyHash 占位 8 字节（body 写完后回填 FNV-1a64）
    uint8_t hash_placeholder[8] = {0};
    wb_write(&wb, hash_placeholder, 8);
    // v2：版本号字符串（[u32 len][bytes]，不用 wb_write_string —— 那会走字符串去重，
    // header 读端是独立的 be32 直读，读不懂引用格式 ✗）
    uint32_t vlen = version ? (uint32_t)strlen(version) : 0;
    wb_write_u32(&wb, vlen);
    if (vlen) wb_write(&wb, version, vlen);
    wb_write(&wb, wb_body.data, wb_body.size);
    wb_free(&wb_body);

    // 回填 BodyHash：覆盖 header（24 字节）之后的全部字节
    bundle_write_be64(wb.data + BUNDLE_HASH_OFFSET,
                      bundle_fnv1a64(wb.data + BUNDLE_HEADER_SIZE, wb.size - BUNDLE_HEADER_SIZE));

    FILE* file = leno_fopen(path, "wb");
    if (!file) {
        wb_free(&wb);
        return SERIALIZE_ERR_FILE;
    }
    size_t total = wb.size;
    size_t written = fwrite(wb.data, 1, total, file);
    fclose(file);
    wb_free(&wb);
    if (written != total) return SERIALIZE_ERR_WRITE;
    return SERIALIZE_OK;
}

SerializeResult module_bundle_verify_from_memory(const uint8_t* data, size_t size) {
    SerializeResult hr = bundle_check_header(data, size);
    if (hr != SERIALIZE_OK) return hr;
    size_t body_pos = bundle_read_version(data, size, NULL);
    if (!body_pos) return SERIALIZE_ERR_FORMAT;
    DeserializeCtx ctx;
    ctx.data = (uint8_t*)data;
    ctx.size = size;
    ctx.pos = body_pos;
    ctx.in_refs = NULL;
    ctx.in_ref_count = 0;
    ctx.in_ref_cap = 0;
    ctx.bundle_local = 1;
    ctx.local_mods.paths = NULL;
    ctx.local_mods.mods = NULL;
    ctx.local_mods.count = 0;
    ctx.local_mods.cap = 0;
    ctx_intern_reset(&ctx);
    Value val;
    g_bundle_verify_only = 1;
    int ok = deserialize_constant(&ctx, &val);
    g_bundle_verify_only = 0;
    ctx_intern_free(&ctx);
    bundle_local_free(&ctx);
    if (!ok) return SERIALIZE_ERR_FORMAT;
    if (!val_is_obj(val) || val_as_obj(val)->type != OBJ_MODULE) return SERIALIZE_ERR_FORMAT;
    return SERIALIZE_OK;
}

SerializeResult module_bundle_deserialize_from_memory(const uint8_t* data, size_t size,
                                                      ObjModule** out_mod, char** out_version) {
    if (!out_mod) return SERIALIZE_ERR_FORMAT;
    *out_mod = NULL;
    if (out_version) *out_version = NULL;
    SerializeResult hr = bundle_check_header(data, size);
    if (hr != SERIALIZE_OK) return hr;
    size_t body_pos = bundle_read_version(data, size, out_version);
    if (!body_pos) return SERIALIZE_ERR_FORMAT;
    DeserializeCtx ctx;
    ctx.data = (uint8_t*)data;
    ctx.size = size;
    ctx.pos = body_pos;
    ctx.in_refs = NULL;
    ctx.in_ref_count = 0;
    ctx.in_ref_cap = 0;
    ctx.bundle_local = 1;
    ctx.local_mods.paths = NULL;
    ctx.local_mods.mods = NULL;
    ctx.local_mods.count = 0;
    ctx.local_mods.cap = 0;
    ctx_intern_reset(&ctx);
    Value val;
    if (!deserialize_constant(&ctx, &val)) {
        ctx_intern_free(&ctx);
        bundle_local_free(&ctx);
        return SERIALIZE_ERR_FORMAT;
    }
    ctx_intern_free(&ctx);
    bundle_local_free(&ctx);
    if (!val_is_obj(val) || val_as_obj(val)->type != OBJ_MODULE) return SERIALIZE_ERR_FORMAT;
    ObjModule* mod = (ObjModule*)val_as_obj(val);
    // 修复模块指针 + 注册 struct/face/cstruct/enum 定义 + 初始化 native_imports（同 .lenomc ✓）
    fix_single_module(mod);
    *out_mod = mod;
    return SERIALIZE_OK;
}

SerializeResult module_bundle_deserialize(const char* path, ObjModule** out_mod) {
    if (!path || !out_mod) return SERIALIZE_ERR_FILE;
    *out_mod = NULL;
    FILE* file = leno_fopen(path, "rb");
    if (!file) return SERIALIZE_ERR_FILE;
    fseek(file, 0, SEEK_END);
    long sz = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (sz < BUNDLE_HEADER_SIZE) {
        fclose(file);
        return SERIALIZE_ERR_FORMAT;
    }
    uint8_t* data = (uint8_t*)malloc((size_t)sz);
    if (!data) {
        fclose(file);
        return SERIALIZE_ERR_MEMORY;
    }
    size_t rd = fread(data, 1, (size_t)sz, file);
    fclose(file);
    if (rd != (size_t)sz) {
        free(data);
        return SERIALIZE_ERR_READ;
    }
    SerializeResult r = module_bundle_deserialize_from_memory(data, (size_t)sz, out_mod, NULL);
    free(data);
    return r;
}

char* serialize_get_module_path(const char* source_path) {
    if (!source_path) return NULL;
    size_t len = strlen(source_path);
    const char* ext = strrchr(source_path, '.');
    char* out;
    if (ext && (strcmp(ext, ".leno") == 0 || strcmp(ext, ".lenm") == 0 || strcmp(ext, ".lenb") == 0)) {
        size_t base_len = (size_t)(ext - source_path);
        out = (char*)malloc(base_len + strlen(LENO_BUNDLE_EXT) + 1);
        if (!out) return NULL;
        memcpy(out, source_path, base_len);
        strcpy(out + base_len, LENO_BUNDLE_EXT);
    } else {
        out = (char*)malloc(len + strlen(LENO_BUNDLE_EXT) + 1);
        if (!out) return NULL;
        strcpy(out, source_path);
        strcat(out, LENO_BUNDLE_EXT);
    }
    return out;
}
