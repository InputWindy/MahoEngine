param([switch]$SelfTest, [switch]$AutoConnect, [switch]$Bootstrap)
$ErrorActionPreference = 'Stop'
$localNode = Join-Path $PSScriptRoot 'runtime\node.exe'
if ($Bootstrap) {
    if (![Environment]::Is64BitProcess -or $env:PROCESSOR_ARCHITECTURE -ne 'AMD64') {
        throw '此工具需要 Windows x64 和 64 位 PowerShell。'
    }
    $required = @('runtime\node.exe', 'node_modules\@tencent-connect\qqbot-nodejs\package.json',
        'node_modules\ws\package.json', 'vendor\imageio_ffmpeg\binaries\ffmpeg-win-x86_64-v9.0.2.exe')
    if ($required | Where-Object { ![IO.File]::Exists((Join-Path $PSScriptRoot $_)) }) {
        & (Join-Path $PSScriptRoot 'PrepareRuntime.ps1')
        if ($required | Where-Object { ![IO.File]::Exists((Join-Path $PSScriptRoot $_)) }) {
            throw '依赖未准备好。请使用完整便携包，或重新启动并确认下载。'
        }
    }
    # On machines with only Windows PowerShell keep the console available for its trust prompts.
    if ($PSVersionTable.PSVersion.Major -ge 7) {
        $panel = Start-Process -FilePath (Join-Path $PSHOME 'pwsh.exe') -WindowStyle Hidden -PassThru -ArgumentList @(
            '-NoProfile','-NoLogo','-STA','-File',('"' + $PSCommandPath + '"'),'-AutoConnect')
        if ($panel.WaitForExit(1300) -and $panel.ExitCode -ne 0) { throw '窗口启动失败，请检查 PowerShell 脚本权限。' }
        return
    }
    $AutoConnect = $true
}
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
Add-Type -AssemblyName System.Security
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class QQPanelDisplay {
    [DllImport("user32.dll")] public static extern bool ShowWindowAsync(IntPtr hWnd, int command);
}
'@
if ($PSVersionTable.PSVersion.Major -ge 7) { [void][System.Windows.Forms.Application]::SetHighDpiMode('DpiUnaware') }
[System.Windows.Forms.Application]::EnableVisualStyles()

$base = Join-Path $env:LOCALAPPDATA 'QQCodexPrivate'
$configFile = Join-Path $base 'profile.bin'
$utf8 = [System.Text.UTF8Encoding]::new($false)
$script:worker = $null
$script:pending = $null
$script:resetPair = $false
$script:paired = $false
$script:online = $false
$script:pin = ''
$script:savedPayload = $null
$script:failure = ''
$script:pushState = ''
$script:addressFile = ''
$script:profileAddressFile = ''
$script:loaded = $false
$script:terminal = $false
$script:firstReady = $false
$script:desktopState = ''
$script:desktopExe = ''
$script:probe = $null
$script:connectWhenReady = $false
$script:nextCheck = [datetime]::MaxValue
$script:deadline = [datetime]::MinValue
$script:startUntil = [datetime]::MinValue
$script:blue = '#195aca'
$script:green = '#06754e'
$script:red = '#b53f26'

