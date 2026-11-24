// ScreenCaptureHelper.exe — runs as the logged-in user (spawned by the SYSTEM
// service via CreateProcessAsUser) so GDI screen capture works normally.
//
// Usage:
//   list                             -> write monitors-cache.json, print MONITORS:[...]
//   capture <monIdx> <quality>       -> write capture-output.jpg + capture-meta.txt
//   mouse <monIdx> <x> <y> <action> -> move cursor + send mouse input
//   idle                             -> write idle-output.txt = ms since the last keyboard/mouse input in THIS (the
//                                       interactive) session. The service can't measure this itself: GetLastInputInfo
//                                       is per-session and a service lives in Session 0, which never sees user input.
//
// Keyboard input used to live here too (key/type modes via SendInput), but it's
// gone now that the ESP32-S3 types directly via native USB HID — see on-erator.ino.

using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
using System.Windows.Forms;

namespace ScreenCaptureHelper;

class Program
{
    // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = -4
    // Makes Screen.AllScreens return physical pixel bounds on every monitor,
    // and CopyFromScreen capture physical pixels — required for mixed-DPI setups.
    [DllImport("user32.dll")] static extern IntPtr SetProcessDpiAwarenessContext(IntPtr ctx);

    [StructLayout(LayoutKind.Sequential)]
    struct LASTINPUTINFO { public uint cbSize; public uint dwTime; }
    [DllImport("user32.dll")] static extern bool GetLastInputInfo(ref LASTINPUTINFO plii);

    static int Main(string[] args)
    {
        SetProcessDpiAwarenessContext(new IntPtr(-4));

        var baseDir = AppContext.BaseDirectory;

        // ── Idle time (interactive session) ───────────────────────────────────
        if (args.Length >= 1 && args[0] == "idle")
        {
            var outPath = Path.Combine(baseDir, "idle-output.txt");
            var lii = new LASTINPUTINFO { cbSize = (uint)Marshal.SizeOf<LASTINPUTINFO>() };
            if (!GetLastInputInfo(ref lii)) { File.WriteAllText(outPath, "ERR"); return 1; }
            long idleMs = unchecked((uint)Environment.TickCount - lii.dwTime);
            File.WriteAllText(outPath, idleMs.ToString());
            return 0;
        }

        // ── List monitors ─────────────────────────────────────────────────────
        if (args.Length == 0 || args[0] == "list")
        {
            var screens = Screen.AllScreens
                .OrderBy(s => s.Bounds.X).ThenBy(s => s.Bounds.Y).ToList();
            var items = screens.Select((s, i) =>
                $"{{\"i\":{i},\"x\":{s.Bounds.X},\"y\":{s.Bounds.Y}," +
                $"\"w\":{s.Bounds.Width},\"h\":{s.Bounds.Height}," +
                $"\"p\":{(s.Primary ? "true" : "false")}}}");
            var json = $"[{string.Join(",", items)}]";

            File.WriteAllText(Path.Combine(baseDir, "monitors-cache.json"), json);
            Console.WriteLine($"MONITORS:{json}");
            return 0;
        }

        // ── Capture screenshot ────────────────────────────────────────────────
        if (args.Length >= 2 && args[0] == "capture")
        {
            int monitorIndex = int.Parse(args[1]);
            int quality      = args.Length >= 3 ? int.Parse(args[2]) : 35;
            const int MaxWidth = 640;

            var screens = Screen.AllScreens
                .OrderBy(s => s.Bounds.X).ThenBy(s => s.Bounds.Y).ToList();
            var screen = monitorIndex < screens.Count ? screens[monitorIndex] : screens[0];
            var bounds = screen.Bounds;

            float scale = Math.Min(1f, (float)MaxWidth / bounds.Width);
            int   w     = (int)(bounds.Width  * scale);
            int   h     = (int)(bounds.Height * scale);

            using var src = new Bitmap(bounds.Width, bounds.Height);
            using (var gs = Graphics.FromImage(src))
                gs.CopyFromScreen(bounds.Location, Point.Empty, bounds.Size);

            using var bmp = new Bitmap(w, h);
            using (var g  = Graphics.FromImage(bmp))
            {
                g.DrawImage(src, 0, 0, w, h);
                PaintCursor(g, bounds, scale);
            }

            var encoder   = ImageCodecInfo.GetImageEncoders().First(c => c.FormatID == ImageFormat.Jpeg.Guid);
            var encParams = new EncoderParameters(1);
            encParams.Param[0] = new EncoderParameter(Encoder.Quality, (long)quality);

            bmp.Save(Path.Combine(baseDir, "capture-output.jpg"), encoder, encParams);
            File.WriteAllText(Path.Combine(baseDir, "capture-meta.txt"), $"{bounds.Width} {bounds.Height}");
            Console.WriteLine($"DIM:{bounds.Width} {bounds.Height}");
            return 0;
        }

        // ── Mouse input ───────────────────────────────────────────────────────
        if (args.Length >= 5 && args[0] == "mouse")
        {
            int    monitorIndex = int.Parse(args[1]);
            int    monX         = int.Parse(args[2]);
            int    monY         = int.Parse(args[3]);
            string action       = args[4];
            MouseInput(monitorIndex, monX, monY, action);
            return 0;
        }

        Console.Error.WriteLine("Usage: ScreenCaptureHelper list | capture <monitorIndex> <quality> | mouse <monitorIndex> <x> <y> <action>");
        return 1;
    }

    // ── Mouse input ───────────────────────────────────────────────────────────

