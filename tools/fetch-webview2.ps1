# Fetches the Microsoft WebView2 SDK (headers + static loader) from nuget.org into external\webview2.
# Needed for Hydra's own dashboard window (ui/DashboardWindow.*, JUCE WebBrowserComponent with the WebView2 backend).
# Only WebView2LoaderStatic.lib is linked: the exe needs no extra DLL; the WebView2 runtime comes with Windows 11.
# The folder is not in git. build.ps1 calls this when it is missing; without it the window falls back to Edge.
param([string]$Version = "1.0.4370.26")
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
$dest = Join-Path $root "external\webview2"
if (Test-Path (Join-Path $dest "include\WebView2.h")) { Write-Host "WebView2 SDK ist schon da: $dest"; exit 0 }

$tmp = Join-Path ([System.IO.Path]::GetTempPath()) ("hydra-wv2-" + [guid]::NewGuid())
New-Item -ItemType Directory -Force $tmp | Out-Null
try {
    $id = "microsoft.web.webview2"
    $zip = Join-Path $tmp "wv2.zip"
    $url = "https://api.nuget.org/v3-flatcontainer/$id/$Version/$id.$Version.nupkg"
    Write-Host "Lade $url"
    Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile $zip
    Expand-Archive -Force $zip (Join-Path $tmp "pkg")
    New-Item -ItemType Directory -Force (Join-Path $dest "include"), (Join-Path $dest "lib") | Out-Null
    Copy-Item -Force (Join-Path $tmp "pkg\build\native\include\*.h") (Join-Path $dest "include")
    Copy-Item -Force (Join-Path $tmp "pkg\build\native\x64\WebView2LoaderStatic.lib") (Join-Path $dest "lib")
    Copy-Item -Force (Join-Path $tmp "pkg\LICENSE.txt") (Join-Path $dest "LICENSE-WebView2.txt") -ErrorAction SilentlyContinue
    Set-Content -Encoding utf8 (Join-Path $dest "VERSION.txt") "Microsoft.Web.WebView2 $Version"
    Write-Host "Fertig: $dest"
}
finally { Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue }
