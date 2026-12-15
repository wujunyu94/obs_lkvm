param(
    [ValidateSet("Release", "RelWithDebInfo")]
    [string]$Config = "Release",
    [string]$PluginsRoot = (Join-Path $env:ProgramData "obs-studio\plugins")
)

$ErrorActionPreference = "Stop"
$Root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$SrcDll = Join-Path $Root "build\$Config\obs_plugin\obs-lkvm.dll"
if (-not (Test-Path $SrcDll)) {
    $SrcDll = Join-Path $Root "build\$Config\obs_plugin\$Config\obs-lkvm.dll"
}
$DstDir = Join-Path $PluginsRoot "obs-lkvm\bin\64bit"
$DstDll = Join-Path $DstDir "obs-lkvm.dll"

if (-not (Test-Path $SrcDll)) {
    throw "Build artifact not found under build\$Config\obs_plugin\. Run scripts\build.ps1 first."
}

$obsProc = Get-Process -Name "obs64" -ErrorAction SilentlyContinue
if ($obsProc) {
    Write-Warning ("obs64.exe is currently running (PID: {0}). Skipping deployment; please close OBS Studio first and re-run scripts\deploy_obs_lkvm.ps1." -f (($obsProc | ForEach-Object { $_.Id }) -join ", "))
    exit 2
}

New-Item -ItemType Directory -Force -Path $DstDir | Out-Null
Copy-Item -Path $SrcDll -Destination $DstDll -Force

$srcHash = (Get-FileHash $SrcDll -Algorithm SHA256).Hash
$dstHash = (Get-FileHash $DstDll -Algorithm SHA256).Hash
if ($srcHash -ne $dstHash) {
    throw "Deployment SHA256 verification failed!"
}

Write-Host "Deployed obs-lkvm ($Config) cleanly to $DstDll"
Write-Host ("Size: {0:N0} bytes | SHA256: {1}" -f (Get-Item $DstDll).Length, $dstHash)
Get-ChildItem $DstDir | Select-Object Name,Length,LastWriteTime | Format-Table -AutoSize
