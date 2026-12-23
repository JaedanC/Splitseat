"""Multiseat setup: install, update and uninstall real seats on a PC, safely.

In the repository it is scripts/setup.py; in a package (build.py) and the installed copy it sits at the top.

    python setup.py check        what this PC needs; changes nothing
    python setup.py install      build (from the repo, only what changed), then install, or update
                                 an existing install. Asks for administrator rights itself.
    python setup.py status       what is installed
    python setup.py uninstall    remove everything, back to normal

Options: --yes (no questions), --no-build, --package DIR (install from a package folder made by
build.py), and for uninstall --remove-seat-accounts, --keep-test-signing, --keep-data.

Safety design (see docs/SETUP.md):
 - Every change is written to a journal (%ProgramData%\\Multiseat\\install\\journal.json) before
   it is made, with the value it replaced; uninstall undoes the journal in reverse, then sweeps
   for anything Multiseat left behind (also development installs without a journal).
 - A system restore point is made before the first install.
 - The keyboard/mouse filter drivers are NOT registered for any device at boot: the service lists
   them only while Multiseat is on. A normal boot never loads them.
 - Multiseat starts Off after every boot; Off signs seats out and puts devices back.
 - Emergency: %ProgramData%\\Multiseat\\install\\recovery.cmd removes the filters offline from the
   Windows Recovery Environment's command prompt.
"""
import argparse
import ctypes
import json
import os
import re
import shutil
import subprocess
import sys
import time
import winreg
from ctypes import wintypes
from pathlib import Path

HERE = Path(__file__).resolve().parent
# The repository when run from its scripts/ folder (builds what changed first); None in a package.
REPO = HERE.parent if (HERE / "build.py").exists() and (HERE.parent / "CMakeLists.txt").exists() else None
PROGRAM_FILES = Path(os.environ.get("ProgramW6432") or os.environ.get("ProgramFiles", r"C:\Program Files"))
INSTALL_DIR = PROGRAM_FILES / "Multiseat"
DATA_DIR = Path(os.environ.get("ProgramData", r"C:\ProgramData")) / "Multiseat"
STATE_DIR = DATA_DIR / "install"
JOURNAL = STATE_DIR / "journal.json"
RECOVERY = STATE_DIR / "recovery.cmd"
WINDIR = Path(os.environ.get("SystemRoot", r"C:\Windows"))
START_MENU_DIR = Path(os.environ.get("ProgramData", r"C:\ProgramData")) / r"Microsoft\Windows\Start Menu\Programs"
START_MENU_LINK = START_MENU_DIR / "Splitseat.lnk"
OLD_START_MENU_LINK = START_MENU_DIR / "Multiseat.lnk"  # before the app was called Splitseat
PAD_VIEW_LINK = START_MENU_DIR / "Splitseat Controller Test.lnk"  # for every user: each seat checks its controllers

TS = r"HKLM:\SYSTEM\CurrentControlSet\Control\Terminal Server"
WINSTATION = TS + r"\WinStations\Multiseat"
RDP_TCP = TS + r"\WinStations\RDP-Tcp"
PROVIDER_CLSID = "{2D3F3AB7-54D6-4DE8-AD1B-A10A5D0753BA}"
PROVIDER_KEY = r"Registry::HKEY_CLASSES_ROOT\CLSID" + "\\" + PROVIDER_CLSID
# The credential provider that unlocks a seat session the service has just put back (src/credprov).
CREDPROV_CLSID = "{D46EDE29-B0E3-4325-A4C8-AF512BDA797A}"
CREDPROV_KEY = r"Registry::HKEY_CLASSES_ROOT\CLSID" + "\\" + CREDPROV_CLSID
CREDPROV_LIST = r"HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers" + "\\" + CREDPROV_CLSID
CLASS_KEYS = {
    "Keyboard": r"HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4D36E96B-E325-11CE-BFC1-08002BE10318}",
    "Mouse": r"HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4D36E96F-E325-11CE-BFC1-08002BE10318}",
    "HIDClass": r"HKLM:\SYSTEM\CurrentControlSet\Control\Class\{745A17A0-74D3-11D0-B6FE-00A0C90F57DA}",
}
FILTER_SERVICES = ["MultiseatInput", "MultiseatAccess"]
# The seat network driver (WFP callouts): a plain demand-start kernel service, never a class filter.
NET_SERVICE = "MultiseatNet"
KERNEL_SERVICES = FILTER_SERVICES + [NET_SERVICE]
KERNEL_DISPLAY = {"MultiseatInput": "Splitseat Input Filter", "MultiseatAccess": "Splitseat Access Filter",
                  NET_SERVICE: "Splitseat Seat Network"}
GUI_PROCESSES = ["MultiseatFrontend", "MultiseatCompositor", "MultiseatTestSource", "MultiseatAgent", "MultiseatSeatView"]


class SetupError(RuntimeError):
    pass


# ------------------------------------------------------------------ output

os.system("")  # VT colours in the classic console
# In the distributable folder (build.py --dist) people double-click Install.cmd etc.: name those.
_LAUNCHERS = {"python setup.py install": "Install.cmd", "python setup.py uninstall": "Uninstall.cmd",
              "python setup.py check": "Check.cmd"} if (HERE / "Install.cmd").exists() else {}


def _t(t: str) -> str:
    for k, v in _LAUNCHERS.items():
        t = t.replace(k, v)
    return t


def say(t=""): print(_t(t), flush=True)
def good(t): print(f"  \x1b[32m[ok]\x1b[0m   {_t(t)}", flush=True)
def need(t): print(f"  \x1b[33m[need]\x1b[0m {_t(t)}", flush=True)
def bad(t): print(f"  \x1b[31m[stop]\x1b[0m {_t(t)}", flush=True)
def info(t): print(f"  \x1b[36m[info]\x1b[0m {_t(t)}", flush=True)
def step(t): print(f"-> {_t(t)}", flush=True)


def confirm(args, question: str) -> None:
    if args.yes:
        return
    if input(f"{question} [y/N] ").strip().lower() not in ("y", "yes"):
        say("Nothing changed.")
        sys.exit(1)


# ------------------------------------------------------------------ processes

def run(args, check=True, quiet=True):
    r = subprocess.run(args, capture_output=quiet, text=True, errors="replace")
    if check and r.returncode:
        raise SetupError(f"{' '.join(str(a) for a in args)} failed (exit {r.returncode}) {(r.stdout or '') + (r.stderr or '')}".strip())
    return r


