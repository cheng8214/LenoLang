#include "include/lenolang.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdio.h>

// 使用 base-2^32 表示，便于位运算
#define BASE 0x100000000ULL  // 2^32
#define BASE_BITS 32
#define BASE_MASK 0xFFFFFFFFULL

// ============================================================================
// BigInt 辅助函数
// ============================================================================

// 去除前导零
static inline void strip_zeros(ObjBigInt* bigint) {
    while (bigint->limb_count > 1 && bigint->limbs[bigint->limb_count - 1] == 0) {
        bigint->limb_count--;
    }
}

// 比较两个 bigint 的绝对值，返回 1(a>b), 0(a==b), -1(a<b)
static inline int compare_abs(const ObjBigInt* a, const ObjBigInt* b) {
    if (a->limb_count != b->limb_count) {
        return a->limb_count > b->limb_count ? 1 : -1;
    }
    for (int i = a->limb_count - 1; i >= 0; i--) {
        if (a->limbs[i] != b->limbs[i]) {
            return a->limbs[i] > b->limbs[i] ? 1 : -1;
        }
    }
    return 0;
}

// ============================================================================
// BigInt 对象操作
// ============================================================================

ObjBigInt* bigint_new(const uint32_t* limbs, int limb_count, int is_negative) {
    ObjBigInt* bigint = (ObjBigInt*)gc_alloc(sizeof(ObjBigInt), OBJ_BIGINT);
    if (!bigint) return NULL;

    size_t limbs_size = limb_count * sizeof(uint32_t);
    // ★ 小 bigint（≤ BIGINT_INLINE_LIMBS 个 limb，覆盖整个 int64 范围）用对象内联缓冲：
    //   省掉每次提升的一次 malloc（以及 GC 时的一次 free）。这是"值刚超 int48"的
    //   中间结果（位运算/移位/加减）的绝对多数形态 —— 实测 SHA-256 每次调用约 420 次提升。
    if (limb_count <= BIGINT_INLINE_LIMBS) {
        bigint->limbs = bigint->inline_limbs;
    } else {
        bigint->limbs = (uint32_t*)malloc(limbs_size);
        if (!bigint->limbs) {
            free(bigint);
            return NULL;
        }
    }

    memcpy(bigint->limbs, limbs, limbs_size);
    bigint->limb_count = limb_count;
    bigint->is_negative = is_negative;

    strip_zeros(bigint);

    return bigint;
}

ObjBigInt* bigint_from_int64(int64_t value) {
    int is_negative = value < 0;
    uint64_t abs_value = is_negative ? (uint64_t)(-(value + 1)) + 1 : (uint64_t)value;

    uint32_t limbs[2];
    int count = 0;

    if (abs_value > 0) {
        limbs[count++] = (uint32_t)(abs_value & BASE_MASK);
        if (abs_value >> BASE_BITS) {
            limbs[count++] = (uint32_t)(abs_value >> BASE_BITS);
        }
    }

    if (count == 0) {
        limbs[0] = 0;
        count = 1;
    }

    return bigint_new(limbs, count, is_negative);
}

ObjBigInt* bigint_from_uint64(uint64_t value) {
    uint32_t limbs[2];
    int count = 0;

    if (value > 0) {
        limbs[count++] = (uint32_t)(value & BASE_MASK);
        if (value >> BASE_BITS) {
            limbs[count++] = (uint32_t)(value >> BASE_BITS);
        }
    }

    if (count == 0) {
        limbs[0] = 0;
        count = 1;
    }

    return bigint_new(limbs, count, 0);
}

Value val_bigint_from_uint64(uint64_t value) {
    ObjBigInt* bigint = bigint_from_uint64(value);
    if (!bigint) return val_null();
    return val_obj((Object*)bigint);
}

// 十进制解析的**快速路径**（定义在文件后面的幂表处：要用 g_dec_pow / limbs_mul）
static ObjBigInt* bigint_from_dec_fast(const char* digits, int len, int is_negative);

ObjBigInt* bigint_from_string(const char* str) {
    int is_negative = 0;
    if (*str == '-') {
        is_negative = 1;
        str++;
    }

    // 跳过前导零
    while (*str == '0') str++;
    if (*str == '\0') {
        uint32_t limb = 0;
        return bigint_new(&limb, 1, 0);
    }

    // 检查十六进制前缀 (0x 或 0X)
    int is_hex = 0;
    if ((str[0] == 'x' || str[0] == 'X') && str[1] != '\0') {
        is_hex = 1;
        str++;
    }

    // 估算需要的 limb 数量
    int len = strlen(str);
    // ★ 2026-11-22：十进制大数走**分治解析**（逐位 `x*10+d` 是平方级）——
    //   阈值 400 位：小串切组 + 建幂表的固定开销比逐位还大，实测交叉点在这附近
    if (!is_hex && len >= 400) {
        ObjBigInt* fast = bigint_from_dec_fast(str, len, is_negative);
        if (fast) return fast;
        // 失败（OOM 等）⇒ 落到下面的逐位循环，行为不变
    }
    int max_limbs;
    if (is_hex) {
        max_limbs = (len + 7) / 8 + 2;
    } else {
        max_limbs = (len * 4) / 9 + 2;
    }

    uint32_t* limbs = (uint32_t*)calloc(max_limbs, sizeof(uint32_t));
    if (!limbs) return NULL;

    int limb_count = 1;
    limbs[0] = 0;

    if (is_hex) {
        for (int i = 0; i < len; i++) {
            char c = str[i];
            int digit;
            if (c >= '0' && c <= '9') digit = c - '0';
            else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
            else continue;

            uint64_t carry = digit;
            for (int j = 0; j < limb_count; j++) {
                uint64_t val = ((uint64_t)limbs[j] << 4) + carry;
                limbs[j] = (uint32_t)(val & BASE_MASK);
                carry = val >> BASE_BITS;
            }
            if (carry > 0) {
                limbs[limb_count++] = (uint32_t)carry;
            }
        }
    } else {
        for (int i = 0; i < len; i++) {
            char c = str[i];
            if (c < '0' || c > '9') continue;

            int digit = c - '0';

            uint64_t carry = digit;
            for (int j = 0; j < limb_count; j++) {
                uint64_t val = (uint64_t)limbs[j] * 10 + carry;
                limbs[j] = (uint32_t)(val & BASE_MASK);
                carry = val >> BASE_BITS;
            }
            if (carry > 0) {
                limbs[limb_count++] = (uint32_t)carry;
            }
        }
    }

    ObjBigInt* result = bigint_new(limbs, limb_count, is_negative);
    free(limbs);
    return result;
}

int bigint_is_int(ObjBigInt* bigint) {
    if (bigint->limb_count > 1) return 0;

    int64_t val = bigint->limbs[0];
    if (bigint->is_negative) val = -val;

    return val >= INT48_MIN && val <= INT48_MAX;
}

int bigint_to_int(ObjBigInt* bigint) {
    return (int)bigint_to_int64(bigint);
}

int64_t bigint_to_int64(ObjBigInt* bigint) {
    // 检查溢出：如果超过 64 位，返回饱和值
    if (bigint->limb_count > 2) {
        // 超过 64 位，返回最大/最小 int64 值
        return bigint->is_negative ? INT64_MIN : INT64_MAX;
    }

    // 对于 2 个 limb 的情况，检查是否超过 int64 范围
    if (bigint->limb_count == 2) {
        uint64_t abs_val = ((uint64_t)bigint->limbs[1] << BASE_BITS) | bigint->limbs[0];
        // int64 最大值为 2^63-1 = 0x7FFFFFFFFFFFFFFF
        // int64 最小值为 -2^63 = 0x8000000000000000（绝对值）
        if (!bigint->is_negative && abs_val > 0x7FFFFFFFFFFFFFFFULL) {
            return INT64_MAX;
        }
        if (bigint->is_negative && abs_val > 0x8000000000000000ULL) {
            return INT64_MIN;
        }
    }

    uint64_t val = 0;
    for (int i = bigint->limb_count - 1; i >= 0; i--) {
        val = (val << BASE_BITS) | bigint->limbs[i];
    }

    if (bigint->is_negative) {
        // 对于负数，使用特殊处理避免溢出
        if (val == 0x8000000000000000ULL) {
            return INT64_MIN;
        }
        return -(int64_t)val;
    }
    return (int64_t)val;
}

Value val_bigint_from_int64(int64_t value) {
    ObjBigInt* bigint = bigint_from_int64(value);
    if (!bigint) return val_null();
    return val_obj((Object*)bigint);
}

Value val_bigint_from_string(const char* str) {
    ObjBigInt* bigint = bigint_from_string(str);
    if (!bigint) return val_null();
    return val_obj((Object*)bigint);
}

Value val_int_safe(int64_t value) {
    if (value >= INT48_MIN && value <= INT48_MAX) {
        return val_int(value);
    }
    return val_bigint_from_int64(value);
}

// ============================================================================
// BigInt 运算
// ============================================================================

// ★ 2026-11-22（与 Python 对比压测）：**接管**一块 malloc/calloc 出来的 limb 数组
//   —— 不再像 `val_bigint_from_limbs` 那样整块 memcpy 一遍。
//   为什么值得：100 万比特的加减/乘法结果是 125KB，每操作白拷一次；2 万次加法就是
//   2.5GB 的无用拷贝（实测 `add_1m` 比 Python 慢 3.7 倍，大头在这里）。
//   所有权约定：**成功与否都由本函数负责**这块缓冲（落回 int48 时 free 掉；
//   装进对象时要么拷进内联缓冲再 free，要么直接给对象持有 —— 后者在 GC 里就是 `free`，
//   见 gc.c 的 free_object_resources：`limbs != inline_limbs` 才 free ✓）
Value val_bigint_from_owned_limbs(uint32_t* limbs, int limb_count, int is_negative) {
    if (!limbs) return val_null();
    if (limb_count <= 0) { free(limbs); return val_int(0); }
    if (limb_count <= 2) {
        uint64_t abs_val = limbs[0];
        if (limb_count == 2) abs_val |= ((uint64_t)limbs[1] << 32);
        if (!is_negative && abs_val <= (uint64_t)INT48_MAX) {
            free(limbs);
            return val_int((int64_t)abs_val);
        }
        if (is_negative && abs_val <= 0x800000000000ULL) {
            free(limbs);
            return val_int(-(int64_t)abs_val);
        }
    }
    ObjBigInt* bigint = (ObjBigInt*)gc_alloc(sizeof(ObjBigInt), OBJ_BIGINT);
    if (!bigint) { free(limbs); return val_null(); }
    if (limb_count <= BIGINT_INLINE_LIMBS) {
        bigint->limbs = bigint->inline_limbs;
        memcpy(bigint->limbs, limbs, (size_t)limb_count * sizeof(uint32_t));
        free(limbs);
    } else {
        bigint->limbs = limbs;          // 接管，省掉整块拷贝
    }
    bigint->limb_count = limb_count;
    bigint->is_negative = is_negative;
    strip_zeros(bigint);
    return val_obj((Object*)bigint);
}

