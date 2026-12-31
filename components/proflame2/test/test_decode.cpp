// Host-runnable tests for proflame2_decode. No ESPHome dependency. Built by
// the sibling CMakeLists.txt — no other tests in this repo, so we roll our
// own micro-harness rather than pull in GoogleTest just to assert.
//
// Coverage:
//   - chip-level round-trip on a known good packet (serial + ECC recovered)
//   - decoder rejects when one bit is flipped (parity catches it)
//   - decoder rejects when one chip is dropped (Manchester violation)
//   - two repeated packets in the same chip stream both decode
//   - extended packets: decoded, never mistaken for legacy ones
//   - encoder output decodes back to the same fields
//   - noise blips inside pulses don't lose the packet
//   - timing-driven path: chips → edges with realistic ±40% jitter, decoded
//
// Tests use the existing public API plus the static helpers that the device
// component already relies on (compute_checksum / parity_9).

#include "proflame2_decode.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <utility>
#include <random>

using esphome::proflame2::DecodedPacket;
using esphome::proflame2::encode_packet;
using esphome::proflame2::PacketFields;
using esphome::proflame2::PacketFormat;
using esphome::proflame2::ProFlame2Decoder;

#define TEST_FAIL(fmt, ...)                                                    \
  do {                                                                         \
    std::fprintf(stderr, "FAIL %s:%d: " fmt "\n", __FILE__, __LINE__,          \
                 ##__VA_ARGS__);                                               \
    std::exit(1);                                                              \
  } while (0)

#define EXPECT(cond, fmt, ...)                                                 \
  do {                                                                         \
    if (!(cond)) {                                                             \
      TEST_FAIL("%s — " fmt, #cond, ##__VA_ARGS__);                            \
    }                                                                          \
  } while (0)

static int g_test_count = 0;
static const char *g_current_test = "";

#define TEST(name)                                                             \
  static void name();                                                          \
  static struct Reg_##name {                                                   \
    Reg_##name() { run_test(#name, name); }                                    \
  } reg_##name;                                                                \
  static void name()

namespace {

void run_test(const char *name, void (*body)()) {
  g_current_test = name;
  body();
  ++g_test_count;
  std::printf("PASS %s\n", name);
}

// ---- Test-side encoder (mirror of build_packet + encode_manchester) -------

void encode_word_chips(uint8_t data, bool pad, std::vector<bool> &out) {
  // Word layout (13 bits, MSB first): bit 12=S, bit 11=start_guard(1),
  // bits 10..3=data, bit 2=pad, bit 1=parity, bit 0=end_guard(1).
  const uint8_t parity = ProFlame2Decoder::parity_9(
      static_cast<uint16_t>(data) | (pad ? 0x100u : 0u));
  uint16_t bits12 =
      static_cast<uint16_t>((1u << 11) | (static_cast<uint16_t>(data) << 3) |
                            (pad ? (1u << 2) : 0u) |
                            (static_cast<uint16_t>(parity) << 1) | 1u);

  // S marker = "11"
  out.push_back(true);
  out.push_back(true);

  // 12 data bits, MSB first, each as Manchester pair.
  for (int i = 11; i >= 0; --i) {
    const bool b = (bits12 >> i) & 1u;
    if (b) {
      out.push_back(true);   // "10"
      out.push_back(false);
    } else {
      out.push_back(false);  // "01"
      out.push_back(true);
    }
  }
}

std::vector<bool> encode_packet_chips(uint32_t serial, uint8_t cmd1,
                                      uint8_t cmd2, uint8_t c1, uint8_t d1,
                                      uint8_t c2, uint8_t d2) {
  std::vector<bool> chips;
  const uint8_t chk1 = ProFlame2Decoder::compute_checksum(cmd1, c1, d1);
  const uint8_t chk2 = ProFlame2Decoder::compute_checksum(cmd2, c2, d2);
  const uint8_t s1 = (serial >> 16) & 0xFF;
  const uint8_t s2 = (serial >> 8) & 0xFF;
  const uint8_t s3 = serial & 0xFF;
  encode_word_chips(s1, true, chips);
  encode_word_chips(s2, false, chips);
  encode_word_chips(s3, false, chips);
  encode_word_chips(cmd1, false, chips);
  encode_word_chips(cmd2, false, chips);
  encode_word_chips(chk1, false, chips);
  encode_word_chips(chk2, false, chips);
  // Silence between copies. The decoder needs to see it: without it, more
  // words could still follow.
  chips.insert(chips.end(), 12, false);
  return chips;
}

std::vector<bool> encode_words(const std::vector<uint8_t> &words) {
  std::vector<bool> chips;
  for (size_t i = 0; i < words.size(); i++) {
    encode_word_chips(words[i], i == 0, chips);
  }
  chips.insert(chips.end(), 12, false);
  return chips;
}

std::vector<uint8_t> extended_words(uint32_t serial, uint8_t cmd1, uint8_t cmd2,
                                    uint8_t setpoint, uint16_t room_x10) {
  std::vector<uint8_t> w = {static_cast<uint8_t>(serial >> 16),
                            static_cast<uint8_t>(serial >> 8),
                            static_cast<uint8_t>(serial),
                            cmd1,
                            cmd2,
                            setpoint,
                            static_cast<uint8_t>(room_x10),
                            static_cast<uint8_t>(room_x10 >> 8)};
  uint8_t odd, even;
  esphome::proflame2::extended_digests(w.data(), odd, even);
  w.push_back(odd);
  w.push_back(even);
  return w;
}

std::vector<DecodedPacket> decode_chips(const std::vector<bool> &chips) {
  ProFlame2Decoder d;
  std::vector<DecodedPacket> out;
  for (bool c : chips) {
    if (d.ingest_chip(c) == ProFlame2Decoder::Status::kPacketReady) {
      out.push_back(d.get_packet());
    }
  }
  return out;
}

// Convert a chip stream into edge timestamps, one per level transition.
// jitter_us is added to each edge's timestamp from a uniform [-jitter, +jitter]
// distribution to simulate ISR latency.
struct Edge {
  uint32_t t_us;
  bool level_after;
};

std::vector<Edge> chips_to_edges(const std::vector<bool> &chips,
                                 uint32_t start_us = 1000,
                                 uint32_t jitter_us = 0,
                                 unsigned seed = 0x5EED) {
  std::vector<Edge> edges;
  std::mt19937 rng(seed);
  std::uniform_int_distribution<int> jitter(-static_cast<int>(jitter_us),
                                            static_cast<int>(jitter_us));
  bool prev = false;  // assume LOW pre-packet
  uint32_t t = start_us;
  for (bool c : chips) {
    if (c != prev) {
      const int j = (jitter_us == 0) ? 0 : jitter(rng);
      edges.push_back({static_cast<uint32_t>(static_cast<int>(t) + j), c});
      prev = c;
    }
    t += ProFlame2Decoder::kHalfBitUs;
  }
  // The decoder only learns how long the last run was from the edge after it.
  // Close with a real burst-ending silence; on air, noise provides that edge.
  edges.push_back({t + 2 * ProFlame2Decoder::kBurstEndGapUs, !prev});
  return edges;
}

}  // namespace

// =========================================================================
//   Tests
// =========================================================================

TEST(round_trip_chip_level) {
  ProFlame2Decoder d;
  // Bryan's pairing values — the dangerouslaser default.
  const uint32_t serial = 0x320A02u;
  const uint8_t cmd1 = 0x83;
  const uint8_t cmd2 = 0x40;
  const uint8_t c1 = 0x08, d1 = 0x0E;
  const uint8_t c2 = 0x0B, d2 = 0x07;

  const auto chips = encode_packet_chips(serial, cmd1, cmd2, c1, d1, c2, d2);
  ProFlame2Decoder::Status st = ProFlame2Decoder::Status::kPending;
  for (bool c : chips) {
    st = d.ingest_chip(c);
    if (st == ProFlame2Decoder::Status::kPacketReady) break;
  }
  EXPECT(st == ProFlame2Decoder::Status::kPacketReady,
         "decoder did not produce a packet");
  const DecodedPacket &p = d.get_packet();
  EXPECT(p.serial == serial, "serial mismatch: got 0x%06X expected 0x%06X",
         p.serial, serial);
  EXPECT(p.cmd1 == cmd1, "cmd1 mismatch");
  EXPECT(p.cmd2 == cmd2, "cmd2 mismatch");
  EXPECT(p.c1 == c1, "c1 mismatch: got 0x%X expected 0x%X", p.c1, c1);
  EXPECT(p.d1 == d1, "d1 mismatch");
  EXPECT(p.c2 == c2, "c2 mismatch");
  EXPECT(p.d2 == d2, "d2 mismatch");
}

TEST(rejects_bit_flip) {
  ProFlame2Decoder d;
  auto chips = encode_packet_chips(0x320A02u, 0x83, 0x40, 0x08, 0x0E, 0x0B,
                                   0x07);
  // Flip the first chip of the second word's data byte (well into the
  // packet — past the S marker, well before the trailing words). This
  // breaks the Manchester pair → bad bit → parity violation → reset.
  // First word ends after chip 26, so chip 30 is mid-word-2.
  chips[30] = !chips[30];

  ProFlame2Decoder::Status st = ProFlame2Decoder::Status::kPending;
  for (bool c : chips) {
    st = d.ingest_chip(c);
    if (st == ProFlame2Decoder::Status::kPacketReady) break;
  }
  EXPECT(st != ProFlame2Decoder::Status::kPacketReady,
         "bit-flipped packet incorrectly accepted");
}

TEST(rejects_dropped_chip) {
  ProFlame2Decoder d;
  auto chips = encode_packet_chips(0x320A02u, 0x83, 0x40, 0x08, 0x0E, 0x0B,
                                   0x07);
  chips.erase(chips.begin() + 30);  // drop a chip mid-packet

  ProFlame2Decoder::Status st = ProFlame2Decoder::Status::kPending;
  for (bool c : chips) {
    st = d.ingest_chip(c);
    if (st == ProFlame2Decoder::Status::kPacketReady) break;
  }
  EXPECT(st != ProFlame2Decoder::Status::kPacketReady,
         "dropped-chip packet incorrectly accepted");
}

TEST(decodes_two_repeats_in_stream) {
  ProFlame2Decoder d;
  auto p1 = encode_packet_chips(0x320A02u, 0x83, 0x40, 0x08, 0x0E, 0x0B, 0x07);
  auto p2 = encode_packet_chips(0x320A02u, 0x84, 0x41, 0x08, 0x0E, 0x0B, 0x07);

  std::vector<bool> stream;
  stream.insert(stream.end(), p1.begin(), p1.end());
  stream.insert(stream.end(), p2.begin(), p2.end());

  int packets_seen = 0;
  uint32_t last_cmd1 = 0;
  for (bool c : stream) {
    const auto st = d.ingest_chip(c);
    if (st == ProFlame2Decoder::Status::kPacketReady) {
      ++packets_seen;
      last_cmd1 = d.get_packet().cmd1;
      if (packets_seen == 1) {
        EXPECT(last_cmd1 == 0x83, "first packet cmd1 wrong");
      }
    }
  }
  EXPECT(packets_seen == 2, "expected 2 packets, got %d", packets_seen);
  EXPECT(last_cmd1 == 0x84, "second packet cmd1 wrong");
}

TEST(round_trip_via_edges_no_jitter) {
  ProFlame2Decoder d;
  const uint32_t serial = 0xDEADBEu & 0x00FFFFFFu;
  const auto chips = encode_packet_chips(serial, 0x83, 0x40, 0x05, 0x0A, 0x03,
                                         0x0C);
  const auto edges = chips_to_edges(chips, /*start_us=*/2000);

  ProFlame2Decoder::Status st = ProFlame2Decoder::Status::kPending;
  for (const auto &e : edges) {
    st = d.ingest_edge(e.t_us, e.level_after);
    if (st == ProFlame2Decoder::Status::kPacketReady) break;
  }
  EXPECT(st == ProFlame2Decoder::Status::kPacketReady,
         "edge-mode decode failed");
  EXPECT(d.get_packet().serial == serial, "serial mismatch via edges");
  EXPECT(d.get_packet().c1 == 0x05, "c1 mismatch via edges");
  EXPECT(d.get_packet().d1 == 0x0A, "d1 mismatch via edges");
}

TEST(round_trip_via_edges_with_jitter) {
  ProFlame2Decoder d;
  const auto chips = encode_packet_chips(0x123456u, 0xA1, 0x5C, 0x04, 0x09,
                                         0x0E, 0x02);
  // ±40 µs per edge — adjacent edges' jitter compounds to ±80 µs dt jitter,
  // which stays well inside the ±83 µs (40% of half-bit) tolerance budget.
  // Realistic ESP32-S3 ISR latency is typically ≤50 µs even under WiFi load.
  const auto edges = chips_to_edges(chips, /*start_us=*/2000,
                                    /*jitter_us=*/40);

  ProFlame2Decoder::Status st = ProFlame2Decoder::Status::kPending;
  for (const auto &e : edges) {
    st = d.ingest_edge(e.t_us, e.level_after);
    if (st == ProFlame2Decoder::Status::kPacketReady) break;
  }
  EXPECT(st == ProFlame2Decoder::Status::kPacketReady,
         "edge-mode decode failed under realistic jitter");
}

TEST(decodes_repeats_without_a_gap) {
  auto a = encode_packet_chips(0x320A02u, 0x83, 0x40, 0x08, 0x0E, 0x0B, 0x07);
  a.resize(ProFlame2Decoder::kChipsPerPacket);
  const auto b = encode_packet_chips(0x320A02u, 0x84, 0x41, 8, 0x0E, 0x0B, 7);
  a.insert(a.end(), b.begin(), b.end());
  EXPECT(decode_chips(a).size() == 2, "expected both packets");
}

TEST(decodes_extended_packets) {
  // Same command at different temperatures. Read as legacy packets these would
  // give ECC constants that change with the temperature.
  for (uint16_t room = 150; room < 300; room = static_cast<uint16_t>(room + 7)) {
    const auto got = decode_chips(
        encode_words(extended_words(0xABCDEFu, 0x21, 0x43, 21, room)));
    EXPECT(got.size() == 1, "room=%u: got %zu packets", unsigned{room}, got.size());
    EXPECT(got[0].format == PacketFormat::kExtended, "wrong format");
    EXPECT(got[0].serial == 0xABCDEFu, "serial mismatch");
    EXPECT(got[0].cmd1 == 0x21 && got[0].cmd2 == 0x43, "command mismatch");
    EXPECT(got[0].c1 == 0 && got[0].d2 == 0, "extended packets have no ECC");
  }
}

TEST(damaged_extended_packet_is_never_legacy) {
  const auto good = encode_words(extended_words(0xABCDEFu, 0x21, 0x43, 21, 215));
  // Any single wrong chip, including one that hides the 8th word's sync.
  for (size_t i = 0; i < ProFlame2Decoder::kChipsPerExtendedPacket; i++) {
    auto bad = good;
    bad[i] = !bad[i];
    EXPECT(decode_chips(bad).empty(), "accepted with chip %zu flipped", i);
  }
  // Valid words, wrong digest.
  auto words = extended_words(0xABCDEFu, 0x21, 0x43, 21, 215);
  words[8] ^= 0x01;
  EXPECT(decode_chips(encode_words(words)).empty(), "bad digest accepted");
  // Cut off after each word.
  for (size_t n = 8; n < ProFlame2Decoder::kExtendedWordCount; n++) {
    words = extended_words(0xABCDEFu, 0x21, 0x43, 21, 215);
    words.resize(n);
    EXPECT(decode_chips(encode_words(words)).empty(), "accepted %zu words", n);
  }
}

TEST(encoder_round_trips) {
  for (int extended = 0; extended < 2; extended++) {
    for (unsigned cmd = 0; cmd < 0x10000u; cmd += 0x35u) {
      PacketFields f;
      f.format = extended ? PacketFormat::kExtended : PacketFormat::kLegacy;
      f.serial = 0xC0FFEEu;
      f.cmd1 = static_cast<uint8_t>(cmd >> 8);
      f.cmd2 = static_cast<uint8_t>(cmd);
      f.c1 = 3; f.d1 = 9; f.c2 = 12; f.d2 = 6;
      uint8_t bytes[esphome::proflame2::kExtendedPacketBytes];
      const size_t n = encode_packet(f, bytes);
      std::vector<bool> chips;
      for (size_t i = 0; i < n * 8; i++) {
        chips.push_back((bytes[i / 8] >> (7 - i % 8)) & 1);
      }
      chips.insert(chips.end(), 8, false);
      const auto got = decode_chips(chips);
      EXPECT(got.size() == 1, "cmd=%04X got %zu packets", cmd, got.size());
      EXPECT(got[0].format == f.format, "wrong format");
      EXPECT(got[0].serial == f.serial, "serial mismatch");
      EXPECT(got[0].cmd1 == f.cmd1 && got[0].cmd2 == f.cmd2, "cmd mismatch");
      EXPECT(extended || (got[0].c1 == 3 && got[0].d1 == 9 &&
                          got[0].c2 == 12 && got[0].d2 == 6), "ECC mismatch");
    }
  }
}

TEST(survives_noise_blips) {
  // Break up a tenth of all pulses with a 20-80 us blip. Every copy should
  // still decode, in both formats.
  for (int extended = 0; extended < 2; extended++) {
    std::vector<bool> chips;
    for (int copy = 0; copy < 5; copy++) {
      const auto one =
          extended ? encode_words(extended_words(0xABCDEFu, 0x21, 0x43, 21, 215))
                   : encode_packet_chips(0x320A02u, 0x83, 0x40, 8, 0x0E, 0x0B, 7);
      chips.insert(chips.end(), one.begin(), one.end());
    }
    chips.insert(chips.end(), 20, false);
    const auto clean = chips_to_edges(chips, 2000);

    std::mt19937 rng(7);
    std::uniform_int_distribution<uint32_t> width(20, 80), percent(0, 99);
    ProFlame2Decoder d;
    unsigned packets = 0;
    auto feed = [&](uint32_t t, bool level) {
      if (d.ingest_edge(t, level) == ProFlame2Decoder::Status::kPacketReady) {
        packets++;
      }
    };
    for (size_t i = 0; i < clean.size(); i++) {
      feed(clean[i].t_us, clean[i].level_after);
      if (i + 1 < clean.size() && percent(rng) < 10) {
        const uint32_t w = width(rng);
        std::uniform_int_distribution<uint32_t> at(
            10, clean[i + 1].t_us - clean[i].t_us - w - 10);
        const uint32_t t = clean[i].t_us + at(rng);
        feed(t, !clean[i].level_after);
        feed(t + w, clean[i].level_after);
      }
    }
    EXPECT(packets == 5, "extended=%d: %u of 5 copies decoded", extended, packets);
  }
}

TEST(ecc_inversion_is_self_inverse) {
  // For every (cmd, c, d) with c, d in 0..15: encode, then invert, expect
  // identity. Brute-force verification of the algebraic claim used to
  // shortcut RX learning.
  for (uint32_t cmd = 0; cmd < 256; ++cmd) {
    for (uint8_t c = 0; c < 16; ++c) {
      for (uint8_t d = 0; d < 16; ++d) {
        const uint8_t chk =
            ProFlame2Decoder::compute_checksum(static_cast<uint8_t>(cmd), c, d);
        uint8_t got_c = 0xFF, got_d = 0xFF;
        ProFlame2Decoder::invert_checksum(static_cast<uint8_t>(cmd), chk,
                                          got_c, got_d);
        EXPECT(got_c == c && got_d == d,
               "invert mismatch cmd=0x%02X c=0x%X d=0x%X chk=0x%02X "
               "→ got c=0x%X d=0x%X",
               cmd, c, d, chk, got_c, got_d);
      }
    }
  }
}

int main() {
  // Tests register themselves at static init; main() just summarizes.
  std::printf("\n%d test(s) passed\n", g_test_count);
  return 0;
}
