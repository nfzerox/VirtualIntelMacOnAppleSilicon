#!/usr/bin/env python3
"""Sources/CEngine/recip_tables.c and the model in include/recip.h, against Rosetta.
Reads the two tables back from Rosetta, checks they are the ones in the source tree, then runs every 32-bit input through rcpps and rsqrtps
under Rosetta against the model, with the scalar forms and the status flags. A couple of seconds on eight cores.
--write rewrites recip_tables.c from what Rosetta gives first: the model is then proven against that, as always.
Tests/test-recip.py holds the engine to the same model."""
import os
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
cengine = os.path.join(here, "..", "Sources", "CEngine")
out = os.path.join(here, "..", ".build", "recip-tables")
tables = os.path.join(cengine, "recip_tables.c")
os.makedirs(out, exist_ok=True)

source = os.path.join(here, "recip-tables.c")
derive, prove = os.path.join(out, "derive"), os.path.join(out, "prove")
subprocess.run(["clang", "-arch", "x86_64", "-O2", source, "-o", derive], check=True)
words = subprocess.run([derive], capture_output=True, text=True, check=True).stdout.split()
assert len(words) == 4096
text = "// Written by Tests/recip-tables.py from what Rosetta returns. Do not edit: run that with --write.\n#include \"recip.h\"\n\n"
text += "const uint32_t engine_recip_table[2 * RECIP_ENTRIES] = {\n"
for i in range(0, 4096, 8):
    text += "    " + " ".join("0x%s," % w for w in words[i:i + 8]) + "\n"
text += "};\n\nconst uint32_t *engine_recip_table_ptr(void) { return engine_recip_table; }\n"
if "--write" in sys.argv[1:]:
    open(tables, "w").write(text)
    print("wrote", os.path.relpath(tables))
elif not os.path.exists(tables) or open(tables).read() != text:
    print("FAIL: Rosetta's tables are not the ones in recip_tables.c. --write takes Rosetta's.")
    sys.exit(1)
subprocess.run(["clang", "-arch", "x86_64", "-O2", "-DPROVE", "-I" + os.path.join(cengine, "include"), source, tables, "-o", prove], check=True)
r = subprocess.run([prove], capture_output=True, text=True)
print(r.stdout, end="")
print("pass rcpps and rsqrtps: the model is Rosetta for every input" if r.returncode == 0 else "FAIL the model differs from Rosetta")
sys.exit(r.returncode)
