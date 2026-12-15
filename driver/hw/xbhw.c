/* SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright (C) 2005-2006 DiBcom, SA; Patrick Boettcher (driver Linux dib0700)
 * Copyright (C) 2013 Antti Palosaari <crope@iki.fi> (driver Linux mn88472)
 * Copyright (C) 2017 Olli Salonen <olli.salonen@iki.fi> (driver Linux tda18250)
 * Modified in 2026 for the Windows port.
 *
 * Port of dib0700_core.c, mn88472.c (Antti Palosaari) and tda18250.c
 * (Olli Salonen). Follows the Python package xbtv/ step by step, which was
 * tested on hardware; the USB transfers produced by the two have been checked
 * to be identical.
 */
#include "xbhw.h"

#define TRY(x) do { int r_ = (x); if (r_ < 0) return r_; } while (0)

/* ---------------------------------------------------------------- bridge -- */
#define REQ_SET_USB_XFER_LEN 0x00
#define REQ_JUMPRAM          0x08
#define REQ_SET_GPIO         0x0C
#define REQ_ENABLE_VIDEO     0x0F
#define REQ_NEW_I2C_READ     0x12
#define REQ_NEW_I2C_WRITE    0x13
#define REQ_GET_VERSION      0x15
#define VENDOR_OUT           0x40
#define VENDOR_IN            0xC0
#define GPIO6                8
#define GPIO10               15
#define TS_PACKETS_PER_XFER  21

static int ctrl_wr(struct xb_dev *d, unsigned char *data, int len)
{
    int r = d->io.control(d->io.ctx, VENDOR_OUT, data[0], 0, 0, data, (unsigned short)len);
    return r < 0 ? XB_ERR_USB : XB_OK;
}

static int get_version(struct xb_dev *d, unsigned int *version)
{
    unsigned char b[16];
    if (d->io.control(d->io.ctx, VENDOR_IN, REQ_GET_VERSION, 0, 0, b, 16) != 16)
        return XB_ERR_USB;
    *version = (unsigned)b[8] << 24 | b[9] << 16 | b[10] << 8 | b[11];
    return XB_OK;
}

static int bulk(struct xb_dev *d, const unsigned char *buf, int len)
{
    return d->io.bulk_out(d->io.ctx, 0x01, buf, len) == len ? XB_OK : XB_ERR_USB;
}

static int download_bridge(struct xb_dev *d, const unsigned char *fw, unsigned int size)
{
    unsigned char rec[260];
    unsigned int pos = 0, i, len;

    while (pos < size) {
        len = fw[pos];
        if (pos + len + 4 >= size)
            return XB_ERR_FIRMWARE;
        rec[0] = (unsigned char)len;
        rec[1] = fw[pos + 2];
        rec[2] = fw[pos + 1];
        rec[3] = fw[pos + 3];
        for (i = 0; i <= len; i++)          /* data + checksum */
            rec[4 + i] = fw[pos + 4 + i];
        TRY(bulk(d, rec, (int)len + 5));
        pos += len + 5;
    }
    {
        static const unsigned char jump[8] = { REQ_JUMPRAM, 0, 0, 0, 0x70, 0, 0, 0 };
        TRY(bulk(d, jump, 8));
    }
    d->io.sleep_ms(d->io.ctx, 500);
    return XB_OK;
}

static int boot(struct xb_dev *d, const struct xb_firmware *fw)
{
    if (get_version(d, &d->fw_version) < 0) {     /* "cold" */
        TRY(download_bridge(d, fw->bridge, fw->bridge_len));
        TRY(get_version(d, &d->fw_version));
    }
    return d->fw_version < 0x10200 ? XB_ERR_FIRMWARE : XB_OK;
}

static int gpio(struct xb_dev *d, int pin, int value)
{
    unsigned char b[3];
    b[0] = REQ_SET_GPIO;
    b[1] = (unsigned char)pin;
    b[2] = (unsigned char)(0x80 | ((value & 1) << 6));
    TRY(ctrl_wr(d, b, 3));
    d->io.sleep_ms(d->io.ctx, 30);
    return XB_OK;
}

