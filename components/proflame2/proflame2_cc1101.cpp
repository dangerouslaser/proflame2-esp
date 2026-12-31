#include "proflame2_cc1101.h"
#include "proflame2_entities.h"
#include "esphome/core/log.h"
#include "esphome/core/helpers.h"

#include <cmath>
#include <cstring>

namespace esphome {
namespace proflame2 {

static const char *TAG = "proflame2";

// CRC-32/ISO-HDLC (IEEE 802.3, polynomial 0xEDB88320). Bitwise / no table:
// runs at most twice across the device's lifetime (boot load, learn confirm),
// so flash-size footprint matters more than throughput.
uint32_t ProFlame2Component::crc32_iso_(const uint8_t *data, size_t len) {
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (int j = 0; j < 8; j++) {
      crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1));
    }
  }
  return ~crc;
}

// CC1101 Configuration for 314.973 MHz OOK at 2400 baud — TX path.
// Identical to the original boot-time register set; renamed from CC1101_CONFIG
// when the RX register set was added in the same commit.
static const uint8_t CC1101_CONFIG_TX[][2] = {
    {CC1101_IOCFG0, 0x02},   {CC1101_FIFOTHR, 0x47}, {CC1101_PKTLEN, 125},
    {CC1101_PKTCTRL1, 0x00}, {CC1101_PKTCTRL0, 0x00}, {CC1101_FSCTRL1, 0x06},
    {CC1101_FREQ2, 0x0C},    {CC1101_FREQ1, 0x1D},   {CC1101_FREQ0, 0x89},
    {CC1101_MDMCFG4, 0xF6},   {CC1101_MDMCFG3, 0x83}, {CC1101_MDMCFG2, 0x30},
    {CC1101_MDMCFG1, 0x00},  {CC1101_MDMCFG0, 0xF8}, {CC1101_DEVIATN, 0x00},
    {CC1101_MCSM1, 0x00},     {CC1101_MCSM0, 0x04},   {CC1101_FREND1, 0x56},
    {CC1101_FREND0, 0x11},    {CC1101_FSCAL3, 0xEA},  {CC1101_FSCAL2, 0x2A},
    {CC1101_FSCAL1, 0x00},    {CC1101_FSCAL0, 0x11},  {CC1101_TEST2, 0x81},
    {CC1101_TEST1, 0x35},     {CC1101_TEST0, 0x09},
};

// CC1101 Configuration for 314.973 MHz OOK — RX path.
//
// Architecture: this is the rtl_433_ESP "raw OOK envelope detector" config.
// We deliberately set DATARATE far above the actual chip rate (17.24 kbaud
// instead of 2400) and widen RX bandwidth to 270 kHz so the CC1101 stops
// trying to do chip-rate clock recovery and just hands us the raw OOK
// envelope on GDO0. The ESP32 ISR then measures pulse widths in software
// against the real 416 µs chip time. This is robust to WiFi-induced jitter;
// the alternative — DATARATE=2400 with the chip's internal clock recovery —
// failed to converge in practice because clock-recovery sync drifted.
//
// Reference: github.com/NorthernMan54/rtl_433_ESP — same registers, same
// trick. Deltas vs TX config:
//   IOCFG0=0x0D   serial async data on GDO0
//   PKTCTRL0=0x30 async serial, no whitening, no CRC, infinite length
//   MCSM1=0x30    return to RX after RX, CCA disabled
//   MDMCFG4=0x69  CHANBW=270 kHz (CHANBW_E=1, CHANBW_M=2), DRATE_E=9
//   MDMCFG3=0x5C  DRATE_M=92 → bitrate ~17.24 kbaud
//   MDMCFG2=0x30  OOK, no sync search
//   FOCCFG=0x16   frequency offset compensation off (OOK doesn't use it)
//   AGCCTRL2=0xC7 max LNA gain, MAX_DVGA_GAIN=11, MAGN_TARGET=42 dB
//   AGCCTRL1=0x00 carrier-sense thresholds disabled
//   AGCCTRL0=0x91 16-sample magnitude averaging
static const uint8_t CC1101_CONFIG_RX[][2] = {
    {CC1101_IOCFG0, 0x0D},   {CC1101_FIFOTHR, 0x47}, {CC1101_PKTLEN, 125},
    {CC1101_PKTCTRL1, 0x00}, {CC1101_PKTCTRL0, 0x30}, {CC1101_FSCTRL1, 0x06},
    {CC1101_FREQ2, 0x0C},    {CC1101_FREQ1, 0x1D},   {CC1101_FREQ0, 0x89},
    {CC1101_MDMCFG4, 0x69},   {CC1101_MDMCFG3, 0x5C}, {CC1101_MDMCFG2, 0x30},
    {CC1101_MDMCFG1, 0x00},  {CC1101_MDMCFG0, 0xF8}, {CC1101_DEVIATN, 0x00},
    {CC1101_MCSM1, 0x30},     {CC1101_MCSM0, 0x04},
    {CC1101_FOCCFG, 0x16},
    {CC1101_AGCCTRL2, 0xC7}, {CC1101_AGCCTRL1, 0x00}, {CC1101_AGCCTRL0, 0x91},
    {CC1101_FREND1, 0x56},
    {CC1101_FREND0, 0x11},    {CC1101_FSCAL3, 0xEA},  {CC1101_FSCAL2, 0x2A},
    {CC1101_FSCAL1, 0x00},    {CC1101_FSCAL0, 0x11},  {CC1101_TEST2, 0x81},
    {CC1101_TEST1, 0x35},     {CC1101_TEST0, 0x09},
};

