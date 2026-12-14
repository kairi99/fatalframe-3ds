cmake_minimum_required(VERSION 3.20)
# Usage:
#   3DS:      cmake -S port -B build/port/3ds -G Ninja -DCMAKE_TOOLCHAIN_FILE="$PWD/port/cmake/toolchain-3ds.cmake" -DPORT_BK=c3d -DPORT_EE_HEAP=ON
#             (the toolchain path must be absolute)
# Build: ninja -C <builddir> zero3ds
set(PORT_TARGET "3ds" CACHE STRING "3ds")
project(fatal_frame_port C)

get_filename_component(PORT_ROOT "${CMAKE_CURRENT_LIST_DIR}" ABSOLUTE)
set(HIMURO "${PORT_ROOT}/../third_party/Himuro" CACHE PATH "Himuro checkout (compiled in place)")

if(PORT_TARGET STREQUAL "3ds")
  set(PORT_ARCH_FLAGS -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft -mword-relocations -ffp-contract=off)
  set(PORT_TARGET_DEFS __3DS__ PORT_TARGET_3DS)
  # ---- task 6.33: compiler-settings experiment (3DS only). Defaults reproduce the old command lines exactly (-O2 -g, no LTO, no PGO).
  # Nothing below may change a float result: no -ffast-math family, -ffp-contract=off and every correctness flag stay on every command line.
  #   PORT_OPT    2 | 3           optimisation level of every port and game object (and of the LTO link)
  #   PORT_LTO    ON | OFF        -flto=auto over game, hal, render, platform, bk_c3d, iopsound, unit tests (libctru/citro3d stay as they are)
  #   PORT_EXTRA  list of: gc align ipapta prefetch   (gc = -ffunction-sections -fdata-sections, the link already has --gc-sections)
  #   PORT_PGO    OFF | gen | use   gen: instrumented build, gcda files go to sdmc:/pgo; use: -fprofile-use from PORT_PGO_DIR
  set(PORT_OPT "2" CACHE STRING "3DS optimisation level: 2 | 3")
  option(PORT_LTO "3DS: link-time optimisation (task 6.33)" OFF)
  set(PORT_EXTRA "" CACHE STRING "3DS extra optimisation flags (task 6.33): gc align ipapta prefetch")
  set(PORT_PGO "OFF" CACHE STRING "3DS profile guided optimisation: OFF | gen | use (task 6.33)")
  set(PORT_PGO_DIR "" CACHE PATH "directory with the .gcda files for PORT_PGO=use")
  set(PORT_OPT_LEVEL -O${PORT_OPT})
  set(PORT_VARIANT_FLAGS "")
  foreach(x ${PORT_EXTRA})
    if(x STREQUAL "gc")
      list(APPEND PORT_VARIANT_FLAGS -ffunction-sections -fdata-sections)
    elseif(x STREQUAL "align")
      list(APPEND PORT_VARIANT_FLAGS -falign-functions=32)   # ARM11 cache line is 32 bytes
    elseif(x STREQUAL "ipapta")
      list(APPEND PORT_VARIANT_FLAGS -fipa-pta)
    elseif(x STREQUAL "prefetch")
      list(APPEND PORT_VARIANT_FLAGS -fprefetch-loop-arrays)  # ARM11 has PLD
    else()
      message(FATAL_ERROR "PORT_EXTRA: unknown item ${x}")
    endif()
  endforeach()
  if(PORT_LTO)
    list(APPEND PORT_VARIANT_FLAGS -flto=auto -fno-fat-lto-objects)
  endif()
  if(PORT_PGO STREQUAL "gen")
    # prefer-atomic: three threads share the counters; sdmc:/pgo must exist on the card
    list(APPEND PORT_VARIANT_FLAGS -fprofile-generate -fprofile-update=prefer-atomic -fprofile-dir=sdmc:/pgo)
  elseif(PORT_PGO STREQUAL "use")
    list(APPEND PORT_VARIANT_FLAGS -fprofile-use=${PORT_PGO_DIR} -fprofile-correction -Wno-missing-profile -fprofile-partial-training)
  elseif(NOT PORT_PGO STREQUAL "OFF")
    message(FATAL_ERROR "PORT_PGO must be OFF, gen or use")
  endif()
  # the same correctness flags again on the link line: under LTO the code is generated there (lto-wrapper merges only part of the per-object options)
  set(PORT_LTO_LINK_FLAGS "")
  if(PORT_LTO)
    set(PORT_LTO_LINK_FLAGS ${PORT_OPT_LEVEL} -fsigned-char -fno-short-enums -fno-strict-aliasing -fwrapv -fno-aggressive-loop-optimizations -ftrivial-auto-var-init=zero -fno-builtin-sqrtf -fcommon)
  endif()
  list(APPEND PORT_ARCH_FLAGS ${PORT_VARIANT_FLAGS})
