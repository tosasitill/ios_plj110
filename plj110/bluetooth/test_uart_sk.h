/* Host-only Skywalk doubles. A one-slot channel is enough to check admission,
 * lossless retry, release, and ownership across the real PLJ110 worker queues. */
#include <uuid/uuid.h>
#include "plj110_bt_hci_meta.h"
typedef int errno_t;
typedef void *kern_nexus_t, *kern_nexus_provider_t, *kern_channel_t, *nexus_controller_t;
typedef void *kern_pbufpool_t, *kern_ctl_ref;
typedef unsigned nexus_port_t;
typedef struct proc *proc_t;
struct sockaddr_ctl { uint32_t sc_unit; };
struct sk_test_packet { uint8_t bytes[64]; uint32_t length,offset; };
struct sk_test_ring { struct sk_test_packet packet; unsigned advances,notifies; };
typedef struct sk_test_packet *kern_packet_t,*kern_buflet_t;
typedef struct sk_test_ring *kern_channel_ring_t,*kern_channel_slot_t;
static struct sk_test_packet prepared;
static int slot_error, allocation_error;
static int mock_uid=501;
static bool platform=true;
static const char *signer="com.apple.bluetoothd";
#define current_proc() (&client)
#define csproc_get_platform_binary(p) platform
#define csproc_get_identity(p) signer
#define kauth_getuid() mock_uid
#define NEXUS_PORT_KERNEL_PIPE_CLIENT 1u
#define kern_channel_get_next_slot(r,prev,props) ((prev)?NULL:(r))
#define kern_channel_slot_get_packet(r,s) (&(s)->packet)
#define kern_channel_advance_slot(r,s) (++(r)->advances)
#define kern_channel_reclaim(r) ((void)(r))
#define kern_channel_notify(r,f) (assert(!serial_lock),++(r)->notifies)
#define kern_packet_get_next_buflet(p,b) (p)
#define kern_packet_get_data_length(p) ((p)->length)
static uint8_t *packet_data(kern_buflet_t p) { return p->bytes; }
#define kern_buflet_get_data_address(p) packet_data(p)
#define kern_buflet_get_data_offset(p) ((p)->offset)
#define kern_buflet_get_data_limit(p) sizeof((p)->bytes)
#define kern_nexus_get_pbufpool(n,a,p) (*(p)=(n),0)
#define kern_pbufpool_alloc_nosleep(pool,n,p) (allocation_error?ENOMEM:(*(p)=&prepared,0))
#define kern_pbufpool_free(pool,p) ((void)(p))
#define kern_packet_clear_flow_uuid(p) ((void)(p))
#define kern_buflet_set_data_offset(p,n) ((p)->offset=(n),0)
#define kern_buflet_set_data_length(p,n) ((p)->length=(n),0)
#define kern_packet_finalize(p) 0
#define kern_channel_slot_attach_packet(r,s,p) (slot_error?EIO:((s)->packet=*(p),0))
static int bt_sk_create(const uint32_t spec[3],pid_t pid,nexus_controller_t *ncd,
                        uuid_t provider,uuid_t instance,kern_pbufpool_t *pool)
{
    assert(!serial_lock && spec[0]==1024 && spec[1]==63 && spec[2]==63 && pid==client.pid);
    *ncd=*pool=&client;
    uuid_clear(provider); uuid_clear(instance);
    return 0;
}
static void bt_sk_destroy(nexus_controller_t ncd,const uuid_t provider,
                          const uuid_t instance,kern_pbufpool_t pool)
{
    assert(!serial_lock && ncd==&client && pool==ncd && provider && instance);
}
#define printf fixture_log
#include "sk.inc"
#undef printf

/* Exercise command and media framing only: these are byte-stream fixtures,
 * not successful discovery, authentication, or an audio route. */