Value bigint_add(ObjBigInt* a, ObjBigInt* b) {
    if (a->is_negative == b->is_negative) {
        // 同号相加
        int max_limbs = a->limb_count > b->limb_count ? a->limb_count : b->limb_count;
        // 每个 limb 都会被写 ⇒ 用 malloc（省掉 calloc 的整块清零：125KB/次）
        uint32_t* result_limbs = (uint32_t*)malloc((size_t)(max_limbs + 1) * sizeof(uint32_t));
        if (!result_limbs) return val_null();

        // ★ 2026-11-22（与 Python 对比压测）：**热循环里不要有边界判断**。
        //   原来是 `sum += (i < a->count) ? a->limbs[i] : 0` 之类的两连判，
        //   每个 limb 多 2 次比较+选择（实测 100 万比特加 2 万次比 Python 慢 4.1 倍）。
        //   拆成「两操作数都在的公共段（无分支）」+「只剩一方的高位尾巴」两段 ✓
        int common = a->limb_count < b->limb_count ? a->limb_count : b->limb_count;
        const uint32_t* tail = (a->limb_count > common) ? a->limbs : b->limbs;
        // ⚠ 试过加 `restrict`/局部指针：实测**无收益**（1.009s → 1.030s，纯噪声），
        //   因为进位是串行依赖、编译器本来也排不动 ⇒ 已回退，不留无用的修饰。
        uint64_t carry = 0;
        int i = 0;
        for (; i < common; i++) {
            uint64_t sum = carry + a->limbs[i] + b->limbs[i];
            result_limbs[i] = (uint32_t)sum;
            carry = sum >> BASE_BITS;
        }
        for (; i < max_limbs; i++) {
            uint64_t sum = carry + tail[i];
            result_limbs[i] = (uint32_t)sum;
            carry = sum >> BASE_BITS;
        }

        int result_count = max_limbs;
        if (carry > 0) {
            result_limbs[result_count++] = (uint32_t)carry;
        }

        return bigint_compact_to_int(val_bigint_from_owned_limbs(result_limbs, result_count, a->is_negative));
    } else {
        // 异号相加，转为减法
        int cmp = compare_abs(a, b);
        if (cmp == 0) {
            return val_int(0);
        }

        ObjBigInt* larger = cmp > 0 ? a : b;
        ObjBigInt* smaller = cmp > 0 ? b : a;
        int result_negative = larger->is_negative;

        // 同号加法那套优化同样适用：malloc + 拆成「公共段 / 只剩被减数的高位段」
        uint32_t* result_limbs = (uint32_t*)malloc((size_t)larger->limb_count * sizeof(uint32_t));
        if (!result_limbs) return val_null();

        int common = smaller->limb_count;
        int64_t borrow = 0;
        int i = 0;
        for (; i < common; i++) {
            int64_t diff = (int64_t)larger->limbs[i] - smaller->limbs[i] - borrow;
            if (diff < 0) { diff += (int64_t)BASE; borrow = 1; } else { borrow = 0; }
            result_limbs[i] = (uint32_t)diff;
        }
        for (; i < larger->limb_count; i++) {
            int64_t diff = (int64_t)larger->limbs[i] - borrow;
            if (diff < 0) { diff += (int64_t)BASE; borrow = 1; } else { borrow = 0; }
            result_limbs[i] = (uint32_t)diff;
        }

        return bigint_compact_to_int(val_bigint_from_owned_limbs(result_limbs, larger->limb_count, result_negative));
    }
}

Value bigint_sub(ObjBigInt* a, ObjBigInt* b) {
    // a - b = a + (-b)
    ObjBigInt temp_b = *b;
    temp_b.is_negative = !b->is_negative;
    return bigint_add(a, &temp_b);
}

// ============================================================================
// §8.133：**免装箱**的 int64 操作数快路径
// ============================================================================
//
// 问题（实测账本，1M 次操作）：大整数运算每操作 **3 次 GC 分配 / 144 字节垃圾**，
// 而 int48 是 **0 次** ✗；crypto 的 45× 差距就出在这里（不是"任意精度运算贵" ✗）。
//
// 原因：`bigint + int48` 原本先把 int48 装箱成 ObjBigInt（`promote_to_bigint`）
// ⇒ 每操作白付「gc_alloc + malloc」两笔 ✗（结果对象当然还要分配 ✓）。
//
// 做法：把 int64 操作数做成**栈上**的 ObjBigInt **视图**（limbs 指向栈数组 ✓），
// 然后调用**同一个** bigint_add / bigint_and / bigint_xor ⇒ 进位、补码、
// 高位裁剪的规则**一字不改** ✓ —— 语义等价由"同一段代码"保证 ✓，不是另写一遍 ✗。
// 该视图**不进 GC**（没有 header 语义、只按引用传递 ✓），被调方只读 ✓；
// 这与既有 `bigint_sub` 里的 `ObjBigInt temp_b = *b;` 是同一套手法 ✓（有先例 ✓）。
//
// 收益：每操作少 1~2 次 GC 分配 + 1~2 次 malloc ✓；若结果落回 int48，则
// `val_bigint_from_limbs` 直接返回 int ⇒ **零分配** ✓（掩码/异或这类最常见 ✓）。
static inline void bigint_view_from_int64(int64_t v, ObjBigInt* view, uint32_t stash[2]) {
    int is_negative = v < 0;
    uint64_t abs_value = is_negative ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;
    int count = 0;
    if (abs_value > 0) {
        stash[count++] = (uint32_t)(abs_value & BASE_MASK);
        if (abs_value >> BASE_BITS) {
            stash[count++] = (uint32_t)(abs_value >> BASE_BITS);
        }
    }
    if (count == 0) { stash[0] = 0; count = 1; }
    view->limbs = stash;
    view->limb_count = count;
    view->is_negative = is_negative;   // 与 bigint_from_int64 的规范化一致（0 ⇒ 非负 ✓）
}

Value bigint_add_i64(ObjBigInt* a, int64_t v) {
    uint32_t stash[2];
    ObjBigInt bv;
    bigint_view_from_int64(v, &bv, stash);
    return bigint_add(a, &bv);
}

Value bigint_and_i64(ObjBigInt* a, int64_t v) {
    uint32_t stash[2];
    ObjBigInt bv;
    bigint_view_from_int64(v, &bv, stash);
    return bigint_and(a, &bv);
}

Value bigint_xor_i64(ObjBigInt* a, int64_t v) {
    uint32_t stash[2];
    ObjBigInt bv;
    bigint_view_from_int64(v, &bv, stash);
    return bigint_xor(a, &bv);
}

Value bigint_or_i64(ObjBigInt* a, int64_t v) {
    uint32_t stash[2];
    ObjBigInt bv;
    bigint_view_from_int64(v, &bv, stash);
    return bigint_or(a, &bv);
}

// ============================================================================
// 大数乘法：Karatsuba（2026-11-22，压测 2^1e9 时发现乘法是纯教科书式 O(n·m)）
// ----------------------------------------------------------------------------
// 规模感：`2^1000000 × 2^1000000` 各约 3.1 万 limb ⇒ 教科书式要 ~10 亿次 32×32 乘加。
// Karatsuba 把一次 n×n 拆成 **3 次 (n/2)×(n/2)**（少一次），复杂度降到 ~O(n^1.585)。
//
// ⚠ 判据刻意保守：**只对「等长、偶数长度、≥阈值」的操作数**启用，
//   其余（小数字 / 长短不一 / 奇数长度）一律走教科书式。
//   理由：Karatsuba 的收益在大数，而它的边界（奇数拆分、进位、减法借位）最容易出静默错；
//   把触发条件收窄 ⇒ 小数字零风险，大数字（真正的痛点）拿到收益。
// 阈值 40 是实测最优：24 让 mul_1m 从 0.161→0.185s、64 让它 0.173s（都更差）
#define KARATSUBA_THRESHOLD 40

// 教科书式：out[0..na+nb) 必须已清零
static void limbs_mul_school(const uint32_t* a, int na, const uint32_t* b, int nb,
                             uint32_t* out) {
    // ★ 2026-11-22（与 Python 对比压测）：**热循环里不要再判 `j < nb`**。
    //   原来写成 `for (j = 0; j < nb || carry; j++)` 并在体内 `(j < nb ? ai*b[j] : 0)`，
    //   每个 limb 都多一次分支+一次条件选择（实测 100 万比特乘法比 Python 慢 5 倍，
    //   其中相当一部分是这个常数）。拆成「主体循环（无分支）+ 进位尾段」两段 ✓
    for (int i = 0; i < na; i++) {
        uint64_t carry = 0;
        uint64_t ai = a[i];
        int j = 0;
        // ★ 2026-11-22：**4 路展开**（CPython 的 longobject.c 同款思路）。
        //   展开后循环控制与 `carry >> 32` 的依赖链被摊薄，实测是内层吞吐的主要来源。
        for (; j + 4 <= nb; j += 4) {
            uint64_t c0 = (uint64_t)out[i + j]     + ai * b[j]     + carry;
            uint64_t c1 = (uint64_t)out[i + j + 1] + ai * b[j + 1] + (c0 >> BASE_BITS);
            uint64_t c2 = (uint64_t)out[i + j + 2] + ai * b[j + 2] + (c1 >> BASE_BITS);
            uint64_t c3 = (uint64_t)out[i + j + 3] + ai * b[j + 3] + (c2 >> BASE_BITS);
            out[i + j]     = (uint32_t)(c0 & BASE_MASK);
            out[i + j + 1] = (uint32_t)(c1 & BASE_MASK);
            out[i + j + 2] = (uint32_t)(c2 & BASE_MASK);
            out[i + j + 3] = (uint32_t)(c3 & BASE_MASK);
            carry = c3 >> BASE_BITS;
        }
        for (; j < nb; j++) {
            uint64_t cur = (uint64_t)out[i + j] + ai * b[j] + carry;
            out[i + j] = (uint32_t)(cur & BASE_MASK);
            carry = cur >> BASE_BITS;
        }
        for (; carry; j++) {                 // 进位最多再走 1~2 个 limb
            uint64_t cur = (uint64_t)out[i + j] + carry;
            out[i + j] = (uint32_t)(cur & BASE_MASK);
            carry = cur >> BASE_BITS;
        }
    }
}

// r = a + b（长度 n）；**返回最高进位**（0 或 1）
//   ⚠ 这个返回值必须用上：a0+a1 是 n limb + n limb，结果可能需要 n+1 limb。
//     第一版把它丢了（`sa[m] = 0`）⇒ 只要低半段全 1（如 2^3000-1）就必然算错，
//     而 `2^k` 这种"只有一位是 1"的操作数进位恒为 0 ⇒ 恰好测不出来
//     （实测：`(2^3000-1)²` 的展开恒等式挂了，`(2^5000)·(2^4999)` 却过 ✗）
static uint32_t limbs_add_n(uint32_t* r, const uint32_t* a, const uint32_t* b, int n) {
    uint64_t carry = 0;
    for (int i = 0; i < n; i++) {
        uint64_t s = (uint64_t)a[i] + b[i] + carry;
        r[i] = (uint32_t)(s & BASE_MASK);
        carry = s >> BASE_BITS;
    }
    return (uint32_t)carry;
}

