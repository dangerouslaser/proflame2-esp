#pragma once

// Intentionally avoid <esphome.h> here: the aggregate header drags in every
// component (including proflame2_climate.h), which would create a circular
// include chain because proflame2_climate.h depends on this file's
// ProFlame2Component definition. Use explicit per-component includes instead.
#include "esphome/core/component.h"
#include "esphome/core/gpio.h"
#include "esphome/core/hal.h"
#include "esphome/components/spi/spi.h"
#include "esphome/components/binary_sensor/binary_sensor.h"
#include "esphome/components/switch/switch.h"
#include "esphome/components/light/light_state.h"
#include "esphome/components/number/number.h"
#include "esphome/components/text_sensor/text_sensor.h"
#include "esphome/core/preferences.h"
#include "proflame2_cc1101_regs.h"
#include "proflame2_decode.h"
#include <atomic>
#include <cstdint>
#include <functional>

namespace esphome {
namespace proflame2 {

class ProFlame2Climate;  // forward decl — defined in proflame2_climate.h

// Radio mode — selects which CC1101 register subset is applied. The chip
// itself has more states (FSTXON, CALIBRATE, etc.); we only ever drive it
// between idle, transmit-ready, and receive-ready.
enum class RadioMode : uint8_t { kIdle, kTx, kRx };

// Single edge captured by the RX ISR. timestamp_us comes from micros() at the
// time of the edge; level is the GDO0 logic level *after* the edge.
struct ProFlame2RxPulse {
  uint32_t timestamp_us;
  bool level;
};

// ProFlame 2 packet structure
struct ProFlame2Command {
  bool pilot_cpi;        // 0=IPI, 1=CPI
  uint8_t light_level;   // 0-6
  bool power;

  bool secondary_flame;
  uint8_t fan_level;     // 0-6
  bool aux_power;
  uint8_t flame_level;   // 0-6
};

// Persistent state written by the on-device learn-mode pairing flow. When a
// valid blob is present in NVS, its serial + ECC constants override the
// YAML-seeded defaults at boot. See README "Pairing your remote".
struct ProFlame2LearnedState {
  static constexpr uint16_t kCurrentVersion = 1;
  static constexpr uint16_t kFlagValid = 0x0001;
  static constexpr uint16_t kFlagExtended = 0x0002;  // 10-word remote; no ECC

  uint16_t version;
  uint16_t flags;
  uint32_t serial;          // 24-bit serial in low bits
  uint8_t  c1, d1, c2, d2;  // ECC constants, low 4 bits used
  uint8_t  cmd1_extra;      // see cmd1_extra_
  uint8_t  reserved[5];     // forward-compat slack
  uint32_t crc32;           // CRC-32/ISO-HDLC over all preceding bytes
} __attribute__((packed));
static_assert(sizeof(ProFlame2LearnedState) == 22,
              "ProFlame2LearnedState layout must remain 22 bytes for NVS compat");

// Last command the radio finished sending, kept in NVS so a reboot doesn't
// make us believe a lit burner is off. Written by persist_state_().
struct ProFlame2SavedState {
  static constexpr uint16_t kCurrentVersion = 1;

  uint16_t version;
  uint8_t cmd1;              // same bit layout as on the wire
  uint8_t cmd2;
  uint8_t remembered_light;
  uint8_t remembered_secondary;
  uint8_t reserved[6];
  uint32_t crc32;            // CRC-32/ISO-HDLC over all preceding bytes
} __attribute__((packed));
static_assert(sizeof(ProFlame2SavedState) == 16,
              "ProFlame2SavedState layout must remain 16 bytes for NVS compat");

class ProFlame2Component : public Component,
                           public spi::SPIDevice<spi::BIT_ORDER_MSB_FIRST,
                                                 spi::CLOCK_POLARITY_LOW,
                                                 spi::CLOCK_PHASE_LEADING,
                                                 spi::DATA_RATE_1MHZ> {
 public:
  ProFlame2Component() {}

  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::HARDWARE; }

