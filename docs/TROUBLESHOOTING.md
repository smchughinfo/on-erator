# Troubleshooting

Start with `/status` (sign in, open `http://<board-ip>/status`). Most answers are in there.

## Flashing

**"Wrong boot mode detected"** — normal and intermittent on ESP32-S3 boards. Just retry; `tools/flash.sh` / `flash.ps1`
retry up to 10 times. You don't need the BOOT button.

**Upload says the port doesn't exist** — something else has it open. The ON-erator service holds the UART port: stop it
(`Stop-Service ON-eratorService`), flash, start it again. (Arduino IDE's serial monitor will also hold it.)

**Can't find the UART port** — it must be the USB-C port that goes through the USB-UART chip (CH343 on the board we used,
USB ID `1A86:55D3`), not the native one. Windows renumbers COM ports when you re-plug cables, which is why the service
uses `"SerialPort": "auto"`. Set `UART_VID_PID` for `flash.sh` if your board uses a different chip (e.g. CP210x `10C4:EA60`).

## Portal and network

**The portal can take up to ~30 seconds longer to come up after boot** — it waits for NTP (the time is needed for authenticator codes
and schedules) before starting its web server. If it gets no time, it gives up and starts anyway. The board asks your router for the time first, then public NTP
servers, so a board kept off the internet works **only if your router serves NTP**. Otherwise sign-in codes will fail.

**Can't sign in, code always wrong** — the board's clock must be right (NTP) and your phone's too; TOTP allows ±30 s.

**Badge says "Off" but the PC is on** — the badge reflects the service's `PING`/`PONG`, so the service or the serial link
is down: service stopped, the UART cable unplugged, or the board just reset. (The *power guard* still knows the PC is on
through the USB signal.)

## The board resets itself once during every PC boot

About 28–30 seconds after Windows starts, the board resets (`bootCount` goes up by one, `bootReason` = `power-on`).
In our tests it happened on every boot with the **UART/CH343 cable connected** (two boots measured, 28 s and 29.5 s) and
not on the one boot we tried with that cable unplugged — a small sample, not proof. Replugging or unplugging that cable
while the PC is running also resets the board. That is consistent with the serial chip's reset line being pulsed as the
USB controller comes up. Starting or stopping the Windows service does *not* cause it. **Auto-login is built to survive it:** the arm
time is saved to flash when you press power-on and resumed after a reset within 10 minutes. Cost: ~30 s of board
downtime during boot. (A longer-term fix would move the command link onto a second native-USB channel; not done.)

## Auto-login

- Needs the **service running** (it answers `DESKTOP_STATE`) and the UART cable connected.
- It waits up to 5 minutes for the sign-in screen (slow drives, Windows updates). Check `loginState`, `loginArmedAt`,
  `loginCompletedAt`, `loginArrowsOk`, `loginPinOk` in `/status`.
- It types the PIN **once**. If it didn't land, don't "fix" it by retrying faster: repeated wrong PINs can lock you out.
- Fast Startup / hibernate-resume can behave differently from a cold boot; test both.

## Live video

- **No picture** — check `/status`: `videoStreamActive`, `lastVideoRelayExit`, `videoBytes`. Then the service's
  `publish\video-debug.log` (first-chunk and exit lines) and `ffmpeg-video.log`. Common causes: `ffmpeg.exe` not at
  `FfmpegPath`, no NVENC-capable GPU (set `EncoderArgs`), the native-USB cable not connected.
- **"Stream lost — tap ↻"** after retries — look at `videoRxDropped`; if it climbs, see [VIDEO.md](VIDEO.md).
- **A long silence in `video-debug.log` doesn't mean it's stuck** — the log records only the first chunk and the total.

## Schedules / power

- `lastSched` says exactly what the scheduler decided and why (`ON skipped: PC already on (ping=… usb=…)`, `ON: pulsing`,
  `OFF skipped: service said 'BLOCKED'`).
- Times are local to `SCHED_TZ`; a schedule whose off time is earlier than its on time ends the next day.
- A scheduled shutdown is silently skipped (not retried) if you were at the keyboard in the last 3 hours.

## Power button pressed a running PC

Windows shuts down on a power-button press. The firmware refuses to press power on a PC that looks on — if you hit this,
both signals (service PING and USB host state) said "off" while the PC was on: check that the **native USB cable** is
connected and the service is running, and use the dry-run mode (`POST /dryrun?min=10`) to watch decisions without risk.
