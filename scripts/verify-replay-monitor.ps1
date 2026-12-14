<#
Drives lwsr.exe through the replay cases and reports PASS or FAIL.
Restores lwsr_config.ini afterwards and saves clips to a temp folder with a non-ASCII name.
Needs two monitors and NVENC.

  -Scenario Startup         buffer starts on a non-primary monitor, F5 saves
  -Scenario Primary         control run on the primary monitor
  -Scenario SettingsSwitch  start on primary, pick the other monitor in Settings, F5 saves
  -Scenario MissingMonitor  configured monitor does not exist, error dialog appears
  -Scenario Renumbered      MonitorId names the other monitor but MonitorIndex is stale; the buffer follows MonitorId
  -Scenario AutoClipRegion  auto-clip sampler attaches on a non-primary monitor with the right scan region,
                            and warns only when the foreground window is on another monitor
  -Scenario AutoClipPrimary same on the primary monitor
  -Scenario RecordingLeak   a 20 s manual recording writes a file and does not grow process memory
  -Scenario ToggleRace      change the monitor, untick Enable replay buffer at once; the buffer must stay off
  -Scenario NoAudio         audio capture off; the clip has one video stream and no audio stream
  -Scenario Audio           captures the default output device and plays a Windows sound on it; the clip has audio streams as long as the video
  -Scenario Color           shows red, green, blue and gray patches; the clip must reproduce them within 6 levels
