# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0

# Shows that a kext has only instructions of a Cortex-A76 without floating point and vectors, plus those of pointer
# authentication that the kernel of the Raspberry Pi 5 can replace.
# The disassembler is told that the processor has nothing else, so it has no name for anything else.

import re
import subprocess
import sys

binary, scratch = sys.argv[1:]


def instructions(path):
    text = subprocess.run(
        ["xcrun", "llvm-objdump", "--triple=arm64-apple-macos", "--mcpu=cortex-a76",
         "--mattr=+pauth,-neon,-fp-armv8", "--disassemble", path],
        check=True, capture_output=True, text=True).stdout
    found = re.findall(r"^\s*([0-9a-f]+):\s+([0-9a-f]{8})\s+(.*)$", text, re.M)
    return [(int(address, 16), int(word, 16), rest.split("//")[0].strip()) for address, word, rest in found]


def complaint(word, text):
    # What has only a number instead of a name (S0_3_C3_C0_7) belongs to a later processor too.
    if text.startswith((".", "udf")) or "<unknown>" in text or re.search(r"\bS\d_\d+_C\d+_C\d+_\d", text):
        return "not an instruction of this processor"
    if word in (0xD69F0BFF, 0xD69F0FFF):  # eretaa, eretab
        return "a return from an exception that the kernel does not replace"
    if word & 0xFF200400 == 0xF8200400:  # ldraa, ldrab
        offset = ((word >> 22 & 1) << 9 | word >> 12 & 0x1FF)
        offset = (offset - 0x400 if offset & 0x200 else offset) * 8
        writes_back = bool(word & 0x800)
        if offset < -256 or (writes_back and offset > 255):
            return "a form of ldraa/ldrab that the kernel cannot replace"
    return None


# The check itself is checked first: with instructions that it must find, and with some that it must let pass.
forbidden = """fadd d0, d1, d2
ldr q0, [x0]
movi v0.2d, #0
ldapur x0, [x1, #8]
sb
cfinv
eretaa
eretab
ldraa x0, [x1, #-264]
ldraa x0, [x1, #256]!
ldrab x0, [x1, #-512]!"""
allowed = """ldraa x0, [x1, #-256]
ldrab x0, [x1, #4088]
ldraa x0, [x1, #248]!
pacibsp
retab
casal x0, x1, [x2]
dmb ish"""
sample = scratch + "/sample"
with open(sample + ".s", "w") as file:
    file.write(forbidden + "\n" + allowed + "\n")
subprocess.run(["xcrun", "clang", "-target", "arm64e-apple-macos26.5", "-mcpu=apple-m4", "-c", sample + ".s", "-o",
                sample + ".o"], check=True)
sampled = [bool(complaint(word, text)) for _, word, text in instructions(sample + ".o")]
wanted = [True] * len(forbidden.splitlines()) + [False] * len(allowed.splitlines())
if sampled != wanted:
    sys.exit(f"processor.py: the check does not work: {sampled}, expected {wanted}")

code = instructions(binary)
if len(code) < 100:
    sys.exit("processor.py: no code found in the kext")
bad = [(address, text, why) for address, word, text in code if (why := complaint(word, text))]
for address, text, why in bad:
    print(f"  {address:x}: {text}: {why}")
if bad:
    sys.exit(1)
print(f"{len(code)} instructions, all of them allowed; {len(forbidden.splitlines())} forbidden samples were found")
