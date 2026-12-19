/* Offline transform parity and CPU timing. No device input or generated camera output. */
#include "render27.h"
#include "zoom27.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
}

static void compare(unsigned w, unsigned h, unsigned bayer, unsigned width, unsigned height)
{
    struct hakios_camera_frame f = {.width=w,.height=h,.stride=w*5/4,.black=64,.bayer=bayer};
    struct isp isp;
    isp_init(&isp);
    const size_t ys = width + 64, uvs = width + 128, offset = ys * height;
    const size_t bytes = offset + uvs * height / 2;
    uint8_t *raw = malloc(f.stride*h), *a = malloc(bytes), *b = malloc(bytes);
    assert(raw && a && b);
    for (unsigned i=0; i<f.stride*h; ++i) raw[i]=(uint8_t)((i*13u)^(i>>9));
    double serial=0, parallel=0;
    for (unsigned i=0; i<6; i++) {
        isp.zoom = i < 4 ? 1.f : 2.25f;
        isp.turned = (i & 1);
        memset(a, 0xa5, bytes);
        memset(b, 0xa5, bytes);
        for (unsigned j=0; j<2; j++) {
            bool split = (i+j)&1;
            double t = now();
            bool ok = split ? plj110_render27_size(&isp,&f,raw,b,ys,b+offset,uvs,width,height) :
                (width == 3840 ? isp_render_still_nv12 : isp_render_nv12)(&isp,&f,raw,a,ys,a+offset,uvs,width,height,0,height,false);
            double ms = now()-t;
            assert(ok);
            if (i>=2) { if (split) parallel+=ms; else serial+=ms; }
        }
        assert(!memcmp(a,b,bytes));
        // Compare the 720/1080 column map with general two-row slices
        // (below 4096 sites), not only with a second copy of the fast path.
        if (width <= 1920 && i < 2) {
            memset(a,0xa5,bytes);
            for (unsigned row=0; row<height; row+=2)
                assert(isp_render_nv12(&isp,&f,raw,a,ys,a+offset,uvs,width,height,row,row+2,false));
            assert(!memcmp(a,b,bytes));
        }
    }
    printf("host %ux%u -> %up, mean ms (4): serial %.3f parallel %.3f parity OK\n",
           w,h,height,serial/4,parallel/4);
    free(raw); free(a); free(b);
}
int main(void)
{
    struct plj110_zoom27 z;
    unsigned all = PLJ110_CAMERA_ALL_MASK;
    assert(!plj110_zoom27_session(all,1,7,0.6f,&z) && z.sensor==3 && z.crop==1);
    assert(!plj110_zoom27_session(all,3,6,1,&z) && z.sensor==1 && z.crop==1);
    assert(!plj110_zoom27_session(all,1,5,3,&z) && z.sensor==4 && z.crop==1);
    assert(!plj110_zoom27_session(all,4,4,2.99f,&z) && z.sensor==1);
    assert(!plj110_zoom27_session(PLJ110_CAMERA_DUAL_MASK,1,4,3,&z) && z.sensor==1 && z.crop==3);
    assert(plj110_zoom27_session(PLJ110_CAMERA_DUAL_MASK,1,4,0.9f,&z)==ENOTSUP);
    assert(!plj110_zoom27_session(all,2,3,4,&z) && z.sensor==2);
    assert(!plj110_zoom27_session(all,3,0,9.6f,&z) && z.sensor==3 && z.crop==16);
    assert(plj110_zoom27_session(all,3,0,10,&z)==ENOTSUP);
    assert(plj110_zoom27_session(all,4,0,2,&z)==ENOTSUP);
    assert(!plj110_zoom27_session(all,1,0,16,&z) && z.sensor==1);
    assert(plj110_zoom27_session(all,1,7,NAN,&z)==EINVAL);
    assert(plj110_zoom27_session(all,1,7,INFINITY,&z)==EINVAL);
    compare(4096,3072,3,1280,720);
    compare(3264,2448,0,1280,720);
    compare(4096,3072,0,1920,1080);
    compare(4096,3072,3,3840,2160);
    compare(4096,2304,0,3840,2160);
    return 0;
}
