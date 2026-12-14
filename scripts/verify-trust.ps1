<#
Drives lwsr.exe through the trust fixes and prints PASS or FAIL for each.
Restores bin\lwsr_config.ini afterwards. Takes the same machine-wide mutex as
scripts\probe-app.ps1. Does not restart Explorer.

Every window this script moves, focuses, or closes belongs to a process it
started, or to the lwsr.exe it started. It does not look up another program
by process name or window title.
#>
param(
    [string]$Exe = "$PSScriptRoot\..\bin\lwsr.exe"
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type -Namespace Trust -Name U32 -MemberDefinition @'
[DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, System.IntPtr lp);
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(System.IntPtr h, out uint pid);
[DllImport("user32.dll")] public static extern System.IntPtr GetDlgItem(System.IntPtr h, int id);
[DllImport("user32.dll")] public static extern bool PostMessage(System.IntPtr h, uint msg, System.IntPtr w, System.IntPtr l);
[DllImport("user32.dll")] public static extern System.IntPtr SendMessage(System.IntPtr h, uint msg, System.IntPtr w, System.IntPtr l);
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern System.IntPtr SendMessageW(System.IntPtr h, uint msg, System.IntPtr w, string l);
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowTextW(System.IntPtr h, System.Text.StringBuilder s, int n);
[DllImport("user32.dll")] public static extern bool IsWindowVisible(System.IntPtr h);
[DllImport("user32.dll")] public static extern bool SetForegroundWindow(System.IntPtr h);
[DllImport("user32.dll")] public static extern System.IntPtr GetForegroundWindow();
[DllImport("user32.dll")] public static extern bool AttachThreadInput(uint a, uint b, bool attach);
[DllImport("user32.dll")] public static extern bool BringWindowToTop(System.IntPtr h);
[DllImport("user32.dll")] public static extern bool ShowWindow(System.IntPtr h, int n);
[DllImport("user32.dll")] public static extern bool GetWindowRect(System.IntPtr h, out RECT r);
[DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, System.UIntPtr extra);
[DllImport("user32.dll")] public static extern uint RegisterWindowMessage(string name);
[DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
[DllImport("user32.dll")] public static extern void SwitchToThisWindow(System.IntPtr h, bool altTab);
[DllImport("user32.dll")] public static extern System.IntPtr GetWindow(System.IntPtr h, uint cmd);
[DllImport("user32.dll", EntryPoint = "GetWindowLongPtrW")] public static extern System.IntPtr GetWindowLongPtr(System.IntPtr h, int n);
[DllImport("user32.dll")] public static extern bool SetWindowPos(System.IntPtr h, System.IntPtr after, int x, int y, int cx, int cy, uint flags);
[DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassName(System.IntPtr h, System.Text.StringBuilder s, int n);
public delegate bool EnumProc(System.IntPtr h, System.IntPtr lp);
public struct RECT { public int Left, Top, Right, Bottom; }
'@
Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public static class TrustMonitors {
    public delegate bool Proc(IntPtr h, IntPtr hdc, ref RECT r, IntPtr data);
    [StructLayout(LayoutKind.Sequential)]
    public struct RECT { public int Left, Top, Right, Bottom; }
    [DllImport("user32.dll")] public static extern bool EnumDisplayMonitors(IntPtr hdc, IntPtr clip, Proc proc, IntPtr data);
    static List<RECT> items = new List<RECT>();
    public static bool Callback(IntPtr h, IntPtr hdc, ref RECT r, IntPtr data) { items.Add(r); return true; }
    public static RECT[] All() {
        items = new List<RECT>();
        EnumDisplayMonitors(IntPtr.Zero, IntPtr.Zero, Callback, IntPtr.Zero);
        return items.ToArray();
    }
}
'@
Add-Type -Namespace TrustProc -Name N -MemberDefinition @'
[StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
public struct STARTUPINFO {
    public int cb;
    public string lpReserved;
    public string lpDesktop;
    public string lpTitle;
    public int dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
    public short wShowWindow, cbReserved2;
    public System.IntPtr lpReserved2, hStdInput, hStdOutput, hStdError;
}
[StructLayout(LayoutKind.Sequential)]
public struct PROCESS_INFORMATION {
    public System.IntPtr hProcess, hThread;
    public int dwProcessId, dwThreadId;
}
[DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
public static extern bool CreateProcess(string app, string cmd, System.IntPtr pa, System.IntPtr ta, bool inherit, uint flags, System.IntPtr env, string dir, ref STARTUPINFO si, out PROCESS_INFORMATION pi);
[DllImport("kernel32.dll")] public static extern bool CloseHandle(System.IntPtr h);
'@
$null = [Trust.U32]::SetProcessDPIAware()

$WM_COMMAND = 0x111
$WM_KEYDOWN = 0x100
$WM_HOTKEY = 0x0312
$WM_SYSCOMMAND = 0x0112
$WM_SETTEXT = 0x000C
$SC_CLOSE = 0xF060
$CB_GETCURSEL = 0x147
$GW_OWNER = 4
$GWL_EXSTYLE = -20
$WS_EX_TOOLWINDOW = 0x80
$ID_MODE_AREA = 1001
$ID_BTN_CLOSE = 1005
$ID_BTN_SETTINGS = 1013
$ID_EDT_PATH = 1011
$ID_CMB_HOURS = 1016
$ID_CMB_MINUTES = 1017
$ID_CMB_SECONDS = 1018
$ID_BTN_MINIMIZE = 1020
$ID_TRAY_OPEN_CLIPS = 6003
$VK_ESCAPE = 0x1B
$HOTKEY_REPLAY_SAVE = 1

$fails = [System.Collections.Generic.List[string]]::new()
$children = [System.Collections.Generic.List[System.Diagnostics.Process]]::new()
function Write-Check([string]$name, [bool]$ok, [string]$detail) {
    if ($ok) { Write-Output "PASS $name $detail" }
    else { Write-Output "FAIL $name $detail"; $script:fails.Add("$name $detail") }
}
function Get-ProcessWindows([int]$processId) {
    $found = [System.Collections.Generic.List[IntPtr]]::new()
    $null = [Trust.U32]::EnumWindows({ param($h, $lp)
        $owner = 0
        [void][Trust.U32]::GetWindowThreadProcessId($h, [ref]$owner)
        if ($owner -eq $processId) { $found.Add($h) }
        $true }, [IntPtr]::Zero)
    $found
}
function Get-ClassName([IntPtr]$hwnd) {
    $sb = [Text.StringBuilder]::new(128)
    [void][Trust.U32]::GetClassName($hwnd, $sb, 128)
    $sb.ToString()
}
function Find-WindowWithControl([int]$processId, [int]$controlId) {
    Get-ProcessWindows $processId | Where-Object { [Trust.U32]::GetDlgItem($_, $controlId) -ne [IntPtr]::Zero } | Select-Object -First 1
}
function Find-ByClass([int]$processId, [string]$className) {
    Get-ProcessWindows $processId | Where-Object { (Get-ClassName $_) -eq $className } | Select-Object -First 1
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
    $lines -join "`r`n"
}
function Get-IniValue([string]$text, [string]$key) {
    [regex]::Match($text, "(?m)^$key=(.*)$").Groups[1].Value.Trim()
}
function Read-LogText([string]$dir, [datetime]$since) {
    $log = Get-ChildItem $dir -Filter 'lwsr_log_*.txt' -ErrorAction SilentlyContinue |
        Where-Object LastWriteTime -ge $since.AddSeconds(-2) |
        Sort-Object LastWriteTime | Select-Object -Last 1
    if (-not $log) { return '' }
    $fs = [IO.File]::Open($log.FullName, 'Open', 'Read', 'ReadWrite')
    $sr = [IO.StreamReader]::new($fs)
    $text = $sr.ReadToEnd()
    $sr.Dispose()
    $text
}
function Wait-Log([string]$dir, [datetime]$since, [string]$pattern, [int]$timeoutMs) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $timeoutMs) {
        $text = Read-LogText $dir $since
        if ($text -match $pattern) { return $true }
        Start-Sleep -Milliseconds 100
    }
    $false
}
function Focus-CreatedWindow([IntPtr]$hwnd) {
    $ok = $false
    for ($try = 0; $try -lt 20 -and -not $ok; $try++) {
        [void][Trust.U32]::ShowWindow($hwnd, 5)
        [void][Trust.U32]::BringWindowToTop($hwnd)
        [Trust.U32]::SwitchToThisWindow($hwnd, $true)
        $fg = [Trust.U32]::GetForegroundWindow()
        $fgPid = 0
        $fgThread = [Trust.U32]::GetWindowThreadProcessId($fg, [ref]$fgPid)
        $me = [Trust.U32]::GetCurrentThreadId()
        $attached = $false
        if ($fgThread -ne 0 -and $fgThread -ne $me) {
            $attached = [Trust.U32]::AttachThreadInput($fgThread, $me, $true)
        }
        [void][Trust.U32]::SetForegroundWindow($hwnd)
        if ($attached) { [void][Trust.U32]::AttachThreadInput($fgThread, $me, $false) }
        Start-Sleep -Milliseconds 80
        $ok = [Trust.U32]::GetForegroundWindow() -eq $hwnd
    }
    return $ok
}
function Stop-OurProcess([System.Diagnostics.Process]$proc) {
    if (-not $proc) { return }
    try { $proc.Refresh() } catch { return }
    if ($proc.HasExited) { return }
    Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
}
function Close-OurLwsr([System.Diagnostics.Process]$proc) {
    if (-not $proc -or $proc.HasExited) { return }
    $control = Find-WindowWithControl $proc.Id $ID_BTN_CLOSE
    if ($control) { [void][Trust.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_CLOSE, [IntPtr]::Zero) }
    if (-not $proc.WaitForExit(15000)) {
        Stop-Process -Id $proc.Id -Force
        Write-Output "WARN closed lwsr pid=$($proc.Id) with Stop-Process after the close button timed out"
    }
}
function Get-WindowRect([IntPtr]$hwnd) {
    $r = New-Object Trust.U32+RECT
    if (-not [Trust.U32]::GetWindowRect($hwnd, [ref]$r)) { return $null }
    $r
}
function Test-RectsIntersect($a, $b) {
    if (-not $a -or -not $b) { return $false }
    $left = [Math]::Max($a.Left, $b.Left)
    $top = [Math]::Max($a.Top, $b.Top)
    $right = [Math]::Min($a.Right, $b.Right)
    $bottom = [Math]::Min($a.Bottom, $b.Bottom)
    return ($right -gt $left -and $bottom -gt $top)
}
function Get-CaptureCrop($mon, [int]$aspect) {
    $table = @{
        1 = @(16, 9); 2 = @(9, 16); 3 = @(1, 1); 4 = @(4, 5)
        5 = @(16, 10); 6 = @(4, 3); 7 = @(21, 9); 8 = @(32, 9)
    }
    if (-not $table.ContainsKey($aspect)) {
        return [pscustomobject]@{ Left = $mon.Left; Top = $mon.Top; Right = $mon.Right; Bottom = $mon.Bottom }
    }
    $rw = $table[$aspect][0]
    $rh = $table[$aspect][1]
    $sw = $mon.Right - $mon.Left
    $sh = $mon.Bottom - $mon.Top
    if (($sw * $rh) -gt ($sh * $rw)) {
        $rectH = $sh
        $rectW = [int](($rectH * $rw) / $rh)
    } else {
        $rectW = $sw
        $rectH = [int](($rectW * $rh) / $rw)
    }
    $rectW = $rectW - ($rectW % 2)
    $rectH = $rectH - ($rectH % 2)
    $left = $mon.Left + [int](($sw - $rectW) / 2)
    $top = $mon.Top + [int](($sh - $rectH) / 2)
    return [pscustomobject]@{ Left = $left; Top = $top; Right = ($left + $rectW); Bottom = ($top + $rectH) }
}
function Find-WindowAt([int]$processId, [int]$x, [int]$y) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt 15000) {
        foreach ($h in @(Get-ProcessWindows $processId)) {
            if (-not [Trust.U32]::IsWindowVisible($h)) { continue }
            $r = Get-WindowRect $h
            if ($r -and [Math]::Abs($r.Left - $x) -le 16 -and [Math]::Abs($r.Top - $y) -le 16) { return $h }
        }
        Start-Sleep -Milliseconds 50
    }
    $null
}
function Start-NamedWindow([string]$name, [int]$x, [int]$y, [int]$w, [int]$h, [string]$kind, [int]$takeFocus = 0) {
    $exe = Join-Path $script:helperDir "$name.exe"
    if (-not (Test-Path $exe)) { Copy-Item $script:psExe $exe -Force }
    $si = New-Object TrustProc.N+STARTUPINFO
    $si.cb = [Runtime.InteropServices.Marshal]::SizeOf($si)
    $pi = New-Object TrustProc.N+PROCESS_INFORMATION
    $cmd = "`"$exe`" -NoProfile -STA -File `"$script:helperScript`" $x $y $w $h $kind $takeFocus"
    # New console and process group, so a Ctrl+C in this script cannot kill the window.
    $created = [TrustProc.N]::CreateProcess($exe, $cmd, [IntPtr]::Zero, [IntPtr]::Zero, $false, 0x08000200, [IntPtr]::Zero, $script:helperDir, [ref]$si, [ref]$pi)
    if (-not $created) { throw "CreateProcess $name failed err=$([Runtime.InteropServices.Marshal]::GetLastWin32Error())" }
    [void][TrustProc.N]::CloseHandle($pi.hThread)
    [void][TrustProc.N]::CloseHandle($pi.hProcess)
    $p = Get-Process -Id $pi.dwProcessId
    $script:children.Add($p)
    $hwnd = Find-WindowAt $p.Id $x $y
    if (-not $hwnd) {
        $p.Refresh()
        throw "window for $name pid=$($p.Id) exited=$($p.HasExited) code=$($p.ExitCode) at $x,$y"
    }
    [pscustomobject]@{ Proc = $p; Hwnd = $hwnd; Name = $name }
}
function Raise-OurWindow([IntPtr]$hwnd) {
    # NOSIZE | NOMOVE | NOACTIVATE. Puts a window we created above other apps without focusing it.
    [void][Trust.U32]::SetWindowPos($hwnd, [IntPtr](-1), 0, 0, 0, 0, 0x0013)
}
function Stop-NamedWindows() {
    foreach ($p in @($script:children)) { Stop-OurProcess $p }
    $script:children.Clear()
}
function Get-LastResolve([string]$text) {
    $found = [regex]::Matches($text, "Manual clip resolve: buffer_monitor=(-?\d+) capture=(\S+) foreground='([^']*)' top='([^']*)' chosen='([^']*)' source=(\S+)")
    if ($found.Count -eq 0) { return $null }
    $m = $found[$found.Count - 1]
    [pscustomobject]@{
        Monitor = $m.Groups[1].Value
        Capture = $m.Groups[2].Value
        Foreground = $m.Groups[3].Value
        Top = $m.Groups[4].Value
        Chosen = $m.Groups[5].Value
        Source = $m.Groups[6].Value
    }
}
function Invoke-ReplaySave([IntPtr]$control, [string]$logDir, [datetime]$since, [string]$saveDir) {
    $beforeText = Read-LogText $logDir $since
    $before = @(Get-ChildItem $saveDir -Recurse -Filter '*.mp4' -ErrorAction SilentlyContinue).Count
    $beforeResolve = ([regex]::Matches($beforeText, 'Manual clip resolve:')).Count
    $beforeComplete = ([regex]::Matches($beforeText, 'WM_REPLAY_SAVE_COMPLETE received: success=1')).Count
    [void][Trust.U32]::PostMessage($control, $WM_HOTKEY, [IntPtr]$HOTKEY_REPLAY_SAVE, [IntPtr]::Zero)
    $clip = $null
    $resolve = $null
    $complete = $false
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt 20000) {
        $text = Read-LogText $logDir $since
        $resolveCount = ([regex]::Matches($text, 'Manual clip resolve:')).Count
        if ($resolveCount -gt $beforeResolve) { $resolve = Get-LastResolve $text }
        $complete = ([regex]::Matches($text, 'WM_REPLAY_SAVE_COMPLETE received: success=1')).Count -gt $beforeComplete
        $now = @(Get-ChildItem $saveDir -Recurse -Filter '*.mp4' -ErrorAction SilentlyContinue)
        if ($now.Count -gt $before) {
            $candidate = $now | Sort-Object LastWriteTime | Select-Object -Last 1
            try {
                $stream = [IO.File]::Open($candidate.FullName, 'Open', 'Read', 'None')
                $stream.Dispose()
                $clip = $candidate
            } catch { }
        }
        if ($clip -and $resolve -and $complete) { break }
        Start-Sleep -Milliseconds 80
    }
    [pscustomobject]@{ Clip = $clip; Resolve = $resolve }
}
function Get-ClipFolder([System.IO.FileInfo]$clip, [string]$saveDir) {
    if (-not $clip) { return '' }
    if ((Split-Path $clip.FullName -Parent) -eq $saveDir) { return '' }
    Split-Path (Split-Path $clip.FullName -Parent) -Leaf
}

