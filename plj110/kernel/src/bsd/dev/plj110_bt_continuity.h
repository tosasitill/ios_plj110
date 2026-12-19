/* BLE Continuity / RPA observability for the MT6653 HCI passthrough.
 *
 * Root cause this exists for (2026-12-18, r2136 log): bluetoothd reaches
 * type-0, says "Using a single advertising instance", BLEAdvertising and
 * WiProxAdvertising flip to yes, nearbyd registers a peripheral session --
 * yet the HCI trace contains one LE Set Random Address (0x2005) and no
 * advertising programming at all: no 0x2006 params, 0x2008 data, 0x200a
 * enable, no extended-advertising 0x2035-0x2039, and no resolving-list /
 * address-resolution commands (0x2027/0x202d/0x202e). Advertising state
 * stayed Idle with the stack OFF. AirDrop discovery needs the NearbyInfo /
 * AirDrop Apple-manufacturer TLVs on air from a resolvable private address;
 * without those HCI commands nothing is discoverable, regardless of AWDL.
 *
 * This header only classifies what bluetoothd actually sends and what the
 * controller reports back, so the next boot log proves which layer stops:
 * no adv commands (stack/power/capability), adv commands rejected
 * (controller), or Apple TLVs on air (then look at AWDL/IDS). It never
 * logs addresses, IRKs, auth tags or identity hashes -- only address
 * class, own-address type, Apple TLV type mask and HCI status. It does
 * not synthesize Continuity payloads: NearbyInfo/AirDrop TLV contents are
 * derived from the signed-in Apple ID by nearbyd/sharingd and must not be
 * forged here.
 */
#ifndef PLJ110_BT_CONTINUITY_H
#define PLJ110_BT_CONTINUITY_H
#include <stdint.h>

enum plj110_bt_cont_kind {
    PLJ110_CONT_NONE = 0,
    PLJ110_CONT_RANDOM_ADDR,   /* a: 0 NRPA, 1 RPA, 2 reserved, 3 static */
    PLJ110_CONT_ADV_PARAMS,    /* a: adv type, b: own address type */
    PLJ110_CONT_ADV_DATA,      /* a: 0 data / 1 scan response, types: TLV mask */
    PLJ110_CONT_ADV_ENABLE,    /* a: enable */
    PLJ110_CONT_EXT_ADV,       /* a: opcode low byte, b: handle/own type */
    PLJ110_CONT_RESOLVING,     /* a: opcode low byte, b: value */
    PLJ110_CONT_CMD_COMPLETE,  /* opcode, status */
    PLJ110_CONT_RX_REPORT,     /* a: Apple reports in frame, types: TLV mask */
};

struct plj110_bt_cont_event {
    uint8_t kind, a, b;
    uint16_t opcode;
    uint32_t types;
    int16_t status;
};

struct plj110_bt_continuity {
    uint32_t generation;
    uint32_t random_addr_sets, rpa_sets;
    uint32_t adv_params, adv_data, apple_data, adv_on, adv_off;
    uint32_t ext_adv_cmds, resolving_adds, resolution_on;
    uint32_t rx_apple_reports;
    uint8_t last_random_class, last_own_type, adv_enabled;
};

/* Apple Continuity TLV types worth naming in logs (mask bit = type). */
#define PLJ110_CONT_TLV_AIRDROP     0x05
#define PLJ110_CONT_TLV_HANDOFF     0x0c
#define PLJ110_CONT_TLV_NEARBY_ACT  0x0f
#define PLJ110_CONT_TLV_NEARBY_INFO 0x10

static inline uint32_t
plj110_cont_apple_tlv_mask(const uint8_t *data, uint32_t len)
{
    uint32_t mask = 0, i = 0;
    while (i < len) {
        uint32_t adlen = data[i];
        if (!adlen || i + 1 + adlen > len) break;
        uint8_t adtype = data[i + 1];
        const uint8_t *v = data + i + 2;
        uint32_t vlen = adlen - 1;
        if (adtype == 0xff && vlen >= 2 && v[0] == 0x4c && v[1] == 0x00) {
            uint32_t j = 2;
            while (j + 2 <= vlen) {
                uint8_t t = v[j], tl = v[j + 1];
                if (j + 2 + tl > vlen) break;
                mask |= t < 31 ? (1u << t) : (1u << 31);
                j += 2 + tl;
            }
        }
        i += 1 + adlen;
    }
    return mask;
}

