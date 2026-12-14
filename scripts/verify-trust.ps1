<#
Drives lwsr.exe through the trust fixes and prints PASS or FAIL for each.

Rules this script keeps:
- It reaches lwsr only through messages to lwsr's own windows (found by class
  and checked against the pid it started), its log, and its ini.
- It sends no system-wide input and touches no other program's windows.
- It never makes lwsr open Explorer. Folder creation and clip naming are unit
  tests in tests\test_main.c.

Restores bin\lwsr_config.ini afterwards. Takes the same machine-wide mutex as
scripts\probe-app.ps1.
#>
param(
    [string]$Exe = "$PSScriptRoot\..\bin\lwsr.exe"
)
$ErrorActionPreference = 'Stop'
Add-Type -Namespace Trust -Name U32 -MemberDefinition @'
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern System.IntPtr FindWindowExW(System.IntPtr parent, System.IntPtr after, string cls, string title);
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(System.IntPtr h, out uint pid);
[DllImport("user32.dll")] public static extern System.IntPtr GetDlgItem(System.IntPtr h, int id);
[DllImport("user32.dll")] public static extern bool PostMessage(System.IntPtr h, uint msg, System.IntPtr w, System.IntPtr l);
[DllImport("user32.dll")] public static extern System.IntPtr SendMessage(System.IntPtr h, uint msg, System.IntPtr w, System.IntPtr l);
[DllImport("user32.dll")] public static extern bool IsWindowVisible(System.IntPtr h);
[DllImport("user32.dll")] public static extern uint RegisterWindowMessage(string name);
'@

$WM_COMMAND = 0x111
$WM_KEYDOWN = 0x100
$WM_CLOSE = 0x10
$CB_GETCURSEL = 0x147
$ID_MODE_AREA = 1001
$ID_BTN_CLOSE = 1005
$ID_BTN_SETTINGS = 1013
$ID_CMB_HOURS = 1016
$ID_CMB_MINUTES = 1017
$ID_CMB_SECONDS = 1018
$ID_BTN_MINIMIZE = 1020

$fails = [System.Collections.Generic.List[string]]::new()
function Write-Check([string]$name, [bool]$ok, [string]$detail) {
    if ($ok) { Write-Output "PASS $name $detail" }
    else { Write-Output "FAIL $name $detail"; $script:fails.Add("$name $detail") }
}
function Find-LwsrWindow([System.Diagnostics.Process]$proc, [string]$className) {
    $h = [IntPtr]::Zero
    while ($true) {
        $h = [Trust.U32]::FindWindowExW([IntPtr]::Zero, $h, $className, $null)
        if ($h -eq [IntPtr]::Zero) { return $null }
        $owner = 0
        [void][Trust.U32]::GetWindowThreadProcessId($h, [ref]$owner)
        if ($owner -eq $proc.Id) { return $h }
    }
}
function Wait-LwsrWindow([System.Diagnostics.Process]$proc, [string]$className, [int]$timeoutMs) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $timeoutMs) {
        $h = Find-LwsrWindow $proc $className
        if ($h -and [Trust.U32]::IsWindowVisible($h)) { return $h }
        Start-Sleep -Milliseconds 40
    }
    $null
}
function Wait-Hidden([IntPtr]$hwnd, [int]$timeoutMs) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ([Trust.U32]::IsWindowVisible($hwnd) -and $sw.ElapsedMilliseconds -lt $timeoutMs) { Start-Sleep -Milliseconds 40 }
    -not [Trust.U32]::IsWindowVisible($hwnd)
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
        if ((Read-LogText $dir $since) -match $pattern) { return $true }
        Start-Sleep -Milliseconds 100
    }
    $false
}
function Count-Log([string]$dir, [datetime]$since, [string]$pattern) {
    ([regex]::Matches((Read-LogText $dir $since), $pattern)).Count
}
function Start-Lwsr([string]$path) {
    $p = Start-Process $path -WorkingDirectory (Split-Path $path) -PassThru
    # Holding the handle keeps the pid from being reused while this script runs.
    $null = $p.Handle
    $p
}
function Close-OurLwsr([System.Diagnostics.Process]$proc) {
    if (-not $proc -or $proc.HasExited) { return }
    $control = Find-LwsrWindow $proc 'LWSRControl'
    if ($control) { [void][Trust.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_CLOSE, [IntPtr]::Zero) }
    if (-not $proc.WaitForExit(15000)) {
        $proc.Kill()
        Write-Output "WARN killed the lwsr pid=$($proc.Id) this script started, after the close button timed out"
    }
}
function Test-SurvivesCancel([System.Diagnostics.Process]$proc, [IntPtr]$control, [string]$logDir, [datetime]$since, [uint32]$msg, [int]$wParam) {
    [void][Trust.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_MODE_AREA, [IntPtr]::Zero)
    $overlay = Wait-LwsrWindow $proc 'LWSROverlay' 4000
    if (-not $overlay) { return 'overlay_shown=False' }
    $statusBefore = Count-Log $logDir $since 'Status: '
    [void][Trust.U32]::PostMessage($overlay, $msg, [IntPtr]$wParam, [IntPtr]::Zero)
    $exited = $proc.WaitForExit(6000)
    if ($exited) { return 'alive=False' }
    $hidden = -not [Trust.U32]::IsWindowVisible($overlay)
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $buffering = $false
    while (-not $buffering -and $sw.ElapsedMilliseconds -lt 15000) {
        $buffering = (Count-Log $logDir $since 'Status: ') -gt $statusBefore
        if (-not $buffering) { Start-Sleep -Milliseconds 200 }
    }
    if ($hidden -and $buffering) { return '' }
    "alive=True overlay_hidden=$hidden status_after=$buffering"
}

