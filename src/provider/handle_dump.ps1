# Which processes hold handles to given device objects? (VM research helper, run as SYSTEM.)
#   handle_dump.ps1 -Names '\Device\00000168','\Device\00000169'
# Writes C:\ProgramData\Multiseat\spike\handles.txt: pid, process, session, handle, access, name.
param([string[]]$Names, [string]$Out = 'C:\ProgramData\Multiseat\spike\handles.txt')
Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Threading;
public static class Handles {
    [DllImport("ntdll.dll")] static extern int NtQuerySystemInformation(int cls, IntPtr buf, int len, out int ret);
    [DllImport("ntdll.dll")] static extern int NtQueryObject(IntPtr h, int cls, IntPtr buf, int len, out int ret);
    [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr OpenProcess(int access, bool inherit, int pid);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool DuplicateHandle(IntPtr sp, IntPtr sh, IntPtr tp, out IntPtr th, int access, bool inherit, int opts);
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
    static string Name(IntPtr h) {
        string result = null;
        var t = new Thread(() => {
            IntPtr buf = Marshal.AllocHGlobal(4096); int ret;
            try { if (NtQueryObject(h, 1, buf, 4096, out ret) >= 0) { int len = Marshal.ReadInt16(buf); if (len > 0) result = Marshal.PtrToStringUni(Marshal.ReadIntPtr(buf, IntPtr.Size), len / 2); } }
            finally { Marshal.FreeHGlobal(buf); }
        });
        t.IsBackground = true; t.Start();
        return t.Join(300) ? result : null;
    }
    public static List<string> Find(string[] names) {
        var found = new List<string>();
        int len = 1 << 24, ret; IntPtr buf = Marshal.AllocHGlobal(len);
        while (NtQuerySystemInformation(64, buf, len, out ret) == unchecked((int)0xC0000004)) { Marshal.FreeHGlobal(buf); len *= 2; buf = Marshal.AllocHGlobal(len); }
        long count = Marshal.ReadInt64(buf);
        int entry = IntPtr.Size * 3 + 16; // SYSTEM_HANDLE_TABLE_ENTRY_INFO_EX: Object, UniqueProcessId, HandleValue, GrantedAccess, CreatorBackTraceIndex, ObjectTypeIndex, HandleAttributes, Reserved
        var procs = new Dictionary<long, IntPtr>();
        for (long i = 0; i < count; ++i) {
            IntPtr e = buf + 16 + (int)(i * entry);
            long pid = Marshal.ReadInt64(e, 8); long hv = Marshal.ReadInt64(e, 16); int access = Marshal.ReadInt32(e, 24);
            if (access != 0x120089) continue; // FILE_GENERIC_READ, like the input handles
            IntPtr ph;
            if (!procs.TryGetValue(pid, out ph)) { ph = OpenProcess(0x40 /*PROCESS_DUP_HANDLE*/, false, (int)pid); procs[pid] = ph; }
            if (ph == IntPtr.Zero) continue;
            IntPtr mine;
            if (!DuplicateHandle(ph, new IntPtr(hv), GetCurrentProcess(), out mine, 0, false, 2 /*SAME_ACCESS*/)) continue;
            string n = Name(mine);
            CloseHandle(mine);
            if (n != null && Array.IndexOf(names, n) >= 0) found.Add(pid + "|" + hv.ToString("X") + "|" + access.ToString("X") + "|" + n);
        }
        Marshal.FreeHGlobal(buf);
        return found;
    }
}
'@
$lines = foreach ($f in [Handles]::Find($Names)) {
    $p = $f.Split('|'); $proc = Get-Process -Id ([int]$p[0]) -ErrorAction SilentlyContinue
    "pid {0,-6} {1,-14} session {2}  handle 0x{3}  access 0x{4}  {5}" -f $p[0], $proc.Name, $proc.SessionId, $p[1], $p[2], $p[3]
}
"$(Get-Date -Format HH:mm:ss) holders of $($Names -join ', '):" | Set-Content $Out
if ($lines) { $lines | Add-Content $Out } else { '  (none)' | Add-Content $Out }
