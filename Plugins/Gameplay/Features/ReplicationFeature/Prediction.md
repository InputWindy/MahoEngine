# 固定步预测与权威纠偏

[双世界测试](../../../../Tests/Integration/ReplicationPredictionTests.cpp) 展示了可执行的 2D 与 3D 调用顺序。应用链接 `Maho::ReplicationFeature`，沿用宿主选定的 ECS、Replication 和已有世界。传输由项目负责。整条路径在玩法驱动线程串行执行，提交、裁决、应用和取样互不重入。

## 接入移动

1. 两端启用固定步长，约定相同的步长和移动速度。每种维度为每个模型绑定一次协议。以下以 2D 为例，3D 把模板参数改成 3 并传入三个轴。协议及注册的回调必须比模型、世界、预测实例活得久。

   ```cpp
   TMovementProtocol<2> Movement{5.0}; // 世界单位每秒
   FReplicationModel Authority{EReplicationRole::Publisher};
   FReplicationModel Replica{EReplicationRole::Subscriber, Observer};
   TMovementPrediction<2> Client{Movement};
   if (!Movement.Bind(Authority, 10, 11, 12) || !Movement.Bind(Replica, 10, 11, 12))
       return false;
   // 其余组件、命令也在此处声明
   if (!Authority.Schema().Seal() || !Replica.Schema().Seal()) return false;
   ```

   10、11、12 分别是持有者纠偏域、其他相关观察者的移动域和输入命令号。失败时放弃这次配置。注册 `FReplicationFeature`、初始化和打开绑定时使用相同的世界、观察者、会话代次及 `Schema().Version()`。固定步长和速度属于玩法约定，协议指纹不比较这些数值。

2. 权威世界给对象挂上 `FReplicationComponent` 和 `TMovementState<2>`。首次 `Publish` 后，订阅者每次 `Apply` 成功都调用 `Client.Sync(Replica, Registry, Scope, ObjectId)`，包括分批安装、隐藏与销毁。传入复制对象号。每个逻辑对象保留一个预测实例，不跨对象复用。世界关闭或会话退休时及时清理实例。

3. 持有者在完成本地固定步后调用 `Client.Submit(Replica, Registry, {X, Y})`。同一 Tick 补了多步时，按递增顺序传最后一个参数，值为每步的绝对完成步号。输入可以由 C++ Feature 从 Lua 玩法写入的意图组件取得。轴的分量必须有限且在 [-1, 1] 内，对角输入按单位球限速。时间步来自两端各自的 `FSimulationClock`，命令只携带轴、输入号和传送序号。提交失败时预测不前进，窗口已满时等待回执或状态，不得丢弃队首命令。

4. 发送 `Commands(Scope)->Packet(i)`。权威端 `ReceiveCommand` 后在世界同步点执行 `DecideNext`。缺包时重发原始命令。每个对象每个已完成的权威固定步最多接受一次移动。补步可消化多条积压输入，空闲步不会一直累积。没有可用步时保持待决。可在权威端 `Bind` 的第五个参数传入无副作用的规则，修正拟议位置或速度，或返回 false 拒绝移动。规则应通过只读的 `Cmd.Registry` 查询环境。默认实现为匀速运动，碰撞、加速度和预测所需的额外依赖由玩法选择。

5. 有两条独立的返回路径，先后顺序任意。
   - 命令回执经 `ConfirmCommands(Scope, Receipt, New)` 成功后，将新增区间 `Client.Decisions(Scope, New)` 交给该会话的各预测实例。拒绝会直接撤销对应推演，接受仍等待权威图像。持续接收回执才能释放命令发送窗口。
   - 权威状态重新 `Publish`，订阅端成功 `Apply` 后 `Sync`，再按复制流程返回状态 ACK。只有状态中的 `Through` 表示本次图像已涵盖的输入编号。状态先到时，相应迟到的回执不会重复推进或回滚。外力、碰撞等可以只更新状态修订号并保留 `Through`，本地从新的权威位置重演尚未涵盖、未被拒绝的输入。

