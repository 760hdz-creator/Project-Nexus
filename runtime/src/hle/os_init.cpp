// OSInit pieces that program Wii hardware (PI/DSP/EXI/SI/IPC/MMU). Replaced with no-ops or
// fixed results; the parts that only touch RAM (arenas, threads, alarms) still run as guest code.
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "../memory.h"

#define HLE_RETURN(name, value) HLE(name) { ctx.r3.u64 = (value); }

HLE_RETURN(__OSInitSystemCall, 0)
HLE_RETURN(__OSCacheInit, 0)
HLE_RETURN(__OSInitMemoryProtection, 0)
HLE_RETURN(__OSInitAudioSystem, 0)
HLE_RETURN(__OSInitSram, 0)
HLE_RETURN(EnableMetroTRKInterrupts, 0)
HLE_RETURN(EXIInit, 0)
HLE_RETURN(SIInit, 0)
HLE_RETURN(__OSInitSTM, 0)
HLE_RETURN(__OSInitNet, 0)
HLE_RETURN(__OSInitPlayTime, 0)
HLE_RETURN(__OSStartPlayRecord, 0)
HLE_RETURN(OSGetResetCode, 0)
HLE_RETURN(SCInit, 0)
HLE_RETURN(SCCheckStatus, 0)          // SC_STATUS_OK
HLE_RETURN(DVDInit, 0)                // DVD is HLE'd at the DVDOpen/DVDRead level
HLE_RETURN(__DVDCheckDevice, 1)
HLE_RETURN(ESP_InitLib, 0)
HLE_RETURN(ESP_CloseLib, 0)
HLE_RETURN(ESP_DeleteTitle, 0)
HLE_RETURN(PPCMtmmcr0, 0)
HLE_RETURN(PPCMtmmcr1, 0)
HLE_RETURN(PPCMtpmc1, 0)
HLE_RETURN(PPCMtpmc2, 0)
HLE_RETURN(PPCMtpmc3, 0)
HLE_RETURN(PPCMtpmc4, 0)
HLE_RETURN(PPCMthid4, 0)
HLE_RETURN(PPCMfhid2, 0)
HLE_RETURN(PPCMthid2, 0)
HLE_RETURN(PPCDisableSpeculation, 0)
HLE_RETURN(PPCSetFpNonIEEEMode, 0)

// ESP_GetTitleId(u64* out): Brawl disc title 00010000-52534245 ('RSBE').
HLE(ESP_GetTitleId)
{
    mem::Write32(ctx.r3.u32, 0x00010000);
    mem::Write32(ctx.r3.u32 + 4, 0x52534245);
    ctx.r3.u64 = 0;
}

HLE(OSGetLastTitleId)
{
    mem::Write32(ctx.r3.u32, 0);
    mem::Write32(ctx.r3.u32 + 4, 0);
    ctx.r3.u64 = uint64_t(-1); // none
}

// DVDInquiryAsync(DVDCommandBlock*, DVDDriveInfo*, callback): report success immediately.
HLE(DVDInquiryAsync)
{
    ctx.r3.u64 = 1;
}

// OSExceptionInit: skip vector install; keep OSExceptionTable (.sbss 0x805A0640, decomp OS.c)
// pointing at OS_PHYS_EXCEPTION_TABLE so __OSSet/GetExceptionHandler work.
HLE(OSExceptionInit)
{
    mem::Write32(0x805A0640, 0x80003000);
}
