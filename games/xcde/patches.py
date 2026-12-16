"""XCDE instruction patches (contract: docs/contracts/patch-format.md)."""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools", "lifter"))
from patchfmt import CallPatch, JumpTable, LocalOpPatch, Patch, SyncedOpPatch  # noqa: E402,F401


def _hook_then_original(fn):
    """Call a runtime hook, then the original instruction (which must lift to plain C)."""
    def emit(gen, addr):
        ins = gen.lift(addr)
        if ins.kind != 'op':
            raise ValueError(f'{addr:#x}: hook patch needs a plain instruction, got {ins.kind}')
        return f'{{ extern void {fn}(void); {fn}(); }} {ins.code}'
    return emit


# T157: the game's frame limiter (nnMain+0x12150, f_70005bcfe0) busy-waits for the end of the 33.3 ms frame: a loop
# that reads the system tick through a vtable until enough time passed, no sleep (a dedicated core on the Switch). On
# PC that spin was ~0.3 of a core. Hooks: the loop head (sleep while the frame end is still far, runtime/hle/framepace.c)
# and the function's exit (a frame boundary: learns the frame interval).
PATCHES = {
    0x70005bd068: Patch(0x320003e0, _hook_then_original('xcde_limiter_spin'), 'T157', 'mov w0, #1 - limiter loop head'),
    0x70005bd168: Patch(0x6d4123e9, _hook_then_original('xcde_limiter_done'), 'T157', 'ldp d9, d8, [sp, #0x10] - limiter exit'),
}


# T210 (party mod session): frame-count thresholds at the game's own 30 fps above 30 fps (runtime/hle/party.c
# xcde_frames_gt: "more than n frames at 30 fps" -> the same time at the current frame rate). A field follower restarts
# its "follow while running" move once its movement component (+0x200) counted more than 9 frames of a condition; at
# 60 fps that happened every ~11 frames and the party fell behind walking (2 -> 17.5 m in 200 frames; 30 fps: a steady
# 6.5 m). Both checks of that counter (f_7000443760, f_70004439f0) are `cmp w8, #9`.
def _frames_gt(n):
    def emit(gen, addr):
        return ('{ extern uint32_t xcde_frames_gt(uint32_t n); '
                f'(void)(subs32(c, (uint32_t)c->x[8], xcde_frames_gt({n}))); }}')
    return emit


PATCHES[0x700044394c] = Patch(0x7100251f, _frames_gt(9), 'T210', 'cmp w8, #9 - follower move counter (f_7000443760)')
PATCHES[0x7000443b9c] = Patch(0x7100251f, _frames_gt(9), 'T210', 'cmp w8, #9 - follower move counter (f_70004439f0)')


# T222 (party mod session): save / load list thumbnails. f_700057da00 copies a slot's loaded .tmb picture (320x180 RGB)
# into the buffer it maps (bl memcpy at 0x700057dab4: x0 destination, x1 source, x2 size) - only one of the slot's two
# alternating picture buffers. The hook records which buffer holds the game's own picture (runtime/nvn/vulkan/exec.c
# slot_thumb_fix copies it into the twin): the twin is not always empty - in-game its memory held leftovers, shown
# every other frame as pink / green garbage.
def _thumb_loaded(gen, addr):
    return ('c->x[30] = 0x700057dab8ull; { extern void xcde_thumb_loaded(uint64_t d, uint64_t n); '
            'uint64_t d_ = c->x[0], n_ = c->x[2]; f_70008b6b48(c); xcde_thumb_loaded(d_, n_); }')


PATCHES[0x700057dab4] = Patch(0x940ce425, _thumb_loaded, 'T222', 'bl memcpy - slot thumbnail picture loaded (f_700057da00)')

# T262: Colony 9 affinity chart. The byte-offset switch crosses lifter partitions.
PATCHES[0x7000183f48] = JumpTable(
    '7e1df8e08d60544bbdca1e333c153c97', 0xd61f0140, 0x9d5324, 0x7000183f4c,
    (0x7000183f4c, 0x7000183f94, 0x7000183fb8, 0x7000183fdc, 0x7000183f70), 'T262',
)

# T265: the main perspective camera stores width / height before calculating both projection and culling.
def _scene_aspect(gen, addr):
    return ('{ extern uint32_t xcde_scene_aspect(uint32_t, uint32_t); '
            'ST32(c->x[19] + 0x4c0, xcde_scene_aspect((uint32_t)c->v[4], (uint32_t)c->x[20])); }')


PATCHES[0x70006f7ea0] = Patch(0xbd04c264, _scene_aspect, 'T265', 'store scene projection aspect')


# [XCDE] GitHub #182: targeting reticle screen-bounds clamp. The battle HUD projects the targeted enemy to
# 1280x720 UI coordinates ([sp+0x30], [sp+0x34]) and clamps to [0, screen_w] x [0, screen_h] (or snaps to
# 0 / screen_w when behind the camera). On ultrawide / taller aspect ratios, widen those bounds to match
# the active scene aspect ratio so the reticle stays on the enemy outside the central 16:9 area.
def _reticle_clamp(axis, sp_off, dst_v):
    def emit(gen, addr):
        return (f'{{ extern float xcde_reticle_clamp_{axis}(float, float); '
                f'uint32_t raw_bits_ = LD32(c->sp + {sp_off:#x}ull), lim_bits_ = VS32(8), out_bits_; '
                f'float raw_, lim_, out_; '
                f'memcpy(&raw_, &raw_bits_, 4); memcpy(&lim_, &lim_bits_, 4); '
                f'out_ = xcde_reticle_clamp_{axis}(raw_, lim_); '
                f'memcpy(&out_bits_, &out_, 4); c->v[{dst_v}] = out_bits_; '
                f'ST32(c->sp + {sp_off:#x}ull, out_bits_); }}')
    return emit


def _reticle_edge_x(gen, addr):
    return ('{ extern float xcde_reticle_edge_x(float); '
            'uint32_t edge_bits_ = VS32(0), out_bits_; float edge_, out_; '
            'memcpy(&edge_, &edge_bits_, 4); out_ = xcde_reticle_edge_x(edge_); '
            'memcpy(&out_bits_, &out_, 4); c->v[0] = out_bits_; '
            'ST32(c->sp + 0x30ull, out_bits_); }')


PATCHES[0x70003bf090] = Patch(0xbd0033e0, _reticle_clamp('x', 0x30, 0), 'T274',
                              'str s0, [sp, #0x30] - reticle X clamp (in front of camera)')
PATCHES[0x70003bf0d0] = Patch(0xbd0037e9, _reticle_clamp('y', 0x34, 9), 'T274',
                              'str s9, [sp, #0x34] - reticle Y clamp (in front of camera)')
PATCHES[0x70003bf398] = Patch(0xbd0033e0, _reticle_edge_x, 'T274',
                              'str s0, [sp, #0x30] - reticle X edge snap (behind camera)')
PATCHES[0x70003bf3dc] = Patch(0xbd0037e9, _reticle_clamp('y', 0x34, 9), 'T274',
                              'str s9, [sp, #0x34] - reticle Y clamp (behind camera)')


# [XCDE] GitHub #182: UI pane 2D frustum cull in main_174.c. Every UI pane subclass culls its normalized
# 16:9 bounding box ([+0x184]=max_x, [+0x188]=max_y, [+0x18c]=min_x, [+0x190]=min_y) against [0, 1] x [0, 1],
# hiding world-space UI (targeting reticle, enemy icons) once completely outside the central 16:9 region.
# Shift the loaded bound by +/- 0.5*(wide_factor - 1) so the existing 0.0 / 1.0 comparisons match the widened view.
def _ui_cull_adjust(axis, is_min, vreg):
    def emit(gen, addr):
        ins = gen.lift(addr)
        if ins.kind != 'op':
            raise ValueError(f'{addr:#x}: ui cull patch needs a plain instruction, got {ins.kind}')
        return (ins.code + f' {{ extern float xcde_ui_cull_adjust_{axis}(float, int); '
                f'uint32_t b_ = VS32({vreg}); float v_; memcpy(&v_, &b_, 4); '
                f'v_ = xcde_ui_cull_adjust_{axis}(v_, {is_min}); '
                f'memcpy(&b_, &v_, 4); c->v[{vreg}] = b_; }}')
    return emit


# 19 sites with: ldr s0,[xN,#0x184]; ... ldr s0,[xN,#0x188]; ... ldr s1,[xN,#0x18c]; ... ldr s1,[xN,#0x190]
for _base, _rn in (
    (0x7000756594, 0), (0x700075662c, 1), (0x7000757fec, 0), (0x70007580e4, 1),
    (0x7000758544, 0), (0x70007585ec, 1), (0x700075a7ac, 0), (0x700075a9ac, 1),
    (0x700075ad9c, 0), (0x700075ae3c, 1), (0x700075b7dc, 0), (0x700075b87c, 1),
    (0x700075bf04, 0), (0x700075bfc4, 1), (0x700075cc3c, 0), (0x700075cd0c, 1),
    (0x700075f70c, 0), (0x700075fadc, 1), (0x7000760f7c, 0),
):
    PATCHES[_base + 0x00] = Patch(0xbd418400 | (_rn << 5), _ui_cull_adjust('x', 0, 0), 'T274', 'UI cull max_x')
    PATCHES[_base + 0x0c] = Patch(0xbd418800 | (_rn << 5), _ui_cull_adjust('y', 0, 0), 'T274', 'UI cull max_y')
    PATCHES[_base + 0x18] = Patch(0xbd418c01 | (_rn << 5), _ui_cull_adjust('x', 1, 1), 'T274', 'UI cull min_x')
    PATCHES[_base + 0x28] = Patch(0xbd419001 | (_rn << 5), _ui_cull_adjust('y', 1, 1), 'T274', 'UI cull min_y')

# 3 sites with s8=1.0f: ldr s0,[xA,#0x184]; ... ldr s0,[xB,#0x188]; ... ldr s0,[xA,#0x18c]; ... ldr s0,[xB,#0x190]
for _base, _ra, _rb in (
    (0x7000761040, 0, 0), (0x70007610c8, 26, 24), (0x70007611e8, 0, 0),
):
    PATCHES[_base + 0x00] = Patch(0xbd418400 | (_ra << 5), _ui_cull_adjust('x', 0, 0), 'T274', 'UI cull max_x')
    PATCHES[_base + 0x0c] = Patch(0xbd418800 | (_rb << 5), _ui_cull_adjust('y', 0, 0), 'T274', 'UI cull max_y')
    PATCHES[_base + 0x18] = Patch(0xbd418c00 | (_ra << 5), _ui_cull_adjust('x', 1, 0), 'T274', 'UI cull min_x')
    PATCHES[_base + 0x24] = Patch(0xbd419000 | (_rb << 5), _ui_cull_adjust('y', 1, 0), 'T274', 'UI cull min_y')


# [XCDE] Grass draw distance presets (runtime/hle/foliage_distance.c, foliage_pool.c).
# T-FOLIAGE-DISTANCE: apply the preset's separate MPF visibility and shading
# ranges. Original retains High shading at 1x visibility; Low halves visibility.
# Only bounded authored local ranges change; the broad
# 7000/8000 fallback, terrain/tree/cliff LODs and instance placement stay intact.
def _foliage_fade(gen, addr):
    ins = gen.lift(addr)
    if ins.kind != 'op':
        raise ValueError('foliage fade patch needs a plain instruction')
    return ('{ extern float xcde_foliage_shading_distance(float, float); '
            'float near_, far_; uint32_t bits_; '
            'memcpy(&near_, &c->v[0], 4); memcpy(&far_, &c->v[1], 4); '
            'far_ = xcde_foliage_shading_distance(near_, far_); '
            'memcpy(&bits_, &far_, 4); c->v[1] = bits_; } ' + ins.code)


def _foliage_radius(gen, addr):
    ins = gen.lift(addr)
    if ins.kind != 'op':
        raise ValueError('foliage radius patch needs a plain instruction')
    return (ins.code + ' { extern float xcde_foliage_distance(float, float); '
            'float radius_; uint32_t bits_; memcpy(&radius_, &c->v[8], 4); '
            'radius_ = xcde_foliage_distance(0.f, radius_); '
            'memcpy(&bits_, &radius_, 4); c->v[8] = bits_; }')


PATCHES[0x7000655ab0] = Patch(0xbd0023e0, _foliage_fade, 'T-FOLIAGE-DISTANCE',
                          'str s0, [sp, #0x20] - extend MPF material far fade')
for _site in (0x7000655e80, 0x7000655f8c):
    PATCHES[_site] = Patch(0xbd400908, _foliage_radius, 'T-FOLIAGE-DISTANCE',
                          'ldr s8, [x8, #8] - extend MPF CPU patch-selection radius')

# MPF authored placements do their own admission and fade before building
# the per-mesh instance streams. The broad test adds a node bounding radius to
# the authored distance. Extend the authored portion of that sum.
def _foliage_placement_radius(site, bounds):
    def emit(gen, addr):
        ins = gen.lift(addr)
        if ins.kind != 'op':
            raise ValueError(f'{addr:#x}: foliage placement hook needs a plain instruction')
        reg = 0 if bounds else 1
        return (ins.code + ' { extern uint32_t xcde_foliage_placement_radius(uint32_t, uint32_t, unsigned); '
                f'c->v[{reg}] = xcde_foliage_placement_radius((uint32_t)c->v[{reg}], '
                f'{"(uint32_t)c->v[8]" if bounds else "0"}, {site}); }}')
    return emit


for _site in (0x700065b620, 0x700065b820):
    PATCHES[_site] = LocalOpPatch(0x1e282800, _foliage_placement_radius(0, True), 'T-FOLIAGE-PLACEMENT-DISTANCE',
                          'fadd s0, s0, s8 - extend authored distance in the placement bounds test')
for _site in (0x700065b950, 0x700065bd4c):
    PATCHES[_site] = LocalOpPatch(0xbd400741, _foliage_placement_radius(1, False), 'T-FOLIAGE-PLACEMENT-DISTANCE',
                          'ldr s1, [x26, #4] - extend MPF placement cutoff and fade')

# The type-3 default selector discards that input and loads a fixed 50-unit
# radius for its 5-unit cells. Scale AFTER this replacement as well; otherwise
# increasing the upstream radius leaves this grass edge unchanged. The original
# load still executes and is scaled once, rather than multiplying its caller's
# already-expanded radius again.
PATCHES[0x7000659ca8] = Patch(0xbd4a71a8, _foliage_radius, 'T-FOLIAGE-DISTANCE',
                          'ldr s8, [x13, #0xa70] - extend fixed 50-unit foliage radius')


# Commit a live request once for the whole serial foliage pass. Reuse the
# game's all-groups rebuild and material-upload paths; never clear live pools.
PATCHES[0x700067ea80] = Patch(0xa9bc5ff8, _hook_then_original('xcde_foliage_begin'),
                          'T-FOLIAGE-LIVE', 'stp x24, x23, [sp, #-0x40]! - foliage pass boundary')


def _foliage_live_selection(gen, addr):
    ins = gen.lift(addr)
    if ins.kind != 'op':
        raise ValueError('foliage refresh patch needs a plain instruction')
    return ('{ extern void xcde_foliage_refresh_selection(Cpu *c); '
            'xcde_foliage_refresh_selection(c); } ' + ins.code)


def _foliage_live_materials(gen, addr):
    return ('{ extern void f_70006d8fd0(Cpu *c); '
            'extern _Bool xcde_foliage_refreshing(void); '
            'c->x[30] = 0x700067eae8ull; f_70006d8fd0(c); '
            'if (xcde_foliage_refreshing()) c->x[0] |= 1; }')


PATCHES[0x7000655d30] = Patch(0xd10243ff, _foliage_live_selection, 'T-FOLIAGE-LIVE',
                          'sub sp, sp, #0x90 - refresh cached stationary foliage selection')
PATCHES[0x700067eae4] = Patch(0x9401693b, _foliage_live_materials, 'T-FOLIAGE-LIVE',
                          'bl f_70006d8fd0 - request normal material upload after live change')


# T-FOLIAGE-STREAMING: keep the bitmap, patch pool, placement lists and
# scratch offsets coherent for all presets. The pool keeps its native lifetime.
def _foliage_pool(reg, part, base=False):
    def emit(gen, addr):
        ins = gen.lift(addr)
        if ins.kind != 'op': raise ValueError('foliage layout requires a plain instruction')
        return (ins.code + ' { extern uint32_t xcde_foliage_pool_layout(int part); '
                f'c->x[{reg}] = ' + ('c->x[0] + ' if base else '') +
                f'xcde_foliage_pool_layout({part}); }}')
    return emit
for _site, _word, _reg, _part, _base in (
    (0x700068751c, 0xb81a03a8, 1, 0, False),
    (0x7000687524, 0x91400808, 8, 1, True),
    (0x700068752c, 0x914e8808, 8, 2, True),
    (0x7000687538, 0x72a00748, 8, 3, False),
    (0x7000687544, 0x914e0809, 9, 4, True),
    (0x7000687580, 0x320d0bea, 10, 5, False),
):
    PATCHES[_site] = Patch(_word, _foliage_pool(_reg, _part, _base), 'T-FOLIAGE-STREAMING',
                           'coherent MPF bitmap/pool allocation for all live grass presets')


# The game's fixed map heap cannot hold the extended coverage. Own a bounded
# private guest-address arena and release it at the original MPF destructor boundary.
def _foliage_allocate(gen, addr):
    return ('{ extern uint64_t xcde_foliage_pool_alloc(uint64_t owner); '
            'c->x[30]=0x7000687524ull; c->x[0]=xcde_foliage_pool_alloc(c->x[19]); }')
def _foliage_release(gen, addr):
    return ('{ extern void xcde_foliage_pool_free(uint64_t address); '
            'c->x[30]=0x7000687718ull; xcde_foliage_pool_free(c->x[0]); }')
