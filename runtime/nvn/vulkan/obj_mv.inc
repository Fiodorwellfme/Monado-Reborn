// [XCDE] T228: Per-object motion vectors for temporal upscalers (DLSS / FSR 3 / FSR 4 Lite / FSR 3 FG).
// Included by exec.c (uses Prog, Pipe, xsh_find, cw_lookup, guest_direct, vk_transient_copy, etc.).
//
// How it works:
//  1. During scene draws (when tmp_enabled() is true and tmp_draw() classifies the draw as a scene world draw),
//     any draw that reads a skinned / GPU-written / CPU-writer vertex stream (characters, monsters, cloth, etc.)
//     is recorded with its snapshotted vertex UBOs, vertex/index stream ranges, and exact jittered viewport.
//  2. Inside tmp_upscale(), right after tmp_prep.frag writes camera motion vectors into img[1],
//     vk_tmp_obj_mv_pass() replays those dynamic draws in a single render pass onto img[1] (loadOp = LOAD)
//     with depthCompareOp = EQUAL (read-only) against the scene depth buffer:
//     - Each draw's translated MV-pass vertex shader (ShaderKey.mv_pass = 1) writes its unjittered clip position
//       into a double-buffered device-local SSBO (mv_pos_buf[cur]) and reads last frame's clip position from
//       mv_pos_buf[prev] (matched by stable draw key).
//     - The shared fragment shader tmp_obj_mv.frag computes exact prev_uv - cur_uv and overwrites img[1] wherever
//       the dynamic object is visible (depth EQUAL rejects both occluded geometry and alpha-discarded hair/grass).

#define MV_MAX_DRAWS 512
#define MV_POS_CAP (1u << 20)        // 1,048,576 vec4 vertices = 16 MiB per buffer (x2 double-buffered)
#define MV_UBO_ARENA_SZ (4u << 20)   // 4 MiB per-frame CPU snapshot of dynamic draws' vertex UBOs
#define MV_MAX_DRAW_SLOTS 65536u
#define MV_PIPE_CACHE_SZ 256
#define MV_VS_CACHE_SZ 128

typedef struct {
    uint64_t key;
    uint32_t off, count;
} MvPrevSlot;

typedef struct {
    uint64_t key;
    Prog *pr;
    Pipe *pp;
    uint32_t ubo_off[18], ubo_sz[18];
    uint32_t ubo_mask;
    Range vbuf[17];
    uint32_t used_streams;
    bool use_index, indexed, native;
    uint32_t mode, itype, count, icount, inst, first, base_inst;
    int32_t base_vertex;
    uint64_t iaddr;
    VkIndexType itype_vk;
    uint32_t base_vert, vert_stride, slots;
    VkViewport vp;
    VkRect2D sc;
    VkCullModeFlags cull;
    VkFrontFace front_face;
    VkPrimitiveTopology topo;
    VkBool32 prim_restart;
    VkBool32 depth_bias_on;
    float depth_bias[3];
} MvDrawRec;

typedef struct {
    Prog *pr;
    VkShaderModule vs;
    VkPipelineLayout layout;
    bool tried;
} MvVsEntry;

typedef struct {
    Pipe *pp;
    VkFormat depth_fmt;
    VkPipeline pipe;
    bool tried;
} MvPipeEntry;

static VkBuffer mv_pos_buf[2];
static VmaAllocation mv_pos_mem[2];
static bool mv_pos_init_tried;
static VkDescriptorSetLayout mv_set1_layout;
static VkShaderModule mv_fs_mod;
static int mv_slot;

static MvPrevSlot mv_prev_map[MV_MAX_DRAWS];
static int mv_prev_n;
static MvPrevSlot mv_next_map[MV_MAX_DRAWS];

static MvDrawRec mv_draws[MV_MAX_DRAWS];
static int mv_ndraws;
static uint64_t mv_rec_frame = ~0ull;
static uint8_t *mv_ubo_arena;
static uint32_t mv_ubo_used;

static MvVsEntry mv_vs_cache[MV_VS_CACHE_SZ];
static int mv_nvs;
static MvPipeEntry mv_pipe_cache[MV_PIPE_CACHE_SZ];
static int mv_npipe;

