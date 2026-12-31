// Runs the real component, climate and pairing code against esphome_stub.h and
// checks what would go out over the air. Mostly: does the burner get switched
// off when it should, and does nothing light it by surprise. Also pairs from
// simulated remote signals.

#include "proflame2_cc1101.h"
#include "proflame2_climate.h"
#include "proflame2_entities.h"

#include <iostream>
#include <memory>

using namespace esphome;
using namespace esphome::proflame2;

using LearnState = ProFlame2Component::LearnState;

static int failures = 0;
#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::cout << "    FAILED line " << __LINE__ << ": " #cond "\n";        \
      failures++;                                                            \
    }                                                                        \
  } while (0)

struct Command {
  uint8_t cmd1, cmd2;
  bool power() const { return cmd1 & 1; }
  int light() const { return (cmd1 >> 4) & 7; }
  bool secondary() const { return cmd2 & 0x80; }
  int fan() const { return (cmd2 >> 4) & 7; }
  int flame() const { return cmd2 & 7; }
};

// Word n's data byte: 26 chips per word, data chips start at chip 4, and a 1 is
// sent as "10".
static uint8_t word_byte(const std::vector<uint8_t> &burst, size_t n) {
  uint8_t v = 0;
  for (size_t b = 0; b < 8; b++) {
    const size_t chip = n * 26 + 4 + b * 2;
    v = static_cast<uint8_t>((v << 1) | ((burst[chip / 8] >> (7 - chip % 8)) & 1));
  }
  return v;
}

static std::vector<Command> sent() {
  std::vector<Command> out;
  for (const auto &b : stub::radio.sent) out.push_back({word_byte(b, 3), word_byte(b, 4)});
  return out;
}
static size_t sent_count() { return stub::radio.sent.size(); }

// One powered-up device. Destroying it and making another is a reboot.
struct Device {
  ProFlame2Component radio;
  ProFlame2Climate climate;
  ProFlame2PowerSwitch power;
  ProFlame2SecondaryFlameSwitch secondary;
  ProFlame2FlameNumber flame;
  ProFlame2FanNumber fan;
  ProFlame2Light light_out;
  light::LightState light{&light_out};
  sensor::Sensor temperature;
  binary_sensor::BinarySensor problem;
  InternalGPIOPin gdo0;

  explicit Device(std::optional<climate::ClimateDeviceRestoreState> saved = {}) {
    radio.set_serial_number(0x123456);
    radio.set_gdo0_pin(&gdo0);
    radio.set_power_switch(&power);
    radio.set_secondary_flame_switch(&secondary);
    radio.set_flame_number(&flame);
    radio.set_fan_number(&fan);
    radio.set_light_state(&light);
    radio.set_radio_problem_sensor(&problem);
    power.set_parent(&radio);
    secondary.set_parent(&radio);
    flame.set_parent(&radio);
    fan.set_parent(&radio);
    light_out.set_parent(&radio);
    climate.set_parent(&radio);
    climate.set_sensor(&temperature);
    climate.saved = saved;
    radio.setup();
    climate.setup();
  }
  void run(uint32_t ms) {
    const uint64_t end = stub::now_us + ms * 1000ull;
    while (stub::now_us < end) {
      light.loop();
      radio.loop();
      climate.loop();
      stub::now_us += 1000;
    }
  }
  void heat(float target) { climate.call({climate::CLIMATE_MODE_HEAT, target, {}}); }
};

static void factory_reset() {
  stub::now_us = 1000000;
  stub::ram.clear();
  stub::flash.clear();
  stub::radio = {};
  api::api_server_instance.connected = true;
}
// Uptime restarts; only synced data survives a crash.
static void reboot() {
  stub::now_us = 1000000;
  stub::ram = stub::flash;
  stub::radio = {};
}

static void test_boot_is_silent() {
  factory_reset();
  Device d;
  d.run(20000);
  CHECK(sent_count() == 0);
  CHECK(!d.power.state);
}

static void test_off_is_always_sent() {
  factory_reset();
  Device d;
  d.run(1000);
  d.power.write_state(false);
  d.run(2000);
  CHECK(sent_count() == 1);
  CHECK(!sent().back().power());
  d.climate.mode = climate::CLIMATE_MODE_HEAT;
  d.climate.call({climate::CLIMATE_MODE_OFF, {}, {}});
  d.run(2000);
  CHECK(sent_count() == 2);
  CHECK(!sent().back().power());
}