$Exe = (Resolve-Path $Exe).Path
$bin = Split-Path $Exe
$ini = Join-Path $bin 'lwsr_config.ini'
$logDir = Join-Path $bin 'Debug'
$gate = [Threading.Mutex]::new($false, 'Global\lwsr-app-driver')
try { if (-not $gate.WaitOne([TimeSpan]::FromMinutes(30))) { throw 'Another script is still driving lwsr.exe.' } }
catch [Threading.AbandonedMutexException] { }
if (Get-Process -Name lwsr -ErrorAction SilentlyContinue) { throw 'lwsr.exe is already running; close it first.' }

$ansi = [Text.Encoding]::GetEncoding([cultureinfo]::CurrentCulture.TextInfo.ANSICodePage)
$backup = "$ini.trust-backup"
$hadIni = Test-Path $ini
if ($hadIni) { Copy-Item $ini $backup -Force }
$saveDir = Join-Path $env:TEMP "lwsr-trust-$PID"
$iconDir = Join-Path $env:TEMP "lwsr-trust-icon-$PID"
$null = New-Item -ItemType Directory -Force $saveDir
$proc = $null
try {
    $text = if ($hadIni) { [IO.File]::ReadAllText($ini, $ansi) } else { '' }
    $cancelKey = Get-IniValue $text 'CancelKey'
    $cancelKey = if ($cancelKey) { [int]$cancelKey } else { 0x1B }
    $text = Set-IniValue $text 'Recording' 'MaxSeconds' '0'
    $text = Set-IniValue $text 'Recording' 'SavePath' $saveDir
    $text = Set-IniValue $text 'ReplayBuffer' 'Enabled' '1'
    $text = Set-IniValue $text 'Debug' 'Logging' '1'
    $text = Set-IniValue $text 'AutoClip' 'Enabled' '0'
    [IO.File]::WriteAllText($ini, $text, $ansi)

    $started = Get-Date
    $proc = Start-Lwsr $Exe
    $control = Wait-LwsrWindow $proc 'LWSRControl' 15000
    if (-not $control) { throw 'control window did not appear' }

    [void][Trust.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_SETTINGS, [IntPtr]::Zero)
    $settings = Wait-LwsrWindow $proc 'LWSRSettings' 5000
    $limit = @(-1, -1, -1)
    if ($settings) {
        $limit = @($ID_CMB_HOURS, $ID_CMB_MINUTES, $ID_CMB_SECONDS) | ForEach-Object {
            [int][Trust.U32]::SendMessage([Trust.U32]::GetDlgItem($settings, $_), $CB_GETCURSEL, [IntPtr]::Zero, [IntPtr]::Zero)
        }
        [void][Trust.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_SETTINGS, [IntPtr]::Zero)
        [void](Wait-Hidden $settings 5000)
        Start-Sleep -Milliseconds 300
    }
    $maxAfter = Get-IniValue ([IO.File]::ReadAllText($ini, $ansi)) 'MaxSeconds'
    Write-Check 'time-limit' ($settings -and ($limit -join ',') -eq '0,0,0' -and $maxAfter -eq '0') "ui=$($limit -join ':') ini=MaxSeconds=$maxAfter"

    if (-not (Wait-Log $logDir $started 'ready for saves' 30000)) { throw 'replay buffer did not become ready' }

    $escFail = Test-SurvivesCancel $proc $control $logDir $started $WM_KEYDOWN $cancelKey
    Write-Check 'esc' (-not $escFail) "posted WM_KEYDOWN $cancelKey to the selection window $escFail"
    if ($proc.HasExited) { throw 'lwsr exited' }

    $closeFail = Test-SurvivesCancel $proc $control $logDir $started $WM_CLOSE 0
    Write-Check 'altf4' (-not $closeFail) "posted WM_CLOSE to the selection window $closeFail"
    if ($proc.HasExited) { throw 'lwsr exited' }

    $taskbarMsg = [Trust.U32]::RegisterWindowMessage('TaskbarCreated')
    [void][Trust.U32]::SendMessage($control, $taskbarMsg, [IntPtr]::Zero, [IntPtr]::Zero)
    $readded = Wait-Log $logDir $started 'TaskbarCreated: tray icon added again' 5000
    Write-Check 'taskbar-created' $readded 'sent TaskbarCreated to the control window; a real Explorer restart was not run'

    [void][Trust.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_MINIMIZE, [IntPtr]::Zero)
    $hidden = Wait-Hidden $control 4000
    $second = Start-Lwsr $Exe
    $secondExited = $second.WaitForExit(10000)
    if (-not $secondExited) { $second.Kill() }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while (-not [Trust.U32]::IsWindowVisible($control) -and $sw.ElapsedMilliseconds -lt 5000) { Start-Sleep -Milliseconds 40 }
    $shown = [Trust.U32]::IsWindowVisible($control)
    $secondCode = if ($secondExited) { $second.ExitCode } else { -1 }
    Write-Check 'second-launch' ($hidden -and $secondCode -eq 0 -and -not $proc.HasExited -and $shown) "minimized=$hidden second_exit=$secondCode first_alive=$(-not $proc.HasExited) control_visible=$shown"
} catch {
    Write-Check 'run' $false $_.Exception.Message
} finally {
    if ($proc) { Close-OurLwsr $proc }
    if ($hadIni) { Copy-Item $backup $ini -Force; Remove-Item $backup -Force } else { Remove-Item $ini -ErrorAction SilentlyContinue }
}

