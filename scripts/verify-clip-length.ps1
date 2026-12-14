<#
Checks clip length on the real lwsr.exe: the short-clip key, the whole-buffer save key, the auto-clip
"before kill" length, and a manual save absorbing a pending auto-clip.
Talks to lwsr.exe only by posting messages to its own control window and reading its ini, log and
clips. Sends no keyboard or mouse input. Backs up bin\lwsr_config.ini and restores it.
Needs NVENC and ffprobe on PATH.
#>
param(
    [string]$Exe = "$PSScriptRoot\..\bin\lwsr.exe"
)
$ErrorActionPreference = 'Stop'
Add-Type -Namespace ClipLength -Name U32 -MemberDefinition @'
[DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, System.IntPtr lp);
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(System.IntPtr h, out uint pid);
[DllImport("user32.dll")] public static extern System.IntPtr GetDlgItem(System.IntPtr h, int id);
[DllImport("user32.dll")] public static extern bool PostMessage(System.IntPtr h, uint msg, System.IntPtr w, System.IntPtr l);
[DllImport("user32.dll", SetLastError = true)] static extern bool RegisterHotKey(System.IntPtr h, int id, uint mods, uint vk);
[DllImport("user32.dll")] static extern bool UnregisterHotKey(System.IntPtr h, int id);
public delegate bool EnumProc(System.IntPtr h, System.IntPtr lp);
public static int TryClaim(uint vk) {
    bool ok = RegisterHotKey(System.IntPtr.Zero, 0xB016, 0, vk);
    int err = Marshal.GetLastWin32Error();
    if (ok) UnregisterHotKey(System.IntPtr.Zero, 0xB016);
    return ok ? 0 : (err == 0 ? 1 : err);
}
'@
$WM_COMMAND = 0x111
$WM_HOTKEY = 0x312
$WM_AUTOCLIP_SAVE = 0x402
$HOTKEY_REPLAY_SAVE = 1
$HOTKEY_REPLAY_SHORT_SAVE = 3
$ID_BTN_CLOSE = 1005
$ID_BTN_SETTINGS = 1013
$tempClipName = '\.lwsr-(partial|recording)\.mp4$'

function Assert-Check([bool]$ok, [string]$name, [string]$detail) {
    [Console]::Out.WriteLine("$(if ($ok) { 'PASS' } else { 'FAIL' })  $name  $detail")
    return $ok
}
function Find-Control([int]$processId) {
    $script:foundControl = $null
    $null = [ClipLength.U32]::EnumWindows({ param($h, $lp)
        $owner = 0; $null = [ClipLength.U32]::GetWindowThreadProcessId($h, [ref]$owner)
        if ($owner -eq $processId -and [ClipLength.U32]::GetDlgItem($h, $ID_BTN_SETTINGS) -ne [IntPtr]::Zero) { $script:foundControl = $h; return $false }
        $true }, [IntPtr]::Zero)
    $script:foundControl
}
function Read-SharedText([string]$path) {
    $fs = [IO.File]::Open($path, 'Open', 'Read', 'ReadWrite'); $sr = [IO.StreamReader]::new($fs); $text = $sr.ReadToEnd(); $sr.Dispose(); $text
}
function Get-LogText([datetime]$since) {
    $log = Get-ChildItem $debugDir -Filter 'lwsr_log_*.txt' -ErrorAction SilentlyContinue | Where-Object LastWriteTime -ge $since | Sort-Object LastWriteTime | Select-Object -Last 1
    if ($log) { Read-SharedText $log.FullName } else { '' }
}
function Wait-Log([datetime]$since, [string]$pattern, [int]$timeoutMs) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $timeoutMs) {
        if ((Get-LogText $since) -match $pattern) { return $true }
        Start-Sleep -Milliseconds 50
    }
    $false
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
function Get-Clips { @(Get-ChildItem $saveDir -Recurse -Filter '*.mp4' | Where-Object Name -notmatch $tempClipName | Sort-Object LastWriteTime) }
function Get-SavesDone { ([regex]::Matches((Get-LogText $runStarted), '_SAVE_COMPLETE')).Count }
function Wait-NewClip([int]$before, [int]$timeoutMs) {
    $doneBefore = Get-SavesDone
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $timeoutMs) {
        $clips = Get-Clips
        if ($clips.Count -gt $before -and (Get-SavesDone) -gt $doneBefore) {
            $f = $clips[-1]
            try { $s = [IO.File]::Open($f.FullName, 'Open', 'Read', 'None'); $s.Dispose(); return $f } catch { }
        }
        Start-Sleep -Milliseconds 50
    }
    $null
}
function Get-ClipFacts([string]$path) {
    $probe = ffprobe -v error -show_entries 'format=duration:stream=index,codec_type,start_time,duration' -of json $path | ConvertFrom-Json
    $video = @($probe.streams | Where-Object codec_type -eq 'video')[0]
    $videoEnd = [double]$video.start_time + [double]$video.duration
    $audioEnds = @($probe.streams | Where-Object codec_type -eq 'audio' | ForEach-Object { [double]$_.start_time + [double]$_.duration })
    $firstFlags = "$(ffprobe -v error -select_streams v:0 -show_entries packet=flags -read_intervals '%+#1' -of csv=p=0 $path)".Trim()
    [pscustomobject]@{
        Seconds   = [math]::Round([double]$probe.format.duration, 3)
        VideoEnd  = [math]::Round($videoEnd, 3)
        AudioEnds = $audioEnds
        FirstKey  = $firstFlags.StartsWith('K')
        Name      = Split-Path $path -Leaf
    }
}
function Start-App([hashtable]$values) {
    $text = $baseText
    foreach ($k in $values.Keys) { $s, $n = $k -split '\.', 2; $text = Set-IniValue $text $s $n $values[$k] }
    [IO.File]::WriteAllText($ini, $text, $ansi)
    $script:runStarted = Get-Date
    Start-Process $Exe -WorkingDirectory $bin -PassThru
}
function Stop-App($proc) {
    if (-not $proc -or $proc.HasExited) { return }
    $control = Find-Control $proc.Id
    if ($control -and $control -ne [IntPtr]::Zero) { $null = [ClipLength.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_CLOSE, [IntPtr]::Zero) }
    if (-not $proc.WaitForExit(15000)) { $proc.Kill(); $null = $proc.WaitForExit(5000) }
}
function Send-Hotkey($control, [int]$id) { $null = [ClipLength.U32]::PostMessage($control, $WM_HOTKEY, [IntPtr]$id, [IntPtr]::Zero) }
function Send-AutoClip($control) { $null = [ClipLength.U32]::PostMessage($control, $WM_AUTOCLIP_SAVE, [IntPtr]::Zero, [IntPtr]::Zero) }
function Test-InRange([double]$v, [double]$lo, [double]$hi) { $v -ge $lo -and $v -le $hi }

