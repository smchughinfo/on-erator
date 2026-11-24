#!/usr/bin/env python3
"""
Generate firmware/on-erator/config.h for you.

It asks for your WiFi name/password and (optionally) your Windows PIN, then creates a random portal
password and a random authenticator (TOTP) secret, writes config.h (which is gitignored), and prints
what you need to finish enrolling your authenticator app.

    python3 tools/gen-config.py

Nothing secret is ever written anywhere except config.h. Prefer the prompts over command-line flags:
flags end up in your shell history.

Non-interactive (for scripts/agents): set ONERATOR_WIFI_SSID, ONERATOR_WIFI_PASSWORD, ONERATOR_WINDOWS_PIN
(may be empty) and optionally ONERATOR_SCHED_TZ in the environment, then pass --yes.
"""
import argparse
import base64
import getpass
import os
import re
import secrets
import stat
import string
import sys
from pathlib import Path
from urllib.parse import quote

HERE = Path(__file__).resolve().parent
DEFAULT_OUT = HERE.parent / "firmware" / "on-erator" / "config.h"
EXAMPLE = HERE.parent / "firmware" / "on-erator" / "config.h.example"


def c_escape(value: str) -> str:
    """Make a value safe inside a C string literal."""
    if any(c in value for c in "\r\n\0"):
        sys.exit("Values can't contain newlines.")
    return value.replace("\\", "\\\\").replace('"', '\\"')


def set_define(text: str, name: str, value: str) -> str:
    """Replace the value of an active '#define NAME "..."' line."""
    pattern = re.compile(r'^(#define\s+' + re.escape(name) + r'\s+)"[^"]*"', re.M)
    if not pattern.search(text):
        sys.exit(f"config.h.example has no active #define {name} - has it been edited?")
    return pattern.sub(lambda m: m.group(1) + '"' + c_escape(value) + '"', text, count=1)


def ask(prompt: str, secret: bool = False, default: str | None = None) -> str:
    suffix = f" [{default}]" if default else ""
    fn = getpass.getpass if secret else input
    value = fn(f"{prompt}{suffix}: ")
    return value if value else (default or "")


def main() -> None:
    ap = argparse.ArgumentParser(description="Generate config.h for the ON-erator firmware")
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT, help="where to write config.h")
    ap.add_argument("--force", action="store_true", help="overwrite an existing config.h")
    ap.add_argument("--yes", action="store_true", help="don't prompt; read ONERATOR_* environment variables")
    args = ap.parse_args()

    if args.out.exists() and not args.force:
        sys.exit(f"{args.out} already exists. Re-run with --force to overwrite it (this replaces ALL its values).")
    if not EXAMPLE.exists():
        sys.exit(f"Can't find {EXAMPLE}")

    if args.yes:
        ssid = os.environ.get("ONERATOR_WIFI_SSID", "")
        wifi_pw = os.environ.get("ONERATOR_WIFI_PASSWORD", "")
        pin = os.environ.get("ONERATOR_WINDOWS_PIN", "")
        tz = os.environ.get("ONERATOR_SCHED_TZ", "")
        if not ssid or not wifi_pw:
            sys.exit("--yes needs ONERATOR_WIFI_SSID and ONERATOR_WIFI_PASSWORD in the environment.")
    else:
        print("ON-erator config generator\n")
        print("The ESP32-S3 only supports 2.4 GHz WiFi (not 5 GHz).")
        ssid = ask("WiFi network name (2.4 GHz)")
        wifi_pw = ask("WiFi password", secret=True)
        print("\nWindows auto-login: the board wakes the sign-in screen and types this PIN once.")
        print("Leave it empty to only wake the screen. It is stored in the board's flash in plain text (see SECURITY.md).")
        pin = ask("Windows PIN (empty = type nothing)", secret=True)
        tz = ask("POSIX time zone for schedules, or empty for US Eastern", default="")

    # A long random portal password using characters that are safe in a C string and easy to paste.
    alphabet = string.ascii_letters + string.digits
    portal_pw = "".join(secrets.choice(alphabet) for _ in range(24))
    totp_secret = base64.b32encode(secrets.token_bytes(20)).decode().rstrip("=")

    text = EXAMPLE.read_text(encoding="utf-8")
    text = set_define(text, "WIFI_SSID", ssid)
    text = set_define(text, "WIFI_PASSWORD", wifi_pw)
    text = set_define(text, "PORTAL_PASS", portal_pw)
    text = set_define(text, "TOTP_SECRET", totp_secret)
    text = set_define(text, "WINDOWS_PIN", pin)
    if tz:
        text = text.replace('// #define SCHED_TZ "PST8PDT,M3.2.0,M11.1.0"', f'#define SCHED_TZ "{c_escape(tz)}"')
    # Enable the one-time authenticator enrollment page; the script tells you to turn it off afterwards.
    text = text.replace("// #define ENABLE_TOTP_SETUP", "#define ENABLE_TOTP_SETUP")

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(text, encoding="utf-8")
    try:
        os.chmod(args.out, stat.S_IRUSR | stat.S_IWUSR)
    except OSError:
        pass

    uri = f"otpauth://totp/ON-erator?secret={totp_secret}&issuer=ON-erator&algorithm=SHA1&digits=6&period=30"
    print(f"\nWrote {args.out}\n")
    print("Portal sign-in (write these down now - the password is not shown again):")
    print("  username : admin")
    print(f"  password : {portal_pw}")
    print("\nAuthenticator app: add an account with this secret key (type it in manually):")
    print(f"  {totp_secret}")
    print("or open this link on your phone with the authenticator installed:")
    print(f"  {uri}")
    try:
        import qrcode  # optional: pip install qrcode

        qr = qrcode.QRCode(border=1)
        qr.add_data(uri)
        qr.make(fit=True)
        print()
        qr.print_ascii(invert=True)
    except ImportError:
        print("\n(Install the optional 'qrcode' package to print a scannable QR code here: pip install qrcode)")
    print(
        "\nNext: flash the board (tools/flash.sh or tools/flash.ps1), then open http://<board-ip>/totp-setup once if you\n"
        "prefer enrolling from the board. After enrolling, edit config.h, delete the ENABLE_TOTP_SETUP line, and flash again\n"
        "so the setup page is gone."
    )


if __name__ == "__main__":
    main()
