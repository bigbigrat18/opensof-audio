// SPDX-License-Identifier: BSD-3-Clause
//
// OpenSOF Audio: free, open-source Windows driver for the Intel audio DSP
// on Chromebooks, using Sound Open Firmware.
//
// Binds to the DSP child of CoolStar's sklhdaudbus, boots SOF firmware,
// loads the board's topology and builds its pipelines in the DSP: speakers
// (PCM 0), headphones and headset mic (PCM 1) and the internal mics
// (PCM 99). Windows gets one render and one capture WaveRT endpoint
// (wavert.cpp); the headset jack (jack.cpp) decides which pipeline each
// one uses. Every step is logged to the registry (Device Parameters).

#include <ntddk.h>
#include <initguid.h>
#include <portcls.h>
#include <ntstrsafe.h>

#include "adsp_bus.h"
#include "sof_dsp.h"
#include "sof_hw_cavs15.h"
#include "sof_pipe.h"
#include "opensof_stream.h"
#include "opensof_jack.h"

#define OSOF_VERSION "1.1.3"
#define OSOF_POOL_TAG 'FOSO'
#define OSOF_FW_DIR L"\\SystemRoot\\System32\\drivers\\opensof\\"
#define OSOF_LOG_SIZE 32768
#define OSOF_TPLG_NAME L"sof-glk-da7219.tplg"
#define OSOF_SPEAKER_PCM 0
#define OSOF_HEADSET_PCM 1
#define OSOF_DMIC_PCM 99
#define OSOF_NOT_RUN 1

// Memory the HDA controller reads or writes. With a DMA adapter it is a
// common buffer and La is the device (logical) address, which is what the
// IOMMU expects; without one it is contiguous memory and La is physical.
typedef struct _OSOF_DMA_BUF {
    PVOID Va;
    PHYSICAL_ADDRESS La;
    ULONG Alloc;   // page rounded
    BOOLEAN Common;
} OSOF_DMA_BUF;

typedef struct _OSOF_CONTEXT {
    PDEVICE_OBJECT Pdo;
    BOOLEAN HaveBus;
    ADSP_BUS_INTERFACE Bus;
    ADSP_PCI_BAR HdaBar;
    ADSP_PCI_BAR AdspBar;
    PUCHAR Ppcap;
    ADSP_NHLT_INFO Nhlt;
    BOOLEAN PoweredD0;
    BOOLEAN GprocEnabled;

    // DMA adapter of the HDA PCI function (from the bus' PCI interface)
    PDMA_ADAPTER Dma;
    LONG DmaBuffers;          // common buffers still allocated
    BOOLEAN DmaPutPending;    // put the adapter when the last one goes
    KMUTEX DmaLock;
    ULONG DmaStopTimeouts;    // host DMA that did not stop in time

    // code loader
    HANDLE ClStream;
    OSOF_DMA_BUF ClBuf;
    UINT8 ClTag;

    struct sof_dsp Dsp;
    LONG IpcPing;  // result of the post-boot IPC round trip (1 = not run)

    // topology (Tplg points into TplgFile, keep both)
    PVOID TplgFile;
    ULONG TplgFileSize;
    struct sof_tplg *Tplg;
    LONG TplgStatus;          // 1 = not run
    struct sof_pipe SpkPipe;   // PCM 0 playback, SSP1 -> MAX98357A
    LONG SpkPipeStatus;        // 1 = not run
    struct sof_pipe HpPipe;    // PCM 1 playback, SSP2 -> DA7219
    LONG HpPipeStatus;
    struct sof_pipe HsMicPipe; // PCM 1 capture, DA7219 -> SSP2
    LONG HsMicPipeStatus;
    struct sof_pipe DmicPipe;  // PCM 99 capture, DMIC
    LONG DmicPipeStatus;
    NTSTATUS BootStatus;
    KMUTEX IpcLock;            // serialises IPC + stream control after boot
    POSOF_STREAM ActiveRender;
    POSOF_STREAM ActiveCapture;
    BOOLEAN EndpointsInstalled;
    NTSTATUS EndpointStatus;
    NTSTATUS CaptureEndpointStatus;
    ULONG StreamStarts;
    ULONG CaptureStarts;
    ULONG LastCapturePeak;
    LONG StreamLastError;

    // sleep / wake (PortCls adapter power management)
    BOOLEAN Suspended;         // DSP powered down for a device low-power state
    BOOLEAN PowerRegistered;
    ULONG Suspends;
    ULONG Resumes;
    LONG ResumeStatus;         // last wake: 0 ok, NTSTATUS or SOF error

    // headset jack
    POSOF_JACK Jack;
    ULONG JackType;            // OSOF_JACK_* bits, changed under IpcLock
    ULONG JackEvents;

    // boot log, NUL separated lines (REG_MULTI_SZ is built from it)
    KSPIN_LOCK LogLock;
    char Log[OSOF_LOG_SIZE];
    ULONG LogLen;
} OSOF_CONTEXT, *POSOF_CONTEXT;

static POSOF_CONTEXT GetContext(PDEVICE_OBJECT Fdo)
{
    return (POSOF_CONTEXT)((PUCHAR)Fdo->DeviceExtension + PORT_CLASS_DEVICE_EXTENSION_SIZE);
}

// ---------------------------------------------------------------------------
// Logging (DbgPrint + in-memory log that ends up in the registry)
// ---------------------------------------------------------------------------

static void LogLine(POSOF_CONTEXT ctx, const char *line)
{
    DbgPrintEx(DPFLTR_IHVAUDIO_ID, DPFLTR_ERROR_LEVEL, "opensof: %s\n", line);
    size_t len = strlen(line);
    KIRQL irql;
    KeAcquireSpinLock(&ctx->LogLock, &irql);
    if (ctx->LogLen + len + 2 < OSOF_LOG_SIZE) {
        RtlCopyMemory(&ctx->Log[ctx->LogLen], line, len);
        ctx->LogLen += (ULONG)len;
        ctx->Log[ctx->LogLen++] = '\0';
    }
    KeReleaseSpinLock(&ctx->LogLock, irql);
}

static void Logf(POSOF_CONTEXT ctx, const char *fmt, ...)
{
    char line[192];
    va_list ap;
    va_start(ap, fmt);
    RtlStringCbVPrintfA(line, sizeof(line), fmt, ap);
    va_end(ap);
    LogLine(ctx, line);
}

// ---------------------------------------------------------------------------
// Registry diagnostics: HKLM\SYSTEM\CurrentControlSet\Enum\<instance>\Device Parameters
// ---------------------------------------------------------------------------

static void RegSetString(HANDLE key, PCWSTR name, const char *ascii)
{
    WCHAR buf[128];
    ULONG i = 0;
    for (; ascii[i] && i < 127; i++)
        buf[i] = (WCHAR)(UCHAR)ascii[i];
    buf[i] = L'\0';
    UNICODE_STRING us;
    RtlInitUnicodeString(&us, name);
    ZwSetValueKey(key, &us, 0, REG_SZ, buf, (i + 1) * sizeof(WCHAR));
}

static void RegSetDword(HANDLE key, PCWSTR name, ULONG value)
{
    UNICODE_STRING us;
    RtlInitUnicodeString(&us, name);
    ZwSetValueKey(key, &us, 0, REG_DWORD, &value, sizeof(value));
}

// DWORD from the device's Device Parameters key, or `def`.
static ULONG RegGetDword(POSOF_CONTEXT ctx, PCWSTR name, ULONG def)
{
    HANDLE key = NULL;
    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(ctx->Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_READ, &key)))
        return def;
    UNICODE_STRING us;
    RtlInitUnicodeString(&us, name);
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    ULONG len = 0;
    ULONG v = def;
    if (NT_SUCCESS(ZwQueryValueKey(key, &us, KeyValuePartialInformation, buf, sizeof(buf), &len))) {
        PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
        if (info->Type == REG_DWORD && info->DataLength == sizeof(ULONG))
            v = *(const ULONG *)info->Data;
    }
    ZwClose(key);
    return v;
}

