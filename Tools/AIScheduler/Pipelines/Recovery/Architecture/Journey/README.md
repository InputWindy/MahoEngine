# Journey 通用试玩与 Web 工单管线

从一个压缩包地址建立独立项目。主 Agent 通过隔离来宾试玩，依据观察梳理系统、生成依赖图、创建首版 Web 工程。施工 Agent 按工单查询包内报告并提交修改。主 Agent 设计验收场景，检查结果，决定接入、打回、补前置或等待更多观察。工作流没有预设游戏、玩法、操作路线、工单目录或起始网页。

## 导入与检查

在引擎工作树根目录运行。默认只导入并选择项目，首次导入保持暂停。

```powershell
$j = 'Tools/AIScheduler/journey.py'
python -B -X utf8 $j './input/bundle.zip'
python -B -X utf8 $j list
python -B -X utf8 $j status
python -B -X utf8 $j check
python -B -X utf8 $j doctor
```

- 支持本地路径、本地 file URI 和 HTTPS 地址，接受 ZIP、TAR、tar.gz、tar.bz2、tar.xz。只保存原始压缩包及其内容，不记录下载 URL。原始包上限 16 GiB，解包上限 32 GiB，单文件上限 8 GiB，最多 10 万项。拒绝路径穿越、链接和大小写冲突。
- 放入一套可直接运行的程序、运行所需数据和 UTF-8 文本静态分析报告。推荐将报告放在 `analysis/` 下。不会运行安装器或从其他工程猜测入口。多个主程序无法区分时，可在包根或共同父目录提供可选的 `journey.json`。以下字段均可省略，路径相对该清单。标题默认使用程序文件名。
- `check` 离线复验原包、展开文件、描述和提示词。另用 `doctor` 检查已有工单归属、调度器、模型程序、技能、浏览器、隔离环境与程序格式。检查均不启动程序或调用模型，无法证明第三方依赖齐全。

```json
{
  "title": "Demo",
  "entry": "app/demo.exe",
  "reports": ["analysis", "notes/observations.md"]
}
```

## 运行与暂停

```powershell
python -B -X utf8 $j resume --max-agent-calls 20
python -B -X utf8 $j pause
python -B -X utf8 $j verify
python -B -X utf8 $j serve
```

- 以上为独立命令。用 `resume` 显式解除暂停并持续运行，另开终端执行 `pause` 请求停止。也可用 `resume "<压缩包地址>" --max-agent-calls 20` 一次完成导入和启动。`watch` 保留已有暂停。预算包含试玩会话和原生派工，本次上限由参数指定，项目累计上限见 [native.json](native.json)。
- `plan` 和 `run` 处理已封存的观察及待办，不启动试玩或解除暂停。需要新增模型调用时传入预算。`verify` 复核已接入版本的试玩来源与浏览器回归，不调用模型。
- 默认操作最近一次成功导入的项目。在命令后加 `--project <至少八位的唯一摘要前缀>` 可指定其他项目。切换默认选择不会停止其他进程。值守和独立 `serve` 共用[本机只读看板](http://127.0.0.1:18775/)，请按看板上的项目摘要确认当前进程。只显示所选项目的来宾帧和已接入版本。预览使用按项目分开的本地浏览器来源。

## 数据与依赖

默认目录为 `Build/AIScheduler/Journey/projects/<压缩包 SHA-256>/`。可用 `JOURNEY_HOME` 更换状态根目录。重复导入相同内容会复验并复用进度。不同字节的包单独建项，不沿用目录外的观察、工单、额度或发布版本。

| 路径 | 内容 |
|---|---|
| `source.archive`、`package/`、`project.json` | 原包、展开内容、相对入口与报告清单 |
| `play/`、`studies/` | 隔离会话与观察快照 |
| `journey.json`、`trees/`、`work/` | 工单图、发布指针、版本和验收记录 |
| `jobs/`、`pool/` | 项目独立的原生任务与回执 |

[提示词及冻结说明](Prompts/README.md) 规定角色分工和组装方式。试玩输入使用冻结的试玩段落。规划时分列静态摘要与实测观察。施工按 `study/` 索引逐窗查询，保留原始行号。目录过大时使用 `study/@catalog` 分页。疑似私密文本、超过一百万字符的单行会被略过。验收仍以 Web 文本工程为目标，预览不直接挂载包内二进制素材。

当前宿主是 Windows，需 Python、已构建的 MahoAIScheduler、已登录的 Codex CLI、Node、Chrome 与 playwright-core。可用 `JOURNEY_SCHEDULER`、`JOURNEY_CODEX`、`JOURNEY_MODEL`、`CHROME_EXE`、`PLAYWRIGHT_CORE` 覆盖默认配置。[原生策略](native.json) 引用共享的游戏逻辑研究技能。浏览器默认查找 `Build/AIScheduler/Tools/node_modules/playwright-core` 或 Node 模块路径。

[离线运行时](guest_image.py) 使用固定版本的 QEMU、Linux、Xvfb 和 Wine32。默认工具目录为 `Build/freeze-linux`，可用 `JOURNEY_LINUX` 指定其他位置。在 Architecture 目录可运行 `python -B -X utf8 -m Journey.guest_image --debs "<离线依赖目录>"` 构建 `Build/JourneyGuest/runtime.cpio`。系统镜像不含项目程序。当前支持尝试启动 Win32 x86、Linux x86 和 x86-64 图形程序。隔离载荷含路径开销最多 4 GiB，虚拟机使用 6 或 10 GiB 内存。大包通过临时只读虚拟盘送入来宾。环境不提供网络、宿主输入或目录共享，不支持 Wine64。运行库、图形、字体、存档和外部服务的兼容性要按项目验证。

## 离线回归

在 Architecture 目录运行。测试使用合成包、临时状态和模拟模型。设置 `JOURNEY_TEST_CHROME=1` 会启用跨项目预览和两包派单集成测试。

```powershell
$env:JOURNEY_TEST_CHROME = '1'
$tests = Get-ChildItem Journey -Filter 'test_*.py' | ForEach-Object { 'Journey.' + $_.BaseName }
python -B -X utf8 -m unittest @tests
node --test Journey/test_browser.cjs
```
