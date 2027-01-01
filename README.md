# Leno

**简体中文** | [English](README_EN.md)

![license](https://img.shields.io/badge/license-Apache%202.0-blue.svg)
![platform](https://img.shields.io/badge/platform-Windows%20%7C%20Linux%20%7C%20macOS-lightgrey.svg)
![build](https://img.shields.io/badge/build-build.bat%20%2F%20build.sh-success.svg)
![impl](https://img.shields.io/badge/impl-C99-orange.svg)

Leno 是一门**带静态类型检查的脚本语言** —— 由 C 实现，编译为字节码在虚拟机上运行。
变量与类型一经确定不可更改；内置 GC、协程、多线程、FFI、包管理与字节码打包，
也能直接写跨平台 GUI（自带 SDL3 模块）。

Leno 诞生于对编程语言设计的热爱与探索，虽非完美，但乐在其中。

## 定位

> **单人驱动的跨平台应用语言：单文件分发、FFI 直连 C、GUI 内置，语义简单到能一路追进编译器源码。**

它不想替代 Python / Rust / Go，服务的目标很具体：**一个人把桌面工具、命令行程序、小型服务写完，并直接发出去。**

**适合**：桌面 GUI 工具、命令行程序、内部服务、给 C 库套一层好用的壳。
**不适合**：需要庞大第三方生态、或多人长期协作的超大工程 —— 生态刻意收窄，只维护工具开发真正用得到的模块。

四条可以自己验证的差异：

- **分发干净**：编译成单个可执行文件，目标机器不需要运行时、不需要 `pip` / `node_modules`
- **FFI 是语法**：`clib` 声明式调用 + `cstruct` / `union` / `Ptr`，不是「能调，但要写一堆胶水」
- **GUI 随语言发版**：SDL3 是自带模块，不用自己拼第三方绑定
- **栈是开的**：语义、运行时、编译器都是这一份源码，怪问题能一路追到 C 里

<img src="assets/screenshots/dashboard-main.png" width="880" alt="LenoSDL3 数据看板：侧栏布局 / 控件组合 / 折线图 / Canvas 自绘圆环">

> 上图是 `leno_gui/应用/数据看板/` 的**真实运行截图**（用它的 `DSHOT` 无头截图钩子拍的，不是设计稿）——
> 一份代码同时演示了布局驱动整页、侧栏导航切页、控件组合与 Canvas 自绘。
> 跑起来：`build\leno.exe leno_gui\应用\数据看板\dashboard.leno`

| | |
| --- | --- |
| 版本 | 0.5.6 |
| 官网 · 文档 | <https://s4.v100.vip:19416/> （下载页 <https://s4.v100.vip:19416/download.html>） |
| 许可 | Apache 2.0 |
| 构建脚本 | Windows `build.bat` / Linux · macOS `build.sh` |
| 仓库规模 | 内置模块 21 个 · 扩展模块 22 个 · SDL3 源文件 58 个 · 测试 814 文件 · 示例 813 文件 · 文档 91 篇 |

---

## 关于 LenoLang

Leno 的设计目标可以压成一句话：**写起来像脚本，查起来像静态语言**。

简洁不是靠砍功能，而是靠把样板代码设计掉：

```leno
// 类型推断 —— 不写类型标注，编译期照样把类型钉死
var name = "Leno"

// is + => —— 一次完成「检查、绑定、收窄」
if v is Array[int] => arr { print(arr.len()) }

// 插值、多返回值、闭包，都是一行的事
print($"hello {name}, {1 + 2}")
var[int, int](lo, hi) = minMax([3, 1, 9, 7])
var next = make_counter(10)
```

- **少写**：无分号、`var` 推断、struct 字段直接声明、`face` 显式 `impl` —— 没有仪式感样板
- **少错**：静态类型、可空 `Type?`、`as` 安全转换、异常带调用栈与操作数值
- **少换语言**：20 个内置模块、FFI 直调 C、`threads`/`async` 并发、SDL3 自绘 GUI ——
  从一行脚本到完整桌面应用，都是这一门

---

## 一分钟速览

> 下面这段**可以直接运行**（存为 `quick.leno`，执行 `leno quick.leno`）—— 注释里的输出是**实测结果**。

```leno
import maths

// 静态类型 + 类型推断
var name = "Leno"
const PI = 3.14

// 结构体 + 方法
struct Point {
    int x = 0
    int y = 0
    func dist():float { return maths.sqrt(x * x + y * y) }
}
var p = new Point(x = 3, y = 4)
print(p.dist())                       // 5.0

// 接口 + 多态
face Shape {
    func area():float
}
struct Circle impl Shape {
    int r = 0
    func area():float { return 3.14 * r * r }
}
var c = new Circle(r = 2)
print(c.area())                       // 12.56

// 多返回值 + 解构
func minMax(Array[int] arr): [int, int] {
    var lo = arr[0]
    var hi = arr[0]
    for 0 : arr.len() - 1 to i {          // 闭区间（含末项）
        if arr[i] < lo { lo = arr[i] }
        if arr[i] > hi { hi = arr[i] }
    }
    return lo, hi
}
var[int, int](lo, hi) = minMax([3, 1, 9, 7])
print(lo, hi)                         // 1 9

// 泛型 struct（类型参数沿调用链精准传递）
struct Result[T] {
    T data
    bool ok = false
}
func Ok[T](T val): Result[T] { return new Result[T](data = val, ok = true) }
print(Ok[int](42).data)               // 42

// 闭包
func make_counter(int start) {
    int count = start
    return func():int { count = count + 1; return count }
}
var next = make_counter(10)
print(next(), next())                 // 11 12

// 空安全 + 空值合并
string? maybe = null
print(maybe ?? "anonymous")           // anonymous
print(maybe?.len() ?? 0)              // 0

// 异常处理（e.msg 带定位、操作数类型值与调用栈）
try {
    var z = 1 / 0
} catch e {
    print("出错: " + e.msg)
}

// 链式集合操作
var result = [1, 2, 3, 4, 5]
    .filter(func(any x, any i) { return x % 2 == 0 })
    .map(func(any x, any i) { return x * 10 })
print(result)                         // [20, 40]

print("name = " + name)               // name = Leno
```

实际输出：

```text
5.0
12.56
1 9
42
11 12
anonymous
0
出错: 除零错误：除数为 0
  [操作] 除法 (/)
  [内部] DIV (/)
  [位置] quick.leno:62 (func: <main>)
  [操作数a] type=int, value=1
  [操作数b] type=int, value=0
  [调用栈]
    #0 <main> @ quick.leno:62
[20, 40]
name = Leno
```

---

## 快速开始

### 1. 构建

需要 GCC 或 MinGW（C99）。

```bash
build.bat          # Windows
chmod +x build.sh && ./build.sh    # Linux / macOS
```

产物：`build/leno`（编译器 + VM）。只想要 VM 运行时（体积更小、不含前端）：

```bash
build_vm.bat       # Windows → build/leno_vm.exe
```

### 2. Hello World

```leno
main() {
    print("Hello, Leno!")
}
```

```bash
build/leno hello.leno
```

### 3. 跑一个 GUI 应用

内置 SDL3 模块，仓库里就有可直接运行的应用（数据看板、文件管理器、扫雷、俄罗斯方块……）：

```bash
# 从仓库根目录
build\leno.exe leno_gui\应用\数据看板\dashboard.leno          # 多特性组合样板（布局/控件/Canvas 自绘 ✓）
# 游戏（五子棋 / 俄罗斯方块 / 塔防 / 扫雷 / 植物大战僵尸 / 飞机大战 / 鹈鹕动画）
#   已迁到**独立仓 LenoGame**（2026-10-11）：https://github.com/cheng8214/LenoGame
build\leno.exe ..\LenoGame\俄罗斯方块\tetris.leno
```

---

## 语言特性

**类型系统**
- **静态类型 + 类型推断** —— 显式声明或 `var` 自动推断，类型一旦确定不可更改
- **`const` 常量** —— 不可变绑定，声明时必须初始化
- **任意精度整数** —— `int` 无溢出，int48 内联 + BigInt 自动升级，对外透明
- **固定位宽转换** —— `_int32()` / `_int64()` / `_uint32()` / `_uint64()` / `_uint8()` / `_byte()`
- **`alias` 类型别名** —— 简单类型、`Array[T]`、`Dict[K,V]`、别名链
- **类型守卫与收窄** —— `is` 检查 + `if`/`switch` 块内自动收窄；索引收窄 `arr[0] is int`
- **`=>` 绑定语法** —— `if expr is Type => var` 一次求值、绑定、收窄；可 `and` 链组合（前置 `if x is T => v and cond`，或尾置 `if cond and x is T => v` —— 尾置绑定链中最右的 `is Type` 检查）
- **安全转换 `as`** —— 不匹配返回 `null` 而非崩溃
- **可空类型 `Type?`**
- **native 类型可标注 / 可 `use`** —— native 模块用类型规格声明的 struct（`DirInfo` / `DirEntry` …）
  可当类型标注：`DirInfo d = dirs.stat(p)`、`Array[DirEntry] w = dirs.walk(p)`，也能用在函数参数/返回、
  脚本 struct 字段上；还可 `use dirs.DirInfo` 显式导入（与脚本模块类型同一规矩），
  脚本 struct 与 native 类型同名时会给出编译期警告

**结构体与面向对象**
- **`struct`** —— 字段、方法、嵌套、自引用
- **泛型 struct** —— `struct Stack[T]`、`struct Result[T]`
- **`self`** —— 方法内显式引用实例（`self` 可选，命名冲突时必备）
- **`face` 接口** —— 名义类型 + 显式 `impl`，编译期检查方法完整性，支持 `export face`
- **多 face 实现** —— `struct Key impl Comparable, Hashable { }`
- **泛型约束与泛型 face** —— `func maxBy[T: Comparable](...)`、`face Container[T] { }`
- **`enum`** —— 自增值或显式值，本质为 `int`
- **绑定方法引用** —— `return item.format`

**函数式**
- **一等函数 / 匿名函数 / IIFE / 闭包**（捕获外部变量，多实例独立状态）
- **泛型函数** —— `func map[T, U](Array[T] arr, func(T):U fn):Array[U]`
- **默认参数**、**多返回值**、**前向引用**

**解构声明**
- 数组 `var[int, int](a, b) = [10, 20]`、字典 `var{"host": string}(host) = config`
- 多返回值解构、部分解构（多余丢弃 / 不足补 `null`）、`const` 解构、`export` 解构

**模块与包**
- **`import`** —— 文件模块、内置模块、相对 / 绝对路径、中文与空格路径
- **`export`** —— 变量 / 函数 / struct / enum / face / alias 显式导出
- **`use` 类型导入与链式传导** —— `use module.Struct`，跨层自动传递
- **循环依赖支持**、**模块缓存（单例）**、**`.lenocache` 编译缓存**（含依赖一致性校验）
- **包管理** —— `leno.toml`、`leno --init`、注册表式 `lenopm`（搜索 / 发布 / 安装 / 依赖 / 撤回，客户端纯 Leno）

**并发**
- **多线程** —— `threads` 模块：`start()` / `join()` / `join_all()` / `parallel_for()` / `map()`；
  跨线程传值即**深拷贝**（struct 也能过 —— 收到的是一份独立副本 ✓）
- **异步协程** —— `async` / `await` + 事件循环
- **Channel** —— 有缓冲 / 无缓冲，Go 风格 CSP

**底层能力**
- **FFI** —— 直接调用 C 动态库与系统 API，无需绑定层
- **CStruct** —— 声明式 C 结构体布局，`packed` / `align` 控制对齐
- **`&` 取地址**、**FFI 输出参数**（`&var` 或 `ffi.write_int`）

**异常**
- **`try-catch-finally`**，可嵌套、可 `throw` 重抛
- 异常对象带 `msg` / `file` / `stack` 完整诊断（含操作数类型与实际值）
- 子线程异常通过 `join()` 传播到调用方

**运算符**
- 安全访问 `?.`、空值合并 `??`、成员检查 `in` / `not in`
- 逻辑右移 `>>>`；位复合赋值 `&=` `|=` `^=` `<<=` `>>=` `>>>=`；复合赋值与 `++` / `--`
- 并行赋值 `a, b = b, a`

**内置容器与字符串**
- `Array[T]` / `Dict[K, V]`，`map` / `filter` / `reduce`
- 数组切片 `arr[2:8]`、`arr[:5]`、`arr[3:]`；字符串切片（UTF-8 字符级）
- 字符串插值 `$"Hello, {name}!"`、原始字符串 `@"..."`、**原始插值** `$@"<div class=""x"">{y}</div>"`（`\` 原样、`""`=引号、`{}` 插值）、`format("%02d: %-10s", i, name)`
  - **两种拼接都合法**：整段插值 `$"a{b}c"` 或逐段显式 `+ _str(x)`（仓内代码**两种都有**，逐段 `_str` 是正当写法、不是"语言没有插值"）
  - ⚠ 同一段输出里**别混用**：混用时普通字面量里的 `{x}` 会**原样输出**、编译器不提醒（原因见教程「`$` 只作用于紧跟它的字面量」）
- ⚠ **索引必须非负** —— `arr[-1]` 会抛索引越界（这是**有意设计**，见 `assert/test_string_edge.leno`）

**工程化**
- **字节码** —— 源码 → `.lenb` → 独立 exe（可 `--onefile` 全内嵌）
- **`--debug`** —— 输出全部字节码（主程序 + 所有模块）并带行号
- **GC** —— 内置垃圾回收，延迟回收不阻塞事件循环
- **LSP** —— `leno_lsp/` 语言服务器（补全 / 定义跳转 / 悬停）
- **`switch` 二分查找优化** —— 同类型 case ≥ 4 个时自动二分（int/float/string）

---

## GUI 生态（LenoSDL3）

`build/leno_module/LenoSDL3/` 是一套完整的跨平台 GUI 框架 —— 52 个 `sdl_*.leno`：
约 37 个控件（按钮 / 编辑框 / 表格 / 树 / 图表 / 标签页 / 折叠面板 / 滑块 / 日期 / **卡片**…）
＋ 10 个基础设施（窗口 / 事件 / 批量渲染 / 字体与文本 / 主题 / 布局 / 拖拽 / 托盘…）。

```leno
import "SDL3" as SDL3
use SDL3.(Event, Renderer)

main() {
    // 窗口用 Dict 配置：title / w / h / flags…
    var win = SDL3.createWindow({title: "Hello LenoSDL3", w: 800, h: 600})
    if not win.ok { return }

    win.run(
        func(Event e): bool {                       // 返回 false 结束主循环
            if e.isQuit() or e.isWindowClose() { return false }
            return true
        },
        func(Renderer r) {                          // 每帧绘制（在控件之下）
            r.setColor(#141E32FF)
            r.clear()
        }
    )
}
```

完整可运行版本见 `build/leno_module/LenoSDL3/examples/基础示例/simple_window.leno`。

`leno_gui/` 里是跑起来的成品：

| 目录 | 内容 |
| --- | --- |
| `控件/` | 14 类控件演示：按钮 / 编辑框 / 标签 / 表格 / 布局 / 复合控件 / 画布 / 数值控件 / 图表 / 选择控件 / 总览 / **设置面板** / 系统（数据看板的两代旧版原型也在该目录 ✓） |
| `应用/` | 10 个完整应用：**数据看板**（布局 / 控件 / Canvas 自绘的组合样板 ✓）、**影视海报墙**（暗色媒体库：`Card` + `ScrollView` + `GridLayout` 响应式网格 ✓）、模拟时钟、文件管理器、文件搜索、缓存清理工具、桌宠、IDE 布局、PE 分析器、电脑清理大师 |
| `游戏/` | 6 个游戏：俄罗斯方块 / 飞机大战 / 扫雷 / 塔防 / 五子棋 / 植物大战僵尸 |
| `特效/` | 烟花、代码雨、水波涟漪（含 Python 基准对照） |
| `系统/` | 截图工具 + 全局热键 |

同一份数据看板应用的其他三页（都是无头钩子实拍）：

| 用量统计（表格 + 折线图） | 每日签到（`Calendar` 控件 + Canvas 圆环） | 设置（表单 / 开关 / 输入框） |
| --- | --- | --- |
| <img src="assets/screenshots/dashboard-usage.png" width="270" alt="用量统计页"> | <img src="assets/screenshots/dashboard-checkin.png" width="270" alt="每日签到页"> | <img src="assets/screenshots/dashboard-settings.png" width="270" alt="设置页"> |

渲染上有一处细节值得说明：SDL 的 2D 图元管线**不做抗锯齿**，所以圆角矩形与斜线
改为「CPU 按覆盖率算好 alpha 写进纹理，GPU 只做采样」——平滑来自像素内容，不受光栅算法限制。

---

## 命令行

```bash
build/leno <file.leno>                # 运行源码
build/leno <file.lenb>                # 运行字节码
build/leno <file.leno> --list         # 文件之后的参数原样传给脚本（脚本内用 _args() 取）
build/leno -- <file>                  # 终止选项解析（文件名以 - 开头时用）
build/leno -c <file.leno>             # 编译为 .lenb（不执行）
build/leno -p <file.leno>             # 打包为独立可执行文件（嵌入 leno_vm）
build/leno -p -o release <file.leno>  # 指定打包输出目录（默认 <源码目录>/dist）
build/leno -p --onefile <file.leno>   # 单文件打包（原生库与 resources 内嵌）
build/leno -p --onefile --pack-target=linux-x64 <file.leno>  # 交叉打包 Linux x64 ELF（需同目录有 Linux leno_vm）
build/leno --debug <file.leno>        # 输出全部字节码 + 行号
build/leno --init my-package          # 创建新包
lenopm --help                         # 包管理 lenopm（与 leno.exe 同目录）：login/publish/search/install/yank/uninstall
```

| 选项 | 说明 |
| --- | --- |
| `-h, --help` / `-v, --version` | 帮助 / 版本 |
| `--pause` | 执行完毕后暂停（双击运行时看输出） |
| `--debug` / `--debug-out <file>` | 输出字节码 / 输出到指定文件 |
| `-c, --compile` | 编译为 `.lenb`，不执行 |
| `--check` | 只做解析 + 语义检查（**不产出 `.lenb`**），有错非零退出 |
| `-p, --pack` | 编译并打包（exe + 依赖原生库复制到同一目录） |
| `-o, --pack-dir <目录>` | 打包输出目录，默认 `<源码目录>/dist` |
| `--onefile` | 原生库与 `resource.toml [pack] resources` 声明的资源内嵌进 exe |
| `--console` / `--no-console` | 打包时强制控制台版 / 无控制台版 `leno_vm`（Windows；二者互斥） |
| `--pack-target=<目标>` | 交叉打包目标平台：`windows` / `linux` / `macos`（可带 `-x64` / `-arm64`；Windows/Linux 默认 x64，macOS 默认 arm64） |
| `--target=<目标>` | 编译期 `target.*` 条件裁剪目标（`-p` 时未显式指定则自动跟随 `--pack-target`） |
| `--init [路径]` | 创建新包项目 |
| `--` | 终止选项解析，其后参数都按位置参数处理 |
| `--no-cache` | 禁用模块编译缓存（⚠ 未列在 `--help` 输出里，但确实可用） |

> 包安装/发布/搜索由独立命令 `lenopm`（单文件 exe 与 `leno.exe` 放在同一目录即可）提供，见下文「包管理」；旧 `--install` 已移除。

## 运行测试

```bash
build\leno.exe assert\run_tests.leno              # 默认用 build\leno.exe 跑 assert/
build\leno.exe assert\run_tests.leno build\leno.exe assert   # 显式指定解释器与测试目录
```

## 包管理

包管理由**用 Leno 写的 `lenopm` 客户端**（独立项目 `lenopm/lenopm.leno` + `lib/*.leno`，打包为单文件 `lenopm.exe` 放到 `leno.exe` 同目录后可直接当命令用）与官网注册表接口（`/api/pm/*`）组成；
旧的 Git 仓库式 `leno --install` 已移除（执行会提示迁移）。

```bash
leno --init my-package                          # 生成 leno.toml / lib/ src/ native/ examples/ test/
lenopm login <用户名>                            # 登录并保存 token（默认注册表：官网）
lenopm publish                                  # 打包当前目录并发布新版本（tar.gz）
lenopm search my-package                        # 搜索包
lenopm info my-package                          # 包详情与所有版本
lenopm install my-package                       # 安装包（自动递归安装 [dependencies]）
lenopm install                                  # 按项目 leno.toml 安装依赖并写 leno.lock
lenopm yank my-package@0.1.0                    # 撤回版本（所有者/管理员）
lenopm uninstall my-package                     # 从本地缓存卸载
lenopm list                                     # 列出已安装的包
```

- 默认注册表为 `https://s4.v100.vip:19416`，可用 `--registry <URL>` 或环境变量 `LENO_PM_REGISTRY` 指向本地/私有注册表；
- 安装目录为 `~/.leno/pkgs/<包名>/`（与 `import "包名"` 的模块搜索路径一致）；
- 源码运行与打包：`leno lenopm\lenopm.leno ...`；`leno -p --onefile lenopm.leno` 产出 `dist\lenopm.exe`；
- 完整实战教程：`LenoDocsSrc/lenopm包管理实战教程.md`；字段与规则参考：`LenoDocsSrc/包管理与安装使用指南.md`。

模块写法（`lib/my-package.leno`）：

```leno
export func hello() { print("Hello from my-package!") }
export var VERSION = "0.1.0"
export alias StrList = Array[string]
export struct Config { string host = "localhost"; int port = 8080 }

func _internal() { return "private" }   // 不加 export = 私有
```

```leno
import "my-package" as my_package

main() {
    my_package.hello()
    print(my_package.VERSION)
}
```

---

## 项目结构

```
Leno/
├── src/                        # 编译器 + VM（C 实现，91 个 .c）
│   ├── parser/ semantic/ codegen/ optimize/ serialize/
│   ├── vm/                     # 虚拟机
│   ├── module/                 # 20 个内置模块（io / maths / strings / ffi / threads / asyncs …）
│   ├── package/ platform/ object/ module_symbol_table/
│   └── gc.c  debug.c  module_compiler.c  module_loader.c  module_dispatch.c
├── build/                      # 构建产物
│   ├── leno.exe  leno_vm.exe  leno_vm_gui.exe
│   └── leno_module/            # ★ 扩展模块源码在这里（已入库，21 个包）
│       ├── LenoSDL3/           #   跨平台 GUI（58 个 sdl_*.leno + docs/ + examples/）
│       ├── LenoHTTP/  LenoWeb/  LenoSqlite/  LenoWin32/
│       ├── LenoZip/  LenoCompress/  LenoCSV/  LenoXLSX/  LenoQR/
│       └── LenoMusic/  LenoCrypto/  LenoHack/  LenoSys/  LenoResult/ …
├── leno_gui/                   # GUI 演示与应用（控件 14 类 / 应用 9 个 / 游戏 6 个 / 特效）
├── leno_lsp/                   # LSP 语言服务器（C 实现 + .vsix 插件）
├── assert/                     # 断言测试（814 个 .leno，入口 run_tests.leno）
├── examples/                   # 示例代码（813 个 .leno）
├── assets/screenshots/         # README 用的截图（文档本体不在这里）
├── resources/leno.rc           # Windows 资源（图标 / 版本信息）
├── sources_core.txt  sources_vm.txt  sources_compiler.txt   # 构建源文件清单
└── build.sh  build.bat  build_vm.sh  build_vm.bat
```

## 内置模块

| 模块 | 说明 | 模块 | 说明 |
| --- | --- | --- | --- |
| `io` | 输入输出 | `files` | 文件操作 |
| `maths` | 数学函数 | `dirs` | 目录操作 |
| `strings` | 字符串工具 | `jsons` | JSON 编解码 |
| `arrays` | 数组工具 | `sockets` | 网络套接字 |
| `dicts` | 字典工具 | `regexs` | 正则表达式 |
| `types` | 类型操作 | `sys` | 系统信息 |
| `times` | 时间日期 | `ffi` | 外部函数接口 |
| `rands` | 随机数 | `cstructs` | C 结构体 |
| `threads` | 多线程 | `asyncs` | 异步协程 |

（另有 `assert`（测试框架）与 `structs`（内部）两个模块。）

## 文档

**文档站（HTML，138 篇，带全文搜索）在独立仓库 `LenoDocsSrc`**，本仓库不再带文档：

```
D:\CLeno\LenoDocsSrc\
├── *.md                ← 源（改文档只改这里）
├── _tpl\               ← 页面模板 / CSS / 分类表
├── site\index.html     ← 生成好的站点（入口；按 / 聚焦搜索）
└── build_html.leno     ← 生成器（纯 Leno + LenoMarkdown）
```

- **改/加文档**：改 `*.md` → `cd D:\CLeno\LenoDocsSrc && d:\CLeno\Leno\build\leno.exe build_html.leno`
  （会整目录重建 `site/`；细节与约定见那边的 `README.md`）
- 代码注释里引用文档写 `LenoDocsSrc/site/<名字>.html`
- 模块自带的文档仍在 `build/leno_module/*/docs/*.md`（如
  [常用 API 与易踩坑速查](build/leno_module/LenoSDL3/docs/SDL3常用API与易踩坑速查.md)）

最常用的几篇（都在 `LenoDocsSrc/site/` 下）：

| 文件 | 内容 |
|---|---|
| `Leno入门教程.html` | 完整语法参考（含类型系统详解） |
| `语言陷阱速查.html` | **症状 → 病因 → 怎么办**：语言 / 编译器 / 模块 / 构建层踩过的坑 |
| `module_*.html` | 各模块 API 参考（18 篇） |
| `待办与路线图.html` | 待办总表 + 历史批次记录 |
| `性能优化记录.html` · `字节码优化分析.html` | 🟡 栈式时代，历史参考 |

## 致谢

Leno 的成长离不开社区贡献者（不分先后）：

- [@dadada98hu](https://github.com/dadada98hu) — PR #8 / #9：macOS ARM64 FFI ABI 与回调 trampoline 修复、可变参 FFI 支持、8 个原生模块 universal dylib 与 macOS 运行时适配
- [@skywong-55](https://github.com/skywong-55) — PR #10 / #11 / #12 / #17 / #18：macOS libcurl 固定签名变参包装、回调 trampoline 规避、原生标题栏与 HiDPI、打包 libcurl 加载、IME 输入法组合文本与标题栏缩放
- [@yxp1257](https://github.com/yxp1257) — PR #6：LenoSDL3 文字图集跨 renderer、物理像素吸附与字形间隔修复
- [@zimocode](https://github.com/zimocode) — PR #7 / #19：Linux 应用身份 `setAppId` / `setAppName` 与任务栏图标解耦、打包资源通配 `res_expand_pattern` 路径混叠致漏嵌修复
- 以及所有提交 issue、参与讨论与测试的社区朋友（`@shuizhonglei`、`@1103409364`、`@ywhdzrb`、`@TW-YTFeathered` 等）

## 许可证

[Apache 2.0](LICENSE)
