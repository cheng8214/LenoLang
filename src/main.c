#include "include/lenolang.h"
#include "include/leno_ast.h"
#include "include/leno_lexer.h"
#include "include/leno_parser.h"
#include "include/leno_semantic.h"
#include "include/leno_codegen.h"
#include "include/leno_optimize.h"
#include "include/leno_serialize.h"
#include "include/leno_dce.h"
#include "include/native.h"
#include "include/module_compiler.h"
#include "include/module_loader.h"
#include "include/module_symbol_table.h"
#include "include/module_ast_exports.h"   // S10：AST 导出名提供者 + AST 符号填充器（compiler-only ✓）
#include "include/leno_package.h"
#include "include/platform.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <errno.h>

#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <sys/stat.h>
#else
#include <sys/stat.h>
#include <sys/wait.h>   // WIFEXITED/WEXITSTATUS（pack_vm_check_lenb 解 system() 的返回值）
#include <dirent.h>
#endif

// 版本信息
// ★ 2026-10-08：第二个对外发行版 ⇒ 从 "0.1.0" 改成 "0.1.1" ✓（发行目录 v0.1.1）
// ★ 2026-09-30：第一个对外发行版 ⇒ 从 "1.0.0" 改成 "0.1.0" ✓
//   为什么必须改：`leno --version` 打的就是这个宏 ✓，而发行目录叫 v0.1.0 ✓
//   ⇒ 名实不一致最容易被用户当成"下错包/装错版本" ✗
//   ⚠ 各内置模块自己 `leno.toml` 里的 `version` 是**包的版本**（与编译器版本无关 ✓），不动 ✓
//   ★ 2026-10-02：**唯一事实来源就是这一行** —— 改了要同步这两处（本次就是这样对上的：
//     README 的"版本"行此前还写着 1.0.0，与 `leno --version` 打出的 0.1.0 不一致 ✗）：
//       · README.md 的 `| 版本 | … |` 行
//       · README_EN.md 的 `| Version | … |` 行
//     ⚠ 徽章里**故意不写版本号**（README 顶部那 4 枚）：多一处就要多同步一处 ✗
// ★ 2026-10-10：第三个对外发行版 ⇒ 从 "0.1.1" 改成 "0.2.0" ✓（发行目录 v0.2.0）
//   为什么走 minor 位：这次是**破坏性**语言变更 —— 切片口径统一成**闭区间**
//   （`slice`/`byte_slice` 语义变化）、`sub_str` 删除改名 `take`、`OP_SLICE` 的负索引
//   改成"负起点从末尾数 / 负终点给空串" ⇒ 0.x 的 minor 位在语义上就是 breaking ✓
//   （外部项目（LenoMusic / LenoTrae）已按新口径迁移；详见 LenoDocsSrc/site/待办与路线图.html §七/§八）
// ★ 2026-10-11：第四个对外发行版 ⇒ 从 "0.2.0" 改成 "0.2.1" ✓（发行目录 v0.2.1）
//   为什么走 **patch** 位（与上一次不同 ✓）：**语言规范一字未改** —— 本轮做的是
//   「把**静默错值**变成响的」与「把**话说不到点上**的报错说明白」（A 组八条 + 三处真 bug ✓），
//   没有破坏性语法/语义变更 ✓（v0.2.0 那次是切片口径统一 ⇒ 才走 minor ✓）。
//   ⚠ 但下面三处是**行为变更**（原来静默给错 ⇒ 现在抛错/拒绝 ✓），发布说明里必须写清 ✓：
//     ① `asyncs.all` 遇到**未完成**的 Future ⇒ 抛错（原：静默给 `null` ✗）；
//     ② `_int_or` / `_float_or` 传 `null` ⇒ **取默认值**（原：恒给 0/0.0 ✗）；
//     ③ 跨线程传 struct ⇒ **编译期拒绝**（原：运行期报"字段访问需要结构体对象"、一个字不提线程 ✗）。
//     三条都属于"旧代码若依赖旧行为就会显形"✓ —— 这是本轮**有意**的：静默错值比报错难查得多 ✓。
//     ★ 2026-10-12 回退第 ③ 条（未另行改版本号，见 LenoDocsSrc/site/线程并发能力修复追踪.html 的 TH1）：
//       struct 现在**能**跨线程（深克隆 + 接收侧按定义重建 ✓）⇒ 那条编译期拦截成了**误报**，
//       已撤掉（只留 cstruct ✓）。**0.2.1 已发布**，所以这是发布后的行为放宽 ——
//       对用户是纯加法（原先编译不过的代码现在能过 ✓），不构成破坏性变更 ✓。
//   ⚠ 字节码 / 模块缓存版本**不动** ✓：`src/include/leno_serialize.h` 自 v0.2.0 起**一字未改** ✓
//     （无新 opcode、无编码变化、codegen 未动 ✓；上述行为变更全在**编译期诊断**与
//     **原生模块实现**里 ⇒ 不落进缓存格式 ✓ ⇒ 不必作废任何缓存 ✓）。
//   同步点（唯一事实来源就是下面这一行 ✓）：
//     · README.md 的 `| 版本 | … |` 行
//     · README_EN.md 的 `| Version | … |` 行
//     发行说明落在 LenoDocsSrc/site/待办与路线图.html 末尾（照 v0.2.0 的「**实测** + **版本**」格式 ✓）
// ★ 2026-10-12：第五个对外发行版 ⇒ 从 "0.2.1" 改成 "0.2.2" ✓（发行目录 v0.2.2）
//   为什么走 **patch** 位（与 v0.2.1 同理 ✓）：**没有破坏性语言变更** —— 旧代码按原样跑 ✓
//   （下面的变更要么是**放宽**、要么是"原来静默给错 ⇒ 现在明说"✓）。但**必须写清三类**：
//     ① **语言放宽（纯加法 ✓）**：`m.Pt` 现在能直接在**类型位置**写（原来必须先 `use m.Pt`）
//        —— 语义 = **隐式 `use m.Pt`**（US1，见 LenoDocsSrc/site/类型可见性与use逃生阀修复追踪.html ✓）
//     ② **行为变更（三条，都是"静默错值 ⇒ 响的" ✓ 有意）**：
//        · `asyncs.all([...])` 里若有**失败**的 Future ⇒ **当场抛错**（原：静默给 `null` ✗，
//          错误还要拖到 `asyncs.run()` 才炸；与 v0.2.1 那条"未完成 ⇒ 抛错"同口径 ✓）
//        · `a?.b` 的**可空性跟接收者一致**（原：一律标成可空 ⇒ 非空的 `w?.go()` 也被标可空，
//          传给要非空 `Future` 的 native 会假报"可空值不能直接传" ✗）
//        · `Future` 带上**元素类型** ⇒ `await` 从"只在调用点猜"变成"变量 / 形参 / 字段都能解包" ✓
//          （⚠ 裸 `Future`（不写 `[T]`）元素仍未知 ⇒ `await` 给 `any`，标了返回类型的函数里
//            仍要 `as`；要精确就写 `Future[int]` ✓ —— 与"any 不能赋给任何东西"这条规矩一致 ✓）
//     ③ **字节码 / 模块缓存格式变了（本版唯一一处 ✓）**：
//        `LENO_BIN_VERSION` v3.2.22 → **v3.2.23**、`LENO_MODCACHE_VERSION` v38 → **v39**
//        —— T17 ① **字符串 interning**（重复串只写一次载荷、后续只写 id）⇒ `.lenb` 小
//        **17.8~21%**（实测：sdl_window −21.0% / hello_window −18.9% / pe_analyzer −17.8%）✓
//        ⚠ 旧 `.lenb` / `.lenomc` 会被**版本号挡下、自动失效重编译**（fail-closed ✓），
//          用户**不必手动作废缓存** ✓；但**打包产物要重打**（内嵌的 VM 也要换新版 ✓）
//   同步点（唯一事实来源就是下面这一行 ✓）：
//     · README.md 的 `| 版本 | … |` 行
//     · README_EN.md 的 `| Version | … |` 行
//     发行说明落在 LenoDocsSrc/site/待办与路线图.html 末尾（照 v0.2.0 / v0.2.1 的「实测 + 版本」格式 ✓）
// ★ 2026-10-17：第六个对外发行版 ⇒ 从 "0.2.2" 改成 "0.2.3" ✓（发行目录 v0.2.3）
//   为什么走 **patch** 位：**语言语法 / 语义规范一字未改** —— 本版是「库能力 + 诊断 + 静默错值收口」。
//   ⚠ 但**四处行为变更**（原静默给错 ⇒ 现在编译期拦下）发布说明里必须写清 ✓：
//     ① 跨模块读「没 export 的变量」⇒ **编译错误**（原：静默 null，报错点拖到运行期远处）
//     ② 本文件的 struct 与已导入模块导出的**同名 struct 异形** ⇒ **编译错误**
//        （原：字段索引按本文件的定义算、对象按对方模块的布局建 ⇒ 静默读错字段）；同形只警告
//     ③ 多类型 `case is A, B` 里访问字段 ⇒ **编译错误**（原：按第一个类型算索引 ⇒ 取错/越界崩）
//     ④ LenoSDL3 的 sdl_opts 选项键命名统一（`padY`→`pad_x` 等 9 组）⇒ **旧键不再接受**，
//        报「不认识的选项 + 你是不是想要 X」—— 这是模块 API 迁移，不是语言侧变更 ✓
//   ⚠ **字节码 / 模块缓存格式不动** ✓（`src/include/leno_serialize.h` 自 v0.2.2 起一字未改）；
//     但 exe 换了 ⇒ header 里的 bin_fp（运行中 exe 的指纹）变 ⇒
//     旧 `.lenb` / `.lenomc` / 入口缓存**自动失效重编译**（fail-closed ✓，不必手删缓存 ✓）；
//     **打包（-p）产物请重打**（内嵌的 VM 也换了 ✓）
//   同步点（唯一事实来源就是下面这一行 ✓）：
//     · README.md 的 `| 版本 | … |` 行
//     · README_EN.md 的 `| Version | … |` 行
//     发行说明落在 LenoDocsSrc/site/待办与路线图.html 末尾（照 v0.2.0 / v0.2.2 的「实测 + 版本」格式 ✓）
// ★ 2026-11-16：第七个对外发行版 ⇒ 从 "0.2.3" 改成 "0.2.4" ✓（发行目录 v0.2.4）
//   为什么走 **patch** 位：语言规范**没推倒重来**（老写法绝大多数照跑 ✓），但这一版是本仓库
//   改动最大的一次（v0.2.3 之后 **639 个非合并提交**）—— 语言一口气补齐 **9 项能力**：
//     · 命名实参 `f(b = 2, a = 1)` / 箭头函数 `x => x * 2` / 空值合并赋值 `??=`
//     · `extend`（把 struct 的方法写到别的文件，**跨模块**可用）
//     · `defer`（表达式 + 块形式，块级、逆序、异常安全）
//     · `thread_local var`（每线程状态从库约定升格为语言特性）
//     · 带载荷 enum（`Msg.progress(3, 10)` + `case Msg.progress(d, t)`，含泛型与跨模块）
//     · `union` + 位域（cstruct）、`Ptr[T]` 下标与二级解引用、`@` 注解 + `@optkeys`
//     · 区间 case `case 1:3`、插值格式符 `{x:.2f}`、`1_000_000`、`.5`、原始插值串、`arr[:]`
//     · struct 字段数 255 → **65535**（宽索引指令）；switch 大分支自动成二叉比较树
//     · `Result[T]` / `Option[T]` 统一模块（FS / CSV / SQLite / 解压的错误通道全部收敛）
//   ⚠ 同时有**一批"原来静默 ⇒ 现在报错"**（都是实测的错值，逐条写在发行说明里 ✓）：
//     `for` 遍历 null、enum 成员写逗号、跨行调用链的行首 `(`、模块级变量前向引用、
//     `case 1 to 3`（已废弃，用 `case 1:3`）、`_int("")`、`Array.sort` 比较器返回 bool …
//   同步点（唯一事实来源就是下面这一行 ✓）：
//     · README.md 的 `| 版本 | … |` 行
//     · README_EN.md 的 `| Version | … |` 行
//     发行说明落在 LenoDocsSrc/site/待办与路线图.html 末尾（照 v0.2.0~v0.2.3 的「实测 + 版本」格式 ✓）
//   ⚠ **字节码 / 模块缓存格式变了**（本版必读的一条）：
//     `LENO_BIN_VERSION` v3.2.23 → **v3.2.42**、`LENO_MODCACHE_VERSION` v39 → **v57**
//     —— 新增 opcode 一批（OP_MATH_FAST / OP_STRUCT_EXTEND / Ptr 下标特化 / 宽字段索引 /
//     带载荷 enum 的构造与匹配 …）。旧 `.lenb` / `.lenomc` 会被版本号挡下、
//     **自动失效重编译**（fail-closed ✓，不必手删缓存 ✓）；但**打包产物要重打**（内嵌 VM 也换了 ✓）
// ★ 2026-11-18：第八个对外发行版 ⇒ 从 "0.2.4" 改成 **"0.3.0"**（发行目录 v0.3.0）
//   为什么这次走 **minor** 位（前七次都是 patch）：本版有**破坏性的语言语义变更** ——
//   **非可空类型不能再赋 null**（`T x = null` 从"允许"变成编译错误，要写 `T?`），
//   而且 F2 的四层一起落地（L1 警告 → L2 `T?`→`T` 流失警告 → L3 字面量升错误 → L4
//   `确定非空 == null` 升错误）。老代码里 `Window w = null` 这类写法会当场编不过
//   ⇒ 按 semver 的口径必须让 minor 位动一次，别让用户以为"patch 升级能无痛过"。
//   其余内容（`as func` 两阶段修复、F3 颜色字面量身份、`[requires]` 自我引用修复、
//   分窗重绘、局部重绘删除、11 个同级项目对齐）都是修 bug / 加诊断，逐条写在发行说明里 ✓
//   ⚠ **字节码 / 模块缓存格式变了**（v3.2.42 → **v3.2.43**、v57 → **v58**）：
//    类型规格新增 `TYPE_FUNCTION` 变体（函数签名随指令尾巴走）⇒ 旧 `.lenb` / `.lenomc`
//    会被版本号挡下并**自动失效重编译**（fail-closed ✓）；**打包（-p）产物请重打**（内嵌 VM 也换了 ✓）
//   同步点（唯一事实来源就是下面这一行 ✓）：
//     · README.md 的 `| 版本 | … |` 行 / README_EN.md 的 `| Version | … |` 行
//     · LenoDocsSrc/site/待办与路线图.html 末尾的发行说明
// ★ 2026-12-01：第九个对外发行版 ⇒ 0.3.0 → **0.3.1**（发行目录 v0.3.1）
//   这次走 patch：**没有语言语义变更**，内容集中在「数值正确性 + 模块修补」——
//   · int48/int64 大值静默截断的一批修复（切片/数组下标、字典 int 键、strings 切片与重复、
//     FFI 指针下标、files.tell/len >2GB、排序比较器、strings.format 大宽度/大精度越界）
//   · LenoHw：新增硬件信息应用；磁盘 SMART（NVMe/SATA）、SIO 驱动、单盘身份 diskDesc；
//     Linux 侧补 libhwcore.so
//   · LenoHTTP：慢链路/公网隧道下的两个超时缺陷 —— 大文件发送被 5s 截断、
//     请求头 10s 判 400（并发下行时尤其明显）
//   · regexs/glob/strings：字符类按码点、类首 ']' 作字面量、split 的 limit 被 int 截断
//   · 语义：use 同名类型冲突 / 别名遮蔽 / 非导出 face 跨模块可见性升级为编译错误；
//     符号表缓存依赖校验补**传递闭包**（改叶子模块后不必再手工删缓存）
//   ⚠ 字节码 / 模块缓存格式仍变了（v3.2.43 → **v3.2.44**、v58 → **v60**）：
//     旧 `.lenb` / `.lenomc` 会被版本号挡下并**自动失效重编译**（fail-closed ✓）；
//     **打包（-p）产物请重打**（内嵌 VM 也换了 ✓）
//   同步点（唯一事实来源就是下面这一行 ✓）：
//     · README.md 的 `| 版本 | … |` 行 / README_EN.md 的 `| Version | … |` 行
//     · LenoDocsSrc/_tpl/dl_data.leno 的 VERSION / NOTES，以及 dl/ 下的新 zip
// ★ 2026-12-05：第十个对外发行版 ⇒ 0.3.1 → **0.4.0**（发行目录 v0.4.0）
//   这次走 **minor**：不是纯 patch，有新增能力与模块形态变化 ——
//   · 新模块 **LenoTar**（tar / tar.gz），与 LenoZip 同一套「容器 + 流式编解码」口径
//   · **LenoZlib** 接入原生 zlib，LenoCompress 的 deflate 切原生（Zip 大包提速 10 倍+）
//   · **LenoImage** 编解码全部切原生 stb_image；补 GIF/WebP/JPEG（EXIF 自动转正）/BMP 编码
//   · **LenoCrypto** 算法下沉 crypto_native.dll；补 CSPRNG / HKDF / ChaCha20-Poly1305 / RSA 等
//   · **LenoSDL3** 去掉 SDL3_image 依赖（纹理直传 + 动画走 LenoImage）；UI 字号缩放、
//     缺字回退（韩文/emoji 不再方块）、msgBoxIn 窗口内浮层、菜单 icon_follow_text
//   · **LenoZip** 新增 list(path)：只读中央目录（不解压），列发行包清单用
//   其余 100+ 提交以**静默错误修复**为主（ffi / io / files / rands / regexs / sqlite /
//   asyncs.timeout / dirs / codegen 崩溃 / 诊断口径），逐条见 RELEASE_NOTES.md。
//   ⚠ 字节码 / 模块缓存版本**未变**（仍 v3.2.44 / v60）：旧 `.lenb` 可直接跑；
//     但 `-p` 打包内嵌的 VM 换了，**打包产物请重打**。
//   同步点（唯一事实来源就是下面这一行 ✓）：
//     · README.md 的 `| 版本 | … |` 行 / README_EN.md 的 `| Version | … |` 行
//     · LenoDocsSrc/_tpl/dl_data.leno 的 VERSION / NOTES，以及 dl/ 下的新 zip
// ★ 2026-12-14：第十一个对外发行版 ⇒ 0.4.0 → **0.5.0**（发行目录 v0.5.0）
//   走 **minor**（与 v0.4.0 同理）：**没有破坏性语言语义变更**（老代码按原样跑 ✓），
//   但能力增量与模块形态变化都够大（v0.4.0 之后 73 个提交）——
//   · 语言/编译器：插值串支持 `{{` `}}` 转义字面花括号；struct 方法数 / enum 成员数 /
//     struct 常量数 / face 方法数 **255 → 65535**（u16）；struct/enum/face 定义表、依赖 alias 表
//     改动态扩容（去掉 256 上限）；跨模块类型名解析缓冲 64 → 256（长类型名不再截断）
//   · **LenoSDL3**：`.ui` 声明式 UI（窗口 / 浮层 overlay / 对话框 dialog，属性 schema 单一来源）；
//     编辑器能力套件（代码折叠、行号书签、内建补全、行内色块 + 取色器、查找、缩进参考线、
//     撤销分组、on_key/on_blur/on_click）；事件路由重构（容器命中 → 捕获 + 键盘只投焦点 →
//     焦点身份化 / 弹层栈）；TabControl 可关闭 + 拖拽重排 + 溢出横向滚动；TitleBar 自绘与菜单嵌入
//   · 模块：密码哈希 / Cookie 选项 / 安全 Markdown / SQLite 备份 / 线程句柄；LenoHTTP 静态分发
//     只接受 GET/HEAD（前缀匹配不再越界）；LenoMusic FLAC 大元数据区、LenoImage 打包换机闪退修复
//   · 运行时：模块级 var 跨堆写入改**晋升写屏障**（修线程退出后野指针闪退）；警告也落盘
//   ⚠ **字节码 / 模块缓存格式变了**（v3.2.44 → **v3.2.47**、v60 → **v64**）：
//     方法/成员/常量索引 u8 → u16 ⇒ 旧 `.lenb` / `.lenomc` 会被版本号挡下并**自动失效重编译**
//     （fail-closed ✓）；**打包（-p）产物请重打**（内嵌 VM 也换了 ✓）
//   同步点（唯一事实来源就是下面这一行 ✓）：
//     · README.md 的 `| 版本 | … |` 行 / README_EN.md 的 `| Version | … |` 行
//     · LenoDocsSrc/_tpl/dl_data.leno 的 VERSION / NOTES，以及 dl/ 下的新 zip
#define LENO_VERSION "0.5.6"

