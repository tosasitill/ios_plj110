/* LK FDT -> ADT: topology only. No IRQ or device access. Two bounded
 * watchdog-serviced passes (including globally unique phandle checks).
 * No per-property walks or pointer tables in the relocated shim. */
#include "fdt.h"
#include "hw.h"
#include "../kernel/src/iokit/Kernel/arm/PLJ110MT6379Route.h"
#include "../kernel/src/iokit/Kernel/arm/PLJ110MT6993EINTLayout.h"
_Static_assert(sizeof(struct PLJ110EINTLayout)==PLJ110_EINT_BYTES,"EINT ABI");
_Static_assert(sizeof(struct PLJ110MT6379Topology)==PLJ110_MT6379_ROUTE_BYTES,"route ABI");

_Static_assert(sizeof(struct PLJ110SC8547DTopology)==PLJ110_SC8547D_ROUTE_BYTES,"SC8547D ABI");
enum { Root,Soc,Gic,Pin,Eint,Spmi,Pmic,Chg,Tcpc,I2c1,Main,I2c3,Slave,Count };
static const char paths[Count][FDT_CAPTURE_PATH_BYTES]={
    "", "/soc", "/interrupt-controller@6800000", "/soc/pinctrl", "/soc/apirq@12080000",
    "/spmi@1c01a000", "/spmi@1c01a000/mt6379@e", "/spmi@1c01a000/mt6379@e/chg",
    "/spmi@1c01a000/mt6379@e/tcpc",
    "/soc/i2c@13950000", "/soc/i2c@13950000/oplus,sc8547d@6A",
    "/soc/i2c@12970000", "/soc/i2c@12970000/sc8547-charger-slave@6A"
};
static struct fdt_collect tree;
static uint32_t be(const uint8_t *p)
{ return (uint32_t)p[0]<<24|(uint32_t)p[1]<<16|(uint32_t)p[2]<<8|p[3]; }
static int eq(const uint8_t *p,size_t n,const char *s)
{
    size_t i=0;
    while(i<n && s[i] && p[i]==(uint8_t)s[i]) ++i;
    return i<n && !s[i] && !p[i];
}
static int get(unsigned node,const char *key,const uint8_t **p,size_t *n)
{ return fdt_collect_get(&tree,node,key,p,n); }
static int absent(unsigned node,const char *key)
{ const uint8_t *p;size_t n;return get(node,key,&p,&n)==0; }
static int bytes(unsigned node,const char *key,const char *s,size_t count)
{
    const uint8_t *p;size_t n;
    if(get(node,key,&p,&n)!=1 || n!=count)return 0;
    for(size_t i=0;i<n;i++)if(p[i]!=(uint8_t)s[i])return 0;
    return 1;
}
static int cells(unsigned node,const char *key,const uint32_t *v,size_t count)
{
    const uint8_t *p;size_t n;
    if(get(node,key,&p,&n)!=1 || n!=count*4)return 0;
    for(size_t i=0;i<count;i++)if(be(p+4*i)!=v[i])return 0;
    return 1;
}
#define STR(node,key,s) bytes(node,key,s,sizeof(s))
#define PROP(node,key) bytes(node,key,"",0)
#define WORDS(node,key,...) cells(node,key,(const uint32_t[]){__VA_ARGS__},sizeof((const uint32_t[]){__VA_ARGS__})/4)
static int matrix(struct PLJ110EINTLayout *d)
{
    // mtk-eint.c: (global GPIO, instance, local index, debounce).
    uint32_t ids[9]={0}, seen[5][3]={{0}};
    const uint8_t *p;size_t n;unsigned found=0;
    if(get(Eint,"mediatek,pins",&p,&n)!=1 || n!=PLJ110_EINT_LINES*16)return 0;
    for(size_t i=0;i<n;i+=16) {
        uint32_t id=be(p+i), bank=be(p+i+4), index=be(p+i+8), debounce=be(p+i+12);
        if(id>=276 || bank>=PLJ110_EINT_BANKS || index>=plj110_eint_count(bank) || debounce>1)return 0;
        uint32_t a=1u<<(id%32), b=1u<<(index%32);
        if((ids[id/32]&a)||(seen[bank][index/32]&b))return 0;
        ids[id/32]|=a;seen[bank][index/32]|=b;
        d->pin[plj110_eint_first(bank)+index]=(uint16_t)(id|(debounce?PLJ110_EINT_DEBOUNCE:0));
        if(id==61)found=bank==2 && index==28 && !debounce;
    }
    return found;
}
static int qualify(uintptr_t dt,struct PLJ110EINTLayout *d)
{
    uint64_t budget=counter_frequency()/1000*2000;
    if(!budget || fdt_collect(&tree,dt,paths,Count,(1u<<I2c1)-1)!=1 || tree.ticks>budget)return 0;
    for(unsigned i=0;i<I2c1;i++) {
        if(!absent(i,"status") && !STR(i,"status","okay") && !STR(i,"status","ok"))return 0;
        if(!absent(i,"interrupt-map") || !absent(i,"interrupt-map-mask") ||
           (i!=Spmi && !absent(i,"interrupts-extended")))return 0;
    }
    const uint8_t owners[]={Gic,Pin,Eint,Pmic,Chg};
    uint32_t ph[5],ok=0;
    for(unsigned i=0;i<5;i++) {
        const uint8_t *p;size_t n;
        if(get(owners[i],"phandle",&p,&n)!=1 || n!=4 || !(ph[i]=be(p)))return 0;
    }
    if(!STR(Root,"compatible","mediatek,MT6993") || !WORDS(Root,"interrupt-parent",ph[0]) ||
       !WORDS(Root,"#address-cells",2) || !WORDS(Root,"#size-cells",2) ||
       !STR(Soc,"compatible","simple-bus") || !PROP(Soc,"ranges") ||
       !WORDS(Soc,"#address-cells",2) || !WORDS(Soc,"#size-cells",2) ||
       !absent(Soc,"interrupt-parent") || !absent(Eint,"interrupt-parent") ||
       !STR(Gic,"compatible","arm,gic-v3") || !PROP(Gic,"interrupt-controller") ||
       !WORDS(Gic,"#interrupt-cells",4) || !WORDS(Gic,"interrupt-parent",ph[0]) ||
       !WORDS(Gic,"reg",0,0x6800000,0,0x40000,0,0x6880000,0,0x200000))return 0;
    if(!STR(Pin,"compatible","mediatek,mt6993-pinctrl") || !PROP(Pin,"gpio-controller") ||
       !PROP(Pin,"interrupt-controller") || !WORDS(Pin,"#interrupt-cells",2) ||
       !WORDS(Pin,"mediatek,eint",ph[2]) || !STR(Eint,"compatible","mediatek,mt6983-eint") ||
       !STR(Eint,"reg-name","eint-e\0eint-s\0eint-w\0eint-n\0eint-c") ||
       !WORDS(Eint,"reg",0,0x12080000,0,0x1000,0,0x12880000,0,0x1000,0,0x13080000,0,0x1000,
              0,0x13850000,0,0x1000,0,0x1c54a000,0,0x1000) ||
       !WORDS(Eint,"interrupts",0,414,4,0) || !WORDS(Eint,"mediatek,instance-num",5) ||
       !WORDS(Eint,"mediatek,total-pin-number",276) || !matrix(d))return 0;
    if(!STR(Spmi,"compatible","mediatek,mt6993-spmi") ||
       !WORDS(Spmi,"#address-cells",2) || !WORDS(Spmi,"#size-cells",0) ||
       !STR(Spmi,"reg-names","pmif\0spmimst\0pmif-p\0spmimst-p") ||
       !WORDS(Spmi,"reg",0,0x1c01a000,0,0x111c,0,0x1c01c000,0,0x100,
              0,0x1c018000,0,0x111c,0,0x1c01c800,0,0x100) ||
       !WORDS(Spmi,"spmi-dev-mask",0x55a8) || !STR(Pmic,"compatible","mediatek,mt6379") ||
       !WORDS(Pmic,"reg",14,0) || !PROP(Pmic,"interrupt-controller") ||
       !WORDS(Pmic,"#interrupt-cells",1) || !WORDS(Pmic,"interrupt-parent",ph[1]) ||
       !WORDS(Pmic,"interrupts",61,8))return 0;
    if(!STR(Tcpc,"compatible","mediatek,mt6379-tcpc") || !absent(Tcpc,"interrupt-parent") ||
       !WORDS(Tcpc,"interrupts",120) || !STR(Tcpc,"interrupt-names","pd_evt") ||
       !STR(Tcpc,"tcpc,name","type_c_port0") || !PROP(Tcpc,"tcpc,en-typec-otp") ||
       !PROP(Tcpc,"tcpc,en-floatgnd") || !PROP(Tcpc,"tcpc,en-ctd") ||
       !WORDS(Tcpc,"charger",ph[4]) || !STR(Chg,"compatible","mediatek,mt6379-charger") ||
       !STR(Chg,"chgdev-name","primary_chg"))return 0;
    uint64_t first=tree.ticks;
    return fdt_collect_phandles(&tree,ph,owners,5,&ok)==1 &&
        tree.ticks-first<=budget && ok==31;
}

