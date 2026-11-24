# Security

ON-erator is a device with a lot of power over one computer. Read this before wiring it into a machine you care about.

## What it can do

The ESP32-S3 inside your PC is, functionally:

- **a USB keyboard** that can type anything (including commands, and your Windows PIN),
- **a hand on the power button** (press, short press, 5-second hard off),
- **a window into your screens and a mouse**, via the Windows service it talks to over a serial link.

Anyone who gets past its sign-in gets that. Treat the portal like the front door of the machine, because it is.

## What it protects with

- A **username + password AND a 6-digit authenticator (TOTP) code**, checked on the board. Sessions use an
  `HttpOnly; SameSite=Strict` cookie (30 days), and every sign-in attempt is delayed 2 seconds to slow guessing.
- **No cloud, no vendor, no account.** Your WiFi, your LAN, your code.
- Guardrails against accidents: refuses to press power on a PC that looks on; skips scheduled shutdowns if you used the
  keyboard or mouse in the last 3 hours; a hard power-off only fires if a soft shutdown hasn't finished in 2 minutes.

## What it does NOT protect against

- **The portal speaks plain HTTP.** There's no TLS on the ESP32. On an untrusted network your password, the authenticator
  code and the session cookie are readable. → **Keep it on your LAN and reach it over a VPN.** Do not port-forward it to
  the internet. [docs/VPN.md](docs/VPN.md)
- **Secrets are stored in the board's flash in plain text** (WiFi password, portal password, authenticator secret,
  Windows PIN). Anyone with physical access to the board and a USB cable can read them back. ESP32 flash encryption would
  prevent that, but it's one-way and easy to get wrong, so it isn't enabled. Use passwords you don't reuse elsewhere.
- **The Windows PIN is typed by the device.** If the board or the portal is compromised, so is the PIN. You can leave
  `WINDOWS_PIN` empty (`""`): the board then only wakes the sign-in screen and you type the PIN yourself.
- **The Windows service runs as SYSTEM** (it has to, to see the sign-in screen) and accepts commands over the serial
  link. Anything that can write to that serial port can drive it; the port is physically inside your case.
- **LAN neighbours.** Any device on your LAN can reach the portal's login page. Cheap IoT gear, guests on your WiFi and
  anything compromised can try to sign in, which is why the second factor matters.
- A 30-day session cookie means a stolen cookie is a 30-day key. Sign out (`/logout`) on shared devices; shorten
  `SESSION_SECS` in the firmware if that doesn't suit you.

## Recommended setup

1. **VPN, not port forwarding.** A router with a built-in WireGuard/OpenVPN server is the simplest route.
2. **Long, unique passwords** — `tools/gen-config.py` generates a random 24-character portal password and a fresh
   authenticator secret for you. Your WiFi password protects the whole thing, so make it a good one.
3. **Disable the one-time TOTP setup page** (`ENABLE_TOTP_SETUP`) once you've enrolled, and re-flash.
4. **Reserve a fixed address** for the board in your router's DHCP settings, in a range that has internet access (it needs
   NTP for the authenticator codes to be valid).
5. Never commit `firmware/on-erator/config.h`. It's gitignored; keep it that way.
6. If the board or your phone is lost, rotate the portal password and the authenticator secret and re-flash.

## Reporting problems

Found a security issue in the code? Please open a private security advisory on GitHub (Security tab → "Report a
vulnerability") rather than a public issue.