void ProFlame2Component::setup() {
  ESP_LOGCONFIG(TAG, "Setting up ProFlame 2 CC1101...");

  // T-Embed CC1101 board quirk: GPIO 15 gates the CC1101 supply and GPIOs 47/48
  // route the RF antenna switch. These must be driven BEFORE any SPI traffic;
  // otherwise the chip is unpowered and every register reads 0x00. The official
  // LilyGo example (examples/cc1101_send/cc1101_send.ino) does the same.
  if (this->pwr_en_pin_ != nullptr) {
    this->pwr_en_pin_->setup();
    this->pwr_en_pin_->pin_mode(gpio::FLAG_OUTPUT);
    this->pwr_en_pin_->digital_write(true);
    ESP_LOGCONFIG(TAG, "  PWR_EN driven HIGH (CC1101 supply)");
  }
  if (this->ant_sw1_pin_ != nullptr) {
    this->ant_sw1_pin_->setup();
    this->ant_sw1_pin_->pin_mode(gpio::FLAG_OUTPUT);
    this->ant_sw1_pin_->digital_write(true);   // 315 MHz: SW1=1
  }
  if (this->ant_sw0_pin_ != nullptr) {
    this->ant_sw0_pin_->setup();
    this->ant_sw0_pin_->pin_mode(gpio::FLAG_OUTPUT);
    this->ant_sw0_pin_->digital_write(false);  // 315 MHz: SW0=0
  }
  if (this->pwr_en_pin_ != nullptr || this->ant_sw0_pin_ != nullptr ||
      this->ant_sw1_pin_ != nullptr) {
    // Let the rail and the RF switch settle before SPI starts pinging the chip.
    delay(10);
  }

  this->spi_setup();
  this->spi_ready_ = true;

  if (this->gdo0_pin_ != nullptr) {
    this->gdo0_pin_->setup();
    this->gdo0_pin_->pin_mode(gpio::FLAG_INPUT);
  }

  this->reinit_radio_();
  this->set_radio_problem_(!this->radio_ok_());

  // NVS-backed learned state (serial + ECC) — overrides YAML when valid.
  this->load_learned_state_();
  this->publish_diagnostic_sensors_();

  // init state — flame and fan default to max so a "Power ON" out of the
  // box gives the fireplace a usable burner level + airflow without the
  // user having to dial them up first. Secondary flame defaults to ON
  // (mirroring the seed value of remembered_secondary_flame_). Light
  // stays 0 (it's the kind of thing you opt into per session), and
  // pilot/aux stay off.
  this->current_state_ = ProFlame2Command{
      .pilot_cpi = false,
      .light_level = 0,
      .power = false,
      .secondary_flame = true,
      .fan_level = 6,
      .aux_power = false,
      .flame_level = 6};
  // A reboot (OTA, crash, power blip) doesn't touch the fireplace, so carry on
  // from the last command it was sent. Nothing is transmitted here.
  this->restore_state_();

  ESP_LOGCONFIG(TAG, "ProFlame 2 setup complete");
}

void ProFlame2Component::loop() {
  if (!this->entities_synced_) {
    this->entities_synced_ = true;
    this->publish_entities_();
  }

  if (this->resend_interval_ms_ != 0 && this->on_sent_since_boot_ &&
      this->current_state_.power && !this->send_pending_ &&
      this->tx_state_ == TX_IDLE && !this->rx_active_ &&
      millis() - this->last_transmission_ >= this->resend_interval_ms_) {
    ESP_LOGD(TAG, "Repeating the last command");
    this->queue_send();
  }

  if (this->send_pending_) {
    const uint32_t now = millis();

    // A failed transmit leaves send_pending_ set, so the user's intent isn't
    // lost. Reset and reconfigure the chip before retrying: its settings may
    // be gone, and then no retry can succeed without it.
    const uint32_t retry_after =
        this->tx_failures_ < 3 ? MIN_TRANSMISSION_INTERVAL : FAILED_RETRY_INTERVAL;
    if (this->tx_state_ == TX_ERROR && now - this->last_transmission_ >= retry_after) {
      this->reinit_radio_();
      this->tx_state_ = TX_IDLE;
    }

    if (this->spi_ready_ && this->tx_state_ == TX_IDLE &&
        !this->rx_active_ &&
        (now - this->last_transmission_ >= MIN_TRANSMISSION_INTERVAL)) {
      this->send_pending_ = false;
      this->transmit_command_();
    }
  } else if (this->tx_state_ == TX_IDLE && this->radio_mode_ == RadioMode::kTx &&
             millis() - this->last_radio_check_ms_ >= RADIO_CHECK_INTERVAL) {
    // Find a fault before someone needs the radio.
    this->check_idle_radio_();
  }

  if (this->rx_active_) {
    this->service_rx_();
  }
  if (this->learn_state_ != LearnState::kIdle) {
    this->service_learn_();
  }

  if (this->tx_state_ == TX_RUNNING) {
    this->service_tx_();
    yield();
  } else if (this->rx_active_) {
    // Drain the RX ring frequently to avoid overflows during a packet burst
    // (~182 edges per 38 ms repetition).
    delay(1);
  } else {
    delay(10);
  }
}

