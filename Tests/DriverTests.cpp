// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0

// Tests of the driver on a Mac, against the stand-in for I/O Kit in Standin.h.

#include "PitayaMemoryDisk.cpp"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstring>
#include <random>
#include <thread>
#include <unistd.h>

using bootmemory::Range;
constexpr uint64_t KiB = 1024, MiB = 1024 * KiB, GiB = 1024 * MiB;

static int failures;
static const char *current;

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            failures++; \
            printf("FAIL %s: line %d: %s\n", current, __LINE__, #condition); \
        } \
    } while (0)

// ---- The board

constexpr uint64_t kImage = 0x47004000, kLength = 256 * KiB, kBlocks = kLength / 512;
constexpr uint64_t kBefore = 64 * KiB, kBehind = 64 * KiB; // memory of others next to the image
constexpr uint64_t kBuffers = 0x90000000; // requests have their buffers here

static uint8_t *everything; // the memory from kImage - kBefore
static std::vector<uint8_t> expected; // what has to be in it
static uint8_t *disk() { return expected.data() + kBefore; }

static std::vector<uint8_t> numbers(std::initializer_list<uint64_t> values)
{
    std::vector<uint8_t> bytes;
    for (uint64_t value : values) {
        for (int i = 0; i < 8; i++) {
            bytes.push_back(static_cast<uint8_t>(value >> 8 * i));
        }
    }
    return bytes;
}

static void setTree(const char *node, const char *name, OSObject *value)
{
    IORegistryEntry *&entry = IORegistryEntry::tree[node];
    if (!entry) {
        entry = new IORegistryEntry;
    }
    entry->setProperty(name, value);
}

static void clearTree()
{
    for (auto &node : IORegistryEntry::tree) {
        node.second->release();
    }
    IORegistryEntry::tree.clear();
}

static void makeTree(uint64_t dramBase, uint64_t dramSize)
{
    clearTree();
    setTree("/chosen", "dram-base", new OSData(numbers({ dramBase })));
    setTree("/chosen", "dram-size", new OSData(numbers({ dramSize })));
}

static void setDisk(uint64_t address, uint64_t length)
{
    setTree("/chosen/memory-map", "PiDisk", new OSData(numbers({ address, length })));
    standin::image = { address, length };
}

static void makeBoard()
{
    standin::memory.clear();
    standin::log.clear();
    standin::copies = 0;
    standin::image = {};
    standin::onlyLook = false;
    reported = 0;
    everything = standin::addMemory(kImage - kBefore, kBefore + kLength + kBehind);
    std::mt19937 random(1);
    expected.resize(kBefore + kLength + kBehind);
    for (uint8_t &byte : expected) {
        byte = static_cast<uint8_t>(random());
    }
    memcpy(everything, expected.data(), expected.size());
    makeTree(0, 8 * GiB);
}

// ---- What I/O Kit and IOBlockStorageDriver do with the driver

static PitayaMemoryDisk *match()
{
    IOService resources;
    PitayaMemoryDisk *service = new PitayaMemoryDisk;
    if (service->start(&resources)) {
        return service;
    }
    CHECK(service->registered == 0);
    service->release();
    return nullptr;
}

static PitayaMemoryDisk *goodDisk()
{
    setDisk(kImage, kLength);
    PitayaMemoryDisk *service = match();
    if (!service) {
        printf("FAIL %s: no disk\n", current);
        exit(1);
    }
    return service;
}

// The driver has nothing to say after its start, whatever was asked of it.
static void finish(PitayaMemoryDisk *service)
{
    CHECK(standin::log.size() == 1);
    service->release();
}

struct Answer {
    std::atomic<int> count { 0 };
    std::atomic<bool> bufferBusy { false };
    IOMemoryDescriptor *buffer = nullptr;
    IOReturn status = 0;
    uint64_t bytes = 0;
};

static void answered(void *target, void *, IOReturn status, UInt64 bytes)
{
    Answer *answer = static_cast<Answer *>(target);
    answer->status = status;
    answer->bytes = bytes;
    if (answer->buffer) {
        answer->bufferBusy = answer->buffer->prepared != 0;
        answer->buffer->release(); // as a caller may do it
    }
    answer->count++;
}

