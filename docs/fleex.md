# Target board: Dell Chromebook 3100 2-in-1 ("grabbiter", fleex family)

Tested hardware: the **3100 2-in-1 (`grabbiter`)** and the non-touch **3100
(`fleex`)**. Both show the same sound card in ChromeOS (`sof-glkda7219max`,
same PCMs 0/1/5/6/99, 4-channel internal mic) and use the same driver. The
fleex was installed from a fresh Windows with only the setup exe (1.1.4
test build), which pulled in CoolStar's bus, DA7219 and MAX98357A drivers.

Scope: **SOF only.** First and only target for now. Research only (2026-12-18).

## Platform

| Item | Value | Source |
|---|---|---|
| Board | `fleex`, Octopus baseboard, convertible (`SYSTEM_TYPE_CONVERTIBLE`) | coreboot `src/mainboard/google/octopus/Kconfig` |
| SoC | Intel Gemini Lake (Goldmont Plus), cAVS 1.5 DSP | coreboot Kconfig `SOC_INTEL_GEMINILAKE` |
| HDA controller | `PCI\VEN_8086&DEV_3198` | `sklhdaudbus.inf` lists it: "Intel Gemini Lake" |
| DSP child we bind to | `CSAUDIO\ADSP&CTLR_VEN_8086&CTLR_DEV_3198` | `sklhdaudbus/buspdo.cpp` format string |

## Audio hardware on the board

The coreboot devicetree declares **three possible headset codecs** on I2C5,
probably chosen per SKU (SSFC). All three share IRQ `GPIO_137` (HP_INT_ODL) and
reset `GPIO_144`:

| Codec | I2C addr | ACPI HID | Linux SOF topology | Open Windows codec driver |
|---|---|---|---|---|
| Cirrus CS42L42 | 0x48 | `10134242` | `sof-glk-cs42l42.tplg` | `coolstar/cs42l42` (`ACPI\10134242`). README says "**Tested on Dell Chromebook 3100**" |
| Dialog DA7219 | 0x1a | `DLGS7219` | `sof-glk-da7219.tplg` | `coolstar/da7219` (`ACPI\DLGS7219`) |
| Realtek RT5682 | 0x1a | `10EC5682` | `sof-glk-rt5682.tplg` | `coolstar/rt5682` (`ACPI\10EC5682`) |

**Confirmed on the user's device (2026-12-19): DA7219** (`ACPI\DLGS7219\1`,
status Error = no driver yet). So the topology is `sof-glk-da7219.tplg`, the
machine is `glk_da7219_def` (codec **SSP2**, amp **SSP1**, DMIC01, HDMI), and
the codec driver is `coolstar/da7219`.

Speaker amp: **MAX98357A**, ACPI HID `MX98357A`, `sdmode_gpio` = `GPIO_91`
(active high), `sdmode_delay` = 5 (baseboard devicetree). Open driver:
`coolstar/max98357a`. It's a dumb I2S amp with no I2C, just the SD_MODE pin.

DMIC: 2-channel, 16-bit (coreboot `NHLT_DMIC_2CH_16B`), on the PCH DMIC
interface, so the codec isn't involved.

## Linux SOF config for GLK (what we're porting)

- PCI descriptor `glk_desc` is in `sound/soc/sof/intel/pci-apl.c` (there's no
  `pci-glk.c`):
  - **IPC3 is the default** (IPC4 is supported too, but only with Intel's closed
    `dsp_basefw.bin`, so we skip it).
  - fw `intel/sof/sof-glk.ri`, topologies in `intel/sof-tplg/`.
- **Firmware key: community.** `sof-pci-dev.c` sets the `community` postfix for
  DMI "Google" machines unless `soc_intel_is_apl()`. That matches only
  `INTEL_ATOM_GOLDMONT`, and GLK is Goldmont **Plus**, so fleex loads
  `intel/sof/community/sof-glk.ri`.
  (Still to verify: that the file exists in the sof-bin release we pick.)
