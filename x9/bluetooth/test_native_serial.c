// Memory-only fixtures for the native UART queues. No device or radio access.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/param.h>
#include <sys/ttycom.h>
#include <termios.h>
#include "plj110_bt_serial.h"
#ifdef NDEBUG
#error Assertions required
#endif

struct proc { int pid; };
struct selinfo { int unused; };
struct uio { uint8_t *data; ssize_t len; bool read; };
#define LCK_GRP_DECLARE(g,n) int g __unused
#define LCK_MTX_DECLARE(m,g) bool m
#define lck_mtx_lock(m) do { assert(!*(m)); *(m)=true; } while (0)
#define lck_mtx_unlock(m) do { assert(*(m)); *(m)=false; } while (0)
#define wakeup(p) ((void)(p))
#define selwakeup(p) ((void)(p))
#define selrecord(p,list,wql) ((void)(p),(void)(list),(void)(wql))
#define proc_pid(p) ((p)->pid)
#define uio_resid(u) ((u)->len)
#define IO_NDELAY 4
#ifndef NSEC_PER_SEC
#define NSEC_PER_SEC 1000000000ULL
#endif
static uint64_t mock_time;
#define clock_interval_to_deadline(amount,scale,out) (*(out)=mock_time+(amount)*(scale))
#define clock_get_uptime(out) (*(out)=mock_time)
static int wait_on(void *,bool *,const char *,uint64_t);
static int wait_io(void *,bool *,const char *);
static int uiomove(char *,int,struct uio *);
#define msleep1(chan,m,pri,why,until) wait_on(chan,m,why,until)
static int wait_relative(void *chan,bool *m,const char *why,struct timespec *ts)
{
    if(!ts) return wait_io(chan,m,why);
    return wait_on(chan,m,why,mock_time+ts->tv_sec*NSEC_PER_SEC+ts->tv_nsec);
}
#define msleep(chan,m,pri,why,ts) wait_relative(chan,m,why,ts)
static char last_log[192];
static unsigned first_tx,first_rx;
static void fixture_log(const char *fmt,...)
{
    va_list args; va_start(args,fmt);
    vsnprintf(last_log,sizeof(last_log),fmt,args);
    va_end(args);
    if(strstr(last_log,"first TX drained")) first_tx++;
    if(strstr(last_log,"first RX read")) first_rx++;
}
#define printf fixture_log
#include "serial.inc"

typedef int boolean_t;
static bool bt_lock,irq_lock;
static uint64_t frame_start;
static unsigned pending_count;
static struct { uint64_t rx_frames; } bs;
static boolean_t rx_lock(void) { lck_mtx_lock(&irq_lock); return 0; }
static void rx_unlock(boolean_t old) { assert(!old); lck_mtx_unlock(&irq_lock); }
static uint64_t now_ms(void *ctx) { (void)ctx; return mock_time/1000000; }
static void sleep_ms(void *ctx,uint32_t ms) { (void)ctx; mock_time+=ms*1000000ULL; }
static int raw_write(void *,const uint8_t *,size_t,size_t *);
#define PE_parse_boot_argn(key,value,len) false
// Treat the timeout diagnostics as counters. Never map or touch a UART.
static unsigned stall_probes,observations;
#define rd(base,off) 0u
#define plj110_bt_hardware_snapshot(tag) ((void)0)
#define plj110_bt_hardware_host_awake_set(on) (*(on)=true,0)
#define plj110_bt_hardware_bt_awake() 1
#define drain(ctx,ms) 0
static int exchange(void *ctx,const uint8_t *p,size_t n,uint8_t *reply,size_t *len,uint32_t ms)
{
    assert(!ctx && n==10 && p[0]==1 && p[1]==0x6f && reply && ms==500);
    *len=0; observations++; return 0;
}
static void stall_collect(const char *what,const uint8_t *p,size_t n,uint32_t ms)
{
    assert(ms==300 && p[0]==1);
    assert((!strcmp(what,"FC3A") && n==6) || (!strcmp(what,"1001") && n==4));
    observations++;
}
// Inject only the WMT executor's result; run the production FE01 handler
// and subsequent serial handoff/claim against the in-memory native FIFO.
#include "plj110_bt_download.h"
static struct { struct plj110_bt_download_ops io; } ops;
static bool stall_outstanding,stall_probed;
static int dynamic_error;
static unsigned dynamic_calls;
int plj110_bt_download_dynamic(const struct plj110_bt_download_ops *io,unsigned bin,
                           struct plj110_bt_download_result *r)
{
    assert(io==&ops.io && bin==2);
    ++dynamic_calls;
    *r=(struct plj110_bt_download_result){.selected=1,.bytes=1978};
    if(!dynamic_error) r->downloaded=1;
    return dynamic_error;
}
#include "parser.inc"
#undef printf

