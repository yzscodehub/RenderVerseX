"""Read-only x64 Windows DXGI / D3DKMT diagnostic. Never changes driver state."""
import argparse
import ctypes as ct
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import stat
import sys
import uuid

U32 = ct.c_uint32
PTR = ct.c_void_p
NOT_FOUND = 0x887A0002
SOFTWARE = 2
DXGI_FACTORY1 = "770aae78-f26f-4dba-a829-253c83d1b387"
D3D12_DEVICE = "189819f1-1db6-4b57-be54-1821339b85f7"


class Luid(ct.Structure):
    _fields_ = [("low", U32), ("high", ct.c_int32)]


class Desc(ct.Structure):
    _fields_ = [("description", ct.c_wchar*128), ("vendor", U32), ("device", U32),
                ("subsystem", U32), ("revision", U32), ("vram", ct.c_size_t),
                ("system", ct.c_size_t), ("shared", ct.c_size_t), ("luid", Luid), ("flags", U32)]


class Adapter(ct.Structure):
    _fields_ = [("luid", Luid), ("handle", U32)]


class Query(ct.Structure):
    _fields_ = [("handle", U32), ("kind", U32), ("data", PTR), ("size", U32)]


class Driver(ct.Structure):
    _fields_ = [("version", U32), ("path", ct.c_wchar*260)]


def hresult(value):
    return f"0x{value & 0xffffffff:08X}"


def guid(value):
    return ct.create_string_buffer(uuid.UUID(value).bytes_le)


def method(pointer, slot, *args):
    table = ct.cast(pointer, ct.POINTER(ct.POINTER(PTR))).contents
    return ct.WINFUNCTYPE(U32, PTR, *args)(table[slot])


def release(pointer):
    if pointer:
        method(pointer, 2)(pointer)


def path_status(name):
    path = Path(name)
    if not path.is_absolute():
        return {}
    try:
        return {"exists": stat.S_ISREG(path.stat().st_mode)}
    except FileNotFoundError:
        return {"exists": False}
    except OSError as error:
        return {"pathError": str(error)}


def configured_drivers():
    import winreg
    root = r"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}"
    rows = []
    with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, root) as display:
        for index in range(winreg.QueryInfoKey(display)[0]):
            name = winreg.EnumKey(display, index)
            if not name.isdecimal():
                continue
            try:
                with winreg.OpenKey(display, name) as adapter:
                    match = winreg.QueryValueEx(adapter, "MatchingDeviceId")[0]
                    version = winreg.QueryValueEx(adapter, "DriverVersion")[0]
                    values = winreg.QueryValueEx(adapter, "UserModeDriverName")[0]
            except OSError:
                continue
            # REG_MULTI_SZ slots correspond to D3D versions. Other value
            # types supply no evidence about the DX12 user-mode component.
            if (isinstance(match, str) and isinstance(version, str) and isinstance(values, list)
                    and len(values) >= 4 and isinstance(values[3], str) and values[3].strip()):
                path = Path(os.path.expandvars(values[3]))
                rows.append(dict(match=match.lower(), version=version, path=str(path), **path_status(path)))
    return rows


def live_driver(gdi, luid):
    # SDK d3dkmthk.h: KMTQAITYPE_UMDRIVERNAME = 1, KMTUMDVERSION_DX12 = 3.
    device = Adapter(luid, 0)
    status = gdi.D3DKMTOpenAdapterFromLuid(ct.byref(device))
    if status:
        return dict(openStatus=hresult(status))
    try:
        info = Driver(3)
        query = Query(device.handle, 1, ct.addressof(info), ct.sizeof(info))
        status = gdi.D3DKMTQueryAdapterInfo(ct.byref(query))
        result = dict(queryStatus=hresult(status))
        if status == 0:
            result["path"] = info.path
            # A bare DLL name or a componentized token is not a missing file.
            result.update(path_status(info.path))
        return result
    finally:
        gdi.D3DKMTCloseAdapter(ct.byref(U32(device.handle)))


def classify(record):
    if record["software"]:
        return "software"
    if record["deviceCreated"]:
        return "hardware-ready"
    live = record["live"]
    if live.get("exists") is False:
        if any(x.get("exists") and x["path"].casefold() != live["path"].casefold() for x in record["configured"]):
            return "live-umd-missing-with-other-configured-path"
        return "live-umd-missing"
    return "device-unavailable"


def adapters(configured):
    if sys.platform != "win32" or ct.sizeof(PTR) != 8:
        raise RuntimeError("Use 64-bit Python on Windows")
    if (ct.sizeof(Desc), ct.sizeof(Driver), ct.sizeof(Query), ct.sizeof(Adapter)) != (312, 524, 24, 12):
        raise RuntimeError("Unexpected Windows SDK structure sizes")
    dxgi, d3d, gdi = [ct.WinDLL(lib, winmode=0x800) for lib in ("dxgi.dll", "d3d12.dll", "gdi32.dll")]
    factory = PTR()
    status = dxgi.CreateDXGIFactory1(guid(DXGI_FACTORY1), ct.byref(factory))
    if status or not factory:
        raise RuntimeError("CreateDXGIFactory1 failed "+hresult(status))
    result = []
    try:
        enum = method(factory, 12, U32, PTR)
        for ordinal in range(128):
            item, device = PTR(), PTR()
            hr = enum(factory, ordinal, ct.byref(item))
            if hr == NOT_FOUND:
                return result
            if hr or not item:
                raise RuntimeError(f"EnumAdapters1 failed on {ordinal} with {hresult(hr)}")
            try:
                desc = Desc()
                hr = method(item, 10, PTR)(item, ct.byref(desc))
                if hr:
                    raise RuntimeError("GetDesc1 failed "+hresult(hr))
                software = bool(desc.flags & SOFTWARE)
                pci = f"pci\\ven_{desc.vendor:04x}&dev_{desc.device:04x}"
                live = live_driver(gdi, desc.luid) if not software else {}
                status = d3d.D3D12CreateDevice(item, 0xC000, guid(D3D12_DEVICE), ct.byref(device))
                record = dict(index=ordinal, name=desc.description, pci=pci, software=software,
                              luid=f"{desc.luid.high & 0xffffffff:08x}:{desc.luid.low:08x}",
                              deviceCreated=status == 0 and bool(device), dx12FL120=hresult(status),
                              live=live, configured=[r for r in configured if r["match"].startswith(pci)])
                record["result"] = classify(record)
                result.append(record)
            finally:
                release(device)
                release(item)
        raise RuntimeError("Adapter enumeration did not terminate")
    finally:
        release(factory)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--require-hardware", action="store_true")
    args = parser.parse_args()
    registry_error = None
    try:
        configured = configured_drivers()
    except OSError as error:
        configured = []
        registry_error = str(error)
    rows = adapters(configured)
    ready = any(row["result"] == "hardware-ready" for row in rows)
    report = dict(schema="RVX.WindowsD3DProbe.v1", capturedAt=datetime.now(timezone.utc).isoformat(),
                  hardwareReady=ready, adapters=rows, registryError=registry_error,
                  configuredMatch="PCI vendor and device only, not LUID or proof of loadability")
    text = json.dumps(report, ensure_ascii=False, indent=2)
    if args.output:
        with args.output.open("x", encoding="utf-8") as stream:
            stream.write(text+"\n")
    print(text)
    return 2 if args.require_hardware and not ready else 0


if __name__ == "__main__":
    raise SystemExit(main())