$Exe = (Resolve-Path $Exe).Path
$bin = Split-Path $Exe
$ini = Join-Path $bin 'lwsr_config.ini'
$debugDir = Join-Path $bin 'Debug'
. "$PSScriptRoot\app-driver.ps1"
Enter-AppDriver

$ansi = [Text.Encoding]::GetEncoding([cultureinfo]::CurrentCulture.TextInfo.ANSICodePage)
$saveDir = Join-Path $env:TEMP "lwsr-clip-length-$PID"
$null = New-Item -ItemType Directory -Force $saveDir
$backup = "$ini.clip-length-backup"
$hadIni = Test-Path $ini
if ($hadIni) { Copy-Item $ini $backup -Force }
$proc = $null
$ok = $true
try {
    $text = if ($hadIni) { [IO.File]::ReadAllText($ini, $ansi) } else { '' }
    $saveKey = [int]([regex]::Match($text, '(?m)^SaveKey=(.*)$').Groups[1].Value.Trim())
    if (-not $saveKey) { $saveKey = 0x78 }
    $markerKey = [int]([regex]::Match($text, '(?ms)^\[Markers\].*?^Key=(\d+)').Groups[1].Value)
    if (-not $markerKey) { $markerKey = 0x75 }
    $shortKey = 0
    foreach ($candidate in @(0x76, 0x77, 0x79, 0x7A, 0x7B)) {
        if ($candidate -eq $saveKey -or $candidate -eq $markerKey) { continue }
        if ([ClipLength.U32]::TryClaim([uint32]$candidate) -eq 0) { $shortKey = $candidate; break }
    }
    if (-not $shortKey) { throw 'No free key for the short-clip key.' }
    Write-Output "exe        : $Exe"
    Write-Output "short key  : 0x$('{0:X2}' -f $shortKey)"
    $text = Set-IniValue $text 'Recording' 'SavePath' $saveDir
    $text = Set-IniValue $text 'Debug' 'Logging' '1'
    $text = Set-IniValue $text 'AutoClip' 'Enabled' '0'
    $text = Set-IniValue $text 'ReplayBuffer' 'Duration' '20'
    $text = Set-IniValue $text 'ReplayBuffer' 'ShortSaveKey' "$shortKey"
    $text = Set-IniValue $text 'ReplayBuffer' 'ShortClipSeconds' '8'
    $baseText = $text

    $proc = Start-App @{ 'ReplayBuffer.Enabled' = '1'; 'AutoClip.BeforeSec' = '5'; 'AutoClip.DelaySec' = '0' }
    if (-not (Wait-Log $runStarted 'ready for saves' 45000)) { throw 'Replay buffer did not become ready within 45 s.' }
    $control = Find-Control $proc.Id
    if (-not $control) { throw 'No control window.' }
    $held = [ClipLength.U32]::TryClaim([uint32]$shortKey)
    $ok = (Assert-Check ($held -eq 1409) 'short key held while buffering' "RegisterHotKey error=$held") -and $ok
    Start-Sleep -Seconds 15

    $clip = $null
    Send-Hotkey $control $HOTKEY_REPLAY_SHORT_SAVE
    $clip = Wait-NewClip 0 20000
    $ok = (Assert-Check ($null -ne $clip) 'short save wrote a clip' '') -and $ok
    if ($clip) {
        $f = Get-ClipFacts $clip.FullName
        $ok = (Assert-Check (Test-InRange $f.Seconds 8.0 9.0) 'short clip is 8.0 to 9.0 s' "$($f.Seconds) s $($f.Name)") -and $ok
        $ok = (Assert-Check $f.FirstKey 'short clip starts on a keyframe' '') -and $ok
        $gaps = @($f.AudioEnds | ForEach-Object { [math]::Round([math]::Abs($_ - $f.VideoEnd), 3) })
        $ok = (Assert-Check ($gaps.Count -gt 0 -and -not ($gaps | Where-Object { $_ -gt 0.2 })) 'audio ends within 0.2 s of video' "video end $($f.VideoEnd) s, audio gaps $($gaps -join ', ') s") -and $ok
    }

    $before = (Get-Clips).Count
    Send-Hotkey $control $HOTKEY_REPLAY_SAVE
    $clip = Wait-NewClip $before 20000
    $ok = (Assert-Check ($null -ne $clip) 'save key wrote a clip' '') -and $ok
    if ($clip) {
        $f = Get-ClipFacts $clip.FullName
        $ok = (Assert-Check (Test-InRange $f.Seconds 15.0 21.0) 'save key clip is the buffered length (15 to 21 s)' "$($f.Seconds) s $($f.Name)") -and $ok
    }

    $before = (Get-Clips).Count
    Send-AutoClip $control
    $clip = Wait-NewClip $before 20000
    Start-Sleep -Seconds 2
    $ok = (Assert-Check ($null -ne $clip -and (Get-Clips).Count -eq $before + 1) 'auto-clip wrote one clip' '') -and $ok
    if ($clip) {
        $f = Get-ClipFacts $clip.FullName
        $ok = (Assert-Check ((Test-InRange $f.Seconds 5.0 5.6) -and $f.Name -like 'AutoClip*') 'auto-clip is BeforeSec 5 + delay 0 (5.0 to 5.6 s)' "$($f.Seconds) s $($f.Name)") -and $ok
    }
    Stop-App $proc; $proc = $null

    $proc = Start-App @{ 'ReplayBuffer.Enabled' = '1'; 'AutoClip.BeforeSec' = '10'; 'AutoClip.DelaySec' = '6' }
    if (-not (Wait-Log $runStarted 'ready for saves' 45000)) { throw 'Replay buffer did not become ready within 45 s.' }
    $control = Find-Control $proc.Id
    Start-Sleep -Seconds 15
    $before = (Get-Clips).Count
    Send-AutoClip $control
    Start-Sleep -Seconds 2
    Send-Hotkey $control $HOTKEY_REPLAY_SHORT_SAVE
    $clip = Wait-NewClip $before 20000
    Start-Sleep -Seconds 9
    $log = Get-LogText $runStarted
    $count = (Get-Clips).Count - $before
    $ok = (Assert-Check ($count -eq 1) 'auto-clip then manual save wrote exactly one clip, 9 s after the 6 s delay' "clips=$count") -and $ok
    $ok = (Assert-Check ($log -match 'Manual save absorbed the pending auto-clip') 'absorb line in the log' '') -and $ok
    $ok = (Assert-Check ($log -notmatch 'Auto-clip save started') 'no auto-clip save started' '') -and $ok
    if ($clip) {
        $f = Get-ClipFacts $clip.FullName
        $ok = (Assert-Check ((Test-InRange $f.Seconds 12.0 12.6) -and $f.Name -like 'Replay*') 'absorbed clip is the longer length, BeforeSec 10 + 2 s, named as a manual save' "$($f.Seconds) s $($f.Name)") -and $ok
    }
    Stop-App $proc; $proc = $null

    $proc = Start-App @{ 'ReplayBuffer.Enabled' = '0' }
    if (-not (Wait-Log $runStarted 'WM_DEFERRED_INIT: complete' 20000)) { throw 'Deferred init did not finish within 20 s.' }
    Start-Sleep -Milliseconds 300
    $free = [ClipLength.U32]::TryClaim([uint32]$shortKey)
    $ok = (Assert-Check ($free -eq 0) 'short key free while replay is off' "RegisterHotKey error=$free") -and $ok
}
catch {
    $ok = Assert-Check $false 'script ran to the end' "$_"
}
finally {
    Stop-App $proc
    if ($hadIni) { Copy-Item $backup $ini -Force; Remove-Item $backup -ErrorAction SilentlyContinue }
    elseif (Test-Path $ini) { Remove-Item $ini -Force }
    Remove-Item $saveDir -Recurse -Force -ErrorAction SilentlyContinue
    if ($AppDriverGate) { $AppDriverGate.ReleaseMutex(); $AppDriverGate.Dispose() }
}

if ($ok) { Write-Output 'RESULT: PASS'; exit 0 }
Write-Output 'RESULT: FAIL'
exit 1