def ps(script: str, check=True) -> str:
    """A PowerShell one-off (things with no plain command: restore points, certificates, shortcuts)."""
    r = subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, errors="replace")
    if check and r.returncode:
        raise SetupError((r.stderr or r.stdout).strip())
    return r.stdout.strip()


def is_admin() -> bool:
    try:
        return bool(ctypes.windll.shell32.IsUserAnAdmin())
    except OSError:
        return False


class SHELLEXECUTEINFOW(ctypes.Structure):
    _fields_ = [("cbSize", wintypes.DWORD), ("fMask", ctypes.c_ulong), ("hwnd", wintypes.HWND), ("lpVerb", wintypes.LPCWSTR),
                ("lpFile", wintypes.LPCWSTR), ("lpParameters", wintypes.LPCWSTR), ("lpDirectory", wintypes.LPCWSTR),
                ("nShow", ctypes.c_int), ("hInstApp", wintypes.HINSTANCE), ("lpIDList", ctypes.c_void_p),
                ("lpClass", wintypes.LPCWSTR), ("hkeyClass", wintypes.HKEY), ("dwHotKey", wintypes.DWORD),
                ("hIconOrMonitor", wintypes.HANDLE), ("hProcess", wintypes.HANDLE)]


def run_elevated(argv) -> int:
    """Runs this script again as administrator (UAC prompt) in its own window; waits for it."""
    info_ = SHELLEXECUTEINFOW()
    info_.cbSize = ctypes.sizeof(info_)
    info_.fMask = 0x40  # SEE_MASK_NOCLOSEPROCESS
    info_.lpVerb = "runas"
    info_.lpFile = sys.executable
    info_.lpParameters = subprocess.list2cmdline([str(Path(__file__).resolve())] + argv + ["--pause"])
    info_.lpDirectory = str(HERE)
    info_.nShow = 1
    if not ctypes.windll.shell32.ShellExecuteExW(ctypes.byref(info_)):
        raise SetupError("administrator rights were not given (the UAC prompt was declined)")
    ctypes.windll.kernel32.WaitForSingleObject(info_.hProcess, 0xFFFFFFFF)
    code = wintypes.DWORD()
    ctypes.windll.kernel32.GetExitCodeProcess(info_.hProcess, ctypes.byref(code))
    ctypes.windll.kernel32.CloseHandle(info_.hProcess)
    return code.value


# ------------------------------------------------------------------ registry (PowerShell-style paths, as in the journal)

_HIVES = {"HKLM": winreg.HKEY_LOCAL_MACHINE, "HKEY_LOCAL_MACHINE": winreg.HKEY_LOCAL_MACHINE,
          "HKCR": winreg.HKEY_CLASSES_ROOT, "HKEY_CLASSES_ROOT": winreg.HKEY_CLASSES_ROOT}
_TYPES = {"String": winreg.REG_SZ, "ExpandString": winreg.REG_EXPAND_SZ, "DWord": winreg.REG_DWORD,
          "QWord": winreg.REG_QWORD, "MultiString": winreg.REG_MULTI_SZ, "Binary": winreg.REG_BINARY}
_TYPE_NAMES = {v: k for k, v in _TYPES.items()}


def _split(path: str):
    if path.startswith("Registry::"):
        path = path[len("Registry::"):]
    hive, _, sub = path.partition("\\")
    return _HIVES[hive.rstrip(":").upper()], sub


def _native(path: str) -> str:
    """'HKLM:\\X' -> 'HKLM\\X' for reg.exe."""
    hive, sub = _split(path)
    return ("HKLM" if hive == winreg.HKEY_LOCAL_MACHINE else "HKCR") + "\\" + sub


def reg_get(path: str, name: str):
    """(value, type) or (None, None)."""
    hive, sub = _split(path)
    try:
        with winreg.OpenKey(hive, sub, 0, winreg.KEY_READ | winreg.KEY_WOW64_64KEY) as k:
            return winreg.QueryValueEx(k, name)
    except OSError:
        return None, None


def reg_exists(path: str) -> bool:
    hive, sub = _split(path)
    try:
        winreg.OpenKey(hive, sub, 0, winreg.KEY_READ | winreg.KEY_WOW64_64KEY).Close()
        return True
    except OSError:
        return False


def reg_set(path: str, name: str, value, typ: int) -> None:
    hive, sub = _split(path)
    with winreg.CreateKeyEx(hive, sub, 0, winreg.KEY_WRITE | winreg.KEY_WOW64_64KEY) as k:
        winreg.SetValueEx(k, name, 0, typ, value)


def reg_delete_value(path: str, name: str) -> None:
    hive, sub = _split(path)
    try:
        with winreg.OpenKey(hive, sub, 0, winreg.KEY_SET_VALUE | winreg.KEY_WOW64_64KEY) as k:
            winreg.DeleteValue(k, name)
    except OSError:
        pass


def reg_delete_key(path: str) -> None:
    if reg_exists(path):
        run(["reg", "delete", _native(path), "/f"], check=False)


# ------------------------------------------------------------------ journal

def journal() -> list:
    if not JOURNAL.exists():
        return []
    try:
        data = json.loads(JOURNAL.read_text(encoding="utf-8-sig"))  # setup.ps1 wrote it with a BOM
    except (OSError, ValueError) as e:
        info(f"journal {JOURNAL} is unreadable ({e}); uninstall still sweeps")
        return []
    return data if isinstance(data, list) else [data]


def add_journal(entry: dict) -> None:
    STATE_DIR.mkdir(parents=True, exist_ok=True)
    entries = journal()
    entry["time"] = time.strftime("%Y-%m-%dT%H:%M:%S")
    entries.append(entry)
    JOURNAL.write_text(json.dumps(entries, indent=2), encoding="utf-8")


def save_reg_value(path: str, name: str) -> None:
    """Remember a registry value before changing it (once per value)."""
    if any(e.get("kind") == "reg-value" and e.get("path") == path and e.get("name") == name for e in journal()):
        return
    value, typ = reg_get(path, name)
    if isinstance(value, bytes):
        value = list(value)
    add_journal({"kind": "reg-value", "path": path, "name": name, "existed": typ is not None,
                 "type": _TYPE_NAMES.get(typ) if typ is not None else None, "value": value})


def set_reg_value(path: str, name: str, value, typ=winreg.REG_DWORD) -> None:
    save_reg_value(path, name)
    reg_set(path, name, value, typ)


TERMSERVICE_KEY = r"HKLM:\SYSTEM\CurrentControlSet\Services\TermService"


