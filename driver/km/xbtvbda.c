/* SPDX-License-Identifier: GPL-2.0-only
 *
 * BDA (AVStream) driver for the Xbox One TV tuner, 045e:02d5.
 *
 * A single "network tuner" filter: antenna pin -> RF tuner node -> COFDM
 * demodulator node -> MPEG-2 transport stream output pin.
 *
 * DVB-T2 is not requested by the application: at every tune the driver tries
 * DVB-T and then DVB-T2.
 *
 * The latest requests received are logged, see xbdiag.h.
 */
#include <ntddk.h>
#include <windef.h>
#include <ks.h>
#include <ksmedia.h>
#include <bdatypes.h>
#include <bdamedia.h>
#include <bdasup.h>

#include "usb.h"
#include "xbdiag.h"
#include "../hw/xbhw.h"
#include "firmware.h"          /* bridge only; generated at build time */

/* the demodulator firmware is installed separately */
#define DEMOD_FIRMWARE_PATH  L"\\SystemRoot\\System32\\drivers\\dvb-demod-mn88472-02.fw"
#define DEMOD_FIRMWARE_MAX   8192

/* 188 * 312: about 25 ms of signal per sample */
#define TS_FRAME_BYTES  (188 * 312)
#define TS_FRAMES       32
#define NODE_RF         0
#define NODE_DEMOD      1
#define PIN_ANTENNA     0
#define PIN_TRANSPORT   1
#define DEFAULT_MULTIPLIER 1000     /* BDA frequencies in kHz */

typedef struct _XB_TUNING {
    ULONG Frequency;        /* in units of Multiplier */
    ULONG Multiplier;       /* Hz per unit */
    ULONG Bandwidth;        /* MHz */
    ULONG Plp;
    LONG  Modulation, Guard, TransmissionMode, Inversion, InnerRate;
} XB_TUNING;

typedef struct _XB_DEVICE {
    XB_USB Usb;
    struct xb_dev Hw;
    PUCHAR DemodFirmware;        /* read from file when the device starts */
    ULONG DemodFirmwareLength;
    KMUTEX Lock;                 /* serialises I2C bus and state access */
    BOOLEAN Ready;               /* chips initialised */
    BOOLEAN Removed;

    XB_TUNING Pending, Current;
    BOOLEAN PendingDirty;
    BOOLEAN InChanges;           /* between StartChanges and CommitChanges */
    BOOLEAN FrequencySet;        /* the frequency was written again, even if equal */
    BOOLEAN Locked;              /* result of the last tune */

    KSPIN_LOCK DiagLock;
    XB_DIAG_LOG Diag;
    enum xb_system System;       /* the one that locked */

    /* TS output, touched at DISPATCH_LEVEL only while the USB stream is active */
    PKSPIN Pin;
    KSPIN_LOCK SinkLock;
    ULONG Filled;
    BOOLEAN Aligned;
} XB_DEVICE;

/* ------------------------------------------------------------------ GUID -- */
#define XB_GUID(name, ...) static const GUID name = { __VA_ARGS__ }
XB_GUID(GuidCatTuner,      STATIC_KSCATEGORY_BDA_NETWORK_TUNER);
XB_GUID(GuidNodeRf,        STATIC_KSNODE_BDA_RF_TUNER);
XB_GUID(GuidNodeCofdm,     STATIC_KSNODE_BDA_COFDM_DEMODULATOR);
XB_GUID(GuidPinTransport,  STATIC_PINNAME_BDA_TRANSPORT);
XB_GUID(GuidPropTopology,  STATIC_KSPROPSETID_BdaTopology);
XB_GUID(GuidPropFrequency, STATIC_KSPROPSETID_BdaFrequencyFilter);
XB_GUID(GuidPropDemod,     STATIC_KSPROPSETID_BdaDigitalDemodulator);
XB_GUID(GuidPropStats,     STATIC_KSPROPSETID_BdaSignalStats);
XB_GUID(GuidMethodSync,    STATIC_KSMETHODSETID_BdaChangeSync);
XB_GUID(GuidMethodConfig,  STATIC_KSMETHODSETID_BdaDeviceConfiguration);
XB_GUID(GuidPropDiag,      STATIC_XB_PROPSETID_DIAG);
/* {6B1E7C52-3F0A-4D7E-9C41-8A5D2E90B7F4}: must match the INF */
XB_GUID(GuidFilterReference, 0x6b1e7c52, 0x3f0a, 0x4d7e,
        { 0x9c, 0x41, 0x8a, 0x5d, 0x2e, 0x90, 0xb7, 0xf4 });

/* -------------------------------------------------------------- hardware -- */
static VOID Lock(XB_DEVICE *dev)
{
    KeWaitForSingleObject(&dev->Lock, Executive, KernelMode, FALSE, NULL);
}

static VOID Unlock(XB_DEVICE *dev)
{
    KeReleaseMutex(&dev->Lock, FALSE);
}

static VOID Log(XB_DEVICE *dev, enum xb_event event, ULONG value, LONG status)
{
    XB_DIAG_ENTRY *entry;
    LARGE_INTEGER ticks;
    KIRQL irql;

    KeQueryTickCount(&ticks);
    KeAcquireSpinLock(&dev->DiagLock, &irql);
    entry = &dev->Diag.Entries[dev->Diag.Total++ % XB_DIAG_ENTRIES];
    entry->Event = event;
    entry->Value = value;
    entry->Status = status;
    entry->Milliseconds = (ULONG)(ticks.QuadPart * KeQueryTimeIncrement() / 10000);
    KeReleaseSpinLock(&dev->DiagLock, irql);
}