static struct proc client={37};
static uint8_t cmd[]={1,3,12,0}, evt[]={4,14,4,1,3,12,0};
static int ctrl(u_long op,void *data) { return serial_ioctl(0,op,data,0,&client); }
static void open_ready(void)
{
    plj110_bt_serial_result(0,24000000);
    assert(!serial_open(0,0,0,&client));
    assert(plj110_bt_serial_active());
}
static void close_session(void) { assert(!serial_close(0,0,0,&client)); }
static int fault_after=-1;
static void (*copy_hook)(bool);
static int uiomove(char *p,int n,struct uio *u)
{
    assert(!serial_lock && n>0 && n<=u->len);
    if(copy_hook) {
        void (*hook)(bool)=copy_hook;
        copy_hook=NULL;
        hook(u->read);
    }
    // XNU updates resid after each successful iovec, not the failed one.
    int error=0;
    if(fault_after>=0) {
        if(fault_after<n) { n=fault_after; fault_after=-1; error=EFAULT; }
        else fault_after-=n;
    }
    if(u->read) memcpy(u->data,p,n);
    else memcpy(p,u->data,n);
    u->len-=n; u->data+=n; return error;
}
static void enqueue(unsigned n)
{
    struct uio u={cmd,n,false};
    assert(!serial_write(0,&u,IO_NDELAY) && !u.len);
}
static void feed(const uint8_t *data,unsigned n)
{
    assert(rx.len+n<=RX_RING);
    while(n--) {
        rx.bytes[(rx.head+rx.len)%RX_RING]=*data++;
        rx.len++; rx.received++;
    }
}
static void receive_event(void)
{
    feed(evt,sizeof(evt));
    assert(!next_frame(&incoming));
}
enum response {
    SUCCESS, TIMEOUT, REFUSED, ACCEPTED_ONLY, FAILED_STATUS, BAD_LENGTH,
    WRONG_OPCODE, CREDIT_COMPLETE, CREDIT_STATUS, CREDIT_TIMEOUT, PENDING_FULL
};
static enum response response;
static unsigned exchanges,at_step;
static int raw_write(void *ctx,const uint8_t *p,size_t n,size_t *sent)
{
    // Feed fixture bytes to the in-memory ring only. No controller exists.
    static const uint16_t sequence[]={0x0c01,0x0c6d,0x2001};
    assert(!ctx && n>=4 && n==4u+p[3] && p[0]==1 && exchanges<3);
    assert((p[1]|(p[2]<<8))==sequence[exchanges]);
    *sent=n;
    uint8_t complete[]={4,0x0e,4,1,p[1],p[2],0,0x91};
    uint8_t accepted[]={4,0x0f,4,0,1,p[1],p[2]};
    uint8_t credit[]={4,0x0e,3,1,0,0};
    uint8_t status_credit[]={4,0x0f,4,0,1,0,0};
    if(++exchanges==at_step) {
        switch(response) {
        case TIMEOUT: return 0;
        case REFUSED: complete[6]=0x0c; break;
        case FAILED_STATUS: accepted[3]=0x0c; feed(accepted,7); return 0;
        case ACCEPTED_ONLY: feed(accepted,7); return 0;
        case BAD_LENGTH: complete[2]=5; feed(complete,8); return 0;
        case WRONG_OPCODE: complete[4]^=0x80; break;
        case CREDIT_COMPLETE: case CREDIT_STATUS: case CREDIT_TIMEOUT:
            complete[3]=0; feed(complete,7); feed(evt,sizeof(evt));
            if(response==CREDIT_COMPLETE) feed(credit,sizeof(credit));
            if(response==CREDIT_STATUS) feed(status_credit,sizeof(status_credit));
            return 0;
        case SUCCESS: break;
        case PENDING_FULL: assert(false);
        }
    }
    feed(complete,7); return 0;
}
static void deliver_event(void)
{
    receive_event(); assert(handoff());
}
static void read_event(void)
{
    uint8_t out[sizeof(evt)];
    struct uio u={out,sizeof(out),true};
    assert(!serial_read(0,&u,IO_NDELAY) && !u.len && !memcmp(out,evt,sizeof(evt)));
}
static uint32_t claim_cmd(void)
{
    uint8_t out[16]; uint32_t n,gen;
    assert(!plj110_bt_serial_tx_claim(out,sizeof(out),&n,&gen));
    assert(n==sizeof(cmd) && !memcmp(out,cmd,sizeof(cmd)));
    return gen;
}

