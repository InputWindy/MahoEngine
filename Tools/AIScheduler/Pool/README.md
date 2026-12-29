# Maho 持久化任务池操作与设计手册

`pool` 适合反复同步一批问题、按依赖和预算分批执行、保留每次尝试并跟进补证。它和固定步骤的 `.flow` 共用调度器程序，命令、输入和状态各自独立。一个状态目录可容纳多个项目，项目之间共享资源和预算。

| 版本 | 操作人员可以做什么 | 主要实现 |
| --- | --- | --- |
| V1 持久化任务池 | 增量同步项目、目标与任务，按尝试号查历史，重建看板 | [任务模型](../Private/PoolModel.cpp)、[SQLite 存储](store.py) |
| V2 并发与资源隔离 | 限制并发，配置排他资源，为每次尝试分配独立目录或 Git 工作树 | [批量执行](../Private/PoolExecutor.cpp) |
| V3 独立验收与回归 | 分离产物、校验和回归，按指定尝试人工复核，追踪失效的下游 | [执行协议](../Private/PoolExecutor.cpp)、[状态转换](../Private/PoolPlan.cpp) |
| V4 动态选题与受限规划 | 按优先级、等待轮数和依赖选题，只允许规划器在同一目标内提议 | [选题与提案](../Private/PoolPlan.cpp) |
| V5 有界长跑 | 限制批次、时间和开销，暂停、恢复、处理停滞与意外退出 | [命令入口](../Private/Pool.cpp) |

V1 至 V5 是累积能力，命令行无需选版本。`ACCEPTED` 表示这条任务满足所配检查条件。读结果前先确认任务定义、校验器实际覆盖的范围和人工签批的对象。

## 第一次运行

按[构建说明](../README.md)准备好 `MahoAIScheduler.exe` 和 Python 3.11+。调度逻辑在 C++ 中，程序同步调用 Python 标准库 `sqlite3` 读写状态，无需启动数据库服务。构建时记录了 `Pool/store.py` 的路径，单独复制可执行文件时要保留该路径可用。找不到解释器时，在每条 `pool` 子命令后加 `--python <解释器绝对路径>`。

以下 PowerShell 示例从 Maho 仓库根目录执行。程序未加入 PATH 时，将 `$cli` 设为已构建程序的完整路径。首次试用[本地短句示例](../Examples/Planning/README.md)，其中规划器和分析员均由本机脚本模拟，不接入网络模型。

```powershell
$cli = (Get-Command MahoAIScheduler.exe).Source
$example = 'Tools/AIScheduler/Examples/Planning'
$state = Join-Path $PWD ("Build/maho-plan-" + [guid]::NewGuid())
& $cli pool --help
& $cli pool sync --state $state --catalog "$example/catalog.tsv" --policy "$example/policy.json"
if ($LASTEXITCODE -ne 0) { throw '同步失败，停止本次示例' }
& $cli pool plan --state $state --enable-ai --max-agent-calls 3
& $cli pool run --state $state --rounds 8 --enable-ai --max-agent-calls 3
& $cli pool status --state $state
& $cli pool history --state $state --task plan.terms
```

预期 `plan` 和 `normalize` 已通过，规划器创建的 `plan.terms` 等待人工复核，消耗 5 点和 2 次角色调用。此时 `run` 返回 2。用同一个 `$state` 继续，先看本次输入、结果、校验及回归文件。

```powershell
$receipt = Join-Path $state 'pool/attempts/plan.terms/1'
Get-Content -Encoding UTF8 -LiteralPath "$receipt/context.tsv", "$receipt/artifact", "$receipt/verdict", "$receipt/regression"
```

确认原文中 `blue` 和 `red` 各出现两次，结果统计一致，两份检查均为 `PASS`，再以实际复核人身份批准。尝试号应取自 `history`，此处用新池的第 1 次尝试。

```powershell
& $cli pool approve --state $state --task plan.terms --attempt 1 --reviewer $env:USERNAME --note '已核对原文，两个颜色词各出现两次'
& $cli pool status --state $state
```

