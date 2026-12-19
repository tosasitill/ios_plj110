/* MT6653: use the controller's standard extended scanner for legacy 1M
 * requests when both extended commands were advertised in this reset
 * epoch. Preserve the host transaction, including its actual HCI status. */
#ifndef PLJ110_BT_SCAN_H
#define PLJ110_BT_SCAN_H
#include <stdint.h>
struct plj110_bt_scan {
    uint32_t generation;
    uint8_t supported, pending, extended, have_random_addr;
    uint8_t last_type, last_own, last_policy, last_enable, last_dup;
};
static inline void
plj110_scan_rx(struct plj110_bt_scan *s,uint8_t *p,uint32_t n)
{
    if(n<7 || p[0]!=4 || n!=3u+p[2])return;
    if(p[1]==0x0e && p[4]==2 && p[5]==0x10) {
        /* Read Local Supported Commands: status, then 64 bitmap octets.
         * 24A446 command descriptors 2041/2042: byte 37, masks 20/40. */
        s->supported=(n==71 && !p[6] && (p[7+37]&0x60)==0x60);
        return;
    }
    if(!s->pending || n!=7 || (p[1]!=0x0e && p[1]!=0x0f))return;
    unsigned off=p[1]==0x0e?4:5;
    if(p[off+1]!=0x20 || p[off]!=s->pending)return;
    if(s->pending==0x41 && !p[p[1]==0x0e?6:3])s->extended=1;
    p[off]=s->pending==0x41?0x0b:0x0c;
    s->pending=0;
}
static inline uint32_t
plj110_scan_tx(struct plj110_bt_scan *s,uint8_t *p,uint32_t n,uint32_t capacity,uint32_t generation)
{
    if(n<4 || p[0]!=1 || n!=4u+p[3])return n;
    if(generation!=s->generation || (p[1]==3 && p[2]==0x0c))
        *s=(struct plj110_bt_scan){.generation=generation};
    if(p[2]==0x20 && p[1]==0x05 && n==10) {
        s->have_random_addr=1;
        return n;
    }
    if(!s->supported || s->pending || p[2]!=0x20)return n;
    /* A host requesting legacy advertising reports also needs subevent
     * 0x0d after switching to extended scanning. Do not enable reports
     * if the host disabled them. */
    if(p[1]==1 && n==12 && (p[4]&2))p[5]|=0x10;
    if(p[1]==0x0b && n==11 && capacity>=12) {
        uint8_t type=p[4],own=p[9],policy=p[10];
        s->last_type=type;s->last_own=own;s->last_policy=policy;
        /* Core Spec 7.8.65: LE Set Extended Scan Enable (0x2042) returns
         * 0x12 (Invalid HCI Command Parameters) if Own_Address_Type selects
         * a random address (1 or 3) before LE Set Random Address (0x2005)
         * has been sent in this reset epoch. Fall back to the matching
         * public address type (0 or 2) when no random address exists. */
        if(!s->have_random_addr && (own==1 || own==3))own=(uint8_t)(own-1);
        for(int i=8;i>=4;--i)p[i+3]=p[i]; /* bytes 4..8 -> 7..11 */
        p[4]=own;p[5]=policy;p[6]=1; /* scanning PHY LE 1M */
        p[1]=s->pending=0x41;p[3]=8;
        return 12;
    }
    if(p[1]==0x0c && n==6 && capacity>=10 && s->extended) {
        s->last_enable=p[4];s->last_dup=p[5];
        p[1]=s->pending=0x42;p[3]=6;
        if(p[5]>1)p[5]=1; /* Duration=0/Period=0 forbids mode 2 */
        p[6]=p[7]=p[8]=p[9]=0; /* legacy scan has no duration or period */
        return 10;
    }
    return n;
}
#endif
