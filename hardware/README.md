# Building the hardware

Two parts, a 3D-printed mount, and a handful of wires. Read the whole page before you touch your motherboard.

<p align="center"><img src="images/plugged-in.jpg" alt="The finished device: ESP32-S3 + MOSFET on the printed mount, USB-C cables and PWR_SW wires attached" width="560"></p>

## Parts

| Part | Notes |
|---|---|
| **ESP32-S3 dev board + screw-terminal adapter** — [Amazon, $12.99](https://www.amazon.com/dp/B0H1P796FF) | Must have **two USB-C ports**: one goes through a USB-UART chip (CH343 here) and is used for flashing and the serial link; the other is the S3's native USB. N16R8 here; flash/PSRAM size isn't critical. |
| **Dual-MOSFET trigger module** (HW-517 / D4184 style, 5–36 V, 15 A) — [Amazon, 10-pack $7.29](https://www.amazon.com/dp/B0GWLZ5MXX) | Used as a **low-side switch** across the PWR_SW header. One is enough. Board silkscreen varies by seller. |
| 10 kΩ resistor | From the MOSFET's trigger input to GND (the pulldown). Optional, recommended — see below. |
| 2 × USB-C cables | Each is cut and spliced to 4 female jumper wires — see [the cable](#the-usb-cables). |
| Female jumper wires | PWR_SW (2) and MOSFET control (2: GND + trigger). |
| 3D-printed mount | [`on-erator.stl`](on-erator.stl) / [`on-erator.3mf`](on-erator.3mf) |
| A multimeter | Not optional: you'll use it before connecting anything to the motherboard. |

**Cost:** the two parts you must buy are $20.28 together; the rest is scraps (and 16 g or so of filament).
You'll have nine spare MOSFET modules — find something else to switch.

## The mount

`on-erator.stl` is a **110 × 112 × 6.5 mm** plate with bosses for the ESP32-S3 adapter and the MOSFET module, sized to
screw into a **5.25" drive-bay tray** (the tool-less kind that slides in and out of the case). The mesh is watertight
(36 k triangles) and prints flat with a stock profile. Ours (see the slicer settings stored in the 3MF): PLA, **0.3 mm
layers, 15 % infill, no supports**, a 0.6 mm nozzle on a Flashforge Adventurer 5M Pro (Bambu Studio / Orca project). It uses
roughly 16 g of filament.

The screw holes have threads modeled in, but they print as small nubs (at least on the M4 holes) rather than clean threads;
self-tapping screws bite into the plastic and hold fine. A rotatable 3D preview and download live on the [project page](https://vibes.seanmchugh.dev/on-erator).

<p align="center"><img src="images/on-erator-bare.jpg" alt="The bare build, top view" width="360"></p>

## Wiring

<p align="center"><img src="wiring.svg" alt="Wiring diagram" width="900"></p>

### 1. The MOSFET is a *low-side* switch — polarity matters

On this kind of module the `+` terminals are connected straight through; only the **minus** side switches. So use
**only `OUT-` and `VIN-`** and leave `VIN+`/`OUT+` unconnected.

- motherboard **PWR_SW 3.3 V pin → `OUT-`**
- motherboard **PWR_SW ground pin → `VIN-`**

Get it backwards and the MOSFET's body diode conducts all the time: the PC sees the power button held down.
**Check before connecting:** with the module unpowered, put a multimeter in diode mode across `OUT-` and `VIN-`. It
should read open in one direction and about 0.5 V in the other. Wire the open direction toward the 3.3 V pin.
The front-panel button stays connected too (splice it in parallel with a female-to-female jumper); the MOSFET just closes
the same circuit.

### 2. Control wires

- ESP32-S3 **GPIO 17 → the module's trigger input** (labelled PWM/TRIG on its small control header)
- ESP32-S3 **GND → the module's GND** (same header)

GPIO 17 is driven **LOW at boot** and HIGH only while a power pulse is running. Don't change the pin without changing
`RELAY_PIN` in the firmware.

### 3. The 10 kΩ pulldown (optional, recommended)

A MOSFET gate that isn't driven by anything *floats*, and a floating gate can pick up enough stray charge to turn the
switch on. The firmware drives the pin low as early as it can, but the pin floats for a moment while the chip boots. A
10 kΩ resistor from the trigger input to GND holds it low through that moment. We saw odd behaviour on a bench setup before
adding one and couldn't conclusively separate cause and effect, so treat this as cheap insurance rather than proven necessary.

<p align="center"><a href="images/pull-down.jpg"><img src="images/pull-down.jpg" alt="Close-up: the 10k resistor from the trigger terminal to ground" width="300"></a></p>

### 4. The USB cables

Both USB-C ports go to **motherboard USB 2.0 headers** (not USB 3). Each cable needs the four USB 2.0 lines:
5 V, D−, D+, GND — typically red, white, green, black. **Verify the colours with a meter** (VBUS to GND = 5 V on a
live port) and check your motherboard manual for the header pinout. One 9/10-pin header serves two ports, so both cables
can share a header.

<p align="center"><img src="images/usb-pin-cable.jpg" alt="A USB-C cable spliced to four jumper wires" width="420"></p>

The headers must stay powered when the PC is off (they do by default on the board we used). If yours doesn't, look in the
BIOS for **ErP**, **EuP** or **Deep Sleep** and leave it disabled, or a "USB power in S5 / standby" option and turn it on.
Quick test: plug any USB device into one of those ports, shut the PC down, and see if it stays powered. If the board
can't do it, you'll need another 5 V feed (a standby line from the PSU, or an external USB supply), which means more wiring.

### 5. Windows power-button setting

Windows is set to **shut down** when the power button is pressed. That's what makes a "press" turn a running PC off, and
it's why the firmware refuses to press power on a PC that looks on. Don't change it to "sleep" unless you know what you want.

## Bench test (before it goes in the case)

1. Flash the firmware with the MOSFET output disconnected from the motherboard.
2. Open the portal, and use the built-in **dry-run** switch (`POST /dryrun?min=10&assumeOff=1`, see
   [docs/HTTP-API.md](../docs/HTTP-API.md)) to see the decisions the firmware makes without it driving the pin.
3. With a meter in continuity mode across `OUT-`/`VIN-`, trigger a real power pulse (portal → Power) and confirm it
   closes briefly and releases.
4. Only then connect PWR_SW. Do the first real test with the PC **off**.

## Installing it

Slide the tray into a free 5.25" bay, route the two USB cables and the two PWR_SW wires to the motherboard's headers, and
you're done.

<p align="center"><img src="images/home.jpg" alt="The device installed in its drive-bay tray" width="460"></p>
