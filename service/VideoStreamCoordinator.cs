using System.ComponentModel;
using System.IO.Ports;
using System.Management;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;

namespace OnEratorService;

/// <summary>Owns the native USB-CDC "video" port (resolve → open → hold) and the
/// ffmpeg encode pipeline that feeds it. Fully independent of SerialCommandWorker's
/// primary UART link — that link only ever carries the small START_STREAM/STOP_STREAM
/// control commands (see SerialCommandWorker's ScreenVideoCmd branches); this class
/// is where the actual video bytes get produced and written to the CDC port.
///
/// The CreateProcessAsUser mechanism below intentionally duplicates (rather than
/// shares) SerialCommandWorker's existing P/Invoke chain for the same reason the two
/// serial links are kept fully separate: isolation. This is new, not-yet-proven code
/// spawning a different kind of process (long-lived, piped I/O, not one-shot); it
/// should not be able to regress the screenshot/mouse/keyboard helper path the user
/// already depends on by sharing implementation with it.</summary>
public partial class VideoStreamCoordinator(ILogger<VideoStreamCoordinator> logger, IConfiguration config)
{
    // TEMP debug trace — Windows EventLog isn't reliably surfacing ILogger output for
    // this class during Phase 4/5 bring-up, so trace straight to a file instead. Remove
    // once the pipeline's proven out.
    static readonly object DebugLogLock = new();
    static void DebugLog(string msg)
    {
        lock (DebugLogLock)
        {
            try { File.AppendAllText(Path.Combine(AppContext.BaseDirectory, "video-debug.log"), $"{DateTime.Now:HH:mm:ss.fff} {msg}\n"); }
            catch (Exception) { /* best effort */ }
        }
    }

    const string DeviceSerialNumber = "ONERATOR-VIDEO"; // matches USB.serialNumber() in on-erator.ino

    [GeneratedRegex(@"\(COM(\d+)\)")]
    private static partial Regex ComPortCaption();

    public string ResolvePortName()
    {
        try
        {
            using var searcher = new ManagementObjectSearcher(
                "SELECT Caption FROM Win32_PnPEntity WHERE PNPDeviceID LIKE '%" + DeviceSerialNumber + "%'");
            foreach (ManagementBaseObject device in searcher.Get())
            {
                if (device["Caption"] is not string caption) continue;
                var match = ComPortCaption().Match(caption);
                if (match.Success)
                {
                    var port = "COM" + match.Groups[1].Value;
                    logger.LogInformation("VideoPort resolved via device identity: {Port}", port);
                    return port;
                }
            }
        }
        catch (Exception ex)
        {
            logger.LogWarning(ex, "VideoPort WMI lookup failed, falling back to appsettings");
        }

        // The serial number only appears in the *parent* composite device's ID; the CDC serial
        // port is a child interface (USB\VID_303A&PID_1001&MI_01\<generated>), so the lookup above
        // never matches it. That silently fell back to the appsettings COM number, which breaks the
        // moment Windows renumbers the port (it did: COM14 -> COM8 after cable replugs, 2026-11-22).
        // The S3's own VID/PID (Espressif 303A:1001) with an MI_ child that has a COM caption is
        // unambiguous here — the other COM ports on this machine are CH343/CP210x/motherboard.
        try
        {
            using var searcher = new ManagementObjectSearcher(
                "SELECT Caption FROM Win32_PnPEntity WHERE PNPDeviceID LIKE '%VID_303A&PID_1001&MI_%'");
            foreach (ManagementBaseObject device in searcher.Get())
            {
                if (device["Caption"] is not string caption) continue;
                var match = ComPortCaption().Match(caption);
                if (match.Success)
                {
                    var port = "COM" + match.Groups[1].Value;
                    logger.LogInformation("VideoPort resolved via S3 VID/PID child interface: {Port}", port);
                    return port;
                }
            }
        }
        catch (Exception ex)
        {
            logger.LogWarning(ex, "VideoPort VID/PID WMI lookup failed, falling back to appsettings");
        }

        var fallback = config["VideoPort"] ?? "COM14";
        logger.LogWarning("VideoPort identity lookup found nothing (device unplugged, or not yet enumerated) — using appsettings fallback: {Port}", fallback);
        return fallback;
    }

