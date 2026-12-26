/* Link shim for clang-cl/lld cross builds: things MSVC provides as intrinsics or CRT startup objects. */
#include <stddef.h>
typedef unsigned char u8; typedef unsigned short u16; typedef unsigned int u32; typedef unsigned long long u64;
u8  __inbyte (u16 p){ u8 v;  __asm__ volatile("inb %1,%0":"=a"(v):"Nd"(p)); return v; }
u16 __inword (u16 p){ u16 v; __asm__ volatile("inw %1,%0":"=a"(v):"Nd"(p)); return v; }
u32 __indword(u16 p){ u32 v; __asm__ volatile("inl %1,%0":"=a"(v):"Nd"(p)); return v; }
void __outbyte (u16 p,u8 v) { __asm__ volatile("outb %0,%1"::"a"(v),"Nd"(p)); }
void __outword (u16 p,u16 v){ __asm__ volatile("outw %0,%1"::"a"(v),"Nd"(p)); }
void __outdword(u16 p,u32 v){ __asm__ volatile("outl %0,%1"::"a"(v),"Nd"(p)); }
/* Static cookie: acceptable for bring-up builds only. Release builds should seed it in DriverEntry. */
u64 __security_cookie = 0x00002B992DDFA232ULL;
void __outbytestring(u16 p, const u8 *buf, unsigned long n) { __asm__ volatile("rep outsb" : "+S"(buf), "+c"(n) : "d"(p) : "memory"); }
/* Streaming-load copy of n 64-byte blocks from a 16-byte-aligned source (SSE4.1 MOVNTDQA): reads
 * write-combined memory at full speed.  XMM0-3 are volatile in the x64 ABI. */
void VgpuMovntdqaCopy64(u8 *d, const u8 *s, u64 blocks)
{
    __asm__ volatile("1:\n"
                     "movntdqa (%1), %%xmm0\n"
                     "movntdqa 16(%1), %%xmm1\n"
                     "movntdqa 32(%1), %%xmm2\n"
                     "movntdqa 48(%1), %%xmm3\n"
                     "movdqu %%xmm0, (%0)\n"
                     "movdqu %%xmm1, 16(%0)\n"
                     "movdqu %%xmm2, 32(%0)\n"
                     "movdqu %%xmm3, 48(%0)\n"
                     "add $64, %0\n"
                     "add $64, %1\n"
                     "dec %2\n"
                     "jnz 1b\n"
                     : "+r"(d), "+r"(s), "+r"(blocks)
                     :
                     : "xmm0", "xmm1", "xmm2", "xmm3", "memory", "cc");
}
