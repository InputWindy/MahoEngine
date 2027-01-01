# 独立进程回放

[离线程序](../../Tools/ComputeBake/README.md) 读取 [Ripple.wave](Ripple.wave)。回放程序仅接收已封装的资产路径及调用方要求的版本。不需要源事件、DDC、图形设备或离线编译器。两者均为控制台程序。

在开启桌面测试及资产编译器的构建中，运行 `Compute.BakeProcess` 可自动验证两个进程。手动验证时，在包含这两个程序和 `Ripple.wave` 的目录执行以下 PowerShell。示例使用独立目录以确保首轮没有历史缓存。

```powershell
$out = Join-Path $PWD ([guid]::NewGuid().ToString())
$first = ./MahoComputeBake.exe ./Ripple.wave $out "$out/Cache"
if ($LASTEXITCODE -or $first -notmatch 'digest=([0-9a-f]+)') { throw 'Bake failed' }
$digest = $Matches[1]
$first
./MahoComputeBake.exe ./Ripple.wave $out "$out/Cache"
./MahoComputePlayback.exe "$out/Content/Ripple.masset" 13 7 8 $digest
```

首轮执行两个上游节点。复跑输出 `executed=0 height_hit=1 package_hit=1`。回放通过 [ComputeAsset](../../Plugins/ComputeGraph/Asset/README.md) 按路径加载单个资产，最多等待 8 秒。发布前校验 GUID、类型、布局、精度、内容和时刻。第 8 步包含 91 个高度样本，范围约为 −0.245775 至 0.984762 米。首次统计范围执行一个节点，再次查询直接复用。把 8 改成 9 应返回非零。

单独构建运行时可启用 `MAHO_BUILD_COMPUTE_PLAYBACK`，关闭 `BUILD_TESTING`、`MAHO_BUILD_SAMPLES` 和 `MAHO_BUILD_ASSET_COMPILER`，选择 `MahoComputePlayback` 目标。运行时只挂载输入文件所在的 Content 目录。文件名应与烘焙时的虚拟路径一致。实际项目应从已确认的依赖清单取得期望版本。命令行工具可等待加载完成，游戏每帧应轮询 [TSnapshot](../../Plugins/ComputeGraph/Asset/README.md)。
