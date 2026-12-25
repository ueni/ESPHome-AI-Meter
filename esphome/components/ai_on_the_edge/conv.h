#pragma once

#include <cstdint>

namespace esphome::ai_on_the_edge {

/// Shape and quantization of one int8 convolution (NHWC input, OHWI filter, like TFLite).
struct ConvShape {
  int in_h, in_w, in_c;
  int f_h, f_w;
  int out_h, out_w, out_c;
  int stride_h, stride_w;
  int pad_h, pad_w;  // top / left padding
  int32_t in_offset, out_offset;
  int32_t act_min, act_max;
};

/// Requantization of TFLite (MultiplyByQuantizedMultiplier), bit-exact.
int32_t requantize(int32_t x, int32_t mult, int32_t shift);

/// Convolution with the same results as the TFLite / ESP-NN reference.
///
/// The generic ESP-NN kernel for the ESP32 goes pixel by pixel through all weights of the layer: with
/// weights in flash and activations in PSRAM, which share 32 kB of cache, every pass misses the cache
/// (about 50 cycles per multiply-add). Here the input is copied once (with its zero point added and
/// the padding filled in), and each output channel goes over all pixels with its weights in
/// RAM. The channels are shared between both cores (parallel()).
///
/// Returns false without memory for the copy: the caller computes it otherwise.
bool conv_s8(const ConvShape &s, const int8_t *input, const int8_t *filter, const int32_t *bias,
             const int32_t *mult, const int32_t *shift, int8_t *output);

/// Links the kernel into the firmware (call it where the models are run). On the ESP32 conv.cpp
/// replaces ESP-NN's generic esp_nn_conv_s8_opt; the linker takes an object from a library only for a
/// symbol still missing, and without a reference to this file it would take ESP-NN's one instead.
void conv_kernel_link();

}  // namespace esphome::ai_on_the_edge
