# SPDX-License-Identifier: BSD-3-Clause
# Installs the test-signed OpenSOF Audio driver package from this folder.
#
# The setup .exe runs this for you. By hand, from an elevated PowerShell:
#   Set-ExecutionPolicy -Scope Process Bypass -Force
#   .\install.ps1            (add -Force to skip the codec/amp check,
#                             -NoCoolStar to not download CoolStar's drivers)
# Full guide: docs/INSTALL.md
#
# Exit codes (the setup .exe relies on them):
#   0     installed, audio should work now
#   3010  installed, restart needed (test signing was just turned on; the
#         install finishes by itself after the restart)
#   1     not elevated / unexpected error
#   10    no Gemini Lake audio DSP (CoolStar's sklhdaudbus missing and
#         couldn't be downloaded?)
#   11    DA7219 + MAX98357A not both present (re-run with -Force)
#   12    test signing is off and can't be turned on (Secure Boot is on)
#   13    the driver install itself failed

param(
    [switch]$Force,        # install even without DA7219 + MAX98357A
    [switch]$Quiet,        # called by the setup .exe: no diag dump at the end
    [switch]$AfterReboot,  # second half, run once after the restart
    [switch]$NoCoolStar,   # don't download CoolStar's free drivers
    [switch]$CoolStarOnly  # only the CoolStar step (setup runs it first)
)

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$HardwareId = 'CSAUDIO\ADSP&CTLR_VEN_8086&CTLR_DEV_3198'
$RunOnceKey = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\RunOnce'
$RunOnceName = 'OpenSOFAudioFinishInstall'

function Show-Done([string]$text, [string]$icon) {
    # the after-reboot run has no console anyone is watching
    if ($AfterReboot) {
        Add-Type -AssemblyName System.Windows.Forms
        [System.Windows.Forms.MessageBox]::Show($text, 'OpenSOF Audio', 'OK', $icon) | Out-Null
    } else {
        Write-Host $text
    }
}

function Stop-Install([int]$code, [string[]]$lines) {
    foreach ($l in $lines) { Write-Warning $l }
    if ($AfterReboot) { Show-Done ($lines -join "`n") 'Warning' }
    exit $code
}

