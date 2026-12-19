# Contributing

**Pull requests are welcome, especially for other Chromebooks.** 🎉 The
driver was written on a single board (Dell Chromebook 3100 2-in-1, `grabbiter`). The
best way to get yours working is to tell us what's in it and test builds.

## Ways to help

- **Test on your Chromebook** and open an issue with your results (see below).
- **Add support for a board** (most wanted).
- **Fix a known issue** from the [README](README.md#known-issues-to-be-fixed-later):
  sleep/resume, headphones, microphones, more formats.
- Improve the docs, scripts or tests.

## Reporting a test result

Open an issue with:
1. Your Chromebook model and its board name. Find the board name on the
   MrChromebox firmware screen or at <https://mrchromebox.tech/#devices>.
2. The output of this command (in PowerShell):
   ```powershell
   Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -match '^(CSAUDIO|ACPI\\(DLGS|10EC|MX9|RTL|CSC|INTC|ESSX))' } |
       Format-Table Status, FriendlyName, InstanceId -AutoSize
   ```
3. The full output of `.\diag.ps1`.
4. What you heard, or didn't hear.

## Adding a Chromebook

Supporting a board needs four things, from easiest to hardest:

1. **Topology.** Every audio layout (codec + amp) has its own SOF topology
   file. Check which one Linux uses: look up the board's machine driver in
   `sound/soc/intel/common/soc-acpi-intel-*-match.c` and its `sof_tplg_filename`.
   Add the `.tplg` from the [sof-bin](https://github.com/thesofproject/sof-bin)
   release under `firmware/intel/sof-tplg/`. The driver should then pick the
   topology from the codec's ACPI ID instead of the hard-coded
   `OSOF_TPLG_NAME` in `driver/opensofaudio.cpp`.
2. **Speaker PCM / endpoints.** Confirm which PCM is the speaker in the new
   topology. `tests/test_tplg.cpp` shows how to check a topology on Linux
   without hardware. Add a test for yours.
3. **Firmware + device ID.** Other Intel generations need their own firmware
   (`sof-apl.ri`, `sof-cml.ri`, ...) and a new hardware ID line in
   `driver/opensofaudio.inf` (`CSAUDIO\ADSP&CTLR_VEN_8086&CTLR_DEV_xxxx`).
   Apollo Lake is the same DSP generation (cAVS 1.5) as Gemini Lake, so it's
   the easiest.
4. **DSP generation.** Comet Lake (cAVS 1.8), Tiger Lake / Jasper Lake
   (cAVS 2.x) and newer boot differently from cAVS 1.5. They need a new boot
   path next to `src/sof/sof_dsp.cpp` and its register map in a new
   `sof_hw_*.h`. Platforms that use IPC4 also need an IPC4 implementation.
   Follow the Linux SOF driver (`sound/soc/sof/intel/`, which is
   BSD-3-Clause / GPL-2.0 dual licensed).

Add a `docs/<board>.md` like [docs/fleex.md](docs/fleex.md) with the board's
chips, the topology's speaker path and your hardware test log.

## Rules for pull requests

- **Keep it BSD-3-Clause.** Code ported from the Linux SOF driver must come
  from files that are dual licensed BSD-3-Clause / GPL-2.0. Say where it
  came from in a comment.
- **Don't copy code from projects without an open-source licence.** That
  includes CoolStar's unlicensed repositories and anything from CoolStar's
  paid drivers. Don't reverse engineer the paid drivers either. Interfaces
  from CoolStar's open-source, BSD-licensed `sklhdaudbus` are fine, with
  attribution.
- **Run the host tests:** `make -C tests` must pass. Add tests for parser or
  IPC changes; the simulated DSP in `tests/test_boot_sim.cpp` helps.
- **CI must be green.** It builds the Windows driver on every push. Check that
  your change doesn't add compiler warnings.
- **Hardware-test your change** if you can, and paste the `diag.ps1` output
  in the PR. Say clearly what hasn't been tested on hardware.
- Keep the driver logging every step to the boot log. That log is how
  remote debugging works.

## Building

See [Building](README.md#building) in the README.

## Releases (maintainers)

1. Bump `VERSION` (and `OSOF_VERSION` in `driver/opensofaudio.cpp`), and add
   `docs/releases/vX.Y.Z.md` with the release notes. Merge to `main`.
2. Go to **Actions → build → Run workflow** on `main` and enter the tag
   (e.g. `v1.0.0`). Pushing a `vX.Y.Z` tag works too.
3. CI builds and tests the driver, then publishes a release with
   `OpenSOF-Audio-X.Y.Z.zip`.