// r -= a（长度 n；调用方保证 r >= a）
static void limbs_sub_n(uint32_t* r, const uint32_t* a, int n) {
    int64_t borrow = 0;
    for (int i = 0; i < n; i++) {
        int64_t d = (int64_t)r[i] - a[i] - borrow;
        if (d < 0) { d += (int64_t)BASE; borrow = 1; } else { borrow = 0; }
        r[i] = (uint32_t)d;
    }
}

// out += x << (32*shift)；out 长 outn
static void limbs_add_shifted(uint32_t* out, int outn, const uint32_t* x, int xn, int shift) {
    uint64_t carry = 0;
    for (int i = 0; i < xn || carry; i++) {
        int k = i + shift;
        if (k >= outn) break;
        uint64_t cur = (uint64_t)out[k] + (i < xn ? x[i] : 0) + carry;
        out[k] = (uint32_t)(cur & BASE_MASK);
        carry = cur >> BASE_BITS;
    }
}

// ★ 2026-11-22（与 Python 对比压测）：**scratch arena** ——
//   Karatsuba 的节点数是 3^depth（100 万比特 ≈ 6 万节点），每个节点都要 5 块临时缓冲
//   ⇒ 一次乘法要 calloc/free 约 43MB 的碎片（实测这是与 CPython 差距的主要成分）。
//   改成"整棵递归共用一个 arena、按栈序切片"：**一次 malloc、零次 free**，
//   切片靠 `used` 指针回退（DFS 天然是栈序 ✓）。
//   容量按 20n limb 估：每层占用约 6m 且 m 逐层减半 ⇒ 沿路径总和 ≈ 12n，留一倍余量；
//   不够就退回教科书式（宁可慢，不可错）。
typedef struct {
    uint32_t* base;
    size_t cap;
    size_t used;
} LimbArena;

static uint32_t* arena_take0(LimbArena* ar, size_t n) {   // 取一块并清零
    if (!ar || ar->used + n > ar->cap) return NULL;
    uint32_t* p = ar->base + ar->used;
    ar->used += n;
    memset(p, 0, n * sizeof(uint32_t));
    return p;
}

static void limbs_karatsuba(const uint32_t* a, const uint32_t* b, int n, uint32_t* out, LimbArena* ar);
static void limbs_mul_rec(const uint32_t* a, int na, const uint32_t* b, int nb, uint32_t* out, LimbArena* ar);

// ⚠ 2026-11-22：**试过"平方专用内核"（交叉项只算一半再乘 2），实测反而慢 5.8 倍**
//   （100 万比特平方：0.944s vs 通用乘法 0.163s）—— 原因是我那版要靠"整体左移一位 +
//   逐项补对角平方"三次额外遍历，且每行还要 `while (carry)` 推进，抵消了省下的一半乘法。
//   结论：**平方仍走通用乘法**，不留这个内核（想再试的话，参考 CPython 的 k_sqr：
//   交叉项用 64 位双重累加、只做一遍，不做整体移位）。

// 统一入口：out[0..na+nb) 必须已清零
static void limbs_mul(const uint32_t* a, int na, const uint32_t* b, int nb, uint32_t* out) {
    // ★★ 2026-11-22（与 Python 对比压测发现）：**小操作数必须先走教科书式**。
    //   下面那段"补齐到等长"在 `nb == 1`（乘一个小整数）时会把 1 limb 补成 n limb，
    //   然后拿 Karatsuba 去算一个**O(n) 就能完成**的乘法 ⇒ 阶乘这种"n 次乘小整数"的
    //   负载直接慢 **609 倍**（实测 `fact_20000`：Leno 68.6s vs Python 0.11s，
    //   同机同算式）。判据用 **min(na,nb)**：只有两边都够大，Karatsuba 才有意义 ✓
    int mn = na < nb ? na : nb;
    if (mn < KARATSUBA_THRESHOLD) {
        limbs_mul_school(a, na, b, nb, out);
        return;
    }
    int n = na > nb ? na : nb;
    LimbArena ar;
    ar.cap = (size_t)n * 20 + 64;
    ar.used = 0;
    ar.base = (uint32_t*)malloc(ar.cap * sizeof(uint32_t));
    if (!ar.base) {
        limbs_mul_school(a, na, b, nb, out);
        return;
    }
    limbs_mul_rec(a, na, b, nb, out, &ar);
    free(ar.base);
}

// 递归实现：长度不等时**先从 arena 补齐到等长偶数**再二分
//   （实测 `(2^2000000-1)*(2^2000000+1)` 的 limb 数是 62500 vs 62501（+1 多一位）
//    ⇒ 若要求"本来等长"，最常用的形态反而拿不到加速 ✗）
static void limbs_mul_rec(const uint32_t* a, int na, const uint32_t* b, int nb, uint32_t* out, LimbArena* ar) {
    int mn = na < nb ? na : nb;
    if (mn < KARATSUBA_THRESHOLD) {
        limbs_mul_school(a, na, b, nb, out);
        return;
    }
    int n = na > nb ? na : nb;
    if (na == nb && (n % 2) == 0) {
        // 本来就等长且偶数 ⇒ 直接算，省掉两次整块拷贝
        limbs_karatsuba(a, b, n, out, ar);
        return;
    }
    int nn = (n % 2) ? n + 1 : n;
    size_t save = ar->used;
    uint32_t* abuf = arena_take0(ar, (size_t)nn);
    uint32_t* bbuf = arena_take0(ar, (size_t)nn);
    uint32_t* rbuf = arena_take0(ar, (size_t)2 * nn);
    if (abuf && bbuf && rbuf) {
        memcpy(abuf, a, (size_t)na * sizeof(uint32_t));
        memcpy(bbuf, b, (size_t)nb * sizeof(uint32_t));
        limbs_karatsuba(abuf, bbuf, nn, rbuf, ar);
        memcpy(out, rbuf, (size_t)(na + nb) * sizeof(uint32_t));
        ar->used = save;
        return;
    }
    ar->used = save;
    limbs_mul_school(a, na, b, nb, out);   // arena 不够 ⇒ 兜底
}

// a、b 都是 n limb（n 为偶数、≥阈值），out 长 2n
static void limbs_karatsuba(const uint32_t* a, const uint32_t* b, int n, uint32_t* out, LimbArena* ar) {
    int m = n / 2;
    size_t n_z0 = (size_t)(2 * m + 2);
    size_t n_sa = (size_t)(m + 1);
    size_t n_z1 = (size_t)(2 * (m + 1) + 2);
    size_t save = ar->used;
    uint32_t* z0 = arena_take0(ar, n_z0);
    uint32_t* z2 = arena_take0(ar, n_z0);
    uint32_t* sa = arena_take0(ar, n_sa);
    uint32_t* sb = arena_take0(ar, n_sa);
    uint32_t* z1 = arena_take0(ar, n_z1);
    if (!z0 || !z2 || !sa || !sb || !z1) {
        ar->used = save;
        limbs_mul_school(a, n, b, n, out);   // 兜底：宁可慢，不可错（out 有 2n ✓）
        return;
    }
    // z0 = a0*b0, z2 = a1*b1
    limbs_mul_rec(a, m, b, m, z0, ar);
    limbs_mul_rec(a + m, m, b + m, m, z2, ar);
    // sa = a0+a1, sb = b0+b1（都补齐到 m+1，保证等长 ⇒ 递归还能走 Karatsuba）
    //   ⚠ 最高进位**必须写进 sa[m]/sb[m]**（见 limbs_add_n 的注释：丢掉它是个静默 bug）
    sa[m] = limbs_add_n(sa, a, a + m, m);
    sb[m] = limbs_add_n(sb, b, b + m, m);
    // z1 = sa*sb - z0 - z2
    limbs_mul_rec(sa, m + 1, sb, m + 1, z1, ar);
    // ⚠ 减法要按 **z1 的完整长度（2m+2）** 传播借位 —— 只在低 2m limb 里减，
    //   借位一出 2m 就被吞掉 ⇒ 低半段全 1 的操作数（如 2^k-1）必然算错 ✗
    //   （z0/z2 的缓冲是 calloc 且多留了 2 limb ⇒ 高位是 0，多减无副作用 ✓）
    limbs_sub_n(z1, z0, 2 * m + 2);
    limbs_sub_n(z1, z2, 2 * m + 2);
    // out = z0 + (z1 << m) + (z2 << 2m)
    limbs_add_shifted(out, 2 * n, z0, 2 * m, 0);
    limbs_add_shifted(out, 2 * n, z1, 2 * m + 2, m);
    limbs_add_shifted(out, 2 * n, z2, 2 * m, 2 * m);
    ar->used = save;                       // 五块一并还回 arena（栈序回退）
}

Value bigint_mul(ObjBigInt* a, ObjBigInt* b) {
    int result_is_negative = a->is_negative != b->is_negative;
    int result_count = a->limb_count + b->limb_count;

    uint32_t* temp = (uint32_t*)calloc(result_count, sizeof(uint32_t));
    if (!temp) return val_null();

    limbs_mul(a->limbs, a->limb_count, b->limbs, b->limb_count, temp);

    // 去除前导零
    while (result_count > 1 && temp[result_count - 1] == 0) {
        result_count--;
    }

    // ★ 2026-11-22（与 Python 对比压测）：**去掉一次整块拷贝** ——
    //   原来 `temp → result_limbs（malloc+memcpy）→ bigint_new（再 memcpy 进对象）`，
    //   100 万比特的乘法白拷了 125KB。`bigint_new` 本来就会拷贝，直接把 temp 交给它 ✓
    // temp 是 calloc 出来的完整结果 ⇒ 直接交给对象持有（GC 释放时走 free ✓），不再拷贝
    return bigint_compact_to_int(val_bigint_from_owned_limbs(temp, result_count, result_is_negative));
}

Value bigint_neg(ObjBigInt* a) {
    if (a->limb_count == 1 && a->limbs[0] == 0) {
        return val_int(0);
    }
    return bigint_compact_to_int(val_bigint_from_limbs(a->limbs, a->limb_count, !a->is_negative));
}

// 辅助函数：复制 ObjBigInt（浅拷贝 limbs 引用）
static inline void bigint_copy_shallow(ObjBigInt* dst, const ObjBigInt* src) {
    dst->header.type = src->header.type;
    dst->limbs = src->limbs;
    dst->limb_count = src->limb_count;
    dst->is_negative = src->is_negative;
}


