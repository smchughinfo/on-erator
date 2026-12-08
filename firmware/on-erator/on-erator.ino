/*
 * ON-erator — ESP32-S3 remote PC power controller
 *
 * Hardware:
 *   - ESP32-S3 dev board (two USB-C ports) powered from the motherboard's always-on
 *     5VSB USB 2.0 header
 *   - Dual-MOSFET trigger module wired across the motherboard's PWR_SW header
 *     (low-side switch: PWR_SW 3.3V pin -> OUT-, PWR_SW ground pin -> VIN-)
 *   - GPIO 17 -> MOSFET trigger input (active HIGH, driven LOW at boot), with a 10k
 *     pulldown from the trigger input to GND so the gate can't float
 *   - Native USB-OTG port wired to a motherboard USB header — this is what makes the
 *     S3 show up as a real USB HID keyboard (see USBHIDKeyboard below) and carries the
 *     live-video channel. The UART/CH343 port is a second, separate connection used
 *     for flashing and for the serial protocol to OnEratorService.
 *
 * Setup:
 *   1. Copy config.h.example -> config.h and fill in your values (tools/gen-config.py
 *      can generate a random portal password + authenticator secret for you)
 *   2. Board: "ESP32S3 Dev Module", core esp32:esp32 @ 2.0.17 (not 3.x)
 *   3. Board option "USB Mode" -> "USB-OTG (TinyUSB)"  (FQBN esp32:esp32:esp32s3:USBMode=default)
 *   4. Upload via the UART/CH343 port, not the native USB port
 */

#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include <time.h>
#include "esp_task_wdt.h"
#include "esp_system.h"
#include "mbedtls/md.h"
#include "USB.h"
#include "USBHIDKeyboard.h"
#include "USBCDC.h"
#include "config.h"

// ── Hardware ──────────────────────────────────────────────────────────────────
#define RELAY_PIN 17  // active high: HIGH = relay ON (button pressed)

// ── Objects ───────────────────────────────────────────────────────────────────
WebServer server(80);
USBHIDKeyboard Keyboard;
// Second native-USB interface, composited alongside the HID keyboard on the same
// OTG port — a dedicated high-bandwidth channel for video data (full-speed USB,
// ~12Mbit/s raw, vs. the UART/CH343 link's 921600 baud), separate from the existing
// Serial control link to OnEratorService. USB.serialNumber() below gives this exact
// port a stable, findable identity from the Windows side regardless of what COM
// number gets assigned to it (same principle flash.sh already uses to find the
// CH343 UART port by hardware ID rather than a COM name).
USBCDC VideoSerial;

// ── Keyboard helpers ──────────────────────────────────────────────────────────
// Native USB HID keyboard, replacing the old Serial→OnEratorService→SendInput
// relay entirely (used for both auto-login and the on-demand virtual keyboard
// below). A real USB keyboard works at the Windows login screen and inside a
// logged-in session identically — no privilege/session-boundary tricks needed.
//
// Keystrokes sent back-to-back with no delay get dropped (capitals worst,
// since they're a shift+key sequence) once the OS can't keep up — learned the
// hard way flashing the test sketch. Always pace with a per-character delay.

// Return whether the HID report actually sent — USBHIDKeyboard's press/write bound
// each send to a 100ms timeout internally (not a hang risk), but silently discarding
// the result would let a real failure (e.g. host not enumerated yet) falsely report
// success to the caller.
bool pressKey(uint8_t k) {
  bool ok = Keyboard.press(k) > 0;
  delay(20);
  return Keyboard.release(k) > 0 && ok;
}

bool typeText(const String& text) {
  bool ok = true;
  for (size_t i = 0; i < text.length(); i++) {
    if (Keyboard.print(text[i]) == 0) ok = false;
    delay(12);
    if (i % 20 == 0) esp_task_wdt_reset();  // guard against a long string blocking >60s
  }
  return ok;
}

// Logged once at boot so a silent reset (e.g. a brownout from the relay coil's
// inrush current sagging the 5V rail) is diagnosable from the Serial log instead
// of just theorized after the fact — see auto-login/session-loss investigation.
const char* resetReasonStr(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_POWERON:   return "power-on";
    case ESP_RST_EXT:       return "external pin";
    case ESP_RST_SW:        return "software (deliberate restart)";
    case ESP_RST_PANIC:     return "panic/exception";
    case ESP_RST_INT_WDT:   return "interrupt watchdog";
    case ESP_RST_TASK_WDT:  return "task watchdog";
    case ESP_RST_WDT:       return "other watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep wake";
    case ESP_RST_BROWNOUT:  return "BROWNOUT (power sag)";
    case ESP_RST_SDIO:      return "SDIO";
    default:                return "unknown";
  }
}

// ── Timers ────────────────────────────────────────────────────────────────────
#define IP_REPORT_INTERVAL_MS  (60UL * 60UL * 1000UL)   // 1 hour
#define RESTART_INTERVAL_MS    (12UL * 60UL * 60UL * 1000UL)  // 12 hours

unsigned long lastIpReport = 0;  // 0 = report immediately on first loop

// ── Relay state (non-blocking) ────────────────────────────────────────────────
bool          relayActive = false;
unsigned long relayUntil  = 0;

// ── PC state tracking ─────────────────────────────────────────────────────────
enum PcState { PC_UNKNOWN, PC_OFF, PC_ON };
PcState       pcState         = PC_UNKNOWN;
unsigned long lastPingMs      = 0;       // millis() of last PING attempt
unsigned long bootingUntil    = 0;       // show "starting" until this millis()
unsigned long shutdownSentAt  = 0;       // millis() when SHUTDOWN was sent
bool          awaitingShutdown = false;  // waiting for PC to power off after soft shutdown

// Set once in setup(), queryable via /status — so a silent reset (e.g. a relay-induced
// brownout) is checkable over HTTP instead of requiring someone to read the Serial log.
String bootResetReason = "unknown";

// Persisted in NVS (survives power loss, unlike RTC memory) — incremented once per
// boot in setup(). Lets /status answer "has it reset since I last checked?" without
// needing to catch a reset live via nowMs discontinuity.
uint32_t bootCount = 0;

// Native USB-OTG HID link event counts, also persisted in NVS — tracks the keyboard
// connection itself dropping/reconnecting (or the host suspending it), independent of
// whether the S3 chip actually resets. bootCount alone can't catch a VBUS sag that's
// mild enough to drop USB enumeration without browning out the whole chip.
uint32_t usbStartCount   = 0;  // native HID re-enumerated (plugged in Windows' eyes)
uint32_t usbStopCount    = 0;  // native HID dropped
uint32_t usbSuspendCount = 0;  // host suspended the USB link (e.g. sleep)
uint32_t usbResumeCount  = 0;
unsigned long lastUsbEventMs = 0;   // millis() of the most recent USB event this boot (0 = none yet)
String        lastUsbEvent   = "none";

// Same NVS-persisted pattern, for the video CDC interface specifically — lets a
// spontaneous CDC-only drop (composite descriptor flake affecting just the second
// interface, HID unaffected) be told apart from a full USB link event above.
uint32_t usbCdcConnectCount    = 0;
uint32_t usbCdcDisconnectCount = 0;
// Video CDC receive overflows (core queue full => bytes DROPPED => corrupt fMP4). RAM-only diagnostics.
volatile uint32_t videoRxOverflowEvents = 0;
volatile uint32_t videoRxDroppedBytes   = 0;

// ── Screen relay (screenshot today, live video later) ──────────────────────────
// Hard cap on how long a single phone-facing relay is allowed to stay open, worst
// real measured case today is ~4.6s for a large JPEG — 20s leaves generous headroom
// without approaching the multi-minute hangs a stalled connection used to cause.
// Shared constant so the future video-relay endpoint reuses the exact same
// bounded-write discipline established here (see handleScreenshotStream).
#define SCREEN_RELAY_DEADLINE_MS 20000UL

// True while a live video stream is being relayed (see the "Cooperative live-video relay" block).
volatile bool videoStreamActive = false;

// Why did the last stream end? "running" while active, then "<reason>:<bytes relayed>" —
// client_gone / client_write_failed / no_data_deadline / replaced. Exposed on /status.
String lastVideoRelayExit = "never run";

// ── Schedule storage ──────────────────────────────────────────────────────────
struct Schedule {
  bool    enabled;
  uint8_t days;              // bitmask: bit0=Sun, bit1=Mon, ... bit6=Sat — the day the window STARTS (LOCAL time)
  uint8_t onHour,  onMin;    // LOCAL (see SCHED_TZ)
  uint8_t offHour, offMin;   // LOCAL; if <= on time the window crosses midnight and off belongs to the next day
};
#define MAX_SCHEDULES 8
Schedule  schedules[MAX_SCHEDULES];
int       lastScheduleCheckMin = -1;

// Schedules are LOCAL wall-clock time (was UTC converted in the browser with *today's* offset, which drifts an
// hour at every daylight-saving change). POSIX TZ string: Eastern, DST starts 2nd Sun Mar, ends 1st Sun Nov.
#ifndef SCHED_TZ   // override in config.h; see https://github.com/nayarsystems/posix_tz_db for your zone
#define SCHED_TZ "EST5EDT,M3.2.0,M11.1.0"
#endif

// Diagnostics for the power logic (RAM only; shown on /status).
String lastSchedEvent = "none";   // what the scheduler last decided, with the signals it used
String lastPulseInfo  = "none";   // every power-button pulse (or dry-run) with its source
volatile unsigned long dryRunUntil = 0;   // while millis() < this, pulseRelay logs but NEVER drives the pin (test mode)
bool dryRunActive() { return dryRunUntil != 0 && (long)(millis() - dryRunUntil) < 0; }
volatile bool dryAssumeOff = false;   // dry-run only: make the scheduler/manual guard believe the PC is off (tests the pulse path safely)

// Is the PC's USB host up? The S3's native USB only enumerates while the PC is actually running (it does not
// while the PC is off, even though the header keeps the S3 powered), so this is a second, independent
// "PC is on" signal next to the service PING. A sleeping PC shows mounted+suspended => not "on" (pressing
// power wakes it, which a scheduled power-on should do).
extern "C" bool tud_mounted(void);
extern "C" bool tud_suspended(void);
bool pcUsbActive() { return tud_mounted() && !tud_suspended(); }

String stampNow() {
  struct tm t = {};
  if (!getLocalTime(&t, 0)) return "no-time";
  char b[24]; strftime(b, sizeof(b), "%m-%d %H:%M:%S", &t);
  return String(b);
}
Preferences prefs;

// ── Session / TOTP ────────────────────────────────────────────────────────────
#define MAX_SESSIONS   4
// 30 days. Sessions are persisted in NVS (see saveSessionSlot/loadSessions below) so
// they now survive a reboot — this no longer needs to be short "because the device
// restarts every 12h anyway." createdAt is real epoch time (time(nullptr), the same
// NTP-synced clock TOTP already relies on), not millis(), specifically so the
// expiry check still makes sense across a reboot (millis() resets to ~0 on boot,
// which would make every persisted session look impossibly old).
#define SESSION_SECS   (30UL * 24UL * 3600UL)

struct Session { char token[33]; time_t createdAt; };
static Session g_sessions[MAX_SESSIONS];

// ── Auto-login state machine ──────────────────────────────────────────────────
// States:
//   0 = idle
//   1 = waiting for the Winlogon (lock/login) desktop to actually appear — polls
//       DESKTOP_STATE every LOGIN_POLL_INTERVAL_MS starting immediately on arm
//       (no fixed pre-wait — see pulseRelay), until confirmed or LOGIN_MAX_WAIT_MS
//       elapses (gives up)
//   2 = repeatedly press Up Arrow — once immediately on entering this state, then
//       again every ARROW_RETRY_INTERVAL_MS until ARROW_RETRY_WINDOW_MS has elapsed
//       since entering it, then → done → back to 0.
// PIN auto-typing (previously states 5/6) was removed 2026-07-29 — see CLAUDE.md.
// Two rounds of increasing the post-arrow wait (2000ms → 5000ms → 15000ms) each
// seemed to fix it, then didn't on the next real test; a `"111111"` diagnostic probe
// kept landing fine at the same relative timing that WINDOWS_PIN kept silently
// failing at, which stopped looking like a pure timing threshold. Rather than keep
// guessing at delays — and risk tripping Windows' own PIN lockout/throttling from
// repeated failed attempts, including the intentional wrong-PIN probes — auto-login
// now stops after waking the lock screen to the credential field; the user types the PIN
// himself from there.
// Even the single-shot 3-arrows-500ms-apart wake sequence turned out to have the
// same problem: it fired all 3 within ~1s of DESKTOP_STATE first confirming
// "winlogon", worked in one real test and did nothing at all in another — the same
// code, same zero-delay start, different real-world outcome. That's not a threshold
// to tune, it's genuine run-to-run variability (plausibly display/GPU init settling
// time with 7 monitors attached). So instead of guessing a single delay, state 2 now
// just keeps re-pressing Up Arrow across a wide window — harmless if the screen's
// already awake, and it doesn't require knowing in advance when the real window is.
// Keystrokes go out via the S3's native USB HID keyboard directly — no serial
// relay for typing itself; DESKTOP_STATE (state 1) is the one thing that does
// still ask OnEratorService a question, since only a SYSTEM-level process can see
// which desktop (Winlogon vs Default) currently has input focus.
#define LOGIN_POLL_INTERVAL_MS   2000UL
#define LOGIN_MAX_WAIT_MS        (5UL * 60UL * 1000UL)  // give up after 5 minutes (slow boots: extra drives etc.)
#define LOGIN_REARM_WINDOW_S     600UL    // an S3 reset within this long of arming resumes the login attempt
#define ARROW_RETRY_INTERVAL_MS  3000UL
#define ARROW_RETRY_WINDOW_MS    30000UL  // keep re-pressing Up Arrow for this long
#define PIN_ATTEMPT_DELAY_MS     3000UL   // one-shot PIN attempt, this long after the 1st arrow
int           loginState = 0;
unsigned long loginAt    = 0;  // next action time — a poll (state 1) or a keypress (state 2)
unsigned long loginArrowPhaseStart = 0;  // millis() state 2 was entered, for the retry window
bool          loginPinAttempted = false;  // one-shot guard — PIN is sent at most once per arm

// Exposed via /status so a failed auto-login is diagnosable without having to watch
// it happen live: armedAt/completedAt let you check "did this actually run, and how
// long after boot" after the fact — e.g. to tell "never armed" apart from "gave up
// waiting for the lock screen" apart from "ran to completion."
unsigned long loginArmedAt     = 0;  // millis() when armed this boot (0 = never)
unsigned long loginCompletedAt = 0;  // millis() when the arrows finished (0 = not yet)

