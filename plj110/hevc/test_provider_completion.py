"""Host-only fault injection into the real provider receive and display checks."""
from pathlib import Path
import subprocess
import tempfile

src = (Path(__file__).resolve().parents[1] /
       'kernel/src/bsd/dev/plj110_vdec_provider.inc').read_text()


def section(start, end):
    return src[src.index(start):src.index(end, src.index(start))]


code = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define PLJ110_VDEC_OUTPUT_DROPPED 1
#define lck_mtx_lock(x) ((void)0)
#define lck_mtx_unlock(x) ((void)0)
struct plj110_vdec_control_output_journal {
    int prepared, notified, last_errno, display_fb_observed;
    struct { uint64_t buffer_token; } resources;
    struct { int entry_present; uint64_t buffer_token, timestamp; } display_fb;
};
struct plj110_vdec_control {
    struct { unsigned formats_valid, picture_format_matched, output_records; } status;
    struct { struct plj110_vdec_control_output_journal journal; } outputs[2];
};
struct plj110_vcp_bus_call_log { int unused; };
struct plj110_vdec_frame { void *cookie; uint64_t completion; };
struct vprovider_session {
    struct plj110_vdec_control *control;
    int config, faulted, draining;
    unsigned pending;
    uint64_t tokens[2], timestamps[2];
};
static int poll_error, releases, finishes, changed;
static int vcontrol_consume_display(struct plj110_vdec_control *c,uint64_t b,uint64_t t){
    assert(b==61 && t==3); return changed;
}
static void finish(void *cookie,struct plj110_vdec_control *c){finishes++;}
static int plj110_vdec_control_service(struct plj110_vdec_control *c, unsigned ms,
    struct plj110_vcp_bus_call_log *log) {assert(ms==3000);return 0;}
static int frame_valid(int *c, struct plj110_vdec_frame *f) {return *c;}
static int poll_frame(void *ctx, struct plj110_vdec_control *c, unsigned ms,
    struct plj110_vdec_frame *f,uint64_t *token,uint32_t *flags,uint64_t *buf){
    if(poll_error)return poll_error;
    f->cookie=c;f->completion=9;*token=3;*flags=0;*buf=61;return 0;
}
static void release(void *ctx,struct plj110_vdec_frame *f){assert(f->cookie);releases++;}
static struct {struct {void *cookie;typeof(&poll_frame) poll;typeof(&release) release_frame;typeof(&finish) finish_poll;} completion;}
    vprovider_ctx={{0,poll_frame,release,finish}};
''' + section('static uint32_t vprovider_ms', 'static uint32_t vprovider_next_context') + section(
    'static bool vprovider_displayed', 'static int vprovider_drain') + r'''
int main(void) {
    assert(vprovider_ms(1)==1 && vprovider_ms(5000)==3000);
    struct plj110_vdec_control c={.status={1,1,1}};
    c.outputs[0].journal=(struct plj110_vdec_control_output_journal){1,1,0,1,{61},{1,61,3}};
    assert(vprovider_displayed(&c,61,3));
    /* Match only: read_idx advances in finish_poll, so repeat match ok. */
    assert(vprovider_displayed(&c,61,3));
    assert(!vprovider_displayed(&c,61,4) && !vprovider_displayed(&c,62,3));
    c.outputs[1]=c.outputs[0];c.status.output_records=2;
    assert(!vprovider_displayed(&c,61,3));c.status.output_records=1;
    struct vprovider_session s={.control=&c,.pending=2,.tokens={41,42},.timestamps={3,4}};
    struct plj110_vdec_frame f={0};uint64_t token;uint32_t flags;
#define RECEIVE() vprovider_receive(&s,5000,&f,&token,&flags)
    poll_error=EAGAIN;assert(RECEIVE()==EAGAIN && !s.faulted && s.pending==2);
    poll_error=0;assert(!RECEIVE() && finishes==1 && token==41 && s.pending==1 && s.tokens[0]==42 && s.timestamps[0]==4);
    release(NULL,&f);
    assert(RECEIVE()==EIO && s.faulted && !f.cookie && releases==2);
    s.faulted=0;s.tokens[0]=41;s.timestamps[0]=3;c.status.formats_valid=0;
    assert(RECEIVE()==EIO && s.faulted && releases==3);
    s.faulted=0;s.draining=1;poll_error=ENODATA;
    assert(RECEIVE()==EPROTO && s.faulted);
    s.faulted=0;s.pending=0;
    assert(finishes==3);assert(RECEIVE()==ENODATA && !s.draining && !s.faulted);
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'provider'
    subprocess.run(['cc', '-x', 'c', '-', '-o', exe], check=True, text=True, input=code)
    subprocess.run([exe], check=True)