static void WriteDiagnostics(POSOF_CONTEXT ctx, NTSTATUS bootStatus)
{
    HANDLE key = NULL;
    NTSTATUS status = IoOpenDeviceRegistryKey(ctx->Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE, &key);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVAUDIO_ID, DPFLTR_ERROR_LEVEL, "opensof: cannot open device key %x\n", status);
        return;
    }

    const struct sof_dsp *dsp = &ctx->Dsp;
    char tmp[96];

    RegSetString(key, L"OpenSofBootStage", sof_stage_name(dsp->stage));
    RegSetDword(key, L"OpenSofBootStatus", (ULONG)bootStatus);
    RegSetDword(key, L"OpenSofSofError", (ULONG)dsp->last_error);
    RegSetDword(key, L"OpenSofRomStatus", dsp->last_rom_status);
    RegSetDword(key, L"OpenSofRomError", dsp->last_rom_error);
    RegSetDword(key, L"OpenSofBootAttempts", dsp->boot_attempts);
    RegSetDword(key, L"OpenSofIpcPing", (ULONG)ctx->IpcPing);
    RegSetDword(key, L"OpenSofTplgStatus", (ULONG)ctx->TplgStatus);
    RegSetDword(key, L"OpenSofSpeakerPipe", (ULONG)ctx->SpkPipeStatus);
    RegSetDword(key, L"OpenSofSpeakerPipeMsgs", ctx->SpkPipe.msgs_sent);
    RegSetDword(key, L"OpenSofHeadphonePipe", (ULONG)ctx->HpPipeStatus);
    RegSetDword(key, L"OpenSofHeadsetMicPipe", (ULONG)ctx->HsMicPipeStatus);
    RegSetDword(key, L"OpenSofDmicPipe", (ULONG)ctx->DmicPipeStatus);
    RegSetDword(key, L"OpenSofEndpoints", (ULONG)ctx->EndpointStatus);
    RegSetDword(key, L"OpenSofCaptureEndpoint", (ULONG)ctx->CaptureEndpointStatus);
    RegSetDword(key, L"OpenSofJackDevice", OsofJackConnected(ctx->Jack) ? 1 : 0);
    RegSetDword(key, L"OpenSofJackType", ctx->JackType);
    RegSetDword(key, L"OpenSofJackEvents", ctx->JackEvents);
    RegSetDword(key, L"OpenSofCaptureStarts", ctx->CaptureStarts);
    RegSetDword(key, L"OpenSofCapturePeak", ctx->LastCapturePeak);
    RegSetDword(key, L"OpenSofDmaAdapter", ctx->Dma ? 1 : 0);
    RegSetDword(key, L"OpenSofSuspends", ctx->Suspends);
    RegSetDword(key, L"OpenSofResumes", ctx->Resumes);
    RegSetDword(key, L"OpenSofResumeStatus", (ULONG)ctx->ResumeStatus);
    RegSetDword(key, L"OpenSofDmaStopTimeouts", ctx->DmaStopTimeouts);
    RegSetDword(key, L"OpenSofStreamStarts", ctx->StreamStarts);
    RegSetDword(key, L"OpenSofStreamLastError", (ULONG)ctx->StreamLastError);
    if (ctx->Tplg && ctx->TplgStatus == SOF_OK) {
        RtlStringCbPrintfA(tmp, sizeof(tmp), "%u widgets, %u routes, %u pcms, %u links",
                           ctx->Tplg->num_widgets, ctx->Tplg->num_routes, ctx->Tplg->num_pcms,
                           ctx->Tplg->num_links);
        RegSetString(key, L"OpenSofTplg", tmp);
    } else {
        RegSetString(key, L"OpenSofTplg", "");
    }
    if (ctx->SpkPipeStatus != SOF_OK && ctx->SpkPipeStatus != OSOF_NOT_RUN) {
        RtlStringCbPrintfA(tmp, sizeof(tmp), "cmd %08x at %s", ctx->SpkPipe.failed_cmd,
                           ctx->SpkPipe.failed_name);
        RegSetString(key, L"OpenSofSpeakerPipeFailed", tmp);
    } else {
        RegSetString(key, L"OpenSofSpeakerPipeFailed", "");
    }
    if (dsp->booted) {
        const struct sof_ipc_fw_version *v = &dsp->fw_ready.version;
        char tag[7];
        RtlCopyMemory(tag, v->tag, 6);
        tag[6] = '\0';
        RtlStringCbPrintfA(tmp, sizeof(tmp), "%u.%u.%u build %u (%s) ABI %u.%u.%u", v->major, v->minor,
                           v->micro, v->build, tag, SOF_ABI_VERSION_MAJOR(v->abi_version),
                           SOF_ABI_VERSION_MINOR(v->abi_version), SOF_ABI_VERSION_PATCH(v->abi_version));
        RegSetString(key, L"OpenSofFirmwareVersion", tmp);
    }

    // log as REG_MULTI_SZ (copied under the lock: other threads append)
    PWCHAR wlog = (PWCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, (OSOF_LOG_SIZE + 1) * sizeof(WCHAR), OSOF_POOL_TAG);
    if (wlog) {
        KIRQL irql;
        KeAcquireSpinLock(&ctx->LogLock, &irql);
        ULONG n = ctx->LogLen;
        for (ULONG i = 0; i < n; i++)
            wlog[i] = (WCHAR)(UCHAR)ctx->Log[i];
        KeReleaseSpinLock(&ctx->LogLock, irql);
        wlog[n] = L'\0';
        SIZE_T wcount = (SIZE_T)n + 1;
        UNICODE_STRING us;
        RtlInitUnicodeString(&us, L"OpenSofBootLog");
        ZwSetValueKey(key, &us, 0, REG_MULTI_SZ, wlog, (ULONG)(wcount * sizeof(WCHAR)));
        ExFreePoolWithTag(wlog, OSOF_POOL_TAG);
    }
    ZwClose(key);
}

// ---------------------------------------------------------------------------
// Bus interface
// ---------------------------------------------------------------------------

static NTSTATUS QueryBusInterface(POSOF_CONTEXT ctx)
{
    KEVENT event;
    IO_STATUS_BLOCK iosb;
    KeInitializeEvent(&event, NotificationEvent, FALSE);

    // Ask the PDO (the sklhdaudbus child) directly; it answers through
    // WdfDeviceAddQueryInterface.
    PDEVICE_OBJECT target = ctx->Pdo;
    ObReferenceObject(target);
    PIRP irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, target, NULL, 0, NULL, &event, &iosb);
    if (!irp) {
        ObDereferenceObject(target);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;

    RtlZeroMemory(&ctx->Bus, sizeof(ctx->Bus));
    PIO_STACK_LOCATION sl = IoGetNextIrpStackLocation(irp);
    sl->MinorFunction = IRP_MN_QUERY_INTERFACE;
    sl->Parameters.QueryInterface.InterfaceType = &GUID_ADSP_BUS_INTERFACE;
    sl->Parameters.QueryInterface.Size = sizeof(ADSP_BUS_INTERFACE);
    sl->Parameters.QueryInterface.Version = ADSP_BUS_INTERFACE_VERSION;
    sl->Parameters.QueryInterface.Interface = (PINTERFACE)&ctx->Bus;
    sl->Parameters.QueryInterface.InterfaceSpecificData = NULL;

    NTSTATUS status = IoCallDriver(target, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }
    ObDereferenceObject(target);

    if (NT_SUCCESS(status) && (ctx->Bus.Size < sizeof(ADSP_BUS_INTERFACE) || !ctx->Bus.GetResources))
        status = STATUS_NOT_SUPPORTED;
    return status;
}

// ---------------------------------------------------------------------------
// HAL for the portable SOF core
// ---------------------------------------------------------------------------

static uint32_t HalRead32(void *c, uint32_t off)
{
    POSOF_CONTEXT ctx = (POSOF_CONTEXT)c;
    if (off + 4 > ctx->AdspBar.Len)
        return 0xFFFFFFFF;
    return READ_REGISTER_ULONG((volatile ULONG *)(ctx->AdspBar.Base.baseptr + off));
}

static void HalWrite32(void *c, uint32_t off, uint32_t v)
{
    POSOF_CONTEXT ctx = (POSOF_CONTEXT)c;
    if (off + 4 > ctx->AdspBar.Len)
        return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(ctx->AdspBar.Base.baseptr + off), v);
}

static void HalDelayUs(void *c, uint32_t us)
{
    UNREFERENCED_PARAMETER(c);
    if (us <= 1000) {
        KeStallExecutionProcessor(us);
    } else {
        LARGE_INTEGER t;
        t.QuadPart = -(LONGLONG)us * 10;
        KeDelayExecutionThread(KernelMode, FALSE, &t);
    }
}

static void HalLog(void *c, const char *line)
{
    LogLine((POSOF_CONTEXT)c, line);
}

// ---------------------------------------------------------------------------
// DMA memory + host DMA stop
// ---------------------------------------------------------------------------

static void DmaGetAdapter(POSOF_CONTEXT ctx, BUS_INTERFACE_STANDARD *pci)
{
    KeWaitForSingleObject(&ctx->DmaLock, Executive, KernelMode, FALSE, NULL);
    if (ctx->Dma) {
        ctx->DmaPutPending = FALSE;  // restarted before the old buffers went
    } else if (RegGetDword(ctx, L"OpenSofDmaApi", 1) == 0) {
        Logf(ctx, "dma: adapter disabled by OpenSofDmaApi=0, using physical addresses");
    } else if (!pci->GetDmaAdapter) {
        Logf(ctx, "dma: bus gave no PCI interface, using physical addresses");
    } else {
        DEVICE_DESCRIPTION dd;
        RtlZeroMemory(&dd, sizeof(dd));
        dd.Version = DEVICE_DESCRIPTION_VERSION2;
        dd.Master = TRUE;
        dd.ScatterGather = TRUE;
        dd.Dma32BitAddresses = TRUE;  // keep buffers below 4 GB like the bus does
        dd.InterfaceType = PCIBus;
        dd.MaximumLength = 0x400000;
        ULONG regs = 0;
        ctx->Dma = pci->GetDmaAdapter(pci->Context, &dd, &regs);
        Logf(ctx, "dma: adapter %p (%u map registers)", ctx->Dma, regs);
    }
    KeReleaseMutex(&ctx->DmaLock, FALSE);
}

static void DmaPutAdapter(POSOF_CONTEXT ctx)
{
    KeWaitForSingleObject(&ctx->DmaLock, Executive, KernelMode, FALSE, NULL);
    if (ctx->Dma) {
        if (ctx->DmaBuffers) {
            ctx->DmaPutPending = TRUE;
        } else {
            ctx->Dma->DmaOperations->PutDmaAdapter(ctx->Dma);
            ctx->Dma = NULL;
        }
    }
    KeReleaseMutex(&ctx->DmaLock, FALSE);
}

