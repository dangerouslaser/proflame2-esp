#pragma once

// Pure-logic encoder and decoder for ProFlame 2 RF packets. Zero ESPHome dependencies —
// only standard library — so it can be unit-tested on the host without a
// flash/serial cycle. The device build links it through ESPHome's normal
// component pipeline; the host tests link it through components/proflame2/test/.
//
// Architecture: rtl_433-style buffered + PCM, NOT streaming.
//
//   edge stream
//     -> per-edge: round dt to nearest chip count, append N held-level chips
//        to a flat bit buffer (chip-rate-locked sampling — phase cannot drift
//        from a single jittered edge). Noise blips are merged into the run
//        they interrupt.
//     -> scan_framer_() walks the buffer, looking at every offset for the
//        4-chip "1110" sync followed by 11 Manchester-decoded data bits
//     -> 7 valid words followed by silence are a legacy packet; if more words
//        follow it must be a complete extended packet with correct digests
//     -> extract fields, publish DecodedPacket
//
// Why buffered: a streaming Manchester decoder is fragile to ISR jitter —
// any one ambiguous edge classification permanently shifts chip phase, and
// no amount of soft-resetting can reconstruct the lost alignment without
// re-scanning. The PCM-style sampler used here can't lose phase the same
// way because each chip is anchored to chip-rate time, not edge time.
//
// Reference: github.com/merbanan/rtl_433 src/devices/proflame2.c, and
// github.com/NorthernMan54/rtl_433_ESP for the CC1101 register strategy.

#include <cstddef>
#include <cstdint>

namespace esphome {
namespace proflame2 {

enum class PacketFormat : uint8_t {
  kLegacy,    // 7 words. Checksums depend on per-remote constants.
  kExtended,  // 10 words, adds temperatures. Only the serial is per-remote.
};

struct PacketFields {
  PacketFormat format{PacketFormat::kLegacy};
  uint32_t serial{0};  // 24-bit, low bits
  uint8_t cmd1{0};
  uint8_t cmd2{0};
  uint8_t c1{0}, d1{0}, c2{0}, d2{0};  // legacy only
};

// Encoded size of one copy of a packet, padded to whole bytes with silence.
static constexpr size_t kLegacyPacketBytes = 23;    // 182 chips
static constexpr size_t kExtendedPacketBytes = 33;  // 260 chips

// Writes one packet as Thomas-Manchester chips, MSB first. `out` must hold
// kExtendedPacketBytes. Returns the number of bytes written.
size_t encode_packet(const PacketFields &fields, uint8_t *out);

// Check bytes 9 and 10 of an extended packet, over the 8 words before them.
void extended_digests(const uint8_t *words, uint8_t &odd, uint8_t &even);

struct DecodedPacket {
  PacketFormat format;
  uint32_t serial;   // 24-bit, low bits
  uint8_t cmd1;
  uint8_t cmd2;
  uint8_t chk1;
  uint8_t chk2;
  // ECC pairing constants inferred from (cmd, chk) pairs. Only low 4 bits
  // are protocol-meaningful; high 4 bits zeroed. Zero for extended packets,
  // as are chk1/chk2.
  uint8_t c1;
  uint8_t d1;
  uint8_t c2;
  uint8_t d2;
};

class ProFlame2Decoder {
 public:
  // ProFlame 2 chip rate: 1/2400 baud ≈ 416 µs per Manchester chip. A data
  // bit (= 2 chips) is therefore ~833 µs.
  static constexpr uint32_t kHalfBitUs = 417;
  static constexpr uint32_t kBitUs = 833;

  // Pulses shorter than this are noise. Well below half a chip on purpose: a
  // blip in the middle of a one-chip pulse leaves two pieces of up to ~200 µs,
  // and those must still count as signal.
  static constexpr uint32_t kBlipUs = 120;

  // Inter-burst silence threshold. Below this, an edge belongs to the
  // current burst; above it, the burst is complete and we can run the
  // framer. Mirrors rtl_433's reset_limit=6000 in proflame2.c.
  static constexpr uint32_t kBurstEndGapUs = 6000;