// Cached [min_idx, max_idx] per static index buffer slice so submeshes sharing a large skinning
// arena (e.g. 384 KB = 32k verts) only reserve their actual vertex span instead of the whole arena.
#define MV_IB_CACHE_SZ 512
static struct {
    uint64_t iaddr;
    uint32_t count, itype, min_idx, max_idx;
} mv_ib_cache[MV_IB_CACHE_SZ];

static bool mv_index_bounds(uint64_t iaddr, uint32_t count, uint32_t itype, bool prim_restart,
                            uint32_t restart_idx, uint32_t *out_min, uint32_t *out_max) {
    if (!iaddr || !count) return false;
    uint32_t slot = (uint32_t)(((iaddr >> 4) * 2654435761u) ^ count ^ (itype << 20)) & (MV_IB_CACHE_SZ - 1);
    if (mv_ib_cache[slot].iaddr == iaddr && mv_ib_cache[slot].count == count && mv_ib_cache[slot].itype == itype) {
        *out_min = mv_ib_cache[slot].min_idx;
        *out_max = mv_ib_cache[slot].max_idx;
        return *out_max >= *out_min;
    }
    uint32_t lo = UINT32_MAX, hi = 0;
    const void *src = (const void *)(uintptr_t)iaddr;
    if (itype == 1) {
        const uint16_t *p = src;
        uint16_t rst = (uint16_t)restart_idx;
        for (uint32_t i = 0; i < count; i++) {
            uint16_t v = p[i];
            if (prim_restart && v == rst) continue;
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
    } else if (itype == 2) {
        const uint32_t *p = src;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t v = p[i];
            if (prim_restart && v == restart_idx) continue;
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
    } else if (itype == 0) {
        const uint8_t *p = src;
        for (uint32_t i = 0; i < count; i++) {
            uint8_t v = p[i];
            if (prim_restart && v == 0xFFu) continue;
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
    } else {
        return false;
    }
    if (lo > hi) return false;
    mv_ib_cache[slot].iaddr = iaddr;
    mv_ib_cache[slot].count = count;
    mv_ib_cache[slot].itype = itype;
    mv_ib_cache[slot].min_idx = lo;
    mv_ib_cache[slot].max_idx = hi;
    *out_min = lo;
    *out_max = hi;
    return true;
}

static bool mv_obj_enabled(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("XCDE_TMP_OBJ_MV");
        on = !(e && *e == '0');
    }
    return on && g_vk.vertex_stores && tmp_enabled();
}

static uint64_t mv_mix64(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

static uint64_t mv_draw_key(uint64_t vs_hash, uint64_t dyn_vb_addr, uint64_t iaddr, uint32_t count, int32_t base_vertex, uint32_t inst) {
    uint64_t h = 0xcbf29ce484222325ull;
    h = mv_mix64(h, vs_hash);
    h = mv_mix64(h, dyn_vb_addr);
    h = mv_mix64(h, iaddr);
    h = mv_mix64(h, ((uint64_t)count << 32) | (uint32_t)base_vertex);
    h = mv_mix64(h, inst);
    return h ? h : 1;
}

static bool mv_stream_is_dynamic(uint64_t addr, uint64_t size) {
    if (!addr || !size || addr < HEAP_BASE || addr >= HEAP_BASE + gmem_size) return false;
    VkBuffer tb;
    VkDeviceSize to;
    if ((cw_novr != 0 || cw_npend != 0) && cw_lookup(addr, size, &tb, &to)) return true;
    if (nxsh != 0 && xsh_find(addr, size) != NULL) return true;
    if (pt_state == 1 && vc_page_gpu[(addr - HEAP_BASE) / VC_PAGE]) return true;
    return false;
}

static void mv_reset_state(void) {
    mv_prev_n = 0;
    mv_ndraws = 0;
    mv_ubo_used = 0;
    mv_rec_frame = ~0ull;
    // Cached Prog* / Pipe* pointers are invalidated on vk_exec_reset().
    mv_nvs = 0;
    mv_npipe = 0;
    memset(mv_ib_cache, 0, sizeof mv_ib_cache);
}

static bool mv_ensure_resources(void) {
    if (mv_pos_buf[0] && mv_pos_buf[1] && mv_set1_layout && mv_fs_mod) return true;
    if (mv_pos_init_tried) return false;
    mv_pos_init_tried = true;
    VkDescriptorSetLayoutBinding b[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo li = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2,
        .pBindings = b,
    };
    if (vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &mv_set1_layout) != VK_SUCCESS) return false;
    mv_fs_mod = vk_builtin_shader("tmp_obj_mv.frag");
    if (!mv_fs_mod) return false;
    VkDeviceSize bytes = (VkDeviceSize)MV_POS_CAP * 16;
    for (int i = 0; i < 2; i++) {
        VkBufferCreateInfo bi = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = bytes,
            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        };
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vkm_buffer(&bi, &ai, VKM_OPTIONAL, "T228 object MV position buffer", &mv_pos_buf[i], &mv_pos_mem[i], NULL) != VK_SUCCESS) {
            if (i == 1 && mv_pos_buf[0]) {
                vk_defer_buffer(mv_pos_buf[0], mv_pos_mem[0]);
                mv_pos_buf[0] = VK_NULL_HANDLE;
                mv_pos_mem[0] = NULL;
            }
            LOG("[tmp] T228 object MV disabled: could not allocate position buffers\n");
            return false;
        }
    }
    LOG("[tmp] T228 per-object motion vectors ready (%u verts / %.0f MiB x2)\n", MV_POS_CAP, (double)bytes / (1024.0 * 1024.0));
    return true;
}

