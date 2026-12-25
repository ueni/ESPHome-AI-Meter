#pragma once

#ifdef USE_ESP32

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "esphome/components/camera/camera.h"
#include "esphome/components/web_server_base/web_server_base.h"
#include "esphome/core/automation.h"
#include "esphome/core/component.h"
#include "esphome/core/defines.h"
#include "esphome/core/helpers.h"

#include <esp_heap_caps.h>

#ifdef USE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif
#ifdef USE_TEXT_SENSOR
#include "esphome/components/text_sensor/text_sensor.h"
#endif
#ifdef AIOTE_ESP32_CAMERA
#include "esphome/components/esp32_camera/esp32_camera.h"
#endif
#ifdef AIOTE_FLASH_LIGHT
#include "esphome/components/light/light_state.h"
#endif

#include "cnn.h"
#include "image.h"
#include "model_store.h"
#include "net_settings.h"
#include "readout.h"
#include "wifi_setup.h"

#if defined(USE_API_NOISE) && !defined(USE_API_NOISE_PSK_FROM_YAML)
#define AIOTE_API_KEY  // the encryption key for Home Assistant is set in the web interface
#include <array>
#endif

namespace esphome::ai_on_the_edge {

/// A region of interest in the aligned image.
struct Roi {
  int x{0};
  int y{0};
  int width{0};
  int height{0};
  bool ccw{false};  ///< analog pointer turning counter clockwise
  RgbImage image;   ///< resized to the model input
  RoiResult result;
};

/// One meter value, consisting of digit and/or analog ROIs ("NUMBER" of the original firmware).
/// The entities are declared in YAML, the ROIs and settings come from the web configuration.
class MeterNumber {
 public:
  explicit MeterNumber(const char *name) : name_(name) {}

  const std::string &get_name() const { return this->name_; }
  NumberEvaluator &evaluator() { return this->evaluator_; }
  std::vector<std::unique_ptr<Roi>> &digits() { return this->digits_; }
  std::vector<std::unique_ptr<Roi>> &analogs() { return this->analogs_; }

#ifdef USE_SENSOR
  void set_value_sensor(sensor::Sensor *s) { this->value_sensor_ = s; }
  void set_rate_sensor(sensor::Sensor *s) { this->rate_sensor_ = s; }
  void set_change_sensor(sensor::Sensor *s) { this->change_sensor_ = s; }
#endif
#ifdef USE_TEXT_SENSOR
  void set_raw_sensor(text_sensor::TextSensor *s) { this->raw_sensor_ = s; }
  void set_error_sensor(text_sensor::TextSensor *s) { this->error_sensor_ = s; }
#endif

  /// Evaluate the ROI results of the last round and publish the states.
  void process(ModelType digit_type, ModelType analog_type, time_t now);
  void publish_error(const std::string &error);

  const NumberResult &last_result() const { return this->last_; }
  bool has_result() const { return this->has_result_; }

  /// Restore the previous value from NVS (called once at startup).
  void load_previous_value(uint32_t index, uint32_t max_age_s);
  void set_previous_value(double value, time_t now);

 protected:
  void save_previous_value_();

  std::string name_;
  uint32_t index_{0};
  NumberEvaluator evaluator_;
  std::vector<std::unique_ptr<Roi>> digits_;
  std::vector<std::unique_ptr<Roi>> analogs_;
  NumberResult last_;
  bool has_result_{false};
  uint32_t max_age_s_{0};
  bool age_checked_{false};
  /// previous_value_time is uptime based and from this boot (taken before the clock was set)
  bool time_this_boot_{false};
  bool decimals_checked_{false};
  bool decimals_from_yaml_{false};  ///< accuracy_decimals set in YAML: keep them
  void fix_uptime_timestamp_();

#ifdef USE_SENSOR
  sensor::Sensor *value_sensor_{nullptr};
  sensor::Sensor *rate_sensor_{nullptr};
  sensor::Sensor *change_sensor_{nullptr};
#endif
#ifdef USE_TEXT_SENSOR
  text_sensor::TextSensor *raw_sensor_{nullptr};
  text_sensor::TextSensor *error_sensor_{nullptr};
#endif
};

/// Stateless allocator preferring PSRAM (plain malloc/new only use internal RAM).
template<class T> struct PsramAllocator {
  using value_type = T;
  PsramAllocator() = default;
  template<class U> PsramAllocator(const PsramAllocator<U> &) {}
  T *allocate(size_t n) {
    void *p = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == nullptr)
      p = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_8BIT);
    return static_cast<T *>(p);
  }
  void deallocate(T *p, size_t) { heap_caps_free(p); }
  bool operator==(const PsramAllocator &) const { return true; }
  bool operator!=(const PsramAllocator &) const { return false; }
};

