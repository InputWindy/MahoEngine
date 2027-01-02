param([switch]$Probe, [switch]$Launch)
$ErrorActionPreference = 'Stop'

function Find-CodexPackage {
    $pkg = Get-AppxPackage -Name 'OpenAI.Codex' | Sort-Object Version -Descending | Select-Object -First 1
    if (!$pkg) { return }
    $app = (Get-AppxPackageManifest -Package $pkg).Package.Applications.Application |
        Where-Object { $_.Id -eq 'App' } | Select-Object -First 1
    if (!$app.Executable -or !$pkg.InstallLocation -or !$pkg.PackageFamilyName) {
        return @{ incomplete = $true }
    }
    $gui = [IO.Path]::GetFullPath((Join-Path $pkg.InstallLocation $app.Executable))
    $cli = Join-Path $pkg.InstallLocation 'app\resources\codex.exe'
    if (![IO.File]::Exists($gui) -or ![IO.File]::Exists($cli)) { return @{ incomplete = $true } }
    return @{ gui = $gui; cli = $cli; appId = "$($pkg.PackageFamilyName)!App" }
}

function Test-CodexRunning($Package) {
    $session = [Diagnostics.Process]::GetCurrentProcess().SessionId
    $name = [IO.Path]::GetFileNameWithoutExtension($Package.gui)
    foreach ($p in (Get-Process -Name $name -ErrorAction SilentlyContinue)) {
        if ($p.SessionId -eq $session -and $p.Path -eq $Package.gui) { return $true }
    }
    return $false
}

function Start-CodexDesktop($Package) {
    # Start only the interactive app identified by its installed package manifest.
    Start-Process -FilePath (Join-Path $env:SystemRoot 'explorer.exe') -ArgumentList "shell:AppsFolder\$($Package.appId)"
}

function Test-CodexLogin($Package) {
    $info = [Diagnostics.ProcessStartInfo]::new()
    $info.FileName = $Package.cli
    $info.WorkingDirectory = $env:LOCALAPPDATA
    $info.Arguments = 'login status'
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    $info.RedirectStandardOutput = $true
    $info.RedirectStandardError = $true
    # Match the bridge's default desktop profile. Never consume or log account details.
    foreach ($key in @('CODEX_HOME','OPENAI_API_KEY','CODEX_API_KEY')) { $info.EnvironmentVariables.Remove($key) }
    $proc = [Diagnostics.Process]::Start($info)
    try {
        $proc.BeginOutputReadLine()
        $proc.BeginErrorReadLine()
        if (!$proc.WaitForExit(6000)) {
            $proc.Kill()
            throw 'LOGIN_TIMEOUT'
        }
        return ($proc.ExitCode -eq 0)
    } finally { $proc.Dispose() }
}

function Get-CodexState([bool]$StartIfStopped) {
    try {
        $pkg = Find-CodexPackage
        if (!$pkg) { return @{ state = 'Missing' } }
        if ($pkg.incomplete) { return @{ state = 'Incomplete' } }
        if (!(Test-CodexRunning $pkg)) {
            if (!$StartIfStopped) { return @{ state = 'Stopped' } }
            Start-CodexDesktop $pkg
            return @{ state = 'Starting' }
        }
        if (!(Test-CodexLogin $pkg)) { return @{ state = 'Login' } }
        return @{ state = 'Ready'; cli = $pkg.cli }
    } catch { return @{ state = 'Error' } }
}

if ($Probe) { Get-CodexState $Launch.IsPresent }
