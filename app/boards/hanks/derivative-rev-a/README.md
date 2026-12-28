# Derivative Rev A

A 48-key wireless keyboard based on the HNKB40, powered by the nRF52840 SoC.

## Differences from HNKB40

- **48 keys** (6+12+11+11+8 layout) — 6 extra keys on a row above HNKB40
- **51 LEDs** total: 3 indicators (0-2) + 48 per-key (3-50)
- **No underglow** LEDs

## Hardware

- **MCU:** nRF52840
- **Key Matrix:** 48 keys using 6 x 74HC595A shift registers (daisy-chained)
- **Per-Key RGB:** WS2812 LED strip (51 LEDs)
- **Connectivity:** USB and Bluetooth Low Energy (BLE)

## Building

```
west build -p -b derivative-rev-a/nrf52840/zmk
```

## Studio: lighting and the Bluetooth name

Besides ZMK Studio's own requests (keymap, behaviors), this fork's firmware
answers four more, for a client that knows them (Hanks Keyboard Studio's
Keymap page). The official ZMK Studio app never sends them.

| Request           | What it does                                                                                                       | Needs unlock |
| ----------------- | ------------------------------------------------------------------------------------------------------------------ | ------------ |
| `get_lighting`    | The `led_map` settings (on, indicators, effect, hue, saturation, brightness, speed, idle timeout) and their limits | no           |
| `set_lighting`    | Sets all of them at once, each clamped to its limits                                                               | yes          |
| `get_device_name` | The Bluetooth name, its longest length, the built-in name                                                          | no           |
| `set_device_name` | Renames the keyboard; empty goes back to the built-in name                                                         | yes          |

- **Messages:** `app/proto/zmk/hanks.proto`, a subsystem `hanks` at field 100
  of the Studio request and response. `app/proto/zmk/studio.proto` is this
  fork's copy of the upstream file with that one subsystem added; the build
  uses it in place of the zmk-studio-messages module's (`app/CMakeLists.txt`).
  When upstream changes its `studio.proto`, copy the change over.
- **Code:** `app/src/studio/hanks_subsystem.c`; the lighting through
  `zmk_led_map_get_settings` / `zmk_led_map_set_settings`
  (`app/src/led_map.c`), the name through `zmk_ble_set_device_name`.
- **Lighting set this way** shows at once, without the setting feedback the
  keys give, and is saved like a key's change (after the settings debounce).
- **The name** is kept over a restart by the Bluetooth stack. It can be at
  most `CONFIG_BT_DEVICE_NAME_MAX` bytes (16: it has to fit the advertising
  packet). A computer the keyboard is paired with may show the old name until
  the keyboard is removed there and paired again.
- **A build without `led_map` or without Bluetooth** answers the requests it
  can't serve with "RPC not found".

## Flashing

The board uses UF2 bootloader. Copy the generated `zmk.uf2` file to the mounted drive when in bootloader mode.
