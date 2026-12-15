/* SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright (C) 2005-2006 DiBcom, SA; Patrick Boettcher (driver Linux dib0700)
 * Copyright (C) 2013 Antti Palosaari <crope@iki.fi> (driver Linux mn88472)
 * Copyright (C) 2017 Olli Salonen <olli.salonen@iki.fi> (driver Linux tda18250)
 * Modified in 2026 for the Windows port.
 *
 * Hardware logic of the Xbox One tuner (DiB0700 bridge, MN88472 demodulator,
 * TDA18250 tuner), ported from the Linux drivers.
 *
 * Plain C, no kernel dependencies and no floating point: the same unit is
 * built into the driver and into the user-mode tests.
 */
#ifndef XBHW_H
#define XBHW_H

#define XB_OK              0
#define XB_ERR_USB        -1
#define XB_ERR_CHIP       -2   /* chip not recognised */
#define XB_ERR_FIRMWARE   -3
#define XB_ERR_TIMEOUT    -4
#define XB_ERR_PARAM      -5

enum xb_system { XB_DVBT, XB_DVBT2, XB_DVBC };

/* Provided by the host of this code (driver or test). */
struct xb_io {
    void *ctx;
    /* control transfer; returns the bytes transferred or < 0 */
    int (*control)(void *ctx, unsigned char type, unsigned char request,
                   unsigned short value, unsigned short index,
                   unsigned char *buf, unsigned short len);
    /* bulk write; returns the bytes written or < 0 */
    int (*bulk_out)(void *ctx, unsigned char ep, const unsigned char *buf, int len);
    void (*sleep_ms)(void *ctx, int ms);
};

struct xb_firmware {
    const unsigned char *bridge;  unsigned int bridge_len;
    const unsigned char *demod;   unsigned int demod_len;
};

struct xb_dev {
    struct xb_io io;
    unsigned int fw_version;
    /* tuner state */
    unsigned char cache[0x60];
    unsigned char cached[0x60];
    int tuner_warm;
    unsigned int if_khz;
};

int  xb_open(struct xb_dev *d, const struct xb_firmware *fw);
int  xb_tune(struct xb_dev *d, enum xb_system sys, unsigned int freq_khz,
             int bw_mhz, int plp);
/* lock progress (0..15) */
int  xb_state(struct xb_dev *d, enum xb_system sys, int *state);
int  xb_locked(struct xb_dev *d, enum xb_system sys, int *locked);
int  xb_signal_percent(struct xb_dev *d, int *percent);
/* SNR in tenths of dB; 0 if not available */
int  xb_snr_decidb(struct xb_dev *d, enum xb_system sys, int *decidb);
int  xb_streaming(struct xb_dev *d, int on);
void xb_sleep(struct xb_dev *d);

#endif