PATCHES[0x7000687520] = Patch(0x97fdbb78, _foliage_allocate, 'T-FOLIAGE-STREAMING',
                           'allocate MPF scratch/pool outside the fixed map heap')
PATCHES[0x7000687714] = Patch(0x97fdbb2b, _foliage_release, 'T-FOLIAGE-STREAMING',
                           'release MPF private storage on native destruction')


# The shared world instance upload buffer alternates between two banks.
# Dense foliage at the extended presets needs larger banks.
def _world_instance_buffer_size(gen, addr):
    ins = gen.lift(addr)
    if ins.kind != 'op':
        raise ValueError('world instance buffer hook requires a plain load')
    return ins.code + ' c->x[1] = 0x1000000u;'


PATCHES[0x700068b734] = LocalOpPatch(0xb9400101, _world_instance_buffer_size, 'T-FOLIAGE-STREAMING',
                          'load world instance buffer capacity (two 8 MiB banks)')


def _world_instance_buffer_init(gen, addr):
    ins = gen.lift(addr)
    if ins.kind != 'op':
        raise ValueError('world instance buffer init requires its plain prologue')
    return ('{ extern _Bool xcde_world_upload_init(uint64_t owner); '
            'if (c->x[30] == 0x700068b740ull && xcde_world_upload_init(c->x[0])) return; } ' + ins.code)


def _world_instance_buffer_release(gen, addr):
    ins = gen.lift(addr)
    if ins.kind != 'op':
        raise ValueError('world instance buffer release requires its plain prologue')
    return ('{ extern _Bool xcde_world_upload_release(uint64_t owner); '
            'if (xcde_world_upload_release(c->x[0])) return; } ' + ins.code)


PATCHES[0x7000616a90] = Patch(0xf81d0ff5, _world_instance_buffer_init, 'T-FOLIAGE-STREAMING',
                          'allocate the world instance banks in reserved GPU-visible memory')
for _site in (0x7000616a70, 0x7000616a80):
    PATCHES[_site] = Patch(0x91006000, _world_instance_buffer_release, 'T-FOLIAGE-STREAMING',
                           'release the owner of the reserved world instance banks')


def _world_instance_bank_usage(gen, addr):
    ins = gen.lift(addr)
    if ins.kind != 'op':
        raise ValueError('world instance bank trace requires a plain load')
    return (ins.code + ' { extern void xcde_foliage_trace_upload(uint64_t buffer); '
            'xcde_foliage_trace_upload(c->x[0]); }')


PATCHES[0x7000616b10] = LocalOpPatch(0x29412408, _world_instance_bank_usage, 'T-FOLIAGE-STREAMING',
                                 'watch world instance bank usage before cache flush (grass step-down)')


# Native per-draw counts are 16-bit. The upload cursor covers every group,
# so use the full accumulated count or byte size from the layout loop.
def _world_instance_cursor(expression, preserve=False):
    def emit(gen, addr):
        ins = gen.lift(addr)
        if ins.kind != 'op':
            raise ValueError(f'{addr:#x}: instance cursor hook requires a plain instruction')
        return (ins.code + ' ' if preserve else '') + expression
    return emit


for _site, _word, _code, _preserve in (
    # Unsplit 56-byte stream. Save the two full counts before they are reused.
    (0x700065d54c, 0x7900010a, 'c->x[12] = (uint32_t)(c->x[10] + c->x[9]);', True),
    (0x700065d580, 0x1b082928, 'c->x[8] = (uint32_t)(c->x[12] * 56 + c->x[10]);', False),
    # Split 56-byte stream. Its loop leaves the byte total in w17.
    (0x700065da3c, 0x1b092908, 'c->x[8] = (uint32_t)(c->x[17] + c->x[10]);', False),
    # Unsplit 24-byte billboard stream. Preserve both counts before reuse.
    (0x700065e164, 0x7900014c, 'c->x[13] = (uint32_t)(c->x[12] + c->x[11]);', True),
    (0x700065e1a0, 0x1b0a2128, 'c->x[8] = (uint32_t)(c->x[8] + c->x[13] * 24);', False),
    # Both split billboard streams already compute the byte total.
    (0x700065e2cc, 0x1b0a2128, 'c->x[8] = (uint32_t)(c->x[8] + c->x[16]);', False),
    (0x700065e690, 0x1b0a2128, 'c->x[8] = (uint32_t)(c->x[8] + c->x[17]);', False),
    # The other 56-byte writer joins both paths with the byte total in w10.
    (0x700065ecd4, 0x79004eb3, 'c->x[10] = (uint32_t)(c->x[9] - c->x[20]);', True),
    (0x700065edd8, 0x321d0bea, '(void)c;', False),
    (0x700065ede0, 0x1b0a2128, 'c->x[8] = (uint32_t)(c->x[8] + c->x[10]);', False),
):
    PATCHES[_site] = LocalOpPatch(_word, _world_instance_cursor(_code, _preserve), 'T-FOLIAGE-STREAMING',
                                  'advance the instance upload cursor by the full byte count')


# Scale the live uses of FLD_maplist monster thresholds. The second consumer
# stores horizontal values already squared. Keep the native vertical test.
def _enemy_map_radius(reg, site):
    def emit(gen, addr):
        ins = gen.lift(addr)
        if ins.kind != 'op':
            raise ValueError(f'{addr:#x}: monster radius hook requires a plain instruction')
        return (ins.code + ' { extern uint32_t xcde_live_enemy_radius(uint32_t bits, unsigned site); '
                f'c->v[{reg}] = xcde_live_enemy_radius((uint32_t)c->v[{reg}], {site}); }}')
    return emit


for _site, _word, _reg, _field in (
    (0x70000ff670, 0xbd40caa0, 0, 0),
    (0x70000ff028, 0xbd40ce82, 2, 1),
    (0x7000134a84, 0xbd40b800, 0, 2),
    (0x7000134a64, 0xbd40bc01, 1, 3),
):
    PATCHES[_site] = LocalOpPatch(_word, _enemy_map_radius(_reg, _field), 'T-ENEMY-DISTANCE',
                                  'scale the native live monster radius with the separate actor preset')


# [XCDE] Follower footsteps above 30 FPS: keep the normal marker eligibility
# check, then reject repeated follower foot contacts across locomotion
# animation restarts (runtime/hle/party.c xcde_footstep_marker).
def _footstep_marker(gen, addr):
    return ('{ extern _Bool xcde_footstep_marker(Cpu *c, uint64_t action, uint64_t marker); '
            'if (!(c->x[0] & 1) || !xcde_footstep_marker(c, c->x[20], c->x[19])) '
            'goto L_70003f4c5c; }')


PATCHES[0x70003f4c0c] = Patch(0x36000280, _footstep_marker, 'T-FOOTSTEP-TIMING',
                              'tbz w0, #0 - follower foot marker replay guard')


# [XCDE] Menu hold/repeat timers above 30 FPS. f_7000578b50 advanced every pad
# hold/repeat timer by the fixed simulation step at UpdateInfo+4 (1/30 s), once
# per presented frame, so at 120 FPS a short tap repeated and held directions
# scrolled 4x too fast. UpdateInfo+8 already holds the elapsed seconds of the
# frame (+12 is elapsed authored frames). Use it only for these 27 timer loads;
# button edge detection, input polling and layout rendering stay intact.
def _menu_input_elapsed(gen, addr):
    return '{ uint64_t ea = c->x[20] + 8; c->v[1] = LD32(ea); }'


_MENU_HOLD_TIME_LOADS = (
    0x7000578ebc, 0x7000578eec, 0x7000578f18, 0x7000578f44,
    0x7000578f70, 0x7000578f9c, 0x7000578fc8, 0x7000578ff4,
    0x7000579020, 0x700057904c, 0x7000579078, 0x70005790a4,
    0x70005790d0, 0x70005790fc, 0x7000579128, 0x7000579154,
    0x7000579180, 0x70005791ac, 0x70005791d8, 0x7000579204,
    0x7000579230, 0x700057925c, 0x7000579288, 0x70005792b4,
    0x70005792e0, 0x7000579308, 0x70005793b4,
)
for _site in _MENU_HOLD_TIME_LOADS:
    PATCHES[_site] = Patch(0xbd400681, _menu_input_elapsed, 'T-MENU-INPUT',
                           'ldr s1, [x20, #4] -> elapsed seconds at +8 for menu hold timers')

# [XCDE] GitHub #331: Automatic Event Scrolling dialogue countdowns above 30 FPS.
# f_70003b36a0 initializes two 30-Hz frame countdowns from 0x70009d0140 (+0xec = 9
# frames / 0.3 s after voice ends, +0xf0 = 30 frames / 1.0 s after text finishes)
# and f_70003b2450 decrements each by 1 per rendered frame before checking Event
# Scrolling (option 38 == 0, Automatic). Pace both countdowns in real time
# (runtime/hle/party.c xcde_event_scroll_step) while preserving 30 FPS and manual
# A-press skipping.
def _event_scroll_reset(gen, addr):
    ins = gen.lift(addr)
    if ins.kind != 'op':
        raise ValueError(f'{addr:#x}: event scroll reset requires a plain instruction, got {ins.kind}')
    return ('{ extern void xcde_event_scroll_reset(uint64_t owner); '
            'xcde_event_scroll_reset(c->x[20]); } ' + ins.code)


def _event_scroll_step(slot):
    def emit(gen, addr):
        return ('{ extern uint32_t xcde_event_scroll_step(uint64_t owner, int slot, uint32_t remaining); '
                f'c->x[8] = xcde_event_scroll_step(c->x[20], {slot}, (uint32_t)c->x[8]); }}')
    return emit


PATCHES[0x70003b3b5c] = Patch(0xfc0ec280, _event_scroll_reset, 'T-EVENT-SCROLL',
                              'stur d0, [x20, #0xec] - reset event-scroll countdown timers on new dialogue line')
PATCHES[0x70003b2544] = Patch(0x51000508, _event_scroll_step(0), 'T-EVENT-SCROLL',
                              'sub w8, w8, #1 - pace post-text event-scroll countdown (+0xf0) at 30 Hz')
PATCHES[0x70003b256c] = Patch(0x51000508, _event_scroll_step(1), 'T-EVENT-SCROLL',
                              'sub w8, w8, #1 - pace post-voice event-scroll countdown (+0xec) at 30 Hz')

# [XCDE] Graphics options (runtime/hle/graphics.c, graphics_options.h, prop_lod.h).
# T-GRAPHICS-SCALABILITY: f_70006b24e0 has just copied the complete 0x1220
# render configuration. Invalidate any previous per-view overlay backup.
# The final camera-setup boundary applies settings without changing the source.
def _graphics_copy(gen, addr):
    ins = gen.lift(addr)
    if ins.kind != 'op': raise ValueError('graphics copy requires a plain epilogue instruction')
    return ('{ extern void xcde_graphics_copy(uint64_t destination); '
            'xcde_graphics_copy(c->x[19]); } ' + ins.code)
PATCHES[0x70006b24f8] = Patch(0xa9417bfd, _graphics_copy, 'T-GRAPHICS-SCALABILITY',
                          'ldp x29,x30,[sp,#0x10] - apply live render-config overrides after copy')

# Camera-mode setup can restore bloom/AO/blur from the authored singleton AFTER
# the copy. Apply the request at the final per-view setup boundary as well.
def _graphics_finish(gen, addr):
    return _graphics_copy(gen, addr).replace('xcde_graphics_copy', 'xcde_graphics_finish')
PATCHES[0x70006b2918] = Patch(0xa9437bfd, _graphics_finish, 'T-GRAPHICS-SCALABILITY',
                          'ldp x29,x30,[sp,#0x30] - apply overrides after camera-mode setup')


# T-SHADOW-MAPS: size both native pool-layout calculations and all three
# cascade defaults. The independent 256px target remains authored.
def _shadow_pool_dimension(reg):
    def emit(gen, addr):
        return ('{ extern uint32_t xcde_shadow_map_size(void); '
                f'c->x[{reg}] = xcde_shadow_map_size(); }}')
    return emit
for _site,_word,_reg in ((0x70006a2234,0x321603e2,2),(0x70006a2238,0x321603e3,3)):
    PATCHES[_site]=Patch(_word,_shadow_pool_dimension(_reg),'T-SHADOW-MAPS','native cascade pool dimensions')
def _shadow_default(reg):
    def emit(gen,addr):
        ins=gen.lift(addr)
        if ins.kind!='op':raise ValueError('shadow defaults require a plain load')
        return (ins.code+' { extern uint32_t xcde_shadow_map_size(void); '
                f'c->v[{reg}]=(c->v[{reg}] & ~((__uint128_t)0xffffffffu<<32)) | ((__uint128_t)xcde_shadow_map_size()<<32); }}')
    return emit
for _site,_word,_reg in ((0x7000696a60,0xfd440100,0),(0x7000696a80,0xfd440901,1),(0x7000696aa0,0xfd440d01,1)):
    PATCHES[_site]=Patch(_word,_shadow_default(_reg),'T-SHADOW-MAPS','native cascade resolution default; preserve near/far floats')

# T-PROP-LOD: decoded prop buffer and its size from the selected 64-byte map
# stream record are available before the native prop constructor consumes it.
def _prop_lod_prepare(gen,addr):
    ins=gen.lift(addr)
    if ins.kind!='op':raise ValueError('prop LOD hook requires a plain load')
    return ('{ extern void xcde_prop_lod(uint64_t data,uint32_t size); '
            'xcde_prop_lod(c->x[22],LD32(c->x[8]+0x38)); } '+ins.code)
PATCHES[0x700067b77c]=Patch(0xb9403908,_prop_lod_prepare,'T-PROP-LOD','ldr w8,[x8,#0x38] - guarded prop stream preparation')


def _live_prop_lod(owner, entry, output, remaining):
    def emit(gen, addr):
        ins = gen.lift(addr)
        if ins.kind != 'op':
            raise ValueError(f'{addr:#x}: prop LOD hook needs a plain load')
        return (ins.code + ' { extern uint32_t xcde_live_prop_lod(uint64_t, uint64_t, uint32_t, uint32_t); '
                f'c->v[{output}] = xcde_live_prop_lod(c->x[{owner}], c->x[{entry}] - 4, '
                f'{remaining}, (uint32_t)c->v[{output}]); }}')
    return emit


def _live_prop_group_cull(gen, addr):
    ins = gen.lift(addr)
    if ins.kind != 'op':
        raise ValueError(f'{addr:#x}: prop group cull hook needs a plain load')
    return (ins.code + ' { extern uint32_t xcde_live_prop_cull_radius_squared(uint32_t); '
            'c->v[1] = xcde_live_prop_cull_radius_squared((uint32_t)c->v[1]); }')


PATCHES[0x70006d4ab4] = LocalOpPatch(0xbd401021, _live_prop_group_cull,
                             'T-PROP-LOD-LIVE', 'load squared prop group cull radius')
PATCHES[0x70006d4c74] = LocalOpPatch(0xbc5fc308, _live_prop_lod(20, 24, 8, '(uint32_t)(c->x[10] - c->x[23])'),
                             'T-PROP-LOD-LIVE', 'load prop selection threshold')
PATCHES[0x70006d5dc8] = LocalOpPatch(0xbc5fc260, _live_prop_lod(21, 19, 0, '(uint32_t)c->x[24]'),
                             'T-PROP-LOD-LIVE', 'load grouped prop threshold')
PATCHES[0x70006d6f58] = LocalOpPatch(0xbc5fc161, _live_prop_lod(20, 11, 1, '(uint32_t)(c->x[10] - c->x[12])'),
                             'T-PROP-LOD-LIVE', 'load alternate prop selection threshold')

# Undo the prior frame's overlay even when the working configuration is reused.
def _graphics_begin(gen, addr):
    ins=gen.lift(addr)
    if ins.kind!='op': raise ValueError('graphics begin requires a plain prologue')
    return ('{ extern void xcde_graphics_begin(uint64_t destination); '
            'xcde_graphics_begin(c->x[0]); } '+ins.code)
PATCHES[0x70006b2720] = Patch(0xa9bc5ff8, _graphics_begin, 'T-GRAPHICS-SCALABILITY',
                           'restore previous overrides before native per-view camera setup')


# Reused/freed native configuration objects must not retain a prior view backup.
def _graphics_construct(gen, addr):
    ins=gen.lift(addr)
    if ins.kind!='op': raise ValueError('graphics constructor requires a plain prologue')
    return ('{ extern void xcde_graphics_forget(uint64_t destination); '
            'xcde_graphics_forget(c->x[0]); } '+ins.code)
def _graphics_destroy(gen, addr):
    return '{ extern void xcde_graphics_forget(uint64_t destination); xcde_graphics_forget(c->x[0]); } return;'
PATCHES[0x70006b1b00] = Patch(0xf81e0ff3, _graphics_construct, 'T-GRAPHICS-SCALABILITY',
                           'forget prior overlays on native configuration construction')
PATCHES[0x70006b24d0] = Patch(0xd65f03c0, _graphics_destroy, 'T-GRAPHICS-SCALABILITY',
                           'forget prior overlays on native configuration destruction')


# T270 (GitHub #100): the game's max-horizontal-velocity rate. f_70004463b0 multiplies the rate it selected from the
# character state (s8: 1.0 normally, 0.5 or a movement value in other states) by the movement speed at +0x11c and
# stores the product. The XCDE 2.0.0 community cheat for this build (BID 7E1DF8E08D60544B, GBAtemp) replaces this
# multiply with a fixed 2.0 for "Speed mod x2"; scaling the product instead keeps the game's own state-dependent rate
# and lets the game move itself (collisions and ground handling keep working). The function also runs for followers and
# NPCs: the runtime scales only when the character controller (x20) is the field leader's controller or has the
# player-controller class (used after story switches), which it tracks each frame (runtime/hle/party.c). Jumping is not
# scaled (horizontal rate only).
def _run_speed(gen, addr):
    return ('{ extern uint32_t xcde_run_speed_mul(uint32_t, uint32_t, uint64_t); '
            'c->v[0] = xcde_run_speed_mul((uint32_t)c->v[8], (uint32_t)c->v[0], c->x[20]); }')


