
## 可选的 Codex 适配

[policy.codex.json](policy.codex.json) 将规划和词频分析接到本机 Codex CLI。只用本目录的合成短句。模型提示会包含任务上下文，需按本机数据和账户权限使用，执行会联网并可能计费。先在本目录准备只含 `CODEX=可执行文件绝对路径` 的本地变量文件，再用一个独立状态目录预览。下面的命令不发起模型请求。

```powershell
$state = Join-Path $PWD ("../../../Build/maho-model-" + [guid]::NewGuid())
$vars = Join-Path $PWD '../../../Build/model.vars'
"CODEX=$((Get-Command codex.exe).Source)" | Set-Content -Encoding utf8 -LiteralPath $vars
& $tool pool sync --state $state --catalog "$PWD/catalog.tsv" --policy "$PWD/policy.codex.json" --vars $vars
& $tool pool plan --state $state --enable-ai --max-agent-calls 2
```

获得明确调用授权后，使用 `pool run --state $state --rounds 8 --enable-ai --max-agent-calls 2` 才会实际派工。预设总共允许两次模型角色启动和 5 点开销。每项失败即暂停。模型只能按格式建议和提交产物，本机脚本独立核对，词频子任务还需要签批。模型实际服务用量以服务方记录为准。
