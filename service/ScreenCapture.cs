// ScreenCapture.cs is no longer used by the SYSTEM service directly.
// Screen capture is delegated to ScreenCaptureHelper.exe which runs as the
// logged-in user (via CreateProcessAsUser) so GDI/CopyFromScreen works normally.
//
// This file is kept as a placeholder so the project compiles cleanly.

namespace OnEratorService;

public static class ScreenCapture { }