else()
  message(FATAL_ERROR "unknown PORT_TARGET ${PORT_TARGET}")
endif()
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# 3DS fallback variant (task 2.1b): the big emulated-memory blocks are allocated at start-up instead of living in .bss.
option(PORT_EE_HEAP "allocate EE RAM / far block / GS memory / IOP RAM / sound RAM in the heap" OFF)
if(PORT_CIA AND NOT PORT_EE_HEAP)   # a HOME-menu build without it hangs at the splash screen on the console
  message(FATAL_ERROR "PORT_CIA needs -DPORT_EE_HEAP=ON")
endif()
if(PORT_EE_HEAP)
  add_compile_definitions(PORT_EE_HEAP=1)
endif()

# Task 6.0 profiling build (default OFF: no code or behaviour change anywhere). ON: -DPORT_PROF everywhere (scoped timers,
# software-VU0 counters, per-site timing; port/hal/prof.[ch]) and -finstrument-functions on the translation units that hold the
# functions listed in prof.c (PROF_FUNCS). Functions matching PORT_PROF_EXCLUDE (substring match, GCC rule) get no hook.
option(PORT_PROF "scoped-timer profiling build (task 6.0)" OFF)
# (the game files hold static-inline Vu0* helpers; libvu0.c defines sceVu0*, which contains the substring "Vu0", so the lists differ)
set(PORT_PROF_EXCLUDE_GAME "pvu0_,port_vu0_,pfp_,port_ee_,Vu0,copy_skinned_data,load_matrix_,getObjWrk,GetSgCalclen,AppendDma,PosInAreaJudgeSub" CACHE STRING "game functions without hook (comma separated, substring match)")
set(PORT_PROF_EXCLUDE_HAL "pvu0_,port_vu0_,pfp_,port_ee_,vu_,gfx_hw_ptr,R32" CACHE STRING "HAL functions without hook")
if(PORT_PROF)
  add_compile_definitions(PORT_PROF=1)
endif()

# Task 6.1 (native fast paths of the software-VU0 sites, see port/compat/port_vu0_fast.h and docs/phase6/6.1-native-vu0.md).
# The fast paths are always compiled in; these options select debug/measurement variants (all OFF by default).
option(PORT_VU0_NOFAST "generic software VU0 only (pre-6.1 behaviour)" OFF)
option(PORT_VU0_STATS "count fast-path executions and fallbacks per site (printed at exit on Linux, ZERO_VU0_STATS=1 for the table)" OFF)
option(PORT_BBOX_XCHECK "task 6.23: every CheckBoundingBox also runs the old path and compares result and written state (mismatches counted, printed at exit)" OFF)
foreach(o PORT_VU0_NOFAST PORT_VU0_STATS PORT_BBOX_XCHECK)
  if(${o})
    string(REPLACE "PORT_VFP11_MODEL_HOST" "PORT_VFP11_MODEL" d "${o}")
    add_compile_definitions(${d}=1)
  endif()
endforeach()

# every EE-side TU; src/os/iop is MIPS R3000 IOP code, out of scope
file(GLOB_RECURSE GAME_SRCS CONFIGURE_DEPENDS "${HIMURO}/src/*.c")
list(FILTER GAME_SRCS EXCLUDE REGEX "/src/os/iop/")
list(SORT GAME_SRCS)

