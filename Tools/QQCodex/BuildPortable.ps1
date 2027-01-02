#requires -Version 7.0
[CmdletBinding()]
param([Parameter(Mandatory)][string]$OutputPath)

$ErrorActionPreference = 'Stop'
if (-not [IO.Path]::IsPathFullyQualified($OutputPath) -or [IO.Path]::GetExtension($OutputPath) -ne '.zip') {
    throw '请使用 -OutputPath 指定完整的 .zip 输出路径。'
}
$OutputPath = [IO.Path]::GetFullPath($OutputPath)

# Only these files come from the checkout. In particular, local node_modules,
# runtime, vendor, user settings and logs must never become package inputs.
$files = @(
    'Start.cmd', 'Panel.ps1', 'Desktop.ps1', 'Desktop.Tests.ps1', 'README.md',
    'BuildPortable.ps1', 'PrepareRuntime.ps1', 'package.json', 'package-lock.json',
    'bridge.mjs', 'bridge.test.mjs', 'chat.mjs', 'chat.test.mjs',
    'codex.mjs', 'codex.test.mjs', 'commands.mjs', 'commands.test.mjs',
    'desktop.mjs', 'desktop.test.mjs', 'hub.mjs', 'hub.test.mjs',
    'outbox.mjs', 'outbox.test.mjs', 'panel-check.mjs',
    'presentation.mjs', 'presentation.test.mjs', 'qq-media.mjs', 'qq-media.test.mjs',
    'receive-media.mjs', 'receive-media.test.mjs', 'rpc.mjs', 'sdk.test.mjs',
    'smoke.mjs', 'video-preview.mjs', 'video-preview.test.mjs'
)
$temp = [IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetFullPath([IO.Path]::GetTempPath()))
$work = Join-Path $temp ('QQCodex-build-' + [guid]::NewGuid().ToString('N'))
$tool = Join-Path $work 'QQCodex'
$archive = Join-Path $work 'portable.zip'
try {
    [void][IO.Directory]::CreateDirectory($tool)
    foreach ($file in $files) {
        $source = Get-Item -LiteralPath (Join-Path $PSScriptRoot $file) -Force
        if ($source.PSIsContainer -or ($source.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw "只允许打包普通文件 $file"
        }
        [IO.File]::Copy($source.FullName, (Join-Path $tool $file))
    }
    & (Join-Path $tool 'PrepareRuntime.ps1') -Yes -CacheDirectory (Join-Path $temp 'QQCodex-Portable-Downloads')

    # Probe the actual staged executables without reading account information
    # or connecting to Codex or the QQ gateway.
    Push-Location -LiteralPath $tool
    try {
        & '.\runtime\node.exe' --input-type=module --eval "import { QQBot } from '@tencent-connect/qqbot-nodejs'; import ws from 'ws'; if (typeof QQBot !== 'function' || typeof ws !== 'function') process.exit(1)"
        if ($LASTEXITCODE) { throw 'Node.js 或 QQ SDK 自检失败。' }
        & '.\vendor\imageio_ffmpeg\binaries\ffmpeg-win-x86_64-v9.0.2.exe' -version | Out-Null
        if ($LASTEXITCODE) { throw 'FFmpeg 自检失败。' }
    } finally {
        Pop-Location
    }

    [IO.Compression.ZipFile]::CreateFromDirectory($tool, $archive, [IO.Compression.CompressionLevel]::Optimal, $true)
    $hash = (Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash.ToLowerInvariant()
    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($OutputPath))
    [IO.File]::Move($archive, $OutputPath, $true)
    [IO.File]::WriteAllText("$OutputPath.sha256", "$hash  $([IO.Path]::GetFileName($OutputPath))`n")
    Write-Host "已生成 $OutputPath"
    Write-Host "SHA-256  $hash"
} finally {
    if ([IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($work)) -eq $temp -and [IO.Directory]::Exists($work)) {
        Remove-Item -LiteralPath $work -Recurse -Force
    }
}
