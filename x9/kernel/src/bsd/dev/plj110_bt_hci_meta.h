/* Allowlisted acceptance evidence from Bluetooth Core v6.1 Vol 4 Part E.
 * No handles, addresses, key material, media, command payloads or RSSI.
 * A controller event is not proof of UI presence, stored bond, or audio. */
#ifndef PLJ110_BT_HCI_META_H
#define PLJ110_BT_HCI_META_H
#include <stdint.h>
#include <stdbool.h>

struct plj110_bt_hci_meta {
    const char *kind;
    uint32_t code, status;
};

/* Validate packed LE report lengths before claiming a report was observed.
 * Each legacy entry has 10 fixed bytes; extended entries have 24.
 * Scan-enable completion alone never becomes an observation. */
static inline bool plj110_bt_reports(const uint8_t *p,uint32_t n,uint32_t fixed)
{
    if(!n || !p[0]) return false;
    uint32_t reports=p[0];
    ++p; --n;
    while(reports--) {
        if(n<fixed) return false;
        uint32_t data=p[fixed==10?8:23];
        if(data>n-fixed) return false;
        p+=fixed+data; n-=fixed+data;
    }
    return !n;
}

static inline struct plj110_bt_hci_meta plj110_bt_hci_meta(const uint8_t *p,uint32_t n,bool tx)
{
    struct plj110_bt_hci_meta m={0};
    if(!p || !n) return m;
    if(tx && p[0]==1 && n>=4 && n==4u+p[3])
        return (struct plj110_bt_hci_meta){"tx-command",p[1]|((uint32_t)p[2]<<8),0};
    if((p[0]==2 || p[0]==5) && n>=5 &&
       n==5u+p[3]+((uint32_t)(p[4]&(p[0]==5?0x3f:0xff))<<8))
        return (struct plj110_bt_hci_meta){tx?"tx-data":"rx-data",p[0],0};
    if(p[0]==3 && n>=4 && n==4u+p[3])
        return (struct plj110_bt_hci_meta){tx?"tx-data":"rx-data",3,0};
    if(tx || p[0]!=4 || n<3 || n!=3u+p[2]) return m;

    switch(p[1]) {
    case 0x0e: /* command complete: status is first return byte for Reset. */
        if(n==7 && p[4]==3 && p[5]==12)
            return (struct plj110_bt_hci_meta){"reset-complete",0x0c03,p[6]};
        break;
    case 0x0f:
        if(n==7) return (struct plj110_bt_hci_meta){"command-status",p[5]|((uint32_t)p[6]<<8),p[3]};
        break;
    case 0x02: /* inquiry result: count + N 14-byte entries */
    case 0x22: /* inquiry result with RSSI */
        if(n>4 && p[3] && n==4u+14u*p[3])
            return (struct plj110_bt_hci_meta){"classic-report",p[1],0};
        break;
    case 0x2f: /* extended inquiry result contains exactly one report */
        if(n==258 && p[3]==1) return (struct plj110_bt_hci_meta){"classic-report",p[1],0};
        break;
    case 0x03:
        if(n==14 && p[12]==1) return (struct plj110_bt_hci_meta){"classic-link",p[1],p[3]};
        break;
    case 0x05:
        if(n==7) return (struct plj110_bt_hci_meta){"disconnect",p[1],p[3]};
        break;
    case 0x06:
        if(n==6) return (struct plj110_bt_hci_meta){"authentication",p[1],p[3]};
        break;
    case 0x08: case 0x59:
        if(n==(p[1]==0x08?7u:8u) && p[6]<=2)
            return (struct plj110_bt_hci_meta){p[6]?"encrypted":"encryption-off",p[1],p[3]};
        break;
    case 0x18: /* Classic link key notification, never emit the key or type. */
        if(n==26) return (struct plj110_bt_hci_meta){"classic-key-event",p[1],0};
        break;
    case 0x2c:
        if(n==20) return (struct plj110_bt_hci_meta){"sync-link",p[1],p[3]};
        break;
    case 0x36:
        if(n==10) return (struct plj110_bt_hci_meta){"simple-pairing",p[1],p[3]};
        break;
    case 0x3e:
        if(n<5) break;
        if((p[3]==1 && n==22) || (p[3]==0x0a && n==34) ||
           (p[3]==0x29 && n==37))
            return (struct plj110_bt_hci_meta){"le-link",p[3],p[4]};
        if((p[3]==0x02 && plj110_bt_reports(p+4,n-4,10)) ||
           (p[3]==0x0d && plj110_bt_reports(p+4,n-4,24)))
            return (struct plj110_bt_hci_meta){"le-report",p[3],0};
        break;
    }
    return m;
}
#endif
