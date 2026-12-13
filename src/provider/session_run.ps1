# Run a command line as SYSTEM inside another session (VM research helper; run as SYSTEM via a
# scheduled task). Output goes to -Out.   session_run.ps1 -Session 16 -Command 'cmd /c ...'
param([Parameter(Mandatory)] [int]$Session, [Parameter(Mandatory)] [string]$Command,
      [string]$Out = 'C:\ProgramData\Multiseat\spike\session_run.txt')
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class SessionRun {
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
    public static string Run(int session, string cmd) {
        IntPtr t, n;
        if (!OpenProcessToken(GetCurrentProcess(), 0xF01FF, out t)) return "OpenProcessToken " + Marshal.GetLastWin32Error();
        if (!DuplicateTokenEx(t, 0xF01FF, IntPtr.Zero, 2, 1, out n)) return "DuplicateTokenEx " + Marshal.GetLastWin32Error();
        if (!SetTokenInformation(n, 12, ref session, 4)) return "SetTokenInformation " + Marshal.GetLastWin32Error();
        var si = new STARTUPINFO(); si.cb = Marshal.SizeOf(si); si.lpDesktop = "winsta0\\default";
        PROCESS_INFORMATION pi;
        if (!CreateProcessAsUserW(n, null, cmd, IntPtr.Zero, IntPtr.Zero, false, 0x08000000, IntPtr.Zero, null, ref si, out pi)) return "CreateProcessAsUser " + Marshal.GetLastWin32Error();
        WaitForSingleObject(pi.hProcess, 30000);
        return "ok";
    }
}
'@
Remove-Item $Out -ErrorAction SilentlyContinue
$r = [SessionRun]::Run($Session, "cmd.exe /c $Command > `"$Out`" 2>&1")
"launch: $r" | Add-Content $Out
