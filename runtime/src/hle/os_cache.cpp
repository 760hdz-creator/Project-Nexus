// Cache maintenance: host memory is coherent, so all of these are no-ops.
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"

#define HLE_NOP(name) HLE(name) {}
HLE_NOP(DCFlushRange)
HLE_NOP(DCFlushRangeNoSync)
HLE_NOP(DCStoreRange)
HLE_NOP(DCStoreRangeNoSync)
HLE_NOP(DCInvalidateRange)
HLE_NOP(ICInvalidateRange)
HLE_NOP(ICFlashInvalidate)
HLE_NOP(ICEnable)
HLE_NOP(DCEnable)