function Protect-Profile([string]$json) {
    return [System.Security.Cryptography.ProtectedData]::Protect($utf8.GetBytes($json), $null, 'CurrentUser')
}
function Read-Profile([byte[]]$bytes) {
    $plain = [System.Security.Cryptography.ProtectedData]::Unprotect($bytes, $null, 'CurrentUser')
    try { return ($utf8.GetString($plain) | ConvertFrom-Json) }
    finally { [array]::Clear($plain, 0, $plain.Length) }
}
function Write-EncryptedFile([string]$path, [byte[]]$ciphertext) {
    [void][IO.Directory]::CreateDirectory($base)
    $tmp = Join-Path $base ([IO.Path]::GetRandomFileName())
    try {
        [IO.File]::WriteAllBytes($tmp, $ciphertext)
        if ([IO.File]::Exists($path)) { [IO.File]::Replace($tmp, $path, [NullString]::Value) }
        else { [IO.File]::Move($tmp, $path) }
    } finally { if ([IO.File]::Exists($tmp)) { [IO.File]::Delete($tmp) } }
}
function Save-Profile {
    if ($null -eq $script:savedPayload) { return }
    Write-EncryptedFile $configFile $script:savedPayload
    $script:profileAddressFile = $script:addressFile
    $script:savedPayload = $null
}
function Get-AddressPath([string]$id, [bool]$testMode) {
    if ($id -notmatch '^[0-9]{4,18}$') { return '' }
    $tag = if ($testMode) { 'test' } else { 'live' }
    return (Join-Path $base "$id-$tag.address.bin")
}
function Read-Address([string]$path) {
    if ([IO.File]::Exists($path)) {
        try {
            $data = Read-Profile ([IO.File]::ReadAllBytes($path))
            if ($data.address -cmatch '^[A-Za-z0-9_-]{1,160}$') { return [string]$data.address }
        } catch { } # A fresh authenticated private message can restore the address.
    }
    return ''
}
function Remove-LocalProfile {
    foreach ($path in @($configFile, $script:profileAddressFile, (Get-AddressPath $appId.Text.Trim() $sandbox.Checked))) {
        if ($path -and [IO.File]::Exists($path)) { [IO.File]::Delete($path) }
    }
    $script:profileAddressFile = ''
    $script:loaded = $false
}
function Set-ForegroundColor($control, $color) { $control.ForeColor = [Drawing.ColorTranslator]::FromHtml($color) }
function Set-FillColor($control, $color) { $control.BackColor = [Drawing.ColorTranslator]::FromHtml($color) }
function New-Widget($kind,$x,$y,$w,$h,$text,$size=10,$weight='Regular') {
    $c = New-Object ("System.Windows.Forms." + $kind)
    $c.Location = [Drawing.Point]::new($x,$y)
    $c.Size = [Drawing.Size]::new($w,$h)
    $c.Font = [Drawing.Font]::new('Microsoft YaHei UI',$size,[Drawing.FontStyle]$weight)
    $c.Text = $text
    Set-ForegroundColor $c '#162a42'
    if ($kind -eq 'Button') {
        $c.FlatStyle = 'Flat'
        $c.FlatAppearance.BorderSize = 0
        $c.Cursor = [Windows.Forms.Cursors]::Hand
        Set-FillColor $c '#e9f0fa'
    }
    $form.Controls.Add($c)
    return $c
}