static MvVsEntry *mv_get_vs(Prog *pr) {
    for (int i = 0; i < mv_nvs; i++)
        if (mv_vs_cache[i].pr == pr) return &mv_vs_cache[i];
    if (mv_nvs >= MV_VS_CACHE_SZ) return NULL;
    MvVsEntry *e = &mv_vs_cache[mv_nvs++];
    memset(e, 0, sizeof *e);
    e->pr = pr;
    e->tried = true;
    ShaderKey vk = pr->vkey;
    vk.glsl |= SHADER_GLSL_MV_PASS;
    vk.xfb_n = 0;
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    maxwell_vertex_address32 = g_vk.driver_props.driverID == VK_DRIVER_ID_MESA_RADV &&
                               g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    xlat_lock();
    ShaderInfo *vi = maxwell_translate((const uint8_t *)(uintptr_t)pr->src[0], pr->cmax[0], STAGE_VERTEX, &vk);
    xlat_unlock();
    if (!vi || !vi->msl) {
        if (vi) maxwell_free(vi);
        return e;
    }
    e->vs = vk_compile_glsl(vi->msl, STAGE_VERTEX, "t228_mv_vs");
    maxwell_free(vi);
    if (!e->vs) return e;
    VkDescriptorSetLayout sl[2] = {pr->set_layout[0], mv_set1_layout};
    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT, 0, 32};
    VkPipelineLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 2,
        .pSetLayouts = sl,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    if (vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &e->layout) != VK_SUCCESS) {
        e->layout = VK_NULL_HANDLE;
    }
    return e;
}

