# ClassicRTS 文件读取基线

当前项目保留 Maho 宿主、文件解析器、资源解码器和对应测试。没有可玩的对局。直接运行 `ClassicRTS` 会打印 `Gameplay is unavailable` 并退出，返回码为 0。带参数启动会返回 2，不创建窗口、地图、阵营、单位或生产队列。

## 源码范围

| 目录 | 现有能力 |
|---|---|
| [宿主](Source/Main.cpp) | 通过 Maho 统一入口启动和退出，插件清单为空 |
| [RA2Data](Source/RA2Data/) | 读取 INI、CSF、地图记录、地图压缩区段和 AI 数据表，不执行脚本或触发器 |
| [RA2Assets](Source/RA2Assets/README.md) | 读取图像、体素、字体和音频文件的数据，不运行游戏渲染或音频播放 |

地图对象列表来自输入文件。地图尺寸缺失或无效会返回失败。`[Header]` 的坐标保留在 INI 中，不会被编造成 `[Waypoints]` 编号。可选压缩区段的解码结果见对应状态字段和 `Diagnostics`。INI 读取接口允许调用者指定覆盖顺序。原始字段是否存在应检查 `HasKey`，不能把默认值当成原始记录。

项目不分发商业游戏资产。解码器可以用于独立的文件格式检查。配置字段、格式测试和编译结果都不能单独证明游戏行为已经实现。

## Windows 验证

在 Maho 仓库根目录运行。

```powershell
cmake --preset windows-development
cmake --build --preset windows-development --target ClassicRTS MahoClassicRTSFormatsTests
ctest --test-dir Build/windows-development -C Development -R '^(Integration|E2E)\.ClassicRTS\.' --no-tests=error --output-on-failure

cmake --preset windows-shipping
cmake --build --preset windows-shipping --target ClassicRTS MahoClassicRTSFormatsTests
ctest --test-dir Build/windows-shipping -C Shipping -R '^(Integration|E2E)\.ClassicRTS\.' --no-tests=error --output-on-failure
```

[格式测试](../../Tests/Integration/ClassicRTSFormatsTests.cpp)使用内存中的样例检查读取结果、重复解析、空输入、错误报告和调色板。它不依赖游戏安装目录。[启动测试](../../Tests/E2E/ClassicRTSBaseline.cmake)检查无参数启动和旧命令行参数的退出状态。另有[本地文件自检](Source/RA2Assets/README.md)，需要显式传入自己的资源目录。
