/* Externally driven by a normal test app, after the user chooses a route.
 * Does not start or activate a session, play/record, prompt, scan or connect. */
#import <AVFAudio/AVFAudio.h>
#import "PLJ110BTAppEvidence.h"

uint32_t plj110_bt_app_current_route(AVAudioSession *session)
{
    AVAudioSessionRouteDescription *route=session.currentRoute;
    uint32_t flags=0;
    for(AVAudioSessionPortDescription *p in route.outputs) {
        if([p.portType isEqualToString:AVAudioSessionPortBluetoothA2DP]) flags|=PLJ110_BT_ROUTE_A2DP_OUT;
        else if([p.portType isEqualToString:AVAudioSessionPortBluetoothHFP]) flags|=PLJ110_BT_ROUTE_HFP_OUT;
        else if([p.portType isEqualToString:AVAudioSessionPortBluetoothLE]) flags|=PLJ110_BT_ROUTE_LE_OUT;
        else flags|=PLJ110_BT_ROUTE_OTHER_OUT;
    }
    for(AVAudioSessionPortDescription *p in route.inputs) {
        if([p.portType isEqualToString:AVAudioSessionPortBluetoothHFP]) flags|=PLJ110_BT_ROUTE_HFP_IN;
        else if([p.portType isEqualToString:AVAudioSessionPortBluetoothLE]) flags|=PLJ110_BT_ROUTE_LE_IN;
        else flags|=PLJ110_BT_ROUTE_OTHER_IN;
    }
    return flags; /* No device names, identifiers, channels or samples. */
}