static NTSTATUS DmaAlloc(POSOF_CONTEXT ctx, ULONG size, OSOF_DMA_BUF *b)
{
    RtlZeroMemory(b, sizeof(*b));
    ULONG alloc = (ULONG)ROUND_TO_PAGES(size);
    KeWaitForSingleObject(&ctx->DmaLock, Executive, KernelMode, FALSE, NULL);
    if (ctx->Dma && !ctx->DmaPutPending) {
        b->Va = ctx->Dma->DmaOperations->AllocateCommonBuffer(ctx->Dma, alloc, &b->La, TRUE);
        if (b->Va) {
            b->Common = TRUE;
            ctx->DmaBuffers++;
        } else {
            Logf(ctx, "dma: common buffer of %u bytes failed, using contiguous memory", alloc);
        }
    }
    KeReleaseMutex(&ctx->DmaLock, FALSE);
    if (!b->Va) {
        PHYSICAL_ADDRESS low, high, boundary;
        low.QuadPart = 0;
        high.QuadPart = 0xFFFFFFFF;
        boundary.QuadPart = 0;
        b->Va = MmAllocateContiguousMemorySpecifyCache(alloc, low, high, boundary, MmCached);
        if (!b->Va)
            return STATUS_INSUFFICIENT_RESOURCES;
        b->La = MmGetPhysicalAddress(b->Va);
    }
    RtlZeroMemory(b->Va, alloc);
    b->Alloc = alloc;
    return STATUS_SUCCESS;
}

static void DmaFree(POSOF_CONTEXT ctx, OSOF_DMA_BUF *b)
{
    if (!b->Va)
        return;
    if (b->Common) {
        KeWaitForSingleObject(&ctx->DmaLock, Executive, KernelMode, FALSE, NULL);
        ctx->Dma->DmaOperations->FreeCommonBuffer(ctx->Dma, b->Alloc, b->La, b->Va, TRUE);
        if (--ctx->DmaBuffers == 0 && ctx->DmaPutPending) {
            ctx->Dma->DmaOperations->PutDmaAdapter(ctx->Dma);
            ctx->Dma = NULL;
            ctx->DmaPutPending = FALSE;
        }
        KeReleaseMutex(&ctx->DmaLock, FALSE);
    } else {
        MmFreeContiguousMemory(b->Va);
    }
    RtlZeroMemory(b, sizeof(*b));
}

// Clearing RUN only asks the stream to stop; the controller can still be
// moving its last burst. Wait for RUN to read back 0 before the memory it
// points at is reused (HDA spec 3.3.35; Linux polls the same bit).
// The bus hides its stream index, so find the stream by tag in the
// input (capture) or output (render) stream range.
static void HdaWaitStopped(POSOF_CONTEXT ctx, BOOLEAN capture, UINT8 tag)
{
    PUCHAR hda = ctx->HdaBar.Base.baseptr;
    if (!hda || !tag)
        return;
    USHORT gcap = READ_REGISTER_USHORT((PUSHORT)hda);
    ULONG iss = (gcap >> 8) & 0xF, oss = (gcap >> 12) & 0xF;
    ULONG first = capture ? 0 : iss, count = capture ? iss : oss;
    for (ULONG i = first; i < first + count; i++) {
        ULONG off = 0x80 + i * 0x20;
        if (ctx->HdaBar.Len && off + 0x20 > ctx->HdaBar.Len)
            break;
        PUCHAR sd = hda + off;
        ULONG ctl = READ_REGISTER_ULONG((PULONG)sd);
        if (((ctl >> 20) & 0xF) != tag || !(ctl & 2))
            continue;
        ULONG t = 0;
        while ((READ_REGISTER_UCHAR(sd) & 2) && t < 2000) {
            KeStallExecutionProcessor(5);
            t++;
        }
        if (READ_REGISTER_UCHAR(sd) & 2) {
            ctx->DmaStopTimeouts++;
            Logf(ctx, "dma: stream %u (tag %u) still running after 10 ms", i, tag);
        }
    }
}

static void HalClCleanup(void *c);

static int HalClPrepare(void *c, const void *fw, uint32_t size, uint32_t *streamTag)
{
    POSOF_CONTEXT ctx = (POSOF_CONTEXT)c;
    if (!NT_SUCCESS(DmaAlloc(ctx, size, &ctx->ClBuf))) {
        Logf(ctx, "cl: cannot allocate %u bytes of DMA memory", size);
        return SOF_ERR_NOMEM;
    }
    RtlCopyMemory(ctx->ClBuf.Va, fw, size);

    HDAUDIO_STREAM_FORMAT fmt;
    RtlZeroMemory(&fmt, sizeof(fmt));
    fmt.SampleRate = 48000;  // with 32-bit/1ch this is HDA format 0x40
    fmt.ValidBitsPerSample = 32;
    fmt.ContainerSize = 32;
    fmt.NumberOfChannels = 1;

    UINT8 tag = 0;
    NTSTATUS status = ctx->Bus.GetRenderStream(ctx->Bus.Context, fmt, &ctx->ClStream, &tag);
    if (!NT_SUCCESS(status)) {
        Logf(ctx, "cl: GetRenderStream failed %08x", status);
        ctx->ClStream = NULL;
        ctx->ClTag = 0;
        HalClCleanup(c);
        return SOF_ERR_IO;
    }

    PADSP_BDL_ENTRY bdl = NULL;
    status = ctx->Bus.PrepareDSP(ctx->Bus.Context, ctx->ClStream, size, 2, (PVOID *)&bdl);
    if (!NT_SUCCESS(status) || !bdl) {
        Logf(ctx, "cl: PrepareDSP failed %08x", status);
        HalClCleanup(c);
        return SOF_ERR_IO;
    }
    ctx->ClTag = tag;

    // two BDL entries covering the buffer (HDA needs at least two);
    // the split point is kept 128-byte aligned
    PHYSICAL_ADDRESS pa = ctx->ClBuf.La;
    ULONG first = (size / 2) & ~127u;
    if (first == 0)
        first = size;
    ULONG second = size - first;
    bdl[0].lowAddr = pa.LowPart;
    bdl[0].highAddr = (UINT32)pa.HighPart;
    bdl[0].len = first;
    bdl[0].ioc = second ? 0 : 1;
    PHYSICAL_ADDRESS pa2;
    pa2.QuadPart = pa.QuadPart + first;
    bdl[1].lowAddr = pa2.LowPart;
    bdl[1].highAddr = (UINT32)pa2.HighPart;
    bdl[1].len = second;
    bdl[1].ioc = 1;
    KeMemoryBarrier();

    if (ctx->Bus.DSPEnableSPIB)
        ctx->Bus.DSPEnableSPIB(ctx->Bus.Context, ctx->ClStream, size);

    Logf(ctx, "cl: buffer %s %08x%08x size %u split %u/%u tag %u", ctx->ClBuf.Common ? "la" : "pa",
         (ULONG)pa.HighPart, pa.LowPart, size, first, second, tag);
    *streamTag = tag;
    return SOF_OK;
}

static int HalClTrigger(void *c, int start)
{
    POSOF_CONTEXT ctx = (POSOF_CONTEXT)c;
    if (!ctx->ClStream)
        return SOF_ERR_IO;
    ctx->Bus.TriggerDSP(ctx->Bus.Context, ctx->ClStream, start ? TRUE : FALSE);
    if (!start)
        HdaWaitStopped(ctx, FALSE, ctx->ClTag);
    return SOF_OK;
}

static void HalClCleanup(void *c)
{
    POSOF_CONTEXT ctx = (POSOF_CONTEXT)c;
    if (ctx->ClStream) {
        ctx->Bus.TriggerDSP(ctx->Bus.Context, ctx->ClStream, FALSE);
        HdaWaitStopped(ctx, FALSE, ctx->ClTag);
        if (ctx->Bus.DSPDisableSPIB)
            ctx->Bus.DSPDisableSPIB(ctx->Bus.Context, ctx->ClStream);
        ctx->Bus.CleanupDSP(ctx->Bus.Context, ctx->ClStream);
        NTSTATUS status = ctx->Bus.FreeStream(ctx->Bus.Context, ctx->ClStream);
        if (!NT_SUCCESS(status))
            Logf(ctx, "cl: FreeStream failed %08x", status);
        ctx->ClStream = NULL;
        ctx->ClTag = 0;
    }
    DmaFree(ctx, &ctx->ClBuf);
}

// ---------------------------------------------------------------------------
// Firmware file
// ---------------------------------------------------------------------------

static NTSTATUS LoadFile(POSOF_CONTEXT ctx, PCWSTR name, PVOID *data, ULONG *size)
{
    WCHAR path[260];
    RtlStringCbCopyW(path, sizeof(path), OSOF_FW_DIR);
    RtlStringCbCatW(path, sizeof(path), name);

    UNICODE_STRING us;
    RtlInitUnicodeString(&us, path);
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    HANDLE h;
    IO_STATUS_BLOCK iosb;
    NTSTATUS status = ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                                   FILE_SHARE_READ, FILE_OPEN,
                                   FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(status)) {
        Logf(ctx, "cannot open %ws: %08x", path, status);
        return status;
    }

    FILE_STANDARD_INFORMATION info;
    status = ZwQueryInformationFile(h, &iosb, &info, sizeof(info), FileStandardInformation);
    if (!NT_SUCCESS(status) || info.EndOfFile.QuadPart <= 0 || info.EndOfFile.QuadPart > 8 * 1024 * 1024) {
        Logf(ctx, "bad size for %ws: %08x", path, status);
        ZwClose(h);
        return NT_SUCCESS(status) ? STATUS_INVALID_IMAGE_FORMAT : status;
    }

    ULONG len = (ULONG)info.EndOfFile.QuadPart;
    PVOID buf = ExAllocatePool2(POOL_FLAG_PAGED, len, OSOF_POOL_TAG);
    if (!buf) {
        ZwClose(h);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    LARGE_INTEGER offset;
    offset.QuadPart = 0;
    status = ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, len, &offset, NULL);
    ZwClose(h);
    if (!NT_SUCCESS(status) || iosb.Information != len) {
        Logf(ctx, "read of %ws failed: %08x", path, status);
        ExFreePoolWithTag(buf, OSOF_POOL_TAG);
        return NT_SUCCESS(status) ? STATUS_END_OF_FILE : status;
    }
    *data = buf;
    *size = len;
    return STATUS_SUCCESS;
}

