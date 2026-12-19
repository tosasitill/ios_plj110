/* Host-only RAW10 arithmetic and layout checks, independent of sensor capture. */
#include "camera_isp.h"
#include "test_raw10_color.h"
#include <stdio.h>
#include <assert.h>
#include <string.h>

static void uniform(unsigned black, unsigned code, unsigned expected)
{
    struct isp isp;
    isp_init(&isp);
    struct hakios_camera_frame f = {.width=8, .height=8, .stride=12, .black=black};
    uint8_t raw[96], bgra[8*36], y[8*10], uv[4*10];
    memset(raw, 0xa5, sizeof raw);
    for (int row=0; row<8; ++row) {
        for (int off=0; off<10; off+=5) {
            uint8_t *p = raw + row*12 + off;
            memset(p, code >> 2, 4);
            p[4] = (code & 3) * 85;
        }
    }
    for (f.bayer=0; f.bayer<4; ++f.bayer) {
        struct isp_stats stats;
        isp_measure(&isp, &f, raw, &stats);
        for (unsigned c=0; c<3; ++c) assert(stats.mean[c] == (code > black ? code-black : 0));
        for (unsigned turn=0; turn<2; ++turn) {
            isp.turned = turn;
            for (unsigned w=4; w<=8; w+=4) {
                memset(bgra, 0xa5, sizeof bgra);
                memset(y, 0xa5, sizeof y);
                memset(uv, 0xa5, sizeof uv);
                assert(isp_render_bgra(&isp,&f,raw,bgra,36,w,w,0,w));
                assert(isp_render_nv12(&isp,&f,raw,y,10,uv,10,w,w,0,w,false));
                for (unsigned r=0; r<w; ++r) {
                    for (unsigned x=0; x<w; ++x) {
                        for (unsigned c=0; c<3; ++c) assert(bgra[r*36+x*4+c] == expected);
                        assert(bgra[r*36+x*4+3] == 255);
                        assert(y[r*10+x] == expected && uv[r/2*10+x] == 128);
                    }
                    assert(bgra[r*36+4*w]==0xa5 && y[r*10+w]==0xa5 && uv[r/2*10+w]==0xa5);
                }
            }
        }
    }
}

/* Compare luma and 2x2 chroma against the corresponding BGRA pixels.
 * The padded width exercises a vector group and a scalar tail. */
static void check_nv12(void)
{
    struct hakios_camera_frame f = {.width=24, .height=16, .stride=32, .black=64};
    uint8_t raw[16*32], bgra[12*4*8], y[16*8], uv[16*4];
    struct isp isp;
    isp_init(&isp);
    for (unsigned i=0; i<sizeof raw; ++i) raw[i] = (uint8_t)(i*73 + i/11);
    for (int video=0; video<=1; ++video) {
        for (f.bayer=0; f.bayer<4; ++f.bayer) {
            isp.zoom = f.bayer&1 ? 2.0f : 1.0f;
            isp.turned = (f.bayer&2) != 0;
            memset(y,0xa5,sizeof y);
            memset(uv,0xa5,sizeof uv);
            assert(isp_render_bgra(&isp,&f,raw,bgra,48,12,8,0,8));
            for (int first=0; first<8; first+=2) {
                assert(isp_render_nv12(&isp,&f,raw,y,16,uv,16,12,8,first,first+2,video));
                for (int x=0; x<12; x+=2) {
                    int r=0,g=0,b=0;
                    for (int j=0; j<4; ++j) {
                        int row=first+j/2, col=x+j%2;
                        const uint8_t *p=bgra+48*row+4*col;
                        r+=p[2]; g+=p[1]; b+=p[0];
                        int l = video ? 16829*p[2]+33039*p[1]+6416*p[0] :
                                        19595*p[2]+38470*p[1]+7471*p[0];
                        assert(y[16*row+col] == (video ? 16 : 0) + ((l+32768)>>16));
                    }
                    int cb=video ? -9714*r-19070*g+28784*b : -11058*r-21710*g+32768*b;
                    int cr=video ? 28784*r-24103*g-4681*b : 32768*r-27439*g-5329*b;
                    assert(uv[first*8+x] == 128+((cb+131071)>>18));
                    assert(uv[first*8+x+1] == 128+((cr+131071)>>18));
                }
                assert(y[16*first+12]==0xa5 && uv[8*first+12]==0xa5);
            }
        }
    }
}

