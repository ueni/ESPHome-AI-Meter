// Host test of the convolution kernel (conv.cpp) against a direct implementation of the TFLite
// reference (reference_integer_ops::ConvPerChannel): random shapes, strides, paddings and offsets.
#include "conv.h"

#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

using namespace esphome::ai_on_the_edge;

static void reference(const ConvShape &s, const int8_t *in, const int8_t *f, const int32_t *bias, const int32_t *mult,
                      const int32_t *shift, int8_t *out) {
  for (int oy = 0; oy < s.out_h; oy++)
    for (int ox = 0; ox < s.out_w; ox++)
      for (int oc = 0; oc < s.out_c; oc++) {
        int32_t acc = 0;
        for (int ky = 0; ky < s.f_h; ky++)
          for (int kx = 0; kx < s.f_w; kx++) {
            const int iy = oy * s.stride_h - s.pad_h + ky, ix = ox * s.stride_w - s.pad_w + kx;
            if (iy < 0 || iy >= s.in_h || ix < 0 || ix >= s.in_w)
              continue;  // padding
            for (int ic = 0; ic < s.in_c; ic++)
              acc += (in[(iy * s.in_w + ix) * s.in_c + ic] + s.in_offset) *
                     f[((oc * s.f_h + ky) * s.f_w + kx) * s.in_c + ic];
          }
        if (bias)
          acc += bias[oc];
        acc = requantize(acc, mult[oc], shift[oc]) + s.out_offset;
        acc = acc < s.act_min ? s.act_min : acc > s.act_max ? s.act_max : acc;
        out[(oy * s.out_w + ox) * s.out_c + oc] = (int8_t) acc;
      }
}

// Known values of MultiplyByQuantizedMultiplier (TFLite)
static bool check_requantize() {
  struct {
    int32_t x, m, s, want;
  } cases[] = {
      {1000, 1073741824, 0, 500},     // * 0.5
      {-1000, 1073741824, 0, -500},   //
      {3, 1073741824, 0, 2},          // high mul: 1.5 -> 2
      {-3, 1073741824, 0, -1},        // high mul: -1.5 -> -1 (nudge 1 - 2^30, then toward zero)
      {1000, 1073741824, -3, 63},     // shift: 62.5 -> 63
      {-1000, 1073741824, -3, -63},   // shift: -62.5 -> -63 (away from zero)
      {100, 1717986918, 2, 320},      // * 0.8 * 4
      {INT32_MIN, INT32_MIN, 0, INT32_MAX},
  };
  bool ok = true;
  for (auto &c : cases) {
    const int32_t got = requantize(c.x, c.m, c.s);
    if (got != c.want) {
      printf("requantize(%d, %d, %d) = %d, expected %d\n", c.x, c.m, c.s, got, c.want);
      ok = false;
    }
  }
  return ok;
}

int main() {
  if (!check_requantize())
    return 1;
  std::mt19937 rng(42);
  auto rnd = [&](int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng); };
  int failures = 0;
  for (int t = 0; t < 400; t++) {
    ConvShape s;
    s.in_h = rnd(1, 20);
    s.in_w = rnd(1, 20);
    s.in_c = rnd(1, 40);
    s.f_h = rnd(1, 5);
    s.f_w = rnd(1, 5);
    s.stride_h = rnd(1, 2);
    s.stride_w = rnd(1, 2);
    const bool same = rnd(0, 1);  // TFLite SAME or VALID padding
    if (same) {
      s.out_h = (s.in_h + s.stride_h - 1) / s.stride_h;
      s.out_w = (s.in_w + s.stride_w - 1) / s.stride_w;
      s.pad_h = std::max(0, ((s.out_h - 1) * s.stride_h + s.f_h - s.in_h) / 2);
      s.pad_w = std::max(0, ((s.out_w - 1) * s.stride_w + s.f_w - s.in_w) / 2);
    } else {
      if (s.in_h < s.f_h || s.in_w < s.f_w)
        continue;
      s.out_h = (s.in_h - s.f_h) / s.stride_h + 1;
      s.out_w = (s.in_w - s.f_w) / s.stride_w + 1;
      s.pad_h = s.pad_w = 0;
    }
    s.out_c = rnd(1, 33);
    s.in_offset = rnd(-127, 128);
    s.out_offset = rnd(-128, 127);
    s.act_min = rnd(0, 1) ? -128 : rnd(-128, 0);
    s.act_max = rnd(0, 1) ? 127 : rnd(0, 127);
    std::vector<int8_t> in((size_t) s.in_h * s.in_w * s.in_c), f((size_t) s.out_c * s.f_h * s.f_w * s.in_c);
    for (auto &v : in)
      v = (int8_t) rnd(-128, 127);
    for (auto &v : f)
      v = (int8_t) rnd(-127, 127);
    std::vector<int32_t> bias(s.out_c), mult(s.out_c), shift(s.out_c);
    for (int i = 0; i < s.out_c; i++) {
      bias[i] = rnd(-20000, 20000);
      mult[i] = rnd(1 << 30, INT32_MAX);
      shift[i] = rnd(-12, 1);
    }
    const bool with_bias = rnd(0, 3) != 0;
    const size_t n = (size_t) s.out_h * s.out_w * s.out_c;
    std::vector<int8_t> want(n), got(n, 0x55);
    reference(s, in.data(), f.data(), with_bias ? bias.data() : nullptr, mult.data(), shift.data(), want.data());
    if (!conv_s8(s, in.data(), f.data(), with_bias ? bias.data() : nullptr, mult.data(), shift.data(), got.data())) {
      printf("case %d: no memory\n", t);
      return 1;
    }
    if (want != got) {
      failures++;
      printf("case %d differs: in %dx%dx%d filter %dx%d stride %d,%d pad %d,%d out %dx%dx%d\n", t, s.in_h, s.in_w,
             s.in_c, s.f_h, s.f_w, s.stride_h, s.stride_w, s.pad_h, s.pad_w, s.out_h, s.out_w, s.out_c);
    }
  }
  if (failures)
    return 1;
  printf("all conv tests passed\n");
  return 0;
}