// 全局标志
int debugMode = 0;
static int pauseMode = 0;
static int compileMode = 0;
static int moduleMode = 0;   // ★ 2026-12-30：-m/--module 编译为可动态加载的模块包（.lenm）
static const char* g_module_version = NULL;   // ★ 2026-12-31：--module-version= 写入 .lenm header
static int packMode = 0;
static int checkMode = 0;   // --check：完整编译检查（parse + 语义 + codegen，含被 import 的模块），不产出 .lenb、不执行（B12；2026-10-20 修范围）
static int initMode = 0;
static char* debugOutFile = NULL;  // --debug-out 指定的输出文件路径
static char* packOutDir = NULL;    // -o/--pack-dir 指定的打包输出目录（NULL ⇒ <源码目录>/dist）
static int onefileMode = 0;        // --onefile：把原生库与 resource.toml 声明的资源一起内嵌进 exe
int g_use_gui_vm = 0;  // 语义分析阶段检测到 _console(false) 时置为 1

// -p 打包时选哪个 VM 基底（PE 子系统由 prepend 进去的 vm 数据决定，打包后改不了）。
// 优先级：显式开关 > 脚本里的 _console(false) 自动检测 > 默认控制台。
// 只有 Windows 有两个变体（leno_vm.exe / leno_vm_gui.exe），其它平台只有 leno_vm。
#define PACK_CONSOLE_AUTO  0   // 未指定：沿用 g_use_gui_vm（即 _console(false) 自动检测）
#define PACK_CONSOLE_FORCE 1   // --console：强制控制台版
#define PACK_CONSOLE_NONE  2   // --no-console：强制无控制台版（-mwindows）
static int packConsoleMode = PACK_CONSOLE_AUTO;

// ★ 2026-12-26：交叉打包目标平台（`--pack-target=linux-x64` 等）
//   PLATFORM_UNKNOWN（默认）⇒ 宿主平台（保持原行为）；指定后可选对应 VM 基底/平台原生库。
static PlatformType packTargetPlatform = PLATFORM_UNKNOWN;
static int packTargetSpecified = 0;

// 字节码输出重定向辅助（Windows 用 _dup/_dup2 保存/恢复 stdout 句柄）
#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#endif

static FILE* debug_redirect_stdout(const char* filename) {
    if (!filename) return NULL;
    fflush(stdout);
#ifdef _WIN32
    int backup_fd = _dup(_fileno(stdout));
    FILE* backup = _fdopen(backup_fd, "w");
    // UTF-8 路径支持：转宽字符后用 _wfreopen
    wchar_t* wpath = utf8_to_utf16(filename);
    if (wpath) {
        _wfreopen(wpath, L"w", stdout);
        free(wpath);
    } else {
        freopen(filename, "w", stdout);
    }
    return backup;
#else
    FILE* backup = stdout;
    FILE* _r = freopen(filename, "w", stdout); (void)_r;
    return backup;
#endif
}

static void debug_restore_stdout(FILE* backup) {
    if (!backup) return;
    fflush(stdout);
#ifdef _WIN32
    _dup2(_fileno(backup), _fileno(stdout));
    fclose(backup);
    // 恢复 stdout 的行缓冲模式
    setvbuf(stdout, NULL, _IOLBF, 0);
#else
    { FILE* _r = freopen("/dev/tty", "w", stdout); (void)_r; }
    fclose(backup);
#endif
}

// 统一输出全部字节码：主程序 + 所有已加载模块
// 在编译全部完成后调用，确保缓存命中/未命中的模块都能输出
static void debug_dump_all_bytecode(Chunk* main_chunk) {
    FILE* backup = debug_redirect_stdout(debugOutFile);

    // 1. 输出主程序字节码
    if (main_chunk) {
        disassembleChunk(main_chunk, "主程序");
    }

    // 2. 遍历所有已加载模块，输出每个模块的 init_chunk
    int mod_count = loaded_modules_get_count();
    for (int i = 0; i < mod_count; i++) {
        ObjModule* mod = loaded_modules_get(i);
        if (!mod) continue;
        if (mod->init_chunk && mod->init_chunk->len > 0) {
            // ★ 2026-12-21：缓存命中的模块没有编译期 Scope，用导出映射补槽名（导出槽全覆盖）。
            dbg_register_module_names(mod->init_chunk, mod);
            char label[BUFFER_MEDIUM];
            snprintf(label, sizeof(label), "模块: %s (%s)",
                     mod->name ? mod->name : "<unnamed>",
                     mod->source_path ? mod->source_path : "?");
            disassembleChunk(mod->init_chunk, label);
        }
    }

    debug_restore_stdout(backup);
}

// 命令行参数（供 _args() 全局函数使用）
int g_argc = 0;
char** g_argv = NULL;

// 是否"打包版"运行（= 本进程自己就是那个应用 exe，命令行里**没有脚本路径**）。
// ★ 2026-10-17 新增：此前三处（_args / _script / dirs.script_dir）都靠
//   "第一个非选项参数是不是 .exe" 猜这件事 —— 猜法本身是错的（见 sys.c 的说明），
//   这里改成由**入口自己**如实上报：vm_main.c 检测到尾部内嵌 lenb 时置 1；
//   编译器（main.c，永远不可能是打包版）恒为 0。
//   ⚠ 两个入口各自定义一份（main.c 与 vm_main.c 互斥，见 build.sh / build_vm.sh 的源清单）。
int g_packaged_mode = 0;

// 设置控制台编码与 VT 序列支持（Windows）
//   实现集中在 sys.c 的 leno_console_setup：UTF-8 代码页 + ENABLE_VIRTUAL_TERMINAL_PROCESSING
//   （不开 VT 的话 ANSI 颜色/清行会被原样打印成 ←[31m，见那边的说明）
static void setupConsole(void) {
#ifdef _WIN32
    extern void leno_console_setup(void);
    leno_console_setup();
#endif
}

// 打印版本信息
static void printVersion(void) {
    printf("LenoLang Compiler %s\n", LENO_VERSION);
    printf("Copyright (c) 2025 LenoLang Team\n");
}

// 打印帮助信息
static void printHelp(const char* program) {
    printf("LenoLang Compiler %s\n\n", LENO_VERSION);
    printf("用法: %s [选项] <文件>\n\n", program);
    // ★ 2026-10-25：这条踩过 —— `leno app.leno -p -o dist` 里的 `-p`/`-o` 会被当成
    //   **脚本参数**原样传给脚本（这是 `_args()` 的既定语义），命令于是"看起来打了包、
    //   其实只是跑了一遍脚本"。第一次用的人几乎必踩 ⇒ 在最上面直接说清 ✓
    printf("⚠ 选项必须写在**文件路径之前**：路径之后的参数会原样传给脚本（见 `_args()`）。\n"
           "   例：%s -p -o=dist app.leno\n\n", program);
    printf("选项:\n");
    printf("  -h, --help        显示帮助信息\n");
    printf("  -v, --version     显示版本信息\n");
    printf("  --pause           执行完毕后暂停\n");
    printf("  --debug           启用调试模式（输出字节码）\n");
    printf("  --debug-out <file> 字节码输出到指定文件（自动启用 --debug）\n");
    printf("  -c, --compile     编译为二进制文件（.lenb），不执行\n");
    printf("  -m, --module      把模块编译为可动态加载的模块包（.lenm），不执行；\n");
    printf("                    运行期用 modules.load_file/load_bytes 加载并 modules.call 调用\n");
    printf("  --check           完整编译检查（含被 import 的模块），不产出 .lenb，有错非零退出\n");
    printf("  --gc-stress[=N]   GC 压力模式：每 N 次分配强制回收一次（默认 64），并在每次回收后\n");
    printf("                    校验对象图（发现「活对象引用已释放对象」当场报 [GC-VERIFY] 并中止）\n");
    printf("  -p, --pack        编译并打包为独立可执行文件（嵌入 leno_vm）\n");
    printf("  -o, --pack-dir <目录>  指定打包输出目录（默认 <源码目录>/dist）\n");
    printf("                    输出的 exe 与依赖的原生库（leno.toml 的 [native-libs]）\n");
    printf("                    会被复制到同一目录，可直接整体分发\n");
    printf("  --onefile         单文件打包：把原生库与 resource.toml [pack] resources 声明的\n");
    printf("                    资源内嵌进 exe，只需分发一个文件\n");
    printf("                    （首次运行自动解包到用户缓存目录，按内容哈希分目录）\n");
    printf("  --console         打包时强制用控制台版 leno_vm（默认；覆盖脚本里的\n");
    printf("                    _console(false) 自动检测）\n");
    printf("  --no-console      打包时强制用无控制台版 leno_vm_gui（Windows；双击不弹黑框）\n");
    printf("                    （二者互斥；非 Windows 平台无此变体，会提示并忽略）\n");
    printf("  --target=<目标>   编译目标（编译期条件剪枝用；默认宿主）：windows / linux /\n");
    printf("                    macos，可带架构 -x64 / -arm64（如 --target=linux-arm64）。\n");
    printf("                    只影响 `if target.* == …` 条件分支的选取；用于交叉检查\n");
    printf("                    各平台分支。指定后会关闭编译缓存（产物按目标不同）\n");
    printf("  --pack-target=<目标>  交叉打包目标平台（仅与 -p 一起用）：windows / linux /\n");
    printf("                    macos，可带 -x64 / -arm64（默认 x64，macOS 默认 arm64）。例如在 Windows 上\n");
    printf("                    用 `-p --pack-target=linux-x64` 产出 Linux ELF 可执行文件；\n");
    printf("                    需要编译器同目录提供对应 VM（Linux x64 为 leno_vm）\n");
    printf("                    未显式给 --target 时会自动按打包目标裁剪 target.* 条件\n");
    printf("  --init [路径]     在当前目录创建新 Leno 包项目\n");
    printf("  --                终止解释器选项解析：其后的参数都按位置参数处理\n");
    printf("\n");
    printf("说明: 内置选项写在 <文件> **之前**（P2 彻底化：脚本路径之后解释器不再吃任何旗标）；\n");
    printf("      <文件> 之后的参数**原样传给脚本**（含 '-' 开头的，脚本内用 _args() 取）\n");
    printf("\n");
    printf("示例:\n");
    printf("  %s script.leno       运行脚本\n", program);
    printf("  %s script.leno --list  脚本参数：--list 原样传给脚本（_args()）\n", program);
    printf("  %s -- script.lenb    用 -- 终止解释器选项解析\n", program);
    printf("  %s script.lenb       运行编译后的二进制\n", program);
    printf("  %s -c test.leno      编译为二进制\n", program);
    printf("  %s -p test.leno      打包为独立可执行文件\n", program);
    printf("  %s -p -o release test.leno  打包到 release/（exe + 依赖库；-o 属内置选项 ⇒ 写在文件之前）\n", program);
    printf("  %s --debug test.leno 调试模式运行\n", program);
    printf("  %s --init my-package 创建新包\n", program);
}

// 主执行流程

// 入口文件缓存路径（由 lenolang_run_file 设置，lenolang_run 在序列化后写入缓存）
static char g_entry_cache_path[MAX_PATH_LEN] = {0};
// 入口缓存的依赖清单路径（<entry 缓存>.deps，与 .lenb 同目录、同批次落盘）
static char g_entry_deps_path[MAX_PATH_LEN + 8] = {0};
static int g_entry_cache_enabled = 0;

// ============================================================================
// 入口缓存依赖清单（entry_<hash>.lenb.deps）—— 修复「改被引用模块不失效」
//
// 背景：entry_<hash>.lenb 是**整个程序**的序列化快照——所有 import 进来的模块
// 都被内联在同一个文件里（serialize.c 的 OBJ_MODULE 分支只有在「模块缓存序列化」
// 时才把已加载模块预标记成 CONST_TAG_MODULE_REF，入口序列化走的是全量写出），
// 而文件名只由【入口文件自身】的内容哈希决定（见 lenolang_run_file）。
// 于是只修改被引用的 lib 模块（入口不变）时：缓存键不变、内容却是旧的 ⇒ 直接
// vm_load 改前的模块字节码；模块级 .lenomc 那套「自身 hash + 逐依赖 hash」校验
// 根本没机会执行（整个程序都没走 load_module_file）。
//
// 修法：写入口缓存时把本次编译涉及的**全部模块**做成快照落盘，加载入口缓存前逐条
// 比对，任一不符即视为未命中（并删掉过期的 .lenb）。
// 快照记录的是「这些字节码当初由哪一版源码编出来」——直接取自各模块自己的
// .lenomc header（本轮刚编译，或本轮从缓存载入时已校验过），而不是当场 stat 磁盘：
// 后者在「编译期间源码又被改动」时会记下新哈希却内联着旧字节码，反而制造假命中。
// 清单格式（文本、制表符分隔、末行 END）：
//     LENODEPS2
//     BIN\t<运行中 exe 的指纹：size+mtime+内容 FNV-1a(64)，十六进制>
//     <count>
//     <st_size>\t<fnv1a 十六进制>\t<模块源文件路径>
//     END
// 校验失败 / 清单缺失 / 任一模块拿不到 .lenomc header ⇒ 返回失效，回退源码编译。
// （注：覆盖范围是参与编译的 .leno 模块；被 cfunc/extern 绑定的原生库如 SDL3.dll
//   是运行时加载的，不在缓存失效范围内。）
//
// §8.112（2026-09-17）：第二行 BIN 是**新增**的失效输入，因此格式标识从 LENODEPS1
// 升为 LENODEPS2（旧清单必然被拒 ⇒ 自动重编译一次，这正是我们要的方向）。
// 为什么必须加：字节码里烙着编译期决策，其中一部分来自**原生模块注册表**
// （native 方法签名 / 模块常量 / 实例方法表）—— 它们**没有源文件**，改 C 代码不会让任何
// .leno 源快照变化 ⇒ 三个 source snapshot 都"成立" ⇒ 缓存被判有效却已过期 ✗。
// 实测事故：`times.ms()` 的注册由 TYPE_INT 改成 TYPE_FLOAT 后，基准脚本仍按"int 签名"
// 编译 ⇒ `t2 - t1` 整数相减 ⇒ 打印 10^9 量级的"毫秒"（静默错误代码）。
// 取 exe 自身当输入 ⇒ ABI / 注册表 / 编译器语义任何改动都要重新构建 ⇒ 指纹必变 ⇒
// 一次覆盖整类问题（不必逐表枚举，也就不会漏表）。
// 失败方向：指纹取不到（0）一律判失效（fail-closed）—— 宁可重编译，不要跑旧码。
//
// 本行格式标识已登记在 LenoDocsSrc/site/单一事实来源与重复实现收敛.html 第七节；
// **不升 `LENO_BIN_VERSION`** 的理由：`.lenb` 自身的字节格式与序列化语义一字未改，
// 变的只是"什么时候认这份缓存"的外部判定条件 ⇒ 升它会让所有模块级缓存（.lenomc /
// .lenosymc）跟着无谓失效，而它们各自有独立的失效判定。
// ============================================================================
#define ENTRY_DEPS_MAGIC "LENODEPS2"

// 跨平台 fopen / remove：Windows 上走宽字符，避免中文路径（如 文件管理器）失败
// （原先这里还有一份自己的 stat / 哈希 / 读 .lenomc header 的实现，2026-09-16 收敛到
//   serialize.c 的 module_source_snapshot_* —— 见 LenoDocsSrc/site/单一事实来源与重复实现收敛.html 的 Phase 3）
static FILE* entry_deps_fopen(const char* path, const char* mode) {
#ifdef _WIN32
    wchar_t* wp = utf8_to_utf16(path);
    if (!wp) return NULL;
    wchar_t* wm = utf8_to_utf16(mode);
    if (!wm) { free(wp); return NULL; }
    FILE* f = _wfopen(wp, wm);
    free(wp);
    free(wm);
    return f;
#else
    return fopen(path, mode);
#endif
}

static void entry_deps_remove(const char* path) {
    if (!path || !path[0]) return;
#ifdef _WIN32
    wchar_t* wp = utf8_to_utf16(path);
    if (!wp) return;
    _wremove(wp);
    free(wp);
#else
    remove(path);
#endif
}

// ============================================================================
// 旧入口缓存的回收（entry_<hash>.lenb 以前只增不减）
// ----------------------------------------------------------------------------
// 入口缓存的文件名由**入口源内容哈希**决定 ⇒ 改一次入口文件就换一个键，旧文件（典型 2~3MB）
// 永不回收、同目录里悄悄堆积（LenoSDL3 那种 2.7MB 的产物改几次就几十 MB）。
// 这里在"成功写入新缓存"之后，把同目录下的 entry_*.lenb 与 entry_*.lenb.deps 按 mtime 排序，
// 保留最新 ENTRY_CACHE_KEEP_FILES 个文件（≈ 一半数量的键；每个键 = .lenb + .deps 两个文件），
// 其余删除。
//
// 为什么是"保留最新 K 个"而不是"只留当前键"：`.lenocache` 是该目录**所有入口文件共享**的
// （缓存目录 = <entry 所在目录>/.lenocache），只留当前键会把同目录其它入口文件的缓存一起清掉
// —— 不至于错，但会莫名重编译。保留最新 K 个既让总量有界，又不误伤常用的邻居。
// 只认 entry_ 前缀：.lenomc / .lenosymc 是模块级缓存、各有自己的失效判定，不在这里管。
// ============================================================================
#define ENTRY_CACHE_KEEP_FILES 8

typedef struct { char* name; long long mtime; } EntryCacheEntry;

static int entry_cache_prune_cmp(const void* a, const void* b) {
    long long ma = ((const EntryCacheEntry*)a)->mtime;
    long long mb = ((const EntryCacheEntry*)b)->mtime;
    if (ma < mb) return 1;    // 新的排前面
    if (ma > mb) return -1;
    return 0;
}

// 是入口缓存文件吗：entry_<hash>.lenb 或 entry_<hash>.lenb.deps
static int entry_cache_name_is_target(const char* name) {
    if (!name || strncmp(name, "entry_", 6) != 0) return 0;
    size_t n = strlen(name);
    if (n > 5 && strcmp(name + n - 5, ".lenb") == 0) return 1;
    if (n > 10 && strcmp(name + n - 10, ".lenb.deps") == 0) return 1;
    return 0;
}

static void entry_cache_list_add(EntryCacheEntry** list, int* count, int* cap,
                                 const char* name, long long mtime) {
    if (*count == *cap) {
        int nc = *cap ? *cap * 2 : 8;
        EntryCacheEntry* nl = (EntryCacheEntry*)realloc(*list, sizeof(EntryCacheEntry) * (size_t)nc);
        if (!nl) return;   // 内存不足就放弃收集：只是不回收旧文件，不影响正确性
        *list = nl;
        *cap = nc;
    }
    char* dup = strdup(name);
    if (!dup) return;
    (*list)[*count].name = dup;
    (*list)[*count].mtime = mtime;
    (*count)++;
}