/* A full strip can use the gain/gamma lookup. Two-line slices stay below
 * its threshold and take the general path. Compare padding as well as pixels. */
static void check_lookup(void)
{
    enum { W=126, H=68, YS=136, UVS=152, UV=YS*H, Bytes=UV+UVS*(H/2) };
    struct hakios_camera_frame f = {.width=304, .height=200, .stride=388};
    static const unsigned blacks[] = {0,64,129,1022};
    uint8_t raw[388*200], full[Bytes], reference[Bytes];
    uint32_t state = 1;
    for (size_t i=0; i<sizeof raw; ++i) {
        state = state*1664525u + 1013904223u;
        raw[i] = state >> 24;
    }
    struct isp isp;
    isp_init(&isp);
    for (int c=0; c<3; ++c)
        for (int i=0; i<LSC_H; ++i)
            for (int j=0; j<LSC_W; ++j)
                isp.lsc.gain[c][i][j] = 1.f + (c+i+j)*0.0125f;
    for (unsigned mode=0; mode<5; ++mode) {
        // Unit and fractional gains, then bilinear zoom, mixed CCM, shading.
        isp.wb[0] = mode ? 1.712345f : 1.f;
        isp.wb[2] = mode ? 0.698765f : 1.f;
        isp.digital = mode ? 1.125f : 1.f;
        isp.zoom = mode == 2 ? 2.25f : 1.f;
        isp.ccm[0][1] = mode == 3 ? -0.25f : 0;
        isp.ccm[0][0] = 1.f - isp.ccm[0][1];
        isp.lsc.on = mode == 4;
        for (unsigned n=0; n<64; ++n) {
            f.bayer = n & 3;
            f.black = blacks[(n>>2)&3];
            isp.turned = (n & 16) != 0;
            bool video = (n & 32) != 0;
            memset(full,0xa5,Bytes);
            memset(reference,0xa5,Bytes);
            assert(isp_render_nv12(&isp,&f,raw,full,YS,full+UV,UVS,W,H,0,H,video));
            for (int row=0; row<H; row+=2)
                assert(isp_render_nv12(&isp,&f,raw,reference,YS,reference+UV,UVS,W,H,row,row+2,video));
            assert(!memcmp(full,reference,Bytes));
        }
    }
}

/* Full strips can use the quarter-step table and reuse unpacked rows.
 * Tiny strips exercise the generic path and discard their caches each time. */
