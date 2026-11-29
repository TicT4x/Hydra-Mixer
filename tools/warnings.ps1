# Compiles the app with /W4 in its own folder (nothing is copied anywhere) and lists the warnings in Hydra's own
# sources, grouped by warning code. For cleanup passes; the normal build stays at /W3.
#   .\tools\warnings.ps1            -> warnings-W4.txt (all lines) + summary on the console
param([string]$Out = (Join-Path $PSScriptRoot "..\build\warnings-W4.txt"))
$ErrorActionPreference = "Stop"

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
Import-Module "$vs\Common7\Tools\Microsoft.VisualStudio.DevShell.dll"
Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments "-arch=x64 -host_arch=x64" | Out-Null

$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$build = Join-Path $env:USERPROFILE ".hydra-build\warnings"
cmake -S $root -B $build -G Ninja -DCMAKE_BUILD_TYPE=Release -DHYDRA_FAST=ON -DHYDRA_WARNINGS=ON | Out-Null
# Every source again, so warnings of files that are up to date show up too.
cmake --build $build --target HydraMixer -- -t clean | Out-Null
$log = cmake --build $build --target HydraMixer -- -k 0 2>&1 | Out-String

$src = [regex]::Escape((Join-Path $root "src"))
$lines = $log -split "`r?`n" | Where-Object { $_ -match "warning C\d{4}" -and $_ -match $src } | Sort-Object -Unique
$lines | Set-Content -Encoding utf8 $Out
$lines | ForEach-Object { if ($_ -match "warning (C\d{4})") { $Matches[1] } } | Group-Object | Sort-Object Count -Descending |
    ForEach-Object { "{0,6}  {1}" -f $_.Count, $_.Name }
"{0} warnings in src -> {1}" -f $lines.Count, $Out
