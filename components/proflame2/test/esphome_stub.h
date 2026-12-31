#pragma once
// Just enough of ESPHome to run the component's own sources on a PC, with a
// fake clock, fake flash and a fake CC1101. CMakeLists.txt generates the
// "esphome/..." headers the sources include; they all forward here.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#define USE_API
#define IRAM_ATTR
#define ESP_LOGE(tag, ...) esphome::stub::log(__VA_ARGS__)
#define ESP_LOGW(tag, ...) esphome::stub::log(__VA_ARGS__)
#define ESP_LOGI(tag, ...) esphome::stub::log(__VA_ARGS__)
#define ESP_LOGD(tag, ...) esphome::stub::log(__VA_ARGS__)
#define ESP_LOGV(tag, ...) esphome::stub::log(__VA_ARGS__)
#define ESP_LOGCONFIG(tag, ...) esphome::stub::log(__VA_ARGS__)
#define LOG_PIN(prefix, pin) (void) (pin)

namespace esphome {

namespace stub {
inline uint64_t now_us = 0;
template<typename... A> void log(const char *, const A &...) {}

// Flash: `ram` is what save() writes, `flash` is what survives a crash.
inline std::map<uint32_t, std::vector<uint8_t>> ram, flash;

// CC1101 model: enough SPI to accept register writes, take a FIFO, send it and
// report completion.
struct Radio {
  bool stuck = false;  // STX never finishes; cleared by a chip reset
  bool dead = false;   // STX never finishes, reset or not
  // Starve the FIFO on the next burst. As on the chip, only a TX flush or a
  // reset leaves the underflow state.
  bool underflow_next = false;
  bool underflow = false;
  // No power or no wiring: writes go nowhere and every read returns `floating`.
  bool absent = false;
  uint8_t floating = 0x00;
  int resets = 0;
  std::vector<std::vector<uint8_t>> sent;  // completed bursts

  std::vector<uint8_t> burst;
  size_t fifo = 0;
  bool transmitting = false;
  std::map<uint8_t, uint8_t> regs;
  std::vector<uint8_t> frame;

  // A brief loss of power: the chip answers again, but has forgotten its setup.
  void brownout() {
    regs.clear();
    burst.clear();
    fifo = 0;
    transmitting = underflow = false;
  }

