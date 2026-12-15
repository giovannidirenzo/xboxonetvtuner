"""USB access through WinUSB (winusb.sys), ctypes only, no dependencies.

SPDX-License-Identifier: GPL-2.0-only
"""
import ctypes as C
import queue
import threading
import winreg
from ctypes import wintypes as W

VID, PID = 0x045E, 0x02D5
HWID = "VID_%04X&PID_%04X" % (VID, PID)


class UsbError(OSError):
    pass


class GUID(C.Structure):
    _fields_ = [("d1", W.DWORD), ("d2", W.WORD), ("d3", W.WORD), ("d4", C.c_ubyte * 8)]


class IfaceData(C.Structure):
    _fields_ = [("cbSize", W.DWORD), ("guid", GUID), ("flags", W.DWORD), ("res", C.c_void_p)]


class SetupPacket(C.Structure):
    _pack_ = 1
    _fields_ = [("type", C.c_ubyte), ("request", C.c_ubyte),
                ("value", W.USHORT), ("index", W.USHORT), ("length", W.USHORT)]


class Overlapped(C.Structure):
    _fields_ = [("Internal", C.c_void_p), ("InternalHigh", C.c_void_p),
                ("Offset", W.DWORD), ("OffsetHigh", W.DWORD), ("hEvent", W.HANDLE)]


k32 = C.WinDLL("kernel32", use_last_error=True)
winusb = C.WinDLL("winusb", use_last_error=True)
setupapi = C.WinDLL("setupapi", use_last_error=True)
ole32 = C.WinDLL("ole32")


def _proto(fn, res, *args):
    fn.restype, fn.argtypes = res, args


PULONG = C.POINTER(W.ULONG)
_proto(k32.CreateFileW, W.HANDLE, W.LPCWSTR, W.DWORD, W.DWORD, C.c_void_p, W.DWORD, W.DWORD, W.HANDLE)
_proto(k32.CreateEventW, W.HANDLE, C.c_void_p, W.BOOL, W.BOOL, W.LPCWSTR)
_proto(k32.ResetEvent, W.BOOL, W.HANDLE)
_proto(k32.CloseHandle, W.BOOL, W.HANDLE)
_proto(k32.WaitForSingleObject, W.DWORD, W.HANDLE, W.DWORD)
_proto(winusb.WinUsb_Initialize, W.BOOL, W.HANDLE, C.POINTER(C.c_void_p))
_proto(winusb.WinUsb_Free, W.BOOL, C.c_void_p)
_proto(winusb.WinUsb_ControlTransfer, W.BOOL, C.c_void_p, SetupPacket, C.c_void_p, W.ULONG, PULONG, C.c_void_p)
_proto(winusb.WinUsb_SetPipePolicy, W.BOOL, C.c_void_p, C.c_ubyte, W.ULONG, W.ULONG, C.c_void_p)
_proto(winusb.WinUsb_ReadPipe, W.BOOL, C.c_void_p, C.c_ubyte, C.c_void_p, W.ULONG, PULONG, C.c_void_p)
_proto(winusb.WinUsb_WritePipe, W.BOOL, C.c_void_p, C.c_ubyte, C.c_void_p, W.ULONG, PULONG, C.c_void_p)
_proto(winusb.WinUsb_GetOverlappedResult, W.BOOL, C.c_void_p, C.c_void_p, PULONG, W.BOOL)
_proto(winusb.WinUsb_AbortPipe, W.BOOL, C.c_void_p, C.c_ubyte)
_proto(winusb.WinUsb_ResetPipe, W.BOOL, C.c_void_p, C.c_ubyte)
_proto(setupapi.SetupDiGetClassDevsW, W.HANDLE, C.POINTER(GUID), W.LPCWSTR, W.HWND, W.DWORD)
_proto(setupapi.SetupDiEnumDeviceInterfaces, W.BOOL, W.HANDLE, C.c_void_p, C.POINTER(GUID), W.DWORD, C.POINTER(IfaceData))
_proto(setupapi.SetupDiGetDeviceInterfaceDetailW, W.BOOL, W.HANDLE, C.POINTER(IfaceData), C.c_void_p, W.DWORD, PULONG, C.c_void_p)
_proto(setupapi.SetupDiDestroyDeviceInfoList, W.BOOL, W.HANDLE)

