// MSVC x86 definitions for the wimlib LZMS subset.
#pragma once
#define GCC_PREREQ(a,b) 0
#define __has_builtin(x) 0
#define __builtin_constant_p(x) 0
#define forceinline __forceinline
#define noinline __declspec(noinline)
#define likely(x) (x)
#define unlikely(x) (x)
#define CPU_IS_LITTLE_ENDIAN() 1
#define CPU_IS_BIG_ENDIAN() 0
#define UNALIGNED_ACCESS_IS_FAST 1
#define MIN(a,b) ((a) < (b) ? (a) : (b))
#define _bitwise_attr
#define _force_attr
#define STATIC_ASSERT(x) _Static_assert((x), #x)
#define STATIC_ASSERT_ZERO(x) (sizeof(char[(x) ? 1 : -1]) - 1)