## CLI 速查

通用形式为 `MahoAIScheduler.exe pool <子命令> --state <DIR> [--python <绝对路径>]`。调度器自动在 `DIR` 下创建 `pool/`，后续始终传同一个上层目录。参数名不可重复。

| 子命令及额外参数 | 行为 |
| --- | --- |
| `sync --catalog FILE --policy FILE [--vars FILE]` | 初始化或合并可信目录与策略，不派工 |
| `status` | JSON 输出 `meta`、按任务状态统计的 `counts`、资源租约 `leases` |
| `history --task ID` | JSON 输出事件、历次尝试、文件摘要和人工决策 |
| `publish` | 从数据库重新发布 `board.tsv` |
| `plan` | 预览当前条件下的下一批及选择原因，不执行或提交 |
| `run` | 默认执行 1 批，无可派任务即返回 |
| `watch` | 默认最多 100 批，暂无任务时约每 500 毫秒重查一次 |
| `pause` / `resume` | 请求在批次边界暂停或解除整池暂停，恢复后另行启动 `run` 或 `watch` |
| `approve` / `reject` | 需 `--task ID --attempt N --reviewer NAME --note TEXT`。仅限 `REVIEW`，批准进入 `ACCEPTED`，驳回进入任务级 `PAUSED` |
| `retry` / `rerun` | 需 `--task ID --attempt N --note TEXT`。前者重开 `BLOCKED`、`PAUSED`、`REWORK`、`FAILED`，后者重开 `ACCEPTED` |
| `recover --owner TOKEN --note TEXT` | 经人工确认原调度器和子进程均已停止后，处理遗留批次 |

`plan`、`run`、`watch` 共享以下参数。预览只算一批，等待和长跑参数只对实际执行生效。

| 参数 | 范围与含义 |
| --- | --- |
| `--jobs N` | 1–16，默认 16，与策略并发上限取较小值 |
| `--rounds N` | 1–1000000，限定本次可启动的批次数 |
| `--seconds N` | 1–86400 秒，默认 3600。在批次边界判断，已开批次可能超过该时间 |
| `--idle-seconds N` | 1–86400 秒，默认 30，限定 `watch` 连续无工作的等待时间 |
| `--enable-ai --max-agent-calls N` | 两项同时提供，1–100000 次，默认授权为零。`agent` 和 `planner` 都占用本次及持久调用额度 |

退出码 `0` 表示命令成功或运行已完成，`2` 表示仍有工作、达到边界或需干预，`1` 表示参数、策略、存储等错误。预览成功不保证有可派任务。单项执行出错会记录为任务状态，自动化脚本应在 `run` 或 `watch` 后读取 `status` 和相关 `history`。

## 导入目录和增量同步

`catalog.tsv` 使用 UTF-8，可带 BOM，无表头。列间为实际制表符，空行忽略，字段中不放控制字符。项目为 `project、项目 ID、标题` 三列，目标为 `goal、目标 ID、项目 ID、标题` 四列。以下摘自[示例目录](../Examples/Planning/catalog.tsv)。

```text
project	copy	文案检查
goal	colors	copy	核对短句中的颜色词
task	plan	colors	安排清洗和词频检查	90	planner	2	local	-	Blue  red blue RED	优先清洗原文并创建词频检查任务	sample	v1	auto
task	normalize	colors	统一大小写和空格	30	formatter	1	local	plan	Blue  red blue RED	输出单行小写文本	sample	v1	auto
```

每条 `task` 固定 14 列，缺省内容仍保留分隔符。

