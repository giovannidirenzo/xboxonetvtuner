/* SPDX-License-Identifier: GPL-2.0-only */
#include "usb.h"

#define XB_USB_TIMEOUT_MS 2000

static NTSTATUS SyncCompletion(PDEVICE_OBJECT Device, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Irp);
    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static VOID PrepareUrbIrp(XB_USB *Usb, PIRP Irp, PURB Urb,
                          PIO_COMPLETION_ROUTINE Routine, PVOID Context)
{
    PIO_STACK_LOCATION next = IoGetNextIrpStackLocation(Irp);

    next->MajorFunction = IRP_MJ_INTERNAL_DEVICE_CONTROL;
    next->Parameters.DeviceIoControl.IoControlCode = IOCTL_INTERNAL_USB_SUBMIT_URB;
    USBD_AssignUrbToIoStackLocation(Usb->Usbd, next, Urb);
    IoSetCompletionRoutine(Irp, Routine, Context, TRUE, TRUE, TRUE);
}

/* Sends a URB and waits; PASSIVE_LEVEL. */
static NTSTATUS SubmitUrb(XB_USB *Usb, PURB Urb)
{
    KEVENT done;
    LARGE_INTEGER timeout;
    NTSTATUS status;
    PIRP irp = IoAllocateIrp(Usb->Lower->StackSize, FALSE);

    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    PrepareUrbIrp(Usb, irp, Urb, SyncCompletion, &done);
    status = IoCallDriver(Usb->Lower, irp);
    if (status == STATUS_PENDING) {
        timeout.QuadPart = -10000LL * XB_USB_TIMEOUT_MS;
        if (KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, &timeout) == STATUS_TIMEOUT) {
            IoCancelIrp(irp);
            KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
        }
        status = irp->IoStatus.Status;
    }
    if (NT_SUCCESS(status) && !USBD_SUCCESS(Urb->UrbHeader.Status))
        status = STATUS_UNSUCCESSFUL;
    IoFreeIrp(irp);
    return status;
}

static NTSTATUS GetDescriptor(XB_USB *Usb, UCHAR Type, PVOID Buffer, ULONG Length)
{
    PURB urb;
    NTSTATUS status = USBD_UrbAllocate(Usb->Usbd, &urb);

    if (!NT_SUCCESS(status))
        return status;
    UsbBuildGetDescriptorRequest(urb, sizeof(struct _URB_CONTROL_DESCRIPTOR_REQUEST),
                                 Type, 0, 0, Buffer, NULL, Length, NULL);
    status = SubmitUrb(Usb, urb);
    USBD_UrbFree(Usb->Usbd, urb);
    return status;
}

static NTSTATUS SelectConfiguration(XB_USB *Usb)
{
    USB_CONFIGURATION_DESCRIPTOR header, *config = NULL;
    USBD_INTERFACE_LIST_ENTRY list[2];
    PUSBD_INTERFACE_INFORMATION info;
    PURB urb = NULL;
    NTSTATUS status;
    ULONG i, length;

    status = GetDescriptor(Usb, USB_CONFIGURATION_DESCRIPTOR_TYPE, &header, sizeof(header));
    if (!NT_SUCCESS(status))
        return status;
    length = header.wTotalLength;
    if (length < sizeof(header))
        return STATUS_DEVICE_DATA_ERROR;
    config = ExAllocatePool2(POOL_FLAG_NON_PAGED, length, XB_TAG);
    if (!config)
        return STATUS_INSUFFICIENT_RESOURCES;
    status = GetDescriptor(Usb, USB_CONFIGURATION_DESCRIPTOR_TYPE, config, length);
    if (!NT_SUCCESS(status))
        goto done;

    RtlZeroMemory(list, sizeof(list));
    list[0].InterfaceDescriptor = USBD_ParseConfigurationDescriptorEx(config, config, -1, 0, -1, -1, -1);
    if (!list[0].InterfaceDescriptor) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto done;
    }
    status = USBD_SelectConfigUrbAllocateAndBuild(Usb->Usbd, config, list, &urb);
    if (!NT_SUCCESS(status))
        goto done;
    status = SubmitUrb(Usb, urb);
    if (NT_SUCCESS(status)) {
        info = list[0].Interface;
        for (i = 0; i < info->NumberOfPipes; i++) {
            if (info->Pipes[i].EndpointAddress == 0x01)
                Usb->PipeBulkOut = info->Pipes[i].PipeHandle;
            if (info->Pipes[i].EndpointAddress == 0x82)
                Usb->PipeTs = info->Pipes[i].PipeHandle;
        }
        if (!Usb->PipeBulkOut || !Usb->PipeTs)
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    USBD_UrbFree(Usb->Usbd, urb);
done:
    ExFreePoolWithTag(config, XB_TAG);
    return status;
}

