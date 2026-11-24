# HTTP API (the board's web server)

Everything is on port 80, plain HTTP — **put it behind a VPN** ([VPN.md](VPN.md), [../SECURITY.md](../SECURITY.md)).

## Signing in

`POST /login` with a form body `user`, `pass`, `code` (the 6-digit authenticator code). Success → `302 /` and an
`HttpOnly; SameSite=Strict` cookie `sess` (valid 30 days, persisted across reboots). Every other route needs that cookie;
without it you get a redirect to `/login`. Each sign-in attempt is delayed 2 s.

```bash
# scripting example: compute the TOTP code with any RFC 6238 tool, then
curl -s -c jar -d "user=admin" -d "pass=…" -d "code=123456" http://<board-ip>/login -o /dev/null
curl -s -b jar http://<board-ip>/status
```

`GET /logout` clears the session. `GET /totp-setup` exists only if `ENABLE_TOTP_SETUP` is defined (first-time enrollment,
behind the portal password).

## Routes

| Method & path | What it does |
|---|---|
| `GET /` | The web UI |
| `GET /status` | JSON state — see below |
| `POST /power` | Power-on pulse (500 ms) and arm auto-login. **Returns `409` and does nothing if the PC looks on**; add `?force=1` to override (the PC will shut down). |
| `POST /short-press` | 500 ms press, no auto-login |
| `POST /soft-shutdown` | Ask the service for a soft shutdown (`BLOCKED` if you've been active in the last 3 h) |
| `POST /force-shutdown` | Soft shutdown without the activity check |
| `POST /shutdown` | **Hard** shutdown: hold the button 5 s |
| `GET /monitors` | Monitor list (JSON) |
| `GET /screenshot-stream?monitor=N&quality=Q` | One JPEG (blocks the board for ~0.5–1 s) |
| `GET /screen-video-stream?monitor=N&rate=R` | Live fragmented-MP4 stream (`video/mp4`, ends when you disconnect). `R` = frames per second: `0.2`, `1`, `3`. |
| `GET /mouse-event?monitor=N&x=X&y=Y&action=click\|rclick\|dclick\|move\|scrollup\|scrolldown` | Mouse action on a monitor (default `click`) |
| `POST /keyboard` (form `text`, ≤ 500 chars) | Type text through the USB keyboard |
| `POST /key` (form `k` = `enter`\|`backspace`\|`tab`\|`escape`\|`up`\|`down`\|`left`\|`right`) | One key press |
| `GET /schedules` · `POST /schedules` · `DELETE /schedules?id=N` | List / add / delete schedules. POST form: `days` (bit0=Sun … bit6=Sat), `onH`, `onM`, `offH`, `offM` — **local** time |
| `GET /desktop-state` · `GET /idle` | Diagnostics: sign-in screen showing?; real vs Session-0 idle time |
| `POST /dryrun?min=N[&assumeOff=1]` | Test mode for `N` minutes (max 30, RAM only): power pulses are **logged, never driven**. `assumeOff=1` makes the PC look off so the "press the button" path can be exercised safely. `min=0` ends it. |

## `/status`

Always-on state plus diagnostics. The ones you'll look at:

| Field | Meaning |
|---|---|
| `state` | `on` (service answers PING), `off`, `starting`, `shutting` |
| `desktop` | `winlogon` (sign-in screen) / `default` / `unknown` |
| `bootCount`, `bootReason`, `nowMs` | How many times the board has booted (persists), why the last boot happened, uptime in ms |
| `usbMounted`, `usbSuspended` | The board's USB host state — the second "is the PC on?" signal |
| `localTime` | The board's clock, local time |
| `lastSched`, `lastPulse` | The scheduler's last decision (with the signals it used) and the last power-button pulse/refusal and its source |
| `dryRunSecs` | Seconds left in dry-run mode (0 = off) |
| `loginState`, `loginArmedAt`, `loginCompletedAt`, `loginArrowsOk`, `loginPinOk` | Auto-login progress and per-attempt success |
| `usb*Count`, `lastUsbEvent*` | USB link events (persisted); every boot bumps start+stop once |
| `videoStreamActive`, `lastVideoRelayExit`, `videoBytes`, `videoRxOverflow`, `videoRxDropped` | Live-video diagnostics. **`videoRxDropped` should stay 0** — if it climbs, the host is sending faster than the board can drain ([VIDEO.md](VIDEO.md)). |
