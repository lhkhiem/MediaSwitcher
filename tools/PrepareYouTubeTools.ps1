[CmdletBinding()]
param(
    [string]$ToolsRoot = 'D:\deps\youtube-tools',
    [string]$WorkRoot = 'D:\deps\youtube-tools-work',
    [switch]$Force
)

$ErrorActionPreference = 'Stop'

$ytDlpUrl = 'https://github.com/yt-dlp/yt-dlp/releases/latest/download/yt-dlp.exe'
$ffmpegZipUrl = 'https://github.com/yt-dlp/FFmpeg-Builds/releases/latest/download/ffmpeg-master-latest-win64-gpl.zip'

New-Item -ItemType Directory -Force -Path $ToolsRoot, $WorkRoot | Out-Null

$ytDlpDest = Join-Path $ToolsRoot 'yt-dlp.exe'
if ($Force -or -not (Test-Path -LiteralPath $ytDlpDest -PathType Leaf)) {
    Write-Output "Downloading yt-dlp.exe -> $ytDlpDest"
    Invoke-WebRequest -Uri $ytDlpUrl -OutFile $ytDlpDest -UseBasicParsing
} else {
    Write-Output "yt-dlp.exe already exists at $ytDlpDest"
}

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

Write-Output "YouTube tools ready at $ToolsRoot"
Get-Item $ytDlpDest, $ffmpegDest | Select-Object FullName, Length
