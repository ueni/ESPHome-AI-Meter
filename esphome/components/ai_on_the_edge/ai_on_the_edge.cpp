#ifdef USE_ESP32

#include "ai_on_the_edge.h"
#include "parallel.h"

#include <cinttypes>
#include <cmath>
#include <cstring>

#include <esp_heap_caps.h>
#include <esp_system.h>
#include <esp_rom_sys.h>
#ifdef USE_API_NOISE
#include "esphome/components/api/api_server.h"
#endif
#ifdef USE_WIFI
#include <esp_wifi.h>
#endif
#include <sdkconfig.h>
#ifdef CONFIG_PM_ENABLE
#include <esp_pm.h>
#endif
#include <img_converters.h>
#include <nvs.h>
#ifdef AIOTE_ESP32_CAMERA
#include <esp_camera.h>
#endif

#include "esphome/components/json/json_util.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

namespace esphome::ai_on_the_edge {

static const char *const TAG = "ai_on_the_edge";
static const char *const NVS_NAMESPACE = "ai_on_the_edge";
static const char *const URL_PREFIX = "/aiote";
static constexpr size_t MAX_BODY_SIZE = 64 * 1024;
static constexpr int MAX_MARKER_SIZE = 128;  // maximum width/height of an alignment marker
static constexpr uint32_t MARKER_MAGIC = 0x4D524B31;  // "MRK1"

/// Header of a marker blob (NVS and web upload), followed by width * height * 3 bytes RGB.
struct MarkerHeader {
  uint16_t x;
  uint16_t y;
  uint16_t width;
  uint16_t height;
} __attribute__((packed));

struct SavedValue {
  double value;
  int64_t timestamp;
} __attribute__((packed));

static constexpr time_t VALID_EPOCH = 1600000000;
static const char *reset_reason_name(esp_reset_reason_t r, bool *problem);
static bool clock_valid() { return ::time(nullptr) > VALID_EPOCH; }

static time_t now_seconds() {
  if (clock_valid())
    return ::time(nullptr);
  return (time_t) (millis() / 1000);
}

class Lock {
 public:
  explicit Lock(SemaphoreHandle_t m) : m_(m) { xSemaphoreTake(m_, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(m_); }

 private:
  SemaphoreHandle_t m_;
};

// ---------------------------------------------------------------------------------------------
// NVS helpers
// ---------------------------------------------------------------------------------------------

static bool nvs_read_blob(const char *key, std::vector<uint8_t> &out) {
  nvs_handle_t handle;
  if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK)
    return false;
  size_t len = 0;
  bool ok = nvs_get_blob(handle, key, nullptr, &len) == ESP_OK && len > 0;
  if (ok) {
    out.resize(len);
    ok = nvs_get_blob(handle, key, out.data(), &len) == ESP_OK;
  }
  nvs_close(handle);
  return ok;
}

bool AiOnTheEdge::store_blob_(const char *key, const void *data, size_t len) {
  nvs_handle_t handle;
  esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "nvs_open failed: %s", esp_err_to_name(err));
    return false;
  }
  err = nvs_set_blob(handle, key, data, len);
  if (err == ESP_OK)
    err = nvs_commit(handle);
  nvs_close(handle);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Storing '%s' (%u bytes) failed: %s", key, (unsigned) len, esp_err_to_name(err));
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------------------------
// MeterNumber
// ---------------------------------------------------------------------------------------------

void MeterNumber::load_previous_value(uint32_t index, uint32_t max_age_s) {
  this->index_ = index;
  this->max_age_s_ = max_age_s;
  char key[16];
  snprintf(key, sizeof(key), "pv%" PRIu32, index);
  std::vector<uint8_t> data;
  if (nvs_read_blob(key, data) && data.size() == sizeof(SavedValue)) {
    SavedValue saved;
    memcpy(&saved, data.data(), sizeof(saved));
    this->evaluator_.set_previous_value(saved.value, (time_t) saved.timestamp);
    this->time_this_boot_ = false;  // an uptime based timestamp would be from an earlier boot
    ESP_LOGI(TAG, "'%s': restored previous value %.5f", this->name_.c_str(), saved.value);
  }
}

/// Timestamps taken while the clock was not set are uptime seconds. Once the clock is valid they are
/// converted to real time: exactly when taken in this boot, else (earlier boot, unknown age) the boot
/// time is used, a lower bound for the age, instead of discarding the value.
void MeterNumber::fix_uptime_timestamp_() {
  if (!clock_valid() || !this->evaluator_.has_previous_value())
    return;
  const time_t t = this->evaluator_.get_previous_value_time();
  if (t >= VALID_EPOCH)
    return;
  const time_t boot = ::time(nullptr) - (time_t) (millis() / 1000);
  const time_t fixed = this->time_this_boot_ ? boot + t : boot;
  this->evaluator_.set_previous_value(this->evaluator_.get_previous_value(), fixed);
  this->time_this_boot_ = false;
  this->save_previous_value_();
}

void MeterNumber::save_previous_value_() {
  char key[16];
  snprintf(key, sizeof(key), "pv%" PRIu32, this->index_);
  SavedValue saved{this->evaluator_.get_previous_value(), (int64_t) this->evaluator_.get_previous_value_time()};
  nvs_handle_t handle;
  esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
  if (err == ESP_OK) {
    err = nvs_set_blob(handle, key, &saved, sizeof(saved));
    if (err == ESP_OK)
      err = nvs_commit(handle);
    nvs_close(handle);
  }
  if (err != ESP_OK)
    ESP_LOGE(TAG, "'%s': storing the previous value failed: %s", this->name_.c_str(), esp_err_to_name(err));
}

void MeterNumber::set_previous_value(double value, time_t now) {
  if (!clock_valid())
    now = now_seconds();
  this->evaluator_.set_previous_value(value, now);
  this->time_this_boot_ = !clock_valid();
  this->age_checked_ = true;
  this->save_previous_value_();
  ESP_LOGI(TAG, "'%s': previous value set to %.5f", this->name_.c_str(), value);
}

void MeterNumber::process(ModelType digit_type, ModelType analog_type, time_t now) {
  this->fix_uptime_timestamp_();
  if (!this->age_checked_ && clock_valid() && this->evaluator_.has_previous_value()) {
    this->age_checked_ = true;
    double age = difftime(now, this->evaluator_.get_previous_value_time());
    if (this->max_age_s_ > 0 && (age < 0 || age > this->max_age_s_)) {
      ESP_LOGW(TAG, "'%s': previous value is too old (%.0f s), ignoring it", this->name_.c_str(), age);
      this->evaluator_.clear_previous_value();
    }
  }

  std::vector<RoiResult> digits, analogs;
  for (auto &roi : this->digits_)
    digits.push_back(roi->result);
  for (auto &roi : this->analogs_)
    analogs.push_back(roi->result);

  double old_pre = this->evaluator_.get_previous_value();
  bool old_valid = this->evaluator_.has_previous_value();
  this->last_ = this->evaluator_.evaluate(digit_type, digits, analog_type, analogs, now);
  this->has_result_ = true;
  if (this->last_.valid)
    this->time_this_boot_ = !clock_valid();
  const NumberResult &res = this->last_;

  ESP_LOGI(TAG, "'%s': raw %s, value %s, %s", this->name_.c_str(), res.raw.c_str(),
           res.value_str.empty() ? "-" : res.value_str.c_str(), res.error.c_str());

  if (res.valid) {
    if (!old_valid || old_pre != res.value)
      this->save_previous_value_();
#ifdef USE_SENSOR
    if (this->value_sensor_ != nullptr) {
      if (!this->decimals_checked_) {
        this->decimals_checked_ = true;
        this->decimals_from_yaml_ = this->value_sensor_->has_accuracy_decimals();
      }
      // follows decimal_shift changes from the web interface without a restart
      if (!this->decimals_from_yaml_)
        this->value_sensor_->set_accuracy_decimals(res.decimals < 0 ? 0 : res.decimals);
      this->value_sensor_->publish_state(res.value);
    }
    if (this->rate_sensor_ != nullptr && res.rate_valid)
      this->rate_sensor_->publish_state(res.rate);
    if (this->change_sensor_ != nullptr)
      this->change_sensor_->publish_state(res.change);
#endif
  }
#ifdef USE_TEXT_SENSOR
  if (this->raw_sensor_ != nullptr)
    this->raw_sensor_->publish_state(res.raw);
  if (this->error_sensor_ != nullptr)
    this->error_sensor_->publish_state(res.error);
#endif
}

void MeterNumber::publish_error(const std::string &error) {
  this->last_ = NumberResult();
  this->last_.error = error;
  this->has_result_ = true;
#ifdef USE_TEXT_SENSOR
  if (this->error_sensor_ != nullptr)
    this->error_sensor_->publish_state(error);
#endif
}

// ---------------------------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------------------------

/// Parsed form of the configuration JSON (see README.md for the format).
struct ParsedConfig {
  struct RoiDef {
    int x, y, w, h;
    bool ccw;
  };
  struct NumberDef {
    std::string name;
    std::vector<RoiDef> digits, analogs;
    NumberConfig cfg;
  };
  float rotation{0};
  bool flip{false};
  bool antialiasing{false};
  AlignmentAlgorithm algo{AlignmentAlgorithm::DEFAULT};
  int search_x{20};
  int search_y{20};
  uint32_t max_age_s{12 * 3600};
  uint32_t interval_s{0};  ///< reading interval, 0: update_interval from the YAML
  std::vector<NumberDef> numbers;
  CameraSettings camera;
};

