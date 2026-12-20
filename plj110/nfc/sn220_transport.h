#pragma once
/* SN220T transport state machine: VEN(GPIO19) power sequence, IRQ(GPIO213)
 * poll, NCI CORE_RESET/CORE_INIT over abstract I2C14 callbacks.
 * Kernel glue: plj110/kernel/src/bsd/dev/plj110_nfc.c (IMPC parent +
 * gate + vendor init_hw timing + FIFO). This header is the host-tested
 * sequencing contract the glue mirrors.
 * Sequencing per OPPO sn_nci common.c: VEN 1->0->1 with 20ms per edge
 * (spec 15ms; NFC_GPIO_SET_WAIT_TIME_US=20000), CORE_RESET, 10ms flush
 * delay, read RSP (40 00) and NTF (60 02), rsp timeout 2000ms.
 * r2175 failure: kernel delay() is microseconds, old glue waited 10us
 * and I2C14 timing was 0 (never initialized) -> CORE_RESET ENXIO. */
#include <stdint.h>
#include <stddef.h>
#include "sn220.h"
#include "nci.h"
#define SN220_VEN_WAIT_MS 20u
#define SN220_RESET_RSP_DELAY_MS 10u
#define SN220_IRQ_TIMEOUT_MS 2000u
struct sn220_io {
    void *ctx;
    int (*ven_set)(void *, int level);      /* GPIO19 output */
    int (*irq_get)(void *);                 /* GPIO213 input, -1 err */
    int (*i2c_write)(void *, const uint8_t *, unsigned);
    int (*i2c_read)(void *, uint8_t *, unsigned);
    void (*delay_ms)(void *, unsigned);
};
enum sn220_err { SN220_OK=0, SN220_EINVAL=-1, SN220_EIO=-2,
                 SN220_ETIMEOUT=-3, SN220_EPROTO=-4 };
/* Wait IRQ high (SN220 asserts IRQ when packet ready), bounded. */
static inline int sn220_wait_irq(const struct sn220_io *io, unsigned timeout_ms)
{
    if (!io || !io->irq_get || !io->delay_ms) return SN220_EINVAL;
    for (unsigned t = 0; t <= timeout_ms; t++) {
        int v = io->irq_get(io->ctx);
        if (v < 0) return SN220_EIO;
        if (v) return SN220_OK;
        if (t == timeout_ms) break;
        io->delay_ms(io->ctx, 1);
    }
    return SN220_ETIMEOUT;
}
/* Read one NCI packet: 3B header then payload. Two FIFO reads. */
static inline int sn220_read_packet(const struct sn220_io *io,
                                    uint8_t *buf, unsigned cap, unsigned *out_len)
{
    if (!io || !io->i2c_read || !buf || cap < 3 || !out_len) return SN220_EINVAL;
    int e = sn220_wait_irq(io, SN220_IRQ_TIMEOUT_MS);
    if (e) return e;
    if (io->i2c_read(io->ctx, buf, 3)) return SN220_EIO;
    unsigned payload = buf[2];
    if (3 + payload > cap) return SN220_EPROTO;
    if (payload && io->i2c_read(io->ctx, buf + 3, payload)) return SN220_EIO;
    *out_len = 3 + payload;
    return SN220_OK;
}
/* Power on + CORE_RESET (RSP+NTF) + CORE_INIT. Stage via caller. */
static inline int sn220_bringup(const struct sn220_io *io, unsigned *stage)
{
    uint8_t pkt[64]; unsigned len = 0;
    if (!io || !io->ven_set || !io->i2c_write || !io->delay_ms || !stage)
        return SN220_EINVAL;
    *stage = 1; /* VEN 1->0->1, 20ms per edge (Android nfcc_hw_check) */
    if (io->ven_set(io->ctx, 1)) return SN220_EIO;
    io->delay_ms(io->ctx, SN220_VEN_WAIT_MS);
    if (io->ven_set(io->ctx, 0)) return SN220_EIO;
    io->delay_ms(io->ctx, SN220_VEN_WAIT_MS);
    if (io->ven_set(io->ctx, 1)) return SN220_EIO;
    io->delay_ms(io->ctx, SN220_VEN_WAIT_MS);
    *stage = 2; /* CORE_RESET: RSP gid0 oid0; NCI 2.0 adds NTF gid0 oid0 */
    len = (unsigned)nci_core_reset(pkt);
    if (io->i2c_write(io->ctx, pkt, len)) return SN220_EIO;
    io->delay_ms(io->ctx, SN220_RESET_RSP_DELAY_MS);
    int rsp = 0, ntf = 0, nci2 = 0;
    for (int i = 0; i < 2 && !(rsp && ntf); i++) {
        int e = sn220_read_packet(io, pkt, sizeof(pkt), &len);
        if (e) return e;
        if (nci_is_rsp(pkt, len, 0, 0) && len >= 4) {
            rsp = 1; nci2 = pkt[2] == 1;
            if (pkt[3]) return SN220_EIO;
        } else if (nci_is_ntf(pkt, len, 0, 0)) ntf = 1;
        else return SN220_EPROTO;
    }
    if (!rsp || (nci2 && !ntf)) return SN220_EPROTO;
    *stage = 3; /* CORE_INIT */
    len = (unsigned)(nci2 ? nci2_core_init(pkt) : nci_core_init(pkt));
    if (io->i2c_write(io->ctx, pkt, len)) return SN220_EIO;
    int e = sn220_read_packet(io, pkt, sizeof(pkt), &len);
    if (e) return e;
    if (!nci_is_rsp(pkt, len, 0, 1) || len < 4) return SN220_EPROTO;
    if (pkt[3]) return SN220_EIO;
    *stage = 4;
    return SN220_OK;
}