// ---------------------------------------------------------------------------
// Start / stop
// ---------------------------------------------------------------------------

static void SetGprocen(POSOF_CONTEXT ctx, BOOLEAN enable)
{
    if (!ctx->Ppcap)
        return;
    volatile ULONG *ppctl = (volatile ULONG *)(ctx->Ppcap + ADSP_PP_PPCTL);
    ULONG v = READ_REGISTER_ULONG(ppctl);
    if (enable)
        v |= ADSP_PPCTL_GPROCEN;
    else
        v &= ~(ADSP_PPCTL_GPROCEN | ADSP_PPCTL_PIE);
    WRITE_REGISTER_ULONG(ppctl, v);
    ctx->GprocEnabled = enable;
}

// ---------------------------------------------------------------------------
// Topology + speaker pipeline
// ---------------------------------------------------------------------------

static const char *IpcName(uint32_t cmd)
{
    switch (cmd) {
    case SOF_IPC_GLB_TPLG_MSG | SOF_IPC_TPLG_PIPE_NEW: return "PIPE_NEW";
    case SOF_IPC_GLB_TPLG_MSG | SOF_IPC_TPLG_PIPE_COMPLETE: return "PIPE_COMPLETE";
    case SOF_IPC_GLB_TPLG_MSG | SOF_IPC_TPLG_PIPE_FREE: return "PIPE_FREE";
    case SOF_IPC_GLB_TPLG_MSG | SOF_IPC_TPLG_COMP_NEW: return "COMP_NEW";
    case SOF_IPC_GLB_TPLG_MSG | SOF_IPC_TPLG_COMP_FREE: return "COMP_FREE";
    case SOF_IPC_GLB_TPLG_MSG | SOF_IPC_TPLG_COMP_CONNECT: return "COMP_CONNECT";
    case SOF_IPC_GLB_TPLG_MSG | SOF_IPC_TPLG_BUFFER_NEW: return "BUFFER_NEW";
    case SOF_IPC_GLB_TPLG_MSG | SOF_IPC_TPLG_BUFFER_FREE: return "BUFFER_FREE";
    case SOF_IPC_GLB_DAI_MSG | SOF_IPC_DAI_CONFIG: return "DAI_CONFIG";
    case SOF_IPC_GLB_STREAM_MSG | SOF_IPC_STREAM_PCM_PARAMS: return "PCM_PARAMS";
    case SOF_IPC_GLB_STREAM_MSG | SOF_IPC_STREAM_PCM_FREE: return "PCM_FREE";
    case SOF_IPC_GLB_STREAM_MSG | SOF_IPC_STREAM_TRIG_START: return "TRIG_START";
    case SOF_IPC_GLB_STREAM_MSG | SOF_IPC_STREAM_TRIG_STOP: return "TRIG_STOP";
    case SOF_IPC_GLB_STREAM_MSG | SOF_IPC_STREAM_TRIG_PAUSE: return "TRIG_PAUSE";
    case SOF_IPC_GLB_STREAM_MSG | SOF_IPC_STREAM_TRIG_RELEASE: return "TRIG_RELEASE";
    default: return "?";
    }
}

// sof_pipe send hook: one IPC, logged with what it was and what came back
static int PipeSend(void *c, const void *msg, uint32_t size)
{
    POSOF_CONTEXT ctx = (POSOF_CONTEXT)c;
    struct sof_ipc_cmd_hdr h;
    RtlCopyMemory(&h, msg, sizeof(h));
    uint32_t id = 0;
    if (size >= 12)
        RtlCopyMemory(&id, (const UCHAR *)msg + 8, sizeof(id));
    int ret = sof_ipc3_tx(&ctx->Dsp, msg, size, NULL, 0, 100000);
    Logf(ctx, "  %s (%08x) size %u id %u -> %d", IpcName(h.cmd), h.cmd, size, id, ret);
    return ret;
}

static void SetUpPipe(POSOF_CONTEXT ctx, struct sof_pipe *p, LONG *status, uint32_t pcmId, uint32_t dir,
                      const char *what)
{
    const struct sof_tplg_pcm *pcm = sof_tplg_find_pcm(ctx->Tplg, pcmId);
    Logf(ctx, "%s pipeline: pcm %u '%s'", what, pcmId, pcm ? pcm->pcm_name : "(missing)");
    // The Windows endpoint is stereo and the firmware wants the PCM channel
    // count to match the enabled mics: use one PDM controller (2 mics).
    // OpenSofDmicPdm (Device Parameters) picks which one, default 0.
    struct sof_pipe_opts opts;
    RtlZeroMemory(&opts, sizeof(opts));
    opts.dmic_max_pdm = 1;
    opts.dmic_first_pdm = RegGetDword(ctx, L"OpenSofDmicPdm", 0);
    *status = sof_pipe_setup_pcm_ex(p, ctx->Tplg, pcmId, dir, CAVS_CORES_NUM, &opts, PipeSend, ctx);
    if (*status != SOF_OK) {
        Logf(ctx, "%s pipeline failed: %d (cmd %08x at %s)", what, *status, p->failed_cmd, p->failed_name);
        return;
    }
    if (p->dai_type == SOF_DAI_INTEL_SSP) {
        const struct sof_ipc_dai_ssp_params *ssp = &p->dai_config.ssp;
        Logf(ctx, "%s pipeline %u ready: host comp %u, SSP%u fmt %04x, %u Hz, %u x %u bit, bclk %u", what,
             p->pipeline_id, p->host_comp_id, p->dai_index, p->dai_config.format, ssp->fsync_rate, ssp->tdm_slots,
             ssp->tdm_slot_width, ssp->bclk_rate);
    } else {
        const struct sof_ipc_dai_dmic_params *d = &p->dai_config.dmic;
        Logf(ctx, "%s pipeline %u ready: host comp %u, DMIC%u %u Hz, PDM %u (of %u), %u mics, clk %u-%u", what,
             p->pipeline_id, p->host_comp_id, p->dai_index, d->fifo_fs, d->pdm[0].id, d->num_pdm_active,
             p->dai_channels, d->pdmclk_min, d->pdmclk_max);
    }
}

static void BuildPipes(POSOF_CONTEXT ctx);

static void SetUpPipelines(POSOF_CONTEXT ctx)
{
    if (ctx->IpcPing != 0) {
        Logf(ctx, "skipping topology: IPC ping failed");
        return;
    }

    NTSTATUS status = LoadFile(ctx, OSOF_TPLG_NAME, &ctx->TplgFile, &ctx->TplgFileSize);
    if (!NT_SUCCESS(status)) {
        ctx->TplgStatus = SOF_ERR_NODEV;
        return;
    }
    ctx->Tplg = (struct sof_tplg *)ExAllocatePool2(POOL_FLAG_PAGED, sizeof(struct sof_tplg), OSOF_POOL_TAG);
    if (!ctx->Tplg) {
        ctx->TplgStatus = SOF_ERR_NOMEM;
        return;
    }
    ctx->TplgStatus = sof_tplg_parse(ctx->Tplg, ctx->TplgFile, ctx->TplgFileSize);
    if (ctx->TplgStatus != SOF_OK) {
        Logf(ctx, "topology parse failed: %d", ctx->TplgStatus);
        return;
    }
    Logf(ctx, "topology: %u widgets, %u routes, %u pcms, %u links", ctx->Tplg->num_widgets,
         ctx->Tplg->num_routes, ctx->Tplg->num_pcms, ctx->Tplg->num_links);
    BuildPipes(ctx);
}

// Create the four pipelines in a freshly booted DSP (boot and wake).
static void BuildPipes(POSOF_CONTEXT ctx)
{
    RtlZeroMemory(&ctx->SpkPipe, sizeof(ctx->SpkPipe));
    RtlZeroMemory(&ctx->HpPipe, sizeof(ctx->HpPipe));
    RtlZeroMemory(&ctx->HsMicPipe, sizeof(ctx->HsMicPipe));
    RtlZeroMemory(&ctx->DmicPipe, sizeof(ctx->DmicPipe));
    SetUpPipe(ctx, &ctx->SpkPipe, &ctx->SpkPipeStatus, OSOF_SPEAKER_PCM, SOF_IPC_STREAM_PLAYBACK, "speaker");
    SetUpPipe(ctx, &ctx->HpPipe, &ctx->HpPipeStatus, OSOF_HEADSET_PCM, SOF_IPC_STREAM_PLAYBACK, "headphone");
    SetUpPipe(ctx, &ctx->HsMicPipe, &ctx->HsMicPipeStatus, OSOF_HEADSET_PCM, SOF_IPC_STREAM_CAPTURE,
              "headset mic");
    SetUpPipe(ctx, &ctx->DmicPipe, &ctx->DmicPipeStatus, OSOF_DMIC_PCM, SOF_IPC_STREAM_CAPTURE, "internal mic");
}

// ---------------------------------------------------------------------------
// Amp control: CoolStar's codec/amp drivers listen on a kernel callback
// ---------------------------------------------------------------------------

// CoolStar codec/amp drivers listen on this callback (see max98357a)
typedef enum { CsEpDSP, CsEpSpeaker, CsEpHeadphone, CsEpMicArray, CsEpMicJack } CS_EP_TYPE;
typedef enum { CsEpRegister, CsEpStart, CsEpStop, CsEpOverrideFormat } CS_EP_REQUEST;
typedef struct {
    UINT32 argSz;
    CS_EP_TYPE endpointType;
    CS_EP_REQUEST endpointRequest;
    union {
        struct {
            UINT16 channels, frequency, bitsPerSample, validBitsPerSample;
            BOOL force32BitOutputContainer;
        } formatOverride;
    };
} CS_AUDIO_ARG;

