# Weft 官方品牌素材包（Brand Kit）

本目录提供用于商业游戏开屏画面（Splash Screen）、结尾制作人员名单（Credits）以及社区传播的官方 **Weft** 静态 Logo 素材。

所有文件均由 [`examples/logo/weft-logo.js`](../../examples/logo/weft-logo.js) 的精确几何参数生成，**背景完全透明**，且所有经纬交错与 `f`/`t` 穿插缝隙均为真正的透明负空间（无遮罩、无滤镜、无底色衬垫），可直接叠加在任意纯色、渐变、美术原画或游戏过场画面之上。

## 横版组合标（Mark + `weft`）

矢量尺寸 `740 × 272`，高清透明 PNG 尺寸 `1480 × 544`（2×）。

| 适用场景 | SVG（矢量） | PNG（1480×544 透明底） | 配色说明 |
| --- | --- | --- | --- |
| **深底彩色版**（游戏开屏最常用） | [`weft-logo-color-dark.svg`](svg/weft-logo-color-dark.svg) | [`weft-logo-color-dark.png`](png/weft-logo-color-dark.png) | 彩色编织标 + 暖白字标（`#f4f1ea`）+ 珊瑚横笔（`#f25f5c`） |
| **浅底彩色版** | [`weft-logo-color-light.svg`](svg/weft-logo-color-light.svg) | [`weft-logo-color-light.png`](png/weft-logo-color-light.png) | 彩色编织标 + 墨色字标（`#1b1e2b`）+ 珊瑚横笔（`#f25f5c`） |
| **深底双调版** | [`weft-logo-dark.svg`](svg/weft-logo-dark.svg) | [`weft-logo-dark.png`](png/weft-logo-dark.png) | 灰蓝经线（`#59607a`）+ 暖白纬线与字标（`#f4f1ea`） |
| **浅底双调版** | [`weft-logo-light.svg`](svg/weft-logo-light.svg) | [`weft-logo-light.png`](png/weft-logo-light.png) | 浅灰经线（`#b3b7c4`）+ 墨黑纬线与字标（`#14161f`） |
| **纯白单色版**（深底/画面叠层） | [`weft-logo-mono-white.svg`](svg/weft-logo-mono-white.svg) | [`weft-logo-mono-white.png`](png/weft-logo-mono-white.png) | 全白（`#ffffff`），适合暗黑/极简风格开屏与 Credits |
| **纯黑单色版**（浅底/印刷） | [`weft-logo-mono-black.svg`](svg/weft-logo-mono-black.svg) | [`weft-logo-mono-black.png`](png/weft-logo-mono-black.png) | 全黑（`#000000`） |

## 独立方形标志（Mark Only）

矢量尺寸 `272 × 272`，高清透明 PNG 尺寸 `512 × 512`。

| 版本 | SVG（矢量） | PNG（512×512 透明底） |
| --- | --- | --- |
| **彩色版** | [`weft-mark-color.svg`](svg/weft-mark-color.svg) | [`weft-mark-color.png`](png/weft-mark-color.png) |
| **纯白单色版** | [`weft-mark-mono-white.svg`](svg/weft-mark-mono-white.svg) | [`weft-mark-mono-white.png`](png/weft-mark-mono-white.png) |
| **纯黑单色版** | [`weft-mark-mono-black.svg`](svg/weft-mark-mono-black.svg) | [`weft-mark-mono-black.png`](png/weft-mark-mono-black.png) |

## 动态版开屏 Logo

如果希望直接使用 Weft 运行时自身渲染带编织入场动画的官方 Logo（约 2.4 秒，纯 SVG 描边与 CSS 关键帧，无外部字体与位图依赖），请直接使用 [`examples/logo/`](../../examples/logo) 页面目录（含 `color`、`dark`、`light`、`static` 四个变体）。

## 使用指引

依据仓库根目录 [`LICENSE`](../../LICENSE) 第 2 条与第 3 条：

- **允许**：等比缩放、根据游戏美术风格选用深色/浅色/单色版本或调整整体不透明度，以及在商业游戏开屏、结尾 Credits 或社区介绍中使用。
- **请避免**：非等比拉伸变形、更改编织穿插结构，或在未经授权的情况下暗示 Weft 官方对作品提供背书或合作关系。
- **建议留白**：素材本身四周已内置约 15% 的安全边距，排版时建议保持与其他第三方引擎或中间件 Logo 相当的视觉清晰度。

## 重新生成

如需基于最新几何参数重新导出全部 SVG 与 PNG（离线执行，依赖本地 Node.js 与 Chrome）：

```sh
node tools/generate_brand_assets.mjs
```
