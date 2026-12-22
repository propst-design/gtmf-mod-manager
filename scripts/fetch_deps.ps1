$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$tp = Join-Path $root "third_party"
New-Item -ItemType Directory -Force -Path "$tp\webview2", "$tp\json", "$tp\miniz" | Out-Null

# 1. Microsoft.Web.WebView2 NuGet (pinned 1.0.2903.40)
if (-not (Test-Path "$tp\webview2\WebView2LoaderStatic.lib")) {
    Write-Host "[deps] Downloading Microsoft.Web.WebView2 1.0.2903.40..."
    $wvZip = Join-Path $env:TEMP "gtmf_webview2.zip"
    $wvTmp = Join-Path $env:TEMP "gtmf_webview2_ext"
    Invoke-WebRequest -Uri "https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/1.0.2903.40" -OutFile $wvZip
    if (Test-Path $wvTmp) { Remove-Item -Recurse -Force $wvTmp }
    Expand-Archive -Path $wvZip -DestinationPath $wvTmp -Force
    Copy-Item "$wvTmp\build\native\include\WebView2.h" "$tp\webview2\WebView2.h" -Force
    Copy-Item "$wvTmp\build\native\include\WebView2EnvironmentOptions.h" "$tp\webview2\WebView2EnvironmentOptions.h" -Force
    Copy-Item "$wvTmp\build\native\x64\WebView2LoaderStatic.lib" "$tp\webview2\WebView2LoaderStatic.lib" -Force
    Remove-Item -Recurse -Force $wvTmp, $wvZip
}

# 2. nlohmann/json v3.11.3
if (-not (Test-Path "$tp\json\json.hpp")) {
    Write-Host "[deps] Downloading nlohmann/json v3.11.3..."
    Invoke-WebRequest -Uri "https://github.com/nlohmann/json/releases/download/v3.11.3/json.hpp" -OutFile "$tp\json\json.hpp"
}

# 3. miniz v3.0.2
if (-not (Test-Path "$tp\miniz\miniz.c")) {
    Write-Host "[deps] Downloading miniz v3.0.2..."
    $mzZip = Join-Path $env:TEMP "gtmf_miniz.zip"
    $mzTmp = Join-Path $env:TEMP "gtmf_miniz_ext"
    Invoke-WebRequest -Uri "https://github.com/richgel999/miniz/releases/download/3.0.2/miniz-3.0.2.zip" -OutFile $mzZip
    if (Test-Path $mzTmp) { Remove-Item -Recurse -Force $mzTmp }
    Expand-Archive -Path $mzZip -DestinationPath $mzTmp -Force
    Copy-Item "$mzTmp\miniz.c" "$tp\miniz\miniz.c" -Force
    Copy-Item "$mzTmp\miniz.h" "$tp\miniz\miniz.h" -Force
    Remove-Item -Recurse -Force $mzTmp, $mzZip
}

Write-Host "[deps] All pinned third-party dependencies ready."
