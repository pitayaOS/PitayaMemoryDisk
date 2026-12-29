// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0

// The decisions about addresses and block numbers. Nothing here needs a kernel or touches memory of the disk.

#pragma once

#include <stdint.h>

namespace bootmemory {

constexpr uint64_t kBlockSize = 512;
constexpr uint64_t kPageSize = 16384;

struct Range {
    uint64_t start;
    uint64_t length;
};

// Two 64-bit numbers as the device tree has them: little-endian, at any alignment.
constexpr uint64_t littleEndian64(const uint8_t *bytes)
{
    uint64_t number = 0;
    for (int i = 7; i >= 0; i--) {
        number = number << 8 | bytes[i];
    }
    return number;
}

// The reason why this cannot be an image, or nullptr if it can. `memory` is the board's memory, nullptr if unknown.
constexpr const char *whyNotAnImage(Range image, const Range *memory)
{
    if (image.start == 0) {
        return "the address is zero";
    }
    if (image.length == 0) {
        return "the length is zero";
    }
    if (image.start % kPageSize != 0) {
        return "the address is not a multiple of 16 KiB";
    }
    if (image.length % kPageSize != 0) {
        return "the length is not a multiple of 16 KiB";
    }
    if (image.length > UINT64_MAX - image.start) {
        return "address and length together overflow";
    }
    if (!memory) {
        return "the device tree does not tell the board's memory";
    }
    if (image.start < memory->start || image.start - memory->start > memory->length ||
        image.length > memory->length - (image.start - memory->start)) {
        return "it is not inside the board's memory";
    }
    return nullptr;
}

// Whether `count` blocks from block `first` are all on a disk of `blocks` blocks.
constexpr bool isOnDisk(uint64_t first, uint64_t count, uint64_t blocks)
{
    return first <= blocks && count <= blocks - first;
}

} // namespace bootmemory
