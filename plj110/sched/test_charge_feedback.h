// Compressed synthetic profile for host tests only; never a board policy.
#ifndef TEST_CHARGE_FEEDBACK_H
#define TEST_CHARGE_FEEDBACK_H
#include "PLJ110ChargeFeedback.h"
static PLJ110ChargeFeedback::Frame testPath(uint64_t e, uint64_t t, uint64_t seq, uint64_t ms,
                                        PLJ110ChargePortMode mode, unsigned tx = 0) {
    return {e, t, seq, ms, 850, 1, 2, 3, 4980, 355, 4020, 205, 2500,
            4500, 5200, 500, 3000, 4400, 600, 700, 1000, 4000,
            5200, 500, 5200, 500, true, true, true, true, true, false, true, true, mode, tx};
}
static constexpr unsigned badPaths = 24;
static void damagePath(PLJ110ChargeFeedback::Frame &f, unsigned i) {
    switch (i) {
        case 0: ++f.controller; break;
        case 1: ++f.adapter; break;
        case 2: ++f.cable; break;
        case 3: f.totalInput = false; break;
        case 4: f.watchdog = false; break;
        case 5: f.connectorOK = false; break;
        case 6: f.protectionOK = false; break;
        case 7: f.batteryOK = false; break;
        case 8: f.fault = true; break;
        case 9: f.qualified = false; break;
        case 10: f.cellMA = INT32_MIN; break;
        case 11: f.cellMA = INT32_MAX; break;
        case 12: f.cellMV = f.minCellMV - 1; break;
        case 13: f.cellMV = f.maxCellMV + 1; break;
        case 14: f.temperatureCenti = f.hotCenti; break;
        case 15: f.temperatureCenti = f.coldCenti; break;
        case 16: f.inputMA = f.maxInputMA + 1; break;
        case 17: f.inputMV = f.maxInputMV + 1; break;
        case 18: f.expires = f.observed; break;
        case 19: f.sequence = 1; break;
        case 20: f.adapterMA = f.inputMA - 1; break;
        case 21: f.cableMV = f.inputMV - 1; break;
        case 22: f.measuredMode = PLJ110ChargePortMode::None; break;
        case 23: ++f.transaction; break;
    }
}
#endif
