#requires -Version 5.1
[CmdletBinding()]
param(
    [switch]$Yes,
    # Only BuildPortable uses a persistent cache, outside the staging directory.
    [string]$CacheDirectory
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
if (-not [Environment]::Is64BitOperatingSystem -or $env:OS -ne 'Windows_NT') {
    throw '此运行包仅支持 Windows x64。'
}
$tar = Join-Path $env:SystemRoot 'System32\tar.exe'
if (-not [IO.File]::Exists($tar)) { throw '找不到 Windows 自带的 tar.exe，请改用已包含运行环境的离线包。' }
if (-not $Yes) {
    Write-Host '首次使用需要从 Node.js、npm、PyPI 和 FFmpeg 的 GitHub 仓库下载约 73 MiB。'
    Write-Host '将校验并安装 Node.js、QQ SDK、ws 和 FFmpeg 到以下目录，不修改系统 PATH。'
    Write-Host $PSScriptRoot
    if ((Read-Host '继续安装或修复本工具的运行环境？[y/N]') -notin 'y','yes') {
        Write-Host '已取消安装。'
        exit 1
    }
}

# Windows PowerShell cannot parse the empty package name in npm lockfiles
# with ConvertFrom-Json. Use its built-in .NET JSON reader instead.
$lockText = [IO.File]::ReadAllText((Join-Path $PSScriptRoot 'package-lock.json'))
if ($PSVersionTable.PSVersion.Major -lt 6) {
    Add-Type -AssemblyName System.Web.Extensions
    $lock = [System.Web.Script.Serialization.JavaScriptSerializer]::new().DeserializeObject($lockText)
} else {
    $lock = ConvertFrom-Json -InputObject $lockText -AsHashtable
}
$manifest = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'package.json') -Raw -Encoding UTF8 | ConvertFrom-Json
$sdk = '@tencent-connect/qqbot-nodejs'
$packages = $lock.packages
if ($lock.lockfileVersion -ne 3 -or $packages.Count -ne 3 -or
    $manifest.dependencies.$sdk -ne $packages["node_modules/$sdk"].version -or
    $manifest.dependencies.$sdk -ne $packages[''].dependencies.$sdk) {
    throw 'package.json 与锁文件不一致，或依赖清单已变更，请检查后更新打包脚本。'
}

function Get-VerifiedArchive([string]$Url, [string]$Digest, [string]$Algorithm = 'SHA256') {
    $name = [IO.Path]::GetFileName(([uri]$Url).AbsolutePath)
    $path = Join-Path $CacheDirectory $name
    if ([IO.File]::Exists($path) -and (Get-FileHash -LiteralPath $path -Algorithm $Algorithm).Hash -eq $Digest) {
        return $path
    }
    Write-Host "正在下载 $name"
    $part = Join-Path $work "$name.part"
    # Windows PowerShell's Invoke-WebRequest expands [] in the output path.
    [IO.File]::WriteAllBytes($part, $http.GetByteArrayAsync($Url).GetAwaiter().GetResult())
    if ((Get-FileHash -LiteralPath $part -Algorithm $Algorithm).Hash -ne $Digest) {
        throw "$name 校验失败，请重新下载或核对上游版本。"
    }
    [IO.File]::Copy($part, $path, $true)
    return $path
}

function Expand-VerifiedArchive([string]$Archive, [string]$Destination, [string[]]$Entries, [int]$Strip = 1) {
    [void][IO.Directory]::CreateDirectory($Destination)
    & $tar -xf $Archive -C $Destination --strip-components $Strip @Entries
    if ($LASTEXITCODE -ne 0) { throw "解压失败 $Archive" }
}

function Install-LockedModule([string]$Name, [string[]]$Entries) {
    $key = "node_modules/$Name"
    $pkg = $packages[$key]
    $shortName = $Name.Split('/')[-1]
    $url = "https://registry.npmjs.org/$Name/-/$shortName-$($pkg.version).tgz"
    if ($pkg.version -notmatch '^\d+\.\d+\.\d+$' -or $pkg.resolved -cne $url -or $pkg.integrity -cnotmatch '^sha512-(.+)$') {
        throw "锁文件条目无效 $Name"
    }
    $hash = [BitConverter]::ToString([Convert]::FromBase64String($Matches[1])).Replace('-', '')
    $archive = Get-VerifiedArchive $url $hash 'SHA512'
    $dest = Join-Path $stage $key
    Expand-VerifiedArchive $archive $dest (@('package/LICENSE', 'package/package.json') + $Entries)
    $installed = Get-Content -LiteralPath (Join-Path $dest 'package.json') -Raw -Encoding UTF8 | ConvertFrom-Json
    if ($installed.name -cne $Name -or $installed.version -cne $pkg.version) { throw "依赖版本不匹配 $Name" }
}

