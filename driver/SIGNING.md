# Signing the driver

Notes collected on 15 December 2026. Requirements, prices and agreements change: check
Microsoft's pages before spending money.

## In short

Today the driver is signed with a test certificate and loads only in test mode. To load
on a normal Windows a kernel driver must be signed by Microsoft, and for this project
there is an obstacle even before the costs.

## The obstacle

**Licence.** The driver derives from the Linux drivers and is GPL-2.0-only. Microsoft's
signing agreement (compatibility and attestation) forbids submitting drivers under
licences that require distributing the source, such as the GPL
([OSR discussion quoting clause 7(g)](https://community.osr.com/t/gpled-drivers-cant-be-logoed-or-attestation-signed/57135),
from 2021: check the current agreement when registering). Changing licence needs the
consent of the original driver authors (Patrick Boettcher and DiBcom, Antti Palosaari,
Olli Salonen) or a rewrite that does not derive from their code.

**Firmware.** The `.sys` contains DiBcom's bridge firmware, which may be redistributed
under its licence. Panasonic's demodulator firmware has no licence and is not included:
the driver reads it from a file that everyone installs themselves. A Microsoft signature
would not change this.

## What Microsoft requires

1. A registered business: registration asks for company data, a legal contact and a
   Microsoft Entra ID account with the global administrator role.
2. An **EV** code signing certificate (DigiCert, Sectigo, GlobalSign, Certum, SSL.com and
   others), roughly 250 to 350 euros a year. Some authorities also issue it to sole
   traders.
3. Registration to the
   [Windows Hardware Developer Program](https://learn.microsoft.com/en-us/windows-hardware/drivers/dashboard/hardware-program-register).
4. Submission of a CAB signed with the EV certificate, for
   [attestation signing](https://learn.microsoft.com/en-us/windows-hardware/drivers/dashboard/code-signing-attestation).

Azure Artifact Signing (Trusted Signing) only signs user-mode code, not drivers.

Microsoft now presents attestation signing as meant for test scenarios: drivers signed
this way are not published to retail audiences on Windows Update. The full route is WHCP
certification, with the HLK tests.

## Submitting

With an EV certificate installed, an approved account and the obstacle solved:

```powershell
powershell -ExecutionPolicy Bypass -File .\driver\package.ps1 -Thumbprint <thumbprint>
```

Then upload `driver\out\submit\xbtvbda.cab` to Partner Center, download the signed package
and install it with `pnputil /add-driver xbtvbda.inf /install`, without the test
certificate and without test mode. Signing with an EV certificate has never been tried.

## Without a Microsoft signature

* **WinUSB and the Python program** (project root): no driver signature and no test mode
  needed. `python xbtv.py serve` exposes the channels as an M3U playlist that NextPVR,
  VLC and Kodi can read.
* **BDA driver in test mode**: it works, but Secure Boot must stay off.
