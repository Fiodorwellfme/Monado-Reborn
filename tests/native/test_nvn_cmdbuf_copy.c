#include <assert.h>
#include <stdio.h>
#include "nvn/cmdbuf.c"

void rt_logf(const char *fmt, ...) { (void)fmt; }
void rt_fatal_trace(void) { abort(); }
void guest_call(Cpu *c, uint64_t address) { (void)c; (void)address; abort(); }

typedef struct {
    uint64_t guest;
    uint64_t storage[512];
} TestBuffer;

static uint64_t call(HostFn f, Cpu *c, TestBuffer *b, uint64_t a, uint64_t v, uint64_t d) {
    memset(c->x, 0, sizeof(uint64_t) * 8);
    c->x[0] = (uintptr_t)&b->guest;
    c->x[1] = a;
    c->x[2] = v;
    c->x[3] = d;
    f(c);
    return c->x[0];
}

static void init(Cpu *c, TestBuffer *b) {
    NvnPool pool = {.storage = (uintptr_t)b->storage, .size = sizeof b->storage};
    const uint64_t guest_pool = (uintptr_t)&pool;
    assert(call(hle_nvnCommandBufferInitialize, c, b, 0, 0, 0));
    call(hle_nvnCommandBufferAddCommandMemory, c, b, (uintptr_t)&guest_pool, 0, pool.size);
    call(hle_nvnCommandBufferBeginRecording, c, b, 0, 0, 0);
}

static const CmdRec *next(const CmdRec *r) {
    return (const CmdRec *)((const unsigned char *)r + r->size);
}

static void test_pitch_is_local_and_captured(void) {
    Cpu cpu = {0};
    TestBuffer a = {0}, b = {0};
    init(&cpu, &a);
    init(&cpu, &b);
    call(hle_nvnCommandBufferSetCopyRowStride, &cpu, &a, 64, 0, 0);
    call(hle_nvnCommandBufferSetCopyImageStride, &cpu, &a, 1024, 0, 0);
    call(hle_nvnCommandBufferSetCopyRowStride, &cpu, &b, 128, 0, 0);
    assert(call(hle_nvnCommandBufferGetCopyRowStride, &cpu, &a, 0, 0, 0) == 64);
    assert(call(hle_nvnCommandBufferGetCopyImageStride, &cpu, &b, 0, 0, 0) == 0);

    call(hle_nvnCommandBufferCopyBufferToTexture, &cpu, &a, 0x1000, 0, 0);
    call(hle_nvnCommandBufferSetCopyRowStride, &cpu, &a, 0, 0, 0);
    call(hle_nvnCommandBufferCopyTextureToBuffer, &cpu, &a, 0, 0, 0);
    call(hle_nvnCommandBufferSetCopyImageStride, &cpu, &a, 0, 0, 0);
    const CmdRec *r = (const CmdRec *)(uintptr_t)call(hle_nvnCommandBufferEndRecording, &cpu, &a, 0, 0, 0);
    assert(r->op == CMD_BARRIER);
    r = next(r);
    assert(r->op == CMD_COPY_BUFFER_TO_TEXTURE && r->x[0] == 0x1000);
    assert(r->x[5] == 64 && r->x[6] == 1024);
    r = next(r);
    assert(r->op == CMD_COPY_TEXTURE_TO_BUFFER);
    assert(r->x[5] == 0 && r->x[6] == 1024);
    assert(next(r)->op == CMD_END);
    call(hle_nvnCommandBufferFinalize, &cpu, &a, 0, 0, 0);
    call(hle_nvnCommandBufferFinalize, &cpu, &b, 0, 0, 0);
}

static void test_copy_commands_snapshots_jumps_calls_and_payload(void) {
    Cpu cpu = {0};
    TestBuffer source = {0}, middle = {0}, dest = {0};
    uint64_t tail[128] = {0};
    init(&cpu, &source);
    init(&cpu, &middle);
    init(&cpu, &dest);
    const uint32_t color[4] = {1, 2, 3, 4};
    call(hle_nvnCommandBufferClearColorui, &cpu, &source, 1, (uintptr_t)color, 15);
    NvnPool pool = {.storage = (uintptr_t)tail, .size = sizeof tail};
    const uint64_t guest_pool = (uintptr_t)&pool;
    call(hle_nvnCommandBufferAddCommandMemory, &cpu, &source, (uintptr_t)&guest_pool, 0, pool.size);
    call(hle_nvnCommandBufferCopyBufferToBuffer, &cpu, &source, 11, 22, 33);
    const uint64_t src_handle = call(hle_nvnCommandBufferEndRecording, &cpu, &source, 0, 0, 0);
    call(hle_nvnCommandBufferCallCommands, &cpu, &middle, 1, (uintptr_t)&src_handle, 0);
    const uint64_t mid_handle = call(hle_nvnCommandBufferEndRecording, &cpu, &middle, 0, 0, 0);
    call(hle_nvnCommandBufferCopyCommands, &cpu, &dest, 1, (uintptr_t)&mid_handle, 0);
    memset(source.storage, 0xa5, sizeof source.storage);
    memset(middle.storage, 0xa5, sizeof middle.storage);
    memset(tail, 0xa5, sizeof tail);

    const CmdRec *r = (const CmdRec *)(uintptr_t)call(hle_nvnCommandBufferEndRecording, &cpu, &dest, 0, 0, 0);
    for (unsigned i = 0; i < 3; i++, r = next(r)) assert(r->op == CMD_BARRIER);
    assert(r->op == CMD_CLEAR_COLOR && r->x[0] == 1 && r->x[2] == 15 && r->x[5] == 2);
    assert(memcmp(r->extra, color, sizeof color) == 0);
    r = next(r);
    assert(r->op == CMD_COPY_BUFFER_TO_BUFFER && r->x[0] == 11 && r->x[1] == 22 && r->x[2] == 33);
    assert(next(r)->op == CMD_END);

    call(hle_nvnCommandBufferFinalize, &cpu, &source, 0, 0, 0);
    call(hle_nvnCommandBufferFinalize, &cpu, &middle, 0, 0, 0);
    call(hle_nvnCommandBufferFinalize, &cpu, &dest, 0, 0, 0);
}

int main(void) {
    test_pitch_is_local_and_captured();
    test_copy_commands_snapshots_jumps_calls_and_payload();
    puts("nvn_cmdbuf_copy: ok");
    return 0;
}
