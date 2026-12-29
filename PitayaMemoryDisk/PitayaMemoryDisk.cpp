// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0

// A disk whose blocks are memory that the boot loader has filled before it started the kernel.

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSData.h>

#include "Checks.h"

// Copies between two physical addresses through the kernel's own mapping of all memory.
// com.apple.kpi.libkern exports it, but no public header declares it.
extern "C" void bcopy_phys(addr64_t from, addr64_t to, vm_size_t bytes);

class PitayaMemoryDisk final : public IOBlockStorageDevice {
    OSDeclareFinalStructors(PitayaMemoryDisk)

public:
    bool start(IOService *provider) override;

    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks, IOStorageAttributes *attributes,
        IOStorageCompletion *completion) override;
    IOReturn doSynchronize(UInt64 block, UInt64 nblks, IOStorageSynchronizeOptions options) override;
    IOReturn doEjectMedia() override;
    IOReturn doFormatMedia(UInt64 byteCapacity) override;
    UInt32 doGetFormatCapacities(UInt64 *capacities, UInt32 capacitiesMaxCount) const override;

    char *getVendorString() override;
    char *getProductString() override;
    char *getRevisionString() override;
    char *getAdditionalDeviceInfoString() override;

    IOReturn reportBlockSize(UInt64 *blockSize) override;
    IOReturn reportMaxValidBlock(UInt64 *maxBlock) override;
    IOReturn reportMediaState(bool *mediaPresent, bool *changedState) override;
    IOReturn reportRemovability(bool *isRemovable) override;
    IOReturn reportEjectability(bool *isEjectable) override;
    IOReturn reportWriteProtection(bool *isWriteProtected) override;

private:
    bootmemory::Range image; // physical; set once in start()
};

#define super IOBlockStorageDevice
OSDefineMetaClassAndFinalStructors(PitayaMemoryDisk, IOBlockStorageDevice)

enum class Property { missing, malformed, good };

// Reads a device tree property that consists of `count` 64-bit numbers and nothing else.
static Property readNumbers(const char *node, const char *name, uint64_t *numbers, unsigned int count)
{
    IORegistryEntry *entry = IORegistryEntry::fromPath(node, gIODTPlane);
    if (!entry) {
        return Property::missing;
    }
    OSObject *object = entry->copyProperty(name);
    entry->release();
    if (!object) {
        return Property::missing;
    }

    Property result = Property::malformed;
    OSData *data = OSDynamicCast(OSData, object);
    if (data && data->getLength() == count * sizeof(uint64_t)) {
        const uint8_t *bytes = static_cast<const uint8_t *>(data->getBytesNoCopy());
        for (unsigned int i = 0; i < count; i++) {
            numbers[i] = bootmemory::littleEndian64(bytes + i * sizeof(uint64_t));
        }
        result = Property::good;
    }
    object->release();
    return result;
}

// True with an image that can be used. Otherwise `reason` says what is wrong with it, or stays nullptr if there is none.
static bool findImage(bootmemory::Range *image, const char **reason)
{
    uint64_t numbers[2] = {};
    switch (readNumbers("/chosen/memory-map", "PiDisk", numbers, 2)) {
    case Property::missing:
        return false;
    case Property::malformed:
        *reason = "it is not 16 bytes long";
        return false;
    case Property::good:
        break;
    }
    if (numbers[0] == 0 && numbers[1] == 0) {
        return false;
    }
    *image = { numbers[0], numbers[1] };

    bootmemory::Range memory = {};
    bool known = readNumbers("/chosen", "dram-base", &memory.start, 1) == Property::good &&
        readNumbers("/chosen", "dram-size", &memory.length, 1) == Property::good;
    *reason = bootmemory::whyNotAnImage(*image, known ? &memory : nullptr);
    return *reason == nullptr;
}

// I/O Kit tries again to start this driver whenever a resource is published, but a wrong image is reported only once.
static UInt32 reported;

bool PitayaMemoryDisk::start(IOService *provider)
{
    bootmemory::Range found = {};
    const char *reason = nullptr;
    if (!findImage(&found, &reason)) {
        if (reason && OSCompareAndSwap(0, 1, &reported)) {
            IOLog("PitayaMemoryDisk: no disk from PiDisk: %s\n", reason);
        }
        return false;
    }
    if (!super::start(provider)) {
        return false;
    }
    image = found;
    registerService();
    IOLog("PitayaMemoryDisk: a disk of %llu bytes at address 0x%llx\n", image.length, image.start);
    return true;
}