try {
    $null = New-Item -ItemType Directory -Force $iconDir
    $iconExe = Join-Path $iconDir 'lwsr.exe'
    Copy-Item $Exe $iconExe -Force
    [IO.File]::WriteAllText((Join-Path $iconDir 'lwsr_config.ini'), "[Recording]`r`nMaxSeconds=0`r`nSavePath=$saveDir`r`n[ReplayBuffer]`r`nEnabled=0`r`n[Debug]`r`nLogging=1`r`n", $ansi)
    $icoCount = @(Get-ChildItem $iconDir -Recurse -Filter '*.ico').Count
    $iconStarted = Get-Date
    $iconProc = Start-Lwsr $iconExe
    $loaded = Wait-Log (Join-Path $iconDir 'Debug') $iconStarted 'TrayIcon_Add: loaded icon from exe resource 1' 15000
    $usedStock = (Read-LogText (Join-Path $iconDir 'Debug') $iconStarted) -match 'IDI_APPLICATION'
    Write-Check 'icon' ($icoCount -eq 0 -and $loaded -and -not $usedStock) "ico_files=$icoCount resource_log=$loaded stock_fallback=$usedStock; tray pixels were not read"
    Close-OurLwsr $iconProc
} catch {
    Write-Check 'icon' $false $_.Exception.Message
} finally {
    Remove-Item $saveDir -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item $iconDir -Recurse -Force -ErrorAction SilentlyContinue
    $gate.ReleaseMutex()
}

if ($fails.Count -gt 0) {
    Write-Output "FAIL $($fails.Count) check(s)"
    exit 1
}
Write-Output 'PASS all trust checks'
exit 0