PATCHES[0x7000446520] = Patch(0x1e200900, _run_speed, 'T270',
                              'fmul s0, s8, s0 - scale max horizontal velocity rate (leader only)')


# ---------------------------------------------------------------------------------------------------------------------
# [XCDE] Optional cheats and mods ported from Monado II (github.com/brendonbusker/Monado-II, MIT). Same DE 2.0.0 main,
# so its checked hook sites and words apply unchanged; every Patch still verifies the original instruction word.
def _plain(gen, addr):
    ins = gen.lift(addr)
    if ins.kind != 'op':
        raise ValueError(f'{addr:#x}: hook requires a plain instruction')
    return ins.code


def _native_call(gen, addr, target):
    ins = gen.lift(addr)
    if ins.kind != 'bl' or ins.target != target:
        raise ValueError(f'{addr:#x}: hook requires its checked native call to {target:#x}')
    return (f'extern void f_{target:x}(Cpu *c); '
            f'c->x[30] = 0x{addr + 4:x}ull; f_{target:x}(c); ')


def _foliage_sphere_test(gen, addr):
    native = _native_call(gen, addr, 0x70006f5460)
    return ('{ extern _Bool xcde_foliage_sphere_visible(uint64_t planes, uint64_t position, uint32_t radius); '
            '\n#ifdef MONADO_FAST_FP\n'
            f'c->x[30] = 0x{addr + 4:x}ull; '
            'c->x[0] = xcde_foliage_sphere_visible(c->x[0], c->x[1], (uint32_t)c->v[0]);\n'
            '#else\n' + native + '\n#endif\n}')


for _site, _word in (
    (0x700065b478, 0x940267fa),
    (0x700065b6dc, 0x94026761),
    (0x700065b8dc, 0x940266e1),
    (0x700065ba58, 0x94026682),
    (0x700065be14, 0x94026593),
):
    PATCHES[_site] = CallPatch(_word, _foliage_sphere_test, 'T-FOLIAGE-CPU',
                           'run the native five-plane foliage sphere comparison in host code')


def _foliage_static_rotation(target, component):
    def emit(gen, addr):
        native = _native_call(gen, addr, target)
        return ('{ \n#if defined(MONADO_FAST_FP) && defined(__x86_64__)\n'
                f'extern void f_{target:x}(Cpu *c); '
                'extern void xcde_foliage_static_rotation(Cpu *, void (*)(Cpu *), unsigned); '
                f'c->x[30] = 0x{addr + 4:x}ull; '
                f'xcde_foliage_static_rotation(c, f_{target:x}, {component});\n'
                '#else\n' + native + '\n#endif\n}')
    return emit


for _site, _word, _target, _component in (
    (0x700065ef04, 0x94095f55, 0x70008b6c58, 0),
    (0x700065ef0c, 0x94095f57, 0x70008b6c68, 1),
    (0x700065f144, 0x94095ec5, 0x70008b6c58, 0),
    (0x700065f150, 0x94095ec6, 0x70008b6c68, 1),
    (0x700065f3bc, 0x94095e27, 0x70008b6c58, 2),
    (0x700065f3c4, 0x94095e29, 0x70008b6c68, 3),
    (0x700065f7e0, 0x94095d1e, 0x70008b6c58, 2),
    (0x700065f7ec, 0x94095d1f, 0x70008b6c68, 3),
    (0x700065fa88, 0x94095c74, 0x70008b6c58, 2),
    (0x700065fa94, 0x94095c75, 0x70008b6c68, 3),
    (0x700065fd04, 0x94095bd5, 0x70008b6c58, 2),
    (0x700065fd0c, 0x94095bd7, 0x70008b6c68, 3),
    (0x700065ff60, 0x94095b3e, 0x70008b6c58, 2),
    (0x700065ff6c, 0x94095b3f, 0x70008b6c68, 3),
    (0x70006601dc, 0x94095a9f, 0x70008b6c58, 2),
    (0x70006601e4, 0x94095aa1, 0x70008b6c68, 3),
    (0x7000660614, 0x94095991, 0x70008b6c58, 2),
    (0x7000660620, 0x94095992, 0x70008b6c68, 3),
    (0x70006608e0, 0x940958de, 0x70008b6c58, 2),
    (0x70006608ec, 0x940958df, 0x70008b6c68, 3),
):
    PATCHES[_site] = CallPatch(_word, _foliage_static_rotation(_target, _component),
                               'T-FOLIAGE-CPU', 'reuse the guest-computed static rotation component')


def _prefix(helper, returns=False):
    """Call helper(c) before the original plain instruction; returns=True: a true result returns from the function."""
    def emit(gen, addr):
        original = _plain(gen, addr)
        if returns:
            return f'{{ extern _Bool {helper}(Cpu *c); if ({helper}(c)) return; }} ' + original
        return f'{{ extern void {helper}(Cpu *c); {helper}(c); }} ' + original
    return emit


# T-SPEECH-FPS: xcde_speech_interpolate_node is now invoked directly inside
# xcde_ui_layout_eval (PATCHES[0x7000754b30]) before parent composition.


def _after(helper):
    def emit(gen, addr):
        return _plain(gen, addr) + f' {{ extern void {helper}(Cpu *c); {helper}(c); }}'
    return emit


# LINUX-072 (runtime/hle/cheats_rewards.c): scale new EXP / AP / SP awards once at the award calls, retaining native
# eligibility, level-ups, skill bonuses and caps. Expert Mode's bonus-EXP transfer is deliberately not patched.
def _cheats_reward_award(gen, addr):
    original = _native_call(gen, addr, 0x70000ba860)
    return ('{ extern _Bool xcde_cheats_rewards_call(Cpu *c); '
            f'c->x[30] = 0x{addr + 4:x}ull; '
            'if (!xcde_cheats_rewards_call(c)) { ' + original + '} }')


CHEATS_REWARD_CALLS = {
    0x70000b5d90: 0x940012b4, 0x70000b5dc0: 0x940012a8, 0x70000b5df0: 0x9400129c, 0x70000b5e20: 0x94001290,
    0x70000b5e50: 0x94001284, 0x70000b5e80: 0x94001278, 0x70000b5eb0: 0x9400126c, 0x70000b5edc: 0x94001261,
    0x70000bb60c: 0x97fffc95, 0x70000bbe20: 0x97fffa90, 0x70000bc09c: 0x97fff9f1,
}
for _site, _word in CHEATS_REWARD_CALLS.items():
    assert _site not in PATCHES, f'Conflicting cheat patch at {_site:#x}'
    PATCHES[_site] = Patch(_word, _cheats_reward_award, 'LINUX-072',
                           'new EXP/AP/SP award; original call when off/1x, owned scaled record otherwise')
PATCHES[0x70000bc830] = Patch(0xf81e0ff3, _prefix('xcde_cheats_gold'), 'LINUX-072',
                              'positive gold-gain amount only; retain original add/cap behavior and prologue')

# GitHub #348: re-evaluate only the two material thresholds, not the chest tier,
# RNG call, native overrides or the conditional second-slot control flow.
for _site, _word in ((0x70000c87f0, 0x6b2002ff), (0x70000c88e8, 0x6b2002df)):
    PATCHES[_site] = SyncedOpPatch(_word, 'xcde_cheats_quest_material_roll', 'GH-348',
                                   'optional active-quest enemy material rate; keep native roll and loot path')

# GitHub #368: optional automatic collection of enemy drops (f_70003fafa0 -> f_70004b4000)
# and independent suppression of the blocking enemy-chest loot popup (f_70000ebeb0).
AUTO_LOOT_SPAWN_CONTEXT = {
    0x70003fb168: 0x97f332e6,  # bl 0x70000c7d00: native chest rank roll
    0x70003fb178: 0xb90003e0,  # str w0, [sp]: chest rank in spawn params
    0x70003fb1a0: 0x79004bf6,  # strh w22, [sp, #0x24]: enemy ID in spawn params
    0x70003fb1a8: 0x910003e1,  # mov x1, sp: spawn params pointer
    0x70003fb1b0: 0xaa1303e0,  # mov x0, x19: return value of spawn_tbox is ignored
}


def _cheats_auto_loot_spawn(gen, addr):
    for site, expected in AUTO_LOOT_SPAWN_CONTEXT.items():
        if gen.word(site) != expected:
            raise ValueError(f'{site:#x}: GH-368 native enemy chest spawn context changed')
    original = _native_call(gen, addr, 0x70004b4000)
    return ('{ extern _Bool xcde_cheats_auto_loot_spawn(Cpu *c); '
            f'c->x[30] = 0x{addr + 4:x}ull; '
            'if (!xcde_cheats_auto_loot_spawn(c)) { ' + original + '} }')


PATCHES[0x70003fb1ac] = Patch(0x9402e395, _cheats_auto_loot_spawn, 'GH-368',
                              'bl f_70004b4000 - optional auto-loot on defeated enemy chest spawn')
PATCHES[0x70000ebeb0] = Patch(0xa9ba6ffc, _prefix('xcde_cheats_suppress_loot_popup', returns=True), 'GH-368',
                              'stp x28, x27, [sp, #-0x60]! - optional silent enemy chest loot collection')

# GitHub #379: optional overflow inventory stash for crystals, gems, and equipment when
# XCDE's fixed 500-slot (450 for gems) native Bag arrays are full. Native saves stay unchanged.
PATCHES[0x70000bf350] = Patch(0xd10203ff, _prefix('xcde_overflow_stash_add_item', returns=True), 'GH-379',
                              'sub sp, sp, #0x80 - stash overflow equipment/crystals/gems in f_70000bf350')
PATCHES[0x70000bf790] = Patch(0xd10143ff, _prefix('xcde_overflow_stash_add_crystal', returns=True), 'GH-379',
                              'sub sp, sp, #0x50 - stash overflow crystals in f_70000bf790')
PATCHES[0x70000c0830] = Patch(0xd10143ff, _prefix('xcde_overflow_stash_add_gem', returns=True), 'GH-379',
                              'sub sp, sp, #0x50 - stash overflow gems in f_70000c0830')
PATCHES[0x70000c1ef0] = Patch(0xf81c0ff7, _prefix('xcde_overflow_stash_add_cylinder', returns=True), 'GH-379',
                              'str x23, [sp, #-0x40]! - stash overflow crafted cylinders in f_70000c1ef0')
PATCHES[0x70000c20b0] = Patch(0xf81e0ff3, _prefix('xcde_overflow_stash_add_crafted_gem', returns=True), 'GH-428',
                              'str x19, [sp, #-0x20]! - stash overflow crafted gems in f_70000c20b0')
PATCHES[0x7000173c30] = Patch(0xd10143ff, _prefix('xcde_overflow_stash_is_category_full', returns=True), 'GH-428',
                              'sub sp, sp, #0x50 - allow enemy chest loot UI pickup into overflow stash')
PATCHES[0x70000be184] = Patch(0xa9447bfd, _prefix('xcde_overflow_stash_on_consume_handle_done'), 'GH-428',
                              'ldp x29, x30, [sp, #0x40] - refill freed slot before inventory/shop UI rebuilds')

# GH-303: party-pair affinity delta (w3), after the game validates both character IDs and the pair.
# Replace mov w24, w3; the native add, 0..5000 clamp, save update and skill-link events all remain.
CHEATS_PARTY_AFFINITY_CONTEXT = {
    0x70000b63fc: 0x0b180109,  # add w9, w8, w24: current points + delta
    0x70000b6400: 0x5282710a,  # mov w10, #5000: native cap
}


def _cheats_party_affinity(gen, addr):
    for site, expected in CHEATS_PARTY_AFFINITY_CONTEXT.items():
        if gen.word(site) != expected:
            raise ValueError(f'{site:#x}: native party affinity add/cap changed')
    return ('{ extern uint32_t xcde_cheats_party_affinity(uint32_t); '
            'c->x[24] = xcde_cheats_party_affinity((uint32_t)c->x[3]); }')


PATCHES[0x70000b63cc] = LocalOpPatch(0x2a0303f8, _cheats_party_affinity, 'GH-303',
                                     'scale only positive party affinity gains before the native add')


# GH-392 (runtime/hle/cheats_options.c): more opt-in reward cheats. Every hook scales a positive gain (or rewrites a
# value) where the game computes it and leaves the native caps, saves, events and notices in place. The helpers are
# value-only, so the patched functions keep their register locals.
def _checked(context, req):
    def check(gen):
        for site, expected in context.items():
            if gen.word(site) != expected:
                raise ValueError(f'{site:#x}: {req} native context changed')
    return check


# Affinity coins (main story only). f_70000ba860 (the EXP/AP/SP award) grants one coin per level a character gains
# above its highest level so far: w8 = new levels, w9 = coins at +0x28, then the native 999 clamp and the notice value
# (new - old). f_70000b9680 (the script's "add coins to every character") keeps its amount in w19 for the add, the 999
# clamp and the notice.
CHEATS_AFFINITY_COIN_CONTEXT = {
    0x70000baac4: 0x6b090108,  # subs w8, w8, w9: levels above the highest so far
    0x70000baac8: 0x5400012d,  # b.le: no new levels, no coins
    0x70000baacc: 0xb9402ac9,  # ldr w9, [x22, #0x28]: current coins
    0x70000baad4: 0x710f9d1f,  # cmp w8, #999
    0x70000baae0: 0xb9002ac8,  # str w8, [x22, #0x28]
    0x70000b96f0: 0xb9402808,  # ldr w8, [x0, #0x28]: current coins (script add)
    0x70000b96f4: 0x0b130108,  # add w8, w8, w19
    0x70000b96f8: 0x710f9d1f,  # cmp w8, #999
}
_affinity_coin_context = _checked(CHEATS_AFFINITY_COIN_CONTEXT, 'GH-392 affinity coin')


def _cheats_affinity_coin_levelup(gen, addr):
    _affinity_coin_context(gen)
    return ('{ extern uint32_t xcde_cheats_affinity_coins(uint32_t); '
            'c->x[8] = (uint32_t)((uint32_t)c->x[9] + xcde_cheats_affinity_coins((uint32_t)c->x[8])); }')


def _cheats_affinity_coin_script(gen, addr):
    _affinity_coin_context(gen)
    return ('{ extern uint32_t xcde_cheats_affinity_coins(uint32_t); '
            'c->x[19] = xcde_cheats_affinity_coins((uint32_t)c->x[1]); }')


PATCHES[0x70000baad0] = LocalOpPatch(0x0b080128, _cheats_affinity_coin_levelup, 'GH-392',
                                     'add w8, w9, w8 - scale the level-up affinity coins before the native 999 clamp')
PATCHES[0x70000b96a4] = LocalOpPatch(0x2a0103f3, _cheats_affinity_coin_script, 'GH-392',
                                     'mov w19, w1 - scale scripted affinity coin gains (all characters)')

# Future Connected Arts Coins: f_70000bc900(root, amount, notify) only runs with the Future Connected bit set. It adds
# w19 to save+0x6c4 with the native 99 clamp (losses take the other branch) and posts MsgAddArtsCoin with w19.
CHEATS_ARTS_COIN_CONTEXT = {
    0x70000bc930: 0x36180408,  # tbz w8, #3: Future Connected only
    0x70000bc940: 0x7100067f,  # cmp w19, #1: gains only
    0x70000bc94c: 0x0b130108,  # add w8, w8, w19
    0x70000bc950: 0x71018d1f,  # cmp w8, #99
}


def _cheats_arts_coin(gen, addr):
    _checked(CHEATS_ARTS_COIN_CONTEXT, 'GH-392 arts coin')(gen)
    return ('{ extern uint32_t xcde_cheats_arts_coins(uint32_t); '
            'c->x[19] = xcde_cheats_arts_coins((uint32_t)c->x[1]); }')


PATCHES[0x70000bc924] = LocalOpPatch(0x2a0103f3, _cheats_arts_coin, 'GH-392',
                                     'mov w19, w1 - scale Future Connected Arts Coin gains before the native 99 clamp')

# Collection points (the blue orbs, Litemlist/valpoplist objects): f_700011cc20 compares the 3D squared distance to
# the player with 2.3^2 (rodata 0x70009d3abc) before f_700011cde0 adds the picked item with f_70000afaf0(root, item,
# count 1, notify...). The native add clamps the stack at 99.
CHEATS_COLLECT_CONTEXT = {
    0x700011cdc8: 0x2e20d400,  # faddp: squared distance
    0x700011cdcc: 0x1e212000,  # fcmp s0, s1
    0x700011cdd0: 0x1a9f87e0,  # cset w0, ls: in range
    0x700011cdf8: 0x79410a61,  # ldrh w1, [x19, #0x84]: picked item
    0x700011ce10: 0x97fe4b38,  # bl f_70000afaf0: native add item by id
}
_collect_context = _checked(CHEATS_COLLECT_CONTEXT, 'GH-392 collection point')


def _cheats_collect_range(gen, addr):
    _collect_context(gen)
    return (_plain(gen, addr) + ' { extern uint32_t xcde_cheats_collect_radius_sq(uint32_t); '
            'c->v[1] = xcde_cheats_collect_radius_sq((uint32_t)c->v[1]); }')


def _cheats_collect_count(gen, addr):
    _collect_context(gen)
    return '{ extern uint32_t xcde_cheats_collectibles(void); c->x[2] = xcde_cheats_collectibles(); }'


PATCHES[0x700011cdc4] = LocalOpPatch(0xbd4abd01, _cheats_collect_range, 'GH-392',
                                     'ldr s1, [x8, #0xabc] - optional collection point pickup radius')
PATCHES[0x700011ce00] = LocalOpPatch(0x320003e2, _cheats_collect_count, 'GH-392',
                                     'mov w2, #1 - optional items per collection point pickup')