def listener_started(wait: float = 10.0) -> bool:
    """True once Remote Desktop Services lists the Splitseat listener (qwinsta: 'multiseat ... Listen')."""
    end = time.time() + wait
    while True:
        out = run(["qwinsta"], check=False).stdout or ""
        if re.search(r"^\s*multiseat\s+\d+\s+Listen", out, re.I | re.M):
            return True
        if time.time() >= end:
            return False
        time.sleep(1)


def ensure_listener() -> None:
    """Remote Desktop Services starts a third-party session provider only on some editions:
    Windows 10 allows it on Enterprise (and LTSC/IoT) only, Windows 11 adds Pro, neither has
    Education (termsrv's CRemoteConnectionManager::IsAllowNonRDPStack). Anywhere else it skips
    the Multiseat listener without a word, and a seat never signs in. termsrv also starts such
    a listener when TermService's fForceRDVHLicensing = 1 (meant for virtual desktop VMs; it
    also points termsrv's licence policy at tssrvlic.dll, which made no difference to seat
    sign-in on Windows 10 Pro 22H2), so it is set only where it is needed. Uninstall removes it."""
    if listener_started():
        return
    info("Remote Desktop Services did not start the seat listener on this edition of Windows; "
         "enabling it (TermService fForceRDVHLicensing = 1)")
    set_reg_value(TERMSERVICE_KEY, "fForceRDVHLicensing", 1)
    ps("Restart-Service TermService -Force", check=False)
    if listener_started():
        good("seat listener started")
    else:
        need("Remote Desktop Services still did not start the seat listener: seats cannot sign in. "
             "Restart Windows and run Check.cmd; if it persists, send C:\\ProgramData\\Multiseat\\logs.")


def restore_reg_value(e: dict) -> None:
    if e.get("existed"):
        typ = _TYPES.get(e.get("type") or "String", winreg.REG_SZ)
        value = e.get("value")
        if typ == winreg.REG_BINARY:
            value = bytes(value or [])
        elif typ == winreg.REG_MULTI_SZ and isinstance(value, str):
            value = [value]
        reg_set(e["path"], e["name"], value, typ)
    else:
        reg_delete_value(e["path"], e["name"])


# ------------------------------------------------------------------ system facts

def secure_boot() -> str:
    v, _ = reg_get(r"HKLM:\SYSTEM\CurrentControlSet\Control\SecureBoot\State", "UEFISecureBootEnabled")
    return "on" if v == 1 else "off" if v == 0 else "unsupported"


def test_signing() -> bool:
    """Test signing is on in the running Windows (readable without administrator rights)."""
    v, _ = reg_get(r"HKLM:\SYSTEM\CurrentControlSet\Control", "SystemStartOptions")
    return "TESTSIGNING" in (v or "").upper().split()


def test_signing_next_boot() -> bool:
    """Test signing is set for the next start (bcdedit; needs administrator rights)."""
    out = run(["bcdedit", "/enum", "{current}"], check=False).stdout or ""
    return bool(re.search(r"(?im)^testsigning\s+Yes", out))


def bitlocker() -> str:
    try:
        s = ps(f"(New-Object -ComObject Shell.Application).NameSpace('{os.environ.get('SystemDrive', 'C:')}\\').Self."
               "ExtendedProperty('System.Volume.BitLockerProtection')", check=False)
        return "On" if s == "1" else "Off" if s in ("0", "2", "3") else "unknown"
    except Exception:
        return "unknown"


def pending_reboot() -> bool:
    return reg_exists(r"HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Component Based Servicing\RebootPending") or \
           reg_exists(r"HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\WindowsUpdate\Auto Update\RebootRequired")


def driver_packages() -> list:
    """[(oem.inf, original name)] of Splitseat's driver packages in the driver store."""
    out = run(["pnputil", "/enum-drivers"], check=False).stdout or ""
    packages, block = [], {}
    for line in out.splitlines() + [""]:
        if not line.strip():
            vals = list(block.values())
            if block and any("Multiseat" in v for v in vals):
                oem = [v for v in vals if re.fullmatch(r"oem\d+\.inf", v, re.I)]
                orig = [v for v in vals if re.fullmatch(r"multiseat.*\.inf", v, re.I)] + ["?"]
                if oem:
                    packages.append((oem[0], orig[0]))
            block = {}
        else:
            m = re.match(r"^\s*([^:]+):\s*(.*)$", line)
            if m:
                block[m.group(1).strip()] = m.group(2).strip()
    return packages


def service_exists(name: str) -> bool:
    return run(["sc.exe", "query", name], check=False).returncode == 0


def service_state(name: str) -> str:
    """RUNNING, STOPPED, STOP_PENDING... or '' if there is no such service."""
    m = re.search(r"STATE\s*:\s*\d+\s+(\w+)", run(["sc.exe", "query", name], check=False).stdout or "")
    return m.group(1) if m else ""


def service_running(name: str) -> bool:
    return service_state(name) == "RUNNING"


def stop_service(name: str, seconds: float = 30) -> None:
    run(["sc.exe", "stop", name], check=False)
    end = time.time() + seconds
    while service_state(name) not in ("STOPPED", "") and time.time() < end:
        time.sleep(0.25)


def service_exe():
    """The installed service's program (setup installs it in Program Files; development installs elsewhere)."""
    out = run(["sc.exe", "qc", "MultiseatService"], check=False).stdout or ""
    m = re.search(r"BINARY_PATH_NAME\s*:\s*(.+)", out)
    candidates = []
    if m:
        p = m.group(1).strip()
        candidates.append(p[1:p.index('"', 1)] if p.startswith('"') else p.split(" --")[0])
    candidates.append(str(INSTALL_DIR / "MultiseatService.exe"))
    return next((Path(c) for c in candidates if c and Path(c).exists()), None)


def stop_gui_processes() -> None:
    for p in GUI_PROCESSES:
        run(["taskkill", "/f", "/im", p + ".exe"], check=False)


def cert_thumbprint(cer: Path) -> str:
    return ps(f"(New-Object Security.Cryptography.X509Certificates.X509Certificate2 '{cer}').Thumbprint")


def cert_in_store(store: str, thumb: str) -> bool:
    return ps(f"Test-Path 'Cert:\\LocalMachine\\{store}\\{thumb}'", check=False).lower() == "true"


# ------------------------------------------------------------------ the package

def package_files() -> list:
    sys.path.insert(0, str(HERE))
    try:
        import build
        return [f"bin/{f}" for f in build.BIN_FILES] + [f"drivers/{f}" for f in build.DRIVER_FILES]
    except ImportError:  # running from a package folder or the installed copy
        return [f"bin/{f}" for f in ("MultiseatService.exe", "MultiseatFrontend.exe", "MultiseatVInputCtl.exe", "MultiseatProtocol.dll")] + \
               ["drivers/MultiseatInput.sys", "drivers/MultiseatAccess.sys", "drivers/MultiseatNet.sys", "drivers/MultiseatVInput.cer"]