/// "camera" object of the configuration: only the keys present are applied, each clamped to its range.
static void parse_camera(JsonObjectConst c, CameraSettings &out) {
  if (c.isNull())
    return;
  auto get = [&](const char *key, int &dst, int lo, int hi) {
    JsonVariantConst v = c[key];
    if (v.is<bool>())
      dst = v.as<bool>() ? 1 : 0;
    else if (v.is<int>())
      dst = std::max(lo, std::min(hi, v.as<int>()));
  };
  get("brightness", out.brightness, -2, 2);
  get("contrast", out.contrast, -2, 2);
  get("saturation", out.saturation, -2, 2);
  get("sharpness", out.sharpness, -2, 2);
  get("special_effect", out.special_effect, 0, 6);
  get("hmirror", out.hmirror, 0, 1);
  get("vflip", out.vflip, 0, 1);
  get("aec", out.aec, 0, 1);
  get("aec2", out.aec2, 0, 1);
  get("ae_level", out.ae_level, -2, 2);
  get("aec_value", out.aec_value, 0, 1200);
  get("agc", out.agc, 0, 1);
  get("agc_gain", out.agc_gain, 0, 30);
  get("gain_ceiling", out.gain_ceiling, 0, 6);
  get("wb_mode", out.wb_mode, 0, 4);
  get("jpeg_quality", out.jpeg_quality, 6, 63);
  get("awb", out.awb, 0, 1);
  get("awb_gain", out.awb_gain, 0, 1);
  get("bpc", out.bpc, 0, 1);
  get("wpc", out.wpc, 0, 1);
  get("raw_gma", out.raw_gma, 0, 1);
  get("lenc", out.lenc, 0, 1);
  get("dcw", out.dcw, 0, 1);
  get("denoise", out.denoise, 0, 8);
  get("capture_delay", out.capture_delay, 0, 10000);
  get("flash", out.flash, 0, 100);
}

static AlignmentAlgorithm parse_algo(const std::string &s) {
  if (s == "high_accuracy")
    return AlignmentAlgorithm::HIGH_ACCURACY;
  if (s == "fast")
    return AlignmentAlgorithm::FAST;
  if (s == "off")
    return AlignmentAlgorithm::OFF;
  return AlignmentAlgorithm::DEFAULT;
}

static const char *algo_to_string(AlignmentAlgorithm a) {
  switch (a) {
    case AlignmentAlgorithm::HIGH_ACCURACY:
      return "high_accuracy";
    case AlignmentAlgorithm::FAST:
      return "fast";
    case AlignmentAlgorithm::OFF:
      return "off";
    default:
      return "default";
  }
}

static bool parse_rois(JsonArrayConst arr, std::vector<ParsedConfig::RoiDef> &out, std::string *error) {
  for (JsonObjectConst r : arr) {
    ParsedConfig::RoiDef d{r["x"] | 0, r["y"] | 0, r["w"] | 0, r["h"] | 0, r["ccw"] | false};
    if (d.w <= 0 || d.h <= 0 || d.x < 0 || d.y < 0 || d.w > 1024 || d.h > 1024) {
      *error = "invalid ROI geometry";
      return false;
    }
    out.push_back(d);
  }
  return true;
}

static bool parse_config(const std::string &json, ParsedConfig &cfg, std::string *error) {
  JsonDocument doc = json::parse_json(json);
  if (doc.isNull() || !doc.is<JsonObject>()) {
    *error = "invalid JSON";
    return false;
  }
  JsonObjectConst root = doc.as<JsonObjectConst>();
  cfg.rotation = root["rotation"] | 0.0f;
  cfg.flip = root["flip"] | false;
  cfg.antialiasing = root["antialiasing"] | false;
  cfg.max_age_s = (uint32_t) ((root["previous_value_max_age"] | 720) * 60);
  {
    const long interval = root["interval_s"] | 0L;
    cfg.interval_s = interval <= 0 ? 0 : (uint32_t) std::max(30L, std::min(86400L, interval));  // 30 s .. 24 h
  }
  JsonObjectConst align = root["alignment"];
  cfg.algo = parse_algo(align["algorithm"] | "default");
  // 0 or less would search the whole image (tens of seconds per marker)
  cfg.search_x = std::max(1, std::min(200, align["search_x"] | 20));
  cfg.search_y = std::max(1, std::min(200, align["search_y"] | 20));

  for (JsonObjectConst n : root["numbers"].as<JsonArrayConst>()) {
    ParsedConfig::NumberDef def;
    def.name = n["name"] | "";
    if (!parse_rois(n["digits"].as<JsonArrayConst>(), def.digits, error) ||
        !parse_rois(n["analogs"].as<JsonArrayConst>(), def.analogs, error))
      return false;
    NumberConfig &c = def.cfg;
    c.decimal_shift = n["decimal_shift"] | 0;
    c.analog_to_digit_transition_start = n["analog_to_digit_transition_start"] | 9.2f;
    c.continuous_last_digit = n["continuous_last_digit"] | false;
    c.change_rate_threshold = n["change_rate_threshold"] | 2;
    c.use_previous_value = n["use_previous_value"] | true;
    c.allow_negative_rates = n["allow_negative_rates"] | false;
    c.use_max_rate = n["use_max_rate"] | false;
    c.max_rate = n["max_rate"] | 0.1;
    c.max_rate_type =
        strcmp(n["max_rate_type"] | "absolute", "rate") == 0 ? RateType::RATE_CHANGE : RateType::ABSOLUTE_CHANGE;
    c.extended_resolution = n["extended_resolution"] | false;
    c.ignore_leading_nan = n["ignore_leading_nan"] | false;
    c.check_digit_increase_consistency = n["check_digit_increase_consistency"] | false;
    cfg.numbers.push_back(std::move(def));
  }
  parse_camera(root["camera"], cfg.camera);
  return true;
}

bool AiOnTheEdge::apply_config_(const std::string &json, std::string *error) {
  ParsedConfig cfg;
  if (!parse_config(json, cfg, error))
    return false;

  this->rotation_ = cfg.rotation;
  this->flip_ = cfg.flip;
  this->antialiasing_ = cfg.antialiasing;
  this->align_algo_ = cfg.algo;
  this->search_x_ = cfg.search_x;
  this->search_y_ = cfg.search_y;
  this->max_age_s_ = cfg.max_age_s;
  this->apply_interval_(cfg.interval_s);
  this->camera_settings_ = cfg.camera;
  this->camera_settings_dirty_ = true;  // applied by loop(), the camera driver is not thread safe
  for (auto &m : this->markers_) {
    m.fast_x = m.fast_y = -1;
  }

  for (auto *number : this->numbers_) {
    number->digits().clear();
    number->analogs().clear();
    for (auto &def : cfg.numbers) {
      if (def.name != number->get_name())
        continue;
      auto add = [](std::vector<std::unique_ptr<Roi>> &list, const ParsedConfig::RoiDef &d) {
        auto roi = std::make_unique<Roi>();
        roi->x = d.x;
        roi->y = d.y;
        roi->width = d.w;
        roi->height = d.h;
        roi->ccw = d.ccw;
        list.push_back(std::move(roi));
      };
      for (auto &d : def.digits)
        add(number->digits(), d);
      for (auto &d : def.analogs)
        add(number->analogs(), d);
      number->evaluator().config = def.cfg;
    }
  }
  {
    Lock lock(this->data_mutex_);  // read by GET /config
    this->config_json_ = json;
  }
  return true;
}

bool AiOnTheEdge::load_config_() {
  std::vector<uint8_t> data;
  if (nvs_read_blob("config", data)) {
    std::string json(data.begin(), data.end());
    std::string error;
    if (this->apply_config_(json, &error))
      return true;
    ESP_LOGE(TAG, "Stored configuration is invalid (%s), using defaults", error.c_str());
  }
  if (this->default_config_ != nullptr) {
    std::string error;
    if (this->apply_config_(this->default_config_, &error)) {
      ESP_LOGI(TAG, "Using the default configuration from YAML");
      return false;
    }
    ESP_LOGE(TAG, "default_config is invalid: %s", error.c_str());
  }
  // Default: a number entry for every meter, without ROIs
  std::string json = R"({"rotation":0,"alignment":{"algorithm":"default","search_x":20,"search_y":20},"numbers":[)";
  for (size_t i = 0; i < this->numbers_.size(); i++) {
    if (i > 0)
      json += ",";
    json += "{\"name\":\"" + this->numbers_[i]->get_name() + "\",\"digits\":[],\"analogs\":[]}";
  }
  json += "]}";
  std::string error;
  this->apply_config_(json, &error);
  return false;
}

bool AiOnTheEdge::load_marker_(int index) {
  char key[16];
  snprintf(key, sizeof(key), "marker%d", index);
  std::vector<uint8_t> data;
  std::string error;
  if (nvs_read_blob(key, data))
    return this->set_marker_(index, data.data(), data.size(), &error);
  if (this->default_marker_[index] != nullptr) {
    ESP_LOGI(TAG, "Using default marker %d from YAML", index);
    return this->set_marker_(index, this->default_marker_[index], this->default_marker_len_[index], &error);
  }
  return false;
}

bool AiOnTheEdge::set_marker_(int index, const uint8_t *body, size_t len, std::string *error) {
  if (len < sizeof(MarkerHeader)) {
    *error = "marker data too short";
    return false;
  }
  MarkerHeader hdr;
  memcpy(&hdr, body, sizeof(hdr));
  if (hdr.width == 0 || hdr.height == 0 || hdr.width > MAX_MARKER_SIZE || hdr.height > MAX_MARKER_SIZE) {
    *error = "marker size must be between 1 and 128 pixels";
    return false;
  }
  if (len != sizeof(hdr) + (size_t) hdr.width * hdr.height * 3) {
    *error = "marker data has the wrong size";
    return false;
  }
  Lock lock(this->data_mutex_);  // read by GET /marker
  ReferenceMarker &m = this->markers_[index];
  if (!m.image.allocate(hdr.width, hdr.height)) {
    *error = "out of memory";
    return false;
  }
  memcpy(m.image.data(), body + sizeof(hdr), (size_t) hdr.width * hdr.height * 3);
  m.target_x = hdr.x;
  m.target_y = hdr.y;
  m.fast_x = m.fast_y = -1;
  return true;
}

// ---------------------------------------------------------------------------------------------
// Camera settings (expert mode)
// ---------------------------------------------------------------------------------------------