| 列 | 字段 | 规则 |
| --- | --- | --- |
| 1–4 | `task`、`id`、`goal`、`title` | 行类型、稳定任务 ID、所属目标、非空标题 |
| 5–7 | `priority`、`role`、`cost` | 0–999，越大越优先。角色须在策略中声明。每次尝试成本 1–1000000 点 |
| 8 | `resources` | 逗号分隔的资源名，每项占一个名额。空或 `-` 表示无 |
| 9 | `needs` | 逗号分隔的依赖任务 ID，空或 `-` 表示无。不得重复、悬空或成环 |
| 10–12 | `evidence`、`next`、`observed` | 证据摘录、下一步或缺口、证据来源或分类 |
| 13 | `version` | 非空输入版本。建议从影响该任务的原始字段和规则计算稳定摘要 |
| 14 | `gate` | `auto` 在校验通过后自动结案，`review` 仍需人工签批。规划器要求 `auto` |

ID 以小写英文字母开头，后续仅允许小写英文字母、数字、点、下划线及连字符，最长 84 字节，末尾不能是点。首段避开 `con`、`prn`、`aux`、`nul`、`com0` 到 `com9` 及 `lpt0` 到 `lpt9`。同一目录中的声明 ID 唯一。池中可有 1–10000 个任务，每个任务字段至多 16384 字节，快照上限 32 MiB。

`sync` 按 ID 合并，省略旧任务不会删除它。任务定义变化、已尝试角色的执行指纹变化会使受影响任务和依赖它们的下游失效，保留尝试号和历史。规划器被重开时撤销原提案的子任务，旧子任务标为 `ARCHIVED`，只允许同一规划器重新提议。目录不能直接覆盖规划子任务。重新同步不会清零已用点数、角色调用和已生成任务数。

## 策略和执行约定

以[规划策略](../Examples/Planning/policy.json)为完整示例。`policy.json` 含 `limits`、`resources` 和非空 `roles`，拒绝重复键和未知配置项。

| `limits` 中的整数 | 默认值 | 允许范围与用途 |
| --- | --- | --- |
| `jobs` | 4 | 1–16，每批最大并发 |
| `points` | 200 | 1–100000000，全池成本上限 |
| `calls` | 0 | 0–100000000，全池角色调用上限 |
| `attempts` | 3 | 1–100，连续失败或返工上限 |
| `noProgress` | 2 | 1–100，连续出现相同失败标记的上限 |
| `backoff` | 2 | 0–3600 秒，首次退避间隔 |
| `maxNew` | 16 | 0–256，全池允许的累计新增规划任务数 |

`resources` 将资源名映射到 1–1000000 的整数容量。例如 `{"cpu":6,"editor":1}` 允许六个占用 `cpu` 的任务并行，同时至多一个任务持有 `editor`。必须为任务列出的每项资源声明容量。资源只在本池内计数。

每个角色定义以下选项。

- `kind` 默认为 `job`，可设为 `agent` 或 `planner`。`timeout` 默认 60 秒，范围 1–86400 秒，分别约束每个命令。`worker` 和 `verify` 必填，须使用不同的调用参数或程序，`regress` 可选。三者均为非空参数数组，首项展开后为现存可执行文件的绝对路径，后续每项是单独参数。
- `inputs` 声明额外的文件依赖，例如模块和测试基准。同步时记录程序、可识别的绝对文件参数和声明文件的 SHA-256。若运行前发现变化，重新核对策略、`sync`，必要时 `resume`。未声明的间接输入需要由导入器重新计算 `version`。
- `git`、`repo`、`revision` 成组使用，分别为 Git 程序绝对路径、仓库绝对路径和 40 或 64 位十六进制提交 ID。调度器创建独立 detached 工作树，无此配置时创建空 `work/`。任务应显式使用 `{work}`，不要假定进程当前目录。工作树不会自动合并或清理。
- `canCreate` 只给规划器配置，列出获准创建的非规划器角色。
- `skills` 给 `agent` 或 `planner` 指定方法文件。对应的 `worker` 须接收 `{context}` 或 `{prompt}`。未声明技能的角色保持原行为。

同步时展开 `{here}` 为策略所在目录，`{python}` 为存储助手所用解释器，`{vars}` 为绑定文件路径。`--vars` 文件采用 UTF-8，每行 `KEY=value`，键由大写字母、数字和下划线组成，不重复。忽略空行和以 `#` 开头的行，值直接使用，不加引号。可用 `{KEY}` 引用。