$form = [Windows.Forms.Form]::new()
$form.ClientSize = [Drawing.Size]::new(534,603)
$form.StartPosition = 'CenterScreen'
$form.FormBorderStyle = 'FixedSingle'
$form.MaximizeBox = $false
$form.BackColor = [Drawing.Color]::White
$form.AutoScaleMode = 'None'
$form.Icon = [Drawing.SystemIcons]::Application
$heading = New-Widget Label 24 16 315 40 'QQ  ×  Codex' 19 Bold
$link = New-Widget LinkLabel 347 28 165 26 '查看 QQ 机器人资料 ↗' 10
$link.LinkColor = [Drawing.ColorTranslator]::FromHtml($blue)
$link.Add_LinkClicked({Start-Process 'https://q.qq.com/qqbot/openclaw/index.html'})
$sub = New-Widget Label 26 60 500 26 'Maho 开发工具    /    在自己的 QQ 私聊中收发会话回复和附件' 10
Set-ForegroundColor $sub '#526477'
$desktop = New-Widget Label 26 91 361 25 '正在检测 Codex…' 10 Bold
$hint = New-Widget Label 26 118 482 38 '' 9
Set-ForegroundColor $hint '#526477'
$recheck = New-Widget Button 388 88 116 30 '重新检测' 9
$install = New-Widget LinkLabel 260 94 118 22 '下载安装 ↗' 9
$install.LinkColor = [Drawing.ColorTranslator]::FromHtml($blue)
$install.Visible = $false
$labelId = New-Widget Label 26 178 108 28 'AppID' 11 Bold
$appId = New-Widget TextBox 141 174 363 34 '' 12
$appId.MaxLength = 18
$labelSecret = New-Widget Label 26 227 115 28 'AppSecret' 11 Bold
$secret = New-Widget TextBox 141 223 363 34 '' 12
$secret.UseSystemPasswordChar = $true
$secret.MaxLength = 256
$remember = New-Widget CheckBox 28 270 310 27 '加密保存凭据，下次启动自动连接' 10
$remember.Checked = $true
$sandbox = New-Widget CheckBox 347 270 160 27 '使用 QQ 沙箱' 10
$connect = New-Widget Button 28 314 221 43 '连接机器人' 11 Bold
$connect.Enabled = $false
Set-FillColor $connect $blue
Set-ForegroundColor $connect '#ffffff'
$reset = New-Widget Button 259 314 116 43 '重新配对' 10
$forget = New-Widget Button 385 314 119 43 '忘记凭据' 10
$banner = New-Widget Label 28 384 480 30 '' 12 Bold
$detail = New-Widget Label 28 425 478 55 '' 10
$pair = New-Widget TextBox 28 484 475 34 '' 15 Bold
$pair.ReadOnly = $true
$pair.TextAlign = 'Center'
$pair.BorderStyle = 'None'
Set-ForegroundColor $pair $blue
Set-FillColor $pair '#edf4ff'
$pair.Visible = $false
$foot = New-Widget Label 28 535 482 60 "请勿分享 AppSecret。关闭窗口即断开连接，最小化可继续运行。`r`n在 QQ 发送 /会话 查看对话，发送 /帮助 查看更多指令。" 9
Set-ForegroundColor $foot '#536579'
$form.AcceptButton = $connect
$timer = [Windows.Forms.Timer]::new()
$timer.Interval = 200
$probeTimer = [Windows.Forms.Timer]::new()
$probeTimer.Interval = 200

