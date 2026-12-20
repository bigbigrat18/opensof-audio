# SPDX-License-Identifier: BSD-3-Clause
# Prints the OpenSOF Audio device state and the DSP boot diagnostics the
# driver writes to the registry. Paste the output when reporting results.

# the chips and who drives them (shows what's missing before anything else)
Write-Host "=== Audio chips ==="
$chips = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object {
    $_.InstanceId -match '^PCI\\VEN_8086&DEV_3198|^CSAUDIO\\ADSP|^ACPI\\(DLGS7219|MX98357A|MX98360A)' }
if (-not $chips) { Write-Host "none found (not a Gemini Lake + DA7219 Chromebook?)" }
foreach ($c in $chips) {
    $prov = (Get-PnpDeviceProperty -InstanceId $c.InstanceId -KeyName 'DEVPKEY_Device_DriverProvider' -ErrorAction SilentlyContinue).Data
    if (-not $prov) { $prov = 'no driver' }
    Write-Host ("{0,-8} {1,-12} {2}" -f $c.Status, $prov, $c.InstanceId)
}
Write-Host ("Test mode  : {0}" -f $(if ((Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control' -ErrorAction SilentlyContinue).SystemStartOptions -match 'TESTSIGNING') { 'on' } else { 'OFF (OpenSOF can''t load)' }))
Write-Host ""

$devs = Get-PnpDevice | Where-Object { $_.InstanceId -like 'CSAUDIO\ADSP*' }
if (-not $devs) {
    Write-Warning "No CSAUDIO\ADSP device found. Is CoolStar's sklhdaudbus (HD Audio bus) driver installed?"
    exit 1
}

foreach ($d in $devs) {
    Write-Host "=== $($d.FriendlyName) ==="
    Write-Host "InstanceId : $($d.InstanceId)"
    Write-Host "Status     : $($d.Status)"
    $prob = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName 'DEVPKEY_Device_ProblemCode' -ErrorAction SilentlyContinue).Data
    Write-Host "Problem    : $prob"
    $drv = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName 'DEVPKEY_Device_DriverVersion' -ErrorAction SilentlyContinue).Data
    Write-Host "Driver ver : $drv"

    $key = "HKLM:\SYSTEM\CurrentControlSet\Enum\$($d.InstanceId)\Device Parameters"
    $p = Get-ItemProperty -Path $key -ErrorAction SilentlyContinue
    if (-not $p -or -not $p.OpenSofBootStage) {
        Write-Warning "No OpenSOF diagnostics yet (driver not loaded on this device?)"
        continue
    }
    Write-Host ""
    Write-Host ("Boot stage : {0}" -f $p.OpenSofBootStage)
    Write-Host ("NTSTATUS   : 0x{0:X8}" -f $p.OpenSofBootStatus)
    $sofErr = [BitConverter]::ToInt32([BitConverter]::GetBytes([uint32]([int64]$p.OpenSofSofError -band 0xFFFFFFFF)), 0)
    Write-Host ("SOF error  : {0}" -f $sofErr)
    Write-Host ("ROM status : 0x{0:X8}" -f $p.OpenSofRomStatus)
    Write-Host ("ROM error  : 0x{0:X8}" -f $p.OpenSofRomError)
    Write-Host ("Attempts   : {0}" -f $p.OpenSofBootAttempts)
    if ($null -ne $p.OpenSofIpcPing) {
        $ping = [BitConverter]::ToInt32([BitConverter]::GetBytes([uint32]([int64]$p.OpenSofIpcPing -band 0xFFFFFFFF)), 0)
        $txt = switch ($ping) { 0 { 'OK' } 1 { 'not run' } default { "failed ($ping)" } }
        Write-Host ("IPC ping   : {0}" -f $txt)
    }
    if ($p.OpenSofFirmwareVersion) {
        Write-Host ("Firmware   : {0}" -f $p.OpenSofFirmwareVersion)
    }
    function Get-Signed($v) { [BitConverter]::ToInt32([BitConverter]::GetBytes([uint32]([int64]$v -band 0xFFFFFFFF)), 0) }
    if ($null -ne $p.OpenSofTplgStatus) {
        $t = Get-Signed $p.OpenSofTplgStatus
        $txt = switch ($t) { 0 { "OK - $($p.OpenSofTplg)" } 1 { 'not run' } default { "failed ($t)" } }
        Write-Host ("Topology   : {0}" -f $txt)
    }
    if ($null -ne $p.OpenSofSpeakerPipe) {
        $s = Get-Signed $p.OpenSofSpeakerPipe
        $txt = switch ($s) { 0 { 'OK' } 1 { 'not run' } default { "failed ($s) - $($p.OpenSofSpeakerPipeFailed)" } }
        Write-Host ("Speaker pipe: {0} ({1} IPCs)" -f $txt, $p.OpenSofSpeakerPipeMsgs)
    }
    foreach ($pipe in @(@('Headphone pipe', 'OpenSofHeadphonePipe'), @('Headset mic pipe', 'OpenSofHeadsetMicPipe'),
                        @('Internal mic pipe', 'OpenSofDmicPipe'))) {
        $v = $p.($pipe[1])
        if ($null -ne $v) {
            $s = Get-Signed $v
            $txt = switch ($s) { 0 { 'OK' } 1 { 'not run' } default { "failed ($s) - see boot log" } }
            Write-Host ("{0}: {1}" -f $pipe[0], $txt)
        }
    }
    if ($null -ne $p.OpenSofEndpoints) {
        $e = Get-Signed $p.OpenSofEndpoints
        $txt = switch ($e) { 0 { 'registered' } 1 { 'not run' } default { ("failed (0x{0:X8})" -f $p.OpenSofEndpoints) } }
        Write-Host ("Render endpoint : {0}" -f $txt)
        if ($null -ne $p.OpenSofCaptureEndpoint) {
            $c = Get-Signed $p.OpenSofCaptureEndpoint
            $txt = switch ($c) { 0 { 'registered' } 1 { 'not run' } default { ("failed (0x{0:X8})" -f $p.OpenSofCaptureEndpoint) } }
            Write-Host ("Capture endpoint: {0}" -f $txt)
        }
        Write-Host ("Playback   : {0} start(s), last error {1}" -f $p.OpenSofStreamStarts, (Get-Signed $p.OpenSofStreamLastError))
        if ($null -ne $p.OpenSofCaptureStarts) {
            Write-Host ("Recording  : {0} start(s), last peak {1} of 32767" -f $p.OpenSofCaptureStarts, $p.OpenSofCapturePeak)
        }
    }
    if ($null -ne $p.OpenSofDmaAdapter) {
        $dma = if ($p.OpenSofDmaAdapter -eq 1) { 'windows dma api (iommu-safe)' } else { 'raw physical addresses' }
        Write-Host ("DMA        : {0}, {1} slow stop(s)" -f $dma, $p.OpenSofDmaStopTimeouts)
    }
    if ($null -ne $p.OpenSofResumes) {
        $wake = if ([int]$p.OpenSofResumes -eq 0) { 'no wake yet' } elseif ([int]$p.OpenSofResumeStatus -eq 0) { 'last wake OK' } else { "last wake failed ({0})" -f (Get-Signed $p.OpenSofResumeStatus) }
        Write-Host ("Sleep      : {0} sleep(s), {1} wake(s), {2}" -f $p.OpenSofSuspends, $p.OpenSofResumes, $wake)
    }
    if ($null -ne $p.OpenSofJackDevice) {
        $jack = switch ([int]$p.OpenSofJackType) { 0 { 'nothing plugged in' } 3 { 'headset plugged in' } default { "type $($p.OpenSofJackType)" } }
        $dev = if ($p.OpenSofJackDevice -eq 1) { 'DA7219 found' } else { 'DA7219 HID not found' }
        Write-Host ("Jack       : {0} ({1}, {2} event(s))" -f $jack, $dev, $p.OpenSofJackEvents)
    }
    Get-PnpDevice -Class AudioEndpoint -ErrorAction SilentlyContinue | Where-Object { $_.Status -eq 'OK' } |
        ForEach-Object { Write-Host ("Endpoint   : {0}" -f $_.FriendlyName) }
    Write-Host ""
    Write-Host "--- boot log ---"
    $p.OpenSofBootLog | ForEach-Object { Write-Host $_ }
}