static void CsAudioNotify(POSOF_CONTEXT ctx, CS_EP_TYPE type, CS_EP_REQUEST req)
{
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attr;
    PCALLBACK_OBJECT cb = NULL;
    RtlInitUnicodeString(&name, L"\\CallBack\\CsAudioCallbackAPI");
    InitializeObjectAttributes(&attr, &name, OBJ_KERNEL_HANDLE | OBJ_OPENIF | OBJ_CASE_INSENSITIVE, NULL, NULL);
    NTSTATUS status = ExCreateCallback(&cb, &attr, TRUE, TRUE);
    if (!NT_SUCCESS(status)) {
        Logf(ctx, "CsAudio callback unavailable: %08x", status);
        return;
    }
    CS_AUDIO_ARG arg;
    RtlZeroMemory(&arg, sizeof(arg));
    arg.argSz = sizeof(arg);
    arg.endpointType = type;
    arg.endpointRequest = req;
    ExNotifyCallback(cb, &arg, NULL);
    ObDereferenceObject(cb);
}

static int StreamIpc(POSOF_CONTEXT ctx, uint32_t cmd, uint32_t comp_id)
{
    struct sof_ipc_stream m;
    m.hdr.size = sizeof(m);
    m.hdr.cmd = SOF_IPC_GLB_STREAM_MSG | cmd;
    m.comp_id = comp_id;
    return PipeSend(ctx, &m, sizeof(m));
}

// ---------------------------------------------------------------------------
// Stream backend for the WaveRT miniports (opensof_stream.h)
//
// One render stream and one capture stream at a time. Each is bound to the
// pipeline its route picks (speakers or headphones; internal or headset
// mic) and moves to another pipeline when the jack changes.
// ---------------------------------------------------------------------------

struct _OSOF_STREAM {
    POSOF_CONTEXT Ctx;
    BOOLEAN Capture;
    struct sof_pipe *Pipe;  // pipeline the stream is bound to
    HANDLE Hda;             // bus host DMA stream
    UINT8 Tag;
    OSOF_DMA_BUF Buf;       // audio buffer (PortCls maps it through Mdl)
    PMDL Mdl;
    ULONG Size;
    BOOLEAN HaveBuffer;     // BDL programmed + PCM_PARAMS accepted
    BOOLEAN DmaRunning;
    BOOLEAN FwStarted;      // TRIG_START sent and not yet stopped
    BOOLEAN AmpOn;
    BOOLEAN Dead;           // hardware went away under us
    KSSTATE State;
};

static void LockIpc(POSOF_CONTEXT ctx)
{
    KeWaitForSingleObject(&ctx->IpcLock, Executive, KernelMode, FALSE, NULL);
}

static void UnlockIpc(POSOF_CONTEXT ctx)
{
    KeReleaseMutex(&ctx->IpcLock, FALSE);
}

static void StreamNote(POSOF_STREAM s, int err)
{
    if (err < 0)
        s->Ctx->StreamLastError = err;
}

static const char *PipeName(POSOF_CONTEXT ctx, const struct sof_pipe *p)
{
    if (p == &ctx->SpkPipe) return "speakers";
    if (p == &ctx->HpPipe) return "headphones";
    if (p == &ctx->HsMicPipe) return "headset mic";
    if (p == &ctx->DmicPipe) return "internal mic";
    return "none";
}

// Which pipeline a stream should use right now.
static struct sof_pipe *RouteFor(POSOF_CONTEXT ctx, BOOLEAN capture)
{
    if (!capture) {
        if ((ctx->JackType & OSOF_JACK_HEADPHONE) && ctx->HpPipe.complete)
            return &ctx->HpPipe;
        if (ctx->SpkPipe.complete)
            return &ctx->SpkPipe;
        return ctx->HpPipe.complete ? &ctx->HpPipe : NULL;
    }
    if ((ctx->JackType & OSOF_JACK_MICROPHONE) && ctx->HsMicPipe.complete)
        return &ctx->HsMicPipe;
    if (ctx->DmicPipe.complete)
        return &ctx->DmicPipe;
    return ctx->HsMicPipe.complete ? &ctx->HsMicPipe : NULL;
}

// PrepareDSP + BDL + PCM_PARAMS for the current buffer. Lock held.
static int StreamProgram(POSOF_STREAM s)
{
    POSOF_CONTEXT ctx = s->Ctx;
    PADSP_BDL_ENTRY bdl = NULL;
    NTSTATUS status = ctx->Bus.PrepareDSP(ctx->Bus.Context, s->Hda, s->Size, 2, (PVOID *)&bdl);
    if (!NT_SUCCESS(status) || !bdl) {
        Logf(ctx, "stream: PrepareDSP failed %08x", status);
        return SOF_ERR_IO;
    }
    ULONG half = s->Size / 2;
    for (ULONG b = 0; b < 2; b++) {
        PHYSICAL_ADDRESS e;
        e.QuadPart = s->Buf.La.QuadPart + (LONGLONG)b * half;
        bdl[b].lowAddr = e.LowPart;
        bdl[b].highAddr = (UINT32)e.HighPart;
        bdl[b].len = half;
        bdl[b].ioc = 1;
    }
    KeMemoryBarrier();

    struct sof_ipc_pcm_params pp;
    RtlZeroMemory(&pp, sizeof(pp));
    pp.hdr.size = sizeof(pp);
    pp.hdr.cmd = SOF_IPC_GLB_STREAM_MSG | SOF_IPC_STREAM_PCM_PARAMS;
    pp.comp_id = s->Pipe->host_comp_id;
    pp.params.hdr.size = sizeof(pp.params);
    pp.params.buffer.pages = (s->Size + PAGE_SIZE - 1) / PAGE_SIZE;
    pp.params.buffer.size = s->Size;
    pp.params.direction = s->Capture ? SOF_IPC_STREAM_CAPTURE : SOF_IPC_STREAM_PLAYBACK;
    pp.params.frame_fmt = SOF_IPC_FRAME_S16_LE;
    pp.params.buffer_fmt = SOF_IPC_BUFFER_INTERLEAVED;
    pp.params.rate = OSOF_RATE;
    pp.params.stream_tag = s->Tag;
    pp.params.channels = OSOF_CHANNELS;
    pp.params.sample_valid_bytes = OSOF_BITS / 8;
    pp.params.sample_container_bytes = OSOF_BITS / 8;
    pp.params.host_period_bytes = half;
    pp.params.no_stream_position = 1;
    struct sof_ipc_pcm_params_reply rep;
    RtlZeroMemory(&rep, sizeof(rep));
    int ret = sof_ipc3_tx(&ctx->Dsp, &pp, sizeof(pp), &rep, sizeof(rep), 100000);
    Logf(ctx, "stream: PCM_PARAMS %s tag %u size %u -> %d", PipeName(ctx, s->Pipe), s->Tag, s->Size, ret);
    if (ret < 0) {
        ctx->Bus.CleanupDSP(ctx->Bus.Context, s->Hda);
        return ret;
    }
    s->HaveBuffer = TRUE;
    return SOF_OK;
}

// Undo StreamProgram. Lock held.
static void StreamUnprogram(POSOF_STREAM s)
{
    POSOF_CONTEXT ctx = s->Ctx;
    if (!s->HaveBuffer)
        return;
    StreamNote(s, StreamIpc(ctx, SOF_IPC_STREAM_PCM_FREE, s->Pipe->host_comp_id));
    ctx->Bus.CleanupDSP(ctx->Bus.Context, s->Hda);
    s->HaveBuffer = FALSE;
}

// Stop everything that is moving. Lock held.
static void StreamHalt(POSOF_STREAM s)
{
    POSOF_CONTEXT ctx = s->Ctx;
    if (s->DmaRunning || s->FwStarted)
        Logf(ctx, "stream: halt %s at dma pos %u", s->Capture ? "capture" : "render",
             (s->HaveBuffer && s->Size && ctx->Bus.StreamPosition)
                 ? ctx->Bus.StreamPosition(ctx->Bus.Context, s->Hda) % s->Size : 0);
    if (s->FwStarted) {
        StreamNote(s, StreamIpc(ctx, SOF_IPC_STREAM_TRIG_STOP, s->Pipe->host_comp_id));
        s->FwStarted = FALSE;
    }
    if (s->DmaRunning) {
        ctx->Bus.TriggerDSP(ctx->Bus.Context, s->Hda, FALSE);
        HdaWaitStopped(ctx, s->Capture, s->Tag);
        s->DmaRunning = FALSE;
    }
    if (s->AmpOn) {
        CsAudioNotify(ctx, CsEpSpeaker, CsEpStop);
        s->AmpOn = FALSE;
    }
}

// Start (or resume) moving data. Lock held, buffer programmed.
static int StreamRun(POSOF_STREAM s)
{
    POSOF_CONTEXT ctx = s->Ctx;
    if (!s->AmpOn && s->Pipe == &ctx->SpkPipe) {
        CsAudioNotify(ctx, CsEpSpeaker, CsEpStart);
        s->AmpOn = TRUE;
    }
    // host DMA first, then the firmware (as Linux does for both directions)
    ctx->Bus.TriggerDSP(ctx->Bus.Context, s->Hda, TRUE);
    s->DmaRunning = TRUE;
    if (s->FwStarted)
        return StreamIpc(ctx, SOF_IPC_STREAM_TRIG_RELEASE, s->Pipe->host_comp_id);
    int ret = StreamIpc(ctx, SOF_IPC_STREAM_TRIG_START, s->Pipe->host_comp_id);
    if (ret == SOF_OK) {
        s->FwStarted = TRUE;
        if (s->Capture)
            ctx->CaptureStarts++;
        else
            ctx->StreamStarts++;
    }
    return ret;
}