function Show-Stage($title,$message,$color = '#195aca') {
    $form.Text = "QQ × Codex  |  $title"
    $banner.Text = $title
    Set-ForegroundColor $banner $color
    $detail.Text = $message
    $pair.Visible = $false
}
function Show-Ready {
    if (!$script:online) { return }
    if ($script:paired) {
        if ($script:failure) { Show-Stage '已连接 · 需要检查' $script:failure $red }
        else {
            switch ($script:pushState) {
                'needAddress' { Show-Stage '已绑定 · 等待激活推送' '请用已绑定的 QQ 私聊机器人，发送 /会话 确认推送地址。' }
                'pushReady' { Show-Stage '已绑定 · 主动推送已开启' '正在等待本机各会话的新回复。请保持电脑联网且不休眠。' $green }
                'pushSent' { Show-Stage '已绑定 · 已主动推送' '最近一条推送已发送到 QQ。新的回复仍会自动推送。' $green }
                'pushFailed' { Show-Stage '已绑定 · 主动推送失败' '请在 QQ 私聊机器人发送 /未读，并检查 QQ 是否允许机器人主动发消息。' $red }
                'pushPaused' { Show-Stage '已绑定 · 主动推送已暂停' '可继续在 QQ 私聊机器人，发送 /帮助 查看推送指令。' }
                'threadError' { Show-Stage '已绑定 · Codex 会话连接异常' '请检查本机 Codex 登录及运行状态，稍后在 QQ 发送 /会话 重试。' $red }
                default { Show-Stage '已绑定 · 可以聊天' '在 QQ 私聊机器人，发送 /会话 查看本机 Codex 对话。' $green }
            }
        }
    } elseif ($script:pin) {
        Show-Stage '已连接 · 等待你配对' '请用自己的 QQ 私聊机器人，发送下方整行文字。配对码每 5 分钟更新，请勿转发。' $green
        $pair.Text = '绑定 ' + $script:pin
        $pair.Visible = $true
    } else { Show-Stage '已连接' '正在检查本机配对记录。' $green }
}
function Set-Editing([bool]$enabled) {
    foreach ($control in @($appId,$secret,$remember,$sandbox,$reset,$forget)) { $control.Enabled = $enabled }
    $connect.Text = if ($enabled) {'连接机器人'} else {'断开连接'}
}
function Stop-Bridge {
    $timer.Stop()
    if ($null -ne $script:worker) {
        $proc = $script:worker
        try {
            if (!$proc.HasExited) {
                $proc.StandardInput.Close()
                if (!$proc.WaitForExit(2000)) { $proc.Kill() }
            }
        } catch {}
        $proc.Dispose()
        $script:worker = $null
    }
    $script:pending = $null
    $script:pin = ''
    $pair.Text = ''
    $script:savedPayload = $null
    $script:online = $false
    $script:paired = $false
    $script:firstReady = $false
    $script:failure = ''
    $script:pushState = ''
    $script:addressFile = ''
    Set-Editing $true
}
function Get-BridgeNode {
    if (![IO.File]::Exists($localNode)) {
        return (Get-Command node.exe -CommandType Application | Select-Object -First 1).Source
    }
    # Some managed development trees limit child writes to the checkout.
    # Prefer a machine installation only if it is byte-for-byte the same build.
    $machineNode = Join-Path $env:ProgramFiles 'nodejs\node.exe'
    if ([IO.File]::Exists($machineNode)) {
        try {
            if ((Get-FileHash -LiteralPath $machineNode).Hash -eq (Get-FileHash -LiteralPath $localNode).Hash) {
                return $machineNode
            }
        } catch {}
    }
    return $localNode
}
function Start-Bridge {
    $id = $appId.Text.Trim()
    $value = $secret.Text.Trim()
    if ($id -notmatch '^[0-9]{4,18}$' -or $value -notmatch '^[!-~]{8,256}$') {
        Show-Stage '请核对两项凭据' '请填机器人 AppID 和 AppSecret，勿填个人 QQ 号、密码、Token 或验证码。' $red
        return
    }
    $script:terminal = $false
    $profileData = @{appId=$id;appSecret=$value;sandbox=$sandbox.Checked}
    $script:addressFile = Get-AddressPath $id $sandbox.Checked
    if ($script:resetPair -and [IO.File]::Exists($script:addressFile)) { [IO.File]::Delete($script:addressFile) }
    if ($remember.Checked) {
        $script:savedPayload = [byte[]](Protect-Profile ($profileData | ConvertTo-Json -Compress))
        $profileData.address = Read-Address $script:addressFile
    } else {
        Remove-LocalProfile
        $profileData.address = ''
    }
    $profileData.reset = $script:resetPair
    $node = Get-BridgeNode
    $psInfo = [Diagnostics.ProcessStartInfo]::new()
    $psInfo.FileName = $node
    $psInfo.WorkingDirectory = $PSScriptRoot
    $psInfo.Arguments = if ($SelfTest) { 'panel-check.mjs' } else { 'bridge.mjs' }
    $psInfo.UseShellExecute = $false
    $psInfo.CreateNoWindow = $true
    $psInfo.RedirectStandardInput = $true
    $psInfo.RedirectStandardOutput = $true
    $psInfo.RedirectStandardError = $true
    foreach ($key in @('NODE_OPTIONS','NODE_PATH','NODE_DEBUG','NODE_TLS_REJECT_UNAUTHORIZED','NODE_REDIRECT_WARNINGS','SSLKEYLOGFILE')) {
        $psInfo.EnvironmentVariables.Remove($key)
    }
    $psInfo.EnvironmentVariables['QQ_CODEX_EXE'] = $script:desktopExe
    $script:worker = [Diagnostics.Process]::Start($psInfo)
    $script:worker.BeginErrorReadLine()
    $script:pending = $script:worker.StandardOutput.ReadLineAsync()
    $script:worker.StandardInput.WriteLine(($profileData | ConvertTo-Json -Compress))
    $script:worker.StandardInput.Flush()
    $script:resetPair = $false
    Set-Editing $false
    Show-Stage '正在连接 QQ' '正在向腾讯验证机器人凭据，请稍候。'
    $timer.Start()
}
function Handle-Update([string]$eventLine) {
    if ($eventLine.StartsWith('address ')) {
        if ($remember.Checked -and $script:paired -and $script:addressFile -and $eventLine -cmatch '^address ([A-Za-z0-9_-]{1,160})$') {
            try {
                $payload = @{address=$Matches[1]} | ConvertTo-Json -Compress
                Write-EncryptedFile $script:addressFile ([byte[]](Protect-Profile $payload))
            } catch { $foot.Text = '推送地址保存失败。下次启动后需要再次私聊机器人。' }
        }
        return
    }
    if ($eventLine -in @('pushReady','pushSent','pushFailed','pushPaused','needAddress','threadError')) {
        $script:pushState = $eventLine
        $script:failure = ''
        Show-Ready
        return
    }
    if ($eventLine -match '^pin ([0-9]{8})$') {
        $script:pin = $Matches[1]
        Show-Ready
        return
    }
    switch ($eventLine) {
        'online' {
            $script:online = $true
            if (!$script:firstReady) {
                $script:firstReady = $true
                try { Save-Profile } catch { $foot.Text = '加密保存失败。当前连接不受影响，下次启动需要重新输入凭据。' }
            }
            Show-Ready
        }
        'paired' { $script:paired = $true; $script:pin = ''; $pair.Text = ''; Show-Ready }
        'busy' { $script:failure = ''; Show-Stage '已绑定 · 正在回答' '可在 QQ 发送 /停止 取消本次回答。' $green }
        'sent' { $script:failure = ''; Show-Ready }
        'idle' { Show-Ready }
        'replyError' { $script:failure = 'QQ 回复未送达。请检查机器人单聊权限和网络，稍后重新发送。'; Show-Ready }
        'inputError' { $script:failure = '消息过长或独立私聊队列已满。请稍后重新发送，每条不超过 4000 字。'; Show-Ready }
        'mediaError' { $script:failure = '附件接收失败。请检查网络与文件格式，图片最多 20 MiB，视频最多 100 MiB。'; Show-Ready }
        'askError' { $script:failure = 'Codex 本次未能回答，请检查登录状态、额度和网络。'; Show-Ready }
        'reconnecting' { $script:online = $false; Show-Stage '正在重连' 'QQ 网关已断开，正在自动重连。' }
        'gatewayError' { Show-Stage 'QQ 网关异常' '请检查网络、开放平台的单聊权限及 IP 配置，等待自动重试。' $red }
        default {
            $reason = switch ($eventLine) {
                'authError' { '腾讯未接受凭据。请检查 AppID 和 AppSecret 是否属于同一个机器人。' }
                'cliMissing' { '未找到 Codex CLI，请检查当前 Windows 账户的安装位置。' }
                'configError' { '请检查机器人 AppID 和 AppSecret。' }
                'networkError' { '请检查网络能否访问 QQ 开放平台。必要时检查 IP 白名单。' }
                'saveError' { '无法读写配对记录。请检查本机用户目录权限，或将便携包解压到可写的普通目录。' }
                'sandboxOnly' { '机器人未上线或仅可在沙箱使用。请配置测试账号后勾选“使用 QQ 沙箱”再连接。' }
                'disabled' { '机器人不可用，请在 QQ 开放平台检查账号状态。' }
                'offline' { 'QQ 连接已断开。请重新连接。' }
                default { '连接进程已退出，请检查机器人配置和 Node.js 安装。' }
            }
            $script:terminal = $true
            Stop-Bridge
            Show-Stage '未连接' $reason $red
        }
    }
}

