// The inner loop is the hot spot of the models: optimized for speed (the rest of the firmware: size)
#pragma GCC optimize("O2")

#include "conv.h"
#include "parallel.h"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdlib>

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#include <esp_heap_caps.h>
#endif

namespace esphome::ai_on_the_edge {

// ---------------------------------------------------------------------------------------------
// Requantization (TFLite reference: SaturatingRoundingDoublingHighMul + RoundingDivideByPOT)
// ---------------------------------------------------------------------------------------------

static inline int32_t rounding_doubling_high_mul(int32_t a, int32_t b) {
  if (a == b && a == INT32_MIN)
    return INT32_MAX;
  const int64_t ab = (int64_t) a * b;
  int64_t v = ab + (ab >= 0 ? (1 << 30) : (1 - (1 << 30)));
  v += v < 0 ? (int64_t) INT32_MAX : 0;  // division by 2^31 rounding toward zero, without a 64 bit division
  return (int32_t) (v >> 31);
}

static inline int32_t rounding_divide_by_pot(int32_t x, int exponent) {
  const int32_t mask = (int32_t) ((1u << exponent) - 1);
  const int32_t threshold = (mask >> 1) + (x < 0 ? 1 : 0);
  return (x >> exponent) + ((x & mask) > threshold ? 1 : 0);
}

int32_t requantize(int32_t x, int32_t mult, int32_t shift) {
  const int left = shift > 0 ? shift : 0;
  const int right = shift > 0 ? 0 : -shift;
  return rounding_divide_by_pot(rounding_doubling_high_mul((int32_t) ((uint32_t) x << left), mult), right);
}

// ---------------------------------------------------------------------------------------------
// Kernel
// ---------------------------------------------------------------------------------------------

namespace {

struct Job {
  const ConvShape *s;
  const int16_t *in;  // padded input with the zero point added: pad_rows x pad_cols x in_c
  int pad_cols;
  const int8_t *filter;
  const int32_t *bias, *mult, *shift;
  int8_t *out;
  int16_t *fbuf;                 // a filter copy per core: 2 x f_h * f_w * in_c
  std::atomic<int> next_channel{0};
  std::atomic<int> next_core{0};
};

inline int8_t finish(const Job &j, int32_t acc, int oc) {
  const ConvShape &s = *j.s;
  if (j.bias != nullptr)
    acc += j.bias[oc];
  acc = requantize(acc, j.mult[oc], j.shift[oc]) + s.out_offset;
  return (int8_t) std::min(std::max(acc, s.act_min), s.act_max);
}

// Output channels from the shared counter until none is left (on each core, see parallel()).
// One channel per pass: the ESP32 multiplies into a single accumulator register (MAC16); with two
// sums per pass the compiler swaps it in and out on every step.
void run(void *arg) {
  Job &j = *static_cast<Job *>(arg);
  const ConvShape &s = *j.s;
  const int row = s.f_w * s.in_c;  // one filter row, contiguous in the filter and in the input
  const int k = s.f_h * row;
  const int in_row_stride = j.pad_cols * s.in_c;
  int16_t *fbuf = j.fbuf + (size_t) j.next_core.fetch_add(1) * k;
  for (;;) {
    const int oc = j.next_channel.fetch_add(1, std::memory_order_relaxed);
    if (oc >= s.out_c)
      return;
    const int8_t *src = j.filter + (size_t) oc * k;
    for (int i = 0; i < k; i++)
      fbuf[i] = src[i];
    int8_t *out = j.out + oc;
    for (int oy = 0; oy < s.out_h; oy++) {
      const int16_t *in_y = j.in + (size_t) oy * s.stride_h * in_row_stride;
      for (int ox = 0; ox < s.out_w; ox++, out += s.out_c) {
        const int16_t *in_x = in_y + (size_t) ox * s.stride_w * s.in_c;
        int32_t acc = 0;
        const int16_t *q = fbuf;
        for (int ky = 0; ky < s.f_h; ky++, q += row) {
          const int16_t *p = in_x + (size_t) ky * in_row_stride;
          for (int i = 0; i < row; i++)
            acc += (int32_t) p[i] * q[i];
        }
        *out = finish(j, acc, oc);
      }
    }
  }
}

void *alloc_fast(size_t size) {
#ifdef ESP_PLATFORM
  // Internal RAM when enough stays free for WiFi and the web server, else PSRAM (still far less
  // traffic than the generic kernel)
  if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) > size + 24 * 1024) {
    void *p = heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (p != nullptr)
      return p;
  }
  return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
  return malloc(size);
#endif
}

