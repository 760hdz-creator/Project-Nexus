// Wii Remote API (WPAD/KPAD) without the Bluetooth stack. For now: no remotes connected.
// Real input (SDL3 gamepads mapped to Wii Remote / Classic / GC) replaces this later.
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "../memory.h"

constexpr int32_t WPAD_ERR_NO_CONTROLLER = -1;
constexpr int32_t WPAD_STATE_ENABLED = 2;

#define HLE_RETURN(name, value) HLE(name) { ctx.r3.s64 = (value); }

HLE_RETURN(WPADInit, 0)
HLE_RETURN(WPADGetStatus, WPAD_STATE_ENABLED)
HLE_RETURN(WPADRegisterAllocator, 0)
HLE_RETURN(WPADGetWorkMemorySize, 0x100)
HLE_RETURN(WPADStartFastSimpleSync, 0)
HLE_RETURN(WPADStopSimpleSync, 0)
HLE_RETURN(WPADSetSimpleSyncCallback, 0)
HLE_RETURN(WPADGetSensorBarPosition, 1)          // above the TV
HLE_RETURN(WPADDisconnect, 0)
HLE_RETURN(WPADSetSamplingCallback, 0)
HLE_RETURN(WPADSetConnectCallback, 0)
HLE_RETURN(WPADSetExtensionCallback, 0)
HLE_RETURN(WPADGetDataFormat, 0)
HLE_RETURN(WPADSetDataFormat, WPAD_ERR_NO_CONTROLLER)
HLE_RETURN(WPADGetInfoAsync, WPAD_ERR_NO_CONTROLLER)
HLE_RETURN(WPADControlMotor, 0)
HLE_RETURN(WPADEnableMotor, 0)
HLE_RETURN(WPADIsMotorEnabled, 1)
HLE_RETURN(WPADControlLed, WPAD_ERR_NO_CONTROLLER)
HLE_RETURN(WPADSaveConfig, 1)
HLE_RETURN(WPADSetAutoSamplingBuf, 0)
HLE_RETURN(WPADIsSpeakerEnabled, 0)
HLE_RETURN(WPADControlSpeaker, WPAD_ERR_NO_CONTROLLER)
HLE_RETURN(WPADGetSpeakerVolume, 0)
HLE_RETURN(WPADSetSpeakerVolume, 0)
HLE_RETURN(WPADCanSendStreamData, 0)
HLE_RETURN(WPADSendStreamData, WPAD_ERR_NO_CONTROLLER)
HLE_RETURN(WPADGetDpdSensitivity, 3)
HLE_RETURN(WPADIsDpdEnabled, 0)
HLE_RETURN(WPADControlDpd, WPAD_ERR_NO_CONTROLLER)
HLE_RETURN(WPADReadMemoryAsync, WPAD_ERR_NO_CONTROLLER)
HLE_RETURN(KPADSetAccParam, 0)
HLE_RETURN(KPADDisableDPD, 0)
HLE_RETURN(KPADEnableDPD, 0)

// WPADProbe(chan, u32* type): no controller
HLE(WPADProbe)
{
    if (ctx.r4.u32)
        mem::Write32(ctx.r4.u32, 253); // WPAD_DEV_NONE
    ctx.r3.s64 = WPAD_ERR_NO_CONTROLLER;
}

// WPADRead(chan, WPADStatus*): err field (s8 at +0x0A in WPADStatus) = no controller
HLE(WPADRead)
{
    // Leave the caller's buffer zeroed except the error byte.
    if (ctx.r4.u32)
        mem::Host(ctx.r4.u32)[0x0A] = uint8_t(int8_t(WPAD_ERR_NO_CONTROLLER));
}

// WPADGetAccGravityUnit(chan, type, DGXVec* acc): 1 g = 100 units (typical)
HLE(WPADGetAccGravityUnit)
{
    if (ctx.r5.u32)
    {
        mem::Write16(ctx.r5.u32, 100);
        mem::Write16(ctx.r5.u32 + 2, 100);
        mem::Write16(ctx.r5.u32 + 4, 100);
    }
}

// KPADRead(chan, KPADStatus* samples, u32 length): 0 samples
HLE_RETURN(KPADRead, 0)
