/* Read-only helper for an ordinary signed iOS test app. No private API. */
#ifndef PLJ110_BT_APP_EVIDENCE_H
#define PLJ110_BT_APP_EVIDENCE_H
#include <stdbool.h>
#include <stdint.h>

enum {
    PLJ110_BT_ROUTE_A2DP_OUT = 1u<<0,
    PLJ110_BT_ROUTE_HFP_OUT = 1u<<1,
    PLJ110_BT_ROUTE_HFP_IN = 1u<<2,
    PLJ110_BT_ROUTE_LE_OUT = 1u<<3,
    PLJ110_BT_ROUTE_LE_IN = 1u<<4,
    PLJ110_BT_ROUTE_OTHER_OUT = 1u<<5,
    PLJ110_BT_ROUTE_OTHER_IN = 1u<<6
};

enum plj110_bt_app_route {
    PLJ110_BT_APP_ROUTE_EMPTY,
    PLJ110_BT_APP_ROUTE_A2DP,
    PLJ110_BT_APP_ROUTE_HFP,
    PLJ110_BT_APP_ROUTE_LE_OR_MIXED,
    PLJ110_BT_APP_ROUTE_OTHER
};

/* Pure mask interpretation, not media playback or microphone verification. */
static inline enum plj110_bt_app_route plj110_bt_classify_route(uint32_t mask)
{
    const uint32_t out=PLJ110_BT_ROUTE_A2DP_OUT|PLJ110_BT_ROUTE_HFP_OUT|
                       PLJ110_BT_ROUTE_LE_OUT|PLJ110_BT_ROUTE_OTHER_OUT;
    if(!mask) return PLJ110_BT_APP_ROUTE_EMPTY;
    if((mask&out)==PLJ110_BT_ROUTE_A2DP_OUT && !(mask&(PLJ110_BT_ROUTE_HFP_IN|PLJ110_BT_ROUTE_LE_IN)))
        return PLJ110_BT_APP_ROUTE_A2DP;
    if(mask==(PLJ110_BT_ROUTE_HFP_OUT|PLJ110_BT_ROUTE_HFP_IN)) return PLJ110_BT_APP_ROUTE_HFP;
    if(mask&(PLJ110_BT_ROUTE_A2DP_OUT|PLJ110_BT_ROUTE_HFP_OUT|PLJ110_BT_ROUTE_HFP_IN|
             PLJ110_BT_ROUTE_LE_OUT|PLJ110_BT_ROUTE_LE_IN)) return PLJ110_BT_APP_ROUTE_LE_OR_MIXED;
    return PLJ110_BT_APP_ROUTE_OTHER;
}

#if defined(__OBJC__)
@class AVAudioSession;
uint32_t plj110_bt_app_current_route(AVAudioSession *session);
#endif
#endif
