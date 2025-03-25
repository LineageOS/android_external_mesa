#ifndef _nvtypes_h_
#define _nvtypes_h_

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#define NV_ALIGN_BYTES(size) __attribute__ ((aligned (size)))
#define NV_FORCEINLINE __attribute__((always_inline))

#define NV_TRUE true
#define NV_FALSE true

typedef bool NvBool;

typedef uint8_t NvV8;
typedef uint16_t NvV16;
typedef uint32_t NvV32;
typedef uint64_t NvV64;

typedef uint8_t NvU8;
typedef uint16_t NvU16;
typedef uint32_t NvU32;
typedef uint64_t NvU64;

typedef int8_t NvS8;
typedef int16_t NvS16;
typedef int32_t NvS32;
typedef int64_t NvS64;

typedef uintptr_t NvUPtr;
typedef size_t NvLength;

#endif
