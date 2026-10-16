# Not automatically defined by sh-elf-gcc
add_compile_definitions(__DREAMCAST__)

set(CMAKE_BUILD_TYPE MinSizeRel CACHE STRING "" FORCE)

set(ASAN OFF)
set(UBSAN OFF)
set(BUILD_TESTING OFF)
set(NONET ON)
set(USE_SDL1 ON)
set(NOEXIT ON)
set(PREFILL_PLAYER_NAME ON)
set(DISABLE_DEMOMODE ON)
set(DEVILUTIONX_SYSTEM_LIBSODIUM OFF)
set(DEVILUTIONX_SYSTEM_SDL_IMAGE OFF)
# Data is shipped unpacked (devilutionx-mpq-tools output in /cd/diabdat, /cd/hellfire, engine
# assets in /cd/devilutionx): no archive decompression during loads. DC_MPQ=1 in the environment
# builds for the original MPQ archives instead.
if(DEFINED ENV{DC_MPQ})
  set(UNPACKED_MPQS OFF)
else()
  set(UNPACKED_MPQS ON)
endif()

# Diagnostic build: record who owns every live heap block (dc_memtrack.c, script command `m 1`).
option(DC_MEMTRACK "Track heap allocations by call site" OFF)
if(DC_MEMTRACK)
  add_link_options(-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=memalign,--wrap=free)
endif()

# KOS's pvr_init/pvr_shutdown clear all of video memory (vid_empty): every clear is reported
# (dc_diag.cpp), since the video-memory heap's contents would be lost with it.
add_link_options(-Wl,--wrap=vid_empty)

# Diagnostic build: catch misaligned 16/32-bit accesses, which crash a real SH4 and pass
# unnoticed in emulators (dc_aligncheck.c). Everything compiled here gets the check.
option(DC_ALIGNCHECK "Trap misaligned memory accesses" OFF)
if(DC_ALIGNCHECK)
  # The link needs the flags too: with link-time optimisation the checks are generated there.
  add_compile_options(-fsanitize=alignment -fsanitize-recover=alignment)
  add_link_options(-fsanitize=alignment -fsanitize-recover=alignment)
endif()

# System link: multiplayer between consoles over Ethernet (Broadband Adapter / LAN adapter), the
# serial link cable or the modem (Source/dvlnet/dc_link, see DESIGN.md there). NONET stays on:
# the provider needs neither asio nor run-time type information. OFF leaves the build untouched.
option(DC_LINK "Console-to-console multiplayer: Ethernet, serial cable, modem" OFF)
if(DC_LINK)
  add_compile_definitions(DC_LINK)
endif()

# CD reads via MPQ are too slow for real-time audio
set(DISABLE_STREAMING_SOUNDS ON)
set(DEFAULT_AUDIO_BUFFER_SIZE 2048)
set(DEFAULT_AUDIO_SAMPLE_RATE 22050)
set(DEFAULT_AUDIO_RESAMPLING_QUALITY 0)

set(DEFAULT_PER_PIXEL_LIGHTING 0)
set(DEVILUTIONX_PALETTE_TRANSPARENCY_BLACK_16_LUT ON CACHE BOOL "" FORCE)

# GPF SDL supports 8bpp with hardware palette - lets SDL handle the
# palette-to-RGB conversion internally via PVR DMA, avoiding the
# manual 8bpp->16bpp conversion in dc_video.cpp entirely.
set(SDL1_VIDEO_MODE_BPP 8)
set(SDL1_VIDEO_MODE_FLAGS SDL_DOUBLEBUF|SDL_HWSURFACE)

set(DEFAULT_WIDTH 640)
set(DEFAULT_HEIGHT 480)

# VMU saves use flat files with zlib compression
set(UNPACKED_SAVES ON)

set(DEVILUTIONX_GAMEPAD_TYPE Generic)

# GPF SDL button IDs (from SDL_dreamcast.h SDL_DC_button enum)
set(JOY_BUTTON_A 2)
set(JOY_BUTTON_B 1)
# The SDL driver reports the pad's Y as button 5 and its X as button 6 (the order of the
# sdl_buttons table in SDL_sysjoystick.c; the SDL_DC_button names say the opposite).
set(JOY_BUTTON_X 6)
set(JOY_BUTTON_Y 5)
set(JOY_BUTTON_START 3)
# The triggers, which our SDL patch also reports as buttons: health and mana potion by default.
set(JOY_BUTTON_LEFTSHOULDER 8)
set(JOY_BUTTON_RIGHTSHOULDER 9)

set(JOY_HAT_DPAD_UP_HAT 0)
set(JOY_HAT_DPAD_DOWN_HAT 0)
set(JOY_HAT_DPAD_LEFT_HAT 0)
set(JOY_HAT_DPAD_RIGHT_HAT 0)
set(JOY_HAT_DPAD_UP 1)
set(JOY_HAT_DPAD_DOWN 4)
set(JOY_HAT_DPAD_LEFT 8)
set(JOY_HAT_DPAD_RIGHT 2)

set(JOY_AXIS_LEFTX 0)
set(JOY_AXIS_LEFTY 1)

list(APPEND DEVILUTIONX_PLATFORM_SUBDIRECTORIES platform/dreamcast)
list(APPEND DEVILUTIONX_PLATFORM_LINK_LIBRARIES libdevilutionx_dreamcast)

# FindZLIB may not create this target during cross-compilation.
if(NOT TARGET ZLIB::ZLIB)
    add_library(ZLIB::ZLIB STATIC IMPORTED)
    set_target_properties(ZLIB::ZLIB PROPERTIES
        IMPORTED_LOCATION "${ZLIB_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${ZLIB_INCLUDE_DIR}"
    )
endif()

# FindBZip2 may not create this target during cross-compilation
if(NOT TARGET BZip2::BZip2)
    add_library(BZip2::BZip2 STATIC IMPORTED)
    set_target_properties(BZip2::BZip2 PROPERTIES
        IMPORTED_LOCATION "${BZIP2_LIBRARIES}"
        INTERFACE_INCLUDE_DIRECTORIES "${BZIP2_INCLUDE_DIR}"
    )
endif()
