# AudioFeature

`Maho::AudioComponent` 只定义 ECS 数据。`Maho::AudioFeature` 将当前世界的播放请求映射到 [IAudioService](Public/Backend/Audio/IAudio.h)。应用链接 Feature 并在 `maho_link_plugins` 中声明 `ECS Audio`。工具也可只链接公共接口 `Maho::Audio`、装配逻辑模块 `Audio`，直接借用服务。替代实现由宿主在构建时通过 `OVERRIDES Audio=<目标>` 选择。

默认后端 [MahoAudio](Private/MiniAudio/AudioModule.cpp) 使用随仓库提供的 [miniaudio 0.11.21](Private/ThirdParty/miniaudio/miniaudio.h) 和[原版许可](Private/ThirdParty/LICENSE.miniaudio.txt)。公共接口与组件不引入 miniaudio 头文件。仅选用独立替代实现时无需构建默认混音器。本地改动仅将 WinMM 注册表路径按键名分段书写，由编译器拼接，保留原始键值。

## 设备和世界

1. 宿主借用 `IAudioService`，在挂接首个世界前调用一次 `Initialize`，并检查结果。可显式选择无声设备用于离线混音。借用覆盖宿主的使用期。
2. 每个世界调用 `Game.AddFeature<FAudioFeature>()`，检查返回值和 `Game.Initialize()`。挂接会检查设备是否已初始化，并保留本世界的借用。
3. 在驱动线程通过 `RegisterClip` 注册解码后的资产，或通过 `RegisterPcm16` 注册带 `FAssetGuid` 的采样。每个世界独立注册资源，同一世界内拒绝重复键。给实体添加 `FAudioSourceComponent{ClipGuid}` 即可请求播放。
4. 世界退出或启动回滚时，Feature 只停止本世界的声部并销毁自己的音频片段。所有世界退出后宿主才可调用设备的 `Shutdown`。设备层的回调及异步停机由后端管理。

多世界共享设备的总线和声部上限，后端按优先级分配和抢占声部。宿主运行期间应保持全局监听原点稳定，避免重置设备或全局停止其他世界的声音。

片段和声部句柄仅在服务本次装载及对应实例存活期间有效。各自的 64 位代次跨设备重启递增，重新初始化后旧句柄失效。代次耗尽时拒绝对应创建，不抢占现有声部，也不增加抢占计数。相同优先级按声部代次从早到晚抢占。

## 播放语义

- 每次 `OnTick` 在相关 ECS 写入完成后，按实体索引、世代及组件最终状态核对播放请求。跨 Tick 移除、失活或设置 `bPlay = false` 会停止播放。两个 Tick 之间删除再装回相同配置会保留原声部。递增 `Request` 可显式重播。
- 修改音量、音高、声像或位置只更新已有声部。修改片段、循环、优先级、空间模式或生效中的衰减参数会重新申请声部。已结束、被抢占或遭拒的请求不会逐帧重试。`GetDeniedPlayCount()` 记录后端拒绝次数，`IsPlaying(Entity)` 返回当前状态。
- 各维度都支持普通播放。空间音频目前只支持 2D。ECS 空间音源须设置 `bSpatial2D`，并在同一世界启用一个 `FAudioListenerComponent`。监听者和空间声源均需 `FWorldTransform2DComponent`。Feature 在场景更新后把相对位移转换到设备监听坐标，保留设备全局监听者。一次性动作直接提供偏移，不要求监听组件。
- 活动请求引用未注册片段、设置无效、空间模式不受支持、监听者冲突或缺失所需变换，当前世界的 Tick 将失败。注销片段时先停止相关声部，再释放片段。继续运行前须同步撤销请求或重新注册有效资源。

## 逐次播放

`FAudioSourceComponent` 描述 Tick 边界的最终请求。两次采样之间多次修改 `Request`，只按最后一份配置核对一次。连发、点击等要保留次数和顺序的独立动作，在 Gameplay 驱动线程按业务顺序逐次调用 `PlayOneShot` 并检查每次的返回值。无需创建实体或等待下一次 Tick。多个世界共享设备，提交顺序由宿主串行调用决定。

```cpp
for (const auto& Shot : Shots)
{
    const EAudioOneShotResult Result = Audio.PlayOneShot(Shot);
    RecordAttempt(Shot, Result);
}
```

- `FAudioOneShot` 使用本世界已注册的片段和总线。普通播放适用于各维度。2D 空间播放时，调用方在发出动作时提供相对监听者的偏移量，不跟踪实体后续移动。
- `Accepted` 表示设备接收了一次非循环播放，仍可能被抢占或在混音前停止。`Unavailable` 表示未挂接或设备不可用，`UnknownClip` 表示本世界未注册片段，`InvalidParameters` 表示参数无效，`Denied` 表示设备拒绝。`GetDeniedPlayCount()` 累计设备对组件和逐次播放的拒绝次数。
- 每次调用最多提交一次。后端异常向驱动方传播，不自动重试。后续 Feature 失败不会撤销已提交的播放。注销片段或解绑世界时，销毁片段一并停止引用它的全部声部，包括尚未结束的逐次播放。

`Gameplay.MediaFeatures` 和 `Gameplay.MediaFeaturesReplacement` 用同一套无声混音测试验证多世界、位置和参数更新、停机、重播、声部耗尽以及大批量实体变化。替代目标重新编译同一份混音器，验证构建时替换。
