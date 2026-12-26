# OpenWorld

PC 游戏项目模板仅保留两个框架特化和[宿主](Source/Main.cpp)。当前不加载场景，不定义项目 Component 或 Feature。

| 项目特化 | 配置 |
|---|---|
| [FOpenWorldGameplay](Source/OpenWorldGameplay.h) | `Space3D`，由独立的 `ECS` 插件提供 Registry。当前未挂载场景、空间索引、世界分区或原点重基。 |
| [FOpenWorldRenderer](Source/OpenWorldRenderer.h) | `GPUDriven`，使用离屏目标、材质和着色器编译服务。要求 Bindless 与多重间接绘制，异步计算按设备能力启用。 |

`FOpenWorldEngine` 依次初始化 Gameplay 和 Render，推进一次空模拟，提交离屏空图，确认 CPU 提交结果后逆序退出。此过程只验证框架的装配与生命周期，不创建窗口或绘制内容。

## Windows 验证

在仓库根目录执行以下命令。将预设换成 `windows-shipping` 可验证静态链接版本。

```powershell
cmake --preset windows-development
cmake --build --preset windows-development --target OpenWorld
ctest --preset windows-development -R '^OpenWorld[.]' --output-on-failure
```

默认桌面样例在启用测试及外部提供方时构建完整目标。只构建应用时显式指定 `-DBUILD_TESTING=OFF -DMAHO_APPLICATION_DIR=Samples/OpenWorld`。
