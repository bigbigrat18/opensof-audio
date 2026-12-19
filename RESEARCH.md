# Research: free open-source SOF audio driver for Chromebooks running Windows

Status: research only (2026-12-18). Building and testing start next session.

**Scope: Intel SOF only.** No AVS, no AMD. First target board is the Dell
Chromebook 3100 2-in-1 (`grabbiter`, Gemini Lake). See [docs/fleex.md](docs/fleex.md).

## TL;DR

- Most of CoolStar's Chromebook Windows audio stack is already **open source**:
  the HDA bus driver (`sklhdaudbus`, BSD-3) and most codec/amp drivers
  (`rt5682`, `max98357a`, `da7219`, `cs42l42`, `nau8825`, `rt1015`, ...).
- The **paid** parts are the DSP drivers that sit between those two layers:
  `csaudiointcsof` (Intel SOF), `csaudiosstavs` (Intel AVS/SST, Skylake to
  Amber Lake), and the AMD SOF driver for Cezanne/Mendocino.
- So the project is **one new driver**: a PortCls/WaveRT (or ACX) driver that binds
  to the DSP child device that `sklhdaudbus` already creates, boots SOF
  firmware on the DSP, talks SOF IPC, and exposes Windows audio endpoints.
  It also has to speak the existing `\CallBack\CsAudioCallbackAPI` protocol so the
  open codec drivers keep working unchanged.
- The Linux SOF driver files we need are **dual-licensed GPL-2.0 OR BSD-3-Clause**,
  so we can port the logic under BSD-3. SOF firmware and topologies ship in
  `linux-firmware` / `sof-bin` and can be redistributed.
- The hardest non-code problem is **driver signing**. Without a paid EV cert and a
  Microsoft Partner Center account, users run in test-signing mode, which means
  Secure Boot is off and a watermark shows.

## 1. What is paid today, and what is free

From the chrultrabook docs ("What drivers do I need to buy?"):

| Platform | Paid driver |
|---|---|
| Sandy/Ivy Bridge, Haswell, Broadwell, Bay Trail, Braswell, Picasso/Dali | none (free) |
| Skylake, Kaby Lake, Amber Lake | AVS |
| Apollo Lake | AVS or SOF |
| Gemini Lake, Comet Lake, Jasper Lake | SOF |
| Tiger Lake, Alder Lake | SOF (+ TB4) |
| Cezanne, Mendocino (AMD) | SOF |

The FAQ answers "Can I get AVS or SOF drivers for free?" with: "No. Only the Linux
drivers are free." Licenses are tied to the drive serial number, one per device.

## 2. The existing open stack (coolstar on GitHub)

| Repo | Role | License |
|---|---|---|
| `sklhdaudbus` | HDA bus driver, Skylake to Panther Lake. Exposes HDA codecs **and the Audio DSP** to child drivers | BSD-3-Clause |
| `rt5682`, `rt5682s`, `rt5663`, `rt1011`, `rt1015`, `rt1019`, `rt5514` | Realtek codec/amp drivers (I2C) | `LICENSE.txt` = Apache-2.0 + MS-PL (sample-derived) |
| `max98357a` (also 98360a, rt1015p, rt1019p), `max98390`, `opengmaxcodec` | Maxim amps | mostly Apache-2.0 + MS-PL (max98390 has no license file) |
| `da7219`, `cs42l42`, `nau8825`, `ssm4567`, `croseccodec` | headphone codecs, EC codec | Apache-2.0 + MS-PL ("Other" on GitHub) |
| `crosecbus` | Chrome EC bus | Other |
| `csaudioacp3x` | AMD ACP3 (Picasso) WDM audio driver, open alternative. Based on MS SimpleAudioSample | **no license file**, so read it for reference only and don't copy code |
| `csaudiosstcatpt` | Broadwell SST WDM driver | no license file |
| `csaudiointcsof`, `csaudiosstavs` | **the paid DSP drivers** | closed, not on GitHub |

### 2.1 How sklhdaudbus exposes the DSP (`sklhdaudbus/adsp.h`)

The bus creates a child PDO for the DSP:

