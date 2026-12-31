// the few vector operations the predictors need: SSE2, NEON, or plain arrays elsewhere.
// no fused multiply-add on purpose: it would change the results
#ifndef OFR_SIMD_H
#define OFR_SIMD_H

#include "ofr_common.h"
#include <algorithm>
#include <bit>

// OFR_NO_SIMD selects the plain version, to test it
#if defined(OFR_NO_SIMD)
#undef OFR_HAVE_SSE2
#elif !defined(OFR_HAVE_SSE2) && (defined(__aarch64__) || defined(_M_ARM64))
#define OFR_HAVE_NEON 1
#include <arm_neon.h>
#endif

#if defined(OFR_HAVE_SSE2)
struct f32x4 { __m128 v; };
struct f64x2 { __m128d v; };
inline f32x4 load4(const float* p) { return {_mm_loadu_ps(p)}; }
inline void store4(float* p, f32x4 a) { _mm_storeu_ps(p, a.v); }
inline f32x4 set4(float x) { return {_mm_set1_ps(x)}; }
inline f32x4 operator+(f32x4 a, f32x4 b) { return {_mm_add_ps(a.v, b.v)}; }
inline f32x4 operator*(f32x4 a, f32x4 b) { return {_mm_mul_ps(a.v, b.v)}; }
inline f64x2 load2(const double* p) { return {_mm_loadu_pd(p)}; }
inline void store2(double* p, f64x2 a) { _mm_storeu_pd(p, a.v); }
inline f64x2 set2(double x) { return {_mm_set1_pd(x)}; }
inline f64x2 pair2(double a, double b) { return {_mm_set_pd(b, a)}; }
inline f64x2 operator+(f64x2 a, f64x2 b) { return {_mm_add_pd(a.v, b.v)}; }
inline f64x2 operator-(f64x2 a, f64x2 b) { return {_mm_sub_pd(a.v, b.v)}; }
inline f64x2 operator*(f64x2 a, f64x2 b) { return {_mm_mul_pd(a.v, b.v)}; }
inline f64x2 operator/(f64x2 a, f64x2 b) { return {_mm_div_pd(a.v, b.v)}; }
#elif defined(OFR_HAVE_NEON)
struct f32x4 { float32x4_t v; };
struct f64x2 { float64x2_t v; };
inline f32x4 load4(const float* p) { return {vld1q_f32(p)}; }
inline void store4(float* p, f32x4 a) { vst1q_f32(p, a.v); }
inline f32x4 set4(float x) { return {vdupq_n_f32(x)}; }
inline f32x4 operator+(f32x4 a, f32x4 b) { return {vaddq_f32(a.v, b.v)}; }
inline f32x4 operator*(f32x4 a, f32x4 b) { return {vmulq_f32(a.v, b.v)}; }
inline f64x2 load2(const double* p) { return {vld1q_f64(p)}; }
inline void store2(double* p, f64x2 a) { vst1q_f64(p, a.v); }
inline f64x2 set2(double x) { return {vdupq_n_f64(x)}; }
inline f64x2 pair2(double a, double b) { return {vcombine_f64(vdup_n_f64(a), vdup_n_f64(b))}; }
inline f64x2 operator+(f64x2 a, f64x2 b) { return {vaddq_f64(a.v, b.v)}; }
inline f64x2 operator-(f64x2 a, f64x2 b) { return {vsubq_f64(a.v, b.v)}; }
inline f64x2 operator*(f64x2 a, f64x2 b) { return {vmulq_f64(a.v, b.v)}; }
inline f64x2 operator/(f64x2 a, f64x2 b) { return {vdivq_f64(a.v, b.v)}; }
#else
struct f32x4 { float v[4]; };
struct f64x2 { double v[2]; };
inline f32x4 load4(const float* p) { return {{p[0], p[1], p[2], p[3]}}; }
inline void store4(float* p, f32x4 a) { for (int i = 0; i < 4; i++) p[i] = a.v[i]; }
inline f32x4 set4(float x) { return {{x, x, x, x}}; }
inline f32x4 operator+(f32x4 a, f32x4 b) { for (int i = 0; i < 4; i++) a.v[i] += b.v[i]; return a; }
inline f32x4 operator*(f32x4 a, f32x4 b) { for (int i = 0; i < 4; i++) a.v[i] *= b.v[i]; return a; }
inline f64x2 load2(const double* p) { return {{p[0], p[1]}}; }
inline void store2(double* p, f64x2 a) { p[0] = a.v[0]; p[1] = a.v[1]; }
inline f64x2 set2(double x) { return {{x, x}}; }
inline f64x2 pair2(double a, double b) { return {{a, b}}; }
inline f64x2 operator+(f64x2 a, f64x2 b) { return {{a.v[0] + b.v[0], a.v[1] + b.v[1]}}; }
inline f64x2 operator-(f64x2 a, f64x2 b) { return {{a.v[0] - b.v[0], a.v[1] - b.v[1]}}; }
inline f64x2 operator*(f64x2 a, f64x2 b) { return {{a.v[0] * b.v[0], a.v[1] * b.v[1]}}; }
inline f64x2 operator/(f64x2 a, f64x2 b) { return {{a.v[0] / b.v[0], a.v[1] / b.v[1]}}; }
#endif

