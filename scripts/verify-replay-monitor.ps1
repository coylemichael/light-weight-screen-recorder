<#
Drives lwsr.exe through the replay-monitor cases and reports PASS or FAIL.
Restores lwsr_config.ini afterwards. Needs two monitors and NVENC.

  pwsh scripts/verify-replay-monitor.ps1 -Scenario Startup         # buffer starts on a non-primary monitor, F5 saves
  pwsh scripts/verify-replay-monitor.ps1 -Scenario Primary         # control run on the primary monitor
  pwsh scripts/verify-replay-monitor.ps1 -Scenario SettingsSwitch  # start on primary, pick the other monitor in Settings, F5 saves
  pwsh scripts/verify-replay-monitor.ps1 -Scenario MissingMonitor  # configured monitor does not exist, error dialog appears
#>
param(
    [ValidateSet('Startup', 'Primary', 'SettingsSwitch', 'MissingMonitor')]
    [string]$Scenario = 'Startup',
    [string]$Exe = "$PSScriptRoot\..\bin\lwsr.exe",
    [int]$WarmupSeconds = 8
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms
Add-Type -Namespace Native -Name U32 -MemberDefinition @'
[DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, System.UIntPtr extra);
[DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, System.IntPtr lp);
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(System.IntPtr h, out uint pid);
[DllImport("user32.dll")] public static extern System.IntPtr GetDlgItem(System.IntPtr h, int id);
[DllImport("user32.dll")] public static extern int GetDlgCtrlID(System.IntPtr h);
[DllImport("user32.dll")] public static extern System.IntPtr SendMessage(System.IntPtr h, uint msg, System.IntPtr w, System.IntPtr l);
[DllImport("user32.dll")] public static extern bool PostMessage(System.IntPtr h, uint msg, System.IntPtr w, System.IntPtr l);
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowText(System.IntPtr h, System.Text.StringBuilder s, int n);
public delegate bool EnumProc(System.IntPtr h, System.IntPtr lp);
'@
$WM_CLOSE = 0x10; $WM_COMMAND = 0x111; $CB_SETCURSEL = 0x14E; $CBN_SELCHANGE = 1
$ID_BTN_SETTINGS = 1013; $ID_CMB_REPLAY_SOURCE = 4002

function Get-ProcessWindows([int]$processId) {
    $found = [System.Collections.Generic.List[IntPtr]]::new()
    $null = [Native.U32]::EnumWindows({ param($h, $lp)
        $owner = 0; $null = [Native.U32]::GetWindowThreadProcessId($h, [ref]$owner)
        if ($owner -eq $processId) { $found.Add($h) }
        $true }, [IntPtr]::Zero)
    $found
}
function Find-WindowWithControl([int]$processId, [int]$controlId) {
    Get-ProcessWindows $processId | Where-Object { [Native.U32]::GetDlgItem($_, $controlId) -ne [IntPtr]::Zero } | Select-Object -First 1
}
function Find-WindowTitled([int]$processId, [string]$title) {
    Get-ProcessWindows $processId | Where-Object {
        $sb = [System.Text.StringBuilder]::new(256); $null = [Native.U32]::GetWindowText($_, $sb, 256); $sb.ToString() -eq $title
    } | Select-Object -First 1
}
function Send-Key([int]$vk) {
    [Native.U32]::keybd_event($vk, 0, 0, [UIntPtr]::Zero)
    [Native.U32]::keybd_event($vk, 0, 2, [UIntPtr]::Zero)
}

$Exe = (Resolve-Path $Exe).Path
$bin = Split-Path $Exe
$ini = Join-Path $bin 'lwsr_config.ini'
if (Get-Process lwsr -ErrorAction SilentlyContinue) { throw 'lwsr.exe is already running; close it first.' }

$screens = [System.Windows.Forms.Screen]::AllScreens
$primaryIndex = [array]::IndexOf($screens, ($screens | Where-Object Primary))
$otherIndex = [array]::IndexOf($screens, ($screens | Where-Object { -not $_.Primary } | Select-Object -First 1))
if ($otherIndex -lt 0) { throw 'This check needs a second monitor.' }
$startIndex = switch ($Scenario) { 'Startup' { $otherIndex } 'MissingMonitor' { $screens.Count + 5 } default { $primaryIndex } }
$finalIndex = switch ($Scenario) { 'SettingsSwitch' { $otherIndex } default { $startIndex } }

$backup = "$ini.verify-backup"
Copy-Item $ini $backup -Force
$proc = $null; $dialogSeen = $false
try {
    $text = Get-Content $ini -Raw
    $text = $text -replace '(?m)^MonitorIndex=.*$', "MonitorIndex=$startIndex"
    $text = $text -replace '(?m)^CaptureSource=.*$', 'CaptureSource=3'
    $text = $text -replace '(?ms)(\[ReplayBuffer\]\r?\nEnabled=)\d', '${1}1'
    $text = $text -replace '(?ms)(\[Debug\]\r?\nLogging=)\d', '${1}1'
    Set-Content $ini $text -NoNewline
    $saveKey = [int]([regex]::Match($text, '(?m)^SaveKey=(\d+)').Groups[1].Value)
    $savePath = [regex]::Match($text, '(?m)^SavePath=(.*)$').Groups[1].Value.Trim()

    $started = Get-Date
    $proc = Start-Process $Exe -WorkingDirectory $bin -PassThru
    Start-Sleep -Seconds $WarmupSeconds

    if ($Scenario -eq 'MissingMonitor') {
        $dialog = Find-WindowTitled $proc.Id 'Replay Buffer Error'
        $dialogSeen = [bool]$dialog
        if ($dialog) { $null = [Native.U32]::PostMessage($dialog, $WM_CLOSE, [IntPtr]::Zero, [IntPtr]::Zero); Start-Sleep 1 }
    }
    if ($Scenario -eq 'SettingsSwitch') {
        $control = Find-WindowWithControl $proc.Id $ID_BTN_SETTINGS
        if (-not $control) { throw 'Control window not found.' }
        $null = [Native.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_SETTINGS, [IntPtr]::Zero)
        Start-Sleep -Seconds 2
        $settings = Find-WindowWithControl $proc.Id $ID_CMB_REPLAY_SOURCE
        if (-not $settings) { throw 'Settings window not found.' }
        $combo = [Native.U32]::GetDlgItem($settings, $ID_CMB_REPLAY_SOURCE)
        $null = [Native.U32]::SendMessage($combo, $CB_SETCURSEL, [IntPtr]$otherIndex, [IntPtr]::Zero)
        $null = [Native.U32]::SendMessage($settings, $WM_COMMAND, [IntPtr](($CBN_SELCHANGE -shl 16) -bor $ID_CMB_REPLAY_SOURCE), $combo)
        Start-Sleep -Seconds $WarmupSeconds
    }
    Send-Key $saveKey
    Start-Sleep -Seconds 6
} finally {
    if ($proc -and -not $proc.HasExited) {
        $null = $proc.CloseMainWindow()
        if (-not $proc.WaitForExit(15000)) { $proc.Kill() }
    }
    Copy-Item $backup $ini -Force
    Remove-Item $backup
}

$log = Get-ChildItem (Join-Path $bin 'Debug') -Filter 'lwsr_log_*.txt' |
    Where-Object LastWriteTime -ge $started | Sort-Object LastWriteTime | Select-Object -Last 1
if (-not $log) { throw 'No log written by this run.' }
$lines = Get-Content $log.FullName
$clips = @(Get-ChildItem $savePath -Recurse -Filter '*.mp4' -ErrorAction SilentlyContinue |
    Where-Object LastWriteTime -ge $started)

"scenario       : $Scenario (start index $startIndex, expected final index $finalIndex)"
"log            : $($log.Name)"
$lines | Select-String 'refusing to switch|Capture_SetRegion failed|Buffer thread failed|Replay buffer failed|ScheduleReplayReload|BufferThread started|Final capture params|\[BOUND\]|ready for saves|HOTKEY_REPLAY_SAVE matched|Buffer not ready|SAVE (OK|FAILED)' |
    ForEach-Object { "  " + ($_.Line -replace ' attached=.*?(\[BOUND\])', ' $1') }
"clips written  : $($clips.Count) $($clips | ForEach-Object Name)"

if ($Scenario -eq 'MissingMonitor') {
    "error dialog   : $dialogSeen"
    $pass = $dialogSeen -and $clips.Count -eq 0
} else {
    $b = $screens[$finalIndex].Bounds
    $want = "bounds=($($b.Left),$($b.Top))-($($b.Right),$($b.Bottom))"
    $bound = @($lines | Select-String '\[BOUND\]') | Select-Object -Last 1
    $onMonitor = $bound -and $bound.Line.Contains($want)
    "bound monitor  : want $want, match=$onMonitor"
    $pass = $clips.Count -ge 1 -and ($lines -match 'SAVE OK') -and $onMonitor
}
if ($pass) { 'RESULT: PASS'; exit 0 }
'RESULT: FAIL'; exit 1
