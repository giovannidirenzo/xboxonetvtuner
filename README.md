# xbtv: the Xbox One TV tuner on Windows

The Xbox One "Digital TV Tuner" is a DVB-T2 USB stick that does nothing on Windows
outside the console: there is no driver for it. Linux has supported it for years, so
those drivers were used as the reference for this Windows port.

It contains three chips: a DiBcom DiB0700 USB bridge, a Panasonic MN88472 demodulator
and an NXP TDA18250B tuner. The USB ID is `045e:02d5`.

The repository holds two different drivers. Use one at a time.

| | Python program (WinUSB) | BDA driver |
|---|---|---|
| Use it to | watch, listen, record, feed VLC, Kodi and NextPVR | run Plex, NextPVR and other Windows TV software |
| Signing | nothing to sign | not signed by Microsoft: needs test mode and Secure Boot off |
| Status | recommended | experimental |

The BDA driver can be downloaded already built from the Releases page, with its own
`README.md`. For sources and build instructions see [driver/README.md](driver/README.md).

## What works

Tested on real hardware with 64-bit Windows 10: channel scan, DVB-T and DVB-T2
reception (HEVC included), digital terrestrial radio, recording. In Italy the scan found
about 300 services.

DVB-C has never been tested.

## Firmware

The tuner has no firmware of its own, it has to be loaded at every power up, and two
files are needed.

| File | Chip | Bytes | In this repository |
|---|---|---|---|
| `dvb-usb-dib0700-1.20.fw` | DiB0700 USB bridge | 33768 | yes |
| `dvb-demod-mn88472-02.fw` | MN88472 demodulator | 2005 | no, download it |

The first one belongs to DiBcom, which allows redistribution
([LICENSE.dib0700](LICENSE.dib0700)). It is identical to the file in
[linux-firmware](https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/tree/).

The second one belongs to Panasonic and has no licence that allows distributing it, so
it is not here and not in the release either. Download it from the site of Antti
Palosaari, author of the Linux driver:

```powershell
curl.exe -L -o dvb-demod-mn88472-02.fw https://palosaari.fi/linux/v4l-dvb/firmware/MN88472/02/latest/dvb-demod-mn88472-02.fw
```

For the Python program put it in the project root, for the BDA driver put it in the
release folder. To check that it is the file this project was tested with:

```powershell
Get-FileHash dvb-demod-mn88472-02.fw
```

The expected SHA-256 is
`7C5F7CD2675D0C69CAE61BC4F0A442D9A0F7907FDC16FBD4C2CA34AB6C8CB94E`. Files of a different
size also circulate online and have not been tested.

## Python program

### Setup

You need 64-bit Python 3.9 or later and, to watch and listen,
[ffmpeg](https://ffmpeg.org/download.html) with `ffplay` in your PATH. There are no
Python packages to install.

Then assign the WinUSB driver to the tuner, only once:

1. plug in the tuner and the antenna;
2. open [Zadig](https://zadig.akeo.ie), menu Options, List All Devices;
3. pick "Xbox USB Tuner" and check that the ID is `045E 02D5`;
4. select WinUSB and press Install Driver.

To undo this, uninstall the device from Device Manager and tick the option to delete
the driver.

### Usage

First check that the device answers, then scan (it takes a few minutes):

```powershell
python xbtv.py info
python xbtv.py scan
```

The channel list is saved to `channels.json`. After that:

```powershell
python xbtv.py list
python xbtv.py play "Rai 1"
python xbtv.py radio
python xbtv.py radio "Radio Deejay"
python xbtv.py radio "Rai Radio 3" --record radio3.mp3
```

For VLC, Kodi or NextPVR:

```powershell
python xbtv.py serve
```

and open `http://127.0.0.1:8554/playlist.m3u`. Radio stations are in their own group.

You can also send the stream to a file or over UDP, one channel or a whole multiplex:

```powershell
python xbtv.py stream recording.ts --channel "Rai 1"
python xbtv.py stream udp://127.0.0.1:1234 --freq 474 --system T2
```

The scan uses the Italian frequency plan (VHF III and UHF up to channel 48). Elsewhere,
edit the `italian_frequencies` function in `xbtv.py`.

## Limitations

The tuner handles one channel at a time.

Encrypted channels cannot be watched.

The DVB-T2 scan uses PLP 0; use `stream --plp N` for the others.

Some "radio" entries carry no audio: the broadcast only has a still card and the real
audio comes over the internet. The `radio` command does not list them.

This is not an SDR. The demodulator only outputs the TV transport stream, so no SDR++,
no FM and no DAB.

On the development setup the 562 MHz multiplex locks but arrives corrupted. It is not
known whether the cause is the signal or the driver.

## No warranty (as is)

This software is provided "as is", without warranty of any kind, express or implied,
including but not limited to the warranties of merchantability and fitness for a
particular purpose. You use it at your own risk: the authors are not liable for any
damage to your computer, tuner or data, or for any other loss. The full terms are in
sections 11 and 12 of the GPL-2.0 ([LICENSE](LICENSE)).

## Credits and licence

The hard part was done by the people who wrote the Linux drivers: `dib0700` (Patrick
Boettcher and DiBcom), `mn88472` (Antti Palosaari) and `tda18250` (Olli Salonen). This is
a port of those drivers, so the code is released under the [GPL-2.0](LICENSE) and the
ported files keep their authors' copyright notices.

The bridge firmware is not under the GPL: it has its own licence,
[LICENSE.dib0700](LICENSE.dib0700).

Building the driver requires the Microsoft Windows Driver Kit libraries, which are not
included.

This project is not affiliated with Microsoft, DiBcom, Panasonic or NXP. Xbox is a
trademark of Microsoft.
