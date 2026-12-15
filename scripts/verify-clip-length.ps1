<#
Checks clip length by game profile on the real lwsr.exe.
  - Save key with Everything else at before 6, after 4: a "Saving in 4 s" notice, one clip of 10 to 11 s,
    written at least 4 s after the press.
  - A second press during the wait joins the same clip.
  - The short key during the wait writes its own clip at once, and the waiting clip still arrives.
  - A posted auto-clip writes one clip.
  - The derived buffer length is written to [ReplayBuffer] Duration.
  - A [Game.verifytest] profile for the picked process is used by the next press (INCONCLUSIVE when
    nothing was picked).
  - With replay off, the save key is refused at the press and the short key is not held.
  - The short key and then at once the save key with after 0 leave two clips.
  - Close two seconds into a 6 s wait leaves one playable clip under its final name of about before + 2 s.
Talks to lwsr.exe only by posting messages to its own control window and reading its ini, log and
clips. Sends no keyboard or mouse input. Backs up bin\lwsr_config.ini and restores it on every exit.
Needs NVENC and ffprobe on PATH.
#>
param(
    [string]$Exe = "$PSScriptRoot\..\bin\lwsr.exe"
)
. "$PSScriptRoot\app-driver.ps1"
Enter-AppDriver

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
$triggerLine = 'Clip trigger: kind=(?<kind>\S+) profile=(?<profile>\S+) before=(?<before>\d+) after=(?<after>\d+) process=''(?<process>[^'']*)'' (?<join>started|joined)'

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
function Get-Triggers { @([regex]::Matches((Get-LogText $runStarted), $triggerLine)) }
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
function Get-TempClips { @(Get-ChildItem $saveDir -Recurse -Filter '*.mp4' | Where-Object Name -match $tempClipName) }
function Wait-ClipCount([int]$count, [int]$timeoutMs) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $timeoutMs) {
        $clips = Get-Clips
        if ($clips.Count -ge $count) {
            $closed = $true
            foreach ($c in $clips) { try { $s = [IO.File]::Open($c.FullName, 'Open', 'Read', 'None'); $s.Dispose() } catch { $closed = $false } }
            if ($closed) { return $clips }
        }
        Start-Sleep -Milliseconds 50
    }
    @(Get-Clips)
}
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
    $firstFlags = "$(ffprobe -v error -select_streams v:0 -show_entries packet=flags -read_intervals '%+#1' -of csv=p=0 $path)".Trim()
    [pscustomobject]@{
        Seconds  = [math]::Round([double]$probe.format.duration, 3)
        FirstKey = $firstFlags.StartsWith('K')
        Name     = Split-Path $path -Leaf
    }
}
function Start-App([hashtable]$values) {
    $text = $baseText
    foreach ($k in $values.Keys) { $s, $n = $k -split '\|', 2; $text = Set-IniValue $text $s $n $values[$k] }
    [IO.File]::WriteAllText($ini, $text, $ansi)
    $script:runStarted = Get-Date
    Start-Process $Exe -WorkingDirectory $bin -PassThru
}
function Stop-App($proc) {
    if (-not $proc -or $proc.HasExited) { return }
    $control = Find-Control $proc.Id
    if ($control -and $control -ne [IntPtr]::Zero) { $null = [ClipLength.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_CLOSE, [IntPtr]::Zero) }
    if (-not $proc.WaitForExit(30000)) { $proc.Kill(); $null = $proc.WaitForExit(5000) }
}
function Start-Buffering([hashtable]$values) {
    $p = Start-App $values
    if (-not (Wait-Log $runStarted 'ready for saves' 45000)) { throw 'Replay buffer did not become ready within 45 s.' }
    $script:control = Find-Control $p.Id
    if (-not $script:control) { throw 'No control window.' }
    $p
}
function Send-Hotkey([int]$id) { $null = [ClipLength.U32]::PostMessage($control, $WM_HOTKEY, [IntPtr]$id, [IntPtr]::Zero) }
function Send-AutoClip { $null = [ClipLength.U32]::PostMessage($control, $WM_AUTOCLIP_SAVE, [IntPtr]::Zero, [IntPtr]::Zero) }
function Test-InRange([double]$v, [double]$lo, [double]$hi) { $v -ge $lo -and $v -le $hi }
function Check-Clip($clip, [double]$lo, [double]$hi, [string]$name, [string]$like) {
    if (-not $clip) { return Assert-Check $false $name 'no clip' }
    $f = Get-ClipFacts $clip.FullName
    Assert-Check ((Test-InRange $f.Seconds $lo $hi) -and $f.FirstKey -and $f.Name -like $like) $name "$($f.Seconds) s, keyframe start=$($f.FirstKey), $($f.Name)"
}

