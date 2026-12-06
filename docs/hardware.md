# Hardware, wiring and installation

> ⚠️ The main board is behind the fridge's back cover, next to mains wiring.
> **Unplug the fridge** before you open it or touch any wiring.

## What you need

| Part | Notes |
|------|-------|
| ESP32 dev board | Any classic ESP32 (`esp32dev`) with free GPIO16/17 and a 5 V `VIN` pin. **Prefer one with an external antenna** (for example an ESP32-WROOM-32U board with an IPEX antenna). Inside the back cover the signal was only −80 to −90 dBm with a PCB antenna. |
| 12 V → 5 V step-down (buck) module | About 500 mA or more. Set or check the output at 5.0 V before connecting the ESP32. |
| 470 µF electrolytic capacitor, ≥ 10 V | On the 5 V output. Smooths the ESP32's Wi-Fi current spikes. |
| 2 × 0.1 µF ceramic capacitors | On the 5 V output and at the ESP32's `VIN`. |
| 1 kΩ resistor | In series with the ESP32's RX input (GPIO16). Recommended. |
| 10 kΩ resistor | Pull-down from the ESP32's TX line (GPIO17) to GND, so the bus stays idle (low) while the ESP32 boots. Recommended. |
| Wires and connectors | To tap the display harness at the main board, and the 12 V header. |

## Wiring

The ESP32 replaces the door display ("virtual display"). The display is
**unplugged**, and only three wires go to the display harness at the main
board:

```
 main board, display harness               ESP32
 ───────────────────────────               ─────
 data out (main board TX) ──── 1 kΩ ────── GPIO16  (bus_rx_pin)
 data in  (main board RX) ───────┬──────── GPIO17  (main_tx_pin)
                                 └─ 10 kΩ ─ GND
 GND ───────────────────────────────────── GND
 12 V ─────────── not connected to the bus side
```

```
 main board 12 V header                     power
 ──────────────────────                     ─────
 12 V ──────── step-down IN+ ── OUT+ (5 V) ─┬── 470 µF + ──┬── ESP32 VIN
 GND  ──────── step-down IN− ── OUT− ───────┴── 470 µF − ──┴── ESP32 GND
                               (2 × 0.1 µF across 5 V/GND: one at the module, one at VIN)
```

On the developer's unit, a header at the **top-right corner of the main
board** supplies 12 V: counting from the top, **pin 2 is GND and pin 5 is
12 V**. The other pins that read about 5 V there are signals, not a supply,
so don't power anything from them. Your board may differ, so measure first.

The ESP32's GPIOs are 3.3 V. The bus high level is about 2.7–3.3 V, so no
level shifter is needed.

## Identify the wires first

The order of the wires at the main-board end of the harness is **not** the
same as the CN01 pin order at the display. Identify every wire by its signal:

1. With the display still connected and the fridge powered, measure each wire
   against the fridge chassis or a known GND:
   - **12 V**: a steady 12 V.
   - **GND**: 0 V, and continuity to the 12 V header's GND with the fridge unplugged.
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
   the main board's RX wire. Set `inline: true`.
3. Power the fridge back on. With no display the main board keeps polling,
   and the ESP32 answers. Open the fridge door: `Fridge door` turns on, and the
   fridge and freezer temperatures appear.
4. Only when all of that works, unplug the fridge again and move the ESP32
   to the 12 V supply through the step-down module. Measure the module's
   output at 5 V **before** connecting the ESP32.
5. Mount the ESP32 inside the back cover, away from mains wiring, with its
   antenna as far from metal as you can.

## Lessons from development

- **Check the orientation at both ends.** A reversed connector at the main
  board put 12 V backwards into the display, which now sits in a reboot loop.
  The main board survived.
- **Bench test before powering from the fridge.** One ESP32 died after being
  powered from the fridge for the first time; the cause was never found.
  Power the ESP32 from USB until the wiring is proven, and measure the supply
  before connecting it.
- **Wi-Fi inside the cover is weak.** Expect −80 to −90 dBm with a PCB
  antenna. It works, but an external antenna gives margin.
- **The XOR checksum is weak.** Long hinge wiring causes occasional double
  bit errors. The component accepts a frame only when it repeats, so a
  corrupted frame is never acted on.
