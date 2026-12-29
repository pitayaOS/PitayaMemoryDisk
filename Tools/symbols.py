# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0

# Compares the kext with Apple's Kernel Debug Kits, as far as they are installed: whether everything it needs is
# exported there by the libraries that it declares, and whether its methods lie where IOStorageFamily calls them.
# Also: name, version and executable.

import glob
import os
import plistlib
import re
import subprocess
import sys

binary = sys.argv[1]
extensions = "/System/Library/Extensions/"
system = extensions + "System.kext/PlugIns/"
FAMILY = "com.apple.iokit.IOStorageFamily"
libraries = {  # what the kext may declare: executable and property list in a kit
    FAMILY: (extensions + "IOStorageFamily.kext/Contents/MacOS/IOStorageFamily",
             extensions + "IOStorageFamily.kext/Contents/Info.plist"),
    "com.apple.kpi.iokit": (system + "IOKit.kext/IOKit", system + "IOKit.kext/Info.plist"),
    "com.apple.kpi.libkern": (system + "Libkern.kext/Libkern", system + "Libkern.kext/Info.plist"),
}


def output(*command):
    return subprocess.run(["xcrun", *command], check=True, capture_output=True, text=True).stdout


def names(path, *options):
    return set(output("nm", "-arch", "arm64e", "-j", *options, path).split())


def properties(path):
    with open(path, "rb") as file:
        return plistlib.load(file)


def version(text):
    return [int(number) for number in re.match(r"[\d.]+", text)[0].split(".")]


info = properties(os.path.dirname(binary) + "/../Info.plist")
if info["CFBundleExecutable"] != os.path.basename(binary):
    sys.exit("symbols.py: CFBundleExecutable is not the name of the executable")
with open(binary, "rb") as file:
    content = file.read()
# The kernel reads name and version from kmod_info: two fields of 64 bytes, one behind the other
if b"".join(info[key].encode().ljust(64, b"\0") for key in ("CFBundleIdentifier", "CFBundleVersion")) not in content:
    sys.exit("symbols.py: the binary and Info.plist differ in name or version")

device = info["IOKitPersonalities"]["PitayaMemoryDisk"]["Device Characteristics"]
if device["Product Revision Level"] != info["CFBundleVersion"]:
    sys.exit("symbols.py: the disk's revision is not the version of the kext")

needed = names(binary, "-u")
from_family = {name for name in needed if "BlockStorage" in name or "9IOStorage" in name}
declared = info["OSBundleLibraries"]
if set(declared) != set(libraries):
    sys.exit("symbols.py: OSBundleLibraries has to be " + ", ".join(sorted(libraries)))

# Where IOBlockStorageDriver of the kits 26.5 (25F71) and 26.7.5 (25G450) finds a method: offset in the table, signature of the pointer.
slots = {
    "doEjectMedia": (0x880, 0x4616),
    "reportBlockSize": (0x8C8, 0x9D3B),
    "reportEjectability": (0x8D0, 0xBE2B),
    "reportMaxValidBlock": (0x8E0, 0x7DB0),
    "reportMediaState": (0x8E8, 0xD54E),
    "reportRemovability": (0x8F8, 0xA1C8),
    "reportWriteProtection": (0x900, 0xDEC3),
    "doAsyncReadWrite": (0x918, 0xE37B),
    "doSynchronize": (0x940, 0xF087),
}
address = {}
for value, name in re.findall(r"^([0-9a-f]+) \S (\S+)$", output("nm", "-U", binary), re.M):
    address[name] = int(value, 16)
fixups = {}
for place, target, signature in re.findall(r"0x([0-9A-F]+)\s+auth-rebase\s+0x([0-9A-F]+) \(div=0x([0-9A-F]+)",
                                           output("dyld_info", "-fixups", binary)):
    fixups[int(place, 16)] = (int(target, 16), int(signature, 16))
table = address["__ZTV16PitayaMemoryDisk"] + 16
for method, (offset, signature) in slots.items():
    code = next(value for name, value in address.items() if f"16PitayaMemoryDisk{len(method)}{method}E" in name)
    if fixups.get(table + offset) != (code, signature):
        sys.exit(f"symbols.py: {method} is not where IOStorageFamily calls it")
print(f"{len(slots)} methods lie where IOStorageFamily calls them")

kits = sorted(kit for kit in glob.glob("/Library/Developer/KDKs/KDK_*.kdk")
              if tuple(map(int, re.search(r"KDK_(\d+)\.(\d+)", kit).groups())) >= (26, 5))
if not kits:
    sys.exit("symbols.py: no Kernel Debug Kit of macOS 26.5 or later is installed, so the kext cannot be compared")
for kit in kits:
    exported = set()
    wanted = needed
    what = "I/O Kit and libkern and IOStorageFamily"
    for library, (executable, plist) in libraries.items():
        if library == FAMILY and not os.path.exists(kit + executable):
            wanted = needed - from_family
            what = "I/O Kit and libkern; the kit has no IOStorageFamily"
            continue
        exported |= names(kit + executable, *(("-g", "-U") if library == FAMILY else ()))
        theirs = properties(kit + plist)
        if not version(theirs["OSBundleCompatibleVersion"]) <= version(declared[library]) <= version(
                theirs["CFBundleVersion"]):
            sys.exit(f"symbols.py: {os.path.basename(kit)} has no {library} that fits version {declared[library]}")
    missing = sorted(wanted - exported)
    if missing:
        sys.exit(f"symbols.py: {os.path.basename(kit)} lacks " + ", ".join(missing))
    print(f"{os.path.basename(kit)}: has all {len(wanted)} symbols ({what})")
