/* Native serial frontend; reference contract: UniXNU QcaBluetooth qbt_tty.c
 * (986d6319), not its Qualcomm executor or macOS daemon ABI. All ready state
 * is supplied by the MT6653 board worker, never inferred from service names.
 * This byte BT_SERIAL_FIFO permits partial H4 writes. It is deliberately not the raw
 * bootstrap IOUserClient frame queue, and never carries firmware downloads. */
#if defined(ARM64_BOARD_CONFIG_PLJ110)
#include "plj110_bt_serial.h"
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/select.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <miscfs/devfs/devfs.h>

extern kern_return_t thread_terminate(thread_t);
#ifdef PLJ110_BT_UART_SK
static void plj110_sk_notify(bool tx);
static void plj110_bt_rx_evidence(const uint8_t *,uint32_t,uint32_t);
#endif
#define BT_SERIAL_FIFO 16384u
/* 64-bit iOS16 ttycom/filio/ioss wire layout, independent of kernel ABI. */
struct bt_termios64 {
    uint64_t iflag,oflag,cflag,lflag;
    uint8_t cc[20]; uint32_t pad;
    uint64_t ispeed,ospeed;
};
_Static_assert(sizeof(struct bt_termios64)==72,"termios64 ioctl ABI");
static LCK_GRP_DECLARE(serial_group,"plj110.bt.serial");
static LCK_MTX_DECLARE(serial_lock,&serial_group);
static struct {
    int major,boot;
    void *node;
    bool opened,node_worker,tx_claimed,transition,read_stopping;
    bool reading,writing,logged_rx,logged_tx;
    uint32_t baud,generation,rhead,rlen,thead,tlen;
    uint32_t claim_generation,claim_length;
    uint64_t rx_floor;
    struct selinfo readers,writers;
    struct bt_termios64 line;
    uint8_t rx[BT_SERIAL_FIFO],tx[BT_SERIAL_FIFO];
} serial={.major=-1,.boot=ENXIO};
static int io_status(void)
{ return !serial.opened?ENXIO:serial.boot; }
static int read_status(void)
{ int error=io_status(); return error?error:serial.read_stopping?ECANCELED:0; }
static void wake_io(void)
{
    wakeup(&serial.rlen); wakeup(&serial.tlen);
    selwakeup(&serial.readers); selwakeup(&serial.writers);
}
static void put(uint8_t *f,uint32_t h,uint32_t *len,const uint8_t *p,uint32_t n)
{
    uint32_t at=(h+*len)%BT_SERIAL_FIFO,first=MIN(n,BT_SERIAL_FIFO-at);
    memcpy(f+at,p,first); memcpy(f,p+first,n-first); *len+=n;
}
static void peek(uint8_t *p,const uint8_t *f,uint32_t h,uint32_t n)
{ uint32_t first=MIN(n,BT_SERIAL_FIFO-h); memcpy(p,f+h,first); memcpy(p+first,f,n-first); }
bool plj110_bt_serial_active(void)
{
    lck_mtx_lock(&serial_lock); bool active=serial.opened && !serial.boot;
    lck_mtx_unlock(&serial_lock); return active;
}
bool plj110_bt_serial_current(uint32_t generation)
{
    lck_mtx_lock(&serial_lock);
    bool current=serial.generation==generation && !read_status();
    lck_mtx_unlock(&serial_lock); return current;
}
int plj110_bt_serial_power_begin(bool sleep)
{
    lck_mtx_lock(&serial_lock);
    int error=0;
    if(serial.transition || serial.opened || serial.reading || serial.writing ||
       serial.tx_claimed || serial.tlen || serial.rlen)
        error=EBUSY;
    else if(serial.boot!=(sleep?0:EHOSTDOWN)) error=serial.boot?serial.boot:EINVAL;
    if(!error) {
        serial.transition=true; serial.boot=EBUSY; serial.generation++;
        wake_io();
    }
    lck_mtx_unlock(&serial_lock); return error;
}
/* serial_lock held. Leave the board parser intact: a wire frame may be
 * split across this boundary, queued behind WMT or blocked on FIFO room. */
