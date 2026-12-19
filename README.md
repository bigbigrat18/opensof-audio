# OpenSOF Audio

A free, open-source Windows driver for the Intel audio DSP on Chromebooks,
built on [Sound Open Firmware](https://github.com/thesofproject/sof).
It replaces the paid SOF DSP driver in CoolStar's stack and works alongside
CoolStar's **free, open-source** bus, codec and amp drivers.

**Version 1.1.2**: speakers, headphones (with automatic switching) and the built-in microphones work in Windows, and it now comes with a one-click setup exe. 🔊🎧🎤

## What works

| Feature | State |
|---|---|
| Bind to the DSP device from `sklhdaudbus` | ✅ |
| Boot SOF firmware (ROM init → code loader → FW_READY) | ✅ SOF 2.2.0, ABI 3.22.1 |
| IPC3 messaging with the DSP | ✅ |
| Topology parsing (`sof-glk-da7219.tplg`) | ✅ |
| Speaker pipeline in the DSP (PCM 0 → SSP1 → MAX98357A) | ✅ |
| **Speakers** endpoint in Windows (WaveRT, 48 kHz / 16-bit / stereo) | ✅ |
| Amp on/off with playback (via CoolStar's `max98357a` driver) | ✅ |
| Headphones (PCM 1 → SSP2 → DA7219) | ✅ |
| Jack detection (DA7219 HID reports from CoolStar's `da7219` driver) | ✅ |
| Automatic speakers ↔ headphones switching, one "Speakers" endpoint | ✅ |
| **Microphone** endpoint: built-in mics (DMIC, 2 of the 4 mic inputs) | ✅ |
| Headset mic (switches in when a headset is plugged in) | 🧪 built, not tested yet |

Tested on the **Dell Chromebook 3100 2-in-1 (`grabbiter`, Gemini Lake)** with
DA7219 + MAX98357A. The non-touch **Dell Chromebook 3100 (`fleex`)** has the
same chips (checked in ChromeOS) and is being tested next. Other Gemini Lake
boards with the same two chips should work but haven't been tested yet. See [docs/fleex.md](docs/fleex.md) for the board notes
and hardware test log, and [RESEARCH.md](RESEARCH.md) for background.

## Known issues (to be fixed later)

- **Occasional bluescreen (`0xE6`, IOMMU DMA violation)** after a while of
  use, also seen around sleep. Being investigated; the driver has no power
  management yet either, so prefer shutdown/restart over long sleeps.
- **Headphones plugged in before boot aren't detected:** unplug and plug
  them back in once Windows is up.
- **Built-in mics:** only one mic pair (PDM controller 0) is used. If the
  Microphone level stays flat, set `OpenSofDmicPdm` to 1 (see
  [docs/INSTALL.md](docs/INSTALL.md)).
- **One fixed format:** 48 kHz, 16-bit, stereo. Windows converts everything
  else to that.
- **No hardware volume:** the Windows volume slider uses software volume.
- **Only Gemini Lake is supported.** The INF matches only the GLK DSP
  (`CTLR_DEV_3198`), and only the fleex topology is shipped.
- **Test-signed only:** you need Secure Boot off and test signing on.
- Messages the DSP sends on its own (traces, xrun notices) are only read
  while the driver is sending a command.
- Disabling or uninstalling the device while audio is playing hasn't been
  tested much.

## Install

👉 **Follow the step-by-step guide: [docs/INSTALL.md](docs/INSTALL.md)**

Short version: install CoolStar's free `sklhdaudbus`, `da7219` and
`max98357a` drivers, turn **Secure Boot off**, then run
**`OpenSOF-Audio-Setup-x.y.z.exe`** from the Releases page. It turns test
signing on, takes over the audio DSP and finishes by itself after a restart
if one is needed. Then pick **Speakers** and **Microphone** in Sound settings.

## Other Chromebooks: contributions welcome! 🙌

Right now only Gemini Lake + DA7219 + MAX98357A is supported. **Pull requests
adding other Chromebooks are welcome**, as are test reports from other
boards. See [CONTRIBUTING.md](CONTRIBUTING.md) for what a new board needs and
how to report results.

## Layout

```
src/sof/      portable SOF core (DSP boot, IPC3, topology, pipelines), no OS deps
driver/       Windows PortCls driver (adapter + WaveRT/topology miniports), INF
tests/        host unit tests, including a simulated cAVS 1.5 DSP
firmware/     SOF firmware + topology from sof-bin (Intel licence)
scripts/      install / diagnostics / uninstall
installer/    Inno Setup script for the setup .exe
```

## Building

- **Driver:** Visual Studio 2022 + WDK, then run
  `msbuild driver\opensofaudio.vcxproj /p:Configuration=Release /p:Platform=x64`.
  CI builds a test-signed package on every push.
- **Host tests:** `make -C tests`. These run the real firmware and topology
  through a simulated DSP.

## Roadmap

Done:
- ✅ Speakers (1.0.0)
- ✅ Headphones + jack detection with automatic switching, tested (1.1.0)
- ✅ Built-in mics (DMIC), tested (1.1.0)
- ✅ One-click setup exe (1.1.1)

Next:
1. Sleep / resume (D3 → D0: reboot the DSP and rebuild the pipelines) and the `0xE6` bluescreen fix, being tested for 1.1.2
2. Headset mic: built, needs a test with a headset that has a mic
3. Headphones plugged in before boot
4. More formats, hardware volume, other Chromebook boards

## License

BSD-3-Clause. See [LICENSE](LICENSE). Firmware files are under
[firmware/LICENCE.Intel](firmware/LICENCE.Intel).