bool AiOnTheEdge::camera_settings_supported_() const {
#ifdef AIOTE_ESP32_CAMERA
  return this->esp32_camera_ != nullptr && esp_camera_sensor_get() != nullptr;
#else
  return false;
#endif
}

void AiOnTheEdge::apply_camera_settings_() {
  const CameraSettings &c = this->camera_settings_;
  constexpr int U = CameraSettings::UNSET;
  if (c.flash != U)
    this->flash_brightness_ = c.flash / 100.0f;
#ifdef AIOTE_ESP32_CAMERA
  auto *cam = this->esp32_camera_;
  if (cam == nullptr)
    return;
  if (c.brightness != U)
    cam->set_brightness(c.brightness);
  if (c.contrast != U)
    cam->set_contrast(c.contrast);
  if (c.saturation != U)
    cam->set_saturation(c.saturation);
  if (c.special_effect != U)
    cam->set_special_effect((esp32_camera::ESP32SpecialEffect) c.special_effect);
  if (c.hmirror != U)
    cam->set_horizontal_mirror(c.hmirror);
  if (c.vflip != U)
    cam->set_vertical_flip(c.vflip);
  if (c.aec != U)
    cam->set_aec_mode(c.aec ? esp32_camera::ESP32_GC_MODE_AUTO : esp32_camera::ESP32_GC_MODE_MANU);
  if (c.aec2 != U)
    cam->set_aec2(c.aec2);
  if (c.ae_level != U)
    cam->set_ae_level(c.ae_level);
  if (c.aec_value != U)
    cam->set_aec_value(c.aec_value);
  if (c.agc != U)
    cam->set_agc_mode(c.agc ? esp32_camera::ESP32_GC_MODE_AUTO : esp32_camera::ESP32_GC_MODE_MANU);
  if (c.agc_gain != U)
    cam->set_agc_value(c.agc_gain);
  if (c.gain_ceiling != U)
    cam->set_agc_gain_ceiling((esp32_camera::ESP32AgcGainCeiling) c.gain_ceiling);
  if (c.wb_mode != U)
    cam->set_wb_mode((esp32_camera::ESP32WhiteBalanceMode) c.wb_mode);
  if (c.jpeg_quality != U)
    cam->set_jpeg_quality(c.jpeg_quality);
  if (c.capture_delay != U)
    cam->set_capture_delay(c.capture_delay);
  cam->update_camera_parameters();

  // Registers esp32_camera has no setter for; a sensor that does not support one returns an error
  sensor_t *s = esp_camera_sensor_get();
  if (s == nullptr)
    return;
  auto set = [s](int v, int (*fn)(sensor_t *, int)) {
    if (v != U && fn != nullptr)
      fn(s, v);
  };
  set(c.awb, s->set_whitebal);
  set(c.awb_gain, s->set_awb_gain);
  set(c.bpc, s->set_bpc);
  set(c.wpc, s->set_wpc);
  set(c.raw_gma, s->set_raw_gma);
  set(c.lenc, s->set_lenc);
  set(c.dcw, s->set_dcw);
  set(c.denoise, s->set_denoise);
  set(c.sharpness, s->set_sharpness);
  ESP_LOGD(TAG, "Camera settings applied");
#endif
}

// ---------------------------------------------------------------------------------------------
// Component
// ---------------------------------------------------------------------------------------------

MeterNumber *AiOnTheEdge::get_number(const std::string &name) {
  for (auto *n : this->numbers_) {
    if (n->get_name() == name)
      return n;
  }
  ESP_LOGW(TAG, "Unknown meter '%s'", name.c_str());
  return nullptr;
}

