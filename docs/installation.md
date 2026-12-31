# Installation & quickstart

[← Back to README](../README.md)

## Two flashing paths

Pick one — both produce a working device, they just trade convenience for
control over what's baked into the binary.

| Path | When to use it | What you get / give up |
|---|---|---|
| **[Web flasher](https://dangerouslaser.github.io/proflame2-esp/)** (T-Embed or generic ESP32 + CC1101) | You want to be running in 5 minutes; you're flashing a fresh board over USB. Chrome/Edge desktop only. | Per-build random API key baked by CI, surfaced on the page for copy/paste into HA. Wi-Fi pushed via Improv-Wi-Fi after install. **No CLI, no Docker, no ESPHome install.** Trade-off: you can't change what's baked in until you OTA-reflash with your own YAML + secrets. |
| **YAML + `esphome run`** (this guide) | You want to control your own secrets and encryption key, or are running on hardware the web flasher doesn't have a manifest for. | Full control. Local edit-compile-flash loop. |

If web-flasher fits, jump to it — the page handles everything below. The rest
of this doc is for the YAML path.

## 1. Install the external component

```yaml
external_components:
  - source: github://dangerouslaser/proflame2-esp@main
    components: [proflame2]
```

ESPHome will pull the component on first compile. For local development against
an editable checkout, swap to `type: local` with a path bind-mount.

## 2. Pick the right example YAML

Two ready-to-flash configs ship in the repo. They share the entity definitions
via `proflame2_common.yaml` (an ESPHome `packages:` include) and differ only on
pin map, automations, and on-device UI.

| Your hardware | YAML to use | Notes |
|---|---|---|
| **LilyGo T-Embed CC1101** | [`proflame2_tembed.yaml`](../proflame2_tembed.yaml) | All-in-one — adds LCD UI, rotary encoder, battery sensor, pair button. Pin map fixed by the board. |
| Plain ESP32 dev board + CC1101 breakout | [`proflame2_fireplace.yaml`](../proflame2_fireplace.yaml) | TX works out of the box. Wire `gdo0_pin` to enable on-device pairing (RX). |

Each YAML carries a header block reiterating the target hardware and pin
expectations — read those before adapting either to your wiring.

## 3. Set your secrets

Create `secrets.yaml` next to your example YAML with the values referenced by
the example:

```yaml
wifi_ssid: "your-network"
wifi_password: "..."
fireplace_remote_serial_number: "0x000000"   # placeholder; pair to learn
fireplace_remote_api_key: "<base64-32B>"     # Home Assistant connection and wireless updates
fireplace_remote_wifi_ap_password: "..."
fireplace_remote_web_password: "..."         # only if you keep web_server auth
```

Generate a fresh native API key with `openssl rand -base64 32`.

## 4. Flash

```
esphome run proflame2_tembed.yaml      # T-Embed
esphome run proflame2_fireplace.yaml   # generic ESP32
```

### Updating an older device

Wireless updates are encrypted with your API key. Firmware built before ESPHome
2026.9 can't do that yet, so ESPHome stops with "Refusing to send the image in
plaintext". For that one update, put the old setting back:

```yaml
ota:
  - platform: esphome
    password: !secret fireplace_remote_ota_password
```

Then change it back to `encryption:` and install again. Do this before moving to
ESPHome 2027.3, which drops unencrypted updates altogether.

## 5. Pair

See [Pairing](pairing.md). On the T-Embed this is a 30-second on-device flow;
on the plain ESP32 it's a few clicks in Home Assistant.

## Minimum hand-rolled configuration

If you'd rather build your YAML from scratch, this is the smallest workable
config (no climate, no pairing buttons, no UI):

```yaml
spi:
  clk_pin: GPIO18
  miso_pin: GPIO19
  mosi_pin: GPIO23

proflame2:
  id: fireplace
  cs_pin: GPIO21
  gdo0_pin: GPIO22
  serial_number: !secret fireplace_remote_serial_number
  ecc_constants:                        # see Pairing → Pairing via SDR
    c1: 0x08
    d1: 0x0E
    c2: 0x0B
    d2: 0x07

  power:           { name: "Power",            icon: "mdi:fireplace" }
  pilot:           { name: "Pilot Mode",       icon: "mdi:fire", entity_category: config }
  aux:             { name: "Aux Power",        icon: "mdi:power-plug" }
  flame:           { name: "Flame Height",     icon: "mdi:fire", mode: slider }
  fan:             { name: "Fan Speed",        icon: "mdi:fan",  mode: slider }
  light:           { name: "Fireplace Light",  icon: "mdi:lightbulb" }
  secondary_flame: { name: "Secondary Flame",  icon: "mdi:fire" }
```

Setters auto-transmit on every change — no manual "Send Commands" button is
needed. The climate + heat-config entities and the diagnostic text-sensors are
**additive** and ignored if you leave them out.

## Optional settings

| Option | Default | What it does |
|---|---|---|
| `packet_format` | `legacy` | Set to `extended` for a newer 10-word remote if you enter the serial by hand. `ecc_constants` is then ignored. Pairing detects the format and overrides this. |
| `resend_interval` | off | Repeats the last command this often while the burner is on, from 1 to 60 min. |

### Resend interval

Some fireplaces reportedly shut down after 60 minutes without a signal. If yours
does, `resend_interval: 10min` prevents it.

**Leave it off otherwise.** The fireplace can't tell us it was turned off
elsewhere, so if you switch it off with the OEM remote or a wall switch, the next
repeat lights it again. Turn it off from Home Assistant or the device instead,
which stops the repeats.

After a reboot, repeats stay paused until the next command is sent, so a
remembered state can't light the burner by itself.