  void select() { frame.clear(); }
  void write(uint8_t b) { frame.push_back(b); }
  uint8_t read() {
    if (absent) return floating;
    const uint8_t cmd = frame.empty() ? 0 : frame[0];
    if (cmd == (0x31 | 0xC0)) return 0x14;  // VERSION
    if (cmd == (0x35 | 0xC0)) return underflow ? 0x16 : transmitting ? 0x13 : 0x01;
    if (cmd == (0x3A | 0xC0)) {
      if (transmitting && underflow_next) {
        underflow_next = false;
        underflow = true;
        transmitting = false;
      }
      if (underflow) return static_cast<uint8_t>(0x80 | fifo);
      const auto n = static_cast<uint8_t>(fifo);
      if (transmitting && !stuck && !dead) {
        fifo -= std::min<size_t>(fifo, 20);
        if (fifo == 0 && burst.size() >= regs[0x06]) {
          transmitting = false;
          sent.push_back(burst);
        }
      }
      return n;
    }
    return regs[cmd & 0x3F];
  }
  void deselect() {
    if (frame.empty() || absent) return;
    const uint8_t cmd = frame[0];
    if (cmd == 0x7F) {
      burst.insert(burst.end(), frame.begin() + 1, frame.end());
      fifo += frame.size() - 1;
    } else if (frame.size() == 1) {
      if (cmd == 0x30) { resets++; stuck = false; regs.clear(); }    // SRES
      if (cmd == 0x35) transmitting = !underflow;                    // STX
      if (cmd == 0x36 || cmd == 0x30) transmitting = false;          // SIDLE
      if (cmd == 0x3B || cmd == 0x30) {                              // SFTX
        burst.clear();
        fifo = 0;
        underflow = false;
      }
    } else if (frame.size() == 2 && cmd < 0x2F) {
      regs[cmd] = frame[1];
    }
    frame.clear();
  }
};
inline Radio radio;
}  // namespace stub

template<typename T> using optional = std::optional<T>;

inline uint32_t millis() { return static_cast<uint32_t>(stub::now_us / 1000); }
inline uint32_t micros() { return static_cast<uint32_t>(stub::now_us); }
inline void delay(uint32_t ms) { stub::now_us += ms * 1000ull; }
inline void delayMicroseconds(uint32_t us) { stub::now_us += us; }
inline void yield() {}

inline uint32_t fnv1_hash(const char *s) {
  uint32_t h = 2166136261u;
  for (; *s; s++) h = (h * 16777619u) ^ static_cast<uint8_t>(*s);
  return h;
}

namespace setup_priority {
constexpr float HARDWARE = 800, DATA = 600, PROCESSOR = 400, LATE = -100;
}

class Component {
 public:
  virtual ~Component() = default;
  virtual void setup() {}
  virtual void loop() {}
  virtual void dump_config() {}
  virtual float get_setup_priority() const { return 0; }
  void status_set_warning() { warning = true; }
  void status_clear_warning() { warning = false; }
  void mark_failed() {}
  bool warning = false;
};

struct Application {
  void safe_reboot() { reboots++; }
  int reboots = 0;
};
inline Application App;

// --- preferences ---
struct ESPPreferenceObject {
  uint32_t key = 0;
  template<typename T> bool save(const T *v) {
    const auto *p = reinterpret_cast<const uint8_t *>(v);
    stub::ram[key].assign(p, p + sizeof(T));
    return true;
  }
  template<typename T> bool load(T *v) {
    auto it = stub::ram.find(key);
    if (it == stub::ram.end() || it->second.size() != sizeof(T)) return false;
    std::memcpy(v, it->second.data(), sizeof(T));
    return true;
  }
};
struct ESPPreferences {
  template<typename T> ESPPreferenceObject make_preference(uint32_t key, bool = false) {
    return ESPPreferenceObject{key};
  }
  bool sync() { stub::flash = stub::ram; return true; }
};
inline ESPPreferences preferences_instance;
inline ESPPreferences *global_preferences = &preferences_instance;

// --- gpio / spi ---
namespace gpio {
enum Flags { FLAG_INPUT = 1, FLAG_OUTPUT = 2 };
enum InterruptType { INTERRUPT_ANY_EDGE = 3 };
}  // namespace gpio
class GPIOPin {
 public:
  virtual ~GPIOPin() = default;
  void setup() {}
  void pin_mode(gpio::Flags) {}
  void digital_write(bool) {}
};
struct ISRInternalGPIOPin {
  const bool *level = nullptr;
  bool digital_read() const { return *level; }
};
class InternalGPIOPin : public GPIOPin {
 public:
  ISRInternalGPIOPin to_isr() { return {&level_}; }
  template<typename T> void attach_interrupt(void (*fn)(T *), T *arg, gpio::InterruptType) {
    isr_ = [fn, arg]() { fn(arg); };
  }
  void edge(bool level) {
    level_ = level;
    if (isr_) isr_();
  }

 private:
  bool level_ = false;
  std::function<void()> isr_;
};
namespace spi {
enum BitOrder { BIT_ORDER_MSB_FIRST };
enum ClockPolarity { CLOCK_POLARITY_LOW };
enum ClockPhase { CLOCK_PHASE_LEADING };
enum DataRate { DATA_RATE_1MHZ };
template<BitOrder, ClockPolarity, ClockPhase, DataRate> class SPIDevice {
 public:
  void spi_setup() {}
  void enable() { stub::radio.select(); }
  void disable() { stub::radio.deselect(); }
  void write_byte(uint8_t b) { stub::radio.write(b); }
  uint8_t read_byte() { return stub::radio.read(); }
};
}  // namespace spi

// --- entities ---
namespace switch_ {
class Switch {
 public:
  virtual ~Switch() = default;
  bool state = false;
  void publish_state(bool s) { state = s; }
  virtual void write_state(bool) = 0;
  optional<bool> get_initial_state_with_restore_mode() { return false; }
};
}  // namespace switch_
namespace number {
class Number {
 public:
  virtual ~Number() = default;
  float state = NAN;
  void publish_state(float v) { state = v; }
  bool has_state() const { return !std::isnan(state); }
  virtual void control(float) = 0;
  template<typename T> ESPPreferenceObject make_entity_preference() { return {}; }
};
}  // namespace number
namespace text_sensor {
struct TextSensor {
  std::string state;
  void publish_state(const std::string &s) { state = s; }
};
}  // namespace text_sensor
namespace sensor {
struct Sensor {
  std::vector<std::function<void(float)>> callbacks;
  float state = NAN;
  void add_on_state_callback(std::function<void(float)> f) { callbacks.push_back(std::move(f)); }
  void publish_state(float v) {
    state = v;
    for (auto &f : callbacks) f(v);
  }
  bool has_state() const { return !std::isnan(state); }
  float get_state() const { return state; }
};
}  // namespace sensor
namespace binary_sensor {
struct BinarySensor {
  bool state = false;
  void publish_state(bool s) { state = s; }
};
}  // namespace binary_sensor
namespace button {
class Button {
 public:
  virtual ~Button() = default;