enum action { RX_TRAFFIC, FINISH, FAIL, REPLACE, INTERRUPT };
static enum action action;
static unsigned waits;
static void plan(enum action test) { waits=0; mock_time=1; action=test; }
static int wait_io(void *chan,bool *m,const char *why)
{
    assert(m==&serial_lock && *m && ++waits==1);
    assert((chan==&serial.rlen && !strcmp(why,"plj110btread")) ||
           (chan==&serial.tlen && !strcmp(why,"plj110btwrite")));
    lck_mtx_unlock(m);
    switch(action) {
    case RX_TRAFFIC: deliver_event(); break;
    case FINISH: plj110_bt_serial_tx_finish(sizeof(cmd),claim_cmd(),0); break;
    case FAIL: plj110_bt_serial_result(EIO,0); break;
    case REPLACE: close_session(); open_ready(); break;
    case INTERRUPT: assert(!ctrl(_IO('X',1),NULL)); break;
    }
    lck_mtx_lock(m); return 0;
}
static int wait_on(void *chan,bool *m,const char *why,uint64_t deadline)
{
    assert(chan==&serial.tlen && m==&serial_lock && *m && !strcmp(why,"plj110btdrain"));
    if(++waits>8) return EINTR;
    if(mock_time+NSEC_PER_SEC/2>=deadline) { mock_time=deadline; return EWOULDBLOCK; }
    mock_time+=NSEC_PER_SEC/2;
    lck_mtx_unlock(m);
    switch(action) {
    case RX_TRAFFIC: deliver_event(); break; // Unrelated RX also wakes TX.
    case FINISH: plj110_bt_serial_tx_finish(sizeof(cmd),claim_cmd(),0); break;
    case FAIL: plj110_bt_serial_tx_finish(0,claim_cmd(),EIO); break;
    case REPLACE:
        // Exercise the driver's generation invariant, not an ordinary BSD close.
        close_session(); open_ready(); break;
    case INTERRUPT: lck_mtx_lock(m); return EINTR;
    }
    lck_mtx_lock(m);
    return 0;
}

static bool check_rx_lifetime(void)
{
    // Leave one whole frame blocked behind a full queue.
    rx.head=RX_RING-1;
    rx.received=UINT32_MAX-2ULL;
    open_ready();
    while(BT_SERIAL_FIFO-serial.rlen>=sizeof(evt)) deliver_event();
    receive_event(); assert(!handoff());
    // The same live reader can make room without losing this frame.
    read_event(); assert(handoff());
    receive_event(); assert(!handoff());
    pending[0]=incoming;
    close_session(); open_ready();
    incoming=pending[0];
    assert(handoff());
    if(serial.rlen) {
        fprintf(stderr,"old H4 event leaked across reopen (%u bytes)\n",serial.rlen);
        return false;
    }
    // An entire event queued in the IRQ ring before open is stale too.
    close_session(); feed(evt,sizeof(evt)); open_ready();
    assert(!next_frame(&incoming) && handoff() && !serial.rlen);
    deliver_event(); read_event();
    // A split frame straddling flush must be parsed to its end, not
    // mistaken for the beginning of the next valid frame.
    feed(evt,2); assert(next_frame(&incoming)==EAGAIN);
    int input=FREAD;
    assert(!ctrl(TIOCFLUSH,&input));
    feed(evt+2,sizeof(evt)-2);
    assert(!next_frame(&incoming) && handoff() && !serial.rlen);
    receive_event();
    struct bt_termios64 line=serial.line;
    assert(!ctrl(TIOCSETAF,&line) && handoff() && !serial.rlen);
    deliver_event(); read_event();
    close_session();
    return true;
}