/// Byte buffer that prefers PSRAM (request bodies, marker uploads).
using PsramBytes = std::vector<uint8_t, PsramAllocator<uint8_t>>;

/// JPEG shared with the web server: handlers keep a reference while sending, so a buffer that is
/// being sent is never overwritten (the next picture gets a new buffer then).
struct SharedJpeg {
  std::shared_ptr<uint8_t> data;
  size_t len{0};
  size_t capacity{0};
};

/// Camera settings from the web interface (expert mode). UNSET keeps the value from YAML.
struct CameraSettings {
  static constexpr int UNSET = -1000;
  // esp32_camera setters (applied with update_camera_parameters())
  int brightness{UNSET}, contrast{UNSET}, saturation{UNSET}, special_effect{UNSET};
  int hmirror{UNSET}, vflip{UNSET};
  int aec{UNSET}, aec2{UNSET}, ae_level{UNSET}, aec_value{UNSET};
  int agc{UNSET}, agc_gain{UNSET}, gain_ceiling{UNSET};
  int wb_mode{UNSET}, jpeg_quality{UNSET};
  // sensor registers without an esp32_camera setter
  int awb{UNSET}, awb_gain{UNSET}, bpc{UNSET}, wpc{UNSET}, raw_gma{UNSET}, lenc{UNSET}, dcw{UNSET};
  int denoise{UNSET}, sharpness{UNSET};
  // capture
  int capture_delay{UNSET};  ///< ms, wait with the flash on before the picture
  int flash{UNSET};          ///< flash brightness in percent, 0 = off
};

/// Duration of the pipeline stages of the last reading (ms), for the expert view.
struct StageTimes {
  uint32_t wait{0}, decode{0}, rotate{0}, align{0}, encode{0}, digits{0}, analogs{0};
};

enum class FlowState : uint8_t {
  IDLE = 0,
  WAITING_FOR_IMAGE,
  PROCESSING,
  DONE,
  FAILED,
  UPDATING_MODEL,  ///< a model is being uploaded: no readings
};

/// Where the models come from
enum class ModelStorage : uint8_t { NONE, FLASH, SD_CARD };

class AiOnTheEdge : public PollingComponent, public camera::CameraListener, public AsyncWebHandler {
 public:
  void setup() override;
  void loop() override;
  void update() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::LATE; }

  // camera::CameraListener
  void on_camera_image(const std::shared_ptr<camera::CameraImage> &image) override;

  // AsyncWebHandler (web configuration interface below /aiote)
  bool canHandle(AsyncWebServerRequest *request) const override;
  void handleRequest(AsyncWebServerRequest *request) override;
  void handleBody(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) override;

  // Configuration from YAML
  void set_camera(camera::Camera *camera) { this->camera_ = camera; }
#ifdef AIOTE_ESP32_CAMERA
  /// The same camera, when it is an esp32_camera: enables the camera settings of the web interface
  void set_esp32_camera(esp32_camera::ESP32Camera *camera) { this->esp32_camera_ = camera; }