NTSTATUS XbUsbOpen(XB_USB *Usb, PDEVICE_OBJECT Lower, PDEVICE_OBJECT Physical)
{
    NTSTATUS status;
    int i;

    Usb->Lower = Lower;
    Usb->Physical = Physical;
    KeInitializeEvent(&Usb->Idle, NotificationEvent, TRUE);
    status = USBD_CreateHandle(Physical, Lower, USBD_CLIENT_CONTRACT_VERSION_602, XB_TAG, &Usb->Usbd);
    if (!NT_SUCCESS(status))
        return status;
    status = SelectConfiguration(Usb);
    if (!NT_SUCCESS(status))
        goto fail;

    for (i = 0; i < XB_URB_COUNT; i++) {
        XB_URB *u = &Usb->Urbs[i];

        u->Usb = Usb;
        u->Irp = IoAllocateIrp(Lower->StackSize, FALSE);
        u->Buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, XB_URB_BYTES, XB_TAG);
        if (!u->Irp || !u->Buffer || !NT_SUCCESS(USBD_UrbAllocate(Usb->Usbd, &u->Urb))) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }
    }
    return STATUS_SUCCESS;
fail:
    XbUsbClose(Usb);
    return status;
}

VOID XbUsbClose(XB_USB *Usb)
{
    int i;

    if (!Usb->Usbd)
        return;
    XbUsbStreamStop(Usb);
    for (i = 0; i < XB_URB_COUNT; i++) {
        XB_URB *u = &Usb->Urbs[i];

        if (u->Urb)
            USBD_UrbFree(Usb->Usbd, u->Urb);
        if (u->Irp)
            IoFreeIrp(u->Irp);
        if (u->Buffer)
            ExFreePoolWithTag(u->Buffer, XB_TAG);
    }
    USBD_CloseHandle(Usb->Usbd);
    RtlZeroMemory(Usb, sizeof(*Usb));
}

int XbUsbControl(void *ctx, unsigned char type, unsigned char request,
                 unsigned short value, unsigned short index,
                 unsigned char *buf, unsigned short len)
{
    XB_USB *usb = ctx;
    BOOLEAN in = (type & 0x80) != 0;
    PUCHAR copy;
    PURB urb;
    int result = -1;

    /* the transfer buffer must be in non paged memory, not on the stack */
    copy = ExAllocatePool2(POOL_FLAG_NON_PAGED, len ? len : 1, XB_TAG);
    if (!copy)
        return -1;
    if (!in)
        RtlCopyMemory(copy, buf, len);
    if (NT_SUCCESS(USBD_UrbAllocate(usb->Usbd, &urb))) {
        UsbBuildVendorRequest(urb, URB_FUNCTION_VENDOR_DEVICE,
                              sizeof(struct _URB_CONTROL_VENDOR_OR_CLASS_REQUEST),
                              in ? USBD_TRANSFER_DIRECTION_IN | USBD_SHORT_TRANSFER_OK : 0,
                              0, request, value, index, copy, NULL, len, NULL);
        if (NT_SUCCESS(SubmitUrb(usb, urb))) {
            result = (int)urb->UrbControlVendorClassRequest.TransferBufferLength;
            if (in && result <= len)
                RtlCopyMemory(buf, copy, result);
        }
        USBD_UrbFree(usb->Usbd, urb);
    }
    ExFreePoolWithTag(copy, XB_TAG);
    return result;
}

