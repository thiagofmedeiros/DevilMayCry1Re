"""Compares every instruction in the generated code with the game file. Run after regenerating: must find 0 differences."""
import pathlib, re, struct, sys

root = pathlib.Path(__file__).resolve().parent.parent
elf = (root / "extracted" / "SLUS_202.16").read_bytes()
header = struct.unpack_from("<I", elf, 28)[0]
_, start, base, _, size = struct.unpack_from("<5I", elf, header)
word = re.compile(rb"// 0x([0-9a-f]+): 0x([0-9a-f]+) ")
bad = []
for file in (root / "recomp" / "gen").glob("*.cpp"):
    for a, w in word.findall(file.read_bytes()):
        a, w = int(a, 16), int(w, 16)
        if base <= a < base + size - 3 and struct.unpack_from("<I", elf, start + a - base)[0] != w:
            bad.append((a, file.name, w))
for a, name, w in sorted(bad):
    print(f"{a:#x} {name}: generated {w:#010x}, disc {struct.unpack_from('<I', elf, start + a - base)[0]:#010x}")
print(len(bad), "differences")
sys.exit(bool(bad))
