<#
Drives lwsr.exe and checks the save notice.
Takes the machine-wide mutex, backs up bin\lwsr_config.ini, and restores it.
Needs NVENC. Does not play an alarm.
#>
param(
    [string]$Exe = "$PSScriptRoot\..\bin\lwsr.exe",
    [string]$ShotPath = (Join-Path $env:TEMP 'lwsr-save-notice\shot.png')
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type -Namespace NoticeCheck -Name U32 -MemberDefinition @'
[DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, System.UIntPtr extra);
[DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, System.IntPtr lp);
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(System.IntPtr h, out uint pid);
[DllImport("user32.dll")] public static extern bool IsWindowVisible(System.IntPtr h);
[DllImport("user32.dll")] public static extern bool GetWindowRect(System.IntPtr h, out RECT r);
[DllImport("user32.dll")] public static extern IntPtr GetParent(System.IntPtr h);
[DllImport("user32.dll")] public static extern IntPtr GetWindow(System.IntPtr h, uint cmd);
[DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
[DllImport("user32.dll")] public static extern bool SetForegroundWindow(System.IntPtr h);
[DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
[DllImport("user32.dll", CharSet = CharSet.Ansi)] public static extern int GetClassNameA(System.IntPtr h, System.Text.StringBuilder s, int n);
[DllImport("user32.dll")] public static extern IntPtr GetWindowLongPtrA(System.IntPtr h, int index);
[DllImport("user32.dll")] public static extern bool GetWindowDisplayAffinity(System.IntPtr h, out uint affinity);
[DllImport("user32.dll")] public static extern bool PrintWindow(System.IntPtr h, IntPtr hdc, uint flags);
[DllImport("user32.dll")] public static extern IntPtr GetDlgItem(System.IntPtr h, int id);
[DllImport("user32.dll")] public static extern bool PostMessage(System.IntPtr h, uint msg, System.IntPtr w, System.IntPtr l);
public delegate bool EnumProc(System.IntPtr h, System.IntPtr lp);
public struct RECT { public int Left, Top, Right, Bottom; }
'@
$null = [NoticeCheck.U32]::SetProcessDPIAware()

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class NoticeInput {
    [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X; public int Y; }
    [StructLayout(LayoutKind.Sequential)] struct MOUSEINPUT {
        public int dx; public int dy; public uint mouseData; public uint dwFlags; public uint time; public UIntPtr dwExtraInfo;
    }
    [StructLayout(LayoutKind.Sequential)] struct INPUT { public uint type; public MOUSEINPUT mi; }
    [DllImport("user32.dll")] static extern int GetSystemMetrics(int n);
    [DllImport("user32.dll")] public static extern bool GetCursorPos(out POINT p);
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int cx, int cy, uint flags);
    [DllImport("user32.dll")] public static extern IntPtr SendMessage(IntPtr h, uint msg, IntPtr w, IntPtr l);
    [DllImport("user32.dll")] public static extern IntPtr GetWindowDC(IntPtr h);
    [DllImport("user32.dll")] public static extern int ReleaseDC(IntPtr h, IntPtr dc);
    [DllImport("gdi32.dll")] public static extern bool BitBlt(IntPtr dst, int x, int y, int w, int h, IntPtr src, int sx, int sy, int rop);
    [DllImport("user32.dll", SetLastError = true)] static extern bool RegisterHotKey(IntPtr h, int id, uint mods, uint vk);
    [DllImport("user32.dll")] static extern bool UnregisterHotKey(IntPtr h, int id);
    [DllImport("user32.dll", SetLastError = true)] static extern uint SendInput(uint n, INPUT[] inputs, int cb);
    public static int TryClaim(uint vk) {
        bool ok = RegisterHotKey(IntPtr.Zero, 0xB015, 0, vk);
        int err = Marshal.GetLastWin32Error();
        if (ok) UnregisterHotKey(IntPtr.Zero, 0xB015);
        return ok ? 0 : (err == 0 ? 1 : err);
    }
    public static uint ClickAt(int x, int y, POINT back) {
        INPUT[] batch = new INPUT[4];
        batch[0] = Move(x, y);
        batch[1] = Button(0x0002);
        batch[2] = Button(0x0004);
        batch[3] = Move(back.X, back.Y);
        return SendInput(4, batch, Marshal.SizeOf(typeof(INPUT)));
    }
    static INPUT Button(uint flags) {
        INPUT i = new INPUT();
        i.type = 0;
        i.mi.dwFlags = flags;
        return i;
    }
    static INPUT Move(int x, int y) {
        int vx = GetSystemMetrics(76); int vy = GetSystemMetrics(77);
        int vw = GetSystemMetrics(78); int vh = GetSystemMetrics(79);
        INPUT i = new INPUT();
        i.type = 0;
        i.mi.dx = (int)(((long)(x - vx) * 65536 + vw / 2) / vw);
        i.mi.dy = (int)(((long)(y - vy) * 65536 + vh / 2) / vh);
        i.mi.dwFlags = 0x0001 | 0x8000 | 0x4000;
        return i;
    }
}
public class ClickPatch {
    public int Clicks;
    public IntPtr Handle;
    public int Left, Top, Right, Bottom;
    public bool IsDisposed { get { return Handle == IntPtr.Zero; } }
    static ClickPatch s_live;
    static WndProc s_proc;
    delegate IntPtr WndProc(IntPtr h, uint m, IntPtr w, IntPtr l);
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Ansi)]
    struct WNDCLASS {
        public uint style; public WndProc lpfnWndProc; public int cbClsExtra; public int cbWndExtra;
        public IntPtr hInstance; public IntPtr hIcon; public IntPtr hCursor; public IntPtr hbrBackground;
        public string lpszMenuName; public string lpszClassName;
    }
    [StructLayout(LayoutKind.Sequential)] struct MSG { public IntPtr hwnd; public uint message; public IntPtr wParam; public IntPtr lParam; public uint time; public int x; public int y; }
    [DllImport("user32.dll", CharSet = CharSet.Ansi)] static extern ushort RegisterClassA(ref WNDCLASS wc);
    [DllImport("user32.dll", CharSet = CharSet.Ansi)] static extern IntPtr CreateWindowExA(uint ex, string cls, string title, uint style, int x, int y, int w, int h, IntPtr parent, IntPtr menu, IntPtr inst, IntPtr param);
    [DllImport("user32.dll")] static extern bool ShowWindow(IntPtr h, int cmd);
    [DllImport("user32.dll")] static extern bool DestroyWindow(IntPtr h);
    [DllImport("user32.dll")] static extern IntPtr DefWindowProcA(IntPtr h, uint m, IntPtr w, IntPtr l);
    [DllImport("user32.dll")] static extern bool PeekMessageA(out MSG msg, IntPtr h, uint min, uint max, uint remove);
    [DllImport("user32.dll")] static extern bool TranslateMessage(ref MSG msg);
    [DllImport("user32.dll")] static extern IntPtr DispatchMessageA(ref MSG msg);
    [DllImport("user32.dll")] static extern bool InvalidateRect(IntPtr h, IntPtr rect, bool erase);
    [DllImport("gdi32.dll")] static extern IntPtr CreateSolidBrush(uint color);
    [DllImport("kernel32.dll")] static extern IntPtr GetModuleHandleA(string name);
    public static ClickPatch Show(int x, int y, int w, int h) {
        s_live = new ClickPatch();
        s_proc = Proc;
        WNDCLASS wc = new WNDCLASS();
        wc.lpfnWndProc = s_proc;
        wc.hInstance = GetModuleHandleA(null);
        wc.hbrBackground = CreateSolidBrush((uint)(220 | (20 << 8) | (20 << 16)));
        wc.lpszClassName = "LwsrNoticeClickPatch";
        RegisterClassA(ref wc);
        s_live.Left = x; s_live.Top = y; s_live.Right = x + w; s_live.Bottom = y + h;
        s_live.Handle = CreateWindowExA(0x00000008 | 0x08000000 | 0x00000080, wc.lpszClassName, null, 0x80000000, x, y, w, h, IntPtr.Zero, IntPtr.Zero, wc.hInstance, IntPtr.Zero);
        ShowWindow(s_live.Handle, 8);
        s_live.Pump(80);
        return s_live;
    }
    static IntPtr Proc(IntPtr h, uint m, IntPtr w, IntPtr l) {
        if (m == 0x201 && s_live != null) { s_live.Clicks++; return IntPtr.Zero; }
        if (m == 0x21) return (IntPtr)3;
        return DefWindowProcA(h, m, w, l);
    }
    public void Pump(int ms) {
        int end = Environment.TickCount + ms;
        MSG msg;
        while (unchecked(end - Environment.TickCount) > 0) {
            while (PeekMessageA(out msg, IntPtr.Zero, 0, 0, 1)) {
                TranslateMessage(ref msg);
                DispatchMessageA(ref msg);
            }
            System.Threading.Thread.Sleep(5);
        }
    }
    public void Refresh() { if (Handle != IntPtr.Zero) { InvalidateRect(Handle, IntPtr.Zero, true); Pump(40); } }
    public void Close() { if (Handle != IntPtr.Zero) { DestroyWindow(Handle); Handle = IntPtr.Zero; } }
}
'@

