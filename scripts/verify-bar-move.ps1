<#
Drives the real lwsr.exe and checks the movable control bar:
  - a plain drag does not move the bar
  - Ctrl+drag on a button moves the bar and does not click the button
  - Settings follows the bar, and opens above it when the bar is at the bottom of the screen
  - the position survives a restart
  - "Reset position" in Settings puts the bar back at the default

This script takes the mouse and holds left Ctrl for under a second per drag (three drags),
then puts the cursor back. Do not type while it runs. It restores lwsr_config.ini afterwards.
It presses the mouse button only when the cursor is on a window of the lwsr.exe it started and
Windows accepted the Ctrl key. It does not start when the cursor is hidden or a full-screen
window has focus, because a game is then holding the mouse. In those cases it stops with
INCONCLUSIVE and exit code 2.
Only one script may drive the app at a time; a second one waits on a machine-wide mutex.
#>
param([string]$Exe = "$PSScriptRoot\..\bin\lwsr.exe")
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms
Add-Type -Namespace BarMove -Name U -MemberDefinition @'
[DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, System.IntPtr lp);
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(System.IntPtr h, out uint pid);
[DllImport("user32.dll")] public static extern System.IntPtr GetDlgItem(System.IntPtr h, int id);
[DllImport("user32.dll")] public static extern bool PostMessage(System.IntPtr h, uint msg, System.IntPtr w, System.IntPtr l);
[DllImport("user32.dll")] public static extern bool IsWindowVisible(System.IntPtr h);
[DllImport("user32.dll")] public static extern bool GetWindowRect(System.IntPtr h, out RECT r);
[DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
[DllImport("user32.dll")] public static extern bool GetCursorPos(out POINT p);
[DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
[DllImport("user32.dll")] public static extern void mouse_event(uint flags, int dx, int dy, uint data, System.UIntPtr extra);
[DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, System.UIntPtr extra);
[DllImport("user32.dll")] public static extern System.IntPtr WindowFromPoint(POINT p);
[DllImport("user32.dll")] public static extern short GetAsyncKeyState(int vk);
[DllImport("user32.dll")] public static extern System.IntPtr GetForegroundWindow();
[DllImport("user32.dll")] public static extern bool GetCursorInfo(ref CURSORINFO ci);
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassName(System.IntPtr h, System.Text.StringBuilder s, int n);
public struct CURSORINFO { public int cbSize; public int flags; public System.IntPtr hCursor; public POINT pos; }
public delegate bool EnumProc(System.IntPtr h, System.IntPtr lp);
public struct RECT { public int Left, Top, Right, Bottom; }
public struct POINT { public int X, Y; }
'@
$null = [BarMove.U]::SetProcessDPIAware()
$WM_COMMAND = 0x111
$ID_MODE_AREA = 1001; $ID_MODE_WINDOW = 1002; $ID_BTN_SETTINGS = 1013; $ID_BTN_CLOSE = 1005
$ID_CMB_REPLAY_SOURCE = 4002; $ID_BTN_RESET_BAR = 7002
$BAR_WIDTH = 596; $BAR_HEIGHT = 44; $GAP = 5; $VK_LCONTROL = 0xA2

$script:failed = 0
function Check([string]$name, [bool]$ok, [string]$detail) {
    if ($ok) { "PASS  $name  $detail" } else { $script:failed++; "FAIL  $name  $detail" }
}
function Get-Rect([IntPtr]$h) { $r = [BarMove.U+RECT]::new(); $null = [BarMove.U]::GetWindowRect($h, [ref]$r); $r }
function Get-AppWindows([int]$processId) {
    $found = [System.Collections.Generic.List[IntPtr]]::new()
    $null = [BarMove.U]::EnumWindows({ param($h, $lp)
        $owner = 0; $null = [BarMove.U]::GetWindowThreadProcessId($h, [ref]$owner)
        if ($owner -eq $processId -and [BarMove.U]::IsWindowVisible($h)) { $found.Add($h) }
        $true }, [IntPtr]::Zero)
    $found
}
function Find-AppWindow([int]$processId, [int]$controlId, [int]$timeoutMs = 8000) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $timeoutMs) {
        $hit = Get-AppWindows $processId | Where-Object { [BarMove.U]::GetDlgItem($_, $controlId) -ne [IntPtr]::Zero } | Select-Object -First 1
        if ($hit) { return $hit }
        Start-Sleep -Milliseconds 50
    }
    [IntPtr]::Zero
}
function Get-BusyReason {
    $ci = [BarMove.U+CURSORINFO]::new(); $ci.cbSize = [Runtime.InteropServices.Marshal]::SizeOf($ci)
    if ([BarMove.U]::GetCursorInfo([ref]$ci) -and -not ($ci.flags -band 1)) { return 'the mouse cursor is hidden, which means a game is holding it' }
    $fg = [BarMove.U]::GetForegroundWindow()
    if ($fg -ne [IntPtr]::Zero) {
        $cls = [Text.StringBuilder]::new(64); $null = [BarMove.U]::GetClassName($fg, $cls, 64)
        $r = Get-Rect $fg; $b = [Windows.Forms.Screen]::FromHandle($fg).Bounds
        if ($cls.ToString() -notin 'Progman', 'WorkerW' -and $r.Left -le $b.Left -and $r.Top -le $b.Top -and $r.Right -ge $b.Right -and $r.Bottom -ge $b.Bottom) {
            return 'a full-screen window has focus'
        }
    }
    ''
}
function Invoke-Drag([int]$x, [int]$y, [int]$dx, [int]$dy, [switch]$Ctrl) {
    $busy = Get-BusyReason
    if ($busy) { throw [OperationCanceledException]::new("$busy, so the mouse was not touched") }
    $origin = [BarMove.U+POINT]::new(); $null = [BarMove.U]::GetCursorPos([ref]$origin)
    $pressed = $false
    try {
        $null = [BarMove.U]::SetCursorPos($x, $y); Start-Sleep -Milliseconds 80
        $at = [BarMove.U+POINT]::new(); $null = [BarMove.U]::GetCursorPos([ref]$at)
        $owner = 0; $null = [BarMove.U]::GetWindowThreadProcessId([BarMove.U]::WindowFromPoint($at), [ref]$owner)
        if ([math]::Abs($at.X - $x) -gt 1 -or [math]::Abs($at.Y - $y) -gt 1 -or $owner -ne $script:appPid) {
            throw [OperationCanceledException]::new("the cursor could not be put on the bar (wanted $x,$y, got $($at.X),$($at.Y), window of process $owner), so nothing was clicked")
        }
        if ($Ctrl) {
            [BarMove.U]::keybd_event($VK_LCONTROL, 0, 0, [UIntPtr]::Zero); Start-Sleep -Milliseconds 30
            if (-not ([BarMove.U]::GetAsyncKeyState($VK_LCONTROL) -band 0x8000)) {
                throw [OperationCanceledException]::new('Windows did not accept the injected Ctrl key (an elevated window may have focus), so nothing was clicked')
            }
        }
        [BarMove.U]::mouse_event(2, 0, 0, 0, [UIntPtr]::Zero); $pressed = $true; Start-Sleep -Milliseconds 60
        for ($i = 1; $i -le 16; $i++) {
            $null = [BarMove.U]::SetCursorPos($x + [int]($dx * $i / 16), $y + [int]($dy * $i / 16))
            [BarMove.U]::mouse_event(1, 0, 0, 0, [UIntPtr]::Zero)
            Start-Sleep -Milliseconds 20
        }
        Start-Sleep -Milliseconds 80
    } finally {
        if ($pressed) { [BarMove.U]::mouse_event(4, 0, 0, 0, [UIntPtr]::Zero) }
        if ($Ctrl) { [BarMove.U]::keybd_event($VK_LCONTROL, 0, 2, [UIntPtr]::Zero) }
        Start-Sleep -Milliseconds 150
        $null = [BarMove.U]::SetCursorPos($origin.X, $origin.Y)
    }
}
function Get-ButtonCentre([IntPtr]$bar, [int]$id) {
    $r = Get-Rect ([BarMove.U]::GetDlgItem($bar, $id))
    @([int](($r.Left + $r.Right) / 2), [int](($r.Top + $r.Bottom) / 2))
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
function Get-IniValue([string]$path, [string]$key) {
    [regex]::Match([IO.File]::ReadAllText($path), "(?m)^$key=(.*)$").Groups[1].Value.Trim()
}
function Start-App {
    $p = Start-Process $Exe -WorkingDirectory $bin -PassThru
    $script:appPid = $p.Id
    $bar = Find-AppWindow $p.Id $ID_BTN_SETTINGS 15000
    if ($bar -eq [IntPtr]::Zero) { throw 'Control bar did not appear.' }
    Start-Sleep -Milliseconds 600
    @($p, $bar)
}
function Stop-App($p) {
    if (-not $p -or $p.HasExited) { return }
    $bar = Find-AppWindow $p.Id $ID_BTN_CLOSE 2000
    if ($bar -ne [IntPtr]::Zero) { $null = [BarMove.U]::PostMessage($bar, $WM_COMMAND, [IntPtr]$ID_BTN_CLOSE, [IntPtr]::Zero) }
    if (-not $p.WaitForExit(15000)) { $p.Kill() }
}
function Open-Settings($p, [IntPtr]$bar) {
    $null = [BarMove.U]::PostMessage($bar, $WM_COMMAND, [IntPtr]$ID_BTN_SETTINGS, [IntPtr]::Zero)
    $s = Find-AppWindow $p.Id $ID_CMB_REPLAY_SOURCE
    if ($s -eq [IntPtr]::Zero) { throw 'Settings did not open.' }
    Start-Sleep -Milliseconds 500
    $s
}

$Exe = (Resolve-Path $Exe).Path
$bin = Split-Path $Exe
$ini = Join-Path $bin 'lwsr_config.ini'
$gate = [Threading.Mutex]::new($false, 'Global\lwsr-app-driver')
try { if (-not $gate.WaitOne([TimeSpan]::FromMinutes(30))) { throw 'Another script is still driving lwsr.exe.' } } catch [Threading.AbandonedMutexException] { }
if (Get-Process lwsr -ErrorAction SilentlyContinue) { throw 'lwsr.exe is already running; close it first.' }
$busy = Get-BusyReason
if ($busy) { "RESULT: INCONCLUSIVE ($busy; run this when you are not in a game. Nothing was started or touched)"; exit 2 }
$ansi = [Text.Encoding]::GetEncoding([cultureinfo]::CurrentCulture.TextInfo.ANSICodePage)
$backup = "$ini.barmove-backup"
Copy-Item $ini $backup -Force
$proc = $null; $inconclusive = ''
try {
    $text = [IO.File]::ReadAllText($ini, $ansi)
    $text = Set-IniValue $text 'ReplayBuffer' 'Enabled' '0'
    $text = Set-IniValue $text 'UI' 'BarPlaced' '0'
    [IO.File]::WriteAllText($ini, $text, $ansi)

    $proc, $bar = Start-App
    $r0 = Get-Rect $bar
    $pb = [Windows.Forms.Screen]::PrimaryScreen.Bounds
    $wantX = [int](($pb.Left + $pb.Right) / 2) - [int]($BAR_WIDTH / 2); $wantY = $pb.Top + 80
    Check 'default position' ($r0.Left -eq $wantX -and $r0.Top -eq $wantY) "bar=$($r0.Left),$($r0.Top) want=$wantX,$wantY"

    Invoke-Drag ($r0.Left + 419) ($r0.Top + 22) 150 90
    $r = Get-Rect $bar
    Check 'plain drag does not move the bar' ($r.Left -eq $r0.Left -and $r.Top -eq $r0.Top) "bar=$($r.Left),$($r.Top)"

    $windowsBefore = @(Get-AppWindows $proc.Id).Count
    $x, $y = Get-ButtonCentre $bar $ID_MODE_AREA
    Invoke-Drag $x $y 300 180 -Ctrl
    $r1 = Get-Rect $bar
    Check 'Ctrl+drag on a button moves the bar' ([math]::Abs($r1.Left - $r0.Left - 300) -le 2 -and [math]::Abs($r1.Top - $r0.Top - 180) -le 2) "moved by $($r1.Left - $r0.Left),$($r1.Top - $r0.Top), want 300,180"
    $windowsAfter = @(Get-AppWindows $proc.Id).Count
    Check 'the button under the drag was not clicked' ($windowsAfter -eq $windowsBefore) "visible app windows $windowsBefore -> $windowsAfter"
    if ($script:failed) { throw 'The bar did not move, so the checks that depend on a moved bar were not run.' }

    $settings = Open-Settings $proc $bar
    $s = Get-Rect $settings
    $centreOff = [math]::Abs(($s.Left + $s.Right) / 2 - ($r1.Left + $r1.Right) / 2)
    Check 'Settings opens under the moved bar' ($s.Top -eq $r1.Bottom + $GAP -and $centreOff -le 1) "settings top=$($s.Top) bar bottom=$($r1.Bottom) centre offset=$centreOff"

    $work = [Windows.Forms.Screen]::FromRectangle([Drawing.Rectangle]::FromLTRB($r1.Left, $r1.Top, $r1.Right, $r1.Bottom)).WorkingArea
    $dy = ($work.Bottom - $BAR_HEIGHT - 20) - $r1.Top
    $x, $y = Get-ButtonCentre $bar $ID_MODE_WINDOW
    Invoke-Drag $x $y -200 $dy -Ctrl
    $r2 = Get-Rect $bar; $s = Get-Rect $settings
    Check 'bar moved to the bottom with Settings open' ([math]::Abs($r2.Top - $r1.Top - $dy) -le 2 -and [math]::Abs($r2.Left - $r1.Left + 200) -le 2) "moved by $($r2.Left - $r1.Left),$($r2.Top - $r1.Top), want -200,$dy"
    Check 'Settings follows and sits above the bar' ($s.Bottom -eq $r2.Top - $GAP -and $s.Top -ge $work.Top -and $s.Left -ge $work.Left -and $s.Right -le $work.Right) "settings=$($s.Left),$($s.Top)..$($s.Right),$($s.Bottom) bar top=$($r2.Top)"

    Stop-App $proc
    Check 'position saved to the ini' ((Get-IniValue $ini 'BarPlaced') -eq '1' -and (Get-IniValue $ini 'BarX') -eq "$($r2.Left)" -and (Get-IniValue $ini 'BarY') -eq "$($r2.Top)") "BarPlaced=$(Get-IniValue $ini 'BarPlaced') BarX=$(Get-IniValue $ini 'BarX') BarY=$(Get-IniValue $ini 'BarY')"

    $proc, $bar = Start-App
    $r3 = Get-Rect $bar
    Check 'position survives a restart' ($r3.Left -eq $r2.Left -and $r3.Top -eq $r2.Top) "bar=$($r3.Left),$($r3.Top) saved=$($r2.Left),$($r2.Top)"

    $settings = Open-Settings $proc $bar
    $s = Get-Rect $settings
    Check 'Settings opens above a bar at the bottom' ($s.Bottom -eq $r3.Top - $GAP) "settings bottom=$($s.Bottom) bar top=$($r3.Top)"
    $null = [BarMove.U]::PostMessage($settings, $WM_COMMAND, [IntPtr]$ID_BTN_RESET_BAR, [IntPtr]::Zero)
    Start-Sleep -Milliseconds 600
    $r4 = Get-Rect $bar; $s = Get-Rect $settings
    Check 'Reset position restores the default' ($r4.Left -eq $r0.Left -and $r4.Top -eq $r0.Top) "bar=$($r4.Left),$($r4.Top) default=$($r0.Left),$($r0.Top)"
    Check 'Settings returns under the bar' ($s.Top -eq $r4.Bottom + $GAP) "settings top=$($s.Top) bar bottom=$($r4.Bottom)"
    Check 'reset clears the saved position' ((Get-IniValue $ini 'BarPlaced') -eq '0') "BarPlaced=$(Get-IniValue $ini 'BarPlaced')"
} catch [OperationCanceledException] {
    $inconclusive = $_.Exception.Message
} catch {
    $script:failed++; "FAIL  $($_.Exception.Message)"
} finally {
    Stop-App $proc
    Copy-Item $backup $ini -Force
    Remove-Item $backup
}
if ($inconclusive) { "RESULT: INCONCLUSIVE ($inconclusive)"; exit 2 }
if ($script:failed -eq 0) { 'RESULT: PASS'; exit 0 }
"RESULT: FAIL ($script:failed)"; exit 1
