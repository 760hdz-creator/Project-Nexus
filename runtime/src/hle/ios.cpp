// IOS (Starlet) services at the IOS_* client API. Devices:
//   /dev/fs + NAND file paths -> host folder <root>/nand (ISFS ioctls), /dev/es (title info),
//   /dev/stm/* (accepted; event hook never fires), everything else -> -6 (no such device).
// Async variants queue the callback on the scheduler (runs at the next interrupt point).
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include "ppc_recomp_shared.h"
#include "hooks.h"
#include "brawl_symbols.h"
#include "../guest_call.h"
#include "../memory.h"
#include "../scheduler.h"

namespace fs = std::filesystem;
extern fs::path g_root;

namespace
{
    enum class Dev { Fs, Es, Stm, File, Null };
    struct Handle
    {
        Dev dev;
        std::string path; // NAND path for files
        std::fstream file;
        uint32_t pos = 0;
        uint32_t mode = 0;
    };
    std::map<int32_t, Handle> handles;
    int32_t nextFd = 3;
    bool logIos = std::getenv("PM_IOS_LOG") != nullptr;

    constexpr int32_t IPC_OK = 0, IPC_EINVAL = -4, IPC_ENOENT = -6, FS_ENOENT = -106, FS_EEXIST = -105;

    fs::path HostPath(const std::string& nand)
    {
        std::string rel = nand;
        while (!rel.empty() && rel[0] == '/')
            rel.erase(0, 1);
        // PM_NAND_DIR: another NAND folder (tools/regress.sh: a fresh one per case, so a save made by playing
        // in the dev root, e.g. a name tag on the CSS, cannot change what the scripts see).
        static const char* dir = std::getenv("PM_NAND_DIR");
        return (dir && *dir ? fs::path(dir) : g_root / "nand") / rel;
    }

    std::string GuestStr(uint32_t a) { return a ? std::string((const char*)mem::Host(a)) : std::string(); }

    int32_t Open(const std::string& path, uint32_t mode)
    {
        Handle h;
        h.mode = mode;
        if (path == "/dev/fs") h.dev = Dev::Fs;
        else if (path == "/dev/es") h.dev = Dev::Es;
        else if (path.rfind("/dev/stm/", 0) == 0) h.dev = Dev::Stm;
        else if (path.rfind("/dev/", 0) == 0) return IPC_ENOENT;
        else
        {
            auto host = HostPath(path);
            if (!fs::is_regular_file(host))
                return FS_ENOENT;
            h.dev = Dev::File;
            h.path = path;
            h.file.open(host, std::ios::binary | std::ios::in | std::ios::out);
            if (!h.file)
                h.file.open(host, std::ios::binary | std::ios::in);
        }
        int32_t fd = nextFd++;
        handles.emplace(fd, std::move(h));
        return fd;
    }

    int32_t Close(int32_t fd) { return handles.erase(fd) ? IPC_OK : IPC_EINVAL; }

    int32_t Read(int32_t fd, uint32_t buf, uint32_t len)
    {
        auto it = handles.find(fd);
        if (it == handles.end() || it->second.dev != Dev::File) return IPC_EINVAL;
        auto& h = it->second;
        h.file.clear();
        h.file.seekg(h.pos);
        mem::MarkDirty(buf, len);
        h.file.read((char*)mem::Host(buf), len);
        uint32_t n = uint32_t(h.file.gcount());
        h.pos += n;
        return int32_t(n);
    }

    int32_t Write(int32_t fd, uint32_t buf, uint32_t len)
    {
        auto it = handles.find(fd);
        if (it == handles.end() || it->second.dev != Dev::File) return IPC_EINVAL;
        auto& h = it->second;
        h.file.clear();
        h.file.seekp(h.pos);
        h.file.write((const char*)mem::Host(buf), len);
        h.file.flush();
        h.pos += len;
        return int32_t(len);
    }