void ProFlame2Component::dump_config() {
  ESP_LOGCONFIG(TAG, "ProFlame 2 CC1101:");
  if (!this->spi_ready_) {
    ESP_LOGW(TAG, "SPI not ready yet, skipping CC1101 reads");
    return;
  }
  const char *source = (this->config_source_ == ConfigSource::kNvsLearned)
                           ? "NVS v1 (learned)"
                           : "YAML";
  ESP_LOGCONFIG(TAG, "  Serial Number: 0x%08X (%s)",
                static_cast<unsigned>(this->serial_number_), source);
  if (this->is_extended_format()) {
    ESP_LOGCONFIG(TAG, "  Packet Format: extended (%s)", source);
  } else {
    ESP_LOGCONFIG(TAG, "  ECC: c1=0x%X d1=0x%X c2=0x%X d2=0x%X (%s)",
                  this->ecc_c1_, this->ecc_d1_, this->ecc_c2_, this->ecc_d2_,
                  source);
  }
  if (this->resend_interval_ms_ != 0) {
    ESP_LOGCONFIG(TAG, "  Resend Interval: %u s",
                  static_cast<unsigned>(this->resend_interval_ms_ / 1000));
  }
  if (this->gdo0_pin_ != nullptr) {
    LOG_PIN("  GDO0 Pin: ", this->gdo0_pin_);
  }

  const uint8_t partnum = this->read_status_register(0x30);
  const uint8_t version = this->read_status_register(0x31);
  ESP_LOGCONFIG(TAG, "  CC1101 Part Number: 0x%02X", partnum);
  ESP_LOGCONFIG(TAG, "  CC1101 Version: 0x%02X", version);

  const uint8_t f2 = this->read_register(CC1101_FREQ2);
  const uint8_t f1 = this->read_register(CC1101_FREQ1);
  const uint8_t f0 = this->read_register(CC1101_FREQ0);
  const uint8_t mdm2 = this->read_register(CC1101_MDMCFG2);
  const uint8_t pkt0 = this->read_register(CC1101_PKTCTRL0);
  const uint8_t fr0 = this->read_register(CC1101_FREND0);
  ESP_LOGCONFIG(TAG, "  FREQ: 0x%02X%02X%02X", f2, f1, f0);
  ESP_LOGCONFIG(TAG, "  MDMCFG2: 0x%02X (modulation/sync)", mdm2);
  ESP_LOGCONFIG(TAG, "  PKTCTRL0: 0x%02X (packet mode)", pkt0);
  ESP_LOGCONFIG(TAG, "  FREND0: 0x%02X (PA_POWER)", fr0);
}

void ProFlame2Component::write_register(uint8_t reg, uint8_t value) {
  this->enable();
  this->write_byte(reg);
  this->write_byte(value);
  this->disable();
}

uint8_t ProFlame2Component::read_register(uint8_t reg) {
  this->enable();
  this->write_byte(reg | 0x80);
  uint8_t value = this->read_byte();
  this->disable();
  return value;
}

uint8_t ProFlame2Component::read_status_register(uint8_t reg) {
  this->enable();
  this->write_byte(reg | 0xC0);
  uint8_t value = this->read_byte();
  this->disable();
  return value;
}

void ProFlame2Component::send_strobe(uint8_t strobe) {
  this->enable();
  this->write_byte(strobe);
  this->disable();
}

void ProFlame2Component::reset_cc1101() {
  delayMicroseconds(5);

  this->enable();
  delayMicroseconds(10);
  this->disable();
  delayMicroseconds(40);

  this->enable();
  this->write_byte(CC1101_SRES);
  this->disable();

  delay(2);
}

void ProFlame2Component::configure_cc1101() {
  for (size_t i = 0; i < sizeof(CC1101_CONFIG_TX) / sizeof(CC1101_CONFIG_TX[0]);
       i++) {
    this->write_register(CC1101_CONFIG_TX[i][0], CC1101_CONFIG_TX[i][1]);
  }

  this->send_strobe(CC1101_SIDLE);
  this->send_strobe(CC1101_SFTX);
  this->send_strobe(CC1101_SFRX);

  this->send_strobe(CC1101_SCAL);

  this->radio_mode_ = RadioMode::kTx;
  ESP_LOGD(TAG, "CC1101 configured for 314.973 MHz OOK at 2400 baud (TX)");
}