  // Configuration methods
  void set_serial_number(uint32_t serial) { this->serial_number_ = serial; }
  void set_gdo0_pin(GPIOPin *pin) { this->gdo0_pin_ = pin; }

  // Board-quirk pins for the LilyGo T-Embed CC1101. Optional — generic ESP32 +
  // breakout boards leave these unset and the component skips them.
  //   pwr_en_pin  : GPIO15 on T-Embed. Drive HIGH to power the CC1101 rail.
  //                 Without this, all SPI register reads return 0x00.
  //   ant_sw0_pin : GPIO48 on T-Embed. RF antenna switch control 0.
  //   ant_sw1_pin : GPIO47 on T-Embed. RF antenna switch control 1.
  // For the 314.973 MHz ProFlame band: SW1=HIGH, SW0=LOW (315 MHz routing).
  void set_pwr_en_pin(GPIOPin *pin) { this->pwr_en_pin_ = pin; }
  void set_ant_sw0_pin(GPIOPin *pin) { this->ant_sw0_pin_ = pin; }
  void set_ant_sw1_pin(GPIOPin *pin) { this->ant_sw1_pin_ = pin; }
  // ECC pairing constants. (c1, d1) are used to compute err1 from cmd1,
  // (c2, d2) are used to compute err2 from cmd2. These are remote-specific —
  // a different fireplace pairing will require different values. See README.
  void set_ecc_constants(uint8_t c1, uint8_t d1, uint8_t c2, uint8_t d2) {
    this->ecc_c1_ = c1 & 0x0F;
    this->ecc_d1_ = d1 & 0x0F;
    this->ecc_c2_ = c2 & 0x0F;
    this->ecc_d2_ = d2 & 0x0F;
  }
  // Newer remotes send a longer packet that also carries temperatures and has
  // no per-remote constants. Pairing detects this by itself.
  void set_extended_format(bool extended) {
    this->format_ = extended ? PacketFormat::kExtended : PacketFormat::kLegacy;
  }
  bool is_extended_format() const { return this->format_ == PacketFormat::kExtended; }
  // Repeat the last command this often while the burner is on; 0 = never. Some
  // fireplaces shut down after an hour of silence. Only starts after an ON has
  // been sent since boot, so a restored state can't relight anything.
  void set_resend_interval(uint32_t ms) { this->resend_interval_ms_ = ms; }

  // Control methods
  // Always transmits, even when the cached state already matches: we get no
  // acknowledgement from the fireplace, so the cache can be wrong and an
  // explicit OFF must never be swallowed. OFF also aborts an active learn
  // flow, which would otherwise hold TX.
  void set_power(bool state);
  // Called at the start of every set_power(false), whoever asked for it.
  void set_on_power_off(std::function<void()> f) { this->on_power_off_ = std::move(f); }
  void set_pilot_mode(bool cpi_mode);
  void set_flame_level(uint8_t level);
  void set_fan_level(uint8_t level);
  void set_light_level(uint8_t level);
  void set_aux_power(bool state);
  void set_secondary_flame(bool state);
  void queue_send();
  // True while commands can't reach the fireplace because of the radio.
  bool has_radio_problem() const { return this->radio_problem_; }
  void set_radio_problem_sensor(binary_sensor::BinarySensor *s) {
    this->radio_problem_sensor_ = s;
  }
  // False until the first loop() has pushed the restored state to the
  // entities. The light ignores its own boot-time writes until then.
  bool entities_synced() const { return this->entities_synced_; }

  // Switch components
  void set_power_switch(switch_::Switch *sw) { this->power_switch_ = sw; }
  void set_pilot_switch(switch_::Switch *sw) { this->pilot_switch_ = sw; }
  void set_aux_switch(switch_::Switch *sw) { this->aux_switch_ = sw; }
  void set_secondary_flame_switch(switch_::Switch *sw) {
    this->secondary_flame_switch_ = sw;
  }

