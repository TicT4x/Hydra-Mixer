param(
    [ValidateSet("Release", "Debug", "RelWithDebInfo")] [string]$Config = "Release",
    # For iterating: only -Target (default the app), no link-time optimisation, build folder outside OneDrive.
    [switch]$Fast,
    [string]$Target = "HydraMixer"
)
$ErrorActionPreference = "Stop"

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw "Visual Studio C++ Build Tools nicht gefunden." }

Import-Module "$vs\Common7\Tools\Microsoft.VisualStudio.DevShell.dll"
Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments "-arch=x64 -host_arch=x64" | Out-Null

$root = $PSScriptRoot

# ONNX Runtime + DirectML for the Stems effect (not in git): fetched once; without it Stems is compiled out.
if (-not (Test-Path (Join-Path $root "external\onnxruntime\bin\onnxruntime.dll"))) {
    try { & (Join-Path $root "tools\fetch-onnxruntime.ps1") }
    catch { Write-Warning "ONNX Runtime konnte nicht geladen werden ($_): Stems wird ohne gebaut." }
}

# WebView2 SDK for Hydra's own dashboard window (not in git); without it the window falls back to Edge.
if (-not (Test-Path (Join-Path $root "external\webview2\include\WebView2.h"))) {
    try { & (Join-Path $root "toolsetch-webview2.ps1") }
    catch { Write-Warning "WebView2 SDK konnte nicht geladen werden ($_): Dashboards oeffnen in Edge." }
}

# Copies finished artefacts to build\Complete or build\Fast.
function Publish-Build([string]$Folder, [string[]]$Items) {
    $dest = Join-Path $root "build\$Folder"
    New-Item -ItemType Directory -Force $dest | Out-Null
    # ONNX Runtime DLLs of older builds (now embedded in the exe); a running Hydra keeps them locked, then they stay.
    Get-ChildItem (Join-Path $dest "*") -File -Include "onnxruntime.dll*", "DirectML.dll*" -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue
    foreach ($item in $Items) {
        $target = Join-Path $dest (Split-Path $item -Leaf)
        try { Copy-Item -Recurse -Force $item $dest }
        catch {
            # A running exe cannot be overwritten, but it can be renamed.
            Move-Item -Force $target "$target.old"
            Copy-Item -Recurse -Force $item $dest
        }
    }
    Write-Host "Fertig: $dest"
}

# The phone app (mobile\android\build-apk.ps1), if built: Hydra Remote offers it for download (/HydraLink.apk).
$apk = @(Get-Item (Join-Path $root "mobile\android\HydraLink.apk") -ErrorAction SilentlyContinue | ForEach-Object FullName)

if ($Fast) {
    # A second checkout (git worktree under .hydra-build) gets its own folder, otherwise both reconfigure the same one.
    $suffix = if ($root -like (Join-Path $env:USERPROFILE ".hydra-build\*")) { "-" + (Split-Path $root -Leaf) } else { "" }
    $build = Join-Path $env:USERPROFILE ".hydra-build\fast-$Config$suffix"
    $shots = if ($Target -eq "HydraShots") { "ON" } else { "OFF" }   # screenshot tool (tools/Shots.cpp)
    cmake -S $root -B $build -G Ninja "-DCMAKE_BUILD_TYPE=$Config" -DHYDRA_FAST=ON "-DHYDRA_SHOTS=$shots"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    cmake --build $build --target $Target -- -k 0
    $result = $LASTEXITCODE
    if ($result -eq 0) {
        $items = @((Get-ChildItem (Join-Path $build "${Target}_artefacts\$Config") -File | Where-Object Extension -notin ".ilk", ".pdb", ".dll", ".old").FullName)
        if ($Target -eq "HydraMixer") { $items += $apk }
        Publish-Build "Fast" $items
    }
    exit $result
}
$build = Join-Path $root "build\$Config"
# build\ is synced by OneDrive: its CMake cache belongs to the PC that configured it. If that PC's compiler does not
# exist here, build in a folder of this PC (outside OneDrive) instead of reconfiguring the other PC's one.
$cache = Join-Path $build "CMakeCache.txt"
if (Test-Path $cache) {
    $cl = (Select-String -Path $cache -Pattern "^CMAKE_CXX_COMPILER:FILEPATH=(.*)$" | Select-Object -First 1).Matches.Groups[1].Value
    if ($cl -and -not (Test-Path $cl)) {
        $build = Join-Path $env:USERPROFILE ".hydra-build\full-$Config"
        Write-Host "build\$Config was configured on another PC ($cl): building in $build"
    }
}
cmake -S $root -B $build -G Ninja "-DCMAKE_BUILD_TYPE=$Config"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
cmake --build $build -- -k 0
$result = $LASTEXITCODE

# Room Correction plugin: JUCE's VST3 post-build step breaks on an "&" in the build path ("Phoebe & Til").
# Then it is built in a folder without one and copied next to the other artefacts.
if ($build.Contains("&")) {
    $pluginBuild = Join-Path $env:USERPROFILE ".hydra-build\plugin-$Config"
    cmake -S $root -B $pluginBuild -G Ninja "-DCMAKE_BUILD_TYPE=$Config" -DHYDRA_PLUGIN_ONLY=ON
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    cmake --build $pluginBuild -- -k 0
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    $from = Join-Path $pluginBuild "HydraRoomCorrection_artefacts\$Config\VST3\Hydra Room Correction.vst3"
    $to = Join-Path $build "HydraRoomCorrection_artefacts\$Config\VST3"
    New-Item -ItemType Directory -Force $to | Out-Null
    Copy-Item -Recurse -Force $from $to
}
if ($result -eq 0) {
    # ONNX Runtime + DirectML are embedded in the exe (a release is always a single exe): no DLLs next to it.
    Publish-Build "Complete" (@(
        (Join-Path $build "HydraMixer_artefacts\$Config\Hydra Mixer.exe"),
        (Join-Path $build "HydraRoomCorrection_artefacts\$Config\VST3\Hydra Room Correction.vst3")) + $apk)
}
exit $result
