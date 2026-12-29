// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0

// The small part of I/O Kit that the driver uses, for a program on a Mac. Class and method names are Apple's, the
// insides are not. The real headers are used by the build of the kext, which also checks the methods' signatures.
//
// It watches the driver: every use against the rules of I/O Kit is counted in standin::violations.

#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOReturn.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

typedef uint64_t addr64_t;
typedef uint64_t IOByteCount;
typedef uint32_t IOOptionBits;
typedef uint32_t IODirection;
typedef uint32_t IOStorageSynchronizeOptions;
typedef uint32_t IOStorageUnmapOptions;
typedef uint32_t IOStorageOptions;
typedef uint32_t IOStoragePriority;
enum { kIODirectionNone = 0, kIODirectionIn = 1, kIODirectionOut = 2, kIODirectionInOut = 3 };
enum { kIOMemoryMapperNone = 0x800 };

namespace standin {

// Memory of the board by physical address. Each piece is an allocation of its own, so that the address sanitizer
// sees a step over its end.
struct Piece {
    uint64_t address;
    size_t length;
    std::unique_ptr<uint8_t[]> bytes;
};

// A range of physical addresses.
struct Range {
    uint64_t address;
    uint64_t length;

    bool contains(uint64_t other, uint64_t bytes) const
    {
        return other >= address && other - address <= length && bytes <= length - (other - address);
    }
};

struct Copy {
    uint64_t from, to, bytes;
};

inline std::map<uint64_t, Piece> memory; // by address; not changed while requests run
inline Range image; // the memory of the disk
inline std::mutex wiredLock;
inline std::vector<Range> wired; // the pieces of all buffers that are prepared
inline bool onlyLook; // copies are noted and not carried out, so that they can have any size
inline std::vector<Copy> noted;
inline std::atomic<int> violations;
inline std::atomic<int> objects;
inline std::atomic<int> copies;
inline std::function<void()> duringCopy; // called once in the middle of the next copy
inline std::mutex logLock;
inline std::vector<std::string> log;

inline void violation(const char *what)
{
    if (violations++ < 10) {
        fprintf(stderr, "  against the rules: %s\n", what);
    }
}

inline uint8_t *addMemory(uint64_t address, size_t length)
{
    uint8_t *bytes = new uint8_t[length]();
    memory[address] = Piece { address, length, std::unique_ptr<uint8_t[]>(bytes) };
    return bytes;
}

inline uint8_t *at(uint64_t address, size_t length)
{
    auto next = memory.upper_bound(address);
    if (next != memory.begin()) {
        Piece &piece = std::prev(next)->second;
        if (address - piece.address <= piece.length && length <= piece.length - (address - piece.address)) {
            return piece.bytes.get() + (address - piece.address);
        }
    }
    violation("a copy from or to memory that nobody owns");
    return nullptr;
}

inline bool isWired(uint64_t address, uint64_t length)
{
    std::lock_guard<std::mutex> guard(wiredLock);
    return std::any_of(wired.begin(), wired.end(), [&](const Range &range) { return range.contains(address, length); });
}

} // namespace standin