// 16-bit unsigned values stored less 0x8000, because SSE2 only compares signed ones
inline int16_t pack16(uint32_t v) { return (int16_t)((int32_t)v - 0x8000); }
inline uint32_t unpack16(int16_t v) { return (uint32_t)((int32_t)v + 0x8000); }

// `t` is sorted and holds 8 * VECTORS packed entries. returns the last one not above `bound`, and adds
// 2 to those above it, saturating
template <int VECTORS>
inline uint32_t split_sorted(int16_t* t, uint32_t bound) {
#if defined(OFR_HAVE_SSE2)
    const __m128i limit = _mm_set1_epi16(pack16(bound)), two = _mm_set1_epi16(2);
    uint32_t above = 0;
    for (int i = 0; i < VECTORS; i += 2) {
        const __m128i a = _mm_loadu_si128((const __m128i*)(t + 8 * i)), b = _mm_loadu_si128((const __m128i*)(t + 8 * i + 8));
        const __m128i ma = _mm_cmpgt_epi16(a, limit), mb = _mm_cmpgt_epi16(b, limit);
        _mm_storeu_si128((__m128i*)(t + 8 * i), _mm_adds_epi16(a, _mm_and_si128(ma, two)));
        _mm_storeu_si128((__m128i*)(t + 8 * i + 8), _mm_adds_epi16(b, _mm_and_si128(mb, two)));
        above |= (uint32_t)_mm_movemask_epi8(_mm_packs_epi16(ma, mb)) << (8 * i);
    }
    if constexpr (VECTORS < 4) above |= 1u << (8 * VECTORS);
    return (uint32_t)std::countr_zero(above) - 1u;
#elif defined(OFR_HAVE_NEON)
    const int16x8_t limit = vdupq_n_s16(pack16(bound)), two = vdupq_n_s16(2);
    int16x8_t below = vdupq_n_s16(0);
    for (int i = 0; i < VECTORS; i++) {
        const int16x8_t a = vld1q_s16(t + 8 * i);
        const uint16x8_t mask = vcgtq_s16(a, limit);
        vst1q_s16(t + 8 * i, vqaddq_s16(a, vandq_s16(vreinterpretq_s16_u16(mask), two)));
        below = vsubq_s16(below, vreinterpretq_s16_u16(vmvnq_u16(mask)));
    }
    return (uint32_t)vaddvq_s16(below) - 1u;
#else
    uint32_t last = 0;
    for (uint32_t i = 0; i < 8u * VECTORS; i++) {
        const int above = t[i] > pack16(bound);
        t[i] = (int16_t)std::min(t[i] + 2 * above, 0x7fff);
        last += (uint32_t)!above;
    }
    return last - 1u;
#endif
}

#endif
