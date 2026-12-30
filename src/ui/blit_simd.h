#ifndef BLIT_SIMD_H
#define BLIT_SIMD_H

#include <stdint.h>
#include <stddef.h>

// sse2 pixel primitives for the compositor hot paths. the kernel enables sse2 on every cpu (cr0.em/mp
// and cr4.osfxsr/osxsse). user processes save the 512-byte fxsave image on a switch, kernel processes
// do not (Scheduler::SaveUserFrame returns at once for !is_user()).
#ifndef __SSE2__
#error "ui/blit_simd.h needs SSE2 codegen; IRQ-reachable TUs build with -mno-sse (satoru)"
#endif
namespace BlitSIMD {

// number of pixels finished per vector op (for documentation/logging).
enum { PX_PER_OP = 4 };

// dst[0..n) = color (exact 32-bit word).
void Fill(uint32_t* dst, size_t n, uint32_t color);

// dst[0..n) = src (src may be unaligned; n is a pixel count).
void Copy(uint32_t* dst, const uint32_t* src, size_t n);

// dst[0..n) = src with the alpha byte forced to 0xFF (xrgb8888 clients).
void CopyOpaque(uint32_t* dst, const uint32_t* src, size_t n);

// same as Copy but with non-temporal stores for long runs (write-combining /
// streaming destinations). the caller issues one sfence.
void CopyNT(void* dst, const void* src, size_t bytes);

// dst = BlendColors(const src, dst, a): (s*a + d*(255-a) + 127)/255, alpha FF.
// a must be 1..254 (0 returns dst, 255 returns src; callers handle those).
// exact match of Graphics::BlendColors.
void BlendConst(uint32_t* dst, size_t n, uint32_t src, uint8_t a);

// dst[i] = BlendColors(const src, from[i], a): BlendConst over a copy of
// `from`, in one pass. a 0 copies, 255 fills.
void BlendConstFrom(uint32_t* dst, const uint32_t* from, size_t n, uint32_t src, uint8_t a);

// dst = BlendColors(src[i], dst, a) with a constant 1..254.
void BlendSrcConstA(uint32_t* dst, const uint32_t* src, size_t n, uint8_t a);

// premultiplied ARGB over an opaque destination, per-pixel alpha taken from
// src: out = src + round(dst*(255-a)/255), clamped, alpha FF; a==0 leaves dst
// untouched. exact match of premul_over() in wayland_server.cpp.
void BlendPremulOver(uint32_t* dst, const uint32_t* src, size_t n);

// MDraw 8-bit-weight blend: out = (s*a256 + d*(256-a256)) >> 8, alpha FF.
// a256 in 1..255 (256 returns src, 0 returns dst; callers handle those).
// exact match of MDraw::blend.
void BlendWeight256(uint32_t* dst, size_t n, uint32_t src, int a256);

// run the primitive-vs-scalar self-test (random data, unaligned edges).
// logs PASS/FAIL on serial and returns the number of failures.
int SelfTest();

// boot gate: kurono.blittest=1 runs SelfTest + the microbenchmark. returns
// the failure count.
int RunBootSelfTest();

}  // namespace BlitSIMD

#endif
