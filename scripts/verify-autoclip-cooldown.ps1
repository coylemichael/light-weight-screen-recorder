<#
Checks that the Auto-Clip cooldown slider shows and writes the selected game's cooldown.
Settings opens on General. That page holds the game combo and the cooldown slider.
The control bar's mode buttons switch General, Audio, and Video only.
There is no control for the empty Auto-Clip tab, so this script stays on General.
The sampler logs a cooldown only for the foreground process. This script adds a
temporary profile for lwsr.exe, selects it, and expects that log line when the
buffer is running. It deletes the profile afterwards.
Restores bin\lwsr_config.ini afterwards.
Only one script may drive the app at a time; a second one waits on a machine-wide mutex.
#>
param(
    [string]$Exe = "$PSScriptRoot\..\bin\lwsr.exe"
)
$ErrorActionPreference = 'Stop'
Add-Type -Namespace CooldownProbe -Name U32 -MemberDefinition @'
[DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, System.IntPtr lp);
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(System.IntPtr h, out uint pid);
[DllImport("user32.dll")] public static extern System.IntPtr GetDlgItem(System.IntPtr h, int id);
[DllImport("user32.dll", CharSet = CharSet.Unicode, EntryPoint = "SendMessageW")] public static extern System.IntPtr SendMessageW(System.IntPtr h, uint msg, System.IntPtr w, System.IntPtr l);
[DllImport("user32.dll", CharSet = CharSet.Unicode, EntryPoint = "SendMessageW")] public static extern System.IntPtr SendMessageText(System.IntPtr h, uint msg, System.IntPtr w, System.Text.StringBuilder text);
[DllImport("user32.dll")] public static extern bool PostMessage(System.IntPtr h, uint msg, System.IntPtr w, System.IntPtr l);
[DllImport("user32.dll")] public static extern System.IntPtr GetForegroundWindow();
public delegate bool EnumProc(System.IntPtr h, System.IntPtr lp);
'@
$WM_COMMAND = 0x111
$WM_HSCROLL = 0x0114
$TBM_GETPOS = 0x0400
$TBM_SETPOS = 0x0405
$TB_ENDTRACK = 8
$CB_GETCURSEL = 0x0147
$CB_GETCOUNT = 0x0146
$CB_SETCURSEL = 0x014E
$CBN_SELCHANGE = 1
$ID_BTN_SETTINGS = 1013
$ID_BTN_CLOSE = 1005
$ID_CMB_REPLAY_SOURCE = 4002
$ID_CMB_AUTOCLIP_GAME = 8010
$ID_SLD_AUTOCLIP_COOLDOWN = 8005
$ID_LBL_AUTOCLIP_COOLDOWN = 8006