派工时可用 `{task}`、`{attempt}`、`{dir}`、`{work}`、`{context}`、`{artifact}`、`{verdict}`、`{regression}`。`{prompt}` 会把整个上下文作为一个命令行参数，注意进程参数可见性和操作系统长度限制，优先传 `{context}` 路径。

### 按角色自动加载 Skill

在可信角色中声明名称到文件的映射。下面的 `{TOOLS}` 由本地绑定文件提供绝对目录。

```json
{"skills":{"example-review":"{TOOLS}/Skills/example-review/SKILL.md"}}
```

`sync` 解析路径，要求实际父目录名、键名和文件顶部 `---` 之间的 `name:` 一致。每个角色最多 8 份，每份 UTF-8 入口文件最多 64 KiB，编码后合计最多 512 KiB。不扫描用户目录，不执行文件中的命令，也不自动加载附录。快照和原文件摘要参与角色指纹。文件缺失或内容变化时停止派工，核对后重新同步。同步角色变更可能使已尝试任务和下游失效。需要沿用原回执的项目，应在同步前核对历史版本，给新批次分配独立角色。

调度器把完整正文加入任务上下文。`{prompt}` 直接包含技能行，使用文件接口的 Python 执行器可用 [skills.from_context](skills.py) 解出每份技能的 `content` 和 `sha256`，把正文作为方法说明传给工作者。仅在受信任的本地目录保存快照。方法文件应避免含有凭据、私有路径和原始材料。添加技能不会授予额外权限或模型预算。

### 每次尝试的输入与输出

目录为 `<DIR>/pool/attempts/<任务 ID>/<尝试号>/`。已有目录不会被复用。`context.tsv` 最多 1 MiB，首行为完整任务定义，后续行按列顺序如下。

| 行首 | 后续字段 |
| --- | --- |
| `attempt` | 尝试号、全池批次号、角色指纹 |
| `previous` | 上次进展标记、原因、产物相对路径，有记录时提供 |
| `need` | 上游 ID、尝试号、产物绝对路径、进展标记，每个依赖一行 |
| `candidate` | 同目标候选 ID、标题、状态、优先级、原因、下一步，仅规划器可见 |
| `skill` | 技能名、原始字节的 SHA-256、JSON 字符串编码的完整入口文件。每个声明一行 |

1. `worker` 读取上下文，只写非空 `artifact`，最多 16 MiB。不得代写校验或回归结论。
2. `verify` 读取上下文与产物，只写 `verdict`。若配置了 `regress`，初检为 `PASS` 或 `REVIEW` 时另行执行回归并写 `regression`。
3. 每个命令正常返回 0。两个检查文件均限 64 KiB，使用单行 UTF-8 TSV，依次为状态、非空原因、非空进展标记。例如下行。

```text
PASS	已逐词核对，两项统计与原文一致	counts-v1-ok
```

检查结果有 `PASS`、`REVIEW`、`BLOCKED`、`REWORK`。回归通过保留初检结论，回归不通过采用回归结论，其中回归的 `REVIEW` 按 `REWORK` 处理。`PASS` 依 `gate` 进入 `ACCEPTED` 或 `REVIEW`。普通任务初检主动要求 `REVIEW` 时，即使 `auto` 也须复核。规划器必须明确通过校验，其 `REVIEW` 会转为 `REWORK`。`BLOCKED` 等待补证，`REWORK` 等待重试。启动失败、超时、非零退出、越权改写已生成文件或协议错误会触发 `FAILED`。

检查文件和产物使用独立普通文件，禁止重定向及多重硬链接。调度器在各阶段和整批完成时核对输入输出。后续加载时复查当前 `ACCEPTED` 和 `REVIEW` 的归档文件摘要，缺失或变化会使关联任务及下游失效。`status` 只读已提交状态，不做全量核查。

## 如何选题和处理停滞

依赖未全部 `ACCEPTED` 时任务处于 `BACKLOG`。依赖满足、退避到期后进入 `READY`。每批按下式降序选择，同分按任务 ID 升序，跳过资源、点数或调用授权不足的候选。

