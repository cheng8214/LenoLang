#ifndef LENO_SERIALIZE_H
#define LENO_SERIALIZE_H

#include "leno_vm.h"
#include <stdio.h>
#include <stdint.h>

// ============================================================================
// 二进制文件格式 (.lenb)
// ============================================================================
//
// 文件布局:
//   Header (20 bytes)
//     Magic:      "LENB" (4 bytes)
//     Version:    uint32
//     Flags:      uint32 (保留)
//     SrcHash:    uint64 (源文件 FNV-1a 哈希，用于缓存失效)
//
//   ScopeData
//     global_var_count:  uint32
//     global_func_count: uint32
//     symbols[]:         SymbolEntry[]
//
//   Chunk (递归格式)
//     filename_len:  uint32
//     filename:      UTF-8 bytes
//     local_count:   uint32
//     const_count:   uint32
//     constants[]:   ConstantEntry[]
//   code_len:      uint32
//   code:          uint8[]
//   has_lines:     uint8（1 = 后面跟行号表；`chunk->len == 0` 或无 lines 时为 0）
//   lines[]:       行号表 RLE+varint ——（段长 varint + 行号 varint）× N，
//                    展开后与 code 等长；不记录段数（解满 code_len 即止）
//                    ⚠ v3.0.2 之前是定长 u16[code_len]，那段说明见 LENO_BIN_VERSION 的 v3.0.2 条目
//
// ConstantEntry:
//   type_tag (1 byte) + payload
//     0x00: NULL       (无载荷)
//     0x01: TRUE       (无载荷)
//     0x02: FALSE      (无载荷)
//     0x03: INT        -> int64 (8 bytes；低 48 位有效，写成 u64 大端)
//     0x04: FLOAT      -> double (8 bytes, IEEE 754)
//     0x05: STRING     -> uint32 len + UTF-8 bytes
//     0x06: FUNCTION   -> FunctionData (递归)
//     0x07: BIGINT     -> uint32 limb_count + uint8 is_negative + uint32[] limbs
//     0x08: RANGE      -> int32 start + int32 end + uint8 inclusive
//     0x09: ARRAY      -> uint32 count + ConstantEntry[]
//     0x0A: DICT       -> uint32 count + (ConstantEntry key + ConstantEntry value)[]
//     0x0B: ENUM_DEF   -> name + members[]
//     0x0C: STRUCT_DEF -> name + fields[] + methods[]
//     0x0D: CSTRUCT_DEF -> name + fields[] + total_size + alignment
//     0x0E: FACE_DEF   -> name + method_sigs[]
//     0x0F: MODULE     -> name + source_path + globals[] + exports{}
//     0x14: DEAD_FUNCTION -> **无载荷**（1 字节标签就是全部）。方法级死代码消除（DCE）剪掉的
//           函数：写端只留这个标签（省掉名字/参数表/函数体），读端就地合成一个"空体 + 一条
//           OP_RETURN"的最小函数对象（真被调到时返回 null，不崩）。只在入口 .lenb 里出现 ——
//           模块缓存 .lenomc 与入口缓存 entry_*.lenb 一律写完整函数体（见 serialize.c 里
//           dce_set_active 的三处调用点与 src/include/leno_dce.h 的说明）。
//
// FunctionData（⚠ 顺序必须与 serialize.c 的 OBJ_FUNCTION 分支、按字节对齐 ——
//   工具链（如 leno_gui 的 PE 分析器反汇编器）照这份写；此前这里漏了 is_ctor / is_async /
//   return_* / *_param_count 好几段，导致按本文档实现的反汇编器**整条流错位**）：
//   name_len:       uint32
//   name:           UTF-8 bytes
//   arity:          uint32
//   upvalue_count:  uint32
//   local_count:    uint32
//   has_try:        uint8
//   is_ctor:        uint8
//   is_async:       uint8（v13 加）
//   return_count:   uint32
//   ret_type_count: uint32 + ret_types: uint8[]（长度 = ret_type_count，TypeKind 枚举值）
//   param_count:    uint32 + param_types: uint8[]（长度 = param_count）
//   type_param_count: uint32 + (名字串)×（**无条件**写 type_param_count 个：名字可为空串）
//   pgn_count:      uint32 + (has u8 + [名字串])×（长度 = pgn_count，即 arity）
//   param_generic_count: uint32
//   chunk:          Chunk (递归)
//
// SymbolEntry:
//   kind:           uint8 (SymKind)
//   name_len:       uint32
//   name:           UTF-8 bytes
//   index:          int32
//   is_captured:    uint8
//   type_kind:      uint8 (TypeKind，仅用于需要类型信息的符号)
//   has_dict_keys:  uint8
//   dict_key_count: uint32 (如果 has_dict_keys)
//   dict_keys[]:    (uint32 len + UTF-8 bytes)[]
//
// ============================================================================