static int i2c_write(struct xb_dev *d, int addr, const unsigned char *data, int len, int stop)
{
    unsigned char b[4 + 63];
    int i;
    if (len > 63)
        return XB_ERR_PARAM;
    b[0] = REQ_NEW_I2C_WRITE;
    b[1] = (unsigned char)(addr << 1);
    b[2] = (unsigned char)(0x80 | (stop ? 0x40 : 0) | len);
    b[3] = 0x10;
    for (i = 0; i < len; i++)
        b[4 + i] = data[i];
    return ctrl_wr(d, b, len + 4);
}

static int i2c_read_reg(struct xb_dev *d, int addr, int reg, unsigned char *out, int len)
{
    unsigned char r = (unsigned char)reg;
    TRY(i2c_write(d, addr, &r, 1, 0));
    if (d->io.control(d->io.ctx, VENDOR_IN, REQ_NEW_I2C_READ,
                      (unsigned short)((0xC0 | len) << 8 | addr << 1), 0x10,
                      out, (unsigned short)len) != len)
        return XB_ERR_USB;
    return XB_OK;
}

int xb_streaming(struct xb_dev *d, int on)
{
    unsigned char b[4];
    if (on && d->fw_version >= 0x10201) {
        b[0] = REQ_SET_USB_XFER_LEN;
        b[1] = TS_PACKETS_PER_XFER >> 8;
        b[2] = TS_PACKETS_PER_XFER & 0xFF;
        TRY(ctrl_wr(d, b, 3));
    }
    b[0] = REQ_ENABLE_VIDEO;
    b[1] = (unsigned char)((on != 0) << 4);
    b[2] = (unsigned char)(on != 0);
    b[3] = 0;
    return ctrl_wr(d, b, 4);
}

/* ----------------------------------------------------------- demodulatore -- */
#define BANK0 0x18
#define BANK1 0x1A
#define BANK2 0x1C
#define XTAL_HZ 20500000u
#define I2C_WR_MAX 22

static int dm_rd(struct xb_dev *d, int bank, int reg, unsigned char *v)
{
    return i2c_read_reg(d, bank, reg, v, 1);
}

static int dm_wr(struct xb_dev *d, int bank, int reg, int value)
{
    unsigned char b[2];
    b[0] = (unsigned char)reg;
    b[1] = (unsigned char)value;
    return i2c_write(d, bank, b, 2, 1);
}

static int demod_probe(struct xb_dev *d)
{
    unsigned char id;
    TRY(dm_rd(d, BANK2, 0xFF, &id));
    if (id != 0x02)
        return XB_ERR_CHIP;
    return dm_wr(d, BANK2, 0x05, 0x3E);
}

static int demod_init(struct xb_dev *d, const unsigned char *fw, unsigned int size)
{
    unsigned char v, buf[I2C_WR_MAX];
    unsigned int pos, i, n;

    TRY(dm_wr(d, BANK2, 0x05, 0x00));
    TRY(dm_wr(d, BANK2, 0x0B, 0x00));
    TRY(dm_wr(d, BANK2, 0x0C, 0x00));
    TRY(dm_rd(d, BANK0, 0xF5, &v));
    if (v & 0x01) {                               /* firmware not running */
        TRY(dm_wr(d, BANK0, 0xF5, 0x03));
        for (pos = 0; pos < size; pos += n) {
            n = size - pos;
            if (n > I2C_WR_MAX - 1)
                n = I2C_WR_MAX - 1;
            buf[0] = 0xF6;
            for (i = 0; i < n; i++)
                buf[1 + i] = fw[pos + i];
            TRY(i2c_write(d, BANK0, buf, (int)n + 1, 1));
        }
        TRY(dm_rd(d, BANK0, 0xF8, &v));
        if (v & 0x10)
            return XB_ERR_FIRMWARE;
        TRY(dm_wr(d, BANK0, 0xF5, 0x00));
    }
    TRY(dm_wr(d, BANK2, 0x08, 0x00));             /* parallel TS */
    return dm_wr(d, BANK0, 0xD9, 0xE1);           /* fixed TS clock */
}

