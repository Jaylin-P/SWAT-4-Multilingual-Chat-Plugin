# Build script for Swat4CnChat (32-bit x86 Windows dinput8.dll loader + D3D9 chat overlay)
# Requires Zig (e.g. `zig c++` or `python -m ziglang c++`)
param(
    [string]$ZigCmd = "zig",
    [ValidateSet("zh", "en")]
    [string]$Lang = "zh",
    [string]$OutDll = ""
)
$ErrorActionPreference = "Stop"
$srcDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$outDir = Split-Path -Parent $srcDir
$dllOut = if ($OutDll) { $OutDll } else { Join-Path $outDir "dinput8.dll" }

$argsList = @(
    "c++", "-target", "x86-windows.win7-gnu", "-mstackrealign", "-std=c++17", "-O2",
    "-fno-exceptions", "-fno-rtti", "-ffunction-sections", "-fdata-sections",
    "-Wall", "-Wextra", "-shared", "-s", "-Wl,--gc-sections"
)
if ($Lang -eq "en") {
    $argsList += "-DSWAT4CHAT_LANG_EN=1"
}
$argsList += @(
    (Join-Path $srcDir "dinput8.def"),
    (Join-Path $srcDir "codec.cpp"),
    (Join-Path $srcDir "config.cpp"),
    (Join-Path $srcDir "tsf_ime.cpp"),
    (Join-Path $srcDir "chat_overlay.cpp"),
    (Join-Path $srcDir "ue2_hook.cpp"),
    (Join-Path $srcDir "dinput8_proxy.cpp"),
    "-o", $dllOut,
    "-lgdi32", "-luser32", "-limm32", "-lole32", "-loleaut32"
)

& $ZigCmd @argsList
if ($LASTEXITCODE -ne 0) { throw "Build failed with exit code $LASTEXITCODE" }
$dllFolder = Split-Path -Parent $dllOut
Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $dllFolder "*.lib"), (Join-Path $dllFolder "*.pdb"), (Join-Path $dllFolder "*.exp")
Write-Host "Built $dllOut ($Lang) successfully ($( (Get-Item $dllOut).Length ) bytes)"
