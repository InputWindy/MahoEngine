@echo off
setlocal
set "QQ_PANEL=%~dp0Panel.ps1"
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoLogo -NoProfile -Command "$exe = Get-AppxPackage -Name 'OpenAI.CodexPrimaryRuntime*' -ErrorAction SilentlyContinue | Sort-Object Version -Descending | ForEach-Object {Join-Path $_.InstallLocation 'dependencies\native\powershell\pwsh.exe'} | Where-Object {Test-Path -LiteralPath $_} | Select-Object -First 1; if (!$exe) { $exe=(Get-Command pwsh.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1).Source }; if (!$exe) { $exe = Join-Path $PSHOME 'powershell.exe' }; & $exe -NoProfile -NoLogo -STA -File $env:QQ_PANEL -Bootstrap; exit $LASTEXITCODE"
if errorlevel 1 (
  echo Unable to start. Check the error above and README.md.
  pause
  exit /b 1
)
exit /b 0