static VkPipeline mv_get_pipe(Pipe *pp, MvVsEntry *ve, VkFormat depth_fmt) {
    for (int i = 0; i < mv_npipe; i++)
        if (mv_pipe_cache[i].pp == pp && mv_pipe_cache[i].depth_fmt == depth_fmt) return mv_pipe_cache[i].pipe;
    if (mv_npipe >= MV_PIPE_CACHE_SZ) return VK_NULL_HANDLE;
    MvPipeEntry *pe = &mv_pipe_cache[mv_npipe++];
    pe->pp = pp;
    pe->depth_fmt = depth_fmt;
    pe->pipe = VK_NULL_HANDLE;
    pe->tried = true;
    const PipeKey *k = &pp->k;
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    uint32_t na = 0, nb = 0, nd = 0;
    for (int i = 0; i < 32; i++)
        if (k->attr_mask & (1u << i))
            va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, k->attr_bind[i], k->attr_fmt[i], k->attr_off[i]};
    for (uint32_t s = 0; s < 17; s++) {
        if (!(k->used_streams & (1u << s))) continue;
        bool inst = k->divisor[s] != 0;
        vb[nb++] = (VkVertexInputBindingDescription){s, k->stride[s], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (inst && k->divisor[s] > 1 && g_vk.divisor)
            vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){s, k->divisor[s]};
    }
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
        .vertexBindingDivisorCount = nd,
        .pVertexBindingDivisors = vd,
    };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .pNext = nd ? &dvi : NULL,
        .vertexBindingDescriptionCount = nb,
        .pVertexBindingDescriptions = vb,
        .vertexAttributeDescriptionCount = na,
        .pVertexAttributeDescriptions = va,
    };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = ve->vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = mv_fs_mod, .pName = "main"},
    };
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    static int lequal = -1;
    if (lequal < 0) lequal = getenv("XCDE_TMP_OBJ_MV_LEQUAL") != NULL;
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = VK_TRUE,
        .depthWriteEnable = VK_FALSE,
        .depthCompareOp = lequal ? VK_COMPARE_OP_LESS_OR_EQUAL : VK_COMPARE_OP_EQUAL,
    };
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT};
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &cba,
    };
    static const VkDynamicState dyn[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
        VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_DEPTH_BIAS,
    };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = (uint32_t)(sizeof dyn / sizeof dyn[0]),
        .pDynamicStates = dyn,
    };
    VkFormat mv_fmt = VK_FORMAT_R16G16_SFLOAT;
    VkPipelineRenderingCreateInfo ri = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &mv_fmt,
        .depthAttachmentFormat = depth_fmt,
        .stencilAttachmentFormat = VK_FORMAT_UNDEFINED,
    };
    VkGraphicsPipelineCreateInfo pi = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &ri,
        .stageCount = 2,
        .pStages = stages,
        .pVertexInputState = &vi,
        .pInputAssemblyState = &ia,
        .pViewportState = &vs,
        .pRasterizationState = &rs,
        .pMultisampleState = &ms,
        .pDepthStencilState = &ds,
        .pColorBlendState = &cb,
        .pDynamicState = &dy,
        .layout = ve->layout,
    };
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &pe->pipe) != VK_SUCCESS)
        pe->pipe = VK_NULL_HANDLE;
    return pe->pipe;
}