// One request. As in IOBlockStorageDriver::executeRequest, an error that comes back is the answer. Takes over `buffer`.
static IOReturn request(PitayaMemoryDisk *service, IOMemoryDescriptor *buffer, uint64_t block, uint64_t count,
    uint64_t *bytes = nullptr)
{
    Answer answer;
    answer.buffer = buffer;
    IOStorageCompletion completion = { &answer, answered, nullptr };
    IOStorageAttributes attributes = {}; // IOBlockStorageDriver always passes some; the disk may ignore what they say
    attributes.options = block % 2 ? ~0u : 0;
    IOReturn result = service->doAsyncReadWrite(buffer, block, count, &attributes, &completion);
    if (result != kIOReturnSuccess) {
        IOStorage::complete(&completion, result, 0);
    }
    for (int i = 0; answer.count == 0 && i < 300; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(answer.count == 1);
    CHECK(!answer.bufferBusy);
    if (bytes) {
        *bytes = answer.bytes;
    }
    if (answer.status == kIOReturnSuccess && answer.bytes < count * 512) {
        return kIOReturnUnderrun;
    }
    return answer.status;
}

// A buffer in pieces, each in an allocation of its own that begins `offset` bytes into a page.
struct Client {
    std::vector<uint8_t *> parts;
    std::vector<size_t> lengths;
    IOMemoryDescriptor *buffer = new IOMemoryDescriptor;

    Client(IODirection direction, std::initializer_list<size_t> sizes, uint64_t offset = 0, uint64_t base = kBuffers)
    {
        buffer->direction = direction;
        for (size_t size : sizes) {
            standin::memory.erase(base + offset);
            uint8_t *part = standin::addMemory(base + offset, size);
            memset(part, 0xEE, size);
            parts.push_back(part);
            lengths.push_back(size);
            buffer->segments.push_back({ base + offset, size });
            base += 16 * MiB;
        }
    }
    void fill(const std::vector<uint8_t> &content)
    {
        size_t at = 0;
        for (size_t i = 0; i < parts.size(); i++) {
            for (size_t k = 0; k < lengths[i] && at < content.size(); k++) {
                parts[i][k] = content[at++];
            }
        }
    }
    std::vector<uint8_t> content() const
    {
        std::vector<uint8_t> all;
        for (size_t i = 0; i < parts.size(); i++) {
            all.insert(all.end(), parts[i], parts[i] + lengths[i]);
        }
        return all;
    }
    bool untouched() const
    {
        std::vector<uint8_t> all = content();
        return std::all_of(all.begin(), all.end(), [](uint8_t byte) { return byte == 0xEE; });
    }
};

static std::vector<uint8_t> somethingNew(size_t length, unsigned int seed)
{
    std::mt19937 random(seed);
    std::vector<uint8_t> bytes(length);
    for (uint8_t &byte : bytes) {
        byte = static_cast<uint8_t>(random());
    }
    return bytes;
}

// ---- Tests

static void imageChecks()
{
    using bootmemory::whyNotAnImage;
    const Range board = { 0, 4 * GiB };
    auto why = [&](Range image) { const char *reason = whyNotAnImage(image, &board); return std::string(reason ? reason : ""); };

    CHECK(why({ 0x47004000, 1504 * MiB }).empty());
    CHECK(why({ 16 * KiB, 16 * KiB }).empty());
    CHECK(why({ 4 * GiB - 16 * KiB, 16 * KiB }).empty());
    CHECK(why({ 0, 16 * KiB }) == "the address is zero");
    CHECK(why({ 16 * KiB, 0 }) == "the length is zero");
    CHECK(why({ 16 * KiB + 1, 16 * KiB }) == "the address is not a multiple of 16 KiB");
    CHECK(why({ 20 * KiB, 16 * KiB }) == "the address is not a multiple of 16 KiB");
    CHECK(why({ 16 * KiB, 16 * KiB + 512 }) == "the length is not a multiple of 16 KiB");
    CHECK(why({ 16 * KiB, 4 * KiB }) == "the length is not a multiple of 16 KiB");
    CHECK(why({ 0 - 16 * KiB, 16 * KiB }) == "address and length together overflow");
    CHECK(why({ 0 - 16 * KiB, 32 * KiB }) == "address and length together overflow");
    CHECK(why({ 32 * KiB, 0 - 16 * KiB }) == "address and length together overflow");
    CHECK(why({ 4 * GiB, 16 * KiB }) == "it is not inside the board's memory");
    CHECK(why({ 4 * GiB - 16 * KiB, 32 * KiB }) == "it is not inside the board's memory");
    CHECK(why({ 16 * GiB, 16 * KiB }) == "it is not inside the board's memory");
    CHECK(why({ 16 * KiB, 0 - 48 * KiB }) == "it is not inside the board's memory");

    const Range high = { 1 * GiB, 1 * GiB }, top = { 0 - 64 * KiB, 64 * KiB }, none = { 0, 0 };
    CHECK(whyNotAnImage({ 1 * GiB, 1 * GiB }, &high) == nullptr);
    CHECK(whyNotAnImage({ 1 * GiB - 16 * KiB, 32 * KiB }, &high) != nullptr);
    CHECK(whyNotAnImage({ 1 * GiB + 16 * KiB, 1 * GiB }, &high) != nullptr);
    CHECK(whyNotAnImage({ 0 - 64 * KiB, 48 * KiB }, &top) == nullptr);
    CHECK(whyNotAnImage({ 16 * KiB, 16 * KiB }, &none) != nullptr);
    CHECK(std::string(whyNotAnImage({ 16 * KiB, 16 * KiB }, nullptr)).find("does not tell") != std::string::npos);

    const uint8_t bytes[] = { 0xFF, 1, 2, 3, 4, 5, 6, 7, 0x88 };
    CHECK(bootmemory::littleEndian64(bytes + 1) == 0x8807060504030201);
}

static void blockChecks()
{
    const uint64_t values[] = { 0, 1, 2, 31, 32, 33, 1ull << 31, 1ull << 32, 1ull << 54, 1ull << 55, (1ull << 55) + 1,
        1ull << 63, UINT64_MAX - 32, UINT64_MAX - 1, UINT64_MAX };
    for (uint64_t blocks : { uint64_t(32), uint64_t(1504 * MiB / 512), uint64_t(8 * GiB / 512) }) {
        std::vector<uint64_t> all(std::begin(values), std::end(values));
        all.insert(all.end(), { blocks - 1, blocks, blocks + 1 });
        for (uint64_t first : all) {
            for (uint64_t count : all) {
                bool inside = static_cast<unsigned __int128>(first) + count <= blocks;
                CHECK(bootmemory::isOnDisk(first, count, blocks) == inside);
            }
        }
    }
}

static void withoutImage()
{
    auto nothing = [] {
        for (int i = 0; i < 5; i++) {
            CHECK(match() == nullptr);
        }
        CHECK(standin::log.empty());
        CHECK(standin::copies == 0);
    };
    nothing(); // no node
    setTree("/chosen/memory-map", "RAMDisk", new OSData(numbers({ kImage, kLength })));
    nothing(); // no property
    setDisk(0, 0);
    nothing();
    clearTree();
    nothing();
}

static void wrongImage()
{
    auto refused = [](const char *reason) {
        standin::log.clear();
        reported = 0;
        for (int i = 0; i < 5; i++) { // I/O Kit tries again
            CHECK(match() == nullptr);
        }
        CHECK(standin::log.size() == 1);
        for (const std::string &line : standin::log) {
            CHECK(line.find("PitayaMemoryDisk: ") == 0);
            CHECK(line.find(reason) != std::string::npos);
            CHECK(line.find('\n') == line.size() - 1);
        }
        CHECK(standin::copies == 0);
    };
    auto content = [](OSObject *value) { setTree("/chosen/memory-map", "PiDisk", value); };
    auto fresh = [] { makeTree(0, 8 * GiB); };

    for (size_t length : { 0, 8, 15, 17, 24, 32 }) {
        fresh();
        std::vector<uint8_t> bytes = numbers({ kImage, kLength, 0, 0 });
        bytes.resize(length);
        content(new OSData(bytes));
        refused("16 bytes");
    }
    fresh(), content(new OSString), refused("16 bytes");
    fresh(), setDisk(0, kLength), refused("address is zero");
    fresh(), setDisk(kImage, 0), refused("length is zero");
    fresh(), setDisk(kImage + 512, kLength), refused("address is not a multiple");
    fresh(), setDisk(kImage, kLength + 512), refused("length is not a multiple");
    fresh(), setDisk(kImage, 0 - kImage), refused("overflow");
    fresh(), setDisk(kImage, 8 * GiB), refused("not inside");
    makeTree(kImage + 16 * KiB, 8 * GiB), setDisk(kImage, kLength), refused("not inside");
    makeTree(0, kImage + kLength - 16 * KiB), setDisk(kImage, kLength), refused("not inside");

    clearTree(), setDisk(kImage, kLength), refused("does not tell");
    clearTree(), setDisk(kImage, kLength);
    setTree("/chosen", "dram-base", new OSData(numbers({ 0 }))), refused("does not tell");
    clearTree(), setDisk(kImage, kLength);
    setTree("/chosen", "dram-size", new OSData(numbers({ 8 * GiB }))), refused("does not tell");
    for (const char *name : { "dram-base", "dram-size" }) {
        for (size_t length = 0; length < 40; length++) {
            if (length != 8) {
                fresh(), setDisk(kImage, kLength);
                std::vector<uint8_t> bytes = numbers({ name[5] == 'b' ? 0 : 8 * GiB, 0, 0, 0, 0 });
                bytes.resize(length);
                setTree("/chosen", name, new OSData(bytes)), refused("does not tell");
            }
        }
        fresh(), setDisk(kImage, kLength), setTree("/chosen", name, new OSString), refused("does not tell");
    }
}

static void goodImage()
{
    setTree("/chosen/memory-map", "RAMDisk", new OSData(numbers({ 0x12340000, 64 * KiB })));
    // Somebody may use the disk before registerService() returns.
    IOService::whenRegistered = [](IOService *registered) {
        PitayaMemoryDisk *service = static_cast<PitayaMemoryDisk *>(registered);
        UInt64 last = 0;
        CHECK(service->reportMaxValidBlock(&last) == kIOReturnSuccess && last == kBlocks - 1);
        CHECK(standin::copies == 0);
        Client reader(kIODirectionIn, { 512 });
        CHECK(request(service, reader.buffer, kBlocks - 1, 1) == kIOReturnSuccess);
        CHECK(memcmp(reader.parts[0], disk() + kLength - 512, 512) == 0);
    };
    PitayaMemoryDisk *service = goodDisk();
    IOService::whenRegistered = nullptr;
    CHECK(service->registered == 1);
    CHECK(standin::log.size() == 1);
    CHECK(standin::log.at(0) == "PitayaMemoryDisk: a disk of 262144 bytes at address 0x47004000\n");
    finish(service);

    // A start that fails in the middle.
    standin::log.clear();
    IOService::startFails = true;
    CHECK(match() == nullptr);
    IOService::startFails = false;
    CHECK(standin::log.empty());
}

static void largeImage()
{
    const uint64_t length = 8 * GiB;
    makeTree(0, 16 * GiB);
    setDisk(kImage, length);
    uint8_t *end = standin::addMemory(kImage + length - 1024, 1024);
    PitayaMemoryDisk *service = match();
    UInt64 last = 0;
    CHECK(service->reportMaxValidBlock(&last) == kIOReturnSuccess);
    CHECK(last == length / 512 - 1);

    std::vector<uint8_t> bytes = somethingNew(512, 2);
    Client writer(kIODirectionOut, { 512 });
    writer.fill(bytes);
    CHECK(request(service, writer.buffer, last, 1) == kIOReturnSuccess);
    CHECK(memcmp(end + 512, bytes.data(), 512) == 0);
    CHECK(std::all_of(end, end + 512, [](uint8_t byte) { return byte == 0; }));
    Client reader(kIODirectionIn, { 512 });
    CHECK(request(service, reader.buffer, last, 1) == kIOReturnSuccess);
    CHECK(reader.content() == bytes);
    finish(service);
}

// Disks and requests that are too large to be tried: only the addresses that would be copied are looked at.
static void largeRequests()
{
    constexpr uint64_t kFar = 1ull << 40;
    makeTree(0, 16 * GiB);
    standin::onlyLook = true;
    for (uint64_t length : { 1504 * MiB, 4 * GiB, 8 * GiB, 12 * GiB }) {
        standin::log.clear();
        setDisk(kImage, length);
        PitayaMemoryDisk *service = match();
        CHECK(standin::log.at(0) ==
            "PitayaMemoryDisk: a disk of " + std::to_string(length) + " bytes at address 0x47004000\n");
        const uint64_t blocks = length / 512;
        struct {
            uint64_t first, count;
        } ranges[] = { { 0, blocks }, { 1, blocks - 1 }, { blocks - 1, 1 }, { blocks / 2, blocks / 2 },
            { 0, std::min(blocks, 4 * GiB / 512) }, { 0, std::min(blocks, 4 * GiB / 512 + 1) } };
        for (auto &range : ranges) {
            for (IODirection direction : { kIODirectionIn, kIODirectionOut }) {
                const uint64_t bytes = range.count * 512, half = bytes / 2 + 100;
                IOMemoryDescriptor *buffer = new IOMemoryDescriptor;
                buffer->direction = direction;
                buffer->segments = { { kFar, half }, { kFar + 64 * GiB, bytes - half } };
                standin::noted.clear();
                uint64_t moved = 0;
                CHECK(request(service, buffer, range.first, range.count, &moved) == kIOReturnSuccess);
                CHECK(moved == bytes);
                CHECK(standin::noted.size() == 2); // no piece is copied in smaller steps than it has to be
                const uint64_t start = kImage + range.first * 512;
                const standin::Copy wanted[] = { { start, kFar, half }, { start + half, kFar + 64 * GiB, bytes - half } };
                for (size_t i = 0; i < 2 && i < standin::noted.size(); i++) {
                    standin::Copy copy = standin::noted[i];
                    if (direction == kIODirectionOut) {
                        std::swap(copy.from, copy.to);
                    }
                    CHECK(copy.from == wanted[i].from && copy.to == wanted[i].to && copy.bytes == wanted[i].bytes);
                }
            }
        }
        finish(service);
    }
}

static void readAndWrite()
{
    PitayaMemoryDisk *service = goodDisk();
    std::mt19937 random(3);
    for (unsigned int i = 0; i < 300; i++) {
        uint64_t first = random() % kBlocks;
        uint64_t count = 1 + random() % std::min<uint64_t>(kBlocks - first, 64);
        if (i == 0) {
            first = 0;
            count = kBlocks; // the whole disk in one request
        }
        uint64_t bytes = 0;
        standin::copies = 0;
        if (i % 2) {
            Client writer(kIODirectionOut, { count * 512 });
            std::vector<uint8_t> content = somethingNew(count * 512, i);
            writer.fill(content);
            CHECK(request(service, writer.buffer, first, count, &bytes) == kIOReturnSuccess);
            memcpy(disk() + first * 512, content.data(), content.size());
            CHECK(writer.content() == content);
        } else {
            Client reader(kIODirectionIn, { count * 512 });
            CHECK(request(service, reader.buffer, first, count, &bytes) == kIOReturnSuccess);
            CHECK(memcmp(reader.parts[0], disk() + first * 512, count * 512) == 0);
        }
        CHECK(bytes == count * 512);
        CHECK(standin::copies == 1); // the buffer is one piece
        CHECK(memcmp(everything, expected.data(), expected.size()) == 0);
    }

    // It does not say that it keeps anything.
    bool enabled = false;
    CHECK(service->getWriteCacheState(&enabled) != kIOReturnSuccess);
    finish(service);
}

static void bounds()
{
    PitayaMemoryDisk *service = goodDisk();
    struct {
        uint64_t first, count;
    } outside[] = { { kBlocks, 1 }, { kBlocks - 1, 2 }, { 0, kBlocks + 1 }, { kBlocks + 1, 1 }, { UINT64_MAX, 1 },
        { UINT64_MAX, 2 }, { 1, UINT64_MAX }, { 0, UINT64_MAX }, { UINT64_MAX, UINT64_MAX }, { 0, 1ull << 55 },
        { 0, (1ull << 55) + 1 }, { 1ull << 55, 1 }, { (1ull << 55) + 1, 1 }, { 1ull << 63, 1ull << 63 },
        { kBlocks + 1, 0 }, { UINT64_MAX, 0 } };
    for (auto &range : outside) {
        for (IODirection direction : { kIODirectionIn, kIODirectionOut }) {
            Client client(direction, { kLength + 64 * KiB });
            uint64_t bytes = 1;
            standin::copies = 0;
            CHECK(request(service, client.buffer, range.first, range.count, &bytes) != kIOReturnSuccess);
            CHECK(bytes == 0);
            CHECK(standin::copies == 0);
            CHECK(client.untouched());
        }
    }
    for (IODirection direction : { kIODirectionIn, kIODirectionOut, kIODirectionNone }) {
        for (uint64_t first : { uint64_t(0), uint64_t(7), kBlocks }) {
            Client client(direction, { 512 });
            uint64_t bytes = 1;
            CHECK(request(service, client.buffer, first, 0, &bytes) == kIOReturnSuccess);
            CHECK(bytes == 0);
            CHECK(standin::copies == 0);
            CHECK(client.untouched());
        }
    }
    Client reader(kIODirectionIn, { 512 });
    CHECK(request(service, reader.buffer, kBlocks - 1, 1) == kIOReturnSuccess);
    CHECK(memcmp(reader.parts[0], disk() + kLength - 512, 512) == 0);
    Client writer(kIODirectionOut, { 512 });
    CHECK(request(service, writer.buffer, kBlocks - 1, 1) == kIOReturnSuccess);
    memset(disk() + kLength - 512, 0xEE, 512);
    finish(service);
}

static void buffers()
{
    PitayaMemoryDisk *service = goodDisk();
    // In pieces, in the middle of a page, longer than the request.
    const std::initializer_list<size_t> shapes[] = { { 1, 2, 3, 506, 512 }, { 100, 16384, 924 }, { 511, 2049 },
        { 5120 }, { 1024 }, { 1024, 1 }, { 1000, 100 } };
    for (const auto &shape : shapes) {
        Client reader(kIODirectionIn, shape, 0x1234);
        CHECK(request(service, reader.buffer, 9, 2) == kIOReturnSuccess);
        std::vector<uint8_t> content = reader.content();
        CHECK(memcmp(content.data(), disk() + 9 * 512, 1024) == 0);
        CHECK(std::all_of(content.begin() + 1024, content.end(), [](uint8_t byte) { return byte == 0xEE; }));

        Client writer(kIODirectionOut, shape, 0x1234);
        std::vector<uint8_t> bytes = somethingNew(1024, static_cast<unsigned int>(shape.size()));
        writer.fill(bytes);
        CHECK(request(service, writer.buffer, 20, 2) == kIOReturnSuccess);
        memcpy(disk() + 20 * 512, bytes.data(), 1024);
        CHECK(memcmp(everything, expected.data(), expected.size()) == 0);
    }
    // Too short.
    standin::copies = 0;
    for (IODirection direction : { kIODirectionIn, kIODirectionOut }) {
        Client client(direction, { 512, 511 });
        uint64_t bytes = 1;
        CHECK(request(service, client.buffer, 0, 2, &bytes) != kIOReturnSuccess);
        CHECK(bytes == 0);
        CHECK(client.untouched());
    }
    // Neither a read nor a write.
    for (IODirection direction : { kIODirectionNone, kIODirectionInOut }) {
        Client client(direction, { 512 });
        CHECK(request(service, client.buffer, 0, 1) != kIOReturnSuccess);
        CHECK(client.untouched());
    }
    CHECK(request(service, nullptr, 0, 1) != kIOReturnSuccess);
    CHECK(standin::copies == 0);
    // Nobody wants to know the end.
    Client client(kIODirectionIn, { 512 });
    IOStorageCompletion none = {};
    CHECK(service->doAsyncReadWrite(client.buffer, 0, 1, nullptr, &none) == kIOReturnSuccess);
    CHECK(client.buffer->prepared == 0);
    client.buffer->release();
    finish(service);
}

static void errors()
{
    PitayaMemoryDisk *service = goodDisk();
    Client refused(kIODirectionIn, { 4096 });
    refused.buffer->prepareAnswer = kIOReturnVMError;
    CHECK(request(service, refused.buffer, 0, 8) == kIOReturnVMError);
    CHECK(refused.untouched());

    // The buffer ends in the middle of the request, although it said that it was long enough.
    for (uint64_t end : { 0, 512, 1000, 4095 }) {
        Client reader(kIODirectionIn, { 700, 4096 - 700 });
        reader.buffer->brokenFrom = end;
        uint64_t bytes = 0;
        IOReturn result = request(service, reader.buffer, 0, 8, &bytes);
        CHECK(result != kIOReturnSuccess && result != kIOReturnUnderrun);
        CHECK(bytes == end);

        Client writer(kIODirectionOut, { 700, 4096 - 700 });
        writer.buffer->brokenFrom = end;
        result = request(service, writer.buffer, 40, 8, &bytes);
        CHECK(result != kIOReturnSuccess && result != kIOReturnUnderrun);
        CHECK(bytes == end);
        memset(disk() + 40 * 512, 0xEE, end);
        CHECK(memcmp(everything, expected.data(), expected.size()) == 0);
    }
    finish(service);
}

static void media()
{
    PitayaMemoryDisk *service = goodDisk();
    bool yes = false, no = true, change = true;
    UInt64 number = 0;
    CHECK(service->reportMediaState(&yes, &change) == kIOReturnSuccess && yes && !change);
    yes = false;
    CHECK(service->reportMediaState(&yes, nullptr) == kIOReturnSuccess && yes);
    CHECK(service->reportRemovability(&no) == kIOReturnSuccess && !no);
    no = true;
    CHECK(service->reportEjectability(&no) == kIOReturnSuccess && !no);
    no = true;
    CHECK(service->reportWriteProtection(&no) == kIOReturnSuccess && !no);
    CHECK(service->reportBlockSize(&number) == kIOReturnSuccess && number == 512);
    CHECK(service->reportMaxValidBlock(&number) == kIOReturnSuccess && number == kBlocks - 1);
    CHECK(service->doEjectMedia() != kIOReturnSuccess);
    CHECK(service->doFormatMedia(kLength) != kIOReturnSuccess);
    CHECK(service->doGetFormatCapacities(nullptr, 0) == 0);
    CHECK(service->reportMediaState(&yes, nullptr) == kIOReturnSuccess && yes);
    finish(service);
}

// The calls of IOBlockStorageDriver::processShutdown for a disk that is not removable.
static void shutdown()
{
    PitayaMemoryDisk *service = goodDisk();
    auto begin = std::chrono::steady_clock::now();
    CHECK(service->doSynchronize(0, 0, 0) == kIOReturnSuccess);
    CHECK(service->doSynchronize(3, 5, 0) == kIOReturnSuccess);
    service->doEjectMedia();
    CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds(1));

    Client writer(kIODirectionOut, { 512 });
    std::vector<uint8_t> bytes = somethingNew(512, 4);
    writer.fill(bytes);
    CHECK(request(service, writer.buffer, 5, 1) == kIOReturnSuccess);
    memcpy(disk() + 5 * 512, bytes.data(), 512);
    Client reader(kIODirectionIn, { 512 });
    CHECK(request(service, reader.buffer, 5, 1) == kIOReturnSuccess);
    CHECK(reader.content() == bytes);
    CHECK(service->doSynchronize(0, 0, 0) == kIOReturnSuccess);
    finish(service);
}