static int demod_tune(struct xb_dev *d, enum xb_system sys, int bw, unsigned int if_hz, int plp)
{
    /* per system: reg 0x03 (bank 2), b4, cd, d4, d6 (bank 0) */
    static const unsigned char sysreg[3][5] = {
        { 0x02, 0x00, 0x1F, 0x0A, 0x48 },
        { 0x03, 0xF6, 0x01, 0x09, 0x46 },
        { 0x04, 0x00, 0x17, 0x09, 0x48 },
    };
    /* 5..8 MHz: reg 0x04, poi 0x13..0x19 */
    static const unsigned char bwreg[4][8] = {
        { 0x03, 0xE5, 0x99, 0x9A, 0x1B, 0xA9, 0x1B, 0xA9 },
        { 0x02, 0xBF, 0x55, 0x55, 0x15, 0x6B, 0x15, 0x6B },
        { 0x01, 0xA4, 0x00, 0x00, 0x0F, 0x2C, 0x0F, 0x2C },
        { 0x00, 0x8F, 0x80, 0x00, 0x08, 0xEE, 0x08, 0xEE },
    };
    unsigned int ifw = (unsigned int)((((unsigned long long)if_hz << 24) + XTAL_HZ / 2) / XTAL_HZ);
    int i;

    TRY(dm_wr(d, BANK2, 0x00, 0x66));
    TRY(dm_wr(d, BANK2, 0x01, 0x00));
    TRY(dm_wr(d, BANK2, 0x02, 0x01));
    TRY(dm_wr(d, BANK2, 0x03, sysreg[sys][0]));
    TRY(dm_wr(d, BANK2, 0x04, sys == XB_DVBC ? 0x00 : bwreg[bw - 5][0]));
    for (i = 0; i < 3; i++)                       /* bank 2 is not sequential */
        TRY(dm_wr(d, BANK2, 0x10 + i, (ifw >> (16 - 8 * i)) & 0xFF));
    if (sys != XB_DVBC)
        for (i = 0; i < 7; i++)
            TRY(dm_wr(d, BANK2, 0x13 + i, bwreg[bw - 5][1 + i]));
    TRY(dm_wr(d, BANK0, 0xB4, sysreg[sys][1]));
    TRY(dm_wr(d, BANK0, 0xCD, sysreg[sys][2]));
    TRY(dm_wr(d, BANK0, 0xD4, sysreg[sys][3]));
    TRY(dm_wr(d, BANK0, 0xD6, sysreg[sys][4]));
    if (sys == XB_DVBT) {
        TRY(dm_wr(d, BANK0, 0x07, 0x26));
        TRY(dm_wr(d, BANK0, 0x00, 0xBA));
        TRY(dm_wr(d, BANK0, 0x01, 0x13));
    } else if (sys == XB_DVBT2) {
        TRY(dm_wr(d, BANK2, 0x2B, 0x13));
        TRY(dm_wr(d, BANK2, 0x4F, 0x05));
        TRY(dm_wr(d, BANK1, 0xF6, 0x05));
        TRY(dm_wr(d, BANK2, 0x32, plp));
    }
    return dm_wr(d, BANK2, 0xF8, 0x9F);           /* FSM reset */
}

int xb_state(struct xb_dev *d, enum xb_system sys, int *state)
{
    unsigned char v;
    if (sys == XB_DVBT)
        TRY(dm_rd(d, BANK0, 0x7F, &v));
    else if (sys == XB_DVBT2)
        TRY(dm_rd(d, BANK2, 0x92, &v));
    else
        TRY(dm_rd(d, BANK1, 0x84, &v));
    *state = v & 0x0F;
    return XB_OK;
}

int xb_locked(struct xb_dev *d, enum xb_system sys, int *locked)
{
    static const int threshold[3] = { 9, 13, 8 };   /* T, T2, C */
    int state;
    TRY(xb_state(d, sys, &state));
    *locked = state >= threshold[sys];
    return XB_OK;
}