static void test_power_survives_crash() {
  factory_reset();
  {
    Device d;
    d.run(1000);
    d.power.write_state(true);
    d.flame.control(3);
    d.radio.set_light_level(4);
    d.run(2000);
    CHECK(sent().back().power());
    global_preferences->sync();
  }
  reboot();
  {
    Device d;
    d.run(20000);
    CHECK(sent_count() == 0);
    CHECK(d.power.state);
    CHECK(d.radio.current_state_.flame_level == 3);
    CHECK(d.radio.current_state_.light_level == 4);
    CHECK(d.light.remote_values.is_on());
    d.power.write_state(false);
    d.run(2000);
    CHECK(sent_count() == 1);
    CHECK(!sent().back().power());
  }
  reboot();
  Device d;
  d.run(1000);
  CHECK(!d.power.state);
}

static void test_failed_off_is_not_recorded() {
  factory_reset();
  {
    Device d;
    d.run(1000);
    d.power.write_state(true);
    d.run(2000);
    stub::radio.dead = true;
    d.power.write_state(false);
    d.run(5000);
    CHECK(d.radio.warning);
  }
  reboot();
  Device d;
  d.run(1000);
  CHECK(d.power.state);  // the fireplace never heard OFF
}

static void test_stuck_radio_recovers() {
  factory_reset();
  Device d;
  d.run(1000);
  d.power.write_state(true);
  d.run(2000);
  const int resets = stub::radio.resets;
  stub::radio.stuck = true;
  d.power.write_state(false);
  d.run(6000);
  CHECK(stub::radio.resets > resets);
  CHECK(!sent().back().power());
  CHECK(!d.radio.warning);
}

static void test_underflow_is_flushed() {
  factory_reset();
  Device d;
  d.run(1000);
  d.power.write_state(true);
  d.run(2000);
  stub::radio.underflow_next = true;
  d.power.write_state(false);
  while (!d.radio.warning) d.run(1);
  CHECK(!stub::radio.underflow);  // the TX flush itself, before any reset
  d.run(3000);
  CHECK(!sent().back().power());
}

static void test_dead_radio_is_noticed() {
  // Broken wiring reads as all zeros or all ones, depending on the board.
  for (uint8_t floating : {uint8_t{0x00}, uint8_t{0xFF}}) {
    factory_reset();
    {
      Device d;
      d.power.write_state(true);
      d.run(2000);
      CHECK(sent_count() == 1);
      stub::radio.absent = true;
      stub::radio.floating = floating;
      d.power.write_state(false);
      d.run(10000);
      CHECK(d.radio.warning);
      CHECK(d.problem.state);
      global_preferences->sync();
    }
    {
      stub::ram = stub::flash;
      Device d;  // rebooted, still broken
      d.run(1000);
      CHECK(d.power.state);  // OFF never went out, so the burner may be lit
      CHECK(d.problem.state);
      d.power.write_state(false);
      d.run(3600000);
      stub::radio.absent = false;
      d.run(6000);
      CHECK(sent_count() == 2 && !sent().back().power());
      CHECK(!d.problem.state && !d.radio.warning);
    }
  }
}

static void test_brownout_is_repaired() {
  // Before a command: the settings must be back before anything is sent.
  factory_reset();
  Device d;
  d.run(1000);
  stub::radio.brownout();
  d.power.write_state(true);
  d.run(3000);
  CHECK(sent_count() == 1 && sent().back().power());
  CHECK(stub::radio.regs[CC1101_FREQ1] == 0x1D);
  // During a command: an idle chip with an empty FIFO isn't success.
  const size_t n = sent_count();
  d.power.write_state(false);
  while (!stub::radio.transmitting) d.radio.loop();
  stub::radio.brownout();
  d.run(3000);
  CHECK(sent_count() == n + 1 && !sent().back().power());
  // While idle: repaired without waiting for the next command.
  stub::radio.brownout();
  d.run(61000);
  CHECK(sent_count() == n + 1);
  CHECK(stub::radio.regs[CC1101_FREQ1] == 0x1D);
  CHECK(!d.problem.state);
}