add_library(game OBJECT ${GAME_SRCS})
target_include_directories(game BEFORE PRIVATE
  "${PORT_ROOT}/compat"          # compat headers first
  "${HIMURO}/src" "${HIMURO}/include"
  "${HIMURO}/config/us/include")  # extracted game data headers (data/*.h), made by `make us-extract-data`
target_compile_definitions(game PRIVATE
  TARGET_NATIVE BUILD_US_VERSION MATCHING_DECOMP ${PORT_TARGET_DEFS})
target_compile_options(game PRIVATE
  ${PORT_ARCH_FLAGS}
  -std=gnu89            # K&R-era code: implicit int/decls, no C99 keyword clashes (bool etc.)
  -fsigned-char         # EE char is signed; ARM default is unsigned
  -fno-short-enums      # EE enums are int; arm-none-eabi default is -fshort-enums (measured)
  -fno-strict-aliasing  # code type-puns through casts/unions (ee-gcc 2.9 had no TBAA)
  -fwrapv               # signed overflow wraps on MIPS
  -fno-aggressive-loop-optimizations  # decomp reads one element past arrays (e.g. ig_map.c:1188 floor_exist[][4]); keep loops literal
  -fno-builtin-sqrtf                  # task 2.1: sqrtf() must reach hal/libc_ps2.c (round-to-nearest, as the ELF); GCC would inline sqrtss/vsqrt, which rounds like the FPU mode (toward zero)
  -ftrivial-auto-var-init=zero        # task 2.1: stack locals the game never initialises (padding words in VU1 packets, found by the Linux-vs-ARM trace hash) must not carry host garbage into the trace
  -fcommon              # tentative definitions in headers (gcc>=10 defaults to -fno-common)
  ${PORT_OPT_LEVEL} -g
  -include port_force.h
  -Wno-pointer-sign -Wno-incompatible-pointer-types -Wno-int-conversion -Werror=return-type -Werror=return-mismatch
  -Wno-unused -Wno-parentheses -Wno-comment -Wno-implicit-int -Wno-format -Wno-main)

# support objects owned by the port (EE RAM block etc.)
add_library(port_support OBJECT hal/ee_ram.c)
target_include_directories(port_support BEFORE PRIVATE "${PORT_ROOT}/compat")
target_compile_options(port_support PRIVATE ${PORT_ARCH_FLAGS} ${PORT_OPT_LEVEL} -g)
target_compile_definitions(port_support PRIVATE TARGET_NATIVE ${PORT_TARGET_DEFS})

# ---- HAL core + headless driver (task 1.3) ----
# The game's main() is renamed so the platform driver owns `main`; hal_boot() (boot.c) calls game_main().
set_source_files_properties("${HIMURO}/src/main/main.c" PROPERTIES COMPILE_DEFINITIONS "main=game_main")
# Every hal/*.c except ee_ram.c (compiled in port_support) is picked up, so other tasks' files link in
# automatically; they override the weak stubs of stubs_weak.c.
file(GLOB HAL_SRCS CONFIGURE_DEPENDS "${PORT_ROOT}/hal/*.c")
list(FILTER HAL_SRCS EXCLUDE REGEX "/hal/ee_ram\\.c$")
add_library(hal OBJECT ${HAL_SRCS})
set_source_files_properties("${PORT_ROOT}/hal/skin_kernels.c" PROPERTIES COMPILE_DEFINITIONS SKB_GAME)   # task 7.23: the benchmark kernel K0 calls the game's calc_skinned_data
if(PORT_LTO)  # 3ds: option PORT_LTO; linux32 (task 6.41): -DPORT_LTO=ON -DCMAKE_C_FLAGS="-flto=auto -fno-fat-lto-objects"
  # LTO cannot merge these: the game declares the VU1 microprogram symbols as data (extern u_int X[]), these two files define them as (weak) functions.
  # They stay ordinary objects (-fno-lto); the linker still resolves the names. See docs/phase6/6.33-compiler-settings.md.
  set_source_files_properties("${PORT_ROOT}/hal/stubs_weak.c" "${PORT_ROOT}/hal/vu1_progs.c" PROPERTIES COMPILE_OPTIONS "-fno-lto")
