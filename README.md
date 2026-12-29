# PitayaMemoryDisk

PitayaMemoryDisk makes a disk out of memory that the boot loader has filled. macOS finds the partitions and volumes on it as on any other disk, and can start from them. Apple's Recovery starts from such a disk on machines that Apple does not make, such as the Raspberry Pi 5.

It is a kernel extension. What is written to the disk stays in memory and is gone when the power goes off.

## How it finds the disk

The boot loader puts a property `PiDisk` into the device tree, in `/chosen/memory-map`: two unsigned 64-bit numbers, little-endian, the physical address of the disk's first byte and its length. The memory is a whole raw disk with blocks of 512 bytes. Address and length are multiples of 16 KiB. It has to lie below `topOfKernelData`, so that the kernel gives it to nobody else.

**The extension cannot check that last point**, only that the disk is inside the board's memory. If the boot loader gets it wrong, the kernel uses the same memory, and a write to the disk destroys the kernel's data.

- Without the property the extension does nothing.
- If address or length cannot be true, there is no disk, and one line in the kernel's log says why.
- Otherwise the log has one line with the disk's size and address.

The disk cannot be ejected. macOS shows it as an external disk image, not as a drive of the machine's own.

## Limits

- The disk takes its whole size from the machine's memory for as long as the machine runs. Apple's Recovery takes about 1.6 GB.
- There is one disk at most, and nothing on it can be kept.
- It is not a RAM disk that a program can make later: only what the boot loader has filled becomes a disk.

## What you need

- a boot loader that puts the disk into memory, such as [planckBoot](https://github.com/pitayaOS/planckBoot)
- a kernel collection with PitayaMemoryDisk and Apple's IOStorageFamily in it, for macOS 26.5 or 26.7.5

## Building

You need a Mac with Xcode, and Apple's Kernel Debug Kit for the macOS that the machine runs.

```sh
Tools/build.sh         # the kernel extension: build/xcode/Build/Products/Release/PitayaMemoryDisk.kext
Tools/build.sh test    # the unit tests
```

The script looks whether the kit has everything that the extension needs, and removes the extension if not, or if there is no kit. Where Apple's disk driver calls it is compared with numbers written down from macOS 26.5 and 26.7.5. For another macOS those in `Tools/symbols.py` have to be read anew: the script would not notice a difference.

## Security

The kernel extension runs inside the kernel: a mistake in it can stop the machine. It is signed ad hoc, without a developer's identity, and the system has to accept that. It reads and writes only the memory that the boot loader names, and refuses a request that goes beyond the disk's end. Whoever controls the boot loader decides what is on the disk.

## Licence

Apache-2.0, see [LICENSE](LICENSE) and [NOTICE](NOTICE). This project is not affiliated with or endorsed by Apple Inc. or Raspberry Pi Ltd. macOS, Mac and Xcode are trademarks of Apple Inc. Raspberry Pi is a trademark of Raspberry Pi Ltd.