static inline struct plj110_bt_cont_event
plj110_cont_tx(struct plj110_bt_continuity *s, const uint8_t *p, uint32_t n,
           uint32_t generation)
{
    struct plj110_bt_cont_event e = {0, 0, 0, 0, 0, 0};
    if (n < 4 || p[0] != 1 || n != 4u + p[3]) return e;
    if (generation != s->generation) {
        *s = (struct plj110_bt_continuity){.generation = generation};
    }
    e.opcode = (uint16_t)(p[1] | ((uint16_t)p[2] << 8));
    switch (e.opcode) {
    case 0x0c03: /* HCI Reset: advertising/resolving state is gone. */
        s->adv_enabled = 0;
        s->resolution_on = 0;
        break;
    case 0x2005: /* LE Set Random Address: class is top two bits of MSB. */
        if (n != 10) break;
        e.kind = PLJ110_CONT_RANDOM_ADDR;
        e.a = (uint8_t)(p[9] >> 6);
        s->random_addr_sets++;
        if (e.a == 1) s->rpa_sets++;
        s->last_random_class = e.a;
        break;
    case 0x2006: /* LE Set Advertising Parameters (15 params). */
        if (n != 19) break;
        e.kind = PLJ110_CONT_ADV_PARAMS;
        e.a = p[8];  /* advertising type */
        e.b = p[9];  /* own address type: 0 public, 1 random, 2/3 RPA */
        s->adv_params++;
        s->last_own_type = e.b;
        break;
    case 0x2008: case 0x2009: /* adv data / scan response: len + 31 max */
        if (n < 5 || p[4] > 31 || n < 5u + p[4]) break;
        e.kind = PLJ110_CONT_ADV_DATA;
        e.a = e.opcode == 0x2009;
        e.types = plj110_cont_apple_tlv_mask(p + 5, p[4]);
        s->adv_data++;
        if (e.types) s->apple_data++;
        break;
    case 0x200a:
        if (n != 5) break;
        e.kind = PLJ110_CONT_ADV_ENABLE;
        e.a = p[4] ? 1 : 0;
        s->adv_enabled = e.a;
        if (e.a) s->adv_on++; else s->adv_off++;
        break;
    case 0x2035: case 0x2036: case 0x2037: case 0x2038: case 0x2039:
        e.kind = PLJ110_CONT_EXT_ADV;
        e.a = p[1];
        if (e.opcode == 0x2036 && n >= 15) e.b = p[14]; /* own addr type */
        else if (n >= 5) e.b = p[4];                    /* handle/enable */
        s->ext_adv_cmds++;
        if (e.opcode == 0x2037 && n >= 8 && n >= 8u + p[7])
            e.types = plj110_cont_apple_tlv_mask(p + 8, p[7]);
        break;
    case 0x2027: case 0x2028: case 0x2029: case 0x202d:
    case 0x202e: case 0x204e:
        e.kind = PLJ110_CONT_RESOLVING;
        e.a = p[1];
        e.b = n >= 5 ? p[4] : 0;
        if (e.opcode == 0x2027) s->resolving_adds++;
        if (e.opcode == 0x202d) s->resolution_on = e.b ? 1 : 0;
        break;
    default:
        e.opcode = 0;
        break;
    }
    if (!e.kind) e.opcode = 0;
    return e;
}

static inline int
plj110_cont_relevant(uint16_t op)
{
    switch (op) {
    case 0x2005: case 0x2006: case 0x2008: case 0x2009: case 0x200a:
    case 0x2027: case 0x2028: case 0x2029: case 0x202d: case 0x202e:
    case 0x2035: case 0x2036: case 0x2037: case 0x2038: case 0x2039:
    case 0x204e:
        return 1;
    default:
        return 0;
    }
}

static inline struct plj110_bt_cont_event
plj110_cont_rx(struct plj110_bt_continuity *s, const uint8_t *p, uint32_t n)
{
    struct plj110_bt_cont_event e = {0, 0, 0, 0, 0, 0};
    if (n < 3 || p[0] != 4 || n != 3u + p[2]) return e;
    if (p[1] == 0x0e && n >= 7) { /* Command Complete */
        uint16_t op = (uint16_t)(p[4] | ((uint16_t)p[5] << 8));
        if (!plj110_cont_relevant(op)) return e;
        e.kind = PLJ110_CONT_CMD_COMPLETE;
        e.opcode = op;
        e.status = p[6];
        return e;
    }
    if (p[1] != 0x3e || n < 5) return e; /* LE Meta */
    if (p[3] == 0x02) { /* legacy advertising report(s) */
        uint32_t off = 5, reports = p[4];
        for (uint32_t r = 0; r < reports; r++) {
            if (off + 9 > n) break;
            uint32_t dlen = p[off + 8];
            if (off + 9 + dlen + 1 > n) break;
            uint32_t mask = plj110_cont_apple_tlv_mask(p + off + 9, dlen);
            if (mask) { e.a++; e.types |= mask; s->rx_apple_reports++; }
            off += 9 + dlen + 1;
        }
    } else if (p[3] == 0x0d) { /* extended advertising report(s) */
        uint32_t off = 5, reports = p[4];
        for (uint32_t r = 0; r < reports; r++) {
            if (off + 25 > n) break;
            uint32_t dlen = p[off + 24];
            if (off + 25 + dlen > n) break;
            uint32_t mask = plj110_cont_apple_tlv_mask(p + off + 25, dlen);
            if (mask) { e.a++; e.types |= mask; s->rx_apple_reports++; }
            off += 25 + dlen;
        }
    }
    if (e.a) e.kind = PLJ110_CONT_RX_REPORT;
    return e;
}
#endif
