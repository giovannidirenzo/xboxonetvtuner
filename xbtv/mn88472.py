"""Panasonic MN88472 DVB-T/T2/C demodulator (from mn88472.c by Antti Palosaari).

Copyright (C) 2013 Antti Palosaari <crope@iki.fi> (driver Linux mn88472)
Modified in 2026 for the Windows port.

SPDX-License-Identifier: GPL-2.0-only
"""
import math

from .winusb import UsbError

BANK0, BANK1, BANK2 = 0x18, 0x1A, 0x1C
XTAL = 20500000
I2C_WR_MAX = 22
LOCK_STATE = {"T": 9, "T2": 13, "C": 8}

# system: (value of reg 0x03, b4, cd, d4, d6)
SYSTEMS = {
    "T": (0x02, 0x00, 0x1F, 0x0A, 0x48),
    "T2": (0x03, 0xF6, 0x01, 0x09, 0x46),
    "C": (0x04, 0x00, 0x17, 0x09, 0x48),
}
# bandwidth in MHz: (reg 0x04, registers 0x13..0x19)
BANDWIDTHS = {
    5: (0x03, bytes.fromhex("e5999a1ba91ba9")),
    6: (0x02, bytes.fromhex("bf5555156b156b")),
    7: (0x01, bytes.fromhex("a400000f2c0f2c")),
    8: (0x00, bytes.fromhex("8f800008ee08ee")),
}


class Mn88472:
    def __init__(self, bridge):
        self.br = bridge

    def rd(self, bank, reg):
        return self.br.i2c_read_reg(bank, reg)[0]

    def wr(self, bank, reg, *values):
        self.br.i2c_write(bank, [reg, *values])

    def probe(self):
        chip = self.rd(BANK2, 0xFF)
        if chip != 0x02:
            raise UsbError("MN88472 not recognised (id 0x%02x)" % chip)
        self.wr(BANK2, 0x05, 0x3E)  # sleep

    def init(self, firmware):
        for reg in (0x05, 0x0B, 0x0C):
            self.wr(BANK2, reg, 0x00)
        if self.rd(BANK0, 0xF5) & 0x01:  # firmware not running
            self.wr(BANK0, 0xF5, 0x03)
            step = I2C_WR_MAX - 1
            for i in range(0, len(firmware), step):
                self.wr(BANK0, 0xF6, *firmware[i:i + step])
            if self.rd(BANK0, 0xF8) & 0x10:
                raise UsbError("the demodulator firmware does not start")
            self.wr(BANK0, 0xF5, 0x00)
        self.wr(BANK2, 0x08, 0x00)  # parallel TS
        self.wr(BANK0, 0xD9, 0xE1)  # fixed TS clock

    def sleep(self):
        self.wr(BANK2, 0x0C, 0x30)
        self.wr(BANK2, 0x0B, 0x30)
        self.wr(BANK2, 0x05, 0x3E)

    def tune(self, system, bandwidth, if_hz, plp=0):
        dsys, b4, cd, d4, d6 = SYSTEMS[system]
        self.wr(BANK2, 0x00, 0x66)
        self.wr(BANK2, 0x01, 0x00)
        self.wr(BANK2, 0x02, 0x01)
        self.wr(BANK2, 0x03, dsys)
        bw_val, bw_regs = (0x00, b"") if system == "C" else BANDWIDTHS[bandwidth]
        self.wr(BANK2, 0x04, bw_val)
        ifw = (if_hz * 0x1000000 + XTAL // 2) // XTAL
        for i, v in enumerate(ifw.to_bytes(3, "big")):
            self.wr(BANK2, 0x10 + i, v)  # bank 2 has no sequential I/O
        for i, v in enumerate(bw_regs):
            self.wr(BANK2, 0x13 + i, v)
        self.wr(BANK0, 0xB4, b4)
        self.wr(BANK0, 0xCD, cd)
        self.wr(BANK0, 0xD4, d4)
        self.wr(BANK0, 0xD6, d6)
        if system == "T":
            self.wr(BANK0, 0x07, 0x26)
            self.wr(BANK0, 0x00, 0xBA)
            self.wr(BANK0, 0x01, 0x13)
        elif system == "T2":
            self.wr(BANK2, 0x2B, 0x13)
            self.wr(BANK2, 0x4F, 0x05)
            self.wr(BANK1, 0xF6, 0x05)
            self.wr(BANK2, 0x32, plp)
        self.wr(BANK2, 0xF8, 0x9F)  # FSM reset

    def state(self, system):
        """Lock progress (0..15)."""
        bank, reg = {"T": (BANK0, 0x7F), "T2": (BANK2, 0x92), "C": (BANK1, 0x84)}[system]
        return self.rd(bank, reg) & 0x0F

    def locked(self, system):
        return self.state(system) >= LOCK_STATE[system]

    def signal(self):
        """Relative strength 0..100 %."""
        a, b = self.rd(BANK2, 0x8E), self.rd(BANK2, 0x8F)
        return min(100, (a << 8 | b | a >> 2) * 100 // 0xFFFF)

    def cnr(self, system):
        """Signal to noise ratio in dB (None if not available)."""
        if system == "T":
            v = int.from_bytes(self.br.i2c_read_reg(BANK0, 0x9C, 2), "big")
            return 10 * math.log10(65536 / v) + 2 if v else None
        if system == "T2":
            a, b, c = (self.rd(BANK2, 0xBC + i) for i in range(3))
            v = b << 8 | c
            if not v:
                return None
            if (a >> 2) & 1:  # MISO
                return 10 * math.log10(16384 / v) - 6
            return 10 * math.log10(65536 / v) + 2
        d = self.br.i2c_read_reg(BANK1, 0xA1, 4)
        s, n = d[0] << 8 | d[1], d[2] << 8 | d[3]
        return 10 * math.log10(8 * s / n) if s and n else None
