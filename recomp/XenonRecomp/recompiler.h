#pragma once

#include "pch.h"
#include <bitset>
#include <functional>
#include "recompiler_config.h"

struct RecompilerLocalVariables
{
    bool ctr{};
    bool xer{};
    bool reserved{};
    bool cr[8]{};
    bool r[32]{};
    bool f[32]{};
    bool ps1[32]{};
    bool v[128]{};
    bool env{};
    bool temp{};
    bool vTemp{};
    bool ea{};
};

// Broadway (Wii) encodings the Xenon disassembler does not know or decodes as VMX.
inline bool IsBroadwayOnly(uint32_t raw)
{
    uint32_t op = raw >> 26;
    if (op == 4 || op == 56 || op == 57 || op == 60 || op == 61)
        return true;
    if (op == 31)
    {
        uint32_t xo = (raw >> 1) & 1023;
        uint32_t spr = ((raw >> 16) & 31) | (((raw >> 11) & 31) << 5);
        return (xo == 467 || xo == 339) && spr != 1 && spr != 8 && spr != 9;
    }
    return false;
}

enum class CSRState
{
    Unknown,
    FPU,
    VMX
};

struct Recompiler
{
    // Enforce In-order Execution of I/O constant for quick comparison
    static constexpr uint32_t c_eieio = 0xAC06007C;
    Image image;
    std::vector<Function> functions;
    std::string out;
    size_t cppFileIndex = 0;
    RecompilerConfig config;
    std::bitset<32> wgpipeRegs; // Broadway: registers holding the WGPIPE base in the current function
    std::vector<std::pair<uint32_t, uint32_t>> spliceRanges; // C2 blocks inlined into the current function
    std::unordered_set<size_t> spliceLabels;                  // labels of the function being recompiled

    bool EmitSpliceRaw(const Function& fn, uint32_t site, uint32_t end, uint32_t at, uint32_t w,
        const std::function<void()>& toSitePlus4);
    bool EmitSplice(const Function& fn, uint32_t site, uint32_t end, const RecompilerSplice& sp,
        std::unordered_map<uint32_t, RecompilerSwitchTable>::iterator& switchTable,
        RecompilerLocalVariables& localVariables, CSRState& csrState);

    // Branch target that is a label of the current function (its body or a C2 block spliced into it).
    bool IsLocal(const Function& fn, uint32_t target) const
    {
        if (target >= fn.base && target < fn.base + fn.size)
            return true;
        for (auto& [lo, hi] : spliceRanges)
            if (target >= lo && target < hi)
                return true;
        return false;
    }

    bool LoadConfig(const std::string_view& configFilePath);

    template<class... Args>
    void print(fmt::format_string<Args...> fmt, Args&&... args)
    {
        fmt::vformat_to(std::back_inserter(out), fmt.get(), fmt::make_format_args(args...));
    }

    template<class... Args>
    void println(fmt::format_string<Args...> fmt, Args&&... args)
    {
        fmt::vformat_to(std::back_inserter(out), fmt.get(), fmt::make_format_args(args...));
        out += '\n';
    }

    void Analyse();

    // TODO: make a RecompileArgs struct instead this is getting messy
    bool Recompile(
        const Function& fn,
        uint32_t base,
        const ppc_insn& insn,
        const uint32_t* data,
        std::unordered_map<uint32_t, RecompilerSwitchTable>::iterator& switchTable,
        RecompilerLocalVariables& localVariables,
        CSRState& csrState);

    bool Recompile(const Function& fn);

    void Recompile(const std::filesystem::path& headerFilePath);

    void SaveCurrentOutData(const std::string_view& name = std::string_view());
};
