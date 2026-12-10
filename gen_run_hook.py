#!/usr/bin/env python3
# Generate build/gen/run_hook.h (RUNSYSTEM_HOOK string literal) from
# hooks/runsystem.sh.  Hex escapes keep the shell text byte-exact
# without C-string quoting hazards; 16 bytes per source line keeps
# diffs reviewable.
import pathlib, sys
src = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "hooks/runsystem.sh")
dst = pathlib.Path(sys.argv[2] if len(sys.argv) > 2 else "build/gen/run_hook.h")
data = src.read_bytes()
parts = ["".join("\\x%02x" % b for b in data[i:i+16])
         for i in range(0, len(data), 16)]
dst.write_text('#define RUNSYSTEM_HOOK "' + '" \\\n"'.join(parts) + '"\n')
