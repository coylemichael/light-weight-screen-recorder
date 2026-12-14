<#
Shared start for every script that drives lwsr.exe. Dot-source this file, then call Enter-AppDriver
before the script starts the app or touches anything.

Enter-AppDriver waits on a machine-wide mutex, because the app allows one instance. It then ends
the script with "RESULT: INCONCLUSIVE" and exit code 2 when the machine is not free:
  - lwsr.exe is already running
  - the mouse cursor is hidden, or a full-screen window has focus, which means a game holds the screen

A script that sends mouse or keyboard input calls Get-ScreenBusyReason again before each input.
#>
Add-Type -AssemblyName System.Windows.Forms
Add-Type -Namespace AppDriver -Name Native -MemberDefinition @'
[DllImport("user32.dll")] public static extern System.IntPtr GetForegroundWindow();
[DllImport("user32.dll")] public static extern bool GetWindowRect(System.IntPtr h, out RECT r);
[DllImport("user32.dll")] public static extern bool GetCursorInfo(ref CURSORINFO ci);
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassName(System.IntPtr h, System.Text.StringBuilder s, int n);
public struct RECT { public int Left, Top, Right, Bottom; }
public struct POINT { public int X, Y; }
public struct CURSORINFO { public int cbSize; public int flags; public System.IntPtr hCursor; public POINT pos; }
'@

function Get-ScreenBusyReason {
    $ci = [AppDriver.Native+CURSORINFO]::new(); $ci.cbSize = [Runtime.InteropServices.Marshal]::SizeOf($ci)
    if ([AppDriver.Native]::GetCursorInfo([ref]$ci) -and -not ($ci.flags -band 1)) { return 'the mouse cursor is hidden, which means a game is holding it' }
    $fg = [AppDriver.Native]::GetForegroundWindow()
    if ($fg -ne [IntPtr]::Zero) {
        $cls = [Text.StringBuilder]::new(64); $null = [AppDriver.Native]::GetClassName($fg, $cls, 64)
        $r = [AppDriver.Native+RECT]::new(); $null = [AppDriver.Native]::GetWindowRect($fg, [ref]$r)
        $b = [Windows.Forms.Screen]::FromHandle($fg).Bounds
        if ($cls.ToString() -notin 'Progman', 'WorkerW' -and $r.Left -le $b.Left -and $r.Top -le $b.Top -and $r.Right -ge $b.Right -and $r.Bottom -ge $b.Bottom) {
            return 'a full-screen window has focus'
        }
    }
    ''
}

function Enter-AppDriver {
    $global:AppDriverGate = [Threading.Mutex]::new($false, 'Global\lwsr-app-driver')
    try { if (-not $global:AppDriverGate.WaitOne([TimeSpan]::FromMinutes(30))) { throw 'Another script is still driving lwsr.exe.' } } catch [Threading.AbandonedMutexException] { }
    $busy = if (Get-Process lwsr -ErrorAction SilentlyContinue) { 'lwsr.exe is already running' } else { Get-ScreenBusyReason }
    if ($busy) { "RESULT: INCONCLUSIVE ($busy; nothing was started or touched)"; exit 2 }
}
