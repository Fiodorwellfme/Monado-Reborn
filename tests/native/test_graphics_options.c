// T-GRAPHICS-SCALABILITY: authored-copy isolation, full restoration and bounds.
#include "../../runtime/graphics_options.h"
// [XCDE] T275: runtime/log.c is not linked into this focused test.
void rt_logf(const char *fmt, ...) { (void)fmt; }
#include <assert.h>
#include <stdlib.h>

extern uint32_t xcde_live_enemy_radius(uint32_t bits, unsigned site);
extern uint32_t xcde_live_prop_cull_radius_squared(uint32_t bits);
#include "../../runtime/grass_lod.h"
#include "../../runtime/hle/foliage_distance.h"

static uint32_t fbits(float v) { uint32_t b; memcpy(&b, &v, sizeof b); return b; }
static float bitsf(uint32_t b) { float v; memcpy(&v, &b, sizeof v); return v; }
int main(void) {
    uint8_t source[0x1220],dest[0x1220];
    memset(source,0x55,sizeof source);
    GraphicsOptions o={0};
    gfx_overlay(dest,gfx_pack(&o)); // no writes for Original, even with uninitialized contents
    memcpy(dest,source,sizeof source);gfx_overlay(dest,gfx_pack(&o));assert(!memcmp(source,dest,sizeof source));
    for(int i=0;i<GFX_COUNT;i++)for(int v=0;v<gfx_count(i);v++) {
        GraphicsOptions p={0};assert(gfx_load_key(&p,gfx_keys[i],gfx_choice(i,v)));assert(p.value[i]==v);
        assert(gfx_value(gfx_pack(&p),i)==v);
        assert(gfx_load_key(&p,gfx_keys[i],"invalid"));assert(p.value[i]==0);
    }
    const unsigned flags[]={0x3ad,0x17c,0x492,0x3c,0xec,0x520,0x204,0x53d};
    for(int i=GFX_CLOUD;i<=GFX_FUR_BLUR;i++)o.value[i]=1;
    memcpy(dest,source,sizeof source);gfx_overlay(dest,gfx_pack(&o));
    for(unsigned i=0;i<sizeof flags/sizeof *flags;i++)assert(dest[flags[i]]==0);
    assert(dest[0x19c]==0); // AO Off also disables classic SSAO.
    o.value[GFX_SHADOWS]=1;gfx_overlay(dest,gfx_pack(&o));
    const unsigned floats[]={0x368,0x47c,0x2b0,0x2b4};
    for(unsigned i=0;i<4;i++){float f;memcpy(&f,dest+floats[i],4);assert(f==0);}
    memset(&o,0,sizeof o);o.value[GFX_AO]=GFX_AO_CLASSIC;memcpy(dest,source,sizeof source);gfx_overlay(dest,gfx_pack(&o));
    assert(dest[0x17c]==0 && dest[0x19c]==1); // #125: Classic = temporal AO off, per-frame SSAO on
    memset(&o,0,sizeof o);memcpy(dest,source,sizeof source);gfx_overlay(dest,gfx_pack(&o));
    assert(!memcmp(dest,source,sizeof source)); // next authored copy restores all fields
    assert(gfx_load_key(&o, "bloom", "on"));
    assert(o.value[GFX_BLOOM] == GFX_BLOOM_ENHANCED);
    assert(!strcmp(gfx_choice(GFX_BLOOM, o.value[GFX_BLOOM]), "enhanced"));
    xcde_graphics_publish(&o);
    assert(xcde_graphics_bloom_enhanced());
    gfx_overlay(dest, gfx_pack(&o));
    assert(dest[0x3c] == 1);
    assert(gfx_load_key(&o, "bloom", "off"));
    xcde_graphics_publish(&o);
    assert(!xcde_graphics_bloom_enhanced());
    gfx_overlay(dest, gfx_pack(&o));
    assert(dest[0x3c] == 0);
    assert(gfx_load_key(&o, "bloom", "original"));
    xcde_graphics_publish(&o);
    assert(!xcde_graphics_bloom_enhanced());
    o.value[GFX_BLOOM]=999;assert(gfx_value(gfx_pack(&o),GFX_BLOOM)==0);
    for(unsigned i=0;i<sizeof source;i++)assert(source[i]==0x55);
    xcde_graphics_copy(0);xcde_graphics_copy(UINT64_MAX);xcde_graphics_copy(0x7100000001ull);
    {   // legacy effects_off: a set bit turns its option Off unless the user chose otherwise; the mask is cleared
        GraphicsOptions l={0}; unsigned mask=31u; l.value[GFX_BLOOM]=2;
        gfx_fold_effects_off(&l,&mask);
        assert(!mask && l.value[GFX_AO]==1 && l.value[GFX_REFLECTIONS]==1 && l.value[GFX_BLOOM]==2);
        assert(l.value[GFX_GODRAYS]==1 && l.value[GFX_CLOUD]==1 && !l.value[GFX_SHAFTS]);
    }
    {
        GraphicsOptions settings = gfx_defaults();
        float radius = 80.f, radius_squared = 6400.f;
        uint32_t radius_bits, squared_bits;
        memcpy(&radius_bits, &radius, sizeof radius_bits);
        memcpy(&squared_bits, &radius_squared, sizeof squared_bits);
        xcde_set_prop_lod_percent(1000);
        xcde_graphics_publish(&settings);
        assert(xcde_live_enemy_radius(radius_bits, 0) == radius_bits);
        assert(xcde_live_enemy_radius(squared_bits, 2) == squared_bits);
        const char *const choices[] = {"0.5x", "1x", "2x", "3x"};
        const float scales[] = {0.5f, 1.f, 2.f, 3.f};
        for (unsigned i = 0; i < 4; ++i) {
            assert(gfx_load_key(&settings, "actor_distance", choices[i]));
            xcde_graphics_publish(&settings);
            uint32_t linear = xcde_live_enemy_radius(radius_bits, 0);
            uint32_t squared = xcde_live_enemy_radius(squared_bits, 2);
            float actual_linear, actual_squared;
            memcpy(&actual_linear, &linear, sizeof linear);
            memcpy(&actual_squared, &squared, sizeof squared);
            assert(actual_linear == radius * scales[i]);
            assert(actual_squared == radius_squared * scales[i] * scales[i]);
            assert(xcde_prop_lod_percent() == 1000);
        }
    }
    {
        // Environment distance: numbers clamp to the range, anything else is the default.
        assert(xcde_environment_distance_parse("100") == 100);
        assert(xcde_environment_distance_parse("530") == 530);
        assert(xcde_environment_distance_parse("1200") == XCDE_DRAW_DISTANCE_MAX_PERCENT);
        assert(xcde_environment_distance_parse("49") == XCDE_DRAW_DISTANCE_MIN_PERCENT);
        assert(xcde_environment_distance_parse("-5") == XCDE_DRAW_DISTANCE_MIN_PERCENT);
        assert(xcde_environment_distance_parse("") == 100);
        assert(xcde_environment_distance_parse("far") == 100);
        assert(xcde_environment_distance_parse("300%") == 100);
    }
    {
        // Prop group cull radius: environment scales it, grass only adds its two meshes' extra reach.
        const float r = 500.f, r2 = r * r;
        xcde_set_prop_lod_percent(100);
        xcde_foliage_set_preset(GRASS_ORIGINAL);
        assert(xcde_live_prop_cull_radius_squared(fbits(r2)) == fbits(r2));
        xcde_foliage_set_preset(GRASS_HIGH);
        float high = bitsf(xcde_live_prop_cull_radius_squared(fbits(r2)));
        float expected = r + 57.f * (1.7f - 1.f);
        assert(fabsf(high - expected * expected) <= expected * expected * 1e-6f);
        assert(high < r2 * 1.7f * 1.7f);  // not the whole group widened by the grass factor
        // a group that only holds the 57-unit grass mesh still reaches its scaled cutoff
        float small = bitsf(xcde_live_prop_cull_radius_squared(fbits(57.f * 57.f)));
        assert(small >= 57.f * 1.7f * 57.f * 1.7f * 0.9999f);
        xcde_set_prop_lod_percent(200);
        float env = bitsf(xcde_live_prop_cull_radius_squared(fbits(r2)));
        assert(fabsf(env - 4.f * r2) <= 4.f * r2 * 1e-6f);
        xcde_foliage_set_preset(GRASS_10X);
        float grass = bitsf(xcde_live_prop_cull_radius_squared(fbits(r2)));
        assert(fabsf(grass - (r + 57.f * 9.f) * (r + 57.f * 9.f)) <= grass * 1e-6f);
        assert(xcde_live_prop_cull_radius_squared(fbits(NAN)) == fbits(NAN));
        assert(xcde_live_prop_cull_radius_squared(fbits(-1.f)) == fbits(-1.f));
        assert(xcde_live_prop_cull_radius_squared(0) == 0);  // the native zero sentinel
        xcde_set_prop_lod_percent(100);
        xcde_foliage_set_preset(GRASS_DEFAULT);
    }
    {
        // Shadow cascade distance scaling and soft-shadow filtering live controls.
        uint8_t cfg[0x1220];
        memset(cfg, 0, sizeof cfg);
        const unsigned ext_off[3] = {0x394, 0x398, 0x39c};
        const unsigned fwd_off[3] = {0x378, 0x37c, 0x380};
        const unsigned zrg_off[3] = {0x36c, 0x370, 0x374};
        const float base_ext[3] = {10.f, 40.f, 120.f};
        const float base_fwd[3] = {-8.f, -32.f, 96.f};
        const float base_zrg[3] = {100.f, 200.f, 400.f};
        for (int k = 0; k < 3; k++) {
            memcpy(cfg + ext_off[k], &base_ext[k], 4);
            memcpy(cfg + fwd_off[k], &base_fwd[k], 4);
            memcpy(cfg + zrg_off[k], &base_zrg[k], 4);
        }
        GraphicsOptions sd = gfx_defaults();
        assert(gfx_load_key(&sd, "shadow_distance", "ultra"));
        assert(gfx_load_key(&sd, "shadow_filter", "pcf"));
        xcde_graphics_publish(&sd);
        assert(xcde_graphics_shadow_filter() == GFX_SHADOW_FILTER_PCF);
        gfx_overlay(cfg, gfx_pack(&sd));
        float c0_ext, c0_fwd, c2_ext, c2_fwd, c2_zrg;
        memcpy(&c0_ext, cfg + 0x394, 4);
        memcpy(&c0_fwd, cfg + 0x378, 4);
        memcpy(&c2_ext, cfg + 0x39c, 4);
        memcpy(&c2_fwd, cfg + 0x380, 4);
        memcpy(&c2_zrg, cfg + 0x374, 4);
        assert(fabsf(c0_ext - 25.f) < 1e-4f);
        assert(fabsf(c0_fwd - (-20.f)) < 1e-4f);
        assert(fabsf(c2_ext - 360.f) < 1e-4f);
        assert(fabsf(c2_fwd - 288.f) < 1e-4f);
        assert(fabsf(c2_zrg - 800.f) < 1e-4f);
        assert(gfx_load_key(&sd, "shadow_filter", "ultra"));
        xcde_graphics_publish(&sd);
        assert(xcde_graphics_shadow_filter() == GFX_SHADOW_FILTER_ULTRA);
        assert(gfx_load_key(&sd, "shadow_filter", "original"));
        xcde_graphics_publish(&sd);
        assert(xcde_graphics_shadow_filter() == GFX_SHADOW_FILTER_ORIGINAL);
    }
    puts("Graphics choices, authored-copy restoration and invalid-address guards: OK");
}