The AutoClip scenarios bind a test profile to whatever process is in the foreground, so they do not take focus.
Only one script may drive the app at a time; a second one waits on a machine-wide mutex.
#>
param(
    [ValidateSet('Startup', 'Primary', 'SettingsSwitch', 'MissingMonitor', 'Renumbered', 'AutoClipRegion', 'AutoClipPrimary', 'RecordingLeak', 'ToggleRace', 'NoAudio', 'Audio', 'Color')]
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
[DllImport("user32.dll")] public static extern System.IntPtr SendMessage(System.IntPtr h, uint msg, System.IntPtr w, System.IntPtr l);
[DllImport("user32.dll")] public static extern bool PostMessage(System.IntPtr h, uint msg, System.IntPtr w, System.IntPtr l);
[DllImport("user32.dll")] public static extern System.IntPtr GetForegroundWindow();
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowText(System.IntPtr h, System.Text.StringBuilder s, int n);
[DllImport("user32.dll", CharSet = CharSet.Ansi)] public static extern bool EnumDisplayDevicesA(string dev, uint n, ref DISPLAY_DEVICE dd, uint flags);
public delegate bool EnumProc(System.IntPtr h, System.IntPtr lp);
[StructLayout(LayoutKind.Sequential, CharSet = CharSet.Ansi)]
public struct DISPLAY_DEVICE {
    public int cb;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string DeviceName;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string DeviceString;
    public int StateFlags;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string DeviceID;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string DeviceKey;
}
'@
Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices;
namespace Native {
  [ComImport, Guid("BCDE0395-E52F-467C-8E3D-C4579291692E")] class MMDeviceEnumerator {}
  [Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
  interface IMMDeviceEnumerator { int EnumAudioEndpoints(int flow, int mask, out IntPtr devices); int GetDefaultAudioEndpoint(int flow, int role, out IMMDevice device); }
  [Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
  interface IMMDevice { int Activate(ref Guid iid, int ctx, IntPtr p, out IntPtr o); int OpenPropertyStore(int access, out IntPtr store); int GetId([MarshalAs(UnmanagedType.LPWStr)] out string id); }
  public static class Audio {
    public static string DefaultRenderId() { IMMDevice d; ((IMMDeviceEnumerator)new MMDeviceEnumerator()).GetDefaultAudioEndpoint(0, 0, out d); string id; d.GetId(out id); return id; }
  }
}
'@
$WM_CLOSE = 0x10; $WM_COMMAND = 0x111; $CB_SETCURSEL = 0x14E; $CBN_SELCHANGE = 1
$ID_BTN_SETTINGS = 1013; $ID_BTN_CLOSE = 1005; $ID_BTN_RECORD = 1015; $ID_CMB_REPLAY_SOURCE = 4002; $ID_CHK_REPLAY_ENABLED = 4001; $BM_CLICK = 0xF5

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
function Get-MonitorId([string]$deviceName) {
    $dd = [Native.U32+DISPLAY_DEVICE]::new(); $dd.cb = [Runtime.InteropServices.Marshal]::SizeOf($dd)
    if ([Native.U32]::EnumDisplayDevicesA($deviceName, 0, [ref]$dd, 1)) { $dd.DeviceID } else { '' }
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
function Get-IniValue([string]$text, [string]$key) { [regex]::Match($text, "(?m)^$key=(.*)$").Groups[1].Value.Trim() }

$Exe = (Resolve-Path $Exe).Path
$bin = Split-Path $Exe
$ini = Join-Path $bin 'lwsr_config.ini'
$gate = [Threading.Mutex]::new($false, 'Global\lwsr-app-driver')
try { if (-not $gate.WaitOne([TimeSpan]::FromMinutes(30))) { throw 'Another script is still driving lwsr.exe.' } } catch [Threading.AbandonedMutexException] { }
if (Get-Process lwsr -ErrorAction SilentlyContinue) { throw 'lwsr.exe is already running; close it first.' }

$screens = [System.Windows.Forms.Screen]::AllScreens
$primaryIndex = [array]::IndexOf($screens, ($screens | Where-Object Primary))
$otherIndex = [array]::IndexOf($screens, ($screens | Where-Object { -not $_.Primary } | Select-Object -First 1))
if ($otherIndex -lt 0) { throw 'This check needs a second monitor.' }
$startIndex = switch ($Scenario) {
    { $_ -in 'Startup', 'AutoClipRegion', 'Color' } { $otherIndex }
    'MissingMonitor' { $screens.Count + 5 }
    default { $primaryIndex }
}
$finalIndex = switch ($Scenario) { { $_ -in 'SettingsSwitch', 'Renumbered', 'ToggleRace' } { $otherIndex } default { $startIndex } }
$monitorId = if ($Scenario -eq 'Renumbered') { Get-MonitorId $screens[$otherIndex].DeviceName } else { '' }

$ansi = [Text.Encoding]::GetEncoding([cultureinfo]::CurrentCulture.TextInfo.ANSICodePage)
$saveDir = Join-Path $env:TEMP "lwsr-vérify-$PID"
$null = New-Item -ItemType Directory -Force $saveDir
$profileIni = Join-Path $bin 'games\verifytest.ini'
$backup = "$ini.verify-backup"
Copy-Item $ini $backup -Force
$proc = $null; $foregroundScreen = -1; $dialogSeen = $false; $iniAfter = ''; $growthMb = -1
try {
    $text = [IO.File]::ReadAllText($ini, $ansi)
    $saveKey = [int](Get-IniValue $text 'SaveKey')
    $text = Set-IniValue $text 'ReplayBuffer' 'Enabled' ([int]($Scenario -ne 'RecordingLeak'))
    $text = Set-IniValue $text 'ReplayBuffer' 'CaptureSource' '3'
    $text = Set-IniValue $text 'ReplayBuffer' 'MonitorIndex' $startIndex
    $text = Set-IniValue $text 'ReplayBuffer' 'MonitorId' $monitorId
    $text = Set-IniValue $text 'ReplayBuffer' 'Duration' '10'
    $text = Set-IniValue $text 'Recording' 'SavePath' $saveDir
    if ($Scenario -eq 'Audio') {
        $text = Set-IniValue $text 'Audio' 'Enabled' '1'
        $text = Set-IniValue $text 'Audio' 'Source1' ([Native.Audio]::DefaultRenderId())
        $text = Set-IniValue $text 'Audio' 'Source2' ''
        $text = Set-IniValue $text 'Audio' 'Source3' ''
    }
    if ($Scenario -eq 'NoAudio') { $text = Set-IniValue $text 'Audio' 'Enabled' '0' }
    $text = Set-IniValue $text 'Debug' 'Logging' '1'
    $text = Set-IniValue $text 'Recording' 'MaxSeconds' '0'
    $text = Set-IniValue $text 'AutoClip' 'Enabled' ([int]($Scenario -like 'AutoClip*'))
    if ($Scenario -like 'AutoClip*') {
        $fg = [Native.U32]::GetForegroundWindow()
        $fgPid = 0; $null = [Native.U32]::GetWindowThreadProcessId($fg, [ref]$fgPid)
        $fgExe = (Get-Process -Id $fgPid).ProcessName
        $foregroundScreen = [array]::IndexOf($screens, [System.Windows.Forms.Screen]::FromHandle($fg))
        $text = Set-IniValue $text 'AutoClip.verifytest' 'Enabled' '1'
        Set-Content $profileIni "[Profile]`r`nName=VerifyTest`r`nExes=$fgExe`r`n[Detection]`r`nMethod=Template`r`nTemplatesDir=marathon`r`nTemplates=runner_down`r`nTemplateThreshold=0.99`r`nCooldownSec=30`r`nSaveLabel=Verify`r`n[DefaultRegion]`r`nXPct=0.4623`r`nYPct=0.6847`r`nWPct=0.0357`r`nHPct=0.0757"
    }
    [IO.File]::WriteAllText($ini, $text, $ansi)

    $started = Get-Date
    $player = $null; $patch = $null
    $patchColors = @([Drawing.Color]::FromArgb(255, 0, 0), [Drawing.Color]::FromArgb(0, 255, 0), [Drawing.Color]::FromArgb(0, 0, 255), [Drawing.Color]::FromArgb(128, 128, 128))
    if ($Scenario -eq 'Color') {
        $pb = $screens[$startIndex].Bounds
        $patch = [Windows.Forms.Form]@{ FormBorderStyle = 'None'; StartPosition = 'Manual'; TopMost = $true; ShowInTaskbar = $false
            Location = [Drawing.Point]::new($pb.Left + $pb.Width / 2 - 400, $pb.Top + $pb.Height / 2 - 100); Size = [Drawing.Size]::new(800, 200) }
        0..3 | ForEach-Object { $patch.Controls.Add([Windows.Forms.Panel]@{ BackColor = $patchColors[$_]; Location = [Drawing.Point]::new($_ * 200, 0); Size = [Drawing.Size]::new(200, 200) }) }
        $patch.Show(); 1..5 | ForEach-Object { [Windows.Forms.Application]::DoEvents(); Start-Sleep -Milliseconds 50 }
    }
    if ($Scenario -eq 'Audio') { $player = [System.Media.SoundPlayer]::new("$env:WINDIR\Media\Alarm01.wav"); $player.PlayLooping() }
    $proc = Start-Process $Exe -WorkingDirectory $bin -PassThru
    $deadline = (Get-Date).AddSeconds($WarmupSeconds)
    while ((Get-Date) -lt $deadline) {
        $dialog = Find-WindowTitled $proc.Id 'Replay Buffer Error'
        if ($dialog) { $dialogSeen = $true; $null = [Native.U32]::PostMessage($dialog, $WM_CLOSE, [IntPtr]::Zero, [IntPtr]::Zero) }
        Start-Sleep -Milliseconds 100
    }

    switch ($Scenario) {
        'RecordingLeak' {
            $control = Find-WindowWithControl $proc.Id $ID_BTN_RECORD
            if (-not $control) { throw 'Control window not found.' }
            $null = [Native.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_RECORD, [IntPtr]::Zero)
            Start-Sleep -Seconds 5
            $proc.Refresh(); $before = $proc.PrivateMemorySize64
            Start-Sleep -Seconds 15
            $proc.Refresh(); $growthMb = [int](($proc.PrivateMemorySize64 - $before) / 1MB)
            $null = [Native.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_RECORD, [IntPtr]::Zero)
            Start-Sleep -Seconds 4
        }
        { $_ -in 'SettingsSwitch', 'ToggleRace' } {
            $control = Find-WindowWithControl $proc.Id $ID_BTN_SETTINGS
            if (-not $control) { throw 'Control window not found.' }
            $null = [Native.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_SETTINGS, [IntPtr]::Zero)
            Start-Sleep -Seconds 2
            $settings = Find-WindowWithControl $proc.Id $ID_CMB_REPLAY_SOURCE
            if (-not $settings) { throw 'Settings window not found.' }
            $combo = [Native.U32]::GetDlgItem($settings, $ID_CMB_REPLAY_SOURCE)
            $null = [Native.U32]::SendMessage($combo, $CB_SETCURSEL, [IntPtr]$otherIndex, [IntPtr]::Zero)
            $null = [Native.U32]::SendMessage($settings, $WM_COMMAND, [IntPtr](($CBN_SELCHANGE -shl 16) -bor $ID_CMB_REPLAY_SOURCE), $combo)
            if ($Scenario -eq 'ToggleRace') { $null = [Native.U32]::SendMessage([Native.U32]::GetDlgItem($settings, $ID_CHK_REPLAY_ENABLED), $BM_CLICK, [IntPtr]::Zero, [IntPtr]::Zero) }
            Start-Sleep -Seconds $WarmupSeconds
        }
    }
    if ($patch) {
        [Windows.Forms.Application]::DoEvents()
        $shot = [Drawing.Bitmap]::new(1, 1); $g = [Drawing.Graphics]::FromImage($shot)
        $onScreen = 0..3 | ForEach-Object { $g.CopyFromScreen($patch.Left + $_ * 200 + 100, $patch.Top + 100, 0, 0, [Drawing.Size]::new(1, 1)); $shot.GetPixel(0, 0) }
        $patchVisible = -not (0..3 | Where-Object { $onScreen[$_].ToArgb() -ne $patchColors[$_].ToArgb() })
    }
    if ($Scenario -ne 'RecordingLeak') { Send-Key $saveKey; Start-Sleep -Seconds 6 }
} finally {
    if ($player) { $player.Stop() }
    if ($patch) { $patch.Close() }
    if ($proc -and -not $proc.HasExited) {
        $control = Find-WindowWithControl $proc.Id $ID_BTN_CLOSE
        if ($control) { $null = [Native.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_CLOSE, [IntPtr]::Zero) }
        if (-not $proc.WaitForExit(15000)) { $proc.Kill() }
    }
    $iniAfter = [IO.File]::ReadAllText($ini, $ansi)
    Copy-Item $backup $ini -Force
    Remove-Item $backup
    Remove-Item $profileIni -ErrorAction SilentlyContinue
}

$log = Get-ChildItem (Join-Path $bin 'Debug') -Filter 'lwsr_log_*.txt' |
    Where-Object LastWriteTime -ge $started | Sort-Object LastWriteTime | Select-Object -Last 1
if (-not $log) { throw 'No log written by this run.' }
$lines = Get-Content $log.FullName
$clips = @(Get-ChildItem $saveDir -Recurse -Filter '*.mp4' | Where-Object Name -notmatch '\.lwsr-(partial|recording)\.mp4$')
$clipCount = $clips.Count
$streams = @($clips | Select-Object -First 1 | ForEach-Object { ffprobe -v error -show_entries stream=codec_type,duration -of csv=p=0 $_.FullName })
$videoStreams = @($streams -match 'video').Count; $audioStreams = @($streams -match 'audio').Count
$colorError = -1
if ($Scenario -eq 'Color' -and $clips) {
    $raw = Join-Path $env:TEMP "lwsr-color-$PID.rgb"
    ffmpeg -v error -y -sseof -0.5 -i $clips[0].FullName -frames:v 1 -vf "crop=800:200:(iw-800)/2:(ih-200)/2,format=rgb24,scale=4:1:flags=area" -f rawvideo -pix_fmt rgb24 $raw
    $got = [IO.File]::ReadAllBytes($raw); Remove-Item $raw
    $colorError = 0
    0..3 | ForEach-Object { $c = $patchColors[$_]; $o = $_ * 3
        "  patch $_ : want $($c.R),$($c.G),$($c.B) got $($got[$o]),$($got[$o+1]),$($got[$o+2])"
        $colorError = [math]::Max($colorError, [math]::Max([math]::Abs($c.R - $got[$o]), [math]::Max([math]::Abs($c.G - $got[$o+1]), [math]::Abs($c.B - $got[$o+2])))) }
}
$clipMb = [int](($clips | Measure-Object Length -Sum).Sum / 1MB)
Remove-Item $saveDir -Recurse -Force

"scenario       : $Scenario (start index $startIndex, expected final index $finalIndex)"
"log            : $($log.Name)"
$show = 'refusing to switch|Capture_SetRegion failed|Buffer thread failed|Replay buffer failed|ScheduleReplayReload|BufferThread started|Final capture params|\[BOUND\]|ready for saves|Buffer not ready|KillFeedSampler: (Init|.*outside)|is on monitor|HOTKEY_REPLAY_SAVE matched|SAVE (OK|FAILED)'
$lines | Select-String $show | ForEach-Object { "  " + ($_.Line -replace ' attached=.*?(\[BOUND\])', ' $1') }
"clips written  : $clipCount (first clip: $videoStreams video, $audioStreams audio streams)"
"error dialog   : $dialogSeen"

$b = $screens[[math]::Min($finalIndex, $screens.Count - 1)].Bounds
$want = "bounds=($($b.Left),$($b.Top))-($($b.Right),$($b.Bottom))"
$bound = @($lines | Select-String '\[BOUND\]') | Select-Object -Last 1
$onMonitor = $bound -and $bound.Line.Contains($want)
$savedOk = $clipCount -ge 1 -and [bool]($lines -match 'SAVE OK') -and $videoStreams -eq 1
switch ($Scenario) {
    'Audio' {
        $durations = $streams | ForEach-Object { [double]($_ -split ',')[1] }
        $spread = if ($durations) { [math]::Round((($durations | Measure-Object -Maximum).Maximum - ($durations | Measure-Object -Minimum).Minimum), 2) } else { -1 }
        "stream lengths : $($streams -join '  '); spread $spread s"
        $pass = $savedOk -and $audioStreams -ge 2 -and $spread -ge 0 -and $spread -lt 1
    }
    'Color' { "color error    : $colorError levels; patches visible on screen=$patchVisible"; if (-not $patchVisible) { 'RESULT: INCONCLUSIVE (another window covered the patches)'; exit 2 } $pass = $savedOk -and $colorError -ge 0 -and $colorError -le 6 }
    'NoAudio' { $pass = $savedOk -and $videoStreams -eq 1 -and $audioStreams -eq 0 }
    'ToggleRace' {
        $toggle = ($lines | Select-String 'Replay enabled toggled: 1 -> 0' | Select-Object -Last 1).LineNumber
        $startedAfter = @($lines | Select-String 'BufferThread started' | Where-Object LineNumber -gt $toggle).Count
        $pressed = [bool]($lines -match 'HOTKEY_REPLAY_SAVE matched')
        "toggle         : seen=$([bool]$toggle); buffer starts after untick=$startedAfter; F5 reached app=$pressed"
        $pass = $toggle -and $startedAfter -eq 0 -and -not $pressed -and $clipCount -eq 0
    }
    'RecordingLeak' {
        "recording      : file $clipMb MB, private memory grew $growthMb MB over 15 s"
        $violations = @($lines | Select-String 'thread ownership violation').Count
        $stopTimedOut = [bool]($lines -match 'Thread did not exit')
        "recording stop : timed out=$stopTimedOut; NVENC ownership violations=$violations"
        $pass = $clipCount -eq 1 -and $clipMb -ge 1 -and $growthMb -lt 50 -and -not $stopTimedOut -and $violations -eq 0
    }
    'MissingMonitor' {
        $pass = $dialogSeen -and $clipCount -eq 0
    }
    { $_ -like 'AutoClip*' } {
        $init = $lines | Select-String "KillFeedSampler: Initialized for '[^']+', region \((\d+),(\d+)\)" | Select-Object -Last 1
        $captureWidth = [int]($lines | Select-String 'Final capture params: (\d+)x' | Select-Object -Last 1).Matches[0].Groups[1].Value
        $wantX = [int][math]::Floor(0.4623 * $b.Width) - ($b.Width - $captureWidth) / 2
        $warned = [bool]($lines -match "' is on monitor")
        $wantWarned = $foregroundScreen -ne $startIndex
        "sampler region : want x=$wantX, got $(if ($init) { $init.Matches[0].Groups[1].Value } else { 'no init' })"
        "monitor warning: want $wantWarned, got $warned"
        $pass = $onMonitor -and $init -and [int]$init.Matches[0].Groups[1].Value -eq $wantX -and $warned -eq $wantWarned
    }
    'Renumbered' {
        $savedIndex = Get-IniValue $iniAfter 'MonitorIndex'
        "bound monitor  : want $want, match=$onMonitor; saved MonitorIndex=$savedIndex"
        $pass = $savedOk -and $onMonitor -and $savedIndex -eq "$otherIndex"
    }
    default {
        $savedId = [bool](Get-IniValue $iniAfter 'MonitorId')
        "bound monitor  : want $want, match=$onMonitor; MonitorId saved=$savedId"
        $pass = $savedOk -and $onMonitor -and $savedId
    }
}
if ($pass) { 'RESULT: PASS'; exit 0 }
'RESULT: FAIL'; exit 1