int XbUsbBulkOut(void *ctx, unsigned char ep, const unsigned char *buf, int len)
{
    XB_USB *usb = ctx;
    PUCHAR copy;
    PURB urb;
    int result = -1;

    UNREFERENCED_PARAMETER(ep);
    copy = ExAllocatePool2(POOL_FLAG_NON_PAGED, len, XB_TAG);
    if (!copy)
        return -1;
    RtlCopyMemory(copy, buf, len);
    if (NT_SUCCESS(USBD_UrbAllocate(usb->Usbd, &urb))) {
        UsbBuildInterruptOrBulkTransferRequest(urb, sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER),
                                               usb->PipeBulkOut, copy, NULL, len, 0, NULL);
        if (NT_SUCCESS(SubmitUrb(usb, urb)))
            result = (int)urb->UrbBulkOrInterruptTransfer.TransferBufferLength;
        USBD_UrbFree(usb->Usbd, urb);
    }
    ExFreePoolWithTag(copy, XB_TAG);
    return result;
}

void XbSleep(void *ctx, int ms)
{
    LARGE_INTEGER delay;

    UNREFERENCED_PARAMETER(ctx);
    delay.QuadPart = -10000LL * ms;
    KeDelayExecutionThread(KernelMode, FALSE, &delay);
}

/* ------------------------------------------------------------- streaming -- */
static IO_COMPLETION_ROUTINE TsCompletion;
static VOID SubmitTs(XB_URB *u);

static VOID TsUrbRetired(XB_USB *Usb)
{
    if (InterlockedDecrement(&Usb->Pending) == 0)
        KeSetEvent(&Usb->Idle, IO_NO_INCREMENT, FALSE);
}

static NTSTATUS TsCompletion(PDEVICE_OBJECT Device, PIRP Irp, PVOID Context)
{
    XB_URB *u = Context;
    XB_USB *usb = u->Usb;

    UNREFERENCED_PARAMETER(Device);
    if (NT_SUCCESS(Irp->IoStatus.Status) && usb->Streaming) {
        usb->Sink(usb->SinkContext, u->Buffer,
                  u->Urb->UrbBulkOrInterruptTransfer.TransferBufferLength);
        SubmitTs(u);
    } else {
        /* error or stop: the URB is not submitted again */
        TsUrbRetired(usb);
    }
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static VOID SubmitTs(XB_URB *u)
{
    XB_USB *usb = u->Usb;

    IoReuseIrp(u->Irp, STATUS_SUCCESS);
    UsbBuildInterruptOrBulkTransferRequest(u->Urb, sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER),
                                           usb->PipeTs, u->Buffer, NULL, XB_URB_BYTES,
                                           USBD_TRANSFER_DIRECTION_IN | USBD_SHORT_TRANSFER_OK, NULL);
    PrepareUrbIrp(usb, u->Irp, u->Urb, TsCompletion, u);
    IoCallDriver(usb->Lower, u->Irp);
}

NTSTATUS XbUsbStreamStart(XB_USB *Usb, XB_TS_SINK Sink, PVOID Context)
{
    PURB urb;
    NTSTATUS status;
    int i;

    XbUsbStreamStop(Usb);
    status = USBD_UrbAllocate(Usb->Usbd, &urb);
    if (!NT_SUCCESS(status))
        return status;
    urb->UrbHeader.Length = sizeof(struct _URB_PIPE_REQUEST);
    urb->UrbHeader.Function = URB_FUNCTION_SYNC_RESET_PIPE_AND_CLEAR_STALL;
    urb->UrbPipeRequest.PipeHandle = Usb->PipeTs;
    SubmitUrb(Usb, urb);          /* if it fails, the reads will tell */
    USBD_UrbFree(Usb->Usbd, urb);

    Usb->Sink = Sink;
    Usb->SinkContext = Context;
    KeClearEvent(&Usb->Idle);
    Usb->Pending = XB_URB_COUNT;
    InterlockedExchange(&Usb->Streaming, 1);
    for (i = 0; i < XB_URB_COUNT; i++)
        SubmitTs(&Usb->Urbs[i]);
    return STATUS_SUCCESS;
}

VOID XbUsbStreamStop(XB_USB *Usb)
{
    LARGE_INTEGER wait;
    int i;

    if (!InterlockedExchange(&Usb->Streaming, 0))
        return;
    /* cancel repeatedly: a URB may be resubmitted while being cancelled */
    wait.QuadPart = -10000LL * 50;
    do {
        for (i = 0; i < XB_URB_COUNT; i++)
            IoCancelIrp(Usb->Urbs[i].Irp);
    } while (KeWaitForSingleObject(&Usb->Idle, Executive, KernelMode, FALSE, &wait) == STATUS_TIMEOUT);
}