// 辅助函数：limb 数组除以 uint32_t，返回商，余数保存在 remainder
static uint32_t limbs_div_uint32(const uint32_t* a, int a_count, uint32_t divisor, uint32_t* quotient, uint32_t* remainder) {
    uint64_t rem = 0;
    for (int i = a_count - 1; i >= 0; i--) {
        rem = (rem << BASE_BITS) | a[i];
        if (quotient) {
            quotient[i] = (uint32_t)(rem / divisor);
        }
        rem = rem % divisor;
    }
    if (remainder) {
        *remainder = (uint32_t)rem;
    }
    return (uint32_t)rem;
}

// 辅助函数：复制 ObjBigInt
static ObjBigInt* bigint_copy(const ObjBigInt* src) {
    return bigint_new(src->limbs, src->limb_count, src->is_negative);
}

// 把"可能是 int、也可能是 BigInt"的 Value 取成 `ObjBigInt*`（长除法内部专用）。
// ⚠ 为什么必须有它（2026-09-27 修 bug 时补）：`bigint_shl` / `bigint_sub` / `bigint_add`
//   的结果都会被 `bigint_compact_to_int()` **压缩** —— 一旦数值落进 int48 就返回**普通 int**。
//   原来的长除法拿 `val_is_bigint()` 当"成功"判据 ⇒ 只要移位/相减的结果小到 int48 内就
//   `return val_null()` ✗ —— **静默算错**（最小复现：`(9223372036854775807 * 2) % 10000000000`
//   返回 null 而不是 3709551614）；上层再 `val_as_bigint(null)` 解引用 ⇒ **0xC0000005**
//   （实测：`rands.ints(1, 10000000000)` 必崩，根因就在这里）。
// int 分支现造一个 BigInt（**会 gc_alloc** ⇒ 调用方要保证它在 root 表里，或马上用掉）。
static ObjBigInt* bigint_value_as_bigint(Value v) {
    if (val_is_bigint(v)) return val_as_bigint(v);
    if (val_is_int(v)) return bigint_from_int64(val_as_int(v));
    return NULL;   // null / float / 其它 ⇒ 由调用方按失败处理（不猜）
}

// 长除法实现：计算 a % b，返回余数
// 使用可靠的二进制长除法算法
static Value bigint_mod_internal(ObjBigInt* a, ObjBigInt* b) {
    // 如果 |a| < |b|，余数就是 a
    if (compare_abs(a, b) < 0) {
        return val_obj((Object*)bigint_new(a->limbs, a->limb_count, a->is_negative));
    }

    // 如果 b 是 1 或 -1，余数为 0
    if (b->limb_count == 1 && b->limbs[0] == 1) {
        return val_int(0);
    }

    // 对于小除数（单个 limb），使用快速路径
    if (b->limb_count == 1) {
        uint32_t divisor = b->limbs[0];
        uint32_t remainder;
        limbs_div_uint32(a->limbs, a->limb_count, divisor, NULL, &remainder);
        
        int is_zero = (remainder == 0);
        int result_negative = a->is_negative && !is_zero;
        
        uint32_t rem_arr[1] = {remainder};
        return val_bigint_from_limbs(rem_arr, 1, result_negative);
    }

    // 多位数除法：使用移位减法
    // 计算需要多少位来左移 b
    int shift_bits = (a->limb_count - b->limb_count) * BASE_BITS;
    
    // 计算 b 最高位的有效位数
    uint32_t b_high = b->limbs[b->limb_count - 1];
    int b_high_bits = BASE_BITS;
    while (b_high_bits > 0 && ((b_high >> (b_high_bits - 1)) & 1) == 0) {
        b_high_bits--;
    }
    
    // 计算 a 最高位的有效位数
    uint32_t a_high = a->limbs[a->limb_count - 1];
    int a_high_bits = BASE_BITS;
    while (a_high_bits > 0 && ((a_high >> (a_high_bits - 1)) & 1) == 0) {
        a_high_bits--;
    }
    
    shift_bits += (a_high_bits - b_high_bits);
    if (shift_bits < 0) shift_bits = 0;

    // 复制余数：**放进 root 表**（循环里每次 `bigint_shl` / `bigint_sub` 都会 gc_alloc ⇒
    //   不 root 就可能被回收。`gc_push_root` 存的是**槽位指针** ⇒ 之后只更新 `rem_val`
    //   这一个槽位即可，root 自动跟随，不必反复 push/pop）
    Value rem_val = val_obj((Object*)bigint_copy(a));
    if (!val_is_bigint(rem_val)) return val_null();
    gc_push_root(&rem_val);

    // 从高位到低位逐步减
    for (int s = shift_bits; s >= 0; s--) {
        // 将 b 左移 s 位（结果可能是 int ⇒ 用助手统一取用，不能拿 val_is_bigint 当成功判据）
        Value shifted = bigint_shl(b, s);
        ObjBigInt* shifted_b = bigint_value_as_bigint(shifted);
        if (!shifted_b) {
            gc_pop_root();
            return val_null();
        }
        Value shifted_val = val_obj((Object*)shifted_b);
        gc_push_root(&shifted_val);   // shifted 是 int 时这里是**新造**的 BigInt ⇒ 必须 root

        // 当余数 >= shifted_b 时，减去 shifted_b
        while (compare_abs(val_as_bigint(rem_val), shifted_b) >= 0) {
            Value new_rem = bigint_sub(val_as_bigint(rem_val), shifted_b);
            ObjBigInt* nr = bigint_value_as_bigint(new_rem);
            if (!nr) {
                gc_pop_root();
                gc_pop_root();
                return val_null();
            }
            rem_val = val_obj((Object*)nr);   // 更新同一槽位 ⇒ root 自动跟随
        }
        gc_pop_root();   // shifted_val
    }

    // 余数的符号与被除数相同（如果余数不为 0）
    ObjBigInt* rem = val_as_bigint(rem_val);
    int is_zero = (rem->limb_count == 0) || (rem->limb_count == 1 && rem->limbs[0] == 0);
    rem->is_negative = a->is_negative && !is_zero;

    gc_pop_root();       // rem_val
    return rem_val;
}

Value bigint_mod(ObjBigInt* a, ObjBigInt* b) {
    if (bigint_is_zero(b)) {
        return val_null();
    }

    // 如果 |a| < |b|，余数就是 a
    if (compare_abs(a, b) < 0) {
        return val_obj((Object*)bigint_new(a->limbs, a->limb_count, a->is_negative));
    }

    // 检查是否可以用 int64 计算（数值必须在 int64 范围内）
    int can_use_int64 = 1;
    if (a->limb_count > 2 || b->limb_count > 2) {
        can_use_int64 = 0;
    } else if (a->limb_count == 2) {
        uint64_t abs_a = ((uint64_t)a->limbs[1] << BASE_BITS) | a->limbs[0];
        if (!a->is_negative && abs_a > 0x7FFFFFFFFFFFFFFFULL) can_use_int64 = 0;
        if (a->is_negative && abs_a > 0x8000000000000000ULL) can_use_int64 = 0;
    }
    
    if (can_use_int64) {
        int64_t a_val = bigint_to_int64(a);
        int64_t b_val = bigint_to_int64(b);

        // ★ INT64_MIN % -1：C 里是 UB（x86 上 % 直接触发 SIGFPE，不受 try/catch 约束）。
        //   数学余数为 0，提前返回，避免把进程打崩。
        if (a_val == INT64_MIN && b_val == -1) {
            return val_int(0);
        }

        int64_t result = a_val % b_val;

        // 调整余数符号（Python/JavaScript 风格：结果与除数同号）
        if (result != 0 && (result < 0) != (b_val < 0)) {
            result += b_val;
        }

        return val_int_safe(result);
    }

    // 对于超大数，使用长除法
    return bigint_mod_internal(a, b);
}

// 长除法实现：计算 a / b，返回商
static Value bigint_div_internal(ObjBigInt* a, ObjBigInt* b) {
    // 处理除零
    if (bigint_is_zero(b)) {
        return val_null();
    }
    
    // 如果 |a| < |b|，商为 0
    if (compare_abs(a, b) < 0) {
        return val_int(0);
    }
    
    // 如果 b 是 1 或 -1，商就是 a（符号可能不同）
    if (b->limb_count == 1 && b->limbs[0] == 1) {
        int result_negative = a->is_negative != b->is_negative;
        return val_obj((Object*)bigint_new(a->limbs, a->limb_count, result_negative));
    }
    
    // 对于小除数（单个 limb），使用快速路径
    if (b->limb_count == 1) {
        uint32_t divisor = b->limbs[0];
        uint32_t* quotient_limbs = (uint32_t*)malloc(a->limb_count * sizeof(uint32_t));
        if (!quotient_limbs) return val_null();
        
        uint32_t remainder;
        limbs_div_uint32(a->limbs, a->limb_count, divisor, quotient_limbs, &remainder);
        
        // 计算商的有效位数
        int quotient_count = a->limb_count;
        while (quotient_count > 1 && quotient_limbs[quotient_count - 1] == 0) {
            quotient_count--;
        }
        
        int result_negative = a->is_negative != b->is_negative;
        
        // 如果商可以用 int 表示，返回 int
        if (quotient_count == 1) {
            int64_t result_val = quotient_limbs[0];
            if (result_negative) result_val = -result_val;
            free(quotient_limbs);
            return val_int_safe(result_val);
        }
        
        Value result = val_bigint_from_limbs(quotient_limbs, quotient_count, result_negative);
        free(quotient_limbs);
        return result;
    }
    
    // 多位数除法：使用移位减法（长除法）
    int shift_bits = (a->limb_count - b->limb_count) * BASE_BITS;
    
    uint32_t b_high = b->limbs[b->limb_count - 1];
    int b_high_bits = BASE_BITS;
    while (b_high_bits > 0 && ((b_high >> (b_high_bits - 1)) & 1) == 0) {
        b_high_bits--;
    }
    
    uint32_t a_high = a->limbs[a->limb_count - 1];
    int a_high_bits = BASE_BITS;
    while (a_high_bits > 0 && ((a_high >> (a_high_bits - 1)) & 1) == 0) {
        a_high_bits--;
    }
    
    shift_bits += (a_high_bits - b_high_bits);
    if (shift_bits < 0) shift_bits = 0;
    
    // 初始化余数为被除数：**放进 root 表**（理由同 bigint_mod_internal —— 循环里每个
    //   `bigint_shl` / `bigint_sub` 都会 gc_alloc，不 root 就可能被回收）
    Value rem_val = val_obj((Object*)bigint_copy(a));
    if (!val_is_bigint(rem_val)) return val_null();
    gc_push_root(&rem_val);

    // 商初始化为 0
    uint32_t* quotient_limbs = (uint32_t*)calloc(a->limb_count + 1, sizeof(uint32_t));
    if (!quotient_limbs) {
        gc_pop_root();   // ⚠ 原来写的是 `free(rem)` —— rem 是 gc_alloc 出来的对象，**不能 free** ✗
        return val_null();
    }
    int quotient_count = 1;

    // 从高位到低位逐步减
    for (int s = shift_bits; s >= 0; s--) {
        Value shifted = bigint_shl(b, s);
        ObjBigInt* shifted_b = bigint_value_as_bigint(shifted);   // 结果可能是 int（见助手说明）
        if (!shifted_b) {
            free(quotient_limbs);
            gc_pop_root();
            return val_null();
        }
        Value shifted_val = val_obj((Object*)shifted_b);
        gc_push_root(&shifted_val);

        // 当余数 >= shifted_b 时，减去 shifted_b，商的对应位加 1
        while (compare_abs(val_as_bigint(rem_val), shifted_b) >= 0) {
            Value new_rem = bigint_sub(val_as_bigint(rem_val), shifted_b);
            ObjBigInt* nr = bigint_value_as_bigint(new_rem);
            if (!nr) {
                free(quotient_limbs);
                gc_pop_root();
                gc_pop_root();
                return val_null();
            }
            rem_val = val_obj((Object*)nr);   // 更新同一槽位 ⇒ root 自动跟随

            // 商的对应位加 1
            int limb_idx = s / BASE_BITS;
            int bit_idx = s % BASE_BITS;
            quotient_limbs[limb_idx] |= (1u << bit_idx);
            if (limb_idx >= quotient_count) {
                quotient_count = limb_idx + 1;
            }
        }
        gc_pop_root();   // shifted_val
    }
    gc_pop_root();       // rem_val（后面只算商，不再需要余数）
    
    // 计算商的有效位数
    while (quotient_count > 1 && quotient_limbs[quotient_count - 1] == 0) {
        quotient_count--;
    }
    
    int result_negative = a->is_negative != b->is_negative;
    
    // 如果商可以用 int 表示，返回 int
    if (quotient_count == 1 && quotient_limbs[0] <= INT32_MAX) {
        int64_t result_val = quotient_limbs[0];
        if (result_negative) result_val = -result_val;
        free(quotient_limbs);
        return val_int_safe(result_val);
    }
    
    Value result = val_bigint_from_limbs(quotient_limbs, quotient_count, result_negative);
    free(quotient_limbs);
    return result;
}

