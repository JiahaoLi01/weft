# GPU 压缩纹理与离线烘焙管线（KTX2 / `weft-cook`）

Weft 原生支持 GPU 块压缩纹理（BC1 / BC3 / BC7 与 ASTC 4×4 / 6×6 / 8×8），覆盖**页面图像直传（KTX 2.0）**、**离线自压缩烘焙工具（`weft-cook`）**以及**引擎外部压缩纹理导入（`-weft-texture`）**三条链路，让 UI 资产在开发期继续使用普通 PNG / JPEG / WebP，在 Shipping 打包期全自动压缩为对应平台的 GPU 格式，显著降低显存占用、采样带宽与加载 CPU 解码耗时。

## 1. 支持格式与后端矩阵

### 页面图片（KTX 2.0，编码后 sRGB 预乘 UNORM）

| 格式 | Vulkan `vkFormat` | 块大小 | 字节/块 | D3D11 | D3D12 | Vulkan | Metal |
| --- | --- | --- | --- | --- | --- | --- | --- |
| **BC1**（无透明） | `VK_FORMAT_BC1_RGBA_UNORM_BLOCK` (133) | 4×4 | 8 B | 支持 | 支持 | 需 `textureCompressionBC` | macOS（支持 BC 的 GPU） |
| **BC3**（含 Alpha） | `VK_FORMAT_BC3_UNORM_BLOCK` (137) | 4×4 | 16 B | 支持 | 支持 | 需 `textureCompressionBC` | macOS（支持 BC 的 GPU） |
| **BC7**（推荐桌面） | `VK_FORMAT_BC7_UNORM_BLOCK` (145) | 4×4 | 16 B | 支持 | 支持 | 需 `textureCompressionBC` | macOS（支持 BC 的 GPU） |
| **ASTC 4×4**（推荐移动） | `VK_FORMAT_ASTC_4x4_UNORM_BLOCK` (157) | 4×4 | 16 B | 不支持 | 不支持 | 需 `textureCompressionASTC_LDR` | Apple Silicon / iOS（`Apple2+`） |
| **ASTC 6×6** | `VK_FORMAT_ASTC_6x6_UNORM_BLOCK` (165) | 6×6 | 16 B | 不支持 | 不支持 | 需 `textureCompressionASTC_LDR` | Apple Silicon / iOS（`Apple2+`） |
| **ASTC 8×8** | `VK_FORMAT_ASTC_8x8_UNORM_BLOCK` (171) | 8×8 | 16 B | 不支持 | 不支持 | 需 `textureCompressionASTC_LDR` | Apple Silicon / iOS（`Apple2+`） |

> 若页面加载了当前 GPU 后端不支持的压缩格式（例如在 D3D11 / D3D12 上加载 ASTC，或 BC 纹理顶层尺寸不是 4 的倍数），`weft_renderer_encode` 会返回 `WEFT_RENDER_UNSUPPORTED_FEATURE` 并通过 `weft_renderer_last_failure` 报告具体原因，不会崩溃或静默花屏。

### 页面 KTX 2.0 容器契约

Weft 运行时内置**零第三方依赖**的 KTX 2.0 解析器（`src/view/view_image_ktx2.cpp`），并通过**文件头魔数嗅探**（`\xABKTX 20\xBB\r\n\x1A\n`）识别格式——页面 HTML / CSS 中继续写 `.png` / `.jpg` / `.webp` 路径，无需修改任何 URL。

解析器严格校验以下契约（使用 `weft-cook` 生成的文件默认完全满足）：

1. **像素编码与色彩空间**：必须为上述 6 种 **UNORM** 块格式（禁止 `_SRGB` 格式），Data Format Descriptor（DFD）必须置位 `KHR_DF_FLAG_ALPHA_PREMULTIPLIED` 且为非 sRGB 传递函数；像素在编码后 sRGB 空间完成预乘（`(c * a + 127) / 255`），与 Weft 场景着色器采样页面图片的契约严格对齐，**无需修改着色器，且在运行时零 CPU 转码、零 CPU 预乘、零 CPU Mipmap 生成**。
2. **纹理布局**：仅限 2D 单层单面纹理（`pixelDepth == 0`、`layerCount == 0`、`faceCount == 1`），`KTXorientation` 必须为 `"rd"`（左上角为原点，行向下）。
3. **超压缩策略（Phase 1）**：要求 `supercompressionScheme == 0`（不内嵌 Zstd/BasisLZ）；游戏打包后外层 Pak / AssetBundle / PCK 已提供整包 Zstd/Oodle/LZ4 压缩，配合 `weft-cook --rdo` 可在零运行时解压开销下获得接近 Zstd-KTX2 的包体缩减。若误传入 Zstd 压缩的 KTX2，会输出明确诊断提示。
4. **适用范围**：支持 `<img>`、`background-image: url(...)`、`border-image-source` 与 `mask-image: url(...)` 的完整多级 Mipmap 直传；UI 粒子精灵图与自定义 `-weft-effect` 贴图维持未压缩格式。

