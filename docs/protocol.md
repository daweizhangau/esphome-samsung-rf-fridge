# Samsung RF-series French-door fridge: display bus protocol (CN01)

> **How this was made.** This documentation was created independently by
> observing the serial traffic between the fridge's main board and its door
> display, and correlating it with what the display showed and which keys
> were pressed. Control was confirmed by answering the main board's polls with
> the same frames the display sends and reading the result back. No firmware
> was extracted, decompiled or modified, and no manufacturer documents are
> included.

Reverse-engineered on an SRF5300SD (main board DA92-01364D) in December 2026.
Entries marked ✅ were confirmed by experiment. Entries without ✅ are
observations or hypotheses.

## Overview

The main board does all the logic. The door display is a dumb terminal: the
main board polls it every 15 ms, sends it finished 7-segment bitmaps and
reads back which key is held. Nothing is stored in the display, so an ESP32
can replace it completely ("virtual display").

## Connector

CN01 is the 6-pin connector on the back of the display board. Pin names
follow the silkscreen on the display side. A harness through the door hinge
runs to the main board.

| Pin | Name | Signal |
|-----|------|--------|
| 1 | RX | main board → display (data) |
| 2 | TX | display → main board (data) |
| 3 | 12V | display supply |
| 4 | GND | ground |
| 5 | BZ_A | buzzer |
| 6 | BZ_B | buzzer |

The pin order at the main-board end of the harness is not the same as at the
display. Identify each wire by its signal before connecting anything. See
[hardware.md](hardware.md).

## Physical layer

- ✅ UART, 9600 baud, 8 data bits, no parity, 1 stop bit, with **inverted
  levels**: idle is low (0 V) and a start bit is high (about 2.7–3.3 V).
- ✅ A normal (non-inverted) UART reads framing errors on most bytes. The
  ESP32 UART can invert RX and TX in hardware.
- ✅ The ESP32's 3.3 V output is accepted by the main board's input.

## Frames

Every frame is `header cmd data… checksum`. ✅ The checksum is the XOR of all
bytes after the header. Example: `B3 19 24 37 0A`, where 19 ⊕ 24 ⊕ 37 = 0A.

| Header | Direction |
|--------|-----------|
| `B3` | main board → display |
| `9C` | display → main board |

The XOR checksum misses two flips of the same bit in different bytes. On a
long harness this does happen. The component therefore accepts a main-board
frame only when it repeats twice in a row, and a key only when it is seen in
two consecutive replies.

### Cycle

✅ The main board repeats a 60 ms cycle:

1. At t = 0, 15 and 30 ms: poll `B3 42 42`. The display answers about 5 ms
   later with a 7-byte reply.
2. At t = 45 ms: `B3 58` (digits, 10 bytes), `B3 5C` (icons, 10 bytes) and
   `B3 19 24 37 0A` back to back.

That is 50 polls per second, so a key held for 8 polls is a 160 ms tap.

Other main-board frames appear occasionally and are not decoded:
`B3 B0 B0 …`, `B3 D3 8A …`, `B3 DA 8A …`, `B3 F0 8F …`,
`B3 E0/DA/D8/D7 8C 96 00 ck`, `B3 E3 8C E3 00 8C`, `B3 E3 19 32 00 C8`,
`B3 E5 19 32 00 …` and `B3 EA 28 64 …`. `B3 19 24 37 0A` changed to
`B3 09 24 27 0A` right after the unit was switched to °F.

## Display → main board: keys

✅ Reply: `9C b1 KK 00 00 00 ck`.

| KK | Key |
|----|-----|
| `00` | none |
| `10` | ○ (centre, "select") |
| `02` | › (right) |
| `80` | ‹ (left) |

b1 reads `0A` when idle and drops to `07`–`09` while a finger is on the
panel. The main board accepts key frames with b1 = `0A`.

