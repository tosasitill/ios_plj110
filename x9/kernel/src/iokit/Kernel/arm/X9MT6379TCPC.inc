/*
 * PLJ110 MT6379 TCPC: non-consuming view of the parent SPMI device only.
 * No IRQ ownership, RX FIFO access, reset, alert acknowledgement or changes
 * to CC, power or charger policy. A stable CC indication is not a contract.
 *
 * OPPO MT6993: tcpc_mt6379.c (rg_xlate, mt6379_check_revision,
 * mt6379_get_cc, mt6379_get_alert_status_and_mask, mt6379_vbus_change_helper),
 * inc/std_tcpci_v10.h, drivers/mfd/mt6379.h and mt6379-core.c.
 */
extern "C" int sweet_x9_arg(const char *, int);

enum X9PortState {
    X9PortOff, X9PortUnavailable, X9PortWrongID, X9PortReadError,
    X9PortChanging, X9PortFault, X9PortOtherRole, X9PortInconsistent,
    X9PortOpen, X9PortSinkCC1, X9PortSinkCC2
};

struct X9PortSample {
    uint8_t role, cc, mtst1, fault, alertLow, alertHigh;
    unsigned alerts() const { return ((unsigned)alertHigh << 8) | alertLow; }
    bool same(const X9PortSample &s) const {
        return role == s.role && cc == s.cc && mtst1 == s.mtst1 &&
            fault == s.fault && alerts() == s.alerts();
    }
};

// TCPC logical bank zero maps to 0x0400, NOT the parent PMU bank.
// Positive allowlist; never forward arbitrary register indices to SWINF.
static bool x9TcpcRead(unsigned offset, uint8_t *value) {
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

static bool x9TcpcReadPort(X9PortSample &s) {
    return x9TcpcRead(0x1a, &s.role) && x9TcpcRead(0x1d, &s.cc) &&
        x9TcpcRead(0x9f, &s.mtst1) && x9TcpcRead(0x1f, &s.fault) &&
        x9TcpcRead(0x10, &s.alertLow) && x9TcpcRead(0x11, &s.alertHigh);
}

// Caller holds X9PMIF. Re-prove identity on each poll. The r93 PLJ110
// captured SID14 DEV_INFO=75; reject even an untested MT6379 revision.
static X9PortState x9TcpcSampleLocked(bool external, X9PortSample &out) {
    out = {};
    if (!gaugePMIF || !(gr(gaugePMIF, 0) & 1)) return X9PortUnavailable;
    uint8_t dev, low, high;
    if (!chargerByte(0, &dev)) return X9PortReadError;
    if (dev != 0x75) return X9PortWrongID;
    if (!x9TcpcRead(0, &low) || !x9TcpcRead(1, &high)) return X9PortReadError;
    if (low != 0xcf || high != 0x29) return X9PortWrongID;
    if (!x9TcpcRead(2, &low) || !x9TcpcRead(3, &high)) return X9PortReadError;
    if (low != 0x79 || high != 0x63) return X9PortWrongID;

    // SWINF single-byte reads are not atomic across the register set.
    X9PortSample first, second;
    if (!x9TcpcReadPort(first) || !x9TcpcReadPort(second)) return X9PortReadError;
    if (!first.same(second)) return X9PortChanging;
    out = second;
    if (out.fault || (out.mtst1 & 4) || (out.alerts() & 0x200)) return X9PortFault;
    if (out.cc & 0x20) return X9PortChanging; // DRP toggling
    bool vbus = (out.mtst1 & 0x20) != 0;
    if ((vbus && (out.mtst1 & 2)) || vbus != external) return X9PortInconsistent;
    unsigned cc1 = out.cc & 3, cc2 = (out.cc >> 2) & 3;
    if (!cc1 && !cc2) return vbus ? X9PortInconsistent : X9PortOpen;
    if (cc1 && cc2) return X9PortOtherRole; // accessory or ambiguous
    unsigned termination = (out.role >> (cc1 ? 0 : 2)) & 3;
    bool sink = (out.role & 0x40) ? (out.cc & 0x10) != 0 : termination == 2;
    if (!sink) return X9PortOtherRole;
    if (!vbus) return X9PortInconsistent;
    return cc1 ? X9PortSinkCC1 : X9PortSinkCC2;
}

// Single gauge worker, AFTER battery publication and release of its bus lock.
// Return only the current poll result, not a cached controller/session state.
static X9PortState x9TcpcObserve(bool external, bool recovered) {
    static bool stopped;
    if (stopped || !sweet_board_x9() || gaugeType != 0x4231 ||
        sweet_x9_arg("x9_tcpc_ro", 0) != 1) return X9PortOff;
    X9PortSample s = {};
    X9PortState state = X9PortUnavailable;
    if (!X9PMIFAcquire()) {
        state = x9TcpcSampleLocked(external, s);
        X9PMIFRelease();
    }
    if (state == X9PortUnavailable || state == X9PortWrongID || state == X9PortReadError)
        stopped = true; // no retries or attempted bus recovery after unsafe access
    static const char *const names[] = {
        "off", "unavailable", "id-mismatch", "read-error", "changing",
        "fault", "other-role", "inconsistent", "open", "sink-cc1", "sink-cc2"
    };
    static X9PortState previous;
    static X9PortSample last;
    if (recovered || state != previous || !s.same(last)) {
        if (stopped || state == X9PortChanging)
            IOLog("X9 TCPC: read-only state=%s stopped=%d\n", names[state], stopped);
        else
            IOLog("X9 TCPC: read-only state=%s role=%02x cc=%02x mtst1=%02x "
                  "fault=%02x alert=%04x contract=unobserved\n", names[state],
                  s.role, s.cc, s.mtst1, s.fault, s.alerts());
        previous = state;
        last = s;
    }
    return state;
}