  // Number components for levels
  void set_flame_number(number::Number *num) { this->flame_number_ = num; }
  void set_fan_number(number::Number *num) { this->fan_number_ = num; }
  // Light entity (replaces the old light Number); set by codegen so the parent
  // can force the light off when the fireplace powers down.
  void set_light_state(light::LightState *state) { this->light_state_ = state; }
  // Climate entity (optional). Lets the parent notify climate of manual
  // power/mode changes so it can re-publish action.
  void set_climate(ProFlame2Climate *clim) { this->climate_ = clim; }
  // Read-only access for the on-device UI's climate editor. Null is fine —
  // the UI hides the climate field on builds without a climate block.
  ProFlame2Climate *get_climate() const { return this->climate_; }

  // Read-only diagnostic text sensors that surface the active pairing
  // identity (serial, ECC constants, source) to Home Assistant. All three
  // are optional; whichever are wired get populated by
  // publish_diagnostic_sensors_() at setup() and after each learn commit.
  void set_serial_number_sensor(text_sensor::TextSensor *ts) {
    this->serial_number_sensor_ = ts;
  }
  void set_ecc_constants_sensor(text_sensor::TextSensor *ts) {
    this->ecc_constants_sensor_ = ts;
  }
  void set_pairing_source_sensor(text_sensor::TextSensor *ts) {
    this->pairing_source_sensor_ = ts;
  }

  // RX capture (async serial mode). The ISR pushes (timestamp_us, level)
  // pairs into a lock-free ring buffer; service_rx_() drains it in loop()
  // and feeds the decoder when a learn flow is active. Refuses to start
  // while a TX is queued or in flight; idempotent.
  void start_rx_capture();
  void stop_rx_capture();

  // Wipe the learned-state NVS blob and reboot. After the reboot,
  // load_learned_state_() returns false and the component falls back to the
  // YAML defaults set via set_serial_number / set_ecc_*. The reboot is the
  // simplest way to re-apply YAML values without tracking them separately.
  void clear_learned_state();
  bool is_rx_active() const { return this->rx_active_; }

  // ======== Learn-mode (on-device remote pairing) =======================
  enum class LearnState : uint8_t {
    kIdle,         // not capturing
    kListening,    // RX armed, no valid packet yet
    kCapturing,    // ≥1 valid packet captured, awaiting more
    kConverged,    // ≥3 consistent packets — awaiting user confirm
    kPersisted,    // saved to NVS — auto-clears back to kIdle after 2 s
    kFailed,       // timeout / mismatch — UI should prompt retry
  };

  // Bounded history of distinct cmd_byte values observed for one ECC axis
  // during a learn capture. Within one OEM-remote button press the radio
  // sends ~5 byte-identical repeats, so "N packets agree" is tautological
  // for a single press — only distinct cmd_bytes can validate that the
  // inversion formula actually fits this remote. Capped at 8 to keep the
  // candidate POD-sized; we only need ≥2 distinct values to converge.
  struct CmdHistory {
    static constexpr uint8_t kCap = 8;
    uint8_t seen[kCap]{};
    uint8_t distinct{0};

    bool contains(uint8_t v) const {
      for (uint8_t i = 0; i < this->distinct; i++) {
        if (this->seen[i] == v) return true;
      }
      return false;
    }
    void record(uint8_t v) {
      if (this->contains(v)) return;
      if (this->distinct < kCap) {
        this->seen[this->distinct++] = v;
      }
    }
    void seed(uint8_t v) {
      this->seen[0] = v;
      this->distinct = 1;
    }
  };

  struct LearnCandidate {
    PacketFormat format{PacketFormat::kLegacy};
    uint32_t serial{0};
    uint8_t c1{0}, d1{0}, c2{0}, d2{0};
    uint8_t cmd1_extra{0};
    uint8_t valid_packet_count{0};
    CmdHistory cmd1{};
    CmdHistory cmd2{};
  };

