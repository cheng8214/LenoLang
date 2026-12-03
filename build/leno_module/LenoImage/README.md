# LenoImage v0.4.0

Leno 的图像处理模块。**2026-12-03 起像素操作与编解码全部走原生 `image_native`**
（stb_image 解码 + stb_image_write 编码），Leno 侧只保留 `Image` 数据模型与门面。

```leno
import "Image" as img
use img.Image

Image t = img.newImage(64, 64)
t.fill(255, 0, 0, 255)

// 缩放 / 几何
Image s = img.scaleToLongEdge(t, 32, false)
Image c = img.crop(s, 0, 0, 16, 16)
Image r = img.rotate90(c)

// 编解码（自动识别格式）
var d = img.decodeAutoFile("in.png")      // PNG/JPEG/GIF/BMP/TGA/PSD/HDR
if d.isOk() { files.write("out.jpg", img.encodeJPEG(d.val, 90).val) }
img.encodeAutoFile(d.val, "out.png")      // 按扩展名：.jpg/.jpeg ⇒ JPEG，其它 ⇒ PNG
```

## 支持格式

| 方向 | 格式 |
|---|---|
| 解码 `decodeAuto` / `decodePNG*` | **PNG / JPEG / GIF / BMP / TGA / PSD / HDR**（stb_image）+ **WebP**（libwebp 解码静态编入） |
| 编码 `encodePNG` / `encodeJPEG` / `encodeBMP` | PNG、JPEG（质量 1–100）、BMP（32bpp） |
| 动画 | `decodeGif` / `decodeGifFile` ⇒ `[{image, delay}]`（自写 GIF 解码：多帧/延迟/处置方式） |
| ✅ WebP | 静态解码（libwebp 解码源码**编进 image_native.dll**，不需要外部 libwebp DLL） |

## API

- 构造：`newImage(w,h)` / `fromPixels(w,h,px)` / `clone`
- 缩放：`resize(src,dw,dh,mode)`（`MODE_BOX=0` 面积平均 / `MODE_BILINEAR=1` / `MODE_NEAREST=2`）、
  `resizeAuto` / `scaleToLongEdge` / `scaleToFit`
- 几何：`crop` / `flipH` / `flipV` / `rotate90/180/270`
- 绘制：`blit` / `blitAlpha` / `drawRect`（只画边框）/ `fillCircle` / `line` / `toGray` / `invert`
- 编解码：`decodeAuto` / `decodeAutoFile` / `decodeAutoOriented(File)`（按 EXIF Orientation 自动转正）/
  `encodePNG` / `encodePNGFile` / `encodeJPEG` / `encodeBMP` / `encodeAutoFile`（.jpg/.bmp/其它⇒png）
- 动画：`decodeGif` / `decodeGifFile`（多帧 + 每帧延迟 ms）
- 诊断：`isNativeAvailable()`

## 性能（1024×768，Windows x64）

| 操作 | 之前（纯 Leno） | 现在（native） |
|---|---|---|
| `encodePNG` | 1801 ms | **47 ms** |
| `decodePNG` | 382 ms | **28 ms** |
| `encodeJPEG`(90) | — | **20 ms** |
| `decodeJPEG` | — | **25 ms** |

## 原生层

- 源码：`LenoMoudleSrc/LenoImage/src`（`image_native.c` + `gif_decode.c` + `libwebp/` 解码子集 + 官方 stb 头）
- 构建：`build_dll.bat` → `lib/win/image_native.dll`（~570 KB，含 libwebp 解码）
- 缓冲口径：**BGRA8888**、紧凑（pitch = w*4），与 `Image.px` 一致
- 库缺失 ⇒ 直接抛错（无纯 Leno 回退）；纯 Leno 实现归档在 `examples/image/pure_impl/` 作参考

## 验证

```bat
build\leno.exe build\leno_module\LenoImage\test\test_image.leno
```

9 组：构造 / 读写 / 缩放（含未知 mode 抛错）/ 几何 / PNG 往返 / 绘制 / 写文件错误信息。
另外与 Python PIL 做过双向互通（Leno 写 PNG/JPEG → PIL 读，PIL 写 BMP → Leno 读）。
