/*
 * PLJ110 MT6379 TCPC: non-consuming view of the parent SPMI device only.
 * No IRQ ownership, RX FIFO access, reset, alert acknowledgement or changes
 * to CC, power or charger policy. A stable CC indication is not a contract.
 *
 * OPPO MT6993: tcpc_mt6379.c (rg_xlate, mt6379_check_revision,
 * mt6379_get_cc, mt6379_get_alert_status_and_mask, mt6379_vbus_change_helper),
 * inc/std_tcpci_v10.h, drivers/mfd/mt6379.h and mt6379-core.c.
 */
extern "C" int plj110_arg(const char *, int);

enum PLJ110PortState {
    PLJ110PortOff, PLJ110PortUnavailable, PLJ110PortWrongID, PLJ110PortReadError,
    PLJ110PortChanging, PLJ110PortFault, PLJ110PortOtherRole, PLJ110PortInconsistent,
    PLJ110PortOpen, PLJ110PortSinkCC1, PLJ110PortSinkCC2
};

struct PLJ110PortSample {
    uint8_t role, cc, mtst1, fault, alertLow, alertHigh;
    unsigned alerts() const { return ((unsigned)alertHigh << 8) | alertLow; }
    bool same(const PLJ110PortSample &s) const {
        return role == s.role && cc == s.cc && mtst1 == s.mtst1 &&
            fault == s.fault && alerts() == s.alerts();
    }
};

// TCPC logical bank zero maps to 0x0400, NOT the parent PMU bank.
// Positive allowlist; never forward arbitrary register indices to SWINF.
static bool plj110TcpcRead(unsigned offset, uint8_t *value) {
    switch (offset) {
        case 0x00: case 0x01: case 0x02: case 0x03: // VID/PID, little endian
        case 0x10: case 0x11:                       // ALERT (clear by write)
        case 0x1a: case 0x1d: case 0x1f:            // ROLE, CC, FAULT (W1C)
        case 0x9f:                                  // MTST1 (not MTINT1)
            return chargerByte(0x400 + offset, value);
        default:
            return false;
    }
}

static bool plj110TcpcReadPort(PLJ110PortSample &s) {
    return plj110TcpcRead(0x1a, &s.role) && plj110TcpcRead(0x1d, &s.cc) &&
        plj110TcpcRead(0x9f, &s.mtst1) && plj110TcpcRead(0x1f, &s.fault) &&
        plj110TcpcRead(0x10, &s.alertLow) && plj110TcpcRead(0x11, &s.alertHigh);
}

// Caller holds PLJ110PMIF. Re-prove identity on each poll. The r93 PLJ110
// captured SID14 DEV_INFO=75; reject even an untested MT6379 revision.
static PLJ110PortState plj110TcpcSampleLocked(bool external, PLJ110PortSample &out) {
    out = {};
    if (!gaugePMIF || !(gr(gaugePMIF, 0) & 1)) return PLJ110PortUnavailable;
    uint8_t dev, low, high;
    if (!chargerByte(0, &dev)) return PLJ110PortReadError;
    if (dev != 0x75) return PLJ110PortWrongID;
    if (!plj110TcpcRead(0, &low) || !plj110TcpcRead(1, &high)) return PLJ110PortReadError;
    if (low != 0xcf || high != 0x29) return PLJ110PortWrongID;
    if (!plj110TcpcRead(2, &low) || !plj110TcpcRead(3, &high)) return PLJ110PortReadError;
    if (low != 0x79 || high != 0x63) return PLJ110PortWrongID;

    // SWINF single-byte reads are not atomic across the register set.
    PLJ110PortSample first, second;
    if (!plj110TcpcReadPort(first) || !plj110TcpcReadPort(second)) return PLJ110PortReadError;
    if (!first.same(second)) return PLJ110PortChanging;
    out = second;
    if (out.fault || (out.mtst1 & 4) || (out.alerts() & 0x200)) return PLJ110PortFault;
    if (out.cc & 0x20) return PLJ110PortChanging; // DRP toggling
    bool vbus = (out.mtst1 & 0x20) != 0;
    if ((vbus && (out.mtst1 & 2)) || vbus != external) return PLJ110PortInconsistent;
    unsigned cc1 = out.cc & 3, cc2 = (out.cc >> 2) & 3;
    if (!cc1 && !cc2) return vbus ? PLJ110PortInconsistent : PLJ110PortOpen;
    if (cc1 && cc2) return PLJ110PortOtherRole; // accessory or ambiguous
    unsigned termination = (out.role >> (cc1 ? 0 : 2)) & 3;
    bool sink = (out.role & 0x40) ? (out.cc & 0x10) != 0 : termination == 2;
    if (!sink) return PLJ110PortOtherRole;
    if (!vbus) return PLJ110PortInconsistent;
    return cc1 ? PLJ110PortSinkCC1 : PLJ110PortSinkCC2;
}

// Single gauge worker, AFTER battery publication and release of its bus lock.
// Return only the current poll result, not a cached controller/session state.
static PLJ110PortState plj110TcpcObserve(bool external, bool recovered) {
    static bool stopped;
    if (stopped || !plj110_board() || gaugeType != 0x4231 ||
        plj110_arg("plj110_tcpc_ro", 0) != 1) return PLJ110PortOff;
    PLJ110PortSample s = {};
    PLJ110PortState state = PLJ110PortUnavailable;
    if (!PLJ110PMIFAcquire()) {
        state = plj110TcpcSampleLocked(external, s);
        PLJ110PMIFRelease();
    }
    if (state == PLJ110PortUnavailable || state == PLJ110PortWrongID || state == PLJ110PortReadError)
        stopped = true; // no retries or attempted bus recovery after unsafe access
    static const char *const names[] = {
        "off", "unavailable", "id-mismatch", "read-error", "changing",
        "fault", "other-role", "inconsistent", "open", "sink-cc1", "sink-cc2"
    };
    static PLJ110PortState previous;
    static PLJ110PortSample last;
    if (recovered || state != previous || !s.same(last)) {
        if (stopped || state == PLJ110PortChanging)
            IOLog("PLJ110 TCPC: read-only state=%s stopped=%d\n", names[state], stopped);
        else
            IOLog("PLJ110 TCPC: read-only state=%s role=%02x cc=%02x mtst1=%02x "
                  "fault=%02x alert=%04x contract=unobserved\n", names[state],
                  s.role, s.cc, s.mtst1, s.fault, s.alerts());
        previous = state;
        last = s;
    }
    return state;
}
