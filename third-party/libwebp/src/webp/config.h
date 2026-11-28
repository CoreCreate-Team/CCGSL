// CCGSL build configuration for the unmodified libwebp 1.6.0 decoder subset.
// HAVE_CONFIG_H makes upstream CPU dispatch honor this scalar-only profile.
// WEBP_DISABLE_SIMD alone is a CMake option, not an upstream C source switch.
#ifndef CCGSL_LIBWEBP_CONFIG_H_
#define CCGSL_LIBWEBP_CONFIG_H_

#define WEBP_DISABLE_SIMD 1
#define WEBP_DSP_OMIT_C_CODE 0

// No WEBP_HAVE_{SSE2,SSE41,AVX2,NEON,...} or WEBP_USE_THREAD definitions.
// Upstream enables MSVC ARM NEON unconditionally: do not silently select it
// if this x64 Windows build profile is later reused for another architecture.
#if defined(_MSC_VER) && (defined(_M_ARM) || defined(_M_ARM64) || defined(_M_ARM64EC))
#error CCGSL scalar libwebp profile must be reviewed before an MSVC ARM build.
#endif

#endif  // CCGSL_LIBWEBP_CONFIG_H_