int xb_signal_percent(struct xb_dev *d, int *percent)
{
    unsigned char a, b;
    unsigned int v;
    TRY(dm_rd(d, BANK2, 0x8E, &a));
    TRY(dm_rd(d, BANK2, 0x8F, &b));
    v = ((unsigned)a << 8 | b | a >> 2) * 100u / 0xFFFF;
    *percent = v > 100 ? 100 : (int)v;
    return XB_OK;
}

/* 100 * log10(v) with integer arithmetic only (error < 0.01 dB) */
static int log10_centi(unsigned int v)
{
    unsigned long long x;
    int e = 0, i;
    unsigned int frac = 0;

    while (v >> (e + 1))
        e++;
    x = ((unsigned long long)v << 30) >> e;       /* mantissa in [1,2), Q30 */
    for (i = 0; i < 16; i++) {
        x = (x * x) >> 30;
        frac <<= 1;
        if (x >= (2ULL << 30)) {
            x >>= 1;
            frac |= 1;
        }
    }
    /* log10(2) * 100 = 30.103 */
    return (int)(((unsigned long long)((e << 16) | frac) * 30103u + (1u << 15) * 1000u) / (65536u * 1000u));
}

int xb_snr_decidb(struct xb_dev *d, enum xb_system sys, int *decidb)
{
    unsigned char b[4];
    unsigned int v;

    *decidb = 0;
    if (sys == XB_DVBT) {
        TRY(i2c_read_reg(d, BANK0, 0x9C, b, 2));
        v = (unsigned)b[0] << 8 | b[1];
        if (v)
            *decidb = log10_centi(65536) - log10_centi(v) + 20;
    } else if (sys == XB_DVBT2) {
        TRY(dm_rd(d, BANK2, 0xBC, &b[0]));
        TRY(dm_rd(d, BANK2, 0xBD, &b[1]));
        TRY(dm_rd(d, BANK2, 0xBE, &b[2]));
        v = (unsigned)b[1] << 8 | b[2];
        if (v)
            *decidb = (b[0] >> 2 & 1)             /* MISO */
                    ? log10_centi(16384) - log10_centi(v) - 60
                    : log10_centi(65536) - log10_centi(v) + 20;
    } else {
        unsigned int s, n;
        TRY(i2c_read_reg(d, BANK1, 0xA1, b, 4));
        s = (unsigned)b[0] << 8 | b[1];
        n = (unsigned)b[2] << 8 | b[3];
        if (s && n)
            *decidb = log10_centi(8) + log10_centi(s) - log10_centi(n);
    }
    return XB_OK;
}

/* ------------------------------------------------------------------ tuner -- */
#define TUNER 0x60
#define IRQ_CAL     0x81
#define IRQ_HW_INIT 0x82
#define IRQ_TUNE    0x88

static int is_volatile(int r)
{
    return (r >= 0x05 && r <= 0x0B) || r == 0x21 || r == 0x2A || r == 0x2B ||
           (r >= 0x2F && r <= 0x31);
}

static int tn_rd(struct xb_dev *d, int reg, unsigned char *v)
{
    if (d->cached[reg]) {
        *v = d->cache[reg];
        return XB_OK;
    }
    TRY(i2c_read_reg(d, TUNER, reg, v, 1));
    if (!is_volatile(reg)) {
        d->cache[reg] = *v;
        d->cached[reg] = 1;
    }
    return XB_OK;
}

static int tn_wrn(struct xb_dev *d, int reg, const unsigned char *values, int n)
{
    unsigned char b[8];
    int i;
    b[0] = (unsigned char)reg;
    for (i = 0; i < n; i++)
        b[1 + i] = values[i];
    TRY(i2c_write(d, TUNER, b, n + 1, 1));
    for (i = 0; i < n; i++)
        if (!is_volatile(reg + i)) {
            d->cache[reg + i] = values[i];
            d->cached[reg + i] = 1;
        }
    return XB_OK;
}