static void competing_transfer(bool read)
{
    uint8_t buf[4]={0};
    struct uio other={buf,sizeof(buf),read};
    assert(!serial_select(0,read?FREAD:FWRITE,NULL,&client));
    int e=read?serial_read(0,&other,IO_NDELAY):serial_write(0,&other,IO_NDELAY);
    assert(e==EAGAIN && other.len==sizeof(buf));
}
static void flush_during_copy(bool read)
{
    int input=FREAD;
    assert(read && !ctrl(TIOCFLUSH,&input));
    deliver_event();
}
static void revoke_during_copy(bool read)
{
    assert(!read);
    close_session();
    assert(serial_open(0,0,0,&client)==EBUSY);
    assert(plj110_bt_serial_power_begin(true)==EBUSY);
}
static bool check_copy_lifetime(void)
{
    open_ready();
    uint8_t out[sizeof(evt)]={0};
    struct uio r={out,sizeof(out),true};
    deliver_event();
    fault_after=0;
    assert(serial_read(0,&r,IO_NDELAY)==EFAULT && r.len==sizeof(out));
    if(serial.rlen!=sizeof(evt)) {
        fprintf(stderr,"failed copyout consumed %zu unreported H4 bytes\n",sizeof(evt)-serial.rlen);
        return false;
    }
    fault_after=2; copy_hook=competing_transfer;
    assert(!serial_read(0,&r,IO_NDELAY) && r.len==sizeof(evt)-2 && serial.rlen==r.len);
    assert(!serial_read(0,&r,IO_NDELAY) && !r.len && !memcmp(out,evt,sizeof(out)));
    deliver_event(); copy_hook=flush_during_copy;
    r=(struct uio){out,sizeof(out),true};
    assert(serial_read(0,&r,IO_NDELAY)==ECANCELED);
    read_event(); // Do not retire the event which arrived during uiomove.

    struct uio w={cmd,sizeof(cmd),false};
    fault_after=0;
    assert(serial_write(0,&w,IO_NDELAY)==EFAULT && !serial.tlen);
    fault_after=2; copy_hook=competing_transfer;
    assert(!serial_write(0,&w,IO_NDELAY) && w.len==2 && serial.tlen==2);
    uint8_t tx[1024]={2,1,0,0xfb,3}; // H4 header + 1019-byte ACL body
    uint8_t packet[sizeof(tx)]; uint32_t n,gen;
    assert(!plj110_bt_serial_tx_claim(packet,sizeof(packet),&n,&gen) && !n);
    assert(!serial_write(0,&w,IO_NDELAY) && !w.len);
    plj110_bt_serial_tx_finish(sizeof(cmd),claim_cmd(),0);
    w=(struct uio){tx,sizeof(tx),false}; fault_after=512;
    assert(!serial_write(0,&w,IO_NDELAY) && w.len==512 && serial.tlen==512);
    assert(!serial_write(0,&w,IO_NDELAY) && !w.len);
    assert(!plj110_bt_serial_tx_claim(packet,sizeof(packet),&n,&gen));
    assert(n==sizeof(tx) && !memcmp(packet,tx,n));
    plj110_bt_serial_tx_finish(n,gen,0);
    copy_hook=revoke_during_copy;
    w=(struct uio){cmd,sizeof(cmd),false};
    assert(serial_write(0,&w,IO_NDELAY)==ENXIO && !serial.tlen);
    open_ready();
    close_session();
    return true;
}
static void check_nonblock(void)
{
    open_ready();
    static uint8_t tx[BT_SERIAL_FIFO+sizeof(cmd)];
    for(unsigned k=0;k<sizeof(tx);k++) tx[k]=cmd[k%sizeof(cmd)];
    struct uio w={tx,BT_SERIAL_FIFO-1,false};
    assert(!serial_write(0,&w,IO_NDELAY) && !w.len);
    assert(serial_select(0,FWRITE,NULL,&client));
    w.len=sizeof(cmd)+1;
    assert(!serial_write(0,&w,IO_NDELAY) && w.len==sizeof(cmd));
    assert(!serial_select(0,FWRITE,NULL,&client));
    assert(serial_write(0,&w,IO_NDELAY)==EAGAIN && w.len==sizeof(cmd));
    plan(FINISH);
    assert(!serial_write(0,&w,0) && !w.len && waits==1);
    close_session();
}
static void check_waiting_read(void)
{
    open_ready();
    uint8_t out[sizeof(evt)];
    struct uio r={out,sizeof(out),true};
    assert(serial_read(0,&r,IO_NDELAY)==EAGAIN);
    plan(REPLACE);
    assert(serial_read(0,&r,0)==ENXIO && r.len==sizeof(out));
    plan(RX_TRAFFIC);
    assert(!serial_read(0,&r,0) && !r.len && !memcmp(out,evt,sizeof(evt)));
    r=(struct uio){out,sizeof(out),true};
    plan(INTERRUPT);
    assert(serial_read(0,&r,0)==ECANCELED && r.len==sizeof(out));
    assert(serial_select(0,FREAD,NULL,&client));
    deliver_event(); assert(!serial.rlen);
    enqueue(sizeof(cmd)); // Read cancellation must not cancel TX.
    plj110_bt_serial_tx_finish(sizeof(cmd),claim_cmd(),0);
    close_session(); open_ready();
    plan(FAIL);
    assert(serial_read(0,&r,0)==EIO && r.len==sizeof(out));
    close_session();
}