static void flush_rx_locked(void)
{
    serial.rx_floor=plj110_bt_rx_watermark();
    serial.rhead=serial.rlen=0;
}
uint32_t plj110_bt_serial_rx(const uint8_t *p,uint32_t n,uint64_t first_byte)
{
    if(!p || !n) return 0;
    lck_mtx_lock(&serial_lock);
    if(read_status() || first_byte<serial.rx_floor) {
        lck_mtx_unlock(&serial_lock); return n;
    }
    /* Atomic frame admission: truncating H4 to the available FIFO room
     * loses the tail and desynchronizes the daemon's native RxLoop. */
    if(n>BT_SERIAL_FIFO-serial.rlen) n=0;
    if(n) { put(serial.rx,serial.rhead,&serial.rlen,p,n); wake_io(); }
#ifdef PLJ110_BT_UART_SK
    uint32_t generation=serial.generation;
#endif
    lck_mtx_unlock(&serial_lock);
#ifdef PLJ110_BT_UART_SK
    if(n) {
        plj110_bt_rx_evidence(p,n,generation);
        plj110_sk_notify(false);
    }
#endif
    return n;
}
int plj110_bt_serial_tx_claim(uint8_t *p,uint32_t capacity,uint32_t *length,uint32_t *generation)
{
    if(!p || capacity<5 || !length || !generation) return EINVAL;
    *length=0;
    lck_mtx_lock(&serial_lock);
    *generation=serial.generation;
    int error=serial.boot;
    if(!error && serial.tx_claimed) error=EBUSY;
    if(!error && serial.opened && serial.tlen) {
        uint8_t header[5]; uint32_t n=MIN(serial.tlen,sizeof(header)),size=0;
        peek(header,serial.tx,serial.thead,n);
        switch(header[0]) {
        case 1: if(n>=4) size=4u+header[3]; break;
        case 2: if(n>=5) size=5u+header[3]+((uint32_t)header[4]<<8); break;
        case 3:
            if(n>=4) {
                if(header[3]>PLJ110_BT_SCO_PAYLOAD_MAX) error=EMSGSIZE;
                else size=4u+header[3];
            }
            break;
        case 5: if(n>=5) size=5u+header[3]+((uint32_t)(header[4]&0x3f)<<8); break;
        default: error=EPROTO; break; /* Events/raw wake bytes are board-owned. */
        }
        if(!error && size>capacity) error=EMSGSIZE;
        if(!error && size && size<=serial.tlen) {
            peek(p,serial.tx,serial.thead,size); *length=size;
            serial.tx_claimed=true; serial.claim_length=size;
            serial.claim_generation=serial.generation;
        }
    }
    lck_mtx_unlock(&serial_lock); return error;
}
void plj110_bt_serial_tx_finish(uint32_t sent,uint32_t generation,int error)
{
    bool first=false;
    lck_mtx_lock(&serial_lock);
    if(serial.tx_claimed && generation==serial.claim_generation) {
        if(!error && sent!=serial.claim_length) error=EIO;
        serial.tx_claimed=false;
        if(error) {
            serial.boot=error; serial.generation++;
            serial.rhead=serial.rlen=serial.thead=serial.tlen=0;
        } else if(generation==serial.generation && sent<=serial.tlen) {
            serial.thead=(serial.thead+sent)%BT_SERIAL_FIFO; serial.tlen-=sent;
            if(!serial.logged_tx) { serial.logged_tx=true; first=true; }
        }
        wake_io();
    }
    lck_mtx_unlock(&serial_lock);
#ifdef PLJ110_BT_UART_SK
    if(sent || error) plj110_sk_notify(true);
#endif
    if(first) printf("PLJ110 BT: native tty first TX drained generation=%u bytes=%u\n",generation,sent);
}
void plj110_bt_serial_result(int error,uint32_t baud)
{
    lck_mtx_lock(&serial_lock);
    serial.transition=false;
    serial.boot=error?error:baud?0:EINVAL;
    if(!serial.boot) serial.baud=baud;
    else { serial.generation++; serial.rhead=serial.rlen=serial.thead=serial.tlen=0; }
    wake_io(); lck_mtx_unlock(&serial_lock);
#ifdef PLJ110_BT_UART_SK
    if(error) { plj110_sk_notify(false); plj110_sk_notify(true); }
#endif
}
static int serial_open(dev_t d __unused,int flags __unused,int type __unused,struct proc *p)
{
    lck_mtx_lock(&serial_lock);
    int error=(serial.opened || serial.reading || serial.writing ||
               serial.tx_claimed || serial.transition)?EBUSY:serial.boot;
    if(!error) {
        serial.opened=true; serial.generation++;
        serial.read_stopping=false;
        serial.logged_rx=serial.logged_tx=false;
        flush_rx_locked(); serial.thead=serial.tlen=0;
        memset(&serial.line,0,sizeof(serial.line));
        serial.line.cflag=0x300|0x800|0x8000|0x10000|0x20000;
        serial.line.ispeed=serial.line.ospeed=serial.baud;
        serial.line.cc[16]=1; /* VMIN */
    }
    uint32_t generation=serial.generation;
    lck_mtx_unlock(&serial_lock);
    printf("PLJ110 BT: native tty open pid=%d errno=%d generation=%u\n",proc_pid(p),error,generation);
    return error;
}
static int serial_close(dev_t d __unused,int flags __unused,int type __unused,struct proc *p __unused)
{
    lck_mtx_lock(&serial_lock);
    serial.opened=false; serial.generation++;
    serial.rhead=serial.rlen=serial.thead=serial.tlen=0; wake_io();
    lck_mtx_unlock(&serial_lock); return 0;
}
static int transfer_status(bool reading,uint32_t generation)
{
    int error=reading?read_status():io_status();
    return error?error:generation!=serial.generation?ENXIO:0;
}
static bool transfer_ready(bool reading)
{
    return reading?(!serial.reading && serial.rlen):(!serial.writing && serial.tlen<BT_SERIAL_FIFO);
}
static int serial_transfer(struct uio *uio,int flags,bool reading)
{
    user_ssize_t initial=uio_resid(uio);
    if(!initial) return 0;
    uint8_t data[512]; int error=0;
    uint32_t *wait=reading?&serial.rlen:&serial.tlen;
    bool *busy=reading?&serial.reading:&serial.writing;
    bool owner=false;
    lck_mtx_lock(&serial_lock);
    uint32_t generation=serial.generation;
    while(uio_resid(uio)>0) {
        error=transfer_status(reading,generation);
        if(error) break;
        uint32_t room=reading?serial.rlen:BT_SERIAL_FIFO-serial.tlen;
        if((!owner && *busy) || !room) {
            if(owner && reading) break; /* Return available bytes, not a full buffer. */
            if(flags&IO_NDELAY) { if(!owner) error=EAGAIN; break; }
            error=msleep(wait,&serial_lock,PZERO|PCATCH,reading?"plj110btread":"plj110btwrite",NULL);
            if(error) break;
            continue;
        }
        /* A reservation spans the call, not just one 512-byte copy.
         * Other callers can still select, cancel or return EAGAIN while
         * uiomove faults in pages. The opposite direction is independent. */
        *busy=true; owner=true;
        user_ssize_t before=uio_resid(uio);
        uint32_t n=(uint32_t)MIN(before,(user_ssize_t)MIN(room,sizeof(data)));
        uint64_t floor=serial.rx_floor;
        if(reading) peek(data,serial.rx,serial.rhead,n);
        lck_mtx_unlock(&serial_lock);
        int copied=uiomove((char *)data,(int)n,uio);
        lck_mtx_lock(&serial_lock);
        error=transfer_status(reading,generation);
        if(error) break;
        if(reading && floor!=serial.rx_floor) { error=ECANCELED; break; }

        /* XNU advances resid only for completed iovecs. Never pop unread
         * H4 bytes or append uninitialized bytes on a later copy fault.
         * A successful prefix must be reported as a short transfer so a
         * retry starts at the right byte, even across multiple chunks. */
        user_ssize_t moved=before-uio_resid(uio);
        if(moved<0 || moved>n || (!moved && !copied)) { error=EIO; break; }
        uint32_t done=(uint32_t)moved;
        if(done>(reading?serial.rlen:BT_SERIAL_FIFO-serial.tlen)) { error=EIO; break; }
        if(reading) {
            serial.rhead=(serial.rhead+done)%BT_SERIAL_FIFO; serial.rlen-=done;
        } else if(done) put(serial.tx,serial.thead,&serial.tlen,data,done);
        if(copied) {
            if(uio_resid(uio)==initial) error=copied;
            break;
        }
    }
    if(owner) {
        *busy=false;
        if(transfer_ready(reading)) {
            wakeup(wait);
            selwakeup(reading?&serial.readers:&serial.writers);
        }
    }
    bool first=reading && !error && !serial.logged_rx && uio_resid(uio)<initial;
    if(first) serial.logged_rx=true;
    lck_mtx_unlock(&serial_lock);
    if(first) printf("PLJ110 BT: native tty first RX read generation=%u bytes=%u\n",
                     generation,(uint32_t)(initial-uio_resid(uio)));
    return error;
}
static int serial_read(dev_t d __unused,struct uio *uio,int flags)
{ return serial_transfer(uio,flags,true); }
static int serial_write(dev_t d __unused,struct uio *uio,int flags)
{ return serial_transfer(uio,flags,false); }
static int serial_select(dev_t d __unused,int which,void *wql,struct proc *p)
{
    if(which!=FREAD && which!=FWRITE) return 0;
    lck_mtx_lock(&serial_lock);
    int ready=(which==FREAD?read_status():io_status())!=0 || transfer_ready(which==FREAD);
    if(!ready) selrecord(p,which==FREAD?&serial.readers:&serial.writers,wql);
    lck_mtx_unlock(&serial_lock); return ready;
}
/* serial_lock held. RX and TX share wake_io(), so a relative timeout on
 * every wake never expires under RX traffic with a partial H4 write. */