void free_fast(void *p) {
#ifdef ESP_PLATFORM
  heap_caps_free(p);
#else
  free(p);
#endif
}

}  // namespace

bool conv_s8(const ConvShape &s, const int8_t *input, const int8_t *filter, const int32_t *bias,
             const int32_t *mult, const int32_t *shift, int8_t *output) {
  // Padding so that every window lies inside: no bounds checks in the inner loop
  const int pad_rows = std::max(s.in_h + s.pad_h, (s.out_h - 1) * s.stride_h + s.f_h);
  const int pad_cols = std::max(s.in_w + s.pad_w, (s.out_w - 1) * s.stride_w + s.f_w);
  const size_t in_size = (size_t) pad_rows * pad_cols * s.in_c;
  const size_t k = (size_t) s.f_h * s.f_w * s.in_c;
  auto *mem = (int16_t *) alloc_fast((in_size + 2 * k) * sizeof(int16_t));
  if (mem == nullptr)
    return false;

  // Input + zero point; a padded tap contributes 0 (TFLite skips it)
  int16_t *in = mem;
  std::fill(in, in + in_size, 0);
  for (int y = 0; y < s.in_h; y++) {
    const int8_t *src = input + (size_t) y * s.in_w * s.in_c;
    int16_t *dst = in + ((size_t) (y + s.pad_h) * pad_cols + s.pad_w) * s.in_c;
    for (int i = 0; i < s.in_w * s.in_c; i++)
      dst[i] = (int16_t) (src[i] + s.in_offset);
  }

  Job job;
  job.s = &s;
  job.in = in;
  job.pad_cols = pad_cols;
  job.filter = filter;
  job.bias = bias;
  job.mult = mult;
  job.shift = shift;
  job.out = output;
  job.fbuf = mem + in_size;
  parallel(run, &job);
  free_fast(mem);
  return true;
}

void conv_kernel_link() {}

}  // namespace esphome::ai_on_the_edge

// ---------------------------------------------------------------------------------------------
// ESP-NN: replaces the generic ESP32 kernel (esp_nn_conv_opt.c), which TFLite calls for CONV_2D.
// This object defines all three functions of that one, so the linker does not take it from the
// library (a duplicate definition would fail the build, not go unnoticed).
// ---------------------------------------------------------------------------------------------
#if defined(ESP_PLATFORM) && defined(CONFIG_NN_OPTIMIZED) && !defined(CONFIG_IDF_TARGET_ESP32S3) && \
    !defined(CONFIG_IDF_TARGET_ESP32P4)
#include <esp_log.h>
#include <esp_nn.h>  // C linkage for the declarations below

extern "C" int esp_nn_get_conv_scratch_size_opt(const data_dims_t *, const data_dims_t *, const data_dims_t *,
                                                const conv_params_t *) {
  return 0;
}

extern "C" void esp_nn_set_conv_scratch_buf_opt(const void *) {}

extern "C" void esp_nn_conv_s8_opt(const data_dims_t *input_dims, const int8_t *input_data,
                                   const data_dims_t *filter_dims, const int8_t *filter_data, const int32_t *bias,
                                   const data_dims_t *output_dims, int8_t *out_data,
                                   const conv_params_t *conv_params, const quant_data_t *quant_data) {
  using esphome::ai_on_the_edge::ConvShape;
  static bool logged = false;
  if (!logged) {
    logged = true;
    ESP_LOGD("ai_on_the_edge.conv", "Convolutions: own kernel on both cores");
  }
  // Grouped convolutions (fewer filter than input channels): reference kernel
  if (input_dims->channels == filter_dims->channels) {
    ConvShape s;
    s.in_h = input_dims->height;
    s.in_w = input_dims->width;
    s.in_c = input_dims->channels;
    s.f_h = filter_dims->height;
    s.f_w = filter_dims->width;
    s.out_h = output_dims->height;
    s.out_w = output_dims->width;
    s.out_c = output_dims->channels;
    s.stride_h = conv_params->stride.height;
    s.stride_w = conv_params->stride.width;
    s.pad_h = conv_params->padding.height;
    s.pad_w = conv_params->padding.width;
    s.in_offset = conv_params->in_offset;
    s.out_offset = conv_params->out_offset;
    s.act_min = conv_params->activation.min;
    s.act_max = conv_params->activation.max;
    if (esphome::ai_on_the_edge::conv_s8(s, input_data, filter_data, bias, quant_data->mult, quant_data->shift,
                                         out_data))
      return;
  }
  esp_nn_conv_s8_ansi(input_dims, input_data, filter_dims, filter_data, bias, output_dims, out_data, conv_params,
                      quant_data);
}
#endif