```text
得分 = 优先级 + 规划加分 + min(120, 12 × 直接依赖本项的 BACKLOG 数)
     + 2 × min(1500, 就绪后等待批次数) - min(60, 成本点) - 10 × 失败次数
```

调度器将本批任务的 `RUNNING` 状态、尝试号、租约和成本一起提交，提交成功后才启动命令。整批收齐后再派下一批。`FAILED` 和 `REWORK` 按 `min(3600, backoff × 2^min(失败次数−1, 10))` 秒退避。连续同一进展标记达到 `noProgress`，或失败次数达到 `attempts`，该任务进入 `PAUSED`。无标记时用诊断文本比较。标记应表达检查所见的实质变化，避免使用时间戳。处理根因后显式 `retry`。

规划器的 `artifact` 也要独立校验。通过后调度器在副本上处理整份提案，最多 1 MiB、1–128 行。任一行无效都按 `REWORK` 处理，不保留部分修改。

```text
focus	normalize	40	先统一大小写和空格
create	terms	analyst	统计颜色词	Blue  red blue RED	按字母顺序输出词频
```

- `focus` 后依次为同目标的其他任务 ID、0–100 的加分值、1–2048 字节的理由。加分按值设置，同一提案中不能重复指定目标。
- `create` 后依次为局部 ID、允许的角色、标题、证据、下一步。新 ID 为 `父任务.局部ID`，继承目标、优先级、成本，依赖父任务。默认沿用父任务资源并要求人工复核。规划器只能使用已有角色，不得指定新命令或自行放宽校验规则。
- 策略可为规划器声明 `"jobDefaults": {"goalcheck": {"gate": "auto", "resources": "local"}}`。仅限 `canCreate` 内的普通 `job`。资源须预先登记，`gate` 允许 `auto` 或 `review`。模型不能指定这些字段。自动接收仍要求独立校验通过，模型分析角色保持人工复核。

## 多轮目标规划

[goals.py](goals.py) 负责评估、去重和重建历轮进展。[goal_worker.py](goal_worker.py) 在原生任务池内将结构化计划转换成工单，并核对每份回执。项目提供最终目标、验收条件、可用工具和当前观测。可运行[两轮集成测试](../Tests/GoalRun.py)查看接入方式。

1. 项目提供 `id`、`revision`、`project`、`title`、`objective`、`criteria`、`batch` 与 `actions`。每个对象声明版本、名称、优先级、范围及允许的操作。版本应覆盖影响观测的输入。修改验收语义时更新目标版本。
2. 适配器用 `catalog(..., advance=False)` 只读评估。目标达成要求有有效对象、所有必需动作通过、没有未解决的阻塞且项目传入的 `gates` 均满足。可选动作可设 `required: false`。依赖 `after` 可以指定前序通过、阻塞、两者之一（`finished`），或回执中声明的信号。
3. 项目值守进程在上一轮结束后用 `advance=True` 生成规划任务。候选、反馈与当轮上限保存到 `pool/objectives/`。模型只能选择当前允许的对象与动作，按组说明理由。空计划、重复、未知对象或越权动作会整批拒绝。原生提案不得超限。项目可使用 [goal_admission.py](goal_admission.py) 先校验模型给出的完整排序，再按上限截取本轮提案，剩余项留待重新评估。规划任务占用调用额度，生成的本地检查消耗点数与新增工单额度。
4. 本地角色按已核准的父计划运行。独立进程重新计算结果，再逐字节核对。新一轮只读取已提交且摘要相符的回执，按目标、版本、对象、输入版本、动作去重。保留旧回执，重启后只续跑未完成或新解锁的工作。
5. 通过 `status` 区分可规划、在途、预算不足、受阻和达标。队列空时仍需检查 `gates` 和 `unmet`。新检查能力需要在项目适配器中注册。模型不能创建执行程序、变更验收条件或自行追加额度。
6. 需要在空闲时等待新证据的项目可接入 [goal_watch.py](goal_watch.py)，传入只读判定函数与等待时限。它在状态目录公布短期心跳，检测暂停请求和截止时间。工作进程仍由项目入口负责启动。