def in_repo() -> bool:
    return REPO is not None


def find_package(args):
    if args.package:
        return Path(args.package).resolve()
    for p in ([REPO / "build" / "package"] if REPO else []) + [HERE]:
        if (p / "bin" / "MultiseatService.exe").exists():
            return p
    return None


def missing_from(pkg: Path) -> list:
    return [f for f in package_files() if not (pkg / f).exists()]


# ------------------------------------------------------------------ check

def cmd_check(args) -> int:
    say("Splitseat: what this PC needs for real seats (nothing is changed)")
    say()
    ok = True
    cv = r"HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion"
    edition = reg_get(cv, "EditionID")[0] or "?"
    build_no = reg_get(cv, "CurrentBuild")[0] or "0"
    product = reg_get(cv, "ProductName")[0] or "Windows"
    if int(build_no) >= 22000:
        product = product.replace("Windows 10", "Windows 11")
    if re.search(r"Professional|Enterprise|Education|ServerRdsh|Workstation", edition):
        good(f"Windows edition: {product} ({edition}), build {build_no}")
    else:
        bad(f"Windows edition {edition}: seats need Pro, Enterprise or Education")
        ok = False
    sb, ts = secure_boot(), test_signing()
    turned_on = any(e.get("kind") == "testsigning" for e in journal())
    if ts:
        good("Test signing is on (Splitseat's drivers are test-signed for now)")
    elif turned_on:
        need("Setup turned test signing on: restart Windows to finish, then run \"python setup.py install\" again.")
        ok = False
    elif sb == "on":
        need("Secure Boot is on. Splitseat's drivers are test-signed for now, which Windows only allows with Secure Boot off and test signing on.")
        need("  1. Suspend BitLocker first if it is on (see below), 2. turn Secure Boot off in the UEFI/BIOS setup,")
        need('  3. run "python setup.py install": it turns test signing on (one restart).')
        ok = False
    else:
        need('Test signing is off: "python setup.py install" turns it on (one restart). Secure Boot is already off.')
    bl = bitlocker()
    if bl == "On":
        need("BitLocker protects the system drive. Changing Secure Boot makes it ask for the recovery key at the next start.")
        need("  Before changing Secure Boot: have your recovery key (account.microsoft.com/devices/recoverykey) and run")
        need('  "Suspend-BitLocker -MountPoint C: -RebootCount 2" (elevated PowerShell).')
    elif bl == "Off":
        good("BitLocker is not protecting the system drive")
    else:
        info("BitLocker state unknown")
    info("Games with kernel anti-cheat (Vanguard, FACEIT, some EA/Ubisoft titles) refuse to run in test-signing mode.")
    info('  "python setup.py uninstall" turns test signing back off (one restart) if setup turned it on.')
    if pending_reboot():
        need("Windows has a restart pending (updates): restart first")
        ok = False
    crt = [f for f in ("vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll") if not (WINDIR / "System32" / f).exists()]
    if crt:
        need(f"Microsoft Visual C++ runtime missing ({', '.join(crt)}): install https://aka.ms/vs/17/release/vc_redist.x64.exe")
        ok = False
    else:
        good("Visual C++ runtime present")
    pkg = find_package(args)
    if in_repo():
        info("Running from the repository: install builds what changed first (scripts/build.py)")
    elif pkg and not missing_from(pkg):
        good(f"Package: {pkg}")
    else:
        bad(f"No complete package next to this script{(': missing ' + ', '.join(missing_from(pkg))) if pkg else ''}")
        ok = False
    j = journal()
    say()
    if j and not (len(j) == 1 and j[0].get("kind") == "testsigning"):
        say(f'Installed ({len(j)} changes in {JOURNAL}). "python setup.py install" updates it.')
    else:
        say("Ready to install." if ok else "Not ready yet: see the [need]/[stop] lines above.")
    return 0


# ------------------------------------------------------------------ install / update

def write_recovery_script() -> None:
    """Offline removal for the Windows Recovery Environment (Troubleshoot > Advanced > Command
    Prompt): puts the class filter lists back without Multiseat's entries and deletes the filter
    services, in every control set."""
    lines = [
        "@echo off",
        "rem Splitseat emergency removal for the Windows Recovery Environment command prompt.",
        r"rem Run:  <drive>:\ProgramData\Multiseat\install\recovery.cmd     (the drive letter there is often D: or E:)",
        "set WIN=",
        r"for %%d in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do if exist %%d:\Windows\System32\config\SYSTEM if exist %%d:\ProgramData\Multiseat set WIN=%%d:",
        'if "%WIN%"=="" ( echo Windows drive with Multiseat not found. & exit /b 1 )',
        "echo Windows found on %WIN%",
        r"reg load HKLM\MSOFFLINE %WIN%\Windows\System32\config\SYSTEM || exit /b 1",
        "for %%s in (ControlSet001 ControlSet002 ControlSet003) do call :fix %%s",
        r"reg unload HKLM\MSOFFLINE",
        "echo Done. Close this window and choose Continue to start Windows.",
        "exit /b 0",
        ":fix",
        r"reg query HKLM\MSOFFLINE\%1 >nul 2>&1 || exit /b 0",
    ]
    for cls, key in CLASS_KEYS.items():
        guid = key.rsplit("\\", 1)[1]
        current, _ = reg_get(key, "UpperFilters")
        keep = [f for f in (current or []) if f and f not in FILTER_SERVICES]
        target = rf"HKLM\MSOFFLINE\%1\Control\Class\{guid}"
        if keep:
            joined = "\\0".join(keep)  # reg.exe's REG_MULTI_SZ separator
            lines.append(f'reg add "{target}" /v UpperFilters /t REG_MULTI_SZ /d "{joined}" /f >nul')
        else:
            lines.append(f'reg delete "{target}" /v UpperFilters /f >nul 2>&1')
    for s in KERNEL_SERVICES:
        lines.append(rf'reg delete "HKLM\MSOFFLINE\%1\Services\{s}" /f >nul 2>&1')
    lines.append("exit /b 0")
    STATE_DIR.mkdir(parents=True, exist_ok=True)
    RECOVERY.write_text("\r\n".join(lines) + "\r\n", encoding="ascii")


