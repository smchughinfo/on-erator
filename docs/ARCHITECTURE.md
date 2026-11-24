# Architecture

## The pieces

| Piece | Where it runs | Job |
|---|---|---|
| **Firmware** (`firmware/on-erator`) | ESP32-S3, inside the PC | Web portal (one HTML page embedded in the sketch), power control, USB keyboard, auto-login, schedules, relays video to the browser |
| **ON-erator service** (`service/`) | Windows, as a service running as SYSTEM | Serial link to the board; answers PING / desktop state / shutdown; launches the helper and ffmpeg; owns the video channel |
| **ScreenCaptureHelper** (`service/ScreenCaptureHelper`) | Windows, **inside your logged-in session** (launched by the service with `CreateProcessAsUser`) | Screenshots, mouse input, real idle time — things that only work in an interactive session |
| **ffmpeg** | Child of the service, in your session | `gdigrab` capture of one monitor → H.264 (GPU) → fragmented MP4 on a pipe |
| **cc_launcher** (optional) | WSL + Windows startup | Starts an AI-agent session at login so it's waiting when you connect |

## Two USB connections, three channels

The board has two USB-C ports and uses both:

- **UART port (CH343 chip)** → appears on Windows as a COM port. Carries the **command link** between the board and the
  service (a simple line protocol, [SERIAL-PROTOCOL.md](SERIAL-PROTOCOL.md)). Also used to flash the firmware.
- **Native USB port** → the S3 itself enumerates as a **composite device**: a **USB HID keyboard** (types the PIN,
  arrow keys, text from the portal) and a **CDC serial port** that carries **video bytes only** ([VIDEO.md](VIDEO.md)).

Either port can power the board; both are wired to motherboard headers that stay powered when the PC is off.

## Power control

GPIO 17 drives the MOSFET across the motherboard's PWR_SW header. A pulse = a button press: 500 ms to power on / short
press, 5 s for a hard off. Windows is configured to shut down on a button press, so a press on a running PC is a
shutdown — which is why *"is the PC already on?"* matters so much. The firmware uses two independent signals:

1. the service answers `PING` with `PONG` (it can be down, restarting, or mid-boot), and
2. the S3's **native USB is mounted and not suspended** — the host controller only enumerates the board while the PC is
   actually running.

If *either* says on, "power on" (manual or scheduled) is refused. A built-in **dry-run mode** logs every decision without
driving the pin, so you can test all of this safely ([HTTP-API.md](HTTP-API.md)).

## Auto-login

Armed by a power-on pulse (and persisted to flash for 10 minutes, because the board resets itself once during every PC
boot — [TROUBLESHOOTING.md](TROUBLESHOOTING.md)).

1. **Wait for the sign-in screen.** Poll the service every 2 s with `DESKTOP_STATE`. The service answers `winlogon` while
   `LogonUI.exe` is running (the process that draws the lock/sign-in UI) and `default` otherwise. (Asking Windows which
   desktop is active from Session 0 turned out to be unreliable; checking for LogonUI is simple and was.) Gives up after 5 min.
2. **Wake it.** Press Up Arrow immediately, then every 3 s for up to 30 s (arrow keys are harmless to repeat).
3. **Type the PIN once**, 3 s after the first arrow. Never repeated — a retry could land on top of partial input and look
   like a wrong PIN.
4. **Stop early.** Before each key press it re-checks the desktop state and stops as soon as it's `default` (signed in).

If `WINDOWS_PIN` is empty, step 3 is skipped.

## "Is someone using the PC?"

Scheduled shutdowns are skipped if you used the keyboard or mouse in the last 3 hours. The service can't measure that
itself: `GetLastInputInfo` is **per session**, and a service lives in Session 0, which never sees your input — in practice it
returned the machine's *uptime*. So the service asks the helper (running in your session) via `ScreenCaptureHelper idle`.
If that can't be determined, it's treated as "active" (fail-safe); if nobody is logged in, shutdown is allowed.

## Schedules

Up to 8, stored in the board's flash (NVS). **Local time** with a POSIX time-zone rule (`SCHED_TZ`, default US Eastern)
so daylight-saving changes just work. `days` = the day the window starts; an off time earlier than the on time means the
next day. At the on time: if the PC looks on → skip (logged); otherwise pulse + arm auto-login. At the off time: ask the
service to shut down (`SHUTDOWN`), which answers `BLOCKED` if you've been active. If a soft shutdown hasn't finished
after 2 minutes the board holds the button for 6 s. Every decision is recorded in `/status` (`lastSched`, `lastPulse`).

## Screenshots

`SCREENSHOT <monitor> <quality>` → the helper grabs the monitor, scales/encodes a JPEG, the service sends
`LEN:<bytes> <w> <h>` and the bytes over serial, and the board streams them to the browser. Used for the monitor-map
thumbnails (small, low quality) and as a fallback. While a thumbnail is being relayed the board's single-threaded web
server is busy, so the page refreshes thumbnails only when no live video is running.

## The web page

One HTML/CSS/JS page embedded in the firmware (tabs: Power, Schedule, Keyboard, Screens). No build step, no framework.
It polls `/status` every 30 s and shows the PC as Online / Sign-in screen / Starting / Shutting down / Offline.

## What the board is *not* doing

It never decodes video, never stores screenshots, and has no cloud connection (the optional hourly IP report is off unless
you configure it). It's a relay and a keyboard.
