"""NXP TDA18250B tuner (from tda18250.c by Olli Salonen).

Copyright (C) 2017 Olli Salonen <olli.salonen@iki.fi> (driver Linux tda18250)
Modified in 2026 for the Windows port.

SPDX-License-Identifier: GPL-2.0-only
"""
import time

from .winusb import UsbError

ADDR = 0x60
# Xbox One configuration (dib0700_devices.c, xbox_one_attach)
IF_KHZ = {("T", 6): 3950, ("T", 7): 4450, ("T", 8): 4950, ("C", 6): 4950, ("C", 8): 4950}
XTAL_REGS_27MHZ = (0x69, 0x78, 0x8D, 0x80, 0x1B)  # registers 0x4d..0x51

IRQ_CAL, IRQ_HW_INIT, IRQ_TUNE = 0x81, 0x82, 0x88

INIT_REGS = (
    (0x0C, 0xC7), (0x0D, 0x5D), (0x0E, 0x40), (0x0F, 0x0E), (0x10, 0x47), (0x11, 0x4E),
    (0x12, 0x26), (0x13, 0x60), (0x18, 0x37), (0x19, 0x09), (0x1A, 0x00), (0x1E, 0x29),
    (0x1F, 0x06), (0x20, 0xC6), (0x21, 0x00), (0x2C, 0x75), (0x2D, 0x06), (0x2E, 0x07),
    (0x30, 0x0E), (0x31, 0x00), (0x39, 0x00), (0x3B, 0x55), (0x3C, 0xA7), (0x3F, 0x85),
    (0x40, 0x87), (0x41, 0xC0), (0x43, 0x40), (0x44, 0xC0), (0x46, 0x0C), (0x47, 0x64),
    (0x4B, 0x30), (0x59, 0x05), (0x5B, 0x07), (0x5C, 0x00),
)

DS_REG = (0x22, 0x23, 0x24, 0x21, 0x0D, 0x0C, 0x0F, 0x14, 0x0E, 0x12, 0x58, 0x59, 0x1A, 0x19, 0x1E, 0x30)
DS_MASK = (0x77, 0xFF, 0xFF, 0x87, 0xF0, 0x78, 0x07, 0xE0, 0x60, 0x0F, 0x60, 0x0F, 0x33, 0x30, 0x80, 0x06)
DS_VAL = {
    ("T", 6): (0x51, 0x03, 0x83, 0x82, 0x40, 0x48, 0x01, 0xE0, 0x60, 0x0F, 0x60, 0x05, 0x03, 0x10, 0x00, 0x04),
    ("T", 7): (0x52, 0x03, 0x85, 0x82, 0x40, 0x48, 0x01, 0xE0, 0x60, 0x0F, 0x60, 0x05, 0x03, 0x10, 0x00, 0x04),
    ("T", 8): (0x53, 0x03, 0x87, 0x82, 0x40, 0x48, 0x06, 0xE0, 0x60, 0x07, 0x60, 0x05, 0x03, 0x10, 0x00, 0x04),
    ("C", 6): (0x32, 0x05, 0x86, 0x82, 0x50, 0x00, 0x06, 0x60, 0x40, 0x0E, 0x60, 0x05, 0x33, 0x10, 0x00, 0x04),
    ("C", 8): (0x53, 0x03, 0x88, 0x82, 0x50, 0x00, 0x06, 0x60, 0x40, 0x0E, 0x60, 0x05, 0x33, 0x10, 0x00, 0x04),
}


def _volatile(reg):
    return 0x05 <= reg <= 0x0B or reg in (0x21, 0x2A, 0x2B) or 0x2F <= reg <= 0x31


