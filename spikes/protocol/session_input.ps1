# Does injected input reach a protocol-provider session? (VM research helper, run as SYSTEM.)
# Starts Notepad on the target session's desktop, types into it with SendInput (SendKeys),
# and reads the text back through UI Automation. Result: C:\ProgramData\Multiseat\spike\input.txt
param([int]$Session = 2, [string]$Desktop = 'default', [string]$Text = 'typed into seat 2 via SendInput')
$ErrorActionPreference = 'Stop'
$out = 'C:\ProgramData\Multiseat\spike\input.txt'
$inner = 'C:\ProgramData\Multiseat\spike\input_inner.ps1'
Set-Content $inner @"
Add-Type -AssemblyName System.Windows.Forms
`$form = New-Object Windows.Forms.Form -Property @{ Text = 'Multiseat input probe'; TopMost = `$true; Width = 500; Height = 120 }
`$box = New-Object Windows.Forms.TextBox -Property @{ Dock = 'Fill' }
`$form.Controls.Add(`$box)
`$timer = New-Object Windows.Forms.Timer -Property @{ Interval = 1500 }
`$step = 0
`$timer.Add_Tick({
  `$script:step++
  if (`$script:step -eq 1) { `$form.Activate(); `$box.Focus() | Out-Null; [System.Windows.Forms.SendKeys]::SendWait('$Text') }
  else { "focused: `$(`$box.Focused)  text: [`$(`$box.Text)]" | Set-Content '$out'; `$timer.Stop(); `$form.Close() }
})
`$form.Add_Shown({ `$timer.Start() })
[Windows.Forms.Application]::Run(`$form)
"@
Remove-Item $out -ErrorAction SilentlyContinue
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
        WaitForSingleObject(pi.hProcess, 30000);
        return "ok";
    }
}
'@
$r = [SessionLaunch2]::Run($Session, $Desktop, "powershell.exe -NoProfile -STA -ExecutionPolicy Bypass -File $inner")
"launch: $r" | Add-Content $out