#endif
#ifdef AIOTE_FLASH_LIGHT
  /// Light switched on while a picture is taken (brightness from the web interface)
  void set_flash_light(light::LightState *light) { this->flash_light_ = light; }
  void set_flash_brightness(float brightness) { this->flash_brightness_ = brightness; }
  /// WiFi transmit power while the flash light is on (dBm, 0: unchanged), against brownouts
  void set_flash_tx_power(float dbm) { this->flash_tx_power_ = dbm; }
#endif
  void set_web_server(web_server_base::WebServerBase *base) { this->web_base_ = base; }
#ifdef USE_WIFI
  /// WiFi setup in the web interface; it registers the web handler (in front of the captive portal)
  void set_wifi_setup(WifiSetup *wifi_setup) { this->wifi_setup_ = wifi_setup; }
#endif
  /// The web handler may run requests (setup finished)
  bool web_ready() const { return this->web_ready_.load(); }
  void set_web_page(const uint8_t *data, size_t size) {
    this->web_page_ = data;
    this->web_page_size_ = size;
  }
  /// Models built into the firmware (used while no model is uploaded)
  void set_digit_model(const uint8_t *data, size_t size, ModelType type, float threshold, const char *name) {
    this->builtin_[0] = {data, size, type, name};
    this->digit_model_ = std::make_unique<CnnModel>(data, size, type, threshold);
  }
  void set_analog_model(const uint8_t *data, size_t size, ModelType type, float threshold, const char *name) {
    this->builtin_[1] = {data, size, type, name};
    this->analog_model_ = std::make_unique<CnnModel>(data, size, type, threshold);
  }
  /// Uploaded models: data partition "models" or SD card
  void set_model_storage(ModelStorage storage) { this->model_storage_ = storage; }
  /// Network settings used while none are stored (JSON, see NetworkManager)
  void set_network_defaults(const char *json) { this->network_.set_defaults_json(json); }
  void set_tensor_arena_size(size_t size) { this->arena_size_ = size; }
  void set_image_timeout(uint32_t ms) { this->image_timeout_ = ms; }
  void set_jpeg_quality(uint8_t quality) { this->jpeg_quality_ = quality; }
  void add_number(MeterNumber *number) { this->numbers_.push_back(number); }
  /// Configuration (JSON) and markers used while nothing is stored on the device
  void set_default_config(const char *json) { this->default_config_ = json; }
  void set_default_marker(int index, const uint8_t *blob, size_t len) {
    this->default_marker_[index] = blob;
    this->default_marker_len_[index] = len;
  }
  MeterNumber *get_number(const std::string &name);

#ifdef USE_TEXT_SENSOR
  void set_status_sensor(text_sensor::TextSensor *s) { this->status_sensor_ = s; }
  void set_version_sensor(text_sensor::TextSensor *s) { this->version_sensor_ = s; }
  /// Firmware version: esphome: project: version, plus the commit ("v1.0.0+abc1234", "dev+abc1234")
  static std::string firmware_version();
#endif
#ifdef USE_SENSOR
  void set_duration_sensor(sensor::Sensor *s) { this->duration_sensor_ = s; }
#endif

  /// Start a new reading now (same as component.update).
  void trigger() { this->update(); }
  void add_on_value_callback(std::function<void()> &&cb) { this->value_callback_.add(std::move(cb)); }

 protected:
  // Runtime configuration (stored as JSON in NVS, edited in the web interface)
  bool load_config_();
  bool apply_config_(const std::string &json, std::string *error);
  bool store_blob_(const char *key, const void *data, size_t len);
  bool load_marker_(int index);
  bool set_marker_(int index, const uint8_t *body, size_t len, std::string *error);

  static void processing_task_(void *arg);
  bool run_pipeline_();
  bool decode_image_();
  bool run_model_(CnnModel *model, bool digits);
  void encode_debug_image_();
  void finish_round_();
  void update_status_json_();
  void set_status_(const char *status) { this->status_ = status; }

  void send_jpeg_(AsyncWebServerRequest *request, bool raw);
  void apply_camera_settings_();
  bool camera_settings_supported_() const;

  CameraSettings camera_settings_;
  bool camera_settings_dirty_{false};
  float flash_brightness_{1.0f};
  StageTimes times_;