// 把 `dir + name` 拼进 `dst`；越界返回 0（**不写**截断结果）。
//   ⚠ 不用 `snprintf(dst, cap, "%s%s", …)`：GCC 的 -Wformat-truncation 会判它在
//     "dir 最长 + 名字最长"时可能截断（实测 main.c:383 一条警告）；而且真截断时会把
//     **错的路径**交给随后的 stat / 删除，属静默出错 ⇒ 显式判长 + memcpy 更准 ✓
static int path_concat_into(char* dst, size_t cap, const char* dir, const char* name) {
    size_t dl = strlen(dir), nl = strlen(name);
    if (dl + nl + 1 > cap) return 0;
    memcpy(dst, dir, dl);
    memcpy(dst + dl, name, nl + 1);
    return 1;
}

// 给定 "…/entry_x.lenb"，回收同目录里过旧的入口缓存
static void entry_cache_prune_stale(const char* current_cache_path) {
    if (!current_cache_path || !current_cache_path[0]) return;

    // 取目录部分（含结尾分隔符）
    char dir[MAX_PATH_LEN];
    strncpy(dir, current_cache_path, sizeof(dir) - 1);
    dir[sizeof(dir) - 1] = '\0';
    char* sep = strrchr(dir, '\\');
    char* sep2 = strrchr(dir, '/');
    if (!sep || (sep2 && sep2 > sep)) sep = sep2;
    if (!sep) return;
    *(sep + 1) = '\0';

    EntryCacheEntry* list = NULL;
    int count = 0, cap = 0;

#ifdef _WIN32
    char pattern[MAX_PATH_LEN + 8];
    snprintf(pattern, sizeof(pattern), "%sentry_*", dir);
    wchar_t* wpat = utf8_to_utf16(pattern);
    if (!wpat) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wpat, &fd);
    free(wpat);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        int wlen = WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, NULL, 0, NULL, NULL);
        if (wlen <= 0) continue;
        char* name = (char*)malloc((size_t)wlen);
        if (!name) continue;
        WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name, wlen, NULL, NULL);
        if (entry_cache_name_is_target(name)) {
            long long mt = ((long long)fd.ftLastWriteTime.dwHighDateTime << 32) |
                           (long long)fd.ftLastWriteTime.dwLowDateTime;
            entry_cache_list_add(&list, &count, &cap, name, mt);
        }
        free(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
#else
    DIR* d = opendir(dir);
    if (!d) return;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (!entry_cache_name_is_target(ent->d_name)) continue;
        char full[MAX_PATH_LEN];
        if (!path_concat_into(full, sizeof(full), dir, ent->d_name)) continue;   // 超长 ⇒ 跳过（不拿截断路径去 stat）
        struct stat st;
        if (stat(full, &st) != 0) continue;
        entry_cache_list_add(&list, &count, &cap, ent->d_name, (long long)st.st_mtime);
    }
    closedir(d);
#endif

    if (count > ENTRY_CACHE_KEEP_FILES) {
        qsort(list, (size_t)count, sizeof(EntryCacheEntry), entry_cache_prune_cmp);
        // 保留最新的 K 个文件；本次刚写的那两个必然在最前面，绝不会被自己删掉
        for (int i = ENTRY_CACHE_KEEP_FILES; i < count; i++) {
            char full[MAX_PATH_LEN];
            if (!path_concat_into(full, sizeof(full), dir, list[i].name)) continue;
            entry_deps_remove(full);
        }
    }
    for (int i = 0; i < count; i++) free(list[i].name);
    free(list);
}

// 写依赖清单。必须在入口 .lenb 写成功之后调用。
// 返回 0=成功（清单可信），-1=失败（调用方须把 .lenb 一并删掉，让下次运行重编译）
static int entry_deps_write(const char* deps_path) {
    if (!deps_path || !deps_path[0]) return -1;

    const char* cache_dir = module_loader_get_cache_dir();
    int total = loaded_modules_get_count();
    char** paths = NULL;
    uint64_t* sizes = NULL;
    uint64_t* hashes = NULL;
    int count = 0;
    int failed = 0;
    /* 容量 = 模块数 + 1（最后一项留给项目 leno.toml；模块数为 0 时也要能写它 ✓） */
    {
        size_t cap = (size_t)total + 1;
        paths = (char**)malloc(sizeof(char*) * cap);
        sizes = (uint64_t*)malloc(sizeof(uint64_t) * cap);
        hashes = (uint64_t*)malloc(sizeof(uint64_t) * cap);
        if (!paths || !sizes || !hashes) {
            free(paths); free(sizes); free(hashes);
            return -1;
        }
    }

    for (int i = 0; i < total; i++) {
        ObjModule* m = loaded_modules_get(i);
        if (!m || !m->source_path || !m->source_path[0]) continue;
        // 同一路径只记一次（loaded_modules 按理已去重，这里防御）
        int dup = 0;
        for (int j = 0; j < count; j++) {
            if (strcmp(paths[j], m->source_path) == 0) { dup = 1; break; }
        }
        if (dup) continue;
        uint64_t size = 0, hash = 0;
        if (module_cache_read_source_snapshot(cache_dir, m->source_path, &size, &hash) != 0) {
            // 拿不到该模块「已编译版本」的快照 ⇒ 清单不完整 ⇒ 整体作废
            failed = 1;
            break;
        }
        paths[count] = m->source_path;
        sizes[count] = size;
        hashes[count] = hash;
        count++;
    }

    // ★ 2026-10-30：项目的 leno.toml 同样是编译输入（[requires] / [dependencies] /
    //   [modules] root / native-libs 等都在里面）⇒ 必须进清单。
    //   ✗ 此前清单只记被 import 的模块源码 ⇒ 入口缓存键（entry source hash）不变，
    //     改了 [requires] 之后**入口缓存照样命中**，import 期版本校验被整段跳过：
    //     实测冷编译正确报「版本 0.2.6 不满足项目要求 '>=9.9.9'」，把要求改成
    //     违规值再跑却**通过**（缓存复用了旧字节码）✗
    char toml_path[MAX_PATH_LEN];
    int has_toml = 0;
    uint64_t tsize = 0, thash = 0;
    if (!failed) {
        const char* entry = error_get_filename();
        char* proj_root = entry ? package_find_project_root(entry) : NULL;
        if (proj_root) {
            snprintf(toml_path, sizeof(toml_path), "%sleno.toml", proj_root);
            if (module_source_snapshot_now(toml_path, &tsize, &thash) == 0) {
                has_toml = 1;
            }
            free(proj_root);
        }
        if (has_toml && count < total + 1) {
            /* toml_path 是栈上缓冲区：直到下面 fprintf 都有效，不需要深拷贝 */
            paths[count] = toml_path;
            sizes[count] = tsize;
            hashes[count] = thash;
            count++;
        }
    }

    int rc = 0;
    // §8.112：运行中 exe 的指纹（缓存失效的第四类输入）。取不到就**不写缓存** ——
    // 写一份无从校验的清单等于留一颗定时炸弹（调用方会据此删掉 .lenb）。
    uint64_t bin_fp = cache_runtime_binary_fingerprint();
    if (!failed && bin_fp == 0) rc = -1;
    if (!failed && bin_fp != 0) {
        FILE* f = entry_deps_fopen(deps_path, "w");
        if (!f) {
            rc = -1;
        } else {
            fprintf(f, ENTRY_DEPS_MAGIC "\n");
            fprintf(f, "BIN\t%llx\n", (unsigned long long)bin_fp);
            fprintf(f, "%d\n", count);
            for (int i = 0; i < count; i++) {
                fprintf(f, "%llu\t%llx\t%s\n",
                        (unsigned long long)sizes[i],
                        (unsigned long long)hashes[i],
                        paths[i]);
            }
            fprintf(f, "END\n");
            if (ferror(f)) rc = -1;
            fclose(f);
        }
    } else {
        rc = -1;
    }
    if (rc != 0) entry_deps_remove(deps_path);

    free(paths);
    free(sizes);
    free(hashes);
    return rc;
}

// 校验依赖清单：0=有效（入口缓存的字节码与当前源码一致），-1=失效
// 判定与模块缓存一致：先比磁盘大小（O(1) stat），再比内容哈希
static int entry_deps_valid(const char* deps_path) {
    if (!deps_path || !deps_path[0]) return -1;
    FILE* f = entry_deps_fopen(deps_path, "r");
    if (!f) return -1;

    char line[MAX_PATH_LEN + 128];
    int ok = 0;
    if (fgets(line, sizeof(line), f) &&
        strncmp(line, ENTRY_DEPS_MAGIC, strlen(ENTRY_DEPS_MAGIC)) == 0 &&
        fgets(line, sizeof(line), f)) {
        // 第二行：运行中 exe 的指纹（见 leno_serialize.h ④ / §8.112）。
        // 取不到当前指纹（返回 0）一律判失效：宁可不编，不要猜。
        uint64_t want_bin = 0;
        int bin_ok = 0;
        if (strncmp(line, "BIN\t", 4) == 0) {
            char* endp = NULL;
            want_bin = (uint64_t)strtoull(line + 4, &endp, 16);
            bin_ok = (endp && *endp != '\0' && (*endp == '\n' || *endp == '\r'));
        }
        uint64_t cur_bin = cache_runtime_binary_fingerprint();
        if (bin_ok && cur_bin != 0 && want_bin == cur_bin &&
            fgets(line, sizeof(line), f)) {
            int count = atoi(line);
            if (count >= 0) {
                ok = 1;
                for (int i = 0; i < count && ok; i++) {
                    if (!fgets(line, sizeof(line), f)) { ok = 0; break; }
                    char* tab1 = strchr(line, '\t');
                    if (!tab1) { ok = 0; break; }
                    *tab1 = '\0';
                    char* rest = tab1 + 1;
                    char* tab2 = strchr(rest, '\t');
                    if (!tab2) { ok = 0; break; }
                    *tab2 = '\0';
                    char* path = tab2 + 1;
                    size_t plen = strlen(path);
                    while (plen > 0 && (path[plen - 1] == '\n' || path[plen - 1] == '\r')) {
                        path[--plen] = '\0';
                    }
                    if (plen == 0) { ok = 0; break; }
                    uint64_t want_size = strtoull(line, NULL, 10);
                    uint64_t want_hash = strtoull(rest, NULL, 16);
                    // 判定走统一实现（统计口径与失败方向都在 serialize.c 里，见 Phase 3）
                    if (!module_source_snapshot_matches(path, want_size, want_hash, 1)) {
                        ok = 0; break;
                    }
                }
                // 收尾标记：清单被截断时这里也会失败（不依赖原子替换）
                if (ok) {
                    if (!fgets(line, sizeof(line), f) || strncmp(line, "END", 3) != 0) ok = 0;
                }
            }
        }
    }
    fclose(f);
    return ok ? 0 : -1;
}

// ============================================================================
// 空源文件告警
// ----------------------------------------------------------------------------
// 空文件（或只有空白）会"编译成功"：exit 0、什么都不打印，还会写一份缓存
// （键 = FNV-1a 空串基值 cbf29ce484222325）。这种"假成功"与"真的跑了但没输出"无法区分 ——
// 2026-09-16 就被它骗过一次（探针文件写入落空 ⇒ 编译了个空程序，却毫无提示）。
// 只告警不报错：空程序在语法上合法，"什么都不做"也可能是刻意的。
// 覆盖范围是 CLI 入口（run / -c / -p）；被 import 的模块为空不算 —— 一个不导出任何东西的
// 模块是合法形态，不该报警。
// ============================================================================
/* T19：撞名扫描的调用点包装 —— **必须**在 error_clear()/warning_clear() 之后调用，
 * 否则刚加进去的警告会被那两句清掉（首版就踩了这个坑：调用点放在路径设置末尾，
 * 而 clear 在 lenolang_run / lenolang_compile 的开头 ⇒ 警告一条都打不出来）。
 * 上报实现收在 error.c 的 error_report_shadowed_module()（LSP 侧共用同一份 ⇒ 不重复实现）。 */
static void check_ambiguous_modules(void) {
    package_scan_shadowed_modules(error_report_shadowed_module, NULL);
}

static void warn_if_source_empty(const char* source) {
    if (!source) return;
    for (const unsigned char* p = (const unsigned char*)source; *p; p++) {
        if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && *p != '\f' && *p != '\v') {
            return;   // 有实义字符
        }
    }
    warning_add_at_fmt(WARN_EMPTY_SOURCE, 1, 1,
                   "源文件为空（或只有空白）：编译出来的程序不会做任何事");
}

int lenolang_run(const char* source) {
      if (debugMode) {
         printf("debug模式:进入主执行流程\n");
     }
    // 0. 清空错误、扫描栈与符号表记忆化（记忆化是进程级缓存，跨编译必须清）
    error_clear();
    warning_clear();
    module_symbol_table_reset_scan_stack();
    check_ambiguous_modules();   // T19：必须在上面两句 clear 之后
    module_symbol_table_reset_memo();
    module_ast_exports_cache_clear();   // ★ 2026-10-14：同族的进程内缓存一并清（口径见 lenolang_compile 处）
    warn_if_source_empty(source);
     if (debugMode) {
         printf("debug模式:进入语法分析阶段\n");
     }
    // 1. 词法分析 + 语法分析
    Parser parser;
    parser_init(&parser, source);
    if (parser_parse(&parser) < 0) {
        // 语法分析失败，只释放 AST
        error_print_all();
        warning_print_all();
        ast_free(parser.root);
        parser_free(&parser);
        return -1;
    }
    // Parser 的辅助表（struct 名 / 类型别名）已用不到了 ⇒ 立即释放
    parser_free(&parser);

    // 2. 语义分析（单遍）
    Semantic sem;
    semantic_init(&sem, parser.root);
    // 提前初始化 CodeGen，确保 fail 路径上 codegen_cleanup 安全
    Chunk chunk;
    chunk_init(&chunk);
    CodeGen gen;
    codegen_init(&gen, &chunk, &sem);

    // 2.4 编译期 target 条件剪枝（**必须在语义分析之前**：死分支不参与语义分析 ✓）
    //     · 只有"条件含 target.*"的 if 会被剪；其余条件一律不动 ⇒ 现有语义零变化 ✓
    //     · 目标由 CLI 的 --target= 设置（不设 = 宿主编译目标）；详见 leno_optimize.h
    optimize_target_prune(parser.root);
    if (error_has_any()) goto fail;

    semantic_analyze(&sem, parser.root);
    if (error_has_any()) goto fail;

    // 2.5 常量折叠优化
    optimize_constant_fold(parser.root);

    // 2.6 死代码消除
    optimize_dead_code_elimination(parser.root);

    // 3. 生成字节码
    codegen(&gen, parser.root);
    if (error_has_any()) goto fail;

    // 调试模式：统一输出全部字节码（主程序 + 所有已加载模块）
    // 此时所有模块已编译完成（含缓存命中和未命中），统一输出
    if (debugMode) {
        // ★ 2026-12-21：Scope 马上会被释放/序列化，反汇编的槽名表先按 Chunk 登记。
        dbg_register_slot_names(&chunk, sem.root_scope);
        debug_dump_all_bytecode(&chunk);
    }

    // 4. 内存态序列化运行：编译 → 序列化 → 释放编译器 → 反序列化 → 运行
    //    让 .leno 直跑与 .lenb 路径一致，消除编译器驻留导致的 CPU 缓存污染
    {
        uint8_t* lenb_buf = NULL;
        size_t lenb_size = 0;
        SerializeResult sr = chunk_serialize_to_memory(&chunk, sem.root_scope, &lenb_buf, &lenb_size);
        if (sr == SERIALIZE_OK && lenb_buf) {
            // 入口文件缓存写入：将序列化结果落盘，下次运行可直接加载跳过编译
            if (g_entry_cache_enabled && g_entry_cache_path[0]) {
                int entry_written = 0;
                // 延迟创建缓存目录：set_cache_dir 只记路径，真到写这一刻才建
                // （否则"其实没有模块需要缓存"的跑法也会留下一个空的 .lenocache/）
                module_loader_ensure_cache_dir();
#ifdef _WIN32
                int wlen2 = MultiByteToWideChar(CP_UTF8, 0, g_entry_cache_path, -1, NULL, 0);
                if (wlen2 > 0) {
                    wchar_t* wpath2 = (wchar_t*)malloc(wlen2 * sizeof(wchar_t));
                    if (wpath2) {
                        MultiByteToWideChar(CP_UTF8, 0, g_entry_cache_path, -1, wpath2, wlen2);
                        FILE* cf = _wfopen(wpath2, L"wb");
                        if (cf) {
                            size_t wrote = fwrite(lenb_buf, 1, lenb_size, cf);
                            fclose(cf);
                            entry_written = (wrote == lenb_size);
                        }
                        free(wpath2);
                    }
                }
#else
                FILE* cf = fopen(g_entry_cache_path, "wb");
                if (cf) {
                    size_t wrote = fwrite(lenb_buf, 1, lenb_size, cf);
                    fclose(cf);
                    entry_written = (wrote == lenb_size);
                }
#endif
                // 依赖清单必须与 .lenb 一同成立：清单写不出来（或 .lenb 没写完整）就把两者
                // 都删掉——宁可直接重编译，也不能留下一份无从校验的旧字节码。
                if (!entry_written || entry_deps_write(g_entry_deps_path) != 0) {
                    entry_deps_remove(g_entry_deps_path);
                    entry_deps_remove(g_entry_cache_path);
                } else {
                    // 写成功：顺手回收同目录里过旧的入口缓存（只增不减会堆到几十 MB）
                    entry_cache_prune_stale(g_entry_cache_path);
                }
            }

            // 立刻释放编译器资源（核心！清零「内存税」）
            codegen_cleanup(&gen);
            ast_free(parser.root);
            // ★ 编译器的 root_scope 已经完成它的使命（序列化产出了独立的 run_scope）。
            //   semantic_cleanup 只把指针置 NULL、不释放（正常直跑路径由 VM 接管），
            //   而这里 VM 接管的是**反序列化出来的** run_scope ⇒ 必须在这里显式释放，
            //   否则每次运行都会漏掉整棵符号表（LeakSanitizer 实测 14KB+）。
            if (sem.root_scope) {
                scope_free(sem.root_scope);
                sem.root_scope = NULL;
            }
            semantic_cleanup(&sem);
            chunk_free(&chunk);

            // 从内存反序列化出全新 chunk + scope
            Chunk run_chunk;
            chunk_init(&run_chunk);
            Scope* run_scope = NULL;
            sr = chunk_deserialize_from_memory(lenb_buf, lenb_size, &run_chunk, &run_scope);
            free(lenb_buf);  // 缓冲已用完，立即释放

            if (sr == SERIALIZE_OK) {
                // 与 lenb 路径一致的运行前准备（补 native 函数指针）
                register_defs_from_chunk(&run_chunk);
                gc_init();
                fix_module_function_ptrs(&run_chunk);
                vm_init_with_scope(run_scope);
                vm_load(&run_chunk);
                int ret = vm_run();
                // ★ 2026-11-14：出口兜底 —— 有协程没跑（忘了 asyncs.run）就打警告，不静默
                vm_warn_pending_async();

                chunk_free(&run_chunk);
                // run_scope 已被 vm_init_with_scope 设为 vm.global_scope，由 gc_free_all 释放
                gc_free_all();

                if (ret != 0 || error_has_any()) {
                    error_print_all();
                    warning_print_all();
                    return -1;
                }
                warning_print_all();
                // main 的返回值作为进程退出码
                return vm_get_exit_code();
            }
            // 反序列化失败，回退到原路径（需重新编译，因为编译器资源已释放）
            // 这种情况理论上不会发生，但做兜底保护
            fprintf(stderr, "[警告] 内存反序列化失败(%d)，回退到直接运行\n", (int)sr);
            return -1;
        }
        // 序列化失败，回退到原 vm_run 直跑路径
        if (lenb_buf) free(lenb_buf);
    }

    // 兜底：原 vm_run 直跑路径（序列化失败时走这里）
    gc_init();
    vm_init_with_scope(sem.root_scope);  // 使用语义分析的 scope，确保索引一致
    vm_load(&chunk);
    int ret = vm_run();
    // ★ 2026-11-14：出口兜底 —— 有协程没跑（忘了 asyncs.run）就打警告，不静默
    vm_warn_pending_async();

    // 5. 释放
    codegen_cleanup(&gen);
    ast_free(parser.root);
    // 释放语义分析中的资源（函数名列表）
    semantic_cleanup(&sem);
    // 释放字节码块
    chunk_free(&chunk);
    // gc_free_all 会释放 VM 的 global_scope
    gc_free_all();
    
    // 如果有运行时错误，打印错误信息
    if (ret != 0 || error_has_any()) {
        error_print_all();
        warning_print_all();
        return -1;
    }

    warning_print_all();
    // main 的返回值作为进程退出码
    return vm_get_exit_code();

fail:
    if (debugMode) {
        printf("debug模式:编译失败\n");
    }
    error_print_all();
    warning_print_all();
    codegen_cleanup(&gen);
    ast_free(parser.root);
    // 编译失败时释放 root_scope（VM 未初始化）
    if (sem.root_scope) {
        scope_free(sem.root_scope);
        sem.root_scope = NULL;
    }
    // 释放语义分析中的其他资源
    semantic_cleanup(&sem);
    // ★ 编译期报错退出时 chunk 里可能已经有字节码/常量/filename（比如 codegen 阶段
    //   才编译到的被 import 模块报错）⇒ 这条早退路径此前没释放，每次失败运行都漏
    //   整个 Chunk（code + lines + constants + filename）
    chunk_free(&chunk);
    return -1;
}