void ProFlame2Component::reinit_radio_() {
  this->reset_cc1101();

  delay(10);

  this->configure_cc1101();

  // PA table for OOK (OFF / ON). SRES wipes the per-index PA values to the
  // chip default (0xC0 at index 0), so we need to re-write our two-entry
  // table any time we SRES.
  uint8_t pa_table[8] = {0x00, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  ESP_LOGD(TAG, "Setting PA table for OOK");
  this->enable();
  this->write_byte(CC1101_PATABLE | 0x40);
  for (int i = 0; i < 8; i++) {
    this->write_byte(pa_table[i]);
  }
  this->disable();
}

bool ProFlame2Component::radio_ok_() {
  // With broken wiring or no power, every read is all zeros or all ones.
  const uint8_t version = this->read_status_register(CC1101_VERSION);
  if (version == 0x00 || version == 0xFF) {
    return false;
  }
  // After a brief loss of power the chip answers but is back on its defaults.
  // These registers all differ from their reset value.
  for (const auto &entry : CC1101_CONFIG_TX) {
    switch (entry[0]) {
      case CC1101_FREQ2:
      case CC1101_FREQ1:
      case CC1101_FREQ0:
      case CC1101_MDMCFG2:
      case CC1101_FREND0:
        if (this->read_register(entry[0]) != entry[1]) {
          return false;
        }
        break;
      default:
        break;
    }
  }
  return true;
}

void ProFlame2Component::check_idle_radio_() {
  this->last_radio_check_ms_ = millis();
  bool ok = this->radio_ok_();
  if (!ok) {
    this->reinit_radio_();
    ok = this->radio_ok_();
    if (ok) {
      ESP_LOGW(TAG, "Radio had lost its settings (power dip?); restored");
    }
  }
  this->set_radio_problem_(!ok);
}

void ProFlame2Component::set_radio_problem_(bool problem) {
  if (problem == this->radio_problem_) {
    return;
  }
  this->radio_problem_ = problem;
  if (problem) {
    ESP_LOGE(TAG, "Radio fault: commands aren't reaching the fireplace. Check "
                  "the CC1101's wiring and power");
    this->status_set_warning();
  } else {
    ESP_LOGI(TAG, "Radio is working again");
    this->status_clear_warning();
  }
  if (this->radio_problem_sensor_ != nullptr) {
    this->radio_problem_sensor_->publish_state(problem);
  }
}

void ProFlame2Component::set_radio_mode_(RadioMode mode) {
  if (this->radio_mode_ == mode) {
    return;
  }

  // Always idle and flush both FIFOs before reconfiguring. The chip rejects
  // register writes to certain addresses while RX/TX is active, and a stale
  // RX FIFO can otherwise survive an RX→Idle transition (only the non-Idle
  // branch used to flush, leaving any Idle stop with leftover bytes that
  // would corrupt a later read).
  this->send_strobe(CC1101_SIDLE);
  this->send_strobe(CC1101_SFTX);
  this->send_strobe(CC1101_SFRX);

  if (mode == RadioMode::kIdle) {
    this->radio_mode_ = mode;
    ESP_LOGD(TAG, "CC1101 mode: IDLE");
    return;
  }

  const uint8_t (*table)[2] = nullptr;
  size_t entries = 0;
  if (mode == RadioMode::kTx) {
    table = CC1101_CONFIG_TX;
    entries = sizeof(CC1101_CONFIG_TX) / sizeof(CC1101_CONFIG_TX[0]);
  } else {  // kRx
    table = CC1101_CONFIG_RX;
    entries = sizeof(CC1101_CONFIG_RX) / sizeof(CC1101_CONFIG_RX[0]);
  }

  for (size_t i = 0; i < entries; i++) {
    this->write_register(table[i][0], table[i][1]);
  }

  // Recalibrate the synthesizer for the new mode. Caller is responsible for
  // issuing STX or SRX when ready to actually transmit/receive.
  this->send_strobe(CC1101_SCAL);

  this->radio_mode_ = mode;
  ESP_LOGD(TAG, "CC1101 mode: %s", mode == RadioMode::kTx ? "TX" : "RX");
}

uint8_t ProFlame2Component::encode_cmd1_(const ProFlame2Command &s) {
  return (s.pilot_cpi ? 0x80 : 0x00) | ((s.light_level & 0x07) << 4) |
         (s.power ? 0x01 : 0x00);
}

uint8_t ProFlame2Component::encode_cmd2_(const ProFlame2Command &s) {
  return (s.secondary_flame ? 0x80 : 0x00) | ((s.fan_level & 0x07) << 4) |
         (s.aux_power ? 0x08 : 0x00) | (s.flame_level & 0x07);
}

void ProFlame2Component::transmit_command_() {
  ESP_LOGD(TAG,
           "State: Power=%d, Pilot=%s, Flame=%d, Fan=%d, Light=%d, Aux=%d, "
           "Secondary Flame=%d",
           this->current_state_.power,
           this->current_state_.pilot_cpi ? "CPI" : "IPI",
           this->current_state_.flame_level, this->current_state_.fan_level,
           this->current_state_.light_level, this->current_state_.aux_power,
           this->current_state_.secondary_flame);

  PacketFields fields;
  fields.format = this->format_;
  fields.serial = this->serial_number_;
  fields.cmd1 = encode_cmd1_(this->current_state_);
  fields.cmd2 = encode_cmd2_(this->current_state_);
  if (this->is_extended_format()) {
    fields.cmd1 |= this->cmd1_extra_;
  } else {
    fields.c1 = this->ecc_c1_;
    fields.d1 = this->ecc_d1_;
    fields.c2 = this->ecc_c2_;
    fields.d2 = this->ecc_d2_;
  }
  uint8_t encoded[kExtendedPacketBytes];
  const size_t single_len = encode_packet(fields, encoded);
  ESP_LOGD(TAG, "%s packet: serial=%06X cmd1=0x%02X cmd2=0x%02X",
           this->is_extended_format() ? "Extended" : "Legacy",
           static_cast<unsigned>(fields.serial), fields.cmd1, fields.cmd2);

  // One contiguous burst with all repeats, separated by silence. Together with
  // each packet's own padding that is 18 chips (legacy) or 12 (extended, as
  // the real remotes do).
  const size_t gap_len = this->is_extended_format() ? 1 : 2;
  const size_t repeats = TX_REPEAT_TARGET;
  const size_t total_len = repeats * (single_len + gap_len);
  static_assert(sizeof(this->tx_buf_) <= 255, "PKTLEN is 8 bits");
  memset(this->tx_buf_, 0, sizeof(this->tx_buf_));
  for (size_t r = 0; r < repeats; r++) {
    memcpy(this->tx_buf_ + r * (single_len + gap_len), encoded, single_len);
  }
  this->tx_len_ = total_len;

  // Record ON before sending and OFF only once it has gone out (service_tx_),
  // so a crash in between can leave us wrongly believing the burner is on, but
  // never wrongly believing it is off.
  this->tx_command_ = this->current_state_;
  if (this->tx_command_.power) {
    this->persist_state_(this->tx_command_);
  }

  this->start_tx_();
}

void ProFlame2Component::start_tx_() {
  // After learn-mode the chip may still be on the RX register set, which can't
  // send. Free when it is already in TX mode.
  this->set_radio_mode_(RadioMode::kTx);

  this->tx_pos_ = 0;
  this->tx_start_ms_ = millis();
  this->last_transmission_ = this->tx_start_ms_;
  if (!this->radio_ok_()) {
    this->tx_failed_("radio not responding or not configured");
    return;
  }
  this->tx_state_ = TX_RUNNING;

  // Fixed packet length
  this->write_register(CC1101_PKTLEN, static_cast<uint8_t>(this->tx_len_));

  // Clean start
  this->send_strobe(CC1101_SIDLE);
  this->send_strobe(CC1101_SFTX);

  // Manual calibration before TX
  this->send_strobe(CC1101_SCAL);
  delay(5);

  this->fill_tx_fifo_(64);
  this->send_strobe(CC1101_STX);
  delay(2);
  ESP_LOGD(TAG, "Sending %u bytes", static_cast<unsigned>(this->tx_len_));
}

void ProFlame2Component::fill_tx_fifo_(size_t free) {
  const size_t chunk = std::min(free, this->tx_len_ - this->tx_pos_);
  if (chunk == 0) {
    return;
  }
  this->enable();
  this->write_byte(CC1101_TXFIFO_BURST);
  for (size_t i = 0; i < chunk; i++) {
    this->write_byte(this->tx_buf_[this->tx_pos_ + i]);
  }
  this->disable();
  this->tx_pos_ += chunk;
}

void ProFlame2Component::service_tx_() {
  const uint8_t marc = this->read_status_register(CC1101_MARCSTATE) & 0x1F;
  const uint8_t txbytes_raw = this->read_status_register(CC1101_TXBYTES);
  const uint8_t txbytes = txbytes_raw & 0x7F;

  // A long loop iteration (display redraw, Wi-Fi) can starve the FIFO.
  if ((txbytes_raw & 0x80) != 0 || marc == 0x16) {
    this->tx_failed_("FIFO underflow");
    return;
  }
  if (millis() - this->tx_start_ms_ > 2000) {
    this->tx_failed_("timeout");
    return;
  }

  this->fill_tx_fifo_(txbytes >= 64 ? 0 : 64 - txbytes);

  // Done once everything was handed over, the FIFO is empty and the chip has
  // gone back to IDLE. A chip that lost power looks the same, hence the check.
  if (this->tx_pos_ < this->tx_len_ || txbytes != 0 || marc != 0x01) {
    return;
  }
  if (!this->radio_ok_()) {
    this->tx_failed_("radio lost power while sending");
    return;
  }
  ESP_LOGD(TAG, "TX complete");
  this->send_strobe(CC1101_SIDLE);
  this->send_strobe(CC1101_SFTX);
  this->tx_state_ = TX_IDLE;
  this->tx_failures_ = 0;
  this->last_radio_check_ms_ = millis();
  this->last_sent_on_ = this->tx_command_.power;
  this->on_sent_since_boot_ = this->tx_command_.power;
  this->persist_state_(this->tx_command_);
  this->set_radio_problem_(false);
  this->status_clear_warning();
}

void ProFlame2Component::tx_failed_(const char *reason) {
  const uint32_t now = millis();
  this->send_strobe(CC1101_SIDLE);
  this->send_strobe(CC1101_SFTX);
  this->tx_state_ = TX_ERROR;
  this->send_pending_ = true;  // loop() resets the radio and tries again
  if (this->tx_failures_ == 0) {
    this->tx_failing_since_ms_ = now;
  }
  if (this->tx_failures_ < 255) {
    this->tx_failures_++;
  }
  ESP_LOGW(TAG, "Transmit failed (%u in a row): %s", this->tx_failures_, reason);
  this->status_set_warning();
  if (this->tx_failures_ >= 3) {
    this->set_radio_problem_(true);
  }

  // OFF is retried for as long as it takes. An ON isn't: the burner must not
  // light hours later because a loose wire made contact. Doesn't apply if it
  // is already lit as far as we know.
  if (this->current_state_.power && !this->last_sent_on_ &&
      now - this->tx_failing_since_ms_ >= UNDELIVERED_ON_LIMIT) {
    ESP_LOGE(TAG, "Could not turn the fireplace on; giving up and sending OFF");
    this->set_power(false);
  }
}

void ProFlame2Component::queue_send() { this->send_pending_ = true; }

// Control methods
void ProFlame2Component::set_power(bool state) {
  if (!state && this->on_power_off_) {
    this->on_power_off_();
  }
  if (!state && this->rx_active_) {
    ESP_LOGW(TAG, "Power OFF requested during pairing; cancelling pairing");
    this->learn_cancel();
  }
  if (this->current_state_.power == state) {
    ESP_LOGI(TAG, "Power already %s; sending again", state ? "ON" : "OFF");
    if (this->power_switch_) {
      this->power_switch_->publish_state(state);
    }
    this->queue_send();
  } else {
    this->current_state_.power = state;
    if (this->power_switch_) {
      this->power_switch_->publish_state(state);
    }
    ESP_LOGI(TAG, "Power set to %s", state ? "ON" : "OFF");

    if (!state) {
      // Hardware reality: light + secondary flame don't function without
      // the burner running. Mirror that to HA/HomeKit by force-clearing
      // both whenever we power down. Stash the last *non-zero* light
      // level and the current secondary-flame state so set_power(true)
      // can restore the user's preference instead of dragging them back
      // to 0/OFF.
      if (this->current_state_.light_level != 0) {
        this->remembered_light_level_ = this->current_state_.light_level;
      }
      // Secondary flame: stash the user's current preference unconditionally.
      // Unlike the light (where 0 means "off, no remembered brightness to
      // preserve"), secondary is a binary preference where OFF is just as
      // valid a choice as ON — preserving the user's last toggle is the
      // correct semantic.
      this->remembered_secondary_flame_ = this->current_state_.secondary_flame;
      this->current_state_.light_level = 0;
      if (this->light_state_ != nullptr) {
        this->light_state_->turn_off().set_transition_length(0).perform();
      }
      this->current_state_.secondary_flame = false;
      if (this->secondary_flame_switch_) {
        this->secondary_flame_switch_->publish_state(false);
      }
    } else {
      // Restore the user's secondary-flame preference. Defaults to ON
      // (remembered_secondary_flame_ seeds true) so a fresh boot's first
      // power-on lights both burners. Callers that need a different
      // default (e.g. the climate honoring its heat_secondary_flame
      // config) still override by calling set_secondary_flame() AFTER
      // set_power(true).
      this->current_state_.secondary_flame = this->remembered_secondary_flame_;
      if (this->secondary_flame_switch_) {
        this->secondary_flame_switch_->publish_state(
            this->remembered_secondary_flame_);
      }
      // Restore the user's last non-zero light level so toggling power
      // round-trips cleanly. If they never had it on, this is a no-op.
      if (this->remembered_light_level_ != 0 &&
          this->current_state_.light_level == 0) {
        this->current_state_.light_level = this->remembered_light_level_;
        if (this->light_state_ != nullptr) {
          // Brightness 1..100% maps to fireplace levels 1..6 — same math
          // as ProFlame2Light::write_state, just inverted.
          const float brightness =
              static_cast<float>(this->remembered_light_level_) / 6.0f;
          auto call = this->light_state_->turn_on();
          call.set_brightness(brightness);
          call.set_transition_length(0);
          call.perform();
        }
      }
    }
    this->queue_send();
  }
}

void ProFlame2Component::set_pilot_mode(bool cpi_mode) {
  if (this->current_state_.pilot_cpi != cpi_mode) {
    this->current_state_.pilot_cpi = cpi_mode;
    if (this->pilot_switch_) {
      this->pilot_switch_->publish_state(cpi_mode);
    }
    ESP_LOGI(TAG, "Pilot mode set to %s", cpi_mode ? "CPI" : "IPI");
    this->queue_send();
  }
}

void ProFlame2Component::set_flame_level(uint8_t level) {
  if (level > 6) {
    level = 6;
  }
  if (this->current_state_.flame_level != level) {
    this->current_state_.flame_level = level;
    if (this->flame_number_) {
      this->flame_number_->publish_state(level);
    }
    ESP_LOGI(TAG, "Flame level set to %d", level);
    this->queue_send();
  }
}

void ProFlame2Component::set_fan_level(uint8_t level) {
  if (level > 6) {
    level = 6;
  }
  if (this->current_state_.fan_level != level) {
    this->current_state_.fan_level = level;
    if (this->fan_number_) {
      this->fan_number_->publish_state(level);
    }
    ESP_LOGI(TAG, "Fan level set to %d", level);
    this->queue_send();
  }
}

void ProFlame2Component::set_light_level(uint8_t level) {
  if (level > 6) {
    level = 6;
  }
  // Hardware constraint: the fireplace light only operates while the burner
  // is running. When power is off we still let the user pre-dial the level
  // they want — store it in remembered_light_level_ so set_power(true)
  // restores it later, but don't touch current_state_ (stays 0) and don't
  // turn the HA light entity on (the bulb genuinely isn't lit).
  if (!this->current_state_.power) {
    if (this->remembered_light_level_ != level) {
      this->remembered_light_level_ = level;
      ESP_LOGI(TAG, "Light level pre-set to %d (applies on next power-on)",
               level);
    }
    // Snap the HA light entity to off if it's somehow on — the bulb
    // physically can't be lit while power is off.
    if (level == 0 && this->light_state_ != nullptr &&
        this->light_state_->remote_values.is_on()) {
      this->light_state_->turn_off().set_transition_length(0).perform();
    }
    return;
  }
  if (this->current_state_.light_level != level) {
    this->current_state_.light_level = level;
    if (this->light_state_ != nullptr) {
      // Mirror level → light entity. brightness is level / 6 in 1/6 steps.
      auto call = this->light_state_->make_call();
      call.set_state(level > 0);
      if (level > 0) {
        call.set_brightness(static_cast<float>(level) / 6.0f);
      }
      call.set_transition_length(0);
      call.perform();
    }
    ESP_LOGI(TAG, "Light level set to %d", level);
    this->queue_send();
  }
}

// Light entity write_state: invoked when HA/HomeKit changes the light.
// Maps 0–1 brightness → 0–6 level. Hardware constraint: rejects control when
// the fireplace burner is off (the light literally can't be on without it).
void ProFlame2Light::write_state(light::LightState *state) {
  // Use the pre-gamma user-intended brightness, NOT current_values_as_brightness
  // (which applies the gamma curve and would compress level=2..6 down to ~1
  // through this round-trip: set_light_level → make_call → write_state).
  const bool is_on = state->remote_values.is_on();
  const float bright = state->remote_values.get_brightness();

  // LightState writes its own boot state before the parent has pushed the
  // restored level; acting on that would transmit at boot.
  if (this->parent_ == nullptr || !this->parent_->entities_synced()) {
    return;
  }

  // Gate on power: light only works while the fireplace is running.
  if (is_on && !this->parent_->current_state_.power) {
    ESP_LOGW(TAG, "Fireplace must be running to control the light; ignoring");
    state->turn_off().set_transition_length(0).perform();
    return;
  }

  uint8_t level = 0;
  if (is_on) {
    // brightness 0..1 → level 1..6 (round-half-up; brightness>0 is at least 1)
    int rounded = static_cast<int>(bright * 6.0f + 0.5f);
    if (rounded < 1) rounded = 1;
    if (rounded > 6) rounded = 6;
    level = static_cast<uint8_t>(rounded);
  }

  if (this->parent_->current_state_.light_level != level) {
    // Update hardware state directly without recursing into set_light_level()
    // (which would call back into this LightState and loop). Then queue a
    // transmit so the change propagates over RF.
    this->parent_->current_state_.light_level = level;
    ESP_LOGI(TAG, "Light level set to %d (from light entity)", level);
    this->parent_->queue_send();
  }
}

void ProFlame2Component::set_aux_power(bool state) {
  if (this->current_state_.aux_power != state) {
    this->current_state_.aux_power = state;
    if (this->aux_switch_) {
      this->aux_switch_->publish_state(state);
    }
    ESP_LOGI(TAG, "Aux power set to %s", state ? "ON" : "OFF");
    this->queue_send();
  }
}

void ProFlame2Component::set_secondary_flame(bool state) {
  // Hardware constraint: the secondary burner only operates while the
  // primary burner is running. When power is off we still let the user
  // pre-dial their preference for the next power-on — same model as
  // set_light_level. The HA toggle stays OFF in this case (since the
  // burner physically isn't lit) but remembered_secondary_flame_ tracks
  // intent.
  if (!this->current_state_.power) {
    if (this->remembered_secondary_flame_ != state) {
      this->remembered_secondary_flame_ = state;
      ESP_LOGI(TAG,
               "Secondary flame pre-set to %s (applies on next power-on)",
               state ? "ON" : "OFF");
    }
    if (!state && this->secondary_flame_switch_ &&
        this->secondary_flame_switch_->state) {
      this->secondary_flame_switch_->publish_state(false);
    }
    return;
  }
  if (this->current_state_.secondary_flame != state) {
    this->current_state_.secondary_flame = state;
    if (this->secondary_flame_switch_) {
      this->secondary_flame_switch_->publish_state(state);
    }
    ESP_LOGI(TAG, "Secondary flame set to %s", state ? "ON" : "OFF");
    this->queue_send();
  }
}

bool ProFlame2Component::load_learned_state_() {
  // Stable string-keyed hash so the NVS blob survives YAML node-id renames.
  this->pref_learned_ =
      global_preferences->make_preference<ProFlame2LearnedState>(
          fnv1_hash("proflame2_learned_v1"));

  ProFlame2LearnedState blob{};
  if (!this->pref_learned_.load(&blob)) {
    return false;
  }
  if (blob.version != ProFlame2LearnedState::kCurrentVersion) {
    ESP_LOGD(TAG, "Learned NVS blob version %u != %u; ignoring",
             blob.version, ProFlame2LearnedState::kCurrentVersion);
    return false;
  }
  if ((blob.flags & ProFlame2LearnedState::kFlagValid) == 0) {
    return false;
  }
  const size_t crc_len = sizeof(ProFlame2LearnedState) - sizeof(uint32_t);
  const uint32_t expected =
      crc32_iso_(reinterpret_cast<const uint8_t *>(&blob), crc_len);
  if (expected != blob.crc32) {
    ESP_LOGW(TAG,
             "Learned NVS blob CRC mismatch (got 0x%08X, expected 0x%08X); "
             "ignoring",
             static_cast<unsigned>(blob.crc32), static_cast<unsigned>(expected));
    return false;
  }

  this->serial_number_ = blob.serial & 0x00FFFFFFu;
  this->ecc_c1_ = blob.c1 & 0x0F;
  this->ecc_d1_ = blob.d1 & 0x0F;
  this->ecc_c2_ = blob.c2 & 0x0F;
  this->ecc_d2_ = blob.d2 & 0x0F;
  this->set_extended_format((blob.flags & ProFlame2LearnedState::kFlagExtended) != 0);
  this->cmd1_extra_ = blob.cmd1_extra & 0x08;
  this->config_source_ = ConfigSource::kNvsLearned;
  ESP_LOGI(TAG,
           "Loaded learned state from NVS: %s serial=0x%06X c1=0x%X d1=0x%X "
           "c2=0x%X d2=0x%X",
           this->is_extended_format() ? "extended" : "legacy",
           static_cast<unsigned>(this->serial_number_), this->ecc_c1_,
           this->ecc_d1_, this->ecc_c2_, this->ecc_d2_);
  return true;
}

bool ProFlame2Component::restore_state_() {
  this->pref_state_ = global_preferences->make_preference<ProFlame2SavedState>(
      fnv1_hash("proflame2_state_v1"));

  ProFlame2SavedState blob{};
  if (!this->pref_state_.load(&blob) ||
      blob.version != ProFlame2SavedState::kCurrentVersion) {
    return false;
  }
  const size_t crc_len = sizeof(ProFlame2SavedState) - sizeof(uint32_t);
  if (crc32_iso_(reinterpret_cast<const uint8_t *>(&blob), crc_len) != blob.crc32) {
    ESP_LOGW(TAG, "Saved fireplace state is corrupt; ignoring");
    return false;
  }

  auto level = [](uint8_t v) -> uint8_t { return v > 6 ? 6 : v; };
  this->current_state_ = ProFlame2Command{
      .pilot_cpi = (blob.cmd1 & 0x80) != 0,
      .light_level = level((blob.cmd1 >> 4) & 0x07),
      .power = (blob.cmd1 & 0x01) != 0,
      .secondary_flame = (blob.cmd2 & 0x80) != 0,
      .fan_level = level((blob.cmd2 >> 4) & 0x07),
      .aux_power = (blob.cmd2 & 0x08) != 0,
      .flame_level = level(blob.cmd2 & 0x07)};
  this->remembered_light_level_ = level(blob.remembered_light);
  this->remembered_secondary_flame_ = blob.remembered_secondary != 0;
  this->saved_state_ = blob;
  this->last_sent_on_ = this->current_state_.power;
  ESP_LOGI(TAG, "Restored last sent state: power=%s flame=%u fan=%u light=%u",
           this->current_state_.power ? "ON" : "OFF",
           this->current_state_.flame_level, this->current_state_.fan_level,
           this->current_state_.light_level);
  return true;
}

void ProFlame2Component::persist_state_(const ProFlame2Command &state) {
  ProFlame2SavedState blob{};
  blob.version = ProFlame2SavedState::kCurrentVersion;
  blob.cmd1 = encode_cmd1_(state);
  blob.cmd2 = encode_cmd2_(state);
  blob.remembered_light = this->remembered_light_level_;
  blob.remembered_secondary = this->remembered_secondary_flame_ ? 1 : 0;
  blob.crc32 = crc32_iso_(reinterpret_cast<const uint8_t *>(&blob),
                          sizeof(ProFlame2SavedState) - sizeof(uint32_t));
  if (memcmp(&blob, &this->saved_state_, sizeof(blob)) == 0) {
    return;
  }
  const bool power_changed = ((blob.cmd1 ^ this->saved_state_.cmd1) & 0x01) != 0;
  if (!this->pref_state_.save(&blob)) {
    ESP_LOGW(TAG, "Could not save fireplace state");
    return;
  }
  this->saved_state_ = blob;
  // Level tweaks can wait for ESPHome's periodic flush; the power bit can't.
  if (power_changed) {
    global_preferences->sync();
  }
}

void ProFlame2Component::publish_entities_() {
  const auto &s = this->current_state_;
  if (this->power_switch_) this->power_switch_->publish_state(s.power);
  if (this->pilot_switch_) this->pilot_switch_->publish_state(s.pilot_cpi);
  if (this->aux_switch_) this->aux_switch_->publish_state(s.aux_power);
  if (this->secondary_flame_switch_) {
    // The burner isn't lit while power is off, whatever the next-on default is.
    this->secondary_flame_switch_->publish_state(s.power && s.secondary_flame);
  }
  if (this->radio_problem_sensor_) {
    this->radio_problem_sensor_->publish_state(this->radio_problem_);
  }
  if (this->flame_number_) this->flame_number_->publish_state(s.flame_level);
  if (this->fan_number_) this->fan_number_->publish_state(s.fan_level);
  if (this->light_state_ != nullptr) {
    auto call = this->light_state_->make_call();
    call.set_state(s.light_level > 0);
    if (s.light_level > 0) {
      call.set_brightness(static_cast<float>(s.light_level) / 6.0f);
    }
    call.set_transition_length(0);
    call.perform();
  }
}

void ProFlame2Component::publish_diagnostic_sensors_() {
  if (this->serial_number_sensor_ != nullptr) {
    char buf[12];
    snprintf(buf, sizeof(buf), "0x%06X",
             static_cast<unsigned>(this->serial_number_ & 0x00FFFFFFu));
    this->serial_number_sensor_->publish_state(buf);
  }
  if (this->ecc_constants_sensor_ != nullptr) {
    char buf[40] = "not used (extended remote)";
    if (!this->is_extended_format()) {
      snprintf(buf, sizeof(buf), "c1=0x%X d1=0x%X c2=0x%X d2=0x%X",
               this->ecc_c1_, this->ecc_d1_, this->ecc_c2_, this->ecc_d2_);
    }
    this->ecc_constants_sensor_->publish_state(buf);
  }
  if (this->pairing_source_sensor_ != nullptr) {
    const char *source =
        (this->config_source_ == ConfigSource::kNvsLearned) ? "NVS (learned)"
                                                            : "YAML";
    this->pairing_source_sensor_->publish_state(source);
  }
}

void ProFlame2ConfigNumber::setup() {
  this->pref_ = this->make_entity_preference<float>();
  float v;
  if (!this->pref_.load(&v) || std::isnan(v)) {
    v = this->default_value_;
  }
  this->publish_state(v);
}

void ProFlame2ConfigNumber::control(float value) {
  this->publish_state(value);
  this->pref_.save(&value);
}

void ProFlame2HeatSecondaryFlameSwitch::setup() {
  auto initial = this->get_initial_state_with_restore_mode();
  if (initial.has_value()) {
    this->publish_state(*initial);
  }
}

// ===== Entity bridges (formerly inline in proflame2_cc1101.h) =============
// These trivially forward to ProFlame2Component public setters. They were
// moved out-of-line when the entity classes were extracted to
// proflame2_entities.h so the header could forward-declare ProFlame2Component
// instead of pulling the full type.

void ProFlame2PowerSwitch::write_state(bool state) {
  this->parent_->set_power(state);
}

void ProFlame2PilotSwitch::write_state(bool state) {
  this->parent_->set_pilot_mode(state);
}

void ProFlame2AuxSwitch::write_state(bool state) {
  this->parent_->set_aux_power(state);
}

void ProFlame2SecondaryFlameSwitch::write_state(bool state) {
  this->parent_->set_secondary_flame(state);
}

void ProFlame2FlameNumber::control(float value) {
  this->parent_->set_flame_level(static_cast<uint8_t>(value));
}

void ProFlame2FanNumber::control(float value) {
  this->parent_->set_fan_level(static_cast<uint8_t>(value));
}

void ProFlame2PairButton::press_action() {
  this->parent_->learn_start();
}

void ProFlame2PairConfirmButton::press_action() {
  this->parent_->learn_confirm();
}

void ProFlame2PairCancelButton::press_action() {
  this->parent_->learn_cancel();
}

}  // namespace proflame2
}  // namespace esphome