NO_DRIVER = """The tuner has no WinUSB driver assigned (or is not plugged in).
See README.md, section "Python program" (Zadig -> WinUSB)."""


def _interface_guids(hwid=HWID):
    """Interface GUIDs registered for the device (Zadig writes them)."""
    base = r"SYSTEM\CurrentControlSet\Enum\USB" + "\\" + hwid
    found = []
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, base) as k:
            for i in range(winreg.QueryInfoKey(k)[0]):
                sub = winreg.EnumKey(k, i) + r"\Device Parameters"
                for name in ("DeviceInterfaceGUIDs", "DeviceInterfaceGUID"):
                    try:
                        with winreg.OpenKey(k, sub) as p:
                            v = winreg.QueryValueEx(p, name)[0]
                        found += v if isinstance(v, list) else [v]
                    except OSError:
                        pass
    except OSError:
        pass
    return [g for g in dict.fromkeys(found) if g]


def _device_paths(guid_text):
    guid = GUID()
    if ole32.CLSIDFromString(guid_text, C.byref(guid)):
        return
    h = setupapi.SetupDiGetClassDevsW(C.byref(guid), None, None, 0x12)  # PRESENT|DEVICEINTERFACE
    if h == W.HANDLE(-1).value:
        return
    try:
        i = 0
        while True:
            data = IfaceData()
            data.cbSize = C.sizeof(data)
            if not setupapi.SetupDiEnumDeviceInterfaces(h, None, C.byref(guid), i, C.byref(data)):
                return
            i += 1
            need = W.ULONG()
            setupapi.SetupDiGetDeviceInterfaceDetailW(h, C.byref(data), None, 0, C.byref(need), None)
            buf = C.create_string_buffer(need.value)
            C.cast(buf, PULONG)[0] = 8 if C.sizeof(C.c_void_p) == 8 else 6
            if setupapi.SetupDiGetDeviceInterfaceDetailW(h, C.byref(data), buf, need, None, None):
                yield C.wstring_at(C.addressof(buf) + 4)
    finally:
        setupapi.SetupDiDestroyDeviceInfoList(h)