  // Begin learn: clears the candidate, starts RX, transitions to kListening.
  // No-op if already in any non-idle learn state — caller should learn_cancel
  // first.
  void learn_start();

  // Stops RX, returns to kIdle. Existing NVS values (if any) are NOT touched.
  void learn_cancel();

  // Commit the converged candidate to NVS. Only valid in kConverged; returns
  // false otherwise. Stops RX as a side effect; transient kPersisted state
  // auto-clears to kIdle after a short hold so the UI can render confirmation.
  bool learn_confirm();

  LearnState get_learn_state() const { return this->learn_state_; }
  const LearnCandidate &get_learn_candidate() const {
    return this->learn_candidate_;
  }

  // How many packets must agree before the candidate is presented to the
  // user for confirmation. Public so the UI can include it in its progress
  // indicator.
  static constexpr uint8_t kLearnMinPackets = 3;

  // Distinct cmd1 AND cmd2 values that must invert to the same (c, d) before
  // we'll converge. With 5 byte-identical repeats per button press, we need
  // ≥2 different presses that change cmd1 (power/light/pilot/thermostat) AND
  // ≥2 that change cmd2 (flame/fan/secondary/aux) before the inversion has
  // actually been validated against a varying input. UI surfaces both
  // distinct-counts so users know which side still needs a press.
  static constexpr uint8_t kLearnMinDistinctCmds = 2;

  // Where the active serial + ECC came from. UI uses this on the info screen.
  enum class ConfigSource : uint8_t { kYaml, kNvsLearned };
  ConfigSource get_config_source() const { return this->config_source_; }
  uint32_t get_serial_number() const { return this->serial_number_; }
  void get_ecc(uint8_t &c1, uint8_t &d1, uint8_t &c2, uint8_t &d2) const {
    c1 = this->ecc_c1_;
    d1 = this->ecc_d1_;
    c2 = this->ecc_c2_;
    d2 = this->ecc_d2_;
  }

  // moved from protected for debugging in yaml
  void send_strobe(uint8_t strobe);
  void write_register(uint8_t reg, uint8_t value);
  uint8_t read_status_register(uint8_t reg);
  uint8_t read_register(uint8_t reg);

  ProFlame2Command current_state_{};
  // Last non-zero light level seen while power was on, OR a level the
  // user pre-dialed via the UI while power was off. Restored by
  // set_power(true) so toggling the fireplace doesn't lose the user's
  // last brightness preference. Exposed via get_remembered_light_level()
  // so the UI can display "LIGHT 4" while editing in the off state.
  uint8_t remembered_light_level_{0};
  uint8_t get_remembered_light_level() const {
    return this->remembered_light_level_;
  }
  // Mirror of remembered_light_level_ for the binary secondary-flame
  // setting. Defaults to true so a fresh boot's first power-on lights
  // both burners as before. Updated by set_secondary_flame() while
  // power is on (when ON) or while power is off (any change), and
  // applied by set_power(true).
  bool remembered_secondary_flame_{true};
  bool get_remembered_secondary_flame() const {
    return this->remembered_secondary_flame_;
  }

 protected:
  void reset_cc1101();
  void configure_cc1101();
  // Equivalent to the radio-init sequence in setup(): SRES → configure_cc1101
  // → PA-table write. Use after learn-mode (which leaves RX-only registers
  // — FOCCFG, AGCCTRL2/1/0 — at envelope-detector values that the TX table
  // doesn't reset) so the next transmit is on a clean register set.
  void reinit_radio_();

  // NVS-backed learned-state load. Returns true if a valid blob was found and
  // its serial + ECC values applied (overriding YAML defaults).
  bool load_learned_state_();

  // Publish the current serial / ECC / source to the diagnostic text
  // sensors (if wired). Safe to call any time; no-op for unset sensors.
  void publish_diagnostic_sensors_();

  // current_state_ <-> NVS. persist_state_ skips unchanged blobs, and forces a
  // flash commit only when the power bit changes.
  bool restore_state_();
  void persist_state_(const ProFlame2Command &state);
  void publish_entities_();
  static uint8_t encode_cmd1_(const ProFlame2Command &s);
  static uint8_t encode_cmd2_(const ProFlame2Command &s);

