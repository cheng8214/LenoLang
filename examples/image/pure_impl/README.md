# 纯 Leno 图像实现（参考）

这些是 LenoImage 在 0.3.x 时的纯 Leno 实现，2026-12-03 起模块改用原生 `image_native.dll`
（stb_image），这里仅作**算法参考与对拍**，不参与运行。

- `image_core.leno`：Image 数据模型（BGRA 紧凑缓冲、get/set/fill）
- `image_scale.leno`：box / bilinear / nearest 三种缩放
- `image_geom.leno`：裁剪 / 翻转 / 旋转
- `image_draw.leno`：blit / 填充 / 线 / 灰度 / 反色
- `image_png.leno`：PNG 编解码（依赖 LenoCompress 的 zlib）

对照：模块版 `build/leno_module/LenoImage/lib/Image.leno`（门面）+ `image_native.leno`。
