include(functions/devilutionx_library)

add_devilutionx_object_library(libdevilutionx_dreamcast
  posix_stubs.c
  kos_fs_iso9660.c
  dc_memtrack.c
  dc_video.cpp
  dc_init.cpp
  dc_diag.cpp
  dc_input_script.cpp
  dc_save_codec.cpp
  dc_save_store.cpp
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
