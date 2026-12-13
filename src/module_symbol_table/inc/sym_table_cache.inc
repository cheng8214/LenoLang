// ============================================================================
// 模块符号表缓存（跨运行，.lenosymc 格式）
// 与模块编译缓存（.lenomc）共享 .lenocache/ 目录和相同的失效判定机制
// ============================================================================

// ⚠ 版本号登记表：LenoDocsSrc/site/单一事实来源与重复实现收敛.html 第七节
//   （只覆盖符号表缓存；2026-09-16 撞过车：与上游都用 v23 但格式不同）
#define LENOSYMC_MAGIC   0x4D59534C  // "LSYM" little-endian
#define LENOSYMC_VERSION 0x0000003D  // v61 (2026-12-13): 类型名解析缓冲 64 → 256
                                     //   （>63 字符的 struct/类型名在跨模块解析时会被截断；
                                     //    旧缓存里可能已存了截断名 ⇒ 整体失效重扫）
                                     // v60 (2026-12-05): 依赖段从「直接依赖（路径 + 哈希）」
                                     //   改成「编译时源码闭包快照（路径 + 大小 + 哈希）」。
                                     //   为什么：旧判定在缓存命中时去读依赖**当前**的 .lenomc
                                     //   头快照 —— 依赖若在本轮先被重编译（入口先 import 它、
                                     //   后 import 本模块），读到的是**刷新后**的快照 ⇒ 旧符号表
                                     //   （旧 struct 字段表）被判有效 ⇒ 编译期字段索引与运行期
                                     //   布局错位（实测 IdeApp 加字段后读新字段拿到 console）。
                                     //   闭包快照是"本模块扫描那一刻"的事实，与 import 顺序无关。
                                     //   v59 (2026-12-04): ModuleStructField 在 `line` 之后追加
                                     //   `array_dim`（u32）：cstruct 数组字段维度（`u8 data[32]`）。
                                     //   跨模块 `buf.data[0]` 此前被当标量 int ⇒ 编译错；
                                     //   旧缓存缺这段 ⇒ 必须整体失效重扫。
                                     // v58 (2026-12-04): struct/扩展方法段在方法自己的
                                     //   `type_param_names` 之后追加 `type_param_constraints`
                                     //   （方法级泛型约束跨模块校验用）
                                     //   之后追加「泛型约束名（逐位；NULL 写空串）」——
                                     //   跨模块 `m.show(new Rock())`（show[T: Named]）此前
                                     //   不校验约束、运行期才炸「不存在方法 name」✗。旧缓存
                                     //   读到函数段末尾会缺这段 ⇒ 必须整体失效重扫。
                                     // v56 (2026-12-03): type_info 的 **TYPE_ENUM 段**补上
                                     //   `struct_name + 泛型实参`（此前落进 default ⇒ 只写
                                     //   kind/nullable/frozen，**名字丢失**）。后果：缓存命中后
                                     //   `Array[Msg]` 形参的元素变成"无名 enum"，与载荷 enum
                                     //   降级出来的 `struct Msg`（实参侧）判不兼容 ⇒ 冷编译通过、
                                     //   热编译报「期望 Array[int], 实际 Array[struct Msg]」✗
                                     //   旧缓存缺这一段 ⇒ 必须整体失效重扫。
                                     // v55 (2026-12-02): struct/extend 方法段追加
                                     //   「方法自己的类型形参个数 + 逐个名字」（声明顺序）——
                                     //   跨模块 `u.idf[SongRow](...)` 的显式实参要按名代入
                                     //   形参里的 `U` 才判得了（此前只存 param_generic_names，
                                     //   没有声明顺序 ⇒ 整位跳过、静默通过）。旧缓存在方法段
                                     //   末尾缺这一段 ⇒ 必须整体失效重扫。
                                     // v54 (2026-12-02): type_info 追加 Thread[T] / Channel[T] /
                                     //   Future[T] 的 element_type（此前只序列化 Array / Ptr[T]）
                                     //   ⇒ 缓存命中后元素类型丢失、跨模块实参检查整类放行，
                                     //   冷编译能拦、热编译静默 —— 必须整体失效重扫。
#define LENOSYMC_VERSION_V53_NOTE 0x00000035  // v53 (2026-12-02): face 方法段在 `param_struct_names` 后追加
                                     //   「是否有完整参数类型 + 逐参 type_info」（M15 第三段：
                                     //   跨模块 face 方法的 `Array[SongRow]` 形参同样只剩裸
                                     //   `Array` ⇒ 实参元素类型判不了）。旧缓存读 face 方法段
                                     //   会缺这一段（后面紧跟 face 的 type_param_count ⇒ 错位）
                                     //   ⇒ 必须整体失效重扫。
                                     // v52 (2026-12-02): struct 方法段在 `param_text` 后、
                                     //   extend 方法段在 `line` 后各追加
                                     //   「是否有完整参数类型 + 逐参 type_info」（M15 第二段：
                                     //   跨模块方法的 `Array[SongRow]` 形参同样只剩裸 `Array`
                                     //   ⇒ 实参元素类型判不了）。旧缓存读到方法段末尾会缺这两位
                                     //   ⇒ 必须整体失效重扫。
                                     // v51 (2026-12-02): 函数段在 `optkeys` 后追加
                                     //   「是否有完整参数类型 + 逐参 type_info」（M15：跨模块
                                     //   `Array[SongRow]` 形参的元素类型判不了 ⇒ 实参
                                     //   `Array[Array[string]]` 静默通过、运行期才炸）。
                                     //   旧缓存读到函数段末尾会缺这段 ⇒ 必须整体失效重扫。
                                     // v50 (2026-11-28): face 段在 `name` 后追加「可见性 is_exported」
                                     //   （`m.Face` 类型名/约束、`use m.Face` 的跨模块导出校验）。
                                     //   旧缓存读会把 method_count 整体错位一字节 ⇒ 必须作废。
                                     // v49 (2026-11-28): enum 段在 `name` 后追加「可见性 is_exported」
                                     // v48 (2026-11-28): alias 段在 `type_params` 后追加「可见性 is_exported」
                                     //   （`use m.Alias` / `m.Alias` 当类型名时的跨模块导出校验）。
                                     //   旧缓存读会把 clib 段整体错位一字节 ⇒ 必须作废。
                                     // v47 (2026-11-28): struct 段在 `def_line` 后追加「可见性 is_exported」（跨模块 new 导出校验）
                                     //   **`frozen` 位**（`Frozen[T]`，大对象零拷贝共享）。
                                     //   kind 相同、只有这位能区分 ⇒ 旧缓存读会把 subtype 段
                                     //   整体错位一字节（静默错类型），必须作废。
                                     // v45 (2026-11-26): struct 方法段在 `is_private` 后追加
                                     //   **`mut` 位**（"会改结构"，WARN_ITER_MUTATE 跨模块要用）。
                                     //   旧缓存缺这一位 ⇒ 读到的是 param_text 的首字节 ⇒
                                     //   必须作废旧缓存（版本号不改就会静默错位）。
#define LENOSYMC_VERSION_V44_NOTE 0x0000002C  // v44 (2026-11-10): enum 成员追加「载荷参数个数 + 参数类型」（P4 enum 载荷跨模块）
                                     //   （has_psn + 每参数名）—— 调用方需要区分"目标 struct
                                     //   的类型参数 T"与真 struct，否则 `wrap(T x)` 的跨模块
                                     //   调用被误判成「期望 struct, 实际 int」✗
                                     // v41 (2026-11-04): extend 方法段新增默认值
                                     //   （default_count + 逐参默认值文本）—— 跨模块调用点
                                     //   省略默认参数时必须靠它补齐，否则运行期形参是 null
                                     // v40 (2026-11-02): 新增跨模块 extend 登记段
                                     //      （structs 段之后：count + 每项 module_name/type_name +
                                     //       方法签名）—— 旧缓存没有这一段，读取会从 enums 段开始
                                     //       错位 ⇒ 必须升版本整体失效 ✓
// v39: 函数符号新增 **`optkeys`**（注解 @optkeys 的键表，逗号分隔）——
//      函数段在 `is_async` 之后多一段字符串；旧缓存里没这份键表，
//      不重扫的话跨模块的选项键检查永远拿不到数据 ✓
// v38: struct **方法符号新增 `param_text`**（参数列表文本：
                                     //      `Widget c, Dict opts` / `Array[Button] buttons`）——
                                     //      格式变了：方法段在**末尾**（`is_private` 之后）多一段
                                     //      "参数列表文本串"；旧缓存按 v37 读到末尾会缺这段
                                     //      （read 端在末尾读，不缺位，但内容没有 ⇒ 悬停仍显示裸
                                     //      `Array`），升版本是为了**内容失效**：旧的 v37 缓存
                                     //      里没有这份文本，不重扫就永远补不上 ✓
                                     //      （为什么要有它：`param_types`+`param_struct_names`
                                     //       表达不了元素类型 —— `Array[Button]` 只能显示成 `Array` ✗）
// v37: 类型参数统一记 TYPE_GENERIC_PARAM（产生端根治）
                                     //      （`default_count` + `param_default_texts`）——
                                     //      格式变了：方法段在 `param_struct_names` 之后多一段
                                     //      "默认值个数 + 每个参数的默认值文本"；旧缓存按 v35
                                     //      读到这段会错位 ⇒ 必须整体失效重扫 ✓
                                     //      （v35 缓存里根本没有这套 ⇒ 跨模块 `s.get()` 补不出
                                     //       默认值，VM 按未初始化槽位读 ⇒ 静默垃圾 ✗）
                                     // v35: **face 方法的泛型形参**改记 `TYPE_GENERIC_PARAM`（内容失效）——
                                     //      格式一字未改，但 v34 缓存里 `face Comparable[T]` 的
                                     //      `compareTo(T other)` 形参烙的是 `TYPE_STRUCT`/"T"（当真类型）
                                     //      ⇒ 不失效的话跨模块 face 调用仍会报
                                     //      「compareTo 第 1 个参数类型不匹配: 期望 struct T, 实际 int」✗
                                     //      （2026-10-02 由 examples 全量扫描抓出，S10 回归）
// v34: **删掉导出名清单**（S10 终局：文本扫描链整条退役）——
                                     //      格式变了：v33 在"依赖块之后、funcs 之前"多加的那段
                                     //      "导出名数 + 逐个名字串"整段删除（导出名早已由
                                     //      module_ast_exports 的 provider 直接给，符号表不再存它）。
                                     //      旧缓存按 v33 读到这段会错位 ⇒ 必须整体失效重扫 ✓
// v32: struct **字段/方法符号新增 `is_private`**（`pri` 成员私有）——
                                     //      格式变了：字段段、方法段各多一段"是否私有"；旧缓存按 v31
                                     //      读会错位 ⇒ 必须整体失效重扫 ✓（改前跨模块拦不住私有成员 ✗）
// v31: 函数符号新增 **泛型类型形参名**（`type_param_names`）——
                                     //      格式变了：`type_param_count` 之后多一段
                                     //      "是否有形参名 + 逐个名字串"。旧缓存按 v30 读到这段会错位
                                     //      ⇒ 必须整体失效重扫。
