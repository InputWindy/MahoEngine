param([switch]$Local)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'Desktop.ps1')

if ($Local) {
    $result = Get-CodexState $false
    Write-Output ('Local desktop check: ' + $result.state)
    if ($result.state -ne 'Ready' -or ![IO.File]::Exists($result.cli)) { throw 'Desktop not ready' }
}

# Everything below uses simulated packages and processes. No application is opened.
function Assert-State($Expected, [bool]$Launch = $true) {
    $result = Get-CodexState $Launch
    if ($result.state -ne $Expected) { throw "Expected $Expected but got $($result.state)" }
    if (($Expected -eq 'Ready') -ne [bool]$result.cli) { throw 'Unexpected CLI handoff' }
}
function Get-AppxPackage { param($Name) if ($Name -eq 'OpenAI.Codex') { $script:installed } }
function Get-AppxPackageManifest {
    param($Package)
    @{ Package = @{ Applications = @{ Application = @(
        @{ Id = 'Other'; Executable = 'app/resources/codex.exe' }
        @{ Id = 'App'; Executable = $script:gui }
    ) } } }
}
function Get-Process { param($Name) $script:running }
function Start-Process {
    param($FilePath, $ArgumentList)
    if ($FilePath -ne (Join-Path $env:SystemRoot 'explorer.exe') -or $ArgumentList -ne 'shell:AppsFolder\OpenAI.Codex_Test!App') {
        throw 'Unexpected app launch'
    }
    $script:starts++
}
function Test-CodexLogin($Package) {
    if ($script:login -is [string]) { throw 'Timeout' }
    return $script:login
}

$starts = 0
$installed = $null
$login = $false
$running = @()
$gui = 'app/ChatGPT.exe'
$session = [Diagnostics.Process]::GetCurrentProcess().SessionId
$root = Join-Path ([IO.Path]::GetTempPath()) ('QQCodex 测试 ' + [guid]::NewGuid().ToString('N'))
try {
    Assert-State Missing
    $installed = @{ InstallLocation = $root; PackageFamilyName = 'OpenAI.Codex_Test' }
    Assert-State Incomplete
    [void][IO.Directory]::CreateDirectory((Join-Path $root 'app/resources'))
    $cli = Join-Path $root 'app/resources/codex.exe'
    [IO.File]::WriteAllText($cli, '')
    [IO.File]::WriteAllText((Join-Path $root $gui), '')
    $running = @(@{ Path = $cli; SessionId = $session }, @{ Path = (Join-Path $root $gui); SessionId = $session + 1 })
    Assert-State Stopped $false
    if ($starts) { throw 'Unexpected launch during status check' }
    Assert-State Starting
    Assert-State Stopped $false
    $running += @{ Path = (Join-Path $root $gui); SessionId = $session }
    Assert-State Login
    $login = 'Timeout'
    Assert-State Error
    $login = $true
    Assert-State Ready
    $gui = 'app/Codex.exe'
    [IO.File]::WriteAllText((Join-Path $root $gui), '')
    Assert-State Stopped $false
    $running += @{ Path = (Join-Path $root $gui); SessionId = $session }
    Assert-State Ready
    if ($starts -ne 1) { throw 'Desktop should start exactly once' }
    Write-Output 'Desktop detection, launch, login and retry OK'
} finally {
    if ([IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($root)) -eq [IO.Path]::GetTempPath().TrimEnd('\') -and
        [IO.Path]::GetFileName($root) -match '^QQCodex 测试 [a-f0-9]{32}$' -and [IO.Directory]::Exists($root)) {
        Remove-Item -LiteralPath $root -Recurse -Force
    }
}
