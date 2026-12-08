# Build ON-erator with your AI agent

ON-erator was built by a person and an AI coding agent working together, hour by hour, on real hardware. This file is
written so you can do the same: hand your agent this repository, give it the prompt below, and it will drive the build
while you do the parts that need hands.

## For the human: copy-paste prompt

> I want to build the ON-erator from this repository. Read `AGENTS.md`, `README.md` and `hardware/README.md` first. Work in
> phases and verify each one before starting the next. Ask me before doing anything physical or irreversible — wiring,
> pressing the power button, flashing, installing the service, changing Windows or router settings. Never print, log or
> commit my passwords, PIN, WiFi password or authenticator secret; I'll type secrets into `tools/gen-config.py` myself.
> Never press the power button on a PC that's on. Start by checking my prerequisites and asking me what hardware I have.

What *you* do: print the mount, wire the board, run `gen-config.py`, plug cables, run admin commands the agent asks for.
What the agent does: everything else — check tools, compile, flash, install, test, debug, write the schedule, set up the VPN
checklist.

## For the agent: ground rules

1. **Safety first.** The device presses a real power button and types into a real machine. Windows is configured to shut
   down on a button press, so a press on a running PC **is a shutdown**. Use `POST /dryrun` (see `docs/HTTP-API.md`) for
   every test of power logic; never `?force=1`; test the first real pulse only with the PC **off** and the human present.
2. **Secrets.** Don't echo, log, paste or commit anything from `firmware/on-erator/config.h`. It's gitignored; keep it
   that way. If a command's output could contain a secret (a QR code, a URI, a password), have the human run it.
3. **Ask before physical/irreversible steps**, and say exactly what you need them to do ("plug the UART USB-C cable into
   the motherboard header", "run this in an elevated PowerShell").
4. **Verify, don't assume.** Every phase below ends with a check. If a check fails, debug it; don't skip ahead.
5. **Match replies; don't retry blindly.** The serial protocol is strict request/reply ([docs/SERIAL-PROTOCOL.md](docs/SERIAL-PROTOCOL.md)).
   PIN auto-typing is one-shot on purpose — never loop it.
6. **Don't ship an elevated "run anything as admin" shortcut** (e.g. a scheduled task that executes a writable script as
   SYSTEM). It's a privilege-escalation hole. When something needs admin, ask the human to run it.

## Phase 0 — interview and prerequisites

Ask the human: Windows version; NVIDIA GPU? (else plan an `EncoderArgs` software encoder, `docs/VIDEO.md`); motherboard
model and where its USB 2.0 + front-panel headers are; do both USB-C ports on their S3 board exist (one must be a UART
bridge); WiFi band (2.4 GHz only); time zone (`SCHED_TZ`); how they'll reach it remotely (VPN?).

Check (and report what's missing): `dotnet --list-sdks` has a `10.x`; `ffmpeg -version` has `gdigrab` and the chosen
encoder (`ffmpeg -encoders | findstr nvenc`); `arduino-cli version` and the core: `arduino-cli core install esp32:esp32@2.0.17`
(**not 3.x** — it breaks things); `python3 --version`.

## Phase 1 — hardware (human) + bench checks (agent guides)

Follow `hardware/README.md`. The critical point is **MOSFET polarity**: have the human check diode-mode continuity across
`OUT-`/`VIN-` *before* connecting PWR_SW. With the board plugged into the PC only (MOSFET output still disconnected),
verify the board enumerates: UART port ⇒ a COM port named "USB-Enhanced-SERIAL CH343"; check with
`arduino-cli board list`.

## Phase 2 — config and flash

1. Human runs `python3 tools/gen-config.py` (it prompts for WiFi + PIN, generates the portal password and authenticator
   secret, and prints how to enroll). Confirm `firmware/on-erator/config.h` exists — don't read it back.
2. `tools/flash.sh` (or `tools/flash.ps1`). Retries on "wrong boot mode" are normal. If the port is busy, the service or a
   serial monitor has it.
3. Find the board's IP (router's client list). Verify: `curl -s -o /dev/null -w '%{http_code}' http://<ip>/login` → `200`.
   The portal can take ~30 s longer to start if it gets no time (router NTP first, then public NTP).

## Phase 3 — the Windows service

Human runs, in an **elevated** PowerShell: `cd service; .\install.ps1`. Then verify the link: sign in (see
`docs/HTTP-API.md`, TOTP code from the human's authenticator) and `GET /status` → `"state":"on"`. If it says `off`: is the
UART cable connected? `Get-Service ON-eratorService`? Check `SerialPort` in `service/appsettings.json` (`"auto"` should
work; two adapters of the same chip type need an explicit `COMn`). To update later: `.\deploy.ps1`.

Verify features in this order: `GET /monitors` (JSON), `GET /screenshot-stream?monitor=0&quality=3` (a JPEG), a live
stream (`GET /screen-video-stream?monitor=0&rate=1` returns `video/mp4` starting with `ftyp`; `videoRxDropped` stays 0),
`POST /key` with `k=left` *on a harmless window* (confirms the USB keyboard).

## Phase 4 — power, safely

1. `POST /dryrun?min=15` then `POST /power` while the PC is on ⇒ **`409`**; `lastPulse` shows `REFUSED`. ✔
2. Stop the Windows service, repeat the schedule/power checks: the **USB signal** must still stop the press (`usbMounted:true`).
3. `POST /dryrun?min=15&assumeOff=1` then `POST /power` ⇒ `lastPulse` shows `DRY-RUN (pin NOT driven)`. ✔
4. Real pulse test, **PC shut down first** (human present): `POST /power` ⇒ the PC powers on.
5. Auto-login: after step 4, watch `loginState`/`loginArrowsOk`/`loginPinOk` and `desktop`; the human confirms it signed in.

## Phase 5 — schedules and remote access

Add a schedule (`POST /schedules`, local time), then verify its decision in `lastSched` at the minute it fires (use dry-run for
the first test). Set up the VPN ([docs/VPN.md](docs/VPN.md)) and test from cellular. Disable the one-time authenticator page
(remove `ENABLE_TOTP_SETUP`, re-flash).

## Things that bit the original build — read before you "fix" something

- **Windows PowerShell 5.1 reads UTF-8-without-BOM as ANSI**: a non-ASCII character (an em dash!) in a `.ps1` can break a
  string and the whole script. Keep scripts ASCII.
- **`GetLastInputInfo` from a service measures uptime, not idle time** (Session 0). The helper exists for this.
- **COM numbers move.** Use `"SerialPort": "auto"`.
- **The board resets once ~30 s into every PC boot**, and when you replug the UART cable. The auto-login arm is persisted to
  flash for exactly this. Don't assume a quiet `bootCount` after a power-on.
- **A browser abort resets new stream requests for ~150 ms** — the page already waits and retries; don't remove that.
- **A long silence in `video-debug.log` ≠ a stuck stream.**
- **`USBMode=default` (TinyUSB) is required** for the keyboard; with it, the board only enumerates while the PC is running,
  which is what makes `usbMounted` a trustworthy "PC is on" signal.
- **Don't tune delays blindly.** The original PIN-timing saga ate days; the real culprits were elsewhere (a flaky cable, a
  board that resets itself). Measure with `/status` before changing a constant.
- **The board's web server is single-threaded.** Long handlers (screenshots) stall the video pump; the page avoids
  overlapping them — keep it that way.

## Where things live

`firmware/on-erator/on-erator.ino` (everything on the board, including the embedded web page) · `service/*.cs` ·
`service/ScreenCaptureHelper/Program.cs` · `docs/` (architecture, protocol, API, video, VPN, troubleshooting).
