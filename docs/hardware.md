# Hardware, wiring and installation

> ⚠️ The main board is behind the fridge's back cover, next to mains wiring.
> **Unplug the fridge** before you open it or touch any wiring. Opening the
> fridge may void its warranty, and wiring mistakes can damage it. You do
> this at your own risk.

## What you need

| Part | Notes |
|------|-------|
| ESP32 dev board | Any classic ESP32 (`esp32dev`) with free GPIO16/17 and a 5 V `VIN` pin. **Prefer one with an external antenna** (for example an ESP32-WROOM-32U board with an IPEX antenna). Inside the back cover the signal was only −80 to −90 dBm with a PCB antenna. |
| 12 V → 5 V step-down (buck) module | About 500 mA or more. Set or check the output at 5.0 V before connecting the ESP32. |
| 470 µF electrolytic capacitor, ≥ 10 V | On the 5 V output. Smooths the ESP32's Wi-Fi current spikes. |
| 2 × 0.1 µF ceramic capacitors | On the 5 V output and at the ESP32's `VIN`. |
| 1 kΩ resistor | In series with the ESP32's RX input (GPIO16). Recommended. |
| 10 kΩ resistor | Pull-down from the ESP32's TX line (GPIO17) to GND, so the bus stays idle (low) while the ESP32 boots. Recommended. |
| Wires and connectors | To tap the display harness at the main board. |

## Option A: virtual display (tested)

The ESP32 replaces the door display. The display is **unplugged**, and the
ESP32 takes everything it needs from the display harness at the main board:
two data wires, and 12 V and GND for its power.

```
 main board, display harness               ESP32
 ───────────────────────────               ─────
 data out (main board TX) ──── 1 kΩ ────── GPIO16  (bus_rx_pin)
 data in  (main board RX) ───────┬──────── GPIO17  (main_tx_pin)
                                 └─ 10 kΩ ─ GND
 GND ───────────────────────────────────── GND  (and step-down IN−)
 12 V ──────────────────────────────────── step-down IN+  (see Power)
 buzzer A/B ───── not connected
```

```yaml
samsung_rf_fridge:
  inline: true
```

## Option B: keep the physical display (not tested yet)

The ESP32 sits between the display and the main board. The display still
shows everything and its keys still work: the ESP32 forwards a key to the
main board only when it is sure of it (valid checksum, same key in two
frames). The display's TX wire is cut from the main board and goes to the
ESP32 instead.

```
 main board                     ESP32                        display (CN01)
 ──────────                     ─────                        ──────────────
 TX  ─────────────────┬─ 1 kΩ ─ GPIO16                     ┌─ pin 1 RX
                      └────────────────────────────────────┘
 RX  ──────────┬──────────────  GPIO17
               └─ 10 kΩ ─ GND
                                GPIO32 ─ 1 kΩ ──────────────── pin 2 TX
 GND ───────────────────────── GND ─────────────────────────── pin 4 GND
 12 V ─────────────────────── step-down IN+ ┐
                                            └────────────────── pin 3 12V
```

```yaml
samsung_rf_fridge:
  inline: true
  display_rx_pin: 32
  display_ok:
    name: "Display replying"
```

Caveats:

- **Untested.** This mode was built and partly tried during development, but
  the complete setup has not been run on a fridge. Bench test it first.
- **Signal levels.** The display's TX high level is only about 2.7 V, and
  early tests with marginal wiring misread some bits. If `Display replying`
  flickers, or keys from the display are missed, add a level shifter or a
  comparator on GPIO32. Missed display keys are harmless (they are simply
  not forwarded), but they make the display feel unresponsive.
- **Never connect GPIO17 in parallel with the display's TX.** Two outputs on
  the main board's RX make both fail. Option B needs the display's TX wire
  cut from the main board.

## Power

Power the ESP32 from the **12 V and GND of the display harness** through a
12 V → 5 V step-down module. With Option B the display shares this 12 V.

```
 12 V ──────── step-down IN+ ── OUT+ (5 V) ─┬── 470 µF + ──┬── ESP32 VIN
 GND  ──────── step-down IN− ── OUT− ───────┴── 470 µF − ──┴── ESP32 GND
                               (2 × 0.1 µF across 5 V/GND: one at the module, one at VIN)
```

**Fallback.** On the developer's unit the 12 V supply of the display port was
damaged during development, so the ESP32 is powered from another header at
the **top-right corner of the main board**: counting from the top, **pin 2
is GND and pin 5 is 12 V**. The other pins there that read about 5 V are
signals, not a supply, so don't power anything from them. Your board may
differ, so measure first.

The ESP32's GPIOs are 3.3 V. The main board's TX high level is about
2.7–3.3 V, so no level shifter is needed for Option A.

## Identify the wires first

The order of the wires at the main-board end of the harness is **not** the
same as the CN01 pin order at the display. Identify every wire by its signal:

1. With the display still connected and the fridge powered, measure each wire
   against the fridge chassis or a known GND:
   - **12 V**: a steady 12 V.
   - **GND**: 0 V, and continuity to the main board's ground with the fridge unplugged.
   - **Data (both)**: near 0 V with a little activity. On a scope or logic
     analyser both show bursts every 15 ms (idle low, inverted UART).
   - **Buzzer (2 wires)**: no constant voltage.
2. To tell the two data lines apart, connect one at a time to GPIO16 (with
   GND) and run the ESP32 in listen-only mode (`inline: false`). The wire that
   produces `digits …` and `icons …` lines in the log (tag `samsung_rf.decode`)
   is the main board's TX. The other data wire goes into the main board's RX.
3. Label the wires before you unplug the display.

## Installation steps

1. **Bench test the harness first.** Flash the ESP32 over USB, connect it to
   the fridge by data and GND only, and power it from USB. Check the logs:
   `Main board polling` should be on and the ready screen should decode when
   the fridge door opens.
2. Unplug the fridge, then the display, and wire the ESP32's TX (GPIO17) to
   the main board's RX wire (for Option B, also the display's TX to GPIO32,
   and reconnect the display). Set `inline: true`.
3. Power the fridge back on. The main board keeps polling, and the ESP32
   answers. Open the fridge door: `Fridge door` turns on, and the fridge and
   freezer temperatures appear.
4. Only when all of that works, unplug the fridge again and move the ESP32
   to the 12 V supply through the step-down module. Measure the module's
   output at 5 V **before** connecting the ESP32.
5. Mount the ESP32 inside the back cover, away from mains wiring, with its
   antenna as far from metal as you can.

## Lessons from development

- **Check the orientation at both ends.** A reversed connector at the main
  board put 12 V where it didn't belong and damaged the 12 V supply of the
  display port on the main board. The rest of the main board survived.
- **Bench test before powering from the fridge.** One ESP32 died after being
  powered from the fridge for the first time; the cause was never found.
  Power the ESP32 from USB until the wiring is proven, and measure the supply
  before connecting it.
- **Wi-Fi inside the cover is weak.** Expect −80 to −90 dBm with a PCB
  antenna. It works, but an external antenna gives margin.
- **The XOR checksum is weak.** Long hinge wiring causes occasional double
  bit errors. The component accepts a frame only when it repeats, so a
  corrupted frame is never acted on.