#ifdef AIOTE_ESP32_CAMERA
  esp32_camera::ESP32Camera *esp32_camera_{nullptr};
#endif
#ifdef AIOTE_FLASH_LIGHT
  light::LightState *flash_light_{nullptr};
#endif

  camera::Camera *camera_{nullptr};
  web_server_base::WebServerBase *web_base_{nullptr};
#ifdef USE_WIFI
  WifiSetup *wifi_setup_{nullptr};
#endif
  std::atomic<bool> web_ready_{false};
  const uint8_t *web_page_{nullptr};
  size_t web_page_size_{0};

  // runtime configuration
  std::string config_json_;
  float rotation_{0};
  bool flip_{false};
  bool antialiasing_{false};
  AlignmentAlgorithm align_algo_{AlignmentAlgorithm::OFF};
  int search_x_{20};
  int search_y_{20};
  uint32_t max_age_s_{12 * 3600};
  ReferenceMarker markers_[2];
  const char *default_config_{nullptr};
  const uint8_t *default_marker_[2]{nullptr, nullptr};
  size_t default_marker_len_[2]{0, 0};

  struct BuiltinModel {
    const uint8_t *data{nullptr};
    size_t size{0};
    ModelType type{ModelType::AUTO};
    const char *name{""};
  };
  std::unique_ptr<CnnModel> &model_slot_(int slot) { return slot == 0 ? this->digit_model_ : this->analog_model_; }
  /// Use the uploaded model of a slot, else the built-in one (only while no reading is in progress)
  void select_model_(int slot);
  void model_upload_body_(int slot, const uint8_t *data, size_t len, size_t index, size_t total);
  void model_upload_end_(AsyncWebServerRequest *request, int slot);
  void send_device_info_(AsyncWebServerRequest *request);

  std::unique_ptr<CnnModel> digit_model_;
  std::unique_ptr<CnnModel> analog_model_;
  BuiltinModel builtin_[2];
  int active_source_[2]{0, 0};  ///< 0: none, 1: built-in, 2: uploaded
  std::string active_name_[2];
  std::atomic<uint8_t> select_pending_{0};  ///< bit per slot: select_model_ in the main loop
  ModelStorage model_storage_{ModelStorage::NONE};
  ModelStore store_;
  SemaphoreHandle_t store_mutex_{nullptr};  ///< store_: web server task (upload) and main loop (timeout)
  // upload in progress (web server task)
  int upload_slot_{-1};
  uint8_t upload_header_[sizeof(ModelHeader)];
  size_t upload_header_len_{0};
  std::string upload_error_;
  std::atomic<uint32_t> upload_last_{0};
  std::atomic<bool> status_dirty_{false};  ///< update the status JSON in the main loop

  NetworkManager network_;
  std::string pending_network_;  ///< protected by data_mutex_
  bool has_pending_network_{false};
  size_t arena_size_{800 * 1024};
  uint8_t *arena_{nullptr};
  uint32_t image_timeout_{20000};
  uint8_t jpeg_quality_{85};
  std::vector<MeterNumber *> numbers_;

  // Pipeline state, shared with the processing task
  std::atomic<FlowState> state_{FlowState::IDLE};
  TaskHandle_t task_{nullptr};
  TaskHandle_t loop_task_{nullptr};
  float flash_tx_power_{0};
  uint32_t yaml_interval_ms_{0};  ///< update_interval from the YAML
  void apply_interval_(uint32_t interval_s);
#ifdef AIOTE_API_KEY
  bool has_pending_api_key_{false};  ///< protected by data_mutex_
  std::array<uint8_t, 32> pending_api_key_{};  ///< all zeros: remove the key
