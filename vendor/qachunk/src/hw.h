/* hw.h: the AES instructions, where the compiler can reach them.
 *
 * The functions that use them are compiled for the crypto extension one by
 * one (a target attribute), so the library itself still builds for the
 * baseline of each architecture; whether the CPU has them is asked at run
 * time (qac_hw_available, in chunker.c). */
#ifndef QAC_HW_H
#define QAC_HW_H

#include "internal.h"

#if defined(QAC_ARM64)
#include <arm_neon.h>
#define QAC_HW_NAME "aes-arm64"
#if defined(__ARM_FEATURE_AES)
#define QAC_HW_TARGET
#else
#define QAC_HW_TARGET __attribute__((target("+crypto")))
#endif
#elif defined(QAC_X86)
#include <immintrin.h>
#define QAC_HW_NAME "aes-ni"
#define QAC_HW_TARGET __attribute__((target("aes,sse4.1")))
#endif

#endif