Value bigint_div(ObjBigInt* a, ObjBigInt* b) {
    if (bigint_is_zero(b)) {
        return val_null();
    }
    
    // 如果 |a| < |b|，商为 0
    if (compare_abs(a, b) < 0) {
        return val_int(0);
    }
    
    // 检查是否可以用 int64 计算（数值必须在 int64 范围内）
    int can_use_int64 = 1;
    if (a->limb_count > 2 || b->limb_count > 2) {
        can_use_int64 = 0;
    } else if (a->limb_count == 2) {
        uint64_t abs_a = ((uint64_t)a->limbs[1] << BASE_BITS) | a->limbs[0];
        if (!a->is_negative && abs_a > 0x7FFFFFFFFFFFFFFFULL) can_use_int64 = 0;
        if (a->is_negative && abs_a > 0x8000000000000000ULL) can_use_int64 = 0;
    }
    
    if (can_use_int64) {
        int64_t a_val = bigint_to_int64(a);
        int64_t b_val = bigint_to_int64(b);
        // ★ INT64_MIN / -1：C 里是 UB（x86 上 / 直接触发 SIGFPE，不受 try/catch 约束）；
        //   数学结果 = 2^63 超出 int64 ⇒ 交给按 limb 计算的长除法，正确产出 bigint。
        if (a_val == INT64_MIN && b_val == -1) {
            return bigint_div_internal(a, b);
        }
        int64_t result = a_val / b_val;
        return val_int_safe(result);
    }
    
    // 对于超大数，使用长除法
    return bigint_div_internal(a, b);
}

int bigint_compare(ObjBigInt* a, ObjBigInt* b) {
    if (a->is_negative != b->is_negative) {
        return a->is_negative ? -1 : 1;
    }

    int cmp = compare_abs(a, b);
    return a->is_negative ? -cmp : cmp;
}

inline int bigint_is_zero(ObjBigInt* bigint) {
    return bigint->limb_count == 1 && bigint->limbs[0] == 0;
}

// ============================================================================
// bigint → 十进制：**分治 + Knuth-D 除法**（2026-11-22，次平方）
// ----------------------------------------------------------------------------
// 原来的做法是"反复除以 1e9"，每轮扫一遍全部 limb ⇒ O(位数 × limb 数) = 平方级。
// 实测 30 万位 1.4s、300 万位 >2 分钟、3 亿位要以"天"计（而 Python 3.11+ 是次平方，
// 30 万位只要 0.05s ⇒ 26 倍差距）。
//
// 分治：`x = q·10^h + r`（h = 一半位数）⇒ 递归 q 与 r，每层把规模减半，
// 总代价由"一次 n 位对 n/2 位的除法"主导 ⇒ ~O(n^1.6)（除法本身是平方级，
// 但被分治摊成 2·T(n/2) + O(n²/2) 的常数更小的形态）。
// 需要两块新东西：① 10^(9·2^k) 的幂表（用已有的 Karatsuba 平方得到）
// ② raw limb 的大除数除法 divmod（Knuth Algorithm D）
// ============================================================================

#define DEC_LEVELS 40      // 9·2^39 位 ≈ 4.9e12 位，远超任何现实规模

static uint32_t* g_dec_pow[40];    // g_dec_pow[k] = 10^(9·2^k) 的 limb 数组
static int g_dec_pow_len[40];
static int g_dec_pow_ready = 0;    // 已算好到第几级

// 最小 level 使 10^(9·2^level) > x（用 limb 长度粗估，再用数值比较校正）
static int dec_level_for(int limb_count) {
    // 每个 32-bit limb ≈ 9.633 位十进制 ⇒ digits ≈ limb_count * 9.633
    // 取 level 使 9·2^level >= digits + 1
    double digits = (double)limb_count * 9.633 + 1.0;
    int level = 0;
    double span = 9.0;
    while (span < digits && level + 1 < DEC_LEVELS) { span *= 2.0; level++; }
    return level;
}

// 确保 g_dec_pow[0..level] 就绪
static void dec_pow_init(int level) {
    if (g_dec_pow_ready > level) return;
    if (g_dec_pow[0] == NULL) {
        g_dec_pow[0] = (uint32_t*)malloc(sizeof(uint32_t));
        g_dec_pow[0][0] = 1000000000u;      // 10^9
        g_dec_pow_len[0] = 1;
        g_dec_pow_ready = 1;
    }
    for (int k = g_dec_pow_ready; k <= level; k++) {
        int na = g_dec_pow_len[k - 1];
        int cap = na * 2 + 2;
        uint32_t* r = (uint32_t*)calloc(cap, sizeof(uint32_t));
        if (!r) { g_dec_pow_ready = k; return; }
        limbs_mul(g_dec_pow[k - 1], na, g_dec_pow[k - 1], na, r);
        int len = na * 2;
        while (len > 1 && r[len - 1] == 0) len--;
        g_dec_pow[k] = r;
        g_dec_pow_len[k] = len;
        g_dec_pow_ready = k + 1;
    }
}

// 比较两个 magnitude：返回 1/-1/0
static int limbs_cmp(const uint32_t* a, int na, const uint32_t* b, int nb) {
    while (na > 1 && a[na - 1] == 0) na--;
    while (nb > 1 && b[nb - 1] == 0) nb--;
    if (na != nb) return na > nb ? 1 : -1;
    for (int i = na - 1; i >= 0; i--) {
        if (a[i] != b[i]) return a[i] > b[i] ? 1 : -1;
    }
    return 0;
}

// raw limb 的 divmod：q = a / d, r = a % d（**Knuth Algorithm D**）
//   q 长度 na-nd+1、r 长度 nd；要求 na >= nd >= 1 且 d 的最高 limb 非零
static void limbs_divmod(const uint32_t* a, int na, const uint32_t* d, int nd,
                         uint32_t* q, uint32_t* r) {
    memset(q, 0, (size_t)(na - nd + 1) * sizeof(uint32_t));
    memset(r, 0, (size_t)nd * sizeof(uint32_t));
    if (nd == 1) {                       // 单 limb 除数：走快路径
        uint64_t rem = 0;
        for (int i = na - 1; i >= 0; i--) {
            uint64_t cur = (rem << BASE_BITS) | a[i];
            q[i] = (uint32_t)(cur / d[0]);
            rem = cur % d[0];
        }
        r[0] = (uint32_t)rem;
        return;
    }

    // 归一化：把除数最高位左移到最高位，商估才准
    int shift = 0;
    uint32_t top = d[nd - 1];
    while ((top & 0x80000000u) == 0) { top <<= 1; shift++; }

    uint32_t* v = (uint32_t*)calloc((size_t)nd, sizeof(uint32_t));
    uint32_t* u = (uint32_t*)calloc((size_t)na + 1, sizeof(uint32_t));
    if (!v || !u) { free(v); free(u); return; }   // 分配失败：q/r 已是 0（保守）
    if (shift == 0) {
        memcpy(v, d, (size_t)nd * sizeof(uint32_t));
        memcpy(u, a, (size_t)na * sizeof(uint32_t));
    } else {
        for (int i = nd - 1; i > 0; i--) v[i] = (d[i] << shift) | (d[i - 1] >> (32 - shift));
        v[0] = d[0] << shift;
        u[na] = a[na - 1] >> (32 - shift);
        for (int i = na - 1; i > 0; i--) u[i] = (a[i] << shift) | (a[i - 1] >> (32 - shift));
        u[0] = a[0] << shift;
    }

    for (int j = na - nd; j >= 0; j--) {
        uint64_t num = ((uint64_t)u[j + nd] << BASE_BITS) | u[j + nd - 1];
        uint64_t qhat = num / v[nd - 1];
        uint64_t rhat = num % v[nd - 1];
        if (qhat > 0xFFFFFFFFull) { qhat = 0xFFFFFFFFull; rhat = num - qhat * v[nd - 1]; }
        while (rhat <= 0xFFFFFFFFull &&
               qhat * v[nd - 2] > ((rhat << BASE_BITS) | u[j + nd - 2])) {
            qhat--;
            rhat += v[nd - 1];
        }
        // u[j..j+nd] -= qhat * v
        uint64_t carry = 0;
        int64_t borrow = 0;
        for (int i = 0; i < nd; i++) {
            uint64_t p = qhat * v[i] + carry;
            carry = p >> BASE_BITS;
            int64_t t = (int64_t)u[j + i] - (int64_t)(uint32_t)p - borrow;
            u[j + i] = (uint32_t)t;
            borrow = (t < 0) ? 1 : 0;
        }
        int64_t t = (int64_t)u[j + nd] - (int64_t)carry - borrow;
        u[j + nd] = (uint32_t)t;
        if (t < 0) {                     // 估大了：加回一次
            qhat--;
            uint64_t c = 0;
            for (int i = 0; i < nd; i++) {
                uint64_t s = (uint64_t)u[j + i] + v[i] + c;
                u[j + i] = (uint32_t)s;
                c = s >> BASE_BITS;
            }
            u[j + nd] += (uint32_t)c;
        }
        q[j] = (uint32_t)qhat;
    }

    // 反归一化得到余数
    if (shift == 0) {
        memcpy(r, u, (size_t)nd * sizeof(uint32_t));
    } else {
        for (int i = 0; i < nd - 1; i++) r[i] = (u[i] >> shift) | (u[i + 1] << (32 - shift));
        r[nd - 1] = u[nd - 1] >> shift;
    }
    free(v);
    free(u);
}

