<#
Drives lwsr.exe through the trust fixes and prints PASS or FAIL for each.
Restores bin\lwsr_config.ini afterwards. Takes the same machine-wide mutex as
scripts\probe-app.ps1. Does not restart Explorer.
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
[DllImport("user32.dll")] public static extern bool IsWindowVisible(System.IntPtr h);
[DllImport("user32.dll")] public static extern bool SetForegroundWindow(System.IntPtr h);
[DllImport("user32.dll")] public static extern System.IntPtr GetForegroundWindow();
[DllImport("user32.dll")] public static extern bool AttachThreadInput(uint a, uint b, bool attach);
[DllImport("user32.dll")] public static extern bool BringWindowToTop(System.IntPtr h);
[DllImport("user32.dll")] public static extern bool ShowWindow(System.IntPtr h, int n);
[DllImport("user32.dll")] public static extern bool MoveWindow(System.IntPtr h, int x, int y, int w, int hgt, bool repaint);
[DllImport("user32.dll")] public static extern bool GetWindowRect(System.IntPtr h, out RECT r);
[DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, System.UIntPtr extra);
[DllImport("user32.dll")] public static extern uint RegisterWindowMessage(string name);
[DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
[DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassName(System.IntPtr h, System.Text.StringBuilder s, int n);
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowText(System.IntPtr h, System.Text.StringBuilder s, int n);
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
$null = [Trust.U32]::SetProcessDPIAware()

$WM_COMMAND = 0x111
$WM_KEYDOWN = 0x100
$CB_GETCURSEL = 0x147
$ID_MODE_AREA = 1001
$ID_BTN_CLOSE = 1005
$ID_BTN_SETTINGS = 1013
$ID_CMB_HOURS = 1016
$ID_CMB_MINUTES = 1017
$ID_CMB_SECONDS = 1018
$ID_BTN_MINIMIZE = 1020
$VK_ESCAPE = 0x1B

$fails = [System.Collections.Generic.List[string]]::new()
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
function Force-Foreground([IntPtr]$hwnd) {
    [Trust.U32]::keybd_event(0x12, 0, 0, [UIntPtr]::Zero)
    [Trust.U32]::keybd_event(0x12, 0, 2, [UIntPtr]::Zero)
    $fg = [Trust.U32]::GetForegroundWindow()
    $fgPid = 0
    $fgThread = [Trust.U32]::GetWindowThreadProcessId($fg, [ref]$fgPid)
    $me = [Trust.U32]::GetCurrentThreadId()
    $attached = $false
    if ($fgThread -ne 0 -and $fgThread -ne $me) {
        $attached = [Trust.U32]::AttachThreadInput($fgThread, $me, $true)
    }
    [void][Trust.U32]::ShowWindow($hwnd, 5)
    [void][Trust.U32]::BringWindowToTop($hwnd)
    $ok = [Trust.U32]::SetForegroundWindow($hwnd)
    if ($attached) { [void][Trust.U32]::AttachThreadInput($fgThread, $me, $false) }
    $ok
}
function Get-AllWindows() {
    $found = [System.Collections.Generic.List[IntPtr]]::new()
    $null = [Trust.U32]::EnumWindows({ param($h, $lp) $found.Add($h); $true }, [IntPtr]::Zero)
    $found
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
$null = New-Item -ItemType Directory -Force $saveDir
$proc = $null
$tool = $null
$game = $null
try {
    $text = if ($hadIni) { [IO.File]::ReadAllText($ini, $ansi) } else { '' }
    $saveKey = [int](Get-IniValue $text 'SaveKey')
    if (-not $saveKey) { $saveKey = 0x74 }
    $monitorIndex = [int](Get-IniValue $text 'MonitorIndex')
    $text = Set-IniValue $text 'Recording' 'MaxSeconds' '0'
    $text = Set-IniValue $text 'Recording' 'SavePath' $saveDir
    $text = Set-IniValue $text 'ReplayBuffer' 'Enabled' '1'
    $text = Set-IniValue $text 'Debug' 'Logging' '1'
    $text = Set-IniValue $text 'AutoClip' 'Enabled' '0'
    [IO.File]::WriteAllText($ini, $text, $ansi)

    $started = Get-Date
    $proc = Start-Process $Exe -WorkingDirectory $bin -PassThru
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

    $ready = Wait-Log (Join-Path $bin 'Debug') $started 'ready for saves' 30000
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
        [void](Force-Foreground $overlay)
        Start-Sleep -Milliseconds 80
        $fg = [Trust.U32]::GetForegroundWindow()
        if ($fg -eq $overlay) { break }
    }
    $statusBefore = ([regex]::Matches((Read-LogText (Join-Path $bin 'Debug') $started), 'Status: ')).Count
    $escDelivery = 'key'
    if ($fg -eq $overlay) {
        [Trust.U32]::keybd_event([byte]$VK_ESCAPE, 0, 0, [UIntPtr]::Zero)
        [Trust.U32]::keybd_event([byte]$VK_ESCAPE, 0, 2, [UIntPtr]::Zero)
    } else {
        $escDelivery = 'sendmessage'
        [void][Trust.U32]::SendMessage($overlay, $WM_KEYDOWN, [IntPtr]$VK_ESCAPE, [IntPtr]::Zero)
        [void][Trust.U32]::PostMessage($control, 0, [IntPtr]::Zero, [IntPtr]::Zero)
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
            $statusNow = ([regex]::Matches((Read-LogText (Join-Path $bin 'Debug') $started), 'Status: ')).Count
            if ($statusNow -gt $statusBefore) { $statusAfterEsc = $true } else { Start-Sleep -Milliseconds 200 }
        }
    }
    Write-Check 'esc' (-not $escExited -and -not $proc.HasExited -and $overlayHidden -and $statusAfterEsc) "delivery=$escDelivery alive=$(-not $proc.HasExited) overlay_hidden=$overlayHidden status_after_esc=$statusAfterEsc"

    if (-not $proc.HasExited) {
        $taskbarMsg = [Trust.U32]::RegisterWindowMessage('TaskbarCreated')
        [void][Trust.U32]::SendMessage($control, $taskbarMsg, [IntPtr]::Zero, [IntPtr]::Zero)
        $readded = Wait-Log (Join-Path $bin 'Debug') $started 'TaskbarCreated: tray icon added again' 5000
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
        $cx = [int](($mon.Left + $mon.Right) / 2)
        $cy = [int](($mon.Top + $mon.Bottom) / 2)
        $beforeNotepad = @(Get-Process Notepad -ErrorAction SilentlyContinue | ForEach-Object Id)
        Start-Process 'C:\Windows\System32\notepad.exe' | Out-Null
        $game = $null
        $sw.Restart()
        while (-not $game -and $sw.ElapsedMilliseconds -lt 5000) {
            $game = Get-Process Notepad -ErrorAction SilentlyContinue | Where-Object { $beforeNotepad -notcontains $_.Id } | Select-Object -First 1
            if (-not $game) { Start-Sleep -Milliseconds 50 }
        }
        if (-not $game) { throw 'Notepad did not start' }
        $gameWnd = $null
        $sw.Restart()
        while (-not $gameWnd -and $sw.ElapsedMilliseconds -lt 8000) {
            $gameWnd = Get-AllWindows | Where-Object {
                [Trust.U32]::IsWindowVisible($_) -and (Get-ClassName $_) -eq 'Notepad'
            } | Select-Object -First 1
            if (-not $gameWnd) { Start-Sleep -Milliseconds 50 }
        }
        if (-not $gameWnd) {
            $classes = @(Get-ProcessWindows $game.Id | ForEach-Object { Get-ClassName $_ }) -join ','
            throw "Notepad window did not appear pid=$($game.Id) classes=$classes"
        }
        $gamePid = 0
        [void][Trust.U32]::GetWindowThreadProcessId($gameWnd, [ref]$gamePid)
        $game = Get-Process -Id $gamePid
        [void][Trust.U32]::MoveWindow($gameWnd, $cx - 450, $cy - 300, 900, 600, $true)

        $toolScript = Join-Path $env:TEMP "lwsr-trust-tool-$PID.ps1"
        @'
param([int]$X, [int]$Y)
Add-Type -AssemblyName System.Windows.Forms
$f = New-Object System.Windows.Forms.Form
$f.Text = 'LWSR Tool Overlay'
$f.FormBorderStyle = [System.Windows.Forms.FormBorderStyle]::FixedToolWindow
$f.TopMost = $true
$f.ShowInTaskbar = $false
$f.StartPosition = 'Manual'
$f.Location = New-Object System.Drawing.Point($X, $Y)
$f.ClientSize = New-Object System.Drawing.Size(400, 220)
$f.Show()
while (-not $f.IsDisposed) {
    [System.Windows.Forms.Application]::DoEvents()
    Start-Sleep -Milliseconds 50
}
'@ | Set-Content -Path $toolScript -Encoding ASCII
        $ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
        $tool = Start-Process $ps -PassThru -ArgumentList @('-NoProfile', '-STA', '-File', $toolScript, ($cx - 200), ($cy - 110))
        Start-Sleep -Milliseconds 800
        [void](Force-Foreground $gameWnd)
        Start-Sleep -Milliseconds 200
        $fgNow = [Trust.U32]::GetForegroundWindow()
        $fgPid = 0
        [void][Trust.U32]::GetWindowThreadProcessId($fgNow, [ref]$fgPid)
        $foregroundName = $game.ProcessName
        $toolName = $tool.ProcessName
        if ($fgPid -ne $game.Id) { throw "foreground pid $fgPid is not Notepad $($game.Id)" }
        $beforeClips = @(Get-ChildItem $saveDir -Recurse -Filter '*.mp4' -ErrorAction SilentlyContinue).Count
        [Trust.U32]::keybd_event([byte]$saveKey, 0, 0, [UIntPtr]::Zero)
        [Trust.U32]::keybd_event([byte]$saveKey, 0, 2, [UIntPtr]::Zero)
        $clip = $null
        $sw.Restart()
        while (-not $clip -and $sw.ElapsedMilliseconds -lt 20000) {
            $now = @(Get-ChildItem $saveDir -Recurse -Filter '*.mp4' -ErrorAction SilentlyContinue)
            if ($now.Count -gt $beforeClips) {
                $candidate = $now | Sort-Object LastWriteTime | Select-Object -Last 1
                try {
                    $stream = [IO.File]::Open($candidate.FullName, 'Open', 'Read', 'None')
                    $stream.Dispose()
                    $clip = $candidate
                } catch { Start-Sleep -Milliseconds 50 }
            } else { Start-Sleep -Milliseconds 50 }
        }
        $folder = if ($clip) { Split-Path (Split-Path $clip.FullName -Parent) -Leaf } else { '' }
        if ($clip -and (Split-Path $clip.FullName -Parent) -eq $saveDir) { $folder = '' }
        $prefixOk = $clip -and ($clip.Name -like "$foregroundName*")
        $folderOk = $folder -eq $foregroundName -and $folder -ne $toolName
        Write-Check 'clip-folder' ($clip -and $folderOk -and $prefixOk) "foreground=$foregroundName tool=$toolName folder=$folder file=$(if ($clip) { $clip.Name } else { '<none>' })"
    } else {
        Write-Check 'clip-folder' $false 'skipped because the process had exited'
    }
} catch {
    Write-Check 'run' $false $_.Exception.Message
} finally {
    if ($game -and -not $game.HasExited) { Stop-Process -Id $game.Id -Force -ErrorAction SilentlyContinue }
    if ($tool -and -not $tool.HasExited) { Stop-Process -Id $tool.Id -Force -ErrorAction SilentlyContinue }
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
    Remove-Item (Join-Path $env:TEMP "lwsr-trust-tool-$PID.ps1") -Force -ErrorAction SilentlyContinue
    if ($gate) { $gate.ReleaseMutex() }
}

if ($fails.Count -gt 0) {
    Write-Output "FAIL $($fails.Count) check(s)"
    exit 1
}
Write-Output 'PASS all trust checks'
exit 0
