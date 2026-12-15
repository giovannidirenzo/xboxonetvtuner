"""DiBcom DiB0700 USB bridge (from dib0700_core.c).

Copyright (C) 2005-2006 DiBcom, SA; Patrick Boettcher (driver Linux dib0700)
Modified in 2026 for the Windows port.

SPDX-License-Identifier: GPL-2.0-only
"""
import time

from .winusb import UsbError

REQ_SET_USB_XFER_LEN = 0x00
REQ_JUMPRAM = 0x08
REQ_SET_GPIO = 0x0C
REQ_ENABLE_VIDEO = 0x0F
REQ_NEW_I2C_READ = 0x12
REQ_NEW_I2C_WRITE = 0x13
REQ_GET_VERSION = 0x15

VENDOR_OUT, VENDOR_IN = 0x40, 0xC0

# GPIO numbers (enum dib07x0_gpios)
GPIO6, GPIO10 = 8, 15

TS_PACKETS_PER_XFER = 21


class Dib0700:
    def __init__(self, usb):
        self.usb = usb
        self.fw_version = 0

    def get_version(self):
        try:
            b = self.usb.control(VENDOR_IN, REQ_GET_VERSION, 0, 0, 16)
        except UsbError:
            return None  # "cold": firmware not loaded yet
        return int.from_bytes(b[8:12], "big") if len(b) == 16 else None

    def boot(self, firmware):
        """Load the firmware if needed. Returns True if it did."""
        version = self.get_version()
        loaded = False
        if version is None:
            self._download(firmware)
            version = self.get_version()
            if version is None:
                raise UsbError("the bridge firmware does not answer after loading")
            loaded = True
        if version < 0x10200:
            raise UsbError("bridge firmware too old: 0x%x" % version)
        self.fw_version = version
        return loaded

    def _download(self, fw):
        pos = 0
        while pos < len(fw):
            length = fw[pos]
            if pos + length + 4 >= len(fw):
                raise UsbError("corrupted bridge firmware file")
            addr_lo, addr_hi, rtype = fw[pos + 1], fw[pos + 2], fw[pos + 3]
            body = fw[pos + 4:pos + 5 + length]  # data + checksum
            self.usb.bulk_write(0x01, bytes([length, addr_hi, addr_lo, rtype]) + body)
            pos += length + 5
        self.usb.bulk_write(0x01, bytes([REQ_JUMPRAM, 0, 0, 0, 0x70, 0, 0, 0]))
        time.sleep(0.5)

    def _ctrl_wr(self, data):
        self.usb.control(VENDOR_OUT, data[0], 0, 0, bytes(data))

    def set_gpio(self, gpio, value):
        self._ctrl_wr([REQ_SET_GPIO, gpio, 0x80 | ((value & 1) << 6)])

    # --- I2C ("new" API of firmware 1.20) ---------------------------------
    def i2c_write(self, addr, data, stop=True):
        flags = 0x80 | (0x40 if stop else 0) | len(data)
        self._ctrl_wr([REQ_NEW_I2C_WRITE, addr << 1, flags, 0x10] + list(data))

    def i2c_read_reg(self, addr, reg, length=1):
        self.i2c_write(addr, [reg], stop=False)
        value = (0xC0 | length) << 8 | (addr << 1)
        data = self.usb.control(VENDOR_IN, REQ_NEW_I2C_READ, value, 0x10, length)
        if len(data) != length:
            raise UsbError("short I2C read (address 0x%02x, register 0x%02x)" % (addr, reg))
        return data

    # --- streaming ---------------------------------------------------------
    def streaming(self, on):
        if on and self.fw_version >= 0x10201:
            n = TS_PACKETS_PER_XFER
            self._ctrl_wr([REQ_SET_USB_XFER_LEN, n >> 8, n & 0xFF])
        # disable_streaming_master_mode = 1, channel 0
        self._ctrl_wr([REQ_ENABLE_VIDEO, int(on) << 4, int(on), 0])