/* PASSIVE_LEVEL: copies the firmware file into non paged memory */
static NTSTATUS LoadDemodFirmware(XB_DEVICE *dev, PKSDEVICE device)
{
    UNICODE_STRING path = RTL_CONSTANT_STRING(DEMOD_FIRMWARE_PATH);
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE file;
    PUCHAR data;
    NTSTATUS status;

    if (dev->DemodFirmware)
        return STATUS_SUCCESS;
    InitializeObjectAttributes(&attributes, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                               NULL, NULL);
    status = ZwCreateFile(&file, GENERIC_READ | SYNCHRONIZE, &attributes, &io, NULL,
                          FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(status))
        return status;
    data = ExAllocatePool2(POOL_FLAG_NON_PAGED, DEMOD_FIRMWARE_MAX, XB_TAG);
    if (!data) {
        ZwClose(file);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    status = ZwReadFile(file, NULL, NULL, NULL, &io, data, DEMOD_FIRMWARE_MAX, NULL, NULL);
    ZwClose(file);
    if (NT_SUCCESS(status) && (!io.Information || io.Information >= DEMOD_FIRMWARE_MAX))
        status = STATUS_FILE_CORRUPT_ERROR;
    if (NT_SUCCESS(status))
        status = KsAddItemToObjectBag(device->Bag, data, NULL);   /* freed with the device */
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(data, XB_TAG);
        return status;
    }
    dev->DemodFirmware = data;
    dev->DemodFirmwareLength = (ULONG)io.Information;
    return STATUS_SUCCESS;
}

/* with Lock held */
static NTSTATUS InitHardware(XB_DEVICE *dev)
{
    struct xb_firmware firmware;
    int r;

    if (dev->Removed || !dev->Usb.Usbd)     /* removed or stopped */
        return STATUS_DEVICE_REMOVED;
    if (dev->Ready)
        return STATUS_SUCCESS;
    firmware.bridge = fw_bridge;
    firmware.bridge_len = sizeof(fw_bridge);
    firmware.demod = dev->DemodFirmware;
    firmware.demod_len = dev->DemodFirmwareLength;
    r = xb_open(&dev->Hw, &firmware);
    if (r < 0) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "xbtvbda: init failed (%d)\n", r);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    dev->Ready = TRUE;
    return STATUS_SUCCESS;
}

/* with Lock held: tries DVB-T and then DVB-T2 */
static VOID ApplyTuning(XB_DEVICE *dev)
{
    static const enum xb_system order[2] = { XB_DVBT, XB_DVBT2 };
    XB_TUNING *t = &dev->Current;
    unsigned int khz = (unsigned int)((ULONGLONG)t->Frequency * t->Multiplier / 1000);
    int bw = (int)t->Bandwidth, i, wait, locked = 0;

    if (bw < 5 || bw > 8)
        bw = khz < 300000 ? 7 : 8;
    dev->Locked = FALSE;
    if (!NT_SUCCESS(InitHardware(dev)))
        return;
    for (i = 0; i < 2 && !locked; i++) {
        dev->System = order[i];
        if (xb_tune(&dev->Hw, order[i], khz, bw, (int)t->Plp) < 0)
            break;
        /* measured timings: DVB-T locks within 0.5 s; in DVB-T2 an empty
         * frequency stays at state 3 and is abandoned after 0.6 s */
        for (wait = 1; wait <= (order[i] == XB_DVBT2 ? 35 : 10) && !locked; wait++) {
            int state;
            XbSleep(NULL, 100);
            if (xb_state(&dev->Hw, order[i], &state) < 0)
                return;
            locked = state >= (order[i] == XB_DVBT2 ? 13 : 9);
            if (order[i] == XB_DVBT2 && wait >= 6 && state < 5)
                break;
        }
    }
    dev->Locked = locked != 0;
    Log(dev, XB_EV_TUNE, khz, locked);
}

/* with Lock held: makes the pending values effective */
static VOID Commit(XB_DEVICE *dev)
{
    /* the same frequency requested again means "retry" if there is no lock */
    BOOLEAN retry = dev->FrequencySet && !dev->Locked;

    dev->FrequencySet = FALSE;
    if (!dev->PendingDirty && !retry)
        return;
    dev->Current = dev->Pending;
    dev->PendingDirty = FALSE;
    if (dev->Current.Frequency)
        ApplyTuning(dev);
}

/* ------------------------------------------------------------- TS output -- */
/* <= DISPATCH_LEVEL, with SinkLock: copies the bytes into the samples queued on the pin. */
static VOID FillSamples(XB_DEVICE *dev, const UCHAR *data, ULONG length)
{
    PKSSTREAM_POINTER sp;
    ULONG capacity, n;

    if (!dev->Aligned) {            /* the first sample starts at a sync byte */
        ULONG i;
        for (i = 0; i + 188 < length; i++)
            if (data[i] == 0x47 && data[i + 188] == 0x47)
                break;
        if (i + 188 >= length)
            return;
        data += i;
        length -= i;
        dev->Aligned = TRUE;
    }
    while (length) {
        sp = KsPinGetLeadingEdgeStreamPointer(dev->Pin, KSSTREAM_POINTER_STATE_LOCKED);
        if (!sp) {                  /* the reader is late: data is lost */
            dev->Filled = 0;
            dev->Aligned = FALSE;
            return;
        }
        capacity = sp->OffsetOut.Count - sp->OffsetOut.Count % 188;
        if (!sp->OffsetOut.Data || capacity <= dev->Filled) {
            dev->Filled = 0;
            KsStreamPointerUnlock(sp, TRUE);        /* TRUE: ejects the sample */
            continue;
        }
        n = min(length, capacity - dev->Filled);
        RtlCopyMemory((PUCHAR)sp->OffsetOut.Data + dev->Filled, data, n);
        dev->Filled += n;
        data += n;
        length -= n;
        if (dev->Filled == capacity) {
            sp->StreamHeader->DataUsed = dev->Filled;
            dev->Filled = 0;
            KsStreamPointerUnlock(sp, TRUE);        /* sample complete */
        } else {
            KsStreamPointerUnlock(sp, FALSE);       /* stays the leading edge */
        }
    }
}

