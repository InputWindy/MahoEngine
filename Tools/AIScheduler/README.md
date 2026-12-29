# Maho AI Scheduler

供开发机使用的 C++20 命令行工作台，使用 Maho Runtime 调度。项目自己定义业务检查和验收规则。

[Journey 通用试玩与 Web 工单主线](Pipelines/Recovery/Architecture/Journey/README.md) 从包含静态分析和可执行文件的单个压缩包建立独立项目。主 Agent 根据隔离试玩生成工单、安排施工、验收并接入。请在引擎工作树根目录运行 `python -B -X utf8 Tools/AIScheduler/journey.py "<压缩包地址>"`。导入后默认暂停。

- [持久化任务池](Pool/README.md) 管理并发、资源、重试、验收及多轮规划。
- [本地规划示例](Examples/Planning/README.md) 使用合成数据，默认无需联网。
- [多轮规划测试](Tests/GoalRun.py) 用本地模拟模型验证两轮派单。

## 构建与验证

在 Maho 根目录执行。独立构建仅编译 Core、Runtime 和工作台，产物留在 Build 下，不覆盖引擎原有的二进制。

```powershell
$cfg = 'Shipping'  # 或 Development
$b = "Build/AI-$cfg"
cmake -S Tools/AIScheduler -B $b -G "Visual Studio 17 2022" -A x64 "-DMAHO_CONFIGURATION=$cfg" -DBUILD_TESTING=ON
cmake --build $b --config $cfg --target MahoAIScheduler MahoPoolExecutorTests --parallel 4
ctest --test-dir $b -C $cfg --output-on-failure
$cli = "$b/bin/MahoAIScheduler.exe"
& $cli --help
```

使用独立 CMake 工程。任务池需要 Python 3.11 或更高版本。Journey 的试玩和浏览器环境另见[运行说明](Pipelines/Recovery/Architecture/Journey/README.md#数据与依赖)。原生派工使用随工具分发的 [SKILL.md 快照](Skills/maho-game-logic-recovery/SKILL.md) 作为证据标准。快照保留上游文字，文中的配套脚本和相对链接属于原工具包，派工时不加载它们。

## 编写新管线

以下最小例子把与流程文件同目录的说明文件复制为该步的结果。用 `--bind CMAKE=<CMake 可执行文件绝对路径>` 绑定执行器。

```text
pipeline example
step prepare job
exec {CMAKE}
input {here}/brief.txt
arg -E
arg copy
arg {here}/brief.txt
arg {out}

step verify check
needs prepare
resources report
exec {CMAKE}
arg -E
arg copy
arg {result:prepare}
arg {out}
review yes
```

文件为 UTF-8。每行一个字段，整行以 `#` 开头为注释。步骤和资源名以小写英文字母开头，后面可用小写字母、数字、点、下划线或连字符。含空格的参数直接写在 `arg` 之后，无需额外引号。路径绑定支持 `--vars FILE` 中每行一个 `NAME=value`，以及重复传入 `--bind NAME=value`。名字只使用大写字母、数字和下划线，不能重名。占位符只替换一次。

| 字段 | 作用 |
| --- | --- |
| `step id job/check/agent` | 定义普通任务、项目检查、AI 调用三类步骤。三者均须以退出码 0 完成，并产出非空的 `{out}` |
| `needs a b` | 上游全通过才可运行。缺依赖、环和未声明的产物引用会被拒绝 |
| `exec` 和 `arg` | 绝对可执行文件与逐个参数。直接启动，不经过 shell 或 PATH 查找 |
| `input` | 可重复，列出影响重跑的脚本、配置和输入小文件。文件内容逐字节核对 |
| `resources a b` | 同一批中不能重叠使用的具名资源。不同状态目录或管线不共享这把锁 |
| `priority` | 0 至 999，值越大越优先。相同优先级按稳定的拓扑顺序排批 |
| `timeout`、`attempts` | 秒数默认 300，同一输入总尝试次数默认 1，最多 10。耗尽后普通重启不再反复执行 |
| `review yes` | 步骤成功后挂起，需指定当前尝试号签批才放行下游 |

`{here}` 为流程文件所在目录。`arg` 还支持 `{work}` 本次独立输出目录、`{out}` 结果路径、`{result:id}` 直接依赖的结果路径、`{text:id}` 直接依赖的结果文本。子进程继承工作台的调用目录，请通过参数明确指定工作目录。文本参数受操作系统命令行长度限制，大文件用路径，原始数据用项目侧小型清单标识版本。每步的输入快照和单份结果各限 16 MiB。检查步骤可以在 `{work}/required-paths` 逐行列出复用前必须存在的绝对路径，失败时可以在 `{work}/diagnostic` 写入最多 64 KiB 的说明。

## 运行、复核与恢复

- `--jobs N` 允许每批启动 1 至 16 个任务。每批结束后重新检查全部依赖。失败仅阻断其下游。
- `--until ID` 只运行该节点及其前置步骤。默认不调用 agent。显式传入 `--enable-ai --max-agent-calls 1` 才允许本轮启动一个 AI 进程。限额计算启动次数，无法限制单次模型费用。
- `run --require-done ID --attempt N` 要求指定步骤的第 N 次尝试当前仍有效且已完成。每批调度前都在写锁内核对。原输入或结果变化后会停止，防止用旧授权提交新摘要。
- 状态目录按管线、步骤、尝试号分层。每次写入新的尝试目录，保留输入快照、工作文件、结果和决策。输入、参数、上游尝试、产物变化都会使相应缓存失效。执行器按绝对路径、大小和修改时间识别。未声明的环境变化需显式重跑。
- `approve` 和 `reject` 限于正在等待复核的当前尝试。签批人名称由本机操作者提供，不是身份认证。决定只影响此工作台，无法替代业务侧的独立验收。
- `retry` 重新开放失败、拒绝或中断的步骤。`rerun` 使已完成的上游步骤失效，适用于重新生成需要修订的 AI 回复。两者均只记录请求，之后再调用 `run`，原审批不能跨尝试复用。

```powershell
# 将上面的流程保存到 example.flow，并在同一目录准备 brief.txt。
$runArgs = @('example.flow', '--state', 'Build/AI-Example', '--bind', "CMAKE=$((Get-Command cmake).Source)")
& $cli run @runArgs
& $cli status @runArgs
# 以下是独立的操作示例，按 status 显示的实际步骤和尝试号选择
& $cli approve @runArgs --step verify --attempt 1 --reviewer "复核人姓名" --note "已核对本次建议"
& $cli reject @runArgs --step verify --attempt 1 --reviewer "复核人姓名" --note "需补充证据缺口"
& $cli rerun @runArgs --step verify --attempt 1 --note "重做上游建议"
& $cli retry @runArgs --step prepare --attempt 1 --note "已修复环境"
```

同一管线和状态目录一次只接受一个写入进程。非正常断电后可能遗留空的 `.owner` 目录。先核实原工作台和外部工作者均已停止，才可移走该空目录并通过 `status` 和 `retry` 恢复。不同目录不会相互隔离进程权限，HAL 超时只保证回收直接子进程。执行器要自行管理其子进程。

仅执行自己信任的流程和本机程序。工作台不提供操作系统沙箱。不要将凭据写入绑定、参数或快照。AI 必须标记为 `agent`，普通 `job` 和 `check` 仍有能力运行任意已配置程序。示例不会自动合并代码、推送 Git 或改变原有任务库。