static void test_undelivered_on_expires() {
  factory_reset();
  Device d;
  d.run(1000);
  stub::radio.absent = true;
  d.temperature.publish_state(18);
  d.heat(21);
  d.run(30000);
  CHECK(d.power.state);  // still trying
  d.run(40000);
  CHECK(!d.power.state);
  CHECK(d.climate.mode == climate::CLIMATE_MODE_OFF);
  // Wire reconnects much later: only OFF goes out.
  d.run(3600000);
  stub::radio.absent = false;
  d.run(60000);
  CHECK(sent_count() == 1 && !sent().back().power());

  // A burner that was already lit is left alone, whatever change got stuck.
  factory_reset();
  Device e;
  e.run(1000);
  e.power.write_state(true);
  e.run(2000);
  stub::radio.absent = true;
  e.flame.control(2);
  e.run(300000);
  CHECK(e.power.state);
  stub::radio.absent = false;
  e.run(6000);
  CHECK(sent().back().power() && sent().back().flame() == 2);
}

static void test_thermostat_cycle() {
  factory_reset();
  Device d;
  d.run(1000);
  d.radio.set_light_level(5);  // user preference while off
  d.temperature.publish_state(18);
  d.heat(21);
  d.run(3000);
  CHECK(sent().back().power());
  CHECK(sent().back().light() == 0);
  CHECK(!sent().back().secondary());
  d.temperature.publish_state(22);
  d.run(8000);
  CHECK(!sent().back().power());
  CHECK(sent().back().fan() == 0);
  d.climate.call({climate::CLIMATE_MODE_OFF, {}, {}});
  d.power.write_state(true);
  d.run(3000);
  CHECK(sent().back().light() == 5);   // user's settings are back
  CHECK(sent().back().secondary());
}

static void test_power_off_stops_thermostat() {
  constexpr uint32_t MINUTE = 60000;
  // Burner lit by the thermostat, room still cold.
  factory_reset();
  {
    Device d;
    d.run(1000);
    d.radio.set_light_level(5);
    d.temperature.publish_state(18);
    d.heat(21);
    d.run(3000);
    CHECK(sent().back().power());
    const size_t n = sent_count();
    d.power.write_state(false);
    d.run(30 * MINUTE);
    CHECK(sent_count() == n + 1 && !sent().back().power());
    CHECK(sent().back().fan() == 0);
    CHECK(d.climate.mode == climate::CLIMATE_MODE_OFF);
    CHECK(d.climate.action == climate::CLIMATE_ACTION_OFF);
    // Turning power on by hand doesn't bring the thermostat back.
    d.power.write_state(true);
    d.temperature.publish_state(25);
    d.run(MINUTE);
    CHECK(sent().back().power() && sent().back().light() == 5);
    CHECK(d.climate.mode == climate::CLIMATE_MODE_OFF);
  }
  // Pressed between cycles, with the burner already off.
  factory_reset();
  Device d;
  d.run(1000);
  d.temperature.publish_state(18);
  d.heat(21);
  d.run(3000);
  d.temperature.publish_state(22);
  d.run(8000);
  CHECK(!sent().back().power());
  CHECK(d.climate.mode == climate::CLIMATE_MODE_HEAT);  // its own off doesn't count
  d.power.write_state(false);
  d.temperature.publish_state(15);
  d.run(30 * MINUTE);
  CHECK(!sent().back().power());
  CHECK(d.climate.mode == climate::CLIMATE_MODE_OFF);
}

static void test_unavailable_sensor_shuts_down() {
  factory_reset();
  Device d;
  d.run(1000);
  d.temperature.publish_state(18);
  d.heat(21);
  d.run(3000);
  d.temperature.publish_state(NAN);
  d.run(8000);
  CHECK(!sent().back().power());
}

static void test_ha_outage_shuts_down() {
  factory_reset();
  Device d;
  d.run(1000);
  d.temperature.publish_state(18);
  d.heat(21);
  d.run(10000);
  api::api_server_instance.connected = false;
  d.run(240000);
  CHECK(sent().back().power());  // short outages are ridden out
  d.run(70000);
  CHECK(!sent().back().power());
  // Reconnecting must not relight from the old reading...
  const size_t n = sent_count();
  api::api_server_instance.connected = true;
  d.run(20000);
  CHECK(sent_count() == n);
  // ...but a fresh one may.
  d.temperature.publish_state(18);
  d.run(8000);
  CHECK(sent().back().power());
}