    // ── Port lifecycle — opened/held by VideoStreamWorker's retry loop, read here ──

    SerialPort? _port;
    readonly object _portLock = new();

    public bool IsOpen => _port is { IsOpen: true };

    public void AttachPort(SerialPort port)
    {
        lock (_portLock) { _port = port; }
    }

    public void DetachPort()
    {
        lock (_portLock)
        {
            StopStreamInternal();
            _port = null;
        }
    }

    // ── CreateProcessAsUser, extended for a long-lived process with piped stdio ────
    // Same reasoning as SerialCommandWorker's RunHelperAsUser: SYSTEM (Session 0) has
    // no display, so ffmpeg's gdigrab has to run in the interactive user's session,
    // borrowed via WTSQueryUserToken. Unlike RunHelperAsUser this doesn't wait for
    // exit — it hands back live pipe handles so stdout can be pumped continuously
    // while the process keeps running.

    [DllImport("kernel32.dll")] static extern uint WTSGetActiveConsoleSessionId();
    [DllImport("Wtsapi32.dll", SetLastError = true)] static extern bool WTSQueryUserToken(uint sessionId, out IntPtr phToken);
    [DllImport("userenv.dll", SetLastError = true)] static extern bool CreateEnvironmentBlock(out IntPtr env, IntPtr token, bool inherit);
    [DllImport("userenv.dll")] static extern bool DestroyEnvironmentBlock(IntPtr env);