static int tn_wr(struct xb_dev *d, int reg, int value)
{
    unsigned char v = (unsigned char)value;
    return tn_wrn(d, reg, &v, 1);
}

static int tn_bits(struct xb_dev *d, int reg, int mask, int value)
{
    unsigned char v;
    TRY(tn_rd(d, reg, &v));
    return tn_wr(d, reg, (v & ~mask) | (value & mask));
}

static int tuner_standby(struct xb_dev *d)        /* with loopthrough */
{
    TRY(tn_bits(d, 0x25, 0xC0, 0x80));
    TRY(tn_bits(d, 0x06, 0x07, 0x02));
    return tn_bits(d, 0x10, 0x80, 0x00);
}

static int tuner_probe(struct xb_dev *d)
{
    unsigned char id[3];
    TRY(i2c_read_reg(d, TUNER, 0x00, id, 3));
    if ((id[0] != 0xC7 && id[0] != 0x47) || id[1] != 0x4A || (id[2] != 0x20 && id[2] != 0x21))
        return XB_ERR_CHIP;
    return tuner_standby(d);
}

static int tuner_wait_irq(struct xb_dev *d, int irq)
{
    unsigned char v;
    int i;
    for (i = 0; i <= 50; i++) {
        TRY(tn_rd(d, 0x08, &v));
        if ((v & irq) == irq)
            return XB_OK;
        d->io.sleep_ms(d->io.ctx, 10);
    }
    return XB_ERR_TIMEOUT;
}

static int tuner_go(struct xb_dev *d, int cmd, int irq)
{
    TRY(tn_wr(d, 0x2A, cmd));
    TRY(tn_wr(d, 0x2B, 0x01));
    return tuner_wait_irq(d, irq);
}

static int tuner_init(struct xb_dev *d)
{
    static const unsigned char init_regs[][2] = {
        {0x0C,0xC7},{0x0D,0x5D},{0x0E,0x40},{0x0F,0x0E},{0x10,0x47},{0x11,0x4E},
        {0x12,0x26},{0x13,0x60},{0x18,0x37},{0x19,0x09},{0x1A,0x00},{0x1E,0x29},
        {0x1F,0x06},{0x20,0xC6},{0x21,0x00},{0x2C,0x75},{0x2D,0x06},{0x2E,0x07},
        {0x30,0x0E},{0x31,0x00},{0x39,0x00},{0x3B,0x55},{0x3C,0xA7},{0x3F,0x85},
        {0x40,0x87},{0x41,0xC0},{0x43,0x40},{0x44,0xC0},{0x46,0x0C},{0x47,0x64},
        {0x4B,0x30},{0x59,0x05},{0x5B,0x07},{0x5C,0x00},
    };
    static const unsigned char xtal27[5] = { 0x69, 0x78, 0x8D, 0x80, 0x1B };
    unsigned int i;

    TRY(tn_bits(d, 0x06, 0x07, 0x00));
    TRY(tn_bits(d, 0x25, 0xC0, 0xC0));
    d->io.sleep_ms(d->io.ctx, 20);
    if (!d->tuner_warm) {
        for (i = 0; i < sizeof(init_regs) / sizeof(init_regs[0]); i++)
            TRY(tn_wr(d, init_regs[i][0], init_regs[i][1]));
        TRY(tn_wrn(d, 0x4D, xtal27, 5));
        TRY(tn_bits(d, 0x10, 0x80, 0x00));
        TRY(tn_wr(d, 0x0A, IRQ_HW_INIT));
        TRY(tuner_go(d, 0x70, IRQ_HW_INIT));
        TRY(tuner_go(d, 0x02, IRQ_CAL));
        d->tuner_warm = 1;
    }
    return tn_bits(d, 0x0C, 0x80, 0x00);          /* turns the LNA on */
}

