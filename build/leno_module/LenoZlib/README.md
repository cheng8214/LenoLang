# LenoZlib v1.0.0

zlib 1.3.1 的薄封装（原生库 `zlib_native.dll` / `.so`），给 **LenoCompress / LenoZip / LenoXLSX /
LenoTar** 共用同一份 deflate/inflate —— 避免每个模块各写一套，边界（wbits / 缓冲 / 错误码）不一致。

```leno
import "Zlib" as z

string raw = z.deflateRaw(data, 6)    // 裸 DEFLATE（zip 条目、PNG IDAT）
string gz  = z.gzip(data, 6)          // .gz
string zl  = z.zlibWrap(data, 6)      // RFC1950
string back = z.inflateRaw(raw, 0)    // hint=0 ⇒ 内部按 4 倍/翻倍试探输出大小
int c = z.crc32("123456789", 0)       // 3421780262
```

## API

| 函数 | 说明 |
|---|---|
| `compress(data, level, wbits)` | level 0–9；wbits：`-15` raw、`15` zlib、`31` gzip |
| `decompress(data, wbits, hint)` | hint = 已知输出大小（ZIP 的 uncompressed size）；未知传 0 |
| `crc32(data, seed)` | seed 传 0；分块累加时把上次结果传回 |
| `gzip / gunzip`、`zlibWrap / zlibUnwrap`、`deflateRaw / inflateRaw` | 常用包装 |
| `available()` / `loadError()` | 诊断：库是否加载、失败原因 |

失败一律抛错（数据损坏、wbits 不对、库缺失）。解压输出超过 1GB 也会抛错，不会无限重试。

## 实现

- 源码：`LenoMoudleSrc\LenoZlib\src`（zlib 1.3.1，复用 LenoSDL3 vendor 的那份 + `zlib_dll.c` 封装）
- 构建：`build_dll.bat`（Windows，gcc）+ `build_so.sh`（Linux，`-fPIC`）
- 产物：`lib/win/zlib_native.dll`（~110 KB）；Linux `.so` 需在 Linux 机器上编
- 不依赖系统 zlib：静态编进 DLL，裁剪过的系统也能跑

## 验证

```bat
build\leno.exe build\leno_module\LenoZlib\test\test_zlib.leno
```

- CRC32 标准向量（`123456789` ⇒ 3421780262）
- raw / zlib / gzip 三种包装往返（空串 / 短串 / 可压长串）
- 与 Python `zlib.compress(b"leno zlib", 6)` 固定向量双向一致

## 现状

- Windows：✅ 已产出并随模块分发（`[native-libs.zlib_native] win = ...`）
- Linux：⏳ `.so` 未产出（本机无 Linux 环境），`leno.toml` 暂不列 linux 键