// ⚠ 改这个版本号之前先看 LenoDocsSrc/site/单一事实来源与重复实现收敛.html 第七节
//   「缓存格式与版本号登记表」：.lenb / .lenomc / .lenosymc / .lenb.deps 四处要一起评估，
//   并写明"为什么升 / 为什么不升"；改前先 git fetch（2026-09-16 撞过车：两个会话都用 v23
//   但格式不同，数值相同、格式不同 ⇒ 靠版本号区分不开）。
#define LENO_BIN_MAGIC      0x424E454C  // "LENB" little-endian
// v3.2.2（2026-09-26）：把类型检查的"泛型实参"从**单个 TypeKind** 升级为**递归类型规格** ——
//   新增 opcode **OP_TYPE_CHECK_SPEC / OP_AS_CAST_SPEC**（4 字节头 + 变长规格字节），
//   取代 v3.2.1 里那两条只管 Dict K/V 的过渡 opcode（已删）。这一版覆盖：
//     · Dict[K,V] 的键/值校验（含嵌套：`Dict[string, Array[int]]`）；
//     · Array[T] 的**递归**逐元素校验（`Array[Array[int]]` 以前只看一层）；
//     · 元素/键值的 struct·face·enum **名字**校验（`Array[Rect]` 以前丢掉名字）；
//     · Ptr[T] 参与 `is`/`as`（此前 TYPE_PTR_GENERIC 在 type_check_value 里落 default ⇒ 恒 false）；
//     · 嵌套深度上限（防自引用容器无限递归）⇒ 超限 fail-closed。
//   **opcode 集合变了**（且字节布局多了变长尾随字节）⇒ 必须 bump：
//   按惯例追加在枚举末尾，但旧构建读到未知 opcode 会跳转发散（0xC0000005），而旧字节码
//   在新 VM 上会把规格字节当指令读 ⇒ 两侧都必须整体失效重编译。判据同 v2.6.0 / v3.2.0。
//   ⇒ LENO_MODCACHE_VERSION 同步升（模块字节码里同样含 opcode）。
// v3.2.1（2026-09-26）：新增 opcode **OP_TYPE_CHECK_DICT / OP_AS_CAST_DICT** ——
//   ⚠ 已被 v3.2.2 取代（那两条 opcode 已删除，改用通用的规格版）。保留本条仅作历史记录。
//   `is Dict[K,V]` / `as Dict[K,V]` 的**逐键值**校验（修复：此前 K/V 完全不校验，
//   `{"a":1} is Dict[string,string]` 返回 true，只看了顶层是 Dict）。
//   **opcode 集合变了**：按惯例追加在枚举末尾（既有编号全部不变 ⇒ 旧 .lenb 在新 VM 上
//   照旧可跑），但**仍必须 bump** —— 新字节码含旧构建不认识的 opcode，而旧构建会按
//   magic+version 校验通过、直接加载并跳转发散（0xC0000005）。判据同 v2.6.0 / v3.2.0。
//   ⚠ 另有一处**求值语义变化**（同一次改动）：`is Array[T]` 的逐元素检查现在会校验
//     容器种类（`[[1], 2] is Array[Array[int]]` 由 true 变 false，此前 default 分支放行），
//     旧编译产物里没有这种判定 ⇒ 也要求整体重编译。
//   ⇒ LENO_MODCACHE_VERSION 同步升（模块字节码里同样含 opcode）。
// v3.2.0（2026-09-25）：新增 opcode **OP_INDEX_SET_ARRAY_INT** —— 索引写的静态类型特化
//   （`arr[i] = v` 在接收者静态类型 Array[int]、下标 int 时省掉 obj 判型与下标的
//   int→double→int 往返；发射条件见 codegen_stmt.c 的 index_set_op_for）。
//   **opcode 集合变了**：虽然按惯例**追加在枚举末尾**（既有 opcode 编号全部不变 ⇒
//   旧 .lenb 在新 VM 上照旧可跑），但**仍必须 bump** —— 新字节码含旧构建不认识的 opcode，
//   而旧构建会按 magic+version 校验通过、直接加载并跳转发散（0xC0000005）。
//   判据与先例：v2.6.0（新增 OP_CMPJMP_LI_INT，同样是追加在末尾仍 bump）、
//   v3.1.0（常量标签集合变化）。
//   ⇒ LENO_MODCACHE_VERSION 同步升（模块字节码里同样含 opcode）。
// v3.1.0（2026-09-25）：新增常量标签 **CONST_TAG_DEAD_FUNCTION(0x14)** —— 方法级死代码消除
//   （DCE）把引用图证明不可达的函数在入口 .lenb 里只写 1 字节标签（省略名字/参数表/函数体）。
//   **标签集合变了**：新产物含旧构建不认识的 0x14 ⇒ 旧构建读到它会落进 default 分支
//   （`return 0` ⇒ 整个反序列化报 FORMAT 错，不会静默错读）；反之旧产物被新构建读是安全的
//   （不含 0x14）。同 v2.6.0 的判据：**改变常量标签集合就必须 bump**，否则用户拿到"编译成功
//   但运行时报格式错误"的产物。顺带也让"磁盘上残留的旧 .lenb"整体失效重编译 —— 旧产物没有
//   被裁剪（体积大），重编译后才是本优化期望的产物。
//   ⇒ LENO_MODCACHE_VERSION 同步升（模块字节码里同样是这份常量序列化实现）。
// v3.0.2（2026-09-24）：行号表由定长 `u16[code_len]` 改为 **RLE + varint**（段长 + 行号，见
//   上面的文件布局）。**字节布局变了**：旧文件会被按新布局读（把 code 之后的字节当段长/行号），
//   行号表整段错位 ⇒ 必须整体失效重编译：bump 本版本号 + LENO_MODCACHE_VERSION（函数/模块
//   字节码里同样带行号表）。.lenosymc 只存符号表、不含字节码 ⇒ 不动；.lenb.deps 靠 exe 指纹
//   fail-closed ⇒ 不动。动机：定长 u16 时代行号表占 .lenb 体积约 2/3（每字节码字节 2 字节）。
// v3.0.1（2026-09-21）：S2/2b-2 的 `module_slot16` 操作数**重新落地到寄存器式**——
//   移植时丢了 codegen 侧的发射与 VM 侧的窺探/跳过，于是 `OP_STRUCT_INIT` 的操作数布局
//   与"带 3 字节"的口径不一致（旧寄存器构建产物少 3 字节，新 VM 的 `p += 3` 会多跳
//   3 字节 ⇒ 后续指令全部错位）。布局变了就必须整体失效重编译：bump 本版本号 +
//   LENO_MODCACHE_VERSION（.lenomc 里也含模块字节码）；.lenosymc 只存符号表、不含字节码
//   ⇒ 不动；.lenb.deps 靠 exe 指纹 fail-closed ⇒ 不动。
// v2.7.3（2026-09-16）：S2/2b-2 —— OP_STRUCT_INIT 追加 3 字节操作数（mod_space 1B + mod_slot 2B：
//   导入模块在 globals 里的槽位）。**操作数布局变了**：旧构建按 5+2N+arg 推进、新字节码多 3 字节
//   （反之新构建读旧字节码会多读 3 字节）⇒ 两侧都错位，必须整体失效重编译（.lenb / entry_*.lenb）。
// v2.7.2（2026-09-16）：Phase 1 —— 扫描阶段的 enum 成员求值改由真解析器执行（删掉复刻求值器）。
//   对"旧扫描器失败、解析器成功"的形态（浮点截断、超大整数饱和），旧产物里烙的是自动递增值
//   ⇒ .lenb / entry_*.lenb 必须整体失效重编译。
// v2.7.1（2026-09-16）：枚举成员求值语义修正 —— 扫描器补 `not`、除零/取模零改为与解析器同结论
//   ⇒ 修正前编译出的 .lenb / entry_*.lenb 里可能烙着错的常量值，必须整体失效重编译。
// v3.2.13（2026-10-03）：新增 opcode **OP_INDEX_DICT_INT / OP_INDEX_SET_DICT_INT**
//   （字典索引读/写的静态类型特化，见 leno_vm.h 与 codegen_expr.c / codegen_stmt.c 的发射条件）。
//   **opcode 集合变了**：按惯例追加在枚举末尾（既有 opcode 编号全部不变 ⇒ 旧 .lenb 在新 VM 上照旧可跑），
//   但**仍必须 bump** —— 新字节码含旧构建不认识的 opcode，而旧构建会按 magic+version 校验通过、
//   直接加载并跳转发散（0xC0000005）。判据与先例同 v3.2.0（新增 OP_INDEX_SET_ARRAY_INT）✓
//   ⇒ LENO_MODCACHE_VERSION 同步升（模块字节码里同样含 opcode）。
// v3.2.19（2026-10-03）：新增 opcode **OP_CMPJMP_EQ**（等值比较 + 条件跳转融合，T31）——
//   `if i == 500` 原先 `LOADI + 通用 OP_EQ + JMP_IF_FALSE` **3 条**，现在 **1 条** ✓
//   （`!=` 复用同一条，靠 C 的极性位翻转；不需要新 opcode）。
//   **opcode 集合变了**：按惯例**追加在枚举末尾**（既有 opcode 编号全部不变 ⇒ 旧 .lenb
//   在新 VM 上照旧可跑），但**仍必须 bump** —— 新字节码含旧构建不认识的 opcode，而旧构建
//   会按 magic+version 校验通过、直接加载并跳转发散（0xC0000005）。判据与先例同 v2.6.0
//   （新增 OP_CMPJMP_LI_INT，同样是追加在末尾仍 bump）/ v3.2.0。
//   ⚠ 本条给以后的自己留一句：OP_CMPJMP_EQ **不在** `OP_CMPJMP_LT..OP_CMPJMP_GE` 的编号
//     区间里（它是末尾追加）⇒ codegen_emit.c 的 `instr_bytes_at` / `patch_common` 那两处
//     **区间判断必须单独加它** ✗ 漏了会按 4 字节算、把跳距写进错误的字节（本文档反复
//     警告过的那类坑）。本轮已补 ✓
//   ⇒ LENO_MODCACHE_VERSION 同步升（模块字节码里同样含 opcode）。
// v3.2.20（2026-10-03）：CMPJMP 族的**立即数从 int8 放宽到 int16**（T32）——
//   原先立即数挤在 B 字段（8 位 ⇒ −128..127），`if i == 500`、`i < 40000` 这类都得先
//   `LOADI` 装进寄存器（两条）。现改用第二个 4 字节字的**后 2 字节**（原先只是填充）装
//   16 位立即数 ⇒ **指令仍是 8 字节**、跳转偏移位置不变 ✓ 只多覆盖常量、语义零变化 ✓
//   **操作数编码变了**（立即数模式：B 字段恒 0、值移到第二个字的后 2 字节）⇒ 必须 bump：
//   旧构建读新字节码会把 B=0 当立即数用（静默错值 ✗）。判据同 v2.6.0 / v3.2.0。
//   ⇒ LENO_MODCACHE_VERSION 同步升 ✓
//   ⚠ 4 字节的 `ADD/SUB/MUL/LT/GT/LE/GE_INT_IMM` 族**加宽不了** ✗（A/B/C 三字段全占满，
//     且它们没有随附的填充字）⇒ 超 int8 只能退回「LOADI + 寄存器版」= 现状 ✓
// v3.2.29（2026-11-09）：`OP_STRUCT_DEF` 的**字段元数据布局**变化 —— 字段类型为 `TYPE_ARRAY`
//   时，在 `element_type` 位置后**多写 1 字节 has_element_struct（+ 有则 2 字节常量索引）**，
//   记录 `Array[T]` 里 T 是 struct 时的类型名。
//   为什么必须 bump：这是**变长尾随字节**，不是追加在 opcode 枚举末尾 —— 旧构建读新字节码会
//   把这段多出来的字节当成下一个字段的 `has_default` / 默认值索引，静默错位并可能越界读
//   （不会报格式错，只会读到乱其八糟的字段定义）。反之新构建读旧字节码会把下一个字段的
//   字节当成 `has_element_struct`，同样错位。两侧都必须整体失效重编译。
//   用途：`jsons.fill(target, json)` 要按字段声明类型把 JSON 装进 struct；
//   `Array[Item]` 此前在运行时**没有**元素类型（读出是 TYPE_PTR 默认值），
//   于是只能塞 `Array[Dict]`，字段声明类型被静默破坏。
//   ⇒ LENO_MODCACHE_VERSION 同步升（模块字节码里同样是这份元数据）。
// v3.2.31（2026-11-10）：`OP_STRUCT_DEF` 尾部再追加 1 字节 has_enum_sig（+ 有则 u16 常量索引），
//   指向"带载荷 enum 的成员/参数名签名"（`progress(done,total);finished(path)`）。
//   为什么必须 bump：又是**变长尾随字节** —— 读错会把下一条指令当成数据头（"内存反序列化
//   失败(6)"，而 --check 是绿的）。用途：`==` 按值比较 + `jsons.encode` 成员式输出。
//   ⇒ LENO_MODCACHE_VERSION 同步升（模块字节码里同样是这份元数据）。
// v3.2.41（2026-11-15）：`OP_STRUCT_DEF` 的字段元数据对 **TYPE_DICT** 追加
//   key_kind(u8) + value_kind(u8) + [V 是 struct 时：has_name(u8) + u16 常量索引]。
//   为什么必须 bump：又是"变长尾随字节" —— 读错会让整条字节码流从下一个字段起错位。
//   用途：`jsons.fill` 按 `Dict[K,V]` 的 V 逐项转换（此前整份原样赋 ⇒ 值类型静默说谎）。
//   ⇒ LENO_MODCACHE_VERSION 同步升。
//   ⚠ 同时改了**序列化**的 struct 字段表（serialize.c，多 3 段）⇒ 旧 .lenb 必须重编。
// v3.2.42（2026-11-15）：`OP_STRUCT_DEF` 的字段元数据对 **TYPE_ARRAY / TYPE_DICT** 追加
//   一棵**自定界类型规格**（与 OP_TYPE_CHECK_SPEC 同格式：kind u8 + 逐层孩子），
//   即字段的**完整声明类型树**（容器套容器）。长度用 vm.c 的 type_spec_size 算。
//   为什么必须 bump：又是"变长尾随字节" —— 读错会让整条字节码流从下一个字段起错位。
//   用途：`jsons.fill` 按内层类型递归转换（此前 `Dict[string,Array[int]]` 的内层不转换、
//   `Dict[string,Dict[...]]` 连外层都不校验 ⇒ 静态类型说谎）。
//   ⇒ LENO_MODCACHE_VERSION 同步升；serialize.c 的 struct 字段表也多了递归树 ⇒ 旧缓存重编。
// v3.2.43（2026-11-17）：**类型规格新增 TYPE_FUNCTION 变体** —— 函数签名 = 形参个数(u8) +
//   各形参的类型规格 + 返回类型规格。用途：`as func(int):void` / `is func(…):bool` 现在带
//   **形参类型**，不再只校验个数（此前 `as func(...)` 恒 null；只比个数时缺参数的闭包会被
//   当目标签名调用、缺的实参静默变 null）。
//   为什么必须 bump：规格是**变长尾随字节** —— 旧 VM 不认识 TYPE_FUNCTION 规格 ⇒ 会把后面的
//   签名当成下一条指令（整条字节码流错位），所以旧 .lenb / .lenomc 必须整体失效重编。
// v3.2.44（2026-11-20）：**下标口径统一成闭区间**（不改字节码布局，但改 native struct 字段）。
//   `RegexMatch` 的字段从 `{ start, end, text }` 变成 `{ start, last, text }` —— 1 号位
//   的含义由"不含末尾"变成"含末尾"。字段号是**编译期**解析后写进指令的（OP_GET_FIELD 的 B 位），
//   旧 .lenb / .lenomc 里编进去的 1 号位会读到 `last` ⇒ 静默差一格 ✗
//   ⇒ 必须整体失效重编（本版不新增/不改 opcode 布局，所以只需版本号挡下 ✓）。
// v3.2.45（2026-12-13）：`OP_STRUCT_DEF` / `OP_STRUCT_EXTEND` 的**方法数**由 u8 改为 u16
//   （struct 方法上限 255 → 65535）。布局变了（定义头多 1 字节）⇒ 旧 .lenb / .lenomc
//   若按新布局读会把方法表当成指令流 ⇒ 必须整体失效重编。
// v3.2.46（2026-12-13）：`OP_STRUCT_DEF` 的 **ctor/dtor 下标**由 u8 改为 u16。
//   方法数抬到 65535 后，下标若仍是 1 字节，ctor 排在第 256 个之后会被截断（实测 300 方法
//   时 `new C300()` 静默不执行构造函数）⇒ 必须与 method_count 同宽。
// v3.2.47（2026-12-13）：`OP_ENUM_DEF` 成员数、`OP_STRUCT_DEF` 关联常量数、`OP_FACE_DEF`
//   方法数由 u8 改为 u16（上限 255 → 65535）。三处定义头各多 1 字节 ⇒ 旧 .lenb / .lenomc
//   必须整体失效重编（否则方法/成员表会被当成指令流）。
#define LENO_BIN_VERSION    0x0003022F  // v3.2.47（2026-12-13）—— enum 成员 / struct 常量 / face 方法数 u8 ⇒ u16
                                        // v3.2.46（2026-12-13）—— struct ctor/dtor 下标 u8 ⇒ u16
                                        // v3.2.45（2026-12-13）—— struct 方法数 u8 ⇒ u16
                                        // v3.2.44（2026-11-20）—— RegexMatch.end ⇒ last（闭区间）
                                        // v3.2.43（2026-11-17）—— 类型规格新增 TYPE_FUNCTION
                                        //   （函数签名：形参个数 + 各形参规格 + 返回类型）
                                        // v3.2.42（2026-11-15）—— OP_STRUCT_DEF 字段元数据
                                        //   追加 ARRAY/DICT 的递归类型规格（布局变了）
                                        // v3.2.41（2026-11-15）—— OP_STRUCT_DEF 字段元数据
                                        //   追加 Dict 键/值类型（布局变了）
                                        // v3.2.40（2026-11-15）—— 新增 opcode
                                        //   **OP_TLS_DECL**（`thread_local var` 的声明：
                                        //   登记每线程槽位 + 写入本线程初值，iABx）
                                        // v3.2.39（2026-11-13）—— 新增 opcode
                                        //   **OP_INDEX_PTR_I32 / _SET_PTR_I32 /
                                        //     OP_INDEX_PTR_U8 / _SET_PTR_U8**
                                        //   （`Ptr[i32]` / `Ptr[u8]` 下标特化）
                                        // v3.2.38（2026-11-12）—— 新增 opcode
                                        //   **OP_INDEX_PTR_F32 / OP_INDEX_SET_PTR_F32**
                                        //   （`Ptr[f32]` 的 `p[i]` 特化，iABC）
                                        // v3.2.37（2026-11-12）—— **OP_CSTRUCT_DEF 的字段表
                                        //   加了 2 字节**（bit_offset / bit_width，位域支持）
                                        //   ⇒ 旧字节码按新布局解析会错位，必须 bump
                                        // v3.2.36（2026-11-12）—— 新增 opcode
                                        //   **OP_SET_PTR_INNER_CDEF**（iABx）：
                                        //   `Ptr[Ptr[cstruct]]` 的内层 cstruct 定义标注，
                                        //   使 `var x = pp[0]` 自动带上 elem_cdef
                                        // v3.2.35（2026-11-11）—— 新增 opcode
                                        //   **OP_SET_PTR_CDEF**（iABx）：给 `Ptr[cstruct]`
                                        //   标上元素类型定义（`ObjCStructDef*` 存在指针对象里），
                                        //   使 `p[0]` 能按元素大小造 cstruct 视图。
                                        // v3.2.34（2026-11-11）—— 新增 opcode
                                        //   **OP_SET_PTR_SPEC**（iABC + 自定界类型规格）：
                                        //   给 FFI 指针标注**完整**的元素类型树
                                        //   （`Ptr[Ptr[u8]]` 的第二层 u8 因而保住，
                                        //    `pp[0]` 读出来自带下一层，不必靠 codegen
                                        //    在每个"值落点"补标注）。末尾追加 ⇒ 既有编号
                                        //    不变，但旧构建不认识 ⇒ 仍必须 bump ✓
                                        // v3.2.33（2026-11-11）—— 新增 2 条 opcode
                                        //   **OP_CSTRUCT_ARR_GETF / OP_CSTRUCT_ARR_SETF**
                                        //   （cstruct 数组的「索引 + 字段」融合读写：
                                        //    `a[i].x` 原先每次 `a[i]` 都 gc_alloc 一个视图对象，
                                        //    20 万顶点 × 4 字段实测 52ms vs 手写 write_float 9ms；
                                        //    见 LenoDocsSrc/site/archive/密集数据与FFI能力评估_2026-11-11.html）。
                                        //   编码 iABC + 紧随 EXTRAARG（24 位字段索引）。
                                        //   **opcode 集合变了**：追加在枚举末尾 ⇒ 既有编号不变，
                                        //   但新字节码含旧构建不认识的 opcode ⇒ 仍必须 bump ✓
                                        // v3.2.32（2026-11-11）—— OP_STRUCT_DEF 的 `Array` 字段
                                        //   在"无元素 struct 名"时**多 1 字节标量元素类型**
                                        //   （Array[int] 的 int）。jsons.fill 逐元素转换要用它；
                                        //   变长尾随字节 ⇒ 旧构建会把下一条指令当数据头 ⇒ 整体失效
                                        // v3.2.31（2026-11-10）—— OP_STRUCT_DEF 尾部加
                                        //   has_enum_sig（带载荷 enum 的成员/参数名签名）
                                        // v3.2.30（2026-11-10）—— 新增 4 条字段宽索引 opcode
                                        //   （OP_GET_FIELD_W / OP_SET_FIELD_W / OP_GET_FIELD_FAST_W /
                                        //    OP_GET_FIELD_ADDR_W：字段索引 > 255 时用 C=0 +
                                        //    紧随 EXTRAARG 的 24 位索引）。末尾追加 ⇒ 既有编号不变，
                                        //    但旧构建不认识这 4 个 opcode ⇒ 整体失效 ✓
                                        //   （跨模块 extend：给已存在的 struct 追加方法；末尾追加 ⇒
                                        //    既有编号不变，但旧构建不认识这个 opcode ⇒ 整体失效）
                                        //   上一版 v3.2.27（0x0003021B）OP_MATH_FAST 新增子操作码
                                        //   **MATHF_ABSI**（int 版绝对值）；C 字段是子操作码 ⇒ 旧 VM 读到
                                        //   新值会落到 default 返回 null（静默错值 ✗）⇒ 必须整体失效
                                        //   再上一版 v3.2.26（0x0003021A）新增 opcode OP_MATH_FAST
                                        //   （maths.* 纯数值函数的编译期内联；末尾追加 ⇒ 既有编号不变，
                                        //    但旧构建不认识这个 opcode ⇒ 必须整体失效；模块缓存同步升 ✓）
                                        //   再上一版 v3.2.25（0x00030219，2026-10-30）新增 OP_FIN_GOTO
                                        //   （break/continue 穿过 try-finally 的续跳；末尾追加 ⇒ 编号不变，
                                        //    但新字节码含旧构建不认识的 opcode ⇒ 必须整体失效；
                                        //    同时 END_TRY 新增 A=3/A=4 两种收尾语义）
                                        // ⚠ **bump 之后必须重跑 build_vm.bat**：`-p` 打包是
                                        //   把 .lenb 贴到 `build\leno_vm.exe` / `leno_vm_gui.exe`
                                        //   尾部，那两个运行时是**独立编译**的二进制 —— 不重编就会
                                        //   在跑打包产物时报「内存反序列化失败: 5」（5 =
                                        //   SERIALIZE_ERR_VERSION），而打包那一步还报"成功"✗
                                        //   （实测踩过：assert/test_cli_script_args 第 ⑦ 项）