// 把 x（< 10^(9·2^level)）写成恰好 (9·2^level) 个十进制字符（左补零）
static void dec_rec(const uint32_t* x, int nx, int level, char* out) {
    if (level == 0) {
        uint64_t v = (nx > 0) ? x[0] : 0;      // 调用方保证 x < 10^9
        for (int k = 8; k >= 0; k--) { out[k] = (char)('0' + (int)(v % 10)); v /= 10; }
        return;
    }
    int half = 9 << (level - 1);               // 低半段的位数
    int dw = g_dec_pow_len[level - 1];
    const uint32_t* d = g_dec_pow[level - 1];

    if (limbs_cmp(x, nx, d, dw) < 0) {
        // 高位整段是 0，只需转换低半段
        memset(out, '0', (size_t)half);
        dec_rec(x, nx, level - 1, out + half);
        return;
    }
    int nq = nx - dw + 1;
    uint32_t* q = (uint32_t*)calloc((size_t)nq, sizeof(uint32_t));
    uint32_t* r = (uint32_t*)calloc((size_t)dw, sizeof(uint32_t));
    if (!q || !r) {                            // 兜底：全零（不应该发生）
        free(q); free(r);
        memset(out, '0', (size_t)half * 2);
        return;
    }
    limbs_divmod(x, nx, d, dw, q, r);
    dec_rec(q, nq, level - 1, out);
    dec_rec(r, dw, level - 1, out + half);
    free(q);
    free(r);
}

// 分治版十进制转换（只处理 magnitude；符号由调用方加）
static char* bigint_to_dec_dc(const uint32_t* limbs, int limb_count) {
    int level = dec_level_for(limb_count);
    dec_pow_init(level);
    while (level > 0 && g_dec_pow[level] == NULL) level--;   // 幂表没算出来就降级
    if (level >= DEC_LEVELS) level = DEC_LEVELS - 1;
    size_t width = (size_t)9 << level;
    char* buf = (char*)malloc(width + 1);
    if (!buf) return NULL;
    dec_rec(limbs, limb_count, level, buf);
    buf[width] = '\0';
    // 去前导零（至少留一位）
    size_t start = 0;
    while (start + 1 < width && buf[start] == '0') start++;
    size_t len = width - start;
    char* out = (char*)malloc(len + 1);
    if (!out) { free(buf); return NULL; }
    memcpy(out, buf + start, len);
    out[len] = '\0';
    free(buf);
    return out;
}

// ============================================================================
// 十进制文本 → bigint：**分治解析**（2026-11-22，与"打印"对称）
// ----------------------------------------------------------------------------
// 老实现逐位 `x = x*10 + d`，每个字符都要扫全部 limb ⇒ O(位数 × limb 数)。
// 实测（30 万位）：打印 0.4s、**解析 3.2s**（Python 0.06s）⇒ 打印修快后它就是最大的悬崖
// （读带大整数的 JSON、`_int` 解析长 ID 都会踩）。
//
// 分治：数字按 9 位切组（低位在前），高位补零到 2^k 组，
// 树形合并 `x = 左 · 10^(9·2^j) + 右` —— 乘方正好是打印用的幂表 g_dec_pow[j] ✓
// ============================================================================

typedef struct { uint32_t* p; int n; } DecRawNum;

// a + b（magnitude），返回新缓冲；调用方 free
static uint32_t* dec_raw_add(const uint32_t* a, int na, const uint32_t* b, int nb, int* out_n) {
    int maxn = na > nb ? na : nb;
    uint32_t* r = (uint32_t*)calloc((size_t)maxn + 1, sizeof(uint32_t));
    if (!r) { *out_n = 0; return NULL; }
    uint64_t carry = 0;
    for (int i = 0; i < maxn; i++) {
        uint64_t s = carry + (i < na ? a[i] : 0u) + (i < nb ? b[i] : 0u);
        r[i] = (uint32_t)s;
        carry = s >> BASE_BITS;
    }
    int n = maxn;
    if (carry) r[n++] = (uint32_t)carry;
    while (n > 1 && r[n - 1] == 0) n--;
    *out_n = n;
    return r;
}

static uint32_t dec_parse_group(const char* s, int n) {   // n <= 9
    uint32_t v = 0;
    for (int i = 0; i < n; i++) v = v * 10u + (uint32_t)(s[i] - '0');
    return v;
}

// groups 低位在前、长度是 2 的幂
static DecRawNum dec_parse_rec(DecRawNum* groups, int len, int level) {
    (void)len;                       // 长度由 level 决定（2^level 组），参数保留可读性
    if (level == 0) return groups[0];
    int half = 1 << (level - 1);
    // ⚠ groups[0] 是**最低位**组 ⇒ 高半段在下标大的一侧：
    //   `x = 高半段 · 10^(9·2^(level-1)) + 低半段`
    //   （第一版把两侧写反，2^2048-1 的往返立刻挂了 —— 幸好有这条用例守着）
    DecRawNum lo = dec_parse_rec(groups, half, level - 1);
    DecRawNum hi = dec_parse_rec(groups + half, half, level - 1);
    DecRawNum out = { NULL, 0 };
    if (!lo.p || !hi.p) return out;
    const uint32_t* P = g_dec_pow[level - 1];
    int Pn = g_dec_pow_len[level - 1];
    if (!P) return out;
    int cap = hi.n + Pn + 1;
    uint32_t* prod = (uint32_t*)calloc((size_t)cap, sizeof(uint32_t));
    if (!prod) return out;
    limbs_mul(hi.p, hi.n, P, Pn, prod);
    int pn = hi.n + Pn;
    while (pn > 1 && prod[pn - 1] == 0) pn--;
    int sum_n = 0;
    uint32_t* sum = dec_raw_add(prod, pn, lo.p, lo.n, &sum_n);
    free(prod);
    if (!sum) return out;
    out.p = sum;
    out.n = sum_n;
    return out;
}

static ObjBigInt* bigint_from_dec_fast(const char* digits, int len, int is_negative) {
    int ngroups = (len + 8) / 9;
    int level = 0;
    while ((1 << level) < ngroups) level++;
    if (level >= DEC_LEVELS) return NULL;
    dec_pow_init(level);
    if (level > 0 && !g_dec_pow[level - 1]) return NULL;   // 幂表建不起来 ⇒ 交给老路径

    int total = 1 << level;
    DecRawNum* groups = (DecRawNum*)calloc((size_t)total, sizeof(DecRawNum));
    if (!groups) return NULL;
    int gi = 0;
    for (int end = len; end > 0 && gi < ngroups; gi++) {
        int start = end - 9;
        if (start < 0) start = 0;
        groups[gi].p = (uint32_t*)malloc(sizeof(uint32_t));
        if (!groups[gi].p) {
            for (int k = 0; k < gi; k++) free(groups[k].p);
            free(groups);
            return NULL;
        }
        groups[gi].p[0] = dec_parse_group(digits + start, end - start);
        groups[gi].n = 1;
        end = start;
    }
    for (int k = ngroups; k < total; k++) {      // 高位补零组
        groups[k].p = (uint32_t*)calloc(1, sizeof(uint32_t));
        if (!groups[k].p) {
            for (int j = 0; j < k; j++) free(groups[j].p);
            free(groups);
            return NULL;
        }
        groups[k].n = 1;
    }

    DecRawNum r = dec_parse_rec(groups, total, level);
    for (int k = 0; k < total; k++) {
        if (groups[k].p) free(groups[k].p);
    }
    free(groups);
    if (!r.p) return NULL;
    ObjBigInt* out = bigint_new(r.p, r.n, is_negative);
    free(r.p);
    return out;
}

char* bigint_to_string(ObjBigInt* bigint) {
    if (bigint->limb_count == 1 && bigint->limbs[0] == 0) {
        char* str = (char*)malloc(2);
        if (str) {
            str[0] = '0';
            str[1] = '\0';
        }
        return str;
    }

    // ★ 2026-11-22：**大数走分治**（次平方），小数字仍走下面的 1e9 循环
    //   （小数字走分治反而慢：要建幂表、要多次 calloc；64 limb = 2048 位 ≈ 617 位十进制
    //    是实测的交叉点）
    if (bigint->limb_count >= 64) {
        char* mag = bigint_to_dec_dc(bigint->limbs, bigint->limb_count);
        if (mag) {
            if (!bigint->is_negative) return mag;
            size_t mlen = strlen(mag);
            char* out = (char*)malloc(mlen + 2);
            if (!out) { free(mag); return NULL; }
            out[0] = '-';
            memcpy(out + 1, mag, mlen + 1);
            free(mag);
            return out;
        }
        // 兜底：分治失败（OOM）就继续走下面的老路
    }

    // 复制 limbs 用于计算（从高位到低位）
    uint32_t* temp = (uint32_t*)malloc(bigint->limb_count * sizeof(uint32_t));
    if (!temp) return NULL;
    memcpy(temp, bigint->limbs, bigint->limb_count * sizeof(uint32_t));
    int temp_count = bigint->limb_count;

    // 估算最大十进制位数：每个 32-bit limb 最多 10 位十进制数
    //   ★ 2026-11-22：改成**按 1e9 分块**后，每轮一次写 9 个字符 ⇒ 要按 9 向上取整，
    //     再加 16 的余量（符号 + 结尾符 + 最后一组的高位补零）
    int max_digits = bigint->limb_count * 10 + 16;
    char* digits = (char*)malloc(max_digits);
    if (!digits) {
        free(temp);
        return NULL;
    }

    // 从低位开始生成十进制数字
    // ★ 2026-11-22（性能）：原来每轮**除以 10**（只产出 1 位）⇒ 每输出一位都要把整个大数
    //   扫一遍，总代价 ≈ 位数 × limb 数 = **平方级**，而且比必要多扫 9 倍。
    //   改成除以 1e9、每轮产出 9 位 ⇒ 同样的平方级但**常数小 9 倍**（实测 2^1e6 的十进制
    //   转换从 ~10s 降到 ~1s 量级）。真正的次平方（分治 + 快速除法）是另一件事，没在这里做。
    int digit_count = 0;

    while (temp_count > 0 && !(temp_count == 1 && temp[0] == 0)) {
        uint64_t remainder = 0;

        // 除以 1e9
        for (int i = temp_count - 1; i >= 0; i--) {
            uint64_t val = (remainder << BASE_BITS) | temp[i];
            temp[i] = (uint32_t)(val / 1000000000ULL);
            remainder = val % 1000000000ULL;
        }

        // 一次吐出 9 位（低位在前；最高组的前导零在最后反转时统一去掉）
        for (int d = 0; d < 9; d++) {
            digits[digit_count++] = (char)('0' + (remainder % 10));
            remainder /= 10;
        }

        // 移除前导零
        while (temp_count > 0 && temp[temp_count - 1] == 0) {
            temp_count--;
        }
    }

    free(temp);

    // 分配最终字符串（包含符号和结尾符）
    int str_len = digit_count + (bigint->is_negative ? 1 : 0) + 1;
    char* str = (char*)malloc(str_len);
    if (!str) {
        free(digits);
        return NULL;
    }

    // 反转数字并生成字符串
    int pos = 0;
    if (bigint->is_negative) {
        str[pos++] = '-';
    }

    // ★ 2026-11-22：按 9 位一组写出后，**最高组**可能带前导零（如 123 会被写成 "000000123"）
    //   ⇒ 反转时需要跳过它们；全部是 0 时至少留一位（值是 0 的情况上面已提前返回，这里兜底）
    int hi = digit_count - 1;
    while (hi > 0 && digits[hi] == '0') hi--;
    for (int i = hi; i >= 0; i--) {
        str[pos++] = digits[i];
    }
    str[pos] = '\0';

    free(digits);
    return str;
}

