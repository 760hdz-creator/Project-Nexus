#!/bin/sh
# runtime/game/linux_prelude.h: the C/C++ and simde headers ppc_context.h includes, expanded once here (Ubuntu 24.04 /
# WSL) so a player's PC needs no headers at all (tools/game_lib.py). Run before tools/package.py --linux.
# The text is glibc / libstdc++ (GCC runtime exception) / clang / simde header code under their own licenses.
set -e
root="$(cd "$(dirname "$0")/.." && pwd)"
cxx="$(cd "$root" && python3 -c 'import sys; sys.path.insert(0, "tools"); import game_lib; print(game_lib.compiler(lambda s: None))')"
tmp="$(mktemp -d)"
cd "$root" && python3 -c 'import sys; sys.path.insert(0, "tools"); import game_lib
print("".join(f"#include <{h}>\n" for h in game_lib.STD_HEADERS))' > "$tmp/in.cpp"
{
    echo '#pragma GCC system_header'
    "$cxx" --target=x86_64-unknown-linux-gnu --gcc-toolchain=/usr -std=c++20 -O2 -DNDEBUG -ffp-model=strict -fPIC \
        -E -dD -P -I recomp/thirdparty/simde "$tmp/in.cpp"
} > "$tmp/out.h"
# Macros the compiler predefines come back on the player's run: drop them (they would only warn as redefined).
"$cxx" --target=x86_64-unknown-linux-gnu -std=c++20 -O2 -DNDEBUG -ffp-model=strict -fPIC -E -dM -x c++ /dev/null | sort > "$tmp/pre.txt"
grep -v -x -F -f "$tmp/pre.txt" "$tmp/out.h" > "$root/runtime/game/linux_prelude.h"
rm -rf "$tmp"
ls -la "$root/runtime/game/linux_prelude.h"
