# Wii Remote / Classic Controller (WPAD/KPAD) — design notes (not implemented)

Status 2026-11-10: `runtime/src/hle/wpad.cpp` reports no remotes. Host pads drive GC ports (PAD), which
covers every mode. Remote input is optional, low value on PC; keep it opt-in.

## How Brawl reads remotes (RSBE01_02)
- `gfPadSystem::updateLowWii` (0x80029750) and fn_8003718C / fn_80037244 call `KPADRead` (0x80227728).
- KPAD does not poll: `WPADSetSamplingCallback` registers `KPADiSamplingCallback` (0x80228170), which
  calls `WPADRead` (0x8021A920) and fills KPAD's per-channel ring. Our stub drops that callback, so the
  ring never fills and `KPADRead` sees nothing.
- `WPADProbe` callers: KPAD, updateLowWii and P+ code (ppc_recomp.303.cpp).

## Plan (when wanted)
1. Opt-in `PM_WPAD=classic|sideways`; default stays "no remote" so verified runs keep the same code.
   Map host pad 1 to WPAD channel 0 *instead of* PAD port 1 (no double input on the CSS).
2. Keep the connect/extension/sampling callbacks the game registers; GuestCall connect (and extension
   for Classic) once on enable, then the sampling callback once per VI retrace.
3. `WPADProbe` -> device type (Classic = 2 ext); `WPADRead` fills the status for the data format
   the game set (`WPADSetDataFormat`). Take struct offsets from KPADiSamplingCallback / KPADRead reads,
   not from SDK headers (layout changed between SDK versions).
4. Never map Home (HOME Menu library needs its own assets).
