/* SPDX-License-Identifier: GPL-2.0-only
 * USB access of the driver: WDM URBs towards the lower stack.
 */
#ifndef XB_USB_H
#define XB_USB_H

#include <ntddk.h>
#include <usb.h>
#include <usbdlib.h>
#include <usbioctl.h>

#define XB_TAG          'nTbX'
#define XB_URB_COUNT    16
/* multiple of 512; the bridge ends every transfer with a short packet */
#define XB_URB_BYTES    4096

/* called at DISPATCH_LEVEL with the bytes just received from the TS endpoint */
typedef VOID (*XB_TS_SINK)(PVOID Context, const UCHAR *Data, ULONG Length);

typedef struct _XB_URB {
    struct _XB_USB *Usb;
    PIRP Irp;
    PURB Urb;
    PUCHAR Buffer;
} XB_URB;

typedef struct _XB_USB {
    PDEVICE_OBJECT Lower;
    PDEVICE_OBJECT Physical;
    USBD_HANDLE Usbd;
    USBD_PIPE_HANDLE PipeBulkOut;
    USBD_PIPE_HANDLE PipeTs;

    XB_URB Urbs[XB_URB_COUNT];
    XB_TS_SINK Sink;
    PVOID SinkContext;
    volatile LONG Streaming;
    volatile LONG Pending;
    KEVENT Idle;
} XB_USB;

NTSTATUS XbUsbOpen(XB_USB *Usb, PDEVICE_OBJECT Lower, PDEVICE_OBJECT Physical);
VOID     XbUsbClose(XB_USB *Usb);

/* signatures expected by struct xb_io (ctx = XB_USB*) */
int  XbUsbControl(void *ctx, unsigned char type, unsigned char request,
                  unsigned short value, unsigned short index,
                  unsigned char *buf, unsigned short len);
int  XbUsbBulkOut(void *ctx, unsigned char ep, const unsigned char *buf, int len);
void XbSleep(void *ctx, int ms);

NTSTATUS XbUsbStreamStart(XB_USB *Usb, XB_TS_SINK Sink, PVOID Context);
VOID     XbUsbStreamStop(XB_USB *Usb);

#endif
