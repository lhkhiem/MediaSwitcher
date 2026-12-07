[CmdletBinding()]
param(
    [string]$ToolsRoot = 'D:\deps\youtube-tools',
    [string]$WorkRoot = 'D:\deps\youtube-tools-work',
    [switch]$Force
)

$ErrorActionPreference = 'Stop'

$ytDlpUrl = 'https://github.com/yt-dlp/yt-dlp/releases/latest/download/yt-dlp.exe'
# Prefer FFmpeg 7.1 LTS (NVENC API 12.2, Nvidia driver >= 550) over git master
# so h264_nvenc works out-of-the-box on production event GPUs without bleeding-edge drivers.
$ffmpegZipUrl = 'https://github.com/yt-dlp/FFmpeg-Builds/releases/latest/download/ffmpeg-n7.1-latest-win64-gpl-7.1.zip'
$denoZipUrl = 'https://github.com/denoland/deno/releases/latest/download/deno-x86_64-pc-windows-msvc.zip'
$pyEmbedUrl = 'https://www.python.org/ftp/python/3.12.8/python-3.12.8-embed-amd64.zip'
$getPipUrl = 'https://bootstrap.pypa.io/get-pip.py'

New-Item -ItemType Directory -Force -Path $ToolsRoot, $WorkRoot | Out-Null

# 1. yt-dlp.exe (CLI fallback & smoke check)
$ytDlpDest = Join-Path $ToolsRoot 'yt-dlp.exe'
if ($Force -or -not (Test-Path -LiteralPath $ytDlpDest -PathType Leaf)) {
    Write-Output "Downloading yt-dlp.exe -> $ytDlpDest"
    Invoke-WebRequest -Uri $ytDlpUrl -OutFile $ytDlpDest -UseBasicParsing
} else {
    Write-Output "yt-dlp.exe already exists at $ytDlpDest"
}

# 2. ffmpeg.exe
$ffmpegDest = Join-Path $ToolsRoot 'ffmpeg.exe'
if ($Force -or -not (Test-Path -LiteralPath $ffmpegDest -PathType Leaf)) {
    $zipPath = Join-Path $WorkRoot 'ffmpeg-master-latest-win64-gpl.zip'
    $extractPath = Join-Path $WorkRoot 'ffmpeg-extract'
    if ($Force -or -not (Test-Path -LiteralPath $zipPath -PathType Leaf)) {
        Write-Output "Downloading FFmpeg archive -> $zipPath"
        Invoke-WebRequest -Uri $ffmpegZipUrl -OutFile $zipPath -UseBasicParsing
    }
    if (Test-Path -LiteralPath $extractPath) {
        Remove-Item -LiteralPath $extractPath -Recurse -Force
    }
    Write-Output "Extracting ffmpeg.exe -> $ffmpegDest"
    Expand-Archive -LiteralPath $zipPath -DestinationPath $extractPath -Force
    $foundFfmpeg = Get-ChildItem -LiteralPath $extractPath -Filter 'ffmpeg.exe' -File -Recurse | Select-Object -First 1
    if (-not $foundFfmpeg) {
        throw 'Could not locate ffmpeg.exe inside the downloaded FFmpeg archive.'
    }
    Copy-Item -LiteralPath $foundFfmpeg.FullName -Destination $ffmpegDest -Force
    Remove-Item -LiteralPath $extractPath -Recurse -Force
} else {
    Write-Output "ffmpeg.exe already exists at $ffmpegDest"
}