static int tuner_agc(struct xb_dev *d, enum xb_system sys, unsigned int f, int bw)
{
    int terr = sys != XB_DVBC;
    int agc1, a, b, s2d;

    TRY(tn_bits(d, 0x1F, 0x87, 0x06));
    TRY(tn_wr(d, 0x5A, (f < 100000 && !terr && bw == 6) ? 0x80 : 0x00));

    if (terr)           agc1 = 4;
    else if (bw == 6)   agc1 = f < 800000 ? 6 : 4;
    else                agc1 = f < 100000 ? 2 : 3;
    TRY(tn_bits(d, 0x0C, 0x07, agc1));

    if (terr)           { a = f < 320000 ? 20 : 16; b = f < 320000 ? 22 : 18; }
    else if (bw == 6)   { if (f < 600000)      { a = 18; b = 22; }
                          else if (f < 800000) { a = 16; b = 20; }
                          else                 { a = 14; b = 16; } }
    else                { a = f < 320000 ? 16 : 18; b = f < 320000 ? 18 : 20; }
    TRY(tn_bits(d, 0x58, 0x1F, b + 8));
    TRY(tn_bits(d, 0x13, 0x1F, a));
    TRY(tn_bits(d, 0x14, 0x1F, b));
    TRY(tn_bits(d, 0x16, 0xF8, terr ? 98 : 90));
    TRY(tn_bits(d, 0x12, 0x60, f > 800000 ? 0x40 : 0x20));

    if (terr && f < 320000) { a = 5; b = 10; }
    else                    { a = 7; b = 12; }
    TRY(tn_wr(d, 0x17, a << 4 | b));

    if (terr)           s2d = (bw == 8 || f < 320000) ? 0x04 : 0x02;
    else if (bw == 6)   s2d = (f > 172544 && f < 320000) ? 0x04 : 0x02;
    else                s2d = (f > 320000 && f < 600000) ? 0x02 : 0x04;
    TRY(tn_bits(d, 0x20, 0x06, s2d));
    TRY(tn_bits(d, 0x16, 0x03, (terr || f < 600000) ? 0 : 3));
    return tn_bits(d, 0x0F, 0x3F, (!terr || bw == 8) ? 0x0C : 0x09);
}

