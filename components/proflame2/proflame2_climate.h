#pragma once

#include "esphome/core/component.h"
#include "esphome/components/climate/climate.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/number/number.h"
#include "esphome/components/switch/switch.h"
#include "proflame2_cc1101.h"

namespace esphome {
namespace proflame2 {

// Bang-bang HEAT/OFF thermostat layered on top of ProFlame2Component.
// current_temperature comes from an external HA sensor; the loop drives the
// fireplace power + flame at full output until the room reaches target.
class ProFlame2Climate : public climate::Climate, public Component {
 public:
  void set_parent(ProFlame2Component *p) { parent_ = p; }
  void set_sensor(sensor::Sensor *s);
  void set_hysteresis(float h) { hysteresis_ = h; }
  // How long Home Assistant may be unreachable before HEAT treats the
  // temperature as lost and shuts the burner down. ESPHome keeps a sensor's
  // last value across a disconnect, so NaN alone doesn't cover this. 0 turns
  // the check off (for sensors read locally).
  void set_ha_timeout(uint32_t ms) { ha_timeout_ms_ = ms; }
  void set_heat_flame_level(number::Number *n) { heat_flame_level_ = n; }
  void set_heat_fan_level(number::Number *n) { heat_fan_level_ = n; }
  void set_heat_light_level(number::Number *n) { heat_light_level_ = n; }
  void set_heat_secondary_flame(switch_::Switch *s) { heat_secondary_flame_ = s; }

  // Accessors for the on-device climate editor — lets the UI reach the
  // backing config entities without re-resolving them through the
  // ProFlame2Component. Returns nullptr if the entity wasn't wired up.
  number::Number *get_heat_flame_level() const { return heat_flame_level_; }
  number::Number *get_heat_fan_level() const { return heat_fan_level_; }
  number::Number *get_heat_light_level() const { return heat_light_level_; }
  switch_::Switch *get_heat_secondary_flame() const { return heat_secondary_flame_; }

  void setup() override;
  void loop() override;
  float get_setup_priority() const override { return setup_priority::DATA; }
  climate::ClimateTraits traits() override;

 protected:
  void control(const climate::ClimateCall &call) override;
  void run_hysteresis_();
  void check_ha_link_();
  // Power, light, secondary and fan off, without letting the heat-mode values
  // replace the user's own light / secondary preferences.
  void shut_down_();
  // Someone else turned the power off: leave HEAT, or it would relight.
  void on_power_off_();
  void apply_fan_level_(uint8_t level);
  climate::ClimateFanMode level_to_fan_mode_(uint8_t level);

  // Read configured behaviors. Falls back to safe defaults if the optional
  // config entity wasn't wired up (or hasn't restored a value yet).
  uint8_t get_heat_flame_level_() const;
  uint8_t get_heat_fan_level_() const;
  uint8_t get_heat_light_level_() const;
  bool get_heat_secondary_flame_() const;

  static constexpr uint32_t EVAL_INTERVAL_MS = 5000;  // hysteresis tick

  ProFlame2Component *parent_{nullptr};
  sensor::Sensor *sensor_{nullptr};
  number::Number *heat_flame_level_{nullptr};
  number::Number *heat_fan_level_{nullptr};
  number::Number *heat_light_level_{nullptr};
  switch_::Switch *heat_secondary_flame_{nullptr};
  // After boot, how long a restored burner may stay lit waiting for the first
  // temperature. Used when ha_timeout_ms_ is 0.
  static constexpr uint32_t BOOT_GRACE_MS = 300000;

  float hysteresis_{0.5f};
  uint32_t ha_timeout_ms_{300000};
  uint32_t ha_last_seen_ms_{0};
  bool ha_lost_{false};
  bool feed_reported_{false};  // any value (NaN included) since boot

  bool shutting_down_{false};  // inside shut_down_()

  // Set while the burner is running because we lit it.
  bool heat_started_{false};
  uint8_t heat_light_applied_{0};
  bool heat_secondary_applied_{false};
  uint8_t user_light_{0};
  bool user_secondary_{true};

  uint32_t last_eval_ms_{0};
  bool first_eval_{true};
};

}  // namespace proflame2
}  // namespace esphome