// fix_module_function_ptrs 等函数已移至 module.c

int lenolang_run_binary(const char* path) {
    Chunk chunk;
    Scope* scope = NULL;

    SerializeResult result = chunk_deserialize(path, &chunk, &scope);
    if (result != SERIALIZE_OK) {
        const char* err_msg = "未知错误";
        switch (result) {
            case SERIALIZE_ERR_FILE:    err_msg = "无法打开文件"; break;
            case SERIALIZE_ERR_MAGIC:   err_msg = "不是有效的 .lenb 文件"; break;
            case SERIALIZE_ERR_VERSION: err_msg = "二进制文件版本不兼容"; break;
            case SERIALIZE_ERR_FORMAT:  err_msg = "文件格式错误"; break;
            case SERIALIZE_ERR_MEMORY:  err_msg = "内存不足"; break;
            case SERIALIZE_ERR_READ:    err_msg = "读取文件失败"; break;
            default: break;
        }
        fprintf(stderr, "加载二进制文件失败: %s (%s)\n", path, err_msg);
        return -1;
    }

    if (debugMode) {
        printf("debug模式:从二进制文件加载成功\n");
        dbg_register_slot_names(&chunk, scope);
        debug_dump_all_bytecode(&chunk);
    }

    gc_init();
    vm_init_with_scope(scope);
    fix_module_function_ptrs(&chunk);
    vm_load(&chunk);
    int ret = vm_run();
    // ★ 2026-11-14：出口兜底 —— 有协程没跑（忘了 asyncs.run）就打警告，不静默
    vm_warn_pending_async();

    chunk_free(&chunk);
    gc_free_all();

    if (ret != 0 || error_has_any()) {
        error_print_all();
        warning_print_all();
        return -1;
    }

    warning_print_all();
    // main 的返回值作为进程退出码
    return vm_get_exit_code();
}

// ★ 2026-11-15：文件"看起来是模块"吗（顶层有 `export` 声明）？
//   为什么需要：入口文件默认按**脚本**分析，而库文件（被别人 import 的那个）真正编译时
//   走的是**模块**模式。于是 `--check lib/xxx.leno` 会把模块专属写法当成脚本错误 ——
//   实测：LenoCompress/lib/compress_crc.leno 加 `thread_local var` 之后，
//   `--check` 报「thread_local var 只在**模块文件**里需要」（假错 ✗），
//   而它被 import 时完全正常。
//   判据：顶层出现 `export` ⇒ 这就是给别人 import 的库 ⇒ 按模块模式检查。
//   ⚠ 只在 checkMode 下生效（--check 不产出、不执行，不会改变真实运行路径）。
static int ast_has_toplevel_export(Ast* root) {
    if (!root || root->kind != AST_BLOCK) return 0;
    for (int i = 0; i < root->u.block.count; i++) {
        Ast* st = root->u.block.items[i];
        if (st && st->kind == AST_EXPORT) return 1;
    }
    return 0;
}

// ============================================================================
// ★ 2026-12-30：把模块文件编译为可动态加载的模块包（.lenm）
// ----------------------------------------------------------------------------
// 与普通 import 走完全相同的模块编译路径（load_module_file → compile_module_new），
// 再把根模块（依赖以 CONST_TAG_MODULE 递归内联）序列化为模块包 ✓
// 运行期由 `modules.load_file / load_bytes` 加载并 `modules.call` 调用。
// ============================================================================
int lenolang_compile_module(const char* source_path, const char* output_path) {
    error_clear();
    warning_clear();
    module_symbol_table_reset_scan_stack();
    check_ambiguous_modules();
    module_symbol_table_reset_memo();
    module_ast_exports_cache_clear();

    gc_init();
    vm_init();

    char abs_buf[MAX_PATH_LEN];
    const char* abs_path = source_path;
#ifdef _WIN32
    if (_fullpath(abs_buf, source_path, MAX_PATH_LEN)) abs_path = abs_buf;
#else
    if (realpath(source_path, abs_buf)) abs_path = abs_buf;
#endif
    error_set_filename(abs_path);

    // 模块包要求自包含：不读 .lenomc 缓存（避免依赖模块状态/引用图与源码不一致）
    int saved_cache = module_loader_is_cache_enabled();
    module_loader_set_cache_enabled(0);

    ObjModule* root = load_module_file(abs_path, NULL, NULL);
    module_loader_set_cache_enabled(saved_cache);
    if (!root || error_has_any()) {
        error_print_all();
        warning_print_all();
        gc_free_all();
        return -1;
    }

    SerializeResult sr = module_bundle_serialize(output_path, root, g_module_version);
    if (sr != SERIALIZE_OK) {
        fprintf(stderr, "写入模块包失败: %s (错误码: %d)\n", output_path, sr);
        gc_free_all();
        return -1;
    }
    printf("编译模块成功: %s -> %s\n", abs_path, output_path);
    warning_print_all();
    return 0;
}

// 编译源代码到二进制文件
int lenolang_compile(const char* source, const char* output_path) {
    clock_t compile_t0 = clock();
    error_clear();
    warning_clear();
    module_symbol_table_reset_scan_stack();
    check_ambiguous_modules();   // T19：必须在上面两句 clear 之后
    module_symbol_table_reset_memo();
    // ★ 2026-10-14：**编译期进程内缓存必须成对清理**。此前只清了符号表 memo，
    //   而"导出名清单"（module_ast_exports 的 g_ast_export_cache）**没有失效判据、
    //   也没有清理入口** ⇒ 同一进程里的第二次编译（`-p` 打包 = 编译 + 内嵌校验）
    //   会看到上一次的导出名清单 ✗（一次性进程里碰不到，但口径必须一致 ✓）。
    //   LSP 侧的对应调用见 leno_lsp/leno_compiler_lib.c（那边是**每轮分析**都要清 ✓）。
    module_ast_exports_cache_clear();
    warn_if_source_empty(source);   // 空源文件别"假成功"（-c / -p 也走这里）

    gc_init();
    vm_init();

    clock_t t_parse0 = clock();
    Parser parser;
    parser_init(&parser, source);
    if (parser_parse(&parser) < 0) {
        error_print_all();
        warning_print_all();
        ast_free(parser.root);
        parser_free(&parser);
        gc_free_all();
        return -1;
    }
    parser_free(&parser);
    clock_t t_parse1 = clock();
    fprintf(stderr, "[TIME] parse: %.1f ms\n", (double)(t_parse1 - t_parse0) / CLOCKS_PER_SEC * 1000.0);

    Semantic sem;
    semantic_init(&sem, parser.root);
    Chunk chunk;
    chunk_init(&chunk);
    CodeGen gen;
    codegen_init(&gen, &chunk, &sem);

    // 编译期 target 条件剪枝（**必须在语义分析之前** ✓；见 lenolang_run 里的同款说明）
    optimize_target_prune(parser.root);
    if (error_has_any()) goto compile_fail;

    clock_t t_sem0 = clock();
    // ★ 2026-11-15：`--check` 一个**库文件**时按模块模式分析（判据见 ast_has_toplevel_export）。
    //   否则模块专属写法（`thread_local var`、模块级前向引用…）会被当成脚本错误误报。
    if (checkMode && ast_has_toplevel_export(parser.root)) {
        semantic_analyze_module(&sem, parser.root);
    } else {
        semantic_analyze(&sem, parser.root);
    }
    clock_t t_sem1 = clock();
    fprintf(stderr, "[TIME] semantic: %.1f ms\n", (double)(t_sem1 - t_sem0) / CLOCKS_PER_SEC * 1000.0);
    if (error_has_any()) goto compile_fail;

    // ★ 2026-10-20 改造 `--check`：早退点从"语义之后"挪到"codegen 之后"。
    //   原实现（B12）在语义后就返回，看似省了 codegen，实际**留下了个大坑**：
    //     import 的模块是在 **codegen 遇到 OP_IMPORT 时**才真正编译的（DCE 需要完整引用图，
    //     见下方 compileMode 的注释）⇒ 早退在 codegen 之前 = **模块体一条都没检查**。
    //   实测（2026-10-20）：模块里写 `int x = "oops"`，`--check` 打印"检查通过"，
    //     而 `-c` 报「m.leno(3,5) 类型错误：变量 'x' 声明类型与初始化值类型不匹配」⇒
    //     "我已经 check 过了"是**假的安心**（用户原话：--check 没啥暖用，判断成立 ✓）。
    //   现在的代价：check 也要跑一遍 codegen（实测 site.leno 39ms → 约 67ms，与 `-c` 持平），
    //     换来的是**"通过"真的可信**；省掉的只有写 .lenb 那 1ms 与产物副作用。

    clock_t t_opt0 = clock();
    optimize_constant_fold(parser.root);
    optimize_dead_code_elimination(parser.root);
    clock_t t_opt1 = clock();
    fprintf(stderr, "[TIME] optimize: %.1f ms\n", (double)(t_opt1 - t_opt0) / CLOCKS_PER_SEC * 1000.0);

    clock_t t_cg0 = clock();
    codegen(&gen, parser.root);
    clock_t t_cg1 = clock();
    fprintf(stderr, "[TIME] codegen: %.1f ms\n", (double)(t_cg1 - t_cg0) / CLOCKS_PER_SEC * 1000.0);
    if (error_has_any()) goto compile_fail;

    if (debugMode) {
        dbg_register_slot_names(&chunk, sem.root_scope);
        debug_dump_all_bytecode(&chunk);
    }

    // `--check`：编译（含被 import 的模块）全部走完，**只是不写 .lenb**
    //   ⚠ 到这一步模块已经编译过 ⇒ 模块里的语法/类型错误都会报出来（旧版做不到，见上）
    //   ⚠ 副作用：模块的 `.lenomc` 缓存会照常写（与 `-c` 一致；缓存可重建，不是产物）
    if (checkMode) {
        const char* shown = error_get_filename();
        if (!shown || !shown[0]) shown = chunk.filename;
        if (!shown || !shown[0]) shown = "stdin";
        printf("编译检查通过: %s（未产出 .lenb）\n", shown);
        codegen_cleanup(&gen);
        ast_free(parser.root);
        if (sem.root_scope) { scope_free(sem.root_scope); sem.root_scope = NULL; }
        semantic_cleanup(&sem);
        chunk_free(&chunk);
        gc_free_all();
        warning_print_all();
        return 0;
    }

    clock_t t_ser0 = clock();
    SerializeResult result = chunk_serialize(output_path, &chunk, sem.root_scope);
    clock_t t_ser1 = clock();
    fprintf(stderr, "[TIME] serialize: %.1f ms\n", (double)(t_ser1 - t_ser0) / CLOCKS_PER_SEC * 1000.0);
    if (result != SERIALIZE_OK) {
        fprintf(stderr, "写入二进制文件失败: %s (错误码: %d)\n", output_path, result);
        codegen_cleanup(&gen);
        ast_free(parser.root);
        if (sem.root_scope) { scope_free(sem.root_scope); sem.root_scope = NULL; }
        semantic_cleanup(&sem);
        chunk_free(&chunk);
        gc_free_all();
        return -1;
    }

    printf("编译成功: %s -> %s\n", chunk.filename ? chunk.filename : "stdin", output_path);
    {
        clock_t compile_t1 = clock();
        double compile_ms = (double)(compile_t1 - compile_t0) / CLOCKS_PER_SEC * 1000.0;
        printf("编译耗时: %.1f ms\n", compile_ms);
    }

    codegen_cleanup(&gen);
    ast_free(parser.root);
    if (sem.root_scope) { scope_free(sem.root_scope); sem.root_scope = NULL; }
    semantic_cleanup(&sem);
    chunk_free(&chunk);
    gc_free_all();
    warning_print_all();
    return 0;

compile_fail:
    error_print_all();
    warning_print_all();
    codegen_cleanup(&gen);
    ast_free(parser.root);
    if (sem.root_scope) {
        scope_free(sem.root_scope);
        sem.root_scope = NULL;
    }
    semantic_cleanup(&sem);
    // ★ 与 lenolang_run 的 fail 路径同因：报错早退不释放 chunk 会漏整块字节码
    chunk_free(&chunk);
    gc_free_all();
    return -1;
}

// ============================================================================
// 单文件打包：组装内嵌资源段
// ----------------------------------------------------------------------------
// 格式 v2（**必须与 vm_main.c 的 extract_embedded_resources 严格同构**，改一处要改两处）：
//   "LENOPACK"(8) | version:u32(=2) | payload_hash:u64 | entry_count:u32
//   entry_count × [ rel_len:u16 | size:u64 | hash:u32 | rel_path(rel_len) ]
//   各文件内容按索引顺序紧随其后
// payload_hash = FNV-1a 64 over [entry_count .. 末尾]（本函数最后算）—— 运行期拿它当
//   **释放目录的键**（不同构建 ⇒ 不同目录，互不覆盖；同构建 ⇒ 同目录，可复用）。
// rel_path 用 '/' 分隔；原生库用纯文件名，资源保留目录结构。
// ============================================================================
#define PACK_BLOB_HEADER "LENOPACK"
#define PACK_BLOB_VERSION 2u
// v2 头长：8(魔数) + 4(version) + 8(payload_hash) + 4(count)
#define PACK_BLOB_HDR 24

static uint32_t pack_fnv1a32(const unsigned char* data, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        h ^= data[i];
        h *= 16777619u;
    }
    return h;
}

// FNV-1a 64 —— 必须与运行侧 vm_main.c 的 res_fnv1a64 逐位一致
// （算法不一致 ⇒ 每次启动都重新释放，且不同构建可能撞进同一目录）
static uint64_t pack_fnv1a64(const unsigned char* data, size_t len) {
    uint64_t h = 1469598103934665603ULL;   // FNV-1a 64 offset basis
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;             // FNV-1a 64 prime
    }
    return h;
}

// 读文件全部内容（UTF-8 路径安全；返回 malloc 缓冲，调用方 free）
static unsigned char* pack_read_all(const char* path, size_t* out_size) {
#ifdef _WIN32
    wchar_t* wp = utf8_to_utf16(path);
    if (!wp) return NULL;
    FILE* f = _wfopen(wp, L"rb");
    free(wp);
#else
    FILE* f = fopen(path, "rb");
#endif
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < 0) { fclose(f); return NULL; }
    unsigned char* buf = (unsigned char*)malloc((size_t)size + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t rd = fread(buf, 1, (size_t)size, f);
    fclose(f);
    if (rd != (size_t)size) { free(buf); return NULL; }
    *out_size = (size_t)size;
    return buf;
}

// 把 libs（原生库）与 res（[pack] resources）打成内嵌资源段
static int pack_build_res_blob(PackLib* libs, int lib_n, PackRes* res, int res_n,
                               unsigned char** out_blob, size_t* out_size) {
    int total = lib_n + res_n;
    *out_blob = NULL;
    *out_size = 0;
    if (total <= 0) return 0;   /* 没东西要嵌：不写资源段 */

    /* 1) 索引区大小 + 内容区大小 */
    size_t idx_size = 0;
    size_t content_size = 0;
    for (int i = 0; i < lib_n; i++) {
        size_t rl = strlen(libs[i].file_name);
        idx_size += 14 + rl;
    }
    for (int i = 0; i < res_n; i++) {
        size_t rl = strlen(res[i].rel_path);
        idx_size += 14 + rl;
    }
    for (int i = 0; i < lib_n; i++) {
        size_t sz = 0;
        unsigned char* d = pack_read_all(libs[i].src_path, &sz);
        if (!d) {
            fprintf(stderr, "[pack] 错误: 无法读取原生库: %s\n", libs[i].src_path);
            return -1;
        }
        free(d);
        content_size += sz;
    }
    for (int i = 0; i < res_n; i++) {
        size_t sz = 0;
        unsigned char* d = pack_read_all(res[i].src_path, &sz);
        if (!d) {
            fprintf(stderr, "[pack] 错误: 无法读取资源: %s\n", res[i].src_path);
            return -1;
        }
        free(d);
        content_size += sz;
    }

    size_t blob_size = PACK_BLOB_HDR + idx_size + content_size;
    unsigned char* blob = (unsigned char*)malloc(blob_size);
    if (!blob) return -1;

    /* 2) 头 + 索引 */
    memcpy(blob, PACK_BLOB_HEADER, 8);
    uint32_t version = PACK_BLOB_VERSION;
    memcpy(blob + 8, &version, 4);
    uint64_t hash_placeholder = 0;          /* 内容区写完后回填（见末尾） */
    memcpy(blob + 12, &hash_placeholder, 8);
    uint32_t count = (uint32_t)total;
    memcpy(blob + 20, &count, 4);

    unsigned char* ip = blob + PACK_BLOB_HDR;
    for (int i = 0; i < lib_n; i++) {
        const char* rel = libs[i].file_name;
        uint16_t rl = (uint16_t)strlen(rel);
        size_t sz = 0;
        unsigned char* d = pack_read_all(libs[i].src_path, &sz);
        if (!d) { free(blob); return -1; }
        uint64_t fsz = (uint64_t)sz;
        uint32_t h = pack_fnv1a32(d, sz);
        free(d);
        memcpy(ip, &rl, 2);
        memcpy(ip + 2, &fsz, 8);
        memcpy(ip + 10, &h, 4);
        memcpy(ip + 14, rel, rl);
        ip += 14 + rl;
    }
    for (int i = 0; i < res_n; i++) {
        const char* rel = res[i].rel_path;
        uint16_t rl = (uint16_t)strlen(rel);
        size_t sz = 0;
        unsigned char* d = pack_read_all(res[i].src_path, &sz);
        if (!d) { free(blob); return -1; }
        uint64_t fsz = (uint64_t)sz;
        uint32_t h = pack_fnv1a32(d, sz);
        free(d);
        memcpy(ip, &rl, 2);
        memcpy(ip + 2, &fsz, 8);
        memcpy(ip + 10, &h, 4);
        memcpy(ip + 14, rel, rl);
        ip += 14 + rl;
    }

    /* 3) 内容区 */
    unsigned char* cp = blob + PACK_BLOB_HDR + idx_size;
    for (int i = 0; i < lib_n; i++) {
        size_t sz = 0;
        unsigned char* d = pack_read_all(libs[i].src_path, &sz);
        if (!d) { free(blob); return -1; }
        memcpy(cp, d, sz);
        cp += sz;
        free(d);
    }
    for (int i = 0; i < res_n; i++) {
        size_t sz = 0;
        unsigned char* d = pack_read_all(res[i].src_path, &sz);
        if (!d) { free(blob); return -1; }
        memcpy(cp, d, sz);
        cp += sz;
        free(d);
    }

    /* 4) 回填 payload_hash：FNV-1a 64 over [entry_count .. 末尾]。
     *    运行侧拿它当释放目录的键（vm_main.c 的 res_fnv1a64 必须同算法）。 */
    {
        uint64_t ph = pack_fnv1a64(blob + 20, blob_size - 20);
        memcpy(blob + 12, &ph, 8);
    }

    *out_blob = blob;
    *out_size = blob_size;
    return 0;
}

