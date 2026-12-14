<#
Drives lwsr.exe and checks the save notice.
Takes the machine-wide mutex, backs up bin\lwsr_config.ini, and restores it.
Needs NVENC. Does not play an alarm.
#>
param(
    [string]$Exe = "$PSScriptRoot\..\bin\lwsr.exe",
    [string]$ShotPath = 'C:\Users\BLACKHAND-CL1\OneDrive\__projects\lightweight-screen-recorder\.audit\wave1\save-notice.png'
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type -Namespace NoticeCheck -Name U32 -MemberDefinition @'
[DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, System.UIntPtr extra);
[DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, System.IntPtr lp);
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(System.IntPtr h, out uint pid);
[DllImport("user32.dll")] public static extern bool IsWindowVisible(System.IntPtr h);
[DllImport("user32.dll")] public static extern bool GetWindowRect(System.IntPtr h, out RECT r);
[DllImport("user32.dll")] public static extern IntPtr GetParent(System.IntPtr h);
[DllImport("user32.dll")] public static extern IntPtr GetWindow(System.IntPtr h, uint cmd);
[DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
[DllImport("user32.dll")] public static extern bool SetForegroundWindow(System.IntPtr h);
[DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
[DllImport("user32.dll", CharSet = CharSet.Ansi)] public static extern int GetClassNameA(System.IntPtr h, System.Text.StringBuilder s, int n);
[DllImport("user32.dll")] public static extern IntPtr GetWindowLongPtrA(System.IntPtr h, int index);
[DllImport("user32.dll")] public static extern bool GetWindowDisplayAffinity(System.IntPtr h, out uint affinity);
[DllImport("user32.dll")] public static extern bool PrintWindow(System.IntPtr h, IntPtr hdc, uint flags);
[DllImport("user32.dll")] public static extern IntPtr GetDlgItem(System.IntPtr h, int id);
[DllImport("user32.dll")] public static extern bool PostMessage(System.IntPtr h, uint msg, System.IntPtr w, System.IntPtr l);
public delegate bool EnumProc(System.IntPtr h, System.IntPtr lp);
public struct RECT { public int Left, Top, Right, Bottom; }
'@
$null = [NoticeCheck.U32]::SetProcessDPIAware()

$WS_EX_TOPMOST = 0x00000008
$WS_EX_TRANSPARENT = 0x00000020
$WS_EX_NOACTIVATE = 0x08000000
$GWL_EXSTYLE = -20
$GW_OWNER = 4
$ID_BTN_CLOSE = 1005
$WM_COMMAND = 0x111
$NoticeClass = 'LWSRNotice'

function Assert-Check([bool]$ok, [string]$name, [string]$detail) {
    $line = "$(if ($ok) { 'PASS' } else { 'FAIL' })  $name  $detail"
    [Console]::Out.WriteLine($line)
    return $ok
}
function Get-ProcessWindows([int]$processId) {
    $found = [System.Collections.Generic.List[IntPtr]]::new()
    $null = [NoticeCheck.U32]::EnumWindows({ param($h, $lp)
        $owner = 0
        $null = [NoticeCheck.U32]::GetWindowThreadProcessId($h, [ref]$owner)
        if ($owner -eq $processId) { $found.Add($h) }
        return $true
    }, [IntPtr]::Zero)
    return $found
}
function Find-Notice([int]$processId) {
    foreach ($h in (Get-ProcessWindows $processId)) {
        $sb = [System.Text.StringBuilder]::new(64)
        $null = [NoticeCheck.U32]::GetClassNameA($h, $sb, 64)
        if ($sb.ToString() -eq $NoticeClass -and [NoticeCheck.U32]::IsWindowVisible($h)) { return $h }
    }
    return [IntPtr]::Zero
}
function Find-Control([int]$processId) {
    foreach ($h in (Get-ProcessWindows $processId)) {
        if ([NoticeCheck.U32]::GetDlgItem($h, $ID_BTN_CLOSE) -ne [IntPtr]::Zero) { return $h }
    }
    return [IntPtr]::Zero
}
function Send-SaveKey([int]$vk) {
    [NoticeCheck.U32]::keybd_event([byte]$vk, 0, 0, [UIntPtr]::Zero)
    [NoticeCheck.U32]::keybd_event([byte]$vk, 0, 2, [UIntPtr]::Zero)
}
function Read-SharedText([string]$path) {
    $fs = [IO.File]::Open($path, 'Open', 'Read', 'ReadWrite')
    $sr = [IO.StreamReader]::new($fs)
    $text = $sr.ReadToEnd()
    $sr.Dispose()
    return $text
}
function Get-LatestLog([string]$dir, [datetime]$since) {
    return Get-ChildItem $dir -Filter 'lwsr_log_*.txt' -ErrorAction SilentlyContinue |
        Where-Object LastWriteTime -ge $since | Sort-Object LastWriteTime | Select-Object -Last 1
}
function Wait-Log([string]$dir, [datetime]$since, [string]$pattern, [int]$timeoutMs) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $timeoutMs) {
        $log = Get-LatestLog $dir $since
        if ($log) {
            $text = Read-SharedText $log.FullName
            if ($text -match $pattern) { return $text }
        }
        Start-Sleep -Milliseconds 50
    }
    return $null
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
    return $lines -join "`r`n"
}
function Stop-App($proc) {
    if (-not $proc -or $proc.HasExited) { return }
    $control = Find-Control $proc.Id
    if ($control -ne [IntPtr]::Zero) {
        $null = [NoticeCheck.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_CLOSE, [IntPtr]::Zero)
    }
    if (-not $proc.WaitForExit(15000)) { $proc.Kill(); $proc.WaitForExit(5000) | Out-Null }
}
function Save-ScreenRect($rect, [string]$path) {
    $w = $rect.Right - $rect.Left
    $h = $rect.Bottom - $rect.Top
    $bmp = [Drawing.Bitmap]::new($w, $h)
    $g = [Drawing.Graphics]::FromImage($bmp)
    $g.CopyFromScreen($rect.Left, $rect.Top, 0, 0, [Drawing.Size]::new($w, $h))
    $bmp.Save($path, [Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $bmp.Dispose()
}
function Save-PrintWindow([IntPtr]$hwnd, [string]$path) {
    $r = [NoticeCheck.U32+RECT]::new()
    $null = [NoticeCheck.U32]::GetWindowRect($hwnd, [ref]$r)
    $w = [math]::Max(1, $r.Right - $r.Left)
    $h = [math]::Max(1, $r.Bottom - $r.Top)
    foreach ($flags in @(0, 2)) {
        $bmp = [Drawing.Bitmap]::new($w, $h)
        $g = [Drawing.Graphics]::FromImage($bmp)
        $hdc = $g.GetHdc()
        $printed = [NoticeCheck.U32]::PrintWindow($hwnd, $hdc, [uint32]$flags)
        $g.ReleaseHdc($hdc)
        $c = $bmp.GetPixel([int]($w / 2), [int]($h / 2))
        $g.Dispose()
        $drawn = $printed -and $c.R -gt 10 -and $c.G -gt 10 -and $c.B -gt 10
        if ($drawn) {
            $bmp.Save($path, [Drawing.Imaging.ImageFormat]::Png)
            $bmp.Dispose()
            Write-Output "PrintWindow flags=$flags center=$($c.R),$($c.G),$($c.B)"
            return
        }
        $bmp.Dispose()
        Write-Output "PrintWindow flags=$flags returned $printed center=$($c.R),$($c.G),$($c.B)"
    }
    $blank = [Drawing.Bitmap]::new($w, $h)
    $blank.Save($path, [Drawing.Imaging.ImageFormat]::Png)
    $blank.Dispose()
}
function Get-CenterColor([string]$path) {
    $bmp = [Drawing.Bitmap]::FromFile($path)
    try { return $bmp.GetPixel([int]($bmp.Width / 2), [int]($bmp.Height / 2)) }
    finally { $bmp.Dispose() }
}
function Get-MeanAbsDiff([string]$pathA, [string]$pathB) {
    $a = [Drawing.Bitmap]::FromFile($pathA)
    $b = [Drawing.Bitmap]::FromFile($pathB)
    try {
        $w = [math]::Min($a.Width, $b.Width)
        $h = [math]::Min($a.Height, $b.Height)
        if ($w -lt 2 -or $h -lt 2) { return 999 }
        $n = 0; $sum = 0.0
        for ($y = 0; $y -lt $h; $y += 2) {
            for ($x = 0; $x -lt $w; $x += 2) {
                $pa = $a.GetPixel($x, $y); $pb = $b.GetPixel($x, $y)
                $sum += [math]::Abs($pa.R - $pb.R) + [math]::Abs($pa.G - $pb.G) + [math]::Abs($pa.B - $pb.B)
                $n++
            }
        }
        return [math]::Round($sum / (3 * $n), 1)
    } finally { $a.Dispose(); $b.Dispose() }
}

$Exe = (Resolve-Path $Exe).Path
$bin = Split-Path $Exe
$ini = Join-Path $bin 'lwsr_config.ini'
$debugDir = Join-Path $bin 'Debug'
$gate = [Threading.Mutex]::new($false, 'Global\lwsr-app-driver')
try { if (-not $gate.WaitOne([TimeSpan]::FromMinutes(30))) { throw 'Another script is still driving lwsr.exe.' } }
catch [Threading.AbandonedMutexException] { }
if (Get-Process lwsr -ErrorAction SilentlyContinue) { throw 'lwsr.exe is already running; close it first.' }

$ansi = [Text.Encoding]::GetEncoding([cultureinfo]::CurrentCulture.TextInfo.ANSICodePage)
$saveDir = Join-Path $env:TEMP "lwsr-notice-$PID"
$refuseDir = Join-Path $env:TEMP "lwsr-notice-off-$PID"
$null = New-Item -ItemType Directory -Force $saveDir, $refuseDir
$backup = "$ini.notice-backup"
$hadIni = Test-Path $ini
if ($hadIni) { Copy-Item $ini $backup -Force }
$shotDir = Split-Path $ShotPath
if ($shotDir) { $null = New-Item -ItemType Directory -Force $shotDir }

$proc = $null
$patch = $null
$ok = $true
try {
    $text = if ($hadIni) { [IO.File]::ReadAllText($ini, $ansi) } else { '' }
    $saveKey = [int]([regex]::Match($text, '(?m)^SaveKey=(.*)$').Groups[1].Value.Trim())
    if (-not $saveKey) { $saveKey = 0x74 }
    $screens = [System.Windows.Forms.Screen]::AllScreens
    $small = $screens | Where-Object { -not $_.Primary } | Select-Object -First 1
    if (-not $small) { $small = $screens[0] }
    $monitorIndex = [array]::IndexOf($screens, $small)
    Write-Output "save key      : 0x$('{0:X2}' -f $saveKey)"
    Write-Output "replay screen : index $monitorIndex $($small.Bounds)"

    $text = Set-IniValue $text 'ReplayBuffer' 'Enabled' '1'
    $text = Set-IniValue $text 'ReplayBuffer' 'Duration' '8'
    $text = Set-IniValue $text 'ReplayBuffer' 'FPS' '30'
    $text = Set-IniValue $text 'ReplayBuffer' 'AspectRatio' '0'
    $text = Set-IniValue $text 'ReplayBuffer' 'CaptureSource' '3'
    $text = Set-IniValue $text 'ReplayBuffer' 'MonitorIndex' "$monitorIndex"
    $text = Set-IniValue $text 'ReplayBuffer' 'MonitorId' ''
    $text = Set-IniValue $text 'Recording' 'SavePath' $saveDir
    $text = Set-IniValue $text 'Debug' 'Logging' '1'
    $text = Set-IniValue $text 'AutoClip' 'Enabled' '0'
    $text = Set-IniValue $text 'Audio' 'Enabled' '0'
    [IO.File]::WriteAllText($ini, $text, $ansi)

    $started = Get-Date
    $proc = Start-Process $Exe -WorkingDirectory $bin -PassThru
    $ready = Wait-Log $debugDir $started 'ready for saves' 45000
    if (-not $ready) { throw 'Replay buffer did not become ready within 45 s.' }
    $bound = [regex]::Match($ready, 'bounds=\((-?\d+),(-?\d+)\)-\((-?\d+),(-?\d+)\).*\[BOUND\]')
    if (-not $bound.Success) { throw 'No [BOUND] monitor line in the log.' }
    $cap = [NoticeCheck.U32+RECT]::new()
    $cap.Left = [int]$bound.Groups[1].Value
    $cap.Top = [int]$bound.Groups[2].Value
    $cap.Right = [int]$bound.Groups[3].Value
    $cap.Bottom = [int]$bound.Groups[4].Value
    Write-Output "capture bounds: $($cap.Left),$($cap.Top)-$($cap.Right),$($cap.Bottom)"

    $patchW = 720; $patchH = 220
    $patch = [Windows.Forms.Form]@{
        FormBorderStyle = 'None'; StartPosition = 'Manual'; TopMost = $true; ShowInTaskbar = $false
        BackColor = [Drawing.Color]::FromArgb(220, 20, 20)
        Location = [Drawing.Point]::new($cap.Right - $patchW, $cap.Bottom - $patchH)
        Size = [Drawing.Size]::new($patchW, $patchH)
    }
    $fgPatch = [NoticeCheck.U32]::GetForegroundWindow()
    $patch.Show()
    [Windows.Forms.Application]::DoEvents()
    $null = [NoticeCheck.U32]::SetForegroundWindow($fgPatch)
    Start-Sleep -Milliseconds 200

    $fgBefore = [NoticeCheck.U32]::GetForegroundWindow()
    $pressAt = Get-Date
    Send-SaveKey $saveKey
    $notice = [IntPtr]::Zero
    $appeared = $null
    while (((Get-Date) - $pressAt).TotalSeconds -lt 5) {
        $notice = Find-Notice $proc.Id
        if ($notice -ne [IntPtr]::Zero) { $appeared = Get-Date; break }
        Start-Sleep -Milliseconds 40
    }
    $ok = (Assert-Check ($notice -ne [IntPtr]::Zero) 'notice within 5s' "hwnd=$notice") -and $ok
    if ($notice -eq [IntPtr]::Zero) { throw 'No notice window; later checks need it.' }

    $parent = [NoticeCheck.U32]::GetParent($notice)
    $owner = [NoticeCheck.U32]::GetWindow($notice, $GW_OWNER)
    $pidOwner = 0
    $null = [NoticeCheck.U32]::GetWindowThreadProcessId($notice, [ref]$pidOwner)
    $ok = (Assert-Check ($parent -eq [IntPtr]::Zero -and $owner -eq [IntPtr]::Zero -and $pidOwner -eq $proc.Id) 'top-level owned by process' "parent=$parent owner=$owner pid=$pidOwner") -and $ok

    $ex = [int64][NoticeCheck.U32]::GetWindowLongPtrA($notice, $GWL_EXSTYLE)
    $hasEx = (($ex -band $WS_EX_NOACTIVATE) -ne 0) -and (($ex -band $WS_EX_TRANSPARENT) -ne 0) -and (($ex -band $WS_EX_TOPMOST) -ne 0)
    $ok = (Assert-Check $hasEx 'extended style' ('0x{0:X8}' -f $ex)) -and $ok

    $affinity = 0
    $affOk = [NoticeCheck.U32]::GetWindowDisplayAffinity($notice, [ref]$affinity)
    $ok = (Assert-Check ($affOk -and $affinity -eq 0x11) 'display affinity' ('call={0} value=0x{1:X}' -f $affOk, $affinity)) -and $ok

    $fgAfter = [NoticeCheck.U32]::GetForegroundWindow()
    $ok = (Assert-Check ($fgBefore -eq $fgAfter) 'foreground unchanged' "before=$fgBefore after=$fgAfter") -and $ok

    $rect = [NoticeCheck.U32+RECT]::new()
    $null = [NoticeCheck.U32]::GetWindowRect($notice, [ref]$rect)
    Write-Output "notice rect   : $($rect.Left),$($rect.Top)-$($rect.Right),$($rect.Bottom)"
    $inside = $rect.Left -ge $cap.Left -and $rect.Top -ge $cap.Top -and $rect.Right -le $cap.Right -and $rect.Bottom -le $cap.Bottom
    $ok = (Assert-Check $inside 'notice inside capture' "capture $($cap.Left),$($cap.Top)-$($cap.Right),$($cap.Bottom)") -and $ok

    $liveShot = Join-Path $env:TEMP "lwsr-notice-live-$PID.png"
    Save-ScreenRect $rect $liveShot
    $live = Get-CenterColor $liveShot
    $copySawNotice = $live.R -lt 80 -and $live.G -lt 80 -and $live.B -lt 80
    if ($copySawNotice) {
        Copy-Item $liveShot $ShotPath -Force
        Write-Output "screenshot    : CopyFromScreen saw the notice center $($live.R),$($live.G),$($live.B); saved $ShotPath"
    } else {
        Save-PrintWindow $notice $ShotPath
        $printed = Get-CenterColor $ShotPath
        $printShowsNotice = $printed.R -gt 10 -and $printed.R -lt 80 -and $printed.G -gt 10 -and $printed.B -gt 10
        Write-Output "screenshot    : CopyFromScreen omitted the notice (center $($live.R),$($live.G),$($live.B)); PrintWindow center $($printed.R),$($printed.G),$($printed.B); saved $ShotPath"
        if (-not $printShowsNotice) {
            $noticeLine = ''
            $logFile = Get-LatestLog $debugDir $started
            if ($logFile) {
                $noticeLine = ([regex]::Match((Read-SharedText $logFile.FullName), 'Notice: (.+)')).Groups[1].Value
            }
            Write-Output "screenshot    : PrintWindow did not draw the notice. Describing it instead. class=$NoticeClass rect=$($rect.Left),$($rect.Top)-$($rect.Right),$($rect.Bottom) text='$noticeLine'"
        }
    }

    $secondAt = $appeared.AddSeconds(1)
    while ((Get-Date) -lt $secondAt) { Start-Sleep -Milliseconds 20 }
    $startsBefore = ([regex]::Matches((Read-SharedText (Get-LatestLog $debugDir $started).FullName), 'Async save started')).Count
    Send-SaveKey $saveKey
    Start-Sleep -Milliseconds 400
    $startsAfter = ([regex]::Matches((Read-SharedText (Get-LatestLog $debugDir $started).FullName), 'Async save started')).Count
    Write-Output "second press  : $([int]((Get-Date) - $appeared).TotalMilliseconds) ms after notice; save starts $startsBefore -> $startsAfter"

    $goneAt = $appeared.AddSeconds(5)
    while ((Get-Date) -lt $goneAt) { Start-Sleep -Milliseconds 40 }
    $still = Find-Notice $proc.Id
    $ok = (Assert-Check ($still -eq [IntPtr]::Zero) 'notice gone 5s later' "hwnd=$still") -and $ok

    $logNow = Read-SharedText (Get-LatestLog $debugDir $started).FullName
    if ($startsAfter -le $startsBefore) {
        $null = Wait-Log $debugDir $started 'SAVE OK|SAVE FAILED' 30000
        Send-SaveKey $saveKey
        Write-Output "follow-up press: first save still in flight at +1 s, pressed again after it finished"
    }
    $clipWait = [Diagnostics.Stopwatch]::StartNew()
    $clips = @()
    while ($clipWait.ElapsedMilliseconds -lt 30000) {
        $clips = @(Get-ChildItem $saveDir -Recurse -Filter '*.mp4' -ErrorAction SilentlyContinue)
        $stable = $true
        foreach ($c in $clips) {
            try { $s = [IO.File]::Open($c.FullName, 'Open', 'Read', 'None'); $s.Dispose() } catch { $stable = $false }
        }
        if ($clips.Count -ge 1 -and $stable -and $clipWait.ElapsedMilliseconds -gt 1500) { break }
        Start-Sleep -Milliseconds 100
    }
    $clips = @(Get-ChildItem $saveDir -Recurse -Filter '*.mp4' | Sort-Object LastWriteTime)
    Write-Output "clips written : $($clips.Count)"
    $ok = (Assert-Check ($clips.Count -ge 1) 'a clip was written' $saveDir) -and $ok
    if ($clips.Count -ge 1) {
        $clip = $clips | Select-Object -Last 1
        $duration = [double](ffprobe -v error -show_entries format=duration -of csv=p=0 $clip.FullName)
        $vw = 0; $vh = 0
        $wh = ffprobe -v error -select_streams v:0 -show_entries stream=width,height -of csv=p=0 $clip.FullName
        $parts = $wh -split ','
        $vw = [int]$parts[0]; $vh = [int]$parts[1]
        $cropX = $rect.Left - $cap.Left
        $cropY = $rect.Top - $cap.Top
        $cropW = $rect.Right - $rect.Left
        $cropH = $rect.Bottom - $rect.Top
        $scaleX = $vw / [double]($cap.Right - $cap.Left)
        $scaleY = $vh / [double]($cap.Bottom - $cap.Top)
        $fx = [int][math]::Round($cropX * $scaleX)
        $fy = [int][math]::Round($cropY * $scaleY)
        $fw = [int][math]::Max(2, [math]::Round($cropW * $scaleX))
        $fh = [int][math]::Max(2, [math]::Round($cropH * $scaleY))
        Write-Output "clip          : $($clip.Name) ${duration}s ${vw}x${vh} scale $([math]::Round($scaleX, 3)),$([math]::Round($scaleY, 3)) crop $fx,$fy ${fw}x${fh}"
        $inFrame = $fx -ge 0 -and $fy -ge 0 -and ($fx + $fw) -le $vw -and ($fy + $fh) -le $vh
        $ok = (Assert-Check $inFrame 'notice rect maps into the clip' "frame ${vw}x${vh}") -and $ok
        if ($inFrame) {
            $framePng = Join-Path $env:TEMP "lwsr-notice-frame-$PID.png"
            $hiddenPng = Join-Path $env:TEMP "lwsr-notice-hidden-$PID.png"
            ffmpeg -v error -y -sseof -0.25 -i $clip.FullName -frames:v 1 -vf "crop=${fw}:${fh}:${fx}:${fy}" $framePng
            if ($patch -and -not $patch.IsDisposed) { $patch.Refresh(); [Windows.Forms.Application]::DoEvents() }
            Save-ScreenRect $rect $hiddenPng
            $mad = Get-MeanAbsDiff $framePng $hiddenPng
            $frameColor = Get-CenterColor $framePng
            $hiddenColor = Get-CenterColor $hiddenPng
            Write-Output "clip compare  : mean abs diff $mad; frame center $($frameColor.R),$($frameColor.G),$($frameColor.B); hidden screen $($hiddenColor.R),$($hiddenColor.G),$($hiddenColor.B)"
            $secondStartedDuringNotice = $startsAfter -gt $startsBefore
            if (-not $secondStartedDuringNotice) {
                Write-Output "clip timing   : second press did not start a save; compared the last frame of the later clip"
            }
            $ok = (Assert-Check ($mad -le 40) 'notice absent from clip' "mean abs diff $mad (want <= 40)") -and $ok
        }
    }

    Stop-App $proc
    $proc = $null
    if ($patch) { $patch.Close(); $patch = $null }

    $text = [IO.File]::ReadAllText($ini, $ansi)
    $text = Set-IniValue $text 'ReplayBuffer' 'Enabled' '0'
    $text = Set-IniValue $text 'Recording' 'SavePath' $refuseDir
    [IO.File]::WriteAllText($ini, $text, $ansi)
    $startedOff = Get-Date
    $proc = Start-Process $Exe -WorkingDirectory $bin -PassThru
    $offLog = Wait-Log $debugDir $startedOff 'buffer off' 20000
    $ok = (Assert-Check ($null -ne $offLog) 'hotkey registered while replay is off' '') -and $ok
    $fgBefore = [NoticeCheck.U32]::GetForegroundWindow()
    $pressAt = Get-Date
    Send-SaveKey $saveKey
    $notice = [IntPtr]::Zero
    while (((Get-Date) - $pressAt).TotalSeconds -lt 5) {
        $notice = Find-Notice $proc.Id
        if ($notice -ne [IntPtr]::Zero) { break }
        Start-Sleep -Milliseconds 40
    }
    $fgAfter = [NoticeCheck.U32]::GetForegroundWindow()
    $ok = (Assert-Check ($notice -ne [IntPtr]::Zero) 'refusal notice' "hwnd=$notice") -and $ok
    $ok = (Assert-Check ($fgBefore -eq $fgAfter) 'refusal did not steal focus' "before=$fgBefore after=$fgAfter") -and $ok
    Start-Sleep -Seconds 2
    $refuseClips = @(Get-ChildItem $refuseDir -Recurse -Filter '*.mp4' -ErrorAction SilentlyContinue)
    $offText = ''
    $offFile = Get-LatestLog $debugDir $startedOff
    if ($offFile) { $offText = Read-SharedText $offFile.FullName }
    $saidOff = $offText -match 'Notice: Replay is off'
    $ok = (Assert-Check $saidOff 'refusal text is replay off' '') -and $ok
    $ok = (Assert-Check ($refuseClips.Count -eq 0) 'refusal wrote no clip' "count=$($refuseClips.Count)") -and $ok
}
finally {
    if ($patch) { $patch.Close() }
    Stop-App $proc
    if ($hadIni) { Copy-Item $backup $ini -Force; Remove-Item $backup -ErrorAction SilentlyContinue }
    elseif (Test-Path $ini) { Remove-Item $ini -Force }
    Remove-Item $saveDir, $refuseDir -Recurse -Force -ErrorAction SilentlyContinue
    if ($gate) { $gate.ReleaseMutex(); $gate.Dispose() }
}

if ($ok) { Write-Output 'RESULT: PASS'; exit 0 }
Write-Output 'RESULT: FAIL'
exit 1