 protected:
  virtual void press_action() = 0;
};
}  // namespace button

namespace light {
enum class ColorMode { BRIGHTNESS };
struct LightTraits {
  void set_supported_color_modes(std::set<ColorMode>) {}
};
class LightState;
class LightOutput {
 public:
  virtual ~LightOutput() = default;
  virtual LightTraits get_traits() = 0;
  virtual void write_state(LightState *) = 0;
};
struct LightColorValues {
  bool on = false;
  float brightness = 1.0f;
  bool is_on() const { return on; }
  float get_brightness() const { return brightness; }
};
struct LightCall {
  LightState *parent;
  optional<bool> state;
  optional<float> brightness;
  LightCall &set_state(bool s) { state = s; return *this; }
  LightCall &set_brightness(float b) { brightness = b; return *this; }
  LightCall &set_transition_length(uint32_t) { return *this; }
  void perform();
};
// Like the real one, perform() only marks the output dirty; loop() writes it.
class LightState : public Component {
 public:
  explicit LightState(LightOutput *o) : output(o) {}
  LightOutput *output;
  LightColorValues remote_values;
  bool dirty = true;  // the real LightState also writes once at boot
  LightCall make_call() { return LightCall{this, {}, {}}; }
  LightCall turn_on() { return LightCall{this, true, {}}; }
  LightCall turn_off() { return LightCall{this, false, {}}; }
  void loop() override {
    if (!dirty) return;
    dirty = false;
    output->write_state(this);
  }
};
inline void LightCall::perform() {
  if (state) parent->remote_values.on = *state;
  if (brightness) parent->remote_values.brightness = *brightness;
  parent->dirty = true;
}
}  // namespace light

// --- climate ---
namespace climate {
enum ClimateMode { CLIMATE_MODE_OFF = 0, CLIMATE_MODE_HEAT = 3 };
enum ClimateAction { CLIMATE_ACTION_OFF = 0, CLIMATE_ACTION_HEATING = 3, CLIMATE_ACTION_IDLE = 4 };
enum ClimateFanMode { CLIMATE_FAN_ON, CLIMATE_FAN_OFF, CLIMATE_FAN_LOW, CLIMATE_FAN_MEDIUM, CLIMATE_FAN_HIGH };
enum { CLIMATE_SUPPORTS_CURRENT_TEMPERATURE = 1, CLIMATE_SUPPORTS_ACTION = 2 };
struct ClimateTraits {
  void add_feature_flags(uint32_t) {}
  void add_supported_mode(ClimateMode) {}
  void add_supported_fan_mode(ClimateFanMode) {}
  void set_visual_min_temperature(float) {}
  void set_visual_max_temperature(float) {}
  void set_visual_target_temperature_step(float) {}
  void set_visual_current_temperature_step(float) {}
};
struct ClimateCall {
  optional<ClimateMode> mode;
  optional<float> target;
  optional<ClimateFanMode> fan;
  const optional<ClimateMode> &get_mode() const { return mode; }
  const optional<float> &get_target_temperature() const { return target; }
  const optional<ClimateFanMode> &get_fan_mode() const { return fan; }
};
class Climate;
struct ClimateDeviceRestoreState {
  ClimateMode mode;
  float target;
  void apply(Climate *c);
};
class Climate {
 public:
  virtual ~Climate() = default;
  ClimateMode mode = CLIMATE_MODE_OFF;
  ClimateAction action = CLIMATE_ACTION_OFF;
  float current_temperature = NAN;
  float target_temperature = NAN;
  optional<ClimateFanMode> fan_mode;
  optional<ClimateDeviceRestoreState> saved;
  void publish_state() {}
  void call(const ClimateCall &c) { this->control(c); }

 protected:
  virtual void control(const ClimateCall &) = 0;
  virtual ClimateTraits traits() = 0;
  optional<ClimateDeviceRestoreState> restore_state_() { return saved; }
  bool set_fan_mode_(ClimateFanMode m) { fan_mode = m; return true; }
};
inline void ClimateDeviceRestoreState::apply(Climate *c) {
  c->mode = mode;
  c->target_temperature = target;
}
}  // namespace climate

namespace api {
struct APIServer {
  bool connected = true;
  bool is_connected_with_state_subscription() const { return connected; }
};
inline APIServer api_server_instance;
inline APIServer *global_api_server = &api_server_instance;
}  // namespace api

}  // namespace esphome