// 该路径是不是已存在的文件（UTF-8 路径安全）
static int pack_file_exists_utf8(const char* path) {
#ifdef _WIN32
    wchar_t* wp = utf8_to_utf16(path);
    if (!wp) return 0;
    DWORD attr = GetFileAttributesW(wp);
    free(wp);
    return (attr != INVALID_FILE_ATTRIBUTES) && !(attr & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

// ============================================================================
// ★ 2026-12-26：交叉打包——按**目标平台**找 VM 基底
// ----------------------------------------------------------------------------
// 以前这段写死宿主平台：Windows 找 leno_vm.exe / leno_vm_gui.exe，其它找 leno_vm。
// 交叉打包时（Windows 上打 Linux 包）必须能选另一个平台的 VM 文件：
//   · linux-x64  → <编译器目录>/leno_vm（仓库 build/leno_vm 即 Linux ELF）
//                  → 再试 leno_vm_linux_x64（显式命名，预留多架构共存）
//   · linux-arm64→ leno_vm_linux_arm64
//   · macos-x64  → leno_vm_macos_x64   / macos-arm64 → leno_vm_macos_arm64
//                  （★ 预留接口：放好对应 Mach-O 的 VM 文件即可走同一打包路径）
//   · windows    → leno_vm.exe / leno_vm_gui.exe（按控制台选择）
// 找不到 ⇒ 返回 0，由调用方报错并列出尝试过的路径。
// ============================================================================
static int pack_compiler_dir(char* out, size_t out_size) {
    if (!out || out_size == 0) return 0;
    out[0] = '\0';
#ifdef _WIN32
    wchar_t wexe_dir[MAX_PATH_LEN];
    DWORD wn = GetModuleFileNameW(NULL, wexe_dir, MAX_PATH_LEN);
    if (wn == 0 || wn >= MAX_PATH_LEN) return 0;
    wexe_dir[wn] = L'\0';
    char exe_dir[MAX_PATH_LEN];
    int an = WideCharToMultiByte(CP_UTF8, 0, wexe_dir, -1, exe_dir, MAX_PATH_LEN, NULL, NULL);
    if (an <= 0) return 0;
    char* sep = strrchr(exe_dir, '\\');
    if (!sep) sep = strrchr(exe_dir, '/');
    if (!sep) return 0;
    *(sep + 1) = '\0';
    if (strlen(exe_dir) + 1 > out_size) return 0;
    snprintf(out, out_size, "%s", exe_dir);
    return 1;
#else
    char exe_path[MAX_PATH_LEN];
    if (!platform_self_exe_path(exe_path, sizeof(exe_path))) return 0;
    char* sep = strrchr(exe_path, '/');
    if (!sep) return 0;
    *(sep + 1) = '\0';
    if (strlen(exe_path) + 1 > out_size) return 0;
    snprintf(out, out_size, "%s", exe_path);
    return 1;
#endif
}

static int pack_vm_candidates(PlatformType target, int use_gui_vm,
                              const char** names, int max_names) {
    int n = 0;
    switch (target) {
        case PLATFORM_WINDOWS_X64:
        case PLATFORM_WINDOWS_X86:
            if (n < max_names) names[n++] = use_gui_vm ? "leno_vm_gui.exe" : "leno_vm.exe";
            break;
        case PLATFORM_LINUX_X64:
            // 显式名优先（LenoIDE 工具链里 Linux VM 存为 leno_vm_linux_x64，避免与 Windows
            // leno_vm.exe 混淆）；仓库原生构建目录 / Linux 宿主则直接叫 leno_vm。
            if (n < max_names) names[n++] = "leno_vm_linux_x64";
            if (n < max_names) names[n++] = "leno_vm";
            break;
        case PLATFORM_LINUX_ARM64:
            if (n < max_names) names[n++] = "leno_vm_linux_arm64";
            break;
        case PLATFORM_MACOS_X64:
            if (n < max_names) names[n++] = "leno_vm_macos_x64";
            break;
        case PLATFORM_MACOS_ARM64:
            if (n < max_names) names[n++] = "leno_vm_macos_arm64";
            break;
        default:
            break;
    }
    return n;
}

static int pack_resolve_vm(PlatformType target, int use_gui_vm,
                           char* out, size_t out_size) {
    char dir[MAX_PATH_LEN];
    if (!pack_compiler_dir(dir, sizeof(dir))) return 0;
    const char* names[4];
    int n = pack_vm_candidates(target, use_gui_vm, names, 4);
    for (int i = 0; i < n; i++) {
        size_t need = strlen(dir) + strlen(names[i]) + 1;
        if (need > out_size) continue;
        memcpy(out, dir, strlen(dir));
        strcpy(out + strlen(dir), names[i]);
        if (pack_file_exists_utf8(out)) return 1;
    }
    out[0] = '\0';
    return 0;
}

// ============================================================================
// 打包：递归创建输出目录
// -o 可能给多级路径（如 build/release/v1），逐级创建；已存在视为成功。
// Windows 走 _wmkdir（UTF-8/中文路径安全）。
// ============================================================================
static int pack_ensure_dir(const char* dir) {
    if (!dir || !dir[0]) return -1;
    char tmp[MAX_PATH_LEN];
    strncpy(tmp, dir, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    size_t len = strlen(tmp);
    while (len > 1 && (tmp[len - 1] == '\\' || tmp[len - 1] == '/')) tmp[--len] = '\0';

#ifdef _WIN32
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '\\' || *p == '/') {
            char save = *p;
            *p = '\0';
            wchar_t* w = utf8_to_utf16(tmp);
            if (w) { _wmkdir(w); free(w); }
            *p = save;
        }
    }
    wchar_t* wfull = utf8_to_utf16(tmp);
    if (!wfull) return -1;
    int rc = (_wmkdir(wfull) == 0 || errno == EEXIST) ? 0 : -1;
    free(wfull);
    return rc;
#else
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            char save = *p;
            *p = '\0';
            mkdir(tmp, 0755);
            *p = save;
        }
    }
    return (mkdir(tmp, 0755) == 0 || errno == EEXIST) ? 0 : -1;
#endif
}

