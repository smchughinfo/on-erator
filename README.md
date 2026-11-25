# ON-erator

**It's a $20 finger inside your computer.**

A small ESP32-S3 board that lives inside your desktop PC and does the one job that comes before every
remote-desktop tool: **it powers the machine on and logs it in.** After that it keeps going — every monitor,
live, with keyboard and mouse — from any browser, on a schedule, with guardrails so it can never press the power
button on a PC that's already running.

<p align="center"><img src="hardware/images/plugged-in.jpg" alt="The ON-erator: an ESP32-S3 and a MOSFET module on a 3D-printed bay mount" width="520"></p>

▶ **[Watch it work (20 s)](https://cdn.vibes.seanmchugh.dev/onerator.mp4)** — typing "WOW!" into Inkscape from a browser.
· 🌐 **[Project page](https://vibes.seanmchugh.dev/on-erator)** · 📦 License: MIT

---

## What it does

| | |
|---|---|
| **Power, with guardrails** | Power on / short press / soft shutdown / force off from a web page. A scheduled or manual "power on" is **refused if the PC already looks on** (service PING *or* the board's USB host state), because pressing the button on a running PC shuts it down. |
| **Boots *and* logs in** | After power-on the board waits for the Windows sign-in screen, wakes it with a key press, and types your PIN once — using a real USB keyboard, not Bluetooth. |
| **Every screen, live** | A custom video path: the PC's GPU encodes the monitor you pick to H.264, the board relays it over USB and WiFi, your browser plays it with Media Source Extensions. All monitors, any layout, portrait too. The board never decodes a pixel. |
| **Keyboard & mouse** | Type text, Enter/Tab/Esc/arrows, click / right-click / double-click anywhere on any monitor, zoom into a region. |
| **Schedules** | Local-time (DST-aware) on/off schedules stored on the board. Scheduled shutdowns are skipped if you were at the keyboard in the last 3 hours. |
| **Private by design** | Password **+** authenticator code to sign in. Put it behind a WireGuard/OpenVPN VPN so nothing is exposed to the internet — [docs/VPN.md](docs/VPN.md). |

### Not a worse IP-KVM — a different tool

An IP-KVM plugs into your video output and keyboard port and gives you the machine *before* it has an OS: BIOS,
boot failures, a broken Windows. **It can do that; ON-erator can't.** Reach for one when the machine is broken.

Reach for ON-erator when the machine is fine and you just need it to *be on, logged in, and visible*, wherever you are —
and then use RDP, a remote-desktop tool, or an AI agent the way you normally would. Because it captures from inside
Windows, it handles **every** monitor (built and tested on seven, including portrait ones) and never touches your display layout.

## How it works

```mermaid
flowchart LR
  B["Browser / phone<br/>(over your VPN)"] -- HTTP --> S["ESP32-S3"]
  S -- "GPIO 17 → MOSFET" --> P["Motherboard PWR_SW header"]
  S -- "native USB:<br/>HID keyboard + video channel" --> W["Windows PC"]
  S <-- "UART (CH343) serial" --> V["ON-erator service<br/>(Windows, SYSTEM)"]
  V -- "helper in your session" --> D["screenshots · mouse · idle time"]
  V -- "ffmpeg (GPU H.264)" --> S
```

Details: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md), the custom video pipeline and the bugs it taught us:
[docs/VIDEO.md](docs/VIDEO.md).

## The whole point: getting back to your agent

If you run an AI agent on your home PC, a reboot used to mean it was gone until you got home. With ON-erator the whole
sequence runs by itself, about **two to three minutes** from the button press (it depends on your drives and how Windows
feels that day):

1. ON-erator presses power and waits for the sign-in screen.
2. It wakes the screen and types your PIN.
3. Your remote-access tool (Tailscale, RustDesk, RDP, whatever you use) starts with Windows.
4. A startup script launches your agent, so it's waiting when you connect.

The scripts for step 4 are in [`cc_launcher/`](cc_launcher/): `cc_launcher.sh` starts Claude Code in a detached tmux
session inside WSL with Remote Control enabled, and `cc_launcher.bat` is the Windows wrapper to drop in your startup
folder (`shell:startup`). Edit them for your own agent and working folder.

> `--dangerously-skip-permissions` lets the agent act without asking. Only use it on a machine and in a folder where you're
> comfortable with that.

### Or let your agent build the whole thing

ON-erator was built by a person and an AI agent, hour by hour, on real hardware, so this repo is written for agents. It
includes [AGENTS.md](AGENTS.md) with the safety rules, a phase-by-phase build with a check after every step, and a list of
the traps that cost the most time. Paste this into your agent:

```text
I want to build the ON-erator from https://github.com/smchughinfo/on-erator. Read AGENTS.md, README.md and hardware/README.md first. Work in phases and verify each one before starting the next. Ask me before doing anything physical or irreversible — wiring, pressing the power button, flashing, installing the service, changing Windows or router settings. Never print, log or commit my passwords, PIN, WiFi password or authenticator secret; I'll type secrets into tools/gen-config.py myself. Never press the power button on a PC that's on. Start by checking my prerequisites and asking me what hardware I have.
```

## Parts (≈ $20)

| Part | Cost | Notes |
|---|---|---|
| ESP32-S3 dev board **with screw-terminal adapter** (N16R8, two USB-C ports) | $12.99 | [Amazon](https://www.amazon.com/dp/B0H1P796FF) — any S3 board with *two* USB-C ports (UART bridge + native USB) works |
| Dual-MOSFET trigger module, 10-pack (HW-517 / D4184 style) | $7.29 | [Amazon](https://www.amazon.com/dp/B0GWLZ5MXX) — you need one; nine spares |
| 10 kΩ resistor | pennies | optional but recommended (gate pulldown) |
| 2 × USB-C cable, a few female jumper wires, ~16 g of PLA | scraps | one cut-and-spliced USB cable per header, see [hardware/](hardware/) |

Print the mount from [`hardware/on-erator.stl`](hardware/on-erator.stl) (also [`.3mf`](hardware/on-erator.3mf)) —
a 110 × 112 mm plate that mounts in a 5.25" drive-bay tray. Wiring: [hardware/wiring.svg](hardware/wiring.svg).
Full build guide: **[hardware/README.md](hardware/README.md)**.

## Quick start

You need: Windows 10/11 desktop, an NVIDIA GPU for the default encoder (other encoders: [docs/VIDEO.md](docs/VIDEO.md)),
[.NET 10 SDK](https://dotnet.microsoft.com/download), [ffmpeg](https://ffmpeg.org/) at `C:\ffmpeg\bin\ffmpeg.exe`,
[arduino-cli](https://arduino.github.io/arduino-cli/) with the `esp32:esp32@2.0.17` core (**not 3.x**), Python 3.

```bash
# 1. Build + wire the hardware (hardware/README.md), plug BOTH USB-C ports into the motherboard.
# 2. Create your config (random portal password + authenticator secret; asks for WiFi + PIN):
python3 tools/gen-config.py
# 3. Compile + flash over the UART port:
tools/flash.sh            # or: .\tools\flash.ps1  on Windows
# 4. Install the Windows service (elevated PowerShell, in service\):
.\install.ps1
# 5. Find the board's IP on your router, sign in, enroll the authenticator (see SECURITY.md), then turn the
#    one-time setup page off and re-flash.
```

Using an AI coding agent? Hand it **[AGENTS.md](AGENTS.md)** — it's written for that.

## Status and honesty

Built and used daily on one machine: ASUS PRIME Z790M-PLUS, Windows 11 Pro, NVIDIA GPU, seven monitors.

- ✅ Tested on that hardware: power / guardrails, auto-login, all monitors live, keyboard + mouse, schedules (decision logic
  verified with a built-in dry-run mode; a real unattended scheduled power-on of an *off* PC is the one path not yet
  exercised end-to-end), VPN-only access.
- ⚠️ Not tested elsewhere: other motherboards, AMD/Intel GPUs (an x264 software encoder was verified to produce valid
  video offline, not in a browser), Windows 10, a from-scratch run of `install.ps1` on a clean machine (it was previewed
  with `-WhatIf` only).
- ❌ Not possible by design: BIOS/boot-failure access. The board is powered from the standby rail, but there's no video
  before Windows starts.
- Known quirk: the board resets itself once ~30 s into every PC boot (the serial chip's reset line). Auto-login survives
  it; see [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md).

## Security in one paragraph

The board is effectively **a USB keyboard that types for you**, and it stores your WiFi password, portal password,
authenticator secret and (optionally) your Windows PIN in plain text in its flash. Keep it on your LAN behind a VPN, use
long unique passwords, and read **[SECURITY.md](SECURITY.md)** before you wire it into a machine you care about.

## Layout

```
firmware/on-erator/   ESP32-S3 sketch (+ config.h.example)       service/   Windows service + helper (C#)
tools/                gen-config.py, flash.sh, flash.ps1          hardware/  STL, 3MF, wiring diagram, build guide
docs/                 architecture, protocol, API, video, VPN     cc_launcher/  start Claude Code at login (optional)
```

MIT licensed — take it, build on it, and tell us what you made.