## 2. 离线纹理烘焙工具：`weft-cook`

`weft-cook`（源码位于 `tools/weft_cook/`）内置了锁定版本的 `bc7enc_rdo` 与 `astc-encoder`。**这两个编码器库仅静态链接到离线工具 `weft-cook` 与测试中，绝不会进入任何 Weft 运行时库，对游戏运行时包体零增量。**

### 常用命令

```bash
# 按平台预设递归烘焙整个 UI 资源目录（PC -> BC7，移动端 -> ASTC 4x4）
weft-cook --input Assets/UI --output Build/UI-Cooked --platform pc \
  --cache-dir .weft-cook-cache --manifest Build/UI-Cooked/manifest.json

# 开启 RDO（率失真优化，显著提高外层 Pak / AssetBundle / PCK 压缩率）
weft-cook --input Assets/UI --output Build/UI-Cooked --platform windows \
  --quality balanced --rdo 1.5 --cache-dir .weft-cook-cache

# 移动端 iOS / Android（ASTC 4x4，带规则文件与跳过原图复制）
weft-cook --input Assets/UI --output Build/UI-Mobile --platform ios \
  --rules weft-cook.rules.json --copy-uncompressed --cache-dir .weft-cook-cache

# 单文件烘焙
weft-cook --input hero.png --output hero.png.ktx2 --format bc7 --quality high
```

### 主要选项

| 选项 | 说明 |
| --- | --- |
| `-i, --input <path>` | 源图片文件（PNG / JPEG / WebP）或目录（递归扫描） |
| `-o, --output <path>` | 输出 KTX2 文件或输出目录（目录模式保留相对路径并输出 `<原文件名>.ktx2` sidecar） |
| `--platform <name>` | 平台预设：`pc` / `windows` / `macos` / `linux`（BC7）；`ios` / `android` / `mobile`（ASTC 4×4） |
| `--format <fmt>` | 显式指定目标格式：`bc7` / `bc3` / `bc1` / `astc4x4` / `astc6x6` / `astc8x8` |
| `--quality <preset>` | 编码质量：`fast` / `balanced`（默认）/ `high` |
| `--rdo <lambda>` | BC1/BC3/BC7 率失真优化强度（`0` 关闭；建议 `1.0`–`2.5` 配合 Pak/PCK 压缩） |
| `--min-side <px>` | 跳过最长边小于 `<px>` 的小图（默认 `32`，`0` 禁用；小图标通常无需压缩） |
| `--no-mips` / `--mips` | 关闭或开启完整 Skia 风格 Mipmap 链烘焙（默认开启） |
| `--exclude <glob>` | 跳过匹配相对路径的图片（可重复指定，支持 `*`、`**`、`?`） |
| `--rules <json>` | 读取 JSON 规则文件（支持全局默认、排除列表与按路径覆盖格式/Mip/跳过） |
| `--cache-dir <dir>` | 基于 SHA-256（烘焙版本 + 参数 + 源字节）的内容寻址增量缓存目录，重复打包秒级命中 |
| `--manifest <json>` | 写出包含每张图状态、尺寸、Mip 级数、缓存命中与字节统计的 JSON 清单 |
| `--copy-uncompressed` | 将被跳过（如尺寸过小、非 4×4 倍数 BC 或被规则排除）的原图原样复制到输出目录 |

> 注意：**BC1 格式**会自动禁用 3-color 透明黑模式（`allow_3color = false`），确保不透明的纯黑像素在 `BC1_RGBA_UNORM` 上始终解码为 `alpha = 255`，不会出现黑边变透明的问题；若原图包含半透明 Alpha，请使用 **BC7** 或 **BC3**。

### 规则文件（`--rules`）示例

