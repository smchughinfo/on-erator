using System.IO.Ports;

namespace OnEratorService;

/// <summary>Opens and holds the native USB-CDC "video" port, independent of
/// SerialCommandWorker's primary UART link — a VideoPort hiccup can never affect the
/// primary command loop (PING/power/keyboard/schedules) or vice versa. This worker's
/// only job is keeping the port open and handing it to VideoStreamCoordinator, which
/// does the actual ffmpeg spawn/pump/teardown work in response to START_STREAM/
/// STOP_STREAM commands arriving over the *primary* UART link (see
/// SerialCommandWorker's ScreenVideoCmd branches) — this port only ever carries the
/// resulting video bytes, no command parsing happens here.</summary>
public class VideoStreamWorker(ILogger<VideoStreamWorker> logger, VideoStreamCoordinator coordinator)
    : BackgroundService
{
    // ffmpeg is spawned via CreateProcessAsUser into the interactive session, not as a
    // true child process of this service — it has no OS-level tie to our lifetime.
    // Confirmed for real (2026-09-10): repeated redeploys during testing silently
    // piled up 9 orphaned ffmpeg.exe processes over ~10 minutes, which exhausted the
    // GPU's NVENC encoder session limit — the next spawn then hung waiting for a
    // session that would never free up, which in turn wedged the ESP32's *entire*
    // portal (not just video), since handleScreenVideoStream() blocks the main loop
    // for the life of a stream with no data ever arriving to trip its own stall
    // deadline. This service is the only thing on this machine that spawns ffmpeg for
    // gdigrab capture, so anything named ffmpeg.exe found running here is by
    // definition a leftover, never a real concurrent user.
    static void KillOrphanedFfmpeg(ILogger logger)
    {
        foreach (var proc in System.Diagnostics.Process.GetProcessesByName("ffmpeg"))
        {
            try
            {
                logger.LogWarning("Killing orphaned ffmpeg.exe (pid {Pid})", proc.Id);
                proc.Kill();
            }
            catch (Exception ex) { logger.LogWarning(ex, "Failed to kill orphaned ffmpeg pid {Pid}", proc.Id); }
        }
    }

    protected override async Task ExecuteAsync(CancellationToken stoppingToken)
    {
        // Covers a service restart (deploy, crash, manual Restart-Service) while a
        // stream was active. RunVideoPortAsync's own sweep below covers the other real
        // case this was missing: an ESP32 reflash/reconnect *mid*-service-lifetime,
        // which orphans whatever ffmpeg was running just as surely as a service
        // restart does, but re-enters RunVideoPortAsync rather than ExecuteAsync — a
        // sweep here alone would never catch that case.
        KillOrphanedFfmpeg(logger);

        while (!stoppingToken.IsCancellationRequested)
        {
            try
            {
                await RunVideoPortAsync(stoppingToken);
            }
            catch (Exception ex) when (!stoppingToken.IsCancellationRequested)
            {
                logger.LogWarning("VideoPort error ({Message}), retrying in 5s", ex.Message);
                await Task.Delay(5000, stoppingToken);
            }
        }
    }

    private async Task RunVideoPortAsync(CancellationToken stoppingToken)
    {
        // Re-entered every time the port needs reopening — including after an ESP32
        // reflash/USB replug mid-service-lifetime, not just on service startup (see
        // KillOrphanedFfmpeg's comment above ExecuteAsync). Whatever ffmpeg was
        // actively encoding for the *previous* port instance is now writing into a
        // port that's about to be replaced/reopened underneath it — sweep it before
        // reopening, same reasoning as the startup case.
        KillOrphanedFfmpeg(logger);

        var portName = coordinator.ResolvePortName();
        using var port = new SerialPort(portName, 921600, Parity.None, 8, StopBits.One)
        {
            WriteTimeout = 15000,
            // The ESP32 side (USBCDC::connected, on-erator.ino's VideoSerial) only
            // considers the link "connected" once BOTH DTR and RTS are asserted —
            // confirmed directly against the real device: usbCdcConnectCount stayed
            // at 0 with these left at .NET's default (false) despite the port opening
            // fine, then incremented immediately once these were set.
            DtrEnable = true,
            RtsEnable = true
        };

        port.Open();
        logger.LogInformation("VideoPort {Port} open", portName);
        coordinator.AttachPort(port);

        try
        {
            // Nothing to read on this port — it's video-bytes-out only. Just hold it
            // open and let VideoStreamCoordinator write to it from the ffmpeg pump
            // task; poll IsOpen so a physical disconnect is noticed and triggers the
            // outer retry loop instead of spinning silently on a dead handle.
            while (!stoppingToken.IsCancellationRequested && port.IsOpen)
            {
                await Task.Delay(1000, stoppingToken);
            }
        }
        finally
        {
            coordinator.DetachPort(); // also stops any in-progress stream — see DetachPort
        }
    }
}