$WS_EX_LAYERED = 0x00080000
$WS_EX_TOPMOST = 0x00000008
$WS_EX_TRANSPARENT = 0x00000020
$WS_EX_NOACTIVATE = 0x08000000
$GWL_EXSTYLE = -20
$GW_OWNER = 4
$ID_BTN_CLOSE = 1005
$WM_COMMAND = 0x111
$NoticeClass = 'LWSRNotice'

function Assert-Check([bool]$ok, [string]$name, [string]$detail) {
    $line = "$(if ($ok) { 'PASS' } else { 'FAIL' })  $name  $detail"
    [Console]::Out.WriteLine($line)
    return $ok
}
function Get-ProcessWindows([int]$processId) {
    $found = [System.Collections.Generic.List[IntPtr]]::new()
    $null = [NoticeCheck.U32]::EnumWindows({ param($h, $lp)
        $owner = 0
        $null = [NoticeCheck.U32]::GetWindowThreadProcessId($h, [ref]$owner)
        if ($owner -eq $processId) { $found.Add($h) }
        return $true
    }, [IntPtr]::Zero)
    return $found
}
function Find-Notice([int]$processId) {
    foreach ($h in (Get-ProcessWindows $processId)) {
        $sb = [System.Text.StringBuilder]::new(64)
        $null = [NoticeCheck.U32]::GetClassNameA($h, $sb, 64)
        if ($sb.ToString() -eq $NoticeClass -and [NoticeCheck.U32]::IsWindowVisible($h)) { return $h }
    }
    return [IntPtr]::Zero
}
function Find-Control([int]$processId) {
    foreach ($h in (Get-ProcessWindows $processId)) {
        if ([NoticeCheck.U32]::GetDlgItem($h, $ID_BTN_CLOSE) -ne [IntPtr]::Zero) { return $h }
    }
    return [IntPtr]::Zero
}
function Send-SaveKey([int]$vk) {
    [NoticeCheck.U32]::keybd_event([byte]$vk, 0, 0, [UIntPtr]::Zero)
    [NoticeCheck.U32]::keybd_event([byte]$vk, 0, 2, [UIntPtr]::Zero)
}
function Read-SharedText([string]$path) {
    $fs = [IO.File]::Open($path, 'Open', 'Read', 'ReadWrite')
    $sr = [IO.StreamReader]::new($fs)
    $text = $sr.ReadToEnd()
    $sr.Dispose()
    return $text
}
function Get-LatestLog([string]$dir, [datetime]$since) {
    return Get-ChildItem $dir -Filter 'lwsr_log_*.txt' -ErrorAction SilentlyContinue |
        Where-Object LastWriteTime -ge $since | Sort-Object LastWriteTime | Select-Object -Last 1
}
function Wait-Log([string]$dir, [datetime]$since, [string]$pattern, [int]$timeoutMs) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $timeoutMs) {
        $log = Get-LatestLog $dir $since
        if ($log) {
            $text = Read-SharedText $log.FullName
            if ($text -match $pattern) { return $text }
        }
        Start-Sleep -Milliseconds 50
    }
    return $null
}
function Set-IniValue([string]$text, [string]$section, [string]$key, [string]$value) {
    $lines = [System.Collections.Generic.List[string]]($text -split "\r?\n")
    $start = $lines.IndexOf("[$section]")
    if ($start -lt 0) { $lines.Add("[$section]"); $lines.Add("$key=$value"); return $lines -join "`r`n" }
    $end = $start + 1
    while ($end -lt $lines.Count -and -not $lines[$end].StartsWith('[')) {
        if ($lines[$end].StartsWith("$key=")) { $lines[$end] = "$key=$value"; return $lines -join "`r`n" }
        $end++
    }
    $lines.Insert($start + 1, "$key=$value")
    return $lines -join "`r`n"
}
function Stop-App($proc) {
    if (-not $proc -or $proc.HasExited) { return }
    $control = Find-Control $proc.Id
    if ($control -ne [IntPtr]::Zero) {
        $null = [NoticeCheck.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_CLOSE, [IntPtr]::Zero)
    }
    if (-not $proc.WaitForExit(15000)) { $proc.Kill(); $proc.WaitForExit(5000) | Out-Null }
}
function Save-ScreenRect($rect, [string]$path) {
    $w = $rect.Right - $rect.Left
    $h = $rect.Bottom - $rect.Top
    $bmp = [Drawing.Bitmap]::new($w, $h)
    $g = [Drawing.Graphics]::FromImage($bmp)
    $g.CopyFromScreen($rect.Left, $rect.Top, 0, 0, [Drawing.Size]::new($w, $h))
    $bmp.Save($path, [Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $bmp.Dispose()
}
function Get-CenterColor([string]$path) {
    $bmp = [Drawing.Bitmap]::FromFile($path)
    try { return $bmp.GetPixel([int]($bmp.Width / 2), [int]($bmp.Height / 2)) }
    finally { $bmp.Dispose() }
}
function Restore-Cursor {
    if ($script:cursorSaved) {
        $null = [NoticeInput]::SetCursorPos($script:cursorSaved.X, $script:cursorSaved.Y)
        $script:cursorSaved = $null
    }
}
function Test-NoticeColor($c) {
    return $c.R -gt 15 -and $c.R -lt 90 -and $c.G -gt 15 -and $c.G -lt 90 -and $c.B -gt 15 -and $c.B -lt 90
}
function Save-NoticeFromDc([IntPtr]$hwnd, [string]$path) {
    $r = [NoticeCheck.U32+RECT]::new()
    $null = [NoticeCheck.U32]::GetWindowRect($hwnd, [ref]$r)
    $w = [math]::Max(1, $r.Right - $r.Left)
    $h = [math]::Max(1, $r.Bottom - $r.Top)
    $bmp = [Drawing.Bitmap]::new($w, $h)
    $g = [Drawing.Graphics]::FromImage($bmp)
    $dst = $g.GetHdc()
    $src = [NoticeInput]::GetWindowDC($hwnd)
    $null = [NoticeInput]::BitBlt($dst, 0, 0, $w, $h, $src, 0, 0, 0x00CC0020)
    $g.ReleaseHdc($dst)
    $null = [NoticeInput]::ReleaseDC($hwnd, $src)
    $c = $bmp.GetPixel([int]($w / 2), [int]($h / 2))
    [Console]::Out.WriteLine("window dc    : center=$($c.R),$($c.G),$($c.B)")
    if (Test-NoticeColor $c) {
        $bmp.Save($path, [Drawing.Imaging.ImageFormat]::Png)
        $g.Dispose(); $bmp.Dispose()
        return $true
    }
    $g.Dispose(); $bmp.Dispose()
    foreach ($flags in @(2, 0)) {
        $printed = [Drawing.Bitmap]::new($w, $h)
        $pg = [Drawing.Graphics]::FromImage($printed)
        $pg.Clear([Drawing.Color]::FromArgb(255, 0, 255))
        $hdc = $pg.GetHdc()
        $okPrint = [NoticeCheck.U32]::PrintWindow($hwnd, $hdc, [uint32]$flags)
        $pg.ReleaseHdc($hdc)
        $pc = $printed.GetPixel([int]($w / 2), [int]($h / 2))
        [Console]::Out.WriteLine("PrintWindow flags=$flags returned $okPrint center=$($pc.R),$($pc.G),$($pc.B)")
        if ($okPrint -and (Test-NoticeColor $pc)) {
            $printed.Save($path, [Drawing.Imaging.ImageFormat]::Png)
            $pg.Dispose(); $printed.Dispose()
            return $true
        }
        $pg.Dispose(); $printed.Dispose()
    }
    return $false
}
function Get-MeanAbsDiff([string]$pathA, [string]$pathB) {
    $a = [Drawing.Bitmap]::FromFile($pathA)
    $b = [Drawing.Bitmap]::FromFile($pathB)
    try {
        $w = [math]::Min($a.Width, $b.Width)
        $h = [math]::Min($a.Height, $b.Height)
        if ($w -lt 2 -or $h -lt 2) { return 999 }
        $n = 0; $sum = 0.0
        for ($y = 0; $y -lt $h; $y += 2) {
            for ($x = 0; $x -lt $w; $x += 2) {
                $pa = $a.GetPixel($x, $y); $pb = $b.GetPixel($x, $y)
                $sum += [math]::Abs($pa.R - $pb.R) + [math]::Abs($pa.G - $pb.G) + [math]::Abs($pa.B - $pb.B)
                $n++
            }
        }
        return [math]::Round($sum / (3 * $n), 1)
    } finally { $a.Dispose(); $b.Dispose() }
}

$Exe = (Resolve-Path $Exe).Path
$bin = Split-Path $Exe
$ini = Join-Path $bin 'lwsr_config.ini'
$debugDir = Join-Path $bin 'Debug'
$gate = [Threading.Mutex]::new($false, 'Global\lwsr-app-driver')
try { if (-not $gate.WaitOne([TimeSpan]::FromMinutes(30))) { throw 'Another script is still driving lwsr.exe.' } }
catch [Threading.AbandonedMutexException] { }
if (Get-Process lwsr -ErrorAction SilentlyContinue) { throw 'lwsr.exe is already running; close it first.' }

$ansi = [Text.Encoding]::GetEncoding([cultureinfo]::CurrentCulture.TextInfo.ANSICodePage)
$saveDir = Join-Path $env:TEMP "lwsr-notice-$PID"
$refuseDir = Join-Path $env:TEMP "lwsr-notice-off-$PID"
$null = New-Item -ItemType Directory -Force $saveDir, $refuseDir
$backup = "$ini.notice-backup"
$hadIni = Test-Path $ini
if ($hadIni) { Copy-Item $ini $backup -Force }
$shotDir = Split-Path $ShotPath
if ($shotDir) { $null = New-Item -ItemType Directory -Force $shotDir }

$proc = $null
$patch = $null
$ok = $true
try {
    $text = if ($hadIni) { [IO.File]::ReadAllText($ini, $ansi) } else { '' }
    $saveKey = [int]([regex]::Match($text, '(?m)^SaveKey=(.*)$').Groups[1].Value.Trim())
    if (-not $saveKey) { $saveKey = 0x74 }
    $markerKey = [int]([regex]::Match($text, '(?ms)^\[Markers\].*?^Key=(\d+)').Groups[1].Value)
    $newKey = 0
    foreach ($candidate in @(0x76, 0x77, 0x78, 0x79, 0x7A, 0x7B)) {
        if ($candidate -eq $saveKey -or $candidate -eq $markerKey) { continue }
        if ([NoticeInput]::TryClaim([uint32]$candidate) -eq 0) { $newKey = $candidate; break }
    }
    if (-not $newKey) { throw 'No free key for the rebind check.' }
    $screens = [System.Windows.Forms.Screen]::AllScreens
    $small = $screens | Where-Object { -not $_.Primary } | Select-Object -First 1
    if (-not $small) { $small = $screens[0] }
    $monitorIndex = [array]::IndexOf($screens, $small)
    Write-Output "save key      : 0x$('{0:X2}' -f $saveKey)"
    Write-Output "replay screen : index $monitorIndex $($small.Bounds)"

    $text = Set-IniValue $text 'ReplayBuffer' 'Enabled' '1'
    $text = Set-IniValue $text 'ReplayBuffer' 'Duration' '8'
    $text = Set-IniValue $text 'ReplayBuffer' 'FPS' '30'
    $text = Set-IniValue $text 'ReplayBuffer' 'AspectRatio' '0'
    $text = Set-IniValue $text 'ReplayBuffer' 'CaptureSource' '3'
    $text = Set-IniValue $text 'ReplayBuffer' 'MonitorIndex' "$monitorIndex"
    $text = Set-IniValue $text 'ReplayBuffer' 'MonitorId' ''
    $text = Set-IniValue $text 'Recording' 'SavePath' $saveDir
    $text = Set-IniValue $text 'Debug' 'Logging' '1'
    $text = Set-IniValue $text 'AutoClip' 'Enabled' '0'
    $text = Set-IniValue $text 'Audio' 'Enabled' '0'
    [IO.File]::WriteAllText($ini, $text, $ansi)

    $started = Get-Date
    $proc = Start-Process $Exe -WorkingDirectory $bin -PassThru
    $ready = Wait-Log $debugDir $started 'ready for saves' 45000
    if (-not $ready) { throw 'Replay buffer did not become ready within 45 s.' }
    $held = [NoticeInput]::TryClaim([uint32]$saveKey)
    $ok = (Assert-Check ($held -ne 0) 'save key held while replay is on' "RegisterHotKey error=$held") -and $ok
    if ($held -eq 0) { throw 'Save key was free while replay was on; not pressing it.' }
    $bound = [regex]::Match($ready, 'bounds=\((-?\d+),(-?\d+)\)-\((-?\d+),(-?\d+)\).*\[BOUND\]')
    if (-not $bound.Success) { throw 'No [BOUND] monitor line in the log.' }
    $cap = [NoticeCheck.U32+RECT]::new()
    $cap.Left = [int]$bound.Groups[1].Value
    $cap.Top = [int]$bound.Groups[2].Value
    $cap.Right = [int]$bound.Groups[3].Value
    $cap.Bottom = [int]$bound.Groups[4].Value
    Write-Output "capture bounds: $($cap.Left),$($cap.Top)-$($cap.Right),$($cap.Bottom)"

    $patchW = 720; $patchH = 220
    $patch = [ClickPatch]::Show(($cap.Right - $patchW), ($cap.Bottom - $patchH), $patchW, $patchH)
    Start-Sleep -Milliseconds 200

    $fgBefore = [NoticeCheck.U32]::GetForegroundWindow()
    $pressAt = Get-Date
    Send-SaveKey $saveKey
    $notice = [IntPtr]::Zero
    $appeared = $null
    while (((Get-Date) - $pressAt).TotalSeconds -lt 5) {
        $notice = Find-Notice $proc.Id
        if ($notice -ne [IntPtr]::Zero) { $appeared = Get-Date; break }
        Start-Sleep -Milliseconds 40
    }
    $ok = (Assert-Check ($notice -ne [IntPtr]::Zero) 'notice within 5s' "hwnd=$notice") -and $ok
    if ($notice -eq [IntPtr]::Zero) { throw 'No notice window; later checks need it.' }

    $parent = [NoticeCheck.U32]::GetParent($notice)
    $owner = [NoticeCheck.U32]::GetWindow($notice, $GW_OWNER)
    $pidOwner = 0
    $null = [NoticeCheck.U32]::GetWindowThreadProcessId($notice, [ref]$pidOwner)
    $ok = (Assert-Check ($parent -eq [IntPtr]::Zero -and $owner -eq [IntPtr]::Zero -and $pidOwner -eq $proc.Id) 'top-level owned by process' "parent=$parent owner=$owner pid=$pidOwner") -and $ok

    $ex = [int64][NoticeCheck.U32]::GetWindowLongPtrA($notice, $GWL_EXSTYLE)
    $hasEx = (($ex -band $WS_EX_LAYERED) -ne 0) -and (($ex -band $WS_EX_NOACTIVATE) -ne 0) -and (($ex -band $WS_EX_TRANSPARENT) -ne 0) -and (($ex -band $WS_EX_TOPMOST) -ne 0)
    $ok = (Assert-Check $hasEx 'extended style' ('0x{0:X8}' -f $ex)) -and $ok

    $affinity = 0
    $affOk = [NoticeCheck.U32]::GetWindowDisplayAffinity($notice, [ref]$affinity)
    $ok = (Assert-Check ($affOk -and $affinity -eq 0x11) 'display affinity' ('call={0} value=0x{1:X}' -f $affOk, $affinity)) -and $ok

    $fgAfter = [NoticeCheck.U32]::GetForegroundWindow()
    $ok = (Assert-Check ($fgBefore -eq $fgAfter) 'foreground unchanged' "before=$fgBefore after=$fgAfter") -and $ok

    $rect = [NoticeCheck.U32+RECT]::new()
    $null = [NoticeCheck.U32]::GetWindowRect($notice, [ref]$rect)
    Write-Output "notice rect   : $($rect.Left),$($rect.Top)-$($rect.Right),$($rect.Bottom)"
    $inside = $rect.Left -ge $cap.Left -and $rect.Top -ge $cap.Top -and $rect.Right -le $cap.Right -and $rect.Bottom -le $cap.Bottom
    $ok = (Assert-Check $inside 'notice inside capture' "capture $($cap.Left),$($cap.Top)-$($cap.Right),$($cap.Bottom)") -and $ok

    $liveShot = Join-Path $env:TEMP "lwsr-notice-live-$PID.png"
    Save-ScreenRect $rect $liveShot
    $live = Get-CenterColor $liveShot
    $copySawNotice = $live.R -lt 80 -and $live.G -lt 80 -and $live.B -lt 80
    if ($copySawNotice) {
        Copy-Item $liveShot $ShotPath -Force
        Write-Output "screenshot    : CopyFromScreen saw the notice center $($live.R),$($live.G),$($live.B); saved $ShotPath"
    } elseif (Save-NoticeFromDc $notice $ShotPath) {
        Write-Output "screenshot    : CopyFromScreen omitted the notice (center $($live.R),$($live.G),$($live.B))"
    } else {
        Write-Output "screenshot    : CopyFromScreen omitted the notice (center $($live.R),$($live.G),$($live.B)); no notice pixels saved"
    }

    $null = [NoticeInput]::SetWindowPos($notice, [IntPtr](-1), 0, 0, 0, 0, 0x0013)
    $centreX = [int](($rect.Left + $rect.Right) / 2)
    $centreY = [int](($rect.Top + $rect.Bottom) / 2)
    $patchCovers = $centreX -ge $patch.Left -and $centreX -lt $patch.Right -and $centreY -ge $patch.Top -and $centreY -lt $patch.Bottom
    $clicksBefore = $patch.Clicks
    $cursor = [NoticeInput+POINT]::new()
    $null = [NoticeInput]::GetCursorPos([ref]$cursor)
    $script:cursorSaved = $cursor
    $sent = [NoticeInput]::ClickAt($centreX, $centreY, $cursor)
    $patch.Pump(400)
    Restore-Cursor
    $clickReached = $patchCovers -and ($patch.Clicks -gt $clicksBefore)
    $ok = (Assert-Check $clickReached 'click reached the window below' "sent=$sent clicks=$($patch.Clicks) covers=$patchCovers centre=$centreX,$centreY") -and $ok

    $secondAt = $appeared.AddSeconds(1)
    while ((Get-Date) -lt $secondAt) { Start-Sleep -Milliseconds 20 }
    $startsBefore = ([regex]::Matches((Read-SharedText (Get-LatestLog $debugDir $started).FullName), 'Async save started')).Count
    Send-SaveKey $saveKey
    $startsAfter = $startsBefore
    $noticeDeadline = $appeared.AddMilliseconds(2300)
    while ((Get-Date) -lt $noticeDeadline) {
        $startsAfter = ([regex]::Matches((Read-SharedText (Get-LatestLog $debugDir $started).FullName), 'Async save started')).Count
        if ($startsAfter -gt $startsBefore) { break }
        Start-Sleep -Milliseconds 40
    }
    $secondDuringNotice = $startsAfter -gt $startsBefore
    Write-Output "second press  : $([int]((Get-Date) - $appeared).TotalMilliseconds) ms after notice; save starts $startsBefore -> $startsAfter"
    $ok = (Assert-Check $secondDuringNotice 'save started while notice was up' "starts $startsBefore -> $startsAfter") -and $ok

    $goneAt = $appeared.AddSeconds(5)
    while ((Get-Date) -lt $goneAt) { Start-Sleep -Milliseconds 40 }
    $still = Find-Notice $proc.Id
    $ok = (Assert-Check ($still -eq [IntPtr]::Zero) 'notice gone 5s later' "hwnd=$still") -and $ok

    $clipWait = [Diagnostics.Stopwatch]::StartNew()
    $clips = @()
    $savedNotices = @()
    while ($clipWait.ElapsedMilliseconds -lt 30000) {
        $logNow = Get-LatestLog $debugDir $started
        $logText = if ($logNow) { Read-SharedText $logNow.FullName } else { '' }
        $savedNotices = @([regex]::Matches($logText, 'Notice: Saved \d+ s  (\S+)'))
        $clips = @(Get-ChildItem $saveDir -Recurse -Filter '*.mp4' -ErrorAction SilentlyContinue)
        $stable = $true
        foreach ($c in $clips) {
            try { $s = [IO.File]::Open($c.FullName, 'Open', 'Read', 'None'); $s.Dispose() } catch { $stable = $false }
        }
        if ($savedNotices.Count -ge 2 -and $stable -and $clipWait.ElapsedMilliseconds -gt 1500) { break }
        Start-Sleep -Milliseconds 100
    }
    $clips = @(Get-ChildItem $saveDir -Recurse -Filter '*.mp4' | Sort-Object LastWriteTime, FullName)
    Write-Output "clips written : $($clips.Count)"
    $ok = (Assert-Check ($clips.Count -ge 1) 'a clip was written' $saveDir) -and $ok
    $byName = $null
    if ($savedNotices.Count -ge 2) {
        $secondName = $savedNotices[1].Groups[1].Value
        $byName = $clips | Where-Object { $_.Name -eq $secondName } | Select-Object -Last 1
    }
    $byTime = $null
    if ($clips.Count -ge 2 -and $clips[-1].LastWriteTime -gt $clips[0].LastWriteTime) { $byTime = $clips[-1] }
    $clip = $byName
    if (-not $clip) { $clip = $byTime }
    $how = @()
    if ($byName -and $clip -and $byName.FullName -eq $clip.FullName) { $how += "name=$($clip.Name)" }
    if ($byTime -and $clip -and $byTime.FullName -eq $clip.FullName) { $how += "write=$($clip.LastWriteTime.ToString('HH:mm:ss.fff'))" }
    if ($clips.Count -ge 2) { $how += "earlier=$($clips[0].Name) $($clips[0].LastWriteTime.ToString('HH:mm:ss.fff'))" }
    $ident = if ($how.Count) { $how -join '; ' } else { "saved notices=$($savedNotices.Count) clips=$($clips.Count)" }
    $ok = (Assert-Check ($null -ne $clip) 'clip check uses the second save' $ident) -and $ok
    if ($clip) {
        $duration = [double](ffprobe -v error -show_entries format=duration -of csv=p=0 $clip.FullName)
        $vw = 0; $vh = 0
        $wh = ffprobe -v error -select_streams v:0 -show_entries stream=width,height -of csv=p=0 $clip.FullName
        $parts = $wh -split ','
        $vw = [int]$parts[0]; $vh = [int]$parts[1]
        $cropX = $rect.Left - $cap.Left
        $cropY = $rect.Top - $cap.Top
        $cropW = $rect.Right - $rect.Left
        $cropH = $rect.Bottom - $rect.Top
        $scaleX = $vw / [double]($cap.Right - $cap.Left)
        $scaleY = $vh / [double]($cap.Bottom - $cap.Top)
        $fx = [int][math]::Round($cropX * $scaleX)
        $fy = [int][math]::Round($cropY * $scaleY)
        $fw = [int][math]::Max(2, [math]::Round($cropW * $scaleX))
        $fh = [int][math]::Max(2, [math]::Round($cropH * $scaleY))
        Write-Output "clip          : $($clip.Name) ${duration}s ${vw}x${vh} scale $([math]::Round($scaleX, 3)),$([math]::Round($scaleY, 3)) crop $fx,$fy ${fw}x${fh}"
        $inFrame = $fx -ge 0 -and $fy -ge 0 -and ($fx + $fw) -le $vw -and ($fy + $fh) -le $vh
        $ok = (Assert-Check $inFrame 'notice rect maps into the clip' "frame ${vw}x${vh}") -and $ok
        if ($inFrame) {
            $framePng = Join-Path $env:TEMP "lwsr-notice-frame-$PID.png"
            $hiddenPng = Join-Path $env:TEMP "lwsr-notice-hidden-$PID.png"
            ffmpeg -v error -y -sseof -0.25 -i $clip.FullName -frames:v 1 -vf "crop=${fw}:${fh}:${fx}:${fy}" $framePng
            if ($patch -and -not $patch.IsDisposed) { $patch.Refresh(); [Windows.Forms.Application]::DoEvents() }
            Save-ScreenRect $rect $hiddenPng
            $mad = Get-MeanAbsDiff $framePng $hiddenPng
            $frameColor = Get-CenterColor $framePng
            $hiddenColor = Get-CenterColor $hiddenPng
            Write-Output "clip compare  : mean abs diff $mad; frame center $($frameColor.R),$($frameColor.G),$($frameColor.B); hidden screen $($hiddenColor.R),$($hiddenColor.G),$($hiddenColor.B)"
            $ok = (Assert-Check ($secondDuringNotice -and $mad -le 40) 'notice absent from clip' "mean abs diff $mad (want <= 40); save during notice=$secondDuringNotice") -and $ok
        }
    }

    $control = Find-Control $proc.Id
    if ($control -eq [IntPtr]::Zero) { throw 'Control window not found.' }
    $null = [NoticeCheck.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]1013, [IntPtr]::Zero)
    $settings = [IntPtr]::Zero
    $settingsWait = [Diagnostics.Stopwatch]::StartNew()
    while ($settings -eq [IntPtr]::Zero -and $settingsWait.ElapsedMilliseconds -lt 8000) {
        foreach ($h in (Get-ProcessWindows $proc.Id)) {
            if ([NoticeCheck.U32]::GetDlgItem($h, 4006) -ne [IntPtr]::Zero) { $settings = $h; break }
        }
        Start-Sleep -Milliseconds 50
    }
    if ($settings -eq [IntPtr]::Zero) { throw 'Settings window not found.' }
    $null = [NoticeInput]::SendMessage($settings, $WM_COMMAND, [IntPtr]4006, [IntPtr]::Zero)
    $null = [NoticeInput]::SendMessage($settings, 0x100, [IntPtr]$newKey, [IntPtr]::Zero)
    $rebindPattern = "Hotkey changed to VK=0x$('{0:X2}' -f $newKey)"
    $rebindLog = Wait-Log $debugDir $started $rebindPattern 5000
    $oldAfter = [NoticeInput]::TryClaim([uint32]$saveKey)
    $newHeld = [NoticeInput]::TryClaim([uint32]$newKey)
    $ok = (Assert-Check ($null -ne $rebindLog -and $oldAfter -eq 0) 'old save key free after rebind' "log=$($null -ne $rebindLog) RegisterHotKey error=$oldAfter replay=on") -and $ok
    $ok = (Assert-Check ($newHeld -ne 0) 'new save key held after rebind' "RegisterHotKey error=$newHeld replay=on") -and $ok
    $null = [NoticeCheck.U32]::PostMessage($settings, 0x10, [IntPtr]::Zero, [IntPtr]::Zero)
    $closeWait = [Diagnostics.Stopwatch]::StartNew()
    while ($closeWait.ElapsedMilliseconds -lt 3000) {
        $settingsOpen = $false
        foreach ($h in (Get-ProcessWindows $proc.Id)) {
            if ([NoticeCheck.U32]::GetDlgItem($h, 4006) -ne [IntPtr]::Zero) { $settingsOpen = $true; break }
        }
        if (-not $settingsOpen) { break }
        Start-Sleep -Milliseconds 50
    }

    Stop-App $proc
    $proc = $null
    if ($patch) { $patch.Close(); $patch = $null }

    $text = [IO.File]::ReadAllText($ini, $ansi)
    $text = Set-IniValue $text 'ReplayBuffer' 'Enabled' '0'
    $text = Set-IniValue $text 'Recording' 'SavePath' $refuseDir
    [IO.File]::WriteAllText($ini, $text, $ansi)
    $startedOff = Get-Date
    $proc = Start-Process $Exe -WorkingDirectory $bin -PassThru
    $offReady = Wait-Log $debugDir $startedOff 'WM_DEFERRED_INIT: complete' 20000
    if (-not $offReady) { throw 'Deferred init did not finish within 20 s.' }
    Start-Sleep -Milliseconds 300
    $free = [NoticeInput]::TryClaim([uint32]$saveKey)
    $ok = (Assert-Check ($free -eq 0) 'save key free while replay is off' "RegisterHotKey error=$free") -and $ok

    if ($markerKey) {
        Send-SaveKey $markerKey
        $markerLog = Wait-Log $debugDir $startedOff 'Notice: Nothing is recording or buffering' 5000
        $ok = (Assert-Check ($null -ne $markerLog) 'marker notice when nothing is active' '') -and $ok
    } else {
        $ok = (Assert-Check $false 'marker notice when nothing is active' 'no marker key in ini') -and $ok
    }
}
finally {
    Restore-Cursor
    if ($patch) { $patch.Close() }
    Stop-App $proc
    if ($hadIni) { Copy-Item $backup $ini -Force; Remove-Item $backup -ErrorAction SilentlyContinue }
    elseif (Test-Path $ini) { Remove-Item $ini -Force }
    Remove-Item $saveDir, $refuseDir -Recurse -Force -ErrorAction SilentlyContinue
    if ($gate) { $gate.ReleaseMutex(); $gate.Dispose() }
}

if ($ok) { Write-Output 'RESULT: PASS'; exit 0 }
Write-Output 'RESULT: FAIL'
exit 1