// Move a stream to the pipeline its route wants now. Lock held.
static void StreamReroute(POSOF_STREAM s)
{
    POSOF_CONTEXT ctx = s->Ctx;
    struct sof_pipe *to = RouteFor(ctx, s->Capture);
    if (s->Dead || !to || to == s->Pipe)
        return;
    Logf(ctx, "stream: %s -> %s (state %d)", PipeName(ctx, s->Pipe), PipeName(ctx, to), s->State);
    BOOLEAN hadBuffer = s->HaveBuffer;
    StreamHalt(s);
    StreamUnprogram(s);
    s->Pipe = to;
    int ret = SOF_OK;
    if (hadBuffer)
        ret = StreamProgram(s);
    if (ret == SOF_OK && hadBuffer && s->State == KSSTATE_RUN)
        ret = StreamRun(s);
    StreamNote(s, ret);
}

// Grab an HDA host DMA stream from the bus. The bus switches the stream to
// the DSP here (PPCTL.PROCEN), and only here.
static NTSTATUS StreamGetHda(POSOF_STREAM s)
{
    POSOF_CONTEXT ctx = s->Ctx;
    HDAUDIO_STREAM_FORMAT fmt;
    RtlZeroMemory(&fmt, sizeof(fmt));
    fmt.SampleRate = OSOF_RATE;
    fmt.ValidBitsPerSample = OSOF_BITS;
    fmt.ContainerSize = OSOF_BITS;
    fmt.NumberOfChannels = OSOF_CHANNELS;
    if (s->Capture)
        return ctx->Bus.GetCaptureStream(ctx->Bus.Context, fmt, &s->Hda, &s->Tag);
    return ctx->Bus.GetRenderStream(ctx->Bus.Context, fmt, &s->Hda, &s->Tag);
}

NTSTATUS OsofStreamOpen(PVOID adapter, BOOLEAN capture, POSOF_STREAM *out)
{
    POSOF_CONTEXT ctx = (POSOF_CONTEXT)adapter;
    *out = NULL;
    POSOF_STREAM s = (POSOF_STREAM)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*s), OSOF_POOL_TAG);
    if (!s)
        return STATUS_INSUFFICIENT_RESOURCES;
    s->Ctx = ctx;
    s->Capture = capture;
    s->State = KSSTATE_STOP;

    LockIpc(ctx);
    POSOF_STREAM *slot = capture ? &ctx->ActiveCapture : &ctx->ActiveRender;
    NTSTATUS status = STATUS_DEVICE_NOT_READY;
    s->Pipe = RouteFor(ctx, capture);
    if (*slot) {
        status = STATUS_DEVICE_BUSY;
    } else if (ctx->HaveBus && ctx->Dsp.booted && s->Pipe) {
        status = StreamGetHda(s);
        if (NT_SUCCESS(status))
            *slot = s;
    }
    Logf(ctx, "stream: open %s %s -> %08x (tag %u)", capture ? "capture" : "render", PipeName(ctx, s->Pipe),
         status, s->Tag);
    UnlockIpc(ctx);

    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(s, OSOF_POOL_TAG);
        return status;
    }
    *out = s;
    return STATUS_SUCCESS;
}

// Drop the buffer: stop DMA, PCM_FREE, then free the memory. Lock held.
static void StreamDropBuffer(POSOF_STREAM s)
{
    if (!s->Dead) {
        StreamHalt(s);
        StreamUnprogram(s);
    }
    if (s->Mdl) {
        IoFreeMdl(s->Mdl);
        s->Mdl = NULL;
    }
    DmaFree(s->Ctx, &s->Buf);
    s->Size = 0;
}

NTSTATUS OsofStreamAllocBuffer(POSOF_STREAM s, ULONG size, PMDL *mdl)
{
    POSOF_CONTEXT ctx = s->Ctx;
    *mdl = NULL;
    LockIpc(ctx);
    StreamDropBuffer(s);
    if (s->Dead) {
        UnlockIpc(ctx);
        return STATUS_DEVICE_NOT_READY;
    }
    NTSTATUS status = DmaAlloc(ctx, size, &s->Buf);
    if (NT_SUCCESS(status)) {
        s->Mdl = IoAllocateMdl(s->Buf.Va, s->Buf.Alloc, FALSE, FALSE, NULL);
        if (s->Mdl)
            MmBuildMdlForNonPagedPool(s->Mdl);
        else
            status = STATUS_INSUFFICIENT_RESOURCES;
    }
    int ret = SOF_ERR_NOMEM;
    if (NT_SUCCESS(status)) {
        s->Size = size;
        ret = ctx->Suspended ? SOF_OK : StreamProgram(s);  // wake programs it
        if (ret != SOF_OK)
            status = STATUS_DEVICE_NOT_READY;
    }
    Logf(ctx, "stream: %s buffer %u bytes at %s %08x%08x -> %d", s->Capture ? "capture" : "render", size,
         s->Buf.Common ? "la" : "pa", (ULONG)s->Buf.La.HighPart, s->Buf.La.LowPart, ret);
    StreamNote(s, ret);
    if (NT_SUCCESS(status))
        *mdl = s->Mdl;
    else
        StreamDropBuffer(s);
    UnlockIpc(ctx);
    return status;
}

void OsofStreamFreeBuffer(POSOF_STREAM s)
{
    POSOF_CONTEXT ctx = s->Ctx;
    LockIpc(ctx);
    StreamDropBuffer(s);
    UnlockIpc(ctx);
}

