# MacXR Bridge - builds the OpenXR session layer with MSVC, runs its tests and puts it in the Unity package
# (unity-package\com.macxrbridge.xr\OpenXRLayer~\windows-x64). Close Unity first: a running Editor keeps the DLL open.
#
#   powershell -ExecutionPolicy Bypass -File scripts\windows\build-openxr-layer.ps1 [-LoaderTest] [-NoCopy]
#
# Needs Visual Studio 2022 (or Build Tools) with "Desktop development with C++" (it includes CMake).
# -LoaderTest also builds the Khronos OpenXR loader (downloaded from GitHub) and runs the tests through it.
# -NoCopy builds and tests without replacing the DLL in the package.
param(
    [switch]$LoaderTest,
    [switch]$NoCopy,
    [string]$Config = 'Release'
)
. "$PSScriptRoot\common.ps1"

$cmake = Find-CMake
if (-not $cmake) { Write-Bad 'CMake not found: install Visual Studio 2022 with "Desktop development with C++"'; exit 1 }
$ctest = Join-Path (Split-Path $cmake) 'ctest.exe'
$src = Join-Path $MxbRoot 'openxr-layer'
$build = Join-Path $MxbRoot 'build\openxr-layer-windows'

Write-Step 'Configure'
$configure = @('-S', $src, '-B', $build, '-A', 'x64')
if ($LoaderTest) { $configure += '-DMXB_LAYER_LOADER_TEST=ON' }
& $cmake @configure
if ($LASTEXITCODE -ne 0) { Write-Bad 'configure failed'; exit 1 }

Write-Step 'Build'
& $cmake --build $build --config $Config
if ($LASTEXITCODE -ne 0) { Write-Bad 'build failed'; exit 1 }

Write-Step 'Test'
& $ctest --test-dir $build -C $Config --output-on-failure
if ($LASTEXITCODE -ne 0) { Write-Bad 'tests failed'; exit 1 }
Write-Ok 'tests passed'

if (-not $NoCopy) {
    New-Item -ItemType Directory -Force -Path $MxbLayerDir | Out-Null
    try {
        Copy-Item (Join-Path $build 'bin\XrApiLayer_mxb_session_tape.dll') $MxbLayerDir -Force
        Copy-Item (Join-Path $build 'bin\XrApiLayer_mxb_session_tape.json') $MxbLayerDir -Force
    } catch {
        Write-Bad "could not replace the DLL in the package (is Unity open?): $($_.Exception.Message)"
        exit 1
    }
    Write-Ok "layer -> $MxbLayerDll"
}
Write-Info "mxb-tape (look inside a tape): $(Join-Path $build 'bin\mxb-tape.exe')"
