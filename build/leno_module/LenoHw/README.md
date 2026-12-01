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
| `boardTempCount()` / `boardTemp(i)` / `boardTemps()` | 主板 SIO 通道（Nuvoton NCT67xx / ITE IT87xx / Winbond W836xx / Fintek F718xx） |
| `diskCount()` / `diskDesc(i)` | 每块盘的型号/容量/固态机械/总线（★ 2026-11-30） |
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

- 主板温度/风扇支持的 Super I/O：Nuvoton（NCT67xx banked + NCT6683D/6686D/6687D 的 EC 空间）、
  ITE IT87xx（8613…8792）、Winbond W836xx、Fintek F718xx。认不出的芯片会通过
  `sioRawId()` 报出原始 `chipId / revision / cfgPort`，加支持时照这个值补表即可。

### 参考的开源实现（改 Super I/O 前先看这几处）

寄存器表/换算/进门序列都是从 **LibreHardwareMonitor**（MPL-2.0）逐条对过来的，
出问题时优先和下面这些文件比对，不要凭印象改：

| 要查什么 | LHM 文件 |
|---|---|
| ITE 型号 id→型号、各型号通道数、风扇/电压寄存器与增益、0x0C/0x0B 位含义 | `Hardware/Motherboard/Lpc/IT87XX.cs` |
| Nuvoton NCT67xx（EC 与 banked 两套协议） | `Lpc/Nct677X.cs` |
| Winbond W836xx / Fintek F718xx | `Lpc/W836XX.cs`、`Lpc/F718XX.cs` |
| 进门/退出魔数（含 ITE 第四拍 0x4E=0xAA、0x2E=0x55；0x4E 上的 ITE 不退）、Nuvoton 锁 | `Lpc/LpcPort.cs` |
| 探测顺序、芯片 id 读取方式、**基址读两次 + (addr & 0xF007)==0 校验** | `Lpc/LpcIO.cs` |
| 通道名（**是主板级的**，不是芯片级） | `Hardware/Motherboard/SuperIOHardware.cs` |

已按它对齐/补齐的点：ITE 风扇 16 位模式门控（0x0C bit4/bit5/bit2）、IT8665E/IT8625E 第 6 路
ALT 寄存器（0x93/0x94）、8 位模式 0x0B 分频、IT8686E 7 路温度、IT8638E、ITE 进门序列最后一拍
按端口区分、基址双读校验、先裸读再进门（避免 IT8792 报 0x8883）。

### 板级表：LHM 的几千行表是**自动搬过来的**，不是手抄

Super I/O 的通道含义、电压分压比是 **主板厂商 × 主板型号** 级的（同样是 IT8772E，技嘉板的
index7 是 +3VSB、华硕板可能是别的；`+12V` 有的板子要 ×4.09 才是真值）。所以：

- `src/gen_lhm_boards.py` 从 LHM 的 `SuperIOHardware.cs` / `Identification.cs` **机械抽取**
  1837 条板级配置（约 240 KB `src/hw_sio_boards.c`，内容相同的表自动去重）；
- 认到芯片后按 SMBIOS Type2 的厂商/型号查表（与 LHM `Identification` 同口径：首个命中即用，
  `StartsWith` / `Equals` / `Contains`），命中就用它的通道名、温度/风扇名和电压分压比
  （`V = value + (value - Vf) * Ri / Rf`）；
- 查表结果通过 `sioBoardMatch()` 暴露：`{hit, text}`，例如
  `{"hit": false, "text": "IT8772E @ HUANANZHI/B75（未命中 LHM 板级表）"}`。
  未命中不影响使用，只是名字/分压比按芯片默认（电压会显示成"1~2V"这种原始增益值）。

重新生成（跟上游保持同步）：

```
# 1) 取 LHM 的两个源文件到任意目录
Invoke-WebRequest https://raw.githubusercontent.com/LibreHardwareMonitor/LibreHardwareMonitor/master/LibreHardwareMonitorLib/Hardware/Motherboard/SuperIOHardware.cs -OutFile D:\CLeno\LenoTemp\lhm\SuperIOHardware.cs
Invoke-WebRequest https://raw.githubusercontent.com/LibreHardwareMonitor/LibreHardwareMonitor/master/LibreHardwareMonitorLib/Hardware/Motherboard/Identification.cs    -OutFile D:\CLeno\LenoTemp\lhm\Identification.cs

# 2) 重新生成数据文件（src/ 目录）
python gen_lhm_boards.py D:\CLeno\LenoTemp\lhm
```

数据来自 LibreHardwareMonitor（MPL-2.0）；生成器只搬"事实数据"（通道号、名字、分压比），
解析/匹配代码是本模块自己写的。**修改 `hw_sio_boards.c` 没意义——重跑生成器会覆盖**，
要改就改 LHM 上游或改生成器。

Nuvoton 的 I/O space 解锁（`SioNuvotonUnlock`，LDN 0x0B 的 0x28 bit4）也照 LHM / Linux
`nct6775` 做了，只对 NCT6791D…6701D 这一批型号生效。

### 磁盘 SMART（★ 2026-11-30 修好 NVMe 与 SATA）

本机实测（aigo NVMe 128G + ST3250318AS 250G）：

```
health[0] = {ok:true, health:37,  hours:21315, writtenGb:86512.9}   41 ℃   NVMe
health[1] = {ok:true, health:96,  hours:35601, writtenGb:132.3}     31 ℃   SATA HDD
```