$work = Join-Path $PSScriptRoot ('.prepare-' + [guid]::NewGuid().ToString('N'))
$stage = Join-Path $work 'stage'
if (-not $CacheDirectory) { $CacheDirectory = Join-Path $work 'downloads' }
$protocol = [Net.ServicePointManager]::SecurityProtocol
Add-Type -AssemblyName System.Net.Http
$http = [Net.Http.HttpClient]::new()
$http.Timeout = [TimeSpan]::FromMinutes(3)
try {
    if ($PSVersionTable.PSVersion.Major -lt 6) {
        [Net.ServicePointManager]::SecurityProtocol = $protocol -bor [Net.SecurityProtocolType]::Tls12
    }
    [void][IO.Directory]::CreateDirectory($work)
    [void][IO.Directory]::CreateDirectory($CacheDirectory)
    # SHA-256 from nodejs.org/dist/v24.14.0/SHASUMS256.txt and PyPI's 0.8.2 wheel metadata.
    $node = Get-VerifiedArchive 'https://nodejs.org/dist/v24.14.0/node-v24.14.0-win-x64.zip' '313fa40c0d7b18575821de8cb17483031fe07d95de5994f6f435f3b345f85c66'
    Expand-VerifiedArchive $node (Join-Path $stage 'runtime') @('node-v24.14.0-win-x64/node.exe', 'node-v24.14.0-win-x64/LICENSE')
    Install-LockedModule $sdk @('package/dist', 'package/assets')
    Install-LockedModule 'ws' @('package/lib', 'package/index.js', 'package/browser.js', 'package/wrapper.mjs')
    $wheel = Get-VerifiedArchive 'https://files.pythonhosted.org/packages/d9/07/73b19acba7237928a8199c5526d9370b842bf51db457c4cbe835d7d2b9cd/imageio_ffmpeg-0.8.2-py3-none-win_amd64.whl' 'c5d528e1daa9c17c71d7a600c31e1a0983ca739a20dd014159b2b7431b0b1ea7'
    $vendor = Join-Path $stage 'vendor'
    $bin = 'imageio_ffmpeg/binaries'
    Expand-VerifiedArchive $wheel $vendor @("$bin/ffmpeg-win-x86_64-v9.0.2.exe", "$bin/README.md", 'imageio_ffmpeg-0.8.2.dist-info/licenses/LICENSE') 0
    $license = Get-VerifiedArchive 'https://raw.githubusercontent.com/FFmpeg/FFmpeg/n9.0.2/COPYING.GPLv3' '8ceb4b9ee5adedde47b31e975c1d90c73ad27b6b165a1dcd80c7c545eb65b903'
    [IO.File]::Copy($license, (Join-Path $vendor "$bin/COPYING.GPLv3"))

    # Merge only the verified files. Never replace or delete a user's whole directory.
    # Publish node.exe last so a partial first installation still triggers setup.
    $files = Get-ChildItem -LiteralPath $stage -File -Recurse | Sort-Object { $_.Name -eq 'node.exe' }
    foreach ($file in $files) {
        $dest = Join-Path $PSScriptRoot $file.FullName.Substring($stage.Length + 1)
        [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($dest))
        [IO.File]::Copy($file.FullName, $dest, $true)
    }
    Write-Host '运行环境已就绪。'
} finally {
    $http.Dispose()
    if ($PSVersionTable.PSVersion.Major -lt 6) { [Net.ServicePointManager]::SecurityProtocol = $protocol }
    if ([IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($work)) -eq $PSScriptRoot -and [IO.Directory]::Exists($work)) {
        Remove-Item -LiteralPath $work -Recurse -Force
    }
}
