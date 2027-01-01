#!/usr/bin/env bash
# Stage 2 of the Nintendo Switch build: cross-compiles reblue.nro. Runs inside
# the switch-dev Docker image (devkitA64, libnx, mesa-switch NVK, CMake, Ninja),
# after tools/switch/host-stage.sh has made the generated code and the shader
# cache. On Windows tools/switch/build-switch.ps1 runs both stages.
#
#   docker run --rm -v "$PWD:/work" -w /work lo-switch-dev bash tools/switch/build-switch.sh
#
# Environment:
#   JOBS=N             parallel compile jobs (default: CPUs; ~1.5 GB of RAM per
#                      job for the recompiled code, lower it if the container
#                      runs out of memory)
#   BUILD_TYPE=...     Release (default) or RelWithDebInfo
#   LTO=1              link-time optimisation of the game code (slow link, ~16 GB
#                      of RAM for Docker)
#   NVK_SDK=path       portlibs/switch folder holding mesa-switch's lib/libvulkan.a
#                      (default: searched under $DEVKITPRO)
#   CLEAN=1            delete the Switch build folder first
#   IN_PLACE=1         the localized copies in place of the game functions
#                      (no on/off keys; its own PGO profile)
#   ONE_FLOAT_MODE=1   all game code with denormals flushed to zero (docs/SWITCH.md,
#                      "One float mode"; its own PGO profile)
#   CENSUS=1           counts what ONE_FLOAT_MODE would change, in its own build
#                      folder (the host stage must have run with it too)
#   OPT_LIBS=0         LTO and PGO on the game code and re:Blue only, not on
#                      plume and the SDK
#   PGO=generate|use   profile-guided optimisation (docs/SWITCH.md): the
#                      instrumented NRO, or the optimised one from pgo/; each
#                      in its own build folder
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$root"
: "${DEVKITPRO:=/opt/devkitpro}"
export DEVKITPRO
JOBS="${JOBS:-$(nproc)}"
BUILD_TYPE="${BUILD_TYPE:-Release}"
LTO="${LTO:-0}"
IN_PLACE="${IN_PLACE:-0}"
PGO="${PGO:-}"
ONE_FLOAT_MODE="${ONE_FLOAT_MODE:-0}"
CENSUS="${CENSUS:-0}"
OPT_LIBS="${OPT_LIBS:-1}"
case "$PGO" in
    "") build="$root/out/switch-build" ;;
    generate) build="$root/out/switch-pgo-gen" ;;
    use) build="$root/out/switch-pgo-use"
         ls "$root"/pgo/*.gcda >/dev/null 2>&1 || { printf 'error: PGO=use: no .gcda in pgo/ (merge the streams first)\n' >&2; exit 1; } ;;
    *) printf 'error: PGO must be generate or use\n' >&2; exit 1 ;;
esac
if [ "$CENSUS" = 1 ]; then
    if [ -n "$PGO" ] || [ "$ONE_FLOAT_MODE" = 1 ]; then
        printf 'error: CENSUS=1 goes without PGO and ONE_FLOAT_MODE\n' >&2; exit 1
    fi
    build="$root/out/switch-census"
fi

log() { printf '\n==== %s ====\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

# ---------------------------------------------------------------- toolchain
[ -x "$DEVKITPRO/devkitA64/bin/aarch64-none-elf-g++" ] || die "devkitA64 not found under $DEVKITPRO (run inside the switch-dev image)"
[ -f "$DEVKITPRO/libnx/lib/libnx.a" ] || die "libnx not found under $DEVKITPRO/libnx"
if [ -z "${NVK_SDK:-}" ]; then
    nvk_lib="$(find "$DEVKITPRO" -name libvulkan.a -path '*switch*' 2>/dev/null | head -n1 || true)"
    [ -n "$nvk_lib" ] || die "mesa-switch libvulkan.a not found under $DEVKITPRO; set NVK_SDK"
    NVK_SDK="$(dirname "$(dirname "$nvk_lib")")"
fi
[ -f "$NVK_SDK/lib/libvulkan.a" ] || die "no lib/libvulkan.a under NVK_SDK=$NVK_SDK"
echo "devkitA64: $("$DEVKITPRO/devkitA64/bin/aarch64-none-elf-g++" --version | head -n1)"
echo "NVK:       $NVK_SDK/lib/libvulkan.a"
command -v cmake >/dev/null || die "cmake missing"
command -v ninja >/dev/null || die "ninja missing"

# ---------------------------------------------------------------- inputs
[ -f generated/sources.cmake ] || die "generated/ is empty: run the host stage first (tools/switch/host-stage.sh)"
[ -f out/switch-host/shader_cache.cpp ] || die "out/switch-host/shader_cache.cpp missing: run the host stage first"
[ -f thirdparty/rexglue-sdk/thirdparty/.fetched-bd833a2ab69d ] || die "SDK third-party sources missing: run the host stage first"

# GPUTEST=1: also the GPU test NRO (tools/switch/gputest), which needs devkitPro's deko3d.
GPUTEST="${GPUTEST:-0}"
# DEKO3D=1 (the default): the deko3d back end beside NVK (docs/SWITCH-deko3d.md; bd_switch_backend picks one at start).
DEKO3D="${DEKO3D:-1}"
if [ "$DEKO3D" = 1 ]; then
    [ -f out/switch-host/deko3d_shaders.cpp ] || die "out/switch-host/deko3d_shaders.cpp missing: run the host stage with DEKO3D=1"
fi
if { [ "$GPUTEST" = 1 ] || [ "$DEKO3D" = 1 ]; } && [ ! -f "$DEVKITPRO/libnx/lib/libdeko3d.a" ]; then
    log "Installing devkitPro's deko3d"
    (dkp-pacman -Sy --noconfirm deko3d || pacman -Sy --noconfirm deko3d) >/dev/null 2>&1 || true
    [ -f "$DEVKITPRO/libnx/lib/libdeko3d.a" ] || die "deko3d is not in this image and could not be installed (dkp-pacman -S deko3d)"
fi

# ---------------------------------------------------------------- build
if [ "${CLEAN:-0}" = 1 ]; then rm -rf "$build"; fi
log "Configure ($BUILD_TYPE)"
cmake -S . -B "$build" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$root/cmake/toolchains/switch-devkitA64.cmake" \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DCMAKE_CXX_SCAN_FOR_MODULES=OFF \
    -DDEVKITPRO="$DEVKITPRO" \
    -DREXGLUE_SWITCH_NVK_SDK="$NVK_SDK" \
    -DREBLUE_SWITCH_LTO="$([ "$LTO" = 1 ] && echo ON || echo OFF)" \
    -DREBLUE_HOT_IN_PLACE="$([ "$IN_PLACE" = 1 ] && echo ON || echo OFF)" \
    -DREBLUE_ONE_FLOAT_MODE="$([ "$ONE_FLOAT_MODE" = 1 ] && echo ON || echo OFF)" \
    -DREBLUE_DENORMAL_CENSUS="$([ "$CENSUS" = 1 ] && echo ON || echo OFF)" \
    -DREBLUE_SWITCH_OPT_LIBS="$([ "$OPT_LIBS" = 1 ] && echo ON || echo OFF)" \
    -DREBLUE_PGO="$PGO" -DREBLUE_PGO_DIR="$root/pgo" \
    -DREBLUE_SWITCH_GPUTEST="$([ "$GPUTEST" = 1 ] && echo ON || echo OFF)" \
    -DREBLUE_SWITCH_DEKO3D="$([ "$DEKO3D" = 1 ] && echo ON || echo OFF)"

log "Build ($JOBS jobs)"
# -k 0: keep going after a failure so one run reports every failing file.
targets="reblue"
[ "$GPUTEST" = 1 ] && targets="reblue reblue_gputest"
cmake --build "$build" --target $targets -j "$JOBS" -- -k 0

out="$root/out/switch"
mkdir -p "$out"
cp "$build/reblue.nro" "$out/"
cp "$build/reblue.elf" "$out/" 2>/dev/null || cp "$build/reblue" "$out/reblue.elf"
if [ "$GPUTEST" = 1 ]; then
    cp "$build/tools/switch/gputest/reblue_gputest.nro" "$out/"
    echo "GPU test: out/switch/reblue_gputest.nro (with gputest.bin in sdmc:/switch/reblue/)"
fi
log "Done"
echo "NRO: out/switch/reblue.nro  (copy to sdmc:/switch/reblue/)"
echo "ELF: out/switch/reblue.elf  (keep it: crash addresses resolve against it)"
