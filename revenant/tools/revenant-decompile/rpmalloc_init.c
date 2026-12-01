//===- rpmalloc_init.c - early CRT initializer for 16 KiB rpmalloc spans --===//
//
// Initializes rpmalloc before C++ static constructors (.CRT$XCU) with 16 KiB
// spans (4 spans per 64 KiB Windows VirtualAlloc reservation) so empty 16 KiB
// subspans can be independently decommitted while keeping lock-free per-thread
// allocation speed across 20 LLVM shard threads.
//
//===----------------------------------------------------------------------===//

#if defined(_WIN32) && defined(REVENANT_USE_RPMALLOC)
#include "rpmalloc.h"
#include <string.h>

static int __cdecl revenantInitRpmalloc(void) {
  rpmalloc_config_t Cfg;
  memset(&Cfg, 0, sizeof(Cfg));
  Cfg.span_size = 16 * 1024;
  Cfg.span_map_count = 4;
  rpmalloc_initialize_config(&Cfg);
  return 0;
}

#pragma section(".CRT$XIB", read)
__declspec(allocate(".CRT$XIB")) static int(__cdecl *const InitRpmallocPtr)(
    void) = revenantInitRpmalloc;
#endif