# Enemy chest materials: f_70000c8750 puts up to two rolled materials (type 11) straight into the bag. Both slot
# paths end in strh w8, [x0] with w8 = old count + 1 (new stack: 1; a stack reaching 99 stores 99 and skips the
# first one). Scaling the + 1 there keeps the GH-348 quest roll hooks, the RNG and the native 99 clamp.
CHEATS_MATERIAL_CONTEXT = {
    0x70000c8828: 0x52800161,  # mov w1, #11: material bag table
    0x70000c8850: 0x11000508,  # add w8, w8, #1
    0x70000c8920: 0x52800161,  # mov w1, #11
    0x70000c8948: 0x11000508,  # add w8, w8, #1
}


def _cheats_material(gen, addr):
    _checked(CHEATS_MATERIAL_CONTEXT, 'GH-392 enemy material')(gen)
    return ('{ extern uint32_t xcde_cheats_material_count(uint32_t); '
            'c->x[8] = xcde_cheats_material_count((uint32_t)c->x[8]); '
            'ST16(c->x[0], (uint32_t)c->x[8]); }')


for _site in (0x70000c88a0, 0x70000c8980):
    PATCHES[_site] = LocalOpPatch(0x79000008, _cheats_material, 'GH-392',
                                  'strh w8, [x0] - optional enemy chest material count')

# Enemy chest tier: f_70000c7d00 rolls 0 (no chest), 1 bronze, 2 silver or 3 gold for a defeated enemy. The optional
# forced tier only replaces a rolled chest; enemies that drop nothing still drop nothing.
CHEATS_CHEST_TIER_CONTEXT = {
    0x70003fb16c: 0x34000220,  # cbz w0: no chest
    0x70003fb178: 0xb90003e0,  # str w0, [sp]: chest rank in the spawn params
}


def _cheats_chest_tier(gen, addr):
    _checked(CHEATS_CHEST_TIER_CONTEXT, 'GH-392 chest tier')(gen)
    return ('{ extern uint32_t xcde_cheats_chest_tier(uint32_t); '
            + _native_call(gen, addr, 0x70000c7d00) +
            'c->x[0] = xcde_cheats_chest_tier((uint32_t)c->x[0]); }')


PATCHES[0x70003fb168] = CallPatch(0x97f332e6, _cheats_chest_tier, 'GH-392',
                                  'bl f_70000c7d00 - optional forced silver/gold enemy chest')

# GH-223 (runtime/hle/cheats_options.c): the rest of the #392/#223 cheat request that GH-392 did not cover.
# Valuables are item type 12 (ITM_valuablelist, 240 rows). They are granted through the generic add-item-by-id
# f_70000afaf0, whose stackable branch (types 10..13: collectibles, materials, valuables, arts books) is reached
# at 0x70000afc9c with the looked-up type in w25 and the requested count in w23; the guest caps the stack at 99
# right after. Scaling the count there by type keeps the GH-392 hooks (collection points, enemy-chest materials)
# single-applied and leaves arts books native.
CHEATS_VALUABLE_CONTEXT = {
    0x70000afc48: 0x540002a0,  # b.eq stackable branch (type mask 0x208 miss)
    0x70000afcb0: 0x97ffa9f4,  # bl f_700009a480: find bag slot by type+id
    0x70000afcb4: 0xb40004e0,  # cbz x0: no slot
}


def _cheats_valuables(gen, addr):
    _checked(CHEATS_VALUABLE_CONTEXT, 'GH-223 valuable')(gen)
    return (_plain(gen, addr) + ' { extern uint32_t xcde_cheats_valuables_count(uint32_t, uint32_t); '
            'c->x[23] = xcde_cheats_valuables_count((uint32_t)c->x[25], (uint32_t)c->x[23]); }')


PATCHES[0x70000afc9c] = LocalOpPatch(0xaa1a03e0, _cheats_valuables, 'GH-223',
                                     'mov x0, x26 - optional valuables (item type 12) count in the generic add item')

# Time Attack (trial) Noponstones: the result sequence (f_70003df6e0) computes this run's award in w21 from the
# trial_reward RankNNC columns (through f_70001a05a0, plus a rank-3/4 bonus on a dice roll), then adds it to the
# stored balance through f_70001a0f00/f_70001a0f30 with the native 999999999 cap. The three paths merge at
# 0x70003df4f8, right before that add, so scaling w21 there applies the multiplier exactly once (the result
# screen, the balance and the stage-record compare all see the scaled award).
CHEATS_NOPONSTONE_CONTEXT = {
    0x70003df4ec: 0x0b150015,  # add w21, w0, w21: bonus NC included
    0x70003df4f4: 0x2a1603f7,  # mov w23, w22: no-bonus path flag
    0x70003df4fc: 0x97f70681,  # bl f_70001a0f00: get noponja_num (stone balance)
}


def _cheats_noponstones(gen, addr):
    _checked(CHEATS_NOPONSTONE_CONTEXT, 'GH-223 noponstone')(gen)
    return (_plain(gen, addr) + ' { extern uint32_t xcde_cheats_noponstones(uint32_t); '
            'c->x[21] = xcde_cheats_noponstones((uint32_t)c->x[21]); }')


PATCHES[0x70003df4f8] = LocalOpPatch(0x910003e0, _cheats_noponstones, 'GH-223',
                                     'mov x0, sp - optional Time Attack Noponstone award before the balance add')

# GH-401 (runtime/hle/cheats_options.c): a mined crystal deposit (GimmickMapMineUpdater entry) is restored by its
# per-entry update f_7000122a40, which counts the float timer at entry+0x50 down by dt and re-shows the deposit
# (and refreshes the examine prompt) at zero; on a mine the timer is set to 1.0s. Replacing the subtract with
# the helper expires any positive remainder at once when the cheat is on, so deposits can be mined again with
# no cooldown; the mining action itself and the depleted/reset_time path are unchanged.
CHEATS_MINE_CONTEXT = {
    0x7000122a44: 0xbd400900,  # ldr s0, [x8, #8]: frame dt
    0x7000122a48: 0xbd405001,  # ldr s1, [x0, #0x50]: cooldown timer
    0x7000122a50: 0x1e202008,  # fcmp s0, #0.0
    0x7000122a54: 0xbd005000,  # str s0, [x0, #0x50]
}


def _cheats_mine_timer(gen, addr):
    _checked(CHEATS_MINE_CONTEXT, 'GH-401 crystal deposit cooldown')(gen)
    return ('{ extern uint32_t xcde_cheats_mine_timer(uint32_t, uint32_t); '
            'c->v[0] = xcde_cheats_mine_timer((uint32_t)c->v[1], (uint32_t)c->v[0]); }')


PATCHES[0x7000122a4c] = LocalOpPatch(0x1e203820, _cheats_mine_timer, 'GH-401',
                                     'fsub s0, s1, s0 - optional crystal deposit cooldown expiry')

# GH-402 (runtime/hle/party.c): the climb speed values the state stores and passes to f_700045e140 only size
# its velocity-approach headroom and animation vector -- scaling them pushes the character into the vine
# without speeding the climb. The velocity the dispatcher sweep integrates instead comes from the helper's
# final velocity magnitude s2 at the convergence 0x700045efc8 (2 * clamped input factor; 2.0 while
# climbing): the fmul at 0x700045eff0 applies it to the unit direction and the result is stored to the
# slot-2 component velocity (+0x130). Scaling s2 when the caller is the climb state update (identified in
# the helper by the saved return address) speeds the climb proportionally, both directions. The horizontal
# run-speed multiply in f_70004463b0 never applies to climbing.
CHEATS_CLIMB_VEL_CONTEXT = {
    0x700045efc4: 0x1e292922,  # fadd s2, s9, s9: velocity magnitude = 2 * factor (fallthrough path)
    0x700045efcc: 0x4eb21e43,  # mov v3.16b, v18.16b: unit direction
    0x700045efd0: 0xb9400a89,  # ldr w9, [x20, #8]
}


def _cheats_climb_vel(gen, addr):
    _checked(CHEATS_CLIMB_VEL_CONTEXT, 'GH-402 climb velocity')(gen)
    return ('{ extern void xcde_climb_scale_vel(Cpu *c); '
            'c->x[22] = (uint64_t)((uint32_t)(((sa32 *)&c->v[18])[2])); xcde_climb_scale_vel(c); }')


PATCHES[0x700045efc8] = LocalOpPatch(0x0e143e56, _cheats_climb_vel, 'GH-402',
                                     'mov w22, v18.s[2] - optional climbing velocity magnitude scale')

# LINUX-072 (runtime/hle/cheats_combat.c): scale positive native event-9 HP loss once, after the native source/target
# lookup. Normal and linked damage dispatch keep their own immunity / presentation.
for _site, (_word, _helper) in {0x700049eabc: (0xb0003788, 'cheats_combat_hit'),
                                0x700049d148: (0xf9400fe8, 'cheats_combat_linked_hit')}.items():
    assert _site not in PATCHES, f'Conflicting cheat patch at {_site:#x}'
    PATCHES[_site] = Patch(_word, _after(_helper), 'LINUX-072',
                           'optional party damage magnitude; native event dispatch and HP consumer remain')

# LINUX-072: no fall damage jumps to the function's own no-damage path. Its saved arguments and false-return epilogue
# are checked too, so a different native layout fails generation.
CHEATS_FALL_CONTEXT = {
    0x700044678c: 0x2a0103f6,  # original forced-event argument -> w22
    0x7000446858: 0xaa0003f7,  # native status-kind result -> w23
    0x700044691c: 0x2a1f03f6,  # existing no-damage/false path
    0x7000446924: 0x2a1603e0,  # return original native false result
    0x700044693c: 0xd65f03c0,  # native epilogue returns normally
}


def _cheats_fall(gen, addr):
    for site, expected in CHEATS_FALL_CONTEXT.items():
        if gen.word(site) != expected:
            raise ValueError(f'{site:#x}: LINUX-072 native fall context changed')
    return (_plain(gen, addr) + ' { extern _Bool cheats_skip_fall_damage(Cpu *c); '
            'if (cheats_skip_fall_damage(c)) goto L_700044691c; }')


PATCHES[0x7000446864] = Patch(0xb9400815, _cheats_fall, 'LINUX-072',
                              'optional ordinary PC fall immunity before nonlethal/lethal split; forced events remain native')


# T276: optional high jump. The XCDE community "jump x8" code for 1.1.2 (BID 92C78BB3DCBBC3F7: `040B0000 004E2F08
# 1E241000`) replaces the jump-state height scale 1.0 with 8.0. The DE 2.0.0 main used here keeps the same jump state:
# 0x7000458fac..0x7000458fc8 loads the jump power, stores it at +0x1c, passes the height scale in s0 to the checked
# sqrt(2*g*h*scale) impulse helper (f_7000429b00) and resets the jump state. Only the address moved (1.1.2 0x4E2F08 ->
# 2.0.0 0x7000458fb8); the hook keeps the native instruction when the option is off and returns 8.0 when it is on.
CHEATS_JUMP_CONTEXT = {
    0x7000458fac: 0xaa1303e0,  # native jump power query argument
    0x7000458fb0: 0x9400002c,  # bl 0x7000459060: jump power -> s0
    0x7000458fb4: 0xbd001e80,  # str s0, [x20, #0x1c]: character jump power
    0x7000458fbc: 0xaa1403e0,  # mov x0, x20: impulse helper argument
    0x7000458fc0: 0x97ff42d0,  # bl 0x7000429b00: native sqrt(2*g*h*scale) jump impulse
    0x7000458fc4: 0xaa1403e0,  # mov x0, x20: native jump-state reset argument
    0x7000458fc8: 0x97ff3f1a,  # bl 0x7000428c30: native jump-state reset
}


def _cheats_high_jump(gen, addr):
    for site, expected in CHEATS_JUMP_CONTEXT.items():
        if gen.word(site) != expected:
            raise ValueError(f'{site:#x}: T276 native jump context changed')
    return ('{ extern uint32_t xcde_cheats_jump_scale(void); '
            'c->v[0] = xcde_cheats_jump_scale(); }')


PATCHES[0x7000458fb8] = Patch(0x1e2e1000, _cheats_high_jump, 'T276',
                              'fmov s0, #1.0 - jump-height scale (optional x8); native impulse and landing kept')


# Recomp Achievements (runtime/hle/achievements.c, docs/guides/RECOMPLAUNCHER.md): the game's own achievements
# (MNU_playaward, rows 1..200) are completed in one native setter, f_70000b5c50(context, id, set, notify). It writes the
# award's flag (0x325800c8 + id) and, when `set`, tail-calls the award's reward and notice (f_70000b5cc0). Its only
# caller, the award checker f_700007af60, returns first when the award is already done (f_70000b5bc0), so the set path
# runs once per award. The hook sits on that path, right after `tbz w21, #0`: x19 = the award id. The native code is
# unchanged; the hook only sends the event when RecompLauncher started the game.
AWARD_SET_CONTEXT = {
    0x70000b5c60: 0x2a0203f5,  # mov w21, w2: the set flag
    0x70000b5c6c: 0x2a0103f3,  # mov w19, w1: the award id
    0x70000b5c84: 0x97ffe3a3,  # bl 0x70000aeb10: the native award flag write
    0x70000b5c88: 0x360000f5,  # tbz w21, #0: only a set (completion) continues to the hook
    0x70000b5ca0: 0x14000008,  # b 0x70000b5cc0: the native reward and notice
    0x700007b188: 0x9400eab2,  # the award checker's call of this setter
}


def _award_unlocked(gen, addr):
    for site, expected in AWARD_SET_CONTEXT.items():
        if gen.word(site) != expected:
            raise ValueError(f'{site:#x}: Recomp Achievements native award setter changed')
    return _prefix('xcde_award_unlocked')(gen, addr)


PATCHES[0x70000b5c8c] = Patch(0xaa1403e0, _award_unlocked, 'RL-ACH',
                              'mov x0, x20 - award newly completed: report it to RecompLauncher, native path kept')


# LINUX-033 (runtime/hle/title_exit.c): an "Exit to desktop" row in the title menu, in the title controller's spare
# preallocated row, through the game's own confirmation dialog; rendering, navigation and cleanup stay native.
def _title_rows(gen, addr):
    return ('{ extern _Bool xcde_title_exit_configure(uint64_t ui); '
            'if (c->x[24] == 0) (void)xcde_title_exit_configure(c->x[19]); } ' + _plain(gen, addr))


def _title_render_action(gen, addr):
    # Exit (7) and Monado Options (8) render as the game's Options row (4).
    return (_plain(gen, addr) + ' { extern _Bool xcde_title_exit_row_is_authored(uint64_t ui, uint64_t row); '
            'if (((uint32_t)c->x[8] == 7 || (uint32_t)c->x[8] == 8) && '
            'xcde_title_exit_row_is_authored(c->x[19], c->x[25])) c->x[8] = 4; }')


def _title_label(gen, addr):
    ins = gen.lift(addr)
    if ins.kind != 'bl' or ins.target != 0x700057c160:
        raise ValueError(f'{addr:#x}: title label requires the original native text setter')
    return ('{ extern _Bool xcde_title_exit_label(Cpu *c); '
            f'extern void f_700057c160(Cpu *c); c->x[30] = 0x{addr + 4:x}ull; '
            'if (!xcde_title_exit_label(c)) f_700057c160(c); }')


def _title_confirm_action(gen, addr):
    # UINT32_MAX (Monado Options) leaves through the native rejected-selection path: the title menu stays put.
    return ('{ extern uint32_t xcde_title_exit_action(uint64_t sequence, uint32_t action); '
            'uint32_t action = xcde_title_exit_action(c->x[19], (uint32_t)c->x[0]); '
            'if (action == 0xffffffffu) goto L_70003c49ac; c->x[0] = action; } ' + _plain(gen, addr))


def _title_options_sound(gen, addr):
    # After the Monado Options row, the rejected-selection path plays the title's confirm sound (4) instead.
    native = _native_call(gen, addr, 0x70001b7650)
    return ('{ extern _Bool xcde_title_options_take_sound(void); '
            'if (xcde_title_options_take_sound()) { extern void f_70001b7610(Cpu *c); '
            f'c->x[30] = 0x{addr + 4:x}ull; f_70001b7610(c); }} else {{ ' + native + '} }')


def _title_force_prompt(gen, addr):
    return (_plain(gen, addr) + ' { extern _Bool xcde_title_exit_pending(uint64_t sequence); '
            'if (xcde_title_exit_pending(c->x[19])) goto L_xcde_title_exit_prompt; }')


def _title_prompt_label(gen, addr):
    return 'L_xcde_title_exit_prompt:; ' + _plain(gen, addr)


def _title_dialog_text(gen, addr):
    ins = gen.lift(addr)
    if ins.kind != 'bl' or ins.target != 0x70000f4520:
        raise ValueError(f'{addr:#x}: title confirmation requires the original native dialog call')
    return ('{ extern void xcde_title_exit_dialog(Cpu *c); '
            f'extern void f_70000f4520(Cpu *c); c->x[30] = 0x{addr + 4:x}ull; '
            'xcde_title_exit_dialog(c); f_70000f4520(c); }')


def _title_dispatch_guard(gen, addr):
    return ('{ extern void xcde_title_exit_check_dispatch(uint64_t sequence, uint32_t action); '
            'xcde_title_exit_check_dispatch(c->x[19], (uint32_t)c->x[0]); } ' + _plain(gen, addr))