endif()
target_include_directories(hal BEFORE PRIVATE "${PORT_ROOT}/compat" "${PORT_ROOT}/platform" "${HIMURO}/src" "${HIMURO}/include" "${HIMURO}/config/us/include")
# _POSIX_C_SOURCE: keeps glibc from defining u_long/u_int (BSD types) that clash with the game's typedefs
target_compile_definitions(hal PRIVATE TARGET_NATIVE BUILD_US_VERSION MATCHING_DECOMP _POSIX_C_SOURCE=200809L _FILE_OFFSET_BITS=64 ${PORT_TARGET_DEFS})
# same flags as the game (HAL contract), but warn on real problems
target_compile_options(hal PRIVATE ${PORT_ARCH_FLAGS} -std=gnu89 -fsigned-char -fno-short-enums -fno-strict-aliasing
  -fwrapv -fcommon -ftrivial-auto-var-init=zero -fno-builtin-sqrtf ${PORT_OPT_LEVEL} -g -include port_force.h -Wall -Wno-unused -Wno-parentheses -Wno-implicit-int)
target_compile_options(hal PRIVATE $<$<STREQUAL:${PORT_TARGET},linux32>:-msse2> $<$<STREQUAL:${PORT_TARGET},linux32>:-mfpmath=sse> -ffp-contract=off) # 1.4a: SSE math (no x87 double rounding), no FMA fusion; see docs/phase1/1.4a-libvu0.md

# ---- render core (task 2.2): portable C, game ABI flags, no game headers, no libctru. Compiled for both targets; linked into
# zero_headless (Linux, with the draw-list backend). The 3DS link does not include it until task 2.4 adds the citro3d backend.
add_library(render_core OBJECT render/render.c render/texcache.c render/texconv.c render/vu1hle.c render/vu1sw.c)
target_include_directories(render_core PRIVATE "${PORT_ROOT}/platform" "${PORT_ROOT}/hal" "${PORT_ROOT}/render")
target_compile_definitions(render_core PRIVATE ${PORT_TARGET_DEFS})
target_compile_options(render_core PRIVATE ${PORT_ARCH_FLAGS} -std=gnu89 -fsigned-char -fno-short-enums -fno-strict-aliasing
  -fwrapv -fcommon ${PORT_OPT_LEVEL} -g -Wall -Wno-unused -Wno-parentheses)

if(PORT_PROF)
  set(PROF_SRCS
    "${HIMURO}/src/graphics/graph3d/gra3d.c" "${HIMURO}/src/graphics/graph3d/sgsu.c" "${HIMURO}/src/graphics/graph3d/sgcam.c"
    "${HIMURO}/src/graphics/graph3d/shadow.c" "${HIMURO}/src/graphics/graph3d/sglib.c" "${HIMURO}/src/graphics/graph3d/sgsup.c"
    "${HIMURO}/src/graphics/graph3d/sglight.c" "${HIMURO}/src/graphics/graph2d/g2d_main.c" "${HIMURO}/src/ingame/ingame.c")
  set(PROF_HAL_SRCS "${PORT_ROOT}/hal/libvu0.c" "${PORT_ROOT}/hal/sound_iop.c" "${PORT_ROOT}/hal/gfx_stream.c")
  set_source_files_properties(${PROF_SRCS} PROPERTIES COMPILE_OPTIONS "-finstrument-functions;-finstrument-functions-exclude-function-list=${PORT_PROF_EXCLUDE_GAME}")
  set_source_files_properties(${PROF_HAL_SRCS} PROPERTIES COMPILE_OPTIONS "-finstrument-functions;-finstrument-functions-exclude-function-list=${PORT_PROF_EXCLUDE_HAL}")
endif()

# ---- IOP sound module (task 5.1): the game's own IOPSYS.IRX sources compiled natively against port/hal/iopinc shims ----
# Not game-flag TUs: IOP types (u_long is 32-bit there), so no port_force.h. Same ABI flags otherwise.
set(IOP_SRCS "${HIMURO}/src/os/iop/iopmain.c" "${HIMURO}/src/os/iop/se/iopse.c" "${HIMURO}/src/os/iop/se/sedat.c"
  "${HIMURO}/src/os/iop/adpcm/iopadpcm.c" "${HIMURO}/src/os/iop/adpcm/ia_func.c" "${HIMURO}/src/os/iop/adpcm/ia_cmd.c"
  "${HIMURO}/src/os/iop/cdvd/iopcdvd.c")