# 3. deno.exe (V8 JS runtime for fast EJS YouTube challenge solving)
$denoDest = Join-Path $ToolsRoot 'deno.exe'
if ($Force -or -not (Test-Path -LiteralPath $denoDest -PathType Leaf)) {
    $denoZip = Join-Path $WorkRoot 'deno-x86_64-pc-windows-msvc.zip'
    $denoExtract = Join-Path $WorkRoot 'deno-extract'
    if ($Force -or -not (Test-Path -LiteralPath $denoZip -PathType Leaf)) {
        Write-Output "Downloading Deno runtime -> $denoZip"
        Invoke-WebRequest -Uri $denoZipUrl -OutFile $denoZip -UseBasicParsing
    }
    if (Test-Path -LiteralPath $denoExtract) {
        Remove-Item -LiteralPath $denoExtract -Recurse -Force
    }
    Expand-Archive -LiteralPath $denoZip -DestinationPath $denoExtract -Force
    $foundDeno = Get-ChildItem -LiteralPath $denoExtract -Filter 'deno.exe' -File -Recurse | Select-Object -First 1
    if (-not $foundDeno) {
        throw 'Could not locate deno.exe inside the downloaded Deno archive.'
    }
    Copy-Item -LiteralPath $foundDeno.FullName -Destination $denoDest -Force
    Remove-Item -LiteralPath $denoExtract -Recurse -Force
} else {
    Write-Output "deno.exe already exists at $denoDest"
}

# 4. Portable Python Embeddable + yt-dlp[default] for Warm Persistent Worker
$pyDir = Join-Path $ToolsRoot 'python'
$pyExe = Join-Path $pyDir 'python.exe'
$ytDlpPkgInit = Join-Path $pyDir 'Lib\site-packages\yt_dlp\__init__.py'
if ($Force -or -not (Test-Path -LiteralPath $pyExe -PathType Leaf) -or -not (Test-Path -LiteralPath $ytDlpPkgInit -PathType Leaf)) {
    $pyZip = Join-Path $WorkRoot 'python-3.12.8-embed-amd64.zip'
    if ($Force -or -not (Test-Path -LiteralPath $pyZip -PathType Leaf)) {
        Write-Output "Downloading Python Embeddable 3.12.8 -> $pyZip"
        Invoke-WebRequest -Uri $pyEmbedUrl -OutFile $pyZip -UseBasicParsing
    }
    if (Test-Path -LiteralPath $pyDir) {
        Remove-Item -LiteralPath $pyDir -Recurse -Force
    }
    New-Item -ItemType Directory -Force -Path $pyDir | Out-Null
    Expand-Archive -LiteralPath $pyZip -DestinationPath $pyDir -Force

    $pthFile = Join-Path $pyDir 'python312._pth'
    @"
python312.zip
.
Lib\site-packages
import site
"@ | Set-Content -LiteralPath $pthFile -Encoding ascii

    $getPipPath = Join-Path $WorkRoot 'get-pip.py'
    if ($Force -or -not (Test-Path -LiteralPath $getPipPath -PathType Leaf)) {
        Write-Output "Downloading get-pip.py -> $getPipPath"
        Invoke-WebRequest -Uri $getPipUrl -OutFile $getPipPath -UseBasicParsing
    }
    Write-Output "Installing pip and yt-dlp[default] into portable Python..."
    & $pyExe $getPipPath --no-warn-script-location
    if ($LASTEXITCODE -ne 0) { throw "get-pip.py failed with exit code $LASTEXITCODE" }
    & $pyExe -m pip install --upgrade --no-warn-script-location "yt-dlp[default]"
    if ($LASTEXITCODE -ne 0) { throw "pip install yt-dlp[default] failed with exit code $LASTEXITCODE" }
} else {
    Write-Output "Portable Python + yt-dlp[default] already exists at $pyDir"
}

# 5. Copy yt_worker.py
$workerSrc = Join-Path $PSScriptRoot 'yt_worker.py'
$workerDest = Join-Path $ToolsRoot 'yt_worker.py'
if (Test-Path -LiteralPath $workerSrc -PathType Leaf) {
    Copy-Item -LiteralPath $workerSrc -Destination $workerDest -Force
}

Write-Output "YouTube tools ready at $ToolsRoot"
Get-Item $ytDlpDest, $ffmpegDest, $denoDest, $pyExe, $workerDest | Select-Object FullName, Length