// 历史：v30: **类型字符串解析**修正 —— 带逗号的泛型实参**不再一律当 Dict**（只有标识符真的叫
//             `Dict` 才是字典，其余按泛型 struct 记）。⚠ 那次**格式没变**，升版本是为了**内容失效**：
//             旧缓存里 `export func makePair[K,V](...): Pair[K,V]` 的返回类型被烙成了 `Dict[K,V]`
//             ⇒ 不失效的话调用方仍会拿到 `Dict[struct K, struct V]` 并报「没有方法 'getKey'」。
//             模块源码 mtime/size 没变也救不了（编译器行为变了、源文件没变）—— 正是 v26 加
//             exe 指纹要治的那类"编译期输入不在源文件里"。
// 历史：v29: 函数符号新增 param_types / param_struct_names（⑱ 转正）——**格式变了**：每条函数多两段
//             （"是否有参数类型 + 逐参字节"、"是否有聚合参数名 + 逐参名字串"）；旧缓存按 v28 读到这段
//             就错位 ⇒ 必须整体失效重扫。
// 历史：v28: face 方法符号新增 param_types / param_struct_names（⑰-2）——每条 face 方法多两段
//             （同上两段）；旧缓存按 v27 读到这段会错位 ⇒ 必须整体失效重扫。
//       v27: 方法符号新增 param_struct_names（聚合类型参数名，⑯）——每条方法多一段
//             "是否有聚合参数名 + 名字串"；旧缓存按 v26 读到这段会错位 ⇒ 必须整体失效重扫。
// 历史：v26: §8.112 —— header 末尾追加 bin_fp(8)（运行中 exe 的指纹）：符号表里同样烙着 native 方法
//             签名 / 模块常量等**没有源文件**的编译期输入，只看 src/dep 哈希会漏掉整类失效
//             （实测：签名改动后旧符号表仍被判有效 ⇒ 静默错误代码）。
// 历史：v25: 扫描阶段的 enum 成员求值改由**真解析器**执行（Phase 1，删除复刻的求值器）——对"旧扫描器失败、解析器成功"的形态（浮点截断、超大整数饱和、以及此前的 not/除零），旧缓存里存的是自动递增值，必须整体失效重扫
// 历史：v24: 扫描器求值器与解析器对齐两处（认 `not`；除零/取模零一律得 0 而非"求值失败"）；旧缓存里这两类成员的值是错的，必须失效
// 历史：v23: 扫描器不再丢弃「无显式值」的 enum 成员（此前 member_count++ 被误关在 if ('=') 内）；旧缓存缺这些成员，必须失效
// 历史：v22: enum 成员值不再用 -1 当「无显式值」哨兵（显式 `= -1` 曾被改写成下标）；自动递增改在扫描阶段解析
// 注意：本版本号只覆盖符号表缓存（.lenosymc）；模块编译产物缓存见 include/leno_serialize.h。

// 字符串序列化辅助函数（需在 TypeInfo 序列化之前定义）
static void sym_cache_write_string(FILE* f, const char* s) {
    // 用 0xFFFFFFFF 表示 NULL（与空字符串 "" 区分）
    if (!s) {
        uint32_t null_marker = 0xFFFFFFFF;
        fwrite(&null_marker, 4, 1, f);
        return;
    }
    uint32_t len = (uint32_t)strlen(s);
    fwrite(&len, 4, 1, f);
    if (len > 0) fwrite(s, 1, len, f);
}

static char* sym_cache_read_string(FILE* f) {
    uint32_t len;
    if (fread(&len, 4, 1, f) != 1) return NULL;
    if (len == 0xFFFFFFFF) return NULL;  // NULL 标记
    if (len == 0) return strdup("");
    char* buf = (char*)malloc(len + 1);
    if (!buf) return NULL;
    if (fread(buf, 1, len, f) != len) { free(buf); return NULL; }
    buf[len] = '\0';
    return buf;
}

// 序列化 TypeInfo（自定义二进制格式，避免 type_to_string/parse_type_from_string 往返问题）
// 格式: kind(u8) + 可选字段
//   TYPE_ARRAY: element_type
//   TYPE_DICT: key_type, value_type
//   TYPE_PTR_GENERIC: element_type
//   TYPE_FUNCTION: return_type, param_count(u16), param_types[]
//   TYPE_STRUCT/TYPE_FACE/TYPE_CSTRUCT/TYPE_CLIB/TYPE_CFUNC: struct_name
//   TYPE_GENERIC_PARAM: type_param_name, constraint_name
//   其他基本类型: 无额外字段
static void sym_cache_write_type_info(FILE* f, TypeInfo* ti) {
    if (!ti) {
        uint8_t none = 0xFF;  // NULL 标记
        fwrite(&none, 1, 1, f);
        return;
    }
    uint8_t kind = (uint8_t)ti->kind;
    fwrite(&kind, 1, 1, f);
    uint8_t nullable = (uint8_t)(ti->nullable ? 1 : 0);
    fwrite(&nullable, 1, 1, f);
    // ★ 2026-11-27（v46）：frozen 位。`Frozen[Array[int]]` 与 `Array[int]` 的 kind 相同，
    //   只有这一位能区分 ⇒ 必须序列化（跨模块的 `Frozen[...]` 形参/字段靠它保住只读语义）。
    uint8_t frozen = (uint8_t)(ti->frozen ? 1 : 0);
    fwrite(&frozen, 1, 1, f);
    switch (ti->kind) {
        case TYPE_ARRAY:
        case TYPE_PTR_GENERIC:
        case TYPE_THREAD:      // ★ 2026-12-02（v54）：Thread[T] / Channel[T] / Future[T]
        case TYPE_CHANNEL:     //   的 element_type 此前**没序列化** ⇒ 缓存命中后变成裸类型，
        case TYPE_FUTURE:      //   跨模块实参检查整类放行（冷/热编译结果不一致）
            sym_cache_write_type_info(f, ti->element_type);
            break;
        case TYPE_DICT:
            sym_cache_write_type_info(f, ti->key_type);
            sym_cache_write_type_info(f, ti->value_type);
            break;
case TYPE_FUNCTION:
case TYPE_MULTI_RET:
sym_cache_write_type_info(f, ti->return_type);
uint16_t pc = (uint16_t)ti->param_count;
fwrite(&pc, 2, 1, f);
for (int i = 0; i < ti->param_count; i++) {
sym_cache_write_type_info(f, ti->param_types[i]);
}
break;
        case TYPE_STRUCT:
        case TYPE_FACE:
        case TYPE_CSTRUCT:
        case TYPE_CLIB:
        case TYPE_CFUNC:
        // ★ 2026-12-03（v55，压测发现）：**enum 名也要写**。此前 TYPE_ENUM 落进 default
        //   ⇒ 只写 kind/nullable/frozen、**不写 struct_name** ⇒ 缓存命中后是"无名 enum"：
        //   `Array[Msg]` 形参的热路径元素变成无名 ENUM，与载荷 enum 降级出来的
        //   `struct Msg`（实参侧）判不兼容 ⇒ 冷编译通过、热编译报
        //   「期望 Array[int], 实际 Array[struct Msg]」（实测：载荷 enum 数组跨模块）✗
        //   泛型实参（载荷 enum `Res[int]`）沿用同一段读写 ✓
        case TYPE_ENUM:
            sym_cache_write_string(f, ti->struct_name);
            // 泛型参数
            if (ti->generic_count > 0) {
                uint8_t has_ga = 1;
                fwrite(&has_ga, 1, 1, f);
                uint16_t gc = (uint16_t)ti->generic_count;
                fwrite(&gc, 2, 1, f);
                for (int i = 0; i < ti->generic_count; i++) {
                    sym_cache_write_type_info(f, ti->generic_args[i]);
                }
            } else {
                uint8_t has_ga = 0;
                fwrite(&has_ga, 1, 1, f);
            }
            break;
        case TYPE_GENERIC_PARAM:
            sym_cache_write_string(f, ti->type_param_name);
            sym_cache_write_string(f, ti->constraint_name);
            break;
        default:
            break;  // 基本类型无需额外字段
    }
}

// 反序列化 TypeInfo
static TypeInfo* sym_cache_read_type_info(FILE* f) {
    uint8_t kind;
    if (fread(&kind, 1, 1, f) != 1) return NULL;
    if (kind == 0xFF) return NULL;  // NULL 标记

    uint8_t nullable = 0;
    if (fread(&nullable, 1, 1, f) != 1) return NULL;
    // v46（2026-11-27）：frozen 位必须与写端同序
    uint8_t frozen = 0;
    if (fread(&frozen, 1, 1, f) != 1) return NULL;

    TypeInfo* ti = type_new((TypeKind)kind);
    if (!ti) return NULL;
    ti->nullable = nullable ? 1 : 0;
    ti->frozen = frozen ? 1 : 0;
    switch ((TypeKind)kind) {
        case TYPE_ARRAY:
        case TYPE_PTR_GENERIC:
        case TYPE_THREAD:      // v54：与写端同序（Thread[T] / Channel[T] / Future[T]）
        case TYPE_CHANNEL:
        case TYPE_FUTURE: {
            ti->element_type = sym_cache_read_type_info(f);
            break;
        }
        case TYPE_DICT: {
            ti->key_type = sym_cache_read_type_info(f);
            ti->value_type = sym_cache_read_type_info(f);
            break;
        }
case TYPE_FUNCTION:
case TYPE_MULTI_RET: {
ti->return_type = sym_cache_read_type_info(f);
uint16_t pc;
if (fread(&pc, 2, 1, f) != 1) { type_free(ti); return NULL; }
ti->param_count = pc;
if (pc > 0) {
ti->param_types = (TypeInfo**)calloc(pc, sizeof(TypeInfo*));
for (int i = 0; i < pc; i++) {
ti->param_types[i] = sym_cache_read_type_info(f);
}
}
break;
}
        case TYPE_STRUCT:
        case TYPE_FACE:
        case TYPE_CSTRUCT:
        case TYPE_CLIB:
        case TYPE_CFUNC:
        case TYPE_ENUM: {   // v55：与写端同序（enum 名 + 泛型实参）
            ti->struct_name = sym_cache_read_string(f);
            uint8_t has_ga;
            if (fread(&has_ga, 1, 1, f) != 1) break;
            if (has_ga) {
                uint16_t gc;
                if (fread(&gc, 2, 1, f) != 1) break;
                ti->generic_count = gc;
                if (gc > 0) {
                    ti->generic_args = (TypeInfo**)calloc(gc, sizeof(TypeInfo*));
                    for (int i = 0; i < gc; i++) {
                        ti->generic_args[i] = sym_cache_read_type_info(f);
                    }
                }
            }
            break;
        }
        case TYPE_GENERIC_PARAM: {
            ti->type_param_name = sym_cache_read_string(f);
            ti->constraint_name = sym_cache_read_string(f);
            break;
        }
        default:
            break;
    }
    return ti;
}

// （原先这里有一份自己的「文本模式读文件 + 算哈希」实现，2026-09-16 收敛到 serialize.c 的
//   module_source_snapshot_now —— 见 LenoDocsSrc/site/单一事实来源与重复实现收敛.html 的 Phase 3）

static char* sym_cache_path_for(const char* full_path);   // 定义在本文件末尾

