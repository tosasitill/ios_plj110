#ifndef PLJ110_PD_CABLE_PROOF_H
#define PLJ110_PD_CABLE_PROOF_H
#include <stdint.h>

// A limit check on a private, authenticated controller response. It cannot
// discover an e-marker, enable VCONN, grant power, or authenticate a cable.
struct PLJ110PDCableProof {
    uint64_t epoch, ticket, cable, observed, expires;
    uint32_t vdmHeader, identityHeader, cableVDO;
    unsigned objectCount;
    bool sopPrime, discoveredThisAttach;
    bool allowsAbove3A(uint64_t e, uint64_t t, uint64_t c, uint64_t at) const {
        // OPPO pd_core.h: USB_SID_PD, structured Discover Identity ACK,
        // UFP/cable product type of a passive plug, and CABLE_CURR_5A.
        // This first supported layout deliberately excludes active cables:
        // they have separate power/identity/control requirements.
        return epoch == e && ticket == t && cable && cable == c &&
            observed <= at && at < expires && sopPrime && discoveredThisAttach &&
            objectCount == 5 && (vdmHeader >> 16) == 0xff00 &&
            (vdmHeader & 0x87ff) == 0x8041 &&
            ((identityHeader >> 27) & 7u) == 3 && (identityHeader & 0xffffu) &&
            ((cableVDO >> 5) & 3u) == 2u;
    }
};
#endif