// v3.2.23（2026-10-12，T17 ①）—— **字符串 interning**（历史条目，值已被 v3.2.24 取代）：
                                        //   字符串载荷段新增**两种编码**：
                                        //     · 新串：`u32 len`（高位 = 0）+ XOR 载荷（与旧版逐字节相同）
                                        //     · 重复：`u32 (len | 0x80000000)` + `u32 id`
                                        //   （实测重复率：minilang 54.7% / pvz 84.5%，见
                                        //     LenoDocsSrc/site/待办与路线图.html §T17 ⇒ 省下这部分载荷 ✓）
                                        //   **格式变了 ⇒ 必须 bump**：旧构建读新文件时会把
                                        //   `len|0x80000000` 当成**长度**（21 亿）去读 ⇒ 越界/错读 ✗；
                                        //   新构建读旧文件则永远见不到高位（旧文件全是新串 ✓ 其实兼容，
                                        //   但按惯例一起失效，避免"单向兼容"的隐性假设 ✓）
                                        //   ⇒ LENO_MODCACHE_VERSION 同步升 ✓
                                        // v3.2.22 - **破坏性语义变更**（切片口径统一）：native
                                        //   `slice`/`byte_slice` 由"左闭右开"改成**闭区间**、
                                        //   `sub_str` 删除改名 `take`、`OP_SLICE` 的负索引改为
                                        //   "负起点从末尾数 / 负终点给空串"。
                                        //   字节码**格式一字未改**（无新 opcode、无编码变化、
                                        //   codegen 未动）⇒ 严格说不必 bump；**但仍 bump**，因为
                                        //   旧缓存（.lenomc/.lenb）里可能烙着 `sub_str` 这个方法名
                                        //   ⇒ 新 VM 上会**运行期**报"方法不存在"；失效重编后
                                        //   在**编译期**就报出来（响的 ✓）。判据：语义/API 破坏性
                                        //   变化 ⇒ 作废旧缓存（与 v3.2.12 的"指令序列变了"同类）
                                        //   ⇒ LENO_MODCACHE_VERSION 同步升 ✓
                                        // v3.2.21 - 新增 opcode **OP_STR_APPEND**（字符串自追加，
                                        //   可原地：`s = s + e` 由编译器特化，把 O(n²) 摊平成 O(n)；
                                        //   发射条件见 codegen_stmt.c 的 str-append 分析）
                                        //   **opcode 集合变了**：按惯例追加在枚举末尾（既有编号
                                        //   全部不变 ⇒ 旧 .lenb 在新 VM 上照旧可跑），但**仍必须
                                        //   bump** —— 新字节码含旧构建不认识的 opcode，而旧构建会按
                                        //   magic+version 校验通过、直接加载并跳转发散（0xC0000005）。
                                        //   判据与先例同 v3.2.0 / v3.2.13 / v3.2.19。
                                        //   ⇒ LENO_MODCACHE_VERSION 同步升（模块字节码里同样含 opcode）
                                        // v3.2.20 - CMPJMP 族立即数 int8 → int16（用第二个字的
                                        //   后 2 字节；原为填充）
                                        // v3.2.19 - 新增 OP_CMPJMP_EQ（`==` 进 CMPJMP 融合族；
                                        //   `!=` 复用同一条、翻转极性位）
                                        // v3.2.18 - `return <非裸变量>` 也直落返回寄存器（T30：
                                        //   与"带析构"那条路径逐字同口径，省掉一条 MOV）。
                                        //   判据同 v3.2.12：指令序列变了 ⇒ 整体失效重编译 ✓
                                        // v3.2.17 - 复合赋值右值是裸变量时直取寄存器（T29：
                                        //   去掉 `x += b` 里那条白搬的 MOV）。判据同 v3.2.12：
                                        //   同源码发射的指令序列变了 ⇒ 整体失效重编译 ✓
                                        // v3.2.16 - OP_FOR_PREP / OP_FOR_LOOP 各加一个 flags 字节
                                        //   （8 → 9 字节）：起止/步长是小整数字面量时**直接编进
                                        //   指令字段**，省掉每次进循环的那两条 LOADI
                                        //   （`for N` 4 条 → 2 条、`for 1 {}` 4 条 → 2 条）。
                                        //   **同源码发射的指令序列与长度都变了** ⇒ 旧产物虽仍可跑
                                        //   但既不省指令、长度表也对不上（反汇编/校验会错位）
                                        //   ⇒ 整体失效重编译 ✓（判据同 v3.2.12）
                                        // v3.2.15 - 复合赋值（`x += expr` 等）按静态类型选特化
                                        //   算子（原先非立即数路径一律通用 OP_ADD/SUB/MUL/DIV ✗）。
                                        //   **判据同 v3.2.12**：同源码发射的指令序列变了
                                        //   （`x += b` 从 `MOV+OP_ADD` 变成 `OP_ADD_F`）⇒ 旧产物
                                        //   虽仍可跑但带着未特化的代码 ⇒ 整体失效重编译 ✓
                                        // v3.2.14 - 新增 OP_INDEX_SET_ARRAY_IMM（数组下标**写**
                                        //   的立即数版，补齐读路径 OP_INDEX_ARRAY_IMM 的另一半）。
                                        //   判据同 v3.2.13：opcode 集合变了 ⇒ 追加在枚举末尾
                                        //   （既有编号不动）但**仍必须 bump** ✓
                                        // v3.2.13 - 新增字典索引特化 opcode（OP_INDEX_DICT_INT /
                                        //   OP_INDEX_SET_DICT_INT）
                                        // v3.2.12 - finally 体内的 `break`/`continue` 跳出时，
                                        //   codegen 在其 JMP 前补发 **OP_END_TRY A=2**
                                        //   （离开 finally：注销 try 注册 + 丢弃在飞异常）
                                        //   **为什么升**：同源码发射的指令序列变了（多出 A=2 的
                                        //   END_TRY，旧产物里没有）⇒ 按登记表判据整体失效重编译 ✓
                                        //   见 codegen_stmt.c 的 AST_BREAK / 09_exception.inc
                                        // v3.2.11 - `try { … } finally { … }`（**无 catch 体**）的
                                        //   OP_TRY 改用 **A=1** 标记"Bx 指向的是 finally 块"
                                        //   **为什么升**（与实例十二/十三/十七同判据：同源码发射
                                        //   不同指令）：旧产物里 A 恒为 0 ⇒ 新 VM 会把它当
                                        //   catch handler 处理 —— 与旧行为一致（异常照样被静默
                                        //   吞掉），所以不是"读不了"，而是"拿不到修复"；按登记表
                                        //   判据（同源码 → 不同指令）照样整体失效重编译 ✓
                                        //   见 codegen_stmt.c 的 gen_try 与 run/09_exception.inc
                                        // v3.2.10 - 跨模块 struct 方法**默认参数**补齐 + 关联常量
                                        //   负值 + enum 形参 / 跨模块别名解析（2026-10-02）
                                        //   **为什么升**（与实例十二/十三/十七同判据：编译期推断/
                                        //   求值语义变化 ⇒ 同源码发射不同指令）：
                                        //   ① 跨模块 `s.get()` 原本**不补**默认值（VM 按未初始化
                                        //      槽位读形参 ⇒ 静默垃圾）⇒ 现在补齐 = 多发射取值指令
                                        //      + `expected` 变大（同一份源码、字节码不同 ✗）；
                                        //   ② 负值关联常量（`const NEG = -1`）原先跨模块折叠成
                                        //      null、现在折叠成 -1 ⇒ 常量表里的**值**变了；
                                        //   ③ `x as 跨模块别名` / `x is 跨模块别名` 原先拿"不存在的
                                        //      struct 名"比对（静默 null / false），现在按别名真身
                                        //      （`Array[int]` 等）比对 ⇒ 类型描述符常量变了。
                                        //   三者都让"旧产物跑在新 VM 上结果不同" ⇒ 整体失效重编译 ✓
                                        //   （`.lenomc` 同判据（模块内联的调用点也含这些指令）⇒ 同步升）
                                        // v3.2.9 - `files.read` / `files.write` 改**二进制打开**
                                        //   （原先是文本模式）—— 文本模式会**静默翻译行尾**：
                                        //   写时每个 `\n` → `\r\n`、读时 `\r\n` → `\n`。两者
                                        //   **配对**时"看着没事"（对称翻译、纯 CRLF 文件往返居然
                                        //   一致 ✗ 迷惑性极强），但任何"读 → 改 → 写回"都会把
                                        //   **LF 文件变成 CRLF**（实测 6 字节 → 9 字节）✗
                                        //   **为什么升**：native 方法**语义变了** ⇒ 同一份源码在
                                        //   旧/新产物下**写出的文件字节不同**（与实例十二/十三/十七
                                        //   同判据：求值语义变化）⇒ 旧 `.lenb` / `entry_*.lenb`
                                        //   必须整体失效重编译。`.lenomc` / `.lenosymc` 不含该语义
                                        //   （不涉及常量折叠与符号内容）⇒ 不动 ✓
                                        // v3.2.8 - **内置函数** `_exec` 的返回形态由 `[output, code]`
                                        //   二元数组（`Array[any]`）改为 `ExecResult{ string output,
                                        //   int code }` 结构体（字段类型编译期已知）。
                                        //   **为什么升**：同实例十二/十三/二十二 —— native 方法的
                                        //   返回形态变了（这次是**内置**通道）⇒ 旧 `.lenb` 里
                                        //   `r[0]` / `r[1]` 的位置取值语义失效、同源码取值指令也不同
                                        //   ⇒ 旧产物必须整体失效重编译。
                                        //   顺带：内置通道新增了**返回规格**（`native_register_meta_spec`）
                                        //   —— 此前它只有 Kind 槽，连 `ExecResult` 这种带字段的类型
                                        //   都表达不了。
                                        // v3.2.7 - `regexs.find_all` 的返回形态由 `Array[Dict]`
                                        //   （裸 Dict：键 start/end 是 int、text 是 string，
                                        //   类型不齐 ⇒ 取值只能拿到 any）改为 `Array[RegexMatch]`
                                        //   结构体（字段类型编译期已知）。**为什么升**：与实例十三
                                        //   （`dirs.stat` 改 `DirInfo`）**同一判据** —— native 方法的
                                        //   **返回形态变了** ⇒ 旧 `.lenb` 里 `m["text"]` 那句按字典
                                        //   取值的语义失效、同源码的取值指令也不同 ⇒ 旧产物必须
                                        //   整体失效重编译（opcode 集合 / 字节布局都没动，
                                        //   动的是"求值语义 + 编译期推断"）。
                                        // v3.2.6 - 链接（junction / symlink）口径 + `stat.mtime`：
                                        //   `walk` **不再递归进链接**（只列，口径同 find）、
                                        //   `delete(链接)` **只摘链接**（原先会透过链接删掉 target
                                        //   里的内容 = 数据丢失）、`stat.mtime` 在 Windows 由恒 0
                                        //   改为真实 Unix 秒。**为什么升**：同一份源码的**求值结果
                                        //   变了**（walk 的条目集合 / mtime 的值 / delete 的语义）
                                        //   ⇒ 旧 `.lenb` 跑在新 VM 上结果不同（实例十二/十三 同判据）
                                        // v3.2.5 - **删除 native 方法 `dirs.size()`**（入口收敛到
                                        //   `dirs.stat(p).size`）+ 允许 native struct 名当类型标注。
                                        //   **为什么升**：前者是**移除一个 native 方法** —— 旧
                                        //   `.lenb` 里那句 `dirs.size(...)` 在新 VM 上会因"模块里
                                        //   没有该方法"而失败 ⇒ 必须整体失效重编译（后者"放宽类型
                                        //   标注"本身不改产物、不需要升，见实例十四）
                                        // v3.2.4 - `dirs.stat` 返回形态由无类型 `Dict` 改为
                                        //   `DirInfo` 结构体（字段类型编译期已知）。同 v3.2.3 的
                                        //   判据：opcode 集合 / 字节布局都没变，变的是**求值语义
                                        //   + 编译期推断**（旧 `.lenb` 里 `st["size"]` 语义失效、
                                        //   同源码的取值指令不同）⇒ 旧产物整体失效重编译
                                        // v3.2.3 - native 返回类型规格 + `dirs.walk` 返回形态改
                                        //   为 `Array[DirEntry]`（见上）。**opcode 集合与字节布局
                                        //   都没变**，但**求值语义 + 编译期推断都变了**：同一份
                                        //   `.leno` 源码现在会推出不同的类型 ⇒ 发射的指令不同
                                        //   （索引用 `OP_INDEX_*` vs 字段访问）；旧 `.lenb` 里那句
                                        //   `walk` 的返回值也从"三元组数组"变成"结构体数组"
                                        //   ⇒ 旧产物必须整体失效重编译（同 实例九③ 判据）
                                        // v3.2.2 - 新增 opcode OP_TYPE_CHECK_SPEC /
                                        //   OP_AS_CAST_SPEC（递归类型规格，见上）
                                        // v3.2.1 - 过渡版：OP_TYPE_CHECK_DICT / OP_AS_CAST_DICT
                                        //   （已被 v3.2.2 取代并删除，见上）
                                        // v3.2.0 - 新增 opcode OP_INDEX_SET_ARRAY_INT（见上）
                                        // v3.1.0 - 新增 CONST_TAG_DEAD_FUNCTION（DCE 裁剪，见上）
                                        // v3.0.2 - 行号表改 RLE+varint（见上面 v3.0.2 条目）
                                        // v3.0.0 - 寄存器式字节码：定长 4 字节指令，
                                        //   OpCode 枚举完全重写，旧 .lenb 全部失效
                                        //   读回来即悬空；owned 的还会被下个进程 free ⇒ 堆破坏）；
                                        //   空 chunk 的表示由 5×u32(20B) 改为 4×u32+u8(17B)，与
                                        //   deserialize_chunk_data 的读取逐字节对齐。
                                        //   两者都改变了对既有 .lenb 的读法（旧文件含其一即被错读/
                                        //   还原出悬空指针），故必须 bump：让旧 .lenb / entry_*.lenb
                                        //   整体失效重编译。
                                        // v2.6.0 - 新增 OP_CMPJMP_LI_INT（local vs 立即数比较+跳转）
                                        //   追加在枚举末尾，既有 opcode 编号全部不变；
                                        //   但仍要 bump：新字节码含旧构建不认识的 opcode
                                        //   注意：改变 opcode 集合/编号/操作数编码后必须 bump 本版本号，
                                        //   否则旧构建会按 magic+version 校验通过、直接加载含未知 opcode 的
                                        //   entry_*.lenb 并跳转发散（0xC0000005）；反之亦然