static void check_prelude(enum response kind,unsigned step,int expected)
{
    open_ready();
    uint8_t query[]={1,0x3b,0x20,0}, data[8];
    struct uio w={query,sizeof(query),false};
    assert(!serial_write(0,&w,0));
    uint32_t n,gen;
    assert(!plj110_bt_serial_tx_claim(data,sizeof(data),&n,&gen) && n==sizeof(query));
    bool held=true;
    receive_event();
    response=kind; at_step=step; exchanges=0;
    pending_count=kind==PENDING_FULL?8:0;
    assert(le_host_prelude(&held,gen)==expected);
    assert(exchanges==(expected?step:3));
    if(kind==PENDING_FULL) assert(held && pending_count==8);
    else {
        assert(!held && pending_count && pending[0].length==sizeof(evt));
        assert(!memcmp(pending[0].data,evt,sizeof(evt)));
    }
    if(kind==CREDIT_STATUS || kind==CREDIT_COMPLETE || kind==CREDIT_TIMEOUT)
        assert(pending_count==2 && !memcmp(pending[1].data,evt,sizeof(evt)));
    if(expected) {
        assert(!serial.tx_claimed && !serial.tlen && ctrl(TIOCDRAIN,NULL)==expected);
    } else {
        assert(serial.tx_claimed && serial.tlen==sizeof(query));
        plj110_bt_serial_tx_finish(n,gen,0);
        assert(!ctrl(TIOCDRAIN,NULL));
    }
    assert(!rx.len); pending_count=0; close_session();
}

static void check_dynamic_fw(void)
{
    const uint8_t request[]={4,0x0e,4,1,1,0xfe,2};
    const int errors[]={0,ETIMEDOUT,EIO,EPROTO,ENOENT,ENOBUFS,EBUSY,EINVAL,ETIMEDOUT};
    for(unsigned i=0;i<sizeof(errors)/sizeof(errors[0]);i++) {
        open_ready();
        enqueue(sizeof(cmd));
        feed(request,sizeof(request));
        assert(!next_frame(&incoming));
        dynamic_error=errors[i]; dynamic_calls=0;
        stall_outstanding=stall_probed=true;
        int error=dynamic_then_claim();
        assert(error==dynamic_error && dynamic_calls==1 && !serial.rlen);
        if(error) {
            // No new native TX may be claimed after an incomplete WMT transfer.
            assert(!serial.tx_claimed && serial.tlen==sizeof(cmd));
            plj110_bt_serial_result(error,24000000);
            assert(!serial.tlen && ctrl(TIOCDRAIN,NULL)==error);
        } else {
            assert(!stall_outstanding && !stall_probed && serial.tx_claimed);
            plj110_bt_serial_tx_finish(sizeof(cmd),serial.generation,0);
            assert(!serial.tlen);
        }
        close_session();
    }
    puts("native serial: dynamic firmware success, no TX after failure and original errno passed");
}

static void check_diagnostics(void)
{
    open_ready(); first_tx=first_rx=0;
    enqueue(sizeof(cmd));
    stall_generation=claim_cmd(); stall_opcode=0x0c03;
    deliver_event();
    assert(!first_tx && !first_rx);
    plj110_bt_serial_tx_finish(sizeof(cmd),stall_generation,0);
    read_event(); assert(first_tx==1 && first_rx==1);
    enqueue(sizeof(cmd));
    plj110_bt_serial_tx_finish(sizeof(cmd),claim_cmd(),0);
    deliver_event(); read_event();
    assert(first_tx==1 && first_rx==1);
    unsigned writes=exchanges;
    stall_probe();
    assert(stall_probes==1 && observations==3 && exchanges==writes);
    assert(!ctrl(_IO('X',1),NULL));
    stall_probe(); close_session(); open_ready(); stall_probe();
    assert(stall_probes==1 && observations==3 && exchanges==writes);
    enqueue(sizeof(cmd)); plj110_bt_serial_tx_finish(0,claim_cmd(),EIO);
    assert(first_tx==1 && first_rx==1);
    close_session();

    // Diagnostics must not print any parameter or media bytes.
    uint8_t sample[]={1,1,12,3,0xa7,0x58,0xfa};
    hci_trace("TX",sample,sizeof(sample));
    assert(!strcmp(last_log,"PLJ110 HCI TX len=7 command=0c01\n"));
    hci_trace("RX",evt,sizeof(evt));
    assert(!strcmp(last_log,"PLJ110 HCI RX len=7 event=0e\n"));
    sample[0]=2; hci_trace("RX",sample,sizeof(sample));
    assert(!strcmp(last_log,"PLJ110 HCI RX len=7 type=02\n"));
}