// 读 .lenosymc 头：自身源快照 + 编译时闭包快照（LenoCacheDepReader 实现；
// 与写端同为**本机字节序**，见 sym_cache_serialize 的 fwrite）。
// 返回 0=成功（调用方 free），-1=缺失 / 版本或 exe 指纹不符 / 内容损坏
static int sym_cache_read_header_snaps(const char* src_path,
                                       uint64_t* out_self_size, uint64_t* out_self_hash,
                                       LenoCacheSourceSnap** out_deps, int* out_dep_count) {
    *out_deps = NULL;
    *out_dep_count = 0;
    if (!src_path) return -1;
    char* cache_path = sym_cache_path_for(src_path);
    if (!cache_path) return -1;
    FILE* f = NULL;
#ifdef _WIN32
    {
        int wl = MultiByteToWideChar(CP_UTF8, 0, cache_path, -1, NULL, 0);
        if (wl > 0) {
            wchar_t* wp = (wchar_t*)malloc(wl * sizeof(wchar_t));
            if (wp) {
                MultiByteToWideChar(CP_UTF8, 0, cache_path, -1, wp, wl);
                f = _wfopen(wp, L"rb");
                free(wp);
            }
        }
    }
#else
    f = fopen(cache_path, "rb");
#endif
    free(cache_path);
    if (!f) return -1;

    uint32_t magic = 0, version = 0, dep_count = 0;
    uint64_t src_hash = 0, src_size = 0, bin_fp = 0;
    int ok = fread(&magic, 4, 1, f) == 1 && fread(&version, 4, 1, f) == 1 &&
             fread(&src_hash, 8, 1, f) == 1 && fread(&src_size, 8, 1, f) == 1 &&
             fread(&bin_fp, 8, 1, f) == 1;
    if (ok && (magic != LENOSYMC_MAGIC || version != LENOSYMC_VERSION)) ok = 0;
    if (ok) {
        uint64_t cur_fp = cache_runtime_binary_fingerprint();
        if (cur_fp == 0 || cur_fp != bin_fp) ok = 0;
    }
    if (ok) ok = fread(&dep_count, 4, 1, f) == 1;
    if (ok && dep_count > 100000u) ok = 0;   // 损坏的计数：别拿它去 calloc

    LenoCacheSourceSnap* deps = NULL;
    if (ok && dep_count > 0) {
        deps = (LenoCacheSourceSnap*)calloc(dep_count, sizeof(LenoCacheSourceSnap));
        if (!deps) ok = 0;
        for (uint32_t i = 0; ok && i < dep_count; i++) {
            deps[i].path = sym_cache_read_string(f);
            if (!deps[i].path || fread(&deps[i].size, 8, 1, f) != 1 ||
                fread(&deps[i].hash, 8, 1, f) != 1) ok = 0;
        }
    }
    fclose(f);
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

// 序列化 ModuleSymbolTable 到文件
static int sym_cache_serialize(const char* cache_path, ModuleSymbolTable* table,
                               uint64_t src_hash, uint64_t src_size) {
    // §8.112：把「运行中 exe 的指纹」写进 header（符号表里同样烙着 native 签名 / 模块常量等
    // **没有源文件**的编译期输入）。取不到指纹就**不写**这份缓存 —— fail-closed，宁可重扫。
    // （在打开文件**之前**算：失败时不留下半截文件。）
    uint64_t bin_fp = cache_runtime_binary_fingerprint();
    if (bin_fp == 0) return -1;

    // ★ v60（2026-12-05）：依赖段 = 「编译时源码闭包快照」（路径 + 大小 + 哈希）。
    //   为什么不再写「直接依赖的哈希」：旧判定在命中时拿它和依赖**当前**源码比，闭包那一半
    //   又要去读依赖当前的 .lenomc 头 —— 依赖若本轮先被重编译、头已刷新，旧符号表就会被
    //   误判有效（实测：IdeApp 中间加字段后，ui 模块仍用旧字段索引 ⇒ 读新字段拿到 console）。
    //   闭包快照是**本模块扫描那一刻**的事实 ⇒ 与 import 顺序无关。
    //   任一依赖的 .lenosymc 读不到（缺失/版本不符/损坏）⇒ 不写缓存（fail-closed）。
    LenoCacheSourceSnap* deps = NULL;
    int dep_count = 0;
    if (table->dep_count > 0) {
        if (leno_cache_closure_collect((const char* const*)table->dep_paths, table->dep_count,
                                      sym_cache_read_header_snaps, &deps, &dep_count) != 0) {
            return -1;
        }
    }

    // 延迟创建缓存目录：set_cache_dir 只记路径，真到写 .lenosymc 这一刻才建
    module_loader_ensure_cache_dir();
#ifdef _WIN32
    int wl = MultiByteToWideChar(CP_UTF8, 0, cache_path, -1, NULL, 0);
    wchar_t* wp = (wchar_t*)malloc(wl * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, cache_path, -1, wp, wl);
    FILE* f = _wfopen(wp, L"wb");
    free(wp);
#else
    FILE* f = fopen(cache_path, "wb");
#endif
    if (!f) {
        leno_cache_closure_free(deps, dep_count);
        return -1;
    }

    uint32_t magic = LENOSYMC_MAGIC;
    uint32_t version = LENOSYMC_VERSION;
    fwrite(&magic, 4, 1, f);
    fwrite(&version, 4, 1, f);
    fwrite(&src_hash, 8, 1, f);
    fwrite(&src_size, 8, 1, f);
    fwrite(&bin_fp, 8, 1, f);   /* §8.112：运行中 exe 的指纹（见 v26 的说明） */

    // 编译时源码闭包快照（v60）：逐项 = 路径 + 源大小 + 源哈希
    uint32_t dc = (uint32_t)dep_count;
    fwrite(&dc, 4, 1, f);
    for (int i = 0; i < dep_count; i++) {
        sym_cache_write_string(f, deps[i].path);
        fwrite(&deps[i].size, 8, 1, f);
        fwrite(&deps[i].hash, 8, 1, f);
    }
    leno_cache_closure_free(deps, dep_count);



    // funcs
    uint32_t fc = (uint32_t)table->func_count;
    fwrite(&fc, 4, 1, f);
    for (uint32_t i = 0; i < fc; i++) {
sym_cache_write_string(f, table->funcs[i].name);
uint8_t rt = (uint8_t)table->funcs[i].return_type;
fwrite(&rt, 1, 1, f);
sym_cache_write_type_info(f, table->funcs[i].return_type_info);
sym_cache_write_string(f, table->funcs[i].return_struct_name);
uint32_t tpc = (uint32_t)table->funcs[i].type_param_count;
fwrite(&tpc, 4, 1, f);
// v31: 泛型类型形参**名**（此前只有数量 ⇒ 跨模块调用点无法把返回类型 `Pair[K, V]` 里的
//      占位符按名换成 [string, int]，`string k = p.getKey()` 会编不过）
uint8_t has_tpn = (tpc > 0 && table->funcs[i].type_param_names) ? 1 : 0;
fwrite(&has_tpn, 1, 1, f);
if (has_tpn) {
for (uint32_t k = 0; k < tpc; k++) {
sym_cache_write_string(f, table->funcs[i].type_param_names[k]);
}
}
sym_cache_write_string(f, table->funcs[i].param_text);
// v11: 序列化参数默认值信息
uint32_t pc = (uint32_t)table->funcs[i].param_count;
fwrite(&pc, 4, 1, f);
uint32_t dc = (uint32_t)table->funcs[i].default_count;
fwrite(&dc, 4, 1, f);
for (uint32_t k = 0; k < pc; k++) {
uint8_t has_default = table->funcs[i].param_default_texts && table->funcs[i].param_default_texts[k] ? 1 : 0;
fwrite(&has_default, 1, 1, f);
if (has_default) {
sym_cache_write_string(f, table->funcs[i].param_default_texts[k]);
}
}
// ⑱ 转正（v29）：参数类型 + 聚合类型参数名
uint8_t has_fpt = table->funcs[i].param_types ? 1 : 0;
fwrite(&has_fpt, 1, 1, f);
if (has_fpt) {
for (uint32_t k = 0; k < pc; k++) {
uint8_t pt = (uint8_t)table->funcs[i].param_types[k];
fwrite(&pt, 1, 1, f);
}
}
uint8_t has_fpsn = table->funcs[i].param_struct_names ? 1 : 0;
fwrite(&has_fpsn, 1, 1, f);
if (has_fpsn) {
for (uint32_t k = 0; k < pc; k++) {
sym_cache_write_string(f, table->funcs[i].param_struct_names[k]);
}
}
// v14: async 标记（C2）—— 少了它，缓存命中时 `export async func` 会被当成普通函数，
// 跨模块调用退回同步执行（返回值不是 Future）
uint8_t fa = (uint8_t)table->funcs[i].is_async;
fwrite(&fa, 1, 1, f);
// v39: @optkeys 注解（逗号分隔；NULL = 没声明）—— 跨模块的选项键检查靠它
sym_cache_write_string(f, table->funcs[i].optkeys);
// v51（2026-12-02，M15）：**完整**参数类型（每个槽位一个 type_info；NULL 写 0xFF）
//   为什么必须有：`param_types`(Kind) + `param_struct_names` 表达不了元素类型 ——
//   `Array[SongRow]` 只剩裸 `Array` ⇒ 跨模块调用点整类跳过 ⇒
//   `Array[Array[string]]` 传 `Array[SongRow]` 形参编译全绿、运行期才炸 ✗
uint8_t has_pin = (table->funcs[i].param_type_infos && pc > 0) ? 1 : 0;
fwrite(&has_pin, 1, 1, f);
if (has_pin) {
for (uint32_t k = 0; k < pc; k++) {
sym_cache_write_type_info(f, table->funcs[i].param_type_infos[k]);
}
}
// v56（2026-12-03）：泛型约束名（逐位；NULL 写空串）—— 跨模块 `show[T: Named]` 的
//   调用点要靠它校验类型实参是否实现该 face（此前函数侧没存约束 ⇒ 静默放过）
for (uint32_t k = 0; k < tpc; k++) {
sym_cache_write_string(f, table->funcs[i].type_param_constraints
                          ? table->funcs[i].type_param_constraints[k] : NULL);
}
}

    // structs
    uint32_t sc = (uint32_t)table->struct_count;
    fwrite(&sc, 4, 1, f);
    for (uint32_t i = 0; i < sc; i++) {
        ModuleStructSymbol* ss = &table->structs[i];
        sym_cache_write_string(f, ss->name);
        uint32_t flc = (uint32_t)ss->field_count;
        fwrite(&flc, 4, 1, f);
        for (uint32_t j = 0; j < flc; j++) {
            sym_cache_write_string(f, ss->fields[j].name);
            uint8_t ft = (uint8_t)ss->fields[j].type;
            fwrite(&ft, 1, 1, f);
            uint8_t et = (uint8_t)ss->fields[j].element_type;
            fwrite(&et, 1, 1, f);
            uint8_t nl = (uint8_t)(ss->fields[j].nullable ? 1 : 0);
            fwrite(&nl, 1, 1, f);
            sym_cache_write_string(f, ss->fields[j].struct_name);
            sym_cache_write_string(f, ss->fields[j].element_struct_name);
            // v15: 序列化字段行号
            uint32_t fl = (uint32_t)ss->fields[j].line;
            fwrite(&fl, 4, 1, f);
            // v59: cstruct 数组字段维度（跨模块下标必需）
            uint32_t fad = (uint32_t)ss->fields[j].array_dim;
            fwrite(&fad, 4, 1, f);
            // v18: 序列化完整类型信息（支持嵌套泛型）
            // v32: pri 私有位（丢了就等于全部公有 ✗）
        uint8_t fp = (uint8_t)(ss->fields[j].is_private ? 1 : 0);
        fwrite(&fp, 1, 1, f);
        sym_cache_write_type_info(f, ss->fields[j].type_info);
        }
        uint32_t mc = (uint32_t)ss->method_count;
        fwrite(&mc, 4, 1, f);
        for (uint32_t j = 0; j < mc; j++) {
            ModuleStructMethod* sm = &ss->methods[j];
            sym_cache_write_string(f, sm->name);
            uint8_t rt = (uint8_t)sm->return_type;
            fwrite(&rt, 1, 1, f);
            sym_cache_write_type_info(f, sm->return_type_info);
            sym_cache_write_string(f, sm->return_struct_name);
            sym_cache_write_string(f, sm->return_type_param_name);
            uint32_t rgc = (uint32_t)sm->return_generic_count;
            fwrite(&rgc, 4, 1, f);
            for (uint32_t k = 0; k < rgc; k++) {
                sym_cache_write_string(f, sm->return_generic_param_names[k]);
            }
            uint32_t pc = (uint32_t)sm->param_count;
            fwrite(&pc, 4, 1, f);
            for (uint32_t k = 0; k < pc; k++) {
                uint8_t pt = (uint8_t)sm->param_types[k];
                fwrite(&pt, 1, 1, f);
            }
            // param_generic_names
            uint8_t has_pgn = sm->param_generic_names ? 1 : 0;
            fwrite(&has_pgn, 1, 1, f);
            if (has_pgn) {
                for (uint32_t k = 0; k < pc; k++) {
                    sym_cache_write_string(f, sm->param_generic_names[k]);
                }
            }
            // param_struct_names（v27/⑯）：聚合类型参数名（struct/face/cstruct/clib）
            uint8_t has_psn = sm->param_struct_names ? 1 : 0;
            fwrite(&has_psn, 1, 1, f);
            if (has_psn) {
                for (uint32_t k = 0; k < pc; k++) {
                    sym_cache_write_string(f, sm->param_struct_names[k]);
                }
            }
            // v36: 默认参数（default_count + 每个参数的默认值文本；与 ModuleFuncSymbol 同口径）
            uint32_t mdc = (uint32_t)sm->default_count;
            fwrite(&mdc, 4, 1, f);
            for (uint32_t k = 0; k < pc; k++) {
                sym_cache_write_string(f, (sm->param_default_texts && k < (uint32_t)sm->param_count)
                                              ? sm->param_default_texts[k] : NULL);
            }
            // v15: 序列化方法行号
            uint32_t ml = (uint32_t)sm->line;
            fwrite(&ml, 4, 1, f);
            // v14: async 方法标记（C2）
            uint8_t ma = (uint8_t)sm->is_async;
            fwrite(&ma, 1, 1, f);
            // v32: pri 私有位（同字段侧 ✓）
            uint8_t mpri = (uint8_t)(sm->is_private ? 1 : 0);
            fwrite(&mpri, 1, 1, f);
            // v45: mut 位（"会改结构"，WARN_ITER_MUTATE 跨模块要用）
            uint8_t mmut = (uint8_t)(sm->is_mut ? 1 : 0);
            fwrite(&mmut, 1, 1, f);
            // v38: 参数列表文本（悬停/参数提示用；方法段**末尾**，与 read 端同序 ✓）
            sym_cache_write_string(f, sm->param_text);
            // v52（2026-12-02，M15 第二段）：**完整**参数类型（逐参 type_info，NULL 写 0xFF）
            //   方法侧与模块函数同因：`func load(Array[SongRow] jobs)` 跨模块只剩裸 `Array`
            //   ⇒ 传 `Array[Array[string]]` 能编过、进方法访问字段才炸 ✗
            uint8_t has_mpin = (sm->param_type_infos && pc > 0) ? 1 : 0;
            fwrite(&has_mpin, 1, 1, f);
            if (has_mpin) {
                for (uint32_t k = 0; k < pc; k++) {
                    sym_cache_write_type_info(f, sm->param_type_infos[k]);
                }
            }
            // v55（2026-12-02）：方法**自己的**类型形参名（声明顺序）——
            //   跨模块 `u.idf[SongRow](...)` 要靠它把显式实参按名代入形参里的 `U`。
            uint32_t mtpc = (uint32_t)sm->type_param_count;
            fwrite(&mtpc, 4, 1, f);
            for (uint32_t k = 0; k < mtpc; k++) {
                sym_cache_write_string(f, sm->type_param_names ? sm->type_param_names[k] : NULL);
            }
            // v58：方法自己的类型形参约束（与 type_param_names 按下标对齐；空串 = 无约束）
            for (uint32_t k = 0; k < mtpc; k++) {
                if (sm->type_param_constraints && sm->type_param_constraints[k]) {
                    sym_cache_write_string(f, sm->type_param_constraints[k]);
                } else {
                    sym_cache_write_string(f, "");
                }
            }
        }
        uint8_t is_cs = (uint8_t)ss->is_cstruct;
        fwrite(&is_cs, 1, 1, f);
        uint32_t ic = (uint32_t)ss->impl_count;
        fwrite(&ic, 4, 1, f);
        for (uint32_t j = 0; j < ic; j++) {
            sym_cache_write_string(f, ss->impl_names[j]);
        }
        uint32_t tpc = (uint32_t)ss->type_param_count;
        fwrite(&tpc, 4, 1, f);
        for (uint32_t j = 0; j < tpc; j++) {
            sym_cache_write_string(f, ss->type_param_names[j]);
        }
        // ★ v43：泛型约束名（与 type_param_names 按下标对齐；空串 = 无约束）——
        //   跨模块 `new m.Box[int]` 要按它校验 `struct Box[T: Face]` ✓
        for (uint32_t j = 0; j < tpc; j++) {
            if (ss->type_param_constraints && ss->type_param_constraints[j]) {
                sym_cache_write_string(f, ss->type_param_constraints[j]);
            } else {
                sym_cache_write_string(f, "");
            }
        }
        // 关联常量
        uint32_t cc = (uint32_t)ss->const_count;
        fwrite(&cc, 4, 1, f);
        for (uint32_t j = 0; j < cc; j++) {
            sym_cache_write_string(f, ss->const_names[j]);
            // 写入常量值字符串（可能为 NULL）
            if (ss->const_value_strs && ss->const_value_strs[j]) {
                sym_cache_write_string(f, ss->const_value_strs[j]);
            } else {
                sym_cache_write_string(f, "");
            }
        }
        // v15: 序列化 struct 定义行号
        uint32_t sdl = (uint32_t)ss->def_line;
        fwrite(&sdl, 4, 1, f);
        // v47（2026-11-28）: struct 可见性（export / use 再导出）
        uint8_t is_exp = (uint8_t)ss->is_exported;
        fwrite(&is_exp, 1, 1, f);
    }

    // 跨模块 extend 登记（2026-11-02，LENOSYMC_VERSION v40）
    //   ⚠ 不序列化就会"第一次编译有、第二次（缓存命中）没有"—— 扩展方法时有时无，
    //     是最难查的一类 ✗
    uint32_t exc = (uint32_t)table->extend_count;
    fwrite(&exc, 4, 1, f);
    for (uint32_t i = 0; i < exc; i++) {
        ModuleExtendSymbol* ex = &table->extends[i];
        sym_cache_write_string(f, ex->module_name);
        sym_cache_write_string(f, ex->type_name);
        uint32_t emc = (uint32_t)ex->method_count;
        fwrite(&emc, 4, 1, f);
        for (uint32_t j = 0; j < emc; j++) {
            ModuleStructMethod* m = &ex->methods[j];
            sym_cache_write_string(f, m->name);
            sym_cache_write_string(f, m->return_struct_name);
            uint8_t rt = (uint8_t)m->return_type;
            uint8_t priv = (uint8_t)(m->is_private ? 1 : 0);
            uint8_t asy = (uint8_t)(m->is_async ? 1 : 0);
            uint8_t pc = (uint8_t)(m->param_count > 255 ? 255 : m->param_count);
            fwrite(&rt, 1, 1, f);
            fwrite(&priv, 1, 1, f);
            fwrite(&asy, 1, 1, f);
            fwrite(&pc, 1, 1, f);
            for (uint8_t k = 0; k < pc; k++) {
                uint8_t pt = (uint8_t)((m->param_types && m->param_types[k]) ? (uint8_t)m->param_types[k] : (uint8_t)TYPE_ANY);
                fwrite(&pt, 1, 1, f);
            }
            // v42：聚合类型参数名（同 struct 方法段：has_psn + 每参数名）
            uint8_t has_psn = m->param_struct_names ? 1 : 0;
            fwrite(&has_psn, 1, 1, f);
            if (has_psn) {
                for (uint8_t k = 0; k < pc; k++) {
                    sym_cache_write_string(f, m->param_struct_names ? m->param_struct_names[k] : NULL);
                }
            }
            // v41：默认参数（同 struct 方法段的口径：个数 + 逐参文本，NULL 表示该参无默认值）
            uint32_t mdc = (uint32_t)m->default_count;
            fwrite(&mdc, 4, 1, f);
            for (uint8_t k = 0; k < pc; k++) {
                sym_cache_write_string(f, m->param_default_texts ? m->param_default_texts[k] : NULL);
            }
            int32_t ln = (int32_t)m->line;
            fwrite(&ln, 4, 1, f);
            // v52（M15 第二段）：完整参数类型 —— extend 方法目前不填（add_extend 用
            //   calloc ⇒ NULL），但仍写这一位：以后填上时不必再升版本，也不会出现
            //   "第一次编译有、缓存命中没有"（按 v40 的老教训）。
            uint8_t has_epin = (m->param_type_infos && pc > 0) ? 1 : 0;
            fwrite(&has_epin, 1, 1, f);
            if (has_epin) {
                for (uint8_t k = 0; k < pc; k++) {
                    sym_cache_write_type_info(f, m->param_type_infos[k]);
                }
            }
            // v55：扩展方法自己的类型形参名（顺序与 read 端一致）
            uint32_t etpc = (uint32_t)m->type_param_count;
            fwrite(&etpc, 4, 1, f);
            for (uint32_t k = 0; k < etpc; k++) {
                sym_cache_write_string(f, m->type_param_names ? m->type_param_names[k] : NULL);
            }
            // v58：扩展方法的类型形参约束（与 type_param_names 按下标对齐）
            for (uint32_t k = 0; k < etpc; k++) {
                if (m->type_param_constraints && m->type_param_constraints[k]) {
                    sym_cache_write_string(f, m->type_param_constraints[k]);
                } else {
                    sym_cache_write_string(f, "");
                }
            }
        }
    }

    // enums
    uint32_t ec = (uint32_t)table->enum_count;
    fwrite(&ec, 4, 1, f);
    for (uint32_t i = 0; i < ec; i++) {
        sym_cache_write_string(f, table->enums[i].name);
        // ★ 2026-11-28（LENOSYMC v49）：enum 可见性 is_exported（跨模块导出校验）
        uint8_t exp = (uint8_t)(table->enums[i].is_exported ? 1 : 0);
        fwrite(&exp, 1, 1, f);
        uint32_t emc = (uint32_t)table->enums[i].member_count;
        fwrite(&emc, 4, 1, f);
        for (uint32_t j = 0; j < emc; j++) {
            sym_cache_write_string(f, table->enums[i].member_names[j]);
            int64_t mv = table->enums[i].member_values[j];
            fwrite(&mv, 8, 1, f);
            // ★ 2026-11-10（P4 enum 载荷，LENOSYMC v44）：每个成员后面追加
            //   u16 参数个数 + 逐参 type_info。纯 int 枚举写 0（多 2 字节/成员）。
            //   ⚠ 读取侧（sym_cache_read…）必须严格同序。
            uint16_t pc = (uint16_t)(table->enums[i].member_param_counts
                                         ? table->enums[i].member_param_counts[j] : 0);
            fwrite(&pc, 2, 1, f);
            for (uint16_t k = 0; k < pc; k++) {
                TypeInfo* pt = (table->enums[i].member_param_types &&
                                table->enums[i].member_param_types[j])
                                   ? table->enums[i].member_param_types[j][k] : NULL;
                sym_cache_write_type_info(f, pt);
            }
        }
    }

    // faces
    uint32_t fac = (uint32_t)table->face_count;
    fwrite(&fac, 4, 1, f);
    for (uint32_t i = 0; i < fac; i++) {
        sym_cache_write_string(f, table->faces[i].name);
        // ★ 2026-11-28（LENOSYMC v50）：face 可见性 is_exported（跨模块导出校验）
        uint8_t fexp = (uint8_t)(table->faces[i].is_exported ? 1 : 0);
        fwrite(&fexp, 1, 1, f);
        uint32_t fmc = (uint32_t)table->faces[i].method_count;
        fwrite(&fmc, 4, 1, f);
        for (uint32_t j = 0; j < fmc; j++) {
            sym_cache_write_string(f, table->faces[i].methods[j].name);
            uint8_t rt = (uint8_t)table->faces[i].methods[j].return_type;
            fwrite(&rt, 1, 1, f);
            sym_cache_write_string(f, table->faces[i].methods[j].return_struct_name);
            uint32_t pc = (uint32_t)table->faces[i].methods[j].param_count;
            fwrite(&pc, 4, 1, f);
            // ⑰-2（v28）：参数类型 + 聚合类型参数名（此前 face 方法只有 param_count）
            uint8_t has_fpt = table->faces[i].methods[j].param_types ? 1 : 0;
            fwrite(&has_fpt, 1, 1, f);
            if (has_fpt) {
                for (uint32_t k = 0; k < pc; k++) {
                    uint8_t pt = (uint8_t)table->faces[i].methods[j].param_types[k];
                    fwrite(&pt, 1, 1, f);
                }
            }
            uint8_t has_fpsn = table->faces[i].methods[j].param_struct_names ? 1 : 0;
            fwrite(&has_fpsn, 1, 1, f);
            if (has_fpsn) {
                for (uint32_t k = 0; k < pc; k++) {
                    sym_cache_write_string(f, table->faces[i].methods[j].param_struct_names[k]);
                }
            }
            // v53（2026-12-02，M15 第三段）：**完整**参数类型（逐参 type_info，NULL 写 0xFF）
            //   `face Loader { func load(Array[SongRow] jobs) }` 的跨模块调用点同款：
            //   只有 Kind + 聚合名 ⇒ 元素类型判不了 ⇒ 整类跳过 ✗
            uint8_t has_fpin = (table->faces[i].methods[j].param_type_infos && pc > 0) ? 1 : 0;
            fwrite(&has_fpin, 1, 1, f);
            if (has_fpin) {
                for (uint32_t k = 0; k < pc; k++) {
                    sym_cache_write_type_info(f, table->faces[i].methods[j].param_type_infos[k]);
                }
            }
        }
        uint32_t tpc = (uint32_t)table->faces[i].type_param_count;
        fwrite(&tpc, 4, 1, f);
    }

    // vars
    uint32_t vc = (uint32_t)table->var_count;
    fwrite(&vc, 4, 1, f);
    for (uint32_t i = 0; i < vc; i++) {
        sym_cache_write_string(f, table->vars[i].name);
        uint8_t vt = (uint8_t)table->vars[i].type;
        fwrite(&vt, 1, 1, f);
        sym_cache_write_string(f, table->vars[i].struct_name);
        // v18: 序列化完整类型信息（支持 Array[int] 等泛型变量）
        sym_cache_write_type_info(f, table->vars[i].type_info);
        // v19: 序列化 is_const 标志
        uint8_t ic = (uint8_t)(table->vars[i].is_const ? 1 : 0);
        fwrite(&ic, 1, 1, f);
    }

    // aliases
    uint32_t ac = (uint32_t)table->alias_count;
    fwrite(&ac, 4, 1, f);
    for (uint32_t i = 0; i < ac; i++) {
        sym_cache_write_string(f, table->aliases[i].name);
        sym_cache_write_type_info(f, table->aliases[i].type_info);
        // v60：别名的泛型形参名（`alias Stack[T] = ct.Stack[T]` 的 "T"）
        uint32_t atp = (uint32_t)table->aliases[i].type_param_count;
        fwrite(&atp, 4, 1, f);
        for (uint32_t ti = 0; ti < atp; ti++) {
            sym_cache_write_string(f, table->aliases[i].type_params ? table->aliases[i].type_params[ti] : NULL);
        }
        // ★ v48：别名的跨模块可见性（export / use 再导出 = 1，私有 = 0）
        uint8_t aex = (uint8_t)(table->aliases[i].is_exported ? 1 : 0);
        fwrite(&aex, 1, 1, f);
    }

    // clibs
    uint32_t cc = (uint32_t)table->clib_count;
    fwrite(&cc, 4, 1, f);
    for (uint32_t i = 0; i < cc; i++) {
        sym_cache_write_string(f, table->clibs[i].name);
        uint32_t cfc = (uint32_t)table->clibs[i].func_count;
        fwrite(&cfc, 4, 1, f);
        for (uint32_t j = 0; j < cfc; j++) {
            ModuleClibFuncSymbol* cf = &table->clibs[i].funcs[j];
            sym_cache_write_string(f, cf->name);
            uint8_t rt = (uint8_t)cf->return_type;
            fwrite(&rt, 1, 1, f);
            // return_element_type (Ptr[T] 中的 T，TYPE_PTR 表示无)
            uint8_t ret_et = (uint8_t)cf->return_element_type;
            fwrite(&ret_et, 1, 1, f);
            sym_cache_write_string(f, cf->return_struct_name);
            uint32_t pc = (uint32_t)cf->param_count;
            fwrite(&pc, 4, 1, f);
            for (uint32_t k = 0; k < pc; k++) {
                uint8_t pt = (uint8_t)cf->param_types[k];
                fwrite(&pt, 1, 1, f);
            }
            // param_element_types
            if (cf->param_element_types && pc > 0) {
                uint8_t has_pet = 1;
                fwrite(&has_pet, 1, 1, f);
                for (uint32_t k = 0; k < pc; k++) {
                    uint8_t pet = (uint8_t)cf->param_element_types[k];
                    fwrite(&pet, 1, 1, f);
                }
            } else {
                uint8_t has_pet = 0;
                fwrite(&has_pet, 1, 1, f);
            }
            // param_struct_names
            uint8_t has_psn = cf->param_struct_names ? 1 : 0;
            fwrite(&has_psn, 1, 1, f);
            if (has_psn) {
                for (uint32_t k = 0; k < pc; k++) {
                    sym_cache_write_string(f, cf->param_struct_names[k]);
                }
            }
        }
    }

    // cfuncs
    uint32_t cfc_count = (uint32_t)table->cfunc_count;
    fwrite(&cfc_count, 4, 1, f);
    for (uint32_t i = 0; i < cfc_count; i++) {
        ModuleCfuncSymbol* cf = &table->cfuncs[i];
        sym_cache_write_string(f, cf->name);
        uint32_t pc = (uint32_t)cf->param_count;
        fwrite(&pc, 4, 1, f);
        // param_types
        if (cf->param_types && pc > 0) {
            uint8_t has_pt = 1;
            fwrite(&has_pt, 1, 1, f);
            for (uint32_t k = 0; k < pc; k++) {
                uint8_t pt = (uint8_t)cf->param_types[k];
                fwrite(&pt, 1, 1, f);
            }
        } else {
            uint8_t has_pt = 0;
            fwrite(&has_pt, 1, 1, f);
        }
        // param_element_types
        if (cf->param_element_types && pc > 0) {
            uint8_t has_pet = 1;
            fwrite(&has_pet, 1, 1, f);
            for (uint32_t k = 0; k < pc; k++) {
                uint8_t pet = (uint8_t)cf->param_element_types[k];
                fwrite(&pet, 1, 1, f);
            }
        } else {
            uint8_t has_pet = 0;
            fwrite(&has_pet, 1, 1, f);
        }
        // param_struct_names
        uint8_t has_psn = cf->param_struct_names ? 1 : 0;
        fwrite(&has_psn, 1, 1, f);
        if (has_psn) {
            for (uint32_t k = 0; k < pc; k++) {
                sym_cache_write_string(f, cf->param_struct_names[k]);
            }
        }
        // param_names
        uint8_t has_pn = cf->param_names ? 1 : 0;
        fwrite(&has_pn, 1, 1, f);
        if (has_pn) {
            for (uint32_t k = 0; k < pc; k++) {
                sym_cache_write_string(f, cf->param_names[k]);
            }
        }
        // return_type
        uint8_t rt = (uint8_t)cf->return_type;
        fwrite(&rt, 1, 1, f);
        // return_element_type
        uint8_t ret_et = (uint8_t)cf->return_element_type;
        fwrite(&ret_et, 1, 1, f);
        // return_struct_name
        sym_cache_write_string(f, cf->return_struct_name);
    }

    fclose(f);
    return 0;
}

// 反序列化 ModuleSymbolTable 从缓存文件
// 返回 0=成功, -1=失败（缓存不存在/失效/损坏）
static int sym_cache_deserialize(const char* cache_path, ModuleSymbolTable* table,
                                  const char* full_path) {
#ifdef _WIN32
    int wl = MultiByteToWideChar(CP_UTF8, 0, cache_path, -1, NULL, 0);
    if (wl <= 0) return -1;
    wchar_t* wp = (wchar_t*)malloc(wl * sizeof(wchar_t));
    if (!wp) return -1;
    MultiByteToWideChar(CP_UTF8, 0, cache_path, -1, wp, wl);
    FILE* f = _wfopen(wp, L"rb");
    free(wp);
#else
    FILE* f = fopen(cache_path, "rb");
#endif
    if (!f) return -1;

    uint32_t magic, version;
    uint64_t src_hash, src_size, bin_fp;
    if (fread(&magic, 4, 1, f) != 1 || fread(&version, 4, 1, f) != 1 ||
        fread(&src_hash, 8, 1, f) != 1 || fread(&src_size, 8, 1, f) != 1 ||
        fread(&bin_fp, 8, 1, f) != 1) {
        fclose(f); return -1;
    }
    if (magic != LENOSYMC_MAGIC || version != LENOSYMC_VERSION) {
        fclose(f); return -1;
    }
    // §8.112：exe 指纹不符（或当前取不到）一律判失效 —— fail-closed，交调用方重扫
    {
        uint64_t cur_fp = cache_runtime_binary_fingerprint();
        if (cur_fp == 0 || cur_fp != bin_fp) { fclose(f); return -1; }
    }

    // 失效判定：先比对文件大小（O(1) stat），再比对内容哈希
    // Windows 上使用 _wstat 处理 UTF-8 中文路径
#ifdef _WIN32
    struct _stat st;
    {
        wchar_t* wp = utf8_to_utf16(full_path);
        if (!wp) { fclose(f); return -1; }
        int ret = _wstat(wp, &st);
        free(wp);
        if (ret != 0) { fclose(f); return -1; }
    }
#else
    struct stat st;
    if (stat(full_path, &st) != 0) { fclose(f); return -1; }
#endif
    if ((uint64_t)st.st_size != src_size) { fclose(f); return -1; }
    // 读源文件算哈希（文本模式，与 module_loader.c 的 read_file 一致）
#ifdef _WIN32
    {
        wchar_t* wp2 = utf8_to_utf16(full_path);
        if (!wp2) { fclose(f); return -1; }
        FILE* sf = _wfopen(wp2, L"r");
        free(wp2);
        if (!sf) { fclose(f); return -1; }
        fseek(sf, 0, SEEK_END); long sz = ftell(sf); fseek(sf, 0, SEEK_SET);
        char* src = (char*)malloc(sz + 1);
        if (!src) { fclose(sf); fclose(f); return -1; }
        size_t rd = fread(src, 1, sz, sf); src[rd] = '\0'; fclose(sf);
        uint64_t cur_hash = serialize_source_hash(src, strlen(src));
        free(src);
        if (cur_hash != src_hash) { fclose(f); return -1; }
    }
#else
    {
        FILE* sf = fopen(full_path, "r");
        if (!sf) { fclose(f); return -1; }
        fseek(sf, 0, SEEK_END); long sz = ftell(sf); fseek(sf, 0, SEEK_SET);
        char* src = (char*)malloc(sz + 1);
        if (!src) { fclose(sf); fclose(f); return -1; }
        size_t rd = fread(src, 1, sz, sf); src[rd] = '\0'; fclose(sf);
        uint64_t cur_hash = serialize_source_hash(src, strlen(src));
        free(src);
        if (cur_hash != src_hash) { fclose(f); return -1; }
    }
#endif

    // 编译时源码闭包快照（v60）：逐项 = 路径 + 源大小 + 源哈希，与**当前源码**比对。
    //   ★ 不再「读依赖当前的 .lenomc 头 + 依赖当前源码」那套：依赖可能在本轮先被重编译、
    //     缓存头已刷新 ⇒ 旧符号表（旧 struct 字段表）会被误判有效 ⇒ 编译期字段索引与运行期
    //     布局错位（实测 IdeApp 加字段后读新字段拿到 console）。闭包快照是扫描那一刻的事实。
    uint32_t dc;
    if (fread(&dc, 4, 1, f) != 1) { fclose(f); return -1; }
    if (dc > 100000u) { fclose(f); return -1; }   // 损坏的计数：别拿它去 calloc
    LenoCacheSourceSnap* snaps = NULL;
    if (dc > 0) {
        snaps = (LenoCacheSourceSnap*)calloc(dc, sizeof(LenoCacheSourceSnap));
        if (!snaps) { fclose(f); return -1; }
        for (uint32_t i = 0; i < dc; i++) {
            snaps[i].path = sym_cache_read_string(f);
            if (!snaps[i].path || fread(&snaps[i].size, 8, 1, f) != 1 ||
                fread(&snaps[i].hash, 8, 1, f) != 1) {
                leno_cache_closure_free(snaps, (int)dc);
                fclose(f);
                return -1;
            }
        }
    }
    int deps_ok = (dc == 0) || leno_cache_closure_valid(snaps, (int)dc);
    if (deps_ok) {
        // 记录依赖路径到 table（供上层传递依赖收集使用）
        for (uint32_t i = 0; i < dc; i++) module_symbol_table_add_dep(table, snaps[i].path);
    }
    leno_cache_closure_free(snaps, (int)dc);
    if (!deps_ok) { fclose(f); return -1; }

    // 验证通过，开始反序列化符号表

    // v33: 导出名清单（收敛 S10）—— 顺序必须与写端一致 ✓：依赖块 → 导出名 → funcs
    //   失败中途返回 -1 ⇒ 调用方走正常扫描；已读进来的名字由 sym_table_clear_symbols 释放 ✓


    // funcs
    uint32_t fc;
    if (fread(&fc, 4, 1, f) != 1) { fclose(f); return -1; }
    table->func_count = 0; table->func_capacity = fc > 0 ? fc : 0;
    table->funcs = fc > 0 ? (ModuleFuncSymbol*)calloc(fc, sizeof(ModuleFuncSymbol)) : NULL;
    for (uint32_t i = 0; i < fc; i++) {
    table->funcs[i].name = sym_cache_read_string(f);
    uint8_t rt; if (fread(&rt, 1, 1, f) != 1) goto fail;
    table->funcs[i].return_type = (TypeKind)rt;
    table->funcs[i].return_type_info = sym_cache_read_type_info(f);
    table->funcs[i].return_struct_name = sym_cache_read_string(f);
    uint32_t tpc; if (fread(&tpc, 4, 1, f) != 1) goto fail;
    table->funcs[i].type_param_count = (int)tpc;
    // v31: 泛型类型形参名
    uint8_t has_tpn2; if (fread(&has_tpn2, 1, 1, f) != 1) goto fail;
    if (has_tpn2 && tpc > 0) {
    table->funcs[i].type_param_names = (char**)calloc(tpc, sizeof(char*));
    for (uint32_t k = 0; k < tpc; k++) {
    table->funcs[i].type_param_names[k] = sym_cache_read_string(f);
    }
    }
    table->funcs[i].param_text = sym_cache_read_string(f);
    // v11: 反序列化参数默认值信息
    uint32_t pc2; if (fread(&pc2, 4, 1, f) != 1) goto fail;
    table->funcs[i].param_count = (int)pc2;
    uint32_t dc2; if (fread(&dc2, 4, 1, f) != 1) goto fail;
    table->funcs[i].default_count = (int)dc2;
    table->funcs[i].param_default_texts = NULL;
    if (pc2 > 0) {
    table->funcs[i].param_default_texts = (char**)calloc(pc2, sizeof(char*));
    for (uint32_t k = 0; k < pc2; k++) {
    uint8_t has_default; if (fread(&has_default, 1, 1, f) != 1) goto fail;
    if (has_default) {
    table->funcs[i].param_default_texts[k] = sym_cache_read_string(f);
    }
    }
    }
    // ⑱ 转正（v29）：参数类型 + 聚合类型参数名
    uint8_t has_fpt2; if (fread(&has_fpt2, 1, 1, f) != 1) goto fail;
    if (has_fpt2 && pc2 > 0) {
    table->funcs[i].param_types = (TypeKind*)calloc(pc2, sizeof(TypeKind));
    for (uint32_t k = 0; k < pc2; k++) {
    uint8_t pt; if (fread(&pt, 1, 1, f) != 1) goto fail;
    table->funcs[i].param_types[k] = (TypeKind)pt;
    }
    }
    uint8_t has_fpsn2; if (fread(&has_fpsn2, 1, 1, f) != 1) goto fail;
    if (has_fpsn2 && pc2 > 0) {
    table->funcs[i].param_struct_names = (char**)calloc(pc2, sizeof(char*));
    for (uint32_t k = 0; k < pc2; k++) {
    table->funcs[i].param_struct_names[k] = sym_cache_read_string(f);
    }
    }
    // v14: async 标记（C2）
    uint8_t fa2; if (fread(&fa2, 1, 1, f) != 1) goto fail;
    table->funcs[i].is_async = fa2;
    // v39: @optkeys 注解
    table->funcs[i].optkeys = sym_cache_read_string(f);
    // v51（M15）：完整参数类型 —— 顺序必须与写端一致（optkeys 之后）
    {
    uint8_t has_pin2; if (fread(&has_pin2, 1, 1, f) != 1) goto fail;
    if (has_pin2 && pc2 > 0) {
    table->funcs[i].param_type_infos = (TypeInfo**)calloc(pc2, sizeof(TypeInfo*));
    for (uint32_t k = 0; k < pc2; k++) {
    table->funcs[i].param_type_infos[k] = sym_cache_read_type_info(f);
    }
    }
    }
    // v56：泛型约束名（空串 = 无约束）—— 与写端顺序一致（param_type_infos 之后）
    table->funcs[i].type_param_constraints = tpc > 0 ? (char**)calloc(tpc, sizeof(char*)) : NULL;
    for (uint32_t k = 0; k < tpc; k++) {
    char* cons = sym_cache_read_string(f);
    if (cons && cons[0] != '\0') {
    if (table->funcs[i].type_param_constraints) table->funcs[i].type_param_constraints[k] = cons;
    else free(cons);
    } else if (cons) {
    free(cons);
    }
    }
    table->func_count++;
        }

    // structs
    uint32_t sc;
    if (fread(&sc, 4, 1, f) != 1) { fclose(f); return -1; }
    table->struct_count = 0; table->struct_capacity = sc > 0 ? sc : 0;
    table->structs = sc > 0 ? (ModuleStructSymbol*)calloc(sc, sizeof(ModuleStructSymbol)) : NULL;
    for (uint32_t i = 0; i < sc; i++) {
        ModuleStructSymbol* ss = &table->structs[i];
        ss->name = sym_cache_read_string(f);
        uint32_t flc; if (fread(&flc, 4, 1, f) != 1) goto fail;
        ss->field_count = (int)flc;
        ss->fields = flc > 0 ? (ModuleStructField*)calloc(flc, sizeof(ModuleStructField)) : NULL;
        for (uint32_t j = 0; j < flc; j++) {
            ss->fields[j].name = sym_cache_read_string(f);
            uint8_t ft, et, nl;
            if (fread(&ft, 1, 1, f) != 1 || fread(&et, 1, 1, f) != 1 || fread(&nl, 1, 1, f) != 1) goto fail;
            ss->fields[j].type = (TypeKind)ft;
            ss->fields[j].element_type = (TypeKind)et;
            ss->fields[j].nullable = nl ? 1 : 0;
            ss->fields[j].struct_name = sym_cache_read_string(f);
            ss->fields[j].element_struct_name = sym_cache_read_string(f);
            // v15: 反序列化字段行号
            uint32_t fl; if (fread(&fl, 4, 1, f) != 1) goto fail;
            ss->fields[j].line = (int)fl;
            // v59: cstruct 数组字段维度
            uint32_t fad; if (fread(&fad, 4, 1, f) != 1) goto fail;
            ss->fields[j].array_dim = (int)fad;
            // v18: 反序列化完整类型信息（支持嵌套泛型）
            // v32: pri 私有位（顺序必须与写入一致 ✓：line → 私有位 → type_info）
        uint8_t fp2; if (fread(&fp2, 1, 1, f) != 1) goto fail;
        ss->fields[j].is_private = fp2 ? 1 : 0;
        ss->fields[j].type_info = sym_cache_read_type_info(f);
        }
        uint32_t mc; if (fread(&mc, 4, 1, f) != 1) goto fail;
        ss->method_count = (int)mc;
        ss->methods = mc > 0 ? (ModuleStructMethod*)calloc(mc, sizeof(ModuleStructMethod)) : NULL;
        for (uint32_t j = 0; j < mc; j++) {
            ModuleStructMethod* sm = &ss->methods[j];
            sm->name = sym_cache_read_string(f);
            uint8_t rt; if (fread(&rt, 1, 1, f) != 1) goto fail;
            sm->return_type = (TypeKind)rt;
            sm->return_type_info = sym_cache_read_type_info(f);
            sm->return_struct_name = sym_cache_read_string(f);
            sm->return_type_param_name = sym_cache_read_string(f);
            uint32_t rgc; if (fread(&rgc, 4, 1, f) != 1) goto fail;
            sm->return_generic_count = (int)rgc;
            sm->return_generic_param_names = rgc > 0 ? (char**)calloc(rgc, sizeof(char*)) : NULL;
            for (uint32_t k = 0; k < rgc; k++) {
                sm->return_generic_param_names[k] = sym_cache_read_string(f);
            }
            uint32_t pc; if (fread(&pc, 4, 1, f) != 1) goto fail;
            sm->param_count = (int)pc;
            sm->param_types = pc > 0 ? (TypeKind*)calloc(pc, sizeof(TypeKind)) : NULL;
            for (uint32_t k = 0; k < pc; k++) {
                uint8_t pt; if (fread(&pt, 1, 1, f) != 1) goto fail;
                sm->param_types[k] = (TypeKind)pt;
            }
            uint8_t has_pgn; if (fread(&has_pgn, 1, 1, f) != 1) goto fail;
            if (has_pgn && pc > 0) {
                sm->param_generic_names = (char**)calloc(pc, sizeof(char*));
                for (uint32_t k = 0; k < pc; k++) {
                    sm->param_generic_names[k] = sym_cache_read_string(f);
                }
            }
            // param_struct_names（v27/⑯）：聚合类型参数名
            uint8_t has_psn; if (fread(&has_psn, 1, 1, f) != 1) goto fail;
            if (has_psn && pc > 0) {
                sm->param_struct_names = (char**)calloc(pc, sizeof(char*));
                for (uint32_t k = 0; k < pc; k++) {
                    sm->param_struct_names[k] = sym_cache_read_string(f);
                }
            }
            // v36: 默认参数（顺序必须与写入一致 ✓：param_struct_names → 默认值个数 → 逐参默认值文本）
            uint32_t mdc2; if (fread(&mdc2, 4, 1, f) != 1) goto fail;
            sm->default_count = (int)mdc2;
            sm->param_default_texts = pc > 0 ? (char**)calloc(pc, sizeof(char*)) : NULL;
            for (uint32_t k = 0; k < pc; k++) {
                sm->param_default_texts[k] = sym_cache_read_string(f);
            }
            // v15: 反序列化方法行号
            uint32_t ml; if (fread(&ml, 4, 1, f) != 1) goto fail;
            sm->line = (int)ml;
            // v14: async 方法标记（C2）
            uint8_t ma; if (fread(&ma, 1, 1, f) != 1) goto fail;
            sm->is_async = ma;
            // v32: pri 私有位（顺序必须与写入一致 ✓：is_async → 私有位）
            uint8_t mpri2; if (fread(&mpri2, 1, 1, f) != 1) goto fail;
            sm->is_private = mpri2 ? 1 : 0;
            // v45: mut 位（顺序必须与写入一致 ✓：私有位 → mut 位 → 参数文本）
            uint8_t mmut2; if (fread(&mmut2, 1, 1, f) != 1) goto fail;
            sm->is_mut = mmut2 ? 1 : 0;
            // v38: 参数列表文本（顺序必须与写入一致 ✓：方法段末尾）
            sm->param_text = sym_cache_read_string(f);
            // v52（M15 第二段）：完整参数类型 —— 顺序必须与写入一致（param_text 之后）
            {
                uint8_t has_mpin2; if (fread(&has_mpin2, 1, 1, f) != 1) goto fail;
                if (has_mpin2 && pc > 0) {
                    sm->param_type_infos = (TypeInfo**)calloc(pc, sizeof(TypeInfo*));
                    for (uint32_t k = 0; k < pc; k++) {
                        sm->param_type_infos[k] = sym_cache_read_type_info(f);
                    }
                }
            }
            // v55：方法自己的类型形参名（顺序必须与写入一致：has_mpin 之后）
            {
                uint32_t mtpc2; if (fread(&mtpc2, 4, 1, f) != 1) goto fail;
                sm->type_param_count = (int)mtpc2;
                if (mtpc2 > 0) {
                    sm->type_param_names = (char**)calloc(mtpc2, sizeof(char*));
                    for (uint32_t k = 0; k < mtpc2; k++) {
                        sm->type_param_names[k] = sym_cache_read_string(f);
                    }
                }
                // v58：方法自己的类型形参约束（空串 = 无约束）
                sm->type_param_constraints = mtpc2 > 0 ? (char**)calloc(mtpc2, sizeof(char*)) : NULL;
                for (uint32_t k = 0; k < mtpc2; k++) {
                    char* cons = sym_cache_read_string(f);
                    if (cons && cons[0] != '\0') {
                        sm->type_param_constraints[k] = cons;
                    } else if (cons) {
                        free(cons);
                    }
                }
            }
        }
        uint8_t is_cs; if (fread(&is_cs, 1, 1, f) != 1) goto fail;
        ss->is_cstruct = is_cs;
        uint32_t ic; if (fread(&ic, 4, 1, f) != 1) goto fail;
        ss->impl_count = (int)ic;
        ss->impl_names = ic > 0 ? (char**)calloc(ic, sizeof(char*)) : NULL;
        for (uint32_t j = 0; j < ic; j++) {
            ss->impl_names[j] = sym_cache_read_string(f);
        }
        uint32_t tpc; if (fread(&tpc, 4, 1, f) != 1) goto fail;
        ss->type_param_count = (int)tpc;
        ss->type_param_names = tpc > 0 ? (char**)calloc(tpc, sizeof(char*)) : NULL;
        for (uint32_t j = 0; j < tpc; j++) {
            ss->type_param_names[j] = sym_cache_read_string(f);
        }
        // ★ v43：泛型约束名（空串 = 无约束）
        ss->type_param_constraints = tpc > 0 ? (char**)calloc(tpc, sizeof(char*)) : NULL;
        for (uint32_t j = 0; j < tpc; j++) {
            char* cons = sym_cache_read_string(f);
            if (cons && cons[0] != '\0') {
                ss->type_param_constraints[j] = cons;
            } else if (cons) {
                free(cons);
            }
        }
        // 关联常量
        uint32_t cc; if (fread(&cc, 4, 1, f) != 1) goto fail;
        ss->const_count = (int)cc;
        ss->const_names = cc > 0 ? (char**)calloc(cc, sizeof(char*)) : NULL;
        ss->const_value_strs = cc > 0 ? (char**)calloc(cc, sizeof(char*)) : NULL;
        for (uint32_t j = 0; j < cc; j++) {
            ss->const_names[j] = sym_cache_read_string(f);
            // 读取常量值字符串
            char* val_str = sym_cache_read_string(f);
            if (val_str && val_str[0] != '\0') {
                ss->const_value_strs[j] = val_str;
            } else {
                if (val_str) free(val_str);
                ss->const_value_strs[j] = NULL;
            }
        }
        // v15: 反序列化 struct 定义行号
        uint32_t sdl; if (fread(&sdl, 4, 1, f) != 1) goto fail;
        ss->def_line = (int)sdl;
        // v47（2026-11-28）: struct 可见性
        uint8_t is_exp = 0;
        if (fread(&is_exp, 1, 1, f) != 1) goto fail;
        ss->is_exported = (int)is_exp;
        table->struct_count++;
    }

    // 跨模块 extend 登记（2026-11-02，与写入段一一对应）
    uint32_t exc;
    if (fread(&exc, 4, 1, f) != 1) { fclose(f); return -1; }
    table->extend_count = 0;
    table->extend_capacity = exc > 0 ? (int)exc : 0;
    table->extends = exc > 0 ? (ModuleExtendSymbol*)calloc(exc, sizeof(ModuleExtendSymbol)) : NULL;
    for (uint32_t i = 0; i < exc; i++) {
        ModuleExtendSymbol* ex = &table->extends[i];
        ex->module_name = sym_cache_read_string(f);
        ex->type_name = sym_cache_read_string(f);
        uint32_t emc; if (fread(&emc, 4, 1, f) != 1) goto fail;
        ex->method_count = (int)emc;
        ex->methods = emc > 0 ? (ModuleStructMethod*)calloc(emc, sizeof(ModuleStructMethod)) : NULL;
        for (uint32_t j = 0; j < emc; j++) {
            ModuleStructMethod* m = &ex->methods[j];
            m->name = sym_cache_read_string(f);
            m->return_struct_name = sym_cache_read_string(f);
            uint8_t rt = 0, priv = 0, asy = 0, pc = 0;
            if (fread(&rt, 1, 1, f) != 1) goto fail;
            if (fread(&priv, 1, 1, f) != 1) goto fail;
            if (fread(&asy, 1, 1, f) != 1) goto fail;
            if (fread(&pc, 1, 1, f) != 1) goto fail;
            m->return_type = (TypeKind)rt;
            m->is_private = priv;
            m->is_async = asy;
            m->param_count = (int)pc;
            if (pc > 0) {
                m->param_types = (TypeKind*)calloc(pc, sizeof(TypeKind));
                for (uint8_t k = 0; k < pc; k++) {
                    uint8_t pt = 0;
                    if (fread(&pt, 1, 1, f) != 1) goto fail;
                    if (m->param_types) m->param_types[k] = (TypeKind)pt;
                }
            }
            // v42：聚合类型参数名（顺序必须与写入一致：param_types → has_psn+名 → 默认值）
            uint8_t has_psn = 0;
            if (fread(&has_psn, 1, 1, f) != 1) goto fail;
            if (has_psn && pc > 0) {
                m->param_struct_names = (char**)calloc(pc, sizeof(char*));
                for (uint8_t k = 0; k < pc; k++) {
                    m->param_struct_names[k] = sym_cache_read_string(f);
                }
            }
            // v41：默认参数（顺序必须与写入一致：param_types → default_count → 逐参文本）
            uint32_t mdc = 0;
            if (fread(&mdc, 4, 1, f) != 1) goto fail;
            m->default_count = (int)mdc;
            m->param_default_texts = pc > 0 ? (char**)calloc(pc, sizeof(char*)) : NULL;
            for (uint8_t k = 0; k < pc; k++) {
                m->param_default_texts[k] = sym_cache_read_string(f);
            }
            int32_t ln = 0;
            if (fread(&ln, 4, 1, f) != 1) goto fail;
            m->line = (int)ln;
            // v52（M15 第二段）：完整参数类型 —— 与写端同序（line 之后）
            {
                uint8_t has_epin = 0;
                if (fread(&has_epin, 1, 1, f) != 1) goto fail;
                if (has_epin && pc > 0) {
                    m->param_type_infos = (TypeInfo**)calloc(pc, sizeof(TypeInfo*));
                    for (uint8_t k = 0; k < pc; k++) {
                        m->param_type_infos[k] = sym_cache_read_type_info(f);
                    }
                }
            }
            // v55：扩展方法自己的类型形参名（与写端同序，has_epin 之后）
            {
                uint32_t etpc2; if (fread(&etpc2, 4, 1, f) != 1) goto fail;
                m->type_param_count = (int)etpc2;
                if (etpc2 > 0) {
                    m->type_param_names = (char**)calloc(etpc2, sizeof(char*));
                    for (uint32_t k = 0; k < etpc2; k++) {
                        m->type_param_names[k] = sym_cache_read_string(f);
                    }
                }
                // v58：扩展方法的类型形参约束（空串 = 无约束）
                m->type_param_constraints = etpc2 > 0 ? (char**)calloc(etpc2, sizeof(char*)) : NULL;
                for (uint32_t k = 0; k < etpc2; k++) {
                    char* cons = sym_cache_read_string(f);
                    if (cons && cons[0] != '\0') {
                        m->type_param_constraints[k] = cons;
                    } else if (cons) {
                        free(cons);
                    }
                }
            }
        }
        table->extend_count++;
    }

    // enums
    uint32_t ec;
    if (fread(&ec, 4, 1, f) != 1) { fclose(f); return -1; }
    table->enum_count = 0; table->enum_capacity = ec > 0 ? ec : 0;
    table->enums = ec > 0 ? (ModuleEnumSymbol*)calloc(ec, sizeof(ModuleEnumSymbol)) : NULL;
    for (uint32_t i = 0; i < ec; i++) {
        table->enums[i].name = sym_cache_read_string(f);
        // ★ 2026-11-28（LENOSYMC v49）：enum 可见性 is_exported
        uint8_t exp; if (fread(&exp, 1, 1, f) != 1) goto fail;
        table->enums[i].is_exported = exp ? 1 : 0;
        uint32_t emc; if (fread(&emc, 4, 1, f) != 1) goto fail;
        table->enums[i].member_count = (int)emc;
        table->enums[i].member_names = emc > 0 ? (char**)calloc(emc, sizeof(char*)) : NULL;
        table->enums[i].member_values = emc > 0 ? (int64_t*)calloc(emc, sizeof(int64_t)) : NULL;
        for (uint32_t j = 0; j < emc; j++) {
            table->enums[i].member_names[j] = sym_cache_read_string(f);
            int64_t mv; if (fread(&mv, 8, 1, f) != 1) goto fail;
            table->enums[i].member_values[j] = mv;
            // ★ 2026-11-10（P4 enum 载荷，LENOSYMC v44）：u16 参数个数 + 逐参 type_info
            uint16_t pc; if (fread(&pc, 2, 1, f) != 1) goto fail;
            if (pc > 0) {
                if (!table->enums[i].member_param_counts) {
                    table->enums[i].member_param_counts = (int*)calloc(emc, sizeof(int));
                    table->enums[i].member_param_types =
                        (TypeInfo***)calloc(emc, sizeof(TypeInfo**));
                }
                table->enums[i].member_param_counts[j] = (int)pc;
                table->enums[i].member_param_types[j] = (TypeInfo**)calloc(pc, sizeof(TypeInfo*));
                for (uint16_t k = 0; k < pc; k++) {
                    table->enums[i].member_param_types[j][k] = sym_cache_read_type_info(f);
                }
            }
        }
        table->enum_count++;
    }

    // faces
    uint32_t fac;
    if (fread(&fac, 4, 1, f) != 1) { fclose(f); return -1; }
    table->face_count = 0; table->face_capacity = fac > 0 ? fac : 0;
    table->faces = fac > 0 ? (ModuleFaceSymbol*)calloc(fac, sizeof(ModuleFaceSymbol)) : NULL;
    for (uint32_t i = 0; i < fac; i++) {
        table->faces[i].name = sym_cache_read_string(f);
        // ★ 2026-11-28（LENOSYMC v50）：face 可见性 is_exported
        uint8_t fexp; if (fread(&fexp, 1, 1, f) != 1) goto fail;
        table->faces[i].is_exported = fexp ? 1 : 0;
        uint32_t fmc; if (fread(&fmc, 4, 1, f) != 1) goto fail;
        table->faces[i].method_count = (int)fmc;
        table->faces[i].methods = fmc > 0 ? (ModuleFaceMethodSymbol*)calloc(fmc, sizeof(ModuleFaceMethodSymbol)) : NULL;
        for (uint32_t j = 0; j < fmc; j++) {
            table->faces[i].methods[j].name = sym_cache_read_string(f);
            uint8_t rt; if (fread(&rt, 1, 1, f) != 1) goto fail;
            table->faces[i].methods[j].return_type = (TypeKind)rt;
            table->faces[i].methods[j].return_struct_name = sym_cache_read_string(f);
            uint32_t pc; if (fread(&pc, 4, 1, f) != 1) goto fail;
            table->faces[i].methods[j].param_count = (int)pc;
            // ⑰-2（v28）：参数类型 + 聚合类型参数名
            uint8_t has_fpt; if (fread(&has_fpt, 1, 1, f) != 1) goto fail;
            if (has_fpt && pc > 0) {
                table->faces[i].methods[j].param_types = (TypeKind*)calloc(pc, sizeof(TypeKind));
                for (uint32_t k = 0; k < pc; k++) {
                    uint8_t pt; if (fread(&pt, 1, 1, f) != 1) goto fail;
                    table->faces[i].methods[j].param_types[k] = (TypeKind)pt;
                }
            }
            uint8_t has_fpsn; if (fread(&has_fpsn, 1, 1, f) != 1) goto fail;
            if (has_fpsn && pc > 0) {
                table->faces[i].methods[j].param_struct_names = (char**)calloc(pc, sizeof(char*));
                for (uint32_t k = 0; k < pc; k++) {
                    table->faces[i].methods[j].param_struct_names[k] = sym_cache_read_string(f);
                }
            }
            // v53（M15 第三段）：完整参数类型 —— 与写端同序（param_struct_names 之后）
            {
                uint8_t has_fpin; if (fread(&has_fpin, 1, 1, f) != 1) goto fail;
                if (has_fpin && pc > 0) {
                    table->faces[i].methods[j].param_type_infos = (TypeInfo**)calloc(pc, sizeof(TypeInfo*));
                    for (uint32_t k = 0; k < pc; k++) {
                        table->faces[i].methods[j].param_type_infos[k] = sym_cache_read_type_info(f);
                    }
                }
            }
        }
        uint32_t tpc; if (fread(&tpc, 4, 1, f) != 1) goto fail;
        table->faces[i].type_param_count = (int)tpc;
        table->face_count++;
    }

    // vars
    uint32_t vc;
    if (fread(&vc, 4, 1, f) != 1) { fclose(f); return -1; }
    table->var_count = 0; table->var_capacity = vc > 0 ? vc : 0;
    table->vars = vc > 0 ? (ModuleVarSymbol*)calloc(vc, sizeof(ModuleVarSymbol)) : NULL;
    for (uint32_t i = 0; i < vc; i++) {
        table->vars[i].name = sym_cache_read_string(f);
        uint8_t vt; if (fread(&vt, 1, 1, f) != 1) goto fail;
        table->vars[i].type = (TypeKind)vt;
        table->vars[i].struct_name = sym_cache_read_string(f);
        // v18: 反序列化完整类型信息（支持 Array[int] 等泛型变量）
        table->vars[i].type_info = sym_cache_read_type_info(f);
        // v19: 反序列化 is_const 标志
        uint8_t ic; if (fread(&ic, 1, 1, f) != 1) goto fail;
        table->vars[i].is_const = ic ? 1 : 0;
        table->var_count++;
    }

    // aliases
    uint32_t ac;
    if (fread(&ac, 4, 1, f) != 1) { fclose(f); return -1; }
    table->alias_count = 0; table->alias_capacity = ac > 0 ? ac : 0;
    table->aliases = ac > 0 ? (ModuleAliasSymbol*)calloc(ac, sizeof(ModuleAliasSymbol)) : NULL;
    for (uint32_t i = 0; i < ac; i++) {
        table->aliases[i].name = sym_cache_read_string(f);
        table->aliases[i].type_info = sym_cache_read_type_info(f);
        // v60：泛型形参名
        uint32_t atp;
        if (fread(&atp, 4, 1, f) != 1) goto fail;
        if (atp > 0 && atp < 256) {
            table->aliases[i].type_param_count = (int)atp;
            table->aliases[i].type_params = (char**)calloc(atp, sizeof(char*));
            for (uint32_t ti = 0; ti < atp; ti++) {
                table->aliases[i].type_params[ti] = sym_cache_read_string(f);
            }
        }
        // ★ v48：别名可见性
        uint8_t aex;
        if (fread(&aex, 1, 1, f) != 1) goto fail;
        table->aliases[i].is_exported = (int)aex;
        table->alias_count++;
    }

    // clibs
    uint32_t cc;
    if (fread(&cc, 4, 1, f) != 1) { fclose(f); return -1; }
    table->clib_count = 0; table->clib_capacity = cc > 0 ? cc : 0;
    table->clibs = cc > 0 ? (ModuleClibSymbol*)calloc(cc, sizeof(ModuleClibSymbol)) : NULL;
    for (uint32_t i = 0; i < cc; i++) {
        table->clibs[i].name = sym_cache_read_string(f);
        uint32_t cfc; if (fread(&cfc, 4, 1, f) != 1) goto fail;
        table->clibs[i].func_count = (int)cfc;
        table->clibs[i].funcs = cfc > 0 ? (ModuleClibFuncSymbol*)calloc(cfc, sizeof(ModuleClibFuncSymbol)) : NULL;
        for (uint32_t j = 0; j < cfc; j++) {
            ModuleClibFuncSymbol* cf = &table->clibs[i].funcs[j];
            cf->name = sym_cache_read_string(f);
            uint8_t rt; if (fread(&rt, 1, 1, f) != 1) goto fail;
            cf->return_type = (TypeKind)rt;
            // return_element_type
            uint8_t ret_et; if (fread(&ret_et, 1, 1, f) != 1) goto fail;
            cf->return_element_type = (TypeKind)ret_et;
            cf->return_struct_name = sym_cache_read_string(f);
            uint32_t pc; if (fread(&pc, 4, 1, f) != 1) goto fail;
            cf->param_count = (int)pc;
            cf->param_types = pc > 0 ? (TypeKind*)calloc(pc, sizeof(TypeKind)) : NULL;
            for (uint32_t k = 0; k < pc; k++) {
                uint8_t pt; if (fread(&pt, 1, 1, f) != 1) goto fail;
                cf->param_types[k] = (TypeKind)pt;
            }
            // param_element_types
            uint8_t has_pet; if (fread(&has_pet, 1, 1, f) != 1) goto fail;
            if (has_pet && pc > 0) {
                cf->param_element_types = (TypeKind*)calloc(pc, sizeof(TypeKind));
                for (uint32_t k = 0; k < pc; k++) {
                    uint8_t pet; if (fread(&pet, 1, 1, f) != 1) goto fail;
                    cf->param_element_types[k] = (TypeKind)pet;
                }
            }
            uint8_t has_psn; if (fread(&has_psn, 1, 1, f) != 1) goto fail;
            if (has_psn && pc > 0) {
                cf->param_struct_names = (char**)calloc(pc, sizeof(char*));
                for (uint32_t k = 0; k < pc; k++) {
                    cf->param_struct_names[k] = sym_cache_read_string(f);
                }
            }
        }
        table->clib_count++;
    }

    // cfuncs
    uint32_t cfc_count;
    if (fread(&cfc_count, 4, 1, f) != 1) { fclose(f); return -1; }
    table->cfunc_count = 0; table->cfunc_capacity = cfc_count > 0 ? cfc_count : 0;
    table->cfuncs = cfc_count > 0 ? (ModuleCfuncSymbol*)calloc(cfc_count, sizeof(ModuleCfuncSymbol)) : NULL;
    for (uint32_t i = 0; i < cfc_count; i++) {
        ModuleCfuncSymbol* cf = &table->cfuncs[i];
        cf->name = sym_cache_read_string(f);
        uint32_t pc; if (fread(&pc, 4, 1, f) != 1) goto fail;
        cf->param_count = (int)pc;
        // param_types
        uint8_t has_pt; if (fread(&has_pt, 1, 1, f) != 1) goto fail;
        if (has_pt && pc > 0) {
            cf->param_types = (TypeKind*)calloc(pc, sizeof(TypeKind));
            for (uint32_t k = 0; k < pc; k++) {
                uint8_t pt; if (fread(&pt, 1, 1, f) != 1) goto fail;
                cf->param_types[k] = (TypeKind)pt;
            }
        }
        // param_element_types
        uint8_t has_pet; if (fread(&has_pet, 1, 1, f) != 1) goto fail;
        if (has_pet && pc > 0) {
            cf->param_element_types = (TypeKind*)calloc(pc, sizeof(TypeKind));
            for (uint32_t k = 0; k < pc; k++) {
                uint8_t pet; if (fread(&pet, 1, 1, f) != 1) goto fail;
                cf->param_element_types[k] = (TypeKind)pet;
            }
        }
        // param_struct_names
        uint8_t has_psn; if (fread(&has_psn, 1, 1, f) != 1) goto fail;
        if (has_psn && pc > 0) {
            cf->param_struct_names = (char**)calloc(pc, sizeof(char*));
            for (uint32_t k = 0; k < pc; k++) {
                cf->param_struct_names[k] = sym_cache_read_string(f);
            }
        }
        // param_names
        uint8_t has_pn; if (fread(&has_pn, 1, 1, f) != 1) goto fail;
        if (has_pn && pc > 0) {
            cf->param_names = (char**)calloc(pc, sizeof(char*));
            for (uint32_t k = 0; k < pc; k++) {
                cf->param_names[k] = sym_cache_read_string(f);
            }
        }
        // return_type
        uint8_t rt; if (fread(&rt, 1, 1, f) != 1) goto fail;
        cf->return_type = (TypeKind)rt;
        // return_element_type
        uint8_t ret_et; if (fread(&ret_et, 1, 1, f) != 1) goto fail;
        cf->return_element_type = (TypeKind)ret_et;
        // return_struct_name
        cf->return_struct_name = sym_cache_read_string(f);
        table->cfunc_count++;
    }

    fclose(f);
    return 0;

fail:
    fclose(f);
    // 中途失败时表里已经填进了半截内容（可能有完整的 func/struct 条目）。
    // 调用方（module_symbol_table_scan）拿到 -1 后会**在同一张表上重新扫描**，
    // 所以这里必须把表清回空状态 —— 否则会出现重复符号（find_* 只返回第一个匹配，
    // 重复条目会让后续解析指向半截数据）并泄漏已分配的字符串。
    // 注意：不能依赖调用方 destroy —— 那条路径只销毁、不重建。
    sym_table_clear_symbols(table);
    return -1;
}

// 计算符号表缓存文件路径（与模块编译缓存共享 .lenocache/ 目录）
// 使用不同后缀 .lenosymc 以区分
static char* sym_cache_path_for(const char* full_path) {
    if (!module_loader_is_cache_enabled()) return NULL;
    // 复用 module_cache_path_for 的逻辑，但改为 .lenosymc 后缀
    // 直接调用 module_cache_path_for，然后替换后缀
    extern char* module_cache_path_for(const char* full_path, const char* cache_dir);
    // 我们需要拿到 cache_dir — 通过 module_loader.h 获取
    // 简单方案：自己计算路径（与 module_cache_path_for 相同的 hash 逻辑）
    // 直接复用，然后替换扩展名
    // 但 module_cache_path_for 需要 cache_dir 参数，我们无法直接获取
    // 最简方案：让 module_loader 导出获取 cache_dir 的函数
    // 暂时用更简方案：基于 full_path hash 自行构建路径
    // 复用 serialize_source_hash 计算相同 hash
    uint64_t hash = serialize_source_hash(full_path, strlen(full_path));
    // 需要缓存目录 — 通过已有 API 获取
    // 暂时在 module_loader 中添加一个 getter
    extern const char* module_loader_get_cache_dir(void);
    const char* cache_dir = module_loader_get_cache_dir();
    if (!cache_dir) return NULL;
    size_t dir_len = strlen(cache_dir);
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
    size_t buf_size = dir_len + (need_sep ? 1 : 0) + 20 + strlen(".lenosymc") + 1;
    char* path = (char*)malloc(buf_size);
    if (!path) return NULL;
    snprintf(path, buf_size, "%s%s%llx.lenosymc",
             cache_dir, sep_buf, (unsigned long long)hash);
    return path;
}