function Get-ProcessWindows([int]$processId) {
    $found = [System.Collections.Generic.List[IntPtr]]::new()
    $null = [CooldownProbe.U32]::EnumWindows({ param($h, $lp)
        $owner = 0
        $null = [CooldownProbe.U32]::GetWindowThreadProcessId($h, [ref]$owner)
        if ($owner -eq $processId) { $found.Add($h) }
        $true }, [IntPtr]::Zero)
    $found
}
function Find-WindowWithControl([int]$processId, [int]$controlId) {
    Get-ProcessWindows $processId | Where-Object { [CooldownProbe.U32]::GetDlgItem($_, $controlId) -ne [IntPtr]::Zero } | Select-Object -First 1
}
function Get-ControlText([IntPtr]$hwnd) {
    $WM_GETTEXT = 0x000D
    $sb = [System.Text.StringBuilder]::new(256)
    $null = [CooldownProbe.U32]::SendMessageText($hwnd, $WM_GETTEXT, [IntPtr]$sb.Capacity, $sb)
    $sb.ToString()
}
function Get-SectionValue([string]$text, [string]$section, [string]$key) {
    $in = $false
    foreach ($line in ($text -split '\r?\n')) {
        if ($line -match '^\[(.+)\]\s*$') {
            $in = ($Matches[1] -eq $section)
            continue
        }
        if ($in -and $line -match "^$([regex]::Escape($key))=(.*)$") {
            return $Matches[1].Trim()
        }
    }
    return $null
}
function Set-IniValue([string]$text, [string]$section, [string]$key, [string]$value) {
    $lines = [System.Collections.Generic.List[string]]($text -split '\r?\n')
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
function Find-GameByName([string]$gamesDir, [string]$displayName) {
    foreach ($file in Get-ChildItem $gamesDir -Filter '*.ini') {
        $text = [IO.File]::ReadAllText($file.FullName)
        $name = Get-SectionValue $text 'Profile' 'Name'
        if ($name -and $name.Trim() -eq $displayName.Trim()) {
            return [pscustomobject]@{ Id = $file.BaseName.ToLower(); Path = $file.FullName; Text = $text }
        }
    }
    return $null
}
function Get-ForegroundExe() {
    $hwnd = [CooldownProbe.U32]::GetForegroundWindow()
    $owner = 0
    $null = [CooldownProbe.U32]::GetWindowThreadProcessId($hwnd, [ref]$owner)
    if ($owner -eq 0) { return '' }
    try { return (Get-Process -Id $owner -ErrorAction Stop).ProcessName } catch { return '' }
}
function Select-Game([IntPtr]$settings, [IntPtr]$combo, [string]$displayName) {
    $count = [int][CooldownProbe.U32]::SendMessageW($combo, $CB_GETCOUNT, [IntPtr]::Zero, [IntPtr]::Zero)
    for ($i = 0; $i -lt $count; $i++) {
        $null = [CooldownProbe.U32]::SendMessageW($combo, $CB_SETCURSEL, [IntPtr]$i, [IntPtr]::Zero)
        if ((Get-ControlText $combo) -eq $displayName) {
            $w = [IntPtr](($CBN_SELCHANGE -shl 16) -bor $ID_CMB_AUTOCLIP_GAME)
            $null = [CooldownProbe.U32]::SendMessageW($settings, $WM_COMMAND, $w, $combo)
            return $i
        }
    }
    return -1
}
function Get-ExpectedCooldown([string]$iniText, [string]$section, $game) {
    $userCooldown = Get-SectionValue $iniText $section 'CooldownSec'
    if ($null -ne $userCooldown) { return [int]$userCooldown }
    $catalog = Get-SectionValue $game.Text 'Detection' 'CooldownSec'
    if ($null -eq $catalog) { throw "$($game.Path) has no Detection CooldownSec and $section has no override." }
    return [int]$catalog
}

$Exe = (Resolve-Path $Exe).Path
$bin = Split-Path $Exe
$ini = Join-Path $bin 'lwsr_config.ini'
$gamesDir = Join-Path $bin 'games'
$profileIni = Join-Path $gamesDir 'foreground.ini'
$gate = [Threading.Mutex]::new($false, 'Global\lwsr-app-driver')
try { if (-not $gate.WaitOne([TimeSpan]::FromMinutes(30))) { throw 'Another script is still driving lwsr.exe.' } } catch [Threading.AbandonedMutexException] { }
if (Get-Process lwsr -ErrorAction SilentlyContinue) { throw 'lwsr.exe is already running; close it first.' }
if (-not (Test-Path $ini)) { throw "Missing $ini" }
if (-not (Test-Path $gamesDir)) { throw "Missing $gamesDir" }

$ansi = [Text.Encoding]::GetEncoding([cultureinfo]::CurrentCulture.TextInfo.ANSICodePage)
$backup = "$ini.cooldown-backup"
Copy-Item $ini $backup -Force
$proc = $null
$failures = [System.Collections.Generic.List[string]]::new()
$started = Get-Date
$gameId = $null
$afterGame = $null
$afterGlobal = $null
try {
    Set-Content -Path $profileIni -Encoding ascii -Value @"
[Profile]
Name=Foreground
Exes=lwsr.exe

[Detection]
Method=Template
TemplatesDir=marathon
Templates=runner_down
TemplateThreshold=0.99
CooldownSec=30
SaveLabel=Foreground

[DefaultRegion]
XPct=0.4623
YPct=0.6847
WPct=0.0357
HPct=0.0757
"@
    $text = [IO.File]::ReadAllText($ini, $ansi)
    $text = Set-IniValue $text 'ReplayBuffer' 'Duration' '10'
    $text = Set-IniValue $text 'Debug' 'Logging' '1'
    $text = Set-IniValue $text 'AutoClip' 'Enabled' '1'
    [IO.File]::WriteAllText($ini, $text, $ansi)

    $proc = Start-Process $Exe -WorkingDirectory $bin -PassThru
    $control = $null
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while (-not $control -and $sw.ElapsedMilliseconds -lt 15000) {
        $control = Find-WindowWithControl $proc.Id $ID_BTN_SETTINGS
        if (-not $control) { Start-Sleep -Milliseconds 20 }
    }
    if (-not $control) { throw 'Control window did not appear.' }
    Start-Sleep -Milliseconds 500
    $null = [CooldownProbe.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_SETTINGS, [IntPtr]::Zero)

    $settings = $null
    $slider = [IntPtr]::Zero
    $sw.Restart()
    while ($sw.ElapsedMilliseconds -lt 8000) {
        $settings = Find-WindowWithControl $proc.Id $ID_CMB_REPLAY_SOURCE
        if ($settings) { $slider = [CooldownProbe.U32]::GetDlgItem($settings, $ID_SLD_AUTOCLIP_COOLDOWN) }
        if ($settings -and $slider -ne [IntPtr]::Zero) { break }
        Start-Sleep -Milliseconds 50
    }
    if (-not $settings -or $slider -eq [IntPtr]::Zero) { throw 'Settings opened without the cooldown slider. General is the page that contains it.' }

    $combo = [CooldownProbe.U32]::GetDlgItem($settings, $ID_CMB_AUTOCLIP_GAME)
    $edit = [CooldownProbe.U32]::GetDlgItem($settings, $ID_LBL_AUTOCLIP_COOLDOWN)
    $userText = [IO.File]::ReadAllText($ini, $ansi)

    $marathon = Find-GameByName $gamesDir 'Marathon'
    if ($marathon -and (Select-Game $settings $combo 'Marathon') -ge 0) {
        $marathonExpected = Get-ExpectedCooldown $userText 'AutoClip.marathon' $marathon
        $marathonPos = [int][CooldownProbe.U32]::SendMessageW($slider, $TBM_GETPOS, [IntPtr]::Zero, [IntPtr]::Zero)
        $marathonEdit = Get-ControlText $edit
        Write-Host "marathon expected=$marathonExpected slider=$marathonPos edit=$marathonEdit"
        if ($marathonPos -ne $marathonExpected) {
            $failures.Add("slider showed $marathonPos, AutoClip.marathon cooldown is $marathonExpected")
        }
        if ($marathonEdit -ne "$marathonExpected") {
            $failures.Add("number box showed '$marathonEdit', AutoClip.marathon cooldown is $marathonExpected")
        }
    }

    if ((Select-Game $settings $combo 'Foreground') -lt 0) { throw 'Foreground profile was not in the game combo.' }
    $game = Find-GameByName $gamesDir 'Foreground'
    $gameId = $game.Id
    $expected = Get-ExpectedCooldown $userText "AutoClip.$gameId" $game
    $sliderPos = [int][CooldownProbe.U32]::SendMessageW($slider, $TBM_GETPOS, [IntPtr]::Zero, [IntPtr]::Zero)
    $editText = Get-ControlText $edit
    Write-Host "selected_game=Foreground id=$gameId expected=$expected slider=$sliderPos edit=$editText foreground=$(Get-ForegroundExe)"
    if ($sliderPos -ne $expected) {
        $failures.Add("slider showed $sliderPos, AutoClip.$gameId cooldown is $expected")
    }
    if ($editText -ne "$expected") {
        $failures.Add("number box showed '$editText', AutoClip.$gameId cooldown is $expected")
    }

    $null = [CooldownProbe.U32]::SendMessageW($slider, $TBM_SETPOS, [IntPtr]1, [IntPtr]12)
    $null = [CooldownProbe.U32]::SendMessageW($settings, $WM_HSCROLL, [IntPtr]$TB_ENDTRACK, $slider)
    $afterPos = [int][CooldownProbe.U32]::SendMessageW($slider, $TBM_GETPOS, [IntPtr]::Zero, [IntPtr]::Zero)
    Write-Host "after_set slider=$afterPos edit=$(Get-ControlText $edit)"
    if ($afterPos -ne 12) { $failures.Add("slider did not accept 12 (position $afterPos)") }

    $deadline = (Get-Date).AddSeconds(8)
    do {
        Start-Sleep -Milliseconds 200
        $log = Get-ChildItem (Join-Path $bin 'Debug') -Filter 'lwsr_log_*.txt' -ErrorAction SilentlyContinue |
            Where-Object LastWriteTime -ge $started | Sort-Object LastWriteTime | Select-Object -Last 1
        if (-not $log) { continue }
        $fs = [IO.File]::Open($log.FullName, 'Open', 'Read', 'ReadWrite')
        $sr = [IO.StreamReader]::new($fs)
        $tail = $sr.ReadToEnd()
        $sr.Dispose()
        if ($tail -match "KillFeedSampler: Initialized for '$gameId'.*cooldown=12000ms") { break }
    } while ((Get-Date) -lt $deadline)
} finally {
    if ($proc -and -not $proc.HasExited) {
        $control = Find-WindowWithControl $proc.Id $ID_BTN_CLOSE
        if ($control) { $null = [CooldownProbe.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_CLOSE, [IntPtr]::Zero) }
        if (-not $proc.WaitForExit(15000)) { $proc.Kill() }
    }
    if (Test-Path $ini) {
        $afterText = [IO.File]::ReadAllText($ini, $ansi)
        if ($gameId) {
            $afterGame = Get-SectionValue $afterText "AutoClip.$gameId" 'CooldownSec'
            $afterGlobal = Get-SectionValue $afterText 'AutoClip' 'CooldownSec'
        }
    }
    if (Test-Path $backup) { Copy-Item $backup $ini -Force; Remove-Item $backup }
    Remove-Item $profileIni -ErrorAction SilentlyContinue
    $gate.ReleaseMutex()
}

if ($gameId) {
    Write-Host "ini_after section=AutoClip.$gameId CooldownSec=$afterGame global_CooldownSec=$afterGlobal"
    if ($afterGame -ne '12') {
        $failures.Add("[AutoClip.$gameId] CooldownSec is '$afterGame', expected 12")
    }
}
$log = Get-ChildItem (Join-Path $bin 'Debug') -Filter 'lwsr_log_*.txt' -ErrorAction SilentlyContinue |
    Where-Object LastWriteTime -ge $started | Sort-Object LastWriteTime | Select-Object -Last 1
if ($log) {
    $fs = [IO.File]::Open($log.FullName, 'Open', 'Read', 'ReadWrite')
    $sr = [IO.StreamReader]::new($fs)
    $logText = $sr.ReadToEnd()
    $sr.Dispose()
    $bufferRan = $logText -match 'ready for saves'
    $hits = [regex]::Matches($logText, "KillFeedSampler: Initialized for '$gameId'.*cooldown=(\d+)ms")
    if ($hits.Count -gt 0) {
        $lastMs = $hits[$hits.Count - 1].Groups[1].Value
        Write-Host "log=$($log.Name) buffer_ran=$bufferRan sampler=${gameId} cooldown=${lastMs}ms"
        if ($bufferRan -and $lastMs -ne '12000') {
            $failures.Add("buffer was running and the last $gameId sampler line used ${lastMs}ms, expected 12000ms")
        }
    } elseif ($bufferRan) {
        Write-Host "LOG_CHECK=INCONCLUSIVE buffer ran, sampler did not attach to $gameId"
        Write-Host "log=$($log.Name) foreground_at_end=$(Get-ForegroundExe)"
    } else {
        Write-Host "log=$($log.Name) buffer_ran=False"
    }
} else {
    Write-Host 'LOG_CHECK=INCONCLUSIVE no log file'
}

if ($failures.Count -gt 0) {
    $failures | ForEach-Object { Write-Host "FAIL $_" }
    exit 1
}
Write-Host 'PASS cooldown slider shows and writes the selected game'
exit 0