// Optional companion. Never use the I2C3 slave at the same address as
// evidence for the main chip. The DT's type 0 does not configure an edge.
static int vendor_route(void)
{
    const uint8_t *p;size_t n;
    if(get(Pin,"phandle",&p,&n)!=1 || n!=4 || !WORDS(Pin,"#gpio-cells",2))return 0;
    uint32_t pin=be(p); // globally unique, already checked in qualify
    for(unsigned i=I2c1;i<Count;i++) {
        if(!(tree.present&(1u<<i)) || (!STR(i,"status","ok") && !STR(i,"status","okay")) ||
           !absent(i,"interrupt-map") || !absent(i,"interrupt-map-mask") ||
           !absent(i,"interrupts-extended"))return 0;
        if(i==I2c1 || i==I2c3) {
            if(!STR(i,"compatible","mediatek,mt6991-i2c") ||
               !WORDS(i,"clock-frequency",400000) || !WORDS(i,"clock-div",1))return 0;
        } else {
            uint32_t gpio=i==Main?38:37;
            if(!STR(i,"compatible","oplus,sc8547d") || !WORDS(i,"reg",0x6a) ||
               !absent(i,"oplus,irq_gpio") || !WORDS(i,"oplus_spec,irq_gpio",pin,gpio,0) ||
               !WORDS(i,"interrupt-parent",pin) || !WORDS(i,"interrupts",gpio,0))return 0;
        }
    }
    return WORDS(I2c1,"reg",0,0x13950000,0,0x80000,0,0x16380000,0,0x10000) &&
        WORDS(I2c3,"reg",0,0x12970000,0,0x20000,0,0x163c0000,0,0x10000) &&
        WORDS(I2c1,"#address-cells",1) && WORDS(I2c1,"#size-cells",0) &&
        WORDS(I2c1,"scl-gpio-id",196) && WORDS(I2c1,"sda-gpio-id",197) &&
        WORDS(I2c1,"i2c-clock-info",0x13a50e00,1) && PROP(I2c1,"mediatek,fifo-use-polling") &&
        PROP(Main,"oplus,use_vooc_phy") && PROP(Main,"oplus,use_ufcs_phy") &&
        absent(Main,"oplus,use_slave_cp") && PROP(Slave,"oplus,use_slave_cp") &&
        absent(Slave,"oplus,use_vooc_phy") && absent(Slave,"oplus,use_ufcs_phy");
}

