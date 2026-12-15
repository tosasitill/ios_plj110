/* Read-only helper for an ordinary signed iOS test app. No private API. */
#ifndef X9_BT_APP_EVIDENCE_H
#define X9_BT_APP_EVIDENCE_H
#include <stdbool.h>
#include <stdint.h>

enum {
    X9_BT_ROUTE_A2DP_OUT = 1u<<0,
    X9_BT_ROUTE_HFP_OUT = 1u<<1,
    X9_BT_ROUTE_HFP_IN = 1u<<2,
    X9_BT_ROUTE_LE_OUT = 1u<<3,
    X9_BT_ROUTE_LE_IN = 1u<<4,
    X9_BT_ROUTE_OTHER_OUT = 1u<<5,
    X9_BT_ROUTE_OTHER_IN = 1u<<6
};

enum x9_bt_app_route {
    X9_BT_APP_ROUTE_EMPTY,
    X9_BT_APP_ROUTE_A2DP,
    X9_BT_APP_ROUTE_HFP,
    X9_BT_APP_ROUTE_LE_OR_MIXED,
    X9_BT_APP_ROUTE_OTHER
};

/* Pure mask interpretation, not media playback or microphone verification. */
static inline enum x9_bt_app_route x9_bt_classify_route(uint32_t mask)
{
    const uint32_t out=X9_BT_ROUTE_A2DP_OUT|X9_BT_ROUTE_HFP_OUT|
                       X9_BT_ROUTE_LE_OUT|X9_BT_ROUTE_OTHER_OUT;
    if(!mask) return X9_BT_APP_ROUTE_EMPTY;
    if((mask&out)==X9_BT_ROUTE_A2DP_OUT && !(mask&(X9_BT_ROUTE_HFP_IN|X9_BT_ROUTE_LE_IN)))
        return X9_BT_APP_ROUTE_A2DP;
    if(mask==(X9_BT_ROUTE_HFP_OUT|X9_BT_ROUTE_HFP_IN)) return X9_BT_APP_ROUTE_HFP;
    if(mask&(X9_BT_ROUTE_A2DP_OUT|X9_BT_ROUTE_HFP_OUT|X9_BT_ROUTE_HFP_IN|
             X9_BT_ROUTE_LE_OUT|X9_BT_ROUTE_LE_IN)) return X9_BT_APP_ROUTE_LE_OR_MIXED;
    return X9_BT_APP_ROUTE_OTHER;
}

#if defined(__OBJC__)
@class AVAudioSession;
uint32_t x9_bt_app_current_route(AVAudioSession *session);
#endif
#endif
