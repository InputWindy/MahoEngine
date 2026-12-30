[CmdletBinding()]
param(
    [string] $DependencyCache,
    [string] $ContentRoot,
    [switch] $Offline,
    [switch] $Verify,
    [ValidateRange(1,64)] [int] $Jobs = 6
)
$ErrorActionPreference = 'Stop'
$Root = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../..')).Path
$Build = Join-Path $Root 'Build/ClassicRTS'
$GameDir = Join-Path $Root 'Binaries/Windows/x64/ClassicRTS'
$Game = Join-Path $GameDir 'ClassicRTS.exe'
$Settings = @(
    '-S', $Root, '-B', $Build, '-G', 'Visual Studio 17 2022', '-A', 'x64',
    "-DMAHO_APPLICATION_DIR=$PSScriptRoot", '-DMAHO_CONFIGURATION=Shipping',
    '-DBUILD_TESTING=OFF', '-DMAHO_BUILD_SAMPLES=OFF', '-DMAHO_BUILD_ISLAND_PREVIEW=OFF',
    '-DMAHO_BUILD_ASSET_COMPILER=OFF', '-DMAHO_TEST_EXTERNAL_PROVIDERS=OFF',
    "-DFETCHCONTENT_FULLY_DISCONNECTED=$($Offline.IsPresent)"
)
if ($DependencyCache) {
    $Cache = (Resolve-Path -LiteralPath $DependencyCache).Path.Replace('\','/')
    $Settings += "-DMAHO_DEPS_CACHE_DIR=$Cache"
}
if ($ContentRoot) {
    if (!$Verify) { throw 'Use -ContentRoot with -Verify. The built executable takes --content at runtime.' }
    $ContentRoot = (Resolve-Path -LiteralPath $ContentRoot).Path
    foreach ($File in 'rules.tsv', 'map.tsv', 'Maps/index.tsv', 'atlas.rgba', 'atlas.tsv', 'hit.bin') {
        if (!(Test-Path -LiteralPath (Join-Path $ContentRoot $File) -PathType Leaf)) {
            throw "Incomplete content directory. Missing $File"
        }
    }
}

cmake @Settings
if ($LASTEXITCODE -ne 0) { throw 'Configuration failed' }
cmake --build $Build --config Shipping --target ClassicRTS --parallel $Jobs
if ($LASTEXITCODE -ne 0) { throw 'Build failed' }

function Invoke-ClassicRTSCheck([string] $Name, [string[]] $Flags) {
    $OutputPath = Join-Path $Build "$Name.log"
    $ErrorPath = Join-Path $Build "$Name.err"
    $Process = Start-Process -FilePath $Game -WorkingDirectory $GameDir -PassThru -Wait -WindowStyle Hidden `
        -ArgumentList $Flags -RedirectStandardOutput $OutputPath -RedirectStandardError $ErrorPath
    Get-Content -LiteralPath $OutputPath -Encoding UTF8
    if ($Process.ExitCode -ne 0) {
        Get-Content -LiteralPath $ErrorPath -Encoding UTF8
        throw "$Name failed ($($Process.ExitCode))"
    }
}

if ($Verify) {
    Invoke-ClassicRTSCheck 'quick-start' @('--quick-start')
    if ($ContentRoot) {
        $Content = '"' + $ContentRoot + '"'
        $Screens = '"' + (Join-Path $Build 'Screens') + '"'
        Invoke-ClassicRTSCheck 'match' @('--content', $Content, '--match-test', '--capture', $Screens)
        Invoke-ClassicRTSCheck 'resize' @('--content', $Content, '--resize-test')
    }
}
Write-Output $Game