// Whether the arrow presses'/PIN's HID sends actually reported success, for the most
// recent attempt only (reset to true when armed) — lets a failed wake/type be told
// apart from "sent the calls, but the HID layer reported failure" without needing to
// capture Serial output on the Windows side.
bool loginArrowsOk = true;
bool loginPinOk    = true;

// ── Web portal HTML ───────────────────────────────────────────────────────────
static const char PORTAL_HTML[] PROGMEM = R"html(
<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>ON-erator</title>
  <style>
    *{box-sizing:border-box;margin:0;padding:0}
    body{background:#111;color:#e8e8e8;font-family:system-ui,sans-serif;
         display:flex;flex-direction:column;align-items:center;
         min-height:100vh;padding:2rem;gap:.75rem}
    h1{font-size:1.4rem;letter-spacing:.08em;color:#aaa;margin-bottom:.25rem}
    .section{width:100%;max-width:300px;display:flex;flex-direction:column;gap:.4rem}
    .divider{width:100%;max-width:300px;border:none;border-top:1px solid #333;margin:.5rem 0}
    .poll-note{text-align:center;font-size:.66rem;color:#333;margin-top:-.35rem}
    .tabs{display:flex;gap:.3rem;width:100%;max-width:300px;margin:.3rem 0;overflow-x:auto}
    .tab-btn{flex:1;background:#161616;color:#666;border:1px solid #252525;border-radius:8px;
             padding:.5rem .3rem;font-size:.7rem;font-weight:600;cursor:pointer;white-space:nowrap}
    .tab-btn:hover{background:#1e1e1e;color:#999}
    .tab-btn.active{background:#1a3060;color:#7af;border-color:#2a4a8a}
    .tab-pane{display:none;width:100%;flex-direction:column;align-items:center;gap:.75rem}
    .tab-pane.active{display:flex}
    h2{font-size:.7rem;letter-spacing:.12em;text-transform:uppercase;color:#555;margin-bottom:.1rem}
    button{width:100%;padding:.85rem;border:none;border-radius:10px;
           font-size:.95rem;font-weight:600;cursor:pointer;letter-spacing:.02em}
    .desc{font-size:.72rem;color:#555;line-height:1.45;padding:0 .1rem}
    button:disabled{opacity:.3;cursor:not-allowed}
    .pwr-on  {background:#1a6b1a;color:#fff}
    .pwr-on:hover:not(:disabled){background:#228722}
    .pwr-row {display:flex;gap:.4rem;margin-top:.4rem}
    .pwr-sm  {flex:1;font-size:.78rem;padding:.65rem .3rem;border:none;border-radius:10px;font-weight:600;cursor:pointer}
    .pwr-short{background:#1e2e1e;color:#7a7}
    .pwr-short:hover{background:#263626}
    .pwr-force{background:#2b1800;color:#c80}
    .pwr-force:hover{background:#3d2200}
    .pwr-hard{background:#6b1a1a;color:#fff}
    .pwr-hard:hover{background:#8a2222}
    .key-btn {background:#1e1e2e;color:#ccc;padding:.65rem;font-size:.82rem;
              font-weight:500;border-radius:8px;width:auto;flex:1}
    .key-btn:hover{background:#2a2a3e}
    .key-row{display:flex;gap:.4rem}
    .arrow-pad{display:grid;grid-template-columns:repeat(3,1fr);gap:.4rem;margin-top:.4rem}
    textarea{width:100%;background:#1a1a1a;color:#e8e8e8;border:1px solid #333;
             border-radius:8px;padding:.6rem;font-size:.9rem;font-family:monospace;
             resize:vertical;min-height:60px}
    textarea:focus{outline:none;border-color:#555}
    .send-btn{background:#1a3a5c;color:#fff}
    .send-btn:hover{background:#1e4a74}
    #kb-status{font-size:.72rem;color:#555;min-height:1em;text-align:center}
    #status{font-size:.8rem;color:#666;min-height:1.2em;text-align:center;width:100%;max-width:300px}
    .pc-badge{border-radius:9px;padding:.55rem .8rem;text-align:center;font-size:.9rem;font-weight:600;transition:background .4s,color .4s}
    .pc-on{background:#0d2b0d;color:#4c9;border:1px solid #1a4a1a}
    .pc-off{background:#2b0d0d;color:#b55;border:1px solid #4a1a1a}
    .pc-transit{background:#252000;color:#ba0;border:1px solid #453500}
    .pc-unknown{background:#1a1a1a;color:#555;border:1px solid #2a2a2a}
    input[type=time]{background:#1a1a1a;color:#ccc;border:1px solid #333;border-radius:8px;padding:.45rem .5rem;font-size:.82rem;flex:1;min-width:0}
    input[type=time]:focus{outline:none;border-color:#555}
    .day-btn{background:#1e1e2e;color:#555;border:none;border-radius:6px;padding:.35rem 0;font-size:.7rem;cursor:pointer;flex:1;min-width:0}
    .day-btn.on{background:#1a3060;color:#7af}
    .sched-row{background:#1a1a1a;border:1px solid #252525;border-radius:8px;padding:.45rem .65rem;font-size:.75rem;color:#888;display:flex;justify-content:space-between;align-items:center;gap:.5rem}
    .sched-del{background:none;border:none;color:#444;cursor:pointer;font-size:.9rem;padding:0;width:auto;flex-shrink:0}
    .sched-del:hover{color:#b55}
    details>summary{font-size:.72rem;color:#444;cursor:pointer;user-select:none;padding:.2rem 0}
    details p{font-size:.72rem;color:#444;margin-top:.35rem;line-height:1.5;padding:0 .1rem}
    #screen-wrap{position:relative;display:none;margin-top:.5rem}
    #screen-wrap:fullscreen,#screen-wrap:-webkit-full-screen{background:#000;width:100vw;height:100vh;display:flex;align-items:center;justify-content:center}
    #screen-zoom-wrap{position:relative;overflow:auto;border-radius:8px;-webkit-overflow-scrolling:touch}
    #zone-overlay{display:none;position:absolute;top:0;left:0;width:100%;height:100%;cursor:crosshair;z-index:1}
    #zone-rect{display:none;position:absolute;border:2px solid #4af;box-sizing:border-box;z-index:2;pointer-events:none}
    #zone-confirm{position:absolute;bottom:4px;right:4px;display:none;background:rgba(60,140,255,.9);color:#fff;border:none;border-radius:5px;padding:.28rem .55rem;font-size:.72rem;font-weight:600;cursor:pointer;pointer-events:auto}
    #screen-video{width:100%;display:block}
    #screen-wrap:fullscreen #screen-zoom-wrap,#screen-wrap:-webkit-full-screen #screen-zoom-wrap{overflow:visible;display:flex;align-items:center;justify-content:center;width:100vw;height:100vh}
    #screen-wrap:fullscreen #screen-video,#screen-wrap:-webkit-full-screen #screen-video{width:auto;max-width:100%;max-height:100vh;object-fit:contain}
    #screen-wrap:fullscreen #screen-zoom-wrap.zone-active,#screen-wrap:-webkit-full-screen #screen-zoom-wrap.zone-active{overflow:auto;display:block}
    #screen-wrap:fullscreen #screen-zoom-wrap.zone-active #screen-video,#screen-wrap:-webkit-full-screen #screen-zoom-wrap.zone-active #screen-video{max-width:none;max-height:none;object-fit:fill}
    .scr-btns{position:absolute;top:.4rem;right:.4rem;display:flex;gap:.3rem;align-items:center}
    .scr-btn{background:rgba(0,0,0,.55);color:#fff;border:none;border-radius:6px;padding:.35rem .55rem;font-size:.85rem;font-weight:600;cursor:pointer;height:2rem;box-sizing:border-box}
    .scr-btn:hover{background:rgba(0,0,0,.8)}
    .scr-btn.active{background:rgba(80,140,255,.55);color:#fff}
    .scr-sep{width:1px;height:1.2rem;background:#333;align-self:center;flex-shrink:0}
    .scr-modes{display:flex;gap:.2rem}
    .scr-mode{background:rgba(0,0,0,.45);color:#aaa;border:none;border-radius:6px;padding:.35rem .55rem;font-size:.85rem;font-weight:600;cursor:pointer;height:2rem;box-sizing:border-box}
    .scr-mode:hover{background:rgba(0,0,0,.75);color:#fff}
    .scr-mode.active{background:rgba(80,140,255,.55);color:#fff}
    #screen-loading{font-size:.75rem;color:#555;text-align:center;min-height:1em}
    #monitor-map{position:relative;background:#080808;border-radius:8px;margin-bottom:.5rem;overflow:hidden;min-height:40px}
    /* barely-there countdown to the next master-list refresh: a 2px line that fills left->right; dim pulse while fetching */
    #thumb-timer{height:2px;margin:-.35rem 0 .55rem;overflow:hidden;border-radius:1px}
    #thumb-timer i{display:block;height:100%;background:#4af;opacity:.2;transform-origin:left;transform:scaleX(0)}
    #thumb-timer i.run{animation:thumbfill var(--d,6s) linear forwards}
    #thumb-timer i.busy{transform:scaleX(1);animation:thumbpulse 1.1s ease-in-out infinite}
    @keyframes thumbfill{from{transform:scaleX(0)}to{transform:scaleX(1)}}
    @keyframes thumbpulse{0%,100%{opacity:.2}50%{opacity:.07}}
    .mon-tile{position:absolute;box-sizing:border-box;border:1px solid #2a2a2a;overflow:hidden;cursor:pointer;transition:border-color .12s}
    .mon-tile:hover{border-color:#555}
    .mon-tile.focused{border-color:#4af}
    .mon-tile-lbl{position:absolute;bottom:2px;right:3px;font-size:8px;color:rgba(255,255,255,.35);pointer-events:none;line-height:1}
    select{width:100%;background:#1a1a1a;color:#ccc;border:1px solid #333;border-radius:8px;
           padding:.55rem .6rem;font-size:.85rem;margin-bottom:.3rem}
  </style>
</head>
<body>
  <h1>ON-erator</h1>
  <div style="position:fixed;top:.6rem;right:.8rem">
    <a href="/logout" style="color:#333;font-size:.7rem;text-decoration:none" title="Sign out">&#x23FB;</a>
  </div>

  <div id="pc-badge" class="pc-badge pc-unknown" style="width:100%;max-width:300px">&#9679; Checking...</div>
  <div class="poll-note">poll in <span id="poll-s">30</span>s</div>

  <div class="tabs">
    <button class="tab-btn active" data-tab="power"    onclick="showTab('power')">Power</button>
    <button class="tab-btn"        data-tab="schedule" onclick="showTab('schedule')">Schedule</button>
    <button class="tab-btn"        data-tab="keyboard" onclick="showTab('keyboard')">Keyboard</button>
    <button class="tab-btn"        data-tab="screens"  onclick="showTab('screens')">Screens</button>
  </div>

  <div class="tab-pane active" id="tab-power">
  <div class="section">
    <h2>Power</h2>
    <button id="btn-on"    class="pwr-on" onclick="powerOn()">Power On</button>
    <div class="pwr-row">
      <button id="btn-short" class="pwr-sm pwr-short" onclick="shortPress()">Short Press</button>
      <button id="btn-force" class="pwr-sm pwr-force" onclick="forceShutdown()">Force Shutdown</button>
      <button id="btn-hard"  class="pwr-sm pwr-hard"  onclick="hardShutdown()">Hard Shutdown</button>
    </div>
    <p id="pwr-msg" class="desc" style="text-align:center;min-height:1em;margin-top:.4rem"></p>
    <details style="margin-top:.5rem">
      <summary>How these work</summary>
      <p><strong>Power On</strong> &mdash; 500ms relay pulse. As soon as the lock screen appears, repeated Up Arrow presses wake it to the PIN entry field, then your PIN is typed once, a few seconds after the first arrow.</p>
      <p><strong>Short Press</strong> &mdash; 500ms relay pulse, no auto-login. Same as tapping the physical power button.</p>
      <p><strong>Force Shutdown</strong> &mdash; Sends a shutdown command to Windows and force-closes all running apps. Skipped silently if there has been any keyboard or mouse activity in the last 3 hours. If the PC does not go offline within 2 minutes, Hard Shutdown fires automatically.</p>
      <p><strong>Hard Shutdown</strong> &mdash; Holds the relay for 5 seconds, cutting power immediately regardless of OS state.</p>
    </details>
    <details style="margin-top:.3rem">
      <summary>Diagnostics</summary>
      <p>Boot: <span id="diag-bootReason">&mdash;</span> (#<span id="diag-bootCount">&mdash;</span>), up <span id="diag-uptime">&mdash;</span></p>
      <p>USB keyboard link: <span id="diag-usbStart">0</span> connect / <span id="diag-usbStop">0</span> disconnect / <span id="diag-usbSuspend">0</span> suspend / <span id="diag-usbResume">0</span> resume</p>
      <p>Last USB event: <span id="diag-lastUsbEvent">&mdash;</span></p>
      <p>Last auto-login: armed <span id="diag-loginArmed">&mdash;</span>, screen woken <span id="diag-loginCompleted">&mdash;</span></p>
      <p>HID send reported OK: arrows <span id="diag-arrowsOk">&mdash;</span>, PIN <span id="diag-pinOk">&mdash;</span></p>
    </details>
  </div>
  </div>

  <div class="tab-pane" id="tab-schedule">
  <div class="section">
    <h2>Schedule</h2>
    <div id="sched-list"></div>
    <div style="display:flex;gap:.35rem;margin-top:.4rem">
      <div style="flex:1;text-align:center">
        <div style="font-size:.65rem;color:#444;margin-bottom:.2rem">On (local)</div>
        <input type="time" id="on-t" style="width:100%">
      </div>
      <div style="flex:1;text-align:center">
        <div style="font-size:.65rem;color:#444;margin-bottom:.2rem">Off (local)</div>
        <input type="time" id="off-t" style="width:100%">
      </div>
    </div>
    <div class="key-row" id="day-row" style="margin-top:.35rem"></div>
    <button class="send-btn" style="margin-top:.35rem" onclick="addSchedule()">+ Add Schedule</button>
    <details style="margin-top:.6rem">
      <summary>How scheduling works</summary>
      <p>Schedules power the PC on and off automatically. <strong>On:</strong> relay pulse at the set time if the PC appears to be off. <strong>Off:</strong> soft shutdown requested via Windows — blocked if there has been any mouse or keyboard activity in the last 3 hours. If you are actively using the computer at the scheduled shutdown time, it is silently skipped (not retried). If a soft shutdown does not complete within 2 minutes, a hard relay shutdown fires automatically. Times are local Eastern time (daylight-saving aware, applied by the ESP32 itself); an off time earlier than the on time means the next day. Power On is skipped if the PC already looks on (service PING or USB host). Schedules run from the ESP32 independently of this browser.</p>
    </details>
  </div>
  </div>

  <div class="tab-pane" id="tab-keyboard">
  <div class="section">
    <h2>Virtual Keyboard</h2>
    <textarea id="kb-text" placeholder="Type text to send…" rows="2"></textarea>
    <button class="send-btn" onclick="sendText()">&#9654; Send Text</button>
    <div class="key-row">
      <button class="key-btn" onclick="sendKey('enter')">&#8629; Enter</button>
      <button class="key-btn" onclick="sendKey('backspace')">&#9003; Bksp</button>
      <button class="key-btn" onclick="sendKey('tab')">&#8677; Tab</button>
      <button class="key-btn" onclick="sendKey('escape')">Esc</button>
    </div>
    <div class="arrow-pad">
      <span></span><button class="key-btn" onclick="sendKey('up')" title="Up">&#9650;</button><span></span>
      <button class="key-btn" onclick="sendKey('left')" title="Left">&#9664;</button>
      <button class="key-btn" onclick="sendKey('down')" title="Down">&#9660;</button>
      <button class="key-btn" onclick="sendKey('right')" title="Right">&#9654;</button>
    </div>
    <p id="kb-status"></p>
  </div>
  </div>

  <div class="tab-pane" id="tab-screens">
  <div class="section" style="max-width:min(640px,calc(100vw - 4rem))">
    <h2>Screens</h2>
    <select id="fps-select">
      <option value="0.2">1 frame / 5s</option>
      <option value="1" selected>1 fps</option>
      <option value="3">3 fps</option>
    </select>
    <div id="monitor-map"></div>
    <div id="thumb-timer" title=""><i></i></div>
    <p id="screen-loading"></p>
    <div id="screen-wrap">
      <div id="screen-zoom-wrap">
        <video id="screen-video" muted autoplay playsinline></video>
        <div id="zone-overlay"></div>
        <div id="zone-rect"><button id="zone-confirm" onclick="applyZone()">Zoom</button></div>
      </div>
      <div class="scr-btns">
        <div class="scr-modes">
          <button class="scr-mode active" id="mode-click"  onclick="setMode('click')"   title="Left click">L</button>
          <button class="scr-mode"        id="mode-rclick" onclick="setMode('rclick')"  title="Right click">R</button>
          <button class="scr-mode"        id="mode-dclick" onclick="setMode('dclick')"  title="Double click">2x</button>
        </div>
        <div class="scr-sep"></div>
        <button class="scr-btn" id="btn-zone" onclick="toggleZone()" title="Zone zoom">Z</button>
        <button class="scr-btn" onclick="refreshScreen()" title="Refresh">&#x21BB;</button>
        <button class="scr-btn" onclick="toggleFullscreen()" title="Fullscreen">&#x26F6;</button>
      </div>
    </div>
  </div>
  </div>

  <p id="status"></p>

  <script>
    let screensLoaded = false;
    function showTab(name) {
      const wasScreens = document.getElementById('tab-screens').classList.contains('active');
      document.querySelectorAll('.tab-pane').forEach(p => p.classList.toggle('active', p.id === 'tab-' + name));
      document.querySelectorAll('.tab-btn').forEach(b => b.classList.toggle('active', b.dataset.tab === name));
      if (name === 'screens' && !screensLoaded) { screensLoaded = true; loadMonitors(); }
      // Only stream while the Screens tab is actually showing (see pauseVideoWhileHidden).
      if (wasScreens && name !== 'screens') pauseVideoWhileHidden();
      else if (name === 'screens') { resumeVideoAfterHidden(); if (nextThumbAt && nextThumbAt - Date.now() > 6000) nextThumbAt = Date.now() + 1500; }
    }

    const p = new URLSearchParams(location.search);
    const m = p.get('msg');
    if (m) document.getElementById('status').textContent = decodeURIComponent(m);

    function setKbStatus(msg, ok) {
      const el = document.getElementById('kb-status');
      el.textContent = msg;
      el.style.color = ok ? '#4a8' : '#a44';
      if (ok) setTimeout(() => el.textContent = '', 2000);
    }

    async function sendText() {
      const text = document.getElementById('kb-text').value;
      if (!text) return;
      setKbStatus('Sending…', true);
      try {
        const r = await fetch('/keyboard', {
          method: 'POST',
          headers: {'Content-Type': 'application/x-www-form-urlencoded'},
          body: 'text=' + encodeURIComponent(text)
        });
        const d = await r.json();
        if (d.ok) { setKbStatus('Sent!', true); document.getElementById('kb-text').value = ''; }
        else setKbStatus(d.error || 'Error', false);
      } catch(e) { setKbStatus('Failed to reach device', false); }
    }

    let lastMonitor = 0, monW = 1920, monH = 1080, clickMode = 'click';
    let monTiles = {}; // monIndex → <img> element in monitor map
    let monList = [];       // monitor indices, for the periodic master-list refresh
    let thumbQueue = [];    // indices still to fetch in the current cycle
    let thumbActive = false, thumbCycleRunning = false;
    let nextThumbAt = 0, thumbStats = null, thumbBarState = '';
    const monUrls = {};     // monIndex -> current blob URL (revoked on replace: no leak across refreshes)
    let zoneMode = false, zoneApplied = false, zoneDragging = false;
    let zoneStart = {x:0,y:0}, zoneCurrent = {x:0,y:0};

    // ── Master list thumbnails ────────────────────────────────────────────────
    // Per-monitor thumbnail tiles stay on the cheap one-shot JPEG path deliberately — a live video stream
    // per idle tile would defeat the whole point of only paying encode/transfer cost for the one monitor
    // actually being watched. They refresh in a background cycle (all monitors, one after another) that
    //  - NEVER runs while a live stream is open or the tab/page is hidden (a screenshot blocks the S3 for
    //    ~0.5-1 s and would stall the video),
    //  - adapts its pause to how stressed the link looks: ~6 s when thumbnails come back quickly, longer
    //    when they're slow or fail (up to 30 s),
    //  - shows a barely-there 2px line under the list that fills until the next refresh (pulses dimly
    //    while a refresh is in flight).
    function thumbsAllowed() { return !videoAbortCtrl && !document.hidden && screensTabActive(); }

    function setThumbBar(state, ms) {
      const bar = document.querySelector('#thumb-timer i');
      if (!bar) return;
      const key = state === 'run' ? 'run' : state;
      if (thumbBarState === key && state !== 'run') return;
      thumbBarState = key;
      bar.className = '';
      if (state === 'run') {
        bar.style.setProperty('--d', Math.max(ms, 100) + 'ms');
        void bar.offsetWidth;            // restart the CSS animation
        bar.className = 'run';
      } else if (state === 'busy') {
        bar.className = 'busy';
      }
    }

    function thumbTick() {
      if (thumbCycleRunning) return;
      if (!thumbsAllowed() || !monList.length) { setThumbBar('idle'); return; }
      const wait = nextThumbAt - Date.now();
      if (wait <= 0) { startThumbCycle(); return; }
      if (thumbBarState !== 'run') setThumbBar('run', wait);
    }
    setInterval(thumbTick, 500);

    function startThumbCycle() {
      thumbCycleRunning = true;
      thumbStats = {n: 0, ms: 0, slow: 0, errs: 0};
      thumbQueue = monList.slice();
      setThumbBar('busy');
      grabNextThumb();
    }

    function finishThumbCycle() {
      const st = thumbStats || {n: 0, ms: 0, slow: 0, errs: 0};
      const avg = st.n ? st.ms / st.n : 0;
      // ~0.5-1 s per thumbnail is normal here. Slower fetches / failures => back off.
      const delay = Math.min(30000, 6000 + Math.max(0, avg - 900) * 4 + st.slow * 2000 + st.errs * 5000);
      nextThumbAt = Date.now() + delay;
      thumbCycleRunning = false;
      thumbBarState = '';
      thumbTick();
    }

    function grabNextThumb() {
      if (!thumbsAllowed()) {            // a stream started / tab hidden mid-cycle: drop the rest, retry soon
        thumbQueue = []; thumbCycleRunning = false; thumbBarState = '';
        nextThumbAt = Date.now() + 3000;
        return;
      }
      if (!thumbQueue.length) { finishThumbCycle(); return; }
      grabThumb(thumbQueue.shift());
    }

    async function grabThumb(n) {
      thumbActive = true;
      const t0    = Date.now();
      const ctrl  = new AbortController();
      const timer = setTimeout(() => ctrl.abort(), 12000);
      let failed = false;
      try {
        const resp = await fetch('/screenshot-stream?monitor=' + n + '&quality=3', {signal: ctrl.signal});
        if (resp.ok && resp.body) {
          const reader = resp.body.getReader();
          const chunks = [];
          while (true) {
            const {done, value} = await reader.read();
            if (done) break;
            chunks.push(value);
          }
          if (monTiles[n] && chunks.length) {
            const url = URL.createObjectURL(new Blob(chunks, {type:'image/jpeg'}));
            monTiles[n].src = url;
            if (monUrls[n]) URL.revokeObjectURL(monUrls[n]);
            monUrls[n] = url;
          }
        } else failed = true;
      } catch(e) { failed = true; /* thumbnails are best-effort — a failed one just keeps its old picture */ }
      clearTimeout(timer);
      const dt = Date.now() - t0;
      if (thumbStats) { thumbStats.n++; thumbStats.ms += dt; if (dt > 2500) thumbStats.slow++; if (failed) thumbStats.errs++; }
      thumbActive = false;
      setTimeout(grabNextThumb, 150);
    }

    // A video request that lands behind an in-flight screenshot just sits in the S3's queue (and got reset
    // often enough that "Stream lost" appeared on first taps) — so stop starting new thumbnails and let the
    // one in flight finish before the stream request goes out.
    async function waitThumbIdle() {
      thumbQueue = [];
      for (let i = 0; i < 80 && thumbActive; i++) await new Promise(r => setTimeout(r, 100));
    }

    function setMode(m) {
      clickMode = m;
      ['click','rclick','dclick'].forEach(id => {
        document.getElementById('mode-' + id).classList.toggle('active', id === m);
      });
    }

    function toggleZone() {
      if (zoneApplied) { resetZone(); return; }
      zoneMode = !zoneMode;
      document.getElementById('zone-overlay').style.display = zoneMode ? 'block' : 'none';
      if (!zoneMode) document.getElementById('zone-rect').style.display = 'none';
      document.getElementById('btn-zone').classList.toggle('active', zoneMode);
    }

    function resetZone() {
      zoneMode = false; zoneApplied = false; zoneDragging = false;
      const img  = document.getElementById('screen-video');
      const wrap = document.getElementById('screen-zoom-wrap');
      img.style.width = '100%';
      wrap.scrollLeft = 0; wrap.scrollTop = 0;
      wrap.classList.remove('zone-active');
      document.getElementById('zone-overlay').style.display = 'none';
      document.getElementById('zone-rect').style.display = 'none';
      document.getElementById('btn-zone').classList.remove('active');
    }

    function updateZoneRect() {
      const rect = document.getElementById('zone-rect');
      const x = Math.min(zoneStart.x, zoneCurrent.x);
      const y = Math.min(zoneStart.y, zoneCurrent.y);
      const w = Math.abs(zoneCurrent.x - zoneStart.x);
      const h = Math.abs(zoneCurrent.y - zoneStart.y);
      rect.style.cssText = 'display:block;position:absolute;border:2px solid #4af;box-sizing:border-box;z-index:2;pointer-events:none;'
        + 'left:' + x + 'px;top:' + y + 'px;width:' + w + 'px;height:' + h + 'px;';
      document.getElementById('zone-confirm').style.display = 'none';
    }

    function applyZone() {
      const wrap = document.getElementById('screen-zoom-wrap');
      const img  = document.getElementById('screen-video');
      const selX = Math.min(zoneStart.x, zoneCurrent.x);
      const selY = Math.min(zoneStart.y, zoneCurrent.y);
      const selW = Math.abs(zoneCurrent.x - zoneStart.x);
      const selH = Math.abs(zoneCurrent.y - zoneStart.y);
      if (selW < 10 || selH < 10) { resetZone(); return; }
      const wrapW  = wrap.clientWidth;
      const wrapH  = wrap.clientHeight;
      const scale  = Math.min(wrapW / selW, wrapH / selH);
      const newW   = img.offsetWidth * scale;
      img.style.width = newW + 'px';
      void wrap.scrollWidth; // force reflow so scrollable area reflects new video width
      wrap.scrollLeft = Math.round(selX * scale - (wrapW - selW * scale) / 2);
      wrap.scrollTop  = Math.round(selY * scale - (wrapH - selH * scale) / 2);
      zoneMode = false; zoneApplied = true;
      wrap.classList.add('zone-active');
      document.getElementById('zone-overlay').style.display = 'none';
      document.getElementById('zone-rect').style.display = 'none';
      document.getElementById('btn-zone').classList.add('active');
    }

    // ── Live video: MediaSource fed by a streamed fetch() ───────────────────
    // Reuses the exact streamed-fetch pattern the old one-shot JPEG grab used
    // (resp.body.getReader(), read in a loop) — the transport is identical, only
    // what happens with each chunk differs: instead of accumulating into a Blob
    // for an <img>, each chunk is handed to a MediaSource SourceBuffer for a
    // <video> element to decode and play as it arrives.
    const VIDEO_MIME_CANDIDATES = [
      'video/mp4; codecs="avc1.4d0034"', // Main profile, level 5.2 \u2014 covers up to 4K
      'video/mp4; codecs="avc1.4d0028"', // Main profile, level 4.0
      'video/mp4; codecs="avc1.42E01E"'  // Baseline fallback
    ];
    function pickVideoMime() {
      for (const m of VIDEO_MIME_CANDIDATES) {
        if (window.MediaSource && MediaSource.isTypeSupported(m)) return m;
      }
      return null;
    }

    let videoAbortCtrl = null; // AbortController for the active stream fetch
    let sourceBuffer   = null;
    let pendingChunks  = []; // queued while sourceBuffer is mid-append

    let lastVideoAbortAt = 0;   // when we last aborted a stream fetch (see the settle gap in startVideoStream)
    function stopVideoStream() {
      if (videoAbortCtrl) { videoAbortCtrl.abort(); videoAbortCtrl = null; lastVideoAbortAt = Date.now(); }
      sourceBuffer = null;
      pendingChunks = [];
    }

    function appendNextChunk() {
      if (!sourceBuffer || sourceBuffer.updating || !pendingChunks.length) return;
      try { sourceBuffer.appendBuffer(pendingChunks.shift()); }
      catch(e) { /* SourceBuffer wedged \u2014 next startVideoStream() call recovers it */ }
    }

    async function startVideoStream(n) {
      stopVideoStream();
      lastMonitor = n;
      if (zoneApplied || zoneMode) resetZone();

      const note  = document.getElementById('screen-loading');
      const wrap  = document.getElementById('screen-wrap');
      const video = document.getElementById('screen-video');
      wrap.style.display = 'block';
      note.textContent = 'Connecting\u2026';

      const mime = pickVideoMime();
      if (!mime) { note.textContent = 'Live video not supported in this browser'; return; }

      const rate = document.getElementById('fps-select').value;
      const ctrl = new AbortController();
      videoAbortCtrl = ctrl;

      const mediaSource = new MediaSource();
      video.src = URL.createObjectURL(mediaSource);

      mediaSource.addEventListener('sourceopen', async () => {
        if (ctrl.signal.aborted) return;
        sourceBuffer = mediaSource.addSourceBuffer(mime);
        sourceBuffer.mode = 'sequence';
        sourceBuffer.addEventListener('updateend', appendNextChunk);

        await waitThumbIdle();
        // Measured 2026-11-22: a browser abort closes the stream connection with a TCP RST, and the S3 resets
        // any new /screen-video-stream request that arrives within ~150 ms of that. Give it 300 ms to settle.
        const settle = 300 - (Date.now() - lastVideoAbortAt);
        if (settle > 0) await new Promise(r => setTimeout(r, settle));
        if (ctrl.signal.aborted) return;
        // The first request(s) can fail transiently (S3 mid-teardown of the previous stream, connection reset)
        // — retry a few times with a short backoff before ever showing "Stream lost".
        let gotData = false;
        for (let attempt = 0; attempt < 4; attempt++) {
          if (ctrl.signal.aborted) return;
          try {
            if (attempt) note.textContent = 'Connecting\u2026 (retry ' + attempt + ')';
            const resp = await fetch('/screen-video-stream?monitor=' + n + '&rate=' + rate, {signal: ctrl.signal});
            if (!resp.ok || !resp.body) throw new Error('http ' + resp.status);
            note.textContent = '';
            const reader = resp.body.getReader();
            while (true) {
              const {done, value} = await reader.read();
              if (done) break;
              gotData = true;
              pendingChunks.push(value);
              appendNextChunk();
            }
            return;                                  // stream ended normally
          } catch(e) {
            if (ctrl.signal.aborted) return;
            if (gotData) break;                      // died mid-stream: don't silently restart
            await new Promise(r => setTimeout(r, 350 * (attempt + 1)));
          }
        }
        if (!ctrl.signal.aborted) {
          note.textContent = 'Stream lost \u2014 tap \u21BB to retry';
          if (videoAbortCtrl === ctrl) videoAbortCtrl = null;   // let thumbnails/status polling resume
        }
      });
    }

    function refreshScreen() { startVideoStream(lastMonitor); }

    // ── Keep the video LIVE (2026-11-22) ────────────────────────────────────
    // A hidden <video> (other tab / page in background) stops playing, but the stream kept running and
    // the browser kept buffering every frame behind the paused playhead — so coming back showed the PAST
    // while the live edge sat far ahead in memory (and the PC kept encoding for nobody). Fix: stop the
    // stream whenever the Screens tab / page is hidden, and start a fresh one (new keyframe, nothing
    // queued) when it's shown again. Saves browser memory, WiFi bandwidth and the PC's encoder.
    let videoResumeMonitor = null;   // monitor to restart when we come back, or null
    function screensTabActive() { return document.getElementById('tab-screens').classList.contains('active'); }
    function pauseVideoWhileHidden() {
      if (!videoAbortCtrl) return;
      videoResumeMonitor = lastMonitor;
      stopVideoStream();
      document.getElementById('screen-loading').textContent = '';
    }
    function resumeVideoAfterHidden() {
      if (videoResumeMonitor === null) return;
      const n = videoResumeMonitor; videoResumeMonitor = null;
      startVideoStream(n);
    }
    document.addEventListener('visibilitychange', () => {
      if (document.hidden) pauseVideoWhileHidden();
      else if (screensTabActive()) resumeVideoAfterHidden();
    });
    // While visible, lag can still build (network hiccup, decoder stall): jump to the live edge if more
    // than 2s behind, nudge a stalled player, and restart the stream after ~20 min of buffered video
    // (a sparse-keyframe stream can't be trimmed, so this caps browser memory).
    setInterval(() => {
      const v = document.getElementById('screen-video');
      if (!videoAbortCtrl || !v || !v.buffered.length) return;
      const end = v.buffered.end(v.buffered.length - 1);
      if (end - v.currentTime > 2) v.currentTime = end - 0.3;
      if (v.paused && !document.hidden) v.play().catch(() => {});
      if (end - v.buffered.start(0) > 1200) startVideoStream(lastMonitor);
    }, 2000);

    document.getElementById('fps-select').addEventListener('change', () => {
      if (document.getElementById('screen-wrap').style.display === 'block') startVideoStream(lastMonitor);
    });

    function toggleFullscreen() {
      const wrap = document.getElementById('screen-wrap');
      if (document.fullscreenElement || document.webkitFullscreenElement) {
        (document.exitFullscreen || document.webkitExitFullscreen).call(document);
      } else {
        (wrap.requestFullscreen || wrap.webkitRequestFullscreen).call(wrap);
      }
    }

    // videoWidth/videoHeight (unlike an <img>'s naturalWidth/naturalHeight) are only
    // populated once loadedmetadata fires \u2014 guard against a click landing before that.
    function videoCoords(el, e) {
      if (!el.videoWidth) return {x: 0, y: 0};
      const r = el.getBoundingClientRect();
      const ix = (e.clientX - r.left) * el.videoWidth  / r.width;
      const iy = (e.clientY - r.top)  * el.videoHeight / r.height;
      return {
        x: Math.round(ix * monW / el.videoWidth),
        y: Math.round(iy * monH / el.videoHeight)
      };
    }

    function mouseEvt(x, y, action) {
      fetch('/mouse-event?monitor=' + lastMonitor + '&x=' + x + '&y=' + y + '&action=' + action);
    }

    const scrVideo = document.getElementById('screen-video');

    scrVideo.addEventListener('click', function(e) {
      const {x, y} = videoCoords(this, e);
      mouseEvt(x, y, clickMode);
    });

    // Wheel \u2192 remote scroll when not zoomed in; when zoomed let overflow:auto pan locally
    scrVideo.addEventListener('wheel', function(e) {
      if (zoneApplied) return;
      e.preventDefault();
      const {x, y} = videoCoords(this, e);
      mouseEvt(x, y, e.deltaY < 0 ? 'scrollup' : 'scrolldown');
    }, {passive: false});

    // Zone overlay — drag to draw selection rectangle
    const zoneOverlay = document.getElementById('zone-overlay');

    function zonePointerStart(cx, cy) {
      const r = zoneOverlay.getBoundingClientRect();
      zoneStart = { x: cx - r.left, y: cy - r.top };
      zoneCurrent = { x: zoneStart.x, y: zoneStart.y };
      zoneDragging = true;
      updateZoneRect();
    }
    function zonePointerMove(cx, cy) {
      if (!zoneDragging) return;
      const r = zoneOverlay.getBoundingClientRect();
      zoneCurrent = { x: cx - r.left, y: cy - r.top };
      updateZoneRect();
    }
    function zonePointerEnd() {
      if (!zoneDragging) return;
      zoneDragging = false;
      if (Math.abs(zoneCurrent.x - zoneStart.x) > 10)
        document.getElementById('zone-confirm').style.display = 'block';
    }

    zoneOverlay.addEventListener('mousedown',  e => zonePointerStart(e.clientX, e.clientY));
    zoneOverlay.addEventListener('mousemove',  e => zonePointerMove(e.clientX, e.clientY));
    zoneOverlay.addEventListener('mouseup',    () => zonePointerEnd());
    zoneOverlay.addEventListener('mouseleave', () => zonePointerEnd());
    zoneOverlay.addEventListener('touchstart', e => { e.preventDefault(); zonePointerStart(e.touches[0].clientX, e.touches[0].clientY); }, {passive:false});
    zoneOverlay.addEventListener('touchmove',  e => { e.preventDefault(); zonePointerMove(e.touches[0].clientX, e.touches[0].clientY); }, {passive:false});
    zoneOverlay.addEventListener('touchend',   () => zonePointerEnd());

    function focusMonitor(n) {
      document.querySelectorAll('.mon-tile').forEach(t => t.classList.remove('focused'));
      const tile = document.getElementById('mon-tile-' + n);
      if (tile) tile.classList.add('focused');
      startVideoStream(n);
    }

    async function loadMonitors() {
      const mapEl = document.getElementById('monitor-map');
      try {
        const mons = await (await fetch('/monitors')).json();
        if (!mons.length) return;
        mons.sort((a,b) => a.x !== b.x ? a.x - b.x : a.y - b.y);

        const minX  = Math.min(...mons.map(m => m.x));
        const minY  = Math.min(...mons.map(m => m.y));
        const deskW = Math.max(...mons.map(m => m.x + m.w)) - minX;
        const deskH = Math.max(...mons.map(m => m.y + m.h)) - minY;

        const mapW  = Math.max(mapEl.clientWidth || 300, 200);
        const scale = Math.min(mapW / deskW, 190 / deskH); // max 190px tall
        mapEl.style.height = Math.round(deskH * scale) + 'px';
        const offX  = Math.max(0, Math.round((mapW - deskW * scale) / 2));  // center the layout in the box

        mons.forEach(m => {
          const tile = document.createElement('div');
          tile.className = 'mon-tile';
          tile.id = 'mon-tile-' + m.i;
          tile.style.left   = (offX + Math.round((m.x - minX) * scale)) + 'px';
          tile.style.top    = Math.round((m.y - minY) * scale) + 'px';
          tile.style.width  = Math.round(m.w * scale) + 'px';
          tile.style.height = Math.round(m.h * scale) + 'px';
          tile.onclick = () => focusMonitor(m.i);

          const img = document.createElement('img');
          img.style.cssText = 'width:100%;height:100%;display:block;object-fit:fill;';
          img.id = 'mon-thumb-' + m.i;
          tile.appendChild(img);

          if (m.w * scale > 32) {
            const lbl = document.createElement('div');
            lbl.className = 'mon-tile-lbl';
            lbl.textContent = m.w + '\xd7' + m.h + (m.p ? '\u2605' : '');
            tile.appendChild(lbl);
          }

          mapEl.appendChild(tile);
          monTiles[m.i] = img;
        });

        // Background thumbs (quality=3): first cycle shortly after opening, then periodic (see thumbTick)
        monList = mons.map(m => m.i);
        nextThumbAt = Date.now() + 800;
      } catch(e) {
        // fallback: simple numbered tiles
        mapEl.style.height = '40px';
        for (let i = 0; i < 7; i++) {
          const t = document.createElement('div');
          t.className = 'mon-tile';
          t.style.cssText = 'position:relative;display:inline-block;width:36px;height:36px;margin:2px;line-height:36px;text-align:center;font-size:.75rem;color:#ccc;';
          t.textContent = i + 1;
          t.onclick = () => focusMonitor(i);
          mapEl.appendChild(t);
        }
      }
    }

    // Screens tab loads monitor thumbnails on first open only, not on page load —
    // keeps unwanted image downloads off mobile connections until you actually ask.

    // ── PC status polling ─────────────────────────────────────────────────────
    let pcStateCurrent = 'unknown';
    function updateButtonStates(state) {
      pcStateCurrent = state;
      const canOn  = state==='off';
      const canOff = state==='on' || state==='starting';
      document.getElementById('btn-on').disabled    = !canOn;
      document.getElementById('btn-force').disabled = !canOff;
      document.getElementById('btn-hard').disabled  = !canOff;
      // btn-short always enabled
    }
    updateButtonStates('unknown');

    // \u2500\u2500 Diagnostics formatting \u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500
    function fmtAgo(eventMs, nowMs) {
      if (!eventMs) return 'never';
      const s = Math.floor((nowMs - eventMs) / 1000);
      if (s < 60) return s + 's ago';
      if (s < 3600) return Math.floor(s / 60) + 'm ago';
      return Math.floor(s / 3600) + 'h ' + Math.floor((s % 3600) / 60) + 'm ago';
    }
    function fmtUptime(ms) {
      const s = Math.floor(ms / 1000);
      return Math.floor(s / 3600) + 'h ' + Math.floor((s % 3600) / 60) + 'm';
    }

    let pollCd = 5; // start quickly on page load
    async function pollStatus() {
      try {
        const d = await (await fetch('/status')).json();
        const el = document.getElementById('pc-badge');
        // "on" only means OnEratorService answers PING, which happens at the sign-in
        // screen too — d.desktop==='winlogon' means nobody is signed in yet.
        const locked = d.state==='on' && d.desktop==='winlogon';
        const cls = locked?'pc-transit':d.state==='on'?'pc-on':d.state==='starting'||d.state==='shutting'?'pc-transit':'pc-off';
        const lbl = locked?'&#9679; Sign-in screen':d.state==='on'?'&#9679; Online':d.state==='starting'?'&#9679; Starting\u2026':d.state==='shutting'?'&#9679; Shutting down\u2026':'&#9679; Offline';
        // Clear a stale action message once the badge has moved past it (it used to
        // keep saying "Shutting down…" forever after the PC went Offline).
        { const pm=document.getElementById('pwr-msg');
          if(pm){ const t=pm.textContent;
            if(d.state!=='shutting' && /^(Shutting down|Requesting)/.test(t)) pm.textContent='';
            else if(d.state==='on' && /^(Power On sent|Sending|Starting)/.test(t)) pm.textContent=''; } }
        el.className='pc-badge '+cls; el.innerHTML=lbl;
        updateButtonStates(d.state);

        document.getElementById('diag-bootReason').textContent = d.bootReason;
        document.getElementById('diag-bootCount').textContent = d.bootCount;
        document.getElementById('diag-uptime').textContent = fmtUptime(d.nowMs);
        document.getElementById('diag-usbStart').textContent = d.usbStartCount;
        document.getElementById('diag-usbStop').textContent = d.usbStopCount;
        document.getElementById('diag-usbSuspend').textContent = d.usbSuspendCount;
        document.getElementById('diag-usbResume').textContent = d.usbResumeCount;
        document.getElementById('diag-lastUsbEvent').textContent =
          d.lastUsbEvent + ' (' + fmtAgo(d.lastUsbEventMs, d.nowMs) + ')';
        document.getElementById('diag-loginArmed').textContent = fmtAgo(d.loginArmedAt, d.nowMs);
        document.getElementById('diag-loginCompleted').textContent = fmtAgo(d.loginCompletedAt, d.nowMs);
        document.getElementById('diag-arrowsOk').textContent = d.loginArrowsOk;
        document.getElementById('diag-pinOk').textContent = d.loginPinOk;
      } catch(e) {
        const el=document.getElementById('pc-badge');
        el.className='pc-badge pc-unknown'; el.textContent='\u25CF Unknown';
        updateButtonStates('unknown');
      }
      pollCd=30;
    }
    setInterval(()=>{ if(--pollCd<=0){pollCd=30;pollStatus();} document.getElementById('poll-s').textContent=pollCd; },1000);
    pollStatus();

    // ── Power buttons ─────────────────────────────────────────────────────────
    function setPwrMsg(msg,ok){
      const el=document.getElementById('pwr-msg');
      el.style.color=ok?'#4c9':'#b55'; el.textContent=msg;
    }
    async function powerOn(){
      if(!confirm('Send power-on pulse?')) return;
      setPwrMsg('Sending\u2026',true);
      try{
        let d=await(await fetch('/power',{method:'POST'})).json();
        if(d.ok===false && /already on/.test(d.msg||'')){
          if(confirm('The PC looks like it is ALREADY ON. Pressing the power button will SHUT IT DOWN. Send it anyway?'))
            d=await(await fetch('/power?force=1',{method:'POST'})).json();
          else { setPwrMsg('Cancelled - PC is on',true); return; }
        }
        setPwrMsg(d.msg||'Power On sent',d.ok);if(d.ok)pollCd=10;}
      catch(e){setPwrMsg('Error',false);}
    }
    async function shortPress(){
      const msg = pcStateCurrent==='unknown' ? 'PC state is unknown \u2014 send a short press anyway?' : 'Send short press?';
      if(!confirm(msg)) return;
      setPwrMsg('Sending\u2026',true);
      try{const d=await(await fetch('/short-press',{method:'POST'})).json();setPwrMsg(d.msg||'Short press sent',d.ok);}
      catch(e){setPwrMsg('Error',false);}
    }
    async function forceShutdown(){
      if(!confirm('Force shutdown? Windows will close all apps.')) return;
      setPwrMsg('Requesting\u2026',true);
      try{
        const d=await(await fetch('/force-shutdown',{method:'POST'})).json();
        setPwrMsg(d.msg||(d.ok?'Shutting down\u2026':'Error'),d.ok);
        if(d.ok)pollCd=5;
      }catch(e){setPwrMsg('Error',false);}
    }
    async function hardShutdown(){
      if(!confirm('Hard shutdown? Power will be cut immediately.')) return;
      setPwrMsg('Sending\u2026',true);
      try{const d=await(await fetch('/shutdown',{method:'POST'})).json();setPwrMsg(d.msg||'Hard shutdown initiated',d.ok);}
      catch(e){setPwrMsg('Error',false);}
    }

    // ── Schedules ─────────────────────────────────────────────────────────────
    const DNAMES=['Su','Mo','Tu','We','Th','Fr','Sa'];
    let selDays=0b0111110; // Mon–Fri default
    function initDays(){
      const row=document.getElementById('day-row');
      DNAMES.forEach((n,i)=>{
        const b=document.createElement('button');
        b.className='day-btn'+(selDays&(1<<i)?' on':'');
        b.textContent=n;
        b.onclick=()=>{selDays^=(1<<i);b.classList.toggle('on');};
        row.appendChild(b);
      });
    }
    // Schedules are LOCAL wall-clock time end to end (the firmware applies the Eastern time zone with DST).
    function fmtHM(h,m){return `${String(h).padStart(2,'0')}:${String(m).padStart(2,'0')}`;}
    function fmtDays(dm){return DNAMES.filter((_,i)=>dm&(1<<i)).join('\u2006')||'—';}
    async function loadSchedules(){
      const el=document.getElementById('sched-list');
      try{
        const s=await (await fetch('/schedules')).json();
        if(!s.length){el.innerHTML='<p class="desc" style="text-align:center;color:#333;margin-bottom:.4rem">No schedules</p>';return;}
        el.innerHTML='';
        s.forEach(sc=>{
          const onT=fmtHM(sc.onH,sc.onM), offT=fmtHM(sc.offH,sc.offM);
          const nextDay=(sc.offH*60+sc.offM)<=(sc.onH*60+sc.onM);
          const r=document.createElement('div');r.className='sched-row';
          r.innerHTML=`<span>${onT}\u2013${offT}${nextDay?'<sup style="color:#555">+1d</sup>':''} <span style="color:#555">${fmtDays(sc.days)}</span></span><button class="sched-del" onclick="delSched(${sc.id})">&#10005;</button>`;
          el.appendChild(r);
        });
      }catch(e){el.innerHTML='';}
    }
    async function addSchedule(){
      const ot=document.getElementById('on-t').value,ft=document.getElementById('off-t').value;
      if(!ot||!ft||!selDays)return;
      const [oh,om]=ot.split(':').map(Number),[fh,fm]=ft.split(':').map(Number);
      try{
        await fetch('/schedules',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},
          body:`days=${selDays}&onH=${oh}&onM=${om}&offH=${fh}&offM=${fm}`});
        loadSchedules();
      }catch(e){}
    }
    async function delSched(id){
      try{await fetch('/schedules?id='+id,{method:'DELETE'});loadSchedules();}catch(e){}
    }
    initDays();
    loadSchedules();

    async function sendKey(key) {
      setKbStatus('Sending…', true);
      try {
        const r = await fetch('/key', {
          method: 'POST',
          headers: {'Content-Type': 'application/x-www-form-urlencoded'},
          body: 'k=' + key
        });
        const d = await r.json();
        if (d.ok) setKbStatus('Sent!', true);
        else setKbStatus(d.error || 'Error', false);
      } catch(e) { setKbStatus('Failed to reach device', false); }
    }

  </script>
</body>
</html>
)html";

// ── IP reporting ─────────────────────────────────────────────────────────────

// Optional: report this network's external IP to your own HTTPS endpoint every hour. Disabled unless
// IP_REPORT_URL (and IP_REPORT_SECRET, sent as an X-Secret header) are defined in config.h. Not needed
// if you reach the portal over a VPN.
#ifdef IP_REPORT_URL
void reportIp() {
  // Skip if relay or auto-login is in progress
  if (relayActive || loginState > 0) return;

  HTTPClient http;

  // 1. Get external IP from ipify
  String externalIp = "";
  http.begin("http://api.ipify.org");
  http.setTimeout(8000);
  int code = http.GET();
  if (code == 200) externalIp = http.getString();
  http.end();

  if (externalIp.isEmpty()) {
    Serial.println("IP report: could not reach ipify");
    return;
  }
  externalIp.trim();
  Serial.print("External IP: "); Serial.println(externalIp);

  // 2. POST to your endpoint (HTTPS requires WiFiClientSecure)
  WiFiClientSecure secureClient;
  secureClient.setInsecure();  // skip cert verification — acceptable for this use case
  http.begin(secureClient, IP_REPORT_URL);
  http.setTimeout(10000);
  http.addHeader("Content-Type", "application/json");
#ifdef IP_REPORT_SECRET
  http.addHeader("X-Secret", IP_REPORT_SECRET);
#endif
  String body = "{\"ip\":\"" + externalIp + "\"}";
  int postCode = http.POST(body);
  Serial.print("IP report POST: "); Serial.println(postCode);
  http.end();
}
#else
void reportIp() {}   // IP reporting disabled (no IP_REPORT_URL in config.h)
#endif

// ── Login page HTML ───────────────────────────────────────────────────────────

static const char LOGIN_HTML[] PROGMEM = R"html(<!DOCTYPE html>
<html lang="en"><head><meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ON-erator</title><style>
*{box-sizing:border-box;margin:0;padding:0}
body{background:#111;color:#e8e8e8;font-family:system-ui,sans-serif;
  display:flex;flex-direction:column;align-items:center;justify-content:center;
  min-height:100vh;padding:2rem;gap:.75rem}
h1{font-size:1.4rem;letter-spacing:.08em;color:#aaa;margin-bottom:.5rem}
.card{width:100%;max-width:280px;display:flex;flex-direction:column;gap:.6rem}
input{width:100%;background:#1a1a1a;color:#e8e8e8;border:1px solid #333;
  border-radius:8px;padding:.65rem .7rem;font-size:.9rem}
input:focus{outline:none;border-color:#555}
button{width:100%;padding:.85rem;border:none;border-radius:10px;
  font-size:.95rem;font-weight:600;cursor:pointer;background:#1a6b1a;color:#fff}
button:hover{background:#228722}
.err{color:#f66;font-size:.78rem;text-align:center;padding:.3rem 0}
.hint{color:#444;font-size:.7rem;text-align:center;margin-top:.2rem}
.hint a{color:#555;text-decoration:none}
.hint a:hover{color:#777}
</style></head>
<body><h1>ON-erator</h1>
<div class="card">
%ERR%
<form method="post" action="/login">
<input name="user" placeholder="Username" autocomplete="username" required>
<input name="pass" type="password" placeholder="Password" autocomplete="current-password" required>
<input name="code" type="tel" placeholder="Authenticator code"
  inputmode="numeric" pattern="[0-9]{6}" maxlength="6" autocomplete="one-time-code" required>
<button type="submit">Sign in</button>
</form>
</div></body></html>)html";

// ── TOTP helpers ──────────────────────────────────────────────────────────────

// Base32 decode (RFC 4648, uppercase A-Z / 2-7)
static int base32Decode(const char* src, uint8_t* dst) {
  uint32_t buf = 0; int bits = 0, len = 0;
  for (; *src; src++) {
    char c = toupper((uint8_t)*src);
    int v = -1;
    if (c >= 'A' && c <= 'Z') v = c - 'A';
    else if (c >= '2' && c <= '7') v = c - '2' + 26;
    else if (c == '=') break;
    if (v < 0) continue;
    buf = (buf << 5) | v; bits += 5;
    if (bits >= 8) { dst[len++] = (buf >> (bits - 8)) & 0xFF; bits -= 8; }
  }
  return len;
}

// HOTP (RFC 4226) — counter-based one-time code
static uint32_t hotp(const uint8_t* key, int klen, uint64_t counter) {
  uint8_t msg[8];
  for (int i = 7; i >= 0; i--) { msg[i] = counter & 0xFF; counter >>= 8; }
  uint8_t mac[20];
  mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA1),
                  key, klen, msg, 8, mac);
  int off = mac[19] & 0x0F;
  uint32_t code = ((uint32_t)(mac[off] & 0x7F) << 24)
                | ((uint32_t)mac[off+1] << 16)
                | ((uint32_t)mac[off+2] <<  8)
                |  (uint32_t)mac[off+3];
  return code % 1000000;
}

// TOTP verify — accepts ±1 time step to handle clock drift
static bool verifyTotp(const char* input) {
  if (strlen(input) != 6) return false;
  for (int i = 0; i < 6; i++) if (!isdigit((uint8_t)input[i])) return false;
  uint32_t entered = (uint32_t)atoi(input);
  uint8_t secret[40]; int slen = base32Decode(TOTP_SECRET, secret);
  uint64_t t = (uint64_t)time(nullptr) / 30;
  for (int d = -1; d <= 1; d++) {
    if (hotp(secret, slen, t + d) == entered) return true;
  }
  return false;
}

// ── Session helpers ───────────────────────────────────────────────────────────

static String generateToken() {
  String t; t.reserve(32);
  for (int i = 0; i < 4; i++) {
    uint32_t r = esp_random();
    for (int b = 3; b >= 0; b--) {
      char hex[3]; sprintf(hex, "%02x", (r >> (b * 8)) & 0xFF); t += hex;
    }
  }
  return t;
}

// Session persistence — mirrors the Schedule load/save pattern above, so logins
// survive a reboot instead of forcing a fresh username/password/TOTP every time.
static void saveSessionSlot(int i) {
  prefs.begin("on-erator", false);
  prefs.putBytes(("sess" + String(i)).c_str(), &g_sessions[i], sizeof(Session));
  prefs.end();
}

static void loadSessions() {
  prefs.begin("on-erator", true);
  for (int i = 0; i < MAX_SESSIONS; i++) {
    String key = "sess" + String(i);
    if (prefs.getBytesLength(key.c_str()) == sizeof(Session))
      prefs.getBytes(key.c_str(), &g_sessions[i], sizeof(Session));
  }
  prefs.end();
}

static String storeSession() {
  String tok = generateToken();
  // Prefer an empty slot; evict oldest (smallest createdAt) if full
  int slot = 0;
  for (int i = 0; i < MAX_SESSIONS; i++) {
    if (g_sessions[i].token[0] == '\0') { slot = i; break; }
    if (g_sessions[i].createdAt < g_sessions[slot].createdAt) slot = i;
  }
  strncpy(g_sessions[slot].token, tok.c_str(), 32);
  g_sessions[slot].token[32] = '\0';
  g_sessions[slot].createdAt = time(nullptr);
  saveSessionSlot(slot);
  return tok;
}

static bool isValidSession(const String& cookieHdr) {
  int idx = cookieHdr.indexOf("sess=");
  if (idx < 0) return false;
  String tok = cookieHdr.substring(idx + 5, idx + 37);
  if (tok.length() < 32) return false;
  time_t now = time(nullptr);
  for (int i = 0; i < MAX_SESSIONS; i++) {
    if (g_sessions[i].token[0] &&
        strncmp(g_sessions[i].token, tok.c_str(), 32) == 0 &&
        (now - g_sessions[i].createdAt) < (time_t)SESSION_SECS)
      return true;
  }
  return false;
}

static void clearSession(const String& cookieHdr) {
  int idx = cookieHdr.indexOf("sess=");
  if (idx < 0) return;
  String tok = cookieHdr.substring(idx + 5, idx + 37);
  for (int i = 0; i < MAX_SESSIONS; i++) {
    if (strncmp(g_sessions[i].token, tok.c_str(), 32) == 0) {
      g_sessions[i].token[0] = '\0';
      saveSessionSlot(i);
    }
  }
}

// ── Auth helper ───────────────────────────────────────────────────────────────

bool checkAuth() {
  if (isValidSession(server.header("Cookie"))) return true;
  server.sendHeader("Location", "/login");
  server.send(302, "text/plain", "");
  return false;
}

// ── Login / logout / TOTP-setup handlers ─────────────────────────────────────

void handleLoginGet() {
  String page = FPSTR(LOGIN_HTML);
  page.replace("%ERR%", "");
  server.send(200, "text/html", page);
}

void handleLoginPost() {
  String user = server.arg("user");
  String pass = server.arg("pass");
  String code = server.arg("code");

  if (user == PORTAL_USER && pass == PORTAL_PASS && verifyTotp(code.c_str())) {
    String tok = storeSession();
    server.sendHeader("Set-Cookie",
      "sess=" + tok + "; HttpOnly; SameSite=Strict; Max-Age=" + String(SESSION_SECS) + "; Path=/");
    server.sendHeader("Location", "/");
    server.send(302, "text/plain", "");
  } else {
    delay(2000);  // slow down brute-force
    String page = FPSTR(LOGIN_HTML);
    page.replace("%ERR%", "<p class=\"err\">Invalid credentials</p>");
    server.send(401, "text/html", page);
  }
}

void handleLogout() {
  clearSession(server.header("Cookie"));
  server.sendHeader("Set-Cookie",
    "sess=deleted; HttpOnly; SameSite=Strict; Max-Age=0; Path=/");
  server.sendHeader("Location", "/login");
  server.send(302, "text/plain", "");
}

void handleTotpSetup() {
  // Password-only auth so this works before TOTP is enrolled
  if (!server.authenticate(PORTAL_USER, PORTAL_PASS)) {
    server.requestAuthentication(); return;
  }
  String secret = TOTP_SECRET;
  String uri = "otpauth://totp/ON-erator?secret=" + secret
             + "&issuer=ON-erator&algorithm=SHA1&digits=6&period=30";
  String html;
  html += "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"UTF-8\">"
          "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
          "<title>Authenticator Setup</title><style>"
          "*{box-sizing:border-box;margin:0;padding:0}"
          "body{background:#111;color:#e8e8e8;font-family:system-ui,sans-serif;"
          "display:flex;flex-direction:column;align-items:center;justify-content:center;"
          "min-height:100vh;padding:2rem;gap:.6rem}"
          "h1{font-size:1.4rem;letter-spacing:.08em;color:#aaa}"
          "h2{font-size:.7rem;letter-spacing:.12em;text-transform:uppercase;color:#555;margin-top:.8rem}"
          ".card{width:100%;max-width:340px;display:flex;flex-direction:column;gap:.4rem}"
          ".secret{background:#1a1a1a;border:1px solid #333;border-radius:8px;"
          "padding:.7rem;font-family:monospace;font-size:1rem;letter-spacing:.12em;"
          "text-align:center;color:#4c9;word-break:break-all}"
          "a.btn{display:block;background:#1a3a5c;color:#fff;padding:.8rem;border-radius:10px;"
          "text-align:center;text-decoration:none;font-weight:600;margin-top:.4rem}"
          "a.btn:hover{background:#1e4a74}"
          "ul{color:#666;font-size:.76rem;padding-left:1.1rem;line-height:1.9}"
          "p{color:#666;font-size:.78rem;line-height:1.55}"
          "a.back{color:#444;font-size:.72rem;text-align:center;margin-top:.6rem;text-decoration:none}"
          "</style></head><body><h1>ON-erator</h1><div class=\"card\">"
          "<p>Open your authenticator app and add a new account using the secret below,"
          " or tap the button to open it directly.</p>"
          "<h2>Secret key</h2><div class=\"secret\">";
  html += secret;
  html += "</div><a class=\"btn\" href=\"";
  html += uri;
  html += "\">Open in authenticator app &rarr;</a>"
          "<h2>Manual entry</h2><ul>"
          "<li>Type: Time-based (TOTP)</li>"
          "<li>Account: ON-erator</li>"
          "<li>Algorithm: SHA1 &nbsp;|&nbsp; Digits: 6 &nbsp;|&nbsp; Period: 30 s</li>"
          "</ul>"
          "<a class=\"back\" href=\"/login\">&larr; Back to sign in</a>"
          "</div></body></html>";
  server.send(200, "text/html", html);
}

// ── Relay helper ──────────────────────────────────────────────────────────────

// Auto-login is armed in RAM, but the S3 can reset mid-boot (confirmed 2026-11-22: reset ~30s
// after the PC's kernel start, cause not found) which silently dropped the armed login. Keep
// the arm time in NVS (epoch secs, 0 = not armed) so setup() can resume it after a reset.
void persistLoginArm(uint32_t epoch) {
  prefs.begin("on-erator", false);
  prefs.putUInt("loginArm", epoch);
  prefs.end();
}

void pulseRelay(unsigned long duration_ms, bool triggerLogin = false, const char* src = "manual") {
  if (relayActive) return;
  if (dryRunActive()) { lastPulseInfo = stampNow() + " " + src + " DRY-RUN (pin NOT driven)"; return; }
  lastPulseInfo = stampNow() + " " + src + " " + String(duration_ms) + "ms" + (triggerLogin ? " +login" : "");
  digitalWrite(RELAY_PIN, HIGH);
  relayActive = true;
  relayUntil  = millis() + duration_ms;
  if (triggerLogin) {
    loginState     = 1;
    // Start polling for the lock screen immediately — no blind pre-wait. state 1
    // already retries safely (queryDesktopState() has its own 1500ms timeout and
    // returns "unknown", not an error, if OnEratorService/Windows isn't up yet), so a
    // fixed delay before the first poll was pure wasted time, not a safety margin.
    loginAt        = millis();
    loginArmedAt   = millis();
    loginCompletedAt = 0;
    loginArrowsOk  = true;
    loginPinOk     = true;
    loginPinAttempted = false;
    { time_t n = time(nullptr); persistLoginArm(n > 1700000000 ? (uint32_t)n : 0); }
  }
}

// ── Route handlers ────────────────────────────────────────────────────────────

void handleRoot() {
  if (!checkAuth()) return;
  server.send_P(200, "text/html", PORTAL_HTML);
}

void handlePower() {
  if (!checkAuth()) return;
  // Windows is set to SHUT DOWN on a power-button press, so "Power On" on a running PC would shut it down.
  // The page disables the button by state, but state comes from the service PING alone — check here too,
  // with the USB signal as well, and require force=1 to override.
  bool force = server.arg("force") == "1";
  bool looksOn = pingService() || pcUsbActive();
  if (dryRunActive() && dryAssumeOff) looksOn = false;
  if (!force && looksOn) {
    lastPulseInfo = stampNow() + " manual-power REFUSED (PC already on)";
    server.send(409, "application/json", "{\"ok\":false,\"msg\":\"PC already on - not pressing the button\"}");
    return;
  }
  pulseRelay(500, /*triggerLogin=*/true, force ? "manual-power-FORCED" : "manual-power");
  bootingUntil = millis() + 120000UL;
  server.send(200, "application/json", "{\"ok\":true,\"msg\":\"Power On sent\"}");
}

void handleShortPress() {
  if (!checkAuth()) return;
  pulseRelay(500, /*triggerLogin=*/false, "manual-short");
  server.send(200, "application/json", "{\"ok\":true,\"msg\":\"Short press sent\"}");
}

void handleShutdown() {
  if (!checkAuth()) return;
  pulseRelay(5000, /*triggerLogin=*/false, "manual-HARD-shutdown");
  server.send(200, "application/json", "{\"ok\":true,\"msg\":\"Hard shutdown initiated\"}");
}

void handleKeyboard() {
  if (!checkAuth()) return;
  String text = server.arg("text");
  if (text.length() == 0) {
    server.send(200, "application/json", "{\"error\":\"No text provided\"}");
    return;
  }
  if (text.length() > 500) text = text.substring(0, 500);  // guard against a runaway block
  bool ok = typeText(text);
  server.send(200, "application/json", ok
    ? "{\"ok\":true}"
    : "{\"ok\":false,\"error\":\"HID send failed \\u2014 native keyboard not connected?\"}");
}

void handleKey() {
  if (!checkAuth()) return;
  String k = server.arg("k");
  uint8_t code;
  if      (k == "enter")     code = KEY_RETURN;
  else if (k == "backspace") code = KEY_BACKSPACE;
  else if (k == "tab")       code = KEY_TAB;
  else if (k == "escape")    code = KEY_ESC;
  else if (k == "up")        code = KEY_UP_ARROW;
  else if (k == "down")      code = KEY_DOWN_ARROW;
  else if (k == "left")      code = KEY_LEFT_ARROW;
  else if (k == "right")     code = KEY_RIGHT_ARROW;
  else {
    server.send(200, "application/json", "{\"error\":\"Unknown key\"}");
    return;
  }
  bool ok = pressKey(code);
  server.send(200, "application/json", ok
    ? "{\"ok\":true}"
    : "{\"ok\":false,\"error\":\"HID send failed \\u2014 native keyboard not connected?\"}");
}

void handleScreenshotStream() {
  if (!checkAuth()) return;

  int monitor = server.arg("monitor").toInt();
  int quality = server.arg("quality").toInt();
  if (quality <= 0 || quality > 100) quality = 35;

  // 30s: capture time + transfer (~6s for 300KB at 256B/chunk with 5ms gaps)
  Serial.setTimeout(30000);

  // Ask Windows service for a screenshot
  Serial.println("SCREENSHOT " + String(monitor) + " " + String(quality));

  // Expect: "LEN:<bytes>\n"
  String lenLine = Serial.readStringUntil('\n');
  lenLine.trim();

  if (!lenLine.startsWith("LEN:")) {
    Serial.setTimeout(10000);
    server.send(503, "text/plain", "service error");
    return;
  }

  // Parse "LEN:<bytes> <origW> <origH>"
  int sp1    = lenLine.indexOf(' ', 4);
  int sp2    = lenLine.indexOf(' ', sp1 + 1);
  int imgLen = lenLine.substring(4, sp1 > 4 ? sp1 : lenLine.length()).toInt();
  int monW   = sp1 > 0 ? lenLine.substring(sp1 + 1, sp2 > 0 ? sp2 : lenLine.length()).toInt() : 0;
  int monH   = sp2 > 0 ? lenLine.substring(sp2 + 1).toInt() : 0;

  if (imgLen <= 0 || imgLen > 400000) {
    Serial.setTimeout(10000);
    server.send(503, "text/plain", "bad image size");
    return;
  }

  // Stream JPEG straight to browser — no buffering. Bounded by a hard wall-clock
  // deadline, not just server.client().connected() — WiFiClient::write() retries
  // internally for up to ~10s per call and resets its own retry budget on any
  // partial success, so a slowly-dying phone connection can look "connected"
  // indefinitely while sendContent() just keeps blocking underneath. Without this,
  // a single stalled mobile connection used to freeze the ENTIRE device (loop() is
  // single-threaded — PING/power/schedules/auto-login all wait behind it) for
  // however long the WiFi stack's own retransmit logic took to give up, observed in
  // practice as multi-minute hangs.
  server.client().setNoDelay(true);
  if (monW > 0) server.sendHeader("X-Mon-W", String(monW));
  if (monH > 0) server.sendHeader("X-Mon-H", String(monH));
  server.setContentLength(imgLen);
  server.send(200, "image/jpeg", "");

  uint8_t buf[512];
  int remaining = imgLen;
  unsigned long relayDeadline = millis() + SCREEN_RELAY_DEADLINE_MS;
  bool timedOut = false;
  while (remaining > 0) {
    if ((long)(millis() - relayDeadline) > 0 || !server.client().connected()) {
      timedOut = true;
      break;
    }
    int toRead = min(512, remaining);
    int got    = Serial.readBytes(buf, toRead);
    if (got <= 0) break;
    server.sendContent((const char*)buf, got);
    remaining -= got;
  }
  if (timedOut) {
    server.client().stop();  // force-close rather than let a stalled write linger
    // OnEratorService still owes `remaining` bytes on the UART line from its LEN:
    // reply — drain them (own bounded deadline) so the next command doesn't desync
    // against leftover JPEG bytes still in flight on the wire.
    unsigned long drainDeadline = millis() + 5000UL;
    while (remaining > 0 && (long)(millis() - drainDeadline) <= 0) {
      int toRead = min(512, remaining);
      int got = Serial.readBytes(buf, toRead);
      if (got <= 0) break;
      remaining -= got;
    }
  }
  Serial.setTimeout(10000);
}

// ── Cooperative live-video relay (2026-11-22) ─────────────────────────────────
// ROOT CAUSE of the old "cross-task relay never delivers" mystery, found by reading the core's
// WebServer.cpp: when a handler that used server.send() with an unknown content length (chunked)
// RETURNS, WebServer::_finalizeResponse() writes the terminating "0\r\n\r\n" chunk — the browser
// then considers the stream finished, so every later byte from videoRelayTask went to a stream
// that was already over ("writes succeeded", nothing arrived). It was never a thread-safety issue.
// So: write the HTTP headers by hand (no server.send(), no chunking => nothing to finalize), keep
// a COPY of the accepted WiFiClient (it shares the socket handle, so it survives the handler
// returning and WebServer dropping its own reference), return immediately, and let loop() pump
// VideoSerial -> client in short slices between normal requests. Same thread, no tasks, no queues.
// The body is delimited by "Connection: close" (valid HTTP/1.1 with no Content-Length).
WiFiClient videoClient;
long       videoBytesRelayed = 0;
unsigned long videoLastDataMs = 0;

// Wait for the service's reply to a video command by MATCHING it, not by "whatever line comes next":
// a late STREAM_STOPPED (the old 4 s teardown outlived the 3 s timeout) used to be consumed as the reply to
// the NEXT command => 503s / resets. wantStop: accept STREAM_STOPPED / STREAM_ERR only; otherwise accept any
// STREAM_* except STREAM_STOPPED. Unrelated lines are skipped. While waiting, optionally keep draining the video
// CDC port: the service's pump is usually blocked in a write to it, and a stop can't finish until it's unblocked.
String waitVideoReply(bool wantStop, unsigned long timeoutMs, bool drainVideo) {
  unsigned long end = millis() + timeoutMs;
  String line;
  uint8_t tmp[256];
  while ((long)(millis() - end) < 0) {
    esp_task_wdt_reset();
    if (drainVideo) {
      int a = VideoSerial.available();
      if (a > 0) VideoSerial.readBytes(tmp, min(a, (int)sizeof(tmp)));
    }
    while (Serial.available() > 0) {
      char c = (char)Serial.read();
      if (c == '\r') continue;
      if (c == '\n') {
        line.trim();
        if (line.startsWith("STREAM_")) {
          bool isStopped = line == "STREAM_STOPPED";
          bool isErr     = line.startsWith("STREAM_ERR");
          if (wantStop ? (isStopped || isErr) : !isStopped) return line;
        }
        line = "";
      } else if (line.length() < 96) {
        line += c;
      }
    }
    delay(1);
  }
  return "";
}

void stopVideoRelay(const String& reason) {
  if (!videoStreamActive) return;
  videoStreamActive = false;
  lastVideoRelayExit = reason + ":" + String(videoBytesRelayed);
  videoClient.stop();
  videoClient = WiFiClient();
  Serial.println("STOP_STREAM");
  waitVideoReply(true, 4000, true);
}

void videoPump() {
  if (!videoStreamActive) return;
  if (!videoClient.connected()) { stopVideoRelay("client_gone"); return; }
  uint8_t buf[1460];
  unsigned long sliceEnd = millis() + 15;  // yield to server.handleClient() etc. regularly
  while ((long)(millis() - sliceEnd) < 0) {
    int avail = VideoSerial.available();
    if (avail <= 0) break;
    int got = VideoSerial.readBytes(buf, min((int)sizeof(buf), avail));
    if (got <= 0) break;
    if (videoClient.write(buf, got) != (size_t)got) { stopVideoRelay("client_write_failed"); return; }
    videoBytesRelayed += got;
    videoLastDataMs = millis();
  }
  if ((long)(millis() - videoLastDataMs) > (long)SCREEN_RELAY_DEADLINE_MS) stopVideoRelay("no_data_deadline");
}

// Live H.264 video of a single monitor, at a caller-selected sparse frame rate.
// Unlike handleScreenshotStream() this does NOT relay the body itself: it does the quick
// START_STREAM handshake, writes the HTTP headers, keeps a copy of the client and returns —
// videoPump() (called from loop()) then relays the bytes in small slices, so the portal stays
// responsive for the whole life of the stream (see "Cooperative live-video relay" above).
void handleScreenVideoStream() {
  if (!checkAuth()) return;

  int    monitor = server.arg("monitor").toInt();
  String rate    = server.arg("rate");
  if (rate.length() == 0 || rate.length() >= 8) rate = "1";

  // A stream is already running (e.g. the browser switched monitors) — stop it
  // first, synchronously, same as any other quick command; only the actual video
  // relay is long-lived, this handshake never is.
  stopVideoRelay("replaced");

  // Discard stale bytes left in the video USB pipe from a previous stream. Without this a new
  // stream's first bytes were the tail of the last one (observed 2026-11-22: 2nd stream began
  // mid-fragment instead of with the ftyp/moov init segment, so a browser can't decode it).
  // STOP_STREAM has been acked, so the service is no longer writing; wait for a short quiet gap.
  {
    uint8_t tmp[512];
    unsigned long quietSince = millis(), hardEnd = millis() + 1500;
    while ((long)(millis() - hardEnd) < 0 && (long)(millis() - quietSince) < 200) {
      esp_task_wdt_reset();
      int a = VideoSerial.available();
      if (a > 0) { VideoSerial.readBytes(tmp, min(a, (int)sizeof(tmp))); quietSince = millis(); }
      else delay(5);
    }
  }

  Serial.println("START_STREAM " + String(monitor) + " " + rate);
  String resp = waitVideoReply(false, 6000, false);
  if (resp.length() == 0) resp = "no reply from service";

  if (resp != "STREAM_STARTED") {
    server.send(503, "text/plain", "stream start failed: " + resp);
    return;
  }

  // Hand-written headers, no server.send() — see "Cooperative live-video relay" above.
  videoClient = server.client();
  videoClient.setNoDelay(true);
  videoClient.print("HTTP/1.1 200 OK\r\nContent-Type: video/mp4\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n");
  videoBytesRelayed = 0;
  videoLastDataMs   = millis();
  lastVideoRelayExit = "running";
  videoStreamActive = true;
  // Return now. loop() -> videoPump() relays the bytes; WebServer keeps serving everything else.
}

void handleMonitors() {
  if (!checkAuth()) return;
  Serial.println("MONITORS");
  String line = Serial.readStringUntil('\n');
  line.trim();
  if (!line.startsWith("MONITORS:")) {
    server.send(503, "text/plain", "error");
    return;
  }
  server.send(200, "application/json", line.substring(9));
}

// ── Schedule persistence ──────────────────────────────────────────────────────

void loadSchedules() {
  prefs.begin("on-erator", true);
  for (int i = 0; i < MAX_SCHEDULES; i++) {
    String key = "s" + String(i);
    if (prefs.getBytesLength(key.c_str()) == sizeof(Schedule))
      prefs.getBytes(key.c_str(), &schedules[i], sizeof(Schedule));
    else
      memset(&schedules[i], 0, sizeof(Schedule));
  }
  prefs.end();
}

void saveSchedule(int idx) {
  prefs.begin("on-erator", false);
  String key = "s" + String(idx);
  prefs.putBytes(key.c_str(), &schedules[idx], sizeof(Schedule));
  prefs.end();
}

// ── Serial helpers ────────────────────────────────────────────────────────────

// Returns true if PONG received; updates pcState + clears awaitingShutdown on PC off.
bool pingService() {
  Serial.setTimeout(3000);
  Serial.println("PING");
  String r = Serial.readStringUntil('\n');
  Serial.setTimeout(10000);
  r.trim();
  lastPingMs = millis();
  bool on = r.equals("PONG");
  pcState   = on ? PC_ON : PC_OFF;
  if (!on && awaitingShutdown) awaitingShutdown = false; // PC confirmed off
  return on;
}

// Returns "winlogon", "default", or "unknown" (includes no-response — OnEratorService
// may not even be up yet this early in boot, which is expected and just means "keep
// waiting", not an error).
String queryDesktopState() {
  Serial.setTimeout(1500);
  Serial.println("DESKTOP_STATE");
  String r = Serial.readStringUntil('\n');
  Serial.setTimeout(10000);
  r.trim();
  if (r.startsWith("DESKTOP_STATE:")) return r.substring(14);
  return "unknown";
}

// ── New HTTP handlers ─────────────────────────────────────────────────────────

void handleStatus() {
  if (!checkAuth()) return;
  bool on = pingService();
  String state;
  // A portal/scheduled shutdown in flight: Windows' shutdown screen is a winlogon desktop, so
  // without this the badge flipped to "Sign-in screen" (or stayed "Online") while shutting down.
  if      (on && awaitingShutdown)           state = "shutting";
  else if (on)                               state = "on";
  else if (bootingUntil > millis())          state = "starting";
  else if (awaitingShutdown)                 state = "shutting";
  else                                       state = "off";
  String desktop = (on && !awaitingShutdown) ? queryDesktopState() : String("unknown");
  server.send(200, "application/json",
    "{\"state\":\"" + state + "\",\"desktop\":\"" + desktop + "\",\"bootReason\":\"" + bootResetReason + "\""
    + ",\"bootCount\":" + String(bootCount)
    + ",\"nowMs\":" + String(millis())
    + ",\"loginState\":" + String(loginState)
    + ",\"loginArmedAt\":" + String(loginArmedAt)
    + ",\"loginCompletedAt\":" + String(loginCompletedAt)
    + ",\"loginArrowsOk\":" + (loginArrowsOk ? "true" : "false")
    + ",\"loginPinOk\":" + (loginPinOk ? "true" : "false")
    + ",\"usbStartCount\":" + String(usbStartCount)
    + ",\"usbStopCount\":" + String(usbStopCount)
    + ",\"usbSuspendCount\":" + String(usbSuspendCount)
    + ",\"usbResumeCount\":" + String(usbResumeCount)
    + ",\"lastUsbEvent\":\"" + lastUsbEvent + "\""
    + ",\"lastUsbEventMs\":" + String(lastUsbEventMs)
    + ",\"usbCdcConnectCount\":" + String(usbCdcConnectCount)
    + ",\"usbCdcDisconnectCount\":" + String(usbCdcDisconnectCount)
    + ",\"localTime\":\"" + stampNow() + "\""
    + ",\"usbMounted\":" + (tud_mounted() ? "true" : "false") + ",\"usbSuspended\":" + (tud_suspended() ? "true" : "false")
    + ",\"lastSched\":\"" + lastSchedEvent + "\",\"lastPulse\":\"" + lastPulseInfo + "\""
    + ",\"dryRunSecs\":" + String(dryRunActive() ? (long)((dryRunUntil - millis()) / 1000UL) : 0L)
    + ",\"videoRxOverflow\":" + String((uint32_t)videoRxOverflowEvents)
    + ",\"videoRxDropped\":" + String((uint32_t)videoRxDroppedBytes)
    + ",\"videoBytes\":" + String(videoBytesRelayed)
    + ",\"videoStreamActive\":" + (videoStreamActive ? "true" : "false")
    + ",\"lastVideoRelayExit\":\"" + lastVideoRelayExit + "\""
    + "}");
}

// On-demand diagnostic — lets DESKTOP_STATE be checked directly without needing an
// actual armed auto-login sequence in progress. Not used by the login flow itself.
void handleDesktopState() {
  if (!checkAuth()) return;
  String desktop = queryDesktopState();
  server.send(200, "application/json", "{\"desktop\":\"" + desktop + "\"}");
}

void handleSoftShutdown() {
  if (!checkAuth()) return;
  Serial.setTimeout(5000);
  Serial.println("SHUTDOWN");
  String r = Serial.readStringUntil('\n');
  Serial.setTimeout(10000);
  r.trim();
  if (r.equals("SHUTTING_DOWN")) {
    awaitingShutdown = true;
    shutdownSentAt   = millis();
    server.send(200, "application/json", "{\"ok\":true,\"msg\":\"Shutting down\\u2026\"}");
  } else if (r.equals("BLOCKED")) {
    server.send(200, "application/json", "{\"ok\":false,\"msg\":\"Blocked \\u2014 activity in last 3 hours\"}");
  } else {
    server.send(503, "application/json", "{\"ok\":false,\"msg\":\"Service unavailable\"}");
  }
}

void handleForceShutdown() {
  if (!checkAuth()) return;
  Serial.setTimeout(5000);
  Serial.println("FORCE_SHUTDOWN");
  String r = Serial.readStringUntil('\n');
  Serial.setTimeout(10000);
  r.trim();
  if (r.equals("SHUTTING_DOWN")) {
    awaitingShutdown = true;
    shutdownSentAt   = millis();
    server.send(200, "application/json", "{\"ok\":true,\"msg\":\"Shutting down\\u2026\"}");
  } else {
    server.send(503, "application/json", "{\"ok\":false,\"msg\":\"Service unavailable\"}");
  }
}

void handleGetSchedules() {
  if (!checkAuth()) return;
  String json = "[";
  bool first = true;
  for (int i = 0; i < MAX_SCHEDULES; i++) {
    if (!schedules[i].enabled) continue;
    if (!first) json += ",";
    first = false;
    json += "{\"id\":" + String(i)
          + ",\"days\":" + String(schedules[i].days)
          + ",\"onH\":"  + String(schedules[i].onHour)
          + ",\"onM\":"  + String(schedules[i].onMin)
          + ",\"offH\":" + String(schedules[i].offHour)
          + ",\"offM\":" + String(schedules[i].offMin)
          + "}";
  }
  json += "]";
  server.send(200, "application/json", json);
}

void handleAddSchedule() {
  if (!checkAuth()) return;
  for (int i = 0; i < MAX_SCHEDULES; i++) {
    if (schedules[i].enabled) continue;
    schedules[i].enabled = true;
    schedules[i].days    = (uint8_t)server.arg("days").toInt();
    schedules[i].onHour  = (uint8_t)server.arg("onH").toInt();
    schedules[i].onMin   = (uint8_t)server.arg("onM").toInt();
    schedules[i].offHour = (uint8_t)server.arg("offH").toInt();
    schedules[i].offMin  = (uint8_t)server.arg("offM").toInt();
    saveSchedule(i);
    server.send(200, "application/json", "{\"ok\":true,\"id\":" + String(i) + "}");
    return;
  }
  server.send(503, "application/json", "{\"error\":\"max schedules\"}");
}

void handleDelSchedule() {
  if (!checkAuth()) return;
  int id = server.arg("id").toInt();
  if (id < 0 || id >= MAX_SCHEDULES) {
    server.send(400, "application/json", "{\"error\":\"bad id\"}");
    return;
  }
  memset(&schedules[id], 0, sizeof(Schedule));
  saveSchedule(id);
  server.send(200, "application/json", "{\"ok\":true}");
}

// Read-only diagnostic: the service's real interactive idle time (seconds, from the user's session) next to the old
// Session-0 number the shutdown guard used to rely on. "nouser" = nobody logged in, "unknown" = couldn't measure.
void handleIdle() {
  if (!checkAuth()) return;
  Serial.setTimeout(9000);
  Serial.println("IDLE");
  String r = Serial.readStringUntil('\n');
  Serial.setTimeout(10000);
  r.trim();
  if (!r.startsWith("IDLE:")) { server.send(503, "application/json", "{\"error\":\"no reply\"}"); return; }
  int c = r.indexOf(':', 5);
  server.send(200, "application/json", "{\"interactiveIdle\":\"" + r.substring(5, c) + "\",\"session0Idle\":" + r.substring(c + 1) + "}");
}

// Test mode: for N minutes every power-button pulse is logged but not driven. POST /dryrun?min=N (0 clears).
void handleDryRun() {
  if (!checkAuth()) return;
  int m = server.arg("min").toInt();
  if (m < 0) m = 0;
  if (m > 30) m = 30;
  dryRunUntil = m ? millis() + (unsigned long)m * 60000UL : 0;
  dryAssumeOff = m && server.arg("assumeOff") == "1";
  server.send(200, "application/json", "{\"ok\":true,\"dryRunMin\":" + String(m) + ",\"assumeOff\":" + (dryAssumeOff ? "true" : "false") + "}");
}

void handleMouseEvent() {
  if (!checkAuth()) return;
  int    monitor = server.arg("monitor").toInt();
  int    x       = server.arg("x").toInt();
  int    y       = server.arg("y").toInt();
  String action  = server.arg("action");
  if (action.length() == 0) action = "click";
  Serial.println("MOUSE " + String(monitor) + " " + String(x) + " " + String(y) + " " + action);
  server.send(200, "application/json", "{\"ok\":true}");
}

// ── USB link diagnostics ────────────────────────────────────────────────────────
// Fires on the native USB-OTG HID link itself connecting/disconnecting or being
// suspended/resumed by the host — independent of bootCount, since a VBUS sag can be
// mild enough to drop USB enumeration without browning out the S3 chip. Counts are
// persisted to NVS immediately so a burst of these survives a reboot for diagnosis.
static void usbEventCallback(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
  const char* key = nullptr;
  uint32_t*   counter = nullptr;
  if (event_base == ARDUINO_USB_EVENTS) {
    switch (event_id) {
      case ARDUINO_USB_STARTED_EVENT: counter = &usbStartCount;   key = "usbStart";   break;
      case ARDUINO_USB_STOPPED_EVENT: counter = &usbStopCount;    key = "usbStop";    break;
      case ARDUINO_USB_SUSPEND_EVENT: counter = &usbSuspendCount; key = "usbSuspend"; break;
      case ARDUINO_USB_RESUME_EVENT:  counter = &usbResumeCount;  key = "usbResume";  break;
      default: return;
    }
  } else if (event_base == ARDUINO_USB_CDC_EVENTS) {
    switch (event_id) {
      case ARDUINO_USB_CDC_CONNECTED_EVENT:    counter = &usbCdcConnectCount;    key = "usbCdcConn"; break;
      case ARDUINO_USB_CDC_DISCONNECTED_EVENT: counter = &usbCdcDisconnectCount; key = "usbCdcDisc"; break;
      case ARDUINO_USB_CDC_RX_OVERFLOW_EVENT: {
        auto* d = (arduino_usb_cdc_event_data_t*)event_data;
        videoRxOverflowEvents++;
        if (d) videoRxDroppedBytes += d->rx_overflow.dropped_bytes;
        return;  // diagnostics only — no NVS write per event
      }
      default: return;
    }
  } else {
    return;
  }
  (*counter)++;
  prefs.begin("on-erator", false);
  prefs.putUInt(key, *counter);
  prefs.end();
  lastUsbEventMs = millis();
  lastUsbEvent   = key;
}

// ── Setup ─────────────────────────────────────────────────────────────────────

void setup() {
  Serial.setRxBufferSize(65536);  // big enough to buffer a full JPEG before we drain it
  Serial.begin(921600);
  Serial.setTimeout(10000);  // 10s for screenshot capture + transfer

  bootResetReason = resetReasonStr(esp_reset_reason());
  Serial.print("Reset reason: ");
  Serial.println(bootResetReason);

  prefs.begin("on-erator", false);
  bootCount = prefs.getUInt("bootCount", 0) + 1;
  prefs.putUInt("bootCount", bootCount);
  usbStartCount   = prefs.getUInt("usbStart", 0);
  usbStopCount    = prefs.getUInt("usbStop", 0);
  usbSuspendCount = prefs.getUInt("usbSuspend", 0);
  usbResumeCount  = prefs.getUInt("usbResume", 0);
  usbCdcConnectCount    = prefs.getUInt("usbCdcConn", 0);
  usbCdcDisconnectCount = prefs.getUInt("usbCdcDisc", 0);
  prefs.end();
  Serial.print("Boot count: ");
  Serial.println(bootCount);

  // Arm watchdog immediately — before WiFi loop — so a stuck connection
  // resets the chip instead of hanging forever.
  esp_task_wdt_init(60, true);
  esp_task_wdt_add(NULL);

  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, LOW);

  // A stable identity for the video CDC port, set before USB.begin() so it's baked
  // into the descriptor — lets OnEratorService find this exact interface by string
  // regardless of what COM number Windows assigns it (same principle flash.sh
  // already uses to find the CH343 UART port by hardware ID, not COM name).
  USB.serialNumber("onerator-video");
  // The core's CDC RX path pushes each byte through this queue (default 256) and DROPS bytes when it's
  // full for >10ms — which corrupted/throttled the video stream. Must be set before begin().
  VideoSerial.setRxBufferSize(16384);
  VideoSerial.begin();  // per the composite-device pattern, CDC begin() before USB.begin()
  VideoSerial.onEvent(usbEventCallback);  // per-instance CDC connect/disconnect events

  USB.onEvent(usbEventCallback);  // must be registered before USB.begin()
  USB.begin();
  Keyboard.begin();
  delay(2000);  // let Windows finish enumerating the HID device before anything types

  Serial.print("Connecting to WiFi");
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  // Modem-sleep (the default) throttles TCP to roughly window/beacon-interval (~30 KB/s measured
  // 2026-11-22, with 5-175 ms pings) — far too slow for live video. USB-powered, so no reason to sleep.
  WiFi.setSleep(false);
  while (WiFi.status() != WL_CONNECTED) {
    esp_task_wdt_reset();  // feed watchdog — WiFi can take >10s on a cold start
    delay(500);
    Serial.print('.');
  }
  Serial.println();
  Serial.print("Connected — http://");
  Serial.println(WiFi.localIP());

  // NTP time sync (needed for schedules)
  // Router first, so a board with no internet can still get the time (if the router serves NTP).
  static char routerIp[16];  // static: SNTP keeps the pointer, not a copy
  strlcpy(routerIp, WiFi.gatewayIP().toString().c_str(), sizeof(routerIp));
  configTzTime(SCHED_TZ, routerIp, "pool.ntp.org", "time.nist.gov");
  {
    struct tm t = {};
    int tries = 0;
    // No internet => each getLocalTime() blocks 5 s; unfed, that trips the 60 s watchdog and boot-loops.
    while (!getLocalTime(&t, 1000) && tries++ < 20) { esp_task_wdt_reset(); delay(500); }
    Serial.println(tries < 20 ? "NTP synced" : "NTP sync failed");
  }

  loadSchedules();
  loadSessions();

  // Resume an armed auto-login that an S3 reset interrupted (see persistLoginArm).
  {
    prefs.begin("on-erator", true);
    uint32_t arm = prefs.getUInt("loginArm", 0);
    prefs.end();
    time_t n = time(nullptr);
    if (arm > 0 && n > 1700000000 && (uint32_t)n >= arm && (uint32_t)n - arm < LOGIN_REARM_WINDOW_S) {
      Serial.println("Auto-login: re-arming after an S3 reset");
      loginState = 1; loginAt = millis(); loginArmedAt = millis(); loginCompletedAt = 0;
      loginArrowsOk = true; loginPinOk = true; loginPinAttempted = false;
    }
  }

  // Collect Cookie header so checkAuth() can read it
  const char* collectHdrs[] = {"Cookie"};
  server.collectHeaders(collectHdrs, 1);

  server.on("/login",         HTTP_GET,    handleLoginGet);
  server.on("/login",         HTTP_POST,   handleLoginPost);
  server.on("/logout",        HTTP_GET,    handleLogout);
#ifdef ENABLE_TOTP_SETUP   // first-time enrollment only: define it in config.h, enroll, then remove it and re-flash
  server.on("/totp-setup",    HTTP_GET,    handleTotpSetup);
#endif
  server.on("/",              HTTP_GET,    handleRoot);
  server.on("/power",         HTTP_POST,   handlePower);
  server.on("/short-press",   HTTP_POST,   handleShortPress);
  server.on("/shutdown",      HTTP_POST,   handleShutdown);
  server.on("/soft-shutdown",  HTTP_POST,   handleSoftShutdown);
  server.on("/force-shutdown", HTTP_POST,   handleForceShutdown);
  server.on("/status",        HTTP_GET,    handleStatus);
  server.on("/desktop-state", HTTP_GET,    handleDesktopState);
  server.on("/schedules",     HTTP_GET,    handleGetSchedules);
  server.on("/schedules",     HTTP_POST,   handleAddSchedule);
  server.on("/schedules",     HTTP_DELETE, handleDelSchedule);
  server.on("/keyboard",      HTTP_POST,   handleKeyboard);
  server.on("/key",           HTTP_POST,   handleKey);
  server.on("/screenshot-stream", HTTP_GET,  handleScreenshotStream);
  server.on("/screen-video-stream", HTTP_GET, handleScreenVideoStream);
  server.on("/mouse-event",       HTTP_GET,  handleMouseEvent);
  server.on("/dryrun",            HTTP_POST, handleDryRun);
  server.on("/idle",              HTTP_GET,  handleIdle);
  server.on("/monitors",          HTTP_GET,  handleMonitors);
  server.onNotFound([]() { server.sendHeader("Location", "/"); server.send(302); });
  server.begin();
  Serial.println("Web server started");

  // Report IP immediately on boot, then every hour via loop()
  reportIp();
  lastIpReport = millis();
}

// ── Loop ──────────────────────────────────────────────────────────────────────

void loop() {
  esp_task_wdt_reset();  // feed the watchdog — must happen at least every 60s

  // Non-blocking serial reader — handles RESTART commands from the service.
  // All other serial I/O (PING, SCREENSHOT, etc.) is done synchronously inside
  // request handlers; those run inside server.handleClient() so there's no conflict.
  {
    static String serialBuf;
    while (Serial.available() > 0) {
      char c = (char)Serial.read();
      if (c == '\r') continue;
      if (c == '\n') {
        serialBuf.trim();
        if (serialBuf == "RESTART") {
          delay(100); ESP.restart();
        }
        serialBuf = "";
      } else {
        if (serialBuf.length() < 64) serialBuf += c;  // guard against runaway buffer
      }
    }
  }

  server.handleClient();
  videoPump();  // live video relay (cooperative, see handleScreenVideoStream)

  unsigned long now = millis();

  // 12-hour soft restart — catches slow memory leaks/degradation.
  // Hard freezes are caught by the hardware watchdog above.
  if (now >= RESTART_INTERVAL_MS) {
    Serial.println("Scheduled restart");
    delay(100);
    ESP.restart();
  }

  // Hourly IP report (runs immediately on first loop, then every hour)
  if (now - lastIpReport >= IP_REPORT_INTERVAL_MS) {
    lastIpReport = now;
    reportIp();
  }

  // Background PING every 30s
  if (now - lastPingMs >= 30000UL) {
    pingService();
  }

  // Hard-shutdown watchdog: if soft shutdown didn't complete in 2 min, force it
  if (awaitingShutdown && now - shutdownSentAt > 120000UL) {
    awaitingShutdown = false;
    if (pingService()) {  // PC still on → force off
      if (dryRunActive()) { lastPulseInfo = stampNow() + " watchdog HARD-off DRY-RUN (pin NOT driven)"; }
      else {
      lastPulseInfo = stampNow() + " watchdog HARD-off 6000ms (soft shutdown didn't finish in 2 min)";
      relayActive = false;
      digitalWrite(RELAY_PIN, HIGH);
      delay(6000);
      digitalWrite(RELAY_PIN, LOW);
      pcState = PC_OFF;
      }
    }
  }

  // Scheduled on/off — LOCAL time (SCHED_TZ). getLocalTime(&t, 0): don't block the loop for 5 s per iteration
  // while NTP hasn't synced (the default wait).
  struct tm t = {};
  if (getLocalTime(&t, 0)) {
    int curMin = t.tm_hour * 60 + t.tm_min;
    if (curMin != lastScheduleCheckMin) {
      lastScheduleCheckMin = curMin;
      uint8_t dayBit  = 1 << t.tm_wday;              // bit0=Sun
      uint8_t prevBit = 1 << ((t.tm_wday + 6) % 7);  // yesterday
      for (int i = 0; i < MAX_SCHEDULES; i++) {
        if (!schedules[i].enabled) continue;
        int onAt  = schedules[i].onHour  * 60 + schedules[i].onMin;
        int offAt = schedules[i].offHour * 60 + schedules[i].offMin;
        bool overnight = offAt <= onAt;              // window crosses midnight: off belongs to the NEXT day

        // Power on (on the day the window starts)
        if ((schedules[i].days & dayBit) && curMin == onAt) {
          if (!relayActive) {
            // "Is the PC already on?" must NOT rest on the service PING alone: if the service is stopped,
            // crashed or mid-restart a running PC would look off and the pulse would SHUT IT DOWN (Windows is
            // set to shut down on a power-button press). The native-USB host state is an independent signal.
            bool pingOn = pingService();
            bool usbOn  = pcUsbActive();
            if (dryRunActive() && dryAssumeOff) { pingOn = false; usbOn = false; }   // test mode: pretend it's off
            if (pingOn || usbOn) {
              lastSchedEvent = stampNow() + " ON skipped: PC already on (ping=" + String(pingOn) + " usb=" + String(usbOn) + ")";
            } else {
              lastSchedEvent = stampNow() + " ON: pulsing (ping=0 usb=0)";
              pulseRelay(500, /*triggerLogin=*/true, "schedule-on");
              bootingUntil = millis() + 120000UL;
            }
          } else {
            lastSchedEvent = stampNow() + " ON skipped: relay busy";
          }
        }

        // Soft shutdown (only if not already awaiting one). For an overnight window it's the previous day's schedule.
        uint8_t offBit = overnight ? prevBit : dayBit;
        if (!awaitingShutdown && (schedules[i].days & offBit) && curMin == offAt) {
          pingService();   // fresh state
          if (pcState == PC_ON) {
            Serial.setTimeout(5000);
            Serial.println("SHUTDOWN");
            String resp = Serial.readStringUntil('\n');
            Serial.setTimeout(10000);
            resp.trim();
            if (resp.equals("SHUTTING_DOWN")) {
              awaitingShutdown = true;
              shutdownSentAt   = millis();
              lastSchedEvent = stampNow() + " OFF: soft shutdown requested";
            } else {
              // BLOCKED = user active within 3 h: skipped silently (not retried)
              lastSchedEvent = stampNow() + " OFF skipped: service said '" + resp + "'";
            }
          } else {
            lastSchedEvent = stampNow() + " OFF skipped: PC not responding (already off?)";
          }
        }
      }
    }
  }

  if (relayActive && now >= relayUntil) {
    digitalWrite(RELAY_PIN, LOW);
    relayActive = false;
    Serial.println("Relay released");
  }


  if (loginState > 0 && now >= loginAt) {
    switch (loginState) {
      case 1: {
        String desktop = queryDesktopState();
        if (desktop == "winlogon") {
          Serial.println("Auto-login: lock screen confirmed, starting arrow-wake retries");
          loginState = 2; loginAt = now; loginArrowPhaseStart = now;
        } else if (now - loginArmedAt > LOGIN_MAX_WAIT_MS) {
          Serial.println("Auto-login: gave up waiting for lock screen");
          loginState = 0;
          persistLoginArm(0);
        } else {
          loginAt = now + LOGIN_POLL_INTERVAL_MS;  // not ready yet, check again shortly
        }
        break;
      }
      case 2: {
        // Stop as soon as the sign-in screen is gone. Before this, the retry window kept
        // pressing keys for the full 30s even after a successful sign-in (observed 2026-11-22).
        // "unknown" (service not answering) just continues, same as before.
        if (queryDesktopState() == "default") {
          Serial.println("Auto-login: signed in (desktop is no longer the sign-in screen) - stopping");
          loginState = 0;
          loginCompletedAt = millis();
          persistLoginArm(0);
          break;
        }
        Serial.println("Auto-login: Up arrow");
        if (!pressKey(KEY_UP_ARROW)) { Serial.println("  WARNING: HID send failed"); loginArrowsOk = false; }

        // One-shot PIN attempt, PIN_ATTEMPT_DELAY_MS after the first arrow press —
        // never repeated (unlike the arrows, a PIN attempt isn't idempotent: a
        // partial/garbled retry reads to Windows as a wrong PIN, risking lockout).
        // An empty WINDOWS_PIN ("") means: wake the sign-in screen only, never type anything.
        if (!loginPinAttempted && strlen(WINDOWS_PIN) > 0 && now - loginArrowPhaseStart >= PIN_ATTEMPT_DELAY_MS) {
          loginPinAttempted = true;
          persistLoginArm(0);  // PIN is one-shot: never let a reset trigger a second attempt
          Serial.println("Auto-login: typing PIN");
          if (!typeText(String(WINDOWS_PIN))) { Serial.println("  WARNING: HID send failed"); loginPinOk = false; }
        }

        if (now - loginArrowPhaseStart >= ARROW_RETRY_WINDOW_MS) {
          loginState = 0;
          loginCompletedAt = millis();
          Serial.println("Auto-login: arrow-wake window finished");
          persistLoginArm(0);
        } else {
          loginAt = now + ARROW_RETRY_INTERVAL_MS;
        }
        break;
      }
    }
  }
}