// Moves the bytes on the thread of the caller. It holds no lock and changes nothing but the bytes, so requests need
// not wait for each other.
IOReturn PitayaMemoryDisk::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
    IOStorageAttributes *, IOStorageCompletion *completion)
{
    // An error that is returned is passed to the completion by IOBlockStorageDriver. After success it is called here.
    if (!buffer || !bootmemory::isOnDisk(block, nblks, image.length / bootmemory::kBlockSize)) {
        return kIOReturnBadArgument;
    }
    const uint64_t bytes = nblks * bootmemory::kBlockSize;
    if (buffer->getLength() < bytes) {
        return kIOReturnBadArgument;
    }
    if (bytes == 0) {
        IOStorage::complete(completion, kIOReturnSuccess, 0);
        return kIOReturnSuccess;
    }
    const IODirection direction = buffer->getDirection();
    if (direction != kIODirectionIn && direction != kIODirectionOut) {
        return kIOReturnBadArgument;
    }
    IOReturn result = buffer->prepare();
    if (result != kIOReturnSuccess) {
        return result;
    }

    const addr64_t disk = image.start + block * bootmemory::kBlockSize;
    uint64_t done = 0;
    while (done < bytes) {
        IOByteCount run = 0;
        const addr64_t memory = buffer->getPhysicalSegment(done, &run, kIOMemoryMapperNone);
        if (memory == 0 || run == 0) {
            result = kIOReturnIOError;
            break;
        }
        if (run > bytes - done) {
            run = bytes - done;
        }
        if (direction == kIODirectionIn) {
            bcopy_phys(disk + done, memory, run);
        } else {
            bcopy_phys(memory, disk + done, run);
        }
        done += run;
    }

    // The completion may release the buffer.
    buffer->complete();
    IOStorage::complete(completion, result, done);
    return kIOReturnSuccess;
}

// There is no cache: a finished write is in the memory already.
IOReturn PitayaMemoryDisk::doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions)
{
    return kIOReturnSuccess;
}

// IOBlockStorageDriver asks for this at every shutdown, while the disk is still in use.
IOReturn PitayaMemoryDisk::doEjectMedia()
{
    return kIOReturnUnsupported;
}

IOReturn PitayaMemoryDisk::doFormatMedia(UInt64)
{
    return kIOReturnUnsupported;
}

UInt32 PitayaMemoryDisk::doGetFormatCapacities(UInt64 *, UInt32) const
{
    return 0;
}

// The same words are in Info.plist under "Device Characteristics".
char *PitayaMemoryDisk::getVendorString()
{
    static char vendor[] = "XCR";
    return vendor;
}

char *PitayaMemoryDisk::getProductString()
{
    static char product[] = "Pitaya Memory Disk";
    return product;
}

char *PitayaMemoryDisk::getRevisionString()
{
    static char revision[] = "1.0.0";
    return revision;
}

char *PitayaMemoryDisk::getAdditionalDeviceInfoString()
{
    static char info[] = "";
    return info;
}

IOReturn PitayaMemoryDisk::reportBlockSize(UInt64 *blockSize)
{
    *blockSize = bootmemory::kBlockSize;
    return kIOReturnSuccess;
}

IOReturn PitayaMemoryDisk::reportMaxValidBlock(UInt64 *maxBlock)
{
    *maxBlock = image.length / bootmemory::kBlockSize - 1;
    return kIOReturnSuccess;
}

IOReturn PitayaMemoryDisk::reportMediaState(bool *mediaPresent, bool *changedState)
{
    *mediaPresent = true;
    if (changedState) {
        *changedState = false;
    }
    return kIOReturnSuccess;
}

IOReturn PitayaMemoryDisk::reportRemovability(bool *isRemovable)
{
    *isRemovable = false;
    return kIOReturnSuccess;
}

IOReturn PitayaMemoryDisk::reportEjectability(bool *isEjectable)
{
    *isEjectable = false;
    return kIOReturnSuccess;
}

IOReturn PitayaMemoryDisk::reportWriteProtection(bool *isWriteProtected)
{
    *isWriteProtected = false;
    return kIOReturnSuccess;
}