#define LENO_BIN_EXT        ".lenb"

// 模块编译缓存格式（.lenomc）—— 跨运行的模块编译产物缓存
// ⚠ 版本号登记表：LenoDocsSrc/site/单一事实来源与重复实现收敛.html 第七节（与 .lenb 同源改动要一起评估）
#define LENO_MODCACHE_MAGIC    0x434D4E4C  // "LNMC" little-endian
// v14：模块符号表记录 `async` 标记（ModuleFuncSymbol.is_async / ModuleStructMethod.is_async）。
//      旧缓存没有这两位 ⇒ 跨模块 async 会被当成普通函数（同步调用、返回值不是 Future），
//      所以必须**作废旧缓存**。
// v13：ObjFunction 增加 is_async（运行期判定"调用即建协程"用）。旧缓存里的函数对象缺这个
//      字段 ⇒ async 函数的**间接调用**（`var f = w; f()`、当参数传、绑定方法）会退回同步执行、
//      静默错值，所以必须**作废旧缓存**。
// v45（2026-11-09）：OP_STRUCT_DEF 的字段元数据多一个 `element_struct_name`
//   （见 LENO_BIN_VERSION v3.2.29）。模块字节码里是同一份布局 ⇒ 必须同步升，
//   否则旧 .lenomc 会被当成新格式读，字段定义整体错位。
// v61（2026-12-05）：header 的依赖段从「u32 数量 + 逐项路径」改成
//   「u32 数量 + 逐项（路径 + 源文件大小 u64 + 源文件哈希 u64）」，且列表内容从
//   **直接依赖**改成**编译那一刻的整条源码闭包快照**。
//   为什么必须（实测，LenoIDE）：旧判定是「读依赖**当前**的 .lenomc 头 vs 依赖当前源码」。
//   当依赖在**同一轮里先被重编译**（入口先 import 它、后 import 父模块）时，读到的是
//   刚刷新的快照 ⇒ 判"成立" ⇒ 父模块旧字节码被复用（IdeApp 中间加一个字段后，读新字段
//   拿到的是 console 的 Edit）。闭包快照是父模块**编译时**的事实，与 import 顺序无关。
//   旧缓存里没有这段 ⇒ 必须整体失效重编。
// v64（2026-12-13）：同 LENO_BIN_VERSION v3.2.47 —— enum 成员 / struct 常量 / face 方法数 u8 ⇒ u16。
#define LENO_MODCACHE_VERSION  0x00000041  // v64 - enum 成员 / struct 常量 / face 方法数 u8 ⇒ u16
                                           // v63 - struct ctor/dtor 下标 u8 ⇒ u16
                                           // v62 - struct/extend 方法数 u8 ⇒ u16
                                           // v61 - 依赖段改为「源码闭包快照」（路径+大小+哈希）
                                           // v60 - 别名符号新增泛型形参名
                                           //   （ModuleAliasSymbol.type_params/type_param_count）：
                                           //   跨模块 `use m.Stack` 才认得出"这是泛型别名" ✓
                                           //   ⇒ 旧缓存里的别名条目少这段，必须重编
                                           // v59 - 同 LENO_BIN_VERSION v3.2.44（RegexMatch 字段
                                           //   顺序变了 ⇒ 旧 .lenomc 里的字段号会读错一格）
                                            // v58 - 同 LENO_BIN_VERSION v3.2.43（类型规格新增
                                            //   TYPE_FUNCTION：函数签名随指令尾随字节走）
                                            // v57 - 同 v3.2.42（OP_STRUCT_DEF 字段元数据追加
                                            //   ARRAY/DICT 的递归类型规格）
                                            // v56 - 同 LENO_BIN_VERSION v3.2.41（OP_STRUCT_DEF
                                            //   字段元数据追加 Dict 键/值类型 ⇒ 布局变了）
                                            // v55 - 同 LENO_BIN_VERSION v3.2.40（新增 opcode
                                            //   OP_TLS_DECL ⇒ 模块字节码里同样含它）
                                            // v54 - 同 LENO_BIN_VERSION v3.2.39（新增 opcode
                                            //   OP_INDEX_PTR_I32 / _U8 族）
                                            // v53 - 同 LENO_BIN_VERSION v3.2.38（新增 opcode
                                            //   OP_INDEX_PTR_F32 / OP_INDEX_SET_PTR_F32）
                                            // v52 - 同 LENO_BIN_VERSION v3.2.37（OP_CSTRUCT_DEF
                                            //   字段表 +2 字节 ⇒ 含 cstruct 的模块缓存必须重编）
                                            // v51 - 同 LENO_BIN_VERSION v3.2.36（新增 opcode
                                            //   OP_SET_PTR_INNER_CDEF ✓）
                                            // v50 - 同 LENO_BIN_VERSION v3.2.35（新增 opcode
                                            //   OP_SET_PTR_CDEF ⇒ 模块字节码里同样含它 ✓）
                                            // v49 - 同 LENO_BIN_VERSION v3.2.34（新增 opcode
                                            //   OP_SET_PTR_SPEC ⇒ 模块字节码里同样含它 ⇒
                                            //   同步升 ✓）
                                            // v48 - 同 LENO_BIN_VERSION v3.2.33（新增 2 条 opcode
                                            //   OP_CSTRUCT_ARR_GETF / OP_CSTRUCT_ARR_SETF ⇒
                                            //   模块字节码里同样含 opcode ⇒ 同步升 ✓）
                                            // v47 - 同 LENO_BIN_VERSION v3.2.32（OP_STRUCT_DEF 的
                                            //   Array 字段尾部多 1 字节标量元素类型 ⇒ 模块字节码的
                                            //   元数据布局变了，旧 .lenomc 读进来会整体错位 ⇒
                                            //   整体失效重编译 ✓）
                                            // v46 - 同 LENO_BIN_VERSION v3.2.31（OP_STRUCT_DEF 尾部
                                            //   加 has_enum_sig ⇒ 模块字节码的元数据布局变了，
                                            //   旧 .lenomc 读进来会整体错位 ⇒ 整体失效重编译 ✓）
                                            // v45 - 同 LENO_BIN_VERSION v3.2.30（新增 4 条字段宽索引
                                            //   opcode ⇒ 模块字节码里含旧构建不认识的指令 ⇒ 整体失效 ✓）
                                            // v44 - 同 LENO_BIN_VERSION v3.2.28（新增 opcode
                                            //   OP_STRUCT_EXTEND ⇒ 模块字节码里含旧构建不认识的
                                            //   opcode，加载后跳转会发散 ⇒ 整体失效重编译 ✓）
                                            // v43 - v3.2.27（OP_MATH_FAST 的子操作码新增
                                            //   MATHF_ABSI ⇒ 旧 VM 读到会返回 null ✗）
                                            // v40 - 同 LENO_BIN_VERSION v3.2.24（新增 opcode
                                            //   **OP_LOCK_REF** ⇒ 模块字节码里含旧构建不认识的
                                            //   opcode，加载后跳转会发散 ⇒ 整体失效重编译 ✓）
                                            // v39 - 同 LENO_BIN_VERSION v3.2.23（**字符串 interning**：
                                            //   字符串载荷段编码变了 ⇒ 旧缓存里的载荷会被新构建按
                                            //   "引用"错读（`len|0x80000000` 当长度）⇒ 必须整体
                                            //   失效重编译 ✓）
                                            // v38 - 同 LENO_BIN_VERSION v3.2.22（切片口径的破坏性
                                            //   语义变更 ⇒ 旧模块字节码里可能烙着 `sub_str` 方法名、
                                            //   且是按旧口径编译的 ⇒ 整体失效重编译）
                                            // v37 - 同 LENO_BIN_VERSION v3.2.21（新增
                                            //   OP_STR_APPEND ⇒ opcode 集合变了，模块字节码
                                            //   也必须整体失效重编译）
                                            // v36 - 同 LENO_BIN_VERSION v3.2.20（CMPJMP 族立即数
                                            //   int8 → int16：操作数编码变了 ⇒ 模块字节码
                                            //   也必须整体失效重编译）
                                            // v35 - 同 LENO_BIN_VERSION v3.2.19（新增
                                            //   OP_CMPJMP_EQ ⇒ opcode 集合变了，模块字节码
                                            //   也必须整体失效重编译）
                                            // v34 - 同 LENO_BIN_VERSION v3.2.18（T30：return
                                            //   直落返回寄存器）
                                            // v33 - 同 LENO_BIN_VERSION v3.2.17（T29：复合赋值
                                            //   右值裸变量直取寄存器）
                                            // v32 - 同 LENO_BIN_VERSION v3.2.16（OP_FOR_PREP /
                                            //   OP_FOR_LOOP 各加 flags 字节 ⇒ 模块 chunk 里
                                            //   同样含这两条指令）⇒ 同判据整体失效重编译 ✓
                                            // v31 - 同 LENO_BIN_VERSION v3.2.15（复合赋值按
                                            //   静态类型选特化算子）
                                            // v30 - 同 LENO_BIN_VERSION v3.2.14（新增
                                            //   OP_INDEX_SET_ARRAY_IMM）
                                            // v29 - 同 LENO_BIN_VERSION v3.2.13（模块 chunk 里
                                           //       同样含 opcode ⇒ 新增 OP_INDEX_DICT_INT /
                                           //       OP_INDEX_SET_DICT_INT 后必须整体失效重编译 ✓）
                                           // v28 - 同 LENO_BIN_VERSION v3.2.12（finally 体内
                                           //       break/continue 的 OP_END_TRY A=2：模块 chunk
                                           //       里同样含 try/finally ⇒ 同判据整体失效 ✓）
                                           // v27 - 同 LENO_BIN_VERSION v3.2.11（try/finally 的
                                           //       OP_TRY A=1：模块 chunk 里同样含 try/finally
                                           //       ⇒ 同判据、同步整体失效 ✓）
                                           // v26 - 同 LENO_BIN_VERSION v3.2.10（跨模块 struct 方法
                                           //       默认参数补齐值指令 + 负关联常量折叠值 +
                                           //       跨模块别名的类型描述符）—— 模块内联的调用点
                                           //       同样含这些指令 ⇒ 同判据整体失效 ✓
                                           // v25 - 同 LENO_BIN_VERSION v3.2.8（`_exec` 改返回
                                           //       `ExecResult`：模块字节码里同样含"按返回类型
                                           //       推断发射的取值指令"）
                                           // v24 - 同 LENO_BIN_VERSION v3.2.7（`regexs.find_all`
                                           //       改返回 `Array[RegexMatch]`：模块字节码里同样含
                                           //       "按返回类型推断发射的取值指令"）
                                           // v23 - 同 LENO_BIN_VERSION v3.2.6（walk / delete 的
                                           //       链接口径 + stat.mtime：模块字节码里同样有那几次
                                           //       模块方法调用）
                                           // v22 - 同 LENO_BIN_VERSION v3.2.5（删除
                                           //       `dirs.size()`：模块字节码里同样可能有那次
                                           //       模块方法调用）
                                           // v21 - 同 LENO_BIN_VERSION v3.2.4（`dirs.stat` 改返
                                           //       回 `DirInfo` 结构体：模块字节码里同样含"按返回
                                           //       类型推断发射的取值指令"）
                                           // v20 - 同 LENO_BIN_VERSION v3.2.3（native 返回类型
                                           //       规格 + `dirs.walk` 返回 `Array[DirEntry]`：
                                           //       模块字节码里同样含"按推断类型发射的指令"与那句
                                           //       walk 调用，旧缓存里烙的是旧推断）
                                           // v19 - 同 LENO_BIN_VERSION v3.2.2（类型检查改走
                                           //       递归类型规格：新增 OP_TYPE_CHECK_SPEC /
                                           //       OP_AS_CAST_SPEC 且带变长尾随字节，
                                           //       模块字节码里同样含 opcode 与判定语义）
                                           // v18 - 同 LENO_BIN_VERSION v3.2.1（新增 opcode
                                           //       OP_TYPE_CHECK_DICT / OP_AS_CAST_DICT +
                                           //       Array[T] 容器种类的逐元素校验收紧）
                                           // v17 - 同 LENO_BIN_VERSION v3.2.0（新增 opcode
                                           //       OP_INDEX_SET_ARRAY_INT：模块字节码里同样
                                           //       含 opcode，旧构建读到即跳转发散）
                                           // v16 - 同 LENO_BIN_VERSION v3.1.0（新增
                                           //       CONST_TAG_DEAD_FUNCTION 常量标签：模块字节码
                                           //       里同样用这份常量序列化实现）
                                           // v15 - 同 LENO_BIN_VERSION v3.0.2（行号表改 RLE+varint：
                                           //       函数/模块字节码里同样带行号表，旧缓存按
                                           //       旧布局读 ⇒ 行号表整段错位）
                                           // 上一版 v14 - 同 LENO_BIN_VERSION v3.0.1（OP_STRUCT_INIT
                                           //       多 3 字节 module_slot16 操作数，模块字节码里
                                           //       同样存在，旧构建按旧长度推进会错位）
                                           // v11 - 寄存器式字节码，与 LENO_BIN_VERSION v3.0.0 同步
                                           //       指纹）。模块字节码里烙着 native 方法签名 /
                                           //       模块常量 / 实例方法表 / 求值语义等**没有源文件**
                                           //       的编译期输入，只看 src_hash+dep_hash 会漏整类
                                           //       失效（实测：静默错误代码）。**不**跟升
                                           //       LENO_BIN_VERSION：.lenb 的字节布局未改，
                                           //       字段只加在 .lenomc 自己的 header 上。
                                           // v9 - 同 LENO_BIN_VERSION v2.7.3（OP_STRUCT_INIT 追加
                                          //      mod_space + mod_slot 操作数 —— 模块字节码里同样存在，
                                          //      旧构建按旧长度推进会错位）。
                                          // v8 - 同 LENO_BIN_VERSION v2.7.2（Phase 1：扫描阶段 enum
                                          //      求值改由真解析器执行）—— 模块产物里可能烙着错值。
                                          // v7 - 同 LENO_BIN_VERSION v2.7.1（求值语义修正）。
                                          // v6 - 不再序列化 ObjFFIPointer（原始地址跨进程无意义：
                                          //      owned 的还会被下个进程 free ⇒ 堆破坏）。旧缓存里
                                          //      可能存着这种指针，必须整体失效重编译。
                                          //      同一处改动同时把 LENO_BIN_VERSION 升到 v2.7.0。
                                          // v5 - 与 LENO_BIN_VERSION v2.6.0 同步（新增 OP_CMPJMP_LI_INT）