$timer.Add_Tick({
    try {
        while ($null -ne $script:pending -and $script:pending.IsCompleted) {
            $eventLine = $script:pending.GetAwaiter().GetResult()
            if ($null -eq $eventLine) { Handle-Update 'exit'; break }
            $script:pending = $script:worker.StandardOutput.ReadLineAsync()
            Handle-Update $eventLine
        }
    } catch {
        Stop-Bridge
        Show-Stage '连接中断' '本地程序异常退出，请重新连接。' $red
    }
})
function Complete-DesktopCheck($result) {
    $script:desktopState = $result.state
    $script:desktopExe = ''
    $script:nextCheck = [datetime]::MaxValue
    $install.Visible = $result.state -in @('Missing','Incomplete')
    $recheck.Enabled = $true
    $connect.Enabled = $null -ne $script:worker
    $now = [datetime]::Now
    Set-ForegroundColor $desktop $blue
    switch ($result.state) {
        'Ready' {
            $script:desktopExe = $result.cli
            $desktop.Text = 'Codex 已启动 · 已检测到本机登录'
            $hint.Text = '将使用当前桌面账号。只有已配对的 QQ 可以发消息到会话。'
            Set-ForegroundColor $desktop $green
            $connect.Enabled = $true
            if ($script:connectWhenReady -and !$script:worker) {
                $script:connectWhenReady = $false
                try { Start-Bridge } catch {
                    Stop-Bridge
                    Show-Stage '启动失败' '请检查工具目录是否完整，以及本机配置目录的读写权限。' $red
                }
            }
        }
        'Missing' {
            $desktop.Text = '尚未安装 Codex'
            $hint.Text = '安装 Windows 桌面版并登录后，点击“重新检测”。可先填写机器人资料。'
        }
        'Incomplete' {
            $desktop.Text = 'Codex 安装不完整'
            $hint.Text = '请更新或修复 Windows 桌面版，再点击“重新检测”。'
        }
        'Starting' {
            $desktop.Text = '正在启动 Codex…'
            $hint.Text = '稍后会自动检查登录状态。可以先填写机器人资料。'
            $script:startUntil = $now.AddSeconds(35)
            $script:nextCheck = $now.AddSeconds(2)
        }
        'Stopped' {
            if ($now -lt $script:startUntil) {
                $desktop.Text = '正在等待 Codex 启动…'
                $hint.Text = '正在等待桌面程序就绪，不会重复打开窗口。'
                $script:nextCheck = $now.AddSeconds(2)
            } else {
                $desktop.Text = 'Codex 尚未启动'
                $hint.Text = '请打开 Codex 桌面端，或点击“重新检测”重试启动。'
            }
        }
        'Login' {
            $desktop.Text = 'Codex 已启动 · 等待登录'
            $hint.Text = '请在桌面应用中登录。可先填写机器人资料，登录后点击“重新检测”。'
            if ($now -lt $script:deadline) { $script:nextCheck = $now.AddSeconds(5) }
        }
        default {
            $desktop.Text = '无法确认 Codex 状态'
            $hint.Text = '请检查桌面版能否正常打开、登录，再点击“重新检测”。'
            Set-ForegroundColor $desktop $red
        }
    }
    if ($script:nextCheck -eq [datetime]::MaxValue) { $probeTimer.Stop() }
}
function Stop-DesktopCheck {
    $probeTimer.Stop()
    if ($script:probe) {
        $script:probe.Dispose()
        $script:probe = $null
        $script:job = $null
    }
}
function Start-DesktopCheck([bool]$launch) {
    if ($script:probe) { return }
    if ($launch) {
        $script:deadline = [datetime]::Now.AddMinutes(10)
        $script:startUntil = [datetime]::MinValue
        $desktop.Text = '正在检测 Codex…'
        $hint.Text = '检查本机的桌面程序和登录状态。'
        Set-ForegroundColor $desktop $blue
        $install.Visible = $false
    }
    $recheck.Enabled = $false
    $connect.Enabled = $null -ne $script:worker
    try {
        $script:probe = [PowerShell]::Create()
        [void]$script:probe.AddCommand((Join-Path $PSScriptRoot 'Desktop.ps1')).AddParameter('Probe').AddParameter('Launch',$launch)
        $script:job = $script:probe.BeginInvoke()
        $probeTimer.Start()
    } catch {
        Stop-DesktopCheck
        Complete-DesktopCheck @{ state = 'Error' }
    }
}
$probeTimer.Add_Tick({
    if (!$script:probe) {
        if ([datetime]::Now -ge $script:nextCheck) { Start-DesktopCheck $false }
        return
    }
    if (!$script:job.IsCompleted) { return }
    try {
        $items = $script:probe.EndInvoke($script:job)
        if ($items.Count -ne 1 -or !$items[0].state) { throw 'PROBE' }
        $result = $items[0]
    } catch { $result = @{ state = 'Error' } }
    finally { Stop-DesktopCheck }
    Complete-DesktopCheck $result
    if ($script:nextCheck -ne [datetime]::MaxValue) { $probeTimer.Start() }
})
$recheck.Add_Click({ Start-DesktopCheck $true })
$install.Add_LinkClicked({
    Start-Process 'https://developers.openai.com/codex/app/windows/'
})
$cancelAuto = { $script:connectWhenReady = $false }
$appId.Add_TextChanged($cancelAuto)
$secret.Add_TextChanged($cancelAuto)
$remember.Add_CheckedChanged($cancelAuto)
$sandbox.Add_CheckedChanged($cancelAuto)
$connect.Add_Click({
    if ($null -ne $script:worker) {
        $script:connectWhenReady = $false
        Stop-Bridge
        $connect.Enabled = !$script:probe -and $script:desktopState -eq 'Ready'
        Show-Stage '已断开' '再次点击“连接机器人”即可继续使用。配对关系保留。'
    } else {
        $script:connectWhenReady = $true
        Start-DesktopCheck $true
    }
})
$reset.Add_Click({
    $confirm = [Windows.Forms.MessageBox]::Show($form,'下次连接时解除这个机器人的原账号绑定，并显示新的配对码。继续吗？','重新配对','YesNo','Question')
    if ($confirm -eq 'Yes') {
        $script:connectWhenReady = $false
        $script:resetPair = $true
        Show-Stage '准备重新配对' '核对 AppID 后点击“连接机器人”，用你的 QQ 发送新的配对码。'
    }
})
$forget.Add_Click({
    $confirm = [Windows.Forms.MessageBox]::Show($form,'删除本机保存的机器人凭据和推送地址，并清空输入框？配对关系将保留。','忘记凭据','YesNo','Question')
    if ($confirm -eq 'Yes') {
        try {
            Remove-LocalProfile
            $secret.Clear()
            $appId.Clear()
            $script:resetPair = $false
            Show-Stage '凭据已清除' '如需连接，请重新输入。'
        } catch { Show-Stage '删除失败' '请检查本地配置目录权限。' $red }
    }
})
$form.Add_FormClosing({ Stop-DesktopCheck; Stop-Bridge })
Show-Stage '等待配置' '在 QQ 开放平台打开已创建的机器人，复制 AppID 和 AppSecret 到上方，然后点击“连接机器人”。'