  // Switch the CC1101 between idle, TX-ready, and RX-ready register sets.
  // Idempotent — re-applying the current mode is a no-op. Always strobes SIDLE
  // first so callers don't need to worry about prior chip state. Does NOT
  // strobe STX or SRX; callers initiate the actual transmit/receive.
  void set_radio_mode_(RadioMode mode);

  // RX ISR + service routine (implemented in proflame2_rx.cpp). The ISR is a
  // free function pointer (signature dictated by attach_interrupt) so it must
  // be a static method; it gets `this` via the user-data argument.
  static void IRAM_ATTR rx_isr_(ProFlame2Component *self);
  void service_rx_();

  // Learn-mode helpers (implemented in proflame2_learn.cpp).
  void service_learn_();
  // Leaves learn-mode for kFailed with the radio back in a transmit-ready
  // state. Every failure path must go through here.
  void learn_fail_();
  void on_packet_decoded_(const DecodedPacket &p);
  bool save_learned_state_(const LearnCandidate &c);

  // CRC-32/ISO-HDLC. Used by load_learned_state_ (validate) and
  // save_learned_state_ (stamp). Static so it has no `this` dependency.
  static uint32_t crc32_iso_(const uint8_t *data, size_t len);

  // Non-blocking TX state machine
  void transmit_command_();
  void start_tx_();
  void service_tx_();
  void fill_tx_fifo_(size_t free);
  void tx_failed_(const char *reason);

  // Whether the chip answers and still has our transmit settings. Only
  // meaningful in TX mode.
  bool radio_ok_();
  void check_idle_radio_();
  void set_radio_problem_(bool problem);

  // Hardware pins
  GPIOPin *gdo0_pin_{nullptr};
  // T-Embed CC1101 board-quirk pins. nullptr on generic ESP32 + breakout
  // hardware where the CC1101 has direct power and a fixed antenna.
  GPIOPin *pwr_en_pin_{nullptr};
  GPIOPin *ant_sw0_pin_{nullptr};
  GPIOPin *ant_sw1_pin_{nullptr};

  // Configuration
  uint32_t serial_number_{0x12345678};
  // ECC pairing constants — defaults match the dangerouslaser pairing (serial
  // 0x320A02). YAML can override; on-device learn-mode (when paired) overrides
  // both via NVS. See README "Pairing your remote".
  uint8_t ecc_c1_{0x08};
  uint8_t ecc_d1_{0x0E};
  uint8_t ecc_c2_{0x0B};
  uint8_t ecc_d2_{0x07};
  PacketFormat format_{PacketFormat::kLegacy};
  // Extended remotes only: cmd1 bit 3. Its meaning is unknown, so send back
  // whatever the real remote had there.
  uint8_t cmd1_extra_{0};

  // Resolved at setup() — distinguishes YAML-seeded values from values learned
  // on-device via the pairing flow and persisted to NVS. Enum is declared in
  // the public section above so other components (e.g. ProFlame2UI) can read
  // it via get_config_source().
  ConfigSource config_source_{ConfigSource::kYaml};
  ESPPreferenceObject pref_learned_;
  ESPPreferenceObject pref_state_;
  ProFlame2SavedState saved_state_{};
  bool entities_synced_{false};

  // Diagnostic text sensor exports (optional; nullptr when not wired in YAML).
  text_sensor::TextSensor *serial_number_sensor_{nullptr};
  text_sensor::TextSensor *ecc_constants_sensor_{nullptr};
  text_sensor::TextSensor *pairing_source_sensor_{nullptr};

  // Current CC1101 mode tracking. Initialized to kIdle; configure_cc1101()
  // sets it to kTx after the boot register write. Future RX driver flips
  // between kRx and kTx as needed.
  RadioMode radio_mode_{RadioMode::kIdle};