static void mv_record_scene_draw(Prog *pr, Pipe *pp, const PipeKey *kp, bool use_index, bool indexed, bool native,
                                 uint32_t mode, uint32_t itype, VkIndexType itype_vk, uint64_t iaddr, uint32_t count,
                                 uint32_t icount, uint32_t inst, uint32_t first, uint32_t base_inst, int32_t base_vertex,
                                 uint32_t max_index) {
    if (!mv_obj_enabled()) return;
    if (st.raster_discard || !pr || !pp || !pr->vi || pr->gi || pr->vi->uses_gmem_store || pr->vi->ntex > 0 || pr->vkey.xfb_n)
        return;
    if (mode != 4 && mode != 5 && mode != 6) return;  // triangles only
    // [XCDE] #455 / #439: instanced draws (foliage/grass/cliff-batch/particles) are not skinned per-vertex
    // objects; replaying hundreds of 1800-instance grass batches saturated the 1M-vertex SSBO every frame with
    // 0 previous-frame matches, stalling the GPU on PCIe reads of the dynamic instance arena.
    if (inst > 1) return;
    uint64_t fr = renderer_present_count();
    if (fr != mv_rec_frame) {
        mv_rec_frame = fr;
        mv_ndraws = 0;
        mv_ubo_used = 0;
    }
    if (mv_ndraws >= MV_MAX_DRAWS) return;

    // Identify if any bound per-vertex stream is dynamic (skinned / GPU-written / CPU-writer).
    // Skip instanced streams (divisor != 0): grass/prop draws bind a dynamic per-instance transform buffer
    // in the same GPU-written arena while their mesh geometry is static.
    int dyn_s = -1;
    uint64_t dyn_addr = 0;
    uint32_t min_verts = 0;
    for (uint32_t sm = kp->used_streams & 0xffffu; sm; ) {
        int s = __builtin_ctz(sm);
        sm &= sm - 1u;
        if (kp->divisor[s] != 0) continue;
        Range v = st.vbuf[s];
        if (!mv_stream_is_dynamic(v.addr, v.size)) continue;
        if (dyn_s < 0) { dyn_s = s; dyn_addr = v.addr; }
        if (kp->stride[s] > 0 && v.size >= kp->stride[s]) {
            uint32_t nv = (uint32_t)(v.size / kp->stride[s]);
            if (!min_verts || nv < min_verts) min_verts = nv;
        }
    }
    if (dyn_s < 0) return;

    uint32_t base_vert = use_index ? 0u : first;
    uint32_t vert_stride = 0;
    if (indexed) {
        uint32_t lo = 0, hi = 0;
        if (mv_index_bounds(iaddr, count, itype, st.prim_restart, st.restart_index, &lo, &hi)) {
            int64_t bv = (int64_t)lo + (int64_t)base_vertex;
            if (bv < 0) return;
            base_vert = (uint32_t)bv;
            vert_stride = hi - lo + 1u;
        } else {
            vert_stride = min_verts ? min_verts : max_index;
        }
    } else {
        vert_stride = count;
    }
    if (!vert_stride || vert_stride > MV_MAX_DRAW_SLOTS) return;
    uint64_t total_slots = (uint64_t)vert_stride * inst;
    if (!total_slots || total_slots > MV_MAX_DRAW_SLOTS) return;

    uint64_t key = mv_draw_key(st.program->stages[0].code_hash, dyn_addr, indexed ? iaddr : 0,
                               indexed ? icount : count, base_vertex, inst);
    for (int i = 0; i < mv_ndraws; i++)
        if (mv_draws[i].key == key) return;  // already recorded (e.g. depth prepass + G-buffer pass)

    if (!mv_ubo_arena) {
        mv_ubo_arena = malloc(MV_UBO_ARENA_SZ);
        if (!mv_ubo_arena) return;
    }
    MvDrawRec *d = &mv_draws[mv_ndraws];
    memset(d, 0, sizeof *d);
    d->key = key;
    d->pr = pr;
    d->pp = pp;
    d->used_streams = kp->used_streams;
    for (uint32_t sm = kp->used_streams & 0xffffu; sm; ) {
        int s = __builtin_ctz(sm);
        sm &= sm - 1u;
        d->vbuf[s] = st.vbuf[s];
    }
    d->ubo_mask = pr->vi->cbuf_mask;
    uint32_t ubo_mark = mv_ubo_used;
    for (uint32_t um = d->ubo_mask; um; ) {
        int k = __builtin_ctz(um);
        um &= um - 1u;
        uint32_t need = pr->vi->cbuf_size[k];
        if (need < 16) need = 16;
        if (pr->vi->cbuf_dynamic & (1u << k)) {
            uint64_t bs = (k >= 3 && k - 3 < 14) ? st.ubuf[0][k - 3].size : 0;
            if (bs > need) need = bs > 16384 ? 16384 : (uint32_t)bs;
        }
        if (need > 16384) need = 16384;
        need = (need + 15u) & ~15u;
        if (mv_ubo_used + need > MV_UBO_ARENA_SZ) { mv_ubo_used = ubo_mark; return; }
        d->ubo_off[k] = mv_ubo_used;
        d->ubo_sz[k] = need;
        uint8_t *dst = mv_ubo_arena + mv_ubo_used;
        mv_ubo_used += need;
        Range r = (k >= 3 && k - 3 < 14) ? st.ubuf[0][k - 3] : (Range){0};
        if (r.addr >= HEAP_BASE && r.size > 0) {
            uint32_t cp = r.size < need ? (uint32_t)r.size : need;
            memcpy(dst, (const void *)(uintptr_t)r.addr, cp);
            if (cp < need) memset(dst + cp, 0, need - cp);
        } else {
            memset(dst, 0, need);
        }
    }
    d->use_index = use_index;
    d->indexed = indexed;
    d->native = native;
    d->mode = mode;
    d->itype = itype;
    d->itype_vk = itype_vk;
    d->iaddr = iaddr;
    d->count = count;
    d->icount = icount;
    d->inst = inst;
    d->first = first;
    d->base_inst = base_inst;
    d->base_vertex = base_vertex;
    d->base_vert = base_vert;
    d->vert_stride = vert_stride;
    d->slots = (uint32_t)total_slots;
    d->vp = ss.vp;
    d->sc = ss.sc;
    d->cull = ss.cull;
    d->front_face = ss.ff;
    d->topo = ss.topo;
    d->prim_restart = ss.pre;
    d->depth_bias_on = ss.dbe;
    memcpy(d->depth_bias, ss.db, sizeof d->depth_bias);
    mv_ndraws++;
}

