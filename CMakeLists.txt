cmake_minimum_required(VERSION 3.20)
project(MotorStormPR
    VERSION 0.1.18
    LANGUAGES C CXX
    DESCRIPTION "Recompiled PS3 game project (ps3recomp)"
)

# ---------------------------------------------------------------------------
# Standards
# ---------------------------------------------------------------------------
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Prefer Ninja if available
if(NOT CMAKE_GENERATOR MATCHES "Ninja" AND NOT DEFINED ENV{CMAKE_GENERATOR})
    message(STATUS "Tip: use -G Ninja for faster builds")
endif()

# ---------------------------------------------------------------------------
# The two directories this project is built from
# ---------------------------------------------------------------------------
# PS3RECOMP_DIR is the toolkit checkout: include/, runtime/, libs/, tools/.
# RECOMP_DIR is where the lifter's output for THIS game lives. They are
# separate on purpose -- a port keeps its generated code in its own tree and
# points at whatever toolkit checkout it is building against:
#
#   cmake -B build -G Ninja \
#         -DPS3RECOMP_DIR=/path/to/ps3recomp \
#         -DRECOMP_DIR=/path/to/my_game/recompiled
#
if(NOT DEFINED PS3RECOMP_DIR)
    # Default: the toolkit source clone beside this file (ps3recomp/, v0.18.0)
    set(PS3RECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/ps3recomp")
endif()
get_filename_component(PS3RECOMP_DIR "${PS3RECOMP_DIR}" ABSOLUTE)

set(RECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/recompiled" CACHE PATH
    "Directory holding the lifter's output: ppu_recomp.h and the lifted sources")
get_filename_component(RECOMP_DIR "${RECOMP_DIR}" ABSOLUTE)

message(STATUS "ps3recomp SDK:   ${PS3RECOMP_DIR}")
message(STATUS "Lifted output:   ${RECOMP_DIR}")

if(NOT EXISTS "${RECOMP_DIR}/ppu_recomp.h")
    message(FATAL_ERROR
        "No ppu_recomp.h in ${RECOMP_DIR}.\n"
        "That header and the lifted sources beside it are what "
        "tools/ppu_lifter.py writes. Run the lifter, drop its output there, "
        "or point -DRECOMP_DIR= at wherever it already is.")
endif()

# The lifted translation units. A game's lift is hundreds of generated files,
# so they are globbed rather than listed; re-run CMake after a fresh lift.
file(GLOB RECOMP_SOURCES CONFIGURE_DEPENDS
    "${RECOMP_DIR}/*.c"
    "${RECOMP_DIR}/*.cpp"
)
if(NOT RECOMP_SOURCES)
    message(FATAL_ERROR
        "${RECOMP_DIR} has a ppu_recomp.h but no .c or .cpp beside it. The "
        "lifted functions and the function table live in those; without them "
        "there is nothing to run.")
endif()
list(LENGTH RECOMP_SOURCES RECOMP_SOURCE_COUNT)
message(STATUS "Lifted sources:  ${RECOMP_SOURCE_COUNT} file(s)")

# ---------------------------------------------------------------------------
# ps3recomp runtime library
# ---------------------------------------------------------------------------
# Built from source as a subdirectory rather than imported as a prebuilt
# archive. A static library carries none of its own link requirements, so an
# imported one arrives without SDL2, pthreads, the Metal frameworks or the
# Winsock/XInput imports -- the link then fails on every platform for a
# different reason. add_subdirectory hands all of that over with the target.
# Optional Epic Online Services backend for NP (ps3recomp/libs/network/np_eos.c).
# Off: no EOS code at all. On without the SDK (EOS_SDK_DIR, third_party/eos-sdk
# or ../EOS): the backend compiles as a stub and NP behaves as it does when off.
option(PORT_ENABLE_EOS "Epic Online Services backend for NP" OFF)

add_subdirectory("${PS3RECOMP_DIR}" "${CMAKE_BINARY_DIR}/ps3recomp_sdk"
                 EXCLUDE_FROM_ALL)

# ---------------------------------------------------------------------------
# The HLE NID table
# ---------------------------------------------------------------------------
# Maps each firmware import NID onto the handler in the runtime that answers
# it. A port may keep a hand-curated one beside its lift; otherwise generate
# the canonical every-module table, which is what the toolkit's own boot
# harness uses.
if(EXISTS "${RECOMP_DIR}/ppu_hle_nids.cpp")
    set(HLE_NID_TABLE "${RECOMP_DIR}/ppu_hle_nids.cpp")
    message(STATUS "HLE NID table:   ${HLE_NID_TABLE}")
else()
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    set(HLE_NID_TABLE "${CMAKE_CURRENT_BINARY_DIR}/ppu_hle_nids.cpp")
    # The generator discovers handlers from library definitions. Rebuild when
    # an existing module changes, and reconfigure when a new module is added.
    file(GLOB_RECURSE HLE_NID_SOURCES CONFIGURE_DEPENDS
        "${PS3RECOMP_DIR}/libs/*.c")
    # A removed input cannot make the output older than a remaining dependency.
    # Track the list itself so deletions also remove stale handler references.
    set(HLE_NID_SOURCE_LIST "${CMAKE_CURRENT_BINARY_DIR}/hle_nid_sources.txt")
    file(GENERATE OUTPUT "${HLE_NID_SOURCE_LIST}" CONTENT "${HLE_NID_SOURCES}\n")
    add_custom_command(
        OUTPUT "${HLE_NID_TABLE}"
        COMMAND "${Python3_EXECUTABLE}"
                "${PS3RECOMP_DIR}/tools/gen_hle_nids.py"
                --out "${HLE_NID_TABLE}" --all
        DEPENDS "${PS3RECOMP_DIR}/tools/gen_hle_nids.py"
                "${PS3RECOMP_DIR}/tools/nid_database.py"
                ${HLE_NID_SOURCES} "${HLE_NID_SOURCE_LIST}"
        COMMENT "Generating the HLE NID -> handler table")
    message(STATUS "HLE NID table:   generated (every module)")
endif()

# ---------------------------------------------------------------------------
# The game executable
# ---------------------------------------------------------------------------
# The PPU boot scaffold is compiled here rather than taken from the runtime
# library: every one of these files #includes the lifter's per-game
# ppu_recomp.h, so they can only be built against a particular lift.
set(PS3RECOMP_SCAFFOLD
    "${PS3RECOMP_DIR}/runtime/ppu/ppu_loader.cpp"
    "${PS3RECOMP_DIR}/runtime/ppu/ppu_hle.cpp"
    "${PS3RECOMP_DIR}/runtime/ppu/ppu_fs.cpp"
    "${PS3RECOMP_DIR}/runtime/ppu/ppu_sysprx.cpp"
)

# ---------------------------------------------------------------------------
# Lifted SPU images (optional)
# ---------------------------------------------------------------------------
# A title that runs SPU work gets its images lifted into <SPU_DIR>/<image>/ by
# tools/spu_lifter.py, with a registration TU generated by
# tools/build_spu_workloads.py. cellSpurs dispatches them by content
# fingerprint, so the generated table is keyed to the images THIS build ships:
# a table generated from another release registers signatures that can never
# match, which is worse than shipping none. Both the table and the job-module
# registry self-register from constructors and are therefore optional -- a tree
# that has not lifted its SPU images yet configures and links without them.
set(SPU_DIR "${CMAKE_CURRENT_SOURCE_DIR}/spu" CACHE PATH
    "Directory holding the lifted SPU images (<SPU_DIR>/<image>/spu_recomp.c)")
option(PORT_ENABLE_SPU "Compile and register the title's lifted SPU images" ON)

set(PORT_SPU_INPUTS "" CACHE STRING
    "Input files to scan for all embedded SPU ELF programs (semicolon-separated decrypted ELF/PRX/data paths)")
set(SPU_SOURCES "")
if(PORT_ENABLE_SPU AND PORT_SPU_INPUTS)
    include("${PS3RECOMP_DIR}/cmake/PS3RecompSPU.cmake")
    ps3recomp_generate_spu("${CMAKE_CURRENT_BINARY_DIR}/generated_spu" ${PORT_SPU_INPUTS})
    list(APPEND SPU_SOURCES ${SPU_GENERATED_SOURCES}
         "${PS3RECOMP_DIR}/runtime/spu/spu_dispatch_mt.c")
elseif(PORT_ENABLE_SPU)
    file(GLOB SPU_LIFTED CONFIGURE_DEPENDS "${SPU_DIR}/*/spu_recomp.c")
    if(SPU_LIFTED)
        list(LENGTH SPU_LIFTED SPU_IMAGE_COUNT)
        message(STATUS "Lifted SPU:      ${SPU_IMAGE_COUNT} image(s)")
        # The musttail indirect-branch fast path. Excluded from the runtime
        # library on purpose (see the SDK root CMakeLists): it must be built
        # here, by clang, or the tail call degrades to a plain call and a guest
        # loop that branches indirectly walks the thread stack off its guard
        # page a few thousand iterations in.
        list(APPEND SPU_SOURCES ${SPU_LIFTED}
             "${PS3RECOMP_DIR}/runtime/spu/spu_dispatch_mt.c")
        # Generated beside the lift; each is present only once its generator
        # has been run, so each is included only if it is actually here.
        foreach(gen IN ITEMS spu_workloads.c jobmods_register.c fmod_dsp_register.c taskset_policy_bytes.c)
            if(EXISTS "${SPU_DIR}/${gen}")
                list(APPEND SPU_SOURCES "${SPU_DIR}/${gen}")
            else()
                message(STATUS "  (no ${gen} -- not registered)")
            endif()
        endforeach()
    else()
        message(STATUS "Lifted SPU:      none found in ${SPU_DIR}")
    endif()
endif()

# Lua 5.4.7 (lua.org, MIT) for mod scripts (mods/<name>/main.lua).
file(GLOB LUA_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua/src/*.c")
list(FILTER LUA_SOURCES EXCLUDE REGEX "/(lua|luac)\\.c$")
add_library(lua_static STATIC ${LUA_SOURCES})
target_include_directories(lua_static PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua/src")
target_compile_definitions(lua_static PRIVATE _CRT_SECURE_NO_WARNINGS)

add_executable(${PROJECT_NAME}
    src/main.cpp
    src/stubs.cpp
    src/settings_menu.cpp
    src/prompt_glyphs.cpp
    src/trophy_popup.cpp
    src/trophy_progress.cpp
    src/drive_test.cpp
    src/shader_list.cpp
    src/mods/mod_loader.cpp
    src/online/ms_lobby.cpp
    ${PS3RECOMP_SCAFFOLD}
    ${HLE_NID_TABLE}
    ${RECOMP_SOURCES}
    ${SPU_SOURCES}
)

# PORT_HOST_MEM: the exe's own memcpy/memmove/memset/memcmp (src/host_mem.c);
# Wine's builtin CRT versions are slow C loops. No LTO, no builtins for the file.
option(PORT_HOST_MEM "Use src/host_mem.c memcpy/memmove/memset/memcmp" ON)
if(PORT_HOST_MEM AND CMAKE_C_COMPILER_ID MATCHES "Clang")
    target_sources(${PROJECT_NAME} PRIVATE src/host_mem.c)
    set_source_files_properties(src/host_mem.c PROPERTIES COMPILE_OPTIONS
        "/clang:-fno-lto;/clang:-fno-builtin;/GS-;-O2")
endif()

# src/host_env.c: cached getenv for the whole exe (Wine scans the environment
# on every call). src/host_math.c: hardware fma/fmaf for the non-FMA chunks.
if(WIN32)
    target_sources(${PROJECT_NAME} PRIVATE src/host_env.c)
endif()
if(PORT_PPU_FMA AND CMAKE_C_COMPILER_ID MATCHES "Clang")
    target_sources(${PROJECT_NAME} PRIVATE src/host_math.c)
    set_source_files_properties(src/host_math.c PROPERTIES COMPILE_OPTIONS
        "/clang:-fno-lto;/clang:-fno-builtin;-O2")
endif()

# Keep profiler address attribution tied to this executable, including static
# backend functions; a map from an older link silently mislabels samples.
if(MSVC)
    target_link_options(${PROJECT_NAME} PRIVATE "/MAP:$<TARGET_FILE_DIR:${PROJECT_NAME}>/${PROJECT_NAME}.map")
endif()

# With EOS on, copy the SDK DLL next to the exe (np_eos.c loads it at run time).
if(PORT_ENABLE_EOS AND PORT_EOS_DLL AND EXISTS "${PORT_EOS_DLL}")
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PORT_EOS_DLL}"
                "$<TARGET_FILE_DIR:${PROJECT_NAME}>")
endif()

# Texture replacements (button glyphs, textures\logo = the PCific title logo) go next to the exe,
# where the RSX backend looks for them.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/textures")
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/assets/textures"
                "$<TARGET_FILE_DIR:${PROJECT_NAME}>/textures")
endif()

# The lifted SPU sources use bare #include "spu_context.h". Scope that include
# directory (and their flags) to those TUs alone: adding it to the whole target
# changes the compile command of every lifted PPU TU, and those are large enough
# that the needless rebuild is measured in tens of minutes.
#   SPU_USE_DISPATCH_MT -- route SPU_IB_DISPATCH through the musttail path.
#   -O2                 -- the target-wide -O1 exists for the huge PPU TUs; the
#                          SPU sources are small and decode-hot, so they get
#                          full optimization. The last -O on the line wins.
if(SPU_SOURCES)
    set_source_files_properties(${SPU_SOURCES} PROPERTIES
        INCLUDE_DIRECTORIES "${PS3RECOMP_DIR}/runtime/spu"
        COMPILE_DEFINITIONS SPU_USE_DISPATCH_MT)
    if(NOT MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        # spu_helpers.h is inlined into every lifted SPU TU and picks its SIMD
        # forms (pshufb shufb, vector shifts, f64x4 float ops) from __SSE4_1__ /
        # __AVX2__. The runtime library gets -msse4.1, but these TUs got the
        # compiler's SSE2 baseline, so the Bink decoder ran the scalar byte
        # loops: ~6 fps intro video with its SPU thread pegged. The x86 forms
        # are bit-identical to the scalar ones (ps3recomp spu tests).
        # PORT_SPU_AVX2=OFF builds for a CPU without AVX2 (SSE4.1 only).
        option(PORT_SPU_AVX2 "Compile lifted SPU code with AVX2" ON)
        # PORT_SPU_OPT: -O level for lifted SPU TUs (2 default; 3 is an experiment).
        set(PORT_SPU_OPT "2" CACHE STRING "Optimization level for lifted SPU TUs")
        set(_spu_opts "-O${PORT_SPU_OPT}")
        set(PORT_SPU_TUNE "" CACHE STRING "Optional /clang:-mtune= CPU for lifted SPU TUs (experiment)")
        if(PORT_SPU_TUNE)
            list(APPEND _spu_opts "/clang:-mtune=${PORT_SPU_TUNE}")
        endif()
        include(CheckCCompilerFlag)
        check_c_compiler_flag(-msse4.1 PORT_HAS_MSSE41)
        if(PORT_HAS_MSSE41)
            list(APPEND _spu_opts "-msse4.1")
            if(PORT_SPU_AVX2)
                list(APPEND _spu_opts "-mavx2")
            endif()
        endif()
        # Every lifted SPU tail exit stores g_spu_trampoline_fn. clang-cl wraps
        # each TLS access in an on-demand init guard (a C++ thread_local feature;
        # these C TUs have no dynamic TLS init) and half the functions get a /GS
        # stack cookie. Dropping both cuts the hot job module's code by ~9%.
        # ON by default since 2026-12-04: Steam Deck driven race, 3 interleaved
        # pairs, 22.3/22.9/23.9 vs 22.1/21.8/22.1 fps (+4.6%). The SPU TUs are C
        # and have no dynamic TLS initializers, so the guards never do anything.
        option(PORT_SPU_LEAN "Lifted SPU code: no TLS init guards, no /GS cookies" ON)
        if(PORT_SPU_LEAN AND MSVC)
            list(APPEND _spu_opts "/Zc:tlsGuards-" "/GS-")
        endif()
        set_source_files_properties(${SPU_SOURCES} PROPERTIES COMPILE_OPTIONS "${_spu_opts}")
        # PORT_SPU_LS_NODIAG: compile the LS watch/probe gates out of lifted SPU
        # code (SPU_LS_WATCH/SPU_SMC_WATCH/SPU_WWS_PROBE then do nothing there).
        # ON by default since 2026-12-03: on the Steam Deck (Zen 2) the Bink
        # intro decoder is instruction-bound and this took the intro from
        # ~24 to ~56 fps average (with the small-CPU mode in main.cpp). Turn
        # it OFF for a build that needs those LS diagnostics.
        option(PORT_SPU_LS_NODIAG "Lifted SPU code: no LS diagnostics gates" ON)
        if(PORT_SPU_LS_NODIAG)
            set_property(SOURCE ${SPU_SOURCES} APPEND PROPERTY COMPILE_DEFINITIONS SPU_LS_NODIAG=1)
        endif()
        # PORT_SPU_FP_NATIVE (experiment, OFF): float add/sub/mul/fma in the
        # SPURS job modules (spu/jobmod_*) skip the extended-range check (x86
        # overflow/inf/NaN -> the SPU's per-lane exact path). Results then
        # differ from the SPU when a value leaves the IEEE single range; +0 for
        # zero results is kept. Sound (fmod_dsp_*) and the SPU tasks do leave
        # that range often, so they keep the exact path.
        option(PORT_SPU_FP_NATIVE "SPURS job modules: native float range (not exact)" OFF)
        if(PORT_SPU_FP_NATIVE)
            set(_fpn ${SPU_SOURCES})
            # PORT_SPU_FP_NATIVE_TASKS=ON: also the SPU tasks (spu/spu_task_*), which
            # main waits on each frame. Sound (fmod_dsp_*, spu_0001) stays exact.
            option(PORT_SPU_FP_NATIVE_TASKS "Also native float range in the SPU tasks" OFF)
            # PORT_SPU_FP_NATIVE_SOUND=ON: also the sound code (fmod_dsp_*, spu_000*);
            # meant for the clamped mode, which never hands the mixer an inf/NaN.
            option(PORT_SPU_FP_NATIVE_SOUND "Also native float range in the sound SPU code" OFF)
            set(_fpn_re "jobmod_")
            if(PORT_SPU_FP_NATIVE_TASKS)
                string(APPEND _fpn_re "|spu_task_")
            endif()
            list(FILTER _fpn INCLUDE REGEX "/(${_fpn_re})[^/]+/")
            # PORT_SPU_FP_EXACT_RE: lifted dirs (regex) kept on the exact path even
            # with native float on. spu_task_A96C7480 wraps an angle in a loop that
            # never ends once a native inf/NaN reaches it (the 2026-12-08 race freeze).
            set(PORT_SPU_FP_EXACT_RE "spu_task_A96C7480" CACHE STRING
                "Lifted SPU dirs (regex) that stay exact under PORT_SPU_FP_NATIVE")
            if(PORT_SPU_FP_EXACT_RE)
                list(FILTER _fpn EXCLUDE REGEX "/(${PORT_SPU_FP_EXACT_RE})/")
            endif()
            # The sound code always gets the clamped mode (SPU_FP_NATIVE=3), so the
            # mixer never sees an inf/NaN, whatever the other files use. Keep OFF:
            # on the Deck (2026-12-07) the mixer (spu_0001) then hit its own
            # HALT-ASSERT (heqi pc 0x3810C) a minute into a race and the game aborted.
            if(PORT_SPU_FP_NATIVE_SOUND)
                set(_fpn_snd ${SPU_SOURCES})
                list(FILTER _fpn_snd INCLUDE REGEX "/(fmod_dsp_|spu_000)[^/]+/")
                set_property(SOURCE ${_fpn_snd} APPEND PROPERTY COMPILE_DEFINITIONS SPU_FP_NATIVE=3)
            endif()
            # PORT_SPU_FP_NATIVE_CLAMP=ON: out-of-range results become +-FLT_MAX, NaN +0
            # (SPU_FP_NATIVE=3) instead of x86 inf/NaN.
            option(PORT_SPU_FP_NATIVE_CLAMP "Clamp native float results to the finite range" OFF)
            # PORT_SPU_FP_NATIVE_DIAG=ON: also log, per file, results the exact path would fix.
            option(PORT_SPU_FP_NATIVE_DIAG "Log out-of-range float results (PORT_SPU_FP_NATIVE)" OFF)
            if(PORT_SPU_FP_NATIVE_DIAG)
                set_property(SOURCE ${_fpn} APPEND PROPERTY COMPILE_DEFINITIONS SPU_FP_NATIVE=2)
            elseif(PORT_SPU_FP_NATIVE_CLAMP)
                set_property(SOURCE ${_fpn} APPEND PROPERTY COMPILE_DEFINITIONS SPU_FP_NATIVE=3)
            else()
                set_property(SOURCE ${_fpn} APPEND PROPERTY COMPILE_DEFINITIONS SPU_FP_NATIVE=1)
            endif()
        endif()
    endif()
endif()

# app.rc carries the icon, the version block and the manifest, and needs a
# resource compiler. Listing it as a source on a host that has none is not a
# link error, it is a "no rule to make" for a file nothing can consume.
# PORT_APP_RC=OFF leaves it out: the installers rebuild that way when the resource
# compiler fails (GitHub #14), since the game plays the same with a generic icon.
option(PORT_APP_RC "Embed app.rc (window icon, version info)" ON)
if(WIN32 AND PORT_APP_RC AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/app.rc")
    target_sources(${PROJECT_NAME} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/app.rc")
endif()

target_include_directories(${PROJECT_NAME} PRIVATE
    "${RECOMP_DIR}"                            # the generated ppu_recomp.h
    "${PS3RECOMP_DIR}/include"
    "${PS3RECOMP_DIR}/runtime/ppu"
    "${PS3RECOMP_DIR}/runtime/spu"
    "${PS3RECOMP_DIR}/runtime/memory"
    "${PS3RECOMP_DIR}/runtime/syscalls"
    "${PS3RECOMP_DIR}/runtime/platform"        # win32_compat.h and friends
    "${PS3RECOMP_DIR}/libs/video"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(${PROJECT_NAME} PRIVATE
    ps3recomp_runtime
    lua_static
)

# The runtime is C++, and on Apple also Objective-C. Letting CMake infer the
# link language from the generated C would leave the C++ standard library out.
set_target_properties(${PROJECT_NAME} PROPERTIES LINKER_LANGUAGE CXX)

# Windows system import libraries. dbghelp symbolizes crash-handler addresses
# against the PDB, user32 and gdi32 are what the backend's window and its GDI
# present are made of, and winmm is timeBeginPeriod. None of the four names
# anything a POSIX linker can find; the D3D12 backend's own imports come in
# through the #pragma comment(lib) in libs/video/rsx_d3d12_backend.c.
if(WIN32)
    target_link_libraries(${PROJECT_NAME} PRIVATE
        dbghelp
        user32
        gdi32
        winmm
    )
endif()

# ---------------------------------------------------------------------------
# Compiler-specific flags
# ---------------------------------------------------------------------------
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    # clang-cl reads -Wall as -Weverything: about 90 MB of warnings per build. Off there. The
    # SPU function tables need the pointer type mismatch allowed (an error by default in C).
    if(MSVC)
        target_compile_options(${PROJECT_NAME} PRIVATE -w -Wno-incompatible-function-pointer-types)
    else()
        target_compile_options(${PROJECT_NAME} PRIVATE -Wall -Wextra -Wno-unused-parameter)
    endif()
    target_compile_options(${PROJECT_NAME} PRIVATE
        -fno-strict-aliasing
        # The lift spells PPC arithmetic as signed C arithmetic, which must wrap;
        # without this, clang exploits overflow UB (e.g. folds "x*x < 0" to false).
        -fwrapv
        # The target-wide -O1 the SPU note above relies on, for a build whose
        # configuration sets no optimisation level (no CMAKE_BUILD_TYPE, or one
        # CMake has no defaults for). Without it every lifted PPU TU compiled at
        # -O0: each static inline helper (ppc_rlw64, vmx_w, vm_read32_inl) is a
        # real call that spills to the stack, and those calls were most of the
        # PPU thread's profile. -O1 keeps the huge TUs' build time sane. Debug
        # and the optimised configurations keep their own levels.
        $<$<NOT:$<CONFIG:Debug,Release,RelWithDebInfo,MinSizeRel>>:-O1>
    )
elseif(MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE
        /W3 /wd4100 /wd4244 /wd4267
        /Zc:__cplusplus         # report correct __cplusplus value
        # ppu_recomp.h defines PPU_FENCE, the lowering of the guest's
        # sync/lwsync/eieio/isync, and in C that is <stdatomic.h>. The lifter
        # writes C++ by default, but --single-file writes ppu_recomp.c, and a
        # port that took it would not compile without this. The runtime's own
        # build already carries the same flag for the same reason.
        /experimental:c11atomics
    )
    target_compile_definitions(${PROJECT_NAME} PRIVATE
        _CRT_SECURE_NO_WARNINGS
    )
endif()

# The lifted translation units are machine-generated and can run to hundreds of
# thousands of lines each, so they get their own flags:
#
#   - warnings off. They are about generated code and nobody will act on them,
#     and at this volume they bury the diagnostics that matter.
#   - no floating-point contraction. arm64 fuses a multiply and an add by
#     default; a PPC fmadd is spelt as one where the lifter means one.
#   - /bigobj on MSVC. A single lifted file routinely passes the 65,536-section
#     limit of the default object format.
if(MSVC)
    set_source_files_properties(${RECOMP_SOURCES} PROPERTIES
        COMPILE_OPTIONS "/w;/bigobj")
    # The only thread-local the lifted code touches is g_trampoline_fn, which is
    # constant-initialised, so the on-demand TLS init guard on every access is
    # dead weight (~20% of a chunk's code). Same reasoning as the SPU block.
    set_property(SOURCE ${RECOMP_SOURCES} APPEND PROPERTY COMPILE_OPTIONS
                 "/Zc:tlsGuards-" "/GS-")
else()
    set_source_files_properties(${RECOMP_SOURCES} PROPERTIES
        COMPILE_OPTIONS "-w;-ffp-contract=off")
endif()

# Guest loads and stores in the lifted PPU code without a range check: the
# null page is read-only and main.cpp's commit handler drops stores into it
# (see ppu_recomp.h). Read/store diagnostics need it off.
if(WIN32)
    option(PORT_PPU_FASTMEM "Lifted PPU loads/stores without range checks (needs the dev ppu_recomp.h)" OFF)
    if(PORT_PPU_FASTMEM)
        target_compile_definitions(${PROJECT_NAME} PRIVATE PORT_PPU_FASTMEM=1)
    endif()
endif()

# Optional FMA lowering for the measured hot PPU chunks. Explicit fmaf() calls
# retain their IEEE result; no fast-math or implicit multiply/add fusion. This
# build requires an AVX/FMA-capable host and checks it before guest execution.
option(PORT_PPU_FMA "Use hardware FMA in the profiled PPU chunks (AVX/FMA host)" ON)
set(PORT_PPU_FMA_CHUNKS "000;001;002;003;005;006;007;008;009;010;011;013;017;019;021;022;023;028;029;030;031;032;033;034;035;048;049;098;099;100;101;117" CACHE STRING
    "Lifted PPU chunk numbers compiled with hardware FMA")
# Converted PPU code (installer/common/ppu_native.py) is cut into files differently: all of them.
if(EXISTS "${RECOMP_DIR}/ppu_nat.h")
    set(PORT_PPU_FMA_CHUNKS "")
    file(GLOB _nat_files "${RECOMP_DIR}/ppu_recomp_*.cpp")
    foreach(_nat_file IN LISTS _nat_files)
        string(REGEX REPLACE ".*ppu_recomp_([0-9]+)\\.cpp$" "\\1" _nat_number "${_nat_file}")
        list(APPEND PORT_PPU_FMA_CHUNKS "${_nat_number}")
    endforeach()
endif()
set(PORT_PPU_FMA_OPT_LEVEL "2" CACHE STRING "Optimization level for the selected FMA chunks (1, 2, 3 or s = size)")
if(PORT_PPU_FMA)
    if(NOT PORT_PPU_FMA_OPT_LEVEL MATCHES "^[123s]$")
        message(FATAL_ERROR "PORT_PPU_FMA_OPT_LEVEL must be 1, 2, 3 or s")
    endif()
    if(NOT (MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "Clang"))
        message(FATAL_ERROR "PORT_PPU_FMA is currently verified with x64 clang-cl only")
    endif()
    # clang-cl has no -O3 spelling; pass it to the clang driver directly.
    if(PORT_PPU_FMA_OPT_LEVEL STREQUAL "3")
        set(_fma_opt_flag "/clang:-O3")
    else()
        set(_fma_opt_flag "-O${PORT_PPU_FMA_OPT_LEVEL}")
    endif()
    foreach(_fma_chunk IN LISTS PORT_PPU_FMA_CHUNKS)
        set(_fma_source "${RECOMP_DIR}/ppu_recomp_${_fma_chunk}.cpp")
        if(NOT EXISTS "${_fma_source}")
            message(FATAL_ERROR "Missing FMA chunk: ${_fma_source}")
        endif()
        set_property(SOURCE "${_fma_source}" APPEND PROPERTY COMPILE_OPTIONS
                     "${_fma_opt_flag}" "-mfma" "/clang:-ffp-contract=off")
    endforeach()
    set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp" APPEND
                 PROPERTY COMPILE_DEFINITIONS PORT_PPU_FMA=1)
    message(STATUS "Hardware FMA PPU chunks: ${PORT_PPU_FMA_CHUNKS}")
endif()

# Optional native SPU single-precision arithmetic with exact integer fixups.
# Runtime activation additionally requires SPU_FLOAT_RZ=1; default remains off.
option(PORT_SPU_NATIVE_RZ "Compile native SPU rounding-mode helpers (AVX2/FMA host)" OFF)
option(PORT_SPU_ASSUME_RZ "Specialize lifted SPU code for always-on native RZ mode" ${PORT_SPU_NATIVE_RZ})
if(PORT_SPU_ASSUME_RZ AND NOT PORT_SPU_NATIVE_RZ)
    message(FATAL_ERROR "PORT_SPU_ASSUME_RZ requires PORT_SPU_NATIVE_RZ")
endif()
if(PORT_SPU_NATIVE_RZ)
    if(NOT (MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "Clang"))
        message(FATAL_ERROR "PORT_SPU_NATIVE_RZ is currently verified with x64 clang-cl only")
    endif()
    set_property(SOURCE ${SPU_SOURCES} APPEND PROPERTY COMPILE_OPTIONS
                 -mfma "/clang:-ffp-contract=off")
    set_property(SOURCE ${SPU_SOURCES} APPEND PROPERTY COMPILE_DEFINITIONS SPU_X86_NATIVE_RZ=1)
    if(PORT_SPU_ASSUME_RZ)
        set_property(SOURCE ${SPU_SOURCES} APPEND PROPERTY COMPILE_DEFINITIONS SPU_X86_NATIVE_RZ_ASSUME=1)
        set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp" APPEND
                     PROPERTY COMPILE_DEFINITIONS PORT_SPU_NATIVE_RZ_ASSUME=1)
    endif()
    file(GLOB _spu_native_runtime "${PS3RECOMP_DIR}/runtime/spu/*.c")
    set_property(SOURCE ${_spu_native_runtime} TARGET_DIRECTORY ps3recomp_runtime APPEND
                 PROPERTY COMPILE_OPTIONS -mavx2 -mfma "/clang:-ffp-contract=off")
    set_property(SOURCE ${_spu_native_runtime} TARGET_DIRECTORY ps3recomp_runtime APPEND
                 PROPERTY COMPILE_DEFINITIONS SPU_X86_NATIVE_RZ=1)
    set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp" APPEND
                 PROPERTY COMPILE_DEFINITIONS PORT_SPU_NATIVE_RZ=1)
endif()

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------
install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION bin)

# ---------------------------------------------------------------------------
# The window launcher (macOS)
# ---------------------------------------------------------------------------
# A title that replaces its executable (sys_game_process_exitspawn, done by a
# port as an exec) loses its window with the old process image. The launcher
# holds the window for the whole session instead: it runs the port with
# PS3RECOMP_HOST_SURFACES set, the Metal backend renders into IOSurfaces it
# shares (libs/video/rsx_host_surface.h), and the image an exec brings up
# attaches to the same window again. One Objective-C file and no runtime
# library, so it builds in seconds:
#
#   ./MyGameRecomp_window [--title T] [--size WxH] -- ./MyGameRecomp <args>
if(APPLE)
    enable_language(OBJC)
    add_executable(${PROJECT_NAME}_window "${PS3RECOMP_DIR}/tools/host_window/host_window.m")
    target_include_directories(${PROJECT_NAME}_window PRIVATE "${PS3RECOMP_DIR}/libs/video")
    target_compile_definitions(${PROJECT_NAME}_window PRIVATE HOST_WINDOW_TITLE="${PROJECT_NAME}")
    target_compile_options(${PROJECT_NAME}_window PRIVATE -fobjc-arc -Wall -Wextra -Wno-unused-parameter)
    target_link_libraries(${PROJECT_NAME}_window PRIVATE
        "-framework AppKit" "-framework Metal" "-framework QuartzCore" "-framework IOSurface")
    install(TARGETS ${PROJECT_NAME}_window RUNTIME DESTINATION bin)
endif()

# Optional local profile-guided code generation. Both stages retain the same
# arithmetic options; only branch weights/inlining/layout come from training.
set(PORT_PROFILE_MODE "OFF" CACHE STRING "Local profile mode: OFF, GENERATE, USE")
set_property(CACHE PORT_PROFILE_MODE PROPERTY STRINGS OFF GENERATE USE)
set(PORT_PROFILE_DATA "" CACHE FILEPATH "Merged LLVM profdata used in USE mode")
if(NOT PORT_PROFILE_MODE STREQUAL "OFF")
    if(NOT (MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND CMAKE_SIZEOF_VOID_P EQUAL 8))
        message(FATAL_ERROR "Local profiling is verified with x64 clang-cl only")
    endif()
    if(PORT_PROFILE_MODE STREQUAL "GENERATE")
        set(_profile_flag "-fprofile-instr-generate")
        get_filename_component(_llvm_bin "${CMAKE_C_COMPILER}" DIRECTORY)
        file(GLOB _profile_libs "${_llvm_bin}/../lib/clang/*/lib/windows/clang_rt.profile-x86_64.lib")
        if(NOT _profile_libs)
            message(FATAL_ERROR "Installed LLVM profile runtime was not found")
        endif()
        list(SORT _profile_libs COMPARE NATURAL ORDER DESCENDING)
        list(GET _profile_libs 0 _profile_lib)
        target_link_libraries(${PROJECT_NAME} PRIVATE "${_profile_lib}")
        set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp" APPEND
                     PROPERTY COMPILE_DEFINITIONS PORT_PROFILE_GENERATE=1)
    elseif(PORT_PROFILE_MODE STREQUAL "USE")
        if(NOT EXISTS "${PORT_PROFILE_DATA}")
            message(FATAL_ERROR "PORT_PROFILE_DATA must name an existing merged profile")
        endif()
        set(_profile_flag "-fprofile-instr-use=${PORT_PROFILE_DATA}")
    else()
        message(FATAL_ERROR "PORT_PROFILE_MODE must be OFF, GENERATE or USE")
    endif()
    # Give helpers in identically named generated files unique profile names.
    set(_profile_opts "${_profile_flag}" "/clang:-funique-internal-linkage-names")
    # PORT_PROFILE_WIDE: profile the whole executable -- every PPU chunk, the
    # PPU runtime, main.cpp and the ps3recomp runtime library -- instead of the
    # SPU code, the FMA PPU chunks and four runtime files below.
    option(PORT_PROFILE_WIDE "Profile-guided code for the whole executable" OFF)
    if(PORT_PROFILE_WIDE)
    target_compile_options(${PROJECT_NAME} PRIVATE ${_profile_opts})
    target_compile_options(ps3recomp_runtime PRIVATE ${_profile_opts})
    else()
    set_property(SOURCE ${SPU_SOURCES} APPEND PROPERTY COMPILE_OPTIONS ${_profile_opts})
    foreach(_chunk IN LISTS PORT_PPU_FMA_CHUNKS)
        set_property(SOURCE "${RECOMP_DIR}/ppu_recomp_${_chunk}.cpp"
                     APPEND PROPERTY COMPILE_OPTIONS ${_profile_opts})
    endforeach()
    set(_profile_runtime
        "${PS3RECOMP_DIR}/libs/video/rsx_d3d12_backend.c"
        "${PS3RECOMP_DIR}/runtime/spu/spu_channels.c"
        "${PS3RECOMP_DIR}/runtime/spu/spu_coherency.c"
        "${PS3RECOMP_DIR}/runtime/spu/spu_drain.c")
    set_property(SOURCE ${_profile_runtime} TARGET_DIRECTORY ps3recomp_runtime APPEND
                 PROPERTY COMPILE_OPTIONS ${_profile_opts})
    endif()
endif()

option(PORT_THINLTO_SPU "ThinLTO for lifted SPU jobs and the SPU runtime only" OFF)
if(PORT_THINLTO_SPU)
    file(GLOB _spu_lto_runtime "${PS3RECOMP_DIR}/runtime/spu/*.c")
    set_property(SOURCE ${SPU_SOURCES} APPEND PROPERTY COMPILE_OPTIONS "/clang:-flto=thin")
    set_property(SOURCE ${_spu_lto_runtime} TARGET_DIRECTORY ps3recomp_runtime APPEND
                 PROPERTY COMPILE_OPTIONS "/clang:-flto=thin")
    option(PORT_THINLTO_RUNTIME "Also ThinLTO the whole ps3recomp runtime and main.cpp" OFF)
    if(PORT_THINLTO_RUNTIME)
        target_compile_options(ps3recomp_runtime PRIVATE "/clang:-flto=thin")
        set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp" APPEND
                     PROPERTY COMPILE_OPTIONS "/clang:-flto=thin")
    endif()
    option(PORT_THINLTO_ALL "ThinLTO the whole executable incl. recompiled PPU chunks" OFF)
    if(PORT_THINLTO_ALL)
        target_compile_options(${PROJECT_NAME} PRIVATE "/clang:-flto=thin")
        target_compile_options(ps3recomp_runtime PRIVATE "/clang:-flto=thin")
    endif()
    # ExtTSP basic-block layout in ThinLTO codegen (profile-driven, aims at
    # i-cache locality). The Deck's main thread stalls on instruction fetch
    # in 59% of its cycles (HANDOFF 2026-12-06).
    option(PORT_EXT_TSP "ExtTSP block placement at ThinLTO codegen" OFF)
    if(PORT_EXT_TSP)
        target_link_options(MotorStormPR PRIVATE "/mllvm:-enable-ext-tsp-block-placement=true")
    endif()
    # Hot-first function layout from Deck profiles (tools/deck_order.py): the
    # hot set otherwise spreads over ~370 MB of .text (iTLB / i-cache misses).
    set(PORT_LINK_ORDER "" CACHE FILEPATH "lld-link /order file, hottest functions first")
    if(PORT_LINK_ORDER)
        target_link_options(MotorStormPR PRIVATE "/order:@${PORT_LINK_ORDER}" "/ignore:4037")
        set_property(TARGET MotorStormPR APPEND PROPERTY LINK_DEPENDS "${PORT_LINK_ORDER}")
    endif()
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/thinlto-cache")
    target_link_options(MotorStormPR PRIVATE "/opt:lldltojobs=all"
                        "/lldltocache:${CMAKE_BINARY_DIR}/thinlto-cache")