    int32_t Seek(int32_t fd, int32_t off, int32_t whence)
    {
        auto it = handles.find(fd);
        if (it == handles.end() || it->second.dev != Dev::File) return IPC_EINVAL;
        auto& h = it->second;
        uint32_t size = uint32_t(fs::file_size(HostPath(h.path)));
        int64_t np = whence == 0 ? off : whence == 1 ? int64_t(h.pos) + off : int64_t(size) + off;
        if (np < 0 || np > size) return IPC_EINVAL;
        h.pos = uint32_t(np);
        return int32_t(np);
    }

    // ISFS ioctl on /dev/fs (buffers: in/out guest pointers)
    int32_t FsIoctl(uint32_t cmd, uint32_t in, uint32_t inLen, uint32_t out, uint32_t outLen)
    {
        switch (cmd)
        {
        case 3: // CreateDir: in = ISFS attr block { u32 owner; u16 group; char path[64]; u8 perms... }
        {
            fs::create_directories(HostPath(GuestStr(in + 6)));
            return IPC_OK;
        }
        case 6: // GetAttr: in = path[64]; out = attr block (owner, group, path, perms, attr)
        {
            auto p = HostPath(GuestStr(in));
            if (!fs::exists(p)) return FS_ENOENT;
            memset(mem::Host(out), 0, outLen);
            mem::Write32(out, 0x1000);              // owner id
            mem::Write16(out + 4, 0x3031);          // group id ('01')
            memcpy(mem::Host(out + 6), mem::Host(in), 64);
            mem::Host(out + 70)[0] = 3;             // owner perms rw
            mem::Host(out + 71)[0] = 3;
            mem::Host(out + 72)[0] = 3;
            return IPC_OK;
        }
        case 5: // SetAttr
            return IPC_OK;
        case 7: // Delete: in = path
        {
            std::error_code ec;
            return fs::remove_all(HostPath(GuestStr(in)), ec) ? IPC_OK : FS_ENOENT;
        }
        case 8: // Rename: in = old[64], new[64]
        {
            auto a = HostPath(GuestStr(in)), b = HostPath(GuestStr(in + 64));
            if (!fs::exists(a)) return FS_ENOENT;
            fs::create_directories(b.parent_path());
            std::error_code ec;
            fs::rename(a, b, ec);
            return ec ? IPC_EINVAL : IPC_OK;
        }
        case 9: // CreateFile: in = attr block, path at +6
        {
            auto p = HostPath(GuestStr(in + 6));
            if (fs::exists(p)) return FS_EEXIST;
            fs::create_directories(p.parent_path());
            std::ofstream(p, std::ios::binary);
            return IPC_OK;
        }
        case 2: // GetStats: out = 0x1C bytes of block/inode counts (report plenty free)
            memset(mem::Host(out), 0, outLen);
            mem::Write32(out + 0, 0x4000);   // block size
            mem::Write32(out + 4, 0x4000);   // free blocks
            mem::Write32(out + 8, 0x100);    // used blocks
            mem::Write32(out + 20, 0x1000);  // free inodes
            return IPC_OK;
        default:
            return IPC_OK;
        }
    }

    int32_t FileIoctl(Handle& h, uint32_t cmd, uint32_t out)
    {
        if (cmd == 11) // GetFileStats: { u32 size; u32 pos }
        {
            mem::Write32(out, uint32_t(fs::file_size(HostPath(h.path))));
            mem::Write32(out + 4, h.pos);
            return IPC_OK;
        }
        return IPC_OK;
    }

    int32_t Ioctl(int32_t fd, uint32_t cmd, uint32_t in, uint32_t inLen, uint32_t out, uint32_t outLen)
    {
        auto it = handles.find(fd);
        if (it == handles.end()) return IPC_EINVAL;
        switch (it->second.dev)
        {
        case Dev::Fs: return FsIoctl(cmd, in, inLen, out, outLen);
        case Dev::File: return FileIoctl(it->second, cmd, out);
        default: return IPC_OK;
        }
    }