// ============================================================================
// 打包前握手：让**即将内嵌的那个 VM** 校验本次产物能不能被它读出来（只校验、不执行）
// ----------------------------------------------------------------------------
// 为什么必须有（2026-09-25 实测事故）：VM 二进制与编译器各自带着 LENO_BIN_VERSION
// 和各自的序列化读写实现。编译器侧一改（如"行号表 RLE"那次把版本升到 v3.0.2），
// `build.bat` 只重建编译器，打包仍会内嵌**旧的** leno_vm*.exe ⇒ 产物进 exe 后一启动
// 就「内存反序列化失败: 5」（5 = SERIALIZE_ERR_VERSION）闪退，而打包却报"成功" ✗。
// 现在：握手不过 ⇒ 打包**失败**（不写 exe 文件），并提示先跑 build_vm。
// 实现：Windows 用 CreateProcessW（UTF-16 ⇒ 中文路径可用；子进程继承本进程控制台
//   ⇒ VM 的报错原样打在这里，便于定位）；POSIX 走 system()（路径用单引号包住）。
// 子进程模式：`<vm> --check-bin <file>`（见 vm_main.c 的 check_lenb_only）。
// 返回：子进程退出码（0 = 可读）；进程起不来返回 -1。
// ============================================================================
static int pack_vm_check_lenb(const char* vm_exe, const char* lenb_path) {
#ifdef _WIN32
    wchar_t* wvm = utf8_to_utf16(vm_exe);
    wchar_t* wbin = utf8_to_utf16(lenb_path);
    if (!wvm || !wbin) { free(wvm); free(wbin); return -1; }
    size_t need = wcslen(wvm) + wcslen(wbin) + 32;
    wchar_t* cmdline = (wchar_t*)malloc(need * sizeof(wchar_t));
    if (!cmdline) { free(wvm); free(wbin); return -1; }
    // ⚠ `%ls` 不是笔误（2026-10-09）：宽版 printf 的 `%s` 吃 wchar_t* 只是 MSVC/UCRT 的
    //   非标准扩展语义；换 ANSI-stdio 语义（msvcrt 版 MinGW / __USE_MINGW_ANSI_STDIO=1）
    //   `%s` 变回"窄串" ⇒ 命令行里的路径只剩首字符（`leno_xxx.lenb` → `l`），
    //   VM 握手就会报「不是有效的 .lenb 文件: l」。全仓统一写 `%ls`（两套语义下都是宽串）。
    swprintf(cmdline, need, L"\"%ls\" --check-bin \"%ls\"", wvm, wbin);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    int rc = -1;
    if (CreateProcessW(wvm, cmdline, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        DWORD waited = WaitForSingleObject(pi.hProcess, 60000);
        DWORD code = 1;
        if (waited == WAIT_TIMEOUT) {
            TerminateProcess(pi.hProcess, 124);
            WaitForSingleObject(pi.hProcess, 5000);
            code = 124;
        } else if (!GetExitCodeProcess(pi.hProcess, &code)) {
            code = 1;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        rc = (int)code;
    }
    free(cmdline);
    free(wvm);
    free(wbin);
    return rc;
#else
    char cmd[MAX_PATH_LEN * 2 + 32];
    snprintf(cmd, sizeof(cmd), "'%s' --check-bin '%s'", vm_exe, lenb_path);
    int rc = system(cmd);
    if (rc == -1) return -1;
    if (WIFEXITED(rc)) return WEXITSTATUS(rc);
    return 126;
#endif
}

// 从文件运行
int lenolang_run_file(const char* path) {
    // 检查是否是 .lenb 二进制文件
    if (serialize_is_binary_file(path)) {
        return lenolang_run_binary(path);
    }

    // 将路径转换为绝对路径，确保模块导入时相对路径能正确解析
    char abs_path[MAX_PATH_LEN];
#ifdef _WIN32
    // Windows: _fullpath 使用 ANSI 代码页，不支持 UTF-8 中文路径
    // 需要先将 UTF-8 转为宽字符，用 _wfullpath，再转回 UTF-8
    {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
        if (wlen > 0) {
            wchar_t* wpath = (wchar_t*)malloc(wlen * sizeof(wchar_t));
            if (wpath) {
                MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, wlen);
                wchar_t wabs[MAX_PATH_LEN];
                if (_wfullpath(wabs, wpath, MAX_PATH_LEN) != NULL) {
                    int abs_len = WideCharToMultiByte(CP_UTF8, 0, wabs, -1, abs_path, MAX_PATH_LEN, NULL, NULL);
                    if (abs_len > 0) {
                        error_set_filename(abs_path);
                    } else {
                        error_set_filename(path);
                    }
                } else {
                    error_set_filename(path);
                }
                free(wpath);
            } else {
                error_set_filename(path);
            }
        } else {
            error_set_filename(path);
        }
    }
#else
    if (realpath(path, abs_path) != NULL) {
        error_set_filename(abs_path);
    } else {
        error_set_filename(path);
    }
#endif
    
#ifdef _WIN32
    // Windows: 使用宽字符支持中文路径
    int wideLen = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    wchar_t* widePath = (wchar_t*)malloc(wideLen * sizeof(wchar_t));
    if (widePath == NULL) {
        fprintf(stderr, "内存不足\n");
        return -1;
    }
    MultiByteToWideChar(CP_UTF8, 0, path, -1, widePath, wideLen);
    
    FILE* file = _wfopen(widePath, L"rb");
    free(widePath);
#else
    FILE* file = fopen(path, "rb");
#endif
    
    if (!file) {
        fprintf(stderr, "无法打开文件: %s\n", path);
        return -1;
    }
    
    // 获取文件大小
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    
    // 读取文件内容
    char* source = (char*)malloc(size + 1);
    if (!source) {
        fprintf(stderr, "内存分配失败\n");
        fclose(file);
        return -1;
    }
    
    size_t read = fread(source, 1, size, file);
    source[read] = '\0';
    fclose(file);

    // 设置模块搜索路径（根据项目根目录 + 全局缓存）
    // 必须在编译/打包/运行之前设置，确保 import 能解析到包
    {
        package_search_path_clear();
        package_requirements_clear();       /* [requires] 随项目切换一起清空（LSP 同进程多次编译） */
        const char* abs_file = error_get_filename();
        if (abs_file) {
            char* proj_root = package_find_project_root(abs_file);
            if (proj_root) {
                // 添加 <项目根>/lib/ 到搜索路径
                char lib_path[MAX_PATH_LEN];
                snprintf(lib_path, sizeof(lib_path), "%slib%c", proj_root, 
#ifdef _WIN32
                    '\\'
#else
                    '/'
#endif
                );
                package_search_path_add(lib_path);

                // 从 leno.toml 读取依赖，添加依赖包的 lib/ 到搜索路径
                char toml_path[MAX_PATH_LEN];
                snprintf(toml_path, sizeof(toml_path), "%sleno.toml", proj_root);
                PackageConfig* pkg_cfg = package_config_parse(toml_path);
                /* ★ 2026-11-18：记下"项目自己那份 leno.toml" —— [requires] 校验靠它认出
                   自我引用（项目名与模块包同名时，否则会拿项目版本去比模块要求 ⇒ 误报） */
                package_set_self_toml(toml_path);
                if (pkg_cfg) {
                    /* [requires]：运行时模块包版本要求 —— 必须在 import 解析前装载 ✓ */
                    package_requirements_set(pkg_cfg);
                    for (int di = 0; di < pkg_cfg->dep_count; di++) {
                        const char* dn = pkg_cfg->dependencies[di].name;
                        if (!dn) continue;
                        const char* cache = package_cache_dir();
                        char dep_lib[MAX_PATH_LEN];
                        snprintf(dep_lib, sizeof(dep_lib), "%s%s%clib%c",
                                 cache, dn,
#ifdef _WIN32
                                 '\\',
#else
                                 '/',
#endif
#ifdef _WIN32
                                 '\\'
#else
                                 '/'
#endif
                        );
                        package_search_path_add(dep_lib);
                    }
                    package_config_free(pkg_cfg);
                }
                free(proj_root);
            }
            // 始终添加源文件所在目录作为搜索路径
            char file_dir[MAX_PATH_LEN];
            strncpy(file_dir, abs_file, MAX_PATH_LEN - 1);
            file_dir[MAX_PATH_LEN - 1] = '\0';
            char* last_sep = strrchr(file_dir, 
#ifdef _WIN32
                '\\'
#else
                '/'
#endif
            );
            if (last_sep) *(last_sep + 1) = '\0';
            package_search_path_add(file_dir);
        }

        // 添加内置模块搜索路径（exe_dir/leno_module/<包名>/lib/）
        // 内置模块优先于全局缓存，确保随 exe 分发的模块版本不被缓存覆盖
        package_builtin_add_to_search_paths();

        // 添加全局缓存中所有已安装包的 lib/ 到搜索路径
        package_cache_add_to_search_paths();

        // 设置模块编译缓存目录：始终使用 entry 文件所在目录
        // 每个运行目录有独立的 .lenocache，避免不同项目/示例的缓存混在同一目录
        if (module_loader_is_cache_enabled()) {
            const char* abs_f = error_get_filename();
            if (abs_f) {
                char dir_buf[MAX_PATH_LEN];
                strncpy(dir_buf, abs_f, MAX_PATH_LEN - 1);
                dir_buf[MAX_PATH_LEN - 1] = '\0';
                char* ls = strrchr(dir_buf,
#ifdef _WIN32
                    '\\'
#else
                    '/'
#endif
                );
                if (ls) *(ls + 1) = '\0';

                char cache_dir[MAX_PATH_LEN + 16];
                snprintf(cache_dir, sizeof(cache_dir), "%s.lenocache%c", dir_buf,
#ifdef _WIN32
                    '\\'
#else
                    '/'
#endif
                );
                module_loader_set_cache_dir(cache_dir);
            }
        }
    }

    // `--check`：编译但**不产出、不执行**（真正的早退在 lenolang_compile 内部的 checkMode 分支）
    if (checkMode) {
        int rc = lenolang_compile(source, path);
        free(source);
        return rc;
    }

    // 模块包模式（-m）：编译为可动态加载的 .lenm（★ 2026-12-30）
    if (moduleMode) {
        char* mod_path = serialize_get_module_path(path);
        if (!mod_path) {
            fprintf(stderr, "无法生成输出路径\n");
            free(source);
            return -1;
        }
        int result = lenolang_compile_module(path, mod_path);
        free(source);
        free(mod_path);
        if (pauseMode) {
            printf("\n按任意键继续...");
            getchar();
        }
        return result;
    }

    // 编译模式：编译为 .lenb 文件
    if (compileMode) {
        char* bin_path = serialize_get_bin_path(path);
        if (!bin_path) {
            fprintf(stderr, "无法生成输出路径\n");
            free(source);
            return -1;
        }
        // ★ DCE 需要**完整**的引用图：图是靠 codegen 边生成边收集的，而命中 .lenomc
        //   的模块压根不走 codegen ⇒ 图缺一半 ⇒ 该模块的函数会被误判成"不可达"剪掉
        //   （调用处静默返回 null）。所以在分发产物（-c / -p）里一律**不读模块缓存**。
        //   这是**有代价的**：读模块缓存本来快得多（hello_window `-c`，5 轮交替取 min：
        //   读缓存 168 ms vs 全量重编译 531 ms）⇒ 每次分发编译多付约 **360 ms**。
        //   仍然值得：换来的是产物体积 −50%（862048 → 432725 B）。
        //   附注：产物大小还会随缓存状态漂移（863795 vs 862048 B），DCE 会把这个差放大到
        //   25% ⇒ 分发产物必须只由源码决定，不能用"图不完整时少剪一点"来折中。
        //   LENO_NO_DCE=1 时不需要这个保证，照旧允许用缓存。
        int saved_cache_enabled = module_loader_is_cache_enabled();
        if (dce_enabled()) module_loader_set_cache_enabled(0);

        // 引用图开一轮新的（同一次进程里可能编译多次：-p 打包 = 编译 + 内嵌校验）
        dce_reset();

        int result = lenolang_compile(source, bin_path);

        module_loader_set_cache_enabled(saved_cache_enabled);
        free(source);
        free(bin_path);

        if (pauseMode) {
            printf("\n按任意键继续...");
            getchar();
        }
        return result;
    }

    // 打包模式：编译为 .lenb 并嵌入目标平台 leno_vm 尾部
    if (packMode) {
        // ★ 2026-12-26：打包目标平台（--pack-target 指定；未指定 = 宿主，保持原行为）
        PlatformType pack_target = packTargetSpecified ? packTargetPlatform : package_get_platform();
        if (pack_target == PLATFORM_UNKNOWN) {
            fprintf(stderr, "[pack] 错误: 无法识别打包目标平台（可用 --pack-target=windows|linux|macos）\n");
            free(source);
            return -1;
        }
        printf("[pack] 目标平台: %s%s\n", package_platform_name(pack_target),
               pack_target == package_get_platform() ? "" : "（交叉打包）");

        char* bin_path = serialize_get_bin_path(path);
        if (!bin_path) {
            fprintf(stderr, "无法生成输出路径\n");
            free(source);
            return -1;
        }
        clock_t pack_t0 = clock();

        // ★ 与 -c 同理：打包产物也是分发的 .lenb ⇒ DCE 需要完整引用图 ⇒ 不读模块缓存，
        //   并为本轮编译开一份新的引用图（见上面 compileMode 分支的说明）。
        int saved_cache_enabled = module_loader_is_cache_enabled();
        if (dce_enabled()) module_loader_set_cache_enabled(0);
        dce_reset();

        // 先编译：语义分析阶段会自动检测 _console(false) 并设置 g_use_gui_vm
        int result = lenolang_compile(source, bin_path);

        module_loader_set_cache_enabled(saved_cache_enabled);
        free(source);
        if (result != 0) {
            free(bin_path);
            return result;
        }
        clock_t pack_compile_end = clock();

        // 编译完成后 g_use_gui_vm 已确定，选择对应的 VM 运行时。
        // 优先级：显式开关（--console / --no-console）> 脚本里的 _console(false) 自动检测
        //         > 默认控制台。
        // 为什么要有开关：自动检测是"用运行期调用去猜链接期需求"的静态启发式 ——
        //   · 只认字面量 false/0（`var v = false; _console(v)` 检测不到）；
        //   · 写在永远不执行的分支里也会误判；
        //   · 而 PE 子系统由 prepend 进去的 vm 数据决定，**打包后改不了** ⇒ 猜错就没救。
        // ★ 2026-12-26：按**目标平台**而不是宿主判断有没有 gui 变体（交叉打包 Linux 时
        //   Windows 宿主也不该走 GUI 选择；Linux/macOS 目标只有单一 leno_vm）。
        int use_gui_vm = g_use_gui_vm;
        if (package_platform_is_windows(pack_target)) {
            switch (packConsoleMode) {
                case PACK_CONSOLE_FORCE:
                    use_gui_vm = 0;
                    printf("[pack] --console: 使用控制台版 leno_vm.exe（已忽略 _console 自动检测）\n");
                    break;
                case PACK_CONSOLE_NONE:
                    use_gui_vm = 1;
                    printf("[pack] --no-console: 使用无控制台版 leno_vm_gui.exe\n");
                    break;
                default:
                    if (use_gui_vm) {
                        printf("[pack] 检测到 _console(false)，使用无控制台版 leno_vm_gui.exe\n");
                    }
                    break;
            }
        } else {
            use_gui_vm = 0;
            if (packConsoleMode != PACK_CONSOLE_AUTO) {
                printf("[pack] 提示: 目标平台 %s 只有 leno_vm 一个变体，%s 已忽略\n",
                       package_platform_name(pack_target),
                       packConsoleMode == PACK_CONSOLE_NONE ? "--no-console" : "--console");
            }
        }

        // 收集要随 exe 分发的原生库（各实际 import 包 [native-libs] 的当前平台条目）。
        // 必须在编译**之后**：import 是编译期解析的，此刻模块清单才完整；
        // 取路径用 loaded_modules_get_path（不是 GC 对象，gc_free_all 之后仍可读）。
        PackLib* pack_libs = NULL;
        int pack_lib_count = 0;
        {
            const char* entry_abs = error_get_filename();

            // ★ 2026-10-21：先读应用 resource.toml 的 [pack] native，启用模块声明的
            //   **optional** 原生库（如 LenoSDL3 的 libwebp）。不写 ⇒ 一个都不带（体积最小）。
            //   必须在 collect 之前读：收集时就要按这份名单决定跳不跳。
            PackConfig* nt_cfg = NULL;
            const char* nt_entries[MAX_PACK_RESOURCES];
            int nt_count = 0;
            {
                char nt_root[MAX_PATH_LEN] = {0};
                char* proj = entry_abs ? package_find_project_root(entry_abs) : NULL;
                if (proj) {
                    snprintf(nt_root, sizeof(nt_root), "%s", proj);
                    free(proj);
                }
                if (nt_root[0]) {
                    char nt_toml[MAX_PATH_LEN + 16];
                    snprintf(nt_toml, sizeof(nt_toml), "%sresource.toml", nt_root);
                    nt_cfg = package_pack_config_parse(nt_toml);
                    if (nt_cfg) {
                        for (int i = 0; i < nt_cfg->native_count && i < MAX_PACK_RESOURCES; i++) {
                            nt_entries[nt_count++] = nt_cfg->native[i];
                        }
                    }
                }
            }

            int collect_rc = package_collect_pack_libs(entry_abs ? entry_abs : path,
                                                       pack_target,
                                                       nt_entries, nt_count,
                                                       &pack_libs, &pack_lib_count);
            if (nt_cfg) package_pack_config_free(nt_cfg);
            if (collect_rc != 0) {
                fprintf(stderr, "[pack] 原生库收集失败，已中止打包\n");
#ifdef _WIN32
                { wchar_t wp[MAX_PATH_LEN]; MultiByteToWideChar(CP_UTF8, 0, bin_path, -1, wp, MAX_PATH_LEN); _wremove(wp); }
#else
                remove(bin_path);
#endif
                free(bin_path);
                return -1;
            }
        }

        #ifdef _WIN32
        const char* PSEP = "\\";
#else
        const char* PSEP = "/";
#endif

        // 是否单文件模式：--onefile 或 resource.toml [pack] onefile = true
        // 包根找不到 leno.toml 时退回入口文件所在目录 —— resource.toml 独立存在，
        // 纯应用目录（无 leno.toml）也能用它声明单文件打包
        int onefile = onefileMode;
        PackRes* pack_res = NULL;
        int pack_res_count = 0;
        unsigned char* res_blob = NULL;
        size_t res_blob_size = 0;
        // resource.toml [pack] icon 解析出来的**绝对路径**（空串 = 没声明）。
        // 两种模式都用它：图标是 prepend 进产物的 VM 基底上的，与是否单文件无关。
        char pack_icon[MAX_PATH_LEN] = {0};
        // [pack] app_id（2026-12-27）：Linux 桌面入口身份（裸字符串、不是路径 ⇒ 不拼 root）。
        // 空串 = 没声明 ⇒ 桌面入口回落二进制名（= SDL 默认 app_id，旧行为 ✓）。
        char pack_app_id[MAX_PATH_LEN] = {0};
        {
            const char* entry_abs2 = error_get_filename();
            char* proj = entry_abs2 ? package_find_project_root(entry_abs2) : NULL;
            char root[MAX_PATH_LEN];
            if (proj) {
                strncpy(root, proj, sizeof(root) - 1);
                root[sizeof(root) - 1] = '\0';
                free(proj);
            } else if (entry_abs2) {
                strncpy(root, entry_abs2, sizeof(root) - 1);
                root[sizeof(root) - 1] = '\0';
                char* a = strrchr(root, '\\');
                char* b = strrchr(root, '/');
                char* sep = a;
                if (b && (!a || b > a)) sep = b;
                if (sep) *(sep + 1) = '\0';
                else root[0] = '\0';
            } else {
                root[0] = '\0';
            }
            if (root[0]) {
                char toml_path[MAX_PATH_LEN + 16];   /* root 最多 MAX_PATH_LEN，再拼 "resource.toml" */
                snprintf(toml_path, sizeof(toml_path), "%sresource.toml", root);
                PackConfig* res_cfg = package_pack_config_parse(toml_path);
                if (res_cfg) {
                    if (res_cfg->onefile) onefile = 1;
                    // 目录模式下声明了资源却没开单文件：给个明确提示（否则会以为没生效）
                    if (!onefile && res_cfg->resource_count > 0) {
                        printf("[pack] 提示: resource.toml 声明了 %d 个资源模式，但当前不是单文件模式，\n"
                               "       dist/ 不会带上这些资源（需要单文件请加 --onefile 或 [pack] onefile = true）\n",
                               res_cfg->resource_count);
                    }
                    // [pack] icon：相对包根（root 已带结尾分隔符）；写绝对路径的也认
                    if (res_cfg->icon && res_cfg->icon[0]) {
                        const char* ic = res_cfg->icon;
                        int abs_icon = (ic[0] == '/' || ic[0] == '\\' ||
                                        (((ic[0] >= 'A' && ic[0] <= 'Z') ||
                                          (ic[0] >= 'a' && ic[0] <= 'z')) && ic[1] == ':'));
                        if (abs_icon) snprintf(pack_icon, sizeof(pack_icon), "%s", ic);
                        else snprintf(pack_icon, sizeof(pack_icon), "%s%s", root, ic);
                    }
                    if (res_cfg->app_id && res_cfg->app_id[0]) {
                        snprintf(pack_app_id, sizeof(pack_app_id), "%s", res_cfg->app_id);
                    }
                    package_pack_config_free(res_cfg);
                }
            }
        }

        if (onefile) {
            const char* entry_abs2 = error_get_filename();
            package_collect_pack_resources(entry_abs2 ? entry_abs2 : path,
                                           &pack_res, &pack_res_count);
            if (pack_build_res_blob(pack_libs, pack_lib_count, pack_res, pack_res_count,
                                    &res_blob, &res_blob_size) != 0) {
                fprintf(stderr, "[pack] 内嵌资源段组装失败，已中止打包\n");
                package_pack_res_free(pack_res, pack_res_count);
                package_pack_libs_free(pack_libs, pack_lib_count);
                free(bin_path);
                return -1;
            }
            printf("[pack] 单文件模式: 内嵌 %d 个原生库 + %d 个资源文件（%.1f MB）\n",
                   pack_lib_count, pack_res_count, res_blob_size / 1048576.0);
        }

        // 生成输出目录：-o 指定则原样用（相对当前工作目录），否则 <源码目录>/dist
        char out_dir[MAX_PATH_LEN];
        if (packOutDir) {
            strncpy(out_dir, packOutDir, MAX_PATH_LEN - 1);
            out_dir[MAX_PATH_LEN - 1] = '\0';
        } else {
            strncpy(out_dir, path, MAX_PATH_LEN - 1);
            out_dir[MAX_PATH_LEN - 1] = '\0';
            char* s1 = strrchr(out_dir, '\\');
            char* s2 = strrchr(out_dir, '/');
            if (s2 && (!s1 || s2 > s1)) s1 = s2;
            if (s1) *(s1 + 1) = '\0';   // 保留源码目录（含分隔符）
            else out_dir[0] = '\0';
            strncat(out_dir, "dist", sizeof(out_dir) - strlen(out_dir) - 1);
        }
        if (pack_ensure_dir(out_dir) != 0) {
            fprintf(stderr, "[pack] 错误: 无法创建输出目录: %s\n", out_dir);
            package_pack_libs_free(pack_libs, pack_lib_count);
            free(bin_path);
            return -1;
        }

        // 产物路径 = <输出目录>/<源码名>.exe
        // 缓冲区放大到 4×MAX_PATH_LEN：下面是把两个 MAX_PATH_LEN 量级的串拼一起
        char out_exe[MAX_PATH_LEN * 4];
        {
            const char* base = path;
            const char* b1 = strrchr(path, '\\');
            const char* b2 = strrchr(path, '/');
            if (b1 || b2) {
                const char* bsep = b1;
                if (b2 && (!b1 || b2 > b1)) bsep = b2;
                base = bsep + 1;
            }
            char stem[MAX_PATH_LEN];
            strncpy(stem, base, sizeof(stem) - 1);
            stem[sizeof(stem) - 1] = '\0';
            char* stem_dot = strrchr(stem, '.');
            if (stem_dot) *stem_dot = '\0';
            size_t dlen = strlen(out_dir);
            const char* dsep = (dlen > 0 && out_dir[dlen - 1] != '\\' &&
                                out_dir[dlen - 1] != '/') ? PSEP : "";
            // ★ 2026-12-26：扩展名按**目标平台**（Windows=".exe"，Linux/macOS=""）
            snprintf(out_exe, sizeof(out_exe), "%s%s%s%s", out_dir, dsep, stem,
                     package_pack_target_ext(pack_target));
        }
        printf("[pack] 输出目录: %s\n", out_dir);

        // 依赖的原生库直接复制到 exe 旁（不能放子目录：Windows 解析 DLL 自身依赖时
        // 只搜主 exe 目录/系统目录/PATH，不看 DLL 自己所在的目录 ⇒ SDL3_image→SDL3 会断）
        if (onefile) {
            printf("[pack] 单文件: dist 内只产出可执行文件；库与资源在首次运行时解包到用户缓存目录\n");
            // 切换过模式的话，dist 里可能还留着上次目录模式拷进去的同名文件 —— 只提示不删
            // （输出目录是用户的，误删代价远大于留个提示）
            int stale = 0;
            for (int i = 0; i < pack_lib_count; i++) {
                size_t dlen = strlen(out_dir);
                const char* dsep = (dlen > 0 && out_dir[dlen - 1] != '\\' &&
                                    out_dir[dlen - 1] != '/') ? PSEP : "";
                char p[MAX_PATH_LEN * 4];
                snprintf(p, sizeof(p), "%s%s%s", out_dir, dsep, pack_libs[i].file_name);
                if (!pack_file_exists_utf8(p)) continue;
                if (stale == 0) {
                    printf("[pack] 注意: dist 内仍有上次遗留的同名文件（单文件分发只需 exe，可自行删除）:\n");
                }
                printf("        %s\n", pack_libs[i].file_name);
                stale++;
            }
        } else if (pack_lib_count > 0) {
            printf("[pack] 复制原生库 %d 个:\n", pack_lib_count);
            for (int i = 0; i < pack_lib_count; i++) {
                size_t dlen = strlen(out_dir);
                const char* dsep = (dlen > 0 && out_dir[dlen - 1] != '\\' &&
                                    out_dir[dlen - 1] != '/') ? PSEP : "";
                char dst[MAX_PATH_LEN * 4];
                snprintf(dst, sizeof(dst), "%s%s%s", out_dir, dsep, pack_libs[i].file_name);
                if (package_copy_file(pack_libs[i].src_path, dst) != 0) {
                    fprintf(stderr, "[pack] 错误: 复制原生库失败: %s -> %s\n",
                            pack_libs[i].src_path, dst);
                    package_pack_libs_free(pack_libs, pack_lib_count);
                    package_pack_res_free(pack_res, pack_res_count);
                    free(res_blob);
                    free(bin_path);
                    return -1;
                }
                printf("        %s  ← %s\n", pack_libs[i].file_name, pack_libs[i].from_pkg);
            }
        } else {
            printf("[pack] 无需复制原生库（依赖里没有原生库声明）\n");
        }
        package_pack_libs_free(pack_libs, pack_lib_count);
        // 资源清单的内容已拷进 res_blob，这里即可释放（blob 到写盘后再释放）
        package_pack_res_free(pack_res, pack_res_count);

        // 查找目标平台的 leno_vm（见 pack_resolve_vm：交叉打包时挑对应平台的 VM 文件）
        //   Windows 目标：leno_vm.exe / leno_vm_gui.exe（按 console 选择）
        //   Linux x64 目标：leno_vm（仓库 build/leno_vm 即 Linux ELF）或 leno_vm_linux_x64
        //   macOS × / Linux arm64：预留命名（放好对应 VM 文件即可用同一路径打包）
        char vm_exe[MAX_PATH_LEN];
        if (!pack_resolve_vm(pack_target, use_gui_vm, vm_exe, sizeof(vm_exe))) {
            char vmdir[MAX_PATH_LEN];
            const char* names[4];
            int nn = pack_vm_candidates(pack_target, use_gui_vm, names, 4);
            if (!pack_compiler_dir(vmdir, sizeof(vmdir))) vmdir[0] = '\0';
            fprintf(stderr, "[错误] 找不到目标平台 %s 的 VM 运行时\n",
                    package_platform_name(pack_target));
            fprintf(stderr, "       编译器目录: %s\n", vmdir[0] ? vmdir : "(未知)");
            for (int ci = 0; ci < nn; ci++) {
                fprintf(stderr, "       需要文件: %s%s\n", vmdir, names[ci]);
            }
            if (pack_target == PLATFORM_LINUX_X64 || pack_target == PLATFORM_LINUX_ARM64) {
                fprintf(stderr, "       提示: 把对应 Linux VM 放编译器同目录"
                                "（x64: leno_vm_linux_x64 或 leno_vm；arm64: leno_vm_linux_arm64）\n");
            } else if (pack_target == PLATFORM_MACOS_X64 || pack_target == PLATFORM_MACOS_ARM64) {
                fprintf(stderr, "       提示: macOS 打包接口已预留——提供对应 Mach-O 的 %s 即可\n",
                        nn > 0 ? names[0] : "leno_vm_macos_*");
            } else if (package_platform_is_windows(pack_target)) {
                fprintf(stderr, "       提示: 先运行 build_vm.bat 重建 leno_vm / leno_vm_gui\n");
            } else {
                fprintf(stderr, "       提示: 请先运行 build_vm.sh 构建 VM 运行时\n");
            }
#ifdef _WIN32
            { wchar_t wp[MAX_PATH_LEN]; MultiByteToWideChar(CP_UTF8, 0, bin_path, -1, wp, MAX_PATH_LEN); _wremove(wp); }
#else
            remove(bin_path);
#endif
            free(bin_path);
            return -1;
        }

        // 读取目标 VM 文件
#ifdef _WIN32
        wchar_t wvm_exe[MAX_PATH_LEN];
        MultiByteToWideChar(CP_UTF8, 0, vm_exe, -1, wvm_exe, MAX_PATH_LEN);
        FILE* vm_fp = _wfopen(wvm_exe, L"rb");
#else
        FILE* vm_fp = fopen(vm_exe, "rb");
#endif
        if (!vm_fp) {
            fprintf(stderr, "[错误] 无法打开目标 VM: %s\n", vm_exe);
#ifdef _WIN32
            { wchar_t wp[MAX_PATH_LEN]; MultiByteToWideChar(CP_UTF8, 0, bin_path, -1, wp, MAX_PATH_LEN); _wremove(wp); }
#else
            remove(bin_path);
#endif
            free(bin_path);
            return -1;
        }
        fseek(vm_fp, 0, SEEK_END);
        long vm_size = ftell(vm_fp);
        fseek(vm_fp, 0, SEEK_SET);
        unsigned char* vm_data = (unsigned char*)malloc(vm_size);
        if (!vm_data) {
            fclose(vm_fp);
            free(bin_path);
            return -1;
        }
        if (fread(vm_data, 1, vm_size, vm_fp) != (size_t)vm_size) {
            fclose(vm_fp);
            free(vm_data);
            free(bin_path);
            return -1;
        }
        fclose(vm_fp);

        // ---- 打包前握手（2026-09-25）----
        // 让即将内嵌的这个 VM 校验本次产物：读不出来 ⇒ 打包失败，**不产出坏可执行文件**。
        // （以前会"打包成功"、双击时才以「内存反序列化失败: 5」闪退；见上面
        //   pack_vm_check_lenb 的说明。）
        // ★ 2026-12-26：跨平台打包时无法在宿主执行目标 VM（如 Windows 上跑 Linux ELF）
        //   ⇒ 跳过外部握手，只做提示；目标 VM 由同一份源码构建，版本由发布流程对齐。
        if (pack_target == package_get_platform()) {
            int check_rc = pack_vm_check_lenb(vm_exe, bin_path);
            if (check_rc != 0) {
                fprintf(stderr, "[pack] 错误: 即将内嵌的 VM 读不了本次编译产物（VM 退出码 %d）\n",
                        check_rc);
                fprintf(stderr, "       VM: %s\n", vm_exe);
                fprintf(stderr, "       常见原因: 编译器侧改过（序列化格式 / LENO_BIN_VERSION）"
                                "而 VM 还是旧的\n");
                fprintf(stderr, "       处理: 先运行 build_vm.bat 重建 leno_vm / leno_vm_gui，"
                                "再重新打包\n");
                fprintf(stderr, "       （本次未产出可执行文件；编译出的 .lenb 已保留: %s）\n", bin_path);
                free(vm_data);
                free(bin_path);
                return -1;
            }
        } else {
            printf("[pack] 跨平台打包（宿主 %s → 目标 %s）：跳过目标 VM 执行握手\n",
                   package_platform_name(package_get_platform()),
                   package_platform_name(pack_target));
        }

        // resource.toml [pack] icon：把 **VM 副本**的应用图标换掉。
        // ⚠ 必须在这一步做（prepend 之前）：图标在 PE 资源段里，也就是文件最开头那段；
        //   而 EndUpdateResource 会按 PE 结构重写整个文件 —— 对**最终 exe**（尾部还挂着
        //   资源段 + lenb）调用会把它们一起丢掉。详见 src/package/package_icon.c。
        // ★ 2026-12-26：只有**目标平台是 Windows** 才做 PE 图标替换；交叉打包 Linux 时
        //   VM 是 ELF，硬做 PE 替换会失败/破坏文件 ⇒ 跳过，改由下面生成 .desktop/PNG。
        if (pack_icon[0]) {
            if (package_platform_is_windows(pack_target)) {
#ifdef _WIN32
                unsigned char* vm_patched = NULL;
                size_t vm_patched_size = 0;
                char icon_err[256];
                int icon_rc = package_icon_replace(vm_data, (size_t)vm_size, pack_icon,
                                                   &vm_patched, &vm_patched_size,
                                                   icon_err, sizeof(icon_err));
                if (icon_rc == 0) {
                    free(vm_data);
                    vm_data = vm_patched;
                    vm_size = (long)vm_patched_size;
                    printf("[pack] 图标: %s\n", pack_icon);
                } else {
                    // 用户明确指定了图标 ⇒ 失败就响亮中止，别静默给一个没图标的产物
                    fprintf(stderr, "[pack] 错误: 替换图标失败: %s\n", icon_err);
                    free(vm_data);
                    free(bin_path);
                    return -1;
                }
#else
                printf("[pack] 提示: 宿主机没有 PE 资源段接口；交叉打包 Windows 目标的图标已忽略\n");
#endif
            } else if (package_platform_os_name(pack_target)[0] &&
                       strcmp(package_platform_os_name(pack_target), "linux") == 0) {
                // Linux 没有 PE 资源段可换图标 ⇒ 改由下面在**输出目录**里产 .desktop + PNG
                printf("[pack] 提示: 目标平台 Linux 无 PE 资源段；[pack] icon 将用于生成桌面图标（.desktop/PNG）\n");
            } else {
                printf("[pack] 提示: 目标平台 %s 图标机制暂未实现（接口已预留）；[pack] icon 已忽略\n",
                       package_platform_name(pack_target));
            }
        }

        // 读取编译好的 .lenb 文件
#ifdef _WIN32
        wchar_t wlenb_path[MAX_PATH_LEN];
        MultiByteToWideChar(CP_UTF8, 0, bin_path, -1, wlenb_path, MAX_PATH_LEN);
        FILE* lenb_fp = _wfopen(wlenb_path, L"rb");
#else
        FILE* lenb_fp = fopen(bin_path, "rb");
#endif
        if (!lenb_fp) {
            fprintf(stderr, "[错误] 无法读取编译产物: %s\n", bin_path);
            free(vm_data);
#ifdef _WIN32
            { wchar_t wp[MAX_PATH_LEN]; MultiByteToWideChar(CP_UTF8, 0, bin_path, -1, wp, MAX_PATH_LEN); _wremove(wp); }
#else
            remove(bin_path);
#endif
            free(bin_path);
            return -1;
        }
        fseek(lenb_fp, 0, SEEK_END);
        long lenb_size = ftell(lenb_fp);
        fseek(lenb_fp, 0, SEEK_SET);
        unsigned char* lenb_data = (unsigned char*)malloc(lenb_size);
        if (!lenb_data) {
            fclose(lenb_fp);
            free(vm_data);
#ifdef _WIN32
            { wchar_t wp[MAX_PATH_LEN]; MultiByteToWideChar(CP_UTF8, 0, bin_path, -1, wp, MAX_PATH_LEN); _wremove(wp); }
#else
            remove(bin_path);
#endif
            free(bin_path);
            return -1;
        }
        if (fread(lenb_data, 1, lenb_size, lenb_fp) != (size_t)lenb_size) {
            fclose(lenb_fp);
            free(lenb_data);
            free(vm_data);
            free(bin_path);
            return -1;
        }
        fclose(lenb_fp);

        // 删除临时 .lenb 文件（已读入内存）
#ifdef _WIN32
        { wchar_t wp[MAX_PATH_LEN]; MultiByteToWideChar(CP_UTF8, 0, bin_path, -1, wp, MAX_PATH_LEN); _wremove(wp); }
#else
        remove(bin_path);
#endif

        // 写入输出文件。
        //   目录模式:  [vm 数据] [lenb 数据] [4B lenb_size] [4B LENB_MAGIC]
        //   单文件模式: [vm 数据] [资源段] [4B 资源段大小] [4B RES_MAGIC]
        //                       [lenb 数据] [4B lenb_size] [4B LENB_MAGIC]
        //   资源段放在 lenb **之前** ⇒ 末尾 8 字节仍是 LENB_MAGIC，旧 VM 读新 exe 不受影响。
#ifdef _WIN32
        wchar_t wout_exe[MAX_PATH_LEN];
        MultiByteToWideChar(CP_UTF8, 0, out_exe, -1, wout_exe, MAX_PATH_LEN);
        FILE* out_fp = _wfopen(wout_exe, L"wb");
#else
        FILE* out_fp = fopen(out_exe, "wb");
#endif
        if (!out_fp) {
            fprintf(stderr, "[错误] 无法创建输出文件: %s\n", out_exe);
            free(res_blob);
            free(lenb_data);
            free(vm_data);
            free(bin_path);
            return -1;
        }
        fwrite(vm_data, 1, vm_size, out_fp);
        if (onefile) {
            fwrite(res_blob, 1, res_blob_size, out_fp);
            uint32_t res_size_le = (uint32_t)res_blob_size;
            fwrite(&res_size_le, 4, 1, out_fp);
            uint32_t res_magic = 0x524E454C; // "LENR"
            fwrite(&res_magic, 4, 1, out_fp);
        }
        fwrite(lenb_data, 1, lenb_size, out_fp);
        uint32_t lenb_size_le = (uint32_t)lenb_size;
        fwrite(&lenb_size_le, 4, 1, out_fp);
        uint32_t magic = 0x424E454C; // "LENB"
        fwrite(&magic, 4, 1, out_fp);
        fclose(out_fp);

        // ★ 2026-12-26：按**目标平台**处理权限与桌面入口（不再按宿主 #ifdef 判断）
        int target_is_linux = (pack_target == PLATFORM_LINUX_X64 ||
                               pack_target == PLATFORM_LINUX_ARM64);
#ifdef _WIN32
        if (target_is_linux) {
            printf("[pack] 提示: 交叉打包 Linux 产物在 Windows 上无法设置可执行位；"
                   "拷到 Linux 后请执行: chmod +x %s\n", out_exe);
        }
#else
        if (target_is_linux) chmod(out_exe, 0755);
#endif

        if (target_is_linux) {
        // ------------------------------------------------------------------
        // Linux/macOS：在输出目录里**顺带产出**桌面图标：<stem>.desktop + <stem>.png
        // ------------------------------------------------------------------
        // 为什么打包时要加这段：Windows 的图标是 PE 资源（见上面 package_icon_replace），
        //   而 **ELF 没有"内嵌图标"这个概念** ⇒ Linux 上要让产物"有图标"，只能靠一份
        //   `.desktop`（Icon= 指向 PNG）。此前非 Windows 只打印一句"已忽略" ⇒ 打包出的
        //   应用在 Linux 上**哪儿都不显示图标** ✗（用户实测反馈的就是这条）。
        // 只写进**输出目录**、不碰用户家目录：dist 是拿去分发的产物，装不装由使用者决定
        //   （装法见下面打印的提示）。缺 [pack] icon 或图标不是 PNG ⇒ 打印一行、**不算失败** ✓
        // 图标来源：`[pack] icon`。可以是 PNG，也可以是 tools/png_to_ico.leno 产出的
        //   **PNG 容器 .ico**（22 字节 ICO 头 + 原 PNG 数据 ⇒ 跳过前 22 字节即是图 ✓）
        // 桌面入口身份（2026-12-27）：`[pack] app_id` 优先（须与应用代码 SDL3.setAppId()
        //   一致 ⇒ 二进制改名也不会断 .desktop 匹配 ✓）；未声明回落二进制名（= SDL 默认
        //   app_id，旧行为 ✓）。另补 StartupWMClass=（X11 的 WM_CLASS 匹配键 ✓）。
        {
            const char* b1 = strrchr(out_exe, '\\');
            const char* b2 = strrchr(out_exe, '/');
            const char* bb = b1;
            if (b2 && (!b1 || b2 > b1)) bb = b2;
            char stem[MAX_PATH_LEN];
            // 显式判长拷贝（不用 snprintf）：源是 out_exe（4×MAX_PATH_LEN 量级），
            // 目标只有 MAX_PATH_LEN ⇒ GCC 会判 -Wformat-truncation（其实 basename 很短 ✓）
            {
                const char* src = bb ? bb + 1 : out_exe;
                size_t sl = strlen(src);
                if (sl >= sizeof(stem)) sl = sizeof(stem) - 1;
                memcpy(stem, src, sl);
                stem[sl] = '\0';
            }
            char* stem_dot = strrchr(stem, '.');
            if (stem_dot) *stem_dot = '\0';
            size_t dl = strlen(out_dir);
            const char* dsep = (dl > 0 && out_dir[dl - 1] != '\\' &&
                                out_dir[dl - 1] != '/') ? PSEP : "";
            // 桌面入口身份：[pack] app_id 优先（须与应用代码 setAppId() 一致 ✓），
            // 未声明回落二进制名（= SDL 默认 app_id，旧行为 ✓）。
            const char* desk_id = (pack_app_id[0] != '\0') ? pack_app_id : stem;

            int png_ok = 0;
            if (pack_icon[0]) {
                FILE* icf = fopen(pack_icon, "rb");
                if (icf) {
                    unsigned char head[30];
                    size_t hn = fread(head, 1, sizeof(head), icf);
                    long off = -1;
                    if (hn >= 8 && head[0] == 0x89 && head[1] == 'P' &&
                        head[2] == 'N' && head[3] == 'G') {
                        off = 0;                       // 本就是 PNG
                    } else if (hn >= 26 && head[22] == 0x89 && head[23] == 'P' &&
                               head[24] == 'N' && head[25] == 'G') {
                        off = 22;                      // PNG 容器 .ico
                    }
                    if (off >= 0) {
                        char png_path[MAX_PATH_LEN * 4];
                        snprintf(png_path, sizeof(png_path), "%s%s%s.png", out_dir, dsep, desk_id);
                        fseek(icf, off, SEEK_SET);
                        FILE* png_fp = fopen(png_path, "wb");
                        if (png_fp) {
                            unsigned char buf[4096];
                            size_t r;
                            while ((r = fread(buf, 1, sizeof(buf), icf)) > 0) fwrite(buf, 1, r, png_fp);
                            fclose(png_fp);
                            png_ok = 1;
                            printf("[pack] 桌面图标 PNG: %s\n", png_path);
                        }
                    }
                    fclose(icf);
                }
            }

            if (png_ok) {
                char desk_path[MAX_PATH_LEN * 4];
                snprintf(desk_path, sizeof(desk_path), "%s%s%s.desktop", out_dir, dsep, desk_id);
                // Exec 必须写**绝对路径**：.desktop 装到 ~/.local/share 之后，它的工作目录
                // 不再是生成时那个目录（打相对路径 ⇒ 点了没反应 ✗）。realpath 失败就用原值。
                // ★ 2026-12-26：交叉打包（Windows 宿主 → Linux 目标）时 out_exe 是 Windows
                //   路径，不能写进 Linux .desktop ⇒ 用裸名（装到 PATH 或用户自行改绝对路径）。
                const char* exec_path = stem;
#ifndef _WIN32
                char abs_exe[MAX_PATH_LEN];
                if (realpath(out_exe, abs_exe)) exec_path = abs_exe;
#endif
                FILE* dfp = fopen(desk_path, "w");
                if (dfp) {
                    // Terminal：GUI 应用（脚本里 _console(false) ⇒ g_use_gui_vm）不弹终端；
                    // 其余按控制台程序处理（Terminal=true，双击能看到输出 ✓）
                    // 不写 Categories：应用类目因程序而异，猜错不如不写（Freedesktop 允许省略 ✓）
                    // StartupWMClass（2026-12-27）：X11 侧 WM_CLASS → .desktop 的匹配键（GNOME 用 ✓）；
                    //   Wayland 上 SDL 直接以 app_id 当 WM_CLASS ⇒ 这行空转但无害 ✓
                    fprintf(dfp,
                            "[Desktop Entry]\n"
                            "Type=Application\n"
                            "Name=%s\n"
                            "Exec=\"%s\" %%f\n"
                            "Icon=%s\n"
                            "Terminal=%s\n"
                            "StartupWMClass=%s\n",
                            desk_id, exec_path, desk_id, g_use_gui_vm ? "false" : "true", desk_id);
                    fclose(dfp);
                    printf("[pack] 桌面入口: %s\n", desk_path);
                    printf("[pack] Linux 菜单图标装法：%s.png → ~/.local/share/icons/hicolor/48x48/apps/ ，"
                           "%s.desktop → ~/.local/share/applications/（图标名即 %s ✓）\n",
                           desk_id, desk_id, desk_id);
                    if (pack_app_id[0] != '\0') {
                        printf("[pack] ⚠ app_id=%s 须与应用代码 SDL3.setAppId(\"%s\") 一致"
                               "（不一致 ⇒ 任务栏/菜单图标匹配不上 ✗）\n",
                               pack_app_id, pack_app_id);
                    }
                }
            } else {
                printf("[pack] 提示: 未产出 .desktop —— Linux 图标需要 [pack] icon 且为 PNG"
                       "（或 tools/png_to_ico.leno 产出的 PNG 容器 .ico）\n");
            }
        }
        } else if (pack_target == PLATFORM_MACOS_X64 || pack_target == PLATFORM_MACOS_ARM64) {
            // ★ 2026-12-26：macOS 打包接口预留（VM 找到即可走同一打包流程）；
            //   .app bundle / Info.plist 图标等 macOS 专属封装后续接在这里。
            printf("[pack] 提示: macOS 桌面封装（.app / Info.plist）接口已预留，本次仅产出可执行文件\n");
        }

        free(vm_data);
        free(lenb_data);
        free(res_blob);
        free(bin_path);

        {
            clock_t pack_end = clock();
            double embed_ms = (double)(pack_end - pack_compile_end) / CLOCKS_PER_SEC * 1000.0;
            double total_ms = (double)(pack_end - pack_t0) / CLOCKS_PER_SEC * 1000.0;
            printf("打包成功: %s -> %s (%.1f KB)%s\n", path, out_exe,
                   (vm_size + lenb_size + 8 + (onefile ? (double)res_blob_size + 8 : 0)) / 1024.0,
                   onefile ? " [单文件]" : "");
            if (onefile) {
                printf("单文件分发：只需拷贝这一个可执行文件；首次运行时依赖会自动解包到用户缓存目录\n");
            }
            printf("打包嵌入耗时: %.1f ms\n", embed_ms);
            printf("总耗时: %.1f ms\n", total_ms);
        }

        if (pauseMode) {
            printf("\n按任意键继续...");
            getchar();
        }
        return 0;
    }

    // 输出源代码
   if (!debugMode) 
    {
        // printf("===== 源代码 =====\n");
        //  printf("%s", source);
        //  printf("\n===== 执行结果 =====\n\n");
    }
    
    // ===== 入口文件缓存 =====
    // 检查入口文件的 .lenb 缓存，如果源码哈希不变则直接加载跳过编译
    if (module_loader_is_cache_enabled() && !compileMode && !packMode && !debugMode && !checkMode) {
        const char* abs_f = error_get_filename();
        const char* cache_dir = module_loader_get_cache_dir();
        if (abs_f && cache_dir && cache_dir[0]) {
            // 计算源码哈希
            uint64_t src_hash = serialize_source_hash(source, strlen(source));
            // 生成缓存路径：<cache_dir>entry_<hash>.lenb
            char cache_dir_norm[MAX_PATH_LEN];
            strncpy(cache_dir_norm, cache_dir, MAX_PATH_LEN - 1);
            cache_dir_norm[MAX_PATH_LEN - 1] = '\0';
            size_t dlen = strlen(cache_dir_norm);
            // 确保目录后有分隔符
    #ifdef _WIN32
            if (dlen > 0 && cache_dir_norm[dlen-1] != '\\' && cache_dir_norm[dlen-1] != '/') {
                cache_dir_norm[dlen] = '\\'; cache_dir_norm[dlen+1] = '\0';
            }
    #else
            if (dlen > 0 && cache_dir_norm[dlen-1] != '/') {
                cache_dir_norm[dlen] = '/'; cache_dir_norm[dlen+1] = '\0';
            }
    #endif
            snprintf(g_entry_cache_path, sizeof(g_entry_cache_path),
                     "%sentry_%llx.lenb", cache_dir_norm, (unsigned long long)src_hash);
            snprintf(g_entry_deps_path, sizeof(g_entry_deps_path),
                     "%s.deps", g_entry_cache_path);
            g_entry_cache_enabled = 1;

            // 依赖清单校验：.lenb 里内联了全部 import 模块的字节码，而它的键只含入口
            // 文件——只改被引用模块（入口不变）时键不变却已过期。清单缺失/不符即视为
            // 未命中，并把过期的入口缓存删掉（避免遗留与误用）。
            if (entry_deps_valid(g_entry_deps_path) != 0) {
                entry_deps_remove(g_entry_cache_path);
                entry_deps_remove(g_entry_deps_path);
            } else {
                // 尝试加载缓存
                Chunk entry_chunk;
                Scope* entry_scope = NULL;
                SerializeResult cache_sr = chunk_deserialize(g_entry_cache_path, &entry_chunk, &entry_scope);
                if (cache_sr == SERIALIZE_OK) {
                    register_defs_from_chunk(&entry_chunk);
                    gc_init();
                    fix_module_function_ptrs(&entry_chunk);
                    vm_init_with_scope(entry_scope);
                    vm_load(&entry_chunk);
                    int ret = vm_run();
                    chunk_free(&entry_chunk);
                    gc_free_all();
                    free(source);
                    if (ret != 0 || error_has_any()) {
                        error_print_all();
                        warning_print_all();
                        return -1;
                    }
                    warning_print_all();
                    return vm_get_exit_code();
                }
            }
        }
    }

    int result = lenolang_run(source);
    free(source);
    
    // 暂停模式
    if (pauseMode) {
        printf("\n按任意键继续...");
        getchar();
    }
    
    return result;
}


// 主函数逻辑
static int main_logic(int argc, char** argv) {
    setupConsole();
    // ★ 2026-10-11：错误可见性（无控制台发布版把输出落日志；终端里跑就接父控制台 ✓）
    leno_error_init();

    // 注册模块编译器函数指针（解耦 module_loader 和编译器）
    set_module_compile_func(compile_module_new);

    // 环境变量禁用缓存（LENO_NO_CACHE=1）
    if (getenv("LENO_NO_CACHE") != NULL) {
        module_loader_set_cache_enabled(0);
    }

    // 保存命令行参数，供 _args() 全局函数使用
    g_argc = argc;
    g_argv = argv;

    const char* filePath = NULL;
    char* joined_path = NULL;  // 动态分配，用于拼接含空格的路径（需在返回前释放）
    
    // 解析参数
    // Leno 内置选项（--pause, --debug 等）**只在脚本路径之前**生效（P2 彻底化，2026-09-26）
    // 第一个非选项参数作为脚本路径，之后的参数**原样**传给脚本（含 '-' 开头的，与帮助文案一致）
    // 支持含空格的路径：如果首个非选项参数不是有效文件，尝试拼接后续参数
    int file_arg_start = -1;  // 第一个非选项参数的索引
    int options_terminated = 0;  // 是否已遇到 '--'（终止解释器自己的选项解析；P2）
    int target_explicit = 0;  // 是否显式给了 --target（与 --pack-target 的自动裁剪区分）
    for (int i = 1; i < argc; i++) {
        // ★ P2 彻底化（2026-09-26）：**脚本路径之后（或 '--' 之后）的参数
        //   一律属于脚本 / 位置参数**，解释器的内置旗标不再生效。
        //   P2 当时只处理了"未知选项"这一面 —— `leno.exe trae_sign.leno --list` 会打印解释器帮助、
        //   **脚本根本不跑** ✗（移植 TraeSign 时几乎静默地卡住；参考件的 CLI 全是 --status/--json/--list，
        //   照抄必踩）；但与内置名**撞名**的参数（-h/--help/-v/--version/-c/-p/-o/--debug/--pause/
        //   --no-cache …）仍被吃掉：`leno x.leno -v` 打印版本、脚本永不执行 ✗；`leno x.leno --no-cache`
        //   则是"双重生效"（脚本收到 + 解释器也照做）✗ —— 与帮助里那句"<文件> 之后的参数**原样**
        //   传给脚本"自相矛盾。⇒ 判据统一为：**内置旗标写在脚本路径之前**（仓库内既有用法
        //   `build\leno.exe --no-cache -c examples\x.leno` 全是这个形态 ✓）。
        //   这条与 `_args()` 的取法一致：它把"脚本路径之后"的参数**原样**返回。
        if (options_terminated || file_arg_start >= 0) {
            if (file_arg_start < 0) {
                // '--' 之后的第一个参数就是脚本路径，哪怕它以 '-' 开头
                file_arg_start = i;
            }
            continue;
        }

        // 先检查是否是 Leno 内置选项（只在脚本路径之前、且未遇到 '--' 时才会走到这里）
        if (strcmp(argv[i], "--pause") == 0) {
            pauseMode = 1;
            continue;
        } else if (strcmp(argv[i], "--debug") == 0) {
            debugMode = 1;
            continue;
        } else if (strcmp(argv[i], "--debug-out") == 0) {
            debugMode = 1;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                debugOutFile = argv[i + 1];
                i++;  // 消费文件名参数
            } else {
                fprintf(stderr, "错误: --debug-out 需要指定输出文件路径\n");
                return 1;
            }
            continue;
        } else if (strcmp(argv[i], "--compile") == 0 || strcmp(argv[i], "-c") == 0) {
            compileMode = 1;
            continue;
        } else if (strcmp(argv[i], "--module") == 0 || strcmp(argv[i], "-m") == 0) {
            // ★ 2026-12-30：编译为可动态加载的模块包（.lenm），运行期由 modules.load_* 加载
            moduleMode = 1;
            continue;
        } else if (strncmp(argv[i], "--module-version=", 17) == 0) {
            // ★ 2026-12-31：写入 .lenm header 的版本字符串（modules.version / load_pkg 用）
            g_module_version = argv[i] + 17;
            continue;
        } else if (strcmp(argv[i], "--check") == 0) {
            // 完整编译检查：parse + 语义 + codegen（**含被 import 的模块**），有错非零退出，
            //   **不写 .lenb**（B12）。
            //   ★ 2026-10-20 修：原来早退在"语义之后"，而模块是在 **codegen 遇到 import 时**
            //     才编译的 ⇒ 模块体一条都没查，`int x = "oops"` 也能打印"检查通过"（假的安心 ✗）。
            //     现在早退点挪到 codegen 之后，代价是也要跑一遍 codegen（约 +30ms），
            //     换来"通过"真的可信。
            //   用途：编辑器 / CI / 预提交钩子的"不产生产物"入口。
            //   ⚠ 副作用：模块的 `.lenomc` 缓存会照常写（与 `-c` 一致，缓存可重建）
            //   ⚠ 与内部的 `--check-bin`（校验**已打包的** .lenb，见 pack 分支）不是一回事。
            checkMode = 1;
            continue;
        } else if (strcmp(argv[i], "--pack") == 0 || strcmp(argv[i], "-p") == 0) {
            packMode = 1;
            continue;
        } else if (strcmp(argv[i], "--pack-dir") == 0 || strcmp(argv[i], "-o") == 0) {
            // 打包输出目录（相对当前工作目录；默认 <源码目录>/dist）
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                packOutDir = argv[i + 1];
                i++;  // 消费目录参数
            } else {
                fprintf(stderr, "错误: -o/--pack-dir 需要指定输出目录\n");
                return 1;
            }
            continue;
        } else if (strncmp(argv[i], "--pack-dir=", 11) == 0 || strncmp(argv[i], "-o=", 3) == 0) {
            // ★ 2026-10-25：支持 `=` 形态（`-o=dist` / `--pack-dir=dist`）。
            //   原来只认空格分隔 ⇒ `-o=dist` 被当成**未知选项**（或落到脚本参数里），
            //   而报错又不明显：实测 `leno -p a.leno -o=dist` 照样打包到默认的 `dist\`，
            //   命令还报"打包成功"✗ ⇒ 用户以为换了目录，其实没有。
            const char* v = (argv[i][2] == '=') ? argv[i] + 3 : argv[i] + 11;
            if (!v[0]) {
                fprintf(stderr, "错误: %s 后面要跟输出目录（如 `-o=dist`）\n", argv[i]);
                return 1;
            }
            packOutDir = (char*)v;
            continue;
        } else if (strcmp(argv[i], "--onefile") == 0) {
            // 单文件打包：把 [native-libs] 的库与 [pack] resources 内嵌进 exe，
            // 首次运行解包到**用户缓存目录**（按内容哈希分目录；详见 vm_main.c 的
            // extract_embedded_resources）。**不是** exe 旁 —— 那样会污染桌面/下载目录。
            onefileMode = 1;
            continue;
        } else if (strcmp(argv[i], "--console") == 0) {
            // 打包时强制用控制台版 leno_vm.exe（覆盖脚本里的 _console(false) 自动检测）
            if (packConsoleMode == PACK_CONSOLE_NONE) {
                fprintf(stderr, "错误: --console 与 --no-console 互斥\n");
                return 1;
            }
            packConsoleMode = PACK_CONSOLE_FORCE;
            continue;
        } else if (strcmp(argv[i], "--no-console") == 0) {
            // 打包时强制用无控制台版 leno_vm_gui.exe（-mwindows；Windows 才有此变体）
            if (packConsoleMode == PACK_CONSOLE_FORCE) {
                fprintf(stderr, "错误: --console 与 --no-console 互斥\n");
                return 1;
            }
            packConsoleMode = PACK_CONSOLE_NONE;
            continue;
        } else if (strcmp(argv[i], "--gc-stress") == 0 ||
                   strncmp(argv[i], "--gc-stress=", 12) == 0) {
            // GC 压力模式（见 leno_value.h 的说明）：每 N 次分配强制回收 + 每次回收后验对象图。
            //   目的不是快，是把"依赖分配节奏才出现"的 GC 缺陷变成必现。
            //   ⚠ 必须写在**脚本路径之前**（之后的参数归脚本，见 T22）。
            int every = 64;
            if (strncmp(argv[i], "--gc-stress=", 12) == 0) {
                const char* spec = argv[i] + 12;
                int parsed = atoi(spec);
                if (parsed > 0) every = parsed;
            }
            gc_request_stress(every);
            continue;
        } else if (strcmp(argv[i], "--no-cache") == 0) {
            module_loader_set_cache_enabled(0);
            continue;
        } else if (strncmp(argv[i], "--target=", 9) == 0) {
            // 编译目标（编译期条件剪枝用，见 leno_optimize.h）：
            //   --target=windows / --target=linux-arm64 / --target=macos …
            // ⚠ 指定后**必须关掉编译缓存**：入口/模块缓存的键只含源码哈希 + exe 指纹，
            //   **不含目标** ⇒ 同一份源码在两个目标下会算出同一个键 ⇒ 会命中错误产物 ✗
            //   （交叉检查本来也不需要缓存 ✓）
            const char* spec = argv[i] + 9;
            if (optimize_set_target(spec) != 0) {
                fprintf(stderr,
                        "错误: 不认识的 --target=%s（可用: windows / linux / macos，"
                        "可带架构 -x64 / -arm64，如 linux-arm64）\n", spec);
                return 64;
            }
            target_explicit = 1;
            module_loader_set_cache_enabled(0);
            continue;
        } else if (strncmp(argv[i], "--pack-target=", 14) == 0) {
            // ★ 2026-12-26：交叉打包目标平台（只在 -p 时生效）：
            //   决定选哪个 VM 基底（如 Linux 的 leno_vm）、收哪套 [native-libs]
            //   （linux 键的 .so）以及输出扩展名/桌面图标；见 package_parse_platform。
            const char* spec = argv[i] + 14;
            if (package_parse_platform(spec, &packTargetPlatform) != 0) {
                fprintf(stderr,
                        "错误: 不认识的 --pack-target=%s（可用: windows / linux / macos，"
                        "可带架构 -x64 / -arm64，如 linux-x64）\n", spec);
                return 64;
            }
            packTargetSpecified = 1;
            continue;
        } else if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            printVersion();
            return 0;
        } else if (strcmp(argv[i], "--init") == 0) {
            initMode = 1;
            continue;
        } else if (strcmp(argv[i], "--install") == 0) {
            /* 2026-12-20：旧的 C 层包安装（Git/本地目录）已迁出到独立项目 lenopm */
            fprintf(stderr, "错误: --install 已移除，包管理已改用 lenopm（独立命令，与 leno.exe 同目录）\n");
            fprintf(stderr, "  例: lenopm install <包名>\n");
            fprintf(stderr, "      lenopm install    （按当前目录 leno.toml 安装依赖）\n");
            fprintf(stderr, "      lenopm search / publish / login ...\n");
            return 64;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printHelp(argv[0]);
            return 0;
        }

        // 非选项参数
        if (argv[i][0] != '-') {
            if (file_arg_start < 0) {
                file_arg_start = i;
            }
            // 后续非选项参数保留给脚本（由 _args() 获取）
            continue;
        }

        // '--'：显式终止**解释器自己**的选项解析。只在脚本路径之前有意义：
        // 脚本路径之后的 '--' 与其它参数一样原样交给脚本（与 _args() 的取法保持一致）。
        if (file_arg_start < 0 && strcmp(argv[i], "--") == 0) {
            options_terminated = 1;
            continue;
        }

        // 未知的 '-' 开头选项（只会在脚本路径之前、且未遇到 '--' 时到达这里）
        fprintf(stderr, "未知选项: %s\n", argv[i]);
        printHelp(argv[0]);
        return 64;
    }

    // 尝试拼接非选项参数以支持含空格的文件路径
    // 从 file_arg_start 开始，逐步拼接更多参数，直到找到存在的文件
    if (file_arg_start >= 0) {
        char buf[MAX_PATH_LEN];
        buf[0] = '\0';
        filePath = NULL;
        for (int i = file_arg_start; i < argc; i++) {
            // 跳过已被识别为选项的参数
            if (strcmp(argv[i], "--pause") == 0 || strcmp(argv[i], "--debug") == 0 ||
                strcmp(argv[i], "--compile") == 0 || strcmp(argv[i], "-c") == 0 ||
                strcmp(argv[i], "--module") == 0 || strcmp(argv[i], "-m") == 0 ||
                strcmp(argv[i], "--pack") == 0 || strcmp(argv[i], "-p") == 0 ||
                strcmp(argv[i], "--pack-dir") == 0 || strcmp(argv[i], "-o") == 0 ||
                strcmp(argv[i], "--onefile") == 0 ||
                strcmp(argv[i], "--console") == 0 || strcmp(argv[i], "--no-console") == 0 ||
                strcmp(argv[i], "--no-cache") == 0 ||
                strcmp(argv[i], "--init") == 0 ||
                strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0 ||
                strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
                continue;
            }
            // 跳过选项参数（但 '--' 之后不再跳过：那之后的 '-' 开头参数是脚本路径/参数，P2）
            if (argv[i][0] == '-' && !options_terminated) continue;

            if (buf[0] != '\0') {
                size_t cur_len = strlen(buf);
                if (cur_len + 1 < MAX_PATH_LEN) {
                    buf[cur_len] = ' ';
                    buf[cur_len + 1] = '\0';
                }
            }
            size_t remain = MAX_PATH_LEN - strlen(buf) - 1;
            strncat(buf, argv[i], remain);

            // 检查拼接后的路径是否存在（文件或目录）
#ifdef _WIN32
            int wlen = MultiByteToWideChar(CP_UTF8, 0, buf, -1, NULL, 0);
            if (wlen > 0) {
                wchar_t* wcheck = (wchar_t*)malloc(wlen * sizeof(wchar_t));
                if (wcheck) {
                    MultiByteToWideChar(CP_UTF8, 0, buf, -1, wcheck, wlen);
                    DWORD attrs = GetFileAttributesW(wcheck);
                    free(wcheck);
                    if (attrs != INVALID_FILE_ATTRIBUTES) {
                        joined_path = strdup(buf);
                        filePath = joined_path;
                        break;
                    }
                }
            }
#else
            struct stat st;
            if (stat(buf, &st) == 0) {
                joined_path = strdup(buf);
                filePath = joined_path;
                break;
            }
#endif
        }
        // 如果拼接后仍未找到有效路径，使用第一个非选项参数
        if (!filePath) {
            for (int i = file_arg_start; i < argc; i++) {
                if (strcmp(argv[i], "--pause") == 0 || strcmp(argv[i], "--debug") == 0 ||
                        strcmp(argv[i], "--compile") == 0 || strcmp(argv[i], "-c") == 0 ||
                strcmp(argv[i], "--module") == 0 || strcmp(argv[i], "-m") == 0 ||
                    strcmp(argv[i], "--pack") == 0 || strcmp(argv[i], "-p") == 0 ||
                    strcmp(argv[i], "--pack-dir") == 0 || strcmp(argv[i], "-o") == 0 ||
                    strcmp(argv[i], "--onefile") == 0 ||
                    strcmp(argv[i], "--console") == 0 || strcmp(argv[i], "--no-console") == 0 ||
                    strcmp(argv[i], "--no-cache") == 0 ||
                    strcmp(argv[i], "--init") == 0 ||
                    strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0 ||
                    strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
                    continue;
                }
                if (argv[i][0] == '-') continue;
                filePath = argv[i];
                break;
            }
        }
    }
    
    // ★ 2026-12-26：--pack-target 只服务打包；未显式给 --target 时跟随打包目标
    //   （否则 Windows 上 `-p --pack-target=linux-x64` 会把 target.* 条件仍按宿主裁剪）
    if (packTargetSpecified) {
        if (!packMode) {
            fprintf(stderr, "错误: --pack-target 只能与 -p/--pack 一起使用\n");
            free(joined_path);
            return 1;
        }
        if (!target_explicit) {
            const char* tspec = package_platform_name(packTargetPlatform);
            if (optimize_set_target(tspec) != 0) {
                fprintf(stderr, "错误: 无法把打包目标 %s 作为编译 target\n", tspec ? tspec : "?");
                free(joined_path);
                return 1;
            }
            module_loader_set_cache_enabled(0);
        }
    }

    // S10（2026-10-01 收官）：注册"基于 parser AST 的导出名提供者"。
    //   ⚠ 必须在**任何模块加载/编译之前** ⇒ 之后 copy_module_export_names 与
    //     module_has_method 都走语法（扫描链的 export_names 退居 VM-only 回退）✓
    module_ast_exports_register();
    // S10：注册"AST 符号填充器"（扫描链跑完后，按声明种类由 AST 建表/覆盖）。
    //   落地顺序与踩坑记录见 LenoDocsSrc/site/单一事实来源与重复实现收敛.html 的"实例十二·补四"：
    //   7 类文本扫描（struct / var / func / enum / face / cstruct / alias）**已全部退役**
    //   ⇒ 扫描链只剩 `use` / `import` 传导与模块体那点骨架 ✓
    module_ast_symbols_register();

    if (initMode) {
        int result;
        if (filePath) {
            /* 如果参数包含路径分隔符，当作目录路径；否则在当前目录下创建子目录 */
            int is_path = strchr(filePath, '/') || strchr(filePath, '\\');
            if (is_path) {
                result = package_init(filePath, NULL);
            } else {
                result = package_init(filePath, filePath);
            }
        } else {
            result = package_init(".", NULL);
        }
        free(joined_path);
        return result;
    } else if (filePath == NULL) {
        // 没有文件参数，显示帮助信息
        printHelp(argv[0]);
        // 暂停以便用户查看帮助信息
        printf("\n按任意键继续...");
        getchar();
        free(joined_path);
        return 0;
    } else {
        // ★ 2026-11-17（F5）：项目在 leno.toml 里声明的 leno_version 现在**真的校验**。
        //   此前它只被解析、只写进 leno.lock，全仓没有一处拿它跟 LENO_VERSION 比较 ⇒
        //   用旧发行包的 leno.exe 编新代码时，报的是**已经修掉的假错**（实测：多返回值转发
        //   报"期望 [int, int]，实际 [int, int]"），而用户完全看不出"编译器太旧"。
        {
            char ver_msg[1024];
            if (!package_check_leno_version(filePath, LENO_VERSION, ver_msg, (int)sizeof(ver_msg))) {
                fprintf(stderr, "[错误] %s\n", ver_msg);
                free(joined_path);
                return 1;
            }
        }
        // 文件模式
        int result = lenolang_run_file(filePath);
        free(joined_path);
        return result;
    }
    
    free(joined_path);
}

