param(
    [string]$PluginsRoot = (Join-Path $env:ProgramData "obs-studio\plugins")
)

$ErrorActionPreference = "Stop"
$PluginRoot = Join-Path $PluginsRoot "obs-lkvm"

$obsProc = Get-Process -Name "obs64" -ErrorAction SilentlyContinue
if ($obsProc) {
    Write-Warning ("obs64.exe is currently running (PID: {0}). Please close OBS Studio before uninstalling obs-lkvm." -f (($obsProc | ForEach-Object { $_.Id }) -join ", "))
    exit 2
}

if (Test-Path $PluginRoot) {
    Remove-Item -Path $PluginRoot -Recurse -Force
    Write-Host "Removed $PluginRoot cleanly."
} else {
    Write-Host "$PluginRoot is not installed."
}