if ($SelfTest) {
    $dummy = '{"appId":"1234567","appSecret":"test-material"}'
    if ((Read-Profile ([byte[]](Protect-Profile $dummy))).appId -ne '1234567') { throw 'DPAPI' }
    $base = Join-Path ([IO.Path]::GetTempPath()) ([IO.Path]::GetRandomFileName())
    $configFile = Join-Path $base 'test.bin'
    $appId.Text = '1234567'
    $secret.Text = 'test-material'
    $script:connectWhenReady = $true
    foreach ($state in @('Missing','Incomplete','Starting','Stopped','Login','Error')) {
        Complete-DesktopCheck @{ state = $state }
        if ($script:worker -or $connect.Enabled) { throw "Premature connection on $state" }
    }
    $appId.Text = '12345678'
    if ($script:connectWhenReady) { throw 'Editing must cancel automatic connection' }
    $appId.Text = '1234567'
    Complete-DesktopCheck @{ state = 'Ready'; cli = 'codex.exe' }
    if ($script:worker -or !$connect.Enabled) { throw 'Unexpected first-run connection' }
    $script:connectWhenReady = $true
    Complete-DesktopCheck @{ state = 'Ready'; cli = 'codex.exe' }
    if ($script:connectWhenReady -or !$script:worker) { throw 'Automatic connection' }
    $until = [datetime]::Now.AddSeconds(5)
    while (!$script:pin -and [datetime]::Now -lt $until) {
        [Windows.Forms.Application]::DoEvents()
        Start-Sleep -Milliseconds 20
    }
    if ($pair.Text -ne '绑定 12345678') { throw 'PIN' }
    if ((Read-Profile ([IO.File]::ReadAllBytes($configFile))).appId -ne '1234567') { throw 'Persistence' }
    Write-EncryptedFile $configFile ([byte[]](Protect-Profile $dummy))
    if ((Read-Profile ([IO.File]::ReadAllBytes($configFile))).appSecret -ne 'test-material') { throw 'Replace profile' }
    Handle-Update 'address simulated-unpaired'
    if ([IO.File]::Exists($script:addressFile)) { throw 'Address before pairing' }
    Handle-Update 'paired'
    if (!$script:paired -or $pair.Text) { throw 'Pair failed' }
    Handle-Update 'address simulated-owner'
    if ((Read-Address $script:addressFile) -ne 'simulated-owner') { throw 'Address round trip' }
    if ((Read-Address (Get-AddressPath '1234567' $true)) -or (Read-Address (Get-AddressPath '7654321' $false))) { throw 'Scope' }
    if ((Read-Profile ([IO.File]::ReadAllBytes($configFile))).address) { throw 'Stored with credentials' }
    foreach ($status in @('pushReady','pushSent','pushFailed','pushPaused','needAddress','threadError')) {
        Handle-Update $status
        $previous = $form.Text
        Handle-Update 'busy'
        Handle-Update 'idle'
        Handle-Update 'sent'
        if ($previous -ne $form.Text -or $script:pushState -ne $status) { throw 'Push status' }
    }
    Stop-Bridge
    Start-Bridge
    $until = [datetime]::Now.AddSeconds(5)
    while ($script:pushState -ne 'pushReady' -and [datetime]::Now -lt $until) {
        [Windows.Forms.Application]::DoEvents()
        Start-Sleep -Milliseconds 20
    }
    if ($script:pushState -ne 'pushReady') { throw 'Saved address reuse' }
    Stop-Bridge
    $script:resetPair = $true
    Start-Bridge
    if ([IO.File]::Exists($script:addressFile)) { throw 'Reset did not clear address' }
    Stop-Bridge
    $remember.Checked = $false
    Start-Bridge
    Handle-Update 'paired'
    Handle-Update 'address simulated-owner'
    if ([IO.File]::Exists($script:addressFile) -or [IO.File]::Exists($configFile)) { throw 'Opt out' }
    Stop-Bridge
    [IO.Directory]::Delete($base)
    $form.Dispose()
    Write-Output 'Local UI and DPAPI OK'
    exit 0
}