/* USB completions may arrive on different processors */
static VOID TsSink(PVOID context, const UCHAR *data, ULONG length)
{
    XB_DEVICE *dev = context;
    KIRQL irql;

    KeAcquireSpinLock(&dev->SinkLock, &irql);
    FillSamples(dev, data, length);
    KeReleaseSpinLock(&dev->SinkLock, irql);
}

static NTSTATUS PinCreate(PKSPIN pin, PIRP irp)
{
    XB_DEVICE *dev = KsPinGetDevice(pin)->Context;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(irp);
    Lock(dev);
    status = dev->Pin ? STATUS_DEVICE_BUSY : InitHardware(dev);
    if (NT_SUCCESS(status)) {
        dev->Pin = pin;
        pin->Context = dev;
    }
    Unlock(dev);
    return status;
}

static VOID StopStreaming(XB_DEVICE *dev)
{
    if (dev->Usb.Streaming) {
        if (!dev->Removed)
            xb_streaming(&dev->Hw, 0);
        XbUsbStreamStop(&dev->Usb);
    }
}

static NTSTATUS PinClose(PKSPIN pin, PIRP irp)
{
    XB_DEVICE *dev = KsPinGetDevice(pin)->Context;

    UNREFERENCED_PARAMETER(irp);
    Lock(dev);
    if (dev->Pin == pin) {
        StopStreaming(dev);
        dev->Pin = NULL;
    }
    Unlock(dev);
    return STATUS_SUCCESS;
}

static NTSTATUS PinSetDeviceState(PKSPIN pin, KSSTATE to, KSSTATE from)
{
    XB_DEVICE *dev = pin->Context;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(from);
    Lock(dev);
    if (to == KSSTATE_RUN) {
        status = InitHardware(dev);
        if (NT_SUCCESS(status)) {
            dev->Filled = 0;
            dev->Aligned = FALSE;
            status = XbUsbStreamStart(&dev->Usb, TsSink, dev);   /* reads first */
        }
        if (NT_SUCCESS(status) && xb_streaming(&dev->Hw, 1) < 0) {
            StopStreaming(dev);
            status = STATUS_DEVICE_HARDWARE_ERROR;
        }
    } else {
        StopStreaming(dev);
    }
    Log(dev, XB_EV_PIN_STATE, to, status);
    Unlock(dev);
    return status;
}

/* TsSink pushes the data: AVStream has nothing to process */
static NTSTATUS PinProcess(PKSPIN pin)
{
    UNREFERENCED_PARAMETER(pin);
    return STATUS_PENDING;
}

/* ------------------------------------------------------ BDA properties -- */
static XB_DEVICE *DeviceFromIrp(PIRP irp)
{
    PKSFILTER filter = KsGetFilterFromIrp(irp);

    return filter ? KsFilterGetDevice(filter)->Context : NULL;
}

#define GET_HANDLER(name, type, expr)                                          \
    static NTSTATUS name(PIRP irp, PKSIDENTIFIER request, PVOID data)          \
    {                                                                          \
        XB_DEVICE *dev = DeviceFromIrp(irp);                                   \
        UNREFERENCED_PARAMETER(request);                                       \
        if (!dev)                                                              \
            return STATUS_INVALID_DEVICE_REQUEST;                              \
        *(type *)data = (type)(expr);                                          \
        irp->IoStatus.Information = sizeof(type);                              \
        return STATUS_SUCCESS;                                                 \
    }

#define SET_HANDLER(name, type, field, event)                                  \
    static NTSTATUS name(PIRP irp, PKSIDENTIFIER request, PVOID data)          \
    {                                                                          \
        XB_DEVICE *dev = DeviceFromIrp(irp);                                   \
        UNREFERENCED_PARAMETER(request);                                       \
        if (!dev)                                                              \
            return STATUS_INVALID_DEVICE_REQUEST;                              \
        Lock(dev);                                                             \
        Log(dev, event, (ULONG)*(type *)data, STATUS_SUCCESS);                 \
        if (dev->Pending.field != (type)*(type *)data) {                       \
            dev->Pending.field = *(type *)data;                                \
            dev->PendingDirty = TRUE;                                          \
        }                                                                      \
        dev->FrequencySet |= (BOOLEAN)((event) == XB_EV_SET_FREQUENCY);        \
        if (!dev->InChanges)                                                   \
            Commit(dev);                                                       \
        Unlock(dev);                                                           \
        return STATUS_SUCCESS;                                                 \
    }

