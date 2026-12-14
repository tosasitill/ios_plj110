// Memory-only fixtures for the native UART queues. No device or radio access.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/param.h>
#include <sys/ttycom.h>
#include <termios.h>
#include "x9_bt_serial.h"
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
#include "serial.inc"

typedef int boolean_t;
static bool bt_lock,irq_lock;
static uint64_t frame_start;
static struct { uint64_t rx_frames; } bs;
static boolean_t rx_lock(void) { lck_mtx_lock(&irq_lock); return 0; }
static void rx_unlock(boolean_t old) { assert(!old); lck_mtx_unlock(&irq_lock); }
static uint64_t now_ms(void *ctx) { (void)ctx; return mock_time/1000000; }
#include "parser.inc"

static struct proc client={37};
static uint8_t cmd[]={1,3,12,0}, evt[]={4,14,4,1,3,12,0};
static int ctrl(u_long op,void *data) { return serial_ioctl(0,op,data,0,&client); }
static void open_ready(void)
{
    x9_bt_serial_result(0,24000000);
    assert(!serial_open(0,0,0,&client));
    assert(x9_bt_serial_active());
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
    assert(!x9_bt_serial_tx_claim(out,sizeof(out),&n,&gen));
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
    assert((chan==&serial.rlen && !strcmp(why,"x9btread")) ||
           (chan==&serial.tlen && !strcmp(why,"x9btwrite")));
    lck_mtx_unlock(m);
    switch(action) {
    case RX_TRAFFIC: deliver_event(); break;
    case FINISH: x9_bt_serial_tx_finish(sizeof(cmd),claim_cmd(),0); break;
    case FAIL: x9_bt_serial_result(EIO,0); break;
    case REPLACE: close_session(); open_ready(); break;
    case INTERRUPT: assert(!ctrl(_IO('X',1),NULL)); break;
    }
    lck_mtx_lock(m); return 0;
}
static int wait_on(void *chan,bool *m,const char *why,uint64_t deadline)
{
    assert(chan==&serial.tlen && m==&serial_lock && *m && !strcmp(why,"x9btdrain"));
    if(++waits>8) return EINTR;
    if(mock_time+NSEC_PER_SEC/2>=deadline) { mock_time=deadline; return EWOULDBLOCK; }
    mock_time+=NSEC_PER_SEC/2;
    lck_mtx_unlock(m);
    switch(action) {
    case RX_TRAFFIC: deliver_event(); break; // Unrelated RX also wakes TX.
    case FINISH: x9_bt_serial_tx_finish(sizeof(cmd),claim_cmd(),0); break;
    case FAIL: x9_bt_serial_tx_finish(0,claim_cmd(),EIO); break;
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
    assert(x9_bt_serial_power_begin(true)==EBUSY);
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
    assert(!x9_bt_serial_tx_claim(packet,sizeof(packet),&n,&gen) && !n);
    assert(!serial_write(0,&w,IO_NDELAY) && !w.len);
    x9_bt_serial_tx_finish(sizeof(cmd),claim_cmd(),0);
    w=(struct uio){tx,sizeof(tx),false}; fault_after=512;
    assert(!serial_write(0,&w,IO_NDELAY) && w.len==512 && serial.tlen==512);
    assert(!serial_write(0,&w,IO_NDELAY) && !w.len);
    assert(!x9_bt_serial_tx_claim(packet,sizeof(packet),&n,&gen));
    assert(n==sizeof(tx) && !memcmp(packet,tx,n));
    x9_bt_serial_tx_finish(n,gen,0);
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
    x9_bt_serial_tx_finish(sizeof(cmd),claim_cmd(),0);
    close_session(); open_ready();
    plan(FAIL);
    assert(serial_read(0,&r,0)==EIO && r.len==sizeof(out));
    close_session();
}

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
    assert(ctrl(TIOCDRAIN,NULL)==ENXIO && waits==1 && x9_bt_serial_active());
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
    assert(ctrl(TIOCDRAIN,NULL)==EIO && !x9_bt_serial_active());
    close_session();
    if(!check_rx_lifetime()) return 1;
    if(!check_copy_lifetime()) return 1;
    check_nonblock();
    check_waiting_read();
    assert(!serial_lock && !serial.reading && !serial.writing && !bt_lock && !irq_lock);
    puts("native serial: copy faults, short I/O, concurrent readers/writers and nonblocking progress passed");
    puts("native serial: ring, split frames, retry and RX lifetime passed");
    puts("native serial: drain deadline, session, fault, flush and termios passed");
}