def register_kernel_service(name: str) -> None:
    """Copies drivers/<name>.sys to System32\\drivers and registers it as a demand-start kernel
    service (journaled). Filters stay in no class filter list: the service lists them only while
    Splitseat is on; the seat network driver is started by the service when a seat needs it."""
    target = WINDIR / "System32" / "drivers" / f"{name}.sys"
    add_journal({"kind": "kernel-service", "name": name, "file": str(target)})
    shutil.copy2(INSTALL_DIR / "drivers" / f"{name}.sys", target)
    run(["sc.exe", "create", name, "type=", "kernel", "start=", "demand", "error=", "normal",
         "binPath=", rf"System32\drivers\{name}.sys", "DisplayName=", KERNEL_DISPLAY[name]])


def replace_file(src: Path, dst: Path) -> bool:
    """Copies src over dst. A file in use (a loaded driver) is replaced at the next restart.
    True if it was replaced now."""
    try:
        shutil.copy2(src, dst)
        # An earlier update may have left "<name>.new" scheduled to replace the file at the next
        # restart: without it, that stale rename has nothing to apply and cannot bring the old
        # version back over the one just copied.
        stale = dst.with_name(dst.name + ".new")
        if stale.exists():
            try:
                stale.unlink()
            except OSError:
                ctypes.windll.kernel32.MoveFileExW(str(stale), None, 0x4)  # delete at the next restart instead
        return True
    except PermissionError:
        pending = dst.with_name(dst.name + ".new")
        shutil.copy2(src, pending)
        if not ctypes.windll.kernel32.MoveFileExW(str(pending), str(dst), 0x1 | 0x4):  # REPLACE_EXISTING | DELAY_UNTIL_REBOOT
            raise SetupError(f"{dst} is in use and could not be scheduled for replacement")
        return False


def trust_certificate(cer: Path) -> None:
    thumb = cert_thumbprint(cer)
    for store in ("Root", "TrustedPublisher"):
        if not cert_in_store(store, thumb):
            add_journal({"kind": "cert", "store": store, "thumbprint": thumb})
            run(["certutil", "-f", "-addstore", store, str(cer)])


def add_driver_packages(install_cmd) -> None:
    """Runs install_cmd (pnputil / MultiseatVInputCtl) and journals the driver packages it added."""
    before = {oem for oem, _ in driver_packages()}
    install_cmd()
    for oem, _ in driver_packages():
        if oem not in before:
            add_journal({"kind": "driver-package", "oem": oem})


SEAT_DISPLAY_IDS = r"SWD\REMOTEDISPLAYENUM\MULTISEATSEATDISPLAY*"


def forget_seat_displays() -> None:
    """Before an update: removes the old seat display packages and the devices they were set up
    for, so the next seat session installs the new one. PnP otherwise keeps an older package:
    it picks the later DriverVer date, then the higher version, and builds before 2026-12-12 were
    stamped with the time of day (22.6.50.112 beats 10.0.x on the same day), which Windows 10
    refuses to start. Each seat session leaves its own device (...&SessionId_N), and a session
    with that ID again reuses the driver it was set up with. Multiseat is off now; a seat
    session that is still signing out keeps its device for a few seconds."""
    query = f"Get-PnpDevice | Where-Object {{ $_.InstanceId -like '{SEAT_DISPLAY_IDS}' }}"
    for _ in range(30):
        if ps(f"@({query} | Where-Object Present).Count", check=False).strip() in ("", "0"):
            break  # none present
        time.sleep(1)
    for dev in ps(f"{query} | Where-Object {{ -not $_.Present }} | ForEach-Object InstanceId", check=False).splitlines():
        if dev.strip():
            run(["pnputil", "/remove-device", dev.strip()], check=False)
    for oem, orig in driver_packages():
        if orig.lower() == "multiseatseatdisplay.inf":
            run(["pnputil", "/delete-driver", oem, "/force"], check=False)


def pnputil_install(inf: Path) -> bool:
    """True if Windows wants a restart for it."""
    r = run(["pnputil", "/add-driver", str(inf), "/install"], check=False)
    if r.returncode not in (0, 259, 3010):
        raise SetupError(f"pnputil {inf.name} failed ({r.returncode}): {r.stdout.strip()}")
    return r.returncode == 3010


def copy_programs(pkg: Path) -> list:
    """Programs and driver files into Program Files. Returns the files left for a restart."""
    later = []
    INSTALL_DIR.mkdir(parents=True, exist_ok=True)
    for f in (pkg / "bin").iterdir():
        if not replace_file(f, INSTALL_DIR / f.name):
            later.append(f.name)
    if (INSTALL_DIR / "drivers").exists():
        shutil.rmtree(INSTALL_DIR / "drivers", ignore_errors=True)
    shutil.copytree(pkg / "drivers", INSTALL_DIR / "drivers", dirs_exist_ok=True)
    shutil.copy2(Path(__file__).resolve(), INSTALL_DIR / "setup.py")
    old_ps1 = INSTALL_DIR / "setup.ps1"
    if old_ps1.exists():
        old_ps1.unlink()
    for doc in (pkg / "SETUP.md", (REPO or HERE) / "docs" / "SETUP.md"):
        if doc.exists():
            shutil.copy2(doc, INSTALL_DIR / "SETUP.md")
            break
    return later