GET_HANDLER(GetFrequency,  ULONG, dev->Pending.Frequency)
SET_HANDLER(SetFrequency,  ULONG, Frequency, XB_EV_SET_FREQUENCY)
GET_HANDLER(GetBandwidth,  ULONG, dev->Pending.Bandwidth)
SET_HANDLER(SetBandwidth,  ULONG, Bandwidth, XB_EV_SET_BANDWIDTH)
GET_HANDLER(GetMultiplier, ULONG, dev->Pending.Multiplier)
SET_HANDLER(SetMultiplier, ULONG, Multiplier, XB_EV_SET_MULTIPLIER)
GET_HANDLER(GetPlp,        ULONG, dev->Pending.Plp)
SET_HANDLER(SetPlp,        ULONG, Plp, XB_EV_SET_PLP)
GET_HANDLER(GetModulation, LONG,  dev->Pending.Modulation)
SET_HANDLER(SetModulation, LONG,  Modulation, XB_EV_SET_MODULATION)
GET_HANDLER(GetGuard,      LONG,  dev->Pending.Guard)
SET_HANDLER(SetGuard,      LONG,  Guard, XB_EV_SET_GUARD)
GET_HANDLER(GetXmitMode,   LONG,  dev->Pending.TransmissionMode)
SET_HANDLER(SetXmitMode,   LONG,  TransmissionMode, XB_EV_SET_XMIT_MODE)
GET_HANDLER(GetInversion,  LONG,  dev->Pending.Inversion)
SET_HANDLER(SetInversion,  LONG,  Inversion, XB_EV_SET_INVERSION)
GET_HANDLER(GetInnerRate,  LONG,  dev->Pending.InnerRate)
SET_HANDLER(SetInnerRate,  LONG,  InnerRate, XB_EV_SET_INNER_RATE)