```json
{
  "format": "bc7",
  "quality": "balanced",
  "rdo": 1.2,
  "minSide": 32,
  "mips": true,
  "exclude": ["**/icons/small/**", "cursors/**"],
  "overrides": [
    { "pattern": "backgrounds/**", "format": "bc1", "mips": true },
    { "pattern": "ui/9slice/**", "skip": true },
    { "pattern": "portraits/**", "format": "bc7", "quality": "high" }
  ]
}
```

规则优先级：命令行显式参数覆盖规则顶层默认值；`overrides` 按顺序匹配相对路径，最后命中的规则生效；BC 格式遇到宽高非 4 倍数的图片会自动标记 `skipped` 并保留原图回退。

## 3. 引擎插件（UE / Unity / Godot）Shipping 管线接入模式

美术与前端在开发期始终使用原始 PNG / JPEG / WebP，保持浏览器级预览与热重载；仅在 **Shipping / Release 打包阶段**由引擎插件自动接入 `weft-cook`：

1. **构建 / 打包钩子调用 `weft-cook`**：
   - **Unreal Engine**：在 Cook / Staging 阶段（如 `UAT` / `AdditionalNonAssetDirectoriesToCopy` 前置钩子）对 UI 资产目录按目标平台（Win64 → `bc7`，iOS/Android → `astc4x4`）执行 `weft-cook`，将生成的 `.png.ktx2` sidecar 与未压缩回退文件一起打入 Pak。
   - **Unity**：在 `IPreprocessBuildWithReport` 中按 `BuildTarget` 调用 `weft-cook` 输出到 `StreamingAssets` / Addressables 暂存目录，并使用项目外共享 `--cache-dir` 实现增量加速。
   - **Godot**：在 `EditorExportPlugin._export_begin` 中按导出预设目标平台调用 `weft-cook`，将 `.png.ktx2` 通过 `add_file()` 注入 PCK。
2. **运行时资源回调一行优先加载 sidecar**：
   宿主通过 `weft_view_set_resource_reader` 提供读取逻辑时，仅需在 Shipping 构型下优先尝试 `<resolved_path>.ktx2`，不存在则回退 `<resolved_path>`：

```cpp
weft_result ReadPageResource(void* user, const char* path, size_t path_size, weft_resource_writer* out) {
    std::string resolved(path, path_size);
#if WEFT_SHIPPING_BUILD
    if (auto ktx2 = TryReadFromPak(resolved + ".ktx2")) {
        return weft_resource_writer_set(out, ktx2->data(), ktx2->size());
    }
#endif
    if (auto raw = TryReadFromPak(resolved)) {
        return weft_resource_writer_set(out, raw->data(), raw->size());
    }
    return WEFT_OK;
}
```

因为 Weft 按字节头魔数识别 KTX2，所有页面的 `<img src="hero.png">`、`background-image: url(hero.png)`、`border-image-source` 与 `mask-image` **零代码改动即可透明切换为 GPU 压缩纹理**，被跳过的小图或特殊图也能无缝回退为原始 PNG/JPEG/WebP。

## 4. 外部 GPU 压缩纹理导入（`-weft-texture`）

若引擎已持有原生的块压缩 GPU 纹理（如 Unreal `UTexture2D`、Unity `Texture2D` 或 Godot `CompressedTexture2D`），也可通过外部纹理扩展直接零拷贝导入（[`include/weft/render_backend.h`](../include/weft/render_backend.h)）：

- 支持格式枚举：`WEFT_RENDER_TARGET_LINEAR_BC1` / `SRGB_BC1`、`LINEAR_BC3` / `SRGB_BC3`、`LINEAR_BC7` / `SRGB_BC7`、`LINEAR_ASTC_4X4` / `SRGB_ASTC_4X4`、`LINEAR_ASTC_6X6` / `SRGB_ASTC_6X6`、`LINEAR_ASTC_8X8` / `SRGB_ASTC_8X8`（仅用于外部导入纹理，不可用作渲染目标）。
- 宿主可通过 `weft_render_external_backend::formats` 位掩码查询当前设备实际支持的压缩格式；导入时 `mip_levels` 支持传入完整 Mipmap 链，外部纹理内存预算按各层块字节数精确累计。
- 与未压缩外部纹理一样，着色器期望采样结果为**线性预乘 RGBA**（对 `_SRGB` 视图，硬件采样自动解码为线性光）。
