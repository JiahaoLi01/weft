# bc7enc_rdo 固定来源

- 上游：https://github.com/richgel999/bc7enc_rdo
- 完整 commit：`b9438627eef73a1157e84201b6fa6eb2ffd6d9f0`（上游无发布标签，按 commit 固定）。
- 下载：https://codeload.github.com/richgel999/bc7enc_rdo/tar.gz/b9438627eef73a1157e84201b6fa6eb2ffd6d9f0（2026-12-11，15,085,185 字节）。
- archive SHA256：`bbb33d1dbb6178a3a2c044956c3cc0b8ea9fc2f2903824379dd86f87d53b64c6`。
- `source/` 为未经修改的编码/解码核心子集（17 个文件），逐文件 SHA256 记录在 `third_party/manifest.json`；移除了预编译二进制 `ispc.exe`、上游示例 `test.cpp`、`bc7e.ispc`、以及与 Weft 重复的 `lodepng.*` / `miniz.h` / `utils.cpp`。
- 许可：MIT 或 Public Domain（Unlicense）双许可，见 `source/LICENSE`。

用途：仅链接进离线纹理打包工具 `weft-cook` 与离线/单元测试（**绝不链接进 Weft 运行时库**），负责将页面图片编码为 BC7 / BC3 / BC1（含可选 RDO 优化）块压缩数据。

构建：`cmake/WeftThirdParty.cmake` 将 `bc7enc.cpp`、`rgbcx.cpp`、`bc7decomp.cpp`、`ert.cpp`、`rdo_bc_encoder.cpp` 编译为 `EXCLUDE_FROM_ALL` 的静态库 `weft_bc7enc`，定义 `SUPPORT_BC7E=0`（纯 C++ 路径，不依赖 ISPC）。