    // ioctlv vectors: { u32 base; u32 len } * (readCount + writeCount)
    int32_t Ioctlv(int32_t fd, uint32_t cmd, uint32_t nIn, uint32_t nOut, uint32_t vec)
    {
        auto it = handles.find(fd);
        if (it == handles.end()) return IPC_EINVAL;
        auto vb = [&](uint32_t i) { return mem::Read32(vec + i * 8); };
        auto vl = [&](uint32_t i) { return mem::Read32(vec + i * 8 + 4); };
        if (it->second.dev == Dev::Fs)
        {
            if (cmd == 4) // ReadDir(path, [maxCount]) -> (names, count)
            {
                auto p = HostPath(GuestStr(vb(0)));
                if (!fs::is_directory(p)) return FS_ENOENT;
                uint32_t count = 0;
                bool wantNames = nIn == 2;
                uint32_t namesOut = wantNames ? vb(2) : 0, countOut = wantNames ? vb(3) : vb(1);
                uint32_t max = wantNames ? mem::Read32(vb(1)) : 0xFFFFFFFF;
                uint32_t w = namesOut;
                for (auto& e : fs::directory_iterator(p))
                {
                    if (count >= max) break;
                    if (wantNames)
                    {
                        auto n = e.path().filename().string();
                        memcpy(mem::Host(w), n.c_str(), n.size() + 1);
                        w += uint32_t(n.size() + 1);
                    }
                    count++;
                }
                mem::Write32(countOut, count);
                return IPC_OK;
            }
            if (cmd == 12) // GetUsage(path) -> (blocks, inodes): real usage of the host folder
            {
                // NANDCheck adds the save's size to the home dir usage and fails above 0x400 blocks; Brawl
                // asks for exactly 0x400 on first boot, so a fresh (empty) folder must report 0 blocks
                // (the old stub's 1 showed "not enough space in Wii system memory"). Blocks = 16 KiB clusters.
                // The home dir is "" here (= the nand root, where the saves land), and the root also holds
                // the game's file cache /tmp, which on a Wii is not part of any title: skip it.
                auto p = HostPath(GuestStr(vb(0)));
                const auto tmp = HostPath("/tmp");
                uint32_t blocks = 0, inodes = 0;
                std::error_code ec;
                if (fs::is_directory(p, ec))
                    for (auto it = fs::recursive_directory_iterator(p, ec); it != fs::recursive_directory_iterator(); it.increment(ec))
                    {
                        if (fs::equivalent(it->path(), tmp, ec))
                        {
                            it.disable_recursion_pending();
                            continue;
                        }
                        inodes++;
                        if (it->is_regular_file(ec))
                            blocks += uint32_t((it->file_size(ec) + 0x3FFF) / 0x4000);
                    }
                mem::Write32(vb(nIn), blocks);
                mem::Write32(vb(nIn + 1), inodes);
                return IPC_OK;
            }
        }
        if (it->second.dev == Dev::Es)
        {
            if (cmd == 0x20 && nOut >= 1 && vl(nIn) >= 8) // GetTitleID
            {
                mem::Write32(vb(nIn), 0x00010000);
                mem::Write32(vb(nIn) + 4, 0x52534245);
            }
            return IPC_OK;
        }
        return IPC_OK;
    }

    void Log(const char* what, int32_t fd, uint32_t a, uint32_t b, int32_t r)
    {
        if (logIos)
            std::printf("[ios] %s fd=%d %08X %08X -> %d\n", what, fd, a, b, r);
    }

    void Reply(uint32_t cb, uint32_t arg, int32_t result)
    {
        if (cb)
            sched::DeferIo([cb, arg, result] { GuestCall(cb, { uint32_t(result), arg }); });
    }
}

