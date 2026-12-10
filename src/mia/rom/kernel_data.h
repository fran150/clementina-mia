/**
 * Kernel Data Interface
 * External declarations for kernel binary data loaded from kernel.bin
 */

#ifndef KERNEL_DATA_H
#define KERNEL_DATA_H

#include <stdint.h>
#include <stddef.h>

// External kernel data generated from kernel.bin at build time
extern const uint8_t kernel_data[];
extern const size_t kernel_data_size;

// KERN_VERSION ($044E): the ROM version the image carries, three bytes at
// offset $4E: major, minor and patch (clementina-rom src/kernel/kernel.inc).
#define KERNEL_VERSION_OFFSET 0x4E
#define KERNEL_VERSION_FORMAT "%u.%u.%u"
#define KERNEL_VERSION_ARGS                               \
    (unsigned)kernel_data[KERNEL_VERSION_OFFSET],         \
    (unsigned)kernel_data[KERNEL_VERSION_OFFSET + 1],     \
    (unsigned)kernel_data[KERNEL_VERSION_OFFSET + 2]

#endif // KERNEL_DATA_H