def first_install(args, pkg: Path) -> None:
    say(f"Installing Splitseat from {pkg}:")
    say(f"  - programs to {INSTALL_DIR}, service 'MultiseatService' (starts Off after every boot)")
    say("  - drivers: virtual keyboards/mice, seat display, input + access filters (filters only active while On)")
    say("  - trusts the drivers' test certificate; registers the seat session provider with Remote Desktop Services")
    say("  - Remote Desktop connections stay off (the RDP listener is disabled)")
    say('  - a restore point first; every change journalled; "python setup.py uninstall" undoes all of it')
    confirm(args, "Install?")

    step("Restore point")
    try:
        set_reg_value(r"HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\SystemRestore", "SystemRestorePointCreationFrequency", 0)
        drive = os.environ.get("SystemDrive", "C:") + "\\"
        ps(f"Enable-ComputerRestore -Drive '{drive}' -ErrorAction SilentlyContinue; "
           "Checkpoint-Computer -Description 'Before Splitseat install' -RestorePointType APPLICATION_INSTALL -ErrorAction Stop")
        good('restore point "Before Splitseat install" created')
    except SetupError as e:
        need(f"no restore point ({e}); continuing, the journal still undoes everything")

    step(f"Programs to {INSTALL_DIR}")
    if not INSTALL_DIR.exists():
        add_journal({"kind": "dir", "path": str(INSTALL_DIR)})
    copy_programs(pkg)
    if not DATA_DIR.exists():
        add_journal({"kind": "dir", "path": str(DATA_DIR), "data": True})
    (DATA_DIR / "logs").mkdir(parents=True, exist_ok=True)
    run(["icacls", str(DATA_DIR / "logs"), "/grant", "*S-1-5-20:(OI)(CI)M"], check=False)  # NETWORK SERVICE (termsrv loads the provider)

    step("Trusting the drivers' test certificate")
    trust_certificate(INSTALL_DIR / "drivers" / "MultiseatVInput.cer")

    step("Driver: seat display")
    add_driver_packages(lambda: pnputil_install(INSTALL_DIR / "drivers" / "MultiseatSeatDisplay" / "MultiseatSeatDisplay.inf"))
    step("Driver: virtual keyboards and mice")
    add_journal({"kind": "vinput"})
    add_driver_packages(lambda: run([str(INSTALL_DIR / "MultiseatVInputCtl.exe"), "install",
                                     str(INSTALL_DIR / "drivers" / "MultiseatVInput" / "MultiseatVInput.inf")]))

    step("Drivers: input and access filters, seat network (registered, inactive while Splitseat is off)")
    for name in KERNEL_SERVICES:
        if service_exists(name):
            raise SetupError(f'Service {name} already exists from an earlier install: run "python setup.py uninstall" first (and restart).')
        register_kernel_service(name)
    write_recovery_script()

    step("Seat session provider")
    ps("Stop-Service TermService -Force")
    if not reg_exists(PROVIDER_KEY):
        add_journal({"kind": "reg-key", "path": PROVIDER_KEY})
    reg_set(PROVIDER_KEY, "", "Splitseat seat session provider", winreg.REG_SZ)
    reg_set(PROVIDER_KEY + r"\InprocServer32", "", str(INSTALL_DIR / "MultiseatProtocol.dll"), winreg.REG_SZ)
    reg_set(PROVIDER_KEY + r"\InprocServer32", "ThreadingModel", "Both", winreg.REG_SZ)
    if not reg_exists(WINSTATION):
        add_journal({"kind": "reg-key", "path": WINSTATION})
        run(["reg", "copy", _native(RDP_TCP), _native(WINSTATION), "/s", "/f"])
    reg_set(WINSTATION, "LoadableProtocol_Object", PROVIDER_CLSID, winreg.REG_SZ)
    reg_set(WINSTATION, "WdName", "Multiseat", winreg.REG_SZ)
    reg_set(WINSTATION, "fEnableWinStation", 1, winreg.REG_DWORD)
    reg_set(WINSTATION, "PortNumber", 3399, winreg.REG_DWORD)
    reg_set(WINSTATION, "SpikeIddHardwareId", "MultiseatSeatDisplay", winreg.REG_SZ)
    # Remote Desktop Services only starts listeners when connections are allowed; keep RDP itself off.
    set_reg_value(TS, "fDenyTSConnections", 0)
    set_reg_value(RDP_TCP, "fEnableWinStation", 0)
    ps("Start-Service TermService")
    add_journal({"kind": "restart-termservice"})
    ensure_listener()
    step("Seat unlock (credential provider)")
    register_credprov()

    step("Splitseat service")
    add_journal({"kind": "service"})
    run([str(INSTALL_DIR / "MultiseatService.exe"), "--install"])

    start_menu_link()

    say()
    good("Splitseat is installed. It is Off: nothing changes until you switch it On in the Splitseat app.")
    say("Next: open Splitseat (Start menu), pick each seat's account and password on its card, place its screen in Displays.")
    say(f"Emergency removal without a keyboard: {RECOVERY} (from the Windows Recovery Environment).")


def register_credprov() -> None:
    """LogonUI loads it in every session; it only acts on a seat the service is putting back."""
    if not (INSTALL_DIR / "MultiseatCredProv.dll").exists():
        return
    for key in (CREDPROV_KEY, CREDPROV_LIST):
        if not reg_exists(key):
            add_journal({"kind": "reg-key", "path": key})
    reg_set(CREDPROV_KEY, "", "Splitseat seat unlock", winreg.REG_SZ)
    reg_set(CREDPROV_KEY + r"\InprocServer32", "", str(INSTALL_DIR / "MultiseatCredProv.dll"), winreg.REG_SZ)
    reg_set(CREDPROV_KEY + r"\InprocServer32", "ThreadingModel", "Apartment", winreg.REG_SZ)
    reg_set(CREDPROV_LIST, "", "Splitseat seat unlock", winreg.REG_SZ)


def start_menu_link() -> None:
    """The Start menu entry (replacing the one from before the rename)."""
    OLD_START_MENU_LINK.unlink(missing_ok=True)
    add_journal({"kind": "file", "path": str(START_MENU_LINK)})
    ps(f"$s = (New-Object -ComObject WScript.Shell).CreateShortcut('{START_MENU_LINK}'); "
       f"$s.TargetPath = '{INSTALL_DIR / 'MultiseatFrontend.exe'}'; $s.WorkingDirectory = '{INSTALL_DIR}'; "
       f"$s.Description = 'Splitseat: one PC, several players'; $s.Save()")
    if (INSTALL_DIR / "MultiseatPadView.exe").exists():
        add_journal({"kind": "file", "path": str(PAD_VIEW_LINK)})
        ps(f"$s = (New-Object -ComObject WScript.Shell).CreateShortcut('{PAD_VIEW_LINK}'); "
           f"$s.TargetPath = '{INSTALL_DIR / 'MultiseatPadView.exe'}'; $s.WorkingDirectory = '{INSTALL_DIR}'; "
           f"$s.Description = 'What game controllers this seat sees'; $s.Save()")


