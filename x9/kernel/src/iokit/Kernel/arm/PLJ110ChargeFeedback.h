#ifndef PLJ110_CHARGE_FEEDBACK_H
#define PLJ110_CHARGE_FEEDBACK_H
#include <stdint.h>

enum class PLJ110ChargePortMode : uint8_t { None, PD, PPS, SuperVOOC, UFCS };

// A board snapshot is not a policy. It may only narrow a protected owner's
// decisions. Never derive identities, rail limits or feedback from an RDO,
// a PMIC enable bit, a single pump, or the battery's signed net current.
class PLJ110ChargeFeedback {
public:
    using Mode = PLJ110ChargePortMode;
    struct Frame {
        uint64_t epoch, ticket, sequence, observed, expires;
        // Opaque nonzero binding generations, not personal identifiers.
        uint64_t controller, adapter, cable;
        unsigned inputMV, inputMA, cellMV;
        int cellMA, temperatureCenti; // positive into the battery
        // Live board-policy limits. No PLJ110 default setpoints or tolerances.
        unsigned minInputMV, maxInputMV, maxInputMA, minCellMV, maxCellMV, maxChargeMA, maxDischargeMA;
        int coldCenti, hotCenti;
        unsigned adapterMV, adapterMA, cableMV, cableMA;
        bool attachedSink, watchdog, batteryOK, connectorOK, protectionOK, fault;
        bool qualified, totalInput; // independent auth/identity, calibrated aggregate rail
        Mode measuredMode;
        unsigned transaction; // PD Request transaction, zero for vendor
    };
    struct Reading {
        Mode mode;
        uint64_t observed, expires;
        unsigned mv, ma;
        bool valid(uint64_t now) const {
            return mode != Mode::None && observed <= now && now < expires && mv && ma;
        }
        uint64_t microwatts() const { return (uint64_t)mv * ma; }
    };
    bool observe(const Frame &f, uint64_t epoch, uint64_t ticket, uint64_t now,
                 bool requireSource, Mode confirmed = Mode::None, unsigned transaction = 0) {
        if (!epoch || !ticket || f.epoch != epoch || f.ticket != ticket ||
            !f.sequence || !f.controller || f.observed > now || now >= f.expires ||
            !f.attachedSink || !f.watchdog || !f.batteryOK || !f.connectorOK ||
            !f.protectionOK || f.fault || !f.minInputMV || !f.maxInputMA ||
            f.inputMV < f.minInputMV || f.inputMV > f.maxInputMV ||
            f.inputMA > f.maxInputMA || !f.minCellMV || !f.maxChargeMA ||
            f.cellMV < f.minCellMV || f.cellMV > f.maxCellMV ||
            (f.cellMA > 0 && unsigned(f.cellMA) > f.maxChargeMA) ||
            (f.cellMA < 0 && -int64_t(f.cellMA) > f.maxDischargeMA) ||
            f.temperatureCenti <= f.coldCenti || f.temperatureCenti >= f.hotCenti)
            return false;
        if (last_.ticket == ticket &&
            (last_.epoch != epoch || last_.controller != f.controller ||
             f.sequence <= last_.sequence || f.observed < last_.observed ||
             now >= last_.expires ||
             (last_.adapter && last_.adapter != f.adapter) ||
             (last_.cable && last_.cable != f.cable))) return false;
        if ((requireSource || confirmed != Mode::None) &&
            (!f.adapter || !f.cable || !f.qualified || !f.totalInput ||
             !f.cableMA || !f.adapterMA || f.inputMV > f.adapterMV ||
             f.inputMV > f.cableMV || f.inputMA > f.adapterMA || f.inputMA > f.cableMA))
            return false;
        if (confirmed != Mode::None &&
            (f.measuredMode != confirmed || f.transaction != transaction)) return false;
        last_ = f;
        return true;
    }
    bool allows(unsigned mv, unsigned ma) const {
        return mv && ma && last_.qualified && last_.totalInput && last_.adapter && last_.cable &&
            last_.inputMV <= last_.adapterMV && last_.inputMV <= last_.cableMV &&
            last_.inputMA <= last_.adapterMA && last_.inputMA <= last_.cableMA &&
            mv >= last_.minInputMV && mv <= last_.maxInputMV &&
            mv <= last_.cableMV && mv <= last_.adapterMV &&
            ma <= last_.maxInputMA && ma <= last_.cableMA && ma <= last_.adapterMA;
    }
    uint64_t cableID() const { return last_.cable; }
    Reading reading(uint64_t until) const {
        return {last_.measuredMode, last_.observed,
                last_.expires < until ? last_.expires : until, last_.inputMV, last_.inputMA};
    }
private:
    Frame last_ = {};
};
#endif