HLE(IOS_Open)
{
    auto p = GuestStr(ctx.r3.u32);
    int32_t r = Open(p, ctx.r4.u32);
    if (logIos) std::printf("[ios] open %s -> %d\n", p.c_str(), r);
    ctx.r3.s64 = r;
}
HLE(IOS_OpenAsync)
{
    auto p = GuestStr(ctx.r3.u32);
    int32_t r = Open(p, ctx.r4.u32);
    if (logIos) std::printf("[ios] openasync %s -> %d\n", p.c_str(), r);
    Reply(ctx.r5.u32, ctx.r6.u32, r);
    ctx.r3.s64 = 0;
}
HLE(IOS_Close) { ctx.r3.s64 = Close(ctx.r3.s32); }
HLE(IOS_CloseAsync) { Reply(ctx.r4.u32, ctx.r5.u32, Close(ctx.r3.s32)); ctx.r3.s64 = 0; }
HLE(IOS_ReadAsync) { Reply(ctx.r6.u32, ctx.r7.u32, Read(ctx.r3.s32, ctx.r4.u32, ctx.r5.u32)); ctx.r3.s64 = 0; }
HLE(IOS_WriteAsync) { Reply(ctx.r6.u32, ctx.r7.u32, Write(ctx.r3.s32, ctx.r4.u32, ctx.r5.u32)); ctx.r3.s64 = 0; }
HLE(IOS_Seek) { ctx.r3.s64 = Seek(ctx.r3.s32, ctx.r4.s32, ctx.r5.s32); }
HLE(IOS_SeekAsync) { Reply(ctx.r6.u32, ctx.r7.u32, Seek(ctx.r3.s32, ctx.r4.s32, ctx.r5.s32)); ctx.r3.s64 = 0; }
HLE(IOS_Ioctl)
{
    int32_t r = Ioctl(ctx.r3.s32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32);
    Log("ioctl", ctx.r3.s32, ctx.r4.u32, ctx.r5.u32, r);
    ctx.r3.s64 = r;
}
HLE(IOS_IoctlAsync)
{
    // IOS_IoctlAsync(fd, cmd, in, inLen, out, outLen, cb, arg)
    auto it = handles.find(ctx.r3.s32);
    if (it != handles.end() && it->second.dev == Dev::Stm && ctx.r4.u32 == 0x1000)
    {
        // STM event hook: completes only on power/reset button events. Leave pending.
        ctx.r3.s64 = 0;
        return;
    }
    int32_t r = Ioctl(ctx.r3.s32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32);
    Log("ioctlasync", ctx.r3.s32, ctx.r4.u32, ctx.r5.u32, r);
    Reply(ctx.r9.u32, ctx.r10.u32, r);
    ctx.r3.s64 = 0;
}
HLE(IOS_Ioctlv)
{
    int32_t r = Ioctlv(ctx.r3.s32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);
    Log("ioctlv", ctx.r3.s32, ctx.r4.u32, ctx.r5.u32, r);
    ctx.r3.s64 = r;
}
HLE(IOS_IoctlvAsync)
{
    // IOS_IoctlvAsync(fd, cmd, nIn, nOut, vec, cb, arg)
    int32_t r = Ioctlv(ctx.r3.s32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);
    Log("ioctlvasync", ctx.r3.s32, ctx.r4.u32, ctx.r5.u32, r);
    Reply(ctx.r8.u32, ctx.r9.u32, r);
    ctx.r3.s64 = 0;
}

// Any IOS request that still reaches the low-level IPC path means an IOS_* wrapper is not HLE'd.
HLE(__ios_Ipc2)
{
    std::fprintf(stderr, "[ios] unhandled IPC request from lr=%08llX (fd/req r3=%08X)\n", (unsigned long long)ctx.lr, ctx.r3.u32);
    ctx.r3.s64 = -4;
}

// Unnamed in the decomp: fn_80212730 = IOS_Read(fd, buf, len), fn_80212938 = IOS_Write(fd, buf, len)
// (request types 3/4, between IOS_ReadAsync/IOS_WriteAsync/IOS_SeekAsync).
HOOK(80212730) { int32_t r = Read(ctx.r3.s32, ctx.r4.u32, ctx.r5.u32); Log("read", ctx.r3.s32, ctx.r4.u32, ctx.r5.u32, r); ctx.r3.s64 = r; }
HOOK(80212938) { int32_t r = Write(ctx.r3.s32, ctx.r4.u32, ctx.r5.u32); Log("write", ctx.r3.s32, ctx.r4.u32, ctx.r5.u32, r); ctx.r3.s64 = r; }