Value val_bigint_from_limbs(const uint32_t* limbs, int limb_count, int is_negative) {
    // 如果值在 int48 范围内，直接返回 int（避免不必要的大数分配和类型不兼容问题）
    if (limb_count == 0) {
        return val_int(0);
    }
    if (limb_count <= 2) {
        // 对于 1-2 个 limb，检查是否在 int48 范围内
        uint64_t abs_val = limbs[0];
        if (limb_count == 2) {
            abs_val |= ((uint64_t)limbs[1] << 32);
        }
        if (!is_negative && abs_val <= (uint64_t)INT48_MAX) {
            return val_int((int64_t)abs_val);
        }
        // INT48_MIN 绝对值是 2^47 = 0x800000000000
        if (is_negative && abs_val <= 0x800000000000ULL) {
            return val_int(-(int64_t)abs_val);
        }
    }
    ObjBigInt* bigint = bigint_new(limbs, limb_count, is_negative);
    if (!bigint) return val_null();
    return val_obj((Object*)bigint);
}

// ============================================================================
// BigInt 位运算（基于 base-2^32，直接操作 limb）
// ============================================================================

// 辅助函数：获取第 i 个 limb 的值，考虑符号扩展
static inline uint32_t get_limb_with_sign_ext(const ObjBigInt* bigint, int i) {
    if (i < bigint->limb_count) {
        return bigint->limbs[i];
    }
    // 符号扩展：正数补0，负数补1（BASE_MASK）
    return bigint->is_negative ? BASE_MASK : 0;
}

// 辅助函数：将负数转换为补码表示
// 注意：正数返回原值，负数返回补码（取反加1）
static inline uint32_t to_twos_complement(uint32_t val, int is_negative) {
    if (!is_negative) return val;
    return ~val + 1;  // 负数转补码
}

// 辅助函数：将补码转换回原码
static inline uint32_t from_twos_complement(uint32_t val, int is_negative) {
    if (!is_negative) return val;
    return ~val + 1;  // 补码转回原码
}

// 辅助函数：将多 limb 负数转换为补码表示（在临时数组中）
// 返回值：1 表示成功，0 表示失败
//
// §8.124 修复 ✗：这里原来用 `get_limb_with_sign_ext` 取"符号扩展后的第 i 个 limb" ✗ ——
// 那是**补码**的形态，不是**幅值**的形态 ✗。对负数在 i ≥ limb_count 处它会给出 0xffffffff ✗，
// 于是 `~val + carry` 变成 0 ✗ ⇒ 高位补码全成 0 ✗（`-1` 的 3-limb 补码本应**全 1** ✓，
// 却成了 `[0xffffffff, 0, 0]` ✗）⇒ 与掩码 AND 后只剩低 32 位 ✗（实测 `-1 & 0xffffffffffffffff`
// 得 `4294967295` ✗；用 `+`/`*` 却正确 ✓ ⇒ 只有位运算受影响 ✓）。
// 正确做法：**幅值**不足的 limb 一律补 0 ✓（正数零扩展 ✓、负数零扩展后再"取反加 1" ✓），
// 符号只在这一步体现 ✓。
static int bigint_to_twos_complement_array(const ObjBigInt* bigint, uint32_t* out, int count) {
    if (!bigint->is_negative) {
        // 正数：幅值 + 零扩展
        for (int i = 0; i < count; i++) {
            out[i] = (i < bigint->limb_count) ? bigint->limbs[i] : 0;
        }
        return 1;
    }

    // 负数：幅值（不足补 0）取反加 1
    uint64_t carry = 1;
    for (int i = 0; i < count; i++) {
        uint32_t val = (i < bigint->limb_count) ? bigint->limbs[i] : 0;
        uint64_t sum = (uint64_t)(~val) + carry;
        out[i] = (uint32_t)(sum & BASE_MASK);
        carry = sum >> BASE_BITS;
    }
    return 1;
}

// 辅助函数：将补码数组转换回原码（假设输入是补码形式）
static int bigint_from_twos_complement_array(uint32_t* arr, int count, int is_negative) {
    if (!is_negative) return 1;  // 正数无需转换

    // 负数补码转原码：减 1 后取反，或再次取反加 1
    uint64_t carry = 1;
    for (int i = 0; i < count; i++) {
        uint64_t val = (uint64_t)(~arr[i]) + carry;
        arr[i] = (uint32_t)(val & BASE_MASK);
        carry = val >> BASE_BITS;
    }
    return 1;
}

Value bigint_and(ObjBigInt* a, ObjBigInt* b) {
    int max_limbs = (a->limb_count > b->limb_count) ? a->limb_count : b->limb_count;
    /* §8.124：补码运算要**多一个 limb** 的工作宽度 —— 无限精度补码靠符号扩展补齐高位，
     * 只按 max_limbs 截断时，"结果幅值用满最高 limb 的最高位"就会被误判成负数 ✗
     * （实测 `(2^63) & 0xffffffffffffffff`：幅值 2^63 的最高位是 1 ⇒ 打印成负数 ✗）。
     * 多留一个 limb 同时让"幅值增长"的情形（如 XOR 全掩码 ⇒ -2^64）也精确 ✓。 */
    const int work_limbs = max_limbs + 1;

    uint32_t* a_complement = (uint32_t*)calloc(work_limbs, sizeof(uint32_t));
    uint32_t* b_complement = (uint32_t*)calloc(work_limbs, sizeof(uint32_t));
    uint32_t* result_limbs = (uint32_t*)calloc(work_limbs, sizeof(uint32_t));

    if (!a_complement || !b_complement || !result_limbs) {
        free(a_complement);
        free(b_complement);
        free(result_limbs);
        return val_null();
    }

    // 转换为补码表示（正确处理多 limb 借位 + 符号扩展）
    bigint_to_twos_complement_array(a, a_complement, work_limbs);
    bigint_to_twos_complement_array(b, b_complement, work_limbs);

    // 执行位与操作
    for (int i = 0; i < work_limbs; i++) {
        result_limbs[i] = a_complement[i] & b_complement[i];
    }

    /* 确定结果符号 —— **按操作数符号**，不看位型 ✗（§8.124）。
     * 无限精度补码下：`a & b` 为负 ⇔ **两操作数都为负** ✓
     * （正&正 ⇒ 非负 ✓；一正一负 ⇒ 非负 ✓；两负 ⇒ 负 ✓）。 */
    int result_negative = a->is_negative && b->is_negative;

    // 如果结果是负数，从补码转回原码
    if (result_negative) {
        bigint_from_twos_complement_array(result_limbs, work_limbs, 1);
    }

    // 去除前导零
    int result_count = work_limbs;
    while (result_count > 1 && result_limbs[result_count - 1] == 0) {
        result_count--;
    }

    ObjBigInt* result = bigint_new(result_limbs, result_count, result_negative);
    free(a_complement);
    free(b_complement);
    free(result_limbs);

    if (!result) return val_null();
    return bigint_compact_to_int(val_obj((Object*)result));
}

Value bigint_or(ObjBigInt* a, ObjBigInt* b) {
    int max_limbs = (a->limb_count > b->limb_count) ? a->limb_count : b->limb_count;
    /* §8.124：同 bigint_and —— 工作宽度多留一个 limb（符号扩展位 ✓） */
    const int work_limbs = max_limbs + 1;

    uint32_t* a_complement = (uint32_t*)calloc(work_limbs, sizeof(uint32_t));
    uint32_t* b_complement = (uint32_t*)calloc(work_limbs, sizeof(uint32_t));
    uint32_t* result_limbs = (uint32_t*)calloc(work_limbs, sizeof(uint32_t));

    if (!a_complement || !b_complement || !result_limbs) {
        free(a_complement);
        free(b_complement);
        free(result_limbs);
        return val_null();
    }

    // 转换为补码表示（正确处理多 limb 借位 + 符号扩展）
    bigint_to_twos_complement_array(a, a_complement, work_limbs);
    bigint_to_twos_complement_array(b, b_complement, work_limbs);

    // 执行位或操作
    for (int i = 0; i < work_limbs; i++) {
        result_limbs[i] = a_complement[i] | b_complement[i];
    }

    /* 确定结果符号 —— 按操作数符号（§8.124）：`a | b` 为负 ⇔ **任一方为负** ✓
     * （两正 ⇒ 非负 ✓；有负 ⇒ 负 ✓ —— 负侧高位全 1，或出来仍是全 1 ✓）。 */
    int result_negative = a->is_negative || b->is_negative;

    // 如果结果是负数，从补码转回原码
    if (result_negative) {
        bigint_from_twos_complement_array(result_limbs, work_limbs, 1);
    }

    // 去除前导零
    int result_count = work_limbs;
    while (result_count > 1 && result_limbs[result_count - 1] == 0) {
        result_count--;
    }

    ObjBigInt* result = bigint_new(result_limbs, result_count, result_negative);
    free(a_complement);
    free(b_complement);
    free(result_limbs);

    if (!result) return val_null();
    return bigint_compact_to_int(val_obj((Object*)result));
}