TITLE_EXIT_PATCHES = {
    0x70002979f8: (0xb8787b56, _title_rows, 'first native row-label iteration; insert into verified spare capacity'),
    0x7000297a50: (0xb9400328, _title_render_action, 'native label-render action; preserve stored Exit action'),
    0x7000297c80: (0x940b9138, _title_label, 'native row text setter; authored Exit label'),
    0x7000298450: (0xd10103ff, _prefix('xcde_title_exit_select'), 'native title initial select; scroll desired action into the 7-row window'),
    0x70002986c0: (0xd10103ff, _prefix('xcde_title_exit_move', True), 'native title cursor move; scroll across 8+ logical rows'),
    0x70003c48e0: (0x7100181f, _title_confirm_action, 'confirmed selection; enter existing native confirmation route'),
    0x70003c4be4: (0xaa0003f3, _title_force_prompt, 'checked title owner; Exit always asks, including Future Connected'),
    0x70003c4c54: (0x12800014, _title_prompt_label, 'native confirmation construction after original bypass conditions'),
    0x70003c4ff8: (0x97f4bd4a, _title_dialog_text, 'native dialog call; authored prompt with original localized choices'),
    0x70003c5ef0: (0xf9400408, _prefix('xcde_title_exit_reply', True), 'native reply entry; Cancel bookkeeping then host exit on Yes'),
    0x70003c49b4: (0x97f7cb27, _title_options_sound, 'native rejected-selection sound; Monado Options row plays the confirm sound'),
    0x70003c5248: (0x7100181f, _title_dispatch_guard, 'native action dispatch; Exit must not become a story-mode transition'),
}
for _site, (_word, _emit, _note) in TITLE_EXIT_PATCHES.items():
    assert _site not in PATCHES, f'Conflicting title exit patch at {_site:#x}'
    PATCHES[_site] = Patch(_word, _emit, 'LINUX-033', _note)


# LINUX-033 r2 (runtime/hle/system_exit.c): keep all six System menu rows and attach the resource's unused seventh
# native widget as Exit; the original controller still owns selection, permissions and cleanup.
def _system_construct(gen, addr):
    _native_call(gen, addr, 0x7000293c00)
    return ('{ extern void xcde_system_exit_construct(Cpu *c); '
            f'c->x[30] = 0x{addr + 4:x}ull; xcde_system_exit_construct(c); }}')


def _system_action(gen, addr):
    return ('{ ' + _native_call(gen, addr, 0x7000294680) +
            'extern uint32_t xcde_system_exit_action(uint64_t sequence, uint32_t action); '
            'c->x[0] = xcde_system_exit_action(c->x[19], (uint32_t)c->x[0]); }')


def _system_child(gen, addr):
    return ('{ ' + _native_call(gen, addr, 0x70002ef680) +
            'extern void xcde_system_exit_child(Cpu *c); xcde_system_exit_child(c); }')


def _system_move(gen, addr):
    return ('{ ' + _native_call(gen, addr, 0x70002944c0) +
            'extern void xcde_system_exit_after_move(Cpu *c); xcde_system_exit_after_move(c); }')


def _system_options_sound(gen, addr):
    # The Monado Options row leaves through the native rejected-selection path (it only opens the host overlay):
    # play the confirm sound (0x6b, as the native rows do) instead of the reject sound there.
    native = _native_call(gen, addr, 0x70001b7650)
    return ('{ extern _Bool xcde_system_options_take_sound(void); '
            'if (xcde_system_options_take_sound()) { extern void f_70001b75f0(Cpu *c); '
            f'c->v[0] = 0x3f800000ull; c->x[1] = 0x6bull; c->x[30] = 0x{addr + 4:x}ull; f_70001b75f0(c); }} '
            'else { ' + native + '} }')


def _system_lifecycle_sync(gen, addr, target):
    # After the native open/close timeline play (resume/suspend of the System sequence), mirror it onto the
    # cloned Exit row in the same call: the parent System update is suspended while a child (Load, ...) is
    # on top, so the cloned row would otherwise never hide behind the child's panel.
    return ('{ ' + _native_call(gen, addr, target) +
            'extern void xcde_system_exit_lifecycle_sync(Cpu *c); xcde_system_exit_lifecycle_sync(c); }')


def _system_dialog(gen, addr):
    return ('{ extern void xcde_system_exit_dialog(Cpu *c); '
            'xcde_system_exit_dialog(c); ' + _native_call(gen, addr, 0x7000331840) + '}')


SYSTEM_EXIT_PATCHES = {
    0x70003b570c: (0x97fb793d, _system_construct, 'native System constructor; separate extended guest storage with seventh widget'),
    0x70002941e0: (0xf81e0ff3, _prefix('xcde_system_exit_destroy'), 'native System destructor; release seventh widget before original six'),
    0x7000294690: (0xa9be4ff4, _prefix('xcde_system_exit_update'), 'native System frame update; update seventh widget, mirror Title Screen permission'),
    0x7000294070: (0xd10103ff, _prefix('xcde_system_exit_help', True), 'native help setter; authored Exit help only on the seventh row'),
    0x7000294680: (0xb9402808, _prefix('xcde_system_exit_selected', True), 'native selected row getter; accept verified seventh row'),
    0x70003b59cc: (0x97fb7abd, _system_move, 'native System cursor move; sync physical rows when ListCursor scrolls'),
    0x70003b5308: (0x97fb7c0a, lambda gen, addr: _system_lifecycle_sync(gen, addr, 0x7000294330), 'native System suspend close; mirror cloned Exit row so it hides with the original rows behind a child panel'),
    0x70003b5290: (0x97fb7bfc, lambda gen, addr: _system_lifecycle_sync(gen, addr, 0x7000294280), 'native System resume open; mirror cloned Exit row so it re-enters with the original rows'),
    0x70003b5a18: (0x97fb7b1a, _system_action, 'confirmed System selection; route Exit through native Title Screen confirmation'),
    0x70003b5a48: (0x97fb7b0e, _system_action, 'native System action validation; temporary Exit action alias'),
    0x70003b5aac: (0x97fb7af5, _system_action, 'native System dispatch; retain original Title Screen enabled check'),
    0x70003b5d0c: (0x97fce65d, _system_child, 'native Title Screen confirmation child; bind pending Exit owner'),
    0x70003b6138: (0x97fdedc2, _system_dialog, 'native System confirmation; authored prompt, default No and bound Exit caption'),
    0x70003b6350: (0xf9400408, _prefix('xcde_system_exit_reply', True), 'native System confirmation reply; Cancel bookkeeping before host exit'),
    0x70002f1e08: (0x910043e0, _prefix('xcde_exit_caption_render'), 'native MsgInfo UI post-build; caption only the bound Exit confirmation'),
    0x70003b5b30: (0x97f806c8, _system_options_sound, 'native rejected-selection sound; Monado Options row plays the confirm sound'),
}
for _site, (_word, _emit, _note) in SYSTEM_EXIT_PATCHES.items():
    assert _site not in PATCHES, f'Conflicting System exit patch at {_site:#x}'
    PATCHES[_site] = Patch(_word, _emit, 'LINUX-033', _note)


# LINUX-129 (runtime/hle/cheats_enemy_health.c): true enemy HP uses the fresh derived maximum and native
# actor lifetime/update paths. Preserve damage/protection/event machinery. Exact
# module, build, layout methods and surrounding instructions fail closed.
ENEMY_HEALTH_BUILD_ID = '7e1df8e08d60544bbdca1e333c153c97'
ENEMY_HEALTH_CONTEXT = {
    0x700047f780: 0x321e03e0,  # EnemyStatus kind4
    0x700047f784: 0xd65f03c0,
    0x700047f2b0: 0x52829388,  # stats at status+0x149c
    0x700047f2b4: 0x8b080000,
    0x700047f2b8: 0xd65f03c0,
    0x700047dbe4: 0x91004108,  # constructor installs checked EnemyStatus vtable
    0x700047dbe8: 0xf9000268,
    0x700047eba8: 0x97f03bea,  # native base stats finish before initial derived HP
    0x700047ebac: 0xf9482261,
    0x700047ebb0: 0xb950b262,
    0x700047ebb4: 0xaa1503e0,  # fresh stats argument
    0x700047ebb8: 0xaa1303e3,  # owning EnemyStatus argument
    0x700047ebbc: 0x97f03f3d,  # derived call; LR0x47ebc0 identifies initial completion
    0x700047ebc0: 0xf9400268,
    0x70004b9a44: 0xf942ad08,  # nondeleting status destructor rewrites vtable
    0x70004b9a48: 0xaa0003f3,
    0x70004b9a54: 0xf8010668,
    0x70004b9938: 0xf942ad29,  # deleting component destructor has status at+0x60
    0x70004b9948: 0x5282c708,
    0x70004b9950: 0xf9003009,
    0x700008e8b4: 0xa9056ffc,  # native recompute frame0xb0
    0x700008ed30: 0x7100051f,  # original minimum1/max calculation remains
    0x700008ed34: 0x1a9f8508,
    0x700047fb90: 0xf9401d08,  # native per-actor update before dirty gate
    0x700047fb94: 0xaa1303e0,
    0x700047d388: 0xb9400808,  # current HP read before ordinary delta ADD
    0x700047d38c: 0xaa1303e0,
    0x700047d418: 0xb9400808,  # alternate protected delta branch
    0x700047d41c: 0xaa1303e0,
    0x700047d4f4: 0xb9400808,  # direct delta branch
    0x700047d4f8: 0xaa1303e0,
    0x700041f50c: 0xb940e808,  # effect0xc3 floor reads effective maximum
    0x700041f510: 0x794087e9,
    0x700041f514: 0x1b097d08,  # keep native W8 product; widen conversion only
    0x700041f51c: 0x90002da8,
    0x700041f520: 0xbd49f901,  # original0.01 scalar
    0x700041f524: 0x1e210800,
}


def _enemy_health_hook(helper, mode='before'):
    def emit(gen, addr):
        if gen.name != 'main' or not gen.nso.build_id.startswith(ENEMY_HEALTH_BUILD_ID):
            raise ValueError('enemy health cheat requires checked DE 2.0.0 main')
        for site, expected in ENEMY_HEALTH_CONTEXT.items():
            if gen.word(site) != expected:
                raise ValueError(f'{site:#x}: LINUX-129 native enemy health context changed')
        original = _plain(gen, addr)
        if mode == 'replace_if_owned':
            return (f'{{ extern _Bool {helper}(Cpu *c); '
                    f'if (!{helper}(c)) {{ {original} }} }}')
        call = f'{{ extern void {helper}(Cpu *c); {helper}(c); }}'
        return original + ' ' + call if mode == 'after' else call + ' ' + original
    return emit


ENEMY_HEALTH_PATCHES = {
    0x700047dbb0: (0xa9be4ff4, _enemy_health_hook('xcde_cheats_enemy_health_construct'),
                   'EnemyStatus construction begins a new host lifetime'),
    0x700047eb70: (0xd101c3ff, _enemy_health_hook('xcde_cheats_enemy_health_initialize'),
                   'native enemy initialization resets HP ownership before base stats'),
    0x70004b9a30: (0xa9bd57f6, _enemy_health_hook('xcde_cheats_enemy_health_destroy'),
                   'nondeleting status destructor invalidates HP lifetime'),
    0x70004b9920: (0xa9be4ff4, _enemy_health_hook('xcde_cheats_enemy_health_destroy_component'),
                   'deleting component destructor invalidates embedded status lifetime'),
    0x700047fb8c: (0xf9400268, _enemy_health_hook('xcde_cheats_enemy_health_update'),
                   'current actor requests native dirty refresh only on an option change'),
    0x700008e8b0: (0xd102c3ff, _enemy_health_hook('xcde_cheats_enemy_health_recompute_begin'),
                   'capture HP fraction before native recomputation overwrites derived stats'),
    0x700008ed38: (0xb900ea68, _enemy_health_hook('xcde_cheats_enemy_health_max'),
                   'scale freshly calculated enemy maximum exactly once'),
    0x700047d390: (0x0b140114, _enemy_health_hook('xcde_cheats_enemy_health_add', 'replace_if_owned'),
                   'owned enemy delta uses widened sum before original clamp and side effects'),
    0x700047d420: (0x0b140114, _enemy_health_hook('xcde_cheats_enemy_health_add', 'replace_if_owned'),
                   'owned protected enemy delta retains original protection branch'),
    0x700047d4fc: (0x0b140114, _enemy_health_hook('xcde_cheats_enemy_health_add', 'replace_if_owned'),
                   'owned direct enemy delta avoids signed overflow before native clamp'),
    0x700041f518: (0x1e230100, _enemy_health_hook('xcde_cheats_enemy_health_floor_convert', 'replace_if_owned'),
                   'owned enemy protection-floor conversion uses the full product and native FP'),
    0x700041f528: (0x1e390016, _enemy_health_hook('xcde_cheats_enemy_health_floor_clamp', 'after'),
                   'owned enemy protection floor cannot exceed its signed-safe maximum'),
}
for _site, (_word, _emit, _note) in ENEMY_HEALTH_PATCHES.items():
    assert _site not in PATCHES, f'Conflicting enemy health patch at {_site:#x}'
    PATCHES[_site] = Patch(_word, _emit, 'LINUX-129', _note)


# LINUX-035 (runtime/hle/expanded_saves.c): 99 manual save slots. Keep the native four-card viewport and async job identities;
# expand only logical metadata and the separately appended CPU thumbnail arena.
# Every ABI anchor is checked against the selected DE 2.0.0 input by Patch.
def _save_constant(register, value):
    def emit(gen, addr):
        _plain(gen, addr)
        return f'c->x[{register}] = {value}u;'
    return emit


def _save_prefix(helper, argument):
    def emit(gen, addr):
        original = _plain(gen, addr)
        parameter = 'Cpu *c' if argument == 'c' else 'uint64_t state'
        return (f'{{ extern void {helper}({parameter}); {helper}({argument}); }} '
                + original)
    return emit


def _save_initialize(gen, addr):
    _plain(gen, addr)
    return ('{ extern void xcde_expanded_saves_initialize(Cpu *c); '
            'xcde_expanded_saves_initialize(c); }')


def _save_legacy(helper, target):
    def emit(gen, addr):
        ins = gen.lift(addr)
        if ins.kind != 'bl' or ins.target != target:
            raise ValueError(f'{addr:#x}: expanded saves need the checked native slot helper')
        return (f'{{ extern void {helper}(Cpu *c); '
                f'c->x[30] = 0x{addr + 4:x}ull; {helper}(c); }}')
    return emit


def _save_auto_image(gen, addr):
    _plain(gen, addr)
    word = gen.word(addr)
    destination, source = word & 31, (word >> 5) & 31
    return f'c->x[{destination}] = (uint32_t)((uint32_t)c->x[{source}] + 99u);'


def _save_initial_max(gen, addr):
    _plain(gen, addr)
    return '(void)subs32(c, (uint32_t)c->x[20], 100u);'


def _save_finished(gen, addr):
    # The native writer has committed. Its cooldown and last automatic file
    # number belong to the game, so timed jobs finish at the common epilogue.
    return ('{ extern _Bool xcde_save_timed_done(Cpu *c); '
            'if (xcde_save_timed_done(c)) { c->x[0] = 1; goto L_7000537ae0; } } '
            + _plain(gen, addr))


EXPANDED_SAVE_PATCHES = {
    0x7000536604: (0xaa1303e0, _save_prefix('xcde_save_tick', 'c'), 'after native save eligibility update'),
    0x7000535450: (0xb9001a88, _save_prefix('xcde_save_queued', 'c'), 'identify the newly queued automatic job'),
    0x70005377ec: (0x320003e3, _save_prefix('xcde_save_target', 'c'), 'automatic payload file ID'),
    0x7000537814: (0x320003e3, _save_prefix('xcde_save_target', 'c'), 'automatic thumbnail file ID'),
    0x70005378e8: (0xf9400668, _save_finished, 'successful automatic commit'),
    0x7000537adc: (0x320003e0, _save_prefix('xcde_save_aborted', 'c'), 'automatic save declined or failed'),
    0x70002660c8: (0xa9437bfd, _save_prefix('xcde_save_footer_tick', 'c'), 'refresh the active Save/Load footer'),
    0x7000266134: (0x39422668, _save_prefix('xcde_save_footer_items', 'c'), 'append Delete to the native command list'),
    0x7000266318: (0x2a1c03e2, _save_prefix('xcde_save_footer_icon', 'c'), 'select the keyboard Delete keycap'),
    0x700026643c: (0x910063f5, _save_prefix('xcde_save_footer_label', 'c'), 'set Delete before native text measurement'),
    0x70003981e8: (0xa91ad296, _save_prefix('xcde_save_delete_dialog', 'c'), 'customize the native overwrite prompt only for deletion'),
    0x700039b610: (0x7100015f, _save_prefix('xcde_save_delete_reply', 'c'), 'return deletion answers to the list without overwriting'),
    0x700039710c: (0xb9426008, _save_prefix('xcde_save_menu_input', 'c'), 'Save/Load list accepting input'),
    0x7000283abc: (0xa9587bfd, _save_prefix('xcde_save_card', 'c'), 'label the bound physical save card'),
    0x7000282ddc: (0x528e2a00, _save_constant(0, 0xc050), 'extended native state allocation, low half'),
    0x7000282de0: (0x72a00b00, _save_constant(0, 0x162c050), 'extended native state allocation, complete size'),
    0x70002836f0: (0x321e03e9, _save_constant(9, 101), '101 logical records; four visible cards stay unchanged'),
    0x7000283704: (0xaa1303e1, _save_initialize, 'initialize additional empty records and supply real record sort end'),
    0x70002822e0: (0xd100c3ff, _save_prefix('xcde_expanded_saves_forget', 'c->x[0]'), 'native state destructor; drop live ownership before free'),
    0x70002839e0: (0xb940a800, _save_prefix('xcde_expanded_saves_capture', 'c'), 'confirmed Save/Load selection; remember its stable logical identity'),
    0x700028286c: (0x97f7fc45, _save_legacy('xcde_expanded_saves_legacy_set', 0x7000081980), 'preserve original serialized slot nibble and neighboring flags'),
    0x7000396f18: (0x97f3aaae, _save_legacy('xcde_expanded_saves_default', 0x70000819d0), 'save dialog default; session extended selection or vanilla nibble'),
    0x7000396ff8: (0x1a9f17e1, _save_constant(1, 2), 'first manual row after both protected autosaves'),
    0x7000396f80: (0x71000e9f, _save_initial_max, 'native default selection upper clamp is logical 100'),
    0x7000396f84: (0x320007e9, _save_constant(9, 100), 'native default selection maximum is logical 100'),
}

