#include <assert.h>
#include <string.h>
#include "../kernel/src/bsd/dev/plj110_bt_scan.h"

int main(void)
{
    struct plj110_bt_scan scan={.generation=7};
    uint8_t commands[71]={4,14,68,1,2,16,0};
    uint8_t params[12]={1,11,32,7,1,64,0,48,0,1,2};
    uint8_t enable[10]={1,12,32,2,1,1};
    uint8_t done[]={4,14,4,1,65,32,12};
    commands[44]=32;
    plj110_scan_rx(&scan,commands,sizeof(commands));
    assert(!scan.supported && plj110_scan_tx(&scan,params,11,12,7)==11);
    commands[44]=96;
    plj110_scan_rx(&scan,commands,sizeof(commands));
    uint8_t mask[12]={1,1,32,8,2,1};
    assert(plj110_scan_tx(&scan,mask,12,12,7)==12 && mask[5]==17);
    mask[4]=mask[5]=0;
    assert(plj110_scan_tx(&scan,mask,12,12,7)==12 && !mask[5]);
    assert(scan.supported && plj110_scan_tx(&scan,params,11,11,7)==11);
    assert(plj110_scan_tx(&scan,params,11,12,7)==12);
    /* No 0x2005 random address yet: own=1 falls back to own=0 (public). */
    assert(!memcmp(params,(uint8_t[]){1,65,32,8,0,2,1,1,64,0,48,0},12));
    done[4]=66;
    plj110_scan_rx(&scan,done,7);
    assert(done[4]==66 && scan.pending==65);
    done[4]=65;
    plj110_scan_rx(&scan,done,7);
    assert(done[4]==11 && done[6]==12 && !scan.pending);
    assert(!scan.extended && plj110_scan_tx(&scan,enable,6,10,7)==6);
    uint8_t set_rand[10]={1,5,32,6,0x11,0x22,0x33,0x44,0x55,0xc0};
    assert(plj110_scan_tx(&scan,set_rand,10,10,7)==10 && scan.have_random_addr);
    uint8_t retry[12]={1,11,32,7,1,64,0,48,0,1,2};
    assert(plj110_scan_tx(&scan,retry,11,12,7)==12);
    /* After 0x2005, own=1 is preserved. */
    assert(!memcmp(retry,(uint8_t[]){1,65,32,8,1,2,1,1,64,0,48,0},12));
    done[4]=65;done[6]=0;
    plj110_scan_rx(&scan,done,7);
    assert(scan.extended && plj110_scan_tx(&scan,enable,6,10,7)==10);
    assert(!memcmp(enable,(uint8_t[]){1,66,32,6,1,1,0,0,0,0},10));
    uint8_t status[]={4,15,4,1,1,66,32};
    plj110_scan_rx(&scan,status,7);
    assert(status[3]==1 && status[5]==12 && !scan.pending);
    uint8_t reset[]={1,3,12,0};
    assert(plj110_scan_tx(&scan,reset,4,4,8)==4 && !scan.supported && !scan.extended);
    commands[6]=1;
    plj110_scan_rx(&scan,commands,sizeof(commands));
    assert(!scan.supported);
}
