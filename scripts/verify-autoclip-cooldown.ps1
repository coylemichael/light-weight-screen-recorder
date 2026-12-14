<#
Checks that the cooldown slider follows the selected game and that a change does not
restart the replay buffer.

The fixture catalog cooldown is 18. Marathon in the owner's ini is 30. A slider that
ignores game changes cannot match both. A drag, three arrow-key steps, and a typed
value must leave the BufferThread started count where it was. Bringing the fixture
process back to the foreground must log the committed cooldown. A check that cannot
run exits 2. A check that runs and fails exits 1.

Restores bin\lwsr_config.ini afterwards. Only one script may drive the app at a time.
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
[DllImport("user32.dll", CharSet = CharSet.Unicode, EntryPoint = "SendMessageW")] public static extern System.IntPtr SendMessageSetText(System.IntPtr h, uint msg, System.IntPtr w, string text);
[DllImport("user32.dll")] public static extern bool PostMessage(System.IntPtr h, uint msg, System.IntPtr w, System.IntPtr l);
[DllImport("user32.dll")] public static extern bool SetForegroundWindow(System.IntPtr h);
[DllImport("user32.dll")] public static extern bool ShowWindow(System.IntPtr h, int cmd);
[DllImport("user32.dll")] public static extern System.IntPtr GetForegroundWindow();
[DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, System.UIntPtr extra);
public delegate bool EnumProc(System.IntPtr h, System.IntPtr lp);
'@
$WM_SETTEXT = 0x000C
$WM_COMMAND = 0x111
$WM_HSCROLL = 0x0114
$WM_KEYDOWN = 0x0100
$WM_KEYUP = 0x0101
$WM_LBUTTONDOWN = 0x0201
$WM_LBUTTONUP = 0x0202
$TBM_GETPOS = 0x0400
$TBM_SETPOS = 0x0405
$TB_LINEDOWN = 1
$TB_THUMBTRACK = 5
$TB_ENDTRACK = 8
$CB_GETCOUNT = 0x0146
$CB_SETCURSEL = 0x014E
$CBN_SELCHANGE = 1
$EN_KILLFOCUS = 0x200
$VK_RIGHT = 0x27
$ID_BTN_SETTINGS = 1013
$ID_BTN_CLOSE = 1005
$ID_CMB_REPLAY_SOURCE = 4002
$ID_CMB_AUTOCLIP_GAME = 8010
$ID_SLD_AUTOCLIP_COOLDOWN = 8005
$ID_LBL_AUTOCLIP_COOLDOWN = 8006
$FixtureCooldown = 18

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
function Get-ExpectedCooldown([string]$iniText, [string]$section, $game) {
    $userCooldown = Get-SectionValue $iniText $section 'CooldownSec'
    if ($null -ne $userCooldown) { return [int]$userCooldown }
    $catalog = Get-SectionValue $game.Text 'Detection' 'CooldownSec'
    if ($null -eq $catalog) { throw "$($game.Path) has no Detection CooldownSec and $section has no override." }
    return [int]$catalog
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
function Set-Front([IntPtr]$hwnd) {
    [CooldownProbe.U32]::keybd_event(0x12, 0, 0, [UIntPtr]::Zero)
    $null = [CooldownProbe.U32]::ShowWindow($hwnd, 9)
    $ok = [CooldownProbe.U32]::SetForegroundWindow($hwnd)
    [CooldownProbe.U32]::keybd_event(0x12, 0, 2, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 200
    $fg = [CooldownProbe.U32]::GetForegroundWindow()
    $pidFg = 0
    $null = [CooldownProbe.U32]::GetWindowThreadProcessId($fg, [ref]$pidFg)
    $name = ''
    try { $name = (Get-Process -Id $pidFg -ErrorAction Stop).ProcessName } catch { }
    [pscustomobject]@{ Ok = [bool]$ok; Foreground = $name; Match = ($fg -eq $hwnd) }
}
function Read-AppLog([string]$bin, [datetime]$since) {
    $log = Get-ChildItem (Join-Path $bin 'Debug') -Filter 'lwsr_log_*.txt' -ErrorAction SilentlyContinue |
        Where-Object LastWriteTime -ge $since | Sort-Object LastWriteTime | Select-Object -Last 1
    if (-not $log) { return $null }
    $fs = [IO.File]::Open($log.FullName, 'Open', 'Read', 'ReadWrite')
    $sr = [IO.StreamReader]::new($fs)
    $text = $sr.ReadToEnd()
    $sr.Dispose()
    [pscustomobject]@{ Name = $log.Name; Text = $text }
}
function Get-LogCount([string]$text, [string]$pattern) {
    if (-not $text) { return 0 }
    return ([regex]::Matches($text, [regex]::Escape($pattern))).Count
}
function Stop-App($proc) {
    if (-not $proc -or $proc.HasExited) { return }
    $control = Find-WindowWithControl $proc.Id $ID_BTN_CLOSE
    if ($control) { $null = [CooldownProbe.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_CLOSE, [IntPtr]::Zero) }
    if (-not $proc.WaitForExit(15000)) { $proc.Kill() }
}
function Wait-Control([System.Diagnostics.Process]$proc, [int]$controlId, [int]$timeoutMs) {
    $found = $null
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while (-not $found -and $sw.ElapsedMilliseconds -lt $timeoutMs) {
        $found = Find-WindowWithControl $proc.Id $controlId
        if (-not $found) { Start-Sleep -Milliseconds 40 }
    }
    return $found
}
function Send-KillFocus([IntPtr]$settings, [IntPtr]$edit) {
    $w = [IntPtr](($EN_KILLFOCUS -shl 16) -bor $ID_LBL_AUTOCLIP_COOLDOWN)
    $null = [CooldownProbe.U32]::SendMessageW($settings, $WM_COMMAND, $w, $edit)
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
$originalHash = (Get-FileHash $ini -Algorithm SHA256).Hash
$backup = "$ini.cooldown-backup"
Copy-Item $ini $backup -Force
$proc = $null
$failures = [System.Collections.Generic.List[string]]::new()
$inconclusive = [System.Collections.Generic.List[string]]::new()
$started = Get-Date
$gameId = $null
try {
    $seed = [CooldownProbe.U32]::GetForegroundWindow()
    $proc = Start-Process $Exe -WorkingDirectory $bin -PassThru
    $control = Wait-Control $proc $ID_BTN_SETTINGS 15000
    if (-not $control) { throw 'Control window did not appear.' }
    Start-Sleep -Milliseconds 400
    $null = [CooldownProbe.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_SETTINGS, [IntPtr]::Zero)
    $settings = $null
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt 8000) {
        $settings = Find-WindowWithControl $proc.Id $ID_CMB_REPLAY_SOURCE
        if ($settings -and [CooldownProbe.U32]::GetDlgItem($settings, $ID_SLD_AUTOCLIP_COOLDOWN) -ne [IntPtr]::Zero) { break }
        $settings = $null
        Start-Sleep -Milliseconds 50
    }
    if (-not $settings) { throw 'Settings opened without the cooldown slider.' }
    Start-Sleep -Milliseconds 300
    Stop-App $proc
    $proc = $null
    Start-Sleep -Milliseconds 400
    $untouchedHash = (Get-FileHash $ini -Algorithm SHA256).Hash
    Write-Host "untouched ini same=$($untouchedHash -eq $originalHash)"
    if ($untouchedHash -ne $originalHash) {
        $failures.Add('opening and closing Settings changed lwsr_config.ini')
    }

    Set-Content -Path $profileIni -Encoding ascii -Value @"
[Profile]
Name=Foreground
Exes=lwsr.exe

[Detection]
Method=Template
TemplatesDir=marathon
Templates=runner_down
TemplateThreshold=0.99
CooldownSec=$FixtureCooldown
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
    $globalBefore = Get-SectionValue $text 'AutoClip' 'CooldownSec'

    $started = Get-Date
    $proc = Start-Process $Exe -WorkingDirectory $bin -PassThru
    $control = Wait-Control $proc $ID_BTN_SETTINGS 15000
    if (-not $control) { throw 'Control window did not appear.' }
    Start-Sleep -Milliseconds 400
    $null = [CooldownProbe.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_SETTINGS, [IntPtr]::Zero)
    $settings = $null
    $slider = [IntPtr]::Zero
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt 8000) {
        $settings = Find-WindowWithControl $proc.Id $ID_CMB_REPLAY_SOURCE
        if ($settings) { $slider = [CooldownProbe.U32]::GetDlgItem($settings, $ID_SLD_AUTOCLIP_COOLDOWN) }
        if ($settings -and $slider -ne [IntPtr]::Zero) { break }
        Start-Sleep -Milliseconds 50
    }
    if (-not $settings -or $slider -eq [IntPtr]::Zero) { throw 'Settings opened without the cooldown slider.' }
    $combo = [CooldownProbe.U32]::GetDlgItem($settings, $ID_CMB_AUTOCLIP_GAME)
    $edit = [CooldownProbe.U32]::GetDlgItem($settings, $ID_LBL_AUTOCLIP_COOLDOWN)
    $userText = [IO.File]::ReadAllText($ini, $ansi)
    $marathon = Find-GameByName $gamesDir 'Marathon'
    if (-not $marathon -or (Select-Game $settings $combo 'Marathon') -lt 0) {
        $inconclusive.Add('Marathon is not in the game combo, so the slider-follows-game check cannot run')
    } else {
        $marathonExpected = Get-ExpectedCooldown $userText 'AutoClip.marathon' $marathon
        if ($marathonExpected -eq $FixtureCooldown) {
            $inconclusive.Add("Marathon cooldown is $marathonExpected, same as the fixture, so a stuck slider cannot be caught")
        }
        $marathonPos = [int][CooldownProbe.U32]::SendMessageW($slider, $TBM_GETPOS, [IntPtr]::Zero, [IntPtr]::Zero)
        $marathonEdit = Get-ControlText $edit
        Write-Host "marathon expected=$marathonExpected slider=$marathonPos edit=$marathonEdit"
        if ($marathonPos -ne $marathonExpected) { $failures.Add("slider showed $marathonPos for Marathon, expected $marathonExpected") }
        if ($marathonEdit -ne "$marathonExpected") { $failures.Add("number box showed '$marathonEdit' for Marathon, expected $marathonExpected") }

        if ((Select-Game $settings $combo 'Foreground') -lt 0) { throw 'Foreground profile was not in the game combo.' }
        $game = Find-GameByName $gamesDir 'Foreground'
        $gameId = $game.Id
        $fgPos = [int][CooldownProbe.U32]::SendMessageW($slider, $TBM_GETPOS, [IntPtr]::Zero, [IntPtr]::Zero)
        $fgEdit = Get-ControlText $edit
        Write-Host "selected_game=Foreground expected=$FixtureCooldown slider=$fgPos edit=$fgEdit"
        if ($fgPos -ne $FixtureCooldown) { $failures.Add("slider stayed at $fgPos after selecting Foreground, expected $FixtureCooldown") }
        if ($fgEdit -ne "$FixtureCooldown") { $failures.Add("number box showed '$fgEdit' after selecting Foreground, expected $FixtureCooldown") }

        if ((Select-Game $settings $combo 'Marathon') -lt 0) { throw 'Marathon left the game combo.' }
        $backPos = [int][CooldownProbe.U32]::SendMessageW($slider, $TBM_GETPOS, [IntPtr]::Zero, [IntPtr]::Zero)
        $backEdit = Get-ControlText $edit
        Write-Host "selected_game=Marathon again slider=$backPos edit=$backEdit"
        if ($backPos -ne $marathonExpected) { $failures.Add("slider showed $backPos after returning to Marathon, expected $marathonExpected") }
        if ($backEdit -ne "$marathonExpected") { $failures.Add("number box showed '$backEdit' after returning to Marathon, expected $marathonExpected") }
        $null = Select-Game $settings $combo 'Foreground'
    }
    if (-not $gameId) { throw 'Foreground profile was not selected.' }

    $readyDeadline = (Get-Date).AddSeconds(12)
    $baseline = $null
    do {
        Start-Sleep -Milliseconds 200
        $baseline = Read-AppLog $bin $started
        if ($baseline -and $baseline.Text -match 'BufferThread started') { break }
    } while ((Get-Date) -lt $readyDeadline)
    if (-not $baseline -or $baseline.Text -notmatch 'BufferThread started') {
        $inconclusive.Add('buffer never logged BufferThread started, so the restart count cannot be checked')
        $baseStarted = -1
        $baseSchedule = -1
    } else {
        $baseStarted = Get-LogCount $baseline.Text 'BufferThread started'
        $baseSchedule = Get-LogCount $baseline.Text 'ScheduleReplayReload'
    }
    Write-Host "baseline buffer_started=$baseStarted schedule=$baseSchedule log=$(if ($baseline) { $baseline.Name } else { 'none' })"

    Send-KillFocus $settings $edit
    $afterFocus = [IO.File]::ReadAllText($ini, $ansi)
    $focusKey = Get-SectionValue $afterFocus "AutoClip.$gameId" 'CooldownSec'
    Write-Host "focus_in_out key=$focusKey"
    if ($null -ne $focusKey) { $failures.Add("clicking the number box without a change wrote CooldownSec=$focusKey") }

    $null = [CooldownProbe.U32]::SendMessageW($slider, $TBM_SETPOS, [IntPtr]1, [IntPtr]14)
    $null = [CooldownProbe.U32]::SendMessageW($settings, $WM_HSCROLL, [IntPtr]$TB_THUMBTRACK, $slider)
    $midPos = [int][CooldownProbe.U32]::SendMessageW($slider, $TBM_GETPOS, [IntPtr]::Zero, [IntPtr]::Zero)
    $midText = [IO.File]::ReadAllText($ini, $ansi)
    $midKey = Get-SectionValue $midText "AutoClip.$gameId" 'CooldownSec'
    $midLog = Read-AppLog $bin $started
    $midStarted = if ($midLog) { Get-LogCount $midLog.Text 'BufferThread started' } else { -1 }
    Write-Host "mid_drag slider=$midPos key=$midKey buffer_started=$midStarted"
    if ($midPos -ne 14) { $failures.Add("drag step left the slider at $midPos, expected 14") }
    if ($null -ne $midKey) { $failures.Add("drag step wrote CooldownSec=$midKey before release") }
    if ($baseSchedule -ge 0 -and $midLog -and (Get-LogCount $midLog.Text 'ScheduleReplayReload') -ne $baseSchedule) {
        $failures.Add('drag step scheduled a replay reload')
    }

    $null = [CooldownProbe.U32]::SendMessageW($slider, $TBM_SETPOS, [IntPtr]1, [IntPtr]12)
    $null = [CooldownProbe.U32]::SendMessageW($settings, $WM_HSCROLL, [IntPtr]$TB_ENDTRACK, $slider)
    Start-Sleep -Milliseconds 1500
    $relPos = [int][CooldownProbe.U32]::SendMessageW($slider, $TBM_GETPOS, [IntPtr]::Zero, [IntPtr]::Zero)
    $relEdit = Get-ControlText $edit
    $relLog = Read-AppLog $bin $started
    $relStarted = if ($relLog) { Get-LogCount $relLog.Text 'BufferThread started' } else { -1 }
    Write-Host "after_drag slider=$relPos edit=$relEdit buffer_started=$relStarted"
    if ($relPos -ne 12 -or $relEdit -ne '12') { $failures.Add("release left slider=$relPos edit=$relEdit, expected 12") }
    if ($baseStarted -ge 0 -and $relStarted -ne $baseStarted) { $failures.Add("drag release started the buffer again ($baseStarted -> $relStarted)") }

    $arrowPos = $relPos
    for ($i = 0; $i -lt 3; $i++) {
        $null = [CooldownProbe.U32]::SendMessageW($slider, $WM_KEYDOWN, [IntPtr]$VK_RIGHT, [IntPtr]1)
        $null = [CooldownProbe.U32]::SendMessageW($slider, $WM_KEYUP, [IntPtr]$VK_RIGHT, [IntPtr]1)
        $arrowPos = [int][CooldownProbe.U32]::SendMessageW($slider, $TBM_GETPOS, [IntPtr]::Zero, [IntPtr]::Zero)
    }
    if ($arrowPos -eq $relPos) {
        for ($i = 0; $i -lt 3; $i++) {
            $next = $arrowPos + 1
            $null = [CooldownProbe.U32]::SendMessageW($slider, $TBM_SETPOS, [IntPtr]1, [IntPtr]$next)
            $null = [CooldownProbe.U32]::SendMessageW($settings, $WM_HSCROLL, [IntPtr]$TB_LINEDOWN, $slider)
            $arrowPos = [int][CooldownProbe.U32]::SendMessageW($slider, $TBM_GETPOS, [IntPtr]::Zero, [IntPtr]::Zero)
        }
        Write-Host "arrow_keys used TB_LINEDOWN fallback"
    }
    Start-Sleep -Milliseconds 1500
    $arrowLog = Read-AppLog $bin $started
    $arrowStarted = if ($arrowLog) { Get-LogCount $arrowLog.Text 'BufferThread started' } else { -1 }
    Write-Host "after_arrows slider=$arrowPos edit=$(Get-ControlText $edit) buffer_started=$arrowStarted"
    if ($arrowPos -ne ($relPos + 3)) { $failures.Add("three arrow steps left the slider at $arrowPos, expected $($relPos + 3)") }
    if ($baseStarted -ge 0 -and $arrowStarted -ne $baseStarted) { $failures.Add("arrow steps started the buffer again ($baseStarted -> $arrowStarted)") }

    $null = [CooldownProbe.U32]::SendMessageSetText($edit, $WM_SETTEXT, [IntPtr]::Zero, '21')
    if ((Get-ControlText $edit) -ne '21') { $failures.Add('number box rejected typed 21 before focus left') }
    Send-KillFocus $settings $edit
    Start-Sleep -Milliseconds 1500
    $typedPos = [int][CooldownProbe.U32]::SendMessageW($slider, $TBM_GETPOS, [IntPtr]::Zero, [IntPtr]::Zero)
    $typedEdit = Get-ControlText $edit
    $typedLog = Read-AppLog $bin $started
    $typedStarted = if ($typedLog) { Get-LogCount $typedLog.Text 'BufferThread started' } else { -1 }
    $typedIni = Get-SectionValue ([IO.File]::ReadAllText($ini, $ansi)) "AutoClip.$gameId" 'CooldownSec'
    Write-Host "after_typed slider=$typedPos edit=$typedEdit ini=$typedIni buffer_started=$typedStarted"
    if ($typedPos -ne 21 -or $typedEdit -ne '21' -or $typedIni -ne '21') {
        $failures.Add("typed 21 left slider=$typedPos edit=$typedEdit ini=$typedIni")
    }
    if ($baseStarted -ge 0 -and $typedStarted -ne $baseStarted) { $failures.Add("typed value started the buffer again ($baseStarted -> $typedStarted)") }
    $globalAfter = Get-SectionValue ([IO.File]::ReadAllText($ini, $ansi)) 'AutoClip' 'CooldownSec'
    if ($globalAfter -ne $globalBefore) {
        $failures.Add("global [AutoClip] CooldownSec changed from '$globalBefore' to '$globalAfter'")
    }

    $away = Set-Front $seed
    Start-Sleep -Milliseconds 800
    $back = Set-Front $settings
    Write-Host "foreground away=$($away.Foreground) match=$($away.Match) back=$($back.Foreground) match=$($back.Match)"
    if (-not $away.Match -or -not $back.Match) {
        $inconclusive.Add("could not move the foreground window (away=$($away.Foreground) back=$($back.Foreground)), so the sampler cooldown was not read")
    } else {
        $samplerDeadline = (Get-Date).AddSeconds(8)
        $lastMs = $null
        $samplerLog = $null
        do {
            Start-Sleep -Milliseconds 250
            $samplerLog = Read-AppLog $bin $started
            if ($samplerLog) {
                $hits = [regex]::Matches($samplerLog.Text, "KillFeedSampler: Initialized for '$gameId'.*cooldown=(\d+)ms")
                if ($hits.Count -gt 0) { $lastMs = $hits[$hits.Count - 1].Groups[1].Value }
                if ($lastMs -eq '21000') { break }
            }
        } while ((Get-Date) -lt $samplerDeadline)
        Write-Host "sampler last_cooldown_ms=$lastMs"
        if (-not $lastMs) {
            $failures.Add('foreground returned to the fixture process and the sampler did not log a cooldown')
        } elseif ($lastMs -ne '21000') {
            $failures.Add("sampler logged ${lastMs}ms after the foreground returned, expected 21000ms")
        }
    }

    $null = [CooldownProbe.U32]::PostMessage($edit, $WM_LBUTTONDOWN, [IntPtr]1, [IntPtr]0x00050005)
    $null = [CooldownProbe.U32]::PostMessage($edit, $WM_LBUTTONUP, [IntPtr]0, [IntPtr]0x00050005)
    Start-Sleep -Milliseconds 200
    $null = [CooldownProbe.U32]::SendMessageSetText($edit, $WM_SETTEXT, [IntPtr]::Zero, '9')
    if ((Get-ControlText $edit) -ne '9') { $failures.Add('number box rejected typed 9 before exit') }
    $beforeClose = Read-AppLog $bin $started
    $closeText = if ($beforeClose) { $beforeClose.Text } else { '' }
    $closeStarted = Get-LogCount $closeText 'BufferThread started'
    $closeNvenc = Get-LogCount $closeText 'NVENC: Creating encoder'
    $closeSchedule = Get-LogCount $closeText 'ScheduleReplayReload'
    $null = [CooldownProbe.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_CLOSE, [IntPtr]::Zero)
    $exited = $proc.WaitForExit(15000)
    if (-not $exited) { $proc.Kill(); $failures.Add('app did not exit after Close') }
    $proc = $null
    Start-Sleep -Milliseconds 300
    $exitLog = Read-AppLog $bin $started
    $exitText = if ($exitLog) { $exitLog.Text } else { '' }
    $exitStarted = Get-LogCount $exitText 'BufferThread started'
    $exitNvenc = Get-LogCount $exitText 'NVENC: Creating encoder'
    $exitSchedule = Get-LogCount $exitText 'ScheduleReplayReload'
    $exitIni = Get-SectionValue ([IO.File]::ReadAllText($ini, $ansi)) "AutoClip.$gameId" 'CooldownSec'
    Write-Host "shutdown exited=$exited ini=$exitIni buffer_started=$closeStarted->$exitStarted nvenc=$closeNvenc->$exitNvenc schedule=$closeSchedule->$exitSchedule"
    if ($exitIni -ne '9') {
        $inconclusive.Add("typed 9 was not committed on exit (ini=$exitIni), so shutdown did not exercise the cooldown box")
    }
    if ($exitStarted -ne $closeStarted) { $failures.Add("exit started the buffer ($closeStarted -> $exitStarted)") }
    if ($exitNvenc -ne $closeNvenc) { $failures.Add("exit created an encoder ($closeNvenc -> $exitNvenc)") }
    if ($exitSchedule -ne $closeSchedule) { $failures.Add("exit scheduled a replay reload ($closeSchedule -> $exitSchedule)") }
} finally {
    if ($proc) { Stop-App $proc }
    if (Test-Path $backup) { Copy-Item $backup $ini -Force; Remove-Item $backup }
    Remove-Item $profileIni -ErrorAction SilentlyContinue
    $gate.ReleaseMutex()
}

$restored = (Get-FileHash $ini -Algorithm SHA256).Hash -eq $originalHash
Write-Host "ini_restored=$restored"
if (-not $restored) { $failures.Add('lwsr_config.ini was not restored') }

if ($inconclusive.Count -gt 0) {
    $inconclusive | ForEach-Object { Write-Host "INCONCLUSIVE $_" }
}
if ($failures.Count -gt 0) {
    $failures | ForEach-Object { Write-Host "FAIL $_" }
    exit 1
}
if ($inconclusive.Count -gt 0) {
    Write-Host 'INCONCLUSIVE cooldown slider checks could not all run'
    exit 2
}
Write-Host 'PASS cooldown slider follows the selected game and does not restart the buffer'
exit 0