static void test_ha_timeout_can_be_disabled() {
  factory_reset();
  Device d;
  d.climate.set_ha_timeout(0);
  d.run(1000);
  d.temperature.publish_state(18);
  d.heat(21);
  api::api_server_instance.connected = false;
  d.run(3600000);
  CHECK(sent().back().power());
}

static void test_reboot_while_heating() {
  factory_reset();
  const climate::ClimateDeviceRestoreState saved{climate::CLIMATE_MODE_HEAT, 21};
  auto light_it = [] {
    Device d;
    d.run(1000);
    d.temperature.publish_state(18);
    d.heat(21);
    d.run(3000);
    CHECK(sent().back().power());
  };
  // Reading arrives: carry on, no off/on cycle, and still stop at target.
  light_it();
  reboot();
  {
    Device d{saved};
    d.run(30000);
    d.temperature.publish_state(18);
    d.run(30000);
    CHECK(sent_count() == 0);
    d.temperature.publish_state(22);
    d.run(8000);
    CHECK(sent_count() == 1 && !sent().back().power());
  }
  // No reading ever arrives: shut down.
  factory_reset();
  light_it();
  reboot();
  api::api_server_instance.connected = false;
  Device d{saved};
  d.run(320000);
  CHECK(sent_count() >= 1 && !sent().back().power());
}

static void test_off_cancels_pairing() {
  factory_reset();
  Device d;
  d.run(1000);
  d.power.write_state(true);
  d.run(2000);
  d.radio.learn_start();
  CHECK(d.radio.get_learn_state() == LearnState::kListening);
  d.run(1000);
  d.power.write_state(false);
  d.run(2000);
  CHECK(d.radio.get_learn_state() == LearnState::kIdle);
  CHECK(!sent().back().power());
}

static void test_pairing_timeout_releases_radio() {
  factory_reset();
  Device d;
  d.run(1000);
  d.radio.learn_start();
  const int resets = stub::radio.resets;
  d.run(62000);
  CHECK(d.radio.get_learn_state() == LearnState::kFailed);
  CHECK(stub::radio.resets == resets + 1);
  d.power.write_state(true);
  d.run(2000);
  CHECK(sent_count() == 1 && sent().back().power());
}

// Presses a button on a remote near the device: 5 copies as edges on GDO0.
static void press(Device &d, const PacketFields &f) {
  uint8_t bytes[kExtendedPacketBytes];
  const size_t n = encode_packet(f, bytes);
  bool level = false;
  auto chip = [&](bool c) {
    if (c != level) {
      d.gdo0.edge(c);
      level = c;
    }
    stub::now_us += ProFlame2Decoder::kHalfBitUs;
  };
  for (int copy = 0; copy < 5; copy++) {
    for (size_t i = 0; i < n * 8; i++) chip((bytes[i / 8] >> (7 - i % 8)) & 1);
    for (int i = 0; i < 10; i++) chip(false);
    d.radio.loop();
  }
  stub::now_us += 20000;
  d.gdo0.edge(true);  // noise after the burst
  stub::now_us += 300;
  d.gdo0.edge(false);
  d.run(200);
}

static PacketFields remote(PacketFormat format, uint8_t cmd1, uint8_t cmd2) {
  PacketFields f;
  f.format = format;
  f.serial = 0xC0FFEE;
  f.cmd1 = cmd1;
  f.cmd2 = cmd2;
  f.c1 = 3; f.d1 = 9; f.c2 = 12; f.d2 = 6;
  return f;
}

static std::vector<uint8_t> first_copy(size_t n) {
  const auto &b = stub::radio.sent.back();
  return {b.begin(), b.begin() + static_cast<long>(n)};
}

static void test_pair_legacy() {
  factory_reset();
  Device d;
  d.run(1000);
  d.radio.learn_start();
  press(d, remote(PacketFormat::kLegacy, 0x01, 0x16));
  // One press can't validate the ECC constants.
  CHECK(d.radio.get_learn_state() == LearnState::kCapturing);
  press(d, remote(PacketFormat::kLegacy, 0x11, 0x16));
  press(d, remote(PacketFormat::kLegacy, 0x11, 0x15));
  CHECK(d.radio.get_learn_state() == LearnState::kConverged);
  CHECK(d.radio.learn_confirm());
  CHECK(!d.radio.is_extended_format());
  d.run(3000);
  d.power.write_state(true);
  d.run(3000);
  uint8_t want[kExtendedPacketBytes];
  const auto c = sent().back();
  const size_t n = encode_packet(remote(PacketFormat::kLegacy, c.cmd1, c.cmd2), want);
  CHECK(stub::radio.sent.back().size() == 125);
  CHECK(first_copy(n) == std::vector<uint8_t>(want, want + n));
}