Codes `40`, `20`, `08` and `04` were each seen once and are unknown. Holding
‹ and › together enters service modes (see [Safety](#safety)).

## Main board → display: digits

`B3 58 d0 d1 d2 d3 d4 d5 d6 d7 ck`

| Byte | Meaning |
|------|---------|
| d0 | fridge tens |
| d2 | fridge ones |
| d4 | freezer tens (includes the minus sign) |
| d6 | freezer ones |
| d3, d7 | bit `80`: the °F labels ✅ |
| d1, d5 | always `00` so far |

All bytes are `00` while the screen is asleep. The main board also does the
blinking: a blinking row alternates between its value and `00` about twice a
second.

**Ones** (bits `80 40 20 10 08 04 02` = segments a b c d e f g):

| Byte | Digit | | Byte | Digit |
|------|-------|-|------|-------|
| `FC` | 0 ✅ | | `B6` | 5 ✅ |
| `60` | 1 ✅ | | `BE` | 6 ✅ |
| `DA` | 2 ✅ | | `E0` | 7 ✅ |
| `F2` | 3 ✅ | | `FE` | 8 ✅ |
| `66` | 4 ✅ | | `F6` | 9 ✅ |

**Tens** use another map: a=`40` b=`20` c=`10` d=`08` e=`04` f=`02` g=`01`,
and `80` is the minus sign.

| Byte | Shows |
|------|-------|
| `00` | blank ✅ |
| `80` | − ✅ (for example −2) |
| `B0` | −1 ✅ |
| `ED` | −2 ✅ |
| `79` | 3 ✅ (°F) |

The other tens digits follow from the map (`33` = 4, `5B` = 5, and so on).

## Main board → display: icons

`B3 5C e0 e1 e2 e3 e4 e5 e6 e7 ck`

| Byte | Value | Meaning |
|------|-------|---------|
| e0 | `C0` | the °C labels ✅ |
| e2 | `C0` | ice maker ON ✅ |
| e2 | `30` | ice maker OFF ✅ |
| e2 | `F0` | both ON and OFF labels (ice maker row being edited) ✅ |
| e4 | `0C`, blinking about 1 Hz | door alarm bell ✅ |
| e0/e7 | `08` for one frame | possibly the key beep |

## Screens

- **Asleep:** everything `00`.
- **Ready screen:** shown when the fridge door opens, or after the first ○.
  It shows the **measured** temperatures. For about 1–2 minutes after an
  edit it may show the setpoints instead. ✅ Proven with the fridge set to 7:
  the door screen read 3, then 5, then 6 over several minutes.
- **Edit screen:** shown after a further ○. The selected row blinks and
  every row shows its **setpoint**. Only this screen can be trusted for
  setpoints. ✅ With setpoint 3 and measured 4, the ready screen showed 4 and
  the blinking edit row showed 3.

✅ The display sits inside the fridge compartment, so its screen is on
exactly while the fridge door is open (an ~20 s opening kept it on for
18.8 s). Opening only the freezer produces nothing on the bus. There is no
dedicated door bit.

## Menu

✅ From the ready screen, each ○ moves one row: **fridge → freezer → C/F →
ice maker**. Only one setting can be changed per pass: after a change, ○
commits it and returns to the ready screen. With no change, ○ moves to the
next row. With no key for about 5–10 s, the edit times out and nothing
changes.

| Row | How it shows | ‹ | › | Confirmed |
|-----|--------------|---|---|-----------|
| Fridge | fridge digits blink | −1 | +1 | ✅ |
| Freezer | freezer digits blink | −1 | +1 | ✅ |
| C/F | both °C (e0 `C0`) and °F (d3/d7 `80`) labels lit, the chosen one blinks | °F | °C | ✅ |
| Ice maker | e2 shows `F0` ("ON OFF"), the chosen value blinks | ON | OFF | ✅ |

Notes:

- On the ice maker row, the blink-off phase shows only the label that is
  **not** chosen: `30` while ON is chosen, `C0` while OFF is chosen.
- After the committing ○, the ice maker label blinks for about 5 s before it
  shows steady.
- ○ on the ice maker row without ‹ or › re-commits the current value.
- ✅ With no physical display, an injected ○ wakes the screen with the door
  shut. The first ○ only wakes it, and the next one enters the edit.

### Proven sequences

| Change | Keys |
|--------|------|
| Fridge 3 → 4 | ○ (wake) ○ › ○ |
| Freezer −19 → −20 | ○ (wake) ○ ○ ‹ ○ |
| Ice maker off | ○ (wake) ○ ○ ○ ○ › ○ |
| Ice maker on | ○ (wake) ○ ○ ○ ○ ‹ ○ |
| Unit °C | ○ (wake) ○ ○ ○ › ○ |

The component never plays these blindly. It presses one key, checks the
screen, and only then presses the next one.

## Temperature unit

✅ °C ready screen: e0 = `C0`, d3/d7 = `00`. °F ready screen: e0 = `00`,
d3/d7 = `80`. In °F, fridge 3 °C reads `79 E0` = 37 and freezer −19 °C reads
`80 DA` = −2. The C/F row lights both labels at once, so the unit is only
read from a steady screen away from that row.

## Safety

- Never send ‹ and › together. On these fridges that combination opens test
  mode (forces the compressor on for 24 h), demo mode (stops cooling) and the
  engineer menu. The component can only send one of ○, ‹ or › at a time.
- Never connect anything to the 12 V or buzzer pins of CN01.
