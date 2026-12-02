<#
.SYNOPSIS
  Launches the SSX recompiled game (ssx.exe), drives it with keyboard presses
  (--mnk_mode), optionally takes client-area screenshots, then closes it
  gracefully (WM_CLOSE, kill after 20 s) so the diagnostic trace gets written.
  Prints a run summary and reports whether a NEW ssx_crash.txt appeared next to
  the exe.

  Two driving modes:
    default        alternate START and A every ~1.5 s (race boot automation)
    -Script <f>    execute a plain-text input script (menus, checkpoints)

  Keybinds (rexglue-sdk src/input/mnk/mnk_input_driver.cpp, default cvars).
  The script sends physical scan codes, so game bindings must stay at their
  defaults; the scan-code choices assume a US keyboard layout (Space, Return,
  Tab and Backspace are layout-stable, letters and digits are not):
    A = Semicolon/Space       START = X/Return      BACK = Z/Tab
    B = Quote/Backspace       X = L                 Y = P
    LB = 1                    RB = 3                LT = Q/I    RT = E/O
    LS press = F              RS press = K
    D-pad = Shift+Arrows      left stick = W/S/A/D
    right stick = bare Arrows (mnk_mouse is off by default)
  A script can use the gamepad names A B X Y START BACK LB RB LT RT LS RS,
  UP DOWN LEFT RIGHT (D-pad), LUP LDOWN LLEFT LRIGHT, RUP RDOWN RLEFT RRIGHT;
  the full name -> scan-code chord table is $KeyMap below.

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
  Ignored when -Script is used.

.PARAMETER Script
  Path to a scripted-input file. One step per line, blank lines and '#' comments
  ignored; see tools/scripts/menu_tour.txt for an example. Steps:
    wait <seconds>
    press <button> [count] [interval_s]
    hold <button> <seconds>
    shot <name>          -> <OutDir>\cp_<name>.png
    end                  -> close the game
  With -Script, the -MenuSeconds auto-presses are disabled (periodic
  -ScreenshotEvery shots still happen and -Seconds remains an overall cap).
  Every executed step is appended to <OutDir>\script_log.txt.

.PARAMETER Headless
  Force in-process automation (synthetic gamepad driver + Presenter::CaptureGuestOutput)
  instead of Win32 SendInput/CopyFromScreen. Enabled automatically when running on a
  non-input / isolated desktop.

.EXAMPLE
  # xenos reference run, 4 minutes, screenshot every 30 s
  powershell -NoProfile -ExecutionPolicy Bypass -File tools\run_ssx_auto.ps1

.EXAMPLE
  # native renderer run, 60 s, screenshot every 15 s
  powershell -NoProfile -ExecutionPolicy Bypass -File tools\run_ssx_auto.ps1 -Seconds 60 -ScreenshotEvery 15 -ExtraArgs "--ssx_renderer=native"

.EXAMPLE
  # scripted menu tour with checkpoint screenshots
  powershell -NoProfile -ExecutionPolicy Bypass -File tools\run_ssx_auto.ps1 -Script tools\scripts\menu_tour.txt -ScreenshotEvery 0 -ExtraArgs "--ssx_renderer=native"

.EXAMPLE
  # D3D trace run with a custom exe
  powershell -NoProfile -ExecutionPolicy Bypass -File tools\run_ssx_auto.ps1 -Exe ..\builds\ssx.exe -ExtraArgs "--ssx_d3d_trace=true" -Seconds 240
