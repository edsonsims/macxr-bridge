#!/bin/bash
# Cross-compiles the OpenXR session layer for Windows x64 on macOS or Linux and puts it in the Unity package
# (unity-package/com.macxrbridge.xr/OpenXRLayer~/windows-x64), so Windows users need no compiler.
#
# Uses Zig 0.14.1 as the C/C++ cross compiler (clang + mingw-w64 with the Universal CRT that ships with Windows 10 and
# 11), installed from PyPI into build/zig-venv. The result exports only the layer's own functions and needs nothing
# installed next to it. On Windows itself, scripts/windows/build-openxr-layer.ps1 builds the same library with MSVC;
# the GitHub Actions workflow runs the tests against this prebuilt DLL on Windows.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
build="$root/build/openxr-layer-windows-zig"
venv="$root/build/zig-venv"
dest="$root/unity-package/com.macxrbridge.xr/OpenXRLayer~/windows-x64"

command -v cmake >/dev/null || { echo "cmake not found"; exit 1; }
if [[ ! -x "$venv/bin/python" ]]; then
  python3 -m venv "$venv"
  "$venv/bin/pip" install --quiet "ziglang==0.14.1"
fi
zig=("$venv/bin/python" -m ziglang)

mkdir -p "$build/toolchain"
for tool in cc c++ ar ranlib rc; do
  name="zig-$tool"
  case "$tool" in
    cc|c++) cmd="${zig[*]} $tool -target x86_64-windows-gnu" ;;
    *)      cmd="${zig[*]} $tool" ;;
  esac
  printf '#!/bin/sh\nexec %s "$@"\n' "$cmd" > "$build/toolchain/$name"
  chmod +x "$build/toolchain/$name"
done
cat > "$build/toolchain/windows-x64.cmake" <<CMAKE
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(CMAKE_C_COMPILER $build/toolchain/zig-cc)
set(CMAKE_CXX_COMPILER $build/toolchain/zig-c++)
set(CMAKE_AR $build/toolchain/zig-ar)
set(CMAKE_RANLIB $build/toolchain/zig-ranlib)
set(CMAKE_RC_COMPILER $build/toolchain/zig-rc)
CMAKE

generator=()
command -v ninja >/dev/null && generator=(-G Ninja)
cmake -S "$root/openxr-layer" -B "$build" "${generator[@]}" -DCMAKE_TOOLCHAIN_FILE="$build/toolchain/windows-x64.cmake" \
      -DCMAKE_BUILD_TYPE=Release -DMXB_LAYER_TESTS=OFF >/dev/null
cmake --build "$build" --target XrApiLayer_mxb_session_tape
mkdir -p "$dest"
cp "$build/bin/XrApiLayer_mxb_session_tape.dll" "$build/bin/XrApiLayer_mxb_session_tape.json" "$dest/"
echo "Windows layer → $dest/XrApiLayer_mxb_session_tape.dll ($(wc -c < "$dest/XrApiLayer_mxb_session_tape.dll") bytes)"
