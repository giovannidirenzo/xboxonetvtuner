"""The whole tuner: bridge + demodulator + tuner.

Start up sequence from the Linux dib0700 driver (xbox_one_attach), modified in 2026.

SPDX-License-Identifier: GPL-2.0-only
"""
import os
import time

from .dib0700 import GPIO6, GPIO10, Dib0700
from .mn88472 import LOCK_STATE, Mn88472
from .tda18250 import Tda18250

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# timings measured on hardware: DVB-T always locks within 0.5 s
LOCK_TIMEOUT = {"T": 1.0, "T2": 3.5, "C": 1.5}
T2_GIVE_UP_AFTER = 0.6
T2_SIGNAL_STATE = 5


def _firmware(name):
    for folder in (ROOT, os.path.join(ROOT, "Firmw_XbTuner")):
        path = os.path.join(folder, name)
        if os.path.exists(path):
            with open(path, "rb") as f:
                return f.read()
    raise FileNotFoundError("missing firmware: " + name)


class XboxTuner:
    def __init__(self, usb=None, log=lambda msg: None):
        if usb is None:
            from .winusb import WinUsbDevice
            usb = WinUsbDevice()
        self.usb, self.log = usb, log
        self.bridge = Dib0700(usb)
        self.demod = Mn88472(self.bridge)
        self.tuner = Tda18250(self.bridge)
        self.stream = None
        try:
            self._open()
        except BaseException:
            usb.close()
            raise

    def _gpio(self, gpio, value):
        self.bridge.set_gpio(gpio, value)
        time.sleep(0.03)

    def _open(self):
        if self.bridge.boot(_firmware("dvb-usb-dib0700-1.20.fw")):
            self.log("bridge firmware loaded")
        self.log("DiB0700 bridge, firmware 0x%x" % self.bridge.fw_version)
        self.bridge.streaming(False)
        self._gpio(GPIO6, 0)   # front end power
        self._gpio(GPIO6, 1)
        for v in (1, 0, 1):    # demodulator reset
            self._gpio(GPIO10, v)
        self.demod.probe()
        self.log("MN88472 demodulator found")
        self.tuner.probe()
        self.log("TDA18250 tuner found")
        self.demod.init(_firmware("dvb-demod-mn88472-02.fw"))
        self.tuner.init()
        self.log("initialisation complete")

    def tune(self, freq, bandwidth=8, system="T", plp=0, timeout=None):
        """freq in Hz. Returns True if the demodulator locks."""
        self.stop_stream()
        if_hz = self.tuner.tune(system, freq, bandwidth)
        self.demod.tune(system, bandwidth, if_hz, plp)
        start = time.monotonic()
        while time.monotonic() - start < (timeout or LOCK_TIMEOUT[system]):
            time.sleep(0.1)
            state = self.demod.state(system)
            if state >= LOCK_STATE[system]:
                return True
            # DVB-T2: on an empty frequency the state stays at 3, with a signal it
            # has already risen after 0.2 s: no point waiting the whole time
            if system == "T2" and state < T2_SIGNAL_STATE and time.monotonic() - start >= T2_GIVE_UP_AFTER:
                break
        return False

    def start_stream(self):
        self.stop_stream()
        self.stream = self.usb.stream()  # reads first, then start
        self.bridge.streaming(True)
        return self.stream

    def stop_stream(self):
        if self.stream:
            self.bridge.streaming(False)
            self.stream.close()
            self.stream = None

    def close(self):
        try:
            self.stop_stream()
            self.tuner.sleep()
            self.demod.sleep()
        except OSError:
            pass  # device unplugged
        finally:
            self.usb.close()