static int drain_locked(void)
{
    uint32_t generation=serial.generation;
    int error=io_status();
    if(error || (!serial.tlen && !serial.writing)) return error;
    uint64_t deadline;
    clock_interval_to_deadline(2,NSEC_PER_SEC,&deadline);
    do {
        uint64_t now; clock_get_uptime(&now);
        if(now>=deadline) return EWOULDBLOCK;
        int waited=msleep1(&serial.tlen,&serial_lock,PZERO|PCATCH,"plj110btdrain",deadline);
        /* A worker fault also empties the queue. Preserve its errno, and
         * never let a replacement session satisfy the original drain. */
        error=io_status();
        if(error) return error;
        if(generation!=serial.generation) return ENXIO;
        if(waited) return waited;
    } while(serial.tlen || serial.writing);
    return 0;
}
static int serial_ioctl(dev_t d __unused,u_long cmd,caddr_t data,int flags __unused,struct proc *p __unused)
{
    int error=0;
    lck_mtx_lock(&serial_lock);
    switch((uint32_t)cmd) {
    case 0x20005801: /* _IO('X',1): bridge cancels read BEFORE BSD close drain. */
        /* close waits on fp_iocount before d_close; a blocked read must be
         * released first. This does not clear TX, close hardware or sleep.
         * The version-locked native close bridge sets its RX stop flag first. */
        serial.read_stopping=true; wake_io(); break;
    case 0x40487413: memcpy(data,&serial.line,sizeof(serial.line)); break; /* GETA */
    case 0x80487414: case 0x80487415: case 0x80487416: /* SETA/W/F */
        error=(uint32_t)cmd==0x80487414?io_status():drain_locked();
        if(error) break;
        if((uint32_t)cmd==0x80487416) flush_rx_locked();
        memcpy(&serial.line,data,sizeof(serial.line)); break;
    case 0x80085402: { /* IOSSIOSPEED records host request; board owns 24M. */
        uint64_t speed; memcpy(&speed,data,sizeof(speed));
        if(!speed) error=EINVAL;
        else serial.line.ispeed=serial.line.ospeed=speed;
        break;
    }
    case 0x4004667f: { int n=(int)serial.rlen; memcpy(data,&n,sizeof(n)); break; }
    case 0x40047473: { int n=(int)serial.tlen; memcpy(data,&n,sizeof(n)); break; }
    case 0x80047410: { /* Flush is serialized with queued userspace bytes. */
        int what; memcpy(&what,data,sizeof(what));
        /* TX already peeked by the board cannot safely be withdrawn.
         * Reject a combined flush before discarding any input. */
        if((!what || (what&FWRITE)) && (serial.tlen || serial.writing)) { error=EBUSY; break; }
        if(!what || (what&FREAD)) flush_rx_locked();
        wake_io(); break;
    }
    case 0x2000745e: error=drain_locked(); break; /* TIOCDRAIN */
    case 0x2000740d: case 0x2000740e: /* Single-open ownership enforced above. */
    case 0x8004667e: break; /* FIONBIO: VFS records nonblocking state. */
    default: error=ENOTTY; break; /* Do not invent modem-line or async status. */
    }
    lck_mtx_unlock(&serial_lock); return error;
}
static const struct cdevsw serial_cdev={
    .d_open=serial_open,.d_close=serial_close,.d_read=serial_read,.d_write=serial_write,.d_ioctl=serial_ioctl,
    .d_stop=eno_stop,.d_reset=eno_reset,.d_ttys=NULL,.d_select=serial_select,.d_mmap=eno_mmap,
    .d_strategy=eno_strat,.d_reserved_1=eno_getc,.d_reserved_2=eno_putc,.d_type=0,
};
static bool make_node(void)
{
    lck_mtx_lock(&serial_lock);
    if(!serial.node && serial.major>=0)
        /* bluetoothd runs as mobile in the actual 20H392 launch plist. */
        serial.node=devfs_make_node(makedev(serial.major,0),DEVFS_CHAR,501,501,0600,"cu.bluetooth");
    bool made=serial.node!=NULL; lck_mtx_unlock(&serial_lock); return made;
}
static void node_worker(void *ctx __unused,wait_result_t result __unused)
{
    for(unsigned n=0;n<600 && !make_node();n++) {
        struct timespec timeout={0,100000000};
        (void)msleep(&serial.node_worker,NULL,PZERO,"plj110btnode",&timeout);
    }
    printf("PLJ110 BT: native tty node %s; ready follows full board initialization only\n",serial.node?"created":"unavailable");
    thread_terminate(current_thread());
}
int plj110_bt_serial_init(void)
{
    lck_mtx_lock(&serial_lock);
    if(serial.major>=0) { lck_mtx_unlock(&serial_lock); return EALREADY; }
    serial.major=cdevsw_add(-1,&serial_cdev);
    int error=serial.major<0?ENXIO:0;
    lck_mtx_unlock(&serial_lock);
    if(!error && !make_node()) {
        thread_t thread;
        if(kernel_thread_start(node_worker,NULL,&thread)==KERN_SUCCESS) thread_deallocate(thread);
        else error=ENOMEM;
    }
    return error;
}
#ifdef PLJ110_BT_UART_SK
#include "plj110_bt_uart_sk.inc"
#include "plj110_bt_hci_meta.h"
#include <pexpert/pexpert.h>