# [XCDE] LINUX-035: all seven old thumbnail-base constructions, including native
# constructor/reset fills, I/O destinations, missing images and visible binding.
for _low, _register in ((0x70002821ac, 8), (0x70002827dc, 9),
                        (0x70002829e4, 10), (0x7000282ab4, 9),
                        (0x7000283390, 10), (0x70002834f4, 8),
                        (0x70002835d4, 8)):
    EXPANDED_SAVE_PATCHES[_low] = (0x52886500 | _register,
                                  _save_constant(_register, 0x7150), 'relocated thumbnail base, low half')
    EXPANDED_SAVE_PATCHES[_low + 4] = (0x72a002a0 | _register,
                                      _save_constant(_register, 0x587150), 'relocated appended thumbnail base')

# [XCDE] LINUX-035: exactly the three whole-arena fills. Per-thumbnail transfer
# and fallback fill sizes remain the original 320*180*3 bytes.
for _low in (0x70002821b8, 0x70002834d4, 0x70002835b0):
    EXPANDED_SAVE_PATCHES[_low] = (0x52918002, _save_constant(2, 0x4f00), '101-thumbnail arena fill, low half')
    EXPANDED_SAVE_PATCHES[_low + 4] = (0x72a00142, _save_constant(2, 0x10a4f00), '101-thumbnail arena fill extent')

# [XCDE] LINUX-035: the game and timed autosaves use IDs 0 and 1.
# Their thumbnail buffers follow the 99 manual pictures.
for _site, _word in ((0x70002827c8, 0x11000d2a), (0x70002829d4, 0x11000d09),
                     (0x7000282a9c, 0x11000d2a), (0x7000283384, 0x11000d48)):
    EXPANDED_SAVE_PATCHES[_site] = (_word, _save_auto_image, 'autosave images follow 99 manual thumbnail buffers')

for _site, (_word, _emit, _note) in EXPANDED_SAVE_PATCHES.items():
    assert _site not in PATCHES, f'Conflicting expanded save patch at {_site:#x}'
    PATCHES[_site] = Patch(_word, _emit, 'LINUX-035', _note)


# [XCDE] LINUX-035: title Continue and title-feature presence use separate native
# four-slot scanners. The adapter scans extra IDs through their existing async
# reader, with one stable job identity and one retained winning payload.
def _save_scan_hook(helper, argument, after=False):
    def emit(gen, addr):
        ins = gen.lift(addr)
        if ins.kind == 'bl':
            original = _native_call(gen, addr, ins.target)
        elif ins.kind == 'op':
            original = ins.code
        else:
            raise ValueError(f'{addr:#x}: expanded save scanner needs an instruction or native call')
        parameter = 'Cpu *c' if argument == 'c' else 'uint64_t owner'
        hook = f'{{ extern void {helper}({parameter}); {helper}({argument}); }} '
        return original + hook if after else hook + original
    return emit


def _save_scan_wait(gen, addr):
    original = _plain(gen, addr)
    return ('{ extern _Bool xcde_expanded_scan_continue_wait(Cpu *c); '
            'if (xcde_expanded_scan_continue_wait(c)) goto L_700039a0e0; } ' + original)


EXPANDED_SAVE_SCAN_PATCHES = {
    0x7000399d90: (0xd10103ff, _save_scan_hook('xcde_expanded_scan_continue_begin', 'c->x[0]'),
                   'Continue scan begins; bind the native reader owner'),
    0x7000399b20: (0xa9be4ff4, _save_scan_hook('xcde_expanded_scan_continue_drop', 'c->x[0]'),
                   'Continue owner cleanup; release retained extended winner'),
    0x7000399d30: (0xa9be4ff4, _save_scan_hook('xcde_expanded_scan_continue_drop', 'c->x[0]'),
                   'Continue owner destructor; release retained extended winner'),
    0x7000399f78: (0x39426268, _save_scan_wait,
                   'wait for serial extended reads before choosing Continue payload'),
    0x700039a048: (0xb82a6928, _save_scan_hook('xcde_expanded_scan_continue_selected', 'c', after=True),
                   'confirmed Continue selection; preserve full logical identity'),
    0x70003c3c8c: (0x97fffafd, _save_legacy('xcde_expanded_scan_presence', 0x70003c2880),
                   'title presence checker; aggregate extended main and Future Connected saves'),
    0x70003c2de0: (0xa9be4ff4, _save_scan_hook('xcde_expanded_scan_presence_drop', 'LD64(c->x[0] + 0x278)'),
                   'title owner destructor; remove checker ownership'),
    0x70003c2d94: (0x97f2c6bf, _save_scan_hook('xcde_expanded_scan_presence_drop', 'c->x[21]'),
                   'title checker replacement; drop old ownership before native free'),
    0x70003c31fc: (0x52880788, _save_scan_hook('xcde_expanded_scan_presence_reset', 'c->x[21]'),
                   'title recheck; drain any pending extended read before native reuse'),
}
for _site, (_word, _emit, _note) in EXPANDED_SAVE_SCAN_PATCHES.items():
    assert _site not in PATCHES, f'Conflicting expanded save patch at {_site:#x}'
    PATCHES[_site] = Patch(_word, _emit, 'LINUX-035', _note)


# [XCDE] LINUX-036: preserve the original update and its caller CPU results;
# only afterwards permit bounded extra cold metadata transitions. Rendering,
# thumbnail reads, writes and ordinary gameplay retain their native cadence.
def _save_metadata_pump(gen, addr):
    original = _native_call(gen, addr, 0x70002823a0)
    return ('{ uint64_t scan_ui_ = c->x[19], scan_state_ = c->x[0]; '
            + original +
            'extern void xcde_expanded_saves_pump(Cpu *c, uint64_t ui, uint64_t state); '
            'xcde_expanded_saves_pump(c, scan_ui_, scan_state_); }')


PATCHES[0x7000283200] = Patch(0x97fffc68, _save_metadata_pump, 'LINUX-036',
                            'native UI metadata update; original call then bounded owned cold-read work')


# LINUX-040 (runtime/hle/quickstep_*.c): dedicated Quick Step gem slot, opt-in (xcde.ini quickstep_slot). Independently owned native Quick Step control and filtered
# native picker. The original six/eight/six indices and ordinary sockets stay intact.
def _quickstep_prefix(helper, parameter='Cpu *c', argument='c'):
    def emit(gen, addr):
        ins = gen.lift(addr)
        prefix = f'{{ extern void {helper}({parameter}); {helper}({argument}); }} '
        if ins.kind == 'op':
            return prefix + ins.code
        if ins.kind == 'bcond' and isinstance(ins.target, int):
            # Retain the original conditional branch and its already-discovered
            # native label; no return value or native success path is replaced.
            return prefix + f'if ({ins.cond}) goto L_{ins.target:x};'
        raise ValueError(f'{addr:#x}: Quick Step hook requires a plain/conditional instruction')
    return emit


def _quickstep_construct(gen, addr):
    original = _plain(gen, addr)
    return (original + ' { extern void quickstep_native_construct(Cpu *c); '
            'quickstep_native_construct(c); }')


def _quickstep_row_style(gen, addr):
    # Keep the genuine row's disabled-style call and link register. Only an
    # exactly owned eligible bonus row may replace its disabled W1 argument.
    original = _native_call(gen, addr, 0x700020b070)
    return ('{ extern void quickstep_native_picker_row_style(Cpu *c); '
            'quickstep_native_picker_row_style(c); ' + original + '}')


def _quickstep_background(gen, addr):
    original = _plain(gen, addr)
    # Only the private cloned row's baked wide background is omitted. Keep the
    # common native mask-release/frame cleanup; its caller draws child nodes.
    return ('{ extern _Bool quickstep_native_filter_background(Cpu *c); '
            'if (quickstep_native_filter_background(c)) goto L_700075e99c; } '
            + original)


def _quickstep_chain(*helpers):
    def emit(gen, addr):
        original = _plain(gen, addr)
        calls = ' '.join(f'{{ extern void {helper}(Cpu *c); {helper}(c); }}'
                         for helper in helpers)
        return calls + ' ' + original
    return emit


def _quickstep_input(gen, addr):
    original = _plain(gen, addr)
    # This is inside a live native stack frame, after child consumers declined.
    # Follow the native handled epilogue; a C return would strand its guest frame.
    return ('{ extern _Bool quickstep_native_input_event(Cpu *c); '
            'if (quickstep_native_input_event(c)) goto L_70002f9430; } ' + original)


def _quickstep_handled(helper):
    def emit(gen, addr):
        # These hooks are exclusively function entries, before frame allocation.
        original = _plain(gen, addr)
        return (f'{{ extern _Bool {helper}(Cpu *c); '
                f'if ({helper}(c)) return; }} ' + original)
    return emit


def _quickstep_picker_cancel(gen, addr):
    original = _plain(gen, addr)
    # Bounds belong to the runtime adapter: generated C intentionally includes
    # only the CPU contract, not host/HLE address-space policy definitions.
    return ('{ extern void quickstep_native_picker_cancel_callback(Cpu *c); '
            'quickstep_native_picker_cancel_callback(c); } ' + original)


def _quickstep_picker_closed(gen, addr):
    ins = gen.lift(addr)
    if ins.kind != 'b' or ins.target != 0x70002fea30:
        raise ValueError(f'{addr:#x}: Quick Step close requires its native tail call')
    # The native frame is already restored. Keep LR from its caller unchanged.
    return ('{ extern void quickstep_native_picker_closed(Cpu *c); '
            'quickstep_native_picker_closed(c); } '
            'extern void f_70002fea30(Cpu *c); f_70002fea30(c); return;')


QUICKSTEP_PATCHES = {
    0x70002f67f4: (0xf90e2674, _quickstep_construct, 'publish checked native equipment UI owner'),
    0x7000208d30: (0xf81e0ff3, _quickstep_chain('quickstep_native_tick', 'quickstep_stats_ui_tick'), 'native equipment update then owned effect-row layout/lifetime'),
    0x7000208530: (0xf81e0ff3, _quickstep_chain('quickstep_stats_ui_release_ui', 'quickstep_native_release'), 'release extra effect row before equipment owner destruction'),
    0x7000208590: (0xf81e0ff3, _quickstep_chain('quickstep_stats_ui_release_ui', 'quickstep_native_release'), 'idempotent extra-row cleanup before deleting equipment owner'),
    0x70002f6130: (0xf81b0ff9, _quickstep_chain('quickstep_stats_ui_release_sequence', 'quickstep_native_release_sequence'), 'restore native row vector before sequence resources/owner destruction'),
    0x70002f87ac: (0xb9400288, _quickstep_input, 'bonus control input after native child consumers; native handled epilogue'),
    0x7000183a60: (0xb94fb808, _quickstep_prefix('quickstep_native_picker_filter'), 'owned bonus list filter before native sorts and category rebuilds'),
    0x7000241b40: (0xb9002001, _quickstep_prefix('quickstep_native_picker_count'), 'native bonus row count and genuine No data state'),
    0x7000316604: (0x97fbd29b, _quickstep_row_style, 'owned bonus gem row styling independent of ordinary boot socket eligibility'),
    0x7000232e2c: (0x2a0003f4, _quickstep_prefix('quickstep_slot_native_marker'), 'LINUX-044 display-only native E state for validated bonus ownership; retain original row status move'),
    0x7000237898: (0xb943be68, _quickstep_prefix('quickstep_slot_native_portrait_owner'), 'LINUX-044 R2 display-only portrait owner after native lookup; retain native field load'),
    0x70002378d0: (0x6b00035f, _quickstep_prefix('quickstep_slot_native_portrait_owner'), 'LINUX-044 R2 gem portrait E compares genuine portrait character with validated bonus owner'),
    0x7000237940: (0x6b00035f, _quickstep_prefix('quickstep_slot_native_portrait_owner'), 'LINUX-044 R2 alternate portrait path retains original character comparison'),
    0x70002fa178: (0xf941f7e8, _quickstep_prefix('quickstep_native_picker_menu_item'), 'bonus Remove eligibility after native ordinary-socket checks; retain original load'),
    0x70002f8cd8: (0x37003ac0, _quickstep_prefix('quickstep_native_picker_menu_gate'), 'active bonus context menu ignores ordinary parent socket restriction; retain native branch'),
    0x70002f9970: (0x910b63e9, _quickstep_prefix('quickstep_native_picker_menu_item'), 'active-list bonus Remove item flag; retain native item pointer calculation'),
    0x70002f9a3c: (0x910a43e0, _quickstep_prefix('quickstep_native_picker_menu_opened'), 'bind exact completed native bonus context popup before restoring caller stack'),
    0x700075e868: (0xf941d268, _quickstep_background, 'private bonus row baked background only; native cleanup and child drawing retained'),
    0x7000302640: (0xd10643ff, _quickstep_handled('quickstep_native_picker_confirm'), 'bonus selection before native detach or staged socket writes'),
    0x70003020d0: (0xf81d0ff5, _quickstep_handled('quickstep_native_picker_remove'), 'remove exact owned bonus association only'),
    0x70003004e0: (0xf81d0ff5, _quickstep_handled('quickstep_native_picker_uid'), 'bonus UID for native selected-item actions'),
    0x70002ff870: (0xf81c0ffc, _quickstep_handled('quickstep_native_picker_details'), 'native gem details and comparison for actual bonus item'),
    0x70002fae60: (0xd10103ff, _quickstep_handled('quickstep_native_picker_preview'), 'bonus picker does not preview ordinary boots socket replacement'),
    0x70002fe000: (0xa9bb67fc, _quickstep_handled('quickstep_native_picker_commit'), 'suppress ordinary equipment commit while bonus picker owns selection'),
    0x70002ff5fc: (0x17fffd0d, _quickstep_picker_closed, 'restore original native pane before close tail call'),
    0x70002ffd90: (0x52914288, _quickstep_handled('quickstep_native_picker_eligible'), 'bonus-only native Remove eligibility; other queries unchanged'),
    0x70003035d0: (0xd10603ff, _quickstep_handled('quickstep_native_picker_submenu'), 'bonus Remove and safe handling of ordinary bulk/swap actions'),
    0x7000303270: (0xa9bd57f6, _quickstep_picker_cancel, 'cancel bonus picker before native character change and ordinary commit'),
    0x70003022b0: (0xa9bd57f6, _quickstep_picker_cancel, 'cancel bonus picker before native pane change'),
    0x700008c2bc: (0x710002bf, _quickstep_prefix('quickstep_slot_effects'), 'append owned Quick Step before native effect merge/caps'),
    0x700008c2e8: (0x3600031c, _quickstep_prefix('quickstep_slot_effects_end'), 'release effect scratch after native apply; retain original branch'),
    0x700008d57c: (0x910903ff, _quickstep_prefix('quickstep_slot_effects_finish'), 'final stats epilogue; repair playing effects after a temporary calculation'),
    # [XCDE] LINUX-040: BDEE0 changes favourite, not equipped ownership.
    # Intercept the actual accepted socket write, after all native reject paths.
    0x700017b81c: (0xb8296913, _quickstep_prefix('quickstep_slot_native_equip'), 'actual ordinary gem socket write clears matching bonus; retain native store'),
    0x70000bdf40: (0xd100c3ff, _quickstep_prefix('quickstep_slot_native_consume'), 'ordinary quantity use retains native behavior and clears matching bonus'),
    0x700009bbd0: (0xb40001e1, _quickstep_prefix('quickstep_slot_native_destroy'), 'actual item destruction clears matching bonus; retain null branch'),
}
for _site, (_word, _emit, _note) in QUICKSTEP_PATCHES.items():
    PATCHES[_site] = Patch(_word, _emit, 'LINUX-040', _note)

# GitHub #379 / #428: compose overflow-stash auto-refill triggers onto item destruction
# (0x700009bbd0) and pointer-based item consume/discard (0x70000bdf40).
_STASH_DESTROY_BASE = PATCHES[0x700009bbd0].emit
_STASH_CONSUME_BASE = PATCHES[0x70000bdf40].emit


def _stash_destroy(gen, addr):
    return ('{ extern void xcde_overflow_stash_on_destroy(Cpu *c); '
            'xcde_overflow_stash_on_destroy(c); } ' + _STASH_DESTROY_BASE(gen, addr))


def _stash_consume(gen, addr):
    return ('{ extern void xcde_overflow_stash_on_consume_ptr(Cpu *c); '
            'xcde_overflow_stash_on_consume_ptr(c); } ' + _STASH_CONSUME_BASE(gen, addr))


PATCHES[0x700009bbd0] = Patch(0xb40001e1, _stash_destroy, 'GH-379',
                              'cbz x1, +0x3c - trigger overflow stash auto-refill on item destroy')
PATCHES[0x70000bdf40] = Patch(0xd100c3ff, _stash_consume, 'GH-428',
                              'sub sp, sp, #0x30 - trigger overflow stash auto-refill on item consume/discard')


# [XCDE] LINUX-039: native payloads remain unchanged; optional character-slot
# metadata binds to exact serialized bytes and confirmed load intent.
_QUICKSTEP_CONTINUE_BASE = PATCHES[0x700039a048].emit


def _quickstep_continue_intent(gen, addr):
    return (_QUICKSTEP_CONTINUE_BASE(gen, addr)
            + ' { extern void quickstep_save_continue_intent(Cpu *c); '
            'quickstep_save_continue_intent(c); }')


