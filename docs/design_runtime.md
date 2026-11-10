# Runtime design (Windows first; portable C++)

Decided 2026-11-09 after studying Aurora (MIT, upstream github.com/encounter/aurora) and
ref-brawlrecompiled (GPLv3, read only, no code copied).

## Guest memory (one 4 GB reservation, `base` pointer)
| Guest range | What | Notes |
|---|---|---|
| 0x80000000-0x817FFFFF | MEM1 24 MB | low-mem globals 0x80000000-0x800030FF set by loader like the apploader |
| 0xC0000000-0xC17FFFFF | MEM1 uncached mirror | same pages as MEM1 (file mapping, 2 views) |
| 0x90000000-0x93FFFFFF | MEM2 64 MB | |
| 0xD0000000-0xD3FFFFFF | MEM2 uncached mirror | same pages |
| 0x82000000-0x82F23000 | pre-linked REL homes | from assets/brawl.layout.json |
| 0xA0000000-... | host function table | PPC_FUNC_TABLE_BASE, (0x82F23000-0x80004000)*2 bytes |
| 0xCC000000-0xCC00FFFF | hardware regs | never touched: SDK functions that use them are HLE'd by name |
| 0xCC008000 | WGPIPE | stores must be routed to the GX vertex parser (see below) |
| 0xE0000000 | locked cache 16 KB | map if dcbz_l/LC DMA used |
Windows: VirtualAlloc2 placeholders + MapViewOfFile3 for the mirrors. Linux/Android: memfd + mmap.

## Loading
1. DOL sections + bss from the ELF (assets/brawl.elf) at their addresses; REL sections at homes, bss zeroed.
2. Low-mem globals (arena lo/hi, FST pointer 0x80000038, console type, memory size, bus/cpu clock).
3. FST + disc header copied to arena top like the apploader, so the SDK's own DVDConvertPathToEntrynum works.
4. Function table filled from PPCFuncMappings; HLE functions override entries by decomp symbol name.
5. OSLink/OSLinkFixed HLE: module already resident at its home; copy pristine .data from the REL file again,
   zero .bss, return the module info; prolog/epilog/unresolved addresses from layout.json.

## Threads: fibers on one host thread
Wii is single core, priority scheduled. Each OSThread = one host fiber. Switch only at OS calls
(OSSleepThread, OSSuspendThread, OSReceiveMessage blocking, OSLockMutex contended, OSYieldThread, VIWaitForRetrace)
and run the highest-priority ready thread. Interrupt-time callbacks (VI retrace, AX DMA done, DVD done,
alarms) run from the scheduler between switches. Deterministic (good for netplay later).
Every new thread ctx: gqr[] zeroed then GQR2-5 as OSInitFastCast.

## HLE by decomp symbol name (thunks read r3-r10 / f1-f8, write r3/f1)
OS (threads, mutex, cond, message queue, alarm, interrupts -> no-op returning 1, cache -> no-op, time/tick),
DVD/DI (read from Disc/DATA files or the image via nod), VI (present + retrace), AX/DSP/AI (audio out),
WPAD/KPAD/PAD/SI (SDL3 input), NAND/ISFS (host folder), SC (settings), EXI/SD (Project+ SD files), IPC/IOS.

## Graphics: GX API -> Aurora
- GX* SDK functions (names from decomp) replaced by thunks calling Aurora's identical GX C API.
  Big-endian structs/matrices (Mtx, GXColor by pointer, GXTexObj, GXLightObj) byteswapped in the thunk.
- Inline vertex writes (GXPosition3f32 etc. are inlined into game code as stores to 0xCC008000):
  recompiler detects stores whose base register was loaded with `lis rX,0xCC01` and emits
  `PPC_WGPIPE_STORE_Un(value)`; runtime feeds a vertex parser driven by current VtxDesc/VtxAttrFmt
  and submits to Aurora. Debug build: guard page on 0xCC000000 logs any missed store.
- GXCallDisplayList: parse the big-endian display list in guest memory (draw commands + CP/BP/XF loads used by
  the game) and submit to Aurora.
- GXCopyDisp / VISetNextFrameBuffer -> Aurora present.

## Audio
AX voices mixed host-side (DSP ADPCM + PCM, sample-rate conversion), output via SDL3 audio. AX frame callback
every 3 ms (5 ms on Wii? verify AX_FRAME rate in decomp) from the scheduler.