// Validate the complete ADT before writing. Older ADTs may lack optional slots.
struct walk {uint8_t *p;size_t size,at,slot,eint,vendor;unsigned nodes,chosen;};
static uint32_t le(const uint8_t *p)
{ return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24; }
static int node(struct walk *w,unsigned depth)
{
    if(depth>32 || ++w->nodes>1024 || w->at>w->size || w->size-w->at<8)return 0;
    unsigned props=le(w->p+w->at),children=le(w->p+w->at+4),named=0,chosen=0;
    w->at+=8;if(props>1024 || children>1024)return 0;
    size_t slot=0,eint=0,vendor=0;
    for(unsigned i=0;i<props;i++) {
        if(w->size-w->at<36)return 0;
        uint8_t *key=w->p+w->at;uint32_t raw=le(key+32);w->at+=36;
        size_t n=raw&0x7fffffff,pad=(n+3)&~(size_t)3;
        if(pad>w->size-w->at)return 0;
        if(eq(key,32,"name")) {
            if(named++ || n!=raw)return 0;
            chosen=depth==1 && n==7 && eq(w->p+w->at,n,"chosen");
        }
        if(eq(key,32,PLJ110_MT6379_ROUTE_KEY)) {
            if(slot || raw!=PLJ110_MT6379_ROUTE_BYTES)return 0;
            slot=w->at;
        }
        if(eq(key,32,PLJ110_EINT_KEY)) {
            if(eint || raw!=PLJ110_EINT_BYTES)return 0;
            eint=w->at;
        }
        if(eq(key,32,PLJ110_SC8547D_ROUTE_KEY)) {
            if(vendor || raw!=PLJ110_SC8547D_ROUTE_BYTES)return 0;
            vendor=w->at;
        }
        w->at+=pad;
    }
    if(chosen && ++w->chosen!=1)return 0;
    if(slot) {
        if(!chosen || w->slot)return 0;
        w->slot=slot;
    }
    if(eint) {
        if(!chosen || w->eint)return 0;
        w->eint=eint;
    }
    if(vendor) {
        if(!chosen || w->vendor)return 0;
        w->vendor=vendor;
    }
    for(unsigned i=0;i<children;i++)if(!node(w,depth+1))return 0;
    return 1;
}
int fdt_mt6379_patch_adt(uintptr_t dt,void *adt,size_t size)
{
    struct walk w={.p=adt,.size=size};
    if(!adt || size>0x100000 || !node(&w,0) || w.at!=size || !w.slot)return -1;
    uint8_t *p=w.p+w.slot;
    for(unsigned i=0;i<PLJ110_MT6379_ROUTE_BYTES;i++)p[i]=0;
    if(w.eint)for(unsigned i=0;i<PLJ110_EINT_BYTES;i++)w.p[w.eint+i]=0;
    if(w.vendor)for(unsigned i=0;i<PLJ110_SC8547D_ROUTE_BYTES;i++)w.p[w.vendor+i]=0;
    struct PLJ110EINTLayout d={.version=1,.gicd=0x6800000,.spi=414,.spiType=4,
        .base={0x12080000,0x12880000,0x13080000,0x13850000,0x1c54a000}};
    if(!qualify(dt,&d))return 0;
    const struct PLJ110MT6379Topology t={1,0x6800000,0x1c018000,14,{414,4,2,0x13080000,28,61,8,120}};
    if(!plj110_mt6379_topology_valid(&t))return 0;
    for(unsigned i=0;i<sizeof(t);i++)p[i]=((const uint8_t *)&t)[i];
    if(w.eint && plj110_eint_layout_valid(&d)) {
        for(unsigned i=0;i<sizeof(d);i++)w.p[w.eint+i]=((const uint8_t *)&d)[i];
        const struct PLJ110SC8547DTopology v={1,0x13950000,0x12970000,400000,0x6a,38,37,7};
        if(w.vendor && vendor_route() && plj110_sc8547d_topology_valid(&v))
            for(unsigned i=0;i<sizeof(v);i++)w.p[w.vendor+i]=((const uint8_t *)&v)[i];
    }
    return 1;
}