QUICKSTEP_SAVE_PATCHES = {
    0x70000af760: (0xd10203ff, _quickstep_prefix('quickstep_save_serializing'), 'reconcile active character references before actual save serialization'),
    0x70000afa80: (0xfd400be8, _quickstep_prefix('quickstep_save_serialized'), 'bind optional metadata to completed native serialized payload'),
    0x70000afe10: (0xd102c3ff, _quickstep_prefix('quickstep_save_loading', 'void', ''), 'suspend old character references before actual playing-data load'),
    0x70000afe60: (0x910043e0, _quickstep_prefix('quickstep_save_adopt'), 'adopt only confirmed native playing-data decode'),
    0x700054df24: (0xa9497bfd, _quickstep_prefix('quickstep_save_loaded'), 'reconcile only after native story finalization'),
    0x7000087040: (0xd10503ff, _quickstep_prefix('quickstep_save_read_intent'), 'LINUX-044 actual native save read entry covers all Load and Continue callers; retain native stack frame'),
    0x70005c4234: (0xb9402a88, _quickstep_prefix('quickstep_save_header_copy'), 'LINUX-044 R2 bind actual split-read header copy to raw buffer; retain original loader field load'),
    0x700039a424: (0xaa1303e0, _quickstep_prefix('quickstep_save_cache_copy'), 'LINUX-044 R2 preserve validated save provenance after completed typed cache copy'),
    0x70003992b4: (0xb9400a68, _quickstep_prefix('quickstep_save_selected_copy'), 'LINUX-044 R2 preserve exact selected save provenance after typed constructor copy'),
    0x700039a048: (0xb82a6928, _quickstep_continue_intent, 'confirmed Continue; compose after extended-slot logical correction'),
    0x70000adcc0: (0xd10243ff, _quickstep_prefix('quickstep_save_newgame_begin'), 'actual New Game reset; suspend old references and load intent'),
    0x70000ae860: (0xa9487bfd, _quickstep_prefix('quickstep_save_newgame_end'), 'actual New Game completion; adopt empty slot state after story setup'),
}
for _site, (_word, _emit, _note) in QUICKSTEP_SAVE_PATCHES.items():
    PATCHES[_site] = Patch(_word, _emit, 'LINUX-039', _note)


# [XCDE] LINUX-040 r3: the native summaries have eight fixed records, while
# their renderer supports eleven lines. Supply an independently owned extra
# row at its local-copy boundary, never beyond the original summary allocation.
def _quickstep_stats_count(gen, addr):
    original = _plain(gen, addr)
    return (original + ' { extern void quickstep_stats_count(Cpu *c); '
            'quickstep_stats_count(c); }')


def _quickstep_stats_row(gen, addr):
    original = _plain(gen, addr)
    return ('{ extern int quickstep_stats_row(Cpu *c); '
            'int row_ = quickstep_stats_row(c); '
            'if (row_ > 0) goto L_70002393cc; '
            'if (row_ < 0) goto L_7000239508; } ' + original)


def _quickstep_stats_resume(gen, addr):
    # This address is not an original branch target, so its C label must be
    # explicit. The stale-frame path uses the original native cleanup label.
    return 'L_70002393cc:; ' + _plain(gen, addr)


QUICKSTEP_STATS_PATCHES = {
    0x70002391f0: (0xfc190fe8, _quickstep_prefix('quickstep_stats_begin'),
                   'capture exact owned equipment summary before native frame allocation'),
    0x70002393a4: (0xf940baa8, _quickstep_stats_count,
                   'original bounded count then owned virtual ninth-row count'),
    0x70002393b0: (0x52800508, _quickstep_stats_row,
                   'owned local summary copy or original copy; stale lease uses native cleanup'),
    0x70002393cc: (0xf940bac9, _quickstep_stats_resume,
                   'explicit local-row resume label, retaining original baseline count load'),
    0x7000239420: (0x3945c3e8, _quickstep_prefix('quickstep_stats_compare'),
                   'bonus-aware native comparison flags, retaining native type load'),
    0x70002395d8: (0x910903ff, _quickstep_prefix('quickstep_stats_end'),
                   'release owned summary lease before native frame restoration'),
}
for _site, (_word, _emit, _note) in QUICKSTEP_STATS_PATCHES.items():
    PATCHES[_site] = Patch(_word, _emit, 'LINUX-040', _note)


QUICKSTEP_STATS_UI_PATCHES = {
    0x700023e700: (0xa9be4ff4, _quickstep_prefix('quickstep_stats_ui_release_panel'),
                   'destroy owned extra tail row and restore counts before native panel destructor'),
}
for _site, (_word, _emit, _note) in QUICKSTEP_STATS_UI_PATCHES.items():
    PATCHES[_site] = Patch(_word, _emit, 'LINUX-040', _note)


# [XCDE] T224 / GitHub #181 / #223: in-engine cutscenes (rtmevt) have three 30 Hz quantization gates:
#  1. L_70004e6b84 (0x70004e6b9c): rounds the continuous cutscene clock [sp+0x14] to the nearest
#     1/30 s frame before calling f_70004e84c0 (sequence / pose update).
#  2. f_70004f55b0 (0x70004f55f8): camera sequence skips its built-in floor/ceil lerp+slerp path
#     and rounds to an integer 30 Hz frame whenever playback speed == 1.0f.
#  3. f_700050c150 (0x700050c374): sequence track time lookup rounds local track time to 1/30 s
#     when the track's snap flag (+0x220) is set.
# When cutscenes run above 30 fps (cutscenes = same), all three gates are bypassed so cameras,
# character/model poses, and effect transforms evaluate smoothly every presented frame at identical
# playback speed. At 30 fps (and in cutscenes = 30 / 30fg) xcde_cutscene_unquantize() returns false
# so 30 fps stays bit-identical.
#
# Root fix for cutscene effect tracks under continuous time (GitHub #216 / #223):
# f_70004e84c0 already sub-steps the cutscene clock in increments of <= 1/30 s (<= 1.0 frame) and
# f_70004f6a10 (0x70004f6d60) already debounces effect spawns by comparing floor(s8) (fcvtms w8, s8)
# against the last triggered integer frame at [x19+0xc08] (initialized to -1 = 0xffffffff).
# Unquantizing Gate 3 previously broke cutscene effects for three specific reasons in the curve
# evaluator f_70005a98e0 and its callers:
#  a) f_70005aa5c0 (+0x19cc, effect spawn trigger curve -> [sp+0x24] tested for >= 1.0f at
#     0x70004f6d50), f_70005aa700 (+0x19e8, discrete effect command ID curve -> [sp+0x8] /
#     [x19+0xbcd]), and f_70005a98b0 (discrete integer curve evaluator) passed fractional frame s8
#     to f_70005a98e0, which linearly interpolated 1-frame trigger impulses (0 -> 1 -> 0) down to
#     1.0 - frac < 1.0 (failing the >= 1.0f trigger threshold) and linearly blended discrete
#     integer command IDs into bogus intermediate IDs. Evaluating those discrete channels at
#     floor(s8) matches the fcvtms w8, s8 debounce at 0x70004f6d60 while keeping all spatial /
#     color / alpha channels continuous.
#  b) Cut-start float accumulation drift in f_700050c150 (summing cut_frames[i] * (1/30f) vs
#     f_70004fe0b0's sum(cut_frames[i]) * (1/30f)) can produce local_time = -1e-6f at the first
#     sub-step of a cut, making floor(s8) == -1 == [x19+0xc08] and suppressing frame-0 triggers.
#     Clamping s8 >= 0.0f at Gate 3 prevents negative cut-start local time.
#  c) In f_70005a98e0, unauthored keyframes carry sentinel 0xcccccccc (-107374176.0f), which
#     L_70005a9b64 sanitizes to 0.0f. When floor(s8) != ceil(s8), f_70005a98e0 linearly
#     interpolated 0xcccccccc with valid floats before L_70005a9b64 could sanitize it, producing
#     huge garbage floats that escaped the equality check. Guarding both lerp sites (0x70005a9b08
#     and 0x70005a9b54) against 0xcccccccc / non-finite endpoints prevents sentinel pollution.
def _cutscene_unquantize(gen, addr):
    original = _plain(gen, addr)
    return ('{ extern _Bool xcde_cutscene_unquantize(void); '
            'if (xcde_cutscene_unquantize()) { '
            'fp_op_s(c, FOP_ADD, 8, 0, 13); goto L_70004e6bc0; } } ' + original)


def _cutscene_cam_interp(gen, addr):
    return ('{ extern _Bool xcde_cutscene_unquantize(void); '
            'if (!xcde_cutscene_unquantize() && COND_EQ(c)) goto L_70004f5814; }')


def _cutscene_track_unquantize(gen, addr):
    original = _plain(gen, addr)
    return ('{ extern _Bool xcde_cutscene_unquantize(void); '
            'if (xcde_cutscene_unquantize()) { '
            'if (VSF32(8) < 0.0f) c->v[8] = 0u; '
            'goto L_700050c398; } } ' + original)


def _cutscene_discrete_key_s8(gen, addr):
    original = _plain(gen, addr)
    return ('{ extern _Bool xcde_cutscene_unquantize(void); '
            'if (xcde_cutscene_unquantize()) { '
            'FP_SETS(0, frint_s(c, VSF32(8), 2)); '
            '} else { ' + original + ' } }')


def _cutscene_discrete_key_s0(gen, addr):
    original = _native_call(gen, addr, 0x70005a98e0)   # the hooked instruction is `bl f_70005a98e0`
    return ('{ extern _Bool xcde_cutscene_unquantize(void); '
            'if (xcde_cutscene_unquantize()) { '
            'FP_SETS(0, frint_s(c, VSF32(0), 2)); } } ' + original)


def _cutscene_curve_lerp_uncompressed(gen, addr):
    original = _plain(gen, addr)
    return ('{ uint32_t b0_ = VS32(0), b1_ = VS32(1); '
            'if (b0_ == 0xccccccccu || b1_ == 0xccccccccu || '
            '(0x7f800000u & ~b0_) == 0u || (0x7f800000u & ~b1_) == 0u) '
            'goto L_70005a9b64; } ' + original)


def _cutscene_curve_lerp_compressed(gen, addr):
    original = _plain(gen, addr)
    return ('{ uint32_t b0_ = VS32(11), b1_ = VS32(0); '
            'if (b0_ == 0xccccccccu || b1_ == 0xccccccccu || '
            '(0x7f800000u & ~b0_) == 0u || (0x7f800000u & ~b1_) == 0u) { '
            'c->v[0] = b0_; goto L_70005a9b64; } } ' + original)


PATCHES[0x70004e6b9c] = Patch(0x1e2c1800, _cutscene_unquantize, 'T224',
                              'fdiv s0, s0, s12 - skip 30 Hz cutscene clock quantization above 30 fps')
PATCHES[0x70004f55f8] = Patch(0x540010e0, _cutscene_cam_interp, 'T224',
                              'b.eq L_70004f5814 - use built-in sub-frame camera lerp+slerp above 30 fps')
PATCHES[0x700050c374] = Patch(0x1e201901, _cutscene_track_unquantize, 'T224',
                              'fdiv s1, s8, s0 - skip 30 Hz track local-time quantization above 30 fps (clamping negative cut-start drift)')
PATCHES[0x70005aa618] = Patch(0x4ea81d00, _cutscene_discrete_key_s8, 'T224',
                              'mov v0.16b, v8.16b - evaluate discrete effect spawn trigger curve (+0x19cc) at floor(s8)')
PATCHES[0x70005aa778] = Patch(0x4ea81d00, _cutscene_discrete_key_s8, 'T224',
                              'mov v0.16b, v8.16b - evaluate discrete effect command ID curve (+0x19e8) at floor(s8)')
PATCHES[0x70005a98b8] = Patch(0x9400000a, _cutscene_discrete_key_s0, 'T224',
                              'bl f_70005a98e0 - evaluate discrete integer track curve at floor(s0)')
PATCHES[0x70005a9b08] = Patch(0x1e203821, _cutscene_curve_lerp_uncompressed, 'T224',
                              'fsub s1, s1, s0 - do not linearly interpolate 0xcccccccc / non-finite curve sentinels (uncompressed)')
PATCHES[0x70005a9b54] = Patch(0x1e2b3800, _cutscene_curve_lerp_compressed, 'T224',
                              'fsub s0, s0, s11 - do not linearly interpolate 0xcccccccc / non-finite curve sentinels (compressed)')

# [XCDE] GitHub #179: volumetric cloud scroll speed above 30 FPS.
# f_700062f860 (ml::Scn::update) passes Scene+0x3848 (Scene+0x37d4 * Scene+0x3844)
# to CloudManager::update (f_700061cb70) before per-view setup (f_7000631a20)
# multiplies by the slot's elapsed authored frames at Scene+0x37e0 (UpdateInfo+0xc:
# 1.0 at 30 fps, 0.5 at 60 fps, 0.25 at 120 fps). Multiply by Scene+0x37e0 here so
# volumetric clouds advance at 1x real-time speed at any FPS while staying
# bit-identical at 30 fps (where Scene+0x37e0 == 1.0f) and still pausing when
# Scene+0x37d4 == 0.0f.
def _cloud_dt_scale(gen, addr):
    return ('{ uint32_t step_bits_ = LD32(c->x[19] + 0x3848ull), '
            'dt_bits_ = LD32(c->x[19] + 0x37e0ull), out_bits_; '
            'float step_, dt_, out_; '
            'memcpy(&step_, &step_bits_, 4); memcpy(&dt_, &dt_bits_, 4); '
            'out_ = step_ * dt_; memcpy(&out_bits_, &out_, 4); '
            'c->v[0] = out_bits_; }')


PATCHES[0x700062fa60] = Patch(0xbd784a60, _cloud_dt_scale, 'GH-179',
                              'ldr s0, [x19, #0x3848] -> scale CloudManager dt by Scene+0x37e0 (UpdateInfo+0xc)')


# [XCDE] Rain and cloud-shadow scroll speed above 30 FPS (same bug class as GH-179).
# The scene draw (f_7000631f30, under f_700061bd80) resets Scene+0x3840 to
# Scene+0x37d4 * Scene+0x3844 - one 30 Hz frame per presented frame, without the
# per-view elapsed-frames factor Scene+0x37e0 that f_7000631a20 applies during the
# update. Only two draw-time code paths read it, and both integrate it into a phase:
#   - f_7000693020 (rain: gTRainDrop / gTRainDepth / gTRainNormal) advances the three
#     rain layer phases at +0x28/+0x2c/+0x30 by Scene+0x3840 / 30 * speed (+0x3d4);
#   - f_7000694ac0 (full-screen shadow, gTCloudShadow) adds Scene+0x3840 * the
#     shadowCloudScrollSpeed vector to the cloud-shadow offset at 0x70012d3440.
# So at 60 fps the rain fell (and cloud shadows drifted) at 2x, at 120 fps 4x. Multiply
# the load by Scene+0x37e0: bit-identical at 30 fps (1.0f), still 0 when paused.
def _scene_step_dt_scaled(scene_reg, dst):
    def emit(gen, addr):
        return (f'{{ uint64_t scn_ = c->x[{scene_reg}]; '
                'uint32_t step_bits_ = LD32(scn_ + 0x3840ull), dt_bits_ = LD32(scn_ + 0x37e0ull), out_bits_; '
                'float step_, dt_, out_; '
                'memcpy(&step_, &step_bits_, 4); memcpy(&dt_, &dt_bits_, 4); '
                'out_ = step_ * dt_; memcpy(&out_bits_, &out_, 4); '
                f'c->v[{dst}] = out_bits_; }}')
    return emit


PATCHES[0x70006938a4] = Patch(0xbd784106, _scene_step_dt_scaled(8, 6), 'T-RAIN-SPEED',
                              'ldr s6, [x8, #0x3840] -> rain layer scroll step scaled by Scene+0x37e0')
PATCHES[0x70006959dc] = Patch(0xbd784101, _scene_step_dt_scaled(8, 1), 'T-RAIN-SPEED',
                              'ldr s1, [x8, #0x3840] -> cloud-shadow scroll step scaled by Scene+0x37e0')


