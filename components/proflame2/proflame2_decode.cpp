#include "proflame2_decode.h"

#include <cstring>

namespace esphome {
namespace proflame2 {

namespace {

// Mixes one byte into an extended-packet digest.
uint8_t digest_step(uint8_t acc, uint8_t value) {
  const uint8_t x = acc ^ value;
  const uint8_t hi = x >> 4;
  const uint8_t lo = x & 0x0F;
  return static_cast<uint8_t>((((hi ^ (hi << 1) ^ (lo << 1)) & 0x0F) << 4) |
                              (hi ^ lo));
}

class ChipWriter {
 public:
  explicit ChipWriter(uint8_t *out) : out_(out) {}
  void chip(bool level) {
    if (level) {
      out_[pos_ >> 3] |= static_cast<uint8_t>(0x80u >> (pos_ & 7));
    }
    pos_++;
  }
  void bit(bool value) {  // 1 -> "10", 0 -> "01"
    chip(value);
    chip(!value);
  }
  void word(uint8_t data, bool pad) {
    chip(true);  // sync "11"
    chip(true);
    bit(true);  // start guard
    for (int i = 7; i >= 0; i--) {
      bit((data >> i) & 1u);
    }
    bit(pad);
    bit(ProFlame2Decoder::parity_9(
        static_cast<uint16_t>(data | (pad ? 0x100u : 0u))));
    bit(true);  // end guard
  }