// Requests may touch the same bytes at the same time, therefore byte by byte with atomic operations.
extern "C" inline void bcopy_phys(addr64_t from, addr64_t to, size_t bytes)
{
    standin::copies++;
    if (!(standin::image.contains(from, bytes) && standin::isWired(to, bytes)) &&
        !(standin::isWired(from, bytes) && standin::image.contains(to, bytes))) {
        standin::violation("a copy that is not between the disk and a prepared buffer");
        return;
    }
    if (standin::onlyLook) {
        standin::noted.push_back({ from, to, bytes });
        return;
    }
    const uint8_t *source = standin::at(from, bytes);
    uint8_t *target = standin::at(to, bytes);
    if (!source || !target) {
        return;
    }
    for (size_t i = 0; i < bytes; i++) {
        if (i == bytes / 2 && standin::duringCopy) {
            std::exchange(standin::duringCopy, nullptr)();
        }
        __atomic_store_n(target + i, __atomic_load_n(source + i, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
    }
}

__attribute__((format(printf, 1, 2))) inline void IOLog(const char *format, ...)
{
    char line[512];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    std::lock_guard<std::mutex> guard(standin::logLock);
    standin::log.push_back(line);
}

inline bool OSCompareAndSwap(UInt32 before, UInt32 after, volatile UInt32 *value)
{
    return __atomic_compare_exchange_n(value, &before, after, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

class OSObject {
public:
    OSObject() { standin::objects++; }
    virtual ~OSObject() { standin::objects--; }
    OSObject(const OSObject &) = delete;
    void retain() const { references++; }
    void release() const
    {
        if (--references == 0) {
            delete this;
        }
    }

private:
    mutable std::atomic<int> references { 1 };
};

#define OSDynamicCast(type, object) dynamic_cast<type *>(object)
#define OSDeclareFinalStructors(type)
#define OSDefineMetaClassAndFinalStructors(type, parent)

class OSData : public OSObject {
public:
    explicit OSData(std::vector<uint8_t> content) : bytes(std::move(content)) {}
    unsigned int getLength() const { return static_cast<unsigned int>(bytes.size()); }
    const void *getBytesNoCopy() const { return bytes.data(); }

private:
    std::vector<uint8_t> bytes;
};

class OSString : public OSObject {};

struct IORegistryPlane {};
inline IORegistryPlane deviceTreePlane;
inline const IORegistryPlane *gIODTPlane = &deviceTreePlane;

class IORegistryEntry : public OSObject {
public:
    static inline std::map<std::string, IORegistryEntry *> tree; // the device tree

    static IORegistryEntry *fromPath(const char *path, const IORegistryPlane *plane)
    {
        if (plane != gIODTPlane) {
            standin::violation("a device tree path in another plane");
        }
        auto found = tree.find(path);
        if (found == tree.end()) {
            return nullptr;
        }
        found->second->retain();
        return found->second;
    }

    ~IORegistryEntry() override
    {
        for (auto &property : properties) {
            property.second->release();
        }
    }
    void setProperty(const char *name, OSObject *value) // takes over the reference
    {
        OSObject *&property = properties[name];
        if (property) {
            property->release();
        }
        property = value;
    }
    OSObject *copyProperty(const char *name) const
    {
        auto found = properties.find(name);
        if (found == properties.end()) {
            return nullptr;
        }
        found->second->retain();
        return found->second;
    }

private:
    std::map<std::string, OSObject *> properties;
};

class IOService : public IORegistryEntry {
public:
    static inline bool startFails;
    static inline std::function<void(IOService *)> whenRegistered; // others may use the service from now on
    int registered = 0;

    virtual bool start(IOService *) { return !startFails; }
    void registerService()
    {
        registered++;
        if (whenRegistered) {
            whenRegistered(this);
        }
    }
};

class IOMemoryDescriptor : public OSObject {
public:
    // The buffer of a request: pieces of the board's memory, one after the other.
    struct Segment {
        uint64_t address;
        uint64_t length;
    };
    std::vector<Segment> segments;
    IODirection direction = kIODirectionNone;
    IOReturn prepareAnswer = kIOReturnSuccess;
    uint64_t brokenFrom = UINT64_MAX; // no segments from this offset on
    std::atomic<int> prepared { 0 };

    IODirection getDirection() const { return direction; }
    IOByteCount getLength() const
    {
        uint64_t length = 0;
        for (const Segment &segment : segments) {
            length += segment.length;
        }
        return length;
    }
    IOReturn prepare(IODirection forDirection = kIODirectionNone)
    {
        checkDirection(forDirection);
        if (prepareAnswer == kIOReturnSuccess) {
            std::lock_guard<std::mutex> guard(standin::wiredLock);
            prepared++;
            for (const Segment &segment : segments) {
                standin::wired.push_back({ segment.address, segment.length });
            }
        }
        return prepareAnswer;
    }
    IOReturn complete(IODirection forDirection = kIODirectionNone)
    {
        checkDirection(forDirection);
        std::lock_guard<std::mutex> guard(standin::wiredLock);
        if (--prepared < 0) {
            standin::violation("complete() of a buffer that is not prepared");
            return kIOReturnSuccess;
        }
        for (const Segment &segment : segments) {
            standin::wired.erase(std::find_if(standin::wired.begin(), standin::wired.end(), [&](const auto &range) {
                return range.address == segment.address && range.length == segment.length;
            }));
        }
        return kIOReturnSuccess;
    }
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits options = 0)
    {
        if (prepared <= 0) {
            standin::violation("getPhysicalSegment() of a buffer that is not prepared");
        }
        if (options != kIOMemoryMapperNone) {
            standin::violation("a device's address where the processor's is needed");
        }
        *length = 0;
        if (offset >= brokenFrom) {
            return 0;
        }
        const uint64_t good = brokenFrom - offset;
        for (const Segment &segment : segments) {
            if (offset < segment.length) {
                *length = std::min(segment.length - offset, good);
                return segment.address + offset;
            }
            offset -= segment.length;
        }
        return 0;
    }

private:
    // IOStorageFamily has prepared the buffer already for its own direction. The kernel then refuses another one.
    void checkDirection(IODirection wanted) const
    {
        if (wanted != kIODirectionNone && wanted != direction) {
            standin::violation("prepare() or complete() for another direction than that of the buffer");
        }
    }
};

struct IOStorageAttributes {
    IOStorageOptions options;
    IOStoragePriority priority;
    UInt8 reserved0024;
    UInt32 reserved0032;
    UInt64 reserved0064;
    SInt64 adjustedOffset;
    void *bufattr;
};
struct IOStorageCompletion {
    void *target;
    void (*action)(void *target, void *parameter, IOReturn status, UInt64 actualByteCount);
    void *parameter;
};

class IOStorage {
public:
    static void complete(IOStorageCompletion *completion, IOReturn status, UInt64 actualByteCount = 0)
    {
        if (completion && completion->action) {
            completion->action(completion->target, completion->parameter, status, actualByteCount);
        }
    }
};

struct IOBlockStorageDeviceExtent {
    UInt64 blockStart;
    UInt64 blockCount;
};

// What a device does not override is answered as in IOStorageFamily: not supported.
class IOBlockStorageDevice : public IOService {
public:
    virtual IOReturn doEjectMedia() = 0;
    virtual IOReturn doFormatMedia(UInt64 byteCapacity) = 0;
    virtual UInt32 doGetFormatCapacities(UInt64 *capacities, UInt32 capacitiesMaxCount) const = 0;
    virtual char *getVendorString() = 0;
    virtual char *getProductString() = 0;
    virtual char *getRevisionString() = 0;
    virtual char *getAdditionalDeviceInfoString() = 0;
    virtual IOReturn reportBlockSize(UInt64 *blockSize) = 0;
    virtual IOReturn reportEjectability(bool *isEjectable) = 0;
    virtual IOReturn reportMaxValidBlock(UInt64 *maxBlock) = 0;
    virtual IOReturn reportMediaState(bool *mediaPresent, bool *changedState = nullptr) = 0;
    virtual IOReturn reportRemovability(bool *isRemovable) = 0;
    virtual IOReturn reportWriteProtection(bool *isWriteProtected) = 0;
    virtual IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
        IOStorageAttributes *attributes, IOStorageCompletion *completion) = 0;
    virtual IOReturn getWriteCacheState(bool *) { return kIOReturnUnsupported; }
    virtual IOReturn setWriteCacheState(bool) { return kIOReturnUnsupported; }
    virtual IOReturn doDiscard(UInt64, UInt64) { return kIOReturnUnsupported; }
    virtual IOReturn doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 count, IOStorageUnmapOptions options = 0)
    {
        IOReturn result = options ? kIOReturnUnsupported : kIOReturnSuccess;
        for (UInt32 i = 0; i < count && result == kIOReturnSuccess; i++) {
            result = doDiscard(extents[i].blockStart, extents[i].blockCount);
        }
        return result;
    }
    virtual IOReturn doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions = 0) { return kIOReturnUnsupported; }
};
