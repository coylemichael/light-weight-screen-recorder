<#
Measures the real lwsr.exe and prints one JSON object. Restores lwsr_config.ini afterwards.
Needs NVENC, ffprobe on PATH, and lwsr.exe not running.

  -BufferSeconds  how long the replay buffer runs before F5 (CPU and memory are averaged over this window)
  -ShotDir        when set, saves PNGs of the control bar and each Settings tab there
  -Saves          number of F5 presses, 8 s apart; save latency is reported per press
  -Set            extra ini values as Section.Key=Value, applied on top of the user's config
  -Stress         plays a 1920x1080 noise window on the replay monitor so every run encodes the same hard content.
                  Without it the bitrate depends on whatever is on screen, and runs cannot be compared.

Only one script may drive the app at a time; a second one waits on a machine-wide mutex.
#>
param(
    [string]$Exe = "$PSScriptRoot\..\bin\lwsr.exe",
    [int]$BufferSeconds = 30,
    [string]$ShotDir = '',
    [int]$Saves = 1,
    [string[]]$Set = @(),
    [switch]$Stress
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type -Namespace Probe -Name U32 -MemberDefinition @'
[DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, System.UIntPtr extra);
[DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, System.IntPtr lp);
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(System.IntPtr h, out uint pid);
[DllImport("user32.dll")] public static extern System.IntPtr GetDlgItem(System.IntPtr h, int id);
[DllImport("user32.dll")] public static extern bool PostMessage(System.IntPtr h, uint msg, System.IntPtr w, System.IntPtr l);
[DllImport("user32.dll")] public static extern bool IsWindowVisible(System.IntPtr h);
[DllImport("user32.dll")] public static extern bool GetWindowRect(System.IntPtr h, out RECT r);
[DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowText(System.IntPtr h, System.Text.StringBuilder s, int n);
public delegate bool EnumProc(System.IntPtr h, System.IntPtr lp);
public struct RECT { public int Left, Top, Right, Bottom; }
'@
$null = [Probe.U32]::SetProcessDPIAware()
$WM_COMMAND = 0x111
$ID_BTN_SETTINGS = 1013; $ID_BTN_CLOSE = 1005; $ID_MODE_AREA = 1001; $ID_MODE_WINDOW = 1002; $ID_MODE_MONITOR = 1003; $ID_CMB_REPLAY_SOURCE = 4002; $ID_STATIC_REPLAY_RAM = 4011; $ID_STATIC_REPLAY_CALC = 4012

function Get-ControlText([IntPtr]$parent, [int]$id) {
    $sb = [System.Text.StringBuilder]::new(256); $null = [Probe.U32]::GetWindowText([Probe.U32]::GetDlgItem($parent, $id), $sb, 256); $sb.ToString()
}
function Get-MaxVideoGapMs([string]$path) {
    $pts = @(ffprobe -v error -select_streams v:0 -show_entries packet=pts_time -of csv=p=0 $path | ForEach-Object { [double]($_ -replace ',', '') } | Sort-Object)
    $max = 0.0
    for ($i = 1; $i -lt $pts.Count; $i++) { $d = $pts[$i] - $pts[$i - 1]; if ($d -gt $max) { $max = $d } }
    [math]::Round($max * 1000, 1)
}
# The app's temporary names, counted apart from clips
$tempClipName = '\.lwsr-(partial|recording)\.mp4$'
function Get-Clips { Get-ChildItem $saveDir -Recurse -Filter '*.mp4' | Where-Object Name -notmatch $tempClipName }

function Get-ProcessWindows([int]$processId) {
    $found = [System.Collections.Generic.List[IntPtr]]::new()
    $null = [Probe.U32]::EnumWindows({ param($h, $lp)
        $owner = 0; $null = [Probe.U32]::GetWindowThreadProcessId($h, [ref]$owner)
        if ($owner -eq $processId) { $found.Add($h) }
        $true }, [IntPtr]::Zero)
    $found
}
function Find-WindowWithControl([int]$processId, [int]$controlId) {
    Get-ProcessWindows $processId | Where-Object { [Probe.U32]::GetDlgItem($_, $controlId) -ne [IntPtr]::Zero } | Select-Object -First 1
}
function Save-WindowShot([IntPtr]$hwnd, [string]$path) {
    $r = [Probe.U32+RECT]::new(); $null = [Probe.U32]::GetWindowRect($hwnd, [ref]$r)
    $w = $r.Right - $r.Left; $h = $r.Bottom - $r.Top
    if ($w -le 0 -or $h -le 0) { return }
    $bmp = [Drawing.Bitmap]::new($w, $h); $g = [Drawing.Graphics]::FromImage($bmp)
    $g.CopyFromScreen($r.Left, $r.Top, 0, 0, [Drawing.Size]::new($w, $h))
    $bmp.Save($path, [Drawing.Imaging.ImageFormat]::Png); $g.Dispose(); $bmp.Dispose()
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
function Wait-LogLine([string]$dir, [datetime]$since, [string]$pattern, [int]$timeoutMs) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $timeoutMs) {
        $log = Get-ChildItem $dir -Filter 'lwsr_log_*.txt' -ErrorAction SilentlyContinue | Where-Object LastWriteTime -ge $since | Sort-Object LastWriteTime | Select-Object -Last 1
        if ($log) {
            $fs = [IO.File]::Open($log.FullName, 'Open', 'Read', 'ReadWrite'); $sr = [IO.StreamReader]::new($fs); $text = $sr.ReadToEnd(); $sr.Dispose()
            if ($text -match $pattern) { return $sw.ElapsedMilliseconds }
        }
        Start-Sleep -Milliseconds 25
    }
    -1
}

$Exe = (Resolve-Path $Exe).Path
$bin = Split-Path $Exe
$ini = Join-Path $bin 'lwsr_config.ini'
$gate = [Threading.Mutex]::new($false, 'Global\lwsr-app-driver')
try { if (-not $gate.WaitOne([TimeSpan]::FromMinutes(30))) { throw 'Another script is still driving lwsr.exe.' } } catch [Threading.AbandonedMutexException] { }
if (Get-Process lwsr -ErrorAction SilentlyContinue) { throw 'lwsr.exe is already running; close it first.' }
$ansi = [Text.Encoding]::GetEncoding([cultureinfo]::CurrentCulture.TextInfo.ANSICodePage)
$saveDir = Join-Path $env:TEMP "lwsr-probe-$PID"
$null = New-Item -ItemType Directory -Force $saveDir
if ($ShotDir) { $null = New-Item -ItemType Directory -Force $ShotDir; $ShotDir = (Resolve-Path $ShotDir).Path }
$backup = "$ini.probe-backup"
$hadIni = Test-Path $ini
if ($hadIni) { Copy-Item $ini $backup -Force }
$result = [ordered]@{ exe_bytes = (Get-Item $Exe).Length; exe_version = (Get-Item $Exe).VersionInfo.FileVersion }
$proc = $null; $noise = $null
try {
    $text = if ($hadIni) { [IO.File]::ReadAllText($ini, $ansi) } else { '' }
    $saveKey = [int]([regex]::Match($text, '(?m)^SaveKey=(.*)$').Groups[1].Value.Trim())
    if (-not $saveKey) { $saveKey = 0x74 }
    $text = Set-IniValue $text 'ReplayBuffer' 'Enabled' '1'
    $text = Set-IniValue $text 'Recording' 'SavePath' $saveDir
    $text = Set-IniValue $text 'Debug' 'Logging' '1'
    $text = Set-IniValue $text 'AutoClip' 'Enabled' '0'
    foreach ($pair in $Set) {
        $m = [regex]::Match($pair, '^([^.=]+(?:\.[^.=]+)?)\.([^.=]+)=(.*)$')
        if (-not $m.Success) { throw "Bad -Set value '$pair'; want Section.Key=Value" }
        $text = Set-IniValue $text $m.Groups[1].Value $m.Groups[2].Value $m.Groups[3].Value
    }
    [IO.File]::WriteAllText($ini, $text, $ansi)

    if ($Stress) {
        $screens = [Windows.Forms.Screen]::AllScreens
        $index = [int]([regex]::Match($text, '(?m)^MonitorIndex=(.*)$').Groups[1].Value.Trim())
        $b = $screens[[math]::Min($index, $screens.Count - 1)].Bounds
        $noise = Start-Process ffplay -PassThru -NoNewWindow -ArgumentList @('-hide_banner', '-loglevel', 'error', '-nostats', '-f', 'lavfi',
            '-i', '"testsrc2=s=1920x1080:r=60,noise=alls=100:allf=t+u"', '-an', '-noborder', '-alwaysontop',
            '-left', ($b.Left + ($b.Width - 1920) / 2), '-top', ($b.Top + ($b.Height - 1080) / 2), '-x', 1920, '-y', 1080)
        Start-Sleep -Seconds 2
        $result.stress = "1920x1080 noise on monitor index $index"
    }

    $started = Get-Date
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $proc = Start-Process $Exe -WorkingDirectory $bin -PassThru
    $control = $null
    while (-not $control -and $sw.ElapsedMilliseconds -lt 15000) {
        $control = Find-WindowWithControl $proc.Id $ID_BTN_SETTINGS
        if ($control -and -not [Probe.U32]::IsWindowVisible($control)) { $control = $null }
        if (-not $control) { Start-Sleep -Milliseconds 10 }
    }
    $result.startup_window_ms = if ($control) { $sw.ElapsedMilliseconds } else { -1 }
    $ready = Wait-LogLine (Join-Path $bin 'Debug') $started 'ready for saves' 30000
    $result.startup_ready_ms = if ($ready -ge 0) { $sw.ElapsedMilliseconds } else { -1 }

    $settingsShown = $false
    if ($control) {
        Start-Sleep -Milliseconds 500
        if ($ShotDir) { Save-WindowShot $control (Join-Path $ShotDir 'control-bar.png') }
        $null = [Probe.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_SETTINGS, [IntPtr]::Zero)
        Start-Sleep -Milliseconds 1200
        $settings = Find-WindowWithControl $proc.Id $ID_CMB_REPLAY_SOURCE
        if ($settings) {
            $settingsShown = $true
            $result.settings_ram_label = "$(Get-ControlText $settings $ID_STATIC_REPLAY_RAM) | $(Get-ControlText $settings $ID_STATIC_REPLAY_CALC)"
        }
        if ($settings -and $ShotDir) {
            Save-WindowShot $settings (Join-Path $ShotDir 'settings-general.png')
            $null = [Probe.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_MODE_WINDOW, [IntPtr]::Zero); Start-Sleep -Milliseconds 700
            Save-WindowShot $settings (Join-Path $ShotDir 'settings-audio.png')
            $null = [Probe.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_MODE_MONITOR, [IntPtr]::Zero); Start-Sleep -Milliseconds 700
            Save-WindowShot $settings (Join-Path $ShotDir 'settings-video.png')
        }
        if ($settingsShown) { $null = [Probe.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_SETTINGS, [IntPtr]::Zero); Start-Sleep -Milliseconds 500 }
    }

    $proc.Refresh(); $cpu0 = $proc.TotalProcessorTime; $t0 = [Diagnostics.Stopwatch]::StartNew()
    Start-Sleep -Seconds $BufferSeconds
    $proc.Refresh(); $cpu1 = $proc.TotalProcessorTime
    $result.cpu_percent_of_one_core = [math]::Round(100 * ($cpu1 - $cpu0).TotalMilliseconds / $t0.ElapsedMilliseconds, 2)
    $result.logical_cores = [Environment]::ProcessorCount
    $result.private_mb = [math]::Round($proc.PrivateMemorySize64 / 1MB, 1)
    $result.working_set_mb = [math]::Round($proc.WorkingSet64 / 1MB, 1)
    $result.threads = $proc.Threads.Count
    $result.handles = $proc.HandleCount
    $smi = (& nvidia-smi --query-gpu=utilization.gpu,utilization.encoder,name --format=csv,noheader 2>$null)
    if ($smi) { $result.gpu = "$smi" }

    $latencies = @()
    for ($i = 0; $i -lt $Saves; $i++) {
        $before = @(Get-Clips).Count
        $press = [Diagnostics.Stopwatch]::StartNew()
        [Probe.U32]::keybd_event($saveKey, 0, 0, [UIntPtr]::Zero); [Probe.U32]::keybd_event($saveKey, 0, 2, [UIntPtr]::Zero)
        $done = -1
        while ($press.ElapsedMilliseconds -lt 20000) {
            $now = @(Get-Clips)
            if ($now.Count -gt $before) {
                $f = $now | Sort-Object LastWriteTime | Select-Object -Last 1
                try { $s = [IO.File]::Open($f.FullName, 'Open', 'Read', 'None'); $s.Dispose(); $done = $press.ElapsedMilliseconds; break } catch { }
            }
            Start-Sleep -Milliseconds 10
        }
        $latencies += $done
        if ($i -lt $Saves - 1) { Start-Sleep -Seconds 8 }
    }
    $result.save_latency_ms = $latencies
    Start-Sleep -Seconds 1
} finally {
    if ($noise -and -not $noise.HasExited) { $noise.Kill() }
    if ($proc -and -not $proc.HasExited) {
        $control = Find-WindowWithControl $proc.Id $ID_BTN_CLOSE
        $exit = [Diagnostics.Stopwatch]::StartNew()
        if ($control) { $null = [Probe.U32]::PostMessage($control, $WM_COMMAND, [IntPtr]$ID_BTN_CLOSE, [IntPtr]::Zero) }
        if (-not $proc.WaitForExit(15000)) { $proc.Kill(); $result.exit_ms = -1 } else { $result.exit_ms = $exit.ElapsedMilliseconds }
    }
    if ($hadIni) { Copy-Item $backup $ini -Force; Remove-Item $backup } else { Remove-Item $ini -ErrorAction SilentlyContinue }
}

$clips = @(Get-Clips | Sort-Object LastWriteTime)
$result.clips = $clips.Count
$result.leftover_temp_files = @(Get-ChildItem $saveDir -Recurse -File | Where-Object Name -match $tempClipName).Count
$result.clip_seconds_each = @($clips | ForEach-Object { [math]::Round([double](ffprobe -v error -show_entries format=duration -of csv=p=0 $_.FullName), 2) })
$result.max_video_gap_ms_each = @($clips | ForEach-Object { Get-MaxVideoGapMs $_.FullName })
if ($clips) {
    $c = $clips[-1]
    $probe = ffprobe -v error -show_entries 'format=duration,bit_rate,size:stream=codec_type,codec_name,profile,width,height,avg_frame_rate,r_frame_rate,pix_fmt,color_space,color_range,bit_rate,channels,sample_rate,duration' -of json $c.FullName | ConvertFrom-Json
    $result.clip_name = $c.Name
    $result.clip_mb = [math]::Round($c.Length / 1MB, 1)
    $result.clip_seconds = [math]::Round([double]$probe.format.duration, 2)
    $result.clip_mbps = [math]::Round([double]$probe.format.bit_rate / 1e6, 1)
    $result.streams = @($probe.streams | ForEach-Object {
        if ($_.codec_type -eq 'video') { "video $($_.codec_name) $($_.profile) $($_.width)x$($_.height) $($_.avg_frame_rate)fps $($_.pix_fmt) $($_.color_space)/$($_.color_range) $([math]::Round([double]$_.duration,2))s" }
        else { "audio $($_.codec_name) $($_.channels)ch $($_.sample_rate)Hz $([math]::Round([double]$_.bit_rate/1000))kbps $([math]::Round([double]$_.duration,2))s" } })
    $head = [byte[]]::new(64); $fs = [IO.File]::OpenRead($c.FullName); $null = $fs.Read($head, 0, 64); $fs.Dispose()
    $second = [Text.Encoding]::ASCII.GetString($head, [BitConverter]::ToInt32($head[3..0], 0) + 4, 4)
    $result.moov_before_mdat = ($second -eq 'moov')
    $sidecars = @(Get-ChildItem $saveDir -Recurse -File | Where-Object Extension -ne '.mp4' | ForEach-Object Name)
    $result.sidecars = $sidecars
}
$log = Get-ChildItem (Join-Path $bin 'Debug') -Filter 'lwsr_log_*.txt' | Where-Object LastWriteTime -ge $started | Sort-Object LastWriteTime | Select-Object -Last 1
if ($log) {
    $lines = Get-Content $log.FullName
    $result.log = $log.Name
    $result.log_warnings = @($lines | Select-String 'WARN|ERROR|FAILED|failed' | Select-Object -First 12 | ForEach-Object { $_.Line.Trim() })
    $result.log_save = @($lines | Select-String 'SAVE (OK|FAILED)' | ForEach-Object { $_.Line.Trim() })
    $status = @($lines | Select-String 'encode=([\d.]+) fps.*buffer=([\d.]+)s \((\d+) samples, (\d+) MB, (\d+) KB/frame')
    if ($status) {
        $result.buffer_peak_mb = ($status | ForEach-Object { [int]$_.Matches[0].Groups[4].Value } | Measure-Object -Maximum).Maximum
        $result.buffer_seconds_at_end = [double]$status[-1].Matches[0].Groups[2].Value
        $result.kb_per_frame_at_end = [int]$status[-1].Matches[0].Groups[5].Value
        $result.encode_fps_at_end = [double]$status[-1].Matches[0].Groups[1].Value
    }
}
Remove-Item $saveDir -Recurse -Force
$result | ConvertTo-Json -Depth 4