/* values accepted and ignored: the demodulator detects everything by itself */
static NTSTATUS SetIgnored(PIRP irp, PKSIDENTIFIER request, PVOID data)
{
    XB_DEVICE *dev = DeviceFromIrp(irp);

    UNREFERENCED_PARAMETER(data);
    if (dev)
        Log(dev, XB_EV_SET_IGNORED, request->Id, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

enum { STAT_STRENGTH, STAT_QUALITY, STAT_LOCKED };

static NTSTATUS ReadStat(PIRP irp, int which, LONG *out)
{
    XB_DEVICE *dev = DeviceFromIrp(irp);
    int value = 0, locked = 0;

    if (!dev)
        return STATUS_INVALID_DEVICE_REQUEST;
    Lock(dev);
    if (dev->Ready && !dev->Removed && dev->Current.Frequency &&
        xb_locked(&dev->Hw, dev->System, &locked) >= 0 && locked) {
        if (which == STAT_LOCKED) {
            value = 1;
        } else if (which == STAT_STRENGTH) {
            xb_signal_percent(&dev->Hw, &value);
        } else {
            xb_snr_decidb(&dev->Hw, dev->System, &value);
            value = value / 3;                  /* 30 dB = 100 % */
            value = max(0, min(100, value));
        }
    }
    Unlock(dev);
    *out = value;
    return STATUS_SUCCESS;
}

static NTSTATUS GetStrength(PIRP irp, PKSIDENTIFIER request, PVOID data)
{
    UNREFERENCED_PARAMETER(request);
    irp->IoStatus.Information = sizeof(LONG);
    return ReadStat(irp, STAT_STRENGTH, data);
}

static NTSTATUS GetQuality(PIRP irp, PKSIDENTIFIER request, PVOID data)
{
    UNREFERENCED_PARAMETER(request);
    irp->IoStatus.Information = sizeof(LONG);
    return ReadStat(irp, STAT_QUALITY, data);
}

/* serves both PRESENT and LOCKED */
static NTSTATUS GetLocked(PIRP irp, PKSIDENTIFIER request, PVOID data)
{
    UNREFERENCED_PARAMETER(request);
    irp->IoStatus.Information = sizeof(BOOL);
    return ReadStat(irp, STAT_LOCKED, data);
}

/* -------------------------------------------------- demodulator tables -- */
DEFINE_KSPROPERTY_TABLE(FrequencyProperties) {
    DEFINE_KSPROPERTY_ITEM_BDA_RF_TUNER_FREQUENCY(GetFrequency, SetFrequency),
    DEFINE_KSPROPERTY_ITEM_BDA_RF_TUNER_BANDWIDTH(GetBandwidth, SetBandwidth),
    DEFINE_KSPROPERTY_ITEM_BDA_RF_TUNER_FREQUENCY_MULTIPLIER(GetMultiplier, SetMultiplier),
    DEFINE_KSPROPERTY_ITEM_BDA_RF_TUNER_POLARITY(NULL, SetIgnored),
    DEFINE_KSPROPERTY_ITEM_BDA_RF_TUNER_RANGE(NULL, SetIgnored),
    DEFINE_KSPROPERTY_ITEM_BDA_RF_TUNER_TRANSPONDER(NULL, SetIgnored)
};

DEFINE_KSPROPERTY_TABLE(DemodProperties) {
    DEFINE_KSPROPERTY_ITEM_BDA_MODULATION_TYPE(GetModulation, SetModulation),
    DEFINE_KSPROPERTY_ITEM_BDA_INNER_FEC_TYPE(NULL, SetIgnored),
    DEFINE_KSPROPERTY_ITEM_BDA_INNER_FEC_RATE(GetInnerRate, SetInnerRate),
    DEFINE_KSPROPERTY_ITEM_BDA_OUTER_FEC_TYPE(NULL, SetIgnored),
    DEFINE_KSPROPERTY_ITEM_BDA_OUTER_FEC_RATE(NULL, SetIgnored),
    DEFINE_KSPROPERTY_ITEM_BDA_SYMBOL_RATE(NULL, SetIgnored),
    DEFINE_KSPROPERTY_ITEM_BDA_SPECTRAL_INVERSION(GetInversion, SetInversion),
    DEFINE_KSPROPERTY_ITEM_BDA_GUARD_INTERVAL(GetGuard, SetGuard),
    DEFINE_KSPROPERTY_ITEM_BDA_TRANSMISSION_MODE(GetXmitMode, SetXmitMode),
    DEFINE_KSPROPERTY_ITEM_BDA_PLP_NUMBER(GetPlp, SetPlp)
};

DEFINE_KSPROPERTY_TABLE(StatProperties) {
    DEFINE_KSPROPERTY_ITEM_BDA_SIGNAL_STRENGTH(GetStrength, NULL),
    DEFINE_KSPROPERTY_ITEM_BDA_SIGNAL_QUALITY(GetQuality, NULL),
    DEFINE_KSPROPERTY_ITEM_BDA_SIGNAL_PRESENT(GetLocked, NULL),
    DEFINE_KSPROPERTY_ITEM_BDA_SIGNAL_LOCKED(GetLocked, NULL)
};

#define PROP_SET(guid, table) DEFINE_KSPROPERTY_SET(&guid, SIZEOF_ARRAY(table), table, 0, NULL)

DEFINE_KSPROPERTY_SET_TABLE(RfSets) {
    PROP_SET(GuidPropFrequency, FrequencyProperties),
    PROP_SET(GuidPropStats, StatProperties)
};
DEFINE_KSPROPERTY_SET_TABLE(DemodSets) {
    PROP_SET(GuidPropDemod, DemodProperties),
    PROP_SET(GuidPropStats, StatProperties)
};
DEFINE_KSAUTOMATION_TABLE(RfAutomation) {
    DEFINE_KSAUTOMATION_PROPERTIES(RfSets),
    DEFINE_KSAUTOMATION_METHODS_NULL,
    DEFINE_KSAUTOMATION_EVENTS_NULL
};
DEFINE_KSAUTOMATION_TABLE(DemodAutomation) {
    DEFINE_KSAUTOMATION_PROPERTIES(DemodSets),
    DEFINE_KSAUTOMATION_METHODS_NULL,
    DEFINE_KSAUTOMATION_EVENTS_NULL
};

/* ------------------------------------------------- transaction methods -- */
static NTSTATUS StartChanges(PIRP irp, PKSMETHOD method, PVOID data)
{
    XB_DEVICE *dev = DeviceFromIrp(irp);
    NTSTATUS status = BdaStartChanges(irp);

    UNREFERENCED_PARAMETER(method);
    UNREFERENCED_PARAMETER(data);
    if (NT_SUCCESS(status) && dev) {
        Lock(dev);
        dev->Pending = dev->Current;
        dev->PendingDirty = FALSE;
        dev->FrequencySet = FALSE;
        dev->InChanges = TRUE;
        Unlock(dev);
    }
    if (dev)
        Log(dev, XB_EV_START_CHANGES, 0, status);
    return status;
}

static NTSTATUS CheckChanges(PIRP irp, PKSMETHOD method, PVOID data)
{
    XB_DEVICE *dev = DeviceFromIrp(irp);
    NTSTATUS status = BdaCheckChanges(irp);

    UNREFERENCED_PARAMETER(method);
    UNREFERENCED_PARAMETER(data);
    if (dev)
        Log(dev, XB_EV_CHECK_CHANGES, 0, status);
    return status;
}

static NTSTATUS CommitChanges(PIRP irp, PKSMETHOD method, PVOID data)
{
    XB_DEVICE *dev = DeviceFromIrp(irp);
    NTSTATUS status = BdaCommitChanges(irp);

    UNREFERENCED_PARAMETER(method);
    UNREFERENCED_PARAMETER(data);
    if (dev) {
        Log(dev, XB_EV_COMMIT_CHANGES, 0, status);
        Lock(dev);
        dev->InChanges = FALSE;
        if (NT_SUCCESS(status))
            Commit(dev);
        Unlock(dev);
    }
    return status;
}

static NTSTATUS GetChangeState(PIRP irp, PKSMETHOD method, PVOID data)
{
    UNREFERENCED_PARAMETER(method);
    irp->IoStatus.Information = sizeof(BDA_CHANGE_STATE);
    return BdaGetChangeState(irp, data);
}

static NTSTATUS CreatePinFactory(PIRP irp, PKSMETHOD method, PVOID data)
{
    XB_DEVICE *dev = DeviceFromIrp(irp);
    NTSTATUS status = BdaMethodCreatePin(irp, method, data);

    if (dev)
        Log(dev, XB_EV_CREATE_PIN, 0, status);
    return status;
}

static NTSTATUS DeletePinFactory(PIRP irp, PKSMETHOD method, PVOID data)
{
    XB_DEVICE *dev = DeviceFromIrp(irp);
    NTSTATUS status = BdaMethodDeletePin(irp, method, data);

    if (dev)
        Log(dev, XB_EV_DELETE_PIN, 0, status);
    return status;
}

static NTSTATUS CreateTopology(PIRP irp, PKSMETHOD method, PVOID data)
{
    XB_DEVICE *dev = DeviceFromIrp(irp);
    NTSTATUS status = BdaMethodCreateTopology(irp, method, data);

    if (dev)
        Log(dev, XB_EV_CREATE_TOPOLOGY, 0, status);
    return status;
}

DEFINE_KSMETHOD_TABLE(SyncMethods) {
    DEFINE_KSMETHOD_ITEM_BDA_START_CHANGES(StartChanges, NULL),
    DEFINE_KSMETHOD_ITEM_BDA_CHECK_CHANGES(CheckChanges, NULL),
    DEFINE_KSMETHOD_ITEM_BDA_COMMIT_CHANGES(CommitChanges, NULL),
    DEFINE_KSMETHOD_ITEM_BDA_GET_CHANGE_STATE(GetChangeState, NULL)
};
DEFINE_KSMETHOD_TABLE(ConfigMethods) {
    DEFINE_KSMETHOD_ITEM_BDA_CREATE_PIN_FACTORY(CreatePinFactory, NULL),
    DEFINE_KSMETHOD_ITEM_BDA_DELETE_PIN_FACTORY(DeletePinFactory, NULL),
    DEFINE_KSMETHOD_ITEM_BDA_CREATE_TOPOLOGY(CreateTopology, NULL)
};
DEFINE_KSMETHOD_SET_TABLE(FilterMethodSets) {
    DEFINE_KSMETHOD_SET(&GuidMethodSync, SIZEOF_ARRAY(SyncMethods), SyncMethods, 0, NULL),
    DEFINE_KSMETHOD_SET(&GuidMethodConfig, SIZEOF_ARRAY(ConfigMethods), ConfigMethods, 0, NULL)
};

DEFINE_KSPROPERTY_TABLE(TopologyProperties) {
    DEFINE_KSPROPERTY_ITEM_BDA_NODE_TYPES(BdaPropertyNodeTypes, NULL),
    DEFINE_KSPROPERTY_ITEM_BDA_PIN_TYPES(BdaPropertyPinTypes, NULL),
    DEFINE_KSPROPERTY_ITEM_BDA_TEMPLATE_CONNECTIONS(BdaPropertyTemplateConnections, NULL),
    DEFINE_KSPROPERTY_ITEM_BDA_NODE_METHODS(BdaPropertyNodeMethods, NULL),
    DEFINE_KSPROPERTY_ITEM_BDA_NODE_PROPERTIES(BdaPropertyNodeProperties, NULL),
    DEFINE_KSPROPERTY_ITEM_BDA_NODE_EVENTS(BdaPropertyNodeEvents, NULL),
    DEFINE_KSPROPERTY_ITEM_BDA_NODE_DESCRIPTORS(BdaPropertyNodeDescriptors, NULL),
    DEFINE_KSPROPERTY_ITEM_BDA_CONTROLLING_PIN_ID(BdaPropertyGetControllingPinId, NULL)
};
static NTSTATUS GetDiagLog(PIRP irp, PKSIDENTIFIER request, PVOID data)
{
    XB_DEVICE *dev = DeviceFromIrp(irp);
    KIRQL irql;

    UNREFERENCED_PARAMETER(request);
    if (!dev)
        return STATUS_INVALID_DEVICE_REQUEST;
    KeAcquireSpinLock(&dev->DiagLock, &irql);
    RtlCopyMemory(data, &dev->Diag, sizeof(dev->Diag));
    KeReleaseSpinLock(&dev->DiagLock, irql);
    irp->IoStatus.Information = sizeof(dev->Diag);
    return STATUS_SUCCESS;
}

DEFINE_KSPROPERTY_TABLE(DiagProperties) {
    DEFINE_KSPROPERTY_ITEM(XB_PROPERTY_DIAG_LOG, GetDiagLog, sizeof(KSPROPERTY),
                           sizeof(XB_DIAG_LOG), NULL, NULL, 0, NULL, NULL, 0)
};
DEFINE_KSPROPERTY_SET_TABLE(FilterPropertySets) {
    PROP_SET(GuidPropTopology, TopologyProperties),
    PROP_SET(GuidPropDiag, DiagProperties)
};
DEFINE_KSAUTOMATION_TABLE(FilterAutomation) {
    DEFINE_KSAUTOMATION_PROPERTIES(FilterPropertySets),
    DEFINE_KSAUTOMATION_METHODS(FilterMethodSets),
    DEFINE_KSAUTOMATION_EVENTS_NULL
};

/* -------------------------------------------------------------- pin e filtro -- */
static const KSDATARANGE AntennaRange = { {
    sizeof(KSDATARANGE), 0, 0, 0,
    { STATIC_KSDATAFORMAT_TYPE_BDA_ANTENNA },
    { STATIC_KSDATAFORMAT_SUBTYPE_NONE },
    { STATIC_KSDATAFORMAT_SPECIFIER_NONE } } };

static const KSDATARANGE TransportRange = { {
    sizeof(KSDATARANGE), 0, 188, 0,
    { STATIC_KSDATAFORMAT_TYPE_STREAM },
    { STATIC_KSDATAFORMAT_SUBTYPE_BDA_MPEG2_TRANSPORT },
    { STATIC_KSDATAFORMAT_SPECIFIER_NONE } } };

static const PKSDATARANGE AntennaRanges[] = { (PKSDATARANGE)&AntennaRange };
static const PKSDATARANGE TransportRanges[] = { (PKSDATARANGE)&TransportRange };

static NTSTATUS Intersect(PVOID context, PIRP irp, PKSP_PIN pin, PKSDATARANGE caller,
                          PKSDATARANGE mine, ULONG size, PVOID data, PULONG used)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(irp);
    UNREFERENCED_PARAMETER(pin);
    UNREFERENCED_PARAMETER(caller);
    *used = sizeof(KSDATAFORMAT);
    if (!size)
        return STATUS_BUFFER_OVERFLOW;
    if (size < sizeof(KSDATAFORMAT))
        return STATUS_BUFFER_TOO_SMALL;
    RtlCopyMemory(data, mine, sizeof(KSDATAFORMAT));
    ((PKSDATAFORMAT)data)->FormatSize = sizeof(KSDATAFORMAT);
    return STATUS_SUCCESS;
}

static const KSPIN_DISPATCH TransportDispatch = {
    PinCreate, PinClose, PinProcess,
    NULL, NULL,                 /* Reset, SetDataFormat */
    PinSetDeviceState,
    NULL, NULL, NULL, NULL      /* Connect, Disconnect, Clock, Allocator */
};

DECLARE_SIMPLE_FRAMING_EX(TransportFraming, STATICGUIDOF(KSMEMORY_TYPE_KERNEL_NONPAGED),
                          KSALLOCATOR_REQUIREMENTF_SYSTEM_MEMORY |
                              KSALLOCATOR_REQUIREMENTF_PREFERENCES_ONLY,
                          TS_FRAMES, 0, TS_FRAME_BYTES, TS_FRAME_BYTES);

static const KSPIN_DESCRIPTOR_EX TemplatePins[] = {
    {   /* PIN_ANTENNA: exists only for the topology, carries no data */
        NULL, NULL,
        { 0, NULL, 0, NULL, SIZEOF_ARRAY(AntennaRanges), AntennaRanges,
          KSPIN_DATAFLOW_IN, KSPIN_COMMUNICATION_BOTH, NULL, NULL },
        /* Without DO_NOT_USE_STANDARD_TRANSPORT AVStream creates a transport for
         * this pin too and, when going to RUN, follows an already freed pointer
         * (BSOD 0x3B in ks!CKsPin::Property_ConnectionState). */
        KSPIN_FLAG_DO_NOT_USE_STANDARD_TRANSPORT | KSPIN_FLAG_DO_NOT_INITIATE_PROCESSING |
            KSPIN_FLAG_FRAMES_NOT_REQUIRED_FOR_PROCESSING | KSPIN_FLAG_FIXED_FORMAT,
        1, 0, NULL, Intersect
    },
    {   /* PIN_TRANSPORT */
        &TransportDispatch, NULL,
        { 0, NULL, 0, NULL, SIZEOF_ARRAY(TransportRanges), TransportRanges,
          KSPIN_DATAFLOW_OUT, KSPIN_COMMUNICATION_BOTH, &GuidPinTransport, &GuidPinTransport },
        KSPIN_FLAG_DO_NOT_INITIATE_PROCESSING,
        1, 0, &TransportFraming, Intersect
    }
};

static const KSNODE_DESCRIPTOR TemplateNodes[] = {
    { &RfAutomation, &GuidNodeRf, NULL },
    { &DemodAutomation, &GuidNodeCofdm, NULL }
};

static const KSTOPOLOGY_CONNECTION TemplateConnections[] = {
    { KSFILTER_NODE, PIN_ANTENNA, NODE_RF, 0 },
    { NODE_RF, 1, NODE_DEMOD, 0 },
    { NODE_DEMOD, 1, KSFILTER_NODE, PIN_TRANSPORT }
};

static NTSTATUS FilterCreate(PKSFILTER filter, PIRP irp);
static NTSTATUS FilterClose(PKSFILTER filter, PIRP irp);

static const KSFILTER_DISPATCH FilterDispatch = { FilterCreate, FilterClose, NULL, NULL };

static const GUID FilterCategories[] = { { STATIC_KSCATEGORY_BDA_NETWORK_TUNER } };

static const KSFILTER_DESCRIPTOR TemplateFilter = {
    &FilterDispatch,
    &FilterAutomation,
    KSFILTER_DESCRIPTOR_VERSION,
    0,
    &GuidFilterReference,
    DEFINE_KSFILTER_PIN_DESCRIPTORS(TemplatePins),
    DEFINE_KSFILTER_CATEGORIES(FilterCategories),
    DEFINE_KSFILTER_NODE_DESCRIPTORS(TemplateNodes),
    DEFINE_KSFILTER_CONNECTIONS(TemplateConnections),
    NULL
};

/* at first only the antenna pin exists: the network provider creates the others */
static const KSFILTER_DESCRIPTOR InitialFilter = {
    &FilterDispatch,
    &FilterAutomation,
    KSFILTER_DESCRIPTOR_VERSION,
    0,
    &GuidFilterReference,
    1, sizeof(KSPIN_DESCRIPTOR_EX), TemplatePins,
    DEFINE_KSFILTER_CATEGORIES(FilterCategories),
    0, sizeof(KSNODE_DESCRIPTOR), NULL,
    0, NULL,
    NULL
};

static const ULONG PinPairJoints[] = { 1 };    /* between RF and demodulator nodes */
static const BDA_PIN_PAIRING PinPairs[] = {
    { PIN_ANTENNA, PIN_TRANSPORT, 1, 1, 1, 1, SIZEOF_ARRAY(PinPairJoints), PinPairJoints }
};
static const BDA_FILTER_TEMPLATE BdaTemplate = { &TemplateFilter, SIZEOF_ARRAY(PinPairs), PinPairs };

static NTSTATUS FilterCreate(PKSFILTER filter, PIRP irp)
{
    UNREFERENCED_PARAMETER(irp);
    return BdaInitFilter(filter, &BdaTemplate);
}

static NTSTATUS FilterClose(PKSFILTER filter, PIRP irp)
{
    UNREFERENCED_PARAMETER(irp);
    return BdaUninitFilter(filter);
}

/* ------------------------------------------------------------ device -- */
static NTSTATUS DeviceStart(PKSDEVICE device, PIRP irp, PCM_RESOURCE_LIST translated,
                            PCM_RESOURCE_LIST untranslated)
{
    XB_DEVICE *dev = device->Context;
    PKSFILTERFACTORY factory = NULL;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(irp);
    UNREFERENCED_PARAMETER(translated);
    UNREFERENCED_PARAMETER(untranslated);

    if (!dev) {
        dev = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*dev), XB_TAG);
        if (!dev)
            return STATUS_INSUFFICIENT_RESOURCES;
        KeInitializeMutex(&dev->Lock, 0);
        KeInitializeSpinLock(&dev->SinkLock);
        KeInitializeSpinLock(&dev->DiagLock);
        status = KsAddItemToObjectBag(device->Bag, dev, NULL);
        if (!NT_SUCCESS(status)) {
            ExFreePool(dev);
            return status;
        }
        device->Context = dev;

        status = BdaCreateFilterFactoryEx(device, &InitialFilter, &BdaTemplate, &factory);
        if (NT_SUCCESS(status) && factory)
            status = BdaFilterFactoryUpdateCacheData(factory, BdaTemplate.pFilterDescriptor);
        if (!NT_SUCCESS(status))
            return status;
    }

    status = LoadDemodFirmware(dev, device);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "xbtvbda: the demodulator firmware is missing (0x%08x)\n", status);
        return status;
    }

    Lock(dev);
    dev->Removed = FALSE;
    dev->Ready = FALSE;
    dev->InChanges = FALSE;
    dev->Locked = FALSE;
    dev->Current.Multiplier = DEFAULT_MULTIPLIER;
    dev->Current.Modulation = -1;           /* *_NOT_SET */
    dev->Current.Guard = -1;
    dev->Current.TransmissionMode = -1;
    dev->Current.Inversion = -1;
    dev->Current.InnerRate = -1;
    dev->Pending = dev->Current;

    status = XbUsbOpen(&dev->Usb, device->NextDeviceObject, device->PhysicalDeviceObject);
    if (NT_SUCCESS(status)) {
        dev->Hw.io.ctx = &dev->Usb;
        dev->Hw.io.control = XbUsbControl;
        dev->Hw.io.bulk_out = XbUsbBulkOut;
        dev->Hw.io.sleep_ms = XbSleep;
        status = InitHardware(dev);
        if (!NT_SUCCESS(status))
            XbUsbClose(&dev->Usb);
    }
    Unlock(dev);
    return status;
}