# Native C replacements for hot math/culling kernels (runtime/hle/collision_bvh.c)
PATCHES[0x70006f5460] = Patch(
    0xb9400828,
    lambda gen, addr: '{ extern void xcde_frustum_sphere(Cpu *c); xcde_frustum_sphere(c); return; }',
    'PERF', 'native sphere-vs-frustum test (f_70006f5460)',
)
PATCHES[0x700001cf30] = Patch(
    0xd10143ff,
    lambda gen, addr: '{ extern void xcde_bone_trs_mat(Cpu *c); xcde_bone_trs_mat(c); return; }',
    'PERF', 'native bone TRS-to-matrix (f_700001cf30)',
)
PATCHES[0x7000726950] = Patch(
    0xfc1f0fe8,
    lambda gen, addr: '{ extern void xcde_col_seg_seg(Cpu *c); xcde_col_seg_seg(c); return; }',
    'PERF', 'native segment-segment closest points (f_7000726950)',
)
PATCHES[0x700077d430] = Patch(
    0xd10203ff,
    lambda gen, addr: '{ extern void xcde_anim_eval_vec3(Cpu *c); xcde_anim_eval_vec3(c); return; }',
    'PERF', 'native cubic vec3 keyframe eval (f_700077d430)',
)
PATCHES[0x700077d710] = Patch(
    0xd10203ff,
    lambda gen, addr: '{ extern void xcde_anim_eval_quat(Cpu *c); xcde_anim_eval_quat(c); return; }',
    'PERF', 'native cubic quat keyframe eval + normalize (f_700077d710)',
)
PATCHES[0x700079b530] = Patch(
    0xd101c3ff,
    lambda gen, addr: '{ extern void xcde_inflate_fast(Cpu *c); xcde_inflate_fast(c); return; }',
    'PERF', 'native zlib inflate_fast (f_700079b530)',
)
PATCHES[0x700079ae50] = Patch(
    0xd3507c08,
    lambda gen, addr: '{ extern void xcde_adler32(Cpu *c); xcde_adler32(c); return; }',
    'PERF', 'native zlib adler32 (f_700079ae50)',
)
PATCHES[0x700079a7b0] = Patch(
    0xd10243ff,
    lambda gen, addr: '{ extern void xcde_inflate_table(Cpu *c); xcde_inflate_table(c); return; }',
    'PERF', 'native zlib inflate_table (f_700079a7b0)',
)
PATCHES[0x7000754b30] = Patch(
    0xd10203ff,
    lambda gen, addr: '{ extern void xcde_ui_layout_eval(Cpu *c); xcde_ui_layout_eval(c); return; }',
    'PERF', 'native UI layout animation evaluator + T-SPEECH-FPS (f_7000754b30)',
)
PATCHES[0x700075f000] = Patch(
    0xd10483ff,
    lambda gen, addr: '{ extern void xcde_ui_update_panel(Cpu *c); xcde_ui_update_panel(c); return; }',
    'PERF', 'native UI panel update (f_700075f000)',
)
PATCHES[0x700074f580] = Patch(
    0xf81c0ff7,
    lambda gen, addr: '{ extern void xcde_ui_eval_cmds(Cpu *c); xcde_ui_eval_cmds(c); return; }',
    'PERF', 'native UI command stream evaluator (f_700074f580)',
)
PATCHES[0x700074e310] = Patch(
    0x79c02049,
    lambda gen, addr: '{ extern void xcde_ui_aabb_update(Cpu *c); xcde_ui_aabb_update(c); return; }',
    'PERF', 'native UI 2D quad AABB update (f_700074e310)',
)
PATCHES[0x700074d2c0] = Patch(
    0xf81d0ff5,
    lambda gen, addr: '{ extern void xcde_ui_sync_state(Cpu *c); xcde_ui_sync_state(c); return; }',
    'PERF', 'native UI state sync (f_700074d2c0)',
)
PATCHES[0x700074eb10] = Patch(
    0xa9be4ff4,
    lambda gen, addr: '{ extern void xcde_ui_sync_anim(Cpu *c); xcde_ui_sync_anim(c); return; }',
    'PERF', 'native UI anim sync (f_700074eb10)',
)
PATCHES[0x700075e480] = Patch(
    0xf81d0ff5,
    lambda gen, addr: '{ extern void xcde_ui_pre_update(Cpu *c); xcde_ui_pre_update(c); return; }',
    'PERF', 'native UI panel pre-update (f_700075e480)',
)
PATCHES[0x700075e660] = Patch(
    0xa9ba6ffc,
    lambda gen, addr: '{ extern void xcde_ui_update_children(Cpu *c); xcde_ui_update_children(c); return; }',
    'PERF', 'native UI panel child dispatch (f_700075e660)',
)
PATCHES[0x7000757b60] = Patch(
    0xd10283ff,
    lambda gen, addr: '{ extern void xcde_ui_update_image(Cpu *c); xcde_ui_update_image(c); return; }',
    'PERF', 'native UI image/part update (f_7000757b60)',
)
PATCHES[0x700074dfe0] = Patch(
    0xd10283ff,
    lambda gen, addr: '{ extern void xcde_ui_update_node(Cpu *c); xcde_ui_update_node(c); return; }',
    'PERF', 'native UI base node update (f_700074dfe0)',
)
PATCHES[0x7000758470] = Patch(
    0xf81e0ff3,
    lambda gen, addr: '{ extern void xcde_ui_cleanup_swap(Cpu *c); xcde_ui_cleanup_swap(c); return; }',
    'PERF', 'native UI resource swap/cleanup (f_7000758470)',
)
PATCHES[0x700074f640] = Patch(
    0x3942b408,
    lambda gen, addr: '{ extern void xcde_ui_get_dt(Cpu *c); xcde_ui_get_dt(c); return; }',
    'PERF', 'native UI delta-time getter (f_700074f640)',
)
PATCHES[0x70007558f0] = Patch(
    0xd101c3ff,
    lambda gen, addr: '{ extern void xcde_ui_flush_queue(Cpu *c); xcde_ui_flush_queue(c); return; }',
    'PERF', 'native UI action queue flush (f_70007558f0)',
)
PATCHES[0x700075f780] = Patch(
    0xf81a0ffb,
    lambda gen, addr: '{ extern void xcde_ui_prune_children(Cpu *c); xcde_ui_prune_children(c); return; }',
    'PERF', 'native UI dynamic child prune/promote (f_700075f780)',
)
PATCHES[0x70007573c0] = Patch(
    0xf81d0ff5,
    lambda gen, addr: '{ extern void xcde_ui_image_pre_update(Cpu *c); xcde_ui_image_pre_update(c); return; }',
    'PERF', 'native UI image pre-update (f_70007573c0)',
)
PATCHES[0x70007576c0] = Patch(
    0xd10243ff,
    lambda gen, addr: '{ extern void xcde_ui_build_affine(Cpu *c); xcde_ui_build_affine(c); return; }',
    'PERF', 'native UI 2D affine builder (f_70007576c0)',
)
PATCHES[0x700075f390] = Patch(
    0x3942b808,
    lambda gen, addr: '{ extern void xcde_ui_draw_panel(Cpu *c); xcde_ui_draw_panel(c); return; }',
    'PERF', 'native UI panel draw/submit (f_700075f390)',
)
PATCHES[0x700075fc90] = Patch(
    0xd101c3ff,
    lambda gen, addr: '{ extern void xcde_ui_render_children(Cpu *c); xcde_ui_render_children(c); return; }',
    'PERF', 'native UI child render loop (f_700075fc90)',
)
PATCHES[0x7000030500] = Patch(
    0xf9402808,
    lambda gen, addr: '{ extern void xcde_scene_dispatch_list(Cpu *c); xcde_scene_dispatch_list(c); return; }',
    'PERF', 'native scene render-pass dispatch list (f_7000030500)',
)


# The fully visible forward cell can replay packed output at the native loop
# boundary. The original loop remains the fallback for every other cell.
_CELL_BULK_FAST_FP = 'defined(MONADO_FAST_FP) && defined(__x86_64__)'
PATCHES[0x7000660194] = SyncedOpPatch(
    0xb9400168, 'xcde_foliage_block_verify_begin', 'T-FOLIAGE-CPU',
    'observe or replay primary block', target=0x7000660a7c, condition=_CELL_BULK_FAST_FP)
PATCHES[0x7000660a7c] = SyncedOpPatch(
    0xf9400d6b, 'xcde_foliage_block_verify_end', 'T-FOLIAGE-CPU',
    'observe native primary block output', condition=_CELL_BULK_FAST_FP)
PATCHES[0x70006601d0] = SyncedOpPatch(
    0xbd00d3e0, 'xcde_foliage_cell_bulk', 'T-FOLIAGE-CPU', 'reuse packed cell output',
    target=0x7000660a68, condition=_CELL_BULK_FAST_FP)
PATCHES[0x7000660a68] = SyncedOpPatch(
    0xa94027e8, 'xcde_foliage_cell_bulk_record', 'T-FOLIAGE-CPU', 'record completed cell',
    condition=_CELL_BULK_FAST_FP)
PATCHES[0x7000660a98] = SyncedOpPatch(
    0x910e43ff, 'xcde_foliage_cell_bulk_end', 'T-FOLIAGE-CPU', 'record cache counters',
    condition=_CELL_BULK_FAST_FP)


# [XCDE] GitHub #375: customizable Left/Right D-pad bindings during field exploration (runtime/hle/dpad_shortcuts.c).
# Hooks XCDE's own field shortcut validator (f_7000535f90) so custom D-pad Left/Right actions inherit all 16+ native
# field guards (combat, cutscenes, active menus, tutorials, climbing/swimming, Area Maps story locks), and redirects
# Main Menu (f_7000334940) to Change Time (f_70003c1610) only when committed by a Change Time D-pad press.
DPAD_SHORTCUT_CONTEXT = {
    0x7000535fa4: 0xb9452c08,  # f_7000535f90: ldr w8, [x0, #0x52c] (pending field menu shortcut id)
    0x7000535fac: 0x340014c8,  # f_7000535f90: cbz w8, L_7000536244
    0x7000536238: 0xb90003e8,  # f_7000535f90: str w8, [sp] (passed to f_7000539b60 after all guards pass)
    0x700053623c: 0x94000e49,  # f_7000535f90: bl f_7000539b60 (spawn field menu task)
    0x7000536240: 0xb9052e7f,  # f_7000535f90: str wzr, [x19, #0x52c] (clear pending shortcut id)
    0x7000334940: 0xa9bd57f6,  # f_7000334940: stp x22, x21, [sp, #-0x30]! (Main Menu handler entry)
    0x700033498c: 0x9400c925,  # f_7000334940: bl f_7000366e20 (Main Menu constructor)
}


def _dpad_check_context(gen):
    for site, expected in DPAD_SHORTCUT_CONTEXT.items():
        if gen.word(site) != expected:
            raise ValueError(f'{site:#x}: GH-375 native field shortcut context changed')


def _dpad_field_tick(gen, addr):
    _dpad_check_context(gen)
    return '{ extern void xcde_dpad_field_tick(Cpu *c); xcde_dpad_field_tick(c); } ' + _plain(gen, addr)


def _dpad_redirect_main_menu(gen, addr):
    _dpad_check_context(gen)
    return ('{ extern _Bool xcde_dpad_redirect_main_menu(Cpu *c); '
            'if (xcde_dpad_redirect_main_menu(c)) return; } ' + _plain(gen, addr))


PATCHES[0x7000535fa4] = Patch(0xb9452c08, _dpad_field_tick, 'GH-375',
                              'f_7000535f90 entry: inject custom exploration D-pad Left/Right action')
PATCHES[0x7000536238] = Patch(0xb90003e8, _hook_then_original('xcde_dpad_field_commit'), 'GH-375',
                              'f_7000535f90 commit: promote armed Change Time redirect before spawning menu task')
PATCHES[0x7000536240] = Patch(0xb9052e7f, _hook_then_original('xcde_dpad_field_clear'), 'GH-375',
                              'f_7000535f90 cleanup: disarm uncomitted Change Time redirect')
PATCHES[0x7000334940] = Patch(0xa9bd57f6, _dpad_redirect_main_menu, 'GH-375',
                              'f_7000334940 entry: redirect committed Change Time shortcut directly to f_70003c1610')


# GH-391: the GM_MEM_BDAT pool (f_700014dc60) is a fixed 12 MiB carved from the
# large game pool. Localized BDAT mods for 2.0.0 overflow it and the game asserts
# `pBdat != 0L` after the first battle. Their exefs IPS patch grows it to 16 MiB;
# exefs patches can't apply to recompiled code, so do the same here for everyone.
def _bdat_pool_size(gen, addr):
    if gen.lift(addr).kind != 'op':
        raise ValueError('GM_MEM_BDAT size hook requires its plain mov')
    return 'c->x[1] = 0x1000000u;'


PATCHES[0x700014de28] = LocalOpPatch(0x320a07e1, _bdat_pool_size, 'GH-391',
                                     'GM_MEM_BDAT pool size 12 MiB -> 16 MiB (localization mods)')

# Live text-language swap (runtime/hle/textswap.c): the layout text setter is
# called with direct BLs by menu/dialogue code, which recompilation turns into
# direct C calls that hle_override's dispatch interception never sees, so sync-
# hook its entry instead. The helper records the label and, with the swap latch
# on, points x2 at the paired string from the second language's BDAT tables.
PATCHES[0x70001b4570] = SyncedOpPatch(0xf81d0ff5, 'textswap_setter_enter', 'T-TEXTSWAP',
                                      'f_70001b4570 entry: live text swap capture/substitute')
PATCHES[0x70001b45e0] = SyncedOpPatch(0xf81d0ff5, 'textswap_setter2_enter', 'T-TEXTSWAP',
                                      'f_70001b45e0 entry: live text swap capture (overload)')
# Final sinks: paths that bypass both wrappers (e.g. the system menu's list
# widgets) still converge here, keyed by the text part object.
# f_700057baa0 is not hooked: its x1 is a BDAT table pointer on the c160 path
# (only a char* on the c2a0 path), and bb60 below covers every path.
PATCHES[0x700057c210] = SyncedOpPatch(0xf81d0ff5, 'textswap_final_plain_enter', 'T-TEXTSWAP',
                                      'f_700057c210 entry: live text swap final capture/substitute')
PATCHES[0x700057bb60] = SyncedOpPatch(0xd10243ff, 'textswap_bb60_enter', 'T-TEXTSWAP',
                                      'f_700057bb60 entry: live text swap final sink (dialogue path)')
PATCHES[0x700057be50] = SyncedOpPatch(0xa9bc5ff8, 'textswap_final_struct_enter', 'T-TEXTSWAP',
                                      'f_700057be50 entry: live text swap final capture/substitute')
PATCHES[0x700057d000] = SyncedOpPatch(0xf81b0ff9, 'textswap_final_struct_enter', 'T-TEXTSWAP',
                                      'f_700057d000 entry: live text swap final capture/substitute')
PATCHES[0x700057bf20] = SyncedOpPatch(0xd10203ff, 'textswap_bf20_enter', 'T-TEXTSWAP',
                                      'f_700057bf20 entry: live text swap final sink (dialogue)')
PATCHES[0x700057c810] = SyncedOpPatch(0xd10183ff, 'textswap_c810_enter', 'T-TEXTSWAP',
                                      'f_700057c810 entry: live text swap broadcast-sink capture/substitute')
PATCHES[0x70003b36a0] = SyncedOpPatch(0xd10243ff, 'textswap_event_setter_enter', 'T-TEXTSWAP',
                                      'f_70003b36a0 entry: event dialogue setter (layout capture for Button_mc replay positioning)')

# Caption/message show-clear dispatchers (RE: f_70004fa740 tick -> f_7000162170
# -> f_7000162960 show, f_7000162210 -> f_7000162b80 clear). Entry hooks push
# the synchronous dispatch frame; ret hooks pop it / publish the clear, so
# sink captures stamp (owner, generation) and replay never resurrects a
# cleared caption beat (stuck subtitles in gameplay after a cutscene).
def _caption_dispatch_exit(handler):
    def emit(gen, addr):
        ins = gen.lift(addr)
        if ins.kind not in ('op', 'ret'):
            raise ValueError(f'{addr:#x}: caption dispatch exit requires a plain instruction, got {ins.kind}')
        return '{ extern void %s(Cpu *); %s(c); } ' % (handler, handler) + (ins.code or 'return;')
    return emit


PATCHES[0x7000162960] = SyncedOpPatch(0xa9bd57f6, 'textswap_caption_show_enter', 'T-TEXTSWAP',
                                      'f_7000162960 entry: message/caption show dispatch (stuck-subtitle gate)')
PATCHES[0x7000162ab0] = Patch(0xd65f03c0, _caption_dispatch_exit('textswap_caption_show_exit'), 'T-TEXTSWAP',
                              'f_7000162960 ret: caption show dispatch exit')
PATCHES[0x7000162b80] = SyncedOpPatch(0xa9bd57f6, 'textswap_caption_clear_enter', 'T-TEXTSWAP',
                                      'f_7000162b80 entry: message/caption clear dispatch (stuck-subtitle gate)')
PATCHES[0x7000162cd0] = Patch(0xd65f03c0, _caption_dispatch_exit('textswap_caption_clear_exit'), 'T-TEXTSWAP',
                              'f_7000162b80 ret: caption clear dispatch exit')
PATCHES[0x70005108e0] = SyncedOpPatch(0x2a0103e2, 'textswap_resolve_enter', 'T-TEXTSWAP',
                                      'f_70005108e0 entry: live text swap BDAT resolution substitution')
PATCHES[0x7000295740] = SyncedOpPatch(0xd10303ff, 'textswap_ctrl_enter', 'T-TEXTSWAP',
                                      'f_7000295740 entry: live text swap dialogue controller capture')
PATCHES[0x7000295370] = SyncedOpPatch(0xd10103ff, 'textswap_name_enter', 'T-TEXTSWAP',
                                      'f_7000295370 entry: live text swap name-tab wrapper capture (set + measure + tab scale)')
PATCHES[0x70001e7ed0] = SyncedOpPatch(0xd10143ff, 'textswap_art_enter', 'T-TEXTSWAP',
                                      'f_70001e7ed0 entry: live text swap battle art name/description wrapper capture')
PATCHES[0x700020c620] = SyncedOpPatch(0xd10183ff, 'textswap_pill_enter', 'T-TEXTSWAP',
                                      'f_700020c620 entry: live text swap shop compare pill wrapper capture')
PATCHES[0x70001dc720] = SyncedOpPatch(0xfc1c0fea, 'textswap_maplabel_enter', 'T-TEXTSWAP',
                                      'f_70001dc720 entry: live text swap map label wrapper capture (set + measure + scale)')
PATCHES[0x70001de230] = SyncedOpPatch(0xd10103ff, 'textswap_maptooltip_enter', 'T-TEXTSWAP',
                                      'f_70001de230 entry: live text swap map tooltip/list wrapper capture')
PATCHES[0x70002660e0] = SyncedOpPatch(0xd10683ff, 'textswap_helpbar_enter', 'T-TEXTSWAP',
                                      'f_70002660e0 entry: live text swap help-bar layout capture (set + measure + position)')
PATCHES[0x70002990a0] = SyncedOpPatch(0xd10283ff, 'textswap_itemname_enter', 'T-TEXTSWAP',
                                      'f_70002990a0 entry: live text swap item-name box wrapper capture (set + icon position)')
PATCHES[0x70002925d0] = SyncedOpPatch(0xd10303ff, 'textswap_sortbar_enter', 'T-TEXTSWAP',
                                      'f_70002925d0 entry: live text swap sort/filter bar layout capture (measure + pill scale)')