static bool mv_bind_vset(VkCommandBuffer cb, const MvDrawRec *d, VkPipelineLayout layout) {
    Prog *pr = d->pr;
    VkDescriptorBufferInfo bi[MAX_BIND];
    VkWriteDescriptorSet wr[MAX_BIND];
    uint32_t nw = 0;
    uint32_t cnt = pr->set_bind_cnt[0];
    for (uint32_t i = 0; i < cnt; i++) {
        const VkBindingInfo *b = &pr->binds[pr->set_bind_idx[0][i]];
        if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->binding < 18) {
            uint32_t k = b->binding;
            if (d->ubo_sz[k]) {
                VkSpan sp = vk_transient_copy(mv_ubo_arena + d->ubo_off[k], d->ubo_sz[k], 256);
                bi[nw] = (VkDescriptorBufferInfo){sp.buf, sp.off, d->ubo_sz[k]};
            } else {
                static const uint8_t z[256];
                VkSpan sp = vk_transient_copy(z, sizeof z, 256);
                bi[nw] = (VkDescriptorBufferInfo){sp.buf, sp.off, sizeof z};
            }
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && b->binding == GMEM_BUFFER_INDEX) {
            if (!gmem_buf) return false;
            bi[nw] = (VkDescriptorBufferInfo){gmem_buf, 0, gmem_size};
        } else {
            return false;
        }
        wr[nw] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstBinding = b->binding,
            .descriptorCount = 1,
            .descriptorType = b->type,
            .pBufferInfo = &bi[nw],
        };
        nw++;
    }
    if (pr->push_set == 0 && g_vk.cmd_push_descriptor_set) {
        // Keep pushes ordered with the queued draws. Calling the driver here races the
        // recording worker on the same command buffer. The wrapper copies wr and bi.
        if (nw) q_vkCmdPushDescriptorSetKHR(g_vk.cmd_push_descriptor_set, cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                           layout, 0, nw, wr);
        return true;
    }
    VkDescriptorSet ds = vk_alloc_set(pr->set_layout[0]);
    for (uint32_t i = 0; i < nw; i++) wr[i].dstSet = ds;
    if (nw) vkUpdateDescriptorSets(g_vk.dev, nw, wr, 0, NULL);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &ds, 0, NULL);
    return true;
}