  // RX state — populated by start_rx_capture(); consumed by service_rx_().
  // The ring is a single-producer (ISR) / single-consumer (loop task) queue.
  // The indices are std::atomic so the ISR writing on one core and the loop
  // reading on the other core are properly synchronized — `volatile` was
  // only "atomic by accident" on single-core ESP32 and provides no memory
  // ordering guarantees against compiler reordering across the data write.
  // Pattern: producer (ISR) does relaxed-load tail / release-store head;
  // consumer (loop) does acquire-load head / relaxed-store tail. The release
  // on the head store pairs with the acquire on the head load to ensure the
  // ring slot's payload is visible to the consumer before it observes the
  // bumped head index.
  static constexpr size_t kRxRingSize = 1024;
  ProFlame2RxPulse rx_ring_[kRxRingSize]{};
  std::atomic<size_t> rx_ring_head_{0};
  std::atomic<size_t> rx_ring_tail_{0};
  std::atomic<uint32_t> rx_overflow_count_{0};
  ISRInternalGPIOPin gdo0_isr_pin_{};
  bool rx_isr_attached_{false};
  bool rx_active_{false};
  uint32_t rx_last_pulse_us_{0};

  // Learn-mode state machine.
  static constexpr uint32_t kLearnTimeoutMs = 60000;
  // TX is held while RX is active, so an unanswered confirm prompt has to
  // expire too.
  static constexpr uint32_t kLearnConfirmTimeoutMs = 60000;
  static constexpr uint32_t kLearnPersistedHoldMs = 2000;
  LearnState learn_state_{LearnState::kIdle};
  LearnCandidate learn_candidate_{};
  uint32_t learn_started_ms_{0};
  uint32_t learn_converged_ms_{0};
  uint32_t learn_persisted_ms_{0};
  ProFlame2Decoder learn_decoder_{};

  // Component references
  switch_::Switch *power_switch_{nullptr};
  switch_::Switch *pilot_switch_{nullptr};
  switch_::Switch *aux_switch_{nullptr};
  switch_::Switch *secondary_flame_switch_{nullptr};

  number::Number *flame_number_{nullptr};
  number::Number *fan_number_{nullptr};
  light::LightState *light_state_{nullptr};
  ProFlame2Climate *climate_{nullptr};

  bool spi_ready_{false};

  bool send_pending_{false};

  // Timing
  uint32_t last_transmission_{0};
  static constexpr uint32_t MIN_TRANSMISSION_INTERVAL = 200;
  static constexpr uint32_t FAILED_RETRY_INTERVAL = 5000;  // after 3 failures
  static constexpr uint32_t UNDELIVERED_ON_LIMIT = 60000;
  static constexpr uint32_t RADIO_CHECK_INTERVAL = 60000;

  // TX state
  enum TxState : uint8_t { TX_IDLE = 0, TX_RUNNING = 1, TX_ERROR = 2 };
  TxState tx_state_{TX_IDLE};
  ProFlame2Command tx_command_{};  // state encoded in the burst being sent
  std::function<void()> on_power_off_;
  bool on_sent_since_boot_{false};  // the last completed burst said ON
  bool last_sent_on_{false};        // same, but remembered across reboots
  uint8_t tx_failures_{0};          // in a row
  uint32_t tx_failing_since_ms_{0};
  uint32_t last_radio_check_ms_{0};
  bool radio_problem_{false};
  binary_sensor::BinarySensor *radio_problem_sensor_{nullptr};
  uint32_t resend_interval_ms_{0};
  static constexpr uint8_t TX_REPEAT_TARGET = 5;   // 5 repeats like the real remote
  // PKTLEN is one byte, so a burst can't exceed 255 bytes.
  uint8_t tx_buf_[TX_REPEAT_TARGET * (kExtendedPacketBytes + 1)]{};
  size_t tx_len_{0};
  size_t tx_pos_{0};
  uint32_t tx_start_ms_{0};
};

}  // namespace proflame2
}  // namespace esphome