static void unmap()
{
    PitayaMemoryDisk *service = goodDisk();
    IOBlockStorageDeviceExtent extent = { 0, 8 };
    CHECK(service->doUnmap(&extent, 1) == kIOReturnUnsupported);
    CHECK(service->doDiscard(0, 8) == kIOReturnUnsupported);
    finish(service);
}

// A second request begins and ends while the first is half done.
static void oneInsideAnother()
{
    PitayaMemoryDisk *service = goodDisk();
    Client outer(kIODirectionIn, { 1000, 3096 });
    Client inner(kIODirectionIn, { 1024 }, 0, kBuffers + 64 * MiB);
    IOReturn innerResult = kIOReturnError;
    std::thread other;
    standin::duringCopy = [&] {
        other = std::thread([&] { innerResult = request(service, inner.buffer, 100, 2); });
        other.join();
    };
    uint64_t bytes = 0;
    CHECK(request(service, outer.buffer, 0, 8, &bytes) == kIOReturnSuccess);
    CHECK(bytes == 4096);
    CHECK(innerResult == kIOReturnSuccess);
    CHECK(memcmp(outer.content().data(), disk(), 4096) == 0);
    CHECK(memcmp(inner.parts[0], disk() + 100 * 512, 1024) == 0);
    finish(service);
}