static VOID DeviceShutdown(PKSDEVICE device)
{
    XB_DEVICE *dev = device->Context;

    if (!dev)
        return;
    Lock(dev);
    if (dev->Usb.Usbd) {
        StopStreaming(dev);
        if (dev->Ready && !dev->Removed)
            xb_sleep(&dev->Hw);
        XbUsbClose(&dev->Usb);
    }
    dev->Ready = FALSE;
    Unlock(dev);
}

static VOID DeviceStop(PKSDEVICE device, PIRP irp)
{
    UNREFERENCED_PARAMETER(irp);
    DeviceShutdown(device);
}

static VOID DeviceSurpriseRemoval(PKSDEVICE device, PIRP irp)
{
    XB_DEVICE *dev = device->Context;

    UNREFERENCED_PARAMETER(irp);
    if (dev)
        dev->Removed = TRUE;
}

static VOID DeviceRemove(PKSDEVICE device, PIRP irp)
{
    UNREFERENCED_PARAMETER(irp);
    DeviceShutdown(device);
}

/* After suspend the chips lose their firmware: they are initialised again at first use. */
static VOID DeviceSetPower(PKSDEVICE device, PIRP irp, DEVICE_POWER_STATE to, DEVICE_POWER_STATE from)
{
    XB_DEVICE *dev = device->Context;

    UNREFERENCED_PARAMETER(irp);
    UNREFERENCED_PARAMETER(from);
    if (dev && to != PowerDeviceD0) {
        Lock(dev);
        StopStreaming(dev);
        dev->Ready = FALSE;
        Unlock(dev);
    }
}

static const KSDEVICE_DISPATCH DeviceDispatch = {
    NULL,                       /* Add */
    DeviceStart,
    NULL,                       /* PostStart */
    NULL, NULL,                 /* QueryStop, CancelStop */
    DeviceStop,
    NULL, NULL,                 /* QueryRemove, CancelRemove */
    DeviceRemove,
    NULL,                       /* QueryCapabilities */
    DeviceSurpriseRemoval,
    NULL,                       /* QueryPower */
    DeviceSetPower,
    NULL                        /* QueryInterface */
};

static const KSDEVICE_DESCRIPTOR DeviceDescriptor = {
    &DeviceDispatch, 0, NULL, KSDEVICE_DESCRIPTOR_VERSION
};

DRIVER_INITIALIZE DriverEntry;

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry)
{
    return KsInitializeDriver(driver, registry, &DeviceDescriptor);
}