#define LENO_MODCACHE_EXT      ".lenomc"

// 常量类型标签
#define CONST_TAG_NULL       0x00
#define CONST_TAG_TRUE       0x01
#define CONST_TAG_FALSE      0x02
#define CONST_TAG_INT        0x03
#define CONST_TAG_FLOAT      0x04
#define CONST_TAG_STRING     0x05
#define CONST_TAG_FUNCTION   0x06
#define CONST_TAG_BIGINT     0x07
#define CONST_TAG_RANGE      0x08
#define CONST_TAG_ARRAY      0x09
#define CONST_TAG_DICT       0x0A
#define CONST_TAG_ENUM_DEF   0x0B
#define CONST_TAG_STRUCT_DEF 0x0C
#define CONST_TAG_CSTRUCT_DEF 0x0D
#define CONST_TAG_FACE_DEF   0x0E
#define CONST_TAG_MODULE    0x0F
#define CONST_TAG_FFI_PTR   0x10
#define CONST_TAG_CLOSURE   0x11
#define CONST_TAG_FFI_LIB   0x12
#define CONST_TAG_MODULE_REF 0x13
#define CONST_TAG_DEAD_FUNCTION 0x14

// 序列化结果
typedef enum {
    SERIALIZE_OK = 0,
    SERIALIZE_ERR_FILE,
    SERIALIZE_ERR_WRITE,
    SERIALIZE_ERR_READ,
    SERIALIZE_ERR_MAGIC,
    SERIALIZE_ERR_VERSION,
    SERIALIZE_ERR_FORMAT,
    SERIALIZE_ERR_MEMORY,
    SERIALIZE_ERR_TYPE,
    SERIALIZE_ERR_CHECKSUM,   // v3（2027-01-01）：body 校验和不符（截断/损坏/被篡改）
} SerializeResult;

