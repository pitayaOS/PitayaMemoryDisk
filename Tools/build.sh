#!/bin/bash
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
# build.sh: builds the kext with Xcode, outside the IDE, into build/xcode/Build/Products/<configuration>, and compares it with every Kernel Debug Kit from macOS 26.5 on that is installed
# build.sh test: runs the unit tests
# If the folder Shared is there, it waits for its turn in the queue for builds. CONFIGURATION=Debug for a debug build.
cd "$(dirname "$0")/.." && mkdir -p build || exit 1
case "${1:-build}" in build) scheme=PitayaMemoryDisk; what=(-configuration "${CONFIGURATION:-Release}" build);; test) scheme=PitayaMemoryDiskTests; what=(-destination platform=macOS test);; *) sed -n 4,6p "$0"; exit 2;; esac
queue=(../RaspberryPiDrivers/Shared/queued.sh build); [ -x "${queue[0]}" ] || queue=(env)
log="build/${1:-build}.log"; r=0
"${queue[@]}" xcodebuild -project PitayaMemoryDisk.xcodeproj -scheme "$scheme" -derivedDataPath build/xcode "${what[@]}" > "$log" 2>&1 || r=$?
grep -E '(error|warning): |^error|(BUILD|TEST) (SUCC|FAIL)|instructions, none|^Test Case.*failed|^FAIL|Executed ' "$log" | sort -u | cut -c1-300
[ $r = 0 ] && [ "$scheme" = PitayaMemoryDisk ] || exit $r
kext="build/xcode/Build/Products/${CONFIGURATION:-Release}/PitayaMemoryDisk.kext"; mkdir -p build/processor
python3 -I -B Tools/processor.py "$kext/Contents/MacOS/PitayaMemoryDisk" build/processor && python3 -I -B Tools/symbols.py "$kext/Contents/MacOS/PitayaMemoryDisk" && exit 0
rm -rf "$kext"; exit 1 # so that nobody takes it