static void parallel()
{
    constexpr int kThreads = 8, kRounds = 1500;
    constexpr uint64_t kShared = kBlocks / 2, kOwn = kBlocks / 2 / kThreads;
    PitayaMemoryDisk *service = goodDisk();
    memset(everything + kBefore, 0, kLength);
    memset(disk(), 0, kLength);

    struct Buffer {
        uint64_t address;
        uint8_t *bytes;
    } buffers[kThreads];
    for (int i = 0; i < kThreads; i++) {
        buffers[i].address = kBuffers + i * 16 * MiB + 0x321;
        buffers[i].bytes = standin::addMemory(buffers[i].address, 16 * 512);
    }
    std::atomic<int> wrong { 0 };
    auto transfer = [&](int thread, IODirection direction, uint64_t first, uint64_t count) {
        IOMemoryDescriptor *buffer = new IOMemoryDescriptor;
        buffer->direction = direction;
        buffer->segments = { { buffers[thread].address, 700 }, { buffers[thread].address + 700, 16 * 512 - 700 } };
        Answer answer;
        IOStorageCompletion completion = { &answer, answered, nullptr };
        IOStorageAttributes attributes = {};
        if (service->doAsyncReadWrite(buffer, first, count, &attributes, &completion) != kIOReturnSuccess ||
            answer.count != 1 || answer.status != kIOReturnSuccess || answer.bytes != count * 512) {
            wrong++;
        }
        buffer->release();
    };
    std::vector<std::thread> threads;
    for (int me = 0; me < kThreads; me++) {
        threads.emplace_back([&, me] {
            std::mt19937 random(static_cast<unsigned int>(me));
            uint8_t *bytes = buffers[me].bytes;
            const uint64_t own = kShared + static_cast<uint64_t>(me) * kOwn;
            for (int round = 0; round < kRounds; round++) {
                // Blocks for all: afterwards each byte is that of some writer.
                uint64_t count = 1 + random() % 16, first = random() % (kShared - count + 1);
                memset(bytes, me + 1, count * 512);
                transfer(me, kIODirectionOut, first, count);
                transfer(me, kIODirectionIn, first, count);
                wrong += !std::all_of(bytes, bytes + count * 512, [](uint8_t byte) { return byte <= kThreads; });
                // Blocks of this thread alone: what it wrote is what it reads.
                count = 1 + random() % 8;
                first = own + random() % (kOwn - count + 1);
                const uint8_t value = static_cast<uint8_t>(random());
                memset(bytes, value, count * 512);
                transfer(me, kIODirectionOut, first, count);
                memset(bytes, value + 1, count * 512);
                transfer(me, kIODirectionIn, first, count);
                wrong += !std::all_of(bytes, bytes + count * 512, [&](uint8_t byte) { return byte == value; });
            }
        });
    }
    for (std::thread &thread : threads) {
        thread.join();
    }
    CHECK(wrong == 0);
    const uint8_t *shared = everything + kBefore;
    CHECK(std::all_of(shared, shared + kShared * 512, [](uint8_t byte) { return byte <= kThreads; }));
    memcpy(disk(), shared, kLength);

    // One thread writes, another reads as soon as the write is answered.
    std::atomic<int> turn { 0 };
    std::thread reader([&] {
        for (int round = 1; round <= 500; round++) {
            while (turn.load(std::memory_order_acquire) != 2 * round - 1) {
                std::this_thread::yield();
            }
            transfer(1, kIODirectionIn, 0, 4);
            wrong += !std::all_of(buffers[1].bytes, buffers[1].bytes + 2048,
                [&](uint8_t byte) { return byte == static_cast<uint8_t>(round); });
            turn.store(2 * round, std::memory_order_release);
        }
    });
    for (int round = 1; round <= 500; round++) {
        memset(buffers[0].bytes, round, 2048);
        transfer(0, kIODirectionOut, 0, 4);
        turn.store(2 * round - 1, std::memory_order_release);
        while (turn.load(std::memory_order_acquire) != 2 * round) {
            std::this_thread::yield();
        }
    }
    reader.join();
    CHECK(wrong == 0);
    memset(disk(), static_cast<uint8_t>(500), 2048);
    finish(service);
}

