# ESPHome Samsung RF French-door Fridge

Local control of **Samsung RF-series French-door refrigerators** from Home
Assistant, with no cloud and no SmartThings.

An ESP32 replaces the door display on the display bus (CN01) and becomes a
"virtual display". It reads what the main board would show and presses the
panel keys itself, checking the screen after every press. The fridge door
can stay closed.

> ⚠️ **Safety: read before you start.**
>
> - Installing this means opening the fridge's back cover. Inside are **mains
>   voltage** and a 12 V supply. **Unplug the fridge** before touching
>   anything, and only do this if you are competent with electrical work.
> - Opening or modifying the fridge **may void its warranty**.
> - Wiring mistakes can damage the fridge. During development, a connector
>   wired the wrong way round damaged the 12 V supply of the display port on
>   the main board. Follow [docs/hardware.md](docs/hardware.md) and bench test
>   first.
> - A fridge keeps food safe. Check that it is still cooling after any change,
>   and keep the **Key injection** switch off if you only want to read.
> - Everything here is provided **as is, without warranty of any kind**, and
>   you use it **at your own risk** (see [LICENSE](LICENSE)).

> **Not affiliated with Samsung.** This is an independent, unofficial project
> made by observing the signals between the fridge's own parts. It is not
> affiliated with, endorsed by or supported by Samsung. "Samsung" and model
> names are trademarks of their respective owners and are used only to say
> which appliances this works with. No Samsung firmware, documents or logos are
> included.

## Features

- **Fridge** and **Freezer** thermostats: measured temperature, and a target
  you can set from Home Assistant (fridge 1–7 °C, freezer −23 to −14 °C)
- **Ice maker** switch, for example to switch it off when power is scarce
- **Fridge door** sensor and **Door open too long** alarm
- What the panel actually shows: fridge and freezer setpoints, ice maker
  state and temperature unit
- Safe control:
  - Closed loop: one key at a time, the screen is checked before the next.
    If anything looks wrong it stops before saving, and the panel times out
    with nothing changed.
  - One pending value per setting, and the latest request wins. Sending 4, 6,
    4, 7, 3 in quick succession only applies 3, or nothing if it is already 3.
  - Failed changes are retried (after 1, 2, 4 and 8 minutes, then on the next
    door opening) and survive an ESP32 restart.
  - If someone switches the panel to °F, it is switched back to °C
    (`keep_celsius`).
  - A **Key injection** switch freezes all control instantly.

## Compatibility

Developed and tested on an **SRF5300SD** (main board
DA92-01364D). Other Samsung RF-series French-door fridges from around 2021 (RF18A to RF57B
families) use the same style of door display with ○ ‹ › keys and will likely
work. Reports from other models are welcome.

## Hardware

An ESP32 dev board, a 12 V → 5 V step-down module and a few capacitors and
resistors, all connected to the display harness at the main board:

- **Option A, virtual display (tested):** the display is unplugged. The
  ESP32 uses the main board's TX (→ GPIO16), RX (← GPIO17), GND and 12 V.
- **Option B, keep the display (not tested yet):** the display stays
  connected and its key presses are forwarded through the ESP32 (display TX
  → GPIO32).

**Read [docs/hardware.md](docs/hardware.md) before wiring anything.** It has
the parts list, the wiring and power diagrams, how to identify each wire, and
the lessons learned the hard way.

## Installation

### Quick start (package)

The package brings every entity with default names:

```yaml
packages:
  samsung_fridge: github://daweizhangau/esphome-samsung-rf-fridge/packages/samsung_rf_fridge.yaml@main

esp32:
  board: esp32dev
  framework:
    type: esp-idf
```

A complete device config is in
[example/samsung-fridge.yaml](example/samsung-fridge.yaml).

Package settings merge with your own, so you can rename or remove entities:

```yaml
samsung_rf_fridge:
  door_alarm:
    name: "Fridge door alarm"   # rename
  icons_raw: !remove            # drop
```

Different pins: set the substitutions `fridge_bus_rx_pin` and
`fridge_main_tx_pin`.

### Manual

Pick only the entities you want:

```yaml
external_components:
  - source: github://daweizhangau/esphome-samsung-rf-fridge@main
    components: [samsung_rf_fridge]

samsung_rf_fridge:
  id: fridge_bus
  inline: true
  bus_rx_pin: 16
  main_tx_pin: 17
  fridge:
    name: "Fridge"
  freezer:
    name: "Freezer"
  ice_maker:
    name: "Ice maker"
  key_injection:
    name: "Key injection"
    restore_mode: ALWAYS_ON
  fridge_door:
    name: "Fridge door"
```