- Chip info is `apl_chip_info` (shared with APL):
  - `cores_num = 2`, `init_core_mask = 1`, `host_managed_cores_mask = 0x3`
  - IPC regs (ADSP BAR): `HIPCI` 0x48 (busy = bit31), `HIPCIE` 0x4C
    (done = bit30), `HIPCCTL` 0x50
  - ROM status at mailbox `0x80000` (SRAM window 0), `rom_init_timeout = 150`
  - `APL_SSP_COUNT = 6`, `APL_SSP_BASE_OFFSET = 0x2000`
  - quirk `SOF_INTEL_PROCEN_FMT_QUIRK`
  - `cl_init = cl_dsp_init`, boot through `hda_dsp_cl_boot_firmware`
    (code loader over a host DMA stream)
- Timeouts (hda.h): basefw 3 s, init 500 ms, reset 50 ms, core power up/down 50.
- Machine links (`sof_da7219.c` for DA7219: codec on **SSP2**, amp on **SSP1**,
  DMIC01, iDisp HDMI). For CS42L42 on GLK (`glk_cs4242_mx98357a` →
  `sof_cs42l42.c`), the SSP indices still need to be read from that file and the
  topology. Expect the same layout (SSP2 codec / SSP1 amp). The topology file is
  what actually defines it, and we parse it.
- MCLK, BCLK, format and TDM settings come from the topology DAI config, which we
  read at runtime.

## What our driver does on this board (boot → sound)

1. INF matches `CSAUDIO\ADSP&CTLR_VEN_8086&CTLR_DEV_3198`. Query
   `GUID_ADSP_BUS_INTERFACE`, then `GetResources` returns BAR0 (HDA) and BAR4 (DSP).
2. Port `cl_dsp_init` + `hda_dsp_cl_boot_firmware`: power up core 0,
   ROM init IPC, code-loader stream (`GetRenderStream` → `PrepareDSP` →
   `TriggerDSP`) carrying `community/sof-glk.ri`, then wait for FW_READY.
3. IPC3 port: `hda-ipc.c` + `ipc3.c` (mailbox in SRAM windows).
4. Load `sof-glk-cs42l42.tplg` (or whichever codec the board has), set up
   pipelines on SSP1 (amp), SSP2 (headset), and DMIC.
5. WaveRT endpoints: Speakers (SSP1), Headphones (SSP2 playback), Headset Mic
   (SSP2 capture), Internal Mic (DMIC). Send `CsAudioArg` Register/Start/Stop to the
   codec drivers.

## Device checklist (do this on the Chromebook before building)

- [ ] Confirm the model in MrChromebox's firmware utility: board name should show `FLEEX`
- [ ] Device Manager → View → Devices by connection, or just look under
      "Other devices" / "System devices":
  - [ ] the HDA controller is `PCI\VEN_8086&DEV_3198`
  - [x] which codec ACPI ID is present: **`ACPI\DLGS7219`**
  - [ ] `ACPI\MX98357A` is present