// 反序列化上下文
typedef struct {
    uint8_t* data;
    size_t size;
    size_t pos;
    // ---- 字符串去重（interning）读侧表 —— T17 ①（2026-10-12）----
    //   ⚠ 这里**只记"载荷在 data 里的位置"**（不解码、不持有字符串、不额外分配）：
    //     取用时现场 `memcpy + xor_encode_decode` ✓（XOR 是无状态对称变换 ✓）
    //     ⇒ 不需要任何释放逻辑，也不可能读到悬空指针 ✓
    //   id = **下标**（写入侧按"第几次出现的新串"编号 ✓）⇒ 越界即文件损坏 ⇒ fail-closed ✓
    struct { uint32_t off; uint32_t len; }* in_refs;
    uint32_t in_ref_count;
    uint32_t in_ref_cap;
    // ---- 模块包（.lenm）自包含解析 —— ★ 2026-12-31 ----
    //   bundle_local = 1 时，CONST_TAG_MODULE / CONST_TAG_MODULE_REF 走本 ctx 的 local_mods
    //   表解析，**不碰全局 loaded_modules**：.lenm 是自包含、按内容寻址的模块包，
    //   两个「同名/同路径」的 bundle 不能互相复用模块（会覆盖 exports、串状态）；
    //   .lenomc 静态模块缓存仍走全局表（那里按路径去重才是对的）。默认 0 = 老行为。
    int bundle_local;
    struct { char** paths; ObjModule** mods; int count; int cap; } local_mods;
} DeserializeCtx;