# the after-reboot run has no setup around it to keep a log: keep our own
if ($AfterReboot) {
    try { Start-Transcript -Path (Join-Path $here 'install.log') -Append | Out-Null } catch { }
}

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    if ($AfterReboot) {
        # RunOnce may start us without admin rights: ask for them
        $psArgs = "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File `"$($MyInvocation.MyCommand.Path)`" -AfterReboot"
        if ($Force) { $psArgs += ' -Force' }
        if ($NoCoolStar) { $psArgs += ' -NoCoolStar' }
        Start-Process powershell.exe -Verb RunAs -ArgumentList $psArgs
        exit 0
    }
    Stop-Install 1 @("Run this as Administrator.")
}

# --- CoolStar's free drivers ------------------------------------------------
# The audio bus (sklhdaudbus), DA7219 codec and MAX98357A amp drivers are
# CoolStar's, free and signed. They're not shipped here: when a device that
# needs one has no CoolStar driver yet, the files are downloaded from
# CoolStar's own driverinstallers repository, pinned to one commit and
# checked against known SHA-256 hashes (the INFs' with CRLF line ends, as
# signed in their catalogs), then installed with pnputil.
$CoolStarCommit = 'f8934bb69c809ac747380de2b253be27238d9ee6'
$CoolStarBase = "https://raw.githubusercontent.com/coolstar/driverinstallers/$CoolStarCommit"
$CoolStarDrivers = @(
    @{ Name = 'audio bus (sklhdaudbus 1.0.6)'; Device = 'PCI\VEN_8086&DEV_3198*'
       Dir = 'sklhdaudbus/drivers/sklhdaudbus'; File = 'sklhdaudbus'
       Hash = @{ inf = 'bd01901e03103c6e29ef3e417d9990be79aa06cf55235f232aa1d127dabb8951'
                 sys = '299247b08b7c2d9eef2e624798f134767bdbc135e488eba4bf3fbebc7a08d5e9'
                 cat = 'fca98f2cfcb2a4cde99ba148dcc9769100cbf52fa35e82f95c363518c464cc1a' } },
    @{ Name = 'DA7219 codec (1.0.1)'; Device = 'ACPI\DLGS7219*'
       Dir = 'csaudioacp2x/drivers/da7219'; File = 'da7219'
       Hash = @{ inf = '6bd342cd4a48fa11aa8f6f5f5576a8dfe32092b5e32270934478ecdd3277b1dc'
                 sys = '5da3fc53309ec722875dd917abded1bf2d05315129ecf4d3deda7b7913c9a6ff'
                 cat = '5d52850eb0380b2402ef78649025c4e42228995e031b70136bbe7093fa47da95' } },
    @{ Name = 'MAX98357A amp (1.0.2)'; Device = @('ACPI\MX98357A*', 'ACPI\MX98360A*')
       Dir = 'csaudioacp2x/drivers/max98357a'; File = 'max98357a'
       Hash = @{ inf = 'ccf24141f64389d01409015ea0c362a00b87c2e9eb68ef7594a21371907922de'
                 sys = '6f066d88047f0cec15c47521061db530a6242942217527f765c94b3918a65b4a'
                 cat = 'eb8ae81e37b16963325c996c357d08ebddef2a85e26ef11e22fcbd2649d710b7' } }
)

function Install-CoolStarDrivers {
    # best effort: a failure here just leaves the hardware checks below to
    # report what's missing (and pnputil's stderr must not throw)
    $ErrorActionPreference = 'Continue'
    $ProgressPreference = 'SilentlyContinue'   # Invoke-WebRequest is slow with it
    $all = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue
    $installedAny = $false
    foreach ($drv in $CoolStarDrivers) {
        $devs = @($all | Where-Object { $id = $_.InstanceId; @($drv.Device | Where-Object { $id -like $_ }).Count -gt 0 })
        if ($devs.Count -eq 0) { continue }   # not this hardware
        $missing = @($devs | Where-Object {
            (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName 'DEVPKEY_Device_DriverProvider' `
                -ErrorAction SilentlyContinue).Data -ne 'CoolStar' })
        if ($missing.Count -eq 0) {
            Write-Host "CoolStar $($drv.Name): already installed."
            continue
        }
        Write-Host "CoolStar $($drv.Name): not installed, downloading it from CoolStar's GitHub..."
        $dir = Join-Path $env:TEMP "OpenSOF-CoolStar\$($drv.File)"
        New-Item -ItemType Directory -Path $dir -Force | Out-Null
        $ok = $true
        foreach ($ext in 'inf', 'sys', 'cat') {
            $name = "$($drv.File).$ext"
            $out = Join-Path $dir $name
            try {
                Invoke-WebRequest -UseBasicParsing -Uri "$CoolStarBase/$($drv.Dir)/$name" -OutFile $out
            } catch {
                Write-Warning "  download of $name failed: $($_.Exception.Message)"
                $ok = $false
                break
            }
            if ($ext -eq 'inf') {
                # git keeps the INF with LF line ends, but the catalog
                # signed the CRLF original: put the CRs back
                $b = [IO.File]::ReadAllBytes($out)
                $ms = New-Object IO.MemoryStream
                for ($i = 0; $i -lt $b.Length; $i++) {
                    if ($b[$i] -eq 10 -and ($i -eq 0 -or $b[$i - 1] -ne 13)) { $ms.WriteByte(13) }
                    $ms.WriteByte($b[$i])
                }
                [IO.File]::WriteAllBytes($out, $ms.ToArray())
            }
            $hash = (Get-FileHash -Algorithm SHA256 -Path $out).Hash.ToLower()
            if ($hash -ne $drv.Hash[$ext]) {
                Write-Warning "  $name doesn't match the expected file (hash $hash); not installing it."
                $ok = $false
                break
            }
        }
        if (-not $ok) {
            Write-Warning "  Install CoolStar's $($drv.Name) driver by hand (docs/INSTALL.md), then run setup again."
            continue
        }
        $res = pnputil /add-driver (Join-Path $dir "$($drv.File).inf") /install 2>&1 | Out-String
        if ($LASTEXITCODE -eq 0 -or $LASTEXITCODE -eq 3010) {
            Write-Host "  installed."
            $installedAny = $true
        } else {
            Write-Warning "  pnputil failed ($LASTEXITCODE): $res"
        }
    }
    if ($installedAny) {
        # the bus creates the DSP device once it starts: give it a moment
        pnputil /scan-devices 2>&1 | Out-Null
        for ($i = 0; $i -lt 15; $i++) {
            if (Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
                    Where-Object { $_.InstanceId -like "$HardwareId*" }) { break }
            Start-Sleep -Seconds 1
        }
    }
}