## 暂停、恢复和故障处理

`status` 中的 `meta.mode` 为 `IDLE`、`RUNNING`、`WAITING`、`EXHAUSTED`、`PAUSED` 或 `COMPLETE`。所有未归档任务均已通过时可进入 `COMPLETE`。先看 `meta.reason`、`counts` 和 `leases`，再查具体尝试。常规维护期间可从另一个终端发出暂停请求。

```powershell
& $cli pool pause --state $state
& $cli pool status --state $state
```

确认 `meta.owner` 已清空后再维护。若修改了输入或脚本，先重新 `sync`。恢复整池不会自动重开已暂停的单项。以下为相互独立的处置示例，按实际状态选用，任务号和尝试号须与当前记录一致。

```powershell
& $cli pool reject --state $state --task plan.terms --attempt 1 --reviewer $env:USERNAME --note '词频与输入不一致，退回核对'
& $cli pool retry --state $state --task plan.terms --attempt 1 --note '已查明重复计数原因，可重试'
& $cli pool rerun --state $state --task normalize --attempt 1 --note '按新基准复测并重算下游'
```

- `WAITING` 时检查缺失证据、依赖、人工复核、退避时间和本次调用授权。`watch` 可以等待这些状态变化，不会自动重新导入目录。
- `EXHAUSTED` 时检查 `spent/limit` 和 `calls/callLimit`。如已批准增加预算，修改策略总上限再 `sync`。新开一轮不会返还已用额度。
- 调度器意外退出且仍有 `meta.owner` 时，**先确认原调度器、工作器、校验器和可能的子进程均已停止**。记录当前令牌，用实际令牌替换示例中的 `batch-7-3`。调度器拒绝过期令牌。

```powershell
& $cli pool recover --state $state --owner 'batch-7-3' --note '已核实原批次进程均已退出，待逐项检查'
& $cli pool status --state $state
```

`recover` 将中断的尝试记为 `INTERRUPTED`，释放租约并暂停全池。逐个核对中断任务的工作目录及外部副作用，确认可安全重做后再 `retry`。已计成本保留，未确认产物不会直接结案。完成处置后可恢复并预览，以下示例仅派发普通 `job`。

```powershell
& $cli pool resume --state $state
& $cli pool plan --state $state
& $cli pool watch --state $state --jobs 4 --rounds 30 --seconds 1800 --idle-seconds 60
```

## 数据位置与边界

- `<DIR>/pool/pool.sqlite3` 是持久状态依据。一个池按单写者使用，提交时通过 SQLite 事务和 `generation` 检测冲突，执行外部程序期间不持有事务。若提交后发布中断，先查 `status`，再用 `pool publish --state <DIR>` 重建看板。
- `board.tsv` 是只读投影。`meta` 行为键、值，省略 `owner`。`task` 行在行首之后依次为任务 ID、项目 ID、目标 ID、标题、状态、优先级、角色、尝试号、资源、依赖、原因、证据、下一步、产物路径、成本、来源分类。`event` 行含序号、UTC、任务 ID、类别、消息，只保留最近 100 条。看板按优先级与加分之和排序，实际选题另计等待时间等因素。
- 调度器按角色尝试计费，无法统计脚本内部实际请求次数、令牌或外部费用。`--enable-ai` 仅控制 `agent` 和 `planner` 的派发。所有角色均以本机权限执行，目录隔离和资源名额不提供系统沙箱。仅加载可信策略、绑定文件和脚本，避免遗留后台进程。
- 人工决策记录姓名、备注、尝试号和时间，姓名由调用者提供。文件摘要用于检测变动，身份认证和目录访问控制由部署方负责。备份前先等待批次结束，连同 `attempts/` 和数据库一起保存。状态目录可能含本机路径、证据及模型输入，应按原数据权限保管。
