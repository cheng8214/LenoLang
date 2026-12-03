# LenoTar v1.0.0

tar 归档读写（ustar 头）+ tar.gz（gzip 走 **LenoZlib** 的原生 zlib 1.3.1）。
容器逻辑留在 Leno（512 字节定长头，成本与数据量无关），压缩/解压复用原生库。

```leno
import "Tar" as tar

// 打包（name 以 / 结尾 ⇒ 目录条目）
Array[Dict] es = []
es.add(tar.entry("a.txt", "hello", 420))      // mode 420 = 0644
es.add(tar.entry("dir/", "", 493))            // 493 = 0755
string raw = tar.pack(es)
string gz  = tar.packGz(es, 6)

// 解包：{ok, err, entries:[{name, data, size, mode, mtime, type}]}
var z = tar.unpack(raw)
if not z.get("ok", false) { print(_str(z.get("err", ""))) }
for z.get("entries", []) to it {
    var e = it as Dict
    print(_str(e.get("name", "")) + " " + _str(e.get("size", 0)))
}

// 从磁盘打包（名字取 basename）
string raw2 = tar.packFiles(["a.txt", "b.bin"])
```

## API

| 函数 | 说明 |
|---|---|
| `entry(name, data, mode)` | 构造条目；`name` 以 `/` 结尾表示目录 |
| `pack(entries)` | 生成 tar 字节（512 对齐 + 1024 字节结束块） |
| `packGz(entries, level)` | tar.gz（level 1–9） |
| `unpack(raw)` | 解析 tar；返回 `Dict{ok, err, entries}` |
| `unpackGz(gz)` | 先 gunzip 再解析 |
| `packFiles(paths)` | 读磁盘文件打包（名字取 basename） |

## 格式支持（有意做窄）

- ✅ ustar 头：名字 100 字节 + 前缀 155 字节（>100 的名字在 `/` 处切开）
- ✅ 类型：常规文件 `'0'` / `'\0'` / `'7'`、目录 `'5'`
- ✅ GNU 长名字 `'L'`
- ❌ PAX（`'x' / 'g'`，Python `tarfile` 默认会用它写长名）—— **明确报错**，不静默丢条目
- ❌ 符号/硬链接、设备文件（报错说明）

## 互通验证（GNU tar 1.35）

| 方向 | 结果 |
|---|---|
| Leno `pack` → `tar -tf` / `tar -xf` | 名字、目录、二进制内容一致 |
| `tar --format=ustar -cf` → `unpack` | 3 条目（含目录）全对 |
| `tar --format=ustar -czf` → `unpackGz` | ok |
| 120 字符深路径（ustar 前缀） | 13 条目正确还原 |
| Python PAX 长名包 | 报 `不支持 PAX 扩展头…` |

## 性能（Windows x64）

3.9 MB 文本：`packGz` **17 ms**（输出 7.7 KB），`unpackGz` **8 ms**。

## 依赖 / 构建

- 依赖 `LenoZlib`（`[requires] LenoZlib >= 1.0.0`），本模块**不含 C 代码**
- 测试：`build\leno.exe build\leno_module\LenoTar\test\test_tar.leno`