void AiOnTheEdge::setup() {
  this->loop_task_ = xTaskGetCurrentTaskHandle();
  this->yaml_interval_ms_ = this->get_update_interval();
  {
    bool problem;
    this->reset_reason_ = reset_reason_name(esp_reset_reason(), &problem);
    if (problem)
      ESP_LOGW(TAG, "Last restart: %s", this->reset_reason_);
    else
      ESP_LOGI(TAG, "Last restart: %s", this->reset_reason_);
  }
  this->data_mutex_ = xSemaphoreCreateMutex();

  this->arena_ = (uint8_t *) heap_caps_aligned_alloc(16, this->arena_size_, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (this->arena_ == nullptr) {
    ESP_LOGE(TAG, "Could not allocate the tensor arena (%u bytes) - is PSRAM enabled?", (unsigned) this->arena_size_);
    this->mark_failed();
    return;
  }

  this->store_mutex_ = xSemaphoreCreateMutex();
  if (this->model_storage_ == ModelStorage::FLASH) {
    if (!this->store_.begin_flash("models"))
      ESP_LOGW(TAG, "Model upload not available: %s (see README, partition table)", this->store_.error().c_str());
  } else if (this->model_storage_ == ModelStorage::SD_CARD) {
    if (!this->store_.begin_sd_card())
      ESP_LOGW(TAG, "Model upload not available: %s", this->store_.error().c_str());
  }
  this->select_model_(0);
  this->select_model_(1);
  this->network_.setup();
  {
    std::vector<uint8_t> cpu;
    if (nvs_read_blob("cpu", cpu) && cpu.size() == 2) {
      std::string error;
      if (!this->set_cpu_mhz_(cpu[0] | (cpu[1] << 8), &error))
        ESP_LOGW(TAG, "CPU clock: %s", error.c_str());
    }
  }

  this->load_config_();
  this->load_marker_(0);
  this->load_marker_(1);
  for (uint32_t i = 0; i < this->numbers_.size(); i++)
    this->numbers_[i]->load_previous_value(i, this->max_age_s_);

  this->camera_->add_listener(this);
#if defined(AIOTE_ESP32_CAMERA) && defined(AIOTE_FLASH_LIGHT)
  // The capture callback of esp32_camera runs the flash: on, capture_delay, picture, off
  if (this->esp32_camera_ != nullptr && this->flash_light_ != nullptr) {
    this->esp32_camera_->add_on_capture_callback([this](bool start) {
      // LED and WiFi transmit bursts together are the current peak that trips the brownout detector
      if (this->flash_brightness_ > 0)
        this->limit_tx_power_(start);
      auto call = start && this->flash_brightness_ > 0 ? this->flash_light_->turn_on() : this->flash_light_->turn_off();
      if (start && this->flash_brightness_ > 0)
        call.set_brightness(this->flash_brightness_);
      call.set_transition_length(0);
      call.perform();
    });
  }
#endif

  // Run the image processing in its own task on core 1 (core 0: WiFi), at the priority of the main loop:
  // both get their share of the core (the pipeline yields between steps). At the idle priority it got
  // only the time the main loop and the idle task left.
  const BaseType_t core = portNUM_PROCESSORS > 1 ? 1 : 0;
  if (xTaskCreatePinnedToCore(processing_task_, "ai_on_the_edge", 16384, this, 1, &this->task_,
                              core) != pdPASS) {
    ESP_LOGE(TAG, "Could not create the processing task");
    this->mark_failed();
    return;
  }

  this->update_status_json_();
  if (this->version_sensor_ != nullptr)
    this->version_sensor_->publish_state(firmware_version());
#ifdef USE_WIFI
  const bool own_handler = this->wifi_setup_ == nullptr;
#else
  const bool own_handler = true;
#endif
  if (own_handler) {
    this->web_base_->init();
    this->web_base_->add_handler(this);
  }
  this->web_ready_ = true;
}

std::string AiOnTheEdge::firmware_version() {
#ifdef ESPHOME_PROJECT_VERSION
  std::string v = ESPHOME_PROJECT_VERSION;
#else
  std::string v = "dev";
#endif
#ifdef AIOTE_GIT_HASH
  if (v.find('+') == std::string::npos)  // release builds already carry the commit
    v += "+" AIOTE_GIT_HASH;
#endif
  return v;
}

void AiOnTheEdge::dump_config() {
  ESP_LOGCONFIG(TAG,
                "AI-on-the-edge:\n"
                "  Tensor arena: %u bytes\n"
                "  Digit model: %s\n"
                "  Analog model: %s\n"
                "  Model upload: %s\n"
                "  Meters: %u\n"
                "  Version: %s\n"
                "  Web interface: http://<device>%s",
                (unsigned) this->arena_size_, this->digit_model_ ? "yes" : "no", this->analog_model_ ? "yes" : "no",
                this->store_.medium_name(), (unsigned) this->numbers_.size(), firmware_version().c_str(), URL_PREFIX);
  LOG_UPDATE_INTERVAL(this);
}

void AiOnTheEdge::update() {
  if (this->is_failed())
    return;
  if (this->live_active_()) {
    ESP_LOGD(TAG, "Live view, reading paused");
    return;
  }
  FlowState idle = FlowState::IDLE;
  if (!this->state_.compare_exchange_strong(idle, FlowState::WAITING_FOR_IMAGE)) {
    if (idle == FlowState::UPDATING_MODEL) {
      ESP_LOGW(TAG, "A model is being uploaded, skipping the reading");
    } else if (idle == FlowState::PROCESSING) {
      // the task cannot be interrupted safely; make a hang visible at least
      ESP_LOGW(TAG, "Previous reading still in progress (processing for %" PRIu32 " s, %s), skipping",
               (millis() - this->start_time_) / 1000, this->status_.load());
    } else {
      ESP_LOGW(TAG, "Previous reading still in progress, skipping");
    }
    return;
  }
  ESP_LOGD(TAG, "Requesting image");
  this->request_time_ = millis();
  this->set_status_("taking picture");
  // The web requester uses the capture delay (flash light) of esp32_camera, the idle requester does not.
  this->camera_->request_image(camera::WEB_REQUESTER);
}

// Copies a JPEG into dst (PSRAM); caller holds data_mutex_
bool AiOnTheEdge::store_jpeg_(SharedJpeg &dst, const uint8_t *data, size_t len) {
  // A buffer still referenced by a web request that is sending it is left alone: take a new one
  if (dst.data == nullptr || dst.capacity < len || dst.data.use_count() > 1) {
    dst.data.reset();
    const size_t cap = len + 16 * 1024;
    auto *buf = (uint8_t *) heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    dst.data = std::shared_ptr<uint8_t>(buf, [](uint8_t *p) { heap_caps_free(p); });
    dst.capacity = buf != nullptr ? cap : 0;
    dst.len = 0;
  }
  if (dst.data == nullptr)
    return false;
  memcpy(dst.data.get(), data, len);
  dst.len = len;
  return true;
}

void AiOnTheEdge::on_camera_image(const std::shared_ptr<camera::CameraImage> &image) {
  if (this->live_on_ && image->was_requested_by(camera::IDLE)) {
    Lock lock(this->data_mutex_);
    this->store_jpeg_(this->live_jpeg_, image->get_data_buffer(), image->get_data_length());
    this->live_pending_ = false;
    return;
  }
  if (this->state_.load() != FlowState::WAITING_FOR_IMAGE || !image->was_requested_by(camera::WEB_REQUESTER))
    return;
  {
    Lock lock(this->data_mutex_);
    if (!this->store_jpeg_(this->raw_jpeg_, image->get_data_buffer(), image->get_data_length())) {
      this->error_ = "out of memory";
      this->state_ = FlowState::FAILED;
      return;
    }
  }
  this->start_time_ = millis();
  this->times_ = StageTimes();
  this->times_.wait = this->start_time_ - this->request_time_;
  this->state_ = FlowState::PROCESSING;
  xTaskNotifyGive(this->task_);
}

// Live view in the main loop: flash on while it runs, one frame requested after the other
void AiOnTheEdge::live_loop_() {
  const bool want = (int32_t) (this->live_until_.load() - millis()) > 0;
  if (want != this->live_on_) {
    if (want && this->state_.load() != FlowState::IDLE)
      return;  // starts after the running reading
    this->live_on_ = want;
    this->live_pending_ = false;
    ESP_LOGI(TAG, want ? "Live view on, readings paused" : "Live view off");
#ifdef AIOTE_ESP32_CAMERA
    // low resolution for a high frame rate; the reading resolution comes back afterwards
    if (this->camera_settings_supported_()) {
      sensor_t *s = esp_camera_sensor_get();
      if (want) {
        this->live_framesize_ = s->status.framesize;
        s->set_framesize(s, FRAMESIZE_QVGA);
      } else if (this->live_framesize_ >= 0) {
        s->set_framesize(s, (framesize_t) this->live_framesize_);
        this->live_framesize_ = -1;
      }
    }
#endif
    if (!want) {
      this->live_flash_ = 0;
      Lock lock(this->data_mutex_);
      this->live_jpeg_ = SharedJpeg();  // released once no request sends it any more
    }
    this->status_dirty_ = true;
  }
#ifdef AIOTE_FLASH_LIGHT
  // flash in the live view: brightness set in the web interface
  const uint8_t flash = this->live_on_ ? this->live_flash_.load() : 0;
  if (flash != this->live_flash_on_ && this->flash_light_ != nullptr) {
    if ((flash != 0) != (this->live_flash_on_ != 0))
      this->limit_tx_power_(flash != 0);
    this->live_flash_on_ = flash;
    this->status_dirty_ = true;
    auto call = flash ? this->flash_light_->turn_on() : this->flash_light_->turn_off();
    if (flash)
      call.set_brightness(flash / 100.0f);
    call.set_transition_length(0);
    call.perform();
  }
#endif
  if (this->live_on_ && (!this->live_pending_ || millis() - this->live_request_time_ > 3000)) {
    this->live_pending_ = true;
    this->live_request_time_ = millis();
    this->camera_->request_image(camera::IDLE);  // the idle requester skips the capture delay
  }
}

void AiOnTheEdge::loop() {
  this->network_.loop();
  this->live_loop_();
  if (this->restart_pending_.exchange(false)) {
    ESP_LOGI(TAG, "Restart requested in the web interface");
    this->set_timeout(500, []() { App.safe_reboot(); });
  }
#ifdef AIOTE_API_KEY
  // Encryption key for Home Assistant from the web interface (stored by the API server in flash)
  if (this->has_pending_api_key_) {
    std::array<uint8_t, 32> psk;
    {
      Lock lock(this->data_mutex_);
      psk = this->pending_api_key_;
      this->pending_api_key_.fill(0);
      this->has_pending_api_key_ = false;
    }
    if (noise::NoiseContext::is_all_zeros(psk)) {
      api::global_api_server->clear_noise_psk(true);
    } else {
      api::global_api_server->save_noise_psk(psk, true);
    }
    psk.fill(0);
  }
#endif
  FlowState state = this->state_.load();

  // a finished upload (or deleted model) is taken into use here, where no reading can run
  if (state == FlowState::UPDATING_MODEL) {
    bool done = false;
    if (this->select_pending_.load() != 0 && xSemaphoreTake(this->store_mutex_, 0) == pdTRUE) {
      const uint8_t pending = this->select_pending_.exchange(0);
      for (int slot = 0; slot < 2; slot++) {
        if (pending & (1 << slot))
          this->select_model_(slot);
      }
      done = this->upload_slot_ < 0;
      xSemaphoreGive(this->store_mutex_);
    } else if (millis() - this->upload_last_.load() > 30000 && xSemaphoreTake(this->store_mutex_, 0) == pdTRUE) {
      // the connection broke off: the web server then never calls handleRequest
      if (this->upload_slot_ >= 0) {
        ESP_LOGW(TAG, "Model upload timed out");
        this->store_.write_abort();
        this->select_model_(this->upload_slot_);
        this->upload_slot_ = -1;
      }
      done = true;
      xSemaphoreGive(this->store_mutex_);
    }
    if (done) {
      FlowState updating = FlowState::UPDATING_MODEL;
      this->state_.compare_exchange_strong(updating, FlowState::IDLE);
      this->set_status_("idle");
      this->status_dirty_ = true;
    }
  }
  if (this->status_dirty_.exchange(false))
    this->update_status_json_();

  if (state == FlowState::WAITING_FOR_IMAGE && millis() - this->request_time_ > this->image_timeout_) {
    this->error_ = "no image from the camera";
    this->state_ = FlowState::FAILED;
    state = FlowState::FAILED;
  }
  if (state == FlowState::DONE || state == FlowState::FAILED)
    this->finish_round_();

  if (this->camera_settings_dirty_ && this->state_.load() == FlowState::IDLE) {
    // the sensor exists only after the setup of the camera, which may come after ours
    bool esp32_cam = false;
#ifdef AIOTE_ESP32_CAMERA
    esp32_cam = this->esp32_camera_ != nullptr;
#endif
    if (!esp32_cam || this->camera_settings_supported_()) {
      this->camera_settings_dirty_ = false;
      this->apply_camera_settings_();
    }
  }

  // Changes from the web interface are applied while no reading is in progress. They are taken
  // over under the lock (never waiting for it), then applied and stored without holding it.
  if (this->state_.load() == FlowState::IDLE && xSemaphoreTake(this->data_mutex_, 0) == pdTRUE) {
    std::string config;
    uint32_t config_seq = 0;
    const bool has_config = this->has_pending_config_;
    if (has_config) {
      config = this->pending_config_;  // stays pending (served by GET /config) until applied
      config_seq = this->pending_config_seq_;
    }
    PsramBytes markers[2];
    for (int i = 0; i < 2; i++)
      markers[i].swap(this->pending_marker_[i]);
    std::vector<std::pair<std::string, double>> prevalues;
    prevalues.swap(this->pending_prevalues_);
    const bool trigger = this->pending_trigger_;
    this->pending_trigger_ = false;
    std::string network;
    if (this->has_pending_network_) {
      network.swap(this->pending_network_);
      this->has_pending_network_ = false;
    }
    xSemaphoreGive(this->data_mutex_);

    if (!network.empty()) {
      NetworkSettings settings;
      std::string error;
      if (this->network_.parse(network, settings, &error)) {
        Lock lock(this->data_mutex_);  // read by GET /device
        this->network_.set(settings, network);
        ESP_LOGI(TAG, "Network settings stored");
      } else {
        ESP_LOGE(TAG, "Network settings rejected: %s", error.c_str());
      }
    }

    bool changed = false;
    if (has_config) {
      std::string error;
      if (this->apply_config_(config, &error)) {
        this->store_blob_("config", config.data(), config.size());
        ESP_LOGI(TAG, "New configuration stored");
      } else {
        ESP_LOGE(TAG, "Configuration rejected: %s", error.c_str());
      }
      Lock lock(this->data_mutex_);
      if (this->pending_config_seq_ == config_seq) {  // no newer one arrived meanwhile
        this->has_pending_config_ = false;
        this->pending_config_.clear();
      }
      changed = true;
    }
    for (int i = 0; i < 2; i++) {
      if (markers[i].empty())
        continue;
      std::string error;
      if (this->set_marker_(i, markers[i].data(), markers[i].size(), &error)) {
        char key[16];
        snprintf(key, sizeof(key), "marker%d", i);
        this->store_blob_(key, markers[i].data(), markers[i].size());
        ESP_LOGI(TAG, "Alignment marker %d stored", i);
      } else {
        ESP_LOGE(TAG, "Marker %d rejected: %s", i, error.c_str());
      }
      changed = true;
    }
    for (auto &pv : prevalues) {
      if (auto *n = this->get_number(pv.first))
        n->set_previous_value(pv.second, ::time(nullptr));
      changed = true;
    }
    if (changed)
      this->update_status_json_();
    if (trigger)
      this->update();
  }

  const char *status = this->status_.load();
  if (status != this->published_status_) {
    this->published_status_ = status;
#ifdef USE_TEXT_SENSOR
    if (this->status_sensor_ != nullptr)
      this->status_sensor_->publish_state(status);
#endif
    this->update_status_json_();
  }
}

static const char *reset_reason_name(esp_reset_reason_t r, bool *problem) {
  *problem = true;
  switch (r) {
    case ESP_RST_BROWNOUT: return "brownout (supply voltage too low, e.g. flash LED, weak USB supply)";
    case ESP_RST_PANIC: return "crash (exception or stack overflow, see the serial log)";
    case ESP_RST_INT_WDT: return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "task watchdog";
    case ESP_RST_WDT: return "watchdog";
    default: break;
  }
  *problem = false;
  switch (r) {
    case ESP_RST_POWERON: return "power on";
    case ESP_RST_SW: return "restart";
    case ESP_RST_EXT: return "reset pin";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    default: return "unknown";
  }
}

// Free memory (now and lowest since boot) and the unused stack of the tasks that run our code:
// shows leaks (falling minimum) and stacks that are about to overflow.
void AiOnTheEdge::resources_json_(JsonObject out) {
  out["internal_free"] = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  out["internal_min"] = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
  out["internal_largest"] = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  out["psram_free"] = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  out["psram_min"] = heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);
  out["psram_largest"] = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
  JsonObject stack = out["stack_left"].to<JsonObject>();  // bytes never used
  if (this->task_ != nullptr)
    stack["processing"] = uxTaskGetStackHighWaterMark(this->task_);
  if (this->loop_task_ != nullptr)
    stack["loop"] = uxTaskGetStackHighWaterMark(this->loop_task_);
  TaskHandle_t httpd = xTaskGetHandle("httpd");
  if (httpd != nullptr)
    stack["web_server"] = uxTaskGetStackHighWaterMark(httpd);
  out["uptime_s"] = millis_64() / 1000;
  out["reset_reason"] = this->reset_reason_;
}

