// System configuration (SYSCONF) getters with fixed US-console values; SCInit is a no-op.
// TODO(settings): expose language / aspect / sound mode as user options.
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "../memory.h"

#define HLE_RETURN(name, value) HLE(name) { ctx.r3.s64 = (value); }

HLE_RETURN(SCGetLanguage, 1)            // SC_LANG_ENGLISH
HLE_RETURN(SCGetAspectRatio, 1)         // SC_ASPECT_RATIO_16x9
HLE_RETURN(SCGetProgressiveMode, 1)
HLE_RETURN(SCGetSoundMode, 1)           // stereo
HLE_RETURN(SCGetScreenSaverMode, 0)
HLE_RETURN(SCGetIdleMode, 0)
HLE_RETURN(SCGetDisplayOffsetH, 0)
HLE_RETURN(SCGetCounterBias, 0)
HLE_RETURN(SCGetBtDpdSensibility, 3)
HLE_RETURN(SCGetWpadMotorMode, 1)
HLE_RETURN(SCSetWpadMotorMode, 1)
HLE_RETURN(SCGetWpadSensorBarPosition, 1)
HLE_RETURN(SCGetWpadSpeakerVolume, 89)
HLE_RETURN(SCSetWpadSpeakerVolume, 1)
HLE_RETURN(SCGetProductArea, 1)         // SC_AREA_USA
HLE_RETURN(SCGetProductGameRegion, 1)   // USA
HLE_RETURN(SCReloadConfFileAsync, 0)
HLE_RETURN(SCFlushAsync, 0)
HLE_RETURN(SCSetBtDeviceInfoArray, 1)
HLE_RETURN(SCSetBtCmpDevInfoArray, 1)

// SCGetBtDeviceInfoArray(buf) / SCGetBtCmpDevInfoArray(buf): no paired remotes
HLE(SCGetBtDeviceInfoArray) { if (ctx.r3.u32) memset(mem::Host(ctx.r3.u32), 0, 0x461); ctx.r3.s64 = 1; }
HLE(SCGetBtCmpDevInfoArray) { if (ctx.r3.u32) memset(mem::Host(ctx.r3.u32), 0, 0x8C); ctx.r3.s64 = 1; }