$mutex = [Threading.Mutex]::new($false,'Local\QQCodexPrivate_1')
try { $obtained = $mutex.WaitOne(0) } catch [Threading.AbandonedMutexException] { $obtained = $true }
if (!$obtained) {
    [void][Windows.Forms.MessageBox]::Show('程序已在运行。请从任务栏打开 QQ × Codex。','QQ × Codex')
    exit
}
try {
    if ([IO.File]::Exists($configFile)) {
        try {
            $cfg = Read-Profile ([IO.File]::ReadAllBytes($configFile))
            $appId.Text = $cfg.appId
            $secret.Text = $cfg.appSecret
            $sandbox.Checked = [bool]$cfg.sandbox
            $script:profileAddressFile = Get-AddressPath $appId.Text.Trim() $sandbox.Checked
            $script:loaded = $true
            $cfg = $null
            if ($AutoConnect) { Show-Stage '已载入本机凭据' '确认 Codex 就绪后将自动连接。修改任一配置可取消本次自动连接。' }
            else { Show-Stage '已载入本机凭据' '点击“连接机器人”即可继续使用。' }
        } catch { Show-Stage '凭据载入失败' '请重新输入机器人凭据。' $red }
    }
    $form.Add_Shown({
        [void][QQPanelDisplay]::ShowWindowAsync($form.Handle,5)
        $form.Activate()
        [void]$appId.Focus()
        $script:connectWhenReady = $AutoConnect -and $script:loaded
        Start-DesktopCheck $true
    })
    [void]$form.ShowDialog()
} finally {
    Stop-DesktopCheck
    $probeTimer.Dispose()
    Stop-Bridge
    $timer.Dispose()
    $form.Dispose()
    $mutex.ReleaseMutex()
    $mutex.Dispose()
}
