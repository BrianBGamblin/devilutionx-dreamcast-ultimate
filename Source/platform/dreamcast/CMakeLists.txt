include(functions/devilutionx_library)

set(_dc_link_sources)
if(DC_LINK)
  # KallistiOS's TCP with its receive path fixed (see the head of the file); linking it
  # replaces net_tcp.o from libkallisti. It includes the kernel's private network headers.
  list(APPEND _dc_link_sources kos_net_tcp.c)
  # The Broadband Adapter driver with its frame reading and send lock fixed (head of the file);
  # it replaces broadband_adapter.o the same way.
  list(APPEND _dc_link_sources kos_bba.c)
  if(NOT KOS_BASE)
    set(KOS_BASE "$ENV{KOS_BASE}")
  endif()
  set_source_files_properties(kos_net_tcp.c PROPERTIES INCLUDE_DIRECTORIES "${KOS_BASE}/kernel/net")
endif()

add_devilutionx_object_library(libdevilutionx_dreamcast
  ${_dc_link_sources}
  posix_stubs.c
  kos_fs_iso9660.c
  dc_memtrack.c
  dc_aligncheck.c
  dc_video.cpp
  dc_aica_voices.cpp
  dc_init.cpp
  dc_diag.cpp
  dc_input_script.cpp
  dc_save_codec.cpp
  dc_save_store.cpp
  dc_stream_buffer.cpp
  dc_vram_heap.cpp
)

target_link_libraries(libdevilutionx_dreamcast PUBLIC
  DevilutionX::SDL
  ZLIB::ZLIB
  fmt::fmt
)

if(DC_MEMTRACK)
  target_compile_definitions(libdevilutionx_dreamcast PRIVATE DC_MEMTRACK)
endif()
if(DC_ALIGNCHECK)
  target_compile_definitions(libdevilutionx_dreamcast PRIVATE DC_ALIGNCHECK DC_ALIGNCHECK_SELFTEST)
endif()

# The handler itself is compiled plainly: not checked, and not subject to link-time optimisation.
set_source_files_properties(dc_aligncheck.c PROPERTIES COMPILE_OPTIONS "-fno-lto;-fno-sanitize=alignment")

# The frame conversion loops run for every pixel of every frame: optimise them for speed.
set_source_files_properties(dc_video.cpp PROPERTIES COMPILE_OPTIONS "-O2")