// Reading interval from the web interface (0: the update_interval of the YAML)
void AiOnTheEdge::apply_interval_(uint32_t interval_s) {
  const uint32_t ms = interval_s != 0 ? interval_s * 1000 : this->yaml_interval_ms_;
  if (ms == 0 || ms == this->get_update_interval())
    return;
  this->set_update_interval(ms);
  if (this->web_ready_) {  // during setup the poller is started afterwards with the new interval
    this->stop_poller();
    this->start_poller();
  }
  ESP_LOGI(TAG, "Reading every %u s", (unsigned) (ms / 1000));
}

void AiOnTheEdge::limit_tx_power_(bool limit) {
#ifdef USE_WIFI
  if (this->flash_tx_power_ <= 0)
    return;
  if (limit && !this->tx_power_lowered_) {
    int8_t cur;
    if (esp_wifi_get_max_tx_power(&cur) != ESP_OK)
      return;  // WiFi not started
    const int8_t low = (int8_t) (this->flash_tx_power_ * 4);  // unit 0.25 dBm
    if (cur <= low)
      return;
    if (esp_wifi_set_max_tx_power(low) == ESP_OK) {
      this->saved_tx_power_ = cur;
      this->tx_power_lowered_ = true;
    }
  } else if (!limit && this->tx_power_lowered_) {
    esp_wifi_set_max_tx_power(this->saved_tx_power_);
    this->tx_power_lowered_ = false;
  }
#endif
}

// The CPU clock is switched with the power management (fixed: min = max, no light sleep); 0 = default
bool AiOnTheEdge::set_cpu_mhz_(uint16_t mhz, std::string *error) {
  if (mhz != 0 && mhz != 80 && mhz != 160 && mhz != 240) {
    *error = "cpu_mhz: 0 (default), 80, 160 or 240";
    return false;
  }
#ifdef CONFIG_PM_ENABLE
  const int target = mhz != 0 ? mhz : CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
  esp_pm_config_t cfg{};
  cfg.max_freq_mhz = target;
  cfg.min_freq_mhz = target;
  cfg.light_sleep_enable = false;
  const esp_err_t err = esp_pm_configure(&cfg);
  if (err != ESP_OK) {
    *error = std::string("esp_pm_configure: ") + esp_err_to_name(err);
    return false;
  }
  this->cpu_mhz_ = mhz;
  ESP_LOGI(TAG, "CPU clock %d MHz", target);
  return true;
#else
  *error = "power management (CONFIG_PM_ENABLE) is not in the firmware";
  return false;
#endif
}

void AiOnTheEdge::performance_json_(JsonObject out) {
  out["cpu_mhz"] = esp_rom_get_cpu_ticks_per_us();
  out["cpu_setting"] = this->cpu_mhz_;
  out["cpu_default"] = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
#ifdef CONFIG_PM_ENABLE
  out["cpu_adjustable"] = true;
#else
  out["cpu_adjustable"] = false;
#endif
#ifdef CONFIG_SPIRAM_SPEED
  out["psram_mhz"] = CONFIG_SPIRAM_SPEED;
#endif
#ifdef CONFIG_ESPTOOLPY_FLASHFREQ
  out["flash_mhz"] = atoi(CONFIG_ESPTOOLPY_FLASHFREQ);
#endif
}

