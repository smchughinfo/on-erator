# Reaching ON-erator from outside: use a VPN, not a port forward

The portal is plain HTTP with a password + authenticator code ([../SECURITY.md](../SECURITY.md)). That's fine on your LAN
and **not** fine on the open internet: anyone who can reach the port can attack the login, and anyone on the path can read
it. The fix isn't to bolt TLS onto an ESP32 — it's to **never expose the port at all**.

A VPN gives you exactly that. Your phone joins your home network, then opens the portal at its normal LAN address. Nothing
is forwarded, nothing is listening to the internet except the VPN itself, and WireGuard doesn't answer unauthenticated
packets.

## What you need

- A **router (or small always-on box) that can run a VPN server** — WireGuard is the easy choice. Many routers have one
  built in or installable: OpenWrt-based travel/home routers (GL.iNet and others), some ASUS, Ubiquiti, pfSense/OPNsense; a
  Raspberry Pi running PiVPN or a Tailscale subnet router works too. (Any of these will do; no recommendation is implied.)
- A **public IP** on your router's WAN side. Check that the WAN IP shown in the router's admin page matches what a
  "what's my IP" site reports; if the router shows a private or `100.64.x.x` address you're behind carrier-grade NAT and a
  home VPN server won't be reachable.
- A **stable name** for your home IP — most routers include free dynamic DNS (DDNS). Use the *name*, not the IP, in the
  VPN profile so it keeps working when your ISP changes the address.
- The WireGuard app on your phone.

## Setup outline (WireGuard)

1. Enable the router's WireGuard server and its **DDNS** name.
2. Allow VPN clients to **access the LAN** (a setting like "allow remote access to the LAN subnet"). Without it you'll
   connect but not see the board.
3. Create a **client profile** for your phone and scan its QR code. Treat the profile like a password: it contains a
   private key. If you ever paste it somewhere, delete it on the router and create a new one.
4. In the phone's profile, check two lines:
   - `Endpoint = <your-ddns-name>:51820` — a **name**, not a raw IP.
   - `AllowedIPs = 192.168.1.0/24, 10.0.0.0/24` (your LAN and the VPN's own subnet): **split tunnel** — only home traffic
     goes through the tunnel; everything else uses your normal connection. (`0.0.0.0/0` sends *all* traffic home; works,
     but slower and not needed.) The numbers after the slash mean "how many leading bits are fixed": `/24` = all 256
     addresses that share the first three numbers.
5. Reserve a fixed LAN address for the board in the router's DHCP settings, **in a range that has internet access** (it
   needs NTP so the authenticator codes are valid).

## Using it

Turn the VPN on, open `http://<board-ip>/`. Verify from **cellular** (WiFi off) the first time — on your home WiFi it would
work with or without the VPN, which proves nothing.

**Leave the VPN off while you're on your home WiFi.** With the tunnel up, your phone routes `192.168.x.x` into the tunnel
instead of straight to the LAN; best case it takes a pointless detour, worst case it breaks local access. (A quick-settings
tile or a per-network automation makes the toggling painless.)

## Don't

- Don't forward port 80 (or any port) to the board "just for now".
- Don't publish your DDNS name or VPN endpoint.
- Don't share a VPN profile between people or devices.