    [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool CreateProcessAsUser(IntPtr token,
        string? app, string? cmd,
        IntPtr procAttr, IntPtr threadAttr, bool inherit,
        uint flags, IntPtr env, string? cwd,
        ref STARTUPINFO si, out PROCESS_INFORMATION pi);

    [DllImport("kernel32.dll")] static extern uint WaitForSingleObject(IntPtr h, uint ms);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool TerminateProcess(IntPtr hProcess, uint exitCode);

    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool CreatePipe(out IntPtr hReadPipe, out IntPtr hWritePipe, ref SECURITY_ATTRIBUTES lpPipeAttributes, uint nSize);

    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool SetHandleInformation(IntPtr hObject, uint dwMask, uint dwFlags);

    const uint HANDLE_FLAG_INHERIT = 1;
    const uint STARTF_USESTDHANDLES = 0x00000100;
    const uint CREATE_UNICODE_ENVIRONMENT = 0x00000400;
    const uint CREATE_NO_WINDOW = 0x08000000;

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct STARTUPINFO
    {
        public int cb;
        public string? lpReserved, lpDesktop, lpTitle;
        public uint dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars;
        public uint dwFillAttribute, dwFlags;
        public ushort wShowWindow, cbReserved2;
        public IntPtr lpReserved2, hStdInput, hStdOutput, hStdError;
    }

    [StructLayout(LayoutKind.Sequential)]
    struct PROCESS_INFORMATION { public IntPtr hProcess, hThread; public uint ProcessId, ThreadId; }

    [StructLayout(LayoutKind.Sequential)]
    struct SECURITY_ATTRIBUTES { public int nLength; public IntPtr lpSecurityDescriptor; public bool bInheritHandle; }

    // ── ffmpeg lifecycle ────────────────────────────────────────────────────────

    IntPtr _ffmpegProcess = IntPtr.Zero;
    IntPtr _ffmpegThread  = IntPtr.Zero;
    IntPtr _stdinWrite    = IntPtr.Zero;   // our end — write "q\n" here to ask ffmpeg to stop
    FileStream? _stdoutReadStream;
    CancellationTokenSource? _pumpCts;
    Task? _pumpTask;

    // Bumped once per StartStream call; each PumpToPort run captures its own value and
    // re-checks it (under _portLock) immediately before every port.Write(). Exists
    // because _pumpTask.Wait(2000) below silently ignores whether the wait actually
    // succeeded — if a pump task is slow to notice its ffmpeg died (or is blocked on a
    // pipe Read a disposed stream hasn't actually unblocked yet), StopStreamInternal
    // proceeds anyway once the 2s timeout elapses, and the caller (StartStream) then
    // spawns a brand-new ffmpeg + pump task while the OLD one can still be alive.
    // Confirmed for real (2026-09-10): a quick browser retry (old stream stopped,
    // new one started ~3s later — well inside the range this can happen) triggered
    // exactly that overlap and wedged the ESP32's entire portal, not just video —
    // two pump tasks each independently writing to the one shared SerialPort
    // interleaves bytes on the wire, and handleScreenVideoStream() on the ESP32 side
    // has no way to recover from that. The generation check makes a stale task's
    // writes a silent no-op instead of a live hazard, regardless of how the timing
    // hazard above happens to resolve — it doesn't require fixing the timeout itself.
    // Video encode long-edge cap (pixels) — see the -vf scale in StartStream.
    const int MaxLongEdge = 1920;

    // Max sustained rate pushed into the S3's video CDC port. The Arduino core receives CDC bytes through
    // a 1-byte-item FreeRTOS queue: once that queue is full, every dequeue wakes the blocked USB task on the
    // other core (~26 us/byte ping-pong => ~35 KB/s drain) and after 10 ms of being full it DROPS bytes,
    // corrupting the fMP4 (measured 2026-11-22). Pacing below the S3's drain rate keeps the queue near-empty
    // so neither happens. Tune by watching /status videoRxOverflow stay at 0.
    const int MaxBytesPerSecond = 150_000;

    long _generation = 0;

    public bool IsStreaming => _ffmpegProcess != IntPtr.Zero;

    /// <summary>Looks up the requested monitor's bounds from the same monitors-cache.json
    /// SerialCommandWorker's GetMonitorsJson() already maintains (populated the first time
    /// the portal's Screens tab loads, long before any START_STREAM arrives) — reuses that
    /// single source of truth for monitor enumeration rather than re-implementing it.</summary>
    static (int x, int y, int w, int h)? LookupMonitorBounds(int monitor)
    {
        var cacheFile = Path.Combine(AppContext.BaseDirectory, "monitors-cache.json");
        if (!File.Exists(cacheFile)) return null;
        try
        {
            using var doc = System.Text.Json.JsonDocument.Parse(File.ReadAllText(cacheFile));
            foreach (var el in doc.RootElement.EnumerateArray())
            {
                if (el.GetProperty("i").GetInt32() != monitor) continue;
                return (el.GetProperty("x").GetInt32(), el.GetProperty("y").GetInt32(),
                        el.GetProperty("w").GetInt32(), el.GetProperty("h").GetInt32());
            }
        }
        catch (Exception) { /* fall through to null — caller reports a clean error */ }
        return null;
    }

    public string StartStream(int monitor, string rate)
    {
        lock (_portLock)
        {
            if (_port is not { IsOpen: true })
                return "ERR:video port not open";

            StopStreamInternal(); // covers a reconnect racing the previous stream's teardown

            var bounds = LookupMonitorBounds(monitor);
            if (bounds == null)
                return "ERR:unknown monitor";
            var (x, y, w, h) = bounds.Value;

            // Path to ffmpeg.exe — override with "FfmpegPath" in appsettings.json (defaults to the usual C:\ffmpeg\bin location).
            string ffmpegExe = config["FfmpegPath"] ?? @"C:\ffmpeg\bin\ffmpeg.exe";
            var logPath = Path.Combine(AppContext.BaseDirectory, "ffmpeg-video.log");

            // GOP is a generous ceiling (~3 real minutes of frames), not a schedule —
            // NVENC does its own scene-change detection and inserts a real keyframe
            // when content actually changes enough to warrant one; -strict_gop 0 makes
            // sure that adaptive behavior isn't disabled. This -g value only fires if
            // NOTHING changes for minutes straight, purely as a defensive resync, not
            // the normal delivery mechanism — a fixed small -g (the previous approach)
            // defeated the entire point of using H.264 for mostly-static content by
            // forcing a full expensive frame on a timer regardless of whether anything
            // changed. Every new viewing session already gets its own free keyframe
            // at frame 0 (a fresh ffmpeg process has no prior frame to diff against),
            // so this ceiling isn't needed for "new viewer" purposes either.
            double rateNum = double.TryParse(rate, System.Globalization.CultureInfo.InvariantCulture, out var r) ? r : 1.0;
            int gopCeiling = Math.Max(10, (int)Math.Round(rateNum * 180));
            string encoderArgs = config["EncoderArgs"]
                ?? "-c:v h264_nvenc -pix_fmt yuv420p -profile:v main -g {gop} -strict_gop 0 -rc constqp -cq 28 -preset p4 -bf 0";

            var args = $"-hide_banner -loglevel warning " +
                       $"-f gdigrab -framerate {rate} -offset_x {x} -offset_y {y} -video_size {w}x{h} -i desktop " +
                       // Cap the long edge: a 4K / 2160x3840 monitor's first (key)frame was ~414 KB, which this
                       // link can't deliver quickly and a phone doesn't need. Never upscales; -2 keeps even dims.
                       $"-vf \"scale='if(gt(iw,ih),min({MaxLongEdge},iw),-2)':'if(gt(iw,ih),-2,min({MaxLongEdge},ih))'\" " +
                       // Encoder arguments. Default = NVIDIA NVENC. No NVIDIA GPU? Set "EncoderArgs" in appsettings.json
                       // (use {gop} where the keyframe ceiling goes), e.g. software x264:
                       //   "-c:v libx264 -preset ultrafast -tune zerolatency -pix_fmt yuv420p -profile:v main -g {gop} -bf 0 -crf 28"
                       // Needs: H.264, no B-frames, yuv420p, and a keyframe-only-when-needed GOP.
                       encoderArgs.Replace("{gop}", gopCeiling.ToString()) + " " +
                       // flush_packets: without it, the mp4 muxer buffers internally and
                       // may not write anything to a pipe consumer for a long time (found
                       // empirically — writing to a real file worked instantly at the same
                       // settings, writing to pipe:1 sat with zero bytes read for 15s+).
                       $"-flush_packets 1 " +
                       // frag_every_frame, not frag_keyframe+frag_duration: verified by
                       // capturing a real 12s/24-frame session and inspecting the raw
                       // bytes — with frag_keyframe (fragments close at each keyframe)
                       // plus -frag_duration 1000000 (meant to *also* force a close every
                       // 1s independent of keyframes), the whole 12s only ever produced
                       // ONE moof/mdat pair, whose declared mdat size (351541 bytes)
                       // exceeded the entire captured file — frag_duration never actually
                       // triggered a flush in this pipe. With a multi-minute gopCeiling
                       // (see above) that meant nothing became decodable/playable until
                       // either a real keyframe or stream teardown, so nothing could ever
                       // render in a browser during a normal viewing session — the root
                       // cause of the pipeline never being confirmed working end-to-end.
                       // frag_every_frame closes a fragment on literally every frame,
                       // independent of GOP/keyframe policy entirely (that's still
                       // controlled purely by -g/-strict_gop above) — at 1-2fps the extra
                       // moof overhead per frame is a few dozen bytes, irrelevant next to
                       // getting a MediaSource-appendable segment out every frame.
                       $"-movflags frag_every_frame+empty_moov+default_base_moof -f mp4 pipe:1";

            long myGen = ++_generation;
            DebugLog($"StartStream: monitor={monitor} rate={rate} bounds={x},{y},{w}x{h} gopCeiling={gopCeiling} gen={myGen}");
            try
            {
                SpawnFfmpeg(ffmpegExe, args, logPath, myGen);
            }
            catch (Exception ex)
            {
                DebugLog($"StartStream: SpawnFfmpeg threw: {ex}");
                logger.LogError(ex, "Failed to spawn ffmpeg");
                return "ERR:spawn failed";
            }

            DebugLog($"StartStream: spawn returned OK, _ffmpegProcess={_ffmpegProcess}, pumpTask={_pumpTask}");
            logger.LogInformation("Started video stream: monitor={Monitor} rate={Rate} bounds={X},{Y},{W}x{H}", monitor, rate, x, y, w, h);
            return "OK";
        }
    }

    public void StopStream()
    {
        lock (_portLock) { StopStreamInternal(); }
    }

    // Caller must hold _portLock.
    void StopStreamInternal()
    {
        if (_ffmpegProcess == IntPtr.Zero) return;
        DebugLog("StopStreamInternal: tearing down");

        try
        {
            // Live capture: nothing to finalize (frag_every_frame already emitted every fragment), so don't ask
            // ffmpeg to quit politely and wait — that cost ~2 s per stop, during which the S3 sat blocked on our
            // STOP_STREAM acknowledgement (its 3 s timeout then let the late ack be misread as the NEXT command's
            // reply: 503s / connection resets / "tap refresh a few times", 2026-11-22). Kill it now.
            TerminateProcess(_ffmpegProcess, 1);
            uint waitResult = WaitForSingleObject(_ffmpegProcess, 1000);
            DebugLog($"StopStreamInternal: terminated, WaitForSingleObject result={waitResult}");
        }
        finally
        {
            _pumpCts?.Cancel();
            // The pump is usually blocked in port.Write (the S3 stops draining the video port as soon as the
            // viewer goes away) — purging the TX buffer aborts that write so it exits now, not after WriteTimeout.
            try { _port?.DiscardOutBuffer(); } catch (Exception) { }
            try { _pumpTask?.Wait(1500); } catch (Exception) { /* pump task's own cleanup handles it */ }
            _stdoutReadStream?.Dispose();
            _stdoutReadStream = null;
            if (_stdinWrite != IntPtr.Zero) { CloseHandle(_stdinWrite); _stdinWrite = IntPtr.Zero; }
            CloseHandle(_ffmpegProcess);
            CloseHandle(_ffmpegThread);
            _ffmpegProcess = IntPtr.Zero;
            _ffmpegThread  = IntPtr.Zero;
            _pumpCts = null;
            _pumpTask = null;
            logger.LogInformation("Video stream stopped");
        }
    }

    // Caller must hold _portLock. Leaves _ffmpegProcess/_stdinWrite/_stdoutReadStream
    // populated and the pump task running on success; throws on failure (caller logs).
    void SpawnFfmpeg(string exe, string args, string logPath, long myGen)
    {
        uint session = WTSGetActiveConsoleSessionId();
        if (!WTSQueryUserToken(session, out IntPtr hToken))
            throw new Win32Exception(Marshal.GetLastWin32Error(), "WTSQueryUserToken failed");

        try
        {
            CreateEnvironmentBlock(out IntPtr pEnv, hToken, false);
            try
            {
                var sa = new SECURITY_ATTRIBUTES { nLength = Marshal.SizeOf<SECURITY_ATTRIBUTES>(), bInheritHandle = true };

                // stdout: ffmpeg writes video bytes here; we keep the read end.
                // 1MB buffer, not the OS default (often just 4KB) — ffmpeg's mp4 muxer can
                // write a burst well beyond a tiny default before our pump task gets a
                // chance to drain it (COM14 itself is far slower than the pipe), and once
                // ffmpeg blocks on a full pipe it stops producing anything at all.
                if (!CreatePipe(out IntPtr stdoutRead, out IntPtr stdoutWrite, ref sa, 1024 * 1024))
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "CreatePipe (stdout) failed");
                SetHandleInformation(stdoutRead, HANDLE_FLAG_INHERIT, 0); // our end must NOT be inherited by ffmpeg

                // stdin: only used to send "q\n" for graceful shutdown; we keep the write end.
                if (!CreatePipe(out IntPtr stdinRead, out IntPtr stdinWrite, ref sa, 0))
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "CreatePipe (stdin) failed");
                SetHandleInformation(stdinWrite, HANDLE_FLAG_INHERIT, 0);

                // stderr: a plain log file, not a pipe — avoids needing a second pump
                // thread, and avoids ffmpeg blocking if an undrained stderr pipe fills.
                var stderrHandle = CreateFileForChildStderr(logPath);

                var si = new STARTUPINFO
                {
                    cb = Marshal.SizeOf<STARTUPINFO>(),
                    lpDesktop = "winsta0\\default",
                    dwFlags = STARTF_USESTDHANDLES,
                    hStdInput = stdinRead,
                    hStdOutput = stdoutWrite,
                    hStdError = stderrHandle,
                };
                var cmd = $"\"{exe}\" {args}";

                DebugLog($"SpawnFfmpeg: cmd={cmd}");
                bool ok = CreateProcessAsUser(hToken, null, cmd,
                    IntPtr.Zero, IntPtr.Zero, /*inherit*/ true,
                    CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW, pEnv,
                    Path.GetDirectoryName(exe), ref si, out var pi);
                DebugLog($"SpawnFfmpeg: CreateProcessAsUser ok={ok} pid={pi.ProcessId} lastError={(ok ? 0 : Marshal.GetLastWin32Error())}");

                // Child's copies of the handles it inherited are no longer needed on our side.
                CloseHandle(stdoutWrite);
                CloseHandle(stdinRead);
                CloseHandle(stderrHandle);

                if (!ok)
                {
                    CloseHandle(stdoutRead);
                    CloseHandle(stdinWrite);
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "CreateProcessAsUser failed");
                }

                _ffmpegProcess = pi.hProcess;
                _ffmpegThread  = pi.hThread;
                _stdinWrite    = stdinWrite;
                _stdoutReadStream = new FileStream(
                    new Microsoft.Win32.SafeHandles.SafeFileHandle(stdoutRead, ownsHandle: true), FileAccess.Read);

                _pumpCts = new CancellationTokenSource();
                DebugLog($"SpawnFfmpeg: starting pump task gen={myGen}");
                _pumpTask = Task.Run(() => PumpToPort(_stdoutReadStream, _pumpCts.Token, myGen));
            }
            finally { DestroyEnvironmentBlock(pEnv); }
        }
        finally { CloseHandle(hToken); }
    }

    static IntPtr CreateFileForChildStderr(string path)
    {
        var sa = new SECURITY_ATTRIBUTES { nLength = Marshal.SizeOf<SECURITY_ATTRIBUTES>(), bInheritHandle = true };
        IntPtr h = CreateFileW(path, 0x40000000 /*GENERIC_WRITE*/, 0x00000001 /*FILE_SHARE_READ*/,
            ref sa, 4 /*CREATE_ALWAYS*/, 0x80 /*FILE_ATTRIBUTE_NORMAL*/, IntPtr.Zero);
        if (h == new IntPtr(-1))
            throw new Win32Exception(Marshal.GetLastWin32Error(), "CreateFile (stderr log) failed");
        return h;
    }

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern IntPtr CreateFileW(string filename, uint access, uint share,
        ref SECURITY_ATTRIBUTES sa, uint creationDisposition, uint flags, IntPtr template);

    // Reads ffmpeg's stdout pipe and forwards every chunk straight to the open CDC
    // port, using the exact bounded-write discipline established for the phone-facing
    // relay (on-erator.ino's SCREEN_RELAY_DEADLINE_MS) — a write that can't complete
    // quickly here would otherwise back up the pipe and eventually stall ffmpeg itself.
    // Takes _portLock briefly to confirm this pump is still the current generation and fetch the port. Uses
    // TryEnter + the cancellation token instead of a plain lock: StopStreamInternal holds _portLock while it
    // WAITS for this pump to exit, so a blocking lock() here made the two wait on each other until the wait
    // timed out (every stop cost 1.5-2 s, during which the S3 was stuck waiting for our STOP ack).
    bool TryGuard(long myGen, CancellationToken ct, out SerialPort? port)
    {
        port = null;
        while (!ct.IsCancellationRequested)
        {
            if (!Monitor.TryEnter(_portLock, 25)) continue;
            try
            {
                if (myGen != _generation) return false;
                port = _port;
                return true;
            }
            finally { Monitor.Exit(_portLock); }
        }
        return false;
    }

    void PumpToPort(FileStream stdout, CancellationToken ct, long myGen)
    {
        DebugLog($"PumpToPort: task started, entering read loop gen={myGen}");
        var buf = new byte[8192];
        int totalBytes = 0;
        double nextSendMs = 0;
        var paceClock = System.Diagnostics.Stopwatch.StartNew();
        try
        {
            while (!ct.IsCancellationRequested)
            {
                int n = stdout.Read(buf, 0, buf.Length);
                if (n <= 0) { DebugLog($"PumpToPort: read returned {n}, exiting (total forwarded: {totalBytes}) gen={myGen}"); break; } // ffmpeg exited / pipe closed
                totalBytes += n;
                // Fetch the port AND confirm we're still the current generation under
                // the same lock, immediately before writing — see _generation's comment
                // for why this can't just rely on StopStreamInternal's cleanup having
                // already happened by the time we get here.
                if (!TryGuard(myGen, ct, out SerialPort? port)) { DebugLog($"PumpToPort: cancelled or stale generation (gen={myGen}, current={_generation}), discarding {n} bytes and exiting"); return; }
                if (port is not { IsOpen: true }) { DebugLog("PumpToPort: video port not open, exiting"); break; }
                // Paced write: small pieces on a schedule (see MaxBytesPerSecond).
                for (int off = 0; off < n; off += 2048)
                {
                    if (ct.IsCancellationRequested) break;
                    int len = Math.Min(2048, n - off);
                    if (!TryGuard(myGen, ct, out _)) { DebugLog($"PumpToPort: cancelled or stale generation mid-write, exiting gen={myGen}"); return; }
                    port.Write(buf, off, len);
                    // Next piece may go out once this one's "time slot" has elapsed. Anchoring to max(now, ...)
                    // means an idle gap (sparse P-frames, ffmpeg start-up) never builds up credit for a burst.
                    double nowMs = paceClock.Elapsed.TotalMilliseconds;
                    nextSendMs = Math.Max(nextSendMs, nowMs) + len * 1000.0 / MaxBytesPerSecond;
                    double wait = nextSendMs - paceClock.Elapsed.TotalMilliseconds;
                    if (wait > 1) Thread.Sleep((int)Math.Min(wait, 50));
                }
                if (totalBytes == n) DebugLog($"PumpToPort: forwarded first chunk, {n} bytes gen={myGen}");
            }
        }
        catch (Exception ex) when (!ct.IsCancellationRequested)
        {
            DebugLog($"PumpToPort: exception after {totalBytes} bytes gen={myGen}: {ex}");
            // Only tear down if we're still the active generation — otherwise a newer
            // StartStream already owns cleanup, and re-entering StopStreamInternal here
            // would either deadlock against it (both wanting _portLock) or, worse, tear
            // down the NEW stream's freshly-spawned ffmpeg instead of this dead one's.
            lock (_portLock)
            {
                if (myGen != _generation) { DebugLog($"PumpToPort: stale generation on exception path, skipping teardown gen={myGen}"); return; }
            }
            // A write failure here (e.g. the ESP32 reset mid-stream, so no STOP_STREAM
            // can ever arrive) must still tear ffmpeg down — otherwise a dead ESP32
            // leaves ffmpeg (and a GPU encoder session) running forever for no one.
            logger.LogWarning(ex, "Video pump failed, stopping stream");
            lock (_portLock) { StopStreamInternal(); }
        }
        DebugLog($"PumpToPort: task exiting, total forwarded: {totalBytes} gen={myGen}");
    }
}
