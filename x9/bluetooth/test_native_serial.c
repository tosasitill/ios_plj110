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
static int uiomove(char *,int,struct uio *);
#define msleep1(chan,m,pri,why,until) wait_on(chan,m,why,until)
static int wait_relative(void *chan,bool *m,const char *why,struct timespec *ts)
{
    assert(ts);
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
static int uiomove(char *p,int n,struct uio *u)
{
    assert(!serial_lock && n>0 && n<=u->len);
    if(u->read) memcpy(u->data,p,n);
    else memcpy(p,u->data,n);
    u->len-=n; u->data+=n; return 0;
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
    assert(!serial_lock && !serial_write_lock && !bt_lock && !irq_lock);
    puts("native serial: ring, split frames, retry and RX lifetime passed");
    puts("native serial: drain deadline, session, fault, flush and termios passed");
}