void vk_tmp_obj_mv_pass(VkCommandBuffer cb, VkImageView mv_view, TexBackend *depth, uint32_t rw, uint32_t rh,
                        bool have_prev, bool reset) {
    if (!mv_obj_enabled()) return;
    uint64_t fr = renderer_present_count();
    if (mv_rec_frame != fr || mv_ndraws == 0) {
        if (reset) mv_prev_n = 0;
        return;
    }
    if (!depth || !depth->image || depth->width != rw || depth->height != rh) {
        if (reset) mv_prev_n = 0;
        mv_ndraws = 0;
        return;
    }
    if (!mv_ensure_resources()) {
        mv_ndraws = 0;
        return;
    }

    int cur_slot = mv_slot;
    int prev_slot = mv_slot ^ 1;
    uint32_t pos_used = 0;
    int next_n = 0;
    int drawn = 0, matched = 0;

    // [XCDE] #455 / #439: resolve shaders, pipelines, index/vertex buffers and transient copies BEFORE
    // vkCmdBeginRendering so vcache_lookup / vkm_buffer / vkCreateGraphicsPipelines never run inside an
    // open render pass, and skip the render pass + full barrier entirely if no draws are ready.
    typedef struct {
        const MvDrawRec *d;
        MvVsEntry *ve;
        VkPipeline pipe;
        VkSpan ib;
        uint32_t icount;
        VkIndexType itype_vk;
        VkBuffer vb_bufs[17];
        VkDeviceSize vb_offs[17], vb_szs[17];
    } MvReadyDraw;
    static MvReadyDraw mv_ready[MV_MAX_DRAWS];
    int nready = 0;

    for (int i = 0; i < mv_ndraws; i++) {
        const MvDrawRec *d = &mv_draws[i];
        if (pos_used + d->slots > MV_POS_CAP) break;
        MvVsEntry *ve = mv_get_vs(d->pr);
        if (!ve || !ve->vs || !ve->layout) continue;
        VkPipeline pipe = mv_get_pipe(d->pp, ve, depth->format);
        if (!pipe) continue;

        // Resolve index buffer
        VkSpan ib = {0};
        uint32_t icount = d->icount;
        VkIndexType itype_vk = d->itype_vk;
        if (d->use_index) {
            if (!d->indexed) {
                uint32_t *e = expand_indices(d->mode, d->count, NULL, 0, d->first, &icount);
                ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
                itype_vk = VK_INDEX_TYPE_UINT32;
            } else {
                const void *src = (const void *)(uintptr_t)d->iaddr;
                if (d->native && d->itype != 0) {
                    uint32_t isz = d->itype == 1 ? 2 : 4;
                    if (d->iaddr % isz != 0 || !guest_direct(d->iaddr, (uint64_t)d->count * isz, &ib.buf, &ib.off))
                        ib = vk_transient_copy(src, (uint64_t)d->count * isz + 4, 4);
                } else if (d->native) {
                    ib = vk_transient((uint64_t)d->count * 2 + 4, 4);
                    uint16_t *w = ib.ptr;
                    const uint8_t *s = src;
                    for (uint32_t j = 0; j < d->count; j++) w[j] = s[j];
                    itype_vk = VK_INDEX_TYPE_UINT16;
                } else {
                    uint32_t *e = expand_indices(d->mode, d->count, src, (int)d->itype, 0, &icount);
                    ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
                    itype_vk = VK_INDEX_TYPE_UINT32;
                }
            }
            if (!ib.buf) continue;
        }

        // Resolve vertex streams
        MvReadyDraw *rd = &mv_ready[nready];
        bool vb_ok = true;
        for (uint32_t sm = d->used_streams & 0x1ffffu; sm; ) {
            int s = __builtin_ctz(sm);
            sm &= sm - 1u;
            if (s == ZERO_BINDING) {
                static const float zero[4] = {0, 0, 0, 1};
                VkSpan sp = vk_transient_copy(zero, 16, 16);
                rd->vb_bufs[s] = sp.buf; rd->vb_offs[s] = sp.off; rd->vb_szs[s] = g_vk.robust2 ? 16 : VK_WHOLE_SIZE;
            } else {
                Range v = d->vbuf[s];
                VkBuffer dbuf;
                VkDeviceSize doff;
                if (v.addr && v.size && guest_direct(v.addr, v.size, &dbuf, &doff)) {
                    VkDeviceSize vsz = g_vk.robust2 ? v.size : VK_WHOLE_SIZE;
                    if (g_direct_limit != ~0ull && (vsz == VK_WHOLE_SIZE || vsz > g_direct_limit)) vsz = g_direct_limit;
                    rd->vb_bufs[s] = dbuf; rd->vb_offs[s] = doff; rd->vb_szs[s] = vsz;
                } else {
                    vb_ok = false;
                    break;
                }
            }
        }
        if (!vb_ok) continue;

        rd->d = d;
        rd->ve = ve;
        rd->pipe = pipe;
        rd->ib = ib;
        rd->icount = icount;
        rd->itype_vk = itype_vk;
        pos_used += d->slots;
        nready++;
    }

    int total_rec = mv_ndraws;
    if (nready == 0) {
        if (reset) mv_prev_n = 0;
        mv_ndraws = 0;
        return;
    }

    static const VkComponentMapping id = {0};
    VkImageView dv = vk_image_view(depth, VK_IMAGE_VIEW_TYPE_2D, depth->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkDescriptorSet set1 = vk_alloc_set(mv_set1_layout);
    VkDescriptorBufferInfo s1bi[2] = {
        {mv_pos_buf[prev_slot], 0, (VkDeviceSize)MV_POS_CAP * 16},
        {mv_pos_buf[cur_slot], 0, (VkDeviceSize)MV_POS_CAP * 16},
    };
    VkWriteDescriptorSet s1wr[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set1, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &s1bi[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set1, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &s1bi[1]},
    };
    vkUpdateDescriptorSets(g_vk.dev, 2, s1wr, 0, NULL);

    vk_gp_mark(cb, "post: tmp_obj_mv (%d draws)", nready);
    VkRenderingAttachmentInfo ca = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = mv_view,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    VkRenderingAttachmentInfo da = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = dv,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_NONE,
    };
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {rw, rh}},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &ca,
        .pDepthAttachment = &da,
    };
    vkCmdBeginRendering(cb, &ri);

    uint32_t cur_pos = 0;
    for (int i = 0; i < nready; i++) {
        const MvReadyDraw *rd = &mv_ready[i];
        const MvDrawRec *d = rd->d;
        if (!mv_bind_vset(cb, d, rd->ve->layout)) continue;

        uint32_t cur_off = cur_pos;
        cur_pos += d->slots;
        uint32_t prev_off = 0, prev_count = 0, flags = 0;
        if (have_prev && !reset) {
            for (int p = 0; p < mv_prev_n; p++) {
                if (mv_prev_map[p].key == d->key) {
                    prev_off = mv_prev_map[p].off;
                    prev_count = mv_prev_map[p].count;
                    flags = 1u;
                    matched++;
                    break;
                }
            }
        }
        if (next_n < MV_MAX_DRAWS)
            mv_next_map[next_n++] = (MvPrevSlot){d->key, cur_off, d->slots};

        uint32_t pc[8] = {cur_off, d->slots, prev_off, prev_count, d->base_vert, d->base_inst, d->vert_stride, flags};
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, rd->pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, rd->ve->layout, 1, 1, &set1, 0, NULL);
        vkCmdPushConstants(cb, rd->ve->layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, pc);
        vkCmdSetViewport(cb, 0, 1, &d->vp);
        vkCmdSetScissor(cb, 0, 1, &d->sc);
        vkCmdSetCullMode(cb, d->cull);
        vkCmdSetFrontFace(cb, d->front_face);
        vkCmdSetPrimitiveTopology(cb, d->topo);
        vkCmdSetPrimitiveRestartEnable(cb, d->prim_restart);
        vkCmdSetDepthBiasEnable(cb, d->depth_bias_on);
        vkCmdSetDepthBias(cb, d->depth_bias[1], d->depth_bias[2], d->depth_bias[0]);
        for (uint32_t sm = d->used_streams & 0x1ffffu; sm; ) {
            int s = __builtin_ctz(sm);
            sm &= sm - 1u;
            vkCmdBindVertexBuffers2(cb, (uint32_t)s, 1, &rd->vb_bufs[s], &rd->vb_offs[s], &rd->vb_szs[s], NULL);
        }
        if (!d->use_index) {
            vkCmdDraw(cb, d->count, d->inst, d->first, d->base_inst);
        } else {
            vkCmdBindIndexBuffer(cb, rd->ib.buf, rd->ib.off, rd->itype_vk);
            vkCmdDrawIndexed(cb, rd->icount, d->inst, 0, d->base_vertex, d->base_inst);
        }
        drawn++;
    }

    vkCmdEndRendering(cb);
    vk_full_barrier(cb);
    vk_external_state_changed();

    if (next_n > 0) memcpy(mv_prev_map, mv_next_map, (size_t)next_n * sizeof mv_prev_map[0]);
    mv_prev_n = next_n;
    mv_slot ^= 1;
    mv_ndraws = 0;

    static int log_on = -1;
    if (log_on < 0) log_on = getenv("XCDE_TMP_LOG") != NULL || getenv("XCDE_TMP_OBJ_MV_LOG") != NULL;
    if (log_on && (fr % 120) == 0) {
        LOG("[tmp] T228 object MV: %d/%d drawn, %d matched prev, %u verts\n", drawn, total_rec, matched, cur_pos);
    }
}