/* Sole board worker emits these, so the statics need no lock.
 * Default-on, bounded: classic/sync link milestones (connection,
 * pairing security, SCO setup issue+completion) up to 512 per boot,
 * plus ACL/SCO/ISO data counters -- first frame per direction/type
 * per generation, then one summary per 1000 frames. That separates
 * "stack never issued Create Connection" from "ACL up but no A2DP
 * media" from "SCO one-way" without a diagnostic boot-arg or a log
 * flood. The explicit plj110_bt_evidence=N boot-arg additionally
 * records every other allowlisted kind, up to N (max 512). */
static void observe_hci(const uint8_t *p,uint32_t n,uint32_t generation,bool tx)
{
    static int left=-1;
    static int milestones=512;
    static uint32_t data_generation;
    static uint64_t data_frames[2][3],data_bytes[2][3];
    if(left<0) {
        int count=0;
        (void)PE_parse_boot_argn("plj110_bt_evidence",&count,sizeof(count));
        left=count<0?0:MIN(count,512);
    }
    lck_mtx_lock(&serial_lock);
    bool current=sk.ready && !sk.closing && !io_status() && serial.generation==generation;
    lck_mtx_unlock(&serial_lock);
    if(!current) return;
    struct plj110_bt_hci_meta meta=plj110_bt_hci_meta(p,n,tx);
    if(!meta.kind) return;
    if(!strcmp(meta.kind,"tx-data") || !strcmp(meta.kind,"rx-data")) {
        unsigned slot=meta.code==2?0:meta.code==3?1:2; /* ACL/SCO/ISO */
        if(data_generation!=generation) {
            data_generation=generation;
            memset(data_frames,0,sizeof(data_frames));
            memset(data_bytes,0,sizeof(data_bytes));
        }
        uint64_t frames=++data_frames[tx][slot];
        data_bytes[tx][slot]+=n;
        if(frames==1 || !(frames%1000))
            printf("PLJ110 BT DATA g=%u dir=%s type=%u frames=%llu bytes=%llu\n",
                   generation,tx?"tx":"rx",meta.code,
                   (unsigned long long)frames,
                   (unsigned long long)data_bytes[tx][slot]);
        return;
    }
    if(plj110_bt_hci_milestone(meta)) {
        if(milestones>0) {
            printf("PLJ110 BT LINK g=%u kind=%s code=%04x status=%02x\n",
                   generation,meta.kind,meta.code,meta.status);
            if(!--milestones)
                printf("PLJ110 BT LINK limit reached\n");
        }
        return;
    }
    if(!left) return;
    printf("PLJ110 BT EVIDENCE g=%u kind=%s code=%04x status=%02x\n",
           generation,meta.kind,meta.code,meta.status);
    if(!--left) printf("PLJ110 BT EVIDENCE limit reached\n");
}

static void plj110_bt_rx_evidence(const uint8_t *p,uint32_t n,uint32_t generation)
{ observe_hci(p,n,generation,false); }
void plj110_bt_tx_evidence(const uint8_t *p,uint32_t n,uint32_t generation)
{ observe_hci(p,n,generation,true); }
#endif
static int boot_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    lck_mtx_lock(&serial_lock); int result=serial.boot; lck_mtx_unlock(&serial_lock);
    return SYSCTL_OUT(req,&result,sizeof(result));
}
SYSCTL_PROC(_kern,OID_AUTO,plj110_bt_boot,CTLTYPE_INT|CTLFLAG_RD|CTLFLAG_LOCKED,NULL,0,boot_sysctl,"I","MT6653 complete initialization errno, not ROM status");
#endif