#ifdef _WIN32
// Windows: 使用 wmain 支持 Unicode 命令行
int wmain(int argc, wchar_t* wargv[]) {
    // 注册模块编译器函数指针（解耦 module_loader 和编译器）
    set_module_compile_func(compile_module_new);

    // 将宽字符参数转换为 UTF-8
    char** argv = (char**)malloc((argc + 1) * sizeof(char*));
    if (!argv) {
        fprintf(stderr, "内存分配失败\n");
        return 1;
    }
    
    for (int i = 0; i < argc; i++) {
        int len = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, NULL, 0, NULL, NULL);
        argv[i] = (char*)malloc(len);
        if (!argv[i]) {
            fprintf(stderr, "内存分配失败\n");
            return 1;
        }
        WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, argv[i], len, NULL, NULL);
    }
    argv[argc] = NULL;
    
    int result = main_logic(argc, argv);

    // 进程内记忆化缓存（模块符号表 / 导出名清单）在一次性进程里也要显式清掉，
    // 否则最后一个编译留下的整张表会一直被持有到 exit（LeakSanitizer 会报泄漏）。
    module_symbol_table_reset_memo();
    module_ast_exports_cache_clear();
    // Channel 是 malloc + 引用计数的非 GC 对象 ⇒ GC 收不到，必须在这里整链收尾
    channel_free_all();
        atomic_free_all();   // Atomic 也是非 GC 对象（见 ObjAtomic 的说明）

    // 释放内存
    for (int i = 0; i < argc; i++) {
        free(argv[i]);
    }
    free(argv);
    
    return result;
}
#else
// Linux/macOS: 使用标准 main
int main(int argc, char* argv[]) {
    int result = main_logic(argc, argv);
    module_symbol_table_reset_memo();
    module_ast_exports_cache_clear();
    // Channel 是 malloc + 引用计数的非 GC 对象 ⇒ GC 收不到，必须在这里整链收尾
    channel_free_all();
        atomic_free_all();   // Atomic 也是非 GC 对象（见 ObjAtomic 的说明）
    return result;
}
#endif
