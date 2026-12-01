set(REVENANT_DECOMPILE_SOURCES
  revenant-decompile.cpp
  rpmalloc_init.c
  )

option(REVENANT_USE_RPMALLOC "Link rpmalloc into revenant-decompile on Windows" ON)
set(REVENANT_RPMALLOC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../llvm/lib/Support/rpmalloc")
if(WIN32 AND REVENANT_USE_RPMALLOC AND EXISTS "${REVENANT_RPMALLOC_DIR}/rpmalloc.c")
  list(APPEND REVENANT_DECOMPILE_SOURCES
    "${REVENANT_RPMALLOC_DIR}/rpmalloc.c"
    )
  set_source_files_properties("${REVENANT_RPMALLOC_DIR}/rpmalloc.c" PROPERTIES
    COMPILE_DEFINITIONS "RPMALLOC_CONFIGURABLE=1;ENABLE_PRELOAD=1;ENABLE_GLOBAL_CACHE=0;ENABLE_ADAPTIVE_THREAD_CACHE=1;DEFAULT_SPAN_MAP_COUNT=4"
    COMPILE_OPTIONS "-w"
    )
  set_source_files_properties(rpmalloc_init.c PROPERTIES
    COMPILE_DEFINITIONS "RPMALLOC_CONFIGURABLE=1"
    )
endif()

add_llvm_tool(revenant-decompile
  ${REVENANT_DECOMPILE_SOURCES}
  )

if(WIN32 AND REVENANT_USE_RPMALLOC AND EXISTS "${REVENANT_RPMALLOC_DIR}/rpmalloc.c")
  target_include_directories(revenant-decompile PRIVATE "${REVENANT_RPMALLOC_DIR}")
  target_compile_definitions(revenant-decompile PRIVATE REVENANT_USE_RPMALLOC=1)
endif()

target_link_libraries(revenant-decompile PRIVATE
  RevenantCAPI
  )

# Twenty lift and clean workers allocate and free metadata at the same time.
# The default NT heap serializes them on one lock; the segment heap keeps
# per-thread state and scales (Windows 10 2004 and later, ignored before).
if(MSVC)
  target_link_options(revenant-decompile PRIVATE
    "/MANIFEST:EMBED"
    "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/revenant-decompile.manifest")
endif()