NTSTATUS OsofStreamSetState(POSOF_STREAM s, KSSTATE state)
{
    POSOF_CONTEXT ctx = s->Ctx;
    int ret = SOF_OK;

    LockIpc(ctx);
    if (s->Dead) {
        UnlockIpc(ctx);
        return state == KSSTATE_STOP ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
    }
    if (ctx->Suspended) {
        // hardware is off: remember the state, OsofPowerUp applies it
        s->State = state;
        UnlockIpc(ctx);
        return STATUS_SUCCESS;
    }
    switch (state) {
    case KSSTATE_RUN:
        ret = s->HaveBuffer ? StreamRun(s) : SOF_ERR_INVAL;
        break;

    case KSSTATE_PAUSE:
        if (s->State == KSSTATE_RUN && s->FwStarted) {
            // firmware first, then the host DMA
            ret = StreamIpc(ctx, SOF_IPC_STREAM_TRIG_PAUSE, s->Pipe->host_comp_id);
            ctx->Bus.TriggerDSP(ctx->Bus.Context, s->Hda, FALSE);
            HdaWaitStopped(ctx, s->Capture, s->Tag);
            s->DmaRunning = FALSE;
        }
        break;

    case KSSTATE_STOP:
        if (s->FwStarted || s->DmaRunning) {
            StreamHalt(s);
            // rewind: a fresh BDL/PCM_PARAMS puts the position back to 0
            if (s->HaveBuffer) {
                StreamUnprogram(s);
                ret = StreamProgram(s);
            }
        }
        break;

    default:  // ACQUIRE
        break;
    }
    if (ret == SOF_OK)
        s->State = state;
    StreamNote(s, ret);
    UnlockIpc(ctx);

    if (ret != SOF_OK)
        WriteDiagnostics(ctx, ctx->BootStatus);
    return ret == SOF_OK ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

ULONG OsofStreamPosition(POSOF_STREAM s)
{
    POSOF_CONTEXT ctx = s->Ctx;
    if (s->Dead || !s->HaveBuffer || !s->Size || !ctx->Bus.StreamPosition)
        return 0;
    return ctx->Bus.StreamPosition(ctx->Bus.Context, s->Hda) % s->Size;
}

void OsofStreamNotePeak(POSOF_STREAM s, ULONG peak)
{
    POSOF_CONTEXT ctx = s->Ctx;
    ctx->LastCapturePeak = peak;
    Logf(ctx, "stream: %s %s peak sample %u (of 32767)", s->Capture ? "capture" : "render",
         PipeName(ctx, s->Pipe), peak);
}

// Release bus resources of a stream. Lock held.
static void StreamRelease(POSOF_STREAM s)
{
    POSOF_CONTEXT ctx = s->Ctx;
    if (s->Dead)
        return;
    StreamHalt(s);
    StreamUnprogram(s);
    ctx->Bus.FreeStream(ctx->Bus.Context, s->Hda);
    s->Dead = TRUE;
}

void OsofStreamClose(POSOF_STREAM s)
{
    POSOF_CONTEXT ctx = s->Ctx;
    LockIpc(ctx);
    StreamRelease(s);
    StreamDropBuffer(s);
    if (ctx->ActiveRender == s)
        ctx->ActiveRender = NULL;
    if (ctx->ActiveCapture == s)
        ctx->ActiveCapture = NULL;
    Logf(ctx, "stream: closed %s (starts so far %u/%u, last error %d)", s->Capture ? "capture" : "render",
         ctx->StreamStarts, ctx->CaptureStarts, ctx->StreamLastError);
    UnlockIpc(ctx);
    WriteDiagnostics(ctx, ctx->BootStatus);
    ExFreePoolWithTag(s, OSOF_POOL_TAG);
}

// ---------------------------------------------------------------------------
// Sleep / wake
//
// In a device low-power state the bus powers the controller down: the DSP
// loses its firmware and pipelines and the HDA stream registers (BDL
// address included) are reset. Starting a stream after wake without
// reprogramming would let the host DMA fetch a BDL from address 0 and
// write wherever that points. So: on the way down stop and unprogram the
// streams and power the DSP off; on the way up boot it again, rebuild the
// pipelines and reprogram (and restart) the streams.
// ---------------------------------------------------------------------------

static NTSTATUS DspStartFirmware(POSOF_CONTEXT ctx);

void OsofPowerDown(PVOID adapter)
{
    POSOF_CONTEXT ctx = (POSOF_CONTEXT)adapter;
    LockIpc(ctx);
    if (ctx->Suspended || !ctx->HaveBus || !ctx->Dsp.booted) {
        UnlockIpc(ctx);
        return;
    }
    Logf(ctx, "power: going to sleep");
    POSOF_STREAM streams[] = {ctx->ActiveRender, ctx->ActiveCapture};
    for (ULONG i = 0; i < ARRAYSIZE(streams); i++) {
        if (streams[i] && !streams[i]->Dead) {
            StreamHalt(streams[i]);
            StreamUnprogram(streams[i]);
        }
    }
    sof_dsp_power_down(&ctx->Dsp);
    HalClCleanup(ctx);
    if (ctx->GprocEnabled)
        SetGprocen(ctx, FALSE);
    if (ctx->PoweredD0) {
        ctx->Bus.SetDSPPowerState(ctx->Bus.Context, PowerDeviceD3);
        ctx->PoweredD0 = FALSE;
    }
    // the pipelines died with the firmware
    RtlZeroMemory(&ctx->SpkPipe, sizeof(ctx->SpkPipe));
    RtlZeroMemory(&ctx->HpPipe, sizeof(ctx->HpPipe));
    RtlZeroMemory(&ctx->HsMicPipe, sizeof(ctx->HsMicPipe));
    RtlZeroMemory(&ctx->DmicPipe, sizeof(ctx->DmicPipe));
    ctx->Suspended = TRUE;
    ctx->Suspends++;
    UnlockIpc(ctx);
    WriteDiagnostics(ctx, ctx->BootStatus);
}

void OsofPowerUp(PVOID adapter)
{
    POSOF_CONTEXT ctx = (POSOF_CONTEXT)adapter;
    LockIpc(ctx);
    if (!ctx->Suspended) {
        UnlockIpc(ctx);
        return;
    }
    // keep the boot log readable: start over when it is getting full
    if (ctx->LogLen > OSOF_LOG_SIZE * 3 / 4) {
        KIRQL irql;
        KeAcquireSpinLock(&ctx->LogLock, &irql);
        ctx->LogLen = 0;
        KeReleaseSpinLock(&ctx->LogLock, irql);
        Logf(ctx, "(log restarted)");
    }
    Logf(ctx, "power: waking up (wake %u)", ctx->Resumes + 1);
    NTSTATUS status = DspStartFirmware(ctx);
    LONG result = status;
    if (NT_SUCCESS(status)) {
        if (ctx->IpcPing != 0)
            result = ctx->IpcPing;
        else if (!ctx->Tplg || ctx->TplgStatus != SOF_OK)
            result = SOF_ERR_NODEV;
        else
            BuildPipes(ctx);
    }
    ctx->Suspended = FALSE;
    ctx->Resumes++;
    ctx->ResumeStatus = result;

    POSOF_STREAM streams[] = {ctx->ActiveRender, ctx->ActiveCapture};
    for (ULONG i = 0; i < ARRAYSIZE(streams); i++) {
        POSOF_STREAM s = streams[i];
        if (!s || s->Dead)
            continue;
        // The controller reset of the sleep cleared PPCTL.PROCEN, which
        // hands the stream to the DSP; the bus only sets it when a stream
        // is handed out. Without it the firmware's host DMA never moves and
        // IPC wedges. Give the stream back and take it again.
        ctx->Bus.FreeStream(ctx->Bus.Context, s->Hda);
        NTSTATUS gs = StreamGetHda(s);
        if (!NT_SUCCESS(gs)) {
            Logf(ctx, "power: cannot get %s stream back: %08x", s->Capture ? "capture" : "render", gs);
            s->Dead = TRUE;
            continue;
        }
        struct sof_pipe *to = RouteFor(ctx, s->Capture);
        if (to)
            s->Pipe = to;
        if (result != 0 || !s->Buf.Va || !s->Size || !s->Pipe || !s->Pipe->complete)
            continue;
        int ret = StreamProgram(s);
        if (ret == SOF_OK && s->State == KSSTATE_RUN)
            ret = StreamRun(s);
        Logf(ctx, "power: %s stream back on %s (state %d) -> %d", s->Capture ? "capture" : "render",
             PipeName(ctx, s->Pipe), s->State, ret);
        StreamNote(s, ret);
    }
    Logf(ctx, "power: awake, result %d, ppctl %08x", result,
         ctx->Ppcap ? READ_REGISTER_ULONG((volatile ULONG *)(ctx->Ppcap + ADSP_PP_PPCTL)) : 0);
    UnlockIpc(ctx);
    WriteDiagnostics(ctx, ctx->BootStatus);
}

// ---------------------------------------------------------------------------
// Jack
// ---------------------------------------------------------------------------

static void JackLog(PVOID c, const char *line)
{
    LogLine((POSOF_CONTEXT)c, line);
}

static void JackChanged(PVOID c, ULONG type)
{
    POSOF_CONTEXT ctx = (POSOF_CONTEXT)c;
    LockIpc(ctx);
    ctx->JackType = type;
    ctx->JackEvents++;
    if (ctx->ActiveRender)
        StreamReroute(ctx->ActiveRender);
    if (ctx->ActiveCapture)
        StreamReroute(ctx->ActiveCapture);
    UnlockIpc(ctx);
    WriteDiagnostics(ctx, ctx->BootStatus);
}

static void FreeTopology(POSOF_CONTEXT ctx)
{
    if (ctx->Dsp.booted) {
        struct sof_pipe *pipes[] = {&ctx->DmicPipe, &ctx->HsMicPipe, &ctx->HpPipe, &ctx->SpkPipe};
        for (ULONG i = 0; i < ARRAYSIZE(pipes); i++)
            if (pipes[i]->pipeline_created)
                sof_pipe_free(pipes[i], PipeSend, ctx);
    }
    if (ctx->Tplg) {
        ExFreePoolWithTag(ctx->Tplg, OSOF_POOL_TAG);
        ctx->Tplg = NULL;
    }
    if (ctx->TplgFile) {
        ExFreePoolWithTag(ctx->TplgFile, OSOF_POOL_TAG);
        ctx->TplgFile = NULL;
    }
}

static NTSTATUS BootDsp(POSOF_CONTEXT ctx)
{
    NTSTATUS status = QueryBusInterface(ctx);
    if (!NT_SUCCESS(status)) {
        Logf(ctx, "ADSP bus interface not available (%08x). Is sklhdaudbus installed?", status);
        return status;
    }
    ctx->HaveBus = TRUE;
    Logf(ctx, "bus interface v%u, controller dev id %04x", ctx->Bus.Version, ctx->Bus.CtlrDevId);

    BUS_INTERFACE_STANDARD pciCfg;
    RtlZeroMemory(&pciCfg, sizeof(pciCfg));
    PVOID ppcap = NULL;
    status = ctx->Bus.GetResources(ctx->Bus.Context, &ctx->HdaBar, &ctx->AdspBar, &ppcap, &ctx->Nhlt, &pciCfg);
    if (!NT_SUCCESS(status) || !ctx->AdspBar.Base.Base || !ppcap) {
        Logf(ctx, "GetResources failed %08x (adsp bar %p, ppcap %p)", status, ctx->AdspBar.Base.Base, ppcap);
        return NT_SUCCESS(status) ? STATUS_DEVICE_CONFIGURATION_ERROR : status;
    }
    ctx->Ppcap = (PUCHAR)ppcap;
    DmaGetAdapter(ctx, &pciCfg);
    Logf(ctx, "HDA BAR len %x, ADSP BAR len %x", ctx->HdaBar.Len, ctx->AdspBar.Len);
    if (ctx->AdspBar.Len == 0) {
        // GLK's ADSP BAR is 1 MB; the bus may not record the length
        ctx->AdspBar.Len = 0x100000;
        Logf(ctx, "ADSP BAR length unknown, assuming %x", ctx->AdspBar.Len);
    }

    if (ctx->Nhlt.nhlt && ctx->Nhlt.nhltSz >= 4) {
        const UINT32 magic = *(const UINT32 *)ctx->Nhlt.nhlt;
        if (magic == ADSP_SOFTPLG_MAGIC && ctx->Nhlt.nhltSz >= sizeof(ADSP_SOF_TPLG)) {
            PADSP_SOF_TPLG t = (PADSP_SOF_TPLG)ctx->Nhlt.nhlt;
            char spk[33], hp[33], dmic[33];
            RtlCopyMemory(spk, t->speaker_tplg, 32);
            RtlCopyMemory(hp, t->hp_tplg, 32);
            RtlCopyMemory(dmic, t->dmic_tplg, 32);
            spk[32] = hp[32] = dmic[32] = '\0';
            Logf(ctx, "ACPI SOF topology hints: speaker '%s' hp '%s' dmic '%s'", spk, hp, dmic);
        } else {
            Logf(ctx, "ACPI NHLT present, %u bytes, magic %08x", (ULONG)ctx->Nhlt.nhltSz, magic);
        }
    } else {
        Logf(ctx, "no NHLT / topology hints from ACPI");
    }

    status = DspStartFirmware(ctx);
    if (!NT_SUCCESS(status))
        return status;
    SetUpPipelines(ctx);
    return STATUS_SUCCESS;
}

// Power the DSP up, boot SOF and ping it (boot and wake).
static NTSTATUS DspStartFirmware(POSOF_CONTEXT ctx)
{
    NTSTATUS status = ctx->Bus.SetDSPPowerState(ctx->Bus.Context, PowerDeviceD0);
    if (!NT_SUCCESS(status)) {
        Logf(ctx, "SetDSPPowerState(D0) failed %08x", status);
        return status;
    }
    ctx->PoweredD0 = TRUE;

    SetGprocen(ctx, TRUE);

    PVOID fw = NULL;
    ULONG fwSize = 0;
    status = LoadFile(ctx, L"sof-glk.ri", &fw, &fwSize);
    if (!NT_SUCCESS(status))
        return status;

    struct sof_hal hal;
    RtlZeroMemory(&hal, sizeof(hal));
    hal.ctx = ctx;
    hal.read32 = HalRead32;
    hal.write32 = HalWrite32;
    hal.delay_us = HalDelayUs;
    hal.log = HalLog;
    hal.cl_prepare = HalClPrepare;
    hal.cl_trigger = HalClTrigger;
    hal.cl_cleanup = HalClCleanup;
    sof_dsp_init(&ctx->Dsp, &hal);

    Logf(ctx, "pre-boot: adspcs %08x ppctl %08x rom_status %08x", HalRead32(ctx, CAVS_REG_ADSPCS),
         READ_REGISTER_ULONG((volatile ULONG *)(ctx->Ppcap + ADSP_PP_PPCTL)),
         HalRead32(ctx, CAVS_SRAM_REG_ROM_STATUS));

    int ret = sof_dsp_boot(&ctx->Dsp, fw, fwSize);
    ExFreePoolWithTag(fw, OSOF_POOL_TAG);

    if (ret != SOF_OK) {
        Logf(ctx, "SOF boot failed: %d at stage %s", ret, sof_stage_name(ctx->Dsp.stage));
        return STATUS_DEVICE_NOT_READY;
    }

    // Prove the host->DSP->host IPC path with a harmless message: the
    // firmware answers PM_CTX_SIZE with an empty success reply.
    struct sof_ipc_cmd_hdr ping;
    ping.size = sizeof(ping);
    ping.cmd = SOF_IPC_GLB_PM_MSG | SOF_IPC_PM_CTX_SIZE;
    struct sof_ipc_reply reply;
    RtlZeroMemory(&reply, sizeof(reply));
    ctx->IpcPing = sof_ipc3_tx(&ctx->Dsp, &ping, sizeof(ping), &reply, sizeof(reply), 100000);
    Logf(ctx, "IPC ping: result %d, reply cmd %08x size %u", ctx->IpcPing, reply.hdr.cmd, reply.hdr.size);
    return STATUS_SUCCESS;
}

static void StopDsp(POSOF_CONTEXT ctx)
{
    if (ctx->Jack) {
        OsofJackStop(ctx->Jack);
        ctx->Jack = NULL;
    }
    LockIpc(ctx);
    if (ctx->ActiveRender)
        StreamRelease(ctx->ActiveRender);
    if (ctx->ActiveCapture)
        StreamRelease(ctx->ActiveCapture);
    UnlockIpc(ctx);
    FreeTopology(ctx);
    if (!ctx->HaveBus)
        return;
    if (ctx->Dsp.hal.read32 && !ctx->Suspended)
        sof_dsp_power_down(&ctx->Dsp);
    ctx->Suspended = FALSE;
    HalClCleanup(ctx);
    if (ctx->GprocEnabled)
        SetGprocen(ctx, FALSE);
    if (ctx->PoweredD0) {
        ctx->Bus.SetDSPPowerState(ctx->Bus.Context, PowerDeviceD3);
        ctx->PoweredD0 = FALSE;
    }
    DmaPutAdapter(ctx);
    if (ctx->Bus.InterfaceDereference)
        ctx->Bus.InterfaceDereference(ctx->Bus.Context);
    ctx->HaveBus = FALSE;
}

static NTSTATUS StartDevice(PDEVICE_OBJECT DeviceObject, PIRP Irp, PRESOURCELIST ResourceList)
{
    PAGED_CODE();

    POSOF_CONTEXT ctx = GetContext(DeviceObject);
    ctx->LogLen = 0;
    ctx->IpcPing = OSOF_NOT_RUN;
    ctx->TplgStatus = OSOF_NOT_RUN;
    ctx->SpkPipeStatus = OSOF_NOT_RUN;
    ctx->HpPipeStatus = OSOF_NOT_RUN;
    ctx->HsMicPipeStatus = OSOF_NOT_RUN;
    ctx->DmicPipeStatus = OSOF_NOT_RUN;
    ctx->EndpointStatus = OSOF_NOT_RUN;
    if (!ctx->EndpointsInstalled)
        ctx->CaptureEndpointStatus = OSOF_NOT_RUN;
    ctx->StreamStarts = 0;
    ctx->CaptureStarts = 0;
    ctx->StreamLastError = 0;
    ctx->JackType = 0;
    ctx->JackEvents = 0;
    ctx->Suspended = FALSE;
    ctx->Suspends = 0;
    ctx->Resumes = 0;
    ctx->ResumeStatus = 0;
    RtlZeroMemory(&ctx->SpkPipe, sizeof(ctx->SpkPipe));
    RtlZeroMemory(&ctx->HpPipe, sizeof(ctx->HpPipe));
    RtlZeroMemory(&ctx->HsMicPipe, sizeof(ctx->HsMicPipe));
    RtlZeroMemory(&ctx->DmicPipe, sizeof(ctx->DmicPipe));
    Logf(ctx, "OpenSOF Audio " OSOF_VERSION " starting");

    NTSTATUS bootStatus = BootDsp(ctx);
    ctx->BootStatus = bootStatus;

    BOOLEAN haveRender = ctx->SpkPipeStatus == SOF_OK || ctx->HpPipeStatus == SOF_OK;
    BOOLEAN haveCapture = ctx->DmicPipeStatus == SOF_OK || ctx->HsMicPipeStatus == SOF_OK;
    if (NT_SUCCESS(bootStatus) && haveRender && !ctx->EndpointsInstalled) {
        NTSTATUS capStatus;
        ctx->EndpointStatus = OsofInstallSubdevices(DeviceObject, Irp, ResourceList, ctx, haveCapture, &capStatus);
        ctx->EndpointsInstalled = NT_SUCCESS(ctx->EndpointStatus);
        ctx->CaptureEndpointStatus = capStatus;
        Logf(ctx, "render endpoint: %08x, capture endpoint: %08x", ctx->EndpointStatus, capStatus);
    }
    if (NT_SUCCESS(bootStatus) && !ctx->PowerRegistered) {
        NTSTATUS ps = OsofRegisterPower(DeviceObject, ctx);
        ctx->PowerRegistered = NT_SUCCESS(ps);
        Logf(ctx, "power management: %08x", ps);
    }
    if (NT_SUCCESS(bootStatus) && (ctx->HpPipeStatus == SOF_OK || ctx->HsMicPipeStatus == SOF_OK)) {
        NTSTATUS js = OsofJackStart(DeviceObject->DriverObject, JackChanged, JackLog, ctx, &ctx->Jack);
        Logf(ctx, "jack detection: %08x", js);
    }
    WriteDiagnostics(ctx, bootStatus);

    if (!NT_SUCCESS(bootStatus)) {
        // Keep the device started so the diagnostics can be read and the
        // driver can be updated without a reboot. Release the hardware.
        StopDsp(ctx);
    }
    return STATUS_SUCCESS;
}

// ---------------------------------------------------------------------------
// Driver entry / PnP
// ---------------------------------------------------------------------------

static DRIVER_ADD_DEVICE AddDevice;
static DRIVER_DISPATCH PnpHandler;
static DRIVER_UNLOAD DriverUnload;
static PDRIVER_UNLOAD g_PortclsUnload;

static NTSTATUS AddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT PhysicalDeviceObject)
{
    PAGED_CODE();
    NTSTATUS status = PcAddAdapterDevice(DriverObject, PhysicalDeviceObject, (PCPFNSTARTDEVICE)StartDevice,
                                         6, PORT_CLASS_DEVICE_EXTENSION_SIZE + sizeof(OSOF_CONTEXT));
    if (!NT_SUCCESS(status))
        return status;

    // PcAddAdapterDevice attaches the new FDO to the top of the PDO's stack
    PDEVICE_OBJECT fdo = PhysicalDeviceObject->AttachedDevice;
    while (fdo && fdo->DriverObject != DriverObject)
        fdo = fdo->AttachedDevice;
    if (!fdo)
        return STATUS_UNSUCCESSFUL;

    POSOF_CONTEXT ctx = GetContext(fdo);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Pdo = PhysicalDeviceObject;
    KeInitializeMutex(&ctx->IpcLock, 0);
    KeInitializeMutex(&ctx->DmaLock, 0);
    KeInitializeSpinLock(&ctx->LogLock);
    return STATUS_SUCCESS;
}

static NTSTATUS PnpHandler(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    switch (sl->MinorFunction) {
    case IRP_MN_STOP_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
    case IRP_MN_REMOVE_DEVICE:
        StopDsp(GetContext(DeviceObject));
        break;
    default:
        break;
    }
    return PcDispatchIrp(DeviceObject, Irp);
}

static void DriverUnload(PDRIVER_OBJECT DriverObject)
{
    if (g_PortclsUnload)
        g_PortclsUnload(DriverObject);
}

extern "C" DRIVER_INITIALIZE DriverEntry;

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    NTSTATUS status = PcInitializeAdapterDriver(DriverObject, RegistryPath, (PDRIVER_ADD_DEVICE)AddDevice);
    if (!NT_SUCCESS(status))
        return status;
    DriverObject->MajorFunction[IRP_MJ_PNP] = PnpHandler;
    g_PortclsUnload = DriverObject->DriverUnload;
    DriverObject->DriverUnload = DriverUnload;
    DbgPrintEx(DPFLTR_IHVAUDIO_ID, DPFLTR_ERROR_LEVEL, "opensof: driver loaded\n");
    return STATUS_SUCCESS;
}