static void test_pair_extended() {
  factory_reset();
  {
    Device d;
    d.run(1000);
    d.radio.learn_start();
    press(d, remote(PacketFormat::kExtended, 0x09, 0x16));  // bit 3 set
    CHECK(d.radio.get_learn_state() == LearnState::kConverged);
    CHECK(d.radio.learn_confirm());
  }
  reboot();
  Device d;
  CHECK(d.radio.is_extended_format());
  CHECK(d.radio.get_serial_number() == 0xC0FFEE);
  d.run(1000);
  d.power.write_state(true);
  d.run(3000);
  CHECK(sent().back().power());
  CHECK(sent().back().cmd1 & 0x08);
  uint8_t want[kExtendedPacketBytes];
  const auto c = sent().back();
  const size_t n = encode_packet(remote(PacketFormat::kExtended, c.cmd1, c.cmd2), want);
  CHECK(stub::radio.sent.back().size() == 170);
  CHECK(first_copy(n) == std::vector<uint8_t>(want, want + n));
  d.power.write_state(false);
  d.run(3000);
  CHECK(!sent().back().power());
}

static void test_resend() {
  constexpr uint32_t MINUTE = 60000;
  // Off by default.
  factory_reset();
  {
    Device d;
    d.power.write_state(true);
    d.run(120 * MINUTE);
    CHECK(sent_count() == 1);
  }
  factory_reset();
  {
    Device d;
    d.radio.set_resend_interval(10 * MINUTE);
    d.run(30 * MINUTE);
    CHECK(sent_count() == 0);
    d.power.write_state(true);
    d.run(35 * MINUTE);
    CHECK(sent_count() == 4 && sent().back().power());
    global_preferences->sync();
  }
  reboot();
  // A burner that is only remembered as on is never resent: it may have been
  // turned off at the wall since.
  Device d;
  d.radio.set_resend_interval(10 * MINUTE);
  d.run(60 * MINUTE);
  CHECK(d.power.state && sent_count() == 0);
  d.power.write_state(false);
  d.run(60 * MINUTE);
  CHECK(sent_count() == 1 && !sent().back().power());
}

int main() {
  const std::pair<const char *, void (*)()> tests[] = {
      {"boot transmits nothing", test_boot_is_silent},
      {"OFF is always sent", test_off_is_always_sent},
      {"burner state survives a crash", test_power_survives_crash},
      {"an OFF that never went out isn't recorded", test_failed_off_is_not_recorded},
      {"stuck radio is reset and OFF resent", test_stuck_radio_recovers},
      {"FIFO underflow is flushed and OFF resent", test_underflow_is_flushed},
      {"dead radio is noticed", test_dead_radio_is_noticed},
      {"brownout is repaired", test_brownout_is_repaired},
      {"undelivered ON expires", test_undelivered_on_expires},
      {"thermostat cycle keeps user settings", test_thermostat_cycle},
      {"power OFF also stops the thermostat", test_power_off_stops_thermostat},
      {"unavailable sensor shuts down", test_unavailable_sensor_shuts_down},
      {"HA outage shuts down", test_ha_outage_shuts_down},
      {"ha_timeout 0 disables the check", test_ha_timeout_can_be_disabled},
      {"reboot while heating", test_reboot_while_heating},
      {"OFF cancels pairing", test_off_cancels_pairing},
      {"pairing timeout frees the radio", test_pairing_timeout_releases_radio},
      {"pair with a legacy remote", test_pair_legacy},
      {"pair with an extended remote", test_pair_extended},
      {"resend interval", test_resend},
  };
  for (const auto &[name, fn] : tests) {
    const int before = failures;
    std::cout << name << "\n";
    fn();
    std::cout << (failures == before ? "  ok\n" : "  FAIL\n");
  }
  return failures == 0 ? 0 : 1;
}