- [ ] Install CoolStar's **free** open drivers: `sklhdaudbus`, plus the codec driver
      and `max98357a`. Then check that an "Intel Audio DSP" device appears with ID
      `CSAUDIO\ADSP&CTLR_VEN_8086&CTLR_DEV_3198` (it'll show a missing driver, which is expected)
- [ ] Back up first, then turn on test signing: `bcdedit /set testsigning on`
      (needs Secure Boot off in the UEFI setup)
- [ ] Optional: a USB-Ethernet adapter for KDNET kernel debugging

## Open questions for build day

- `sklhdaudbus` `fdo.cpp`: where the ADSP IRQ callback fires, and whether the bus
  handles the PPCAP/DSP power-up side (CPA/SPA) or leaves it all to us.
- Does `sklhdaudbus`'s `sof-tplg.cpp` already pull a topology from somewhere
  (ACPI/coreboot)? `GetResources` returns a `sofTplg` blob when there's no NHLT.
- Exact SSP / MCLK for CS42L42 on GLK (`sof_cs42l42.c` + the tplg).
- Is `intel/sof/community/sof-glk.ri` in the current sof-bin release?
- How does the cs42l42 driver handle `CSAudioEndpoint*` messages on GLK (it may
  only expect CoolStar's platform enum)?

## Hardware test log

- **2026-12-18, build 2:** ROM init OK and firmware download OK (`fw_entered`).
  FW_READY arrived (SOF 2.2.0, ABI 3.22.1), but boot stopped because this
  firmware doesn't repeat its memory windows in the mailbox.
- **2026-12-18, build 4:** windows are now read from the .ri extended manifest,
  and the DSP **booted**. Mailboxes: dsp->host `0x81000` (+0x1000),
  host->dsp `0xa0000` (+0x2000), stream `0xc1000`. IPC ping (PM_CTX_SIZE) OK.
  Also seen: ACPI NHLT present (3684 bytes); before boot, ADSPCS = `0x303` and
  PPCTL = `0x40000000`.
- **2026-12-18, build 6:** topology parsed (60 widgets, 28 routes, 6 PCMs,
  6 links) and the **speaker pipeline was accepted by the firmware**: all 12
  IPCs (PIPE_NEW, 3x COMP_NEW, 2x BUFFER_NEW, DAI_CONFIG for SSP1 fmt
  `0x4001` 48 kHz 2x16-bit BCLK 1.536 MHz, 4x COMP_CONNECT, PIPE_COMPLETE)
  returned 0. ROM init again OK on attempt 1.
- **2026-12-18, build 8: first sound! 🔊** Boot beep (1 kHz, s16 stereo 48 kHz,
  1.5 s) was heard from the speakers. HDA host stream tag 1, PCM_PARAMS /
  TRIG_START / TRIG_STOP / PCM_FREE all returned 0, host DMA position moving,
  and the MAX98357A was switched on through the CsAudio callback.
- **2026-12-18, build 13: Windows audio works! 🎉** The "Speakers" WaveRT
  endpoint (48 kHz / 16-bit / stereo) shows up in Sound settings and plays
  normally from apps.
- **Sleep:** a sleep of roughly 20+ minutes bluescreens on wake (no power
  management yet). Short sleeps may survive. Tracked as a known issue for after 1.0.0.
- **1.0.0:** boot beep removed; released with the speaker endpoint.
- **2026-12-19, build 28:** all four pipelines come up (speakers, headphones
  PCM 1 playback on SSP2 2x20-bit, headset mic PCM 1 capture, DMIC PCM 99).
  The DA7219 HID collection is found; **headphones and automatic
  speakers <-> headphones switching work.** 🎧
- **Build 29:** the internal mic stream opened, but the firmware rejected
  PCM_PARAMS with -22. The topology enables both PDM controllers (4 mics) and
  the firmware wants the PCM channel count to match.
- **Build 30: built-in mics work** with one PDM controller (PDM 0, 2 mics). 🎤
- **Bluescreen:** `0xE6` / `0x26` (IOMMU DMA violation), param 3 `0x0e355f37`,
  param 4 `4`, no device object. Kernel DMA Protection and Memory integrity are
  both off, and Driver Verifier isn't running. Cause still unknown.

## Speaker pipeline (from `sof-glk-da7219.tplg`)

PCM 0 "Speakers" is pipeline 1, scheduled by the SSP1 DAI every 1 ms:

```
PCM0P (host, s16le) -> BUF1.0 (768 B) -> PGA1.0 (volume, s32le) -> BUF1.1 -> SSP1.OUT (s16le)
```

`PGA1.0` carries "1 Master Playback Volume": 33 steps, -64 dB .. 0 dB in 2 dB
steps, step 0 = mute. SSP1 link (`SSP1-Codec`): I2S, 48 kHz, 2 x 16-bit slots,
BCLK 1.536 MHz, MCLK 19.2 MHz (mclk_id 1), the DSP drives both clocks (the
MAX98357A is a consumer), so DAI_CONFIG format is `0x4001`.

The driver sends 12 IPCs for it: PIPE_NEW, COMP_NEW x3 (host, volume, DAI),
BUFFER_NEW x2, DAI_CONFIG, COMP_CONNECT x4, PIPE_COMPLETE. Each one is logged
in `OpenSofBootLog` with the firmware's answer.

