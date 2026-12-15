param(
    [ValidateSet("Release", "RelWithDebInfo")]
    [string]$Config = "Release",
    [string]$ThirdPartyDir = $env:OBS_LKVM_THIRD_PARTY_DIR,
    [switch]$Clean
)

$ErrorActionPreference = "Stop"
$Root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
if ([string]::IsNullOrWhiteSpace($ThirdPartyDir)) {
    $LocalTp = Join-Path $Root "third_party"
    if (Test-Path (Join-Path $LocalTp "obs-sdk-33.0.3")) {
        $ThirdPartyDir = $LocalTp
    } else {
        throw "Please pass -ThirdPartyDir <path>, set OBS_LKVM_THIRD_PARTY_DIR, or run 'python scripts/setup_sdk.py' first."
    }
}
$Tp = (Resolve-Path $ThirdPartyDir).Path
$BuildDir = Join-Path $Root "build\$Config"
if ($Clean -and (Test-Path $BuildDir)) {
    Write-Host "=== Cleaning $BuildDir ==="
    Remove-Item -Path $BuildDir -Recurse -Force
}
$TpForward = $Tp -replace '\\', '/'

function Sort-VersionDir([string]$BaseDir) {
    return Get-ChildItem $BaseDir -Directory | Sort-Object {
        try { [version]($_.Name -replace '[^0-9.]', '') } catch { [version]"0.0" }
    } | Select-Object -Last 1
}

$PortableVcRoot = Join-Path $Tp "toolchain\msvc\VC\Tools\MSVC"
$PortableSdkBase = Join-Path $Tp "toolchain\msvc\Windows Kits\10"
$PortableCmake = Join-Path $Tp "toolchain\cmake\bin\cmake.exe"
$PortableNinjaDir = Join-Path $Tp "toolchain\ninja"

if ((Test-Path $PortableVcRoot) -and (Test-Path $PortableSdkBase) -and (Test-Path $PortableCmake)) {
    $VcVer = (Sort-VersionDir $PortableVcRoot).Name
    $VcBase = Join-Path $PortableVcRoot $VcVer
    $SdkVer = (Sort-VersionDir (Join-Path $PortableSdkBase "Include")).Name
    $CmakeExe = $PortableCmake
    $CmakeBin = Split-Path $CmakeExe -Parent

    $env:VCToolsInstallDir = "$VcBase\"
    $env:WindowsSdkDir = "$PortableSdkBase\"
    $env:WindowsSDKVersion = "$SdkVer\"
    $env:PATH = "$VcBase\bin\Hostx64\x64;$PortableSdkBase\bin\$SdkVer\x64;$CmakeBin;$PortableNinjaDir;$env:PATH"
    $env:INCLUDE = "$VcBase\include;$PortableSdkBase\Include\$SdkVer\ucrt;$PortableSdkBase\Include\$SdkVer\shared;$PortableSdkBase\Include\$SdkVer\um;$PortableSdkBase\Include\$SdkVer\winrt;$PortableSdkBase\Include\$SdkVer\cppwinrt"
    $env:LIB = "$VcBase\lib\x64;$PortableSdkBase\Lib\$SdkVer\ucrt\x64;$PortableSdkBase\Lib\$SdkVer\um\x64"

    Write-Host "=== Configuring obs_lkvm ($Config, x64 SSE2 baseline) with Portable MSVC $VcVer / WinSDK $SdkVer ==="
    & $CmakeExe -S $Root -B $BuildDir -G Ninja `
        "-DCMAKE_BUILD_TYPE=$Config" `
        "-DOBS_LKVM_THIRD_PARTY_DIR=$TpForward" `
        "-DCMAKE_C_COMPILER=$VcBase\bin\Hostx64\x64\cl.exe" `
        "-DCMAKE_CXX_COMPILER=$VcBase\bin\Hostx64\x64\cl.exe"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} else {
    # Standard Visual Studio / PATH fallback for external open-source contributors
    $CmakeCmd = Get-Command cmake -ErrorAction SilentlyContinue
    if (-not $CmakeCmd) {
        throw "cmake.exe not found in PATH and no portable toolchain found under $Tp\toolchain."
    }
    $CmakeExe = $CmakeCmd.Source
    $NinjaCmd = Get-Command ninja -ErrorAction SilentlyContinue
    $ClCmd = Get-Command cl.exe -ErrorAction SilentlyContinue
    if ($NinjaCmd -and $ClCmd) {
        Write-Host "=== Configuring obs_lkvm ($Config, x64 SSE2 baseline) with Ninja + cl.exe from PATH ==="
        & $CmakeExe -S $Root -B $BuildDir -G Ninja `
            "-DCMAKE_BUILD_TYPE=$Config" `
            "-DOBS_LKVM_THIRD_PARTY_DIR=$TpForward"
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } else {
        Write-Host "=== Configuring obs_lkvm ($Config, x64 SSE2 baseline) with Visual Studio Generator ==="
        & $CmakeExe -S $Root -B $BuildDir -A x64 `
            "-DOBS_LKVM_THIRD_PARTY_DIR=$TpForward"
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }
}

Write-Host "=== Building obs_lkvm ($Config) ==="
& $CmakeExe --build $BuildDir --config $Config --parallel
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "=== obs_lkvm Build ($Config) SUCCEEDED ==="
$DllCandidates = @(
    (Join-Path $BuildDir "obs_plugin\obs-lkvm.dll"),
    (Join-Path $BuildDir "obs_plugin\$Config\obs-lkvm.dll")
)
foreach ($Dll in $DllCandidates) {
    if (Test-Path $Dll) {
        $fi = Get-Item $Dll
        $sha = (Get-FileHash $Dll -Algorithm SHA256).Hash
        Write-Host ("Artifact: {0} ({1:N0} bytes / {2:N2} KB) SHA256={3}" -f $fi.FullName, $fi.Length, ($fi.Length / 1024.0), $sha)
        break
    }
}
