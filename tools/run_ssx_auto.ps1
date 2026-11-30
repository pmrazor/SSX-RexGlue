<#
.SYNOPSIS
  Launches the SSX recompiled game (ssx.exe), drives the title screen into a
  race with keyboard presses (--mnk_mode), optionally takes client-area
  screenshots, then closes it gracefully (WM_CLOSE, kill after 20 s) so the
  diagnostic trace gets written. Prints a run summary and reports whether a
  NEW ssx_crash.txt appeared next to the exe.

  Keybinds (rexglue-sdk src/input/mnk/mnk_input_driver.cpp):
    START = X or Return          -> sends Return (scan 0x1C)
    A     = Semicolon or Space   -> sends Space  (scan 0x39)

  The game window (class SDL_app) must be able to take foreground focus.
  If another app holds focus with "foreground lock" enabled, key presses will
  not reach the game and the script prints a WARNING. Keep the desktop idle
  while it runs.

.PARAMETER Exe
  Path to ssx.exe. Default: out/build/win-amd64-release/ssx.exe under the repo root.

.PARAMETER GameRoot
  Game data folder passed as --game_data_root. Default: <repo>/game.

.PARAMETER OutDir
  Folder for screenshots. Default: $env:TEMP\ssx_run\<yyyyMMdd_HHmmss>.

.PARAMETER ExtraArgs
  Extra command-line flags appended after the base args, so they override them.

.PARAMETER Seconds
  Length of the driven session in seconds (default 240).

.PARAMETER ScreenshotEvery
  Seconds between client-area screenshots (default 30; 0 = none).

.PARAMETER MenuSeconds
  If > 0, after this many seconds only "A" is pressed, never START
  (START pauses the race). Default 0 = alternate START and A.

.EXAMPLE
  # xenos reference run, 4 minutes, screenshot every 30 s
  powershell -NoProfile -ExecutionPolicy Bypass -File tools\run_ssx_auto.ps1

.EXAMPLE
  # native renderer run, 60 s, screenshot every 15 s
  powershell -NoProfile -ExecutionPolicy Bypass -File tools\run_ssx_auto.ps1 -Seconds 60 -ScreenshotEvery 15 -ExtraArgs "--ssx_renderer=native"

.EXAMPLE
  # D3D trace run with a custom exe
  powershell -NoProfile -ExecutionPolicy Bypass -File tools\run_ssx_auto.ps1 -Exe D:\builds\ssx.exe -ExtraArgs "--ssx_d3d_trace=true" -Seconds 240