static void check_h4_slots(kern_channel_ring_t tx,kern_channel_ring_t rxring)
{
    static const struct { uint32_t n; uint8_t bytes[20]; } packets[]={
        {9, {1,1,4,5,0x33,0x8b,0x9e,8,0}}, /* Classic Inquiry */
        {6, {1,0x0c,0x20,2,1,1}},         /* LE Set Scan Enable */
        {7, {1,6,4,3,1,0,0x13}},          /* Disconnect */
        {9, {2,1,0x20,4,0,0,0,1,0}},      /* ACL */
        {8, {3,1,0x20,4,0,0xff,0x42,9}}, /* SCO with status bits */
        {9, {5,2,0,4,0,3,0xff,0,1}},      /* ISO */
    };
    for(unsigned i=0;i<sizeof(packets)/sizeof(packets[0]);++i) {
        uint32_t n=packets[i].n,count=0,gen=0,wire=0;
        const uint8_t *bytes=packets[i].bytes;
        tx->packet.offset=0;
        tx->packet.length=n;
        memcpy(tx->packet.bytes,bytes,n);
        assert(!bt_sk_sync_tx(NULL,&client,tx,0));
        assert(!plj110_bt_serial_tx_claim(native_tx,sizeof(native_tx),&count,&gen));
        assert(count==n && !memcmp(native_tx,bytes,n));
        assert(!native_to_wire(n,&wire));
        assert(wire==n+(bytes[0]==3) && frame_length(native_tx,wire)==(int)wire);
        if(bytes[0]==3) {
            assert(native_tx[2]==6 && native_tx[3]==5 && native_tx[4]==0x20);
            struct bt_frame incoming_sco={.length=wire};
            memcpy(incoming_sco.data,native_tx,wire);
            sco_to_native(&incoming_sco);
            assert(incoming_sco.length==n && !memcmp(incoming_sco.data,bytes,n));
        } else assert(!memcmp(native_tx,bytes,n));
        plj110_bt_serial_tx_finish(n,gen,0);
        assert(!serial.tlen);
        if(bytes[0]!=1) {
            assert(plj110_bt_serial_rx(bytes,n,serial.rx_floor)==n);
            assert(!bt_sk_sync_rx(NULL,&client,rxring,0));
            assert(rxring->packet.length==n && !memcmp(rxring->packet.bytes,bytes,n));
        }
    }
    puts("UART.SK: Classic/LE control, ACL, SCO conversion, ISO framing passed (host only)");
}

static void check_uart_sk(void)
{
    struct sockaddr_ctl address={.sc_unit=2};
    void *info=NULL;
    struct sk_test_ring tx={0},rxring={0};
    struct bt_termios64 line;
    size_t length=sizeof(line);
    uint32_t spec[]={1024,63,63};
    plj110_bt_serial_result(0,24000000);
    platform=false; assert(sk_connect(NULL,&address,&info)==EPERM);
    platform=true; mock_uid=0; assert(sk_connect(NULL,&address,&info)==EPERM);
    mock_uid=501; signer="other"; assert(sk_connect(NULL,&address,&info)==EPERM);
    signer="com.apple.bluetoothd";
    assert(!sk_connect(NULL,&address,&info));
    assert(serial_open(0,0,0,&client)==EBUSY);
    assert(plj110_bt_serial_power_begin(true)==EBUSY);
    assert(sk_getopt(NULL,1,info,0x40487413,&line,&length)==ENOTCONN);
    assert(!sk_getopt(NULL,2,info,0x40487413,&line,&length));
    assert(line.ispeed==24000000 && line.ospeed==24000000);
    assert(!sk_setopt(NULL,2,info,0x80487414,&line,sizeof(line)));
    line.ispeed=3200000;
    assert(sk_setopt(NULL,2,info,0x80487414,&line,sizeof(line))==EINVAL);
    spec[0]=2047;
    assert(sk_setopt(NULL,2,info,0x800c5414,spec,sizeof(spec))==EINVAL);
    spec[0]=1024;
    spec[1]=1;
    assert(sk_setopt(NULL,2,info,0x800c5414,spec,sizeof(spec))==EINVAL);
    spec[1]=63;
    assert(!sk_setopt(NULL,2,info,0x800c5414,spec,sizeof(spec)));
    assert(!bt_sk_pre_connect(NULL,&client,&client,1,NULL,NULL));
    assert(!bt_sk_ring_init(NULL,&client,NULL,&tx,true,NULL));
    assert(!bt_sk_ring_init(NULL,&client,NULL,&rxring,false,NULL));
    assert(!bt_sk_connected(NULL,&client,NULL));

    uint8_t frame[64]; uint32_t count=0,generation=0;
    tx.packet.offset=63; tx.packet.length=2;
    assert(bt_sk_sync_tx(NULL,&client,&tx,0)==EPROTO && !tx.advances);
    tx.packet.offset=0;
    serial.tlen=BT_SERIAL_FIFO-1;
    assert(!bt_sk_sync_tx(NULL,&client,&tx,0) && !tx.advances);
    serial.tlen=0;
    memcpy(tx.packet.bytes,cmd,2);
    assert(!bt_sk_sync_tx(NULL,&client,&tx,0) && tx.advances==1);
    assert(!plj110_bt_serial_tx_claim(frame,sizeof(frame),&count,&generation) && !count);
    memcpy(tx.packet.bytes,cmd+2,2);
    assert(!bt_sk_sync_tx(NULL,&client,&tx,0) && tx.advances==2);
    assert(!plj110_bt_serial_tx_claim(frame,sizeof(frame),&count,&generation));
    assert(count==sizeof(cmd) && !memcmp(frame,cmd,count) && serial.tlen==count);
    plj110_bt_serial_tx_finish(count,generation,0);
    assert(!serial.tlen && tx.notifies==1);
    assert(plj110_bt_serial_rx(evt,sizeof(evt),serial.rx_floor)==sizeof(evt));
    assert(rxring.notifies==1);
    allocation_error=1;
    assert(!bt_sk_sync_rx(NULL,&client,&rxring,0) && serial.rlen==sizeof(evt));
    allocation_error=0; slot_error=1;
    assert(bt_sk_sync_rx(NULL,&client,&rxring,0)==EIO && serial.rlen==sizeof(evt));
    slot_error=0;
    assert(!bt_sk_sync_rx(NULL,&client,&rxring,0) && !serial.rlen);
    assert(rxring.packet.length==sizeof(evt) && !memcmp(rxring.packet.bytes,evt,sizeof(evt)));

    check_h4_slots(&tx,&rxring);
    tx.packet.length=2;
    memcpy(tx.packet.bytes,cmd,2);
    /* A stale ring may neither take new data nor stop a newer session. */
    assert(!bt_sk_sync_tx(NULL,&client,&tx,0) && serial.tlen==2);
    bt_sk_pre_disconnect(NULL,&client,NULL);
    assert(!serial.tlen && bt_sk_sync_tx(NULL,&client,&tx,0)==ENOTCONN);
    bt_sk_ring_fini(NULL,&client,&tx);
    bt_sk_ring_fini(NULL,&client,&rxring);
    bt_sk_disconnected(NULL,&client,NULL);
    assert(!sk_disconnect(NULL,2,info));
    assert(!sk_connect(NULL,&address,&info));
    bt_sk_pre_disconnect(NULL,&client,NULL);
    assert(!sk.closing && bt_sk_sync_rx(NULL,&client,&rxring,0)==ENOTCONN);
    assert(!sk_disconnect(NULL,2,info));
    assert(!serial.opened && !serial_lock && !sk.busy);
    puts("UART.SK: peer, exclusive ownership, channel, split H4, retry and stale ring checks passed");
}

