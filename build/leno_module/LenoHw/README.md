# LenoHw — Leno 硬件信息模块

读取本机硬件配置与实时传感器（温度 / 风扇），数据全部来自 `hwcore` 原生库的真实采集，
没有任何写死的示例值。Windows 已实测可用；Linux 已在 Ubuntu 22.04 真机验证（静态信息）。

```
import "Hw" as hw

print(hw.machine())      // 微星 MS-7D99 台式电脑
print(hw.cpuLine())      // 英特尔 Core i5-14400F（10 核 16 线程）
print(hw.cpuTemp())      // 39.0
print(hw.firstFanSpeed())// 1034
```

## 目录结构（与 LenoQR / LenoSDL3 同口径）

```
LenoHw/
├── leno.toml                 # [package] + [modules] root="lib" + [native-libs.hwcore]
├── lib/
│   ├── Hw.leno               # 入口：只做 import → export 转发
│   ├── hw_native.leno        # clib 声明 + ffi.load + 薄包装（唯一碰 clib 的文件）
│   ├── hw_info.leno          # 静态信息（JSON → Dict，纯 Leno）
│   ├── hw_sensor.leno        # 传感器（每硬件一个函数）
│   ├── win/hwcore.dll        # Windows 产物（随包提供）
│   └── linux/                # Linux 产物位置（libhwcore.so，需自行构建）
├── test/test_hw.leno         # 自测（实跑通过）
└── examples/ludashi_ui.leno  # 鲁大师风格界面示例（LenoSDL3）
```

**原生源码不在本目录**（与仓库其他模块同口径，见 `build/leno_module/README.md`：
2026-11-20 起 `src/` 统一迁到归档目录，本仓库只留 Leno 侧资产）：

```
D:\CLeno\LenoMoudleSrc\LenoHw\src\
├── build_dll.bat         # Windows: gcc → lib/win/hwcore.dll
├── build_so.sh           # Linux:   gcc → lib/linux/libhwcore.so
├── embed_sys.py          # 生成 hw_embed_drv.c（把签名驱动嵌进 dll）
└── hw*.c / hwcore.h      # 18 个 C 文件
```

要重编原生库：先进上面的归档目录改源码，产物再拷回本模块的 `lib/win/`（或 `lib/linux/`）。

## API

### 库状态

| 函数 | 说明 |
|---|---|
| `available(): bool` | 原生库是否加载成功（真实加载一次并缓存） |
| `libPath(): string` | 实际加载的文件名（诊断用） |
| `version(): int` | `0x0700` = 7.0 |
| `shutdown(): int` | 停止并删除本次自动装载的驱动服务；返回删掉的个数 |
| `NO_TEMP(): float` | 温度不可用哨兵（-1000.0） |
| `okTemp(float): bool` | 该温度是否算拿到了（> -100） |

### 静态信息

`staticInfo(): Dict` 一次拿全量；单项函数见下（都不用传参）：

| 函数 | 典型值 |
|---|---|
| `machine()` | 微星 MS-7D99 台式电脑 |
| `osName()` | Windows 10 专业版 64 位（Version 22H2 / Build 19045） |
| `cpu()` / `cpuLine()` | 英特尔 Core i5-14400F（10 核 16 线程） |
| `memory()` / `memLine()` / `memDevices()` | 32 GB（DDR4 3600MHz 16GB x 2） |
| `gpu()` | NVIDIA GeForce RTX 5060 Ti（8 GB 显存） |
| `board()` / `bios()` | 微星 PRO B760M-A WIFI DDR4 II (MS-7D99)（BIOS 1.F0） |
| `monitorInfo()` | 惠科 HKC2529 V2511（24.5 英寸） |
| `disk()` | Great Wall GW3500 1TB（1024 GB / 固态硬盘） |
| `net()` / `audio()` | 英特尔 Wi-Fi 6E AX211 160MHz / 瑞昱 High Definition Audio |
| `summary(): Array` | `[[名称, 值], ...]` 八行，直接喂界面表格 |
| `rawJson(): string` | 原始 JSON（约 1.1 KB） |
| `warnings(): string` | 降级说明（哪些字段没拿到、为什么） |

### 传感器（每硬件一个函数，可独立轮询）

| 函数 | 说明 |
|---|---|
| `cpuTemp(): float` | 真实核心温度（MSR 0x19C + TjMax）；无驱动时退 ACPI（偏低 10~15℃） |
| `cpuJson(): string` | CPU 详情：品牌/基频/缓存/TjMax/倍频/每核温度/封装功耗 |
| `gpuTemp(i)` / `gpuLoad(i)` / `gpuCount()` | NVAPI 优先、NVML 兜底 |
| `gpuFanSpeed(i): int` | 显卡风扇（多数消费卡返回 -1，硬件本身不给） |
| `diskTemp(i)` / `diskCount()` | SSD 走存储属性 51/52 |
| `diskHealth(i): Dict` | `{ok, health, hours}`；NVMe 寿命本机取不到则为 0 |
| `boardTempCount()` / `boardTemp(i)` / `boardTemps()` | 主板 SIO 通道（NCT6683D/6686D/6687D，通常 7 路） |
| `sioFanCount()` / `sioFanSpeed(i)` / `firstFanSpeed()` | 机箱风扇；0 = 未接/停转，-1 = 通道不可用 |
| `sioInfo(): Dict` | `{ok, chipId, revision, basePort}`，chipId `0xD5`=NCT6687D / `0xD3`=NCT6683D / `0xD2`=NCT6686D |
| `snapshot(): Dict` | 一次取齐：`{cpu, gpu, gpuLoad, disk, board, board2, fan, sioOk, chipId}` |

