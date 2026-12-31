# Protocol details

[← Back to README](../README.md)

For contributors and curious users. Day-to-day operation doesn't require
any of this — the component handles everything internally.

## Wire-level

| | |
|---|---|
| **Frequency** | 314.973 MHz (some variants use 315 MHz or 433 MHz) |
| **Modulation** | OOK (On-Off Keying) |
| **Baud rate** | 2400 |
| **Encoding** | Thomas Manchester |
| **Packet** | 7 words × 13 bits (legacy) or 10 words × 13 bits (extended), 5 repeats per command, ≥200 ms between commands |
| **Word layout** | sync(1) + start guard(1) + data(8) + pad(1) + parity(1) + end guard(1) + 1 |

## Word order (legacy remotes)

| word | content | source |
|---|---|---|
| 0 | `serial1`  (high byte of serial number) | YAML `serial_number` (or NVS) |
| 1 | `serial2`  (mid byte) | YAML `serial_number` (or NVS) |
| 2 | `serial3`  (low byte) | YAML `serial_number` (or NVS) |
| 3 | `cmd1`     (pilot/light/thermostat/power) | live state |
| 4 | `cmd2`     (secondary/fan/aux/flame) | live state |
| 5 | `err1`     | computed from `cmd1` + `(c1, d1)` |
| 6 | `err2`     | computed from `cmd2` + `(c2, d2)` |

`err1` / `err2` are the **remote-specific** part of the packet — that's
where the pairing identity is encoded. They can be inverted from `cmd*` and
`(c, d)`, which is what makes the on-device pairing flow possible.

## ECC math

For each `(cmd_byte, c, d)` triple:

```
hi = cmd_byte >> 4
lo = cmd_byte & 0xF

X = (c ^ (hi<<1) ^ hi ^ (lo<<1)) & 0xF
Y = (d ^ hi ^ lo) & 0xF
err = (X << 4) | Y
```

The inverse (used by learn-mode) given `(cmd_byte, err_byte)`:

```
hi = cmd_byte >> 4
lo = cmd_byte & 0xF
X = err_byte >> 4
Y = err_byte & 0xF

c = X ^ (hi<<1) ^ hi ^ (lo<<1)    # mask to & 0xF
d = Y ^ hi ^ lo                    # mask to & 0xF
```

A frame with `cmd_byte = 0x00` makes the equation degenerate to
`err_byte = (c << 4) | d` — so a zero-cmd capture gives `(c, d)` directly.

## Extended remotes

Newer remotes send 10 words. The first five are the same as above, and there
are no per-remote constants: only the serial identifies the remote.

| word | content |
|---|---|
| 5 | setpoint, whole degrees |
| 6, 7 | room temperature × 10, low byte then high byte |
| 8 | digest of words 0, 2, 4, 6 |
| 9 | digest of words 1, 3, 5, 7 |

In `cmd1`, bit 2 selects Fahrenheit for both temperatures. Bit 3 has no known
meaning; pairing records it and we send the same value back. Each digest starts
at 0 and takes in its four words in order:

```
x   = digest ^ word
hi  = x >> 4,  lo = x & 0xF
digest = ((hi ^ (hi<<1) ^ (lo<<1)) & 0xF) << 4 | (hi ^ lo)
```

The first seven words of an extended packet are also a valid legacy packet, so
the decoder looks at what follows before deciding. Reading one as legacy gives
ECC constants that change with the room temperature.

We always send 20 °C for both temperatures. They only matter to the remote's own
thermostat modes, which this component never uses.

The format was worked out by the
[HACS-Proflame2](https://github.com/jeffgregx2/HACS-Proflame2) project; its
[protocol notes](https://github.com/jeffgregx2/HACS-Proflame2/blob/main/docs/proflame2_rf_protocol.md)
go further than this page.

## RX architecture (learn-mode)

The receive path mirrors `rtl_433_ESP`'s strategy: the CC1101 is configured
at DATARATE 17.24 kbaud and 270 kHz RX bandwidth — well above the 2400-baud
chip rate — so it acts as a raw OOK envelope detector rather than a
clock-recovery demodulator. GDO0 fires an ISR on every envelope edge; edge
timestamps land in a 1024-entry SPSC ring. Pulses under 120 µs are merged into
the run they interrupt, then each run is rounded to whole chips and packed into
a chip-rate-locked bit buffer. A linear scan of the buffer looks for the
4-chip `1110` sync, Manchester-decodes 11 bits per word, and validates the
7- or 10-word frame.

This is fundamentally more robust than per-edge streaming decode under WiFi
ISR jitter — chip phase is anchored to chip-rate time, not edge time, so a
single jittered edge can no longer permanently desync alignment.

The SPSC ring's head/tail indices are `std::atomic<size_t>` with explicit
acquire/release ordering; on the dual-core ESP32-S3 (T-Embed), the ISR may
run on a different core than the loop, so plain `volatile` would be UB
under the C++ memory model.

See [`components/proflame2/proflame2_decode.cpp`](../components/proflame2/proflame2_decode.cpp)
for the host-testable decoder logic and
[`components/proflame2/proflame2_rx.cpp`](../components/proflame2/proflame2_rx.cpp)
for the ISR + ring buffer.

## Convergence gate (learn-mode)

Once decoded packets reach `on_packet_decoded_` in
[`proflame2_learn.cpp`](../components/proflame2/proflame2_learn.cpp), the
candidate must clear three checks before the state machine moves to
`kConverged` and presents the values for user confirmation. Extended packets
only need the first one, plus the same serial each time: their digests cover
every byte, and nothing has to be inferred.

1. **`valid_packet_count ≥ 3`** — same baseline that's always been there.
2. **`cmd1.distinct ≥ 2` AND `cmd2.distinct ≥ 2`** — at least two
   different `cmd1` bytes and two different `cmd2` bytes must have all
   inverted to the same `(c, d)`. The OEM remote sends ~5 byte-identical
   repeats per button press, so packet count alone proves nothing — only
   `cmd_byte` diversity validates that the inversion formula fits this
   remote.
3. **No `(c, d)` drift across distinct `cmd_byte`s** — if a *new* `cmd1`
   or `cmd2` value inverts to a *different* `(c, d)` than the running
   candidate, the state machine bails to `kFailed` with an `ECC formula
   mismatch` log line. That's the smoking gun for a non-standard ProFlame
   variant where the formula in [ECC math](#ecc-math) doesn't apply.

Drift on a *known* `(cmd1, cmd2)` pair (i.e. same input bytes producing
different `(c, d)` between two packets) is algebraically impossible from
the formula, so it gets logged as decoder noise (parity-passed bit shift
etc.) and ignored without disturbing the candidate.

The `CmdHistory` struct in
[`proflame2_cc1101.h`](../components/proflame2/proflame2_cc1101.h) holds
the per-axis seen-set: 8-element bounded array, append-if-absent on
matching packets.

## Where transmit comes from

[`components/proflame2/proflame2_cc1101.cpp`](../components/proflame2/proflame2_cc1101.cpp)
holds the TX state machine. `encode_packet()` in
[`proflame2_decode.cpp`](../components/proflame2/proflame2_decode.cpp) builds the
Manchester-encoded packet; `start_tx_()` strobes the
CC1101 into TX mode and refills the FIFO from the loop until the 5-repeat
burst completes.
