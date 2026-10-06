# DevilutionX Dreamcast toolchain for a native Windows CMake + Ninja (DreamSDK).
#
# dreamcast.toolchain.cmake goes through the KOS compiler wrappers (kos-cc), which are shell
# scripts: a native Windows CMake cannot run them, and they split paths that contain spaces.
# This file calls sh-elf-gcc directly with the same flags the wrappers add.
#
# Environment:
#   KOS_ROOT  Windows path of the toolchain root (holds kos/, kos-ports/, sh-elf/)
#   DC_DEPS   prefix with our GPF SDL and bzip2 builds (lib/, include/SDL, include/bzlib)

if(NOT DEFINED ENV{KOS_ROOT} OR NOT DEFINED ENV{DC_DEPS})
    message(FATAL_ERROR "Set KOS_ROOT and DC_DEPS.")
endif()
file(TO_CMAKE_PATH "$ENV{KOS_ROOT}" KOS_ROOT)
file(TO_CMAKE_PATH "$ENV{DC_DEPS}" DC_DEPS)
set(KOS_BASE "${KOS_ROOT}/kos")
set(KOS_PORTS "${KOS_ROOT}/kos-ports")
set(KOS_CC_BASE "${KOS_ROOT}/sh-elf")

list(APPEND CMAKE_MODULE_PATH "${KOS_BASE}/utils/cmake")
set(CMAKE_SYSTEM_NAME dreamcast)
set(CMAKE_CROSSCOMPILING TRUE)

set(CMAKE_C_COMPILER "${KOS_CC_BASE}/bin/sh-elf-gcc.exe")
set(CMAKE_CXX_COMPILER "${KOS_CC_BASE}/bin/sh-elf-g++.exe")
set(CMAKE_ASM_COMPILER "${KOS_CC_BASE}/bin/sh-elf-gcc.exe")
set(CMAKE_AR "${KOS_CC_BASE}/bin/sh-elf-gcc-ar.exe" CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "${KOS_CC_BASE}/bin/sh-elf-gcc-ranlib.exe" CACHE FILEPATH "" FORCE)
set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)

# What environ.sh puts in KOS_CFLAGS (optimisation level is left to the build type).
set(KOS_ARCH_FLAGS "-m4-single -ml -mfsrra -mfsca -matomic-model=soft-gusa -ftls-model=local-exec")
set(KOS_COMMON_FLAGS "${KOS_ARCH_FLAGS} -fno-PIC -fno-PIE -fomit-frame-pointer -ffunction-sections -fdata-sections -D__DREAMCAST__ -D_arch_dreamcast -D_arch_sub_pristine -g")
set(CMAKE_C_FLAGS_INIT "${KOS_COMMON_FLAGS}")
set(CMAKE_CXX_FLAGS_INIT "${KOS_COMMON_FLAGS}")
include_directories(SYSTEM
    "${KOS_BASE}/include"
    "${KOS_BASE}/kernel/arch/dreamcast/include"
    "${KOS_BASE}/addons/include"
    "${KOS_PORTS}/include"
)

set(DREAMCAST ON)

list(APPEND CMAKE_INCLUDE_PATH
    "${KOS_PORTS}/include/zlib"
    "${DC_DEPS}/include/bzlib"
    "${DC_DEPS}/include/SDL"
)
set(ZLIB_INCLUDE_DIR "${KOS_PORTS}/include/zlib" CACHE PATH "ZLIB Include Dir" FORCE)
set(ZLIB_LIBRARY "${KOS_PORTS}/lib/libz.a" CACHE FILEPATH "ZLIB Library" FORCE)
set(BZIP2_INCLUDE_DIR "${DC_DEPS}/include/bzlib" CACHE PATH "BZip2 Include Dir" FORCE)
set(BZIP2_LIBRARIES "${DC_DEPS}/lib/libbz2.a" CACHE FILEPATH "BZip2 Library" FORCE)
set(SDL_INCLUDE_DIR "${DC_DEPS}/include/SDL" CACHE PATH "SDL Include Dir" FORCE)
set(SDL_LIBRARY "${DC_DEPS}/lib/libSDL.a" CACHE FILEPATH "SDL Library" FORCE)

# sh4-gcc's 64-bit long double confuses libfmt; GCC's stricter parsing breaks magic_enum asserts
add_compile_definitions(FMT_USE_LONG_DOUBLE=0 FMT_USE_FLOAT128=0 MAGIC_ENUM_NO_ASSERT)

# KOS threading lives in libkallisti
set(CMAKE_THREAD_LIBS_INIT "" CACHE STRING "" FORCE)
set(CMAKE_HAVE_THREADS_LIBRARY 1)
set(Threads_FOUND TRUE)

set(DEVILUTIONX_SYSTEM_MAGIC_ENUM OFF CACHE BOOL "" FORCE)

# What the wrappers add in link mode (KOS_LDFLAGS + KOS_LIBS)
set(CMAKE_EXE_LINKER_FLAGS "${KOS_ARCH_FLAGS} -Wl,--gc-sections -Wl,-Map=devilutionx.map \"-T${KOS_BASE}/utils/ldscripts/shlelf.xc\" -nostdlib \"-L${KOS_BASE}/lib/dreamcast\" \"-L${KOS_BASE}/addons/lib/dreamcast\" \"-L${KOS_PORTS}/lib\"" CACHE STRING "" FORCE)
set(CMAKE_CXX_LINK_EXECUTABLE
    "<CMAKE_CXX_COMPILER> <FLAGS> <LINK_FLAGS> <OBJECTS> -o <TARGET> -Wl,--start-group <LINK_LIBRARIES> -lkallisti -lc -lgcc -lm -lstdc++ -Wl,--end-group")
set(CMAKE_C_LINK_EXECUTABLE
    "<CMAKE_C_COMPILER> <FLAGS> <LINK_FLAGS> <OBJECTS> -o <TARGET> -Wl,--start-group <LINK_LIBRARIES> -lkallisti -lc -lgcc -lm -lstdc++ -Wl,--end-group")

set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
