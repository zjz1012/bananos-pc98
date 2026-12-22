cmake_minimum_required(VERSION 3.22)
project(kairo98_port LANGUAGES C CXX)

set(CMAKE_C_STANDARD 99)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(NP21W_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/np21w")
set(YMFM_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ymfm")
include("${CMAKE_CURRENT_SOURCE_DIR}/src/core/np21w-sources.cmake")

find_package(Threads REQUIRED)

# ---- shared CHD reader (libchdr) ----
set(CHDR_WANT_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/libchdr libchdr EXCLUDE_FROM_ALL)

add_library(kairo_chd STATIC src/chd/kairo_chd.c)
target_include_directories(kairo_chd PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src/chd"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libchdr/include"
)
target_link_libraries(kairo_chd PRIVATE chdr-static Threads::Threads)
if(NOT MSVC)
  target_compile_options(kairo_chd PRIVATE -Wno-unused-parameter)
endif()

# ---- PC-98 machine core: Neko Project 21/W + Kairo98 adapter + ymfm ----
add_library(kairo98_core STATIC
  ${NP21W_CORE_SOURCES}
  ${NP21W_ROOT}/sdl2/dosio.c
  ${NP21W_ROOT}/sdl2/timemng.c
  ${NP21W_ROOT}/sdl2/fontmng.c
  ${NP21W_ROOT}/cbus/boardmo.c
  ${NP21W_ROOT}/lio/gpaint.c
  ${NP21W_ROOT}/lio/groll.c
  ${NP21W_ROOT}/statsave.c
  src/core/android_host/np2sysp.c
  src/core/android_host/platform.c
  src/core/android_host/machine.c
  src/core/android_host/gpudraw.c
  src/core/android_host/input_telemetry.c
  src/core/android_host/mousemng.c
  src/core/android_host/joymng.c
  ${NP21W_ROOT}/diskimage/cd/kairo98_chd.c
  src/core/pc98_core.cpp
  src/core/android_host/ymfm_bridge.cpp
  ${YMFM_ROOT}/src/ymfm_opn.cpp
  ${YMFM_ROOT}/src/ymfm_adpcm.cpp
  ${YMFM_ROOT}/src/ymfm_ssg.cpp
  src/kairo/midi_bytes.cpp
  src/kairo/midi_out.cpp
  src/kairo/state_paths.cpp
)

target_include_directories(kairo98_core PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/core"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/core/android_host"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/kairo"
  ${YMFM_ROOT}/src
  ${NP21W_ROOT}
  ${NP21W_ROOT}/sdl2
  ${NP21W_ROOT}/common
  ${NP21W_ROOT}/cbus
  ${NP21W_ROOT}/generic
  ${NP21W_ROOT}/font
  ${NP21W_ROOT}/i386c
  ${NP21W_ROOT}/io
  ${NP21W_ROOT}/mem
  ${NP21W_ROOT}/network
  ${NP21W_ROOT}/sound
  ${NP21W_ROOT}/vram
)

target_compile_definitions(kairo98_core PUBLIC
  SUPPORT_LARGE_HDD SUPPORT_KAI_IMAGES NP2_SDL2 CPUCORE_IA32 USE_TSC SUPPORT_YMFM
  KAIRO98_ANDROID_IRQ_FAST KAIRO98_ANDROID_FETCH_FAST USE_CPU_EIPMASK USE_CPU_DIRECTREG
  SUPPORT_FAST_MEMORYCHECK
)

target_link_libraries(kairo98_core PUBLIC kairo_chd Threads::Threads)

# The handhelds are Cortex-A55 (RK3568): tune for it when targeting aarch64. (Zig's clang takes
# the CPU with Zig's underscore spelling; a plain GCC cross toolchain takes the hyphenated one.)
set(KAIRO98_CPU_TUNE "")
if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|ARM64")
  if(CMAKE_C_COMPILER_ID STREQUAL "Clang")
    set(KAIRO98_CPU_TUNE -mcpu=cortex_a55)
  else()
    set(KAIRO98_CPU_TUNE -mcpu=cortex-a55)
  endif()
endif()

if(MSVC)
  target_include_directories(kairo98_core BEFORE PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/compat-msvc")
  target_compile_options(kairo98_core PRIVATE /W0 /bigobj)
else()
  target_compile_options(kairo98_core PRIVATE -fsigned-char -fno-strict-aliasing -Wno-unused-parameter ${KAIRO98_CPU_TUNE})
endif()

# ---- headless smoke tool ----
add_executable(kairo98-cli host/main.cpp)
target_link_libraries(kairo98-cli PRIVATE kairo98_core)
target_compile_definitions(kairo98-cli PRIVATE
  KAIRO98_FONT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/assets/kairo98-font.bmp"
)

# ---- BananaOS handheld host (Linux: DRM/KMS, evdev, ALSA) ----
if(UNIX)
  # Link-only stub that carries the libasound.so.2 SONAME; never shipped.
  add_library(asound_stub SHARED third_party/alsa-min/alsa_stub.c)
  target_include_directories(asound_stub PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/alsa-min")
  set_target_properties(asound_stub PROPERTIES OUTPUT_NAME asound SOVERSION 2 VERSION 2.0.0)

  add_executable(kairo98 host/kairo98_linux.cpp)
  target_include_directories(kairo98 PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/spleen"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/drm/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/alsa-min"
  )
  target_link_libraries(kairo98 PRIVATE kairo98_core asound_stub)
  target_compile_definitions(kairo98 PRIVATE
    KAIRO98_FONT_PATH="/usr/share/kairo98/kairo98-font.bmp"
  )
  target_compile_options(kairo98 PRIVATE -Wno-unused-parameter ${KAIRO98_CPU_TUNE})
  set_target_properties(kairo98 PROPERTIES
    SKIP_BUILD_RPATH TRUE
    BUILD_WITH_INSTALL_RPATH FALSE
  )
endif()
