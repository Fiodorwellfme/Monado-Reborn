"""Source-level regression checks for Vulkan capability selection."""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[2]
DEVICE = (ROOT / "runtime/nvn/vulkan/device.c").read_text(encoding="utf-8")


class VulkanSourceContracts(unittest.TestCase):
    def test_object_motion_vectors_queue_push_descriptors(self):
        # A direct driver call can race the vk-record thread or overtake a previous draw.
        replay = (ROOT / "runtime/nvn/vulkan/obj_mv.inc").read_text(encoding="utf-8")
        self.assertIn("q_vkCmdPushDescriptorSetKHR(g_vk.cmd_push_descriptor_set,", replay)
        self.assertNotRegex(replay, r"g_vk\.cmd_push_descriptor_set\s*\(")

    def test_early_exec_is_default_on_and_keeps_queue_order(self):
        # T-EARLY-EXEC: the list the game finished recording is queued when its frame-limiter wait begins (default on,
        # XCDE_EARLY_EXEC=0 turns it off); the game's own submit of that list is then skipped, and a wrong guess turns
        # the feature off for the run.
        objects = (ROOT / "runtime/nvn/objects.c").read_text(encoding="utf-8")
        cmdbuf = (ROOT / "runtime/nvn/cmdbuf.c").read_text(encoding="utf-8")
        self.assertIn('const char *e = getenv("XCDE_EARLY_EXEC"); on = (!e || atoi(e) != 0) && backend_async();', objects)
        self.assertIn("if (l && early_streak >= 60) { early_list = l; backend_queue_execute_early(l); }", objects)
        self.assertIn("early_dead = 1;", objects)
        submit = objects.split("NVN(nvnQueueSubmitCommands) {", 1)[1].split("\n}\n", 1)[0]
        self.assertLess(submit.index("handles++; n--;"), submit.index("backend_queue_execute(handles[i])"))
        self.assertIn("__atomic_store_n(&g_nvn_last_list, cb->start, __ATOMIC_RELEASE);", cmdbuf)

    def test_first_compute_dispatch_waits_for_its_pipeline(self):
        draw = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        dispatch = draw.split("static void dispatch_compute(uint32_t gx", 1)[1]
        code = dispatch.split("if (!st.program || !gx || !gy || !gz) return;", 1)[1]
        self.assertIn("wait_ready(&cp->p.state, cp)", code.split("SKIPPED(); return;", 1)[0])

    def test_repeat_draw_cannot_bypass_hud_state_initialization(self):
        draw = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        code = draw.split("static void draw_(CmdRec *r, bool indexed, bool save_thumbnail) {", 1)[1]
        self.assertIn("bool ui_box = false;", code.split("goto fast_draw_vtx;", 1)[0])
        self.assertIn("fast_ok = native && !ui_box && !ui_s_draw", code)

    def test_deferred_clear_is_recorded_before_target_restore_and_fence(self):
        draw = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        clear = draw.split("clear(0, (int)r->x[6], ct->color", 1)[1].split("st.rt = saved;", 1)[0]
        self.assertRegex(clear, r"flush_pending_clear\(\);\s+vk_end_pass\(\);")
        fence = draw.split("case CMD_FENCE_SYNC: {", 1)[1].split("case CMD_REPORT_COUNTER:", 1)[0]
        self.assertRegex(fence, r"flush_pending_clear\(\);\s+if \(fence_flush\)")

    def test_empty_submit_does_not_reclaim_an_unused_slot(self):
        draw = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        body = draw.split("void vk_submit_extra(VkSemaphore wait", 1)[1].split("VkCommandBufferSubmitInfo cbs", 1)[0]
        self.assertRegex(body, r"if \(!wait && !signal && .*?\) return;\s+Sub \*s = sub\(\);")

    def test_transfer_clear_rejects_mixed_extents_and_3d_views(self):
        draw = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        body = draw.split("static bool try_fast_flush_clear(void) {", 1)[1].split("memset(&pending_clear,", 1)[0]
        self.assertIn("b->base_type == VK_IMAGE_VIEW_TYPE_3D", body)
        self.assertIn("w != width || h != height", body)
        self.assertNotIn("vk_tex(", body)

    def test_explicit_texture_clear_does_not_transfer_clear_3d_slices(self):
        draw = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        path = draw.split("case CMD_CLEAR_TEXTURE: {", 1)[1].split("vkCmdClearColorImage", 1)[0]
        self.assertIn("b->base_type != VK_IMAGE_VIEW_TYPE_3D", path)

    def test_depth_clear_alias_proof_uses_color_mip_physical_extent(self):
        draw = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        path = draw.split('case CMD_CLEAR_DEPTH_STENCIL:\n            snap_reason = "clear-depth";', 1)[1].split("alias_before_write(d, full", 1)[0]
        self.assertIn("st.rt.cview[i].base_level", path)
        self.assertIn("level_extent(cb->width, lv)", path)

    def test_direct_readbacks_transition_the_source_to_general(self):
        draw = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        paths = (("static void copy_texture_to_buffer(", "texture -> buffer readback"),
                 ("static void writeback_texture(NvnTexture *t) {", "thumbnail readback"))
        for start, end in paths:
            with self.subTest(path=end):
                body = draw.split(start, 1)[1].split(end, 1)[0]
                self.assertIn("vk_tex_transition(cb, b, VK_IMAGE_LAYOUT_GENERAL);",
                              body.split("VmaAllocation small_mem", 1)[0])

    def test_depth_alias_cannot_swap_incompatible_layouts(self):
        draw = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        alias = draw.split("static void alias_before_write(NvnTexture *t, VkImageAspectFlags full, const char *why) {", 1)[1]
        self.assertIn("cur_layout ==", alias.split("VkImage im = s->image;", 1)[0])

    def test_a_corrupt_spirv_pack_record_does_not_block_replacement(self):
        shaders = (ROOT / "runtime/nvn/vulkan/shaders.c").read_text(encoding="utf-8")
        put = shaders.split("static bool pack_put(", 1)[1].split("static uint32_t *loose_load", 1)[0]
        self.assertIn("pack_load_entry(pack_find(h))", put)
        self.assertIn("pack_payload_crc(spv, bytes)", put)
        load = shaders.split("static uint32_t *pack_load_entry(", 1)[1].split("static uint32_t *pack_get", 1)[0]
        self.assertIn("pack_payload_crc(d, c.bytes)", load)
        self.assertIn("pack_legacy_words_valid(d, c.bytes / 4)", load)

    def test_enhanced_bloom_uses_fixed_tuning_and_original_reference_extent(self):
        # [XCDE] T284
        vulkan = ROOT / "runtime/nvn/vulkan"
        shader = (vulkan / "bloom.h").read_text(encoding="utf-8")
        draw = (vulkan / "exec.c").read_text(encoding="utf-8")
        for name, value in (
            ("blur_radius", "3.0f"),
            ("vertical_spread", "0.5f"),
            ("horizontal_spread", "0.5f"),
            ("combine_spread", "2.0f"),
        ):
            self.assertIn(f"enhanced_bloom_{name} = {value};", shader)
            self.assertIn(f"? enhanced_bloom_{name} : 1.0f", draw)
        self.assertIn("vk_bloom_reference_extent(src, reference)", draw)

    def test_validation_fallback_removes_debug_extension_by_name(self):
        self.assertIn("strcmp(ext[i], VK_EXT_DEBUG_UTILS_EXTENSION_NAME) != 0", DEVICE)
        self.assertNotIn("ci.enabledExtensionCount--;", DEVICE)

    def test_optional_feature_bits_are_copied_from_physical_device_support(self):
        self.assertIn(".shaderInt8 = h12.shaderInt8", DEVICE)
        self.assertIn(".storageBuffer8BitAccess = h12.storageBuffer8BitAccess", DEVICE)
        self.assertIn(".scalarBlockLayout = h12.scalarBlockLayout", DEVICE)
        self.assertIn(".storageBuffer16BitAccess = h11.storageBuffer16BitAccess", DEVICE)
        self.assertNotIn(".shaderInt8 = VK_TRUE", DEVICE)
        self.assertNotIn(".storageBuffer16BitAccess = VK_TRUE", DEVICE)

    def test_backend_required_features_fail_with_explicit_diagnostic(self):
        self.assertIn("!h13.dynamicRendering || !h13.synchronization2", DEVICE)
        self.assertIn("!h12.timelineSemaphore", DEVICE)

    def test_automatic_selection_filters_devices_by_queue_capabilities(self):
        probe = (ROOT / "runtime/nvn/vulkan/gpu_probe.h").read_text(encoding="utf-8")
        self.assertIn("xcde_gpu_enumerate", DEVICE)
        self.assertIn("VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT", probe)
        self.assertIn("vkGetPhysicalDeviceSurfaceSupportKHR", probe)
        self.assertIn("LARECOMP_GPU", DEVICE)

    def test_pipeline_cache_input_is_bounded_and_allocation_checked(self):
        self.assertIn("end <= PC_CACHE_MAX", DEVICE)
        self.assertIn("#define PC_CACHE_MAX (192L * 1024L * 1024L)", DEVICE)
        self.assertIn("if (!data || fread(data, 1, sz, fp) != sz)", DEVICE)
        self.assertIn("pipeline cache ignored: invalid size", DEVICE)

    def test_pipeline_cache_save_checks_size_and_allocation(self):
        self.assertIn("if (sz > (size_t)PC_CACHE_MAX)", DEVICE)
        self.assertIn("pipeline cache not saved: out of memory", DEVICE)

    def test_vulkan_memory_budget_extension_is_opt_in_setting(self):
        self.assertIn("g_settings.gpu_memory_budget && has_ext", DEVICE)
        menu = (ROOT / "runtime/ui/menu_vk.cpp").read_text(encoding="utf-8")
        self.assertIn("vmaGetHeapBudgets(g_vk.vma, budgets)", menu)
        self.assertIn("VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU", menu)


    def test_optional_feature_log_is_after_feature_struct_initialization(self):
        self.assertLess(DEVICE.index("VkPhysicalDeviceVulkan11Features f11 ="),
                        DEVICE.index("[vk] optional features:"))

    def test_integrated_gpu_memory_is_not_assumed_to_be_dedicated_vram(self):
        self.assertIn("VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT", DEVICE)
        self.assertIn("shared_bytes", DEVICE)
        self.assertIn("DEVICE_LOCAL alone does not mean dedicated VRAM", DEVICE)

    def test_extension_feature_bits_are_queried_before_enable(self):
        self.assertIn("cbc_have.customBorderColors", DEVICE)
        self.assertIn("div_have.vertexAttributeInstanceRateDivisor", DEVICE)
        self.assertIn("ffhave.deviceFault", DEVICE)

    def test_manual_gpu_policy_is_persisted_and_used(self):
        settings = (ROOT / "runtime/host/settings_ini.c").read_text(encoding="utf-8")
        header = (ROOT / "runtime/settings.h").read_text(encoding="utf-8")
        self.assertIn('"gpu_index"', settings)
        self.assertIn('"gpu_profile"', settings)
        self.assertIn('"gpu_gpl"', settings)
        self.assertIn('"gpu_memory_budget"', settings)
        self.assertIn("g_settings.gpu_index", DEVICE)
        self.assertIn("GPU_PROFILE_COMPATIBILITY", header)

    def test_gpu_menu_exposes_restart_scoped_controls_and_diagnostics(self):
        menu = (ROOT / "runtime/ui/menu_vk.cpp").read_text(encoding="utf-8")
        # The GPU / Vulkan controls live in the Options overlay's Advanced section.
        self.assertIn('T("Advanced")', menu)
        self.assertIn('T("Active Vulkan adapter")', menu)
        self.assertIn("g_vk.props.deviceName", menu)
        self.assertIn("g_settings.gpu_memory_budget", menu)
        self.assertIn("g_vk.driver_props.driverName", menu)
        self.assertIn("These changes require restarting the game", menu)
        temporal = (ROOT / "runtime/nvn/vulkan/temporal_fg.inc").read_text(encoding="utf-8")
        self.assertIn("g_settings.gpu_profile != GPU_PROFILE_COMPATIBILITY", temporal)
        self.assertIn("g_settings.gpu_profile != GPU_PROFILE_COMPATIBILITY", DEVICE)

    def test_scalable_resize_preserves_gpu_contents_and_clears_new_color_rts(self):
        textures = (ROOT / "runtime/nvn/vulkan/textures.c").read_text(encoding="utf-8")
        fn_start = textures.index("static void resize_backend_if_needed(")
        fn_end = textures.index("static TexBackend *tex_backend(", fn_start)
        resize_fn = textures[fn_start:fn_end]
        blit_idx = resize_fn.index("vkCmdBlitImage(cb, old.image, VK_IMAGE_LAYOUT_GENERAL, b->image, VK_IMAGE_LAYOUT_GENERAL,")
        defer_idx = resize_fn.index("defer((Dead){.img = old.image, .mem = old.mem});")
        self.assertLess(blit_idx, defer_idx)
        self.assertIn("b->uploaded = false;", resize_fn)
        self.assertIn("xcde_tex_should_clear_new_color", textures)
        self.assertIn("vkCmdClearColorImage", textures)
        self.assertIn("XCDE_POISON_NEW_IMAGES", textures)

    def test_temporal_lod_bias_is_material_only_and_bucketed(self):
        textures = (ROOT / "runtime/nvn/vulkan/textures.c").read_text(encoding="utf-8")
        exec_c = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        self.assertIn("VkSampler variant[5][XCDE_SAMPLER_BIAS_SLOTS];", textures)
        self.assertIn("xcde_sampler_wants_lod_bias", exec_c)
        self.assertLess(exec_c.index("xcde_sampler_wants_lod_bias"), exec_c.index("vk_sampler(&((NvnSamplerDesc *)st.spool->entries)[tsc], lod_bias)"))

    def test_temporal_hud_snapshot_waits_for_scene_provenance_on_presented_rt(self):
        exec_c = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        vk_h = (ROOT / "runtime/nvn/vulkan/vk.h").read_text(encoding="utf-8")
        self.assertIn("uint64_t tmp_scene_frame;", vk_h)
        self.assertIn("tmp_presented_scene_frame", exec_c)
        self.assertIn("xcde_tmp_hud_snap_ready", exec_c)
        self.assertIn("xcde_tmp_should_split_before_hud_draw", exec_c)
        self.assertIn("xcde_tmp_tex_carries_scene", exec_c)

    def test_vendor_upscaler_sdks_are_not_unloaded_by_an_exit_handler(self):
        """GitHub #216: exit() runs the atexit handlers (reverse order) while the game's threads still render.

        dlss.cpp used to atexit its Streamline/NGX shutdown. That ran BEFORE the renderer's quick exit (registered
        later, so earlier by LIFO), released the plugins while a render thread was inside dlss_evaluate, and the next
        Streamline call jumped into the unloaded plugin: 0xc0000005 at an address inside no loaded module. The window
        close path ends the process through quick_exit_handler + plat_terminate (no DLL teardown), so the SDKs stay
        loaded; nothing may register a handler that unloads them.
        """
        dlss = (ROOT / "runtime/nvn/vulkan/dlss.cpp").read_text(encoding="utf-8")
        # (line comments stripped: the fix's own notes quote the removed calls)
        code = "\n".join(line.split("//")[0] for line in dlss.splitlines())
        self.assertNotIn("atexit(dlss_shutdown", code)        # Windows: Streamline (sl.interposer + plugins, NGX)
        self.assertNotIn("atexit(dlss_shutdown_linux", code)  # Linux: NGX component shared library
        self.assertIn("GitHub #216", dlss)
        self.assertIn("GitHub #216", DEVICE)
        self.assertIn("plat_terminate();", DEVICE)  # the process ends without the DLL teardown

    def test_fg_present_semaphores_hudless_ring_and_bounded_exit(self):
        """GitHub #265: FSR 3 FG present sync, ring-buffered HUDLessColor, and bounded exit wait."""
        temporal = (ROOT / "runtime/nvn/vulkan/temporal_fg.inc").read_text(encoding="utf-8")
        exec_c = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        self.assertIn("#define DONE_SEMS 16", DEVICE)
        self.assertIn("done_sem[DONE_SEMS]", DEVICE)
        self.assertIn("tmp_fg_wait_presents();", DEVICE)
        self.assertIn("backend_is_stalled()", DEVICE)
        self.assertIn("exit_watchdog_thread", DEVICE)
        self.assertIn("bool backend_is_stalled(void)", exec_c)
        self.assertIn("#define FG_HL_RING 3", temporal)
        self.assertIn("VK_IMAGE_USAGE_TRANSFER_SRC_BIT", temporal)
        self.assertIn("FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK", temporal)

    def test_char_light_patch_survives_structured_cfg(self):
        """GitHub #58 / #268: char_light_src() matches the deferred character lighting epilogue
        structurally via char_light.h so fogged and no-fog (space scene) variants are both scaled
        in structured CFG, switch CFG, and annotated dumps alike.
        """
        exec_c = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        char_h = (ROOT / "runtime/nvn/vulkan/char_light.h").read_text(encoding="utf-8")
        start = exec_c.index("static const char *char_light_src(")
        end = exec_c.index("static const char *tmaa_texel_src(", start)
        fn = exec_c[start:end]
        code = "\n".join(line.split("//")[0] for line in fn.splitlines())
        self.assertNotIn("case 5400u:", code)
        self.assertIn("xcde_char_light_patch(src, scale, regs)", code)
        self.assertIn("cb3[13][0]", char_h)
        self.assertIn("cb3[9][2]", char_h)
        self.assertIn("0x3ea2f983u", char_h)

    def test_character_skinning_and_mirror_coherency_invariants(self):
        """Character vertex coherency across skinning hoist, snapshots, compute, copies, and mirrors."""
        exec_c = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")

        # 1. Storage remapping clamps size to the snapshot's available bytes (prevents spilling into next slot).
        remap = exec_c.split("static uint64_t cw_remap_storage(uint64_t addr, uint64_t *size) {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("uint64_t avail = o->base + o->size - addr;", remap)
        self.assertIn("if (size && (*size == 0 || *size > avail)) *size = avail;", remap)

        # 2. CW_SLACK respects maxStorageBufferRange and waits on in-flight 3-frame ring slot reuse.
        new_frame = exec_c.split("static void cw_new_frame(void) {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("g_vk.props.limits.maxStorageBufferRange", new_frame)
        self.assertIn("cw_third_seq[slot_idx] > vk_completed_seq()", new_frame)
        self.assertIn("xsh_retire_cpu_written();", new_frame)

        # 3. Linear hoisting rejects partial writes (first != 0), checks cw overrides on inputs,
        # clamps slot storage size, tracks dedupe seqs, and never hits/poisons drv_c while gw_recording.
        gw = exec_c.split("static bool gw_draw(", 1)[1].split("static void draw(", 1)[0]
        self.assertIn("if (!sparse && first != 0)", gw)
        self.assertIn("gw_range_cw_overridden(u.addr, usz)", gw)
        self.assertIn("gw_range_cw_overridden(v.addr, v.size)", gw)
        self.assertIn("vc_mark_gpu(s0.addr - HEAP_BASE, s0.addr - HEAP_BASE + s0.size);", gw)
        self.assertIn("st.sbuf[0][0] = (Range){slot, need};", gw)
        self.assertIn("st.sbuf[0][0] = s0;", gw)
        cbuf = exec_c.split("static VkDescriptorBufferInfo cbuf_info(", 1)[1].split("if (k == 1) {", 1)[0]
        self.assertEqual(cbuf.count("!cw_novr && !gw_recording && !g_debug_frame"), 2)
        submit = exec_c.split("void vk_submit_extra(", 1)[1].split("void renderer_submit(", 1)[0]
        self.assertIn("cw_note_submit(submit_seq);", submit)
        note_sub = exec_c.split("static void cw_note_submit(uint64_t seq) {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("cw_sub_used", note_sub)
        gpu_acc = exec_c.split("static void cw_gpu_access(const Prog *pr, bool xfb) {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("si->uses_gmem_store && !(stage == 0 && xfb && si->xfb_only_store)", gpu_acc)
        self.assertIn("pr->point_writer != WRITER_UNKNOWN", gpu_acc)
        # #337: a hoisted window is the only copy of its bytes. GPU stores and partial captures spill it to the heap
        # before dropping it, a later hoisted run over part of it merges (copy-on-write), and it outlives one frame
        # boundary (the next frame's first draws read the previous pose).
        self.assertIn("(CwOverride){base, n, slot, true, cw_frame}", exec_c)
        self.assertNotIn("cw_gw_window_for_store", exec_c)
        self.assertIn("gw_spill_overlapping(a, a + n, false);  // (#337: what the store really writes is unknown)\n"
                      "                cw_invalidate_gpu_write(a, a + n, pr->code[0]);", gpu_acc)
        dispatch_c = exec_c.split("static void dispatch_compute(", 1)[1].split("stat_dispatches++;", 1)[0]
        self.assertIn("gw_spill_overlapping(a, a + n, false);", dispatch_c)
        self.assertIn("if (at < end) gw_spill_overlapping(at, hi < end ? hi : end, true);", exec_c)
        gw = exec_c.split("static bool gw_draw(Prog *pr, const CmdRec *r, bool indexed, uint32_t mode) {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("uint64_t u = gw_merge(s0.addr, need, &wlo, &wsz, snap);", gw)
        self.assertIn("uint64_t u = gw_merge(s0.addr, need, &win_lo, &win_sz, 0);", gw)
        self.assertIn("gw_install(win_lo, win_sz, win_slot);", gw)
        new_frame = exec_c.split("static void cw_new_frame(void) {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("if (cw_ovr[i].gw && cw_ovr[i].frame + 1 == f && cw_frame + 1 == f) cw_ovr[keep++] = cw_ovr[i];", new_frame)
        note_sub2 = exec_c.split("static void cw_note_submit(uint64_t seq) {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("cw_third_seq[cw_ovr[i].frame % 3] = seq;", note_sub2)
        # #337: the hoist is on by default again (XCDE_SKIN_HOIST=0 turns it off) now that T-SKIN-COMPOSE queues the
        # merge copies into one gw_compose per submission, recorded before the upload buffer ends.
        self.assertIn('const char *e = getenv("XCDE_SKIN_HOIST"); on = !e || atoi(e) != 0;', exec_c)
        merge = exec_c.split("static uint64_t gw_merge(", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("if (gw_defer_on()) {", merge)
        self.assertIn("np[npc++] = (GwPiece){(uint32_t)(a - ulo), (uint32_t)(b - a), src};", merge)
        compose = exec_c.split("static void gw_compose(void) {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("vkCmdCopyBuffer(up, gmem_buf, gmem_buf, (uint32_t)gw_nq, gw_q);", compose)
        self.assertIn("for (int i = 0; i < cw_novr; i++) cw_ovr[i].np = 0;", compose)
        submit = exec_c.split("void vk_submit_extra(", 1)[1].split("\n}\n", 1)[0]
        self.assertLess(submit.index("gw_compose();"), submit.index("vkEndCommandBuffer(s->upload)"))

        # 4. Compute dispatches and buffer commands invalidate snapshots and track GPU stores.
        dispatch = exec_c.split("static void dispatch_compute(", 1)[1].split("stat_dispatches++;", 1)[0]
        self.assertIn("cw_invalidate_gpu_write(", dispatch)
        self.assertIn("gw_note_gpu_store_stage(5);", dispatch)
        cmd_exec = exec_c.split("case CMD_BARRIER:", 1)[1]
        for cmd in ("case CMD_UPDATE_UNIFORM_BUFFER:", "case CMD_COPY_BUFFER_TO_BUFFER:", "case CMD_CLEAR_BUFFER:"):
            body = cmd_exec.split(cmd, 1)[1].split("break;", 1)[0]
            self.assertIn("cw_invalidate_gpu_write(", body, f"missing snapshot invalidation in {cmd}")

        # 5. Store/XFB mirrors retire when CPU overwrites their guest pages and invalidate cached bindings on drop.
        drop = exec_c.split("static void xsh_drop(int k)", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("ss.vb_known = 0;", drop)
        self.assertIn("ss.known &= ~SS_IB;", drop)
        reset = exec_c.split("void vk_exec_reset(void) {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("cw_reset();", reset)
        self.assertIn("gw_reset();", reset)

    # ---- memory plan vs the vertex cache (Windows vertex explosions: T-VCACHE-ASYNC, T-FRAME-LAG-VCACHE)
    def test_out_of_memory_submit_never_drops_its_commands(self):
        draw = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        body = draw.split("void vk_submit_extra(VkSemaphore wait", 1)[1].split("submit_seq++;", 1)[0]
        # vc_flush has already marked the cache entries refreshed by this batch's copies
        self.assertLess(body.index("vc_flush();"), body.index("vkQueueSubmit2("))
        self.assertNotIn("commandBufferInfoCount = 0", body)

    def test_pressure_trims_only_evict_entries_the_gpu_finished(self):
        mem = (ROOT / "runtime/nvn/vulkan/vkmem.inc").read_text(encoding="utf-8")
        trim = mem.split("static void vc_trim(uint64_t target) {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("vk_completed_seq() + 1", trim)
        self.assertIn("used_seq < lim", trim)
        self.assertIn("vc_drop(", trim)  # (deferred free, not vmaDestroyBuffer)
        self.assertNotIn("vmaDestroyBuffer", trim)
        relieve = mem.split("static void mem_relieve(int level) {", 1)[1].split("\n}\n", 1)[0]
        self.assertNotIn("vc_free_dead(true)", relieve)  # (the unsubmitted batch may still reference them)
        self.assertIn("if (!mem_on_render_thread()) return;", relieve)

    def test_async_eviction_waits_for_gpu_completion(self):
        draw = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        lookup = draw.split("static bool vcache_lookup(uint64_t addr", 1)[1].split("static int vc_pend_cmp", 1)[0]
        self.assertIn("backend_async() ? vk_completed_seq() + 1 : pend", lookup)
        self.assertIn("used_seq < evict_lim", lookup)

    def test_frame_lag_copies_ranges_the_cache_refuses(self):
        draw = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        direct = draw.split("static inline bool guest_direct_with_cache(", 1)[1].split("*buf = gmem_buf;", 1)[0]
        self.assertIn("vcache_lookup(addr, size, buf, off)", direct)
        self.assertRegex(direct, r"vc_lag.*\n.*!vc_range_gpu\(addr, size\)\)\s+return false;")

    def test_frame_lag_vertex_refresh_still_stages(self):
        draw = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        flush = draw.split("void vc_flush(void) {", 1)[1].split("vc_npend = 0;", 1)[0]
        self.assertIn("bool stage = atomic_load(&vc_lag) && vc_stage_on();", flush)

    # ---- memory plan: guest heap in windows (low-RAM PCs only)
    def test_heap_windows_only_on_the_low_ram_plan(self):
        dev = DEVICE
        block = dev.split('const char *e = getenv("XCDE_HEAP_WINDOWS");', 1)[1].split("LOG(", 1)[0]
        self.assertIn("vk_mem_plan()->heap_windows", block)
        self.assertIn("residencyNonResidentStrict", block)  # unbound windows must read zero, not garbage
        self.assertIn("VK_QUEUE_SPARSE_BINDING_BIT", block)
        # the sparse features are enabled only inside `if (ok)` - never on the whole-heap PCs
        self.assertRegex(block, r"if \(ok\) \{\s+b->sparseBinding = VK_TRUE;")
        prep = dev.split("void ui_prepare_guest_heap(void) {", 1)[1]
        # windows replace the whole-heap GTT buffer (a memfd heap instead), before the dma-buf heap is made
        self.assertLess(prep.index("if (g_vk.sparse_heap) {"), prep.index("plat_gpu_heap_prepare((unsigned)"))

    def test_heap_windows_are_released_on_reboot(self):
        draw = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        reset = draw.split("void vk_exec_reset(void) {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("hw_reset();", reset)

    def test_merged_heap_buffers_freed_after_the_gpu(self):
        hw = (ROOT / "runtime/nvn/vulkan/heapwin.inc").read_text(encoding="utf-8")
        merge = hw.split("// regions now mostly in use", 1)[1].split("hw_nqueue = 0;", 1)[0]
        self.assertIn("hw_retired[hw_nretired++].seq = seq", merge)  # (not vkFreeMemory of a bound buffer)
        self.assertIn("uint64_t seq = vk_pending_seq();", merge)
        free = hw.split("static void hw_free_retired(void) {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("hw_retired[i].seq <= done", free)

    def test_heap_window_hooks_are_free_when_off(self):
        hw = (ROOT / "runtime/nvn/vulkan/heapwin.inc").read_text(encoding="utf-8")
        need = hw.split("static inline void hw_need(uint64_t addr, uint64_t size) {", 1)[1].split("}", 1)[0]
        self.assertIn("__builtin_expect(hw_on, 0)", need)
        flush = hw.split("static VkSemaphore hw_flush(void) {", 1)[1]
        self.assertTrue(flush.lstrip().startswith("if (!hw_nqueue) return VK_NULL_HANDLE;"))

    def test_heap_windows_bound_before_the_gpu_uses_them(self):
        draw = (ROOT / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
        submit = draw.split("void vk_submit_extra(VkSemaphore wait", 1)[1].split("submit_seq++;", 1)[0]
        self.assertLess(submit.index("vc_flush();"), submit.index("hw_flush()"))
        self.assertLess(submit.index("hw_flush()"), submit.index("vkQueueSubmit2("))
        self.assertIn(".pWaitSemaphoreInfos = wt", submit)
        direct = draw.split("static inline bool guest_direct_with_cache(", 1)[1].split("return true;\n}", 1)[0]
        self.assertLess(direct.rindex("hw_need("), direct.rindex("*buf = gmem_buf;"))
        lookup = draw.split("static bool vcache_lookup(uint64_t addr", 1)[1].split("static int vc_pend_cmp", 1)[0]
        self.assertIn("hw_need(HEAP_BASE + e->lo, e->hi - e->lo);", lookup)
        self.assertIn("hw_need(at, n);", draw.split("static void xsh_copy(", 1)[1].split("\n}\n", 1)[0])
        self.assertIn("hw_need_sbufs(stage)", draw)
        self.assertIn("hw_need(st.xfb_buf[0].addr, st.xfb_buf[0].size)", draw)
        self.assertIn("hw_need(HEAP_BASE + top - CW_SLACK, CW_SLACK)", draw)

    def test_obj_mv_skips_instanced_draws_and_preresolves_before_rendering(self):
        """#455 / #439: T228 object MV must only record non-instanced per-vertex dynamic draws and resolve before vkCmdBeginRendering."""
        mv = (ROOT / "runtime/nvn/vulkan/obj_mv.inc").read_text(encoding="utf-8")
        rec = mv.split("static void mv_record_scene_draw(", 1)[1].split("static bool mv_bind_vset(", 1)[0]
        self.assertIn("if (inst > 1) return;", rec)
        self.assertLess(rec.index("if (kp->divisor[s] != 0) continue;"), rec.index("mv_stream_is_dynamic("))
        pass_fn = mv.split("void vk_tmp_obj_mv_pass(", 1)[1]
        begin = pass_fn.index("vkCmdBeginRendering(cb, &ri);")
        self.assertLess(pass_fn.index("mv_get_vs("), begin)
        self.assertLess(pass_fn.index("mv_get_pipe("), begin)
        self.assertLess(pass_fn.index("guest_direct("), begin)
        self.assertLess(pass_fn.index("if (nready == 0)"), begin)

    def test_dlss_suppresses_undefined_format_log_spam(self):
        """#455: Streamline's per-frame 'Cannot have undefined format' log must be suppressed after the first line."""
        dlss = (ROOT / "runtime/nvn/vulkan/dlss.cpp").read_text(encoding="utf-8")
        sl_log = dlss.split("static void sl_log(", 1)[1].split("extern \"C\" bool dlss_init_early(", 1)[0]
        self.assertIn("Cannot have undefined format", sl_log)
        self.assertIn("if (++undef_count > 1) return;", sl_log)


if __name__ == "__main__":
    unittest.main()