Value bigint_xor(ObjBigInt* a, ObjBigInt* b) {
    int max_limbs = (a->limb_count > b->limb_count) ? a->limb_count : b->limb_count;
    /* §8.124：工作宽度多留一个 limb —— XOR 是三种里**唯一会放大幅值**的
     * （`-1 ^ (2^64-1)` = -2^64 ✗ 需要 65 位 ⇒ 只用 max_limbs 会算成 0 ✗） */
    const int work_limbs = max_limbs + 1;

    uint32_t* a_complement = (uint32_t*)calloc(work_limbs, sizeof(uint32_t));
    uint32_t* b_complement = (uint32_t*)calloc(work_limbs, sizeof(uint32_t));
    uint32_t* result_limbs = (uint32_t*)calloc(work_limbs, sizeof(uint32_t));

    if (!a_complement || !b_complement || !result_limbs) {
        free(a_complement);
        free(b_complement);
        free(result_limbs);
        return val_null();
    }

    // 转换为补码表示（正确处理多 limb 借位 + 符号扩展）
    bigint_to_twos_complement_array(a, a_complement, work_limbs);
    bigint_to_twos_complement_array(b, b_complement, work_limbs);

    // 执行位异或操作
    for (int i = 0; i < work_limbs; i++) {
        result_limbs[i] = a_complement[i] ^ b_complement[i];
    }

    /* 确定结果符号 —— 按操作数符号（§8.124）：`a ^ b` 为负 ⇔ **恰有一方为负** ✓
     * （两正 ⇒ 非负 ✓；两负 ⇒ 非负 ✓；一正一负 ⇒ 负 ✓）。 */
    int result_negative = (a->is_negative != b->is_negative);

    // 如果结果是负数，从补码转回原码
    if (result_negative) {
        bigint_from_twos_complement_array(result_limbs, work_limbs, 1);
    }

    // 去除前导零
    int result_count = work_limbs;
    while (result_count > 1 && result_limbs[result_count - 1] == 0) {
        result_count--;
    }

    ObjBigInt* result = bigint_new(result_limbs, result_count, result_negative);
    free(a_complement);
    free(b_complement);
    free(result_limbs);

    if (!result) return val_null();
    return bigint_compact_to_int(val_obj((Object*)result));
}

Value bigint_not(ObjBigInt* a) {
    // ~a = -a - 1
    Value negated = bigint_neg(a);

    if (val_is_bigint(negated)) {
        ObjBigInt* neg = val_as_bigint(negated);
        ObjBigInt* one = bigint_from_int64(1);
        Value result = bigint_sub(neg, one);
        return result;
    }

    if (val_is_int(negated)) {
        return val_int(val_as_int(negated) - 1);
    }

    return val_null();
}

Value bigint_shl(ObjBigInt* a, int shift) {
    if (shift < 0) {
        return bigint_shr(a, -shift);
    }
    if (shift == 0) {
        return val_obj((Object*)bigint_new(a->limbs, a->limb_count, a->is_negative));
    }

    int limb_shift = shift / BASE_BITS;
    int bit_shift = shift % BASE_BITS;

    // 计算结果需要的 limb 数量
    int result_limbs = a->limb_count + limb_shift;
    if (bit_shift > 0) {
        uint32_t high_bits = a->limbs[a->limb_count - 1] >> (BASE_BITS - bit_shift);
        if (high_bits != 0) {
            result_limbs++;
        }
    }

    uint32_t* result_arr = (uint32_t*)calloc(result_limbs, sizeof(uint32_t));
    if (!result_arr) return val_null();

    // 左移
    for (int i = a->limb_count - 1; i >= 0; i--) {
        uint64_t val = ((uint64_t)a->limbs[i] << bit_shift);
        result_arr[i + limb_shift] |= (uint32_t)(val & BASE_MASK);
        if (bit_shift > 0 && i + limb_shift + 1 < result_limbs) {
            result_arr[i + limb_shift + 1] |= (uint32_t)(val >> BASE_BITS);
        }
    }

    ObjBigInt* result = bigint_new(result_arr, result_limbs, a->is_negative);
    free(result_arr);

    if (!result) return val_null();
    return bigint_compact_to_int(val_obj((Object*)result));
}

Value bigint_shr(ObjBigInt* a, int shift) {
    /* §8.123 取证插桩（`LENO_DBG_SHR=1` 才打印）：bug1 崩在负数分支的某一环，
     * 静态读不出是哪一步 ⇒ 逐步打点，崩溃前最后一行就是现场。 */
    int _dbg = getenv("LENO_DBG_SHR") ? 1 : 0;
    if (_dbg) {
        fprintf(stderr, "[SHR] enter shift=%d neg=%d limbs=%d [", shift,
                a ? a->is_negative : -1, a ? a->limb_count : -1);
        if (a) for (int _i = 0; _i < a->limb_count; _i++) fprintf(stderr, "%08x ", a->limbs[_i]);
        fprintf(stderr, "]\n");
    }
    if (shift < 0) {
        return bigint_shl(a, -shift);
    }
    if (shift == 0) {
        return val_obj((Object*)bigint_new(a->limbs, a->limb_count, a->is_negative));
    }

    int limb_shift = shift / BASE_BITS;
    int bit_shift = shift % BASE_BITS;

    // 计算结果需要的 limb 数量
    int result_limbs = a->limb_count - limb_shift;
    if (_dbg) fprintf(stderr, "[SHR] limb_shift=%d bit_shift=%d result_limbs=%d\n",
                      limb_shift, bit_shift, result_limbs);

    // 对于负数算术右移，需要特殊处理
    // 负数右移时，高位补 1，相当于向负无穷取整
    if (a->is_negative) {
        // 算术右移：负数右移结果仍为负数，高位补 1
        // 实现方式：~((~a) >> shift)  对于负数
        // 或者使用公式：-( (-a + (1<<shift) - 1) >> shift )

        // 对于大数负数，我们需要正确处理符号扩展
        if (result_limbs <= 0) {
            // 全部移出，负数算术右移结果为 -1（全 1）
            return val_int(-1);
        }

        uint32_t* result_arr = (uint32_t*)calloc(result_limbs, sizeof(uint32_t));
        if (!result_arr) return val_null();

        // 右移（逻辑右移）
        for (int i = limb_shift; i < a->limb_count; i++) {
            uint64_t val = ((uint64_t)a->limbs[i] >> bit_shift);
            result_arr[i - limb_shift] |= (uint32_t)val;
            if (bit_shift > 0 && i > limb_shift) {
                result_arr[i - limb_shift - 1] |= (uint32_t)(a->limbs[i] << (BASE_BITS - bit_shift));
            }
        }

        // 对于负数，需要向上取整（向负无穷）
        // 如果移出的位中有 1，结果需要加 1（因为 C 语言是向零取整）
        int need_round_up = 0;
        if (bit_shift > 0) {
            // 检查移出的低位中是否有 1
            uint32_t low_mask = (1U << bit_shift) - 1;
            if (_dbg) fprintf(stderr, "[SHR] probe limbs[%d] (limb_count=%d)\n", limb_shift, a->limb_count);
            if ((a->limbs[limb_shift] & low_mask) != 0) {
                need_round_up = 1;
            }
        }
        // 检查被完全移出的 limb 中是否有 1
        for (int i = 0; i < limb_shift && !need_round_up; i++) {
            if (a->limbs[i] != 0) {
                need_round_up = 1;
                break;
            }
        }
        if (_dbg) fprintf(stderr, "[SHR] need_round_up=%d → bigint_new\n", need_round_up);

        ObjBigInt* result = bigint_new(result_arr, result_limbs, 0);
        free(result_arr);

        if (!result) return val_null();
        if (_dbg) fprintf(stderr, "[SHR] bigint_new ok (limbs=%d)\n", result->limb_count);

        // 对结果加 1（取反加 1 的方式实现负数）
        // 实际上我们需要的是 ~result + 1 的负数形式
        // 更简单的方法：result = -(result + 1) 如果 need_round_up
        if (need_round_up) {
            // 转换为正数加 1 后再转负
            Value one = val_bigint_from_int64(1);
            if (_dbg) fprintf(stderr, "[SHR] round_up: bigint_add\n");
            Value added = bigint_add(result, val_as_bigint(one));
            /* §8.123 修复（崩溃）：`bigint_add` 内部会 `bigint_compact_to_int` ✗ ——
             * 当和落回 int48 时它返回的是 **int** 而不是 bigint ✓（本例 7+1=8 正是如此 ✓）
             * ⇒ `val_as_bigint(added)` 得到 **NULL** ⇒ 原来的 `bigint_neg(NULL)` 直接解引用
             * ⇒ 0xC0000005（实测 bug1：`-(2^63-1) >> 60` 崩在负数 round_up 这一支 ✓）。
             * 修法：按**实际类型**分派 —— int 就在整数域取负 ✓，bigint 才走 bigint_neg ✓。 */
            if (val_is_int(added)) return val_int(-val_as_int(added));
            if (!val_is_bigint(added)) return val_null();   /* 防御：不猜，返回 null 交上层报错 */
            if (_dbg) fprintf(stderr, "[SHR] round_up: added ok, bigint_neg\n");
            return bigint_neg(val_as_bigint(added));
        }

        if (_dbg) fprintf(stderr, "[SHR] bigint_neg\n");
        return bigint_neg(result);
    }

    // 正数右移（逻辑右移）
    if (result_limbs <= 0) {
        return val_int(0);
    }

    uint32_t* result_arr = (uint32_t*)calloc(result_limbs, sizeof(uint32_t));
    if (!result_arr) return val_null();

    // 右移
    for (int i = limb_shift; i < a->limb_count; i++) {
        uint64_t val = ((uint64_t)a->limbs[i] >> bit_shift);
        result_arr[i - limb_shift] |= (uint32_t)val;
        if (bit_shift > 0 && i > limb_shift) {
            result_arr[i - limb_shift - 1] |= (uint32_t)(a->limbs[i] << (BASE_BITS - bit_shift));
        }
    }

    ObjBigInt* result = bigint_new(result_arr, result_limbs, 0);
    free(result_arr);

    if (!result) return val_null();
    return val_obj((Object*)result);
}

// BigInt 逻辑右移（无符号右移，高位补 0）
Value bigint_ushr(ObjBigInt* a, int shift) {
    if (shift < 0) {
        return bigint_shl(a, -shift);
    }
    if (shift == 0) {
        return val_obj((Object*)bigint_new(a->limbs, a->limb_count, a->is_negative));
    }

    int limb_shift = shift / BASE_BITS;
    int bit_shift = shift % BASE_BITS;

    // 计算结果需要的 limb 数量
    int result_limbs = a->limb_count - limb_shift;

    // 逻辑右移：无论正负，高位都补 0
    if (result_limbs <= 0) {
        return val_int(0);
    }

    uint32_t* result_arr = (uint32_t*)calloc(result_limbs, sizeof(uint32_t));
    if (!result_arr) return val_null();

    // 右移（逻辑右移，高位补 0）
    for (int i = limb_shift; i < a->limb_count; i++) {
        uint64_t val = ((uint64_t)a->limbs[i] >> bit_shift);
        result_arr[i - limb_shift] |= (uint32_t)val;
        if (bit_shift > 0 && i > limb_shift) {
            result_arr[i - limb_shift - 1] |= (uint32_t)(a->limbs[i] << (BASE_BITS - bit_shift));
        }
    }

    ObjBigInt* result = bigint_new(result_arr, result_limbs, 0);
    free(result_arr);

    if (!result) return val_null();
    return val_obj((Object*)result);
}
