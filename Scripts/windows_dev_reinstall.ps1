# Development only: replace the installed Windows IME with dist\Yuju-Setup-Windows-x64.exe
# without a reboot. Run in an elevated PowerShell (Run as administrator):
#   powershell -ExecutionPolicy Bypass -File Scripts\windows_dev_reinstall.ps1
# The installer registers its versioned DLL. Restart applications that still have an older DLL loaded.
$ErrorActionPreference = 'Stop'
$setup = Join-Path $PSScriptRoot '..\dist\Yuju-Setup-Windows-x64.exe'
if (-not (Test-Path $setup)) { throw "Build first: $setup not found" }
$p = Start-Process $setup -ArgumentList '/S' -Wait -PassThru
"installer exit code: $($p.ExitCode)"
if ($p.ExitCode -ne 0) { exit $p.ExitCode }