#>
param(
    [string]$Exe = (Join-Path (Split-Path -Parent $PSScriptRoot) "out\build\win-amd64-release\ssx.exe"),
    [string]$GameRoot = (Join-Path (Split-Path -Parent $PSScriptRoot) "game"),
    [string]$OutDir = (Join-Path $env:TEMP ("ssx_run\" + (Get-Date -Format "yyyyMMdd_HHmmss"))),
    [string]$ExtraArgs = "",
    [int]$Seconds = 240,
    [int]$ScreenshotEvery = 30,
    [int]$MenuSeconds = 0,
    [string]$Script = "",
    [switch]$Headless
)

$ErrorActionPreference = "Stop"

# ---------------------------------------------------------------------------
# Keyboard -> gamepad mapping (rexglue-sdk src/input/mnk/mnk_input_driver.cpp,
# default keybind_* cvars). Each value is a chord: Vk is informational, Scan is
# the set-1 scan code sent with KEYEVENTF_SCANCODE, Ext marks the extended
# (arrow/Delete) scan-code block. A chord's keys are pressed in array order and
# released in reverse order, which is required for "Shift+Up" style binds.
#
# Gamepad   Default keys       Script sends
# A         Semicolon, Space   Space      (scan 0x39)
# B         Quote, Backspace   Backspace  (scan 0x0E)
# X         L                 L          (scan 0x26)
# Y         P                 P          (scan 0x19)
# START     X, Return          Return     (scan 0x1C)
# BACK      Z, Tab             Tab        (scan 0x0F)
# LB        1                 1          (scan 0x02)
# RB        3                 3          (scan 0x04)
# LT        Q, I               Q          (scan 0x10)
# RT        E, O               E          (scan 0x12)
# LS press  F                 F          (scan 0x21)
# RS press  K                 K          (scan 0x25)
# D-pad     Shift+Arrows      Shift + arrow (extended)
# L stick   W/S/A/D           W/S/A/D
# R stick   Up/Down/Left/Right bare arrows (extended); mnk_mouse is off by default
# GUIDE     unbound (not scriptable)
# ---------------------------------------------------------------------------
$KeyMap = [ordered]@{
    'A'      = @(@{ Vk = 0x20; Scan = 0x39 })                                    # Space
    'B'      = @(@{ Vk = 0x08; Scan = 0x0E })                                    # Backspace
    'X'      = @(@{ Vk = 0x4C; Scan = 0x26 })                                    # L
    'Y'      = @(@{ Vk = 0x50; Scan = 0x19 })                                    # P
    'START'  = @(@{ Vk = 0x0D; Scan = 0x1C })                                    # Return
    'BACK'   = @(@{ Vk = 0x09; Scan = 0x0F })                                    # Tab
    'LB'     = @(@{ Vk = 0x31; Scan = 0x02 })                                    # 1
    'RB'     = @(@{ Vk = 0x33; Scan = 0x04 })                                    # 3
    'LT'     = @(@{ Vk = 0x51; Scan = 0x10 })                                    # Q
    'RT'     = @(@{ Vk = 0x45; Scan = 0x12 })                                    # E
    'LS'     = @(@{ Vk = 0x46; Scan = 0x21 })                                    # F
    'RS'     = @(@{ Vk = 0x4B; Scan = 0x25 })                                    # K
    'UP'     = @(@{ Vk = 0x10; Scan = 0x2A }, @{ Vk = 0x26; Scan = 0x48; Ext = $true })
    'DOWN'   = @(@{ Vk = 0x10; Scan = 0x2A }, @{ Vk = 0x28; Scan = 0x50; Ext = $true })
    'LEFT'   = @(@{ Vk = 0x10; Scan = 0x2A }, @{ Vk = 0x25; Scan = 0x4B; Ext = $true })
    'RIGHT'  = @(@{ Vk = 0x10; Scan = 0x2A }, @{ Vk = 0x27; Scan = 0x4D; Ext = $true })
    'LUP'    = @(@{ Vk = 0x57; Scan = 0x11 })                                    # W
    'LDOWN'  = @(@{ Vk = 0x53; Scan = 0x1F })                                    # S
    'LLEFT'  = @(@{ Vk = 0x41; Scan = 0x1E })                                    # A
    'LRIGHT' = @(@{ Vk = 0x44; Scan = 0x20 })                                    # D
    'RUP'    = @(@{ Vk = 0x26; Scan = 0x48; Ext = $true })                       # Up
    'RDOWN'  = @(@{ Vk = 0x28; Scan = 0x50; Ext = $true })                       # Down
    'RLEFT'  = @(@{ Vk = 0x25; Scan = 0x4B; Ext = $true })                       # Left
    'RRIGHT' = @(@{ Vk = 0x27; Scan = 0x4D; Ext = $true })                       # Right
}
# Aliases (same chord arrays).
$KeyMap['L3']       = $KeyMap['LS']
$KeyMap['R3']       = $KeyMap['RS']
$KeyMap['DPAD_UP']    = $KeyMap['UP']
$KeyMap['DPAD_DOWN']  = $KeyMap['DOWN']
$KeyMap['DPAD_LEFT']  = $KeyMap['LEFT']
$KeyMap['DPAD_RIGHT'] = $KeyMap['RIGHT']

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
        public const uint KEYEVENTF_EXTENDEDKEY = 0x0001;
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
        [DllImport("user32.dll")] public static extern IntPtr GetThreadDesktop(uint dwThreadId);
        [DllImport("user32.dll")] public static extern IntPtr OpenInputDesktop(uint dwFlags, bool fInherit, uint dwDesiredAccess);
        [DllImport("user32.dll")] public static extern bool CloseDesktop(IntPtr hDesktop);
        [DllImport("user32.dll", SetLastError = true)] public static extern bool GetUserObjectInformation(IntPtr hObj, int nIndex, byte[] pvInfo, int nLength, out int lpnLengthNeeded);

        public static string DesktopName(IntPtr hDesk) {
            if (hDesk == IntPtr.Zero) return "";
            byte[] buf = new byte[256];
            int needed = 0;
            if (!GetUserObjectInformation(hDesk, 2, buf, buf.Length, out needed) || needed <= 0) return "";
            return System.Text.Encoding.ASCII.GetString(buf, 0, Math.Min(buf.Length, needed - 1)).TrimEnd('\0');
        }

        public static bool IsInteractiveInputDesktop() {
            IntPtr hThread = GetThreadDesktop(GetCurrentThreadId());
            IntPtr hInput = OpenInputDesktop(0, false, 0x0001);
            try {
                if (hThread == IntPtr.Zero || hInput == IntPtr.Zero) return false;
                string a = DesktopName(hThread);
                string b = DesktopName(hInput);
                return !string.IsNullOrEmpty(a) && string.Equals(a, b, StringComparison.OrdinalIgnoreCase);
            } finally {
                if (hInput != IntPtr.Zero) CloseDesktop(hInput);
            }
        }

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

        // Hardware-style key down via scan code. extended must match the key
        // (arrows use the extended scan-code block).
        public static void KeyDown(ushort vk, ushort scan, bool extended) {
            INPUT[] inp = new INPUT[1];
            inp[0].type = INPUT_KEYBOARD;
            inp[0].ki.wVk = vk;
            inp[0].ki.wScan = scan;
            inp[0].ki.dwFlags = KEYEVENTF_SCANCODE | (extended ? KEYEVENTF_EXTENDEDKEY : 0u);
            SendInput(1, inp, Marshal.SizeOf(typeof(INPUT)));
        }

        public static void KeyUp(ushort vk, ushort scan, bool extended) {
            INPUT[] inp = new INPUT[1];
            inp[0].type = INPUT_KEYBOARD;
            inp[0].ki.wVk = vk;
            inp[0].ki.wScan = scan;
            inp[0].ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP | (extended ? KEYEVENTF_EXTENDEDKEY : 0u);
            SendInput(1, inp, Marshal.SizeOf(typeof(INPUT)));
        }

        // Single hardware-style key press: down, hold, up.
        public static void Key(ushort vk, ushort scan, int holdMs) {
            KeyDown(vk, scan, false);
            Thread.Sleep(holdMs);
            KeyUp(vk, scan, false);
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
    if ($w -le 0 -or $h -le 0) { Write-Host "  screenshot skipped (client size ${w}x${h})"; return $false }
    $bmp = New-Object System.Drawing.Bitmap -ArgumentList $w, $h
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    try {
        $g.CopyFromScreen($pt.X, $pt.Y, 0, 0, (New-Object System.Drawing.Size -ArgumentList $w, $h))
        $bmp.Save($Path, [System.Drawing.Imaging.ImageFormat]::Png)
    } finally {
        $g.Dispose()
        $bmp.Dispose()
    }
    return $true
}

$OutDir = [IO.Path]::GetFullPath($OutDir).TrimEnd('\')
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$useInProcess = $Headless.IsPresent -or (-not [SsxAuto.Native]::IsInteractiveInputDesktop())

# Keybind targets for the default auto-press mode: START -> Return, A -> Space.
$Presses = @(
    @{ Name = "START"; Vk = [uint16]0x0D; Scan = [uint16]0x1C },
    @{ Name = "A";     Vk = [uint16]0x20; Scan = [uint16]0x39 }
)

function ConvertTo-ScriptSeconds {
    param([string]$Text, [int]$Line)
    $v = 0.0
    $ok = [double]::TryParse($Text, [System.Globalization.NumberStyles]::Float,
                             [System.Globalization.CultureInfo]::InvariantCulture, [ref]$v)
    if (-not $ok -or [double]::IsNaN($v) -or [double]::IsInfinity($v) -or $v -lt 0.0) {
        throw "script line ${Line}: invalid duration '$Text' (expected non-negative seconds)"
    }
    return $v
}

# Parses the step file into objects. Throws with a line number on bad input.
function Read-InputScript {
    param([string]$Path)
    $steps = New-Object System.Collections.ArrayList
    $lineNo = 0
    foreach ($raw in (Get-Content -LiteralPath $Path)) {
        $lineNo++
        $line = $raw
        $hash = $line.IndexOf('#')
        if ($hash -ge 0) { $line = $line.Substring(0, $hash) }
        $line = $line.Trim()
        if (-not $line) { continue }
        $tok = @($line -split '\s+')
        $cmd = $tok[0].ToLowerInvariant()
        switch ($cmd) {
            'wait' {
                if ($tok.Count -ne 2) { throw "script line ${lineNo}: expected 'wait <seconds>'" }
                [void]$steps.Add([pscustomobject]@{
                    Cmd = 'wait'; Seconds = (ConvertTo-ScriptSeconds $tok[1] $lineNo); Text = $line; Line = $lineNo })
            }
            'press' {
                if ($tok.Count -lt 2 -or $tok.Count -gt 4) {
                    throw "script line ${lineNo}: expected 'press <button> [count] [interval_s]'"
                }
                $btn = $tok[1].ToUpperInvariant()
                if (-not $KeyMap.Contains($btn)) {
                    throw "script line ${lineNo}: unknown button '$($tok[1])' (try A B X Y START BACK UP DOWN LEFT RIGHT LB RB LT RT LS RS)"
                }
                $count = 1
                if ($tok.Count -ge 3) {
                    $n = 0
                    if (-not [int]::TryParse($tok[2], [ref]$n) -or $n -lt 1) {
                        throw "script line ${lineNo}: invalid press count '$($tok[2])'"
                    }
                    $count = $n
                }
                $interval = 0.5
                if ($tok.Count -ge 4) { $interval = (ConvertTo-ScriptSeconds $tok[3] $lineNo) }
                [void]$steps.Add([pscustomobject]@{
                    Cmd = 'press'; Button = $btn; Count = $count; Interval = $interval; Text = $line; Line = $lineNo })
            }
            'hold' {
                if ($tok.Count -ne 3) { throw "script line ${lineNo}: expected 'hold <button> <seconds>'" }
                $btn = $tok[1].ToUpperInvariant()
                if (-not $KeyMap.Contains($btn)) {
                    throw "script line ${lineNo}: unknown button '$($tok[1])'"
                }
                [void]$steps.Add([pscustomobject]@{
                    Cmd = 'hold'; Button = $btn; Seconds = (ConvertTo-ScriptSeconds $tok[2] $lineNo); Text = $line; Line = $lineNo })
            }
            'shot' {
                if ($tok.Count -ne 2) { throw "script line ${lineNo}: expected 'shot <name>'" }
                $shotName = $tok[1]
                if ($shotName -notmatch '^[A-Za-z0-9_.-]+$' -or $shotName -match '^\.+$') {
                    throw "script line ${lineNo}: invalid checkpoint name '$shotName' (use letters, digits, '_', '-', '.')"
                }
                [void]$steps.Add([pscustomobject]@{
                    Cmd = 'shot'; Name = $shotName; Text = $line; Line = $lineNo })
            }
            'end' {
                if ($tok.Count -ne 1) { throw "script line ${lineNo}: 'end' takes no arguments" }
                [void]$steps.Add([pscustomobject]@{ Cmd = 'end'; Text = $line; Line = $lineNo })
            }
            default {
                throw "script line ${lineNo}: unknown command '$($tok[0])' (wait, press, hold, shot, end)"
            }
        }
    }
    return ,$steps
}

function Write-ScriptLog {
    param([string]$Message)
    if (-not $script:ScriptLogPath) { return }
    Add-Content -LiteralPath $script:ScriptLogPath -Encoding UTF8 `
        -Value ("[{0:yyyy-MM-dd HH:mm:ss.fff}] {1}" -f (Get-Date), $Message)
}

function Save-PeriodicShot {
    if ($script:ScreenshotEvery -le 0) { return }
    $t = ((Get-Date) - $script:LoopStart).TotalSeconds
    if ($t -lt $script:NextShot) { return }
    $path = Join-Path $script:OutDir ("shot_{0:D4}s.png" -f [int]$t)
    try {
        if (Save-ClientShot -Handle $script:Hwnd -Path $path) {
            $script:ShotCount++
            Write-Host ("  [{0,7:N1}s] shot {1}" -f $t, (Split-Path -Leaf $path))
        }
    } catch {
        Write-Host "  screenshot failed: $($_.Exception.Message)"
    }
    # Skip slots missed while capturing so a slow grab does not burst.
    while ($script:NextShot -le $t) { $script:NextShot += $script:ScreenshotEvery }
}

# Sleeps in short slices so periodic screenshots, process exit and the -Seconds
# cap are still honoured during scripted waits/holds. Returns $false if the wait
# was cut short (process exited or session cap reached).
function Wait-Slice {
    param([double]$Duration)
    $deadline = (Get-Date).AddSeconds($Duration)
    while ($true) {
        if ($script:Proc.HasExited) { return $false }
        $now = Get-Date
        if (($now - $script:LoopStart).TotalSeconds -ge $script:Seconds) { return $false }
        Save-PeriodicShot
        $ms = [int][Math]::Ceiling(($deadline - $now).TotalMilliseconds)
        if ($ms -le 0) { return $true }
        Start-Sleep -Milliseconds ([int][Math]::Min(100, [Math]::Max(1, $ms)))
    }
}

function Set-GameFocus {
    if ($script:Proc.HasExited) { return $false }
    $ok = [SsxAuto.Native]::Focus($script:Hwnd)
    if (-not $ok -and -not $script:FocusWarned) {
        Write-Host "WARNING: could not confirm foreground focus; key presses may not reach the game."
        $script:FocusWarned = $true
    }
    return $ok
}

function Send-ChordDown {
    param($Chord)
    foreach ($k in $Chord) {
        [SsxAuto.Native]::KeyDown([uint16]$k.Vk, [uint16]$k.Scan, [bool]$k.Ext)
    }
}

function Send-ChordUp {
    param($Chord)
    for ($i = $Chord.Count - 1; $i -ge 0; $i--) {
        $k = $Chord[$i]
        [SsxAuto.Native]::KeyUp([uint16]$k.Vk, [uint16]$k.Scan, [bool]$k.Ext)
    }
}

# Presses the chord, waits, then always releases it (even if the wait is cut
# short). Returns Wait-Slice's result.
function Invoke-InputChord {
    param($Chord, [double]$HoldSeconds)
    Send-ChordDown $Chord
    try {
        return (Wait-Slice $HoldSeconds)
    } finally {
        Send-ChordUp $Chord
    }
}

function Invoke-PressStep {
    param($Step)
    $chord = $KeyMap[$Step.Button]
    for ($i = 0; $i -lt $Step.Count; $i++) {
        [void](Set-GameFocus)
        if ($script:Proc.HasExited) { return $false }
        if (-not (Invoke-InputChord $chord 0.08)) { return $false }
        $script:PressCount++
        if ($i -lt ($Step.Count - 1) -and $Step.Interval -gt 0.0) {
            if (-not (Wait-Slice $Step.Interval)) { return $false }
        }
    }
    return $true
}

# Parsed before launch so a bad script fails fast (no game process started).
if ($Script) {
    if (-not (Test-Path -LiteralPath $Script -PathType Leaf)) {
        throw "Script not found: $Script"
    }
    $ScriptFile = (Resolve-Path -LiteralPath $Script).Path
    $ScriptSteps = Read-InputScript $ScriptFile
    Write-Host ("Script: {0} ({1} steps)" -f $ScriptFile, $ScriptSteps.Count)
}

# ---- 1. Launch ----
# The game rejects duplicate flags (then ignores the whole command line), so a
# base flag that also appears in -ExtraArgs is dropped instead of repeated.
$baseArgs = @('--gpu_plugin=xenos', '--video_mode_refresh_rate=240', '--ssx_render_fps=0',
              '--fullscreen=false', '--window_width=1280', '--window_height=720', '--mnk_mode=true')
if ($useInProcess) {
    $baseArgs += @(
        ('--ssx_auto_out_dir="' + $OutDir + '"'),
        ('--ssx_auto_seconds=' + $Seconds),
        ('--ssx_auto_shot_every=' + $ScreenshotEvery),
        ('--ssx_auto_menu_seconds=' + $MenuSeconds)
    )
    if ($Script) {
        $baseArgs += ('--ssx_auto_script="' + $ScriptFile + '"')
    }
}
$argList = '--game_data_root="' + $GameRoot + '"'
foreach ($a in $baseArgs) {
    $name = $a.Split('=')[0]
    if (-not ($ExtraArgs -match ('(^|\s)' + [regex]::Escape($name) + '(=|\s|$)'))) { $argList += " $a" }
}
if ($ExtraArgs) { $argList = $argList + " " + $ExtraArgs }

$start = Get-Date
Write-Host "Launching: $ExePath"
if ($useInProcess) { Write-Host "Automation: in-process AutoRunner (headless / non-input desktop)" }
Write-Host "Args: $argList"
$proc = Start-Process -FilePath $ExePath -ArgumentList $argList -WorkingDirectory $ExeDir -PassThru

$LoopStart = Get-Date
$PressCount = 0
$ShotCount = 0
$CheckpointCount = 0
$ScriptStepCount = 0
$ScriptLogPath = if ($Script) { Join-Path $OutDir "script_log.txt" } else { "" }
$closedByMessage = $false

if ($useInProcess) {
    $timeoutMs = [int](($Seconds + 60) * 1000)
    if ($proc.WaitForExit($timeoutMs)) {
        $closedByMessage = $true
    } else {
        Write-Host "In-process session still running after $($Seconds + 60) s; sending WM_CLOSE..."
        $hwnd = [SsxAuto.Native]::FindSdlWindow([uint32]$proc.Id)
        if ($hwnd -ne [IntPtr]::Zero) {
            [void][SsxAuto.Native]::PostMessage($hwnd, [SsxAuto.Native]::WM_CLOSE, [IntPtr]::Zero, [IntPtr]::Zero)
            if ($proc.WaitForExit(20000)) { $closedByMessage = $true }
        }
        if (-not $proc.HasExited) {
            Write-Host "Still running after 20 s; killing."
            Stop-Process -Id $proc.Id -Force
            [void]$proc.WaitForExit(5000)
        }
    }
    $ShotCount = @(Get-ChildItem -LiteralPath $OutDir -Filter 'shot_*s.png' -ErrorAction SilentlyContinue).Count
    $CheckpointCount = @(Get-ChildItem -LiteralPath $OutDir -Filter 'cp_*.png' -ErrorAction SilentlyContinue).Count
    if ($Script -and (Test-Path -LiteralPath $ScriptLogPath)) {
        $ScriptStepCount = @(Select-String -LiteralPath $ScriptLogPath -Pattern '^\[\d{4}-\d{2}-\d{2} .*\] step \d+/' -ErrorAction SilentlyContinue).Count
    }
} else {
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
    $LoopStart = Get-Date
    $NextShot = 0.0
    $FocusWarned = $false

    $endedByScript = $false
    if ($Script) {
        Set-Content -LiteralPath $ScriptLogPath -Encoding UTF8 -Value @(
            "# run_ssx_auto.ps1 script log",
            "# script: $ScriptFile",
            "# started: $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')",
            ""
        )
        Write-ScriptLog ("start script ({0} steps), out={1}" -f $ScriptSteps.Count, $OutDir)

        $stopScript = $false
        for ($idx = 0; $idx -lt $ScriptSteps.Count; $idx++) {
            if ($proc.HasExited) { Write-ScriptLog "process exited; aborting script"; break }
            $elapsed = ((Get-Date) - $LoopStart).TotalSeconds
            if ($elapsed -ge $Seconds) {
                Write-ScriptLog ("session cap {0} s reached; aborting script" -f $Seconds)
                break
            }
            $step = $ScriptSteps[$idx]
            $ScriptStepCount = $idx + 1
            Write-ScriptLog ("step {0}/{1} +{2:N3}s  {3}" -f ($idx + 1), $ScriptSteps.Count, $elapsed, $step.Text)
            switch ($step.Cmd) {
                'wait' {
                    if (-not (Wait-Slice $step.Seconds)) {
                        Write-ScriptLog "  wait cut short"
                        $stopScript = $true
                    }
                }
                'press' {
                    if (-not (Invoke-PressStep $step)) {
                        Write-ScriptLog "  press cut short"
                        $stopScript = $true
                    }
                }
                'hold' {
                    [void](Set-GameFocus)
                    if (-not $proc.HasExited) {
                        if (-not (Invoke-InputChord $KeyMap[$step.Button] $step.Seconds)) {
                            Write-ScriptLog "  hold cut short"
                            $stopScript = $true
                        }
                    }
                }
                'shot' {
                    [void](Set-GameFocus)
                    $path = Join-Path $OutDir ("cp_" + $step.Name + ".png")
                    try {
                        if (Save-ClientShot -Handle $hwnd -Path $path) {
                            $CheckpointCount++
                            Write-ScriptLog ("  saved {0}" -f $path)
                            Write-Host ("  checkpoint {0}" -f (Split-Path -Leaf $path))
                        } else {
                            Write-ScriptLog ("  skipped checkpoint {0} (no drawable client area)" -f $path)
                        }
                    } catch {
                        Write-ScriptLog ("  screenshot failed: {0}" -f $_.Exception.Message)
                        Write-Host "  screenshot failed: $($_.Exception.Message)"
                    }
                }
                'end' {
                    Write-ScriptLog "  end requested"
                    $endedByScript = $true
                }
            }
            if ($endedByScript -or $stopScript) { break }
        }
        if (-not $endedByScript -and -not $proc.HasExited) {
            Write-ScriptLog "script finished without 'end'; closing gracefully"
        }
        Write-ScriptLog ("done: {0}/{1} steps, {2} checkpoints" -f $ScriptStepCount, $ScriptSteps.Count, $CheckpointCount)
    } else {
        while (-not $proc.HasExited) {
            $t = ((Get-Date) - $LoopStart).TotalSeconds
            if ($t -ge $Seconds) { break }

            Save-PeriodicShot

            [void](Set-GameFocus)

            if ($MenuSeconds -gt 0 -and $t -ge $MenuSeconds) { $p = $Presses[1] } else { $p = $Presses[$PressCount % $Presses.Count] }
            [SsxAuto.Native]::Key($p.Vk, $p.Scan, 80)
            $PressCount++

            # ~1.5 s per press cycle (80 ms hold + remainder).
            Start-Sleep -Milliseconds 1420
        }
    }

    # ---- 3. Graceful close ----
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
}

$total = (Get-Date) - $start
$exitCode = "n/a"
try { $exitCode = $proc.ExitCode } catch { }

Write-Host ""
Write-Host "==== Run summary ===="
Write-Host ("Exit code          : {0}" -f $exitCode)
Write-Host ("Elapsed (total)    : {0:N1} s" -f $total.TotalSeconds)
Write-Host ("Presses sent       : {0}" -f $PressCount)
Write-Host ("Screenshots        : {0} in {1}" -f $ShotCount, $OutDir)
if ($Script) {
    Write-Host ("Script steps       : {0}/{1}" -f $ScriptStepCount, $ScriptSteps.Count)
    Write-Host ("Checkpoints        : {0} (cp_*.png)" -f $CheckpointCount)
    Write-Host ("Script log         : {0}" -f $ScriptLogPath)
}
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