static void check_still(void)
{
    enum { W=192, H=108, YS=W+12, UVS=W+16, UV=YS*H, Bytes=UV+UVS*(H/2),
           BGRA=4*W+12, Raw=384*210 };
    uint8_t raw[Raw], a[BGRA*H], b[BGRA*H];
    struct isp isp;
    isp_init(&isp);
    for (size_t i=0; i<sizeof raw; ++i)
        raw[i] = (uint8_t)((i*73u) ^ (i>>4) ^ (i/137));
    for (unsigned n=0; n<64; ++n) {
        static const unsigned black[] = {0,64,129,1022};
        static const float zoom[] = {1.f,1.125f,2.25f,16.f};
        struct hakios_camera_frame f = {.width=(n&16)?304:W, .height=(n&16)?210:H,
            .stride=384, .bayer=n&3, .black=black[(n>>2)&3]};
        isp.wb[0] = 1.712345f;
        isp.wb[2] = 0.698765f;
        isp.digital = 1.125f;
        isp.turned = (n & 32) != 0;
        isp.zoom = zoom[(n/4 + n%4) & 3];
        bool video = (n & 4) != 0;
        memset(a,0xa5,Bytes);
        memset(b,0xa5,Bytes);
        assert(isp_render_still_nv12(&isp,&f,raw,a,YS,a+UV,UVS,W,H,0,H,video));
        for (int row=0; row<H; row+=2)
            assert(isp_render_still_nv12(&isp,&f,raw,b,YS,b+UV,UVS,W,H,row,row+2,video));
        assert(!memcmp(a,b,Bytes));
        // Odd final row, non-vector width, padding and both scan directions.
        memset(a,0xa5,sizeof a);
        memset(b,0xa5,sizeof b);
        assert(isp_render_still_bgra(&isp,&f,raw,a,BGRA,W-1,H-1,0,H-1));
        for (int row=0; row<H-1; ++row)
            assert(isp_render_still_bgra(&isp,&f,raw,b,BGRA,W-1,H-1,row,row+1));
        assert(!memcmp(a,b,sizeof a));
    }
}

/* Compare independently padded Y and interleaved UV planes with exact-size
 * tight allocations. Different sentinels catch unwritten visible pixels. */
static void check_color_planes(void)
{
    enum { W=1280, H=720, YS=W+64, UVS=W+32, YBytes=YS*H, UVBytes=UVS*(H/2) };
    struct hakios_camera_frame f = {.format=1, .width=2*W, .height=2*H,
        .stride=(2*W/4*5)+48, .bayer=3, .black=64};
    struct isp isp;
    isp_init(&isp);
    uint8_t *raw = test_raw10_color(&f);
    uint8_t *y = malloc(YBytes), *uv = malloc(UVBytes);
    uint8_t *yt = malloc(W*H), *uvt = malloc(W*H/2);
    assert(y && uv && yt && uvt);
    memset(y,0xa5,YBytes); memset(uv,0xa5,UVBytes);
    memset(yt,0x5a,W*H); memset(uvt,0x5a,W*H/2);
    assert(!isp_render_nv12(&isp,&f,raw,y,W-1,uv,UVS,W,H,0,H,false));
    assert(!isp_render_nv12(&isp,&f,raw,y,YS,uv,W-1,W,H,0,H,false));
    assert(isp_render_nv12(&isp,&f,raw,y,YS,uv,UVS,W,H,0,H,false));
    assert(isp_render_nv12(&isp,&f,raw,yt,W,uvt,W,W,H,0,H,false));
    for (unsigned r=0; r<H; ++r) {
        assert(!memcmp(y+r*YS,yt+r*W,W));
        for (unsigned x=W; x<YS; ++x) assert(y[r*YS+x] == 0xa5);
    }
    for (unsigned r=0; r<H/2; ++r) {
        assert(!memcmp(uv+r*UVS,uvt+r*W,W));
        for (unsigned x=W; x<UVS; ++x) assert(uv[r*UVS+x] == 0xa5);
    }
    const uint8_t *last = uv + (H/2-1)*UVS;
    assert(y[0] && y[(H-1)*YS] > y[0]+32);
    assert(uv[0]<128 && uv[1]>128 && last[0]>128 && last[1]<128);
    printf("RAW10 -> %dx%d NV12 Y %d/%d UV %d/%d (stride/bytes); YUV %d,%d,%d / %d,%d,%d\n",
        W,H,YS,YBytes,UVS,UVBytes,y[0],uv[0],uv[1],y[(H-1)*YS],last[0],last[1]);
    free(uvt); free(yt); free(uv); free(y); free(raw);
}

int main(void)
{
    check_color_planes();
    check_still();
    check_lookup();
    check_nv12();
    uniform(64,64,0);
    uniform(129,129,0);
    uniform(129,127,0);
    uniform(129,1023,255);
    uniform(0,0,0);
    uniform(0,1023,255);
    return 0;
}