#>
param(
    [string]$Exe = (Join-Path (Split-Path -Parent $PSScriptRoot) "out\build\win-amd64-release\ssx.exe"),
    [string]$GameRoot = (Join-Path (Split-Path -Parent $PSScriptRoot) "game"),
    [string]$OutDir = (Join-Path $env:TEMP ("ssx_run\" + (Get-Date -Format "yyyyMMdd_HHmmss"))),
    [string]$ExtraArgs = "",
    [int]$Seconds = 240,
    [int]$ScreenshotEvery = 30,
    [int]$MenuSeconds = 0
)

$ErrorActionPreference = "Stop"

if (-not [Environment]::Is64BitProcess) {
    throw "Use 64-bit Windows PowerShell (C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe)."
}

if (-not (Test-Path -LiteralPath $Exe -PathType Leaf)) {
    throw "ssx.exe not found: $Exe (build it, or pass -Exe)."
}
$ExePath   = (Resolve-Path -LiteralPath $Exe).Path
$GameRoot  = (Resolve-Path -LiteralPath $GameRoot -ErrorAction SilentlyContinue).Path
if (-not $GameRoot) { throw "Game folder not found: $GameRoot (pass -GameRoot)." }
$ExeDir    = Split-Path -Parent $ExePath
$CrashFile = Join-Path $ExeDir "ssx_crash.txt"

Add-Type -AssemblyName System.Drawing

if (-not ("SsxAuto.Native" -as [type])) {
    Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

namespace SsxAuto {
    [StructLayout(LayoutKind.Sequential)]
    public struct RECT { public int Left, Top, Right, Bottom; }

    [StructLayout(LayoutKind.Sequential)]
    public struct POINT { public int X, Y; }

    [StructLayout(LayoutKind.Sequential)]
    public struct KEYBDINPUT {
        public ushort wVk; public ushort wScan; public uint dwFlags;
        public uint time; public IntPtr dwExtraInfo;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct MOUSEINPUT {
        public int dx; public int dy; public uint mouseData; public uint dwFlags;
        public uint time; public IntPtr dwExtraInfo;
    }

    // x64 layout: type at 0, union at 8, total 40 bytes (sizeof(INPUT) on x64).
    [StructLayout(LayoutKind.Explicit, Size = 40)]
    public struct INPUT {
        [FieldOffset(0)] public uint type;
        [FieldOffset(8)] public KEYBDINPUT ki;
        [FieldOffset(8)] public MOUSEINPUT mi;
    }

    public static class Native {
        public const uint INPUT_KEYBOARD = 1;
        public const uint KEYEVENTF_KEYUP = 0x0002;
        public const uint KEYEVENTF_SCANCODE = 0x0008;
        public const uint WM_CLOSE = 0x0010;
        public const int SW_RESTORE = 9;

        [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
        [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
        [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr hWnd);
        [DllImport("user32.dll")] public static extern bool BringWindowToTop(IntPtr hWnd);
        [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr hWnd, int nCmdShow);
        [DllImport("user32.dll")] public static extern bool IsIconic(IntPtr hWnd);
        public delegate bool EnumWindowsProc(IntPtr hWnd, IntPtr lParam);
        [DllImport("user32.dll")] public static extern bool EnumWindows(EnumWindowsProc lpEnumFunc, IntPtr lParam);
        [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr hWnd);
        [DllImport("user32.dll", CharSet = CharSet.Auto)] public static extern int GetClassName(IntPtr hWnd, StringBuilder lpClassName, int nMaxCount);
        [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hWnd, IntPtr lpdwProcessId);
        [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint lpdwProcessId);
        [DllImport("user32.dll")] public static extern bool AttachThreadInput(uint idAttach, uint idAttachTo, bool fAttach);
        [DllImport("user32.dll")] public static extern void keybd_event(byte bVk, byte bScan, uint dwFlags, IntPtr dwExtraInfo);
        [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr hWnd, out RECT rect);
        [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr hWnd, ref POINT pt);
        [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr hWnd, uint msg, IntPtr wParam, IntPtr lParam);
        [DllImport("user32.dll", SetLastError = true)] public static extern uint SendInput(uint nInputs, INPUT[] pInputs, int cbSize);
        [DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();

        // Finds the visible top-level SDL window (class "SDL_app") owned by pid.
        public static IntPtr FindSdlWindow(uint pid) {
            IntPtr found = IntPtr.Zero;
            EnumWindows((h, l) => {
                uint winPid = 0;
                GetWindowThreadProcessId(h, out winPid);
                if (winPid == pid && IsWindowVisible(h)) {
                    StringBuilder cls = new StringBuilder(64);
                    GetClassName(h, cls, cls.Capacity);
                    if (cls.ToString() == "SDL_app") {
                        found = h;
                        return false;
                    }
                }
                return true;
            }, IntPtr.Zero);
            return found;
        }

        // Brings target to the foreground. Uses AttachThreadInput + an Alt tap
        // so SetForegroundWindow is allowed for a background process.
        public static bool Focus(IntPtr target) {
            if (IsIconic(target)) ShowWindow(target, SW_RESTORE);
            if (GetForegroundWindow() == target) return true;
            IntPtr fg = GetForegroundWindow();
            uint fgThread = GetWindowThreadProcessId(fg, IntPtr.Zero);
            uint myThread = GetCurrentThreadId();
            bool attached = false;
            if (fgThread != 0 && fgThread != myThread)
                attached = AttachThreadInput(myThread, fgThread, true);
            keybd_event(0x12, 0, 0, IntPtr.Zero);               // Alt down
            keybd_event(0x12, 0, KEYEVENTF_KEYUP, IntPtr.Zero); // Alt up
            SetForegroundWindow(target);
            BringWindowToTop(target);
            if (attached) AttachThreadInput(myThread, fgThread, false);
            Thread.Sleep(50);
            return GetForegroundWindow() == target;
        }

        // Hardware-style key press via scan code: down, hold, up.
        public static void Key(ushort vk, ushort scan, int holdMs) {
            INPUT[] inp = new INPUT[1];
            inp[0].type = INPUT_KEYBOARD;
            inp[0].ki.wVk = vk;
            inp[0].ki.wScan = scan;
            inp[0].ki.dwFlags = KEYEVENTF_SCANCODE;
            SendInput(1, inp, Marshal.SizeOf(typeof(INPUT)));
            Thread.Sleep(holdMs);
            inp[0].ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP;
            SendInput(1, inp, Marshal.SizeOf(typeof(INPUT)));
        }
    }
}
"@
}

# Per-process DPI awareness: must precede GetClientRect/ClientToScreen/CopyFromScreen
# so coordinates are physical pixels on scaled monitors.
[void][SsxAuto.Native]::SetProcessDPIAware()

function Save-ClientShot {
    param([IntPtr]$Handle, [string]$Path)
    $rect = New-Object SsxAuto.RECT
    [void][SsxAuto.Native]::GetClientRect($Handle, [ref]$rect)
    $pt = New-Object SsxAuto.POINT
    [void][SsxAuto.Native]::ClientToScreen($Handle, [ref]$pt)
    $w = $rect.Right - $rect.Left
    $h = $rect.Bottom - $rect.Top
    if ($w -le 0 -or $h -le 0) { Write-Host "  screenshot skipped (client size ${w}x${h})"; return }
    $bmp = New-Object System.Drawing.Bitmap -ArgumentList $w, $h
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    try {
        $g.CopyFromScreen($pt.X, $pt.Y, 0, 0, (New-Object System.Drawing.Size -ArgumentList $w, $h))
        $bmp.Save($Path, [System.Drawing.Imaging.ImageFormat]::Png)
    } finally {
        $g.Dispose()
        $bmp.Dispose()
    }
}

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

# Keybind targets: START -> Return, A -> Space (see header).
$Presses = @(
    @{ Name = "START"; Vk = [uint16]0x0D; Scan = [uint16]0x1C },
    @{ Name = "A";     Vk = [uint16]0x20; Scan = [uint16]0x39 }
)

# ---- 1. Launch ----
# The game rejects duplicate flags (then ignores the whole command line), so a
# base flag that also appears in -ExtraArgs is dropped instead of repeated.
$baseArgs = @('--gpu_plugin=xenos', '--video_mode_refresh_rate=240', '--ssx_render_fps=0',
              '--fullscreen=false', '--window_width=1280', '--window_height=720', '--mnk_mode=true')
$argList = '--game_data_root="' + $GameRoot + '"'
foreach ($a in $baseArgs) {
    $name = $a.Split('=')[0]
    if (-not ($ExtraArgs -match ('(^|\s)' + [regex]::Escape($name) + '(=|\s|$)'))) { $argList += " $a" }
}
if ($ExtraArgs) { $argList = $argList + " " + $ExtraArgs }

$start = Get-Date
Write-Host "Launching: $ExePath"
Write-Host "Args: $argList"
$proc = Start-Process -FilePath $ExePath -ArgumentList $argList -WorkingDirectory $ExeDir -PassThru

# Wait for the SDL_app window (60 s timeout).
$hwnd = [IntPtr]::Zero
$deadline = (Get-Date).AddSeconds(60)
while ((Get-Date) -lt $deadline -and -not $proc.HasExited) {
    $w = [SsxAuto.Native]::FindSdlWindow([uint32]$proc.Id)
    if ($w -ne [IntPtr]::Zero) { $hwnd = $w; break }
    Start-Sleep -Milliseconds 250
}
if ($hwnd -eq [IntPtr]::Zero -and -not $proc.HasExited) {
    $proc.Refresh()
    $hwnd = $proc.MainWindowHandle
}
if ($hwnd -eq [IntPtr]::Zero) {
    if ($proc.HasExited) {
        Write-Host "Process exited before a window appeared. Exit code: $($proc.ExitCode)"
    } else {
        Write-Host "No SDL_app window after 60 s; killing process."
        Stop-Process -Id $proc.Id -Force
    }
    exit 1
}
Write-Host ("Window ready: handle=0x{0} (after {1:N1} s)" -f $hwnd.ToInt64().ToString('X'), ((Get-Date) - $start).TotalSeconds)

# ---- 2. Drive the game ----
$loopStart = Get-Date
$pressCount = 0
$nextShot = 0.0
$shotCount = 0
$focusWarned = $false

while (-not $proc.HasExited) {
    $t = ((Get-Date) - $loopStart).TotalSeconds
    if ($t -ge $Seconds) { break }

    if ($ScreenshotEvery -gt 0 -and $t -ge $nextShot) {
        $shotPath = Join-Path $OutDir ("shot_{0:D4}s.png" -f [int]$t)
        try {
            Save-ClientShot -Handle $hwnd -Path $shotPath
            $shotCount++
        } catch {
            Write-Host "  screenshot failed: $($_.Exception.Message)"
        }
        $nextShot += $ScreenshotEvery
    }

    if (-not [SsxAuto.Native]::Focus($hwnd) -and -not $focusWarned) {
        Write-Host "WARNING: could not confirm foreground focus; key presses may not reach the game."
        $focusWarned = $true
    }

    if ($MenuSeconds -gt 0 -and $t -ge $MenuSeconds) { $p = $Presses[1] } else { $p = $Presses[$pressCount % $Presses.Count] }
    [SsxAuto.Native]::Key($p.Vk, $p.Scan, 80)
    $pressCount++

    # ~1.5 s per press cycle (80 ms hold + remainder).
    Start-Sleep -Milliseconds 1420
}

# ---- 3. Graceful close ----
$closedByMessage = $false
if (-not $proc.HasExited) {
    Write-Host "Sending WM_CLOSE to SDL_app window..."
    [void][SsxAuto.Native]::PostMessage($hwnd, [SsxAuto.Native]::WM_CLOSE, [IntPtr]::Zero, [IntPtr]::Zero)
    if ($proc.WaitForExit(20000)) {
        $closedByMessage = $true
    } else {
        Write-Host "Still running after 20 s; killing."
        Stop-Process -Id $proc.Id -Force
        [void]$proc.WaitForExit(5000)
    }
}

$total = (Get-Date) - $start
$exitCode = "n/a"
try { $exitCode = $proc.ExitCode } catch { }

Write-Host ""
Write-Host "==== Run summary ===="
Write-Host ("Exit code          : {0}" -f $exitCode)
Write-Host ("Elapsed (total)    : {0:N1} s" -f $total.TotalSeconds)
Write-Host ("Presses sent       : {0}" -f $pressCount)
Write-Host ("Screenshots        : {0} in {1}" -f $shotCount, $OutDir)
Write-Host ("Closed via WM_CLOSE: {0}" -f $closedByMessage)

$crash = Get-Item -LiteralPath $CrashFile -ErrorAction SilentlyContinue
if ($null -eq $crash) {
    Write-Host "ssx_crash.txt: not present next to exe"
} elseif ($crash.LastWriteTime -gt $start) {
    Write-Host "ssx_crash.txt: NEW (written $($crash.LastWriteTime)). First 30 lines:"
    Get-Content -LiteralPath $CrashFile -TotalCount 30 | ForEach-Object { Write-Host "  $_" }
} else {
    Write-Host "ssx_crash.txt: exists but predates this run ($($crash.LastWriteTime)); ignored"
}