## 驱动：自己装、退出自己删

Windows 上读 CPU 核心温度要走 MSR、读主板温度/风扇要走 SuperIO，两者都必须内核驱动。
本模块学的是图吧工具的做（反汇编确认：宿主 exe 导入 `CreateService/StartService/DeleteService`）：

1. `hwcore.dll` **内嵌**两个签名驱动（`WinRing0x64.sys` 13,520 B / `RwDrv.sys` 21,760 B）；
2. 设备打不开时自动释放到 `%TEMP%\hwcore_drv\` → `CreateService` → `StartService`；
3. 进程退出时 `DllMain(DLL_PROCESS_DETACH)` 停止并删除服务 —— **系统里不留常驻服务**。

实测（本机）：

| 场景 | 结果 |
|---|---|
| 服务已存在 | 直接打开设备，零开销 |
| 服务被停 / 被删 | 自动装回，CPU 39.0℃、主板 50.0℃、风扇 1083 RPM |
| 删除外部 sys + 删服务 + 空 TEMP（模拟新机器） | 从内嵌释放驱动并装起，温度正常 |
| hwconfig 退出后 | 两个服务都已删除（`sc delete` 报“服务不存在”） |

**一个必须知道的坑：删除队列竞态**

「退出即删」带来一个问题：上一次进程刚 `DeleteService`，服务会短暂停在
STOP_PENDING / 标记删除状态，此时立刻 `CreateService` 会撞
`ERROR_SERVICE_MARKED_FOR_DELETE (1072)`。现象很迷惑：CPU 温度变成 27.85℃（ACPI 值）、
主板温度与风扇全 -1，看起来像"驱动没起作用"，其实是抢在删除队列前面了。

修法在 `HwEnsureService`：**重试 4 轮 × 300ms**。实测连续三次紧接启动，
温度/主板/风扇全部正常（36/35/38℃，1137/1026/1000 RPM）。

**前提**：宿主进程要有管理员权限。非管理员时：静态信息照常，CPU 温度退 ACPI，
主板温度与风扇直接返回 -1（不造假）。

## 构建

### Windows

原生源码在归档目录 `D:\CLeno\LenoMoudleSrc\LenoHw\src`（本模块目录不含 `src/`）。

```bat
cd /d D:\CLeno\LenoMoudleSrc\LenoHw\src
build_dll.bat
REM 产物：D:\CLeno\LenoMoudleSrc\LenoHw\lib\win\hwcore.dll（~160 KB，含内嵌驱动）
REM 然后拷回本模块：
copy /y D:\CLeno\LenoMoudleSrc\LenoHw\lib\win\hwcore.dll D:\CLeno\Leno\build\leno_module\LenoHw\lib\win\
```

### Linux

```sh
cd /d/CLeno/LenoMoudleSrc/LenoHw/src   # 或在 Linux 上的等价归档路径
./build_so.sh
# 产物：LenoHw/lib/linux/libhwcore.so → 拷回本模块的 lib/linux/
# leno.toml 已声明 linux = "lib/linux/libhwcore.so"（无需再补）
```

## 平台状态（不夸大）

| 平台 | 状态 |
|---|---|
| Windows x64 | **已实测**：静态信息 + CPU/GPU/磁盘/主板温度 + 机箱风扇全部可用 |
| Linux | **已实测（Ubuntu 22.04）**：静态信息（机型/CPU/内存/主板/BIOS/显卡/显示器/硬盘/网卡/声卡，含 PCI 名称解析、真实硬盘筛选）、CPU/内存占用、电池探测；未实现 NVML(GPU 温度/占用)、SATA SMART(磁盘温度/健康，无 smartmontools 即不可用)、`/dev/port`(主板温度/风扇) |
| macOS | 同上，仅有 sysctl 骨架 |

Linux 补完需要的通道：`modprobe msr` + `/dev/cpu/N/msr`（root）、`modprobe drivetemp` +
`/sys/block/*/device/hwmon*/temp1_input`、NVML、以及 `/dev/port` 上的 NCT6687D 寄存器表。

## 已知边界

- 主板温度/风扇只支持 Nuvoton **NCT6683D / 6686D / 6687D**；ITE/Fintek 要另写分支。
- 显卡风扇转速：多数消费级卡不提供（NVAPI tach 返回 -104）。
- NVMe 寿命百分比 / 通电小时：本机两条通道（STORAGE_PROPERTY / SCSI_MINIPORT）都被拒，返回 0。
- 内存条真实速率（SMBus-SPD）未做，用的是 SMBIOS 标称值。
- DLL 是 x64，宿主 Leno 必须 x64。

## 自测

```bat
REM 仓库根目录
build\leno.exe build\leno_module\LenoHw\test\test_hw.leno
```

输出示例（本机）：

```
机型   : 微星 MS-7D99 台式电脑
处理器 : 英特尔 Core i5-14400F（10 核 16 线程）
显卡   : NVIDIA GeForce RTX 5060 Ti（8 GB 显存）
CPU 温度   : 39.0 ℃
GPU 温度   : 39.0 ℃  负载 8%
磁盘温度   : 40.0 ℃
主板温度   : 49.5  36.5  39.0  35.0  37.0  30.0  31.0
机箱风扇   : 1034 RPM（通道 0）
SIO 芯片   : chipId=213 rev=146 base=2592      （0xD5 / 0x92 / 0xA20）
```