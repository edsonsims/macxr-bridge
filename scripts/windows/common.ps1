# MacXR Bridge - helpers shared by the Windows scripts. Loaded with: . "$PSScriptRoot\common.ps1"
# Works in Windows PowerShell 5.1 and PowerShell 7.

$ErrorActionPreference = 'Stop'
$MxbRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$MxbPackage = Join-Path $MxbRoot 'unity-package\com.macxrbridge.xr'
$MxbLayerDir = Join-Path $MxbPackage 'OpenXRLayer~\windows-x64'
$MxbLayerDll = Join-Path $MxbLayerDir 'XrApiLayer_mxb_session_tape.dll'

function Write-Ok($text)   { Write-Host "[ok] $text" -ForegroundColor Green }
function Write-Bad($text)  { Write-Host "[x]  $text" -ForegroundColor Red }
function Write-Warn($text) { Write-Host "[!]  $text" -ForegroundColor Yellow }
function Write-Info($text) { Write-Host "  -> $text" -ForegroundColor Cyan }
function Write-Step($text) { Write-Host ""; Write-Host "== $text ==" -ForegroundColor White }

# First existing path among the candidates, then the command on PATH; $null when nowhere.
function Find-Tool([string]$name, [string[]]$candidates) {
    foreach ($c in $candidates) { if ($c -and (Test-Path $c)) { return $c } }
    $cmd = Get-Command $name -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    return $null
}

function Find-Adb {
    Find-Tool 'adb' @(
        (Join-Path $env:LOCALAPPDATA 'Android\Sdk\platform-tools\adb.exe'),
        'C:\Program Files\Meta Quest Developer Hub\resources\bin\adb.exe'
    )
}

function Find-Ffmpeg {
    Find-Tool 'ffmpeg' @(
        (Join-Path $env:LOCALAPPDATA 'Microsoft\WinGet\Links\ffmpeg.exe'),
        (Join-Path $env:USERPROFILE 'scoop\shims\ffmpeg.exe'),
        'C:\ProgramData\chocolatey\bin\ffmpeg.exe',
        'C:\ffmpeg\bin\ffmpeg.exe'
    )
}

# CMake on PATH, or the one Visual Studio installs with its C++ workload.
function Find-CMake {
    $cmake = Get-Command cmake -ErrorAction SilentlyContinue
    if ($cmake) { return $cmake.Source }
    $vs = Find-VisualStudio
    if ($vs) {
        $p = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
        if (Test-Path $p) { return $p }
    }
    return $null
}

# Visual Studio (or Build Tools) with the C++ compiler; $null when none.
function Find-VisualStudio {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path $vswhere)) { return $null }
    $path = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ($path) { return $path.Trim() }
    return $null
}

# The system's active OpenXR runtime manifest (what Unity uses unless XR_RUNTIME_JSON is set).
function Get-ActiveOpenXRRuntime {
    try {
        return (Get-ItemProperty -Path 'HKLM:\SOFTWARE\Khronos\OpenXR\1' -Name ActiveRuntime -ErrorAction Stop).ActiveRuntime
    } catch { return $null }
}

function Test-Elevated {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    return (New-Object Security.Principal.WindowsPrincipal $id).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}
