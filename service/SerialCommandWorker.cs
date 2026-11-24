using System.ComponentModel;
using System.Diagnostics;
using System.IO.Ports;
using System.Management;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;

namespace OnEratorService;

public partial class SerialCommandWorker(ILogger<SerialCommandWorker> logger, IConfiguration config, VideoStreamCoordinator videoCoordinator)
    : BackgroundService
{
    [GeneratedRegex(@"^SCREENSHOT (\d+) (\d+)$")]
    private static partial Regex ScreenshotCmd();

    // Control-plane only — the actual video bytes never touch this UART link, they
    // go out over the dedicated CDC port VideoStreamCoordinator owns (see
    // VideoStreamWorker/VideoStreamCoordinator). Rate is a decimal fps string
    // (e.g. "0.2", "1", "3") passed straight through to ffmpeg's -framerate, no
    // translation layer.
    [GeneratedRegex(@"^START_STREAM (\d+) ([\d.]+)$")]
    private static partial Regex StartStreamCmd();

    [GeneratedRegex(@"^STOP_STREAM$")]
    private static partial Regex StopStreamCmd();

    [GeneratedRegex(@"^MOUSE (\d+) (\d+) (\d+) (\w+)$")]
    private static partial Regex MouseCmd();

    // ── Activity detection ────────────────────────────────────────────────────
    [StructLayout(LayoutKind.Sequential)]
    struct LASTINPUTINFO { public uint cbSize; public uint dwTime; }
    [DllImport("user32.dll")] static extern bool GetLastInputInfo(ref LASTINPUTINFO plii);

    // NOT a real idle time: GetLastInputInfo is per-session and this service runs in Session 0, which never receives
    // the interactive user's keyboard/mouse input — so this is effectively the machine's UPTIME. It made the
    // "blocked if active in the last 3 hours" shutdown guard block only during the first 3 h after boot and then
    // never again. Kept only as a diagnostic (see the IDLE command); the guard uses GetInteractiveIdle().
    static TimeSpan GetSession0Idle()
    {
        var lii = new LASTINPUTINFO { cbSize = (uint)Marshal.SizeOf<LASTINPUTINFO>() };
        GetLastInputInfo(ref lii);
        return TimeSpan.FromMilliseconds(unchecked((uint)Environment.TickCount - lii.dwTime));
    }

    // Real idle time, measured by ScreenCaptureHelper inside the logged-in user's session.
    //   Returns the idle time; TimeSpan.MaxValue if nobody is logged in (nothing to protect);
    //   null if it could not be determined (callers must treat that as "active" — fail safe).
    TimeSpan? GetInteractiveIdle()
    {
        var outPath = Path.Combine(AppContext.BaseDirectory, "idle-output.txt");
        try { if (File.Exists(outPath)) File.Delete(outPath); } catch { }
        try
        {
            RunHelperAsUser("idle", 6_000);
        }
        catch (Win32Exception ex) when (ex.Message.Contains("WTSQueryUserToken"))
        {
            return TimeSpan.MaxValue;   // no interactive session at all
        }
        catch (Exception ex)
        {
            logger.LogWarning(ex, "Idle helper failed");
            return null;
        }
        try
        {
            if (!File.Exists(outPath)) return null;
            return long.TryParse(File.ReadAllText(outPath).Trim(), out var ms) ? TimeSpan.FromMilliseconds(ms) : null;
        }
        catch { return null; }
    }

    // ── Desktop state (is the machine at the Winlogon lock/login screen?) ─────
    // Two failed attempts before this one:
    // 1. OpenWindowStation("WinSta0")+OpenInputDesktop — every Win32 call succeeded
    //    with no error, but confidently reported "Winlogon" while the user was actively
    //    logged in. Cross-session window-station access from Session 0 just isn't
    //    reliable for this, despite matching the old Winlogon-injection code's approach.
    // 2. WTSQueryUserToken (same call RunHelperAsUser already depends on) — reported
    //    "Default" (a valid session token) while the user was genuinely stuck at a real
    //    login screen after a real power-on test. Leading theory: Windows Fast
    //    Startup — a "power on" from shutdown often resumes a hibernated session
    //    rather than a true cold boot, so the pre-shutdown token/session survives even
    //    though the screen is showing a re-authentication prompt. A token existing
    //    apparently doesn't mean the screen is actually unlocked.
    // What actually looks at the screen instead of session bookkeeping: LogonUI.exe is
    // the literal Windows process that renders the lock/login credential UI — it runs
    // for exactly as long as that screen is shown and exits the instant you
    // authenticate. SYSTEM can enumerate it across every session with no special
    // access needed, unlike the window-station/token approaches above.
    static string GetActiveDesktopName()
        => Process.GetProcessesByName("LogonUI").Length > 0 ? "Winlogon" : "Default";

    // ── CreateProcessAsUser (run ScreenCaptureHelper as logged-in user) ───────
    // SYSTEM can't access the display from Session 0. We spawn the helper in the
    // interactive session using WTSQueryUserToken + CreateProcessAsUser.

    [DllImport("kernel32.dll")]
    static extern uint WTSGetActiveConsoleSessionId();

    [DllImport("Wtsapi32.dll", SetLastError = true)]
    static extern bool WTSQueryUserToken(uint sessionId, out IntPtr phToken);

    [DllImport("userenv.dll", SetLastError = true)]
    static extern bool CreateEnvironmentBlock(out IntPtr env, IntPtr token, bool inherit);

    [DllImport("userenv.dll")]
    static extern bool DestroyEnvironmentBlock(IntPtr env);

    [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool CreateProcessAsUser(IntPtr token,
        string? app, string? cmd,
        IntPtr procAttr, IntPtr threadAttr, bool inherit,
        uint flags, IntPtr env, string? cwd,
        ref STARTUPINFO si, out PROCESS_INFORMATION pi);

    [DllImport("kernel32.dll")] static extern uint WaitForSingleObject(IntPtr h, uint ms);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct STARTUPINFO
    {
        public int    cb;
        public string? lpReserved, lpDesktop, lpTitle;
        public uint   dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars;
        public uint   dwFillAttribute, dwFlags;
        public ushort wShowWindow, cbReserved2;
        public IntPtr lpReserved2, hStdInput, hStdOutput, hStdError;
    }

    [StructLayout(LayoutKind.Sequential)]
    struct PROCESS_INFORMATION { public IntPtr hProcess, hThread; public uint ProcessId, ThreadId; }

    const uint CREATE_UNICODE_ENVIRONMENT = 0x00000400;
    const uint CREATE_NO_WINDOW           = 0x08000000;

    /// <summary>Spawn a helper exe (from the service's own directory) as the interactive
    /// user. Waits up to timeoutMs for it to finish — on timeout the helper process is
    /// left running rather than killed.</summary>
    void RunHelperAsUser(string args, int timeoutMs = 15_000, string exeName = "ScreenCaptureHelper.exe")
    {
        var baseDir = AppContext.BaseDirectory;
        var exe     = Path.Combine(baseDir, exeName).Replace('/', '\\');

        uint session = WTSGetActiveConsoleSessionId();
        if (!WTSQueryUserToken(session, out IntPtr hToken))
            throw new Win32Exception(Marshal.GetLastWin32Error(), "WTSQueryUserToken failed");

        try
        {
            CreateEnvironmentBlock(out IntPtr pEnv, hToken, false);
            try
            {
                var si = new STARTUPINFO
                {
                    cb        = Marshal.SizeOf<STARTUPINFO>(),
                    lpDesktop = "winsta0\\default",
                };
                var cmd = $"\"{exe}\" {args}";

                // CREATE_NO_WINDOW matters: without it, if Windows Terminal is the machine's
                // default terminal handler, spawning a plain console-subsystem helper exe
                // pops a brand new Windows Terminal window for it.
                if (!CreateProcessAsUser(hToken, null, cmd,
                        IntPtr.Zero, IntPtr.Zero, false,
                        CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW, pEnv,
                        baseDir, ref si, out var pi))
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "CreateProcessAsUser failed");

                WaitForSingleObject(pi.hProcess, (uint)timeoutMs);
                CloseHandle(pi.hProcess);
                CloseHandle(pi.hThread);
            }
            finally { DestroyEnvironmentBlock(pEnv); }
        }
        finally { CloseHandle(hToken); }
    }

    // ── Monitor list cache ────────────────────────────────────────────────────
    // First MONITORS request spawns the helper; subsequent ones are instant.
    string? _monitorsCacheJson;
    DateTime _monitorsCacheAt = DateTime.MinValue;

    string GetMonitorsJson()
    {
        if (_monitorsCacheJson != null && (DateTime.UtcNow - _monitorsCacheAt).TotalMinutes < 5)
            return _monitorsCacheJson;

        var baseDir  = AppContext.BaseDirectory;
        var cacheFile = Path.Combine(baseDir, "monitors-cache.json");

        RunHelperAsUser("list", 10_000);

        _monitorsCacheJson = File.Exists(cacheFile)
            ? File.ReadAllText(cacheFile).Trim()
            : "[]";
        _monitorsCacheAt = DateTime.UtcNow;
        logger.LogInformation("Monitor cache refreshed: {Json}", _monitorsCacheJson);
        return _monitorsCacheJson;
    }

    // USB-UART bridge chips found on ESP32-S3 dev boards, most likely first. "SerialPort": "auto" (or unset) in
    // appsettings.json picks the one that is plugged in — re-resolved on every (re)connect, so it survives Windows
    // renumbering COM ports. If two adapters of the same chip type are present it refuses to
    // guess and falls back to COM3: set "SerialPort": "COMn" yourself in that case.
    static readonly string[] UartBridgeIds =
    {
        "VID_1A86&PID_55D3",   // WCH CH343 (the usual "UART" port on 2x-USB-C S3 boards)
        "VID_10C4&PID_EA60",   // Silicon Labs CP210x
        "VID_1A86&PID_7523",   // WCH CH340
    };

    string? FindUartBridgePort()
    {
        try
        {
            var found = new List<(string Id, string Port)>();
            using var searcher = new ManagementObjectSearcher("SELECT Caption, PNPDeviceID FROM Win32_PnPEntity WHERE Caption LIKE '%(COM%'");
            foreach (ManagementBaseObject dev in searcher.Get())
            {
                var id = dev["PNPDeviceID"] as string ?? "";
                var m  = Regex.Match(dev["Caption"] as string ?? "", @"\((COM\d+)\)");
                var chip = UartBridgeIds.FirstOrDefault(v => id.Contains(v, StringComparison.OrdinalIgnoreCase));
                if (chip != null && m.Success) found.Add((chip, m.Groups[1].Value));
            }
            // Walk the chip types in priority order; the first type with exactly one adapter wins (an unrelated
            // lower-priority adapter elsewhere on the PC doesn't matter). Two of the SAME type = ambiguous: don't guess.
            foreach (var chip in UartBridgeIds)
            {
                var ports = found.Where(f => f.Id == chip).Select(f => f.Port).ToList();
                if (ports.Count == 1) return ports[0];
                if (ports.Count > 1)
                {
                    logger.LogWarning("Several {Chip} adapters found ({Ports}); set \"SerialPort\" explicitly in appsettings.json", chip, string.Join(", ", ports));
                    return null;
                }
            }
        }
        catch (Exception ex) { logger.LogWarning(ex, "USB-UART auto-detect failed"); }
        return null;
    }

    protected override async Task ExecuteAsync(CancellationToken stoppingToken)
    {
        while (!stoppingToken.IsCancellationRequested)
        {
            var configured = config["SerialPort"];
            var portName = (string.IsNullOrWhiteSpace(configured) || configured.Equals("auto", StringComparison.OrdinalIgnoreCase))
                ? FindUartBridgePort() ?? "COM3"
                : configured;
            try   { await RunPortAsync(portName, stoppingToken); }
            catch (Exception ex) when (!stoppingToken.IsCancellationRequested)
            {
                logger.LogWarning("Serial port error ({Message}), retrying in 5s", ex.Message);
                await Task.Delay(5000, stoppingToken);
            }
        }
    }

    private async Task RunPortAsync(string portName, CancellationToken stoppingToken)
    {
        using var port = new SerialPort(portName, 921600, Parity.None, 8, StopBits.One)
        {
            ReadTimeout  = 1000,
            WriteTimeout = 15000,
            DtrEnable    = false,
            RtsEnable    = false,
            NewLine      = "\n",
            // SerialPort defaults to ASCII — any non-ASCII char (e.g. in window titles)
            // gets silently replaced with '?' on the way out. The ESP32 side just passes
            // bytes through untouched, so UTF-8 here is all that's needed.
            Encoding     = System.Text.Encoding.UTF8
        };

        port.Open();
        logger.LogInformation("Serial port {Port} open at 921600 baud", portName);

        while (!stoppingToken.IsCancellationRequested && port.IsOpen)
        {
            string line;
            try   { line = port.ReadLine().Trim(); }
            catch (TimeoutException) { continue; }

            // ── Ping ──────────────────────────────────────────────────────────
            if (line == "PING")
            {
                port.WriteLine("PONG");
                continue;
            }

            // ── Desktop state (for auto-login: is it safe to start typing?) ────
            if (line == "DESKTOP_STATE")
            {
                try
                {
                    var name = GetActiveDesktopName();
                    var state = name.Equals("Winlogon", StringComparison.OrdinalIgnoreCase) ? "winlogon"
                              : name.Equals("Default", StringComparison.OrdinalIgnoreCase)  ? "default"
                              : "unknown";
                    port.WriteLine($"DESKTOP_STATE:{state}");
                }
                catch (Exception ex)
                {
                    logger.LogError(ex, "DESKTOP_STATE failed");
                    port.WriteLine("DESKTOP_STATE:unknown");
                }
                continue;
            }

            // ── Scheduled shutdown (activity-guarded) ─────────────────────────
            if (line == "SHUTDOWN")
            {
                var idleOrNull = GetInteractiveIdle();
                var idle = idleOrNull ?? TimeSpan.Zero;   // unknown => treat as active (fail safe: don't shut down)
                if (idle < TimeSpan.FromHours(3))
                {
                    logger.LogInformation("Shutdown blocked — interactive idle={Idle} (known={Known})", idleOrNull, idleOrNull != null);
                    port.WriteLine("BLOCKED");
                }
                else
                {
                    logger.LogInformation("Shutdown accepted — interactive idle={Idle}", idle);
                    port.WriteLine("SHUTTING_DOWN");
                    Process.Start(new ProcessStartInfo("shutdown.exe", "/s /f /t 30")
                        { CreateNoWindow = true, UseShellExecute = false });
                }
                continue;
            }

            // ── Idle diagnostic (read-only): real interactive idle vs the old Session-0 number ──
            if (line == "IDLE")
            {
                var real = GetInteractiveIdle();
                var s0   = GetSession0Idle();
                port.WriteLine($"IDLE:{(real == null ? "unknown" : real == TimeSpan.MaxValue ? "nouser" : ((long)real.Value.TotalSeconds).ToString())}:{(long)s0.TotalSeconds}");
                continue;
            }

            // ── Manual force shutdown (no activity guard) ─────────────────────
            if (line == "FORCE_SHUTDOWN")
            {
                logger.LogInformation("Force shutdown — skipping idle check");
                port.WriteLine("SHUTTING_DOWN");
                Process.Start(new ProcessStartInfo("shutdown.exe", "/s /f /t 30")
                    { CreateNoWindow = true, UseShellExecute = false });
                continue;
            }

            // ── Monitor list ──────────────────────────────────────────────────
            if (line == "MONITORS")
            {
                try
                {
                    var json = await Task.Run(() => GetMonitorsJson(), stoppingToken);
                    port.WriteLine($"MONITORS:{json}");
                }
                catch (Exception ex)
                {
                    logger.LogError(ex, "MONITORS failed");
                    port.WriteLine("MONITORS:[]");
                }
                continue;
            }

            // ── Screenshot ────────────────────────────────────────────────────
            var ss = ScreenshotCmd().Match(line);
            if (ss.Success)
            {
                int monitor = int.Parse(ss.Groups[1].Value);
                int quality = int.Parse(ss.Groups[2].Value);
                logger.LogInformation("Screenshot: monitor={M} quality={Q}", monitor, quality);
                try
                {
                    var baseDir  = AppContext.BaseDirectory;
                    var jpegPath = Path.Combine(baseDir, "capture-output.jpg");
                    var metaPath = Path.Combine(baseDir, "capture-meta.txt");

                    await Task.Run(
                        () => RunHelperAsUser($"capture {monitor} {quality}", 15_000),
                        stoppingToken);

                    var jpeg = await File.ReadAllBytesAsync(jpegPath, stoppingToken);
                    var meta = (await File.ReadAllTextAsync(metaPath, stoppingToken)).Trim().Split(' ');
                    int origW = meta.Length > 0 ? int.Parse(meta[0]) : 0;
                    int origH = meta.Length > 1 ? int.Parse(meta[1]) : 0;

                    port.WriteLine($"LEN:{jpeg.Length} {origW} {origH}");
                    const int chunkSize = 256;
                    for (int offset = 0; offset < jpeg.Length; offset += chunkSize)
                    {
                        int count = Math.Min(chunkSize, jpeg.Length - offset);
                        await port.BaseStream.WriteAsync(jpeg.AsMemory(offset, count), stoppingToken);
                        await port.BaseStream.FlushAsync(stoppingToken);
                        await Task.Delay(5, stoppingToken);
                    }
                    logger.LogInformation("Sent {Bytes} bytes ({W}x{H})", jpeg.Length, origW, origH);
                }
                catch (Exception ex)
                {
                    logger.LogError(ex, "Screenshot failed");
                    try { port.WriteLine("ERR:capture failed"); } catch { }
                }
                continue;
            }

            // ── Mouse event ───────────────────────────────────────────────────
            var ms = MouseCmd().Match(line);
            if (ms.Success)
            {
                int    monitor = int.Parse(ms.Groups[1].Value);
                int    x       = int.Parse(ms.Groups[2].Value);
                int    y       = int.Parse(ms.Groups[3].Value);
                string action  = ms.Groups[4].Value;
                logger.LogInformation("Mouse {Action}: monitor={M} ({X},{Y})", action, monitor, x, y);
                // Must run as interactive user — SendInput from Session 0 (SYSTEM) does not
                // reach the interactive desktop. RunHelperAsUser spawns in the user's session.
                await Task.Run(
                    () => RunHelperAsUser($"mouse {monitor} {x} {y} {action}", 5_000),
                    stoppingToken);
                continue;
            }

            // ── Live video stream control ────────────────────────────────────
            var startVs = StartStreamCmd().Match(line);
            if (startVs.Success)
            {
                int    monitor = int.Parse(startVs.Groups[1].Value);
                string rate    = startVs.Groups[2].Value;
                logger.LogInformation("START_STREAM: monitor={M} rate={Rate}", monitor, rate);
                try
                {
                    var result = await Task.Run(() => videoCoordinator.StartStream(monitor, rate), stoppingToken);
                    port.WriteLine(result == "OK" ? "STREAM_STARTED" : $"STREAM_{result}");
                }
                catch (Exception ex)
                {
                    logger.LogError(ex, "START_STREAM failed");
                    try { port.WriteLine("STREAM_ERR:internal error"); } catch { }
                }
                continue;
            }

            var stopVs = StopStreamCmd().Match(line);
            if (stopVs.Success)
            {
                logger.LogInformation("STOP_STREAM");
                try
                {
                    await Task.Run(() => videoCoordinator.StopStream(), stoppingToken);
                    port.WriteLine("STREAM_STOPPED");
                }
                catch (Exception ex)
                {
                    logger.LogError(ex, "STOP_STREAM failed");
                    try { port.WriteLine("STREAM_ERR:internal error"); } catch { }
                }
            }
        }
    }

}