  // Packet dimensions.
  //   sync per word = 4 chips (1110 = S + start_guard chip pair)
  //   data per word = 11 Manchester bits (= 22 chips) [8 data + pad + parity + end_guard]
  //   total per word = 26 chips
  //   legacy   =  7 words = 182 chips
  //   extended = 10 words = 260 chips
  static constexpr size_t kWordCount = 7;
  static constexpr size_t kExtendedWordCount = 10;
  static constexpr size_t kSyncChips = 4;
  static constexpr size_t kDataBitsPerWord = 11;
  static constexpr size_t kChipsPerWord = kSyncChips + 2 * kDataBitsPerWord;
  static constexpr size_t kChipsPerPacket = kWordCount * kChipsPerWord;
  static constexpr size_t kChipsPerExtendedPacket =
      kExtendedWordCount * kChipsPerWord;

  // Bit-buffer size. Sized for one full burst (5 packet repeats × 260 chips
  // = 1300 chips) plus headroom for inter-packet noise and chip-time
  // rounding. Powers of 2 keep the bit-set/get arithmetic cheap.
  static constexpr size_t kBitBufferBytes = 512;
  static constexpr size_t kBitBufferBits = kBitBufferBytes * 8;

  enum class Status : uint8_t {
    kPending,        // need more edges/chips
    kPacketReady,    // get_packet() reflects a fresh, validated packet
  };

  void reset();

  // Feed an edge from the radio: timestamp_us is when the GDO0 transition
  // happened; level_after is the GDO0 level the chip has after the edge.
  // Internally appends chip-rate-rounded bits to the buffer; if this edge's
  // dt closes a burst (>6 ms gap), runs the framer.
  Status ingest_edge(uint32_t timestamp_us, bool level_after);

  // Feed a single chip directly. Used by host tests that want to bypass
  // timing. A legacy packet is reported once a few chips of silence follow it.
  Status ingest_chip(bool chip);

  const DecodedPacket &get_packet() const { return last_packet_; }

  // Diagnostics — not consumed by callers, just for log/test introspection.
  uint32_t total_edges() const { return total_edges_; }
  uint32_t chips_ingested() const { return chips_ingested_; }
  uint32_t bursts_decoded() const { return bursts_decoded_; }
  uint32_t bursts_failed() const { return bursts_failed_; }
  uint32_t packets_emitted() const { return packets_emitted_; }
  uint32_t buffer_overflows() const { return buffer_overflows_; }

  // Helpers exposed for tests + ECC inversion reuse.
  static uint8_t parity_9(uint16_t data_with_pad);
  static uint8_t compute_checksum(uint8_t cmd, uint8_t c, uint8_t d);
  static void invert_checksum(uint8_t cmd, uint8_t chk, uint8_t &c, uint8_t &d);

 private:
  // Chip bit buffer (chip-rate-locked sample stream).
  uint8_t bit_buffer_[kBitBufferBytes]{};
  size_t bit_count_{0};
  // Offsets below this have been decoded or ruled out. Reset to 0 on every
  // clear_buffer_() (burst end / overflow).
  size_t scan_start_offset_{0};
  bool packet_in_burst_{false};

  // Edge-to-chip-count state.
  bool have_last_edge_{false};
  uint32_t last_edge_us_{0};
  bool level_at_last_edge_{false};

  // Run waiting to be appended, in case what follows is only a blip.
  uint32_t run_us_{0};  // 0 = none
  bool run_level_{false};

  // Decoded result.
  DecodedPacket last_packet_{};

  // Diagnostics.
  uint32_t total_edges_{0};
  uint32_t chips_ingested_{0};
  uint32_t bursts_decoded_{0};   // burst with at least one valid packet
  uint32_t bursts_failed_{0};    // burst that didn't yield a packet
  uint32_t packets_emitted_{0};
  uint32_t buffer_overflows_{0};

  // Internal helpers.
  void clear_buffer_();
  bool get_bit_(size_t index) const;
  void set_bit_(size_t index, bool value);
  void append_chips_(bool level, uint32_t count);
  bool all_low_(size_t start, size_t count) const;
  bool read_word_(size_t start, uint8_t &data, bool &pad) const;

  enum class Match : uint8_t { kNo, kNeedMoreChips, kLegacy, kExtended };
  Match match_packet_at_(size_t start);
  Status scan_framer_();
  void commit_run_();
  Status finish_burst_();
};

}  // namespace proflame2
}  // namespace esphome