$Exe = (Resolve-Path $Exe).Path
$bin = Split-Path $Exe
$ini = Join-Path $bin 'lwsr_config.ini'
$debugDir = Join-Path $bin 'Debug'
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
    foreach ($kv in @(
            @('Recording', 'SavePath', $saveDir), @('Debug', 'Logging', '1'), @('AutoClip', 'Enabled', '0'),
            @('ReplayBuffer', 'ShortSaveKey', "$shortKey"), @('ReplayBuffer', 'ShortClipSeconds', '8'),
            @('Game.default', 'BeforeSec', '6'), @('Game.default', 'AfterSec', '4'),
            @('Game.marathon', 'BeforeSec', '20'), @('Game.marathon', 'AfterSec', '0'),
            @('Game.destiny2', 'BeforeSec', '6'), @('Game.destiny2', 'AfterSec', '4'))) {
        $text = Set-IniValue $text $kv[0] $kv[1] $kv[2]
    }
    $baseText = $text

    $proc = Start-Buffering @{ 'ReplayBuffer|Enabled' = '1' }
    $held = [ClipLength.U32]::TryClaim([uint32]$shortKey)
    $ok = (Assert-Check ($held -eq 1409) 'short key held while buffering' "RegisterHotKey error=$held") -and $ok
    Start-Sleep -Seconds 20

    $before = (Get-Clips).Count
    $pressed = [Diagnostics.Stopwatch]::StartNew()
    Send-Hotkey $HOTKEY_REPLAY_SAVE
    $clip = Wait-NewClip $before 20000
    $waitedMs = $pressed.ElapsedMilliseconds
    $t = @(Get-Triggers)
    $first = if ($t.Count) { $t[0] } else { $null }
    $log = Get-LogText $runStarted
    $ok = (Assert-Check ($null -ne $first -and $first.Groups['profile'].Value -eq 'default' -and $first.Groups['before'].Value -eq '6' -and $first.Groups['after'].Value -eq '4' -and $first.Groups['kind'].Value -eq 'save-key') 'trigger line: save-key, default, before 6, after 4' "$(if ($first) { $first.Value })") -and $ok
    $ok = (Assert-Check ($log -match 'Notice: Saving in 4 s') 'notice "Saving in 4 s" at the press' '') -and $ok
    $ok = (Assert-Check ($waitedMs -ge 4000) 'clip appears at least 4 s after the press' "$waitedMs ms") -and $ok
    $ok = (Check-Clip $clip 10.0 11.0 'clip is before 6 + after 4 (10 to 11 s)' 'Replay*') -and $ok
    $picked = if ($first) { $first.Groups['process'].Value } else { '' }
    Write-Output "picked     : '$picked'"

    $before = (Get-Clips).Count
    Send-Hotkey $HOTKEY_REPLAY_SAVE
    Start-Sleep -Seconds 2
    Send-Hotkey $HOTKEY_REPLAY_SAVE
    $clip = Wait-NewClip $before 20000
    Start-Sleep -Seconds 3
    $count = (Get-Clips).Count - $before
    $t = @(Get-Triggers)
    $ok = (Assert-Check ($t.Count -ge 3 -and $t[-1].Groups['join'].Value -eq 'joined') 'second press during the wait joined' "$(if ($t.Count) { $t[-1].Value })") -and $ok
    $ok = (Assert-Check ((Get-LogText $runStarted) -match 'Notice: Extended, saving in 4 s') 'notice "Extended, saving in 4 s"' '') -and $ok
    $ok = (Assert-Check ($count -eq 1) 'two presses wrote one clip' "clips=$count") -and $ok
    $ok = (Check-Clip $clip 12.0 13.0 'joined clip is before 6 + 6 s waited (12 to 13 s)' 'Replay*') -and $ok

    $before = (Get-Clips).Count
    Send-Hotkey $HOTKEY_REPLAY_SAVE
    Start-Sleep -Seconds 1
    Send-Hotkey $HOTKEY_REPLAY_SHORT_SAVE
    $short = Wait-NewClip $before 3000
    $pending = Wait-NewClip ($before + 1) 20000
    Start-Sleep -Seconds 2
    $count = (Get-Clips).Count - $before
    $ok = (Assert-Check ($count -eq 2) 'short key during the wait wrote its own clip, and the waiting clip arrived' "clips=$count") -and $ok
    $ok = (Check-Clip $short 8.0 9.0 'short clip is 8 to 9 s, written at once' 'Replay*') -and $ok
    $ok = (Check-Clip $pending 10.0 11.0 'waiting clip is still 10 to 11 s' 'Replay*') -and $ok

    $before = (Get-Clips).Count
    Send-AutoClip
    $clip = Wait-NewClip $before 20000
    Start-Sleep -Seconds 2
    $count = (Get-Clips).Count - $before
    $t = @(Get-Triggers)
    $ok = (Assert-Check ($t.Count -and $t[-1].Groups['kind'].Value -eq 'auto-clip') 'auto-clip trigger line' "$(if ($t.Count) { $t[-1].Value })") -and $ok
    $ok = (Assert-Check ($count -eq 1) 'posted auto-clip wrote one clip' "clips=$count") -and $ok
    $ok = (Check-Clip $clip 10.0 11.0 'auto-clip is before 6 + after 4 (10 to 11 s)' 'AutoClip*') -and $ok
    Stop-App $proc; $proc = $null

    $duration = [regex]::Match([IO.File]::ReadAllText($ini, $ansi), '(?ms)^\[ReplayBuffer\].*?^Duration=(\d+)').Groups[1].Value
    $ok = (Assert-Check ($duration -eq '20') 'derived buffer length written to [ReplayBuffer] Duration (Marathon 20 + 0)' "Duration=$duration") -and $ok

    $exeName = if ($picked) { "$picked.exe".ToLowerInvariant() } else { '' }
    $claimed = $exeName -in 'marathon.exe', 'marathon-win64-shipping.exe', 'destiny2.exe'
    if (-not $picked -or $claimed) {
        [Console]::Out.WriteLine("INCONCLUSIVE  per-game selection  picked process '$picked' $(if ($claimed) { 'already has a shipped profile' } else { 'is empty' })")
    } else {
        $proc = Start-Buffering @{ 'ReplayBuffer|Enabled' = '1'; 'Game.verifytest|Name' = 'verifytest'; 'Game.verifytest|Exes' = $exeName; 'Game.verifytest|BeforeSec' = '7'; 'Game.verifytest|AfterSec' = '3' }
        Start-Sleep -Seconds 12
        $before = (Get-Clips).Count
        Send-Hotkey $HOTKEY_REPLAY_SAVE
        $clip = Wait-NewClip $before 20000
        $t = @(Get-Triggers)
        $ok = (Assert-Check ($t.Count -and $t[0].Groups['profile'].Value -eq 'verifytest' -and $t[0].Groups['before'].Value -eq '7' -and $t[0].Groups['after'].Value -eq '3') "press over '$picked' used [Game.verifytest]" "$(if ($t.Count) { $t[0].Value })") -and $ok
        $ok = (Check-Clip $clip 10.0 11.0 'verifytest clip is before 7 + after 3 (10 to 11 s)' '*') -and $ok
        Stop-App $proc; $proc = $null
    }

    $proc = Start-Buffering @{ 'ReplayBuffer|Enabled' = '1'; 'Game.default|AfterSec' = '0' }
    Start-Sleep -Seconds 12
    $before = (Get-Clips).Count
    Send-Hotkey $HOTKEY_REPLAY_SHORT_SAVE
    Send-Hotkey $HOTKEY_REPLAY_SAVE
    $null = Wait-ClipCount ($before + 2) 30000
    Start-Sleep -Seconds 2
    $new = @(Get-Clips | Select-Object -Skip $before)
    $ok = (Assert-Check ($new.Count -eq 2) 'short key then at once the save key with after 0 wrote two clips' "clips=$($new.Count)") -and $ok
    $lengths = @($new | ForEach-Object { (Get-ClipFacts $_.FullName).Seconds } | Sort-Object)
    $ok = (Assert-Check ($lengths.Count -eq 2 -and (Test-InRange $lengths[0] 6.0 7.0) -and (Test-InRange $lengths[1] 8.0 9.0)) 'they are the save (6 to 7 s) and the short clip (8 to 9 s)' "$($lengths -join ' s, ') s") -and $ok
    Stop-App $proc; $proc = $null

    $proc = Start-Buffering @{ 'ReplayBuffer|Enabled' = '1'; 'Game.default|AfterSec' = '6' }
    Start-Sleep -Seconds 12
    $before = (Get-Clips).Count
    Send-Hotkey $HOTKEY_REPLAY_SAVE
    Start-Sleep -Seconds 2
    $null = [ClipLength.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_CLOSE, [IntPtr]::Zero)
    $exited = $proc.WaitForExit(60000)
    $ok = (Assert-Check $exited 'Close two seconds into a 6 s wait ended the app' '') -and $ok
    if ($exited) { $proc = $null }
    $new = @(Get-Clips | Select-Object -Skip $before)
    $temp = @(Get-TempClips)
    $ok = (Assert-Check ($new.Count -eq 1 -and $temp.Count -eq 0) 'Close during the wait left one clip under its final name' "clips=$($new.Count) temporary=$($temp.Count)") -and $ok
    $ok = (Check-Clip $(if ($new.Count) { $new[-1] }) 8.0 10.0 'clip written at Close is before 6 + about 2 s (8 to 10 s)' 'Replay*') -and $ok

    $proc = Start-App @{ 'ReplayBuffer|Enabled' = '0' }
    if (-not (Wait-Log $runStarted 'WM_DEFERRED_INIT: complete' 20000)) { throw 'Deferred init did not finish within 20 s.' }
    Start-Sleep -Milliseconds 300
    $free = [ClipLength.U32]::TryClaim([uint32]$shortKey)
    $ok = (Assert-Check ($free -eq 0) 'short key free while replay is off' "RegisterHotKey error=$free") -and $ok
    $control = Find-Control $proc.Id
    Send-Hotkey $HOTKEY_REPLAY_SAVE
    $refused = Wait-Log $runStarted 'HOTKEY_REPLAY_SAVE matched' 5000
    Start-Sleep -Milliseconds 500
    $ok = (Assert-Check ($refused -and (Get-Triggers).Count -eq 0) 'save key refused at the press while replay is off' "trigger lines=$((Get-Triggers).Count)") -and $ok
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