界面「存储」页现在**按块列出所有盘**（`diskCount()` + `diskDesc(i)`），每行是
`型号（容量 / 固态|机械）  温度 ｜ 健康 N % ｜ 通电 N 小时 ｜ 写入 N GB/TB`，本机实测：

```
磁盘 1 : aigo NVMe SSD P2000 128GB（119.2 GB / 固态）  40.0 ℃ ｜ 健康 37 % ｜ 通电 21316 小时 ｜ 写入 84 TB
磁盘 2 : ST3250318AS（232.8 GB / 机械）                29.0 ℃ ｜ 健康 96 % ｜ 通电 35602 小时 ｜ 写入 132 GB
```

**SATA（ATA SMART）三个前提**，缺一个就读不到：

1. 句柄要 **GENERIC_READ | GENERIC_WRITE**（只读句柄发 `SMART_RCV_DRIVE_DATA` 会被拒）；
2. 先发 **SMART ENABLE OPERATIONS（0xD8）**，再发 **READ DATA（0xD0）**（很多盘默认没使能）；
3. 属性表每条 12 字节：`id / flag(2) / 当前值 normalized / 最差值 / raw(6)` ——
   **normalized 在 e[3]，不是 e[2]**（e[1..2] 是 flag）。本机实测踩过这个。

健康度口径：关键属性（5/187/197/198/199）的最小 normalized 值，有 231/233 就用它
（100 = 未劣化）；累计写入取属性 241（Total LBAs Written，单位 512 字节）。



NVMe 健康度/通电小时/累计写入走 `IOCTL_STORAGE_QUERY_PROPERTY` 的协议专有查询，
本机（Win10 21H2 + aigo NVMe）实测踩了三个坑，写在这里免得重踩：

| 坑 | 现象 | 正确做法 |
|---|---|---|
| 输入里 `STORAGE_PROTOCOL_SPECIFIC_DATA` 的位置 | `ERROR_INVALID_PARAMETER`(87) | 放在 `FIELD_OFFSET(STORAGE_PROPERTY_QUERY, AdditionalParameters)` = **8**，不是结构体末尾(12) |
| `PropertyId` | 同上 87 | 对 `\\.\PhysicalDriveN` 用 **StorageDeviceProtocolSpecificProperty**（Adapter 那个要适配器句柄） |
| 返回描述符的 `Version` | 以为必须是 1，直接判失败 | 本机返回的是 **48**（描述符头长度）；改成校验"偏移+长度自洽" |

字段偏移（NVMe SMART/Health Log, page 0x02）：温度 `log[1..2]`（开尔文）、
剩余余量 `log[3]`、**已用百分比 `log[5]`**、累计写入 `log[0x30..0x3F]`、通电小时
`log[0x80..0x83]`。原来错写成 0x15 / 0x90 / 0x78，读出来是别的字段。
本机实测：41 ℃ / 已用 63% ⇒ 健康度 37% / 通电 21315 h / 写入 86.5 TB（三项互相自洽）。

### SIO 读不到时怎么排查（★ 2026-11-30 补）

`主板温度 / 机箱风扇` 全不可用时，按 `sioDrvDiag()` 的 `stage` 走：

| stage | 含义 | 处理 |
|---|---|---|
| 2 / 3 / 4 | RwDrv 设备不存在 / 服务装不上 / 装好仍打不开 | 用管理员权限跑；看 `sysErr`（5=拒绝访问，577=签名校验，1058=服务被禁用） |
| 5 | 端口 IOCTL 失败 | 驱动装上了但端口通道不可用 |
| 6 | 驱动可用，但 0x2E/0x4E 两对配置口都读不到 | 见下 |

**实测案例（HUANANZHI B75，ITE IT8772E）**：驱动正常、CMOS/键盘口都能读，但 0x2E/0x4E 一律 0xFF。
读 PCH 的 LPC 桥（D31:F0）发现 BIOS 只开了一个通用译码窗口（base 0x0A00，覆盖硬件监控块
0x0A00-0x0A3F），**配置口 0x2E/0x4E 没有任何窗口覆盖** ⇒ 这些 I/O 周期根本不会转发到 LPC，
PCH 直接回 0xFF。现在模块探测不到时会自己往 GEN2/GEN3/GEN4 里挑一个空闲槽位补一个最小
窗口（不动 BIOS 在用的 GEN1），补完立刻就认出了芯片。
—— 所以现场遇到 "chipId 0xFF / 端口 0x00" 先怀疑**译码窗口**，不要先怀疑芯片型号。

顺带修掉的两个坑（同一次排查发现）：

- **读寄存器会写 0**：原来所有端口读都走 RwDrv 的 `out+in` 组合 IOCTL（0x222828），
  它在读之前会先写 `buf[8]`（调用处传 0）⇒ 读 HWM 里 RW 的寄存器（风扇分频 0x0B、
  PWM 0x15-0x1A）时顺手清零。现在读走只读 IOCTL `0x222810`，写走 `0x222814`。
- **ITE 认不到**：IT87xx 要先写 `0x87/0x01/0x55/0xAA` 才进配置模式，原来只写两次 0x87，
  一旦芯片是"先解锁才给读"的就读回 0xFF，ITE 分支永远走不到。现在两套序列都试。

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