if (-not $NoCoolStar) {
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor
        [Net.SecurityProtocolType]::Tls12
    try { Install-CoolStarDrivers } catch { Write-Warning "Installing CoolStar's drivers failed: $_" }
}
if ($CoolStarOnly) { exit 0 }

# --- hardware checks -------------------------------------------------------
$present = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue
$adsp = @($present | Where-Object { $_.InstanceId -like "$HardwareId*" })
# CoolStar's bus is installed but its DSP device isn't there yet: a freshly
# installed bus often only creates it after a restart. Finish after it.
$busPending = $false
if ($adsp.Count -eq 0) {
    $bus = @($present | Where-Object { $_.InstanceId -like 'PCI\VEN_8086&DEV_3198*' })
    foreach ($b in $bus) {
        $prov = (Get-PnpDeviceProperty -InstanceId $b.InstanceId -KeyName 'DEVPKEY_Device_DriverProvider' `
            -ErrorAction SilentlyContinue).Data
        if ($prov -eq 'CoolStar') { $busPending = $true }
    }
}
if ($adsp.Count -eq 0 -and $busPending -and $AfterReboot) {
    Stop-Install 10 @(
        "CoolStar's audio bus is installed, but no Gemini Lake audio DSP showed up even after the restart.",
        "This Chromebook may not be supported yet. Run diag.ps1 from the install folder and open an issue with its output.")
} elseif ($adsp.Count -eq 0 -and $busPending) {
    Write-Host "CoolStar's audio bus is installed but the audio DSP shows up only after a restart."
} elseif ($adsp.Count -eq 0) {
    Stop-Install 10 @(
        "No Gemini Lake audio DSP found ($HardwareId).",
        "Either CoolStar's free audio bus driver (sklhdaudbus) isn't installed (and couldn't be downloaded), or this Chromebook isn't supported yet.",
        "See docs/INSTALL.md, 'Is my Chromebook supported?'.")
}

$codec = $present | Where-Object { $_.InstanceId -like 'ACPI\DLGS7219*' }
$amp = $present | Where-Object { $_.InstanceId -like 'ACPI\MX98357A*' -or $_.InstanceId -like 'ACPI\MX98360A*' }
if (-not ($codec -and $amp) -and -not $Force) {
    $msg = @("This driver is only tested with a DA7219 codec + MAX98357A amp.")
    if (-not $codec) { $msg += "  DA7219 (ACPI\DLGS7219) not found." }
    if (-not $amp) { $msg += "  MAX98357A (ACPI\MX98357A) not found." }
    $msg += "Re-run with -Force to try anyway (no sound is the likely result)."
    Stop-Install 11 $msg
}

# --- test signing ----------------------------------------------------------
$bcd = (bcdedit /enum '{current}') | Out-String
$needReboot = $false
if ($bcd -notmatch 'testsigning\s+Yes') {
    Write-Host "Turning on test signing..."
    bcdedit /set testsigning on | Out-Null
    if ($LASTEXITCODE -ne 0) {
        Stop-Install 12 @(
            "Test signing is off and Windows won't let it be turned on: Secure Boot is probably enabled.",
            "Turn Secure Boot off in the firmware setup (docs/INSTALL.md, step 4), then run the installer again.")
    }
    $needReboot = $true
} else {
    # On in the boot config isn't enough: it has to be on in the Windows
    # that's running now (e.g. turned on by hand and not restarted yet).
    $opts = (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control' -ErrorAction SilentlyContinue).SystemStartOptions
    if ($opts -notmatch 'TESTSIGNING') {
        if ($AfterReboot) {
            Stop-Install 12 @(
                "Test signing is set but still not active after the restart: Secure Boot is probably on.",
                "Turn Secure Boot off in the firmware setup (docs/INSTALL.md, step 3), then run the installer again.")
        }
        Write-Host "Test signing is on but Windows hasn't been restarted since."
        $needReboot = $true
    }
}

# --- certificate -----------------------------------------------------------
$cer = Join-Path $here 'OpenSOF-TestCert.cer'
Write-Host "Trusting the OpenSOF test certificate..."
Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\Root | Out-Null
Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\TrustedPublisher | Out-Null

$inf = Join-Path $here 'opensofaudio\opensofaudio.inf'

if ($needReboot -or $busPending) {
    # Test signing only takes effect after a restart, and a new bus may only
    # create the DSP device after one: stage the package now and bind it to
    # the DSP after the restart.
    pnputil /add-driver $inf | Out-Null
    $cmd = "powershell.exe -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File `"$($MyInvocation.MyCommand.Path)`" -AfterReboot"
    if ($Force) { $cmd += ' -Force' }
    if ($NoCoolStar) { $cmd += ' -NoCoolStar' }
    New-Item -Path $RunOnceKey -Force | Out-Null
    Set-ItemProperty -Path $RunOnceKey -Name $RunOnceName -Value $cmd
    Write-Host "Restart Windows; the install finishes by itself after that."
    exit 3010
}

# --- install, taking the DSP over from whatever driver has it ---------------
foreach ($d in $adsp) {
    $prov = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName 'DEVPKEY_Device_DriverProvider' -ErrorAction SilentlyContinue).Data
    if ($prov -and $prov -ne 'OpenSOF Project') {
        Write-Host "The audio DSP uses a driver from '$prov' now; replacing it with OpenSOF Audio."
    }
}

Add-Type -Namespace OpenSof -Name NewDev -MemberDefinition @'
[DllImport("newdev.dll", CharSet = CharSet.Unicode, SetLastError = true)]
public static extern bool UpdateDriverForPlugAndPlayDevices(IntPtr hwndParent, string HardwareId,
    string FullInfPath, uint InstallFlags, out bool bRebootRequired);
'@
Write-Host "Installing $inf ..."
$reboot = $false
# INSTALLFLAG_FORCE: use this package even if another driver ranks higher
$ok = [OpenSof.NewDev]::UpdateDriverForPlugAndPlayDevices([IntPtr]::Zero, $HardwareId, $inf, 1, [ref]$reboot)
if (-not $ok) {
    $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
    Stop-Install 13 @(("Installing the driver failed (Windows error 0x{0:X8})." -f $err),
                     "Run diag.ps1 from the install folder and open an issue with its output.")
}

if ($AfterReboot) {
    Show-Done "OpenSOF Audio is installed. Pick 'Speakers' and 'Microphone' in Settings -> System -> Sound." 'Information'
    exit 0
}
if (-not $Quiet) {
    Start-Sleep -Seconds 3
    & (Join-Path $here 'diag.ps1')
    Write-Host ""
}
Write-Host "Done. Pick 'Speakers' and 'Microphone' in Settings -> System -> Sound."
if ($reboot) { exit 3010 }
exit 0
