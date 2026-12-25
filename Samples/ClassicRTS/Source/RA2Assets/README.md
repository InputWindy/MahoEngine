# RA2Assets 文件解码

这些 C++20 头文件接收内存中的字节。调用方负责提供文件、检查返回值和处理错误。宿主不自动搜索安装路径，不挂载第三方资产，也不合成缺失资源。

| 输入 | 解码输出 |
|---|---|
| PAL | 256 项 RGB 调色板，不做阵营换色 |
| SHP | 各帧边界、压缩标记和索引像素，保留文件顺序，不猜测阴影帧配对 |
| TMP、TEM、SNO、URB | 地块头、底图、Z 数据与附加像素，可按给定调色板转成图像 |
| PCX | 索引或直接 RGB 像素及可用的嵌入调色板 |
| VXL、HVA、VPL | 体素和法线索引、原始矩阵、调色板与明暗表。按精确部件名、有效帧号取矩阵，不自动循环或合成光照 |
| FNT | 字体头和字形数据 |
| WAV、AUD、IDX、BAG | 音频元数据、索引及 PCM 采样，不播放 |

## 可选本地自检

[离线检查程序](../../../../Tests/Integration/ClassicRTSAssetChecks.cpp)使用特定数据版本的已知文件检查字段。它不参与宿主启动，不附带测试资产。以下命令从 Maho 仓库根目录运行，`$env:RA2_EXTRACTED_MIX` 应指向本地已解包的 `extracted_mix` 目录。

```powershell
cmake --build --preset windows-development --target MahoClassicRTSAssetChecks
& .\Binaries\Windows\x64\Development\MahoClassicRTSAssetChecks.exe $env:RA2_EXTRACTED_MIX
```

缺少必需样本、内容不匹配或检查数为零时会返回非零。`--sweep` 会另行统计目录内支持格式的解码结果。目录统计单独报告，不代表所有文件均已通过，也不能证明游戏逻辑或画面一致。