// ---- Info.plist

static CFDictionaryRef plist;

static CFTypeRef lookUp(CFDictionaryRef dictionary, const char *key)
{
    if (!dictionary || CFGetTypeID(dictionary) != CFDictionaryGetTypeID()) {
        return nullptr;
    }
    CFStringRef name = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
    CFTypeRef value = CFDictionaryGetValue(dictionary, name);
    CFRelease(name);
    return value;
}

static CFDictionaryRef inside(CFDictionaryRef dictionary, const char *key)
{
    return static_cast<CFDictionaryRef>(lookUp(dictionary, key));
}

static std::string text(CFDictionaryRef dictionary, const char *key)
{
    CFTypeRef value = lookUp(dictionary, key);
    char buffer[256];
    if (!value || CFGetTypeID(value) != CFStringGetTypeID() ||
        !CFStringGetCString(static_cast<CFStringRef>(value), buffer, sizeof(buffer), kCFStringEncodingUTF8)) {
        return "(none)";
    }
    return buffer;
}

static int64_t number(CFDictionaryRef dictionary, const char *key)
{
    CFTypeRef value = lookUp(dictionary, key);
    int64_t result = -1;
    if (value && CFGetTypeID(value) == CFNumberGetTypeID()) {
        CFNumberGetValue(static_cast<CFNumberRef>(value), kCFNumberSInt64Type, &result);
    }
    return result;
}

