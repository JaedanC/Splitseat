# Capture another session's screen (VM research helper). Must run as SYSTEM (scheduled
# task): duplicates the SYSTEM token into the target session and starts a capture there
# on the given desktop ("winlogon" for LogonUI, "default" for a signed-in desktop).
param([int]$Session = 2, [string]$Desktop = 'winlogon', [string]$Out = 'C:\ProgramData\Multiseat\spike\session.png',
      [string]$Click) # optionally press the button with this name (e.g. Yes) after the dump
$ErrorActionPreference = 'Stop'
if ($Session -eq 0) { # newest non-console session showing LogonUI
    $Session = (Get-Process LogonUI -ErrorAction SilentlyContinue | Where-Object SessionId -gt 1 | Sort-Object SessionId -Descending | Select-Object -First 1).SessionId
    if (-not $Session) { 'launch: no session with LogonUI' | Set-Content "$Out.launch.txt"; return }
}
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class SessionLaunch {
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
        if (!SetTokenInformation(n, 12, ref session, 4)) return "SetTokenInformation(TokenSessionId) " + Marshal.GetLastWin32Error();
        var si = new STARTUPINFO(); si.cb = Marshal.SizeOf(si); si.lpDesktop = "winsta0\\" + desktop;
        PROCESS_INFORMATION pi;
        if (!CreateProcessAsUserW(n, null, cmd, IntPtr.Zero, IntPtr.Zero, false, 0x08000000, IntPtr.Zero, null, ref si, out pi)) return "CreateProcessAsUser " + Marshal.GetLastWin32Error();
        WaitForSingleObject(pi.hProcess, 20000);
        return "ok";
    }
}
'@
$capture = 'C:\ProgramData\Multiseat\spike\capture.ps1'
Set-Content $capture @"
Add-Type -AssemblyName System.Drawing, System.Windows.Forms
`$b = [System.Windows.Forms.SystemInformation]::VirtualScreen
`$bmp = New-Object System.Drawing.Bitmap ([Math]::Max(1,`$b.Width)), ([Math]::Max(1,`$b.Height))
[System.Drawing.Graphics]::FromImage(`$bmp).CopyFromScreen(`$b.X, `$b.Y, 0, 0, `$bmp.Size)
`$bmp.Save('$Out')
"$(Get-Date -Format HH:mm:ss) `$(`$b.Width)x`$(`$b.Height)" | Set-Content '$Out.txt'
# The UI tree (works where pixels come back black): what is LogonUI showing?
Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
`$all = [Windows.Automation.AutomationElement]::RootElement.FindAll([Windows.Automation.TreeScope]::Descendants, [Windows.Automation.Condition]::TrueCondition)
`$all | ForEach-Object { try { `$c = `$_.Current; if (`$c.Name) { '{0} [{1}] {2}' -f `$c.ControlType.ProgrammaticName, `$c.ClassName, `$c.Name } } catch {} } | Select-Object -First 80 | Add-Content '$Out.txt'
if ('$Click') {
    `$btn = [Windows.Automation.AutomationElement]::RootElement.FindFirst([Windows.Automation.TreeScope]::Descendants, (New-Object Windows.Automation.PropertyCondition ([Windows.Automation.AutomationElement]::NameProperty), '$Click'))
    if (`$btn) { `$btn.GetCurrentPattern([Windows.Automation.InvokePattern]::Pattern).Invoke(); "clicked '$Click'" | Add-Content '$Out.txt' } else { "no '$Click' button" | Add-Content '$Out.txt' }
}
"@
Remove-Item $Out, "$Out.txt" -ErrorAction SilentlyContinue
$r = [SessionLaunch]::Run($Session, $Desktop, "powershell.exe -NoProfile -ExecutionPolicy Bypass -File $capture")
"launch: $r" | Set-Content "$Out.launch.txt"