    [DllImport("user32.dll")] static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll", SetLastError = true)] static extern uint SendInput(uint n, INPUT[] inputs, int cbSize);

    delegate bool MonitorEnumProc(IntPtr hMon, IntPtr hdcMon, ref RECT lprc, IntPtr lp);
    [DllImport("user32.dll")] static extern bool EnumDisplayMonitors(
        IntPtr hdc, IntPtr clip, MonitorEnumProc proc, IntPtr data);

    [StructLayout(LayoutKind.Sequential)]
    struct RECT { public int L, T, R, B; }

    // Size=40 matches sizeof(INPUT) on 64-bit Windows (4 type + 4 pad + 28 MOUSEINPUT + 4 pad).
    [StructLayout(LayoutKind.Explicit, Size = 40)]
    struct INPUT
    {
        [FieldOffset(0)]  public uint   type;
        [FieldOffset(8)]  public int    dx;
        [FieldOffset(12)] public int    dy;
        [FieldOffset(16)] public uint   mouseData;
        [FieldOffset(20)] public uint   mouseFlags;
        [FieldOffset(24)] public uint   mouseTime;
        [FieldOffset(32)] public IntPtr mouseExtra;
    }

    const uint INPUT_MOUSE           = 0;
    const uint MOUSEEVENTF_LEFTDOWN  = 0x0002;
    const uint MOUSEEVENTF_LEFTUP    = 0x0004;
    const uint MOUSEEVENTF_RIGHTDOWN = 0x0008;
    const uint MOUSEEVENTF_RIGHTUP   = 0x0010;
    const uint MOUSEEVENTF_WHEEL     = 0x0800;
    const int  WHEEL_DELTA           = 120;

    static void MouseInput(int monitorIndex, int monX, int monY, string action)
    {
        // Running as the interactive user — no DPI context switching needed;
        // SetProcessDpiAwarenessContext(-4) at startup already makes physical
        // coordinates match what ScreenCaptureHelper captured.
        var rects = new List<System.Drawing.Rectangle>();
        EnumDisplayMonitors(IntPtr.Zero, IntPtr.Zero,
            (hMon, hdcMon, ref rc, lp) =>
            {
                rects.Add(new System.Drawing.Rectangle(rc.L, rc.T, rc.R - rc.L, rc.B - rc.T));
                return true;
            }, IntPtr.Zero);
        rects.Sort((a, b) => a.X != b.X ? a.X.CompareTo(b.X) : a.Y.CompareTo(b.Y));
        var bounds = monitorIndex < rects.Count ? rects[monitorIndex]
                   : rects.Count > 0            ? rects[0] : default;

        SetCursorPos(bounds.X + monX, bounds.Y + monY);

        if (action == "move") return;

        Thread.Sleep(30); // let cursor settle

        if (action == "scrollup" || action == "scrolldown")
        {
            uint delta = action == "scrollup"
                ? (uint)WHEEL_DELTA
                : unchecked((uint)-WHEEL_DELTA);
            var scroll = new INPUT[]
            {
                new() { type = INPUT_MOUSE, mouseFlags = MOUSEEVENTF_WHEEL, mouseData = delta },
            };
            SendInput(1, scroll, Marshal.SizeOf<INPUT>());
            return;
        }

        if (action == "dclick")
        {
            var dbl = new INPUT[]
            {
                new() { type = INPUT_MOUSE, mouseFlags = MOUSEEVENTF_LEFTDOWN },
                new() { type = INPUT_MOUSE, mouseFlags = MOUSEEVENTF_LEFTUP   },
                new() { type = INPUT_MOUSE, mouseFlags = MOUSEEVENTF_LEFTDOWN },
                new() { type = INPUT_MOUSE, mouseFlags = MOUSEEVENTF_LEFTUP   },
            };
            SendInput((uint)dbl.Length, dbl, Marshal.SizeOf<INPUT>());
            return;
        }

        (uint down, uint up) = action == "rclick"
            ? (MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP)
            : (MOUSEEVENTF_LEFTDOWN,  MOUSEEVENTF_LEFTUP);

        var inputs = new INPUT[]
        {
            new() { type = INPUT_MOUSE, mouseFlags = down },
            new() { type = INPUT_MOUSE, mouseFlags = up   },
        };
        SendInput((uint)inputs.Length, inputs, Marshal.SizeOf<INPUT>());
    }

    // ── Cursor painting ───────────────────────────────────────────────────────

    [StructLayout(LayoutKind.Sequential)]
    struct CURSORINFO { public int cbSize, flags; public IntPtr hCursor; public int x, y; }

    [DllImport("user32.dll")] static extern bool GetCursorInfo(ref CURSORINFO pci);
    [DllImport("user32.dll")] static extern bool DrawIconEx(IntPtr hdc, int x, int y,
        IntPtr hIcon, int cx, int cy, int step, IntPtr brush, int flags);

    static void PaintCursor(Graphics g, Rectangle monBounds, float scale)
    {
        var ci = new CURSORINFO { cbSize = Marshal.SizeOf<CURSORINFO>() };
        if (!GetCursorInfo(ref ci) || ci.flags != 1) return;
        if (!monBounds.Contains(ci.x, ci.y)) return;

        int dx = (int)((ci.x - monBounds.X) * scale);
        int dy = (int)((ci.y - monBounds.Y) * scale);
        int sz = (int)(32 * scale);

        var hdc = g.GetHdc();
        DrawIconEx(hdc, dx, dy, ci.hCursor, sz, sz, 0, IntPtr.Zero, 3);
        g.ReleaseHdc(hdc);
    }
}