static int tuner_tune(struct xb_dev *d, enum xb_system sys, unsigned int f, int bw, unsigned int *if_hz)
{
    static const unsigned char reg[16]  = { 0x22,0x23,0x24,0x21,0x0D,0x0C,0x0F,0x14,0x0E,0x12,0x58,0x59,0x1A,0x19,0x1E,0x30 };
    static const unsigned char mask[16] = { 0x77,0xFF,0xFF,0x87,0xF0,0x78,0x07,0xE0,0x60,0x0F,0x60,0x0F,0x33,0x30,0x80,0x06 };
    static const unsigned char val[5][16] = {
        { 0x51,0x03,0x83,0x82,0x40,0x48,0x01,0xE0,0x60,0x0F,0x60,0x05,0x03,0x10,0x00,0x04 }, /* T 6 */
        { 0x52,0x03,0x85,0x82,0x40,0x48,0x01,0xE0,0x60,0x0F,0x60,0x05,0x03,0x10,0x00,0x04 }, /* T 7 */
        { 0x53,0x03,0x87,0x82,0x40,0x48,0x06,0xE0,0x60,0x07,0x60,0x05,0x03,0x10,0x00,0x04 }, /* T 8 */
        { 0x32,0x05,0x86,0x82,0x50,0x00,0x06,0x60,0x40,0x0E,0x60,0x05,0x33,0x10,0x00,0x04 }, /* C 6 */
        { 0x53,0x03,0x88,0x82,0x50,0x00,0x06,0x60,0x40,0x0E,0x60,0x05,0x33,0x10,0x00,0x04 }, /* C 8 */
    };
    static const unsigned int ifk[5] = { 3950, 4450, 4950, 4950, 4950 };
    int key, i, rdiv, ndiv, icp, e;
    unsigned char md, rf[3];
    unsigned long long fvco;
    unsigned int khz;

    if (sys == XB_DVBC) key = bw <= 6 ? 3 : 4;
    else                key = bw <= 6 ? 0 : bw - 6;
    for (i = 0; i < 16; i++)
        TRY(tn_bits(d, reg[i], mask[i], val[key][i]));
    khz = ifk[key];
    if (d->if_khz != khz) {
        TRY(tn_wr(d, 0x26, (khz + 25) / 50));
        d->if_khz = khz;
    }
    TRY(tuner_agc(d, sys, f, bw));
    TRY(tn_bits(d, 0x1A, 0x03, 0x01));
    TRY(tn_bits(d, 0x14, 0x40, 0x00));
    rf[0] = (unsigned char)(f >> 16);
    rf[1] = (unsigned char)(f >> 8);
    rf[2] = (unsigned char)f;
    TRY(tn_wrn(d, 0x27, rf, 3));
    TRY(tn_wr(d, 0x0A, IRQ_TUNE));
    TRY(tuner_go(d, 0x01, IRQ_TUNE));

    TRY(tn_rd(d, 0x34, &md));
    e = (md & 0x70) >> 4;
    if (e == 0 || e > 5)
        e = 1;
    fvco = (unsigned long long)(1u << (e - 1)) * (md & 0x0F) * (f + khz);
    if (fvco < 6643000)      { rdiv = 2; ndiv = 0; icp = 0x05; }
    else if (fvco < 6811000) { rdiv = 2; ndiv = 0; icp = 0x06; }
    else                     { rdiv = 3; ndiv = 1; icp = 0x02; }
    TRY(tn_bits(d, 0x4F, 0xE0, (rdiv << 6 | ndiv << 5) & 0xFF));
    TRY(tn_wr(d, 0x0A, IRQ_TUNE));
    TRY(tn_bits(d, 0x46, 0x07, 0x00));
    TRY(tn_bits(d, 0x39, 0x03, 0x00));
    TRY(tuner_go(d, 0x01, IRQ_TUNE));
    d->io.sleep_ms(d->io.ctx, 20);
    TRY(tn_bits(d, 0x2B, 0x04, 0x04));
    d->io.sleep_ms(d->io.ctx, 20);
    TRY(tn_bits(d, 0x1A, 0x03, 0x03));
    TRY(tn_bits(d, 0x14, 0x40, 0x40));
    TRY(tn_bits(d, 0x46, 0x07, icp));
    *if_hz = khz * 1000u;
    return XB_OK;
}

/* ------------------------------------------------------------ device -- */
int xb_open(struct xb_dev *d, const struct xb_firmware *fw)
{
    int i;

    for (i = 0; i < 0x60; i++)
        d->cached[i] = 0;
    d->tuner_warm = 0;
    d->if_khz = 0;

    TRY(boot(d, fw));
    TRY(xb_streaming(d, 0));
    TRY(gpio(d, GPIO6, 0));                       /* front end power */
    TRY(gpio(d, GPIO6, 1));
    TRY(gpio(d, GPIO10, 1));                      /* demodulator reset */
    TRY(gpio(d, GPIO10, 0));
    TRY(gpio(d, GPIO10, 1));
    TRY(demod_probe(d));
    TRY(tuner_probe(d));
    TRY(demod_init(d, fw->demod, fw->demod_len));
    return tuner_init(d);
}

int xb_tune(struct xb_dev *d, enum xb_system sys, unsigned int freq_khz, int bw_mhz, int plp)
{
    unsigned int if_hz;

    if (sys > XB_DVBC || bw_mhz < 5 || bw_mhz > 8 || freq_khz < 42000 || freq_khz > 870000 ||
        plp < 0 || plp > 255)
        return XB_ERR_PARAM;
    TRY(tuner_tune(d, sys, freq_khz, bw_mhz, &if_hz));
    return demod_tune(d, sys, bw_mhz, if_hz, plp);
}

void xb_sleep(struct xb_dev *d)
{
    /* every step is independent: the device may already be gone */
    tn_bits(d, 0x0C, 0x80, 0x00);
    d->if_khz = 0;
    tuner_standby(d);
    dm_wr(d, BANK2, 0x0C, 0x30);
    dm_wr(d, BANK2, 0x0B, 0x30);
    dm_wr(d, BANK2, 0x05, 0x3E);
}
