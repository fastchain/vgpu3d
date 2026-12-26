/*
 * vgpu_wc_copy.h - copy OUT of host-visible GPU memory.
 *
 * On hosts whose Vulkan driver exports device memory uncached (Intel ANV) the guest maps it
 * write-combined, and an ordinary memcpy then reads it without any cache: about 50 MB/s, which turns
 * every per-frame readback (the blt/framebuffer present copies) into a 100+ ms stall.  Non-temporal
 * loads (MOVNTDQA) read write-combined memory a full line at a time and bring that back to memcpy
 * speed.  On ordinary write-back memory they behave like plain loads, but the 16-byte loop is then
 * slower than the CRT memcpy (1.4 ms instead of 1.1 ms for a 1920x1080 frame on an NVIDIA host), so
 * it is used only when Venus reported write-combined device memory (vgpu_gpu_memory_uncached).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef VGPU_WC_COPY_H
#define VGPU_WC_COPY_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <smmintrin.h>
#include <windows.h>

/* Does this process map host device memory write-combined?  Venus decides that when it creates
 * its first device (vn_renderer_set_host_memory_uncached) and publishes it in the process
 * environment; the presents that copy out of GPU memory all come after that. */
static inline int
vgpu_gpu_memory_uncached(void)
{
   static int uncached = -1;
   if (uncached < 0) {
      char v[32] = "";
      GetEnvironmentVariableA("VGPU_HOST_MEMORY", v, sizeof(v));
      uncached = !strcmp(v, "write-combined");
   }
   return uncached;
}

__attribute__((target("sse4.1")))
static inline void
vgpu_copy_from_gpu_sse41(void *dst, const void *src, size_t len)
{
   uint8_t *d = (uint8_t *)dst;
   const uint8_t *s = (const uint8_t *)src;
   /* align the SOURCE: the streaming load needs it, the store does not */
   const size_t head = (16 - ((uintptr_t)s & 15)) & 15;
   if (head) {
      const size_t n = head < len ? head : len;
      memcpy(d, s, n);
      d += n; s += n; len -= n;
   }
   while (len >= 64) {
      __m128i a = _mm_stream_load_si128((__m128i *)(s + 0));
      __m128i b = _mm_stream_load_si128((__m128i *)(s + 16));
      __m128i c = _mm_stream_load_si128((__m128i *)(s + 32));
      __m128i e = _mm_stream_load_si128((__m128i *)(s + 48));
      _mm_storeu_si128((__m128i *)(d + 0), a);
      _mm_storeu_si128((__m128i *)(d + 16), b);
      _mm_storeu_si128((__m128i *)(d + 32), c);
      _mm_storeu_si128((__m128i *)(d + 48), e);
      d += 64; s += 64; len -= 64;
   }
   while (len >= 16) {
      _mm_storeu_si128((__m128i *)d, _mm_stream_load_si128((__m128i *)s));
      d += 16; s += 16; len -= 16;
   }
   if (len)
      memcpy(d, s, len);
}

static inline void
vgpu_copy_from_gpu(void *dst, const void *src, size_t len)
{
   static int have_sse41 = -1;
   if (have_sse41 < 0)
      have_sse41 = __builtin_cpu_supports("sse4.1") ? 1 : 0;
   if (have_sse41 && vgpu_gpu_memory_uncached())
      vgpu_copy_from_gpu_sse41(dst, src, len);
   else
      memcpy(dst, src, len);
}

#endif /* VGPU_WC_COPY_H */
