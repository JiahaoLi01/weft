# astc-encoder 5.7.1 固定来源

- 上游：https://github.com/ARM-software/astc-encoder
- 完整 commit：`0affb51aaf0e0de3a8b038fa32487d59754a1eed`（tag `5.7.1`）。
- 下载：https://codeload.github.com/ARM-software/astc-encoder/tar.gz/0affb51aaf0e0de3a8b038fa32487d59754a1eed（2026-12-11，35,294,998 字节）。
- archive SHA256：`2dab18a2d89609d45b83b0395b5b0865358edcf65dba440ff7ebb2c74909a682`。
- `source/` 仅保留核心编码/解码库源码（`Source/astcenc.h` 与 `Source/astcenc_*.h/.cpp`）以及 `LICENSE.txt`、`README.md`（共 37 个文件，未经修改），逐文件 SHA256 记录在 `third_party/manifest.json`；排除了 `Test/`（35 MiB 测试图）、`Docs/`、`Source/ThirdParty/`、`Source/Fuzzers/`、`Source/UnitTest/` 与 `Source/astcenccli_*`。
- 许可：Apache-2.0（`source/LICENSE.txt`），原样保留。

用途：仅链接进离线纹理打包工具 `weft-cook` 与离线/单元测试（**绝不链接进 Weft 运行时库**），负责将页面图片编码为 ASTC 4×4 / 6×6 / 8×8 块压缩数据（面向 iOS / Android / Apple Silicon）。

构建：`cmake/WeftThirdParty.cmake` 将核心 22 个 `.cpp` 编译为 `EXCLUDE_FROM_ALL` 的静态库 `weft_astcenc`，x86_64 启用 SSE2，ARM64 启用 NEON，其余架构回退标量路径。
