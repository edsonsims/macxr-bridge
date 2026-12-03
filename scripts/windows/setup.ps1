# MacXR Bridge - Windows setup and check (read-only unless you pass -Project or -InstallFfmpeg).
#
#   powershell -ExecutionPolicy Bypass -File scripts\windows\setup.ps1
#   powershell -ExecutionPolicy Bypass -File scripts\windows\setup.ps1 -Project C:\path\to\UnityProject -InstallFfmpeg
#
# On Windows, Quest Link runs Play Mode on the headset. MacXR Bridge adds what Link doesn't have: session record and
# replay through an OpenXR layer, perception tests, mixed reality recording, the spectator and the command bridge.
param(
    [string]$Project = '',
    [switch]$InstallFfmpeg
)
. "$PSScriptRoot\common.ps1"
$problems = 0

Write-Step 'MacXR Bridge for Windows'
Write-Info "repository: $MxbRoot"
if (Test-Path (Join-Path $MxbPackage 'package.json')) { Write-Ok "Unity package: $MxbPackage" } else { Write-Bad "Unity package missing: $MxbPackage"; $problems++ }

Write-Step 'OpenXR runtime (Quest Link)'
$runtime = Get-ActiveOpenXRRuntime
if (-not $runtime) {
    Write-Bad 'no active OpenXR runtime'
    Write-Info 'Install Meta Horizon Link, open it, and in Settings > General set it as the active OpenXR runtime.'
    $problems++
} elseif ($runtime -match 'oculus|meta') {
    Write-Ok "active runtime: $runtime"
} else {
    Write-Warn "active runtime is not Meta Horizon Link: $runtime"
    Write-Info 'Hands, passthrough and the passthrough camera in Play Mode need Link (Settings > General > OpenXR runtime).'
}
if ($env:XR_RUNTIME_JSON) { Write-Warn "XR_RUNTIME_JSON is set for this user/session: $($env:XR_RUNTIME_JSON) (it overrides the active runtime)" }

Write-Step 'OpenXR session layer'
if (Test-Path $MxbLayerDll) {
    $size = (Get-Item $MxbLayerDll).Length
    Write-Ok "layer library: $MxbLayerDll ($size bytes)"
    $probe = @"
using System;
using System.Runtime.InteropServices;
public static class MxbLayerProbe {
    [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)] static extern IntPtr LoadLibraryW(string path);
    [DllImport("kernel32", CharSet = CharSet.Ansi, ExactSpelling = true)] static extern IntPtr GetProcAddress(IntPtr module, string name);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate int IntFn();
    public static int Version(string path) {
        IntPtr lib = LoadLibraryW(path);
        if (lib == IntPtr.Zero) return -Marshal.GetLastWin32Error();
        IntPtr fn = GetProcAddress(lib, "mxb_layer_version");
        if (fn == IntPtr.Zero) return 0;
        return ((IntFn)Marshal.GetDelegateForFunctionPointer(fn, typeof(IntFn)))();
    }
}
"@
    try {
        if (-not ('MxbLayerProbe' -as [type])) { Add-Type -TypeDefinition $probe }
        $version = [MxbLayerProbe]::Version($MxbLayerDll)
        if ($version -gt 0) { Write-Ok "the layer loads on this PC (API version $version)" }
        elseif ($version -eq 0) { Write-Bad 'the library loads but has none of the layer functions'; $problems++ }
        else { Write-Bad "the library does not load on this PC (Windows error $(-$version))"; $problems++ }
    } catch {
        Write-Warn "could not test-load the layer: $($_.Exception.Message)"
    }
    Write-Info 'Unity turns it on by itself (EditorPrefs MacXRBridge.OpenXRLayer, on by default).'
} else {
    Write-Bad "layer library missing: $MxbLayerDll"
    Write-Info 'Build it: powershell -ExecutionPolicy Bypass -File scripts\windows\build-openxr-layer.ps1'
    $problems++
}
if (Test-Elevated) {
    Write-Warn 'this PowerShell runs as administrator. Run Unity WITHOUT "Run as administrator": the OpenXR loader ignores'
    Write-Info 'XR_API_LAYER_PATH in elevated processes, and the layer would not load.'
}

Write-Step 'ffmpeg (mixed reality recordings)'
$ffmpeg = Find-Ffmpeg
if ($ffmpeg) {
    Write-Ok "ffmpeg: $ffmpeg"
} elseif ($InstallFfmpeg) {
    $winget = Get-Command winget -ErrorAction SilentlyContinue
    if ($winget) {
        & winget install --id Gyan.FFmpeg -e --accept-source-agreements
        $ffmpeg = Find-Ffmpeg
        if ($ffmpeg) { Write-Ok "ffmpeg installed: $ffmpeg (restart Unity so it finds it)" } else { Write-Warn 'ffmpeg installed; open a new terminal and restart Unity so PATH includes it' }
    } else {
        Write-Bad 'winget not found; install ffmpeg from https://www.gyan.dev/ffmpeg/builds/ and put its bin folder on PATH'
    }
} else {
    Write-Warn 'ffmpeg not found (only needed for mixed reality video). Run again with -InstallFfmpeg, or: winget install --id Gyan.FFmpeg -e'
}

Write-Step 'adb (optional: keeps the headset awake during unattended replays)'
$adb = Find-Adb
if ($adb) {
    Write-Ok "adb: $adb"
    $devices = (& $adb devices) -split "`n" | Select-Object -Skip 1 | Where-Object { $_.Trim().Length -gt 0 }
    if ($devices) { Write-Ok "headset on adb: $($devices[0].Trim())" } else { Write-Info 'no headset on adb right now' }
} else {
    Write-Info 'adb not found (Android SDK platform-tools or Meta Quest Developer Hub); not needed for Play Mode.'
}

Write-Step 'Building the layer yourself (optional)'
$cmake = Find-CMake
$vs = Find-VisualStudio
if ($cmake -and $vs) { Write-Ok "CMake and Visual Studio C++ found: scripts\windows\build-openxr-layer.ps1 can rebuild the layer" }
else { Write-Info 'not needed: the package ships the layer built for Windows x64. To rebuild it: Visual Studio 2022 with "Desktop development with C++".' }

if ($Project) {
    Write-Step 'Unity project'
    & (Join-Path $PSScriptRoot 'add-unity-package.ps1') -Project $Project
}

Write-Host ''
if ($problems -eq 0) { Write-Ok 'Ready. In Unity: Window > MacXR Bridge > Setup & Diagnostics, then Play with the Quest on Quest Link.' }
else { Write-Bad "$problems problem(s) above." }
Write-Info 'Testing guide: docs\windows.md'
exit $problems