def update(args, pkg: Path) -> None:
    say(f"Updating the installed Splitseat from {pkg}. Splitseat turns off (seat sessions are signed out).")
    confirm(args, "Update?")
    exe = service_exe()
    if exe and service_running("MultiseatService"):
        step("Turning Splitseat off")
        run([str(exe), "--deactivate"], check=False)
    stop_gui_processes()
    stop_service("MultiseatService")
    # Remote Desktop Services keeps the seat session provider (MultiseatProtocol.dll) loaded.
    ps("Stop-Service TermService -Force", check=False)

    step(f"Programs in {INSTALL_DIR}")
    try:
        later = copy_programs(pkg)
    finally:
        ps("Start-Service TermService", check=False)
    ensure_listener()
    register_credprov()
    start_menu_link()
    # The service keeps its name; what Services shows follows the app's name.
    run(["sc.exe", "config", "MultiseatService", "DisplayName=", "Splitseat Service"], check=False)
    run(["sc.exe", "description", "MultiseatService", "Routes devices, displays, audio and network to Splitseat seats."], check=False)
    step("Drivers")
    trust_certificate(INSTALL_DIR / "drivers" / "MultiseatVInput.cer")
    restart = False
    forget_seat_displays()
    for name in KERNEL_SERVICES:
        if not service_exists(name):  # a driver newer than this install
            register_kernel_service(name)
            good(f"{KERNEL_DISPLAY[name]} driver added")
            continue
        if name == NET_SERVICE:  # unloads once the service (and with it its network rules) has stopped
            run(["sc.exe", "stop", name], check=False)
        if not replace_file(INSTALL_DIR / "drivers" / f"{name}.sys", WINDIR / "System32" / "drivers" / f"{name}.sys"):
            later.append(f"{name}.sys")
    for inf in (INSTALL_DIR / "drivers" / "MultiseatSeatDisplay" / "MultiseatSeatDisplay.inf",
                INSTALL_DIR / "drivers" / "MultiseatVInput" / "MultiseatVInput.inf"):
        holder = {}
        add_driver_packages(lambda inf=inf: holder.setdefault("restart", pnputil_install(inf)))
        restart |= holder.get("restart", False)
    write_recovery_script()
    run(["sc.exe", "start", "MultiseatService"], check=False)
    say()
    if later or restart:
        good("Splitseat is updated. Restart Windows to finish" + (f" ({', '.join(later)} were in use)" if later else "") + ".")
    else:
        good("Splitseat is updated. It is Off: switch it On in the Splitseat app.")


def cmd_install(args) -> int:
    if not args.no_build and in_repo() and not args.package:
        sys.path.insert(0, str(HERE))
        import build
        say("== Building what changed (scripts/build.py)")
        try:
            build.build_all()
        except build.BuildError as e:
            raise SetupError(f"the build failed: {e}")
        say()
    if not is_admin():
        say("Installing needs administrator rights: approve the Windows prompt (it opens a new window).")
        code = run_elevated(["install", "--no-build"] + (["--yes"] if args.yes else []) +
                            (["--package", args.package] if args.package else []))
        say("Done." if code == 0 else f"The install window reported a problem (exit {code}).")
        return code
    pkg = find_package(args)
    if not pkg:
        raise SetupError("No package to install: run this from the repository (it builds), or pass --package DIR.")
    missing = missing_from(pkg)
    if missing:
        raise SetupError(f"The package {pkg} is missing {', '.join(missing)}")
    if not test_signing():
        if test_signing_next_boot():
            say('Test signing is turned on but needs a restart: restart Windows, then run "python setup.py install" again.')
            return 0
        if secure_boot() == "on":
            raise SetupError('Secure Boot is on: run "python setup.py check" for what to do first.')
        say("Splitseat's drivers are test-signed: Windows needs test-signing mode (\"Test Mode\" shows on the desktop).")
        say('Games with kernel anti-cheat will not run while it is on; "python setup.py uninstall" turns it off again.')
        confirm(args, "Turn test signing on now? (then restart and run install again)")
        if not any(e.get("kind") == "testsigning" for e in journal()):
            add_journal({"kind": "testsigning", "previous": "off"})
        run(["bcdedit", "/set", "testsigning", "on"])
        say('Test signing is on after a restart. Restart Windows, then run "python setup.py install" again.')
        return 0

    j = journal()
    resuming = len(j) == 1 and j[0].get("kind") == "testsigning"
    if j and not resuming:
        update(args, pkg)
    else:
        if pending_reboot():
            raise SetupError("Windows has a restart pending (updates): restart first, then run install again.")
        first_install(args, pkg)
    return 0


# ------------------------------------------------------------------ status

def cmd_status(args) -> int:
    j = journal()
    say(f"Journal: {f'{len(j)} changes ({JOURNAL})' if j else 'none (not installed by setup)'}")
    svc = run(["sc.exe", "query", "MultiseatService"], check=False)
    state = re.search(r"STATE\s*:\s*\d+\s+(\w+)", svc.stdout or "")
    say(f"Service: {state.group(1) if state else 'not installed'}")
    for s in KERNEL_SERVICES:
        say(f"{s}: {'registered' if service_exists(s) else 'not installed'}")
    for c, key in CLASS_KEYS.items():
        say(f"{c} UpperFilters: {', '.join(reg_get(key, 'UpperFilters')[0] or [])}")
    pk = driver_packages()
    say(f"Driver packages: {', '.join(f'{o} ({n})' for o, n in pk) if pk else 'none'}")
    say(f"Seat provider: {'registered' if reg_exists(WINSTATION) else 'not registered'}; "
        f"test signing {'on' if test_signing() else 'off'}; Secure Boot {secure_boot()}")
    exe = service_exe()
    if state and state.group(1) == "RUNNING" and exe:
        run([str(exe), "--status"], check=False, quiet=False)
    return 0


# ------------------------------------------------------------------ uninstall

def remove_kernel_filter(name: str) -> None:
    for c, key in CLASS_KEYS.items():
        current, _ = reg_get(key, "UpperFilters")
        if current and name in current:
            rest = [f for f in current if f and f != name]
            if rest:
                reg_set(key, "UpperFilters", rest, winreg.REG_MULTI_SZ)
            else:
                reg_delete_value(key, "UpperFilters")
            good(f"removed {name} from the {c} filter list")
    if service_exists(name):
        run(["sc.exe", "delete", name], check=False)
        good(f"service {name} deleted (its file goes once nothing uses it, at the latest after a restart)")
    f = WINDIR / "System32" / "drivers" / f"{name}.sys"
    if f.exists():
        try:
            f.unlink()
        except PermissionError:
            ctypes.windll.kernel32.MoveFileExW(str(f), None, 0x4)  # delete at the next restart
            info(f"{f} is in use; it is removed after a restart")