class Tda18250:
    def __init__(self, bridge):
        self.br = bridge
        self.cache = {}
        self.warm = False
        self.if_khz = 0

    def rd(self, reg):
        if reg in self.cache:
            return self.cache[reg]
        v = self.br.i2c_read_reg(ADDR, reg)[0]
        if not _volatile(reg):
            self.cache[reg] = v
        return v

    def wr(self, reg, *values):
        self.br.i2c_write(ADDR, [reg, *values])
        for r, v in enumerate(values, reg):
            if not _volatile(r):
                self.cache[r] = v

    def bits(self, reg, mask, value):
        self.wr(reg, (self.rd(reg) & ~mask | value & mask) & 0xFF)

    def probe(self):
        ident = self.br.i2c_read_reg(ADDR, 0x00, 3)
        if ident[0] not in (0xC7, 0x47) or ident[1] != 0x4A or ident[2] not in (0x20, 0x21):
            raise UsbError("TDA18250 not recognised (id %s)" % ident.hex())
        self.standby()

    def standby(self):
        # loopthrough = true
        self.bits(0x25, 0xC0, 0x80)
        self.bits(0x06, 0x07, 0x02)
        self.bits(0x10, 0x80, 0x00)

    def sleep(self):
        self.bits(0x0C, 0x80, 0x00)
        self.if_khz = 0
        self.standby()

    def _wait_irq(self, irq):
        deadline = time.monotonic() + 0.5
        while True:
            if self.rd(0x08) & irq == irq:
                return
            if time.monotonic() > deadline:
                raise UsbError("TDA18250: timeout waiting for IRQ 0x%02x" % irq)
            time.sleep(0.01)

    def _go(self, cmd, irq):
        self.wr(0x2A, cmd)
        self.wr(0x2B, 0x01)
        self._wait_irq(irq)

    def init(self):
        self.bits(0x06, 0x07, 0x00)  # normal power
        self.bits(0x25, 0xC0, 0xC0)
        time.sleep(0.02)
        if not self.warm:
            for reg, v in INIT_REGS:
                self.wr(reg, v)
            self.wr(0x4D, *XTAL_REGS_27MHZ)
            self.bits(0x10, 0x80, 0x00)
            self.wr(0x0A, IRQ_HW_INIT)
            self._go(0x70, IRQ_HW_INIT)  # hardware init
            self._go(0x02, IRQ_CAL)      # calibration
            self.warm = True
        self.bits(0x0C, 0x80, 0x00)  # turns the LNA on

    def _set_agc(self, system, freq, bw):
        terr = system in ("T", "T2")
        self.bits(0x1F, 0x87, 0x06)
        self.wr(0x5A, 0x80 if freq < 100e6 and system == "C" and bw == 6 else 0x00)
        # AGC1
        if terr:
            agc1 = 4
        elif bw == 6:
            agc1 = 6 if freq < 800e6 else 4
        else:
            agc1 = 2 if freq < 100e6 else 3
        self.bits(0x0C, 0x07, agc1)
        # AGC2
        if terr:
            a, b = (20, 22) if freq < 320e6 else (16, 18)
        elif bw == 6:
            a, b = (18, 22) if freq < 600e6 else (16, 20) if freq < 800e6 else (14, 16)
        else:
            a, b = (16, 18) if freq < 320e6 else (18, 20)
        self.bits(0x58, 0x1F, b + 8)
        self.bits(0x13, 0x1F, a)
        self.bits(0x14, 0x1F, b)
        self.bits(0x16, 0xF8, 98 if terr else 90)
        self.bits(0x12, 0x60, 0x40 if freq > 800e6 else 0x20)
        # AGC3
        a, b = ((5, 10) if freq < 320e6 else (7, 12)) if terr else (7, 12)
        self.wr(0x17, a << 4 | b)
        # S2D
        if terr:
            s2d = 0x04 if bw == 8 or freq < 320e6 else 0x02
        elif bw == 6:
            s2d = 0x04 if 172.544e6 < freq < 320e6 else 0x02
        else:
            s2d = 0x02 if 320e6 < freq < 600e6 else 0x04
        self.bits(0x20, 0x06, s2d)
        self.bits(0x16, 0x03, 0 if terr or freq < 600e6 else 3)
        self.bits(0x0F, 0x3F, 0x0C if not terr or bw == 8 else 0x09)

    def _pll_calc(self, freq):
        md = self.rd(0x34)
        exp = (md & 0x70) >> 4
        if exp == 0 or exp > 5:
            exp = 1
        fvco = (1 << (exp - 1)) * (md & 0x0F) * (freq // 1000 + self.if_khz)
        if fvco < 6643000:
            return 2, 0, 0x05
        if fvco < 6811000:
            return 2, 0, 0x06
        return 3, 1, 0x02

    def tune(self, system, freq, bw):
        """Tune and return the intermediate frequency in Hz."""
        if system == "C":
            key = ("C", 6 if bw <= 6 else 8)
        else:
            key = ("T", max(6, bw))
        for reg, mask, v in zip(DS_REG, DS_MASK, DS_VAL[key]):
            self.bits(reg, mask, v)
        if_khz = IF_KHZ[key]
        if self.if_khz != if_khz:
            self.wr(0x26, (if_khz + 25) // 50)
            self.if_khz = if_khz
        self._set_agc(system, freq, bw)
        self.bits(0x1A, 0x03, 0x01)
        self.bits(0x14, 0x40, 0x00)
        self.wr(0x27, *(freq // 1000).to_bytes(3, "big"))
        self.wr(0x0A, IRQ_TUNE)
        self._go(0x01, IRQ_TUNE)
        rdiv, ndiv, icp = self._pll_calc(freq)
        self.bits(0x4F, 0xE0, (rdiv << 6 | ndiv << 5) & 0xFF)
        self.wr(0x0A, IRQ_TUNE)
        self.bits(0x46, 0x07, 0x00)
        self.bits(0x39, 0x03, 0x00)
        self._go(0x01, IRQ_TUNE)
        time.sleep(0.02)
        self.bits(0x2B, 0x04, 0x04)
        time.sleep(0.02)
        self.bits(0x1A, 0x03, 0x03)
        self.bits(0x14, 0x40, 0x40)
        self.bits(0x46, 0x07, icp)
        return if_khz * 1000
