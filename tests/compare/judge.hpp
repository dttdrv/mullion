// whether what a case read back is what the specification allows: the third voice when Mullion and D3DMetal read back
// different bytes. alu() judges a word of compare.cpp's ALU case by its operation and input, by D3D11.3's rules;
// DXBC must flush float32 denormals to sign-preserved zero on the input and output of float math (3.1.3.2); DXIL may
// or may not, as its "fp32-denorm-mode" any allows, which is DXC's default ("any is the default", HLSLOptions.td) and
// shader model 6.0's only mode, so DXIL is held to both
#pragma once
#include <bit>
#include <cmath>
#include <cstdint>
#include <vector>

namespace judge {

// within the specification, outside it, or a case it does not decide
enum Verdict : uint8_t { within = 0, outside = 1, open = 2 };

inline float
flushed(float v) {
  return std::fpclassify(v) == FP_SUBNORMAL ? std::copysign(0.0f, v) : v;
}

inline bool
same(float got, float want) {
  return std::isnan(want) ? std::isnan(got) : std::bit_cast<uint32_t>(got) == std::bit_cast<uint32_t>(want);
}

// |got - exact| within `ulps` units in the last place of the float nearest the exact result (3.1.2)
inline bool
ulps(float got, double exact, double n) {
  if (std::isnan(exact) || std::isinf(exact))
    return same(got, float(exact));
  double unit = std::ldexp(1.0, std::max(std::ilogb(float(exact)), -126) - 23);
  return std::fabs(double(got) - exact) <= n * unit;
}

inline bool
relative(float got, double exact, double bound) {
  if (std::isnan(exact) || std::isinf(exact) || exact == 0)
    return same(got, float(exact)) || (exact == 0 && got == 0);
  return std::fabs(double(got) - exact) <= bound * std::fabs(exact);
}

// HLSL's f32tof16: round toward zero (3.2.2), past the half range the largest finite half, infinities kept, a NaN
// any half NaN
inline bool
half_of(uint32_t got, float f) {
  uint32_t bits = std::bit_cast<uint32_t>(f), sign = bits >> 16 & 0x8000, magnitude = bits & 0x7fffffff;
  if (std::isnan(f))
    return got <= 0xffff && (got & 0x7c00) == 0x7c00 && (got & 0x3ff);
  int exponent = int(magnitude >> 23) - 127 + 15;
  uint32_t want = magnitude == 0x7f800000 ? sign | 0x7c00
                  : exponent >= 31        ? sign | 0x7bff
                  : exponent > 0          ? sign | exponent << 10 | (magnitude >> 13 & 0x3ff)
                  : exponent < -10        ? sign
                                          : sign | ((magnitude & 0x7fffff) | 0x800000) >> (14 - exponent);
  return got == want;
}

inline float
from_half(uint32_t h) {
  uint32_t sign = h >> 15 & 1, exponent = h >> 10 & 31, mantissa = h & 0x3ff;
  float v = exponent == 31 ? (mantissa ? NAN : INFINITY)
            : exponent    ? std::ldexp(float(0x400 | mantissa), int(exponent) - 25)
                          : std::ldexp(float(mantissa), -24);
  return sign ? -v : v;
}

// float -> integer, toward zero, clamped, NaN to 0 (22.13.3, 22.13.4)
inline uint32_t
to_int(float v, bool is_signed) {
  if (std::isnan(v))
    return 0;
  double d = std::trunc(double(v));
  if (is_signed)
    return uint32_t(int32_t(std::clamp(d, -2147483648.0, 2147483647.0)));
  return uint32_t(std::clamp(d, 0.0, 4294967295.0));
}

// operation k of compare.cpp's ALU shader on its input `bits`, in thread `i`, gave `got`
inline Verdict
alu(unsigned k, uint32_t bits, unsigned i, uint32_t got, bool dxil) {
  const float x = std::bit_cast<float>(bits), g = std::bit_cast<float>(got);
  // the inputs float math may see, and whether a result may keep a denormal
  std::vector<float> inputs = {flushed(x)};
  if (dxil && flushed(x) != x)
    inputs.push_back(x);
  auto result = [&](float want, bool output_may_keep) {
    return same(g, flushed(want)) || ((dxil || output_may_keep) && same(g, want));
  };
  auto any = [&](auto &&f) {
    for (float v : inputs)
      if (f(v))
        return within;
    return outside;
  };
  auto yes = [](bool b) { return b ? within : outside; };
  // DXBC's float math gives no denormal (3.1.3.2), min and max apart (22.10.10-11)
  if (!dxil && (k <= 11 || k == 15) && std::fpclassify(g) == FP_SUBNORMAL)
    return outside;
  switch (k) {
  case 0: // round_ne (22.10.14)
    return any([&](float v) { return result(std::nearbyint(v), false); });
  case 1: // round_ni (22.10.15)
    return any([&](float v) { return result(std::floor(v), false); });
  case 2: // round_pi (22.10.16)
    return any([&](float v) { return result(std::ceil(v), false); });
  case 3: // round_z (22.10.17)
    return any([&](float v) { return result(std::trunc(v), false); });
  case 4: // frc: src0 - round_ni(src0), [+0, 1), infinities to NaN (22.10.7)
    return any([&](float v) {
      if (!std::isfinite(v))
        return std::isnan(g);
      float want = v - std::floor(v);
      return result(want, false) || (want == 1.0f && g == std::nextafter(1.0f, 0.0f));
    });
  case 5: // sqrt: 1 ulp (22.10.21); sqrt(-0) is -0, of a negative NaN (3.1.3.1)
    return any([&](float v) {
      if (v == 0 || std::isnan(v) || v < 0 || std::isinf(v))
        return result(v == 0 ? v : v < 0 ? NAN : v, false);
      return ulps(g, std::sqrt(double(v)), 1);
    });
  case 6: // rsq: relative 2^-21, and its table (22.10.19)
    return any([&](float v) {
      if (std::isnan(v) || v < 0)
        return std::isnan(g);
      if (v == 0)
        return same(g, std::copysign(INFINITY, v));
      return relative(g, 1 / std::sqrt(double(v)), std::ldexp(1.0, -21));
    });
  case 7: // 1/x: division, within the two-step method's 1 ulp of a reciprocal (3.1.3.2); 1/0 is infinite
    return any([&](float v) { return std::isfinite(v) && v != 0 ? ulps(g, 1 / double(v), 1) || result(float(1 / double(v)), false)
                                                                 : result(1 / v, false); });
  case 8: // exp: relative 2^-21, limits by limit theory (22.10.6)
    return any([&](float v) {
      double want = std::exp2(double(v));
      if (!std::isfinite(v) || want > 3.4028234663852886e38 || want < std::ldexp(1.0, -126))
        return result(float(want), false) || (want < std::ldexp(1.0, -126) && g == 0);
      return relative(g, want, std::ldexp(1.0, -21));
    });
  case 9: // log: absolute 2^-21 on [0.5, 2], relative elsewhere; log(+-0) is -inf, of a negative NaN (22.10.8, 3.1.3.1)
    return any([&](float v) {
      if (std::isnan(v) || v < 0)
        return std::isnan(g);
      if (v == 0)
        return same(g, -INFINITY);
      double want = std::log2(double(v));
      if (std::isinf(v))
        return same(g, INFINITY);
      return v >= 0.5f && v <= 2 ? std::fabs(double(g) - want) <= std::ldexp(1.0, -21)
                                 : relative(g, want, std::ldexp(1.0, -21));
    });
  case 10: // sincos: absolute 0.0008 within +-100 pi, nothing promised past it (22.10.20); NaN in, NaN out (3.1.3.1).
  case 11: // DXIL's Sin and Cos tables give NaN for an infinity too (DXIL.rst); D3D11.3 says nothing of it
    if (std::isinf(x))
      return dxil ? yes(std::isnan(g)) : open;
    return any([&](float v) {
      if (std::isnan(v))
        return std::isnan(g);
      if (std::fabs(double(v)) > 100 * 3.14159265358979323846)
        return true;
      return std::fabs(double(g) - (k == 10 ? std::sin(double(v)) : std::cos(double(v)))) <= 0.0008;
    });
  // min and max compare their operands flushed and return one of them, flushed or not; NaN gives the other operand
  // (22.10.10-11). an operand's own bits stand for it, whether DXBC or DXIL
  case 12: // min(x, 1): src0 < src1 ? src0 : src1
    return yes(result(std::isnan(x) ? 1.0f : flushed(x) < 1 ? x : 1.0f, true));
  case 13: // max(x, -1): src0 >= src1 ? src0 : src1
    return yes(result(std::isnan(x) ? -1.0f : flushed(x) >= -1 ? x : -1.0f, true));
  case 14: { // _sat: min(1, max(0, x)), the constants first, so max(0, -0) is +0; NaN gives 0 (22.19.1)
    float low = std::isnan(x) ? 0.0f : 0.0f >= flushed(x) ? 0.0f : x;
    return yes(result(1.0f < flushed(low) ? 1.0f : low, true));
  }
  case 15: // mad(x, 3, 0.5): fused or not, each step's rounding as its own operation (3.1.3.2)
    return any([&](float v) {
      float product = flushed(v * 3.0f);
      return result(std::fma(v, 3.0f, 0.5f), false) || result(product + 0.5f, false);
    });
  case 16: // f32tof16 (3.2.2)
    return any([&](float v) { return half_of(got, v); });
  case 17: // f16tof32 of the low 16 bits: exact, a NaN any NaN (3.1.5)
    return yes(same(g, from_half(bits & 0xffff)));
  case 18: // ftoi (22.13.3)
    return any([&](float v) { return got == to_int(v, true); });
  case 19: // ftou (22.13.4)
    return any([&](float v) { return got == to_int(v, false); });
  case 20: // firstbithigh: the highest set bit's index, ~0 for none
    return yes(got == (bits ? 31u - uint32_t(std::countl_zero(bits)) : ~0u));
  case 21: // firstbitlow
    return yes(got == (bits ? uint32_t(std::countr_zero(bits)) : ~0u));
  case 22:
    return yes(got == uint32_t(std::popcount(bits)));
  case 23: {
    uint32_t reversed = 0;
    for (unsigned b = 0; b < 32; b++)
      reversed |= (bits >> b & 1) << (31 - b);
    return yes(got == reversed);
  }
  case 24: // udiv; by zero "0xffffffff for both quotient and remainder" in DXBC (22.12.9). DXC emits LLVM's udiv, whose
  case 25: // division by zero DXIL leaves undefined (DXIL.rst names no result for it; DXC issue 3150)
    if (!(i & 7))
      return dxil ? open : yes(got == ~0u);
    return yes(got == (k == 24 ? bits / (i & 7) : bits % (i & 7)));
  case 26: // itof, utof: exact, or the nearest float (3.2.3.2)
    return yes(same(g, float(int32_t(bits))));
  case 27:
    return yes(same(g, float(bits)));
  case 28: // ishr, ishl: the shift's low 5 bits (22.12)
    return yes(got == uint32_t(int32_t(bits) >> (i & 31)));
  case 29:
    return yes(got == bits << (i & 31));
  case 30:
    return yes(got == (std::isnan(x) ? 1u : 0u));
  case 31:
    return yes(got == (std::isinf(x) ? 1u : 0u));
  }
  return open;
}

} // namespace judge