void AiOnTheEdge::log_resources_() {
  TaskHandle_t httpd = xTaskGetHandle("httpd");
  TaskHandle_t core0 = xTaskGetHandle("aiote_core0");
  ESP_LOGD(TAG, "Memory: internal %u kB free (min %u kB), PSRAM %u kB free (min %u kB); stack left: processing %u, core 0 worker %d, loop %u, web server %d bytes",
           (unsigned) (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
           (unsigned) (heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
           (unsigned) (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
           (unsigned) (heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM) / 1024),
           (unsigned) (this->task_ ? uxTaskGetStackHighWaterMark(this->task_) : 0),
           core0 ? (int) uxTaskGetStackHighWaterMark(core0) : -1,
           (unsigned) (this->loop_task_ ? uxTaskGetStackHighWaterMark(this->loop_task_) : 0),
           httpd ? (int) uxTaskGetStackHighWaterMark(httpd) : -1);
}

void AiOnTheEdge::finish_round_() {
  const bool ok = this->state_.load() == FlowState::DONE;
  this->rounds_++;
  this->log_resources_();
  if (ok) {
    const time_t now = now_seconds();
    ModelType dtype = this->digit_model_ ? this->digit_model_->type() : ModelType::NONE;
    ModelType atype = this->analog_model_ ? this->analog_model_->type() : ModelType::NONE;
    for (auto *number : this->numbers_)
      number->process(dtype, atype, now);
    this->set_status_("idle");
  } else {
    ESP_LOGE(TAG, "Reading failed: %s", this->error_.c_str());
    for (auto *number : this->numbers_)
      number->publish_error(this->error_);
    this->set_status_("error");
  }
#ifdef USE_SENSOR
  if (this->duration_sensor_ != nullptr && ok)
    this->duration_sensor_->publish_state(this->duration_ / 1000.0f);
#endif
  this->state_ = FlowState::IDLE;
  this->update_status_json_();
  this->value_callback_.call();
}

// ---------------------------------------------------------------------------------------------
// Processing task
// ---------------------------------------------------------------------------------------------

void AiOnTheEdge::processing_task_(void *arg) {
  auto *self = static_cast<AiOnTheEdge *>(arg);
  parallel_start();  // second core for the models and the rotation (worker on core 0, same priority)
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    if (self->state_.load() != FlowState::PROCESSING)
      continue;
    self->error_.clear();
    bool ok = self->run_pipeline_();
    self->duration_ = millis() - self->start_time_;
    const StageTimes &t = self->times_;
    ESP_LOGD(TAG,
             "Pipeline finished in %" PRIu32 " ms (decode %" PRIu32 ", rotate %" PRIu32 ", align %" PRIu32
             ", digits %" PRIu32 ", analogs %" PRIu32 ")",
             self->duration_, t.decode, t.rotate, t.align, t.digits, t.analogs);
    self->state_ = ok ? FlowState::DONE : FlowState::FAILED;
    // The result goes out now; the picture for the web interface follows (image_seq tells the page).
    // A new reading waits for it: its notification stays pending until this task takes it.
    if (self->encode_pending_) {
      self->encode_pending_ = false;
      const uint32_t start = millis();
      self->encode_debug_image_();
      self->times_.encode = millis() - start;
      self->image_seq_++;
      self->status_dirty_ = true;
    }
  }
}

bool AiOnTheEdge::decode_image_() {
  // Keep a reference instead of holding the lock during the decode: the buffer is not written while
  // it is referenced (see on_camera_image)
  std::shared_ptr<uint8_t> jpeg;
  size_t len;
  {
    Lock lock(this->data_mutex_);
    jpeg = this->raw_jpeg_.data;
    len = this->raw_jpeg_.len;
  }
  int w = 0, h = 0;
  if (jpeg == nullptr || !jpeg_dimensions(jpeg.get(), len, &w, &h)) {
    this->error_ = "invalid JPEG image";
    return false;
  }
  if (!this->image_.allocate(w, h)) {
    this->error_ = "out of memory for the image";
    return false;
  }
  if (!fmt2rgb888(jpeg.get(), len, PIXFORMAT_JPEG, this->image_.data())) {
    this->error_ = "JPEG decoding failed";
    return false;
  }
  // Note: fmt2rgb888 of esp32-camera 2.x returns R, G, B, as the models expect (verified in the QEMU
  // emulation: red pointers stay red). fmt2jpg on the other hand expects B, G, R (encode_debug_image_).
  return true;
}

bool AiOnTheEdge::run_pipeline_() {
  // times_ is written here and read by loop() only after the state changed to DONE/FAILED
  uint32_t t = millis();
  auto lap = [&t](uint32_t &dst) {
    const uint32_t now = millis();
    dst = now - t;
    t = now;
  };
  this->set_status_("decoding image");
  if (!this->decode_image_())
    return false;
  lap(this->times_.decode);
  vTaskDelay(1);

  const int w = this->image_.width(), h = this->image_.height();
  if (!this->tmp_.allocate(w, h)) {
    this->error_ = "out of memory for the work image";
    return false;
  }

  if (this->rotation_ != 0 || this->flip_) {
    this->set_status_("rotating image");
    rotate_image(this->image_, this->tmp_, this->rotation_, w / 2.0f, h / 2.0f, this->antialiasing_, this->flip_);
    vTaskDelay(1);
  }
  lap(this->times_.rotate);

  this->alignment_ = AlignmentResult();
  if (this->align_algo_ != AlignmentAlgorithm::OFF && this->markers_[0].image.valid() &&
      this->markers_[1].image.valid()) {
    this->set_status_("aligning image");
    this->alignment_ = align_image(this->image_, this->tmp_, this->markers_[0], this->markers_[1], this->search_x_,
                                   this->search_y_, this->align_algo_, this->antialiasing_);
    ESP_LOGD(TAG, "Alignment: dx %d, dy %d, angle %.2f", this->alignment_.dx, this->alignment_.dy,
             this->alignment_.angle);
    vTaskDelay(1);
  }
  lap(this->times_.align);

  // The picture for the web interface is encoded after the result (processing_task_)
  this->encode_pending_ = true;

  this->set_status_("reading digits");
  if (!this->run_model_(this->digit_model_.get(), true))
    return false;
  lap(this->times_.digits);
  this->set_status_("reading analog pointers");
  if (!this->run_model_(this->analog_model_.get(), false))
    return false;
  lap(this->times_.analogs);
  return true;
}

bool AiOnTheEdge::run_model_(CnnModel *model, bool digits) {
  if (model == nullptr)
    return true;
  bool any = false;
  for (auto *number : this->numbers_)
    any |= !(digits ? number->digits() : number->analogs()).empty();
  if (!any)
    return true;

  if (!model->load(this->arena_, this->arena_size_)) {
    this->error_ = digits ? "loading the digit model failed" : "loading the analog model failed";
    return false;
  }
  for (auto *number : this->numbers_) {
    for (auto &roi : (digits ? number->digits() : number->analogs())) {
      if (!roi->image.allocate(model->input_width(), model->input_height())) {
        model->unload();
        this->error_ = "out of memory for the ROI";
        return false;
      }
      if (!cut_and_resize(this->image_, roi->x, roi->y, roi->width, roi->height, roi->image)) {
        model->unload();
        this->error_ = "out of memory for resizing a ROI";
        return false;
      }
      roi->result = model->evaluate(roi->image, roi->ccw);
      vTaskDelay(1);
    }
  }
  model->unload();
  return true;
}

void AiOnTheEdge::encode_debug_image_() {
  // fmt2jpg expects BGR order: convert into the work buffer
  if (!this->tmp_.allocate(this->image_.width(), this->image_.height()))
    return;
  const uint8_t *src = this->image_.data();
  uint8_t *dst = this->tmp_.data();
  for (size_t i = 0; i < this->image_.size(); i += 3) {
    dst[i] = src[i + 2];
    dst[i + 1] = src[i + 1];
    dst[i + 2] = src[i];
  }
  uint8_t *out = nullptr;
  size_t out_len = 0;
  if (!fmt2jpg(dst, this->tmp_.size(), this->tmp_.width(), this->tmp_.height(), PIXFORMAT_RGB888,
               this->jpeg_quality_, &out, &out_len)) {
    ESP_LOGW(TAG, "Encoding the aligned image failed");
    return;
  }
  std::shared_ptr<uint8_t> jpeg(out, [](uint8_t *p) { free(p); });
  Lock lock(this->data_mutex_);
  this->aligned_jpeg_.data = std::move(jpeg);  // a request still sending the old one keeps it alive
  this->aligned_jpeg_.len = out_len;
  this->aligned_jpeg_.capacity = out_len;
}

// ---------------------------------------------------------------------------------------------
// Status
// ---------------------------------------------------------------------------------------------

void AiOnTheEdge::update_status_json_() {
  JsonDocument doc;
  doc["status"] = this->status_.load();
  doc["busy"] = this->state_.load() != FlowState::IDLE;
  doc["live"] = this->live_on_;
  doc["live_flash"] = this->live_flash_on_;
  doc["rounds"] = this->rounds_;
  doc["interval_s"] = this->get_update_interval() / 1000;
  doc["interval_default_s"] = this->yaml_interval_ms_ / 1000;
  doc["duration_ms"] = this->duration_;
  doc["image_seq"] = this->image_seq_.load();
  // error_ is owned by the processing task while a picture is processed
  doc["error"] = this->state_.load() == FlowState::PROCESSING ? std::string() : this->error_;
  doc["image_width"] = this->image_.width();
  doc["image_height"] = this->image_.height();
  JsonObject align = doc["alignment"].to<JsonObject>();
  align["dx"] = this->alignment_.dx;
  align["dy"] = this->alignment_.dy;
  align["angle"] = this->alignment_.angle;
  align["algorithm"] = algo_to_string(this->align_algo_);

  JsonArray markers = doc["markers"].to<JsonArray>();
  for (auto &m : this->markers_) {
    if (m.image.valid()) {
      JsonObject o = markers.add<JsonObject>();
      o["x"] = m.target_x;
      o["y"] = m.target_y;
      o["w"] = m.image.width();
      o["h"] = m.image.height();
      o["found_x"] = m.found_x;
      o["found_y"] = m.found_y;
      o["score"] = roundf(m.score * 100) / 100;  // match quality, 1: identical
    } else {
      markers.add(nullptr);
    }
  }

  // expert view: stage durations, memory, camera
  JsonObject times = doc["times"].to<JsonObject>();
  times["wait"] = this->times_.wait;
  times["decode"] = this->times_.decode;
  times["rotate"] = this->times_.rotate;
  times["align"] = this->times_.align;
  times["encode"] = this->times_.encode;
  times["digits"] = this->times_.digits;
  times["analogs"] = this->times_.analogs;
  this->resources_json_(doc["heap"].to<JsonObject>());
  JsonObject cam = doc["camera"].to<JsonObject>();
  cam["settings"] = this->camera_settings_supported_();
  bool flash = false;
#ifdef AIOTE_FLASH_LIGHT
  flash = this->flash_light_ != nullptr;
#endif
  cam["flash"] = flash;
  cam["flash_brightness"] = (int) lroundf(this->flash_brightness_ * 100);
#ifdef AIOTE_ESP32_CAMERA
  // current sensor values, shown for the settings that are not overridden
  if (sensor_t *s = this->camera_settings_supported_() ? esp_camera_sensor_get() : nullptr) {
    const camera_status_t &st = s->status;
    JsonObject o = cam["sensor"].to<JsonObject>();
    o["pid"] = s->id.PID;
    o["brightness"] = st.brightness;
    o["contrast"] = st.contrast;
    o["saturation"] = st.saturation;
    o["sharpness"] = st.sharpness;
    o["denoise"] = st.denoise;
    o["special_effect"] = st.special_effect;
    o["wb_mode"] = st.wb_mode;
    o["awb"] = st.awb;
    o["awb_gain"] = st.awb_gain;
    o["aec"] = st.aec;
    o["aec2"] = st.aec2;
    o["ae_level"] = st.ae_level;
    o["aec_value"] = st.aec_value;
    o["agc"] = st.agc;
    o["agc_gain"] = st.agc_gain;
    o["gain_ceiling"] = st.gainceiling;
    o["bpc"] = st.bpc;
    o["wpc"] = st.wpc;
    o["raw_gma"] = st.raw_gma;
    o["lenc"] = st.lenc;
    o["hmirror"] = st.hmirror;
    o["vflip"] = st.vflip;
    o["dcw"] = st.dcw;
    o["jpeg_quality"] = st.quality;
  }
#endif

  JsonObject models = doc["models"].to<JsonObject>();
  auto add_model = [&](const char *key, CnnModel *m) {
    if (m == nullptr)
      return;
    JsonObject o = models[key].to<JsonObject>();
    o["type"] = model_type_to_string(m->type());
    o["input_width"] = m->input_width();
    o["input_height"] = m->input_height();
    o["arena_used"] = m->arena_used();
    const int slot = m == this->digit_model_.get() ? 0 : 1;
    o["name"] = this->active_name_[slot];
    o["source"] = this->active_source_[slot] == 2 ? "uploaded" : "built-in";
  };
  add_model("digit", this->digit_model_.get());
  add_model("analog", this->analog_model_.get());
  this->network_.status_json(doc["network"].to<JsonObject>());
  doc["time_valid"] = clock_valid();

  JsonArray numbers = doc["numbers"].to<JsonArray>();
  for (auto *n : this->numbers_) {
    JsonObject o = numbers.add<JsonObject>();
    o["name"] = n->get_name();
    if (n->evaluator().has_previous_value())
      o["previous_value"] = n->evaluator().get_previous_value();
    if (n->has_result()) {
      const NumberResult &r = n->last_result();
      o["value"] = r.value_str;
      o["raw"] = r.raw;
      o["error"] = r.error;
      if (r.rate_valid)
        o["rate"] = r.rate;
      if (r.valid)
        o["change"] = r.change;
    }
    JsonArray d = o["digits"].to<JsonArray>();
    for (auto &roi : n->digits())
      d.add(roi->result.value);
    JsonArray a = o["analogs"].to<JsonArray>();
    for (auto &roi : n->analogs())
      a.add(roi->result.value);
  }

  std::string out;
  serializeJson(doc, out);
  Lock lock(this->data_mutex_);
  this->status_json_ = std::move(out);
}

// ---------------------------------------------------------------------------------------------
// Web interface
// ---------------------------------------------------------------------------------------------

/// Caller holds store_mutex_; runs while no reading is in progress.
void AiOnTheEdge::select_model_(int slot) {
  const uint8_t *data = nullptr;
  size_t size = 0;
  ModelHeader hdr{};
  Lock lock(this->data_mutex_);
  auto &model = this->model_slot_(slot);
  const BuiltinModel &builtin = this->builtin_[slot];
  if (this->store_.get(slot, &data, &size, &hdr)) {
    if (model)
      model->set_data(data, size, ModelType::AUTO);
    else
      model = std::make_unique<CnnModel>(data, size, ModelType::AUTO, slot == 0 ? 0.5f : 0.0f);
    this->active_source_[slot] = 2;
    this->active_name_[slot] = hdr.name;
  } else if (builtin.data != nullptr) {
    if (model && model->data() != builtin.data)
      model->set_data(builtin.data, builtin.size, builtin.type);
    this->active_source_[slot] = 1;
    this->active_name_[slot] = builtin.name;
  } else {
    model.reset();
    this->active_source_[slot] = 0;
    this->active_name_[slot].clear();
  }
  if (this->active_source_[slot] != 0)
    ESP_LOGI(TAG, "%s model: %s (%s)", slot == 0 ? "Digit" : "Analog", this->active_name_[slot].c_str(),
             this->active_source_[slot] == 2 ? "uploaded" : "built-in");
}

/// "/model/digit", "/model/analog" (+ "/delete") -> slot, or -1
static int model_route(const char *route, bool *del) {
  *del = false;
  if (strncmp(route, "/model/", 7) != 0)
    return -1;
  const char *r = route + 7;
  int slot = -1;
  if (strncmp(r, "digit", 5) == 0) {
    slot = 0;
    r += 5;
  } else if (strncmp(r, "analog", 6) == 0) {
    slot = 1;
    r += 6;
  }
  if (slot < 0)
    return -1;
  if (*r == '\0')
    return slot;
  if (strcmp(r, "/delete") == 0) {
    *del = true;
    return slot;
  }
  return -1;
}

/// Web server task: the model is written while it arrives (up to a few 100 kB, never held in RAM).
void AiOnTheEdge::model_upload_body_(int slot, const uint8_t *data, size_t len, size_t index, size_t total) {
  Lock lock(this->store_mutex_);
  this->upload_last_ = millis();
  if (index == 0) {
    if (this->upload_slot_ >= 0) {  // an earlier upload that broke off
      this->store_.write_abort();
      this->select_pending_ |= 1 << this->upload_slot_;
      this->upload_slot_ = -1;
    }
    this->upload_error_.clear();
    this->upload_header_len_ = 0;
    if (this->state_.load() != FlowState::UPDATING_MODEL) {
      FlowState idle = FlowState::IDLE;
      if (!this->state_.compare_exchange_strong(idle, FlowState::UPDATING_MODEL)) {
        this->upload_error_ = "a reading is in progress, try again in a moment";
        return;
      }
    }
    this->set_status_("updating model");
    this->status_dirty_ = true;
    this->upload_slot_ = slot;
  }
  if (this->upload_slot_ != slot || !this->upload_error_.empty())
    return;

  size_t used = 0;
  if (this->upload_header_len_ < sizeof(ModelHeader)) {
    used = std::min(len, sizeof(ModelHeader) - this->upload_header_len_);
    memcpy(this->upload_header_ + this->upload_header_len_, data, used);
    this->upload_header_len_ += used;
    if (this->upload_header_len_ < sizeof(ModelHeader))
      return;
    ModelHeader hdr;
    memcpy(&hdr, this->upload_header_, sizeof(hdr));
    if (hdr.slot != slot) {
      this->upload_error_ = "the header is for the other model";
      return;
    }
    if (total != sizeof(ModelHeader) + hdr.size) {
      this->upload_error_ = "the size in the header does not match the upload";
      return;
    }
    if (!this->store_.write_begin(hdr, &this->upload_error_))
      return;
  }
  if (used < len)
    this->store_.write(data + used, len - used, &this->upload_error_);
}

void AiOnTheEdge::model_upload_end_(AsyncWebServerRequest *request, int slot) {
  std::string error;
  {
    Lock lock(this->store_mutex_);
    if (this->upload_slot_ != slot) {
      error = this->upload_error_.empty() ? "no upload in progress" : this->upload_error_;
      request->send(409, "text/plain", error.c_str());
      return;
    }
    error = this->upload_error_;
    if (error.empty() && this->upload_header_len_ < sizeof(ModelHeader))
      error = "no model header";
    if (error.empty())
      this->store_.write_end(&error);
    else
      this->store_.write_abort();
    this->upload_slot_ = -1;
    this->select_pending_ |= 1 << slot;  // the main loop takes it into use and ends UPDATING_MODEL
  }
  if (!error.empty()) {
    ESP_LOGE(TAG, "Model upload failed: %s", error.c_str());
    request->send(400, "text/plain", error.c_str());
    return;
  }
  request->send(200, "application/json", "{\"ok\":true}");
}

void AiOnTheEdge::send_device_info_(AsyncWebServerRequest *request) {
  JsonDocument doc;
  {
    Lock store_lock(this->store_mutex_);
    Lock lock(this->data_mutex_);
    JsonObject models = doc["models"].to<JsonObject>();
    models["storage"] = this->store_.medium_name();
    if (this->store_.medium() == ModelMedium::NONE && this->model_storage_ != ModelStorage::NONE)
      models["error"] = this->store_.error();
    models["busy"] = this->state_.load() != FlowState::IDLE;
    for (int slot = 0; slot < 2; slot++) {
      JsonObject o = models[slot == 0 ? "digit" : "analog"].to<JsonObject>();
      o["capacity"] = this->store_.capacity(slot);
      o["active"] = this->active_source_[slot] == 2 ? "uploaded" : this->active_source_[slot] == 1 ? "built-in" : "none";
      if (this->builtin_[slot].data != nullptr) {
        JsonObject b = o["builtin"].to<JsonObject>();
        b["name"] = this->builtin_[slot].name;
        b["size"] = this->builtin_[slot].size;
      }
      ModelHeader hdr;
      size_t size;
      if (this->store_.get(slot, nullptr, &size, &hdr)) {
        JsonObject u = o["uploaded"].to<JsonObject>();
        u["name"] = hdr.name;
        u["size"] = hdr.size;
        u["crc32"] = hdr.crc32;
        u["type"] = model_type_to_string((ModelType) hdr.type);
        u["input_width"] = hdr.input_width;
        u["input_height"] = hdr.input_height;
      }
    }
    this->network_.to_json(doc["network"].to<JsonObject>());
  }
  this->performance_json_(doc["performance"].to<JsonObject>());
  {
    JsonObject fw = doc["firmware"].to<JsonObject>();
    fw["version"] = firmware_version();
#ifdef AIOTE_GIT_HASH
    fw["commit"] = AIOTE_GIT_HASH;
#endif
    fw["esphome"] = ESPHOME_VERSION;
    char built[Application::BUILD_TIME_STR_SIZE];
    App.get_build_time_string(built);
    fw["built"] = built;
  }
  {
    JsonObject api = doc["api"].to<JsonObject>();
#ifdef USE_API_NOISE
    // Unprovisioned devices use the well-known all-zeros key: that is no key
    bool has_key = false;
    if (api::global_api_server != nullptr && api::global_api_server->get_noise_ctx().has_psk()) {
      noise::psk_t psk;
      api::global_api_server->get_noise_ctx().load_psk(psk);
      has_key = !noise::NoiseContext::is_all_zeros(psk);
      psk.fill(0);
    }
    api["has_key"] = has_key;
#else
    api["has_key"] = false;
#endif
#ifdef AIOTE_API_KEY
    api["settable"] = true;
#else
    api["settable"] = false;
#endif
#ifdef USE_API_NOISE_PSK_FROM_YAML
    api["from_yaml"] = true;
#endif
  }
#ifdef USE_WIFI
  if (this->wifi_setup_ != nullptr)
    doc["wifi"] = serialized(this->wifi_setup_->json());
#endif
  std::string json;
  serializeJson(doc, json);
  auto *response = request->beginResponse(200, "application/json", (const uint8_t *) json.data(), json.size());
  response->addHeader("Cache-Control", "no-store");
  request->send(response);
}

static bool get_path(AsyncWebServerRequest *request, char *buf, size_t size) {
  char url_buf[AsyncWebServerRequest::URL_BUF_SIZE];
  StringRef url = request->url_to(url_buf);
  size_t len = std::min(url.size(), size - 1);
  memcpy(buf, url.c_str(), len);
  buf[len] = '\0';
  return strncmp(buf, URL_PREFIX, strlen(URL_PREFIX)) == 0;
}

bool AiOnTheEdge::canHandle(AsyncWebServerRequest *request) const {
  char path[64];
  if (!get_path(request, path, sizeof(path)))
    return false;
  const char *rest = path + strlen(URL_PREFIX);
  return rest[0] == '\0' || rest[0] == '/';
}

void AiOnTheEdge::handleBody(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
  char path[64];
  get_path(request, path, sizeof(path));
  bool del;
  const int slot = model_route(path + strlen(URL_PREFIX), &del);
  if (slot >= 0 && !del) {
    this->model_upload_body_(slot, data, len, index, total);
    return;
  }
  if (index == 0) {
    this->body_.clear();
    this->body_.shrink_to_fit();
    this->body_overflow_ = total > MAX_BODY_SIZE;
    if (!this->body_overflow_)
      this->body_.reserve(total);
  }
  if (this->body_overflow_ || this->body_.size() + len > MAX_BODY_SIZE) {
    this->body_overflow_ = true;  // rejected in handleRequest
    return;
  }
  this->body_.insert(this->body_.end(), data, data + len);
}

void AiOnTheEdge::send_jpeg_(AsyncWebServerRequest *request, bool raw) {
  // Sending takes as long as the client needs: hold a reference, not the lock
  std::shared_ptr<uint8_t> data;
  size_t len;
  {
    Lock lock(this->data_mutex_);
    const SharedJpeg &j = raw ? this->raw_jpeg_ : this->aligned_jpeg_;
    data = j.data;
    len = j.len;
  }
  if (data == nullptr || len == 0) {
    request->send(404, "text/plain", "No image yet, take a picture first");
    return;
  }
  auto *response = request->beginResponse(200, "image/jpeg", data.get(), len);
  response->addHeader("Cache-Control", "no-store");
  request->send(response);
}

void AiOnTheEdge::handleRequest(AsyncWebServerRequest *request) {
  char path[64];
  get_path(request, path, sizeof(path));
  const char *route = path + strlen(URL_PREFIX);
  const bool post = request->method() == HTTP_POST;

  if (!post) {
    if (route[0] == '\0' || strcmp(route, "/") == 0) {
      // the page is stored gzip compressed (see __init__.py)
      auto *response = request->beginResponse(200, "text/html", this->web_page_, this->web_page_size_);
      response->addHeader("Content-Encoding", "gzip");
      response->addHeader("Cache-Control", "no-cache");
      request->send(response);
    } else if (strcmp(route, "/status") == 0) {
      std::string json;
      {
        Lock lock(this->data_mutex_);
        json = this->status_json_;
      }
      auto *response = request->beginResponse(200, "application/json", (const uint8_t *) json.data(), json.size());
      response->addHeader("Cache-Control", "no-store");
      request->send(response);
    } else if (strcmp(route, "/config") == 0) {
      std::string json;
      {
        Lock lock(this->data_mutex_);
        json = this->has_pending_config_ ? this->pending_config_ : this->config_json_;
      }
      auto *response = request->beginResponse(200, "application/json", (const uint8_t *) json.data(), json.size());
      response->addHeader("Cache-Control", "no-store");
      request->send(response);
    } else if (strcmp(route, "/device") == 0) {
      this->send_device_info_(request);
    } else if (strcmp(route, "/image.jpg") == 0) {
      this->send_jpeg_(request, false);
    } else if (strcmp(route, "/raw.jpg") == 0) {
      this->send_jpeg_(request, true);
    } else if (strcmp(route, "/live.jpg") == 0) {
      // every request keeps the live view running for 10 s
      this->live_until_ = millis() + 10000;
      std::shared_ptr<uint8_t> data;
      size_t len;
      {
        Lock lock(this->data_mutex_);
        data = this->live_jpeg_.data;
        len = this->live_jpeg_.len;
      }
      if (data == nullptr || len == 0) {
        request->send(503, "text/plain", "Live view starting");
        return;
      }
      auto *response = request->beginResponse(200, "image/jpeg", data.get(), len);
      response->addHeader("Cache-Control", "no-store");
      request->send(response);
    } else if (strcmp(route, "/marker0") == 0 || strcmp(route, "/marker1") == 0) {
      int i = route[7] - '0';
      // binary: header + RGB data (rendered by the web page). Copied in PSRAM under the lock, sent
      // without it; the response does not copy the data again.
      PsramBytes bin;
      {
        Lock lock(this->data_mutex_);
        ReferenceMarker &m = this->markers_[i];
        if (m.image.valid()) {
          MarkerHeader hdr{(uint16_t) m.target_x, (uint16_t) m.target_y, (uint16_t) m.image.width(),
                           (uint16_t) m.image.height()};
          bin.resize(sizeof(hdr) + m.image.size());
          memcpy(bin.data(), &hdr, sizeof(hdr));
          memcpy(bin.data() + sizeof(hdr), m.image.data(), m.image.size());
        }
      }
      if (bin.empty()) {
        request->send(404, "text/plain", "No marker");
        return;
      }
      request->send(request->beginResponse(200, "application/octet-stream", bin.data(), bin.size()));
    } else {
      request->send(404, "text/plain", "Not found");
    }
    return;
  }

  bool del;
  const int slot = model_route(route, &del);
  if (slot >= 0 && !del) {
    this->model_upload_end_(request, slot);
    return;
  }
  if (slot >= 0) {
    FlowState idle = FlowState::IDLE;
    if (!this->state_.compare_exchange_strong(idle, FlowState::UPDATING_MODEL)) {
      request->send(409, "text/plain", "a reading is in progress, try again in a moment");
      return;
    }
    std::string error;
    {
      Lock lock(this->store_mutex_);
      this->upload_last_ = millis();
      this->store_.erase(slot, &error);
      this->select_pending_ |= 1 << slot;
    }
    if (!error.empty()) {
      request->send(400, "text/plain", error.c_str());
      return;
    }
    request->send(200, "application/json", "{\"ok\":true}");
    return;
  }

  PsramBytes body;
  body.swap(this->body_);
  if (this->body_overflow_) {
    this->body_overflow_ = false;
    // 400: the ESP-IDF web server maps codes it does not know (like 413) to 500
    request->send(400, "text/plain", "Request body too large (max. 64 kB)");
    return;
  }

  if (strcmp(route, "/config") == 0) {
    std::string json(body.begin(), body.end());
    ParsedConfig cfg;
    std::string error;
    if (!parse_config(json, cfg, &error)) {
      request->send(400, "text/plain", error.c_str());
      return;
    }
    Lock lock(this->data_mutex_);
    this->pending_config_ = std::move(json);
    this->has_pending_config_ = true;
    this->pending_config_seq_++;
    request->send(200, "application/json", "{\"ok\":true}");
  } else if (strcmp(route, "/marker0") == 0 || strcmp(route, "/marker1") == 0) {
    int i = route[7] - '0';
    MarkerHeader hdr{};
    if (body.size() >= sizeof(hdr))
      memcpy(&hdr, body.data(), sizeof(hdr));
    if (body.size() < sizeof(hdr) || hdr.width == 0 || hdr.height == 0 || hdr.width > MAX_MARKER_SIZE ||
        hdr.height > MAX_MARKER_SIZE || body.size() != sizeof(hdr) + (size_t) hdr.width * hdr.height * 3) {
      request->send(400, "text/plain", "Invalid marker (1..128 pixels, header + RGB data)");
      return;
    }
    Lock lock(this->data_mutex_);
    this->pending_marker_[i] = std::move(body);
    request->send(200, "application/json", "{\"ok\":true}");
  } else if (strcmp(route, "/network") == 0) {
    std::string json(body.begin(), body.end());
    NetworkSettings settings;
    std::string error;
    if (!this->network_.parse(json, settings, &error)) {
      request->send(400, "text/plain", error.c_str());
      return;
    }
    Lock lock(this->data_mutex_);
    this->pending_network_ = std::move(json);
    this->has_pending_network_ = true;
    request->send(200, "application/json", "{\"ok\":true}");
#ifdef USE_WIFI
  } else if (strcmp(route, "/wifi") == 0 && this->wifi_setup_ != nullptr) {
    std::string error;
    if (!this->wifi_setup_->request(body.data(), body.size(), &error)) {
      request->send(400, "text/plain", error.c_str());
      return;
    }
    request->send(200, "application/json", "{\"ok\":true,\"restart\":true}");
#endif
#ifdef AIOTE_API_KEY
  } else if (strcmp(route, "/api_key") == 0) {
    // {"key": "<base64, 32 bytes>"} sets the key, {"key": ""} removes it (Home Assistant then needs none)
    JsonDocument doc = json::parse_json(body.data(), body.size());
    if (doc.isNull() || !doc["key"].is<const char *>()) {
      request->send(400, "text/plain", "Expected {\"key\": <base64 key or empty>}");
      return;
    }
    const std::string key = doc["key"].as<std::string>();
    std::array<uint8_t, 32> psk{};
    if (!key.empty()) {
      uint8_t buf[48];
      if (key.size() != 44 || base64_decode(key, buf, sizeof(buf)) != 32 || noise::NoiseContext::is_all_zeros(
              *reinterpret_cast<const std::array<uint8_t, 32> *>(buf))) {
        request->send(400, "text/plain", "The key must be 32 bytes in base64 (44 characters)");
        return;
      }
      memcpy(psk.data(), buf, 32);
    }
    Lock lock(this->data_mutex_);
    this->pending_api_key_ = psk;
    this->has_pending_api_key_ = true;
    request->send(200, "application/json", "{\"ok\":true}");
#endif
#ifdef USE_WIFI
  } else if (strcmp(route, "/hostname") == 0 && this->wifi_setup_ != nullptr) {
    std::string error;
    if (!this->wifi_setup_->request_hostname(body.data(), body.size(), &error)) {
      request->send(400, "text/plain", error.c_str());
      return;
    }
    request->send(200, "application/json", "{\"ok\":true,\"restart\":true}");
#endif
  } else if (strcmp(route, "/performance") == 0) {
    JsonDocument doc = json::parse_json(body.data(), body.size());
    std::string error;
    if (doc.isNull() || !doc["cpu_mhz"].is<int>()) {
      request->send(400, "text/plain", "Expected {\"cpu_mhz\": 0|80|160|240}");
      return;
    }
    const uint16_t mhz = doc["cpu_mhz"].as<int>();
    if (!this->set_cpu_mhz_(mhz, &error)) {
      request->send(400, "text/plain", error.c_str());
      return;
    }
    const uint8_t blob[2] = {(uint8_t) (mhz & 0xff), (uint8_t) (mhz >> 8)};
    this->store_blob_("cpu", blob, sizeof(blob));
    request->send(200, "application/json", "{\"ok\":true}");
  } else if (strcmp(route, "/restart") == 0) {
    this->restart_pending_ = true;
    request->send(200, "application/json", "{\"ok\":true}");
  } else if (strcmp(route, "/live_stop") == 0) {
    this->live_until_ = millis();
    request->send(200, "application/json", "{\"ok\":true}");
  } else if (strcmp(route, "/live_flash") == 0) {
    JsonDocument doc = json::parse_json(body.data(), body.size());
    const int pct = doc["brightness"] | 0;  // %
    this->live_flash_ = (uint8_t) std::max(0, std::min(100, pct));
    request->send(200, "application/json", "{\"ok\":true}");
  } else if (strcmp(route, "/trigger") == 0) {
    Lock lock(this->data_mutex_);
    this->pending_trigger_ = true;
    request->send(200, "application/json", "{\"ok\":true}");
  } else if (strcmp(route, "/previous_value") == 0) {
    JsonDocument doc = json::parse_json(body.data(), body.size());
    const char *name = doc["number"] | "";
    if (doc.isNull() || !doc["value"].is<double>() || this->get_number(name) == nullptr) {
      request->send(400, "text/plain", "Expected {\"number\": <name>, \"value\": <number>}");
      return;
    }
    Lock lock(this->data_mutex_);
    this->pending_prevalues_.emplace_back(name, doc["value"].as<double>());
    request->send(200, "application/json", "{\"ok\":true}");
  } else {
    request->send(404, "text/plain", "Not found");
  }
}

}  // namespace esphome::ai_on_the_edge

#endif  // USE_ESP32