6. 本地模拟使用 `Predicted()`，显示使用 `Present(DeltaSeconds)`。平滑只影响显示偏移，副本 ECS 始终保存最近一次应用的权威值。其他观察者用 `Sample(AuthorityStep, Fraction)` 对权威时间线取样，项目先扣除播放延迟，子步范围为 [0, 1)。缺少样本、插值跨度过大或超出允许外推时返回空值，可暂时保持最近显示值。

## 纠正与失效

- 权威端从合法写入点取得可写移动组件，调用 `Movement.Correct(Row, CompletedFixedSteps, Pose, bTeleport)`。步号不能倒退。普通修正保留输入进度。传送递增传送序号并重置授权水位，旧传送序号的在途命令会被拒绝。直接绕过修订号写位置不能驱动纠偏。
- `ProtectWatermark` 按持有者域中声明的两个 UInt64 字段校验授权代次。签发给前任的 `Grant` 和 `Through` 在转交给新持有者时投影为零，权威原行保持原值。其他观察者不能取得这两个字段。切换代次、控制权、传送序号、会话或固定步长时重建历史，清空显示偏移和远端插值区间。
- `Reset()` 丢弃推演和显示历史，保留同一对象、代次、会话、授权及传送序号已经发出的最大输入号和本地步号，避免旧命令冲掉恢复后的新输入。暂时不可见也遵循这个规则。仍有在途命令时保留该实例。若进程重启或命令日志无法延续，按复制协议退休旧会话并从新会话的权威基线恢复。
- `Sync` 收到旧修订返回 `Stale`。缺失对象或移动组件返回 `Gap` 并停止显示。纠偏落在遗失的历史内时也返回 `Gap`，此时直接采用权威基线并保留还能重演的后续输入，不做位置平滑。超出本机已知序号时从新的水位继续编号。可用 `Predicted()` / `Sample()` 区分是否已有可显示结果。无效会话或配置返回 `Failed`。
- 默认最多保留 64 条待确认输入、32 个远端样本，最多跨 12 步插值、外推 2 步。本地偏差在 10 个世界单位以内时用 0.1 秒线性消除。通过 `FMovementPresentation` 调整。

## 自定义推演

[TPredictionDriver](Public/ReplicationFeature/Prediction.h) 复用 `TPredictionHistory`，无需世界、传输或脚本。状态和输入必须是可独立拷贝的值，状态的交换不抛异常。确定性步进函数 `bool Step(State&, const Input&)` 不产生外部副作用。步长、随机输入和环境依赖随输入记录。

- `Predict(CommandSequence, Input, Step, Submit)` 先在候选历史上推演，成功后调用 `bool Submit(InputNumber) noexcept`。回调返回 true 表示命令已且仅已入队一次。命令序号可以穿插其他动作或对象，不要求与本对象的输入编号一致。
- `Decisions(Range, Step)` 处理经过命令通道校验的终局回执，`Correct(Revision, Through, State, Step)` 处理权威图像。状态修订和输入进度分别递增与单调不减。丢失历史后可将之前已发出的上界传给构造函数末参数。推演失败不提交候选状态。分配或自定义步进可以抛出异常，调用方在玩法边界处理。

## 验证范围

`MahoReplicationPredictionTests` 覆盖真实双世界命令、状态与回执，包括同 Tick 补步、交错动作、拒绝、断档、传送、改权、换代、错误世界、插值和有限外推。压力用例每轮倒序送入 8 个输入，延迟首包、重复命令，只应用最后一份状态，再尝试旧包。128 轮交替回执与状态顺序，每轮核对权威和预测位置。

本次 Windows x64 独立 MSVC /O2 构建运行 20 次，每次 1,024 个固定步输入，计时区间中位数 6.063 ms，范围 5.704 至 9.050 ms。计时包含两个世界的 Tick、命令编解码与裁决、投影、应用和纠偏。包在进程内传递，未计入物理网络延迟、渲染和 Lua 运行开销。Android arm64 API 26 仅做编译检查。
