// Broadway (Wii / Gekko) instruction emission. Included inside Recompiler::Recompile
// after the register lambdas (r, f, cr, temp) are defined.
// Handles: paired singles (primary opcode 4), psq_l/psq_lu/psq_st/psq_stu (56, 57, 60, 61),
// psq_lx/psq_lux/psq_stx/psq_stux, dcbz_l, mtspr/mfspr of GQR0-7.
// Semantics follow the Broadway user manual; Dolphin's interpreter is a read-only reference.
//
// Returns: 1 = handled, 0 = not a Broadway-only instruction (fall through), -1 = unknown encoding.
{
    const uint32_t raw = ByteSwap(*data);
    const uint32_t op = raw >> 26;
    const uint32_t rD = (raw >> 21) & 31, rA = (raw >> 16) & 31, rB = (raw >> 11) & 31, rC = (raw >> 6) & 31;
    const bool rc = raw & 1;

    auto p1 = [&](size_t index)
        {
            if ((config.nonArgumentRegistersAsLocalVariables && index == 0) ||
                (config.nonVolatileRegistersAsLocalVariables && index >= 14))
            {
                localVariables.ps1[index] = true;
                return fmt::format("ps1_{}", index);
            }
            return fmt::format("ctx.ps1[{}]", index);
        };

    // ps0 / ps1 expressions for FPR n
    auto a0 = [&](size_t n) { return f(n) + ".f64"; };
    auto a1 = [&](size_t n) { return p1(n); };

    auto ea = [&](int32_t disp, uint32_t ra) -> std::string
        {
            if (ra == 0) return fmt::format("{}", uint32_t(disp));
            return fmt::format("({}.u32 + {})", r(ra), disp);
        };
    auto eax = [&](uint32_t ra, uint32_t rb) -> std::string
        {
            if (ra == 0) return fmt::format("{}.u32", r(rb));
            return fmt::format("({}.u32 + {}.u32)", r(ra), r(rb));
        };

    auto emitResult = [&](const std::string& ps0, const std::string& ps1)
        {
            // compute both before writing (sources may alias rD)
            println("\t{{ double _p0 = double(float({})); double _p1 = double(float({}));", ps0, ps1);
            println("\t  {} = _p0; {} = _p1; }}", a0(rD), a1(rD));
            if (rc)
                fmt::println("Broadway: Rc=1 paired-single op at {:X} (CR1 not updated)", base);
        };

    auto emitPsqLoad = [&](const std::string& addr, uint32_t w, uint32_t gqr, uint32_t updateReg)
        {
            println("\t{{ uint32_t _ea = {};", addr);
            println("\t  ppc_psq_load(base, _ea, ctx.gqr[{}], {}, {}, {});", gqr, w, a0(rD), a1(rD));
            if (updateReg)
                println("\t  {}.u32 = _ea;", r(updateReg));
            println("\t}}");
        };

    auto emitPsqStore = [&](const std::string& addr, uint32_t w, uint32_t gqr, uint32_t updateReg)
        {
            println("\t{{ uint32_t _ea = {};", addr);
            println("\t  ppc_psq_store(base, _ea, ctx.gqr[{}], {}, {}, {});", gqr, w, a0(rD), a1(rD));
            if (updateReg)
                println("\t  {}.u32 = _ea;", r(updateReg));
            println("\t}}");
        };

    auto emitCompare = [&](bool slot1)
        {
            uint32_t crf = rD >> 2;
            auto x = slot1 ? a1(rA) : a0(rA);
            auto y = slot1 ? a1(rB) : a0(rB);
            println("\t{}.lt = {} < {}; {}.gt = {} > {}; {}.eq = {} == {}; {}.so = std::isnan({}) || std::isnan({});",
                cr(crf), x, y, cr(crf), x, y, cr(crf), x, y, cr(crf), x, y);
        };

    int broadwayResult = 0;

    if (op == 56 || op == 57 || op == 60 || op == 61)
    {
        int32_t d = int32_t(raw << 20) >> 20;
        uint32_t w = (raw >> 15) & 1, gqr = (raw >> 12) & 7;
        println("\t// {} f{}, {}(r{}), {}, {}", op == 56 ? "psq_l" : op == 57 ? "psq_lu" : op == 60 ? "psq_st" : "psq_stu", rD, d, rA, w, gqr);
        bool update = (op == 57 || op == 61);
        if (op < 60) emitPsqLoad(ea(d, rA), w, gqr, update ? rA : 0);
        else emitPsqStore(ea(d, rA), w, gqr, update ? rA : 0);
        broadwayResult = 1;
    }
    else if (op == 4)
    {
        uint32_t xo5 = (raw >> 1) & 31;
        uint32_t xo10 = (raw >> 1) & 1023;
        println("\t// ps 0x{:08X}", raw);
        broadwayResult = 1;
        switch (xo5)
        {
        case 6: case 7: // psq_lx / psq_lux / psq_stx / psq_stux
        {
            uint32_t w = (raw >> 10) & 1, gqr = (raw >> 7) & 7;
            bool update = (raw >> 6) & 1;
            if (xo5 == 6) emitPsqLoad(eax(rA, rB), w, gqr, update ? rA : 0);
            else emitPsqStore(eax(rA, rB), w, gqr, update ? rA : 0);
            break;
        }
        case 10: emitResult(a0(rA) + " + " + a1(rB), a1(rC)); break;                       // ps_sum0
        case 11: emitResult(a0(rC), a0(rA) + " + " + a1(rB)); break;                       // ps_sum1
        case 12: emitResult(a0(rA) + " * " + a0(rC), a1(rA) + " * " + a0(rC)); break;      // ps_muls0
        case 13: emitResult(a0(rA) + " * " + a1(rC), a1(rA) + " * " + a1(rC)); break;      // ps_muls1
        case 14: emitResult("std::fma(" + a0(rA) + ", " + a0(rC) + ", " + a0(rB) + ")",    // ps_madds0
                            "std::fma(" + a1(rA) + ", " + a0(rC) + ", " + a1(rB) + ")"); break;
        case 15: emitResult("std::fma(" + a0(rA) + ", " + a1(rC) + ", " + a0(rB) + ")",    // ps_madds1
                            "std::fma(" + a1(rA) + ", " + a1(rC) + ", " + a1(rB) + ")"); break;
        case 18: emitResult(a0(rA) + " / " + a0(rB), a1(rA) + " / " + a1(rB)); break;      // ps_div
        case 20: emitResult(a0(rA) + " - " + a0(rB), a1(rA) + " - " + a1(rB)); break;      // ps_sub
        case 21: emitResult(a0(rA) + " + " + a0(rB), a1(rA) + " + " + a1(rB)); break;      // ps_add
        case 23: emitResult(a0(rA) + " >= 0.0 ? " + a0(rC) + " : " + a0(rB),              // ps_sel
                            a1(rA) + " >= 0.0 ? " + a1(rC) + " : " + a1(rB)); break;
        case 24: emitResult("1.0 / " + a0(rB), "1.0 / " + a1(rB)); break;                  // ps_res
        case 25: emitResult(a0(rA) + " * " + a0(rC), a1(rA) + " * " + a1(rC)); break;      // ps_mul
        case 26: emitResult("1.0 / std::sqrt(" + a0(rB) + ")", "1.0 / std::sqrt(" + a1(rB) + ")"); break; // ps_rsqrte
        case 28: emitResult("std::fma(" + a0(rA) + ", " + a0(rC) + ", -" + a0(rB) + ")",   // ps_msub
                            "std::fma(" + a1(rA) + ", " + a1(rC) + ", -" + a1(rB) + ")"); break;
        case 29: emitResult("std::fma(" + a0(rA) + ", " + a0(rC) + ", " + a0(rB) + ")",    // ps_madd
                            "std::fma(" + a1(rA) + ", " + a1(rC) + ", " + a1(rB) + ")"); break;
        case 30: emitResult("-std::fma(" + a0(rA) + ", " + a0(rC) + ", -" + a0(rB) + ")",  // ps_nmsub
                            "-std::fma(" + a1(rA) + ", " + a1(rC) + ", -" + a1(rB) + ")"); break;
        case 31: emitResult("-std::fma(" + a0(rA) + ", " + a0(rC) + ", " + a0(rB) + ")",   // ps_nmadd
                            "-std::fma(" + a1(rA) + ", " + a1(rC) + ", " + a1(rB) + ")"); break;
        default:
            switch (xo10)
            {
            case 0: case 32: emitCompare(false); break;   // ps_cmpu0 / ps_cmpo0
            case 64: case 96: emitCompare(true); break;   // ps_cmpu1 / ps_cmpo1
            // Moves/merges do not round (bit copies of the source slots).
            case 40:  println("\t{} = -{}; {} = -{};", a0(rD), a0(rB), a1(rD), a1(rB)); break;                         // ps_neg
            case 72:  println("\t{} = {}; {} = {};", a0(rD), a0(rB), a1(rD), a1(rB)); break;                           // ps_mr
            case 136: println("\t{} = -std::fabs({}); {} = -std::fabs({});", a0(rD), a0(rB), a1(rD), a1(rB)); break;   // ps_nabs
            case 264: println("\t{} = std::fabs({}); {} = std::fabs({});", a0(rD), a0(rB), a1(rD), a1(rB)); break;     // ps_abs
            case 528: println("\t{{ double _p0 = {}, _p1 = {}; {} = _p0; {} = _p1; }}", a0(rA), a0(rB), a0(rD), a1(rD)); break; // ps_merge00
            case 560: println("\t{{ double _p0 = {}, _p1 = {}; {} = _p0; {} = _p1; }}", a0(rA), a1(rB), a0(rD), a1(rD)); break; // ps_merge01
            case 592: println("\t{{ double _p0 = {}, _p1 = {}; {} = _p0; {} = _p1; }}", a1(rA), a0(rB), a0(rD), a1(rD)); break; // ps_merge10
            case 624: println("\t{{ double _p0 = {}, _p1 = {}; {} = _p0; {} = _p1; }}", a1(rA), a1(rB), a0(rD), a1(rD)); break; // ps_merge11
            case 1014: println("\tmemset(base + ({} & ~31u), 0, 32);", eax(rA, rB)); break;                          // dcbz_l
            default: broadwayResult = -1; break;
            }
            if (rc && broadwayResult == 1 && xo10 >= 40)
                fmt::println("Broadway: Rc=1 paired-single op at {:X} (CR1 not updated)", base);
            break;
        }
    }
    else if (op == 31)
    {
        uint32_t xo = (raw >> 1) & 1023;
        uint32_t spr = ((raw >> 16) & 31) | (((raw >> 11) & 31) << 5);
        if ((xo == 467 || xo == 339) && spr >= 912 && spr <= 919) // mtspr / mfspr GQRn
        {
            if (xo == 467) println("\t// mtspr GQR{}, r{}\n\tctx.gqr[{}] = {}.u32;", spr - 912, rD, spr - 912, r(rD));
            else println("\t// mfspr r{}, GQR{}\n\t{}.u64 = ctx.gqr[{}];", rD, spr - 912, r(rD), spr - 912);
            broadwayResult = 1;
        }
        else if ((xo == 467 || xo == 339) && spr != 1 && spr != 8 && spr != 9) // supervisor/HID/WPAR/DMA/BAT SPRs: ignore writes, reads 0 (OS code using them is HLE'd)
        {
            if (xo == 467) println("\t// mtspr {} ignored", spr);
            else println("\t// mfspr {} -> 0\n\t{}.u64 = 0;", spr, r(rD));
            broadwayResult = 1;
        }
    }

    if (broadwayResult != 0)
        return broadwayResult > 0;
}
