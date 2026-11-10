#pragma once
#include <algorithm>
#include <cstring>
#include <string>
struct PPCContext;
// printf-style format string at guest fmtAddr; varargs start in GPR r<firstGpr> and f1.
std::string GuestFormat(PPCContext& ctx, uint32_t fmtAddr, int firstGpr);
