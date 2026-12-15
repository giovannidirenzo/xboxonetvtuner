/* SPDX-License-Identifier: GPL-2.0-only
 *
 * Diagnostic log of the BDA driver: a private property set on the filter with
 * the latest requests received. It shows what applications send without the
 * need for a kernel debugger.
 */
#ifndef XB_DIAG_H
#define XB_DIAG_H

/* {3D2A9B7E-5C14-4F6B-8E0A-61D7C4F29A58} */
#define STATIC_XB_PROPSETID_DIAG \
    0x3d2a9b7e, 0x5c14, 0x4f6b, { 0x8e, 0x0a, 0x61, 0xd7, 0xc4, 0xf2, 0x9a, 0x58 }
#define XB_PROPERTY_DIAG_LOG 0
#define XB_DIAG_ENTRIES      128

/* event; in brackets what value holds */
enum xb_event {
    XB_EV_NONE,
    XB_EV_START_CHANGES,
    XB_EV_CHECK_CHANGES,
    XB_EV_COMMIT_CHANGES,
    XB_EV_SET_FREQUENCY,        /* frequency */
    XB_EV_SET_MULTIPLIER,       /* Hz per unit */
    XB_EV_SET_BANDWIDTH,        /* MHz */
    XB_EV_SET_PLP,
    XB_EV_SET_MODULATION,
    XB_EV_SET_GUARD,
    XB_EV_SET_XMIT_MODE,
    XB_EV_SET_INVERSION,
    XB_EV_SET_INNER_RATE,
    XB_EV_SET_IGNORED,          /* property id */
    XB_EV_CREATE_PIN,
    XB_EV_DELETE_PIN,
    XB_EV_CREATE_TOPOLOGY,
    XB_EV_TUNE,                 /* kHz; status = 1 if locked */
    XB_EV_PIN_STATE,            /* requested KSSTATE */
    XB_EV_COUNT
};

typedef struct _XB_DIAG_ENTRY {
    unsigned long Event;
    unsigned long Value;
    long Status;                /* NTSTATUS, unless stated otherwise */
    unsigned long Milliseconds; /* since Windows started */
} XB_DIAG_ENTRY;

typedef struct _XB_DIAG_LOG {
    unsigned long Total;        /* events logged since the driver started */
    XB_DIAG_ENTRY Entries[XB_DIAG_ENTRIES];  /* ring: index = n % ENTRIES */
} XB_DIAG_LOG;

#endif
