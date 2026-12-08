# Set a device's security descriptor (SPDRP_SECURITY_SDS) and restart it (VM research helper, elevated).
# Used to let termsrv (NETWORK SERVICE) open a seat's virtual keyboard/mouse collection.
#   device_sds.ps1 <instance id> [SDDL]
param([Parameter(Mandatory)] [string]$InstanceId,
      [string]$Sddl = 'D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GR;;;NS)')
$ErrorActionPreference = 'Stop'
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class DevSds {
    [StructLayout(LayoutKind.Sequential)] struct SP_DEVINFO_DATA { public int cbSize; public Guid ClassGuid; public int DevInst; public IntPtr Reserved; }
    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)] static extern IntPtr SetupDiCreateDeviceInfoList(IntPtr guid, IntPtr hwnd);
    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)] static extern bool SetupDiOpenDeviceInfoW(IntPtr set, string id, IntPtr hwnd, int flags, ref SP_DEVINFO_DATA d);
    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)] static extern bool SetupDiSetDeviceRegistryPropertyW(IntPtr set, ref SP_DEVINFO_DATA d, int prop, byte[] buf, int size);
    [DllImport("setupapi.dll")] static extern bool SetupDiDestroyDeviceInfoList(IntPtr set);
    public static string Set(string id, string sddl) {
        IntPtr set = SetupDiCreateDeviceInfoList(IntPtr.Zero, IntPtr.Zero);
        var d = new SP_DEVINFO_DATA(); d.cbSize = Marshal.SizeOf(d);
        try {
            if (!SetupDiOpenDeviceInfoW(set, id, IntPtr.Zero, 0, ref d)) return "open " + Marshal.GetLastWin32Error();
            byte[] b = System.Text.Encoding.Unicode.GetBytes(sddl + "\0");
            if (!SetupDiSetDeviceRegistryPropertyW(set, ref d, 0x18 /*SPDRP_SECURITY_SDS*/, b, b.Length)) return "set " + Marshal.GetLastWin32Error();
            return "ok";
        } finally { SetupDiDestroyDeviceInfoList(set); }
    }
}
'@
"$InstanceId : SDS $([DevSds]::Set($InstanceId, $Sddl))"
pnputil /restart-device "$InstanceId" | Select-String -Pattern 'restarted|fail|error'
