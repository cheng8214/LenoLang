# LenoPlayer（v0.1.0）

Leno 的通用**媒体播放器模块**：打开本地文件或 HTTP(S) 地址，解码音频 + 视频，
输出音频（miniaudio）与可上传纹理的 RGBA 视频帧。原生层是 FFmpeg 8.0（LGPL 静态构建）+
miniaudio，见 `LenoMoudleSrc/LenoPlayer`。发布版原生库：Windows `lib/win/player_core.dll`（≈11 MB）、
Linux `lib/linux/player_core.so`（≈12 MB，含 openssl HTTPS）；macOS 待构建。

## 快速使用

```leno
import "Player" as pl
use pl.Player

var p = pl.open("D:/mv/clip.mp4")          // 网络地址：pl.openUrl(url, ["Referer: ...", "User-Agent: ..."])
if not p.ok { print(p.error()); return }

p.play()
// 每帧：
if p.hasVideo() and p.frameSeq() != lastSeq {
    lastSeq = p.frameSeq()
    var n = p.copyFrame(buf, p.frameBytes())    // RGBA 紧排，w*h*4 字节
}
// 主循环结束后：
if p.pollEvent() == pl.Event.ENDED { /* 播完了 */ }
p.close()
```

GUI 纹理上传（LenoSDL3）：

```leno
Ptr[u8] tex = r.createTexture(SDL3.PIXELFORMAT_ABGR8888, TextureAccess.STREAMING, w, h)
r.updateTexture(tex, null, buf, w * 4)
r.drawTextureAt(tex, x, y, dw, dh)
```

> 为什么是 `ABGR8888`：LenoPlayer 输出 `[R,G,B,A]` 字节序，小端下正好对应
> `SDL_PIXELFORMAT_ABGR8888`（`RGBA8888` 在内存里是 `[A,B,G,R]`）。

## API

顶层函数：

| 函数 | 说明 |
|---|---|
| `pl.version(): int` | 内核版本 |
| `pl.open(path): Player` | 打开本地文件 |
| `pl.openUrl(url, headers): Player` | 打开网络地址；`headers` 每项 `"Key: Value"` |
| `pl.openEx(path, headerText): Player` | `\n` 分隔的多行请求头 |

`Player`：

- 状态：`isOpen() / isPlaying() / isPaused() / isEnded() / isStopped() / state()`
  （`pl.State.STOPPED/PLAYING/PAUSED/ENDED`）
- 控制：`play() / pause() / stop() / seek(sec) / setLoop(bool) / setVolume(0~1) / volume() / setRate(0.5~2.0) / rate() / close()`
- 信息：`duration() / position() / hasAudio() / hasVideo() / width() / height() / buffering() / rotation()`
- 元数据：`title() / artist() / album()`（没有该字段返回 `""`）
- 多音轨：`audioTrackCount() / audioTrack() / audioTrackName(i) / setAudioTrack(i)`、`audioSampleRate() / audioChannels()`
- 多视频轨：`videoTrackCount() / videoTrack() / videoTrackName(i) / setVideoTrack(i)`（切换后 `width()/height()` 更新，暂停/未播放时会刷新预览帧）
- 外挂字幕：`loadSubtitle(srtPath)`（返回条数，失败 -1）、`subtitleCount()`、`subtitleAt(sec)`（多行 `\n` 连接）、`subtitleAlignAt(sec)`（小键盘对齐 1~9，ASS `\anN`；无字幕 0）、`clearSubtitle()`
- 字幕样式子集：`subtitlePosXAt(sec) / subtitlePosYAt(sec)`（`\pos(x,y)` 归一化 0~1，未指定 -1）、`subtitleFontScaleAt(sec)`（`\fsN / PlayResY`，未指定 0）、`subtitleColorAt(sec)`（主色 `0xRRGGBB`，未指定 -1）、`subtitleBoldAt(sec)`（`\b1`，0/1）
- 内嵌字幕：`subtitleTrackCount()`、`subtitleTrack()`（当前轨；-1=无/外挂）、`subtitleTrackName(i)`、`setSubtitleTrack(i)`（i<0 关闭并清空；成功返回条数，失败 -1）
- 视频帧：`frameSeq() / framePts() / frameBytes() / copyFrame(dst, cap)`
- 事件/错误：`pollEvent()`（`pl.Event.NONE/ENDED/ERROR`）、`error()`

## 行为约定

- 状态初值 `STOPPED`、位置 0；**打开后后台自动解出首帧**（`frameSeq()` 变 1，不用等播放），
  `copyFrame()` 即可拿到封面/第一帧。
- `play()` 启动（解码线程此时才开始读数据）。
- `play()` 在 `ENDED` 后调用 = 从 0 重播；`stop()` 停设备并 seek 回 0。
- `seek()` 播放中/暂停中都可：位置立即变成目标值并清空缓冲；**暂停/未播放时 seek 会解出目标位置的一帧用于预览**
  （画面立即刷新，状态仍保持 PAUSED/STOPPED）。
- 暂停位置冻结（音频时钟停 / 墙钟停）；`setLoop(true)` 播完自动回 0 继续，不发 ENDED。
- **倍速 `setRate(0.5~2.0)`**：内部用 FFmpeg `atempo` 保持音高变速；切换时按当前位置重新定位（会有一次极短的缓冲），
  位置/时长/画面同步按倍速推进；`rate()` 返回当前倍速。
- **显示旋转**：自动读取视频 display matrix（手机竖拍常见 90°），输出帧已按显示方向旋转，
  `width()/height()` 是旋转后的显示尺寸，`rotation()` 返回 0/90/180/270。
- 没有音频设备（无头/远端）时自动退回墙钟并跳过音频输出，视频/状态/测试照常可用。
- **外挂字幕（SRT）**：UTF-8 SRT，支持多行、`{\anN}` 对齐解析与 `{...}`/`<...>` 标签清理；
  按播放位置用 `subtitleAt(sec)` / `subtitleAlignAt(sec)` 取当前字幕文本与对齐，渲染交给应用层。
- **内嵌字幕轨**：支持 mp4 `mov_text`、mkv/其它 `subrip` / `srt` / `ass` / `ssa` / `webvtt` / `text`
  文本字幕；打开时自动解码第 0 条内嵌轨到同一份字幕表，`setSubtitleTrack(i)` 可切换/关闭，
  外挂 `loadSubtitle()` 会覆盖当前内嵌字幕（`subtitleTrack()` 变 -1）。解析 ASS 的 `\anN` 对齐、
  `\pos(x,y)`、`\fsN` 字号、`\c`/`\1c` 主色与 `\bN` 粗体（其余样式按纯文本处理）。
- **多音轨**：打开时收集全部音轨；`setAudioTrack(i)` 会按当前位置重新定位并切换解码器
  （新解码器打开成功才替换，失败保留原轨并发 ERROR 事件）。**多视频轨**同理（`setVideoTrack(i)`）。
- 帧是「最新一帧」快照，`copyFrame` 内部加锁拷贝；不要缓存 `copyFrame` 的目标缓冲地址发给别的线程。
- 线程安全：所有 `Player` 方法可在任意线程调用（内部加锁）；不跨线程回调 Leno 闭包。

## 暂未支持（后续）

- 完整的 ASS 样式/特效（描边、阴影、字体族、旋转、动画、卡拉OK、矢量绘图等；已支持对齐、
  `\pos`、`\fs`、主色、粗体，其余按默认纯文本处理）
- 硬件解码加速（当前 CPU 解码：H.264/HEVC/VP8/VP9/MPEG-4 等）
