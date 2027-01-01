# cmake/switch.cmake
# Nintendo Switch (Horizon homebrew) settings. Included from the top-level
# CMakeLists.txt when the toolchain (cmake/toolchains/switch-devkitA64.cmake)
# sets REXGLUE_PLATFORM_SWITCH. See docs/SWITCH.md.
#
# The ReXGlue SDK is the Switch port from nfsmw-nx, vendored in
# thirdparty/rexglue-sdk (BSD-3-Clause, see thirdparty/rexglue-sdk/README.reblue.md).
# It provides the Horizon runtime: guest memory, exceptions, threads, clocks,
# audio, input, the libnx window and NRO packaging.

# The vendored Switch SDK, built from source (no prebuilt package exists).
if(NOT REXSDK_DIR)
    set(REXSDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/rexglue-sdk" CACHE PATH
        "Path to rexglue-sdk source tree" FORCE)
endif()

# PC-only features. None of them has a Switch implementation.
#   installer: discs are extracted on a PC (re:Blue's PC installer) and copied
#              to the SD card
#   profiling: Tracy is unavailable on Horizon
set(REBLUE_BUILD_INSTALLER OFF CACHE BOOL "Not available on Nintendo Switch" FORCE)
set(REBLUE_PROFILING OFF CACHE BOOL "Not available on Nintendo Switch" FORCE)
set(REBLUE_PSO_CAP OFF CACHE BOOL "Not available on Nintendo Switch" FORCE)

# Host-side outputs made by tools/switch/build-switch.sh before this cross
# build: the XenosRecomp shader cache (SPIR-V of the 152 game shaders) and the
# host dxc used for re:Blue's own HLSL. Neither tool can run as a Switch binary.
set(REBLUE_SWITCH_HOST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/out/switch-host" CACHE PATH
    "Output folder of the host stage (shader cache, host tools)")
set(REBLUE_SWITCH_SHADER_CACHE "${REBLUE_SWITCH_HOST_DIR}/shader_cache.cpp" CACHE FILEPATH
    "XenosRecomp output made on the host")

# NRO metadata shown in the Homebrew Menu.
set(REBLUE_SWITCH_APP_TITLE "re:Blue" CACHE STRING "NRO title")
set(REBLUE_SWITCH_APP_AUTHOR "Ad0ky" CACHE STRING "NRO author")
set(REBLUE_SWITCH_APP_ICON "${CMAKE_CURRENT_SOURCE_DIR}/res/switch/icon.jpg" CACHE FILEPATH
    "256x256 JPEG NRO icon (libnx default when missing)")

# Game data and user files on the SD card. game/ holds the files re:Blue's PC
# installer copies out of the three discs (default.xex, pack/, movie/, ...).
set(REBLUE_SWITCH_DATA_ROOT "/switch/reblue" CACHE STRING
    "SD card folder for game data, settings and logs")
add_compile_definitions(REBLUE_SWITCH_DATA_ROOT="${REBLUE_SWITCH_DATA_ROOT}")

# Code generation (the same experiments as nfsmw-nx; see its docs/toolchain.md).
# LTO on the recompiled game code, re:Blue's own, plume and the SDK libraries,
# applied in the top-level CMakeLists.txt once those targets exist. Together
# with the direct calls (tools/switch/direct_calls.py, host stage) the compiler
# can inline small game functions across files. The whole-program step reads
# ~110 MB of generated C++; nfsmw-nx's 144 MB fit in 16 GB with 2 jobs.
# The localized copies in place of the game functions, with no on/off check (src/platform/switch/hot_natives.cpp,
# REBLUE_HOT_HOOK): the renut-nx base's guide ships this form. Needs its own PGO profile.
option(REBLUE_HOT_IN_PLACE "Localized copies in place of the game functions (no bd_cpu_natives keys)" OFF)
if(REBLUE_HOT_IN_PLACE)
    add_compile_definitions(REBLUE_HOT_IN_PLACE=1)
endif()
# All game code with denormals flushed to zero (docs/SWITCH.md, "One float mode"): the FPCR switches between vector and
# scalar code go. Not exact for scalar singles that are denormal. Needs its own PGO profile. Set here, before the SDK is
# added: rex/ppc/context.h must read the same value in every library.
option(REBLUE_ONE_FLOAT_MODE "Run all game code in the flush-to-zero mode, without FPCR switches" OFF)
if(REBLUE_ONE_FLOAT_MODE)
    add_compile_definitions(REX_FPCR_ONE_MODE=1)
endif()
# A build that counts the values the option above would change (tools/switch/denormal_census.py, host stage).
option(REBLUE_DENORMAL_CENSUS "Count the denormal scalar singles of the game code (the host stage must have run with CENSUS=1)" OFF)
if(REBLUE_DENORMAL_CENSUS)
    if(REBLUE_ONE_FLOAT_MODE)
        message(FATAL_ERROR "REBLUE_DENORMAL_CENSUS counts what REBLUE_ONE_FLOAT_MODE flushes: build it with two modes")
    endif()
    add_compile_definitions(REBLUE_DENORMAL_CENSUS=1)
endif()
# REBLUE_SWITCH_LTO and REBLUE_PGO also reach plume and the SDK's libraries (top-level CMakeLists.txt). OFF: the game
# code and re:Blue's own only, as until 2026-12-30.
option(REBLUE_SWITCH_OPT_LIBS "LTO and PGO also on plume and the SDK" ON)
option(REBLUE_SWITCH_LTO "Link-time optimisation (needs a lot of RAM on the build machine)" OFF)
set(REBLUE_SWITCH_LTO_JOBS "2" CACHE STRING "Parallel LTRANS jobs for the LTO link")

# Profile-guided optimisation (docs/SWITCH.md, "Profile-guided optimisation"):
#   generate  an instrumented NRO that counts every branch of the game code and
#             re:Blue's and writes the counts to pgo/ on the SD card
#             (src/platform/switch/pgo_stream.cpp)
#   use       the counts merged on the PC (tools/switch/pgo-merge.sh) into
#             REBLUE_PGO_DIR steer the optimiser: hot code inlined and laid out
#             together, cold code kept small
# Both builds must use the same sources and options (apart from these flags),
# each in its own build folder (tools/switch/build-switch.sh picks them).
set(REBLUE_PGO "" CACHE STRING "Switch profile-guided optimisation: empty, generate or use")
set_property(CACHE REBLUE_PGO PROPERTY STRINGS "" generate use)
set(REBLUE_PGO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/pgo" CACHE PATH "Folder of the PGO profile (.gcda files)")

# Development check build (cmake/toolchains/switch-check.cmake): compiles the
# Switch code paths with a stock aarch64 Linux GCC and the libnx headers,
# links nothing.
if(REBLUE_SWITCH_CHECK_ONLY)
    message(STATUS "reblue: Switch compile check only (no NRO)")
endif()

message(STATUS "reblue: Nintendo Switch build (SDK ${REXSDK_DIR}, data ${REBLUE_SWITCH_DATA_ROOT})")