Requires ESPHome with the `esp-idf` framework on a classic ESP32.

### Options

| Key | Default | Description |
|---|---|---|
| `inline` | `false` | `true`: the ESP32 answers the main board's polls (display unplugged). Required for control. `false`: listen only, in parallel with the display. |
| `bus_rx_pin` | `16` | Input from the main board's TX |
| `main_tx_pin` | `17` | Output to the main board's RX (inline only; leave unconnected otherwise) |
| `display_rx_pin` | `32` | Input from a physical display's TX (Option B, untested): its key presses are forwarded |
| `keep_celsius` | `true` | Switch the panel back to °C if it is ever set to °F |

### Entities

| Key | Type | Description |
|---|---|---|
| `fridge`, `freezer` | climate | Measured temperature and target. Setting the target presses the keys. |
| `ice_maker` | switch | Ice maker on/off. Shows the wanted value while a change is pending. |
| `key_injection` | switch | Allows key presses. Off: read only. |
| `fridge_door` | binary_sensor | The screen is on exactly while the fridge door is open. |
| `door_alarm` | binary_sensor | The door alarm bell is showing. |
| `fridge_setpoint`, `freezer_setpoint` | sensor | Setpoints as last read from the panel's edit screen |
| `ice_maker_actual` | binary_sensor | Ice maker state as the panel shows it |
| `temperature_unit` | text_sensor | °C or °F |
| `pending_change` | text_sensor | Changes waiting to be applied, or `none` |
| `screen` | text_sensor | off / showing temperatures / awake / editing (diagnostic) |
| `main_bus_ok`, `display_ok` | binary_sensor | Main board polling / physical display replying (diagnostic) |
| `key` | text_sensor | Key pressed on a physical display (diagnostic) |
| `icons_raw`, `digits_raw` | text_sensor | Raw frame bytes, for protocol work (diagnostic) |

## How it works

- **Reading.** The main board sends the display finished 7-segment bitmaps.
  The component decodes them, accepts a frame only when it arrives twice in a
  row (the XOR checksum is weak), and takes setpoints only from the blinking
  edit screen. The ready screen shows measured temperatures.
- **Door.** The display sits inside the fridge, so its screen is on exactly
  while the fridge door is open. A wake caused by the ESP32's own key press
  is not reported as a door opening.
- **Updates.** Measured temperatures update when the fridge door opens. After
  a change from Home Assistant, the setpoints are read back from the panel.
- **Changes.** The ESP32 presses ○ to wake the panel and step to the row,
  then ‹ or › one step at a time, then ○ to save, checking the screen after
  every press. See [docs/protocol.md](docs/protocol.md#menu).
- **After a restart.** It never assumes the panel's state. It waits until the
  main board is polling and any half-done edit has timed out, then re-runs
  each pending change from the start.

## Troubleshooting

| Symptom | Check |
|---|---|
| `Main board polling` is off | GND and the main board TX wire on GPIO16. Wrong wire? See [hardware.md](docs/hardware.md#identify-the-wires-first). |
| Temperatures never appear | Open the fridge door: values only arrive while the screen is on. |
| Changes stay pending | `Key injection` must be on, and `inline: true` with GPIO17 wired to the main board's RX. Check the logs (tag `samsung_rf`). |
| Weak Wi-Fi | Use a board with an external antenna. |

For protocol work, the `samsung_rf.decode` log tag prints every decoded
frame, and this API action presses a single key:

```yaml
api:
  actions:
    - action: inject_key        # code: 16 = ○, 2 = ›, 128 = ‹ (anything else is refused)
      variables: {code: int, polls: int, touch: int}
      then:
        - lambda: 'id(fridge_bus).inject_key(code, polls, touch);'   # polls: 8 ≈ 160 ms, touch: 10
```

## Protocol

[docs/protocol.md](docs/protocol.md) covers the connector, the bus, the frame
format, the digit and icon maps, the screens and the menu, including the key
sequences for every setting.

It was worked out independently from the bus traffic, compared with what the
display showed. No firmware was extracted or modified, and no manufacturer
documents are included.

## Contributing

Captures from other models are welcome. Enable the `samsung_rf.decode` log,
note what the panel shows at the same moment, and open an issue.

## License

MIT, see [LICENSE](LICENSE). Provided as is, without warranty. Samsung and
its model names are trademarks of Samsung Electronics; this project is not
affiliated with or endorsed by Samsung.
