// [XCDE] T259/T260: actual scaling implementation, including output caps and CPU-bound frames.
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "../../runtime/settings.h"
#include "../../runtime/quality_policy.h"
#include "../../runtime/nvn/output_scale.h"
Settings g_settings;
int xcde_present_fps(void) { return g_settings.fps; }
// [XCDE] T275: output_scale's LOG and the direct diagnostics use rt_logf.
void rt_logf(const char *fmt, ...) { (void)fmt; }
int main(void) {
    OutScale o; output_scale_set_base(1280,720);
    g_settings.fps=30; xcde_quality_apply(&g_settings,QUALITY_POTATO);
    for (int i=1;i<=200;i++) output_scale(3840,2160,false,i*.055,50,&o);
    assert(o.sy*720>=359 && o.sy*720<=541);
    double minimum=o.sy*720; assert(minimum<400);
    // Plenty of GPU headroom despite long CPU frames must allow resolution to rise.
    for (int i=201;i<=500;i++) output_scale(3840,2160,false,i*.055,5,&o);
    assert(o.sy*720>minimum && o.sy*720<=541);
    output_scale(640,360,false,30,5,&o); assert(o.sy*720<=361);
    xcde_quality_apply(&g_settings,QUALITY_PERFORMANCE);
    output_scale(1920,1080,false,31,5,&o); assert(fabs(o.sy*720-720)<1);
    xcde_quality_apply(&g_settings,QUALITY_BALANCED);
    output_scale(1280,720,false,32,-1,&o); assert(fabs(o.sy-1)<.001);
    // 1.5x is an absolute internal resolution: 1080 lines for XCDE, independent of the window.
    g_settings.res_mode=RES_1_5;
    output_scale(1280,720,false,33,5,&o); assert(fabs(o.sy*720-1080)<.001);
    output_scale(3840,2160,false,34,5,&o); assert(fabs(o.sy*720-1080)<.001);
    // Balanced (1.7x) snaps the render size to an 8-pixel grid for every temporal upscaler; Quality stays exact.
    g_settings.res_mode=RES_MATCH; g_settings.upscale_quality=UQ_BALANCED;
    const int ups[]={UPSCALE_FSR3,UPSCALE_DLSS,UPSCALE_FSR4_LITE};
    for (int u=0;u<3;u++) {
        g_settings.upscaler=ups[u];
        output_scale(3840,2160,false,35,5,&o);
        assert(lround(o.sx*1280)==2256 && lround(o.sy*720)==1272);  // (exact 1.7x: 2259 x 1271)
        output_scale(1920,1080,false,36,5,&o);
        assert(lround(o.sx*1280)%8==0 && lround(o.sy*720)%8==0);
        assert(fabs(o.vw-1920)<.001 && fabs(o.vh-1080)<.001);  // the output box is unchanged
    }
    // Non-native temporal presets snap to an 8-pixel grid (1440p Quality: 1707x960 -> 1704x960, Ultra: 853x480 -> 856x480;
    // 4K Quality 2560x1440 is already on the grid; Native is never snapped).
    g_settings.upscale_quality=UQ_QUALITY; g_settings.upscaler=UPSCALE_FSR3;
    output_scale(2560,1440,false,37,5,&o); assert(lround(o.sx*1280)==1704 && lround(o.sy*720)==960);
    output_scale(3840,2160,false,38,5,&o); assert(fabs(o.sx*1280-2560)<.001 && fabs(o.sy*720-1440)<.001);
    g_settings.upscale_quality=UQ_ULTRA;
    output_scale(2560,1440,false,39,5,&o); assert(lround(o.sx*1280)==856 && lround(o.sy*720)==480);
    g_settings.upscale_quality=UQ_NATIVE;
    output_scale(2560,1440,false,40,5,&o); assert(lround(o.sx*1280)==2560 && lround(o.sy*720)==1440);
    // 48:9 triple-monitor (5760x1080): shape = 3.0, fills the window when reshaped, and snaps cleanly for temporal upscalers.
    g_settings.res_mode=RES_MATCH; g_settings.upscaler=UPSCALE_FSR1;
    output_scale(5760,1080,true,41,5,&o);
    assert(fabs(o.shape-3.0)<.001 && lround(o.sx*1280)==5760 && lround(o.sy*720)==1080);
    assert(fabs(o.vw-5760)<.001 && fabs(o.vh-1080)<.001 && fabs(o.vx)<.001 && fabs(o.vy)<.001);
    g_settings.upscaler=UPSCALE_FSR3; g_settings.upscale_quality=UQ_QUALITY;
    output_scale(5760,1080,true,42,5,&o);
    assert(lround(o.sx*1280)==3840 && lround(o.sy*720)==720);
    assert(fabs(o.vw-5760)<.001 && fabs(o.vh-1080)<.001);
    // Fixed FSR targets are independent of the presentation box.
    const int fsr[] = {UPSCALE_FSR3, UPSCALE_FSR4_LITE};
    const int expected[][2] = {{3840,2160}, {2560,1440}, {2256,1272}, {1920,1080}, {1280,720}};
    for (int u = 0; u < 2; ++u) {
        g_settings.upscaler = fsr[u];
        g_settings.res_mode = 3;
        for (int q = UQ_NATIVE; q <= UQ_ULTRA; ++q) {
            g_settings.upscale_quality = q;
            output_scale(1920,1080,false,43,5,&o);
            assert(o.fsr_w == 3840 && o.fsr_h == 2160);
            assert(lround(o.sx * 1280) == expected[q][0] && lround(o.sy * 720) == expected[q][1]);
            assert(o.vw == 1920 && o.vh == 1080);
        }
        g_settings.res_mode = RES_1_5;
        output_scale(3840,2160,false,44,5,&o);
        assert(o.fsr_w == 1920 && o.fsr_h == 1080);
        assert(lround(o.sx * 1280) == 640 && lround(o.sy * 720) == 360);
        g_settings.res_mode = 2;
        output_scale(3840,1080,true,45,5,&o);
        assert(o.fsr_w == 5120 && o.fsr_h == 1440);
        assert(lround(o.sx * 1280) == 1704 && lround(o.sy * 720) == 480);
        g_settings.res_mode = RES_Q50;
        output_scale(1920,1080,false,46,5,&o);
        assert(!o.fsr_w && !o.fsr_h && lround(o.sy * 720) == 540);
    }
    g_settings.res_mode = 3;
    g_settings.upscaler = UPSCALE_DLSS;
    output_scale(1920,1080,false,47,5,&o);
    assert(!o.fsr_w && !o.fsr_h && lround(o.sy * 720) == 2160);
    g_settings.upscaler = UPSCALE_BILINEAR;
    output_scale(1920,1080,false,48,5,&o);
    assert(!o.fsr_w && !o.fsr_h && lround(o.sy * 720) == 2160);
    puts("output scale: absolute limits, CPU bottleneck, profile switching, 1.5x, 48:9, fixed FSR targets and the 8-pixel grid passed"); return 0;
}