set_source_files_properties("${HIMURO}/src/os/iop/iopmain.c" PROPERTIES COMPILE_DEFINITIONS "start=iop_module_start")
add_library(iopsound OBJECT ${IOP_SRCS})
target_include_directories(iopsound BEFORE PRIVATE "${PORT_ROOT}/hal/iopinc" "${HIMURO}/src/os/iop" "${PORT_ROOT}/compat")
# the IOP kernel API shares names with the EE kernel emulation (kernel.c) and eeiop.c: rename the IOP ones
target_compile_definitions(iopsound PRIVATE TARGET_NATIVE ${PORT_TARGET_DEFS} CreateThread=iop_CreateThread StartThread=iop_StartThread GetThreadId=iop_GetThreadId SleepThread=iop_SleepThread iWakeupThread=iop_iWakeupThread GetIopStatP=iop_GetIopStatP)
target_compile_options(iopsound PRIVATE ${PORT_ARCH_FLAGS} -std=gnu89 -fsigned-char -fno-short-enums -fno-strict-aliasing
  -fwrapv -fcommon -ftrivial-auto-var-init=zero ${PORT_OPT_LEVEL} -g -w)


if(PORT_TARGET STREQUAL "3ds")
  # ---- zero3ds.3dsx (task 2.1) ----
  # One source of truth for flags: game, HAL and ARM unit tests use the flags above; only the platform layer
  # (libctru ABI, toolchain-default enum size) is separate. Mixed enum sizes are linked deliberately: see
  # docs/phase2/2.1-3ds-platform.md ("ABI mixing").
  set(CTRU "${DEVKITPRO}/libctru")
  file(GLOB PLAT_3DS_SRCS CONFIGURE_DEPENDS "${PORT_ROOT}/platform/3ds/*.c")
  set(PORT_BK "null" CACHE STRING "3DS render backend: null | c3d (task 2.4a/2.4b)")
  if(NOT PORT_BK STREQUAL "c3d")
    list(FILTER PLAT_3DS_SRCS EXCLUDE REGEX "/bk_c3d")   # 2.4b files are only built with PORT_BK=c3d
  endif()
  list(FILTER PLAT_3DS_SRCS EXCLUDE REGEX "/bk_c3d")   # backend files: own target below (task 2.4b)
  add_library(platform_3ds OBJECT ${PLAT_3DS_SRCS})
  target_include_directories(platform_3ds PRIVATE "${PORT_ROOT}/platform" "${CTRU}/include")
  target_compile_options(platform_3ds PRIVATE ${PORT_ARCH_FLAGS} ${PORT_OPT_LEVEL} -g -Wall)
  target_compile_definitions(platform_3ds PRIVATE __3DS__)
  option(PORT_CIA "HOME-menu CIA build (built-in play settings when sdmc:/zero/run.txt is missing); `ninja cia` makes <build dir>/cia/zero3ds.cia" OFF)
  if(PORT_CIA)
    target_compile_definitions(platform_3ds PRIVATE ZERO_CIA=1)
  endif()
  execute_process(COMMAND git -C "${PORT_ROOT}/.." describe --always OUTPUT_VARIABLE ZERO_BUILD_ID OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE zbid_rc)
  if(NOT zbid_rc EQUAL 0 OR NOT ZERO_BUILD_ID)
    set(ZERO_BUILD_ID "unknown")
  endif()
  target_compile_definitions(platform_3ds PRIVATE "ZERO_BUILD_ID=\"${ZERO_BUILD_ID}\"")

  # ARM unit tests: the existing x86 test programs, `main` renamed, linked into zero3ds (mode=unit).
  # Vector files and generated tables come from tools/3ds/gen_unit_data.sh (needs the disc ELF for the oracle).
  set(UNIT_OBJS "")

  # ---- task 2.4a: render core + backend (PORT_BK=null|c3d; 2.4b adds c3d). Timing hooks (render/rtime.h) are on in this build. ----
  set(BK_OBJS "")
  if(PORT_BK STREQUAL "null")
    add_library(render_bk_3ds OBJECT render/backend_null.c)
    target_include_directories(render_bk_3ds PRIVATE "${PORT_ROOT}/render")
    target_compile_options(render_bk_3ds PRIVATE ${PORT_ARCH_FLAGS} ${PORT_OPT_LEVEL} -g -Wall)
    target_compile_definitions(platform_3ds PRIVATE PORT_BK_NULL)
    list(APPEND BK_OBJS $<TARGET_OBJECTS:render_bk_3ds>)
  elseif(PORT_BK STREQUAL "c3d")
    # ---- task 2.4b: citro3d backend. The vertex shader is assembled by picasso and embedded as a C array. ----
    set(BK_DIR "${PORT_ROOT}/platform/3ds")
    set(BK_GEN "${CMAKE_BINARY_DIR}/bk_c3d_gen")
    file(MAKE_DIRECTORY "${BK_GEN}")
    add_custom_command(OUTPUT "${BK_GEN}/bk_c3d_2d_shbin.c"
      COMMAND "${DEVKITPRO}/tools/bin/picasso" -o "${BK_GEN}/bk_c3d_2d.shbin" "${BK_DIR}/bk_c3d_2d.v.pica"
      COMMAND uv run python "${PORT_ROOT}/../tools/3ds/bin2c.py" "${BK_GEN}/bk_c3d_2d.shbin" "${BK_GEN}/bk_c3d_2d_shbin.c" bk_c3d_2d_shbin
      DEPENDS "${BK_DIR}/bk_c3d_2d.v.pica" "${PORT_ROOT}/../tools/3ds/bin2c.py" VERBATIM)
    foreach(SH main shadow 2d_old)                  # task 3.3: 3D vertex shaders; task 3.4: 2d_old = the 2.4b 2D shader, for the console bisect (c3d_oldshader=1)
      add_custom_command(OUTPUT "${BK_GEN}/bk_c3d_${SH}_shbin.c"
        COMMAND "${DEVKITPRO}/tools/bin/picasso" -o "${BK_GEN}/bk_c3d_${SH}.shbin" "${BK_DIR}/bk_c3d_${SH}.v.pica"
        COMMAND uv run python "${PORT_ROOT}/../tools/3ds/bin2c.py" "${BK_GEN}/bk_c3d_${SH}.shbin" "${BK_GEN}/bk_c3d_${SH}_shbin.c" bk_c3d_${SH}_shbin
        DEPENDS "${BK_DIR}/bk_c3d_${SH}.v.pica" "${PORT_ROOT}/../tools/3ds/bin2c.py" VERBATIM)
    endforeach()
    add_library(bk_c3d OBJECT "${BK_DIR}/bk_c3d.c" "${BK_DIR}/bk_c3d_swz.c" "${BK_DIR}/bk_c3d_uni.c" "${BK_GEN}/bk_c3d_2d_shbin.c"
                "${BK_GEN}/bk_c3d_main_shbin.c" "${BK_GEN}/bk_c3d_shadow_shbin.c" "${BK_GEN}/bk_c3d_2d_old_shbin.c")
    target_include_directories(bk_c3d PRIVATE "${PORT_ROOT}/platform" "${PORT_ROOT}/render" "${CTRU}/include")
    target_compile_options(bk_c3d PRIVATE ${PORT_ARCH_FLAGS} ${PORT_OPT_LEVEL} -g -Wall "SHELL:-include bkq_rename.h")   # task 6.15, see above
    target_sources(render_core PRIVATE render/bkq.c)
    target_compile_definitions(bk_c3d PRIVATE __3DS__)
    target_compile_definitions(platform_3ds PRIVATE PORT_BK_C3D)
    list(APPEND BK_OBJS $<TARGET_OBJECTS:bk_c3d>)
  else()
    message(FATAL_ERROR "PORT_BK must be null or c3d")
  endif()
  target_compile_definitions(render_core PRIVATE PORT_RENDER_TIMING)
  target_compile_definitions(platform_3ds PRIVATE PORT_RENDER_TIMING)
  target_compile_definitions(hal PRIVATE PORT_RENDER_TIMING)   # task 6.3: coarse timers of the HAL graphics path (gfx_internal.h GP_*), inert unless the platform sets gp_en
  # ---- end 2.4a ----
  add_executable(zero3ds $<TARGET_OBJECTS:game> $<TARGET_OBJECTS:port_support> $<TARGET_OBJECTS:hal> $<TARGET_OBJECTS:iopsound> $<TARGET_OBJECTS:platform_3ds> ${UNIT_OBJS}
    $<TARGET_OBJECTS:render_core> ${BK_OBJS})
  set_target_properties(zero3ds PROPERTIES SUFFIX ".elf")
  target_link_options(zero3ds PRIVATE -specs=3dsx.specs ${PORT_ARCH_FLAGS} ${PORT_LTO_LINK_FLAGS} -g -Wl,-Map,${CMAKE_BINARY_DIR}/zero3ds.map
    )
  target_link_directories(zero3ds PRIVATE "${CTRU}/lib")
  target_link_options(zero3ds PRIVATE "-Wl,--wrap=__appExit" "-Wl,--wrap=__libctru_exit")   # plat_3ds.c: the watchdog thread ends before libctru releases the heap
  foreach(f malloc calloc realloc free linearAlloc linearMemAlign linearFree)   # 6.26: see zero_headless
    target_link_options(zero3ds PRIVATE "-Wl,--wrap=${f}")
  endforeach()
  option(PORT_HEAPCENSUS "3DS measurement (task 6.52): table of the live allocations of 16 KiB and more, dumped to the log at the end (hal/heapcensus.c)" OFF)
  if(PORT_HEAPCENSUS)
    target_link_options(zero3ds PRIVATE "-Wl,--wrap=memalign")
    target_compile_definitions(hal PRIVATE PORT_HEAPCENSUS)
    target_compile_definitions(platform_3ds PRIVATE PORT_HEAPCENSUS)
  endif()
  if(PORT_PGO STREQUAL "gen")   # task 6.33: dump the profile at stage 5 of the shutdown (cmake/pgo_hook.c)
    target_sources(zero3ds PRIVATE "${PORT_ROOT}/cmake/pgo_hook.c")
    set_source_files_properties("${PORT_ROOT}/cmake/pgo_hook.c" PROPERTIES COMPILE_OPTIONS "${PORT_ARCH_FLAGS};-O2;-fno-profile-arcs")
    target_link_options(zero3ds PRIVATE "-Wl,--wrap=fputs")
  endif()
  if(PORT_BK STREQUAL "c3d")
    target_link_libraries(zero3ds PRIVATE citro3d ctru m)
  else()
    target_link_libraries(zero3ds PRIVATE ctru m)
  endif()
  if(PORT_CIA)   # `ninja cia` -> <build dir>/cia/zero3ds.cia (banner, icon and jingle are cut from -DPORT_CIA_DISC=<disc dir>; empty: original art only)
    set(PORT_CIA_DISC "" CACHE PATH "disc directory the banner/icon art is cut from (empty: original art only)")
    add_custom_target(cia COMMAND sh "${PORT_ROOT}/../tools/3ds/banner/make_cia.sh" "$<TARGET_FILE:zero3ds>" "${CMAKE_BINARY_DIR}/cia" "${PORT_CIA_DISC}" DEPENDS zero3ds VERBATIM)
  endif()
  add_custom_command(TARGET zero3ds POST_BUILD
    COMMAND "${DEVKITPRO}/tools/bin/smdhtool" --create "Fatal Frame 3DS (zero3ds)" "Unofficial port; needs your own disc" "zero3ds" "${CTRU}/default_icon.png" zero3ds.smdh
    COMMAND uv run python "${PORT_ROOT}/../tools/3ds/elf_drop_abs_relocs.py" zero3ds.elf zero3ds.reloc.elf
    COMMAND "${DEVKITPRO}/tools/bin/3dsxtool" zero3ds.reloc.elf zero3ds.3dsx --smdh=zero3ds.smdh
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}" VERBATIM)
endif()
