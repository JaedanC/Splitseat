# Does input reach a session? (VM research helper, run as SYSTEM via a scheduled task.)
# Starts a small window with a text box in the target session, focuses it and records:
#   - the text that arrived (keyboard input reaching the focused window)
#   - the session's cursor position and GetLastInputInfo before/after (any input reaching the
#     session's raw input thread, independent of which window is in the foreground)
# Without -NoInject it types $Text itself with SendInput (SendKeys).
param([int]$Session = 2, [string]$Desktop = 'default', [string]$Text = 'typed via SendInput',
      [int]$Seconds = 2, [switch]$NoInject, [string]$Out = 'C:\ProgramData\Multiseat\spike\input.txt')
$ErrorActionPreference = 'Stop'
$inner = "$Out.inner.ps1"
$script = @'
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type -Namespace P -Name U -ReferencedAssemblies System.Drawing -MemberDefinition @"
[DllImport("user32.dll")] public static extern bool GetCursorPos(out System.Drawing.Point p);
[StructLayout(LayoutKind.Sequential)] public struct LII { public uint cbSize; public uint dwTime; }
[DllImport("user32.dll")] public static extern bool GetLastInputInfo(ref LII i);
[DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
"@
function Snap {
    $pt = New-Object System.Drawing.Point; [void][P.U]::GetCursorPos([ref]$pt)
    $l = New-Object P.U+LII; $l.cbSize = 8; [void][P.U]::GetLastInputInfo([ref]$l)
    "cursor $($pt.X),$($pt.Y)  lastInput $($l.dwTime)  now $([Environment]::TickCount)"
}
$before = Snap
$form = New-Object Windows.Forms.Form -Property @{ Text = 'Multiseat input probe'; TopMost = $true; Width = 500; Height = 120 }
$box = New-Object Windows.Forms.TextBox -Property @{ Dock = 'Fill' }
$form.Controls.Add($box)
$timer = New-Object Windows.Forms.Timer -Property @{ Interval = 500 }
$script:ticks = 0
$timer.Add_Tick({
    $script:ticks++
    if ($script:ticks -eq 1) { $form.Activate(); $box.Focus() | Out-Null; __INJECT__ }
    elseif ($script:ticks -ge __TICKS__) {
        $fg = [P.U]::GetForegroundWindow() -eq $form.Handle
        "focused: $($box.Focused)  foreground: $fg  text: [$($box.Text)]`n  before: $before`n  after:  $(Snap)" | Set-Content '__OUT__'
        $timer.Stop(); $form.Close()
    }
})
$form.Add_Shown({ $timer.Start() })
[Windows.Forms.Application]::Run($form)
'@
$inject = if ($NoInject) { '' } else { "[System.Windows.Forms.SendKeys]::SendWait('$Text')" }
$script = $script.Replace('__INJECT__', $inject).Replace('__TICKS__', [string][Math]::Max(2, $Seconds * 2)).Replace('__OUT__', $Out)
Set-Content $inner $script
Remove-Item $Out -ErrorAction SilentlyContinue
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class SessionLaunch2 {
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct STARTUPINFO { public int cb; public string lpReserved, lpDesktop, lpTitle; public int dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags; public short wShowWindow, cbReserved2; public IntPtr lpReserved2, hStdInput, hStdOutput, hStdError; }
    [StructLayout(LayoutKind.Sequential)]
    struct PROCESS_INFORMATION { public IntPtr hProcess, hThread; public int dwProcessId, dwThreadId; }
    [DllImport("advapi32.dll", SetLastError = true)] static extern bool OpenProcessToken(IntPtr p, uint access, out IntPtr t);
    [DllImport("advapi32.dll", SetLastError = true)] static extern bool DuplicateTokenEx(IntPtr t, uint access, IntPtr sa, int level, int type, out IntPtr n);
    [DllImport("advapi32.dll", SetLastError = true)] static extern bool SetTokenInformation(IntPtr t, int cls, ref int v, int len);
    [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)] static extern bool CreateProcessAsUserW(IntPtr t, string app, string cmd, IntPtr pa, IntPtr ta, bool inherit, uint flags, IntPtr env, string dir, ref STARTUPINFO si, out PROCESS_INFORMATION pi);
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll")] static extern uint WaitForSingleObject(IntPtr h, uint ms);
    public static string Run(int session, string desktop, string cmd) {
        IntPtr t, n;
        if (!OpenProcessToken(GetCurrentProcess(), 0xF01FF, out t)) return "OpenProcessToken " + Marshal.GetLastWin32Error();
        if (!DuplicateTokenEx(t, 0xF01FF, IntPtr.Zero, 2, 1, out n)) return "DuplicateTokenEx " + Marshal.GetLastWin32Error();
        if (!SetTokenInformation(n, 12, ref session, 4)) return "SetTokenInformation " + Marshal.GetLastWin32Error();
        var si = new STARTUPINFO(); si.cb = Marshal.SizeOf(si); si.lpDesktop = "winsta0\\" + desktop;
        PROCESS_INFORMATION pi;
        if (!CreateProcessAsUserW(n, null, cmd, IntPtr.Zero, IntPtr.Zero, false, 0x08000000, IntPtr.Zero, null, ref si, out pi)) return "CreateProcessAsUser " + Marshal.GetLastWin32Error();
        WaitForSingleObject(pi.hProcess, 120000);
        return "ok";
    }
}
'@
$r = [SessionLaunch2]::Run($Session, $Desktop, "powershell.exe -NoProfile -STA -ExecutionPolicy Bypass -File $inner")
"launch: $r" | Add-Content $Out
