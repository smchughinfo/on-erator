# Serial protocol (board ⇄ Windows service)

The command link runs over the board's **UART port (CH343)**: **921600 baud, 8N1**, UTF-8, one command per line
(`\n`-terminated). It is strictly **request → reply, one at a time**; the board sends a command and waits for its reply.
The video bytes never travel on this link (they use the native-USB CDC channel — [VIDEO.md](VIDEO.md)).

The board is the master; the service only ever answers. (The board also accepts a bare `RESTART` line from the host and
reboots; nothing in this repo sends it.)

| Command | Reply | Meaning |
|---|---|---|
| `PING` | `PONG` | Liveness. No reply (timeout) means the PC is off or the service is down. |
| `DESKTOP_STATE` | `DESKTOP_STATE:winlogon` \| `DESKTOP_STATE:default` \| `DESKTOP_STATE:unknown` | `winlogon` = the sign-in/lock screen is showing (`LogonUI.exe` is running). |
| `SHUTDOWN` | `SHUTTING_DOWN` \| `BLOCKED` | Soft shutdown (`shutdown /s /f /t 30`). `BLOCKED` if the user was active in the last 3 hours. |
| `FORCE_SHUTDOWN` | `SHUTTING_DOWN` | Same, without the activity check. |
| `IDLE` | `IDLE:<seconds\|unknown\|nouser>:<session0-seconds>` | Real interactive idle time (from the helper in the user session) and the old Session-0 number, for comparison. Read-only diagnostic. |
| `MONITORS` | `MONITORS:[{"i":0,"x":0,"y":0,"w":1920,"h":1080,"p":true}, ...]` | Monitor list, sorted by position; `p` = primary. |
| `SCREENSHOT <monitor> <quality>` | `LEN:<bytes> <origW> <origH>\n` then `<bytes>` raw JPEG bytes — or `ERR:capture failed` | One monitor as a JPEG (scaled to ≤ 640 px wide). |
| `MOUSE <monitor> <x> <y> <action>` | *(none)* | `action` = `click` \| `rclick` \| `dclick` \| `move` \| `scrollup` \| `scrolldown`; `x`,`y` in that monitor's own pixel space. |
| `START_STREAM <monitor> <fps>` | `STREAM_STARTED` \| `STREAM_ERR:<reason>` | Spawn ffmpeg for that monitor; video bytes start flowing on the CDC channel. `fps` is a decimal string (`0.2`, `1`, `3`). |
| `STOP_STREAM` | `STREAM_STOPPED` | Kill ffmpeg and tear the stream down (~50 ms). |

## Rules the board follows (and you should keep)

- **Match replies, don't assume order.** A reply that arrives late (e.g. after a timeout) must not be read as the answer to
  the *next* command. The firmware reads video-command replies by matching the expected prefix and skips anything else.
- Timeouts: `PING` 3 s, `DESKTOP_STATE` 1.5 s (it just means "not ready" if the service isn't up yet), `START_STREAM` up
  to 6 s, `STOP_STREAM` up to 4 s.
- Only one command in flight. The board is single-threaded.
- Non-ASCII text must be UTF-8 on both ends (the service sets `Encoding = UTF8`; the default is ASCII and silently
  replaces other characters with `?`).