class WinUsbDevice:
    TS_EP = 0x82

    def __init__(self, hwid=HWID):
        path = next((p for g in _interface_guids(hwid)
                     for p in _device_paths(g) if hwid.lower() in p.lower()), None)
        if not path:
            raise UsbError(NO_DRIVER)
        self.file = k32.CreateFileW(path, 0xC0000000, 3, None, 3, 0x40000080, None)  # OVERLAPPED
        if self.file == W.HANDLE(-1).value:
            raise UsbError("Cannot open the device (already in use?): error %d" % C.get_last_error())
        self.h = C.c_void_p()
        if not winusb.WinUsb_Initialize(self.file, C.byref(self.h)):
            err = C.get_last_error()
            k32.CloseHandle(self.file)
            raise UsbError("WinUsb_Initialize failed: error %d" % err)
        for ep in (0x00, 0x01):
            self._policy(ep, 3, 2000)  # PIPE_TRANSFER_TIMEOUT ms

    def _policy(self, ep, policy, value):
        v = W.ULONG(value)
        winusb.WinUsb_SetPipePolicy(self.h, ep, policy, 4, C.byref(v))

    def close(self):
        if self.h:
            winusb.WinUsb_Free(self.h)
            k32.CloseHandle(self.file)
            self.h = None

    def _overlapped(self, start):
        """Run a synchronous transfer on an overlapped handle."""
        ov = Overlapped()
        ov.hEvent = k32.CreateEventW(None, True, False, None)
        try:
            n = W.ULONG()
            if not start(C.byref(ov)) and C.get_last_error() != 997:  # IO_PENDING
                raise UsbError("USB transfer failed: error %d" % C.get_last_error())
            if not winusb.WinUsb_GetOverlappedResult(self.h, C.byref(ov), C.byref(n), True):
                raise UsbError("USB transfer failed: error %d" % C.get_last_error())
            return n.value
        finally:
            k32.CloseHandle(ov.hEvent)

    def control(self, request_type, request, value, index, data_or_length):
        """IN: pass the length and get bytes. OUT: pass the bytes."""
        is_in = bool(request_type & 0x80)
        length = data_or_length if is_in else len(data_or_length)
        buf = (C.c_ubyte * max(length, 1))()
        if not is_in:
            C.memmove(buf, bytes(data_or_length), length)
        pkt = SetupPacket(request_type, request, value, index, length)
        n = self._overlapped(lambda ov: winusb.WinUsb_ControlTransfer(
            self.h, pkt, buf, length, None, ov))
        return bytes(buf[:n]) if is_in else n

    def bulk_write(self, ep, data):
        buf = C.create_string_buffer(bytes(data), len(data))
        n = self._overlapped(lambda ov: winusb.WinUsb_WritePipe(self.h, ep, buf, len(data), None, ov))
        if n != len(data):
            raise UsbError("incomplete bulk write (%d/%d)" % (n, len(data)))

    def stream(self):
        return BulkStream(self, self.TS_EP)


class BulkStream:
    """Keeps many bulk reads queued; a thread collects them."""
    SIZE, COUNT = 4096, 128

    def __init__(self, dev, ep):
        self.dev, self.ep = dev, ep
        self.q = queue.Queue(maxsize=8192)
        self.dropped = 0
        self.error = None
        self.stop_flag = False
        winusb.WinUsb_ResetPipe(dev.h, ep)
        dev._policy(ep, 3, 0)
        dev._policy(ep, 7, 1)  # RAW_IO
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _submit(self, slot):
        buf, ov = slot
        k32.ResetEvent(ov.hEvent)
        if not winusb.WinUsb_ReadPipe(self.dev.h, self.ep, buf, self.SIZE, None, C.byref(ov)):
            if C.get_last_error() != 997:
                raise UsbError("bulk read failed: error %d" % C.get_last_error())

    def _run(self):
        slots = []
        try:
            for _ in range(self.COUNT):
                ov = Overlapped()
                ov.hEvent = k32.CreateEventW(None, True, False, None)
                slot = (C.create_string_buffer(self.SIZE), ov)
                slots.append(slot)
                self._submit(slot)
            i = 0
            while not self.stop_flag:
                buf, ov = slots[i]
                if k32.WaitForSingleObject(ov.hEvent, 100):
                    continue
                n = W.ULONG()
                if not winusb.WinUsb_GetOverlappedResult(self.dev.h, C.byref(ov), C.byref(n), False):
                    raise UsbError("bulk read failed: error %d" % C.get_last_error())
                if n.value:
                    try:
                        self.q.put_nowait(C.string_at(buf, n.value))
                    except queue.Full:
                        self.dropped += 1
                self._submit(slots[i])
                i = (i + 1) % self.COUNT
        except UsbError as e:
            self.error = e
        finally:
            winusb.WinUsb_AbortPipe(self.dev.h, self.ep)
            for buf, ov in slots:
                n = W.ULONG()
                winusb.WinUsb_GetOverlappedResult(self.dev.h, C.byref(ov), C.byref(n), True)
                k32.CloseHandle(ov.hEvent)

    def read(self, timeout=1.0):
        if self.error:
            raise self.error
        try:
            return self.q.get(timeout=timeout)
        except queue.Empty:
            return b""

    def close(self):
        self.stop_flag = True
        self.thread.join(3)