// ============================================================================
// 序列化 API
// ============================================================================

// 将 Chunk + Scope 序列化写入文件
SerializeResult chunk_serialize(const char* path, Chunk* chunk, Scope* global_scope);

// 从文件反序列化 Chunk + Scope
SerializeResult chunk_deserialize(const char* path, Chunk* out_chunk, Scope** out_scope);

// ★ 2026-11-17：最近一次**字节码校验失败**的原因（诊断用，空字符串 = 没有记录）。
//   deserialize 只返回错误码，错误码说不出"偏移 1289 起的类型规格 kind 非法"——
//   `.lenb` 损坏时调用方可以在报错后多打一行定位（见 vm_main.c 的 report_lenb_failure）。
const char* serialize_last_verify_error(void);

// 序列化到内存：返回 malloc 的缓冲（调用方负责 free），不落盘
// 返回值 SERIALIZE_OK 时 *out_data / *out_size 有效
SerializeResult chunk_serialize_to_memory(Chunk* chunk, Scope* global_scope,
                                          uint8_t** out_data, size_t* out_size);

// 从内存缓冲反序列化：直接在 data 上解析，不 free 调用方缓冲
SerializeResult chunk_deserialize_from_memory(uint8_t* data, size_t size,
                                              Chunk* out_chunk, Scope** out_scope);

// 检查文件是否是 .lenb 二进制文件
int serialize_is_binary_file(const char* path);

// 获取 .lenb 文件路径（将 .leno 替换为 .lenb，或追加 .lenb）
// 返回值需要调用者 free
char* serialize_get_bin_path(const char* source_path);