static void properties()
{
    CFDictionaryRef personalities = inside(plist, "IOKitPersonalities");
    CHECK(personalities && CFDictionaryGetCount(personalities) == 1);
    CFDictionaryRef personality = inside(personalities, "PitayaMemoryDisk");
    CHECK(text(plist, "OSBundleRequired") == "Local-Root"); // available before there is a root
    CHECK(text(personality, kIOClassKey) == "PitayaMemoryDisk");
    CHECK(text(personality, kIOProviderClassKey) == "IOResources");
    CHECK(text(personality, kIOResourceMatchKey) == "IOKit");
    CHECK(text(personality, kIOMatchCategoryKey) == "PitayaMemoryDisk");
    CHECK(!lookUp(personality, "IOUserClientClass"));

    CFDictionaryRef protocol = inside(personality, kIOPropertyProtocolCharacteristicsKey);
    CHECK(text(protocol, kIOPropertyPhysicalInterconnectLocationKey) == kIOPropertyExternalKey);
    // Only on such a disk does APFS start from a sealed volume that has no root snapshot.
    CHECK(text(protocol, kIOPropertyPhysicalInterconnectTypeKey) == kIOPropertyPhysicalInterconnectTypeVirtual);

    PitayaMemoryDisk *service = goodDisk();
    CFDictionaryRef device = inside(personality, kIOPropertyDeviceCharacteristicsKey);
    CHECK(text(device, kIOPropertyVendorNameKey) == service->getVendorString());
    CHECK(text(device, kIOPropertyProductNameKey) == service->getProductString());
    CHECK(text(device, kIOPropertyProductRevisionLevelKey) == service->getRevisionString());
    CHECK(text(device, kIOPropertyProductSerialNumberKey) != "(none)");
    CHECK(text(device, kIOPropertyMediumTypeKey) == kIOPropertyMediumTypeSolidStateKey);
    CHECK(service->getAdditionalDeviceInfoString() != nullptr);
    finish(service);

    // Any alignment of a buffer is good, and nothing but the size of a request is limited.
    CHECK(number(personality, kIOMinimumSegmentAlignmentByteCountKey) == 1);
    CHECK(number(personality, kIOMaximumByteCountReadKey) == static_cast<int64_t>(MiB));
    CHECK(number(personality, kIOMaximumByteCountWriteKey) == static_cast<int64_t>(MiB));
    for (const char *limit : { kIOMaximumBlockCountReadKey, kIOMaximumBlockCountWriteKey, kIOMaximumSegmentCountReadKey,
             kIOMaximumSegmentCountWriteKey, kIOMaximumSegmentByteCountReadKey, kIOMaximumSegmentByteCountWriteKey,
             kIOMaximumSegmentAddressableBitCountKey }) {
        CHECK(!lookUp(personality, limit));
    }
    // Neither unmap, nor barriers, nor writes that go around a cache are offered.
    CHECK(!lookUp(personality, "IOStorageFeatures"));
}

