# Installing OpenSOF Audio

This guide gets the speakers, headphones and microphones working on a supported
Chromebook running Windows. With the setup program it takes about 5 minutes.

> **Supported right now:** Gemini Lake Chromebooks with a **DA7219** headset
> codec and a **MAX98357A** speaker amp. This was tested on the
> **Dell Chromebook 3100 2-in-1 (`grabbiter`)**; the non-touch 3100
> (`fleex`) has the same chips and should work too. Other boards aren't
> supported yet (see [Is my Chromebook supported?](#is-my-chromebook-supported)).
> Pull requests for more Chromebooks are welcome: see
> [CONTRIBUTING.md](../CONTRIBUTING.md).

## What you're getting into

- Speakers, headphones (with automatic switching) and the built-in mics work.
  The headset mic should work too but hasn't been tested yet.
- Sleep and wake work (since 1.1.2, which also fixed the `0xE6` bluescreen).
- The driver is **test-signed**, so Windows must run in **test signing mode**.
  - You'll see a small "Test Mode" watermark in the corner of the desktop.
  - Some games with anti-cheat, and some other apps, refuse to run in test
    mode.
  - Test mode lowers Windows' protection against untrusted drivers. Only turn
    it on if you're OK with that.

## 1. Before you start

You need:

1. **Windows on MrChromebox UEFI firmware.** If Windows is already installed
   and booting, you have this.
2. **CoolStar's free drivers** for the audio bus, codec and amp:
   - the **HD Audio / audio bus driver** (`sklhdaudbus`)
   - the **DA7219** codec driver
   - the **MAX98357A** amp driver

   **Since 1.1.3 the setup downloads and installs these for you** if they're
   missing (it needs an internet connection). They come straight from
   CoolStar's own [driverinstallers](https://github.com/coolstar/driverinstallers)
   repository, pinned to one version and checked before they're installed.
   OpenSOF Audio replaces only the **paid** part, the SOF audio DSP driver.

## 2. Check your hardware (optional)

The setup program checks this for you. To check by hand, open **PowerShell**
and run:

```powershell
Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -match 'CTLR_DEV_3198|DLGS7219|MX98357A' } |
    Format-Table Status, FriendlyName, InstanceId -AutoSize
```

You should see three devices:

| InstanceId starts with | What it is |
|---|---|
| `CSAUDIO\ADSP&CTLR_VEN_8086&CTLR_DEV_3198` | the audio DSP (this driver goes here) |
| `ACPI\DLGS7219` | DA7219 codec |
| `ACPI\MX98357A` | MAX98357A speaker amp |

- **The DSP line is missing:** CoolStar's audio bus driver isn't installed
  yet (the setup installs it), or your Chromebook isn't Gemini Lake.
- **The DA7219 or MAX98357A line is missing:** your board uses different
  audio chips, and it isn't supported yet.

## 3. Turn off Secure Boot

The driver is test-signed, and Windows only allows test signing with Secure
Boot off. On MrChromebox UEFI firmware, press **Esc** during boot to open the
firmware setup, find the Secure Boot setting and turn it off. Menu names vary
between firmware versions.

## 4. Run the setup

1. Download **`OpenSOF-Audio-Setup-x.y.z.exe`** from the repository's
   **Releases** page.
   - Windows SmartScreen may warn about an unknown publisher: click
     **More info → Run anyway**.
2. Run it and click through. Setup:
   - downloads and installs CoolStar's free bus, DA7219 and MAX98357A drivers
     if they're missing (there's a checkbox to turn this off)
   - checks your hardware
   - turns on Windows test signing
   - trusts the package's test certificate
   - installs the driver, **replacing any other driver on the audio DSP**
     (for example CoolStar's paid one)
3. If test signing was off, setup asks you to **restart**. The install
   finishes by itself after the restart, and a message tells you when it's done.

To uninstall: **Settings → Apps → Installed apps → OpenSOF Audio → Uninstall**.

### Manual install (zip, for test builds)

Newer test builds are on the **Actions** tab: open the latest green run and
download `opensofaudio-setup-N` (the setup .exe) or `opensofaudio-N` (the zip)
at the bottom. You need to be signed in to GitHub for artifacts.

For the zip, unzip it, then in an **Administrator** PowerShell:

```powershell
cd $HOME\Downloads\opensofaudio-N
Set-ExecutionPolicy -Scope Process Bypass -Force
.\install.ps1
```

If Windows unzipped it into a nested folder, `cd` one level deeper, to
wherever `install.ps1` is. The script does the same as the setup .exe and then
prints a status report. If it turned test signing on, restart; the install
finishes by itself after that. A good report includes:

```
Boot stage : booted
IPC ping   : OK
Topology   : OK - 60 widgets, 28 routes, 6 pcms, 6 links
Speaker pipe: OK (12 IPCs)
Render endpoint : registered
Capture endpoint: registered
Endpoint   : Microphone (OpenSOF Audio DSP (Gemini Lake))
Endpoint   : Speakers (OpenSOF Audio DSP (Gemini Lake))
```

## 5. Use it

Go to **Settings → System → Sound → Output** and pick **Speakers**. Start with
the volume low, then play something. 🔊

- **Headphones:** just plug them in. The sound moves from the speakers to the
  headphones on its own and back when you unplug them; Windows keeps showing
  one "Speakers" device. If they were plugged in before Windows started,
  unplug and replug them once. 🎧
- **Microphone:** under **Input**, pick **Microphone**. It uses the built-in
  mics, or the headset mic while a headset is plugged in. 🎤

## Updating

Run the newer setup .exe (or `.\install.ps1` from a newer zip). It replaces the
old version.

## Uninstalling

**Settings → Apps → Installed apps → OpenSOF Audio → Uninstall.** If you
installed from the zip instead, run this in an Administrator PowerShell
inside the package folder:

```powershell
Set-ExecutionPolicy -Scope Process Bypass -Force
.\uninstall.ps1
```

Either way this removes the driver and the test certificates it trusted. To leave test
mode afterwards, run `bcdedit /set testsigning off` and reboot. You can then
turn Secure Boot back on.

## If something goes wrong

- **Bluescreen or boot loop:** boot into **Safe Mode**: hold **Shift** while
  clicking *Restart* → *Troubleshoot → Advanced options → Startup Settings →
  Restart*, then press **4**. Run `.\uninstall.ps1` from the package folder.
- **No Speakers device, or no sound:** run `.\diag.ps1` and open an issue
  with its full output. It contains the driver's boot log, which shows
  exactly which step failed.
- **"Secure Boot is enabled" / test signing can't be turned on:** redo
  step 3.
- **Diagnostics:** setup installs to `C:\Program Files\OpenSOF Audio`. Its
  `install.log` has setup's output, and `diag.ps1` there prints the driver's
  status report:
  `powershell -ExecutionPolicy Bypass -File "C:\Program Files\OpenSOF Audio\diag.ps1"`
- **The Microphone level never moves:** your board may wire its mics to the
  other mic controller. In an Administrator PowerShell run the line below,
  then reboot (set it back to 0 the same way):

  ```powershell
  Get-PnpDevice | ? InstanceId -like 'CSAUDIO\ADSP*' | % { Set-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Enum\$($_.InstanceId)\Device Parameters" OpenSofDmicPdm 1 -Type DWord }
  ```

- **No sound since 1.1.2:** 1.1.2 moved the audio buffers to Windows' DMA
  API. To go back to the old way, run this in an Administrator PowerShell
  and reboot (and please open an issue with your `diag.ps1` output):

  ```powershell
  Get-PnpDevice | ? InstanceId -like 'CSAUDIO\ADSP*' | % { Set-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Enum\$($_.InstanceId)\Device Parameters" OpenSofDmaApi 0 -Type DWord }
  ```

## Is my Chromebook supported?

| Board / chips | Status |
|---|---|
| Gemini Lake + DA7219 + MAX98357A (Dell 3100 2-in-1 `grabbiter`) | ✅ tested |
| Dell 3100 non-touch (`fleex`), same chips | 🤞 should work, test in progress |
| Other Gemini Lake boards with DA7219 + MAX98357A | 🤞 should work, untested: please report! |
| Gemini Lake with other codecs (RT5682, CS42L42, ...) | ❌ not yet |
| Apollo Lake, Comet Lake, Jasper Lake, Tiger Lake, Alder Lake, ... | ❌ not yet |
| AMD Chromebooks | ❌ out of scope (not SOF on Intel) |

Want your Chromebook supported? See [CONTRIBUTING.md](../CONTRIBUTING.md). A
`diag.ps1` output and the device list from step 2 already help a lot.