#endif
  int8_t saved_tx_power_{0};
  bool tx_power_lowered_{false};
  void limit_tx_power_(bool limit);  ///< main loop, for the stack diagnostics
  const char *reset_reason_{""};
  void log_resources_();
  // CPU clock from the web interface (0: the firmware default); PSRAM/flash clocks are fixed at build time
  uint16_t cpu_mhz_{0};
  bool set_cpu_mhz_(uint16_t mhz, std::string *error);
  void performance_json_(JsonObject out);
  void resources_json_(JsonObject out);
  uint32_t request_time_{0};
  uint32_t start_time_{0};
  uint32_t duration_{0};
  bool encode_pending_{false};             ///< processing task: encode the picture after the result
  std::atomic<uint32_t> image_seq_{0};     ///< counts the pictures for the web interface
  uint32_t rounds_{0};
  std::string error_;
  std::atomic<const char *> status_{"idle"};
  const char *published_status_{nullptr};
  RgbImage image_;
  RgbImage tmp_;
  AlignmentResult alignment_;

  // Shared with the web server task, protected by data_mutex_
  SemaphoreHandle_t data_mutex_{nullptr};
  SharedJpeg raw_jpeg_;      ///< last camera image
  SharedJpeg aligned_jpeg_;  ///< last aligned image (from fmt2jpg)
  SharedJpeg live_jpeg_;     ///< last frame of the live view

  // Live view: frames without capture delay, flash on, no readings. Kept running while the web
  // page fetches frames (live_until_, set by the web server task).
  std::atomic<uint32_t> live_until_{0};
  bool live_on_{false};
  bool live_pending_{false};
  std::atomic<uint8_t> live_flash_{0};  ///< flash brightness in the live view (%, 0: off)
  uint8_t live_flash_on_{0};
  int live_framesize_{-1};  ///< resolution before the live view (restored afterwards)
  uint32_t live_request_time_{0};
  bool live_active_() const { return this->live_on_ || (int32_t) (this->live_until_.load() - millis()) > 0; }
  void live_loop_();
  std::atomic<bool> restart_pending_{false};
  bool store_jpeg_(SharedJpeg &dst, const uint8_t *data, size_t len);
  std::string status_json_;
  std::string pending_config_;
  bool has_pending_config_{false};
  uint32_t pending_config_seq_{0};  ///< counts POST /config, to detect a newer one while applying
  PsramBytes pending_marker_[2];
  std::vector<std::pair<std::string, double>> pending_prevalues_;
  bool pending_trigger_{false};
  // request body being received (the web server handles one request at a time)
  PsramBytes body_;
  bool body_overflow_{false};

#ifdef USE_TEXT_SENSOR
  text_sensor::TextSensor *status_sensor_{nullptr};
  text_sensor::TextSensor *version_sensor_{nullptr};
#endif
#ifdef USE_SENSOR
  sensor::Sensor *duration_sensor_{nullptr};
#endif
  CallbackManager<void()> value_callback_;
};

/// Action: take a reading now.
template<typename... Ts> class TriggerAction : public Action<Ts...>, public Parented<AiOnTheEdge> {
 public:
  void play(const Ts &...x) override { this->parent_->trigger(); }
};

/// Action: set the previous value of a meter (e.g. after replacing the meter or a misreading).
template<typename... Ts> class SetPreviousValueAction : public Action<Ts...>, public Parented<AiOnTheEdge> {
 public:
  TEMPLATABLE_VALUE(std::string, number)
  TEMPLATABLE_VALUE(double, value)

  void play(const Ts &...x) override {
    auto *number = this->parent_->get_number(this->number_.value(x...));
    if (number != nullptr)
      number->set_previous_value(this->value_.value(x...), ::time(nullptr));
  }
};

class ValueTrigger : public Trigger<> {
 public:
  explicit ValueTrigger(AiOnTheEdge *parent) {
    parent->add_on_value_callback([this]() { this->trigger(); });
  }
};

}  // namespace esphome::ai_on_the_edge

#endif  // USE_ESP32