// All tests together take a few seconds. One that waits for ever is ended here, with the means that a signal handler has.
constexpr unsigned int kSecondsForATest = 30;

static void tooLong(int)
{
    for (const char *part : { "FAIL ", current, ": it does not come to an end\ntests FAILED\n" }) {
        if (write(STDOUT_FILENO, part, strlen(part)) < 0) {
            break;
        }
    }
    _exit(1);
}

/// Runs all tests with the driver's property list and says how many checks failed
int runMemoryDiskTests(const char *propertyList)
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
    signal(SIGALRM, tooLong);
    CFStringRef path = CFStringCreateWithCString(nullptr, propertyList, kCFStringEncodingUTF8);
    CFURLRef url = CFURLCreateWithFileSystemPath(nullptr, path, kCFURLPOSIXPathStyle, false);
    CFReadStreamRef stream = CFReadStreamCreateWithFile(nullptr, url);
    CFReadStreamOpen(stream);
    plist = static_cast<CFDictionaryRef>(CFPropertyListCreateWithStream(nullptr, stream, 0, 0, nullptr, nullptr));
    if (!plist) {
        printf("no property list in %s\n", propertyList);
        return 1;
    }

    struct {
        const char *name;
        void (*run)();
    } tests[] = {
        { "image checks", imageChecks }, { "block checks", blockChecks }, { "without image", withoutImage },
        { "wrong image", wrongImage }, { "good image", goodImage }, { "large image", largeImage },
        { "large requests", largeRequests }, { "read and write", readAndWrite }, { "bounds", bounds }, { "buffers", buffers }, { "errors", errors },
        { "media", media }, { "shutdown", shutdown }, { "unmap", unmap }, { "one inside another", oneInsideAnother },
        { "parallel", parallel }, { "properties", properties },
    };
    for (auto &test : tests) {
        current = test.name;
        printf("test %s\n", current);
        alarm(kSecondsForATest);
        makeBoard();
        clearTree();
        const int objects = standin::objects;
        makeTree(0, 8 * GiB);
        test.run();
        clearTree();
        CHECK(standin::objects == objects); // nothing leaked, and no reference too many was given back
        CHECK(standin::violations == 0);
        CHECK(standin::wired.empty());
        CHECK(memcmp(everything, expected.data(), expected.size()) == 0); // nor was anything else written
        standin::violations = 0;
    }
    printf("%s\n", failures ? "tests FAILED" : "all tests passed");
    return failures;
}