 private:
  uint8_t *out_;
  size_t pos_{0};
};

}  // namespace

void extended_digests(const uint8_t *words, uint8_t &odd, uint8_t &even) {
  odd = 0;
  even = 0;
  for (size_t i = 0; i < 8; i += 2) {
    odd = digest_step(odd, words[i]);
    even = digest_step(even, words[i + 1]);
  }
}

size_t encode_packet(const PacketFields &f, uint8_t *out) {
  const bool extended = f.format == PacketFormat::kExtended;
  uint8_t words[ProFlame2Decoder::kExtendedWordCount] = {
      static_cast<uint8_t>(f.serial >> 16), static_cast<uint8_t>(f.serial >> 8),
      static_cast<uint8_t>(f.serial), f.cmd1, f.cmd2};
  size_t count;
  if (extended) {
    // Temperatures only matter to the remote's own thermostat modes, which we
    // never select. Send a fixed 20 °C for both rather than a made-up reading.
    words[5] = 20;    // setpoint, whole degrees
    words[6] = 200;   // room temperature x10, low byte
    words[7] = 0;     // high byte
    extended_digests(words, words[8], words[9]);
    count = ProFlame2Decoder::kExtendedWordCount;
  } else {
    words[5] = ProFlame2Decoder::compute_checksum(f.cmd1, f.c1, f.d1);
    words[6] = ProFlame2Decoder::compute_checksum(f.cmd2, f.c2, f.d2);
    count = ProFlame2Decoder::kWordCount;
  }

  const size_t size = extended ? kExtendedPacketBytes : kLegacyPacketBytes;
  std::memset(out, 0, size);
  ChipWriter writer(out);
  for (size_t i = 0; i < count; i++) {
    writer.word(words[i], i == 0);  // the pad bit marks the first word
  }
  return size;
}

void ProFlame2Decoder::reset() {
  clear_buffer_();
  run_us_ = 0;
  have_last_edge_ = false;
  last_edge_us_ = 0;
  level_at_last_edge_ = false;
  // Diagnostics survive reset() — they accumulate across captures.
}

void ProFlame2Decoder::clear_buffer_() {
  bit_count_ = 0;
  scan_start_offset_ = 0;
  packet_in_burst_ = false;
  std::memset(bit_buffer_, 0, sizeof(bit_buffer_));
}

bool ProFlame2Decoder::get_bit_(size_t index) const {
  return (bit_buffer_[index >> 3] >> (7 - (index & 7))) & 1u;
}

void ProFlame2Decoder::set_bit_(size_t index, bool value) {
  const uint8_t mask = static_cast<uint8_t>(1u << (7 - (index & 7)));
  if (value) {
    bit_buffer_[index >> 3] |= mask;
  } else {
    bit_buffer_[index >> 3] &= static_cast<uint8_t>(~mask);
  }
}

void ProFlame2Decoder::append_chips_(bool level, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    if (bit_count_ >= kBitBufferBits) {
      buffer_overflows_++;
      return;
    }
    set_bit_(bit_count_++, level);
    chips_ingested_++;
  }
}

uint8_t ProFlame2Decoder::parity_9(uint16_t data_with_pad) {
  uint8_t ones = 0;
  for (int i = 0; i < 9; i++) {
    if (data_with_pad & (1u << i)) {
      ones++;
    }
  }
  return ones & 1;
}

uint8_t ProFlame2Decoder::compute_checksum(uint8_t cmd, uint8_t c, uint8_t d) {
  const uint8_t hi = (cmd >> 4) & 0x0F;
  const uint8_t lo = cmd & 0x0F;
  const uint8_t x = (c ^ ((hi << 1) & 0x0F) ^ hi ^ ((lo << 1) & 0x0F)) & 0x0F;
  const uint8_t y = (d ^ hi ^ lo) & 0x0F;
  return static_cast<uint8_t>((x << 4) | y);
}

void ProFlame2Decoder::invert_checksum(uint8_t cmd, uint8_t chk, uint8_t &c,
                                       uint8_t &d) {
  // Direct algebra inverse — no search needed because c, d, and the partial
  // sums all collapse into 4-bit nibbles after the &0x0F masks.
  const uint8_t hi = (cmd >> 4) & 0x0F;
  const uint8_t lo = cmd & 0x0F;
  const uint8_t x = (chk >> 4) & 0x0F;
  const uint8_t y = chk & 0x0F;
  d = static_cast<uint8_t>((y ^ hi ^ lo) & 0x0F);
  c = static_cast<uint8_t>((x ^ ((hi << 1) & 0x0F) ^ hi ^ ((lo << 1) & 0x0F)) & 0x0F);
}

bool ProFlame2Decoder::all_low_(size_t start, size_t count) const {
  for (size_t i = start; i < start + count; i++) {
    if (get_bit_(i)) {
      return false;
    }
  }
  return true;
}

// Reads one 26-chip word. Returns false on any framing, Manchester or parity
// error. The caller checks that the chips have arrived.
bool ProFlame2Decoder::read_word_(size_t pos, uint8_t &data, bool &pad) const {
  // 4-chip sync = 1110 (S marker "11" + start_guard data bit "10").
  if (!get_bit_(pos) || !get_bit_(pos + 1) || !get_bit_(pos + 2) ||
      get_bit_(pos + 3)) {
    return false;
  }
  pos += kSyncChips;

  // 11 Manchester pairs → 11 data bits. ProFlame convention: chips "01" → bit
  // 0, chips "10" → bit 1. Anything else is a Manchester violation.
  uint16_t bits11 = 0;
  for (size_t b = 0; b < kDataBitsPerWord; b++, pos += 2) {
    const bool first = get_bit_(pos);
    if (first == get_bit_(pos + 1)) {
      return false;
    }
    bits11 = static_cast<uint16_t>((bits11 << 1) | (first ? 1u : 0u));
  }

  // bits11 layout (MSB first): data[7:0] | pad | parity | end_guard.
  data = static_cast<uint8_t>((bits11 >> 3) & 0xFFu);
  pad = (bits11 >> 2) & 1u;
  const bool parity = (bits11 >> 1) & 1u;
  const bool end_guard = bits11 & 1u;
  return end_guard &&
         parity == static_cast<bool>(parity_9(
                       static_cast<uint16_t>(data | (pad ? 0x100u : 0u))));
}

// Try to decode a packet starting at chip offset `start`. On kLegacy and
// kExtended, last_packet_ is populated.
ProFlame2Decoder::Match ProFlame2Decoder::match_packet_at_(size_t start) {
  uint8_t words[kExtendedWordCount];
  bool pad = false;
  for (size_t w = 0; w < kWordCount; w++) {
    // The pad bit is 1 on the first word and 0 on all others.
    if (!read_word_(start + w * kChipsPerWord, words[w], pad) ||
        pad != (w == 0)) {
      return Match::kNo;
    }
  }

  // An extended packet's first 7 words look exactly like a legacy packet, so
  // what follows decides. Taking it for legacy would yield bogus constants.
  const size_t next = start + kChipsPerPacket;
  const size_t available = bit_count_ - next;
  bool legacy = false;
  if (available < kSyncChips) {
    return Match::kNeedMoreChips;
  }
  if (all_low_(next, kSyncChips)) {
    legacy = true;
  } else {
    if (available < kChipsPerWord) {
      return Match::kNeedMoreChips;
    }
    if (!read_word_(next, words[7], pad)) {
      return Match::kNo;
    }
    legacy = pad;  // another packet follows without a gap
  }

  DecodedPacket p{};
  p.serial = (static_cast<uint32_t>(words[0]) << 16) |
             (static_cast<uint32_t>(words[1]) << 8) |
             static_cast<uint32_t>(words[2]);
  p.cmd1 = words[3];
  p.cmd2 = words[4];

  if (legacy) {
    p.format = PacketFormat::kLegacy;
    p.chk1 = words[5];
    p.chk2 = words[6];
    invert_checksum(p.cmd1, p.chk1, p.c1, p.d1);
    invert_checksum(p.cmd2, p.chk2, p.c2, p.d2);
    last_packet_ = p;
    return Match::kLegacy;
  }

  if (start + kChipsPerExtendedPacket > bit_count_) {
    return Match::kNeedMoreChips;
  }
  for (size_t w = 8; w < kExtendedWordCount; w++) {
    if (!read_word_(start + w * kChipsPerWord, words[w], pad) || pad) {
      return Match::kNo;
    }
  }
  uint8_t odd, even;
  extended_digests(words, odd, even);
  if (words[8] != odd || words[9] != even) {
    return Match::kNo;
  }
  p.format = PacketFormat::kExtended;
  last_packet_ = p;
  return Match::kExtended;
}

// Continue the scan from scan_start_offset_. Offsets that can't start a packet
// are never revisited, so this is cheap to call on every edge.
ProFlame2Decoder::Status ProFlame2Decoder::scan_framer_() {
  while (scan_start_offset_ + kChipsPerPacket <= bit_count_) {
    switch (match_packet_at_(scan_start_offset_)) {
      case Match::kNo:
        scan_start_offset_++;
        break;
      case Match::kNeedMoreChips:
        return Status::kPending;
      case Match::kLegacy:
        scan_start_offset_ += kChipsPerPacket;
        packets_emitted_++;
        packet_in_burst_ = true;
        return Status::kPacketReady;
      case Match::kExtended:
        scan_start_offset_ += kChipsPerExtendedPacket;
        packets_emitted_++;
        packet_in_burst_ = true;
        return Status::kPacketReady;
    }
  }
  return Status::kPending;
}

void ProFlame2Decoder::commit_run_() {
  if (run_us_ == 0) {
    return;
  }
  // Round-to-nearest chip count gives a chip-rate-locked sample stream: one
  // jittered edge can't permanently shift phase the way edge-time
  // classification would. Capped so a long silence doesn't fill the buffer.
  uint32_t chips = (run_us_ + kHalfBitUs / 2) / kHalfBitUs;
  if (chips > 16) {
    chips = 16;
  }
  append_chips_(run_level_, chips);
  run_us_ = 0;
}

ProFlame2Decoder::Status ProFlame2Decoder::finish_burst_() {
  const Status status = scan_framer_();
  if (packet_in_burst_) {
    bursts_decoded_++;
  } else if (bit_count_ >= kChipsPerPacket) {
    bursts_failed_++;
  }
  clear_buffer_();
  return status;
}

ProFlame2Decoder::Status
ProFlame2Decoder::ingest_edge(uint32_t timestamp_us, bool level_after) {
  total_edges_++;

  if (!have_last_edge_) {
    have_last_edge_ = true;
    last_edge_us_ = timestamp_us;
    level_at_last_edge_ = level_after;
    return Status::kPending;
  }

  uint32_t dt = timestamp_us - last_edge_us_;
  const bool level = level_at_last_edge_;
  last_edge_us_ = timestamp_us;
  level_at_last_edge_ = level_after;
  if (dt > 2 * kBurstEndGapUs) {
    dt = 2 * kBurstEndGapUs;  // long enough to end a burst; keeps sums small
  }

  // The line was at `level` for `dt`. Hold each run back until the next one
  // turns out to be real: a pulse under kBlipUs is noise, and its time
  // belongs to the run it interrupted. Dropping it instead would lose
  // chips and break the whole packet.
  if (run_us_ == 0) {
    run_level_ = level;
    run_us_ = dt;
  } else if (level == run_level_ || dt < kBlipUs) {
    run_us_ += dt;
  } else if (run_us_ < kBlipUs) {
    run_level_ = level;  // the held run was itself a blip
    run_us_ += dt;
  } else {
    commit_run_();
    run_level_ = level;
    run_us_ = dt;
  }

  // ProFlame's longest legitimate run is 3 chips and the gap between copies
  // is 12, so anything beyond kBurstEndGapUs ends the burst.
  if (run_us_ > kBurstEndGapUs) {
    commit_run_();
    return finish_burst_();
  }
  // Shouldn't happen during a normal burst, but don't let continuous noise
  // overrun the buffer.
  if (bit_count_ >= kBitBufferBits - 32) {
    return finish_burst_();
  }
  // Decode as packets complete, without waiting for the burst to end.
  return scan_framer_();
}

ProFlame2Decoder::Status ProFlame2Decoder::ingest_chip(bool chip) {
  append_chips_(chip, 1);
  return scan_framer_();
}

}  // namespace proflame2
}  // namespace esphome
