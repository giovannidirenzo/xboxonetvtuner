# BDA driver

AVStream/BDA kernel driver for the Xbox One TV tuner (`045e:02d5`), x64, Windows 10.
It is experimental. A bug in a kernel driver can cause a blue screen, and that did happen
during development, so save your work before trying it. If you only want to watch TV,
use the Python program in the project root. A prebuilt package is on the Releases page.

## Status

Earlier builds were tested on hardware: the driver installs, locks on DVB-T and DVB-T2
and produces a valid transport stream. NextPVR and Plex detect the tuner and send it
tune requests; in Plex a channel was confirmed to start.

**Build 1.0.0.5 has not been tested on hardware yet.** It changes how the demodulator
firmware is loaded: from a file instead of from inside the driver, so that the binary
carries no unlicensed firmware.

With Plex, switching channels many times in a row can leave the tuner busy. With NextPVR
use the "Italy - Tutte le Regioni" scan plan, because the regional ones are outdated.

## No warranty

The driver is provided "as is", without warranty. See the main README and the `LICENSE`
file.

## Building

You need Visual Studio Build Tools 2022 (with the Spectre libraries), Windows SDK and
WDK 10.0.26100, and Python. The bridge firmware, which is built into the driver, is
already in the repository.

```powershell
powershell -ExecutionPolicy Bypass -File .\driver\build.ps1 -Sign
```

`-Sign` creates a test certificate in your personal store if there is none and signs the
driver. The output goes to `driver\out`. To make the release archive:

```powershell
powershell -ExecutionPolicy Bypass -File .\driver\release.ps1
```

## Installing

The driver has no official signature: it needs Windows test mode, and Secure Boot must
be off. In test mode Windows accepts any driver signed this way, so turn it off when you
are done.

As administrator, only once, then reboot:

```powershell
bcdedit /set testsigning on
```

Put `dvb-demod-mn88472-02.fw` in the project root (see the main README). After the
reboot, again as administrator:

```powershell
powershell -ExecutionPolicy Bypass -File .\driver\install.ps1
```

The script copies the firmware to `System32\drivers`, adds the test certificate to the
computer's trusted authorities, removes the Zadig WinUSB driver from the tuner and
installs the BDA driver. While the BDA driver is installed `xbtv.py` does not work.

## Removing

```powershell
powershell -ExecutionPolicy Bypass -File .\driver\uninstall.ps1
```

Then assign WinUSB again with Zadig. If Windows blue screens, unplug the tuner (without
the device the driver is not loaded), reboot and run the script.

## How it works

A single "BDA network tuner" filter: antenna pin, RF tuner node, COFDM demodulator node
and an MPEG-2 transport stream output pin. DVB-T2 does not have to be requested: every
tune tries DVB-T first and then DVB-T2. DVB-C is not exposed. Signal strength is a
percentage and quality is derived from the SNR.