- Hardware ID: `CSAUDIO\ADSP&CTLR_VEN_%04X&CTLR_DEV_%04X` (the controller's PCI IDs),
  description "Intel Audio DSP", device type `FILE_DEVICE_BUS_EXTENDER`.
- **Our INF binds to this ID.**

Through `WdfDeviceAddQueryInterface`, the bus publishes `GUID_ADSP_BUS_INTERFACE`
`{752A2CAE-3455-4D18-A184-8B34B22632CE}`, which is struct `ADSP_BUS_INTERFACE`
(Version 1, plus `CtlrDevId`). It provides these functions:

| Function | What it gives us |
|---|---|
| `GetResources` | HDA BAR0, ADSP BAR4, PP capability pointer, the NHLT blob (or the SOF topology blob from `sof-tplg.cpp`), and the PCI config bus interface |
| `SetDSPPowerState` | D0/D3 idle control |
| `RegisterInterrupt` / `UnregisterInterrupt` | the bus forwards the DSP IRQ to our callback (`BOOL cb(PVOID ctx)`) |
| `GetRenderStream` / `GetCaptureStream` / `FreeStream` | claim a host DMA stream and get a handle and stream tag |
| `PrepareDSP` / `CleanupDSP` / `TriggerDSP` | set up the BDL (bus allocates it), start and stop the stream |
| `StreamPosition`, `DSPEnableSPIB` / `DSPDisableSPIB` | position buffer and SPIB flow control |

The bus does **not** load firmware. The DSP driver does that. These primitives are
exactly what the Linux `hda-loader.c` code-loader path needs, because the
firmware is pushed over a host DMA stream.

`fdo.cpp` and `hdaudio.cpp` still need reading to confirm where the IRQ
callback fires and how `IsDSP` gets set.

### 2.2 How codec drivers talk to the DSP driver (`rt5682.c` / `rt5682.h`)

- They use the named kernel callback object `\CallBack\CsAudioCallbackAPI`
  (`ExCreateCallback` / `ExRegisterCallback` / `ExNotifyCallback`).
- The payload is `CsAudioArg { UINT32 argSz; CSAudioEndpointType endpointType;
  CSAudioEndpointRequest endpointRequest; union { CsAudioFormatOverride;
  CsAudioI2SParameters; } }`.
- `CSAudioEndpointType`: `DSP, Speaker, Headphone, MicArray, MicJack`.
- `CSAudioEndpointRequest`: `Register, Start, Stop, OverrideFormat, I2SParameters`.
- Flow: the codec announces its endpoints (`Register`). When the DSP driver sends
  `DSP + Register`, codecs re-announce. On Tiger Lake, rt5682 uses `I2SParameters`
  (mclk, rate, valid bits) to re-clock its PLL.
- Jack detect and headset buttons do **not** use this callback. The codec is a HID
  filter and reports the jack type through a HID vendor report. Our driver (or a
  small service) has to read that to switch endpoints, as CoolStar's
  `csaudioendpointswitcher` service does.
- This is an interop protocol (names, enum values, struct layout), so we
  re-implement it ourselves and don't copy code.

## 3. What the new driver must do (Intel SOF path)

Port the logic from Linux `sound/soc/sof/` (BSD-3 side of the dual license):

1. **Bind and get resources.** KMDF + PortCls adapter (or ACX). Query
   `ADSP_BUS_INTERFACE`, map BAR4 (DSP MMIO, SRAM windows, IPC regs), register
   the IRQ.
2. **DSP boot** (`intel/hda-dsp.c`, `intel/hda-loader.c`): power up and unstall
   core 0, ROM init through IPC with purge, wait for ROM_INIT, then send `sof-<plat>.ri`
   through a code-loader DMA stream (`GetRenderStream` + `PrepareDSP` + `TriggerDSP`),
   wait for FW_ENTERED, then the FW_READY IPC. Read the firmware from
   `\SystemRoot\System32\drivers\sof\...`.
3. **IPC** (`intel/hda-ipc.c`, `ipc3.c`, uapi headers): doorbell/mailbox over
   HIPCI/HIPCIE/HIPCT. Start with **IPC3**, since Chromebook GLK/CML/JSL/TGL/ADL
   use IPC3 `.ri` files; IPC4 is for MTL and later.
4. **Topology** (`topology.c`, `ipc3-topology.c`): parse the ALSA-format `.tplg`
   (e.g. `sof-jsl-rt5682-max98360a.tplg`), create pipelines, components,
   buffers and DAI configs (SSP), and set them up through IPC.
5. **Streaming**: each Windows WaveRT pin maps to a SOF PCM, a host DMA stream from
   the bus, and `SOF_IPC_STREAM_PCM_PARAMS` / `TRIG_START` / `STOP`. Position comes
   from `StreamPosition`. Fixed 48 kHz / 16- or 32-bit to start.
6. **Codec glue**: send `CsAudioArg` messages (Register, Start/Stop, I2S params from
   the topology's SSP config).
7. **Power**: D3 means firmware context save or a simple re-boot on D0, as Linux does.

**Endpoints** follow csaudioacp3x / SimpleAudioSample: one WaveRT + topology
filter pair per endpoint (Speaker, Headphone, MicArray/DMIC, MicJack). The
**base** is Microsoft's `SimpleAudioSample` (MS-PL, Windows-driver-samples).
ACX is the modern alternative. Decide during the build. PortCls is the
safer bet because the CoolStar ecosystem and most references use it.

## 4. Firmware, topology, and signing keys on the DSP

- The DSP firmware must be signed with a key the platform's CSME accepts.
  SOF docs: **Chromebooks use the community key since Gemini Lake**, and Apollo
  Lake Chromebooks use the Intel production key.
- `linux-firmware` layout: production-signed files are in `intel/sof/`,
  community-signed files are in `intel/sof/community/` (IPC4:
  `intel/sof-ipc4/<plat>/community/`). Topologies are in `intel/sof-tplg/`.
- Plan: ship (or have the installer fetch) the community `.ri` for each platform
  plus the board's `.tplg`. Pick the topology from the ACPI codec IDs found
  (e.g. 10EC5682 + MX98360A).
- License: sof-bin firmware is BSD-3 / Intel redistributable, so it is fine to
  bundle with notices.

## 5. Windows driver signing (the real blocker for "free")

- Windows x64 requires signed kernel drivers. Options:
  1. **Test signing**: `bcdedit /set testsigning on`, Secure Boot off, a desktop
     watermark. Free. **This is the plan for dev and early releases.**
  2. **Attestation signing** through Microsoft Partner Center needs an EV code-signing
     cert (~$250-400/yr). That's the path for a polished release, maybe funded by donations.
- MrChromebox UEFI firmware lets users turn Secure Boot off, so option 1 is
  practical on these machines.

## 6. Build plan

- Building needs **Visual Studio 2022 + WDK** on Windows. This dev container is
  Linux, so CI runs on **GitHub Actions `windows-latest`** (WDK available)
  to produce `.sys` / `.inf` / `.cat` artifacts. Testing happens on the real Chromebook.
- Debugging: WPP/ETW tracing, plus KDNET over USB-Ethernet or serial if
  available, plus the SOF firmware trace (dma-trace / mtrace window).

### Milestones
1. Repo skeleton, GitHub Actions build of an empty KMDF driver that binds to
   `CSAUDIO\ADSP...` and logs the BARs from `GetResources`.
2. DSP boot: firmware loads and the FW_READY IPC arrives. **First big win.**
3. Topology parse and pipeline setup with no errors from the firmware.
4. Speaker playback (SimpleAudioSample-based WaveRT render) on one board.
5. Headphone + jack switch, DMIC capture, headset mic.
6. Sleep/resume, more boards and topologies, installer.
7. Out of scope (for now): AMD SOF (Cezanne/Mendocino, `sound/soc/sof/amd/`, needs its own bus
   and ACP driver) and AVS (Skylake to Amber Lake, which uses Intel's closed
   cAVS firmware and the Linux `avs` driver; separate project).

## 7. Clean-room / legal ground rules

- Don't decompile, reverse-engineer or redistribute CoolStar's paid binaries.
- Don't copy code from repos without a license (`csaudioacp3x`, `csaudiosstcatpt`).
  Read them for architecture only.
- OK to use: `sklhdaudbus` (BSD-3), Apache/MS-PL codec drivers, Linux SOF (take the
  BSD-3 option), SOF firmware/topologies, Microsoft samples (MS-PL).
- Planned project license: BSD-3-Clause (keeps us compatible with the sources above).

## 8. Info needed from the user before building

- Chromebook model and board codename (from MrChromebox's firmware utility or
  `chrome://version`), CPU, and Windows version.
- Output of: Device Manager hardware IDs for "Intel Audio DSP", and the ACPI IDs
  of the codecs/amps (e.g. `ACPI\10EC5682`, `ACPI\MX98360A`).
- Whether CoolStar's open bus/codec drivers are already installed
  (we need `sklhdaudbus` plus the codec drivers).
- Whether there's a spare USB drive and whether you're OK with test-signing mode.

## Sources

- chrultrabook FAQ: https://docs.chrultrabook.com/docs/faq.html
- chrultrabook Windows install / paid driver table: https://docs.chrultrabook.com/docs/installing/installing-windows.html
- coolstar repos: https://github.com/coolstar?tab=repositories
- sklhdaudbus: https://github.com/coolstar/sklhdaudbus (`sklhdaudbus/adsp.h`, `adsp.cpp`, `buspdo.cpp`)
- rt5682: https://github.com/coolstar/rt5682 (`rt5682/rt5682.c`, `rt5682.h`, `LICENSE.txt`)
- csaudioacp3x: https://github.com/coolstar/csaudioacp3x
- SOF Intel platform / signing-key overview: https://thesofproject.github.io/latest/getting_started/intel_debug/introduction.html
- linux-firmware SOF key path discussion: https://lore.kernel.org/r/20220421163358.319489-2-pierre-louis.bossart@linux.intel.com
- Linux SOF sources (SPDX GPL-2.0-only OR BSD-3-Clause): https://github.com/torvalds/linux/tree/master/sound/soc/sof
- Microsoft ACX overview: https://learn.microsoft.com/en-gb/windows-hardware/drivers/audio/acx-audio-class-extensions-overview
- SimpleAudioSample: https://learn.microsoft.com/en-us/samples/microsoft/windows-driver-samples/simple-audio-sample-device-driver