// ============================================================================
// 可加载模块包（.lenm）—— ★ 2026-12-30 运行时动态加载外部模块
// ----------------------------------------------------------------------------
// 文件布局: Header + body
//   Magic:   "LENM" (u32)
//   Version: 模块包格式版本（LENO_BUNDLE_VERSION）
//   BinVer:  对应 LENO_BIN_VERSION（字节码/序列化格式，变则重编）
//   AbiVer:  对应 LENO_MODULE_ABI_VERSION（模块调用约定/初始化行为）
//   BodyHash: [u64] body 的 FNV-1a64 校验和（v3 起，2027-01-01）——覆盖 BodyHash 之后
//             的全部字节（版本串 + body），检测下载不完整/磁盘损坏/被篡改的包；
//             实测动机：压测发现「中间字节翻转」能被静默接受（字符串常量里的坏字节
//             不影响结构解析）⇒ 无校验和的包格式无法发现这类损坏 ✗
//   VerStr:  [u32 len][len 字节] 版本号字符串（v2 起；可为空，供 load_pkg 版本协商）
//   body:    serialize_constant 写出的一个完整 CONST_TAG_MODULE（依赖模块递归内联 ✓）
//
// 为什么复用 `CONST_TAG_MODULE` 序列化：它已覆盖 globals / exports / native_imports /
//   init_chunk / export_mappings / use_reexport，且 METHOD 的 module 指针由
//   fix_single_module 统一修复 ⇒ 模块包与入口 .lenb 共用同一份反序列化代码 ✓
// 注意：打包时会给模块 source_path 加 `bundle://<id>/` 前缀，避免与宿主程序里
//   同名模块（同源文件路径）在 loaded_modules 里相撞 ✓
// ============================================================================
#define LENO_BUNDLE_MAGIC       0x4D4E454C   // "LENM" little-endian
#define LENO_BUNDLE_VERSION     0x00000003   // v3（2027-01-01）：header 增加 body 校验和
#define LENO_MODULE_ABI_VERSION 1
#define LENO_BUNDLE_EXT         ".lenm"

// 把模块（连同内联依赖）序列化为 .lenm 模块包；version 为版本号字符串（可为 NULL/空）
SerializeResult module_bundle_serialize(const char* path, ObjModule* mod, const char* version);
// 从内存 / 文件反序列化模块包（含 ABI / 版本校验 + fix_single_module）；out_version 输出
// header 里的版本字符串（调用方负责 free；不需要可传 NULL）
SerializeResult module_bundle_deserialize_from_memory(const uint8_t* data, size_t size,
                                                      ObjModule** out_mod, char** out_version);
SerializeResult module_bundle_deserialize(const char* path, ObjModule** out_mod);
// 只校验模块包能否被本 VM 加载（不注册定义、不初始化模块；modules.verify 用）
SerializeResult module_bundle_verify_from_memory(const uint8_t* data, size_t size);
// .leno → .lenm 路径（与 serialize_get_bin_path 同规则）
char* serialize_get_module_path(const char* source_path);

// 检查 .lenb 缓存是否有效（存在且比源文件新）
int serialize_cache_is_valid(const char* source_path, const char* bin_path);

// 计算源代码的 FNV-1a 哈希
uint64_t serialize_source_hash(const char* source, size_t len);

// ============================================================================
// 模块编译缓存 API（跨运行缓存 import 的 .leno 模块编译产物）
// ============================================================================

// 计算模块缓存文件路径：<cache_dir>/<fnv1a(full_path)>.lenomc
// 返回值需调用者 free
char* module_cache_path_for(const char* full_path, const char* cache_dir);

// 序列化单个模块到缓存文件（含依赖信息收集）
// source: 模块源代码（用于计算 src_hash 做失效判定）
SerializeResult module_cache_serialize(const char* cache_path,
                                       ObjModule* mod,
                                       const char* source);

// 从缓存文件反序列化单个模块
// full_path: 模块绝对规范化路径（用于加入 loaded_modules 与依赖匹配）
// 返回模块对象，失败（缓存不存在/失效/损坏）返回 NULL
ObjModule* module_cache_deserialize(const char* cache_path,
                                     const char* full_path);

// ============================================================================
// 模块源快照 API —— 「这段字节码/符号表当初由哪一版源码编出来，那份源码变了没有」的
// 唯一实现。三处缓存产物（.lenomc / .lenosymc / entry_*.lenb.deps）都只允许调这三个，
// 不要再写第四份比对（见 LenoDocsSrc/site/单一事实来源与重复实现收敛.html 的 Phase 3 / S8）。
// 哈希口径：文本模式读入（Windows 下 CRLF→LF）+ FNV-1a；大小取 stat 的磁盘字节数。
// ============================================================================

// ① 取「当前源文件」的快照。out_size 可传 NULL（跳过 stat）；
//    out_hash 传 NULL 时只取大小。返回 0=成功，-1=读不到
int module_source_snapshot_now(const char* src_path, uint64_t* out_size, uint64_t* out_hash);

// ② 取「已编译版本」的快照：读该模块在 cache_dir 下 .lenomc 的 header。
//    返回 0=成功（out_size/out_hash 被填），-1=拿不到（缓存不存在/损坏/版本不符）
int module_cache_read_source_snapshot(const char* cache_dir, const char* src_path,
                                      uint64_t* out_size, uint64_t* out_hash);

// ③ 判定某个快照是否仍成立：先比大小（check_size=0 时跳过，给只存了哈希的格式用），
//    再比内容哈希；源文件读不到一律判「不成立」（fail-closed）。
//    返回 1=成立，0=不成立
int module_source_snapshot_matches(const char* src_path, uint64_t size, uint64_t hash,
                                   int check_size);

// ③b 缓存依赖的「源码闭包快照」（2026-12-05 起 .lenomc / .lenosymc 共用同一段落布局）
//
// 为什么不再用「递归去读依赖的缓存头」：那是**现场**事实，依赖可能在本轮先被重编译、
// 缓存头已被刷新 ⇒ 旧父缓存照样被判有效（详见 serialize.c 里 LenoCacheSourceSnap 的注释）。
// 现在每个缓存头直接存「编译时看到的整条源码闭包」（每项 path/size/hash），校验时逐项
// 与**当前源码**比对 —— 不受 import 顺序影响，也不需要递归。
typedef struct LenoCacheSourceSnap {
    char* path;        // 源文件绝对路径（malloc，见 leno_cache_closure_free）
    uint64_t size;     // 编译时该源文件的大小（stat 的磁盘字节数）
    uint64_t hash;     // 编译时该源文件的内容哈希（文本模式 + FNV-1a）
} LenoCacheSourceSnap;

// 读某个模块的缓存头，取出「它自己」+「它编译时的闭包快照」：
//   out_self_size/out_self_hash  = 该模块自身源码的编译时快照
//   out_deps/out_dep_count       = 它记录下的整条闭包（不含自己）
// 返回 0=成功（调用方 free），-1=缓存不存在 / 版本不符 / 指纹不符 / 内容损坏
typedef int (*LenoCacheDepReader)(const char* src_path,
                                  uint64_t* out_self_size, uint64_t* out_self_hash,
                                  LenoCacheSourceSnap** out_deps, int* out_dep_count);

// 合并「直接依赖自身快照 + 直接依赖记录的闭包快照」⇒ 去重后的完整闭包。
// ⚠ 只展开一层就够：每个缓存头的依赖段**本身就是闭包**（不是直接依赖）。
// 返回 0=成功（out_entries 由 leno_cache_closure_free 释放），-1=任一依赖读不到（fail-closed）
int leno_cache_closure_collect(const char* const* direct_paths, int direct_count,
                               LenoCacheDepReader reader,
                               LenoCacheSourceSnap** out_entries, int* out_count);

// 逐项与当前源码比对：任何一项变了（或源文件读不到）⇒ 0=失效
int leno_cache_closure_valid(const LenoCacheSourceSnap* entries, int count);

void leno_cache_closure_free(LenoCacheSourceSnap* entries, int count);

// ④ 取「**运行中的可执行文件**」的指纹（size + mtime + 内容 FNV-1a）。
//    返回 >0 = 指纹；0 = 取不到（调用方必须按 fail-closed 处理：把缓存判为失效）。
//
//    为什么需要它（§8.112，2026-09-17）：字节码里烙着**编译期决策**（类型、opcode、名字解析），
//    其中一部分来自**原生模块注册表**（native 方法签名 / 模块常量 / 实例方法表）—— 这些东西
//    **没有源文件**，改一处 C 代码不会让任何 .leno 源快照变化 ⇒ 三个 source snapshot 全都
//    「成立」⇒ 缓存被判有效却已过期 ✗。实测事故：`times.ms()` 的注册由 TYPE_INT 改成
//    TYPE_FLOAT 后，`examples/性能测试/光线追踪对比.leno` 仍用旧缓存的"int 签名"编译
//    ⇒ `t2 - t1` 按整数相减 ⇒ 打印出 10^9 量级的"毫秒"（静默错误代码）。
//
//    做法：直接把**当前 exe 自身**当输入 —— ABI、注册表、编译器语义任何一处改动都必须
//    重新构建 ⇒ 指纹必变 ⇒ 一次覆盖**整类**问题（不必逐张表去枚举，也就不会漏表）。
//    方向是 fail-closed：指纹取不到时调用方须判缓存失效（宁可重编译，不要跑旧码）。
uint64_t cache_runtime_binary_fingerprint(void);

#endif // LENO_SERIALIZE_H