#include "test_uart_sk.h"

int main(void)
{
    assert(serial_open(0,0,0,&client)==ENXIO);
    open_ready();
    assert(serial_open(0,0,0,&client)==EBUSY);
    assert(!serial_select(0,FREAD,NULL,&client) && serial_select(0,FWRITE,NULL,&client));
    assert(!ctrl(TIOCDRAIN,NULL));
    enqueue(1); // legitimate partial H4 command, no worker can drain it yet
    plan(RX_TRAFFIC);
    int drained=ctrl(TIOCDRAIN,NULL);
    if(drained!=EWOULDBLOCK || waits!=4 || mock_time!=1+2*NSEC_PER_SEC) {
        fprintf(stderr,"partial H4 + continuous RX: drain errno=%d after %u sleeps, expected timeout at 2 s\n",drained,waits);
        return 1;
    }
    assert(serial.tlen==1 && serial.rlen==3*sizeof(evt));
    plan(INTERRUPT);
    assert(ctrl(TIOCDRAIN,NULL)==EINTR && waits==1);
    plan(REPLACE);
    assert(ctrl(TIOCDRAIN,NULL)==ENXIO && waits==1 && plj110_bt_serial_active());
    enqueue(sizeof(cmd));
    deliver_event();
    int both=FREAD|FWRITE;
    assert(ctrl(TIOCFLUSH,&both)==EBUSY && serial.rlen==sizeof(evt));
    struct bt_termios64 line=serial.line;
    line.cc[16]=3;
    plan(INTERRUPT);
    assert(ctrl(TIOCSETAF,&line)==EINTR && serial.line.cc[16]==1 && serial.rlen==sizeof(evt));
    plan(FINISH);
    assert(!ctrl(TIOCSETAW,&line) && waits==1 && serial.line.cc[16]==3);
    read_event();
    enqueue(sizeof(cmd)); deliver_event(); line.cc[16]=7;
    plan(FINISH);
    assert(!ctrl(TIOCSETAF,&line) && waits==1 && !serial.rlen && serial.line.cc[16]==7);
    enqueue(sizeof(cmd)); line.cc[16]=9;
    assert(!ctrl(TIOCSETA,&line) && serial.tlen==sizeof(cmd) && serial.line.cc[16]==9);
    plan(FAIL);
    assert(ctrl(TIOCDRAIN,NULL)==EIO && waits==1 && !serial.tlen);
    assert(ctrl(TIOCDRAIN,NULL)==EIO && !plj110_bt_serial_active());
    close_session();
    if(!check_rx_lifetime()) return 1;
    if(!check_copy_lifetime()) return 1;
    check_nonblock();
    check_waiting_read();
    check_prelude(SUCCESS,1,0);
    check_prelude(TIMEOUT,1,ETIMEDOUT);
    check_prelude(REFUSED,2,EIO);
    check_prelude(ACCEPTED_ONLY,3,EPROTO);
    check_prelude(FAILED_STATUS,2,EIO);
    check_prelude(BAD_LENGTH,1,EPROTO);
    check_prelude(WRONG_OPCODE,2,ETIMEDOUT);
    check_prelude(CREDIT_COMPLETE,1,0);
    check_prelude(CREDIT_STATUS,3,0);
    check_prelude(CREDIT_TIMEOUT,1,ETIMEDOUT);
    check_prelude(PENDING_FULL,0,ENOBUFS);
    check_dynamic_fw();
    check_diagnostics();
    check_uart_sk();
    check_evidence();
    puts("native serial: session diagnostics, no stale retry and HCI payload redaction passed");
    puts("native serial: LE command completion, status, credits and pending traffic passed");
    assert(!serial_lock && !serial.reading && !serial.writing && !bt_lock && !irq_lock);
    puts("native serial: copy faults, short I/O, concurrent readers/writers and nonblocking progress passed");
    puts("native serial: ring, split frames, retry and RX lifetime passed");
    puts("native serial: drain deadline, session, fault, flush and termios passed");
}
