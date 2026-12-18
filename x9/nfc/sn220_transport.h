#pragma once
/* SN220T transport state machine: VEN(GPIO19) power sequence, IRQ(GPIO213)
 * poll, NCI CORE_RESET/CORE_INIT over abstract I2C14 callbacks.
 * Kernel glue supplies: gpio base 0x1002d000 pin set/get (cam_pin_bit
 * pattern: bank+(pin/32)*16, set +4 / clr +8), MT6991 FIFO transfer
 * (cam_bus_transfer_n pattern, 16B FIFO, slave 0x28).
 * I2C14 base/gate/clock captured from live DT (sn220.h: base 0x162c0000,
 * gate 0x16300e00 bit3, SCL/SDA GPIO182/183). Glue still FAIL-CLOSED
 * until clock-enable + GPIO182/183 pinmux mode are proven (no pinctrl
 * node in DT); do not enable clocks/pads by guessing.
 * NCI packets >16B need APDMA or multi-leg; CORE_RESET/INIT fit FIFO. */
#include <stdint.h>
#include <stddef.h>
#include "sn220.h"
#include "nci.h"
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
    int e = sn220_wait_irq(io, 1000);
    if (e) return e;
    if (io->i2c_read(io->ctx, buf, 3)) return SN220_EIO;
    unsigned payload = buf[2];
    if (3 + payload > cap) return SN220_EPROTO;
    if (payload && io->i2c_read(io->ctx, buf + 3, payload)) return SN220_EIO;
    *out_len = 3 + payload;
    return SN220_OK;
}
/* Power on + CORE_RESET + CORE_INIT. Logs via caller on each stage. */
static inline int sn220_bringup(const struct sn220_io *io, unsigned *stage)
{
    uint8_t pkt[64]; unsigned len = 0;
    if (!io || !io->ven_set || !io->i2c_write || !stage) return SN220_EINVAL;
    *stage = 1; /* VEN low -> high, SN220 reset timing >=10ms each */
    if (io->ven_set(io->ctx, 0)) return SN220_EIO;
    io->delay_ms(io->ctx, 10);
    if (io->ven_set(io->ctx, 1)) return SN220_EIO;
    io->delay_ms(io->ctx, 10);
    *stage = 2; /* CORE_RESET, expect RSP gid0 oid0, then CORE_RESET_NTF oid2 may follow */
    len = (unsigned)nci_core_reset(pkt);
    if (io->i2c_write(io->ctx, pkt, len)) return SN220_EIO;
    int e = sn220_read_packet(io, pkt, sizeof(pkt), &len);
    if (e) return e;
    if (!nci_is_rsp(pkt, len, 0, 0)) return SN220_EPROTO;
    *stage = 3; /* CORE_INIT */
    len = (unsigned)nci_core_init(pkt);
    if (io->i2c_write(io->ctx, pkt, len)) return SN220_EIO;
    e = sn220_read_packet(io, pkt, sizeof(pkt), &len);
    if (e) return e;
    if (!nci_is_rsp(pkt, len, 0, 1)) return SN220_EPROTO;
    *stage = 4;
    return SN220_OK;
}
