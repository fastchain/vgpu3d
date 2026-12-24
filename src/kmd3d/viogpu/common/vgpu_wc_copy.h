/*
 * vgpu_wc_copy.h - kernel-mode copy OUT of host-visible GPU memory (see src/umd3d/vgpu_wc_copy.h).
 *
 * The hostmem BAR is mapped write-combined, and on hosts that honor the guest PAT a plain
 * RtlCopyMemory reads it uncached (about 50 MB/s): the per-frame present copies then cost more
 * than the frame.  MOVNTDQA streaming loads read write-combined memory at normal speed and act
 * as ordinary loads on write-back memory, where the 16-byte loop is slower than RtlCopyMemory:
 * it is used only once a blob has been mapped write-combined (g_VgpuHostMemoryUncached).
 * x64 kernel code may use the XMM registers freely.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */
#pragma once

#ifndef PF_SSE4_1_INSTRUCTIONS_AVAILABLE
#define PF_SSE4_1_INSTRUCTIONS_AVAILABLE 37
#endif

// build/kshim.c: n 64-byte blocks, 16-byte-aligned source (kernel builds cannot include the
// compiler's intrinsic headers, so the loop is written in assembly there).
extern "C" void VgpuMovntdqaCopy64(unsigned char *d, const unsigned char *s, unsigned long long blocks);

// Set when the UMD maps a VIOGPU_BLOB_FLAG_MAP_WC blob (viogpu_allocation.cpp): the host's device
// memory is not CPU-coherent, so user mappings of it are write-combined.
extern LONG g_VgpuHostMemoryUncached;

static inline void VgpuCopyFromGpuSse41(PUCHAR d, const UCHAR *s, SIZE_T len)
{
    // Align the SOURCE: the streaming load requires it, the store does not.
    const SIZE_T head = (16 - ((ULONG_PTR)s & 15)) & 15;
    if (head)
    {
        const SIZE_T n = head < len ? head : len;
        RtlCopyMemory(d, s, n);
        d += n;
        s += n;
        len -= n;
    }
    const SIZE_T blocks = len / 64;
    if (blocks)
    {
        VgpuMovntdqaCopy64(d, s, blocks);
        d += blocks * 64;
        s += blocks * 64;
        len -= blocks * 64;
    }
    if (len)
    {
        RtlCopyMemory(d, s, len);
    }
}

static inline void VgpuCopyFromGpu(PVOID dst, const VOID *src, SIZE_T len)
{
    static LONG haveSse41 = -1;
    if (haveSse41 < 0)
    {
        haveSse41 = ExIsProcessorFeaturePresent(PF_SSE4_1_INSTRUCTIONS_AVAILABLE) ? 1 : 0;
    }
    if (haveSse41 && g_VgpuHostMemoryUncached)
    {
        VgpuCopyFromGpuSse41((PUCHAR)dst, (const UCHAR *)src, len);
    }
    else
    {
        RtlCopyMemory(dst, src, len);
    }
}
