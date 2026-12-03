# LenoCompress v0.3.0

Leno 的压缩模块：gzip / zlib / 裸 DEFLATE 的**压缩与解压**，外加 CRC32 / Adler-32。

> 2026-12-03 起压缩核换成 **LenoZlib 里的原生 zlib 1.3.1**（DLL/SO）：
> 之前是纯 Leno 的 fixed-Huffman 实现（约 9 MB/s），现在 1 MB 只要几毫秒。
> 纯 Leno 实现保留作参考，但**不再参与运行**（`false` 分支已删除，缺库直接报错）。

```leno
import "Compress" as z

// 压
string raw  = z.deflateRaw(data)   // 裸 DEFLATE（zip 条目、PNG IDAT）
string gz   = z.gzip(data)         // .gz
string zl   = z.zlib(data)         // RFC1950

// 解（返回 Result[Inflated]：失败统一 ErrCode.PARSE + 可读 msg）
import "Result" as res
use res.Result
use z.Inflated
Result[Inflated] r = z.gunzip(gz)
if r.isErr() { print(r.errText()) } else { print(_str(r.val.outBytes) + " 字节") }
var r2 = z.inflateRaw(raw)
var r3 = z.inflateZlib(zl)

// 校验和
int c = z.crc32("123456789")       // 3421780262
int a = z.adler32("abc")           // 38600999
```

## API

| 函数 | 说明 |
|---|---|
| `deflateRaw(s)` / `deflateLevel(s, 1\|2)` | 裸 DEFLATE **压缩**（level 1 快、level 2 更小） |
| `gzip(s)` | gzip：10 字节头（MTIME=0，可复现）+ DEFLATE + CRC32/ISIZE |
| `zlib(s)` | zlib：`78 9C` + DEFLATE + adler32 |
| `gunzip(raw)` / `inflateZlib(raw)` / `inflateRaw(raw)` | 解压 → `Result[Inflated]`（`Inflated{data, inBytes, outBytes}`；失败是 `ErrCode.PARSE`） |
| `isGzip(raw)` | 魔数判断 |
| `crc32(s)` / `crc32Bytes(Array[int])` / `adler32(s)` | 校验和 |
| `rfcTableCheck()` | 内部 Huffman 码表自检（空串 = 正常） |

## 压缩实现（v0.3.0：原生 zlib）

- 全部走 `LenoZlib` 的 `zlib_native`（zlib 1.3.1）：
  - `deflateRaw` → `deflate(level=6, wbits=-15)`
  - `gzip` → `deflate(wbits=31)`；`zlib` → `deflate(wbits=15)`
  - 解压 `wbits` 同理（-15 / 31 / 15）
- 默认压缩级 6；`deflateLevel(s, level)` 可指定 1..9
- 纯 Leno 的 fixed-Huffman 实现（`compress_deflate.leno`）保留作**参考/对拍**，运行期不再调用；
  `compress_inflate.leno` 只保留 `isGzip` / `rfcTableCheck` 这类工具函数
- ⚠ 原生库是**必需**的：缺失时 `deflate*/gzip/zlib/inflate*` 直接抛错，不再静默回退

## 解压实现（保留的纯 Leno 部分）

- `isGzip` 判断魔数、`rfcTableCheck` 自检码表（不参与解压主路径）
- 解压主路径已换成原生 inflate（支持 stored/fixed/dynamic 多块流）
- 不做多成员"连接式" gzip（只解第一个成员）

## 实测（Windows x64，原生 zlib）

| 场景 | 之前（纯 Leno） | 现在 |
|---|---|---|
| Zip 写 800KB 可压文本 | 85 ms | **6 ms** |
| Zip 读同包 | 40 ms | **6 ms** |
| 3.9MB 文本 → tar.gz | — | **17 ms**（含 gzip） |
| 同包解压解包 | — | **8 ms** |

> 压缩率同步变好（同一 800KB 文本：6482 B → 2130 B），因为 zlib 用 dynamic Huffman + 惰性匹配。

## 验证

```bat
:: 自测：回环 ×6 / 压缩率底线 / gzip 头尾 / zlib 头 + adler32 / level 1·2 / CRC 向量
build\leno.exe build\leno_module\LenoCompress\test\test_deflate.leno
build\leno.exe build\leno_module\LenoCompress\test\test_inflate_crc.leno

:: 与 Python zlib/gzip 双向交叉验证（开发期工具）
python build\leno_module\LenoCompress\test\dev_crosscheck_python.py
```

交叉验证的判据（这才是"格式对不对"的标准）：

| 方向 | 内容 | 结果 |
|---|---|---|
| LenoCompress 压 → CPython `zlib` / `gzip` 解 | 6 种输入 × raw/gzip/zlib | 全部解开且逐字节一致 |
| CPython `zlib`（level 9，raw/zlib/gzip）压 → LenoCompress 解 | 同上 6 种 | 全部一致 |

## 来源与去重

解压部分是从 `LenoWeb/lib/web_gzip.leno` **抽出来的**（2026-10-17），因为 zip（以及 xlsx）
也需要裸 DEFLATE，不能让归档功能反过来依赖 HTTP 模块。**已收编**：`web_gzip.leno` 现在是
对本模块的转发层（函数名/签名不变），LenoWeb 因此依赖本包存在。

## 下一步

- 可选：gzip 多成员、CRC 校验开关（zlib 已内置校验，默认交给它）
- Linux `.so` 产出后，把 `LenoZlib` 的 linux 键补进 `leno.toml`（当前只有 win）
- 纯 Leno 实现只作参考，不再规划性能改进
