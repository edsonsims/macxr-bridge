#!/bin/zsh
# Builds the OpenXR session layer (XR_APILAYER_MXB_session_tape) for this Mac, runs its tests and puts it in the
# Unity package (unity-package/com.macxrbridge.xr/OpenXRLayer~/macos), where the Editor picks it up at the next Play.
# Needs CMake (brew install cmake). Ninja is used when present.
set -euo pipefail
source "$(dirname "${(%):-%x}")/common.sh"

src="${MXB_ROOT}/openxr-layer"
build="${MXB_ROOT}/build/openxr-layer-macos"
dest="${MXB_ROOT}/unity-package/com.macxrbridge.xr/OpenXRLayer~/macos"

step "OpenXR session layer (macOS)"
command -v cmake >/dev/null 2>&1 || { fail "cmake not found (brew install cmake)"; exit 1; }
generator=()
command -v ninja >/dev/null 2>&1 && generator=(-G Ninja)
cmake -S "$src" -B "$build" "${generator[@]}" -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES="$(uname -m)" >/dev/null
cmake --build "$build" --config Release
ctest --test-dir "$build" -C Release --output-on-failure
mkdir -p "$dest"
# Copy, then rename over the old file: an open Unity keeps the library it already loaded (overwriting a loaded
# library in place can crash it) and loads the new one when it restarts.
for f in libXrApiLayer_mxb_session_tape.dylib XrApiLayer_mxb_session_tape.json; do
  cp "$build/bin/$f" "$dest/.$f.new" && mv -f "$dest/.$f.new" "$dest/$f"
done
ok "layer → $dest"
info "Unity loads it when it starts (restart an open Unity to use a rebuilt layer). Setup & Diagnostics shows its state."
