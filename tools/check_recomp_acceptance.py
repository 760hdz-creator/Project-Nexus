"""Recompile acceptance check: exits 0 only if the recompiler log and generated/ are clean.

usage: python -I tools/check_recomp_acceptance.py <recomp.log> [generated dir]

error_sites: `// ERROR` (call to an address that is not a known function), minus ALLOWED_ERRORS.
cut_functions: body whose last statement is a conditional return (analysis stopped early).
table_calls: lwzx-from-table + mtctr + bctr left as a plain indirect call (jump table not in
  assets/brawl.jumptargets.bin, so no switch(ctr) was emitted).
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FUNC = re.compile(r"PPC_FUNC_IMPL\(__imp__(sub_[0-9A-F]+|_xstart)\) \{(.*?)\n\}\n", re.S)
TABLE_CALL = re.compile(r"// lwzx (r\d+),r\d+,r\d+\n.*\n\s*// mtctr \1\n.*\n\s*// bctr \n\s*PPC_CALL_INDIRECT_FUNC")
# .init boot code that jumps into exception vectors; replaced by HLE.
ALLOWED_ERRORS = {"sub_800053C0"}


def main():
    log = Path(sys.argv[1]).read_text(errors="replace")
    generated = Path(sys.argv[2]) if len(sys.argv) > 2 else ROOT / "generated"
    unrecognized = log.count("Unrecognized instruction") + log.count("Unrecognized Broadway instruction")
    switch_errors = len(re.findall(r"Switch case at [0-9A-F]+ is trying to jump outside function", log))
    error_sites = functions = cut_functions = table_calls = 0
    for cpp in generated.glob("ppc_recomp.*.cpp"):
        text = cpp.read_text(errors="replace")
        table_calls += len(TABLE_CALL.findall(text))
        for name, body in FUNC.findall(text):
            functions += 1
            if name not in ALLOWED_ERRORS:
                error_sites += body.count("// ERROR")
            code = [l.strip() for l in body.split("\n") if l.strip() and not l.strip().startswith("//")]
            if code and code[-1].startswith("if (") and code[-1].endswith("return;"):
                cut_functions += 1
    print(f"unrecognized={unrecognized} switch_errors={switch_errors} error_sites={error_sites} "
          f"cut_functions={cut_functions} table_calls={table_calls} functions={functions}")
    return 0 if unrecognized == switch_errors == error_sites == cut_functions == table_calls == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
