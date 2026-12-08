# Tag a device with DEVPKEY_Device_SessionId (as RDP's terminpt keyboards/mice are) and restart it.
# VM research helper, elevated.   device_session.ps1 <instance id> <session>   (session -1 = remove)
param([Parameter(Mandatory)] [string]$InstanceId, [Parameter(Mandatory)] [int]$Session)
$ErrorActionPreference = 'Stop'
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class DevSession {
    [StructLayout(LayoutKind.Sequential)] struct SP_DEVINFO_DATA { public int cbSize; public Guid ClassGuid; public int DevInst; public IntPtr Reserved; }
    [StructLayout(LayoutKind.Sequential)] struct DEVPROPKEY { public Guid fmtid; public int pid; }
    [DllImport("setupapi.dll", SetLastError = true)] static extern IntPtr SetupDiCreateDeviceInfoList(IntPtr guid, IntPtr hwnd);
    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)] static extern bool SetupDiOpenDeviceInfoW(IntPtr set, string id, IntPtr hwnd, int flags, ref SP_DEVINFO_DATA d);
    [DllImport("setupapi.dll", SetLastError = true)] static extern bool SetupDiSetDevicePropertyW(IntPtr set, ref SP_DEVINFO_DATA d, ref DEVPROPKEY key, int type, byte[] buf, int size, int flags);
    [DllImport("setupapi.dll")] static extern bool SetupDiDestroyDeviceInfoList(IntPtr set);
    public static string Set(string id, int session) {
        IntPtr set = SetupDiCreateDeviceInfoList(IntPtr.Zero, IntPtr.Zero);
        var d = new SP_DEVINFO_DATA(); d.cbSize = Marshal.SizeOf(d);
        var key = new DEVPROPKEY { fmtid = new Guid("83da6326-97a6-4088-9453-a1923f573b29"), pid = 6 }; // DEVPKEY_Device_SessionId
        try {
            if (!SetupDiOpenDeviceInfoW(set, id, IntPtr.Zero, 0, ref d)) return "open error " + Marshal.GetLastWin32Error();
            bool ok = session < 0 ? SetupDiSetDevicePropertyW(set, ref d, ref key, 0 /*DEVPROP_TYPE_EMPTY*/, null, 0, 0)
                                  : SetupDiSetDevicePropertyW(set, ref d, ref key, 7 /*DEVPROP_TYPE_UINT32*/, BitConverter.GetBytes(session), 4, 0);
            return ok ? "ok" : "set error " + Marshal.GetLastWin32Error();
        } finally { SetupDiDestroyDeviceInfoList(set); }
    }
}
'@
"$InstanceId : SessionId=$Session $([DevSession]::Set($InstanceId, $Session))"
pnputil /restart-device "$InstanceId" | Select-String -Pattern 'restarted|fail|error'