def cmd_uninstall(args) -> int:
    if not is_admin():
        say("Uninstalling needs administrator rights: approve the Windows prompt (it opens a new window).")
        extra = [flag for flag, on in (("--yes", args.yes), ("--remove-seat-accounts", args.remove_seat_accounts),
                                       ("--keep-test-signing", args.keep_test_signing), ("--keep-data", args.keep_data)) if on]
        return run_elevated(["uninstall"] + extra)
    entries = journal()
    say("Removing Splitseat: seats signed out, drivers, provider, service and files removed, settings put back.")
    say("Seat accounts created by setup are deleted too, WITH their profiles (files, game logins)." if args.remove_seat_accounts
        else "Seat accounts and their profiles are kept (--remove-seat-accounts deletes the ones setup created).")
    confirm(args, "Uninstall?")

    def attempt(what, fn):
        """Never stop halfway: report a failed step and go on."""
        try:
            fn()
        except Exception as e:  # noqa: BLE001
            need(f"{what}: {e}")

    exe = service_exe()
    running = service_running("MultiseatService")
    if running and exe:
        step("Turning Splitseat off (signs seats out)")
        attempt("turning off", lambda: run([str(exe), "--deactivate"], check=False))
    stop_gui_processes()
    if exe:
        step("Forgetting seat passwords")
        attempt("forgetting passwords", lambda: run([str(exe), "--forget-passwords"], check=False))

    step("Service")
    if service_exists("MultiseatService"):
        if exe:
            attempt("service", lambda: run([str(exe), "--uninstall"], check=False))
        else:
            run(["sc.exe", "stop", "MultiseatService"], check=False)
            run(["sc.exe", "delete", "MultiseatService"], check=False)
        good("MultiseatService removed")

    step("Filters and seat network driver")
    run(["sc.exe", "stop", NET_SERVICE], check=False)
    for s in KERNEL_SERVICES:
        attempt(s, lambda s=s: remove_kernel_filter(s))

    step("Virtual keyboards/mice and seat display")
    vctl = next((p for p in (INSTALL_DIR / "MultiseatVInputCtl.exe", exe.parent / "MultiseatVInputCtl.exe" if exe else None) if p and p.exists()), None)
    if vctl:
        run([str(vctl), "destroy", "all"], check=False)
        run([str(vctl), "uninstall"], check=False)
    for oem, orig in driver_packages():
        run(["pnputil", "/delete-driver", oem, "/uninstall", "/force"], check=False)
        good(f"driver package {oem} ({orig}) removed")

    step("Seat session provider")
    need_ts = reg_exists(WINSTATION) or reg_exists(PROVIDER_KEY)
    if need_ts:
        attempt("stopping Remote Desktop Services", lambda: ps("Stop-Service TermService -Force"))
    if reg_exists(WINSTATION):
        reg_delete_key(WINSTATION)
        good("Splitseat listener removed")
    reg_delete_key(PROVIDER_KEY)
    reg_delete_key(CREDPROV_LIST)
    reg_delete_key(CREDPROV_KEY)

    # The journal in reverse: registry values, certificates, accounts, files, test signing.
    testsigning = None
    for i in range(len(entries) - 1, -1, -1):
        e = entries[i]
        kind = e.get("kind") if isinstance(e, dict) else None
        if not kind:
            info(f"journal entry {i} is unreadable; skipped (the sweep covers it)")
            continue
        try:
            if kind == "reg-value":
                restore_reg_value(e)
                good(f"restored {e['path']}\\{e['name']}")
            elif kind == "reg-key":
                reg_delete_key(e["path"])
            elif kind == "cert":
                if cert_in_store(e["store"], e["thumbprint"]):
                    run(["certutil", "-delstore", e["store"], e["thumbprint"]], check=False)
                    good(f"certificate removed from {e['store']}")
            elif kind == "file":
                Path(e["path"]).unlink(missing_ok=True)
            elif kind == "group-member":
                ps(f"Remove-LocalGroupMember -SID '{e['group']}' -Member '{e['name']}' -ErrorAction SilentlyContinue", check=False)
            elif kind == "account":
                if args.remove_seat_accounts:
                    ps(f"$u = Get-LocalUser -Name '{e['name']}' -ErrorAction SilentlyContinue; if ($u) {{ "
                       "Get-CimInstance Win32_UserProfile | Where-Object { $_.SID -eq $u.SID.Value } | Remove-CimInstance -ErrorAction SilentlyContinue; "
                       f"Remove-LocalUser -Name '{e['name']}' }}")
                    good(f"account {e['name']} and its profile deleted")
                else:
                    info(f"account {e['name']} kept")
            elif kind == "testsigning":
                testsigning = e
        except Exception as ex:  # noqa: BLE001
            need(f"could not undo journal entry {i} ({kind}): {ex}")
    if need_ts or not service_running("TermService"):
        attempt("starting Remote Desktop Services", lambda: ps("Start-Service TermService"))
        good("Remote Desktop Services restarted")

    step("Files")
    START_MENU_LINK.unlink(missing_ok=True)
    OLD_START_MENU_LINK.unlink(missing_ok=True)
    PAD_VIEW_LINK.unlink(missing_ok=True)
    if INSTALL_DIR.exists():
        shutil.rmtree(INSTALL_DIR, ignore_errors=True)
        if INSTALL_DIR.exists():
            info(f"{INSTALL_DIR} is partly in use; delete it after a restart")
        else:
            good(f"{INSTALL_DIR} removed")
    if testsigning and not args.keep_test_signing:
        run(["bcdedit", "/set", "testsigning", "off"], check=False)
        good("test signing turned off (after the next restart; you may turn Secure Boot back on then)")
    elif test_signing() or test_signing_next_boot():
        info("test signing stays on (setup did not turn it on, or --keep-test-signing)")
    if args.keep_data:
        shutil.rmtree(STATE_DIR, ignore_errors=True)
        info(f"{DATA_DIR} kept (config, logs)")
    elif DATA_DIR.exists():
        shutil.rmtree(DATA_DIR, ignore_errors=True)
        good(f"{DATA_DIR} removed")
    say()
    say("Splitseat is removed. Restart to finish (drivers that were loaded unload then).")
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="Install, update or remove Splitseat", formatter_class=argparse.RawDescriptionHelpFormatter,
                                 epilog=__doc__)
    ap.add_argument("command", nargs="?", default="check", choices=["check", "install", "status", "uninstall"])
    ap.add_argument("--yes", action="store_true", help="answer yes to every question")
    ap.add_argument("--no-build", action="store_true", help="install the existing build/package as it is")
    ap.add_argument("--package", help="install from this package folder (made by build.py)")
    ap.add_argument("--remove-seat-accounts", action="store_true", help="uninstall: also delete seat accounts setup created, with their files")
    ap.add_argument("--keep-test-signing", action="store_true", help="uninstall: leave test signing on")
    ap.add_argument("--keep-data", action="store_true", help=r"uninstall: keep %%ProgramData%%\Multiseat (config, logs)")
    ap.add_argument("--pause", action="store_true", help=argparse.SUPPRESS)  # the elevated window waits before closing
    args = ap.parse_args(argv)
    try:
        code = {"check": cmd_check, "install": cmd_install, "status": cmd_status, "uninstall": cmd_uninstall}[args.command](args)
    except SetupError as e:
        bad(str(e))
        code = 1
    except KeyboardInterrupt:
        code = 1
    if args.pause:
        input("\nPress Enter to close this window.")
    return code


if __name__ == "__main__":
    sys.exit(main())