$Exe = (Resolve-Path $Exe).Path
$bin = Split-Path $Exe
$ini = Join-Path $bin 'lwsr_config.ini'
$gate = [Threading.Mutex]::new($false, 'Global\lwsr-app-driver')
try { if (-not $gate.WaitOne([TimeSpan]::FromMinutes(30))) { throw 'Another script is still driving lwsr.exe.' } }
catch [Threading.AbandonedMutexException] { }
if (Get-Process lwsr -ErrorAction SilentlyContinue) { throw 'lwsr.exe is already running; close it first.' }

$ansi = [Text.Encoding]::GetEncoding([cultureinfo]::CurrentCulture.TextInfo.ANSICodePage)
$backup = "$ini.trust-backup"
$hadIni = Test-Path $ini
if ($hadIni) { Copy-Item $ini $backup -Force }
$saveDir = Join-Path $env:TEMP "lwsr-trust-$PID"
$iconDir = Join-Path $env:TEMP "lwsr-trust-icon-$PID"
$helperDir = Join-Path $env:TEMP "lwsr-trust-helpers-$PID"
$psExe = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
$null = New-Item -ItemType Directory -Force $saveDir, $helperDir
$helperScript = Join-Path $helperDir 'window.ps1'
@'
param([int]$X, [int]$Y, [int]$W, [int]$H, [string]$Kind, [int]$TakeFocus = 0)
Add-Type -AssemblyName System.Windows.Forms
Add-Type -Namespace TrustWin -Name U -MemberDefinition @"
[DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
[DllImport("user32.dll")] public static extern bool SetForegroundWindow(System.IntPtr h);
[DllImport("user32.dll")] public static extern void SwitchToThisWindow(System.IntPtr h, bool altTab);
"@
[void][TrustWin.U]::SetProcessDPIAware()
$owner = $null
if ($Kind -eq 'owned') {
    $owner = New-Object System.Windows.Forms.Form
    $owner.ShowInTaskbar = $false
    $owner.FormBorderStyle = [System.Windows.Forms.FormBorderStyle]::FixedToolWindow
    $owner.StartPosition = 'Manual'
    $owner.Location = New-Object System.Drawing.Point(-32000, -32000)
    $owner.Size = New-Object System.Drawing.Size(10, 10)
    $owner.Text = 'owner'
    $owner.Show()
}
$f = New-Object System.Windows.Forms.Form
if ($owner) { $f.Owner = $owner }
$f.Text = $Kind
$f.StartPosition = 'Manual'
$f.Location = New-Object System.Drawing.Point($X, $Y)
$f.Size = New-Object System.Drawing.Size($W, $H)
if ($Kind -eq 'tool') {
    $f.FormBorderStyle = [System.Windows.Forms.FormBorderStyle]::FixedToolWindow
    $f.TopMost = $true
    $f.ShowInTaskbar = $false
} else {
    $f.FormBorderStyle = [System.Windows.Forms.FormBorderStyle]::None
    $f.ShowInTaskbar = $true
}
$f.Show()
if ($TakeFocus -eq 1) {
    $until = [DateTime]::UtcNow.AddSeconds(3)
    while ([DateTime]::UtcNow -lt $until) {
        [TrustWin.U]::SwitchToThisWindow($f.Handle, $true)
        [void][TrustWin.U]::SetForegroundWindow($f.Handle)
        [System.Windows.Forms.Application]::DoEvents()
        Start-Sleep -Milliseconds 40
    }
}
while (-not $f.IsDisposed) {
    [System.Windows.Forms.Application]::DoEvents()
    Start-Sleep -Milliseconds 50
}
'@ | Set-Content -Path $helperScript -Encoding ASCII
$proc = $null
try {
    $text = if ($hadIni) { [IO.File]::ReadAllText($ini, $ansi) } else { '' }
    $monitorIndex = [int](Get-IniValue $text 'MonitorIndex')
    $aspect = [int](Get-IniValue $text 'AspectRatio')
    $text = Set-IniValue $text 'Recording' 'MaxSeconds' '0'
    $text = Set-IniValue $text 'Recording' 'SavePath' $saveDir
    $text = Set-IniValue $text 'ReplayBuffer' 'Enabled' '1'
    $text = Set-IniValue $text 'Debug' 'Logging' '1'
    $text = Set-IniValue $text 'AutoClip' 'Enabled' '0'
    [IO.File]::WriteAllText($ini, $text, $ansi)

    $started = Get-Date
    $proc = Start-Process $Exe -WorkingDirectory $bin -PassThru
    $logDir = Join-Path $bin 'Debug'
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $control = $null
    while (-not $control -and $sw.ElapsedMilliseconds -lt 15000) {
        $control = Find-WindowWithControl $proc.Id $ID_BTN_SETTINGS
        if ($control -and -not [Trust.U32]::IsWindowVisible($control)) { $control = $null }
        if (-not $control) { Start-Sleep -Milliseconds 40 }
    }
    if (-not $control) { throw 'control window did not appear' }

    [void][Trust.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_SETTINGS, [IntPtr]::Zero)
    $settings = $null
    $sw.Restart()
    while (-not $settings -and $sw.ElapsedMilliseconds -lt 5000) {
        $settings = Find-ByClass $proc.Id 'LWSRSettings'
        if (-not $settings) { Start-Sleep -Milliseconds 40 }
    }
    $hours = -1; $mins = -1; $secs = -1
    if ($settings) {
        $hours = [int][Trust.U32]::SendMessage([Trust.U32]::GetDlgItem($settings, $ID_CMB_HOURS), $CB_GETCURSEL, [IntPtr]::Zero, [IntPtr]::Zero)
        $mins = [int][Trust.U32]::SendMessage([Trust.U32]::GetDlgItem($settings, $ID_CMB_MINUTES), $CB_GETCURSEL, [IntPtr]::Zero, [IntPtr]::Zero)
        $secs = [int][Trust.U32]::SendMessage([Trust.U32]::GetDlgItem($settings, $ID_CMB_SECONDS), $CB_GETCURSEL, [IntPtr]::Zero, [IntPtr]::Zero)
    }
    [void][Trust.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_SETTINGS, [IntPtr]::Zero)
    $sw.Restart()
    while ($settings -and [Trust.U32]::IsWindowVisible($settings) -and $sw.ElapsedMilliseconds -lt 5000) {
        Start-Sleep -Milliseconds 40
    }
    Start-Sleep -Milliseconds 300
    $maxAfter = Get-IniValue ([IO.File]::ReadAllText($ini, $ansi)) 'MaxSeconds'
    Write-Check 'time-limit' ($settings -and $hours -eq 0 -and $mins -eq 0 -and $secs -eq 0 -and $maxAfter -eq '0') "ui=$hours h $mins m $secs s ini=MaxSeconds=$maxAfter"

    $ready = Wait-Log $logDir $started 'ready for saves' 30000
    if (-not $ready) { throw 'replay buffer did not become ready' }

    [void][Trust.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_MODE_AREA, [IntPtr]::Zero)
    $overlay = $null
    $sw.Restart()
    while (-not $overlay -and $sw.ElapsedMilliseconds -lt 4000) {
        $candidate = Find-ByClass $proc.Id 'LWSROverlay'
        if ($candidate -and [Trust.U32]::IsWindowVisible($candidate)) { $overlay = $candidate }
        else { Start-Sleep -Milliseconds 40 }
    }
    if (-not $overlay) { throw 'selection window did not appear' }
    $fg = [IntPtr]::Zero
    for ($i = 0; $i -lt 8; $i++) {
        if (Focus-CreatedWindow $overlay) { $fg = $overlay; break }
        Start-Sleep -Milliseconds 80
        $fg = [Trust.U32]::GetForegroundWindow()
        if ($fg -eq $overlay) { break }
    }
    $statusBefore = ([regex]::Matches((Read-LogText $logDir $started), 'Status: ')).Count
    $escDelivery = 'key'
    if ($fg -eq $overlay) {
        [Trust.U32]::keybd_event([byte]$VK_ESCAPE, 0, 0, [UIntPtr]::Zero)
        [Trust.U32]::keybd_event([byte]$VK_ESCAPE, 0, 2, [UIntPtr]::Zero)
    } else {
        $escDelivery = 'sendmessage'
        [void][Trust.U32]::SendMessage($overlay, $WM_KEYDOWN, [IntPtr]$VK_ESCAPE, [IntPtr]::Zero)
    }
    $sw.Restart()
    $escExited = $false
    while ($sw.ElapsedMilliseconds -lt 6000) {
        $proc.Refresh()
        if ($proc.HasExited) { $escExited = $true; break }
        Start-Sleep -Milliseconds 100
    }
    $overlayHidden = -not $escExited -and -not [Trust.U32]::IsWindowVisible($overlay)
    $statusAfterEsc = $false
    if (-not $escExited) {
        $sw.Restart()
        while (-not $statusAfterEsc -and $sw.ElapsedMilliseconds -lt 15000) {
            $statusNow = ([regex]::Matches((Read-LogText $logDir $started), 'Status: ')).Count
            if ($statusNow -gt $statusBefore) { $statusAfterEsc = $true } else { Start-Sleep -Milliseconds 200 }
        }
    }
    Write-Check 'esc' (-not $escExited -and -not $proc.HasExited -and $overlayHidden -and $statusAfterEsc) "delivery=$escDelivery alive=$(-not $proc.HasExited) overlay_hidden=$overlayHidden status_after_esc=$statusAfterEsc"

    if (-not $proc.HasExited) {
        [void][Trust.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_MODE_AREA, [IntPtr]::Zero)
        $overlay = $null
        $sw.Restart()
        while (-not $overlay -and $sw.ElapsedMilliseconds -lt 4000) {
            $candidate = Find-ByClass $proc.Id 'LWSROverlay'
            if ($candidate -and [Trust.U32]::IsWindowVisible($candidate)) { $overlay = $candidate }
            else { Start-Sleep -Milliseconds 40 }
        }
        $statusBeforeClose = ([regex]::Matches((Read-LogText $logDir $started), 'Status: ')).Count
        if ($overlay) {
            [void][Trust.U32]::PostMessage($overlay, $WM_SYSCOMMAND, [IntPtr]$SC_CLOSE, [IntPtr]::Zero)
        }
        $sw.Restart()
        $closeExited = $false
        while ($sw.ElapsedMilliseconds -lt 6000) {
            $proc.Refresh()
            if ($proc.HasExited) { $closeExited = $true; break }
            Start-Sleep -Milliseconds 100
        }
        $overlayHiddenAfterClose = $overlay -and -not $closeExited -and -not [Trust.U32]::IsWindowVisible($overlay)
        $statusAfterClose = $false
        if (-not $closeExited) {
            $sw.Restart()
            while (-not $statusAfterClose -and $sw.ElapsedMilliseconds -lt 15000) {
                $statusNow = ([regex]::Matches((Read-LogText $logDir $started), 'Status: ')).Count
                if ($statusNow -gt $statusBeforeClose) { $statusAfterClose = $true } else { Start-Sleep -Milliseconds 200 }
            }
        }
        Write-Check 'altf4' ($overlay -and -not $closeExited -and -not $proc.HasExited -and $overlayHiddenAfterClose -and $statusAfterClose) "alive=$(-not $proc.HasExited) overlay_hidden=$overlayHiddenAfterClose status_after_close=$statusAfterClose"
    } else {
        Write-Check 'altf4' $false 'skipped because the process had exited'
    }

    if (-not $proc.HasExited) {
        $taskbarMsg = [Trust.U32]::RegisterWindowMessage('TaskbarCreated')
        [void][Trust.U32]::SendMessage($control, $taskbarMsg, [IntPtr]::Zero, [IntPtr]::Zero)
        $readded = Wait-Log $logDir $started 'TaskbarCreated: tray icon added again' 5000
        Write-Check 'taskbar-created' $readded 'log line after SendMessage of registered TaskbarCreated. A real Explorer restart was not run.'
    } else {
        Write-Check 'taskbar-created' $false 'skipped because the process had exited'
    }

    if (-not $proc.HasExited) {
        [void][Trust.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_MINIMIZE, [IntPtr]::Zero)
        $sw.Restart()
        while ([Trust.U32]::IsWindowVisible($control) -and $sw.ElapsedMilliseconds -lt 4000) { Start-Sleep -Milliseconds 40 }
        $hidden = -not [Trust.U32]::IsWindowVisible($control)
        $second = Start-Process $Exe -WorkingDirectory $bin -PassThru
        $secondExited = $second.WaitForExit(10000)
        $sw.Restart()
        $shown = $false
        while (-not $shown -and $sw.ElapsedMilliseconds -lt 5000) {
            $shown = [Trust.U32]::IsWindowVisible($control)
            if (-not $shown) { Start-Sleep -Milliseconds 40 }
        }
        $proc.Refresh()
        $secondCode = if ($secondExited) { $second.ExitCode } else { -1 }
        Write-Check 'second-launch' ($hidden -and $secondExited -and $secondCode -eq 0 -and -not $proc.HasExited -and $shown) "minimized=$hidden second_exit=$secondCode first_alive=$(-not $proc.HasExited) control_visible=$shown"
    } else {
        Write-Check 'second-launch' $false 'skipped because the process had exited'
    }

    if (-not $proc.HasExited) {
        $mons = [TrustMonitors]::All()
        if ($monitorIndex -lt 0 -or $monitorIndex -ge $mons.Length) { throw "monitor index $monitorIndex is outside EnumDisplayMonitors count $($mons.Length)" }
        $mon = $mons[$monitorIndex]
        $crop = Get-CaptureCrop $mon $aspect
        $sideW = 280
        $sideH = 360
        $sideX = $null
        if (($crop.Left - $mon.Left) -ge ($sideW + 80)) { $sideX = $mon.Left + 40 }
        elseif (($mon.Right - $crop.Right) -ge ($sideW + 80)) { $sideX = $crop.Right + 40 }
        $sideY = $crop.Top + 80
        $inX = $crop.Left + 180
        $inY = $crop.Top + 100
        if ($null -eq $sideX) {
            Write-Check 'clip-owned' $false "no side strip outside crop $($crop.Left),$($crop.Top)-$($crop.Right),$($crop.Bottom)"
            Write-Check 'clip-strip' $false 'no side strip'
            Write-Check 'clip-tool' $false 'no side strip'
        } else {
            $decoy = Start-NamedWindow 'DecoyBehind' $inX $inY 700 420 'normal'
            $owned = Start-NamedWindow 'OwnedGame' ($inX + 40) ($inY + 30) 640 380 'owned' 1
            $ownedOwner = [Trust.U32]::GetWindow($owned.Hwnd, $GW_OWNER)
            $focused = Focus-CreatedWindow $owned.Hwnd
            $saved = Invoke-ReplaySave $control $logDir $started $saveDir
            $folder = Get-ClipFolder $saved.Clip $saveDir
            $ownedOk = $ownedOwner -ne [IntPtr]::Zero -and $focused -and $saved.Resolve -and $saved.Resolve.Chosen -eq 'OwnedGame' -and $saved.Resolve.Source -eq 'foreground' -and $folder -eq 'OwnedGame'
            Write-Check 'clip-owned' $ownedOk "ownerNull=$($ownedOwner -eq [IntPtr]::Zero) focused=$focused chosen=$(if ($saved.Resolve) { $saved.Resolve.Chosen } else { '<none>' }) source=$(if ($saved.Resolve) { $saved.Resolve.Source } else { '<none>' }) folder=$folder file=$(if ($saved.Clip) { $saved.Clip.Name } else { '<none>' })"
            Stop-NamedWindows

            $inside = Start-NamedWindow 'CropGame' $inX $inY 800 480 'normal'
            $side = Start-NamedWindow 'SideChat' $sideX $sideY $sideW $sideH 'normal' 1
            $sideRect = Get-WindowRect $side.Hwnd
            $insideRect = Get-WindowRect $inside.Hwnd
            Raise-OurWindow $inside.Hwnd
            $focused = Focus-CreatedWindow $side.Hwnd
            $saved = Invoke-ReplaySave $control $logDir $started $saveDir
            $folder = Get-ClipFolder $saved.Clip $saveDir
            $logged = $null
            if ($saved.Resolve -and $saved.Resolve.Capture -match '^(-?\d+),(-?\d+),(-?\d+),(-?\d+)$') {
                $logged = [pscustomobject]@{ Left = [int]$Matches[1]; Top = [int]$Matches[2]; Right = [int]$Matches[3]; Bottom = [int]$Matches[4] }
            }
            $sideOutside = $logged -and -not (Test-RectsIntersect $sideRect $logged)
            $insideHits = $logged -and (Test-RectsIntersect $insideRect $logged)
            $stripOk = $focused -and $sideOutside -and $insideHits -and $saved.Resolve.Foreground -eq 'SideChat' -and $saved.Resolve.Chosen -eq 'CropGame' -and $saved.Resolve.Source -eq 'visible-window' -and $folder -eq 'CropGame'
            Write-Check 'clip-strip' $stripOk "focused=$focused sideOutside=$sideOutside insideHits=$insideHits foreground=$(if ($saved.Resolve) { $saved.Resolve.Foreground } else { '<none>' }) chosen=$(if ($saved.Resolve) { $saved.Resolve.Chosen } else { '<none>' }) source=$(if ($saved.Resolve) { $saved.Resolve.Source } else { '<none>' }) capture=$(if ($saved.Resolve) { $saved.Resolve.Capture } else { '<none>' }) folder=$folder"
            Stop-NamedWindows

            $inside = Start-NamedWindow 'CropGame' $inX $inY 800 480 'normal'
            $tool = Start-NamedWindow 'ToolOver' ($inX + 60) ($inY + 40) 360 220 'tool'
            $side = Start-NamedWindow 'SideChat' $sideX $sideY $sideW $sideH 'normal' 1
            $toolEx = [int64][Trust.U32]::GetWindowLongPtr($tool.Hwnd, $GWL_EXSTYLE)
            Raise-OurWindow $inside.Hwnd
            Raise-OurWindow $tool.Hwnd
            $focused = Focus-CreatedWindow $side.Hwnd
            $saved = Invoke-ReplaySave $control $logDir $started $saveDir
            $folder = Get-ClipFolder $saved.Clip $saveDir
            $toolOk = (($toolEx -band $WS_EX_TOOLWINDOW) -ne 0) -and $focused -and $saved.Resolve -and $saved.Resolve.Chosen -eq 'CropGame' -and $saved.Resolve.Chosen -ne 'ToolOver' -and $saved.Resolve.Foreground -eq 'SideChat' -and $folder -eq 'CropGame'
            Write-Check 'clip-tool' $toolOk "toolStyle=$((($toolEx -band $WS_EX_TOOLWINDOW) -ne 0)) focused=$focused foreground=$(if ($saved.Resolve) { $saved.Resolve.Foreground } else { '<none>' }) top=$(if ($saved.Resolve) { $saved.Resolve.Top } else { '<none>' }) chosen=$(if ($saved.Resolve) { $saved.Resolve.Chosen } else { '<none>' }) source=$(if ($saved.Resolve) { $saved.Resolve.Source } else { '<none>' }) folder=$folder"
            Stop-NamedWindows
        }
    } else {
        Write-Check 'clip-owned' $false 'skipped because the process had exited'
        Write-Check 'clip-strip' $false 'skipped because the process had exited'
        Write-Check 'clip-tool' $false 'skipped because the process had exited'
    }

    if (-not $proc.HasExited) {
        $openParent = Join-Path $env:TEMP "lwsr-trust-open-$PID"
        $missing = Join-Path $openParent 'clips'
        $null = New-Item -ItemType Directory -Force $openParent
        if (Test-Path $missing) { Remove-Item $missing -Recurse -Force }
        [void][Trust.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_SETTINGS, [IntPtr]::Zero)
        $settings = $null
        $sw.Restart()
        while (-not $settings -and $sw.ElapsedMilliseconds -lt 5000) {
            $settings = Find-ByClass $proc.Id 'LWSRSettings'
            if (-not $settings) { Start-Sleep -Milliseconds 40 }
        }
        $pathEdit = if ($settings) { [Trust.U32]::GetDlgItem($settings, $ID_EDT_PATH) } else { [IntPtr]::Zero }
        $pathRead = ''
        if ($pathEdit -ne [IntPtr]::Zero) {
            [void][Trust.U32]::SendMessageW($pathEdit, $WM_SETTEXT, [IntPtr]::Zero, $missing)
            $sb = [Text.StringBuilder]::new(520)
            [void][Trust.U32]::GetWindowTextW($pathEdit, $sb, 520)
            $pathRead = $sb.ToString()
        }
        [void][Trust.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_SETTINGS, [IntPtr]::Zero)
        $sw.Restart()
        while ($settings -and [Trust.U32]::IsWindowVisible($settings) -and $sw.ElapsedMilliseconds -lt 5000) {
            Start-Sleep -Milliseconds 40
        }
        Start-Sleep -Milliseconds 300
        $existedBefore = Test-Path -LiteralPath $missing
        [void][Trust.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_TRAY_OPEN_CLIPS, [IntPtr]::Zero)
        $opened = $false
        $created = $false
        $sw.Restart()
        $shell = New-Object -ComObject Shell.Application
        while ($sw.ElapsedMilliseconds -lt 8000) {
            $created = Test-Path -LiteralPath $missing
            $opened = @($shell.Windows() | Where-Object { try { $_.Document.Folder.Self.Path.TrimEnd('\') -ieq $missing } catch { $false } }).Count -gt 0
            if ($created -and $opened) { break }
            Start-Sleep -Milliseconds 150
        }
        foreach ($w in @($shell.Windows())) {
            try { if ($w.Document.Folder.Self.Path.TrimEnd('\') -ieq $missing) { $w.Quit() } } catch { }
        }
        $logFail = (Read-LogText $logDir $started) -match 'Open clips folder: .*failed'
        $savedPath = Get-IniValue ([IO.File]::ReadAllText($ini, $ansi)) 'SavePath'
        Write-Check 'open-clips' ((-not $existedBefore) -and $created -and $opened -and -not $logFail) "settings=$([bool]$settings) edit=$($pathEdit -ne [IntPtr]::Zero) read='$pathRead' ini='$savedPath' existed_before=$existedBefore created=$created explorer=$opened log_fail=$logFail"
        Remove-Item -LiteralPath $openParent -Recurse -Force -ErrorAction SilentlyContinue
    } else {
        Write-Check 'open-clips' $false 'skipped because the process had exited'
    }
} catch {
    Write-Check 'run' $false $_.Exception.Message
} finally {
    Stop-NamedWindows
    if ($proc) { Close-OurLwsr $proc }
    if ($hadIni) { Copy-Item $backup $ini -Force; Remove-Item $backup -Force } else { Remove-Item $ini -ErrorAction SilentlyContinue }
}

try {
    if (Get-Process lwsr -ErrorAction SilentlyContinue) { throw 'lwsr.exe still running before the icon check' }
    $null = New-Item -ItemType Directory -Force $iconDir
    Copy-Item $Exe (Join-Path $iconDir 'lwsr.exe') -Force
    $iconIni = @"
[Recording]
MaxSeconds=0
SavePath=$saveDir
[ReplayBuffer]
Enabled=0
[Debug]
Logging=1
"@
    [IO.File]::WriteAllText((Join-Path $iconDir 'lwsr_config.ini'), $iconIni, $ansi)
    $icoCount = @(Get-ChildItem $iconDir -Recurse -Filter '*.ico' -ErrorAction SilentlyContinue).Count
    $iconStarted = Get-Date
    $iconProc = Start-Process (Join-Path $iconDir 'lwsr.exe') -WorkingDirectory $iconDir -PassThru
    $loaded = Wait-Log (Join-Path $iconDir 'Debug') $iconStarted 'TrayIcon_Add: loaded icon from exe resource 1' 15000
    $iconLog = Read-LogText (Join-Path $iconDir 'Debug') $iconStarted
    $usedStock = $iconLog -match 'IDI_APPLICATION'
    Write-Check 'icon' ($icoCount -eq 0 -and $loaded -and -not $usedStock) "ico_files=$icoCount resource_log=$loaded stock_fallback=$usedStock. Tray icon pixels were not read from outside the process, so this check is the resource-load log line and is weaker than a pixel compare."
    Close-OurLwsr $iconProc
} catch {
    Write-Check 'icon' $false $_.Exception.Message
} finally {
    Remove-Item $saveDir -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item $iconDir -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item $helperDir -Recurse -Force -ErrorAction SilentlyContinue
    if ($gate) { $gate.ReleaseMutex() }
}

if ($fails.Count -gt 0) {
    Write-Output "FAIL $($fails.Count) check(s)"
    exit 1
}
Write-Output 'PASS all trust checks'
exit 0
