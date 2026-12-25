#ifdef USE_ESP32

#include "cnn.h"
#include "conv.h"

#include <cmath>

#include "esphome/core/log.h"

#include <tensorflow/lite/micro/micro_interpreter.h>
#include <tensorflow/lite/micro/micro_mutable_op_resolver.h>
#include <tensorflow/lite/schema/schema_generated.h>

namespace esphome::ai_on_the_edge {

static const char *const TAG = "ai_on_the_edge.cnn";

using OpResolver = tflite::MicroMutableOpResolver<12>;

static OpResolver &get_resolver() {
  static OpResolver *resolver = nullptr;
  if (resolver == nullptr) {
    conv_kernel_link();  // CONV_2D: the kernel of conv.cpp instead of ESP-NN's generic one
    resolver = new OpResolver();  // NOLINT(cppcoreguidelines-owning-memory)
    // Same operators as CTfLiteClass::MakeStaticResolver of the original firmware (+ a few spares)
    resolver->AddFullyConnected();
    resolver->AddReshape();
    resolver->AddSoftmax();
    resolver->AddConv2D();
    resolver->AddMaxPool2D();
    resolver->AddQuantize();
    resolver->AddMul();
    resolver->AddAdd();
    resolver->AddLeakyRelu();
    resolver->AddDequantize();
    resolver->AddAveragePool2D();
    resolver->AddRelu();
  }
  return *resolver;
}

CnnModel::~CnnModel() { this->unload(); }

void CnnModel::unload() {
  delete this->interpreter_;  // NOLINT(cppcoreguidelines-owning-memory)
  this->interpreter_ = nullptr;
}

bool CnnModel::load(uint8_t *arena, size_t arena_size) {
  this->unload();
  this->model_ = tflite::GetModel(this->model_data_);
  if (this->model_ == nullptr || this->model_->version() != TFLITE_SCHEMA_VERSION) {
    ESP_LOGE(TAG, "Model has an unsupported schema version");
    return false;
  }

  this->interpreter_ = new tflite::MicroInterpreter(this->model_, get_resolver(), arena, arena_size);  // NOLINT
  if (this->interpreter_->AllocateTensors() != kTfLiteOk) {
    ESP_LOGE(TAG, "AllocateTensors() failed - is the tensor arena large enough? (%u bytes)", (unsigned) arena_size);
    this->unload();
    return false;
  }
  this->arena_used_ = this->interpreter_->arena_used_bytes();

  TfLiteTensor *input = this->interpreter_->input(0);
  if (input->dims->size >= 4) {
    this->input_height_ = input->dims->data[1];
    this->input_width_ = input->dims->data[2];
    this->input_channels_ = input->dims->data[3];
  }
  if (this->input_channels_ != 3) {
    ESP_LOGE(TAG, "Only models with 3 input channels are supported (has %d)", this->input_channels_);
    this->unload();
    return false;
  }

  if (this->type_ == ModelType::AUTO) {
    int outputs = this->output_count_();
    switch (outputs) {
      case 2:
        this->type_ = ModelType::ANALOG;
        break;
      case 10:
        this->type_ = ModelType::DIGIT_HYBRID10;
        break;
      case 11:
        this->type_ = ModelType::DIGIT;
        break;
      case 100:
        this->type_ = (this->input_width_ == 32 && this->input_height_ == 32) ? ModelType::ANALOG100
                                                                              : ModelType::DIGIT100;
        break;
      default:
        // type_ stays AUTO, so that every later load fails with this error as well
        ESP_LOGE(TAG, "Model output dimension %d is not supported", outputs);
        this->unload();
        return false;
    }
  }
  return true;
}

int CnnModel::output_count_() const {
  TfLiteTensor *output = this->interpreter_->output(0);
  if (output == nullptr || output->dims->size < 2)
    return 0;
  return output->dims->data[1];
}

float CnnModel::output_(int index) const {
  TfLiteTensor *output = this->interpreter_->output(0);
  if (index < 0 || index >= this->output_count_())
    return -1000.0f;
  switch (output->type) {
    case kTfLiteFloat32:
      return output->data.f[index];
    case kTfLiteInt8:
      return (output->data.int8[index] - output->params.zero_point) * output->params.scale;
    case kTfLiteUInt8:
      return (output->data.uint8[index] - output->params.zero_point) * output->params.scale;
    default:
      return -1000.0f;
  }
}

int CnnModel::argmax_(int from, int to) const {
  int best = from;
  float best_val = this->output_(from);
  for (int i = from + 1; i <= to; i++) {
    float v = this->output_(i);
    if (v > best_val) {
      best_val = v;
      best = i;
    }
  }
  return best - from;
}

bool CnnModel::fill_input_(const RgbImage &roi) {
  TfLiteTensor *input = this->interpreter_->input(0);
  const size_t n = (size_t) this->input_width_ * this->input_height_ * 3;
  if (roi.width() != this->input_width_ || roi.height() != this->input_height_)
    return false;
  const uint8_t *src = roi.data();
  switch (input->type) {
    case kTfLiteFloat32:
      for (size_t i = 0; i < n; i++)
        input->data.f[i] = (float) src[i];
      return true;
    case kTfLiteInt8: {
      const float scale = input->params.scale;
      const int zp = input->params.zero_point;
      for (size_t i = 0; i < n; i++) {
        int v = (int) lroundf(src[i] / scale) + zp;
        input->data.int8[i] = (int8_t) (v < -128 ? -128 : (v > 127 ? 127 : v));
      }
      return true;
    }
    case kTfLiteUInt8:
      for (size_t i = 0; i < n; i++)
        input->data.uint8[i] = src[i];
      return true;
    default:
      ESP_LOGE(TAG, "Unsupported input tensor type %d", input->type);
      return false;
  }
}

RoiResult CnnModel::evaluate(const RgbImage &roi, bool ccw) {
  RoiResult res;
  if (this->interpreter_ == nullptr || !this->fill_input_(roi))
    return res;
  if (this->interpreter_->Invoke() != kTfLiteOk) {
    ESP_LOGW(TAG, "Invoke failed");
    return res;
  }

  switch (this->type_) {
    case ModelType::ANALOG: {
      float f1 = this->output_(0);
      float f2 = this->output_(1);
      float result = fmodf(atan2f(f1, f2) / (float) (M_PI * 2) + 2, 1);
      res.value = ccw ? 10 - (result * 10) : result * 10;
      break;
    }
    case ModelType::DIGIT: {
      res.klass = this->argmax_(0, this->output_count_() - 1);
      res.value = (float) res.klass;
      break;
    }
    case ModelType::DIGIT_HYBRID10: {
      int num = this->argmax_(0, 9);
      int num_plus = (num + 1) % 10;
      int num_minus = (num - 1 + 10) % 10;
      float val = this->output_(num);
      float val_plus = this->output_(num_plus);
      float val_minus = this->output_(num_minus);
      float result = (float) num;
      float fit;
      if (val_plus > val_minus) {
        result += val_plus / (val_plus + val);
        fit = val + val_plus;
      } else {
        result -= val_minus / (val + val_minus);
        fit = val + val_minus;
      }
      if (result >= 10)
        result -= 10;
      if (result < 0)
        result += 10;
      if (fit < this->good_threshold_) {
        ESP_LOGW(TAG, "Value rejected due to threshold (fit %.3f < %.3f)", fit, this->good_threshold_);
        res.reject = true;
        res.value = -1;
      } else {
        res.value = result;
      }
      break;
    }
    case ModelType::DIGIT100:
    case ModelType::ANALOG100: {
      int num = this->argmax_(0, this->output_count_() - 1);
      res.value = ccw ? 10 - ((float) num / 10.0f) : (float) num / 10.0f;
      break;
    }
    default:
      break;
  }
  return res;
}

}  // namespace esphome::ai_on_the_edge

#endif  // USE_ESP32