static void plj110_bt_rx_evidence(const uint8_t *p,uint32_t n,uint32_t generation)
{
    assert(!serial_lock && generation==serial.generation);
    (void)plj110_bt_hci_meta(p,n,false);
}

static void check_evidence(void)
{
    const uint8_t reset[] = {4,14,4,1,3,12,0};
    const uint8_t scan[] = {1,12,32,2,1,1};
    const uint8_t report[] = {4,0x3e,13,2,1,0,0,0x44,9,5,1,2,3,1,0x77,0x33};
    const uint8_t bad[] = {4,0x3e,13,2,1,0,0,0x44,9,5,1,2,3,2,0x77,0x33};
    const uint8_t link[] = {4,3,11,0,1,0,1,2,3,4,5,6,1,0};
    const uint8_t key[26] = {4,0x18,23,1,2,3,4,5,6,0x44};
    const uint8_t pairing[] = {4,0x36,7,5,1,2,3,4,5,6};
    const uint8_t open_encryption[] = {4,8,4,0,1,0,0};
    const uint8_t audio[] = {3,1,0x20,3,0xff,1,2};
    struct plj110_bt_hci_meta m=plj110_bt_hci_meta(reset,sizeof(reset),false);
    assert(!strcmp(m.kind,"reset-complete") && m.code==0x0c03 && !m.status);
    m=plj110_bt_hci_meta(scan,sizeof(scan),true);
    assert(!strcmp(m.kind,"tx-command") && m.code==0x200c);
    assert(!plj110_bt_hci_meta(scan,sizeof(scan),false).kind);
    m=plj110_bt_hci_meta(report,sizeof(report),false);
    assert(!strcmp(m.kind,"le-report") && m.code==2);
    assert(!plj110_bt_hci_meta(bad,sizeof(bad),false).kind);
    m=plj110_bt_hci_meta(link,sizeof(link),false);
    assert(!strcmp(m.kind,"classic-link") && !m.status);
    m=plj110_bt_hci_meta(key,sizeof(key),false);
    assert(!strcmp(m.kind,"classic-key-event") && !m.status && m.code==0x18);
    m=plj110_bt_hci_meta(pairing,sizeof(pairing),false);
    assert(!strcmp(m.kind,"simple-pairing") && m.status==5);
    m=plj110_bt_hci_meta(open_encryption,sizeof(open_encryption),false);
    assert(!strcmp(m.kind,"encryption-off") && !m.status);
    m=plj110_bt_hci_meta(audio,sizeof(audio),false);
    assert(!strcmp(m.kind,"rx-data") && m.code==3 && !m.status);
    for(unsigned i=0;i<sizeof(key);++i) assert(!plj110_bt_hci_meta(key,i,false).kind);
    puts("HCI evidence: length validation, status, redaction and no scan/audio overclaim passed");
}