endif()
option(PORT_PPU_VMX_FMA4 "Use exact four-lane VMX FMA in the selected FMA chunks" OFF)
if(PORT_PPU_VMX_FMA4)
    if(NOT (PORT_PPU_FMA AND MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "Clang"))
        message(FATAL_ERROR "Four-lane VMX requires the verified clang-cl PPU FMA build")
    endif()
    foreach(_chunk IN LISTS PORT_PPU_FMA_CHUNKS)
        set_property(SOURCE "${RECOMP_DIR}/ppu_recomp_${_chunk}.cpp"
                     APPEND PROPERTY COMPILE_OPTIONS "-msse4.1"
                     "/FI${PS3RECOMP_DIR}/runtime/ppu/ppu_vmx_fma4.h")
    endforeach()
    set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp" APPEND
                 PROPERTY COMPILE_DEFINITIONS PORT_PPU_VMX_FMA4=1)
endif()

# Launcher: a small Win32 window for mods, cheats, screen, FPS and volume that
# starts tools/play60.ps1. It is written to the project root next to play.bat.
if(WIN32)
    add_executable(MotorStormLauncher WIN32 src/launcher/launcher.cpp src/launcher/launcher.rc)
    target_compile_definitions(MotorStormLauncher PRIVATE UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(MotorStormLauncher PRIVATE comctl32 shell32 user32 gdi32)
    set_target_properties(MotorStormLauncher PROPERTIES
        CXX_STANDARD 17
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_CURRENT_SOURCE_DIR}"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_CURRENT_SOURCE_DIR}"
        MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()
