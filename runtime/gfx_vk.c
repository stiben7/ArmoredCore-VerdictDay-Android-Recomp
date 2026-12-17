// Vulkan 1.3 backend for the RSX state tracker. Runs entirely on the RSX thread.
//
// Coordinates: RSX window space has y pointing down like Vulkan's framebuffer, so row 0 of a target is the top row in guest
// memory, in the image and on the screen.
//
// Work is recorded into batches. A batch has two command buffers: "up" (new textures and cleared new targets) runs before
// "cmd" (everything else, in order). Textures are never written again after their upload: changed contents make a new image.
// Render targets stay in the GENERAL layout, so only memory barriers are needed: one before every render pass and copy.
//
// Env: ACVD_GFX=0 disables the backend; ACVD_DUMP_FRAMES=N writes every N-th presented frame to run/frames/frame_NNNNN.bmp;
// ACVD_DUMP_SHADERS=1 writes generated GLSL to run/shaders/; ACVD_VK_VALIDATE=1 turns the validation layer on;
// ACVD_LIST_TARGET=offset lists the draws into that color target, like the control word "draws".
#include "gfx_vk.h"
#include "rsx_shader.h"
#include "rsx_tex.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <direct.h>
#define plat_mkdir(p) _mkdir(p)
#else
#include <sys/stat.h>
#define plat_mkdir(p) mkdir(p, 0755)
#endif

#define VK_DECL(n) static PFN_##n n;
VK_GLOBAL(VK_DECL) VK_INSTANCE(VK_DECL) VK_DEVICE(VK_DECL)

#define REG(m) rsx_reg[(m) >> 2]
static float REGF(u32 m) { float f; memcpy(&f, &rsx_reg[m >> 2], 4); return f; }
#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) vk_fail(#x, r_); } while (0)
static void vk_fail(const char *what, VkResult r) {
    static u32 n;
    if (n++ < 20) LOGE("[gfx] %.60s: error %d", what, r);
}

static int dump_every, dump_shaders;
static u64 flips;
static u32 epoch = 1;        // bumped whenever the game may have changed textures or vertices it already used

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkPhysicalDevice phys;
static VkDevice dev;
static VkQueue queue;
static u32 qfam;
static VkPhysicalDeviceMemoryProperties memp;
static VkPhysicalDeviceLimits limits;
static int has_bc;
static VkFormat depth_fmt;

// time spent per kind of work since the last report (gfx_prof)
static u64 pt[6], pn[6];     // 0 draw, 1 texture upload, 2 cube copy, 3 image copy, 4 shader build, 5 vertices
static u64 gpu_ns, gpu_n, n_pass, n_pipe;

static u64 fnv(const void *p, size_t n, u64 h) {
    const u8 *b = p;
    while (n--) { h ^= *b++; h *= 1099511628211ull; }
    return h;
}
#define FNV0 1469598103934665603ull

// ---------------------------------------------------------------- memory
static int mem_type(u32 bits, VkMemoryPropertyFlags want) {
    for (u32 k = 0; k < memp.memoryTypeCount; k++)
        if ((bits >> k & 1) && (memp.memoryTypes[k].propertyFlags & want) == want) return (int)k;
    return -1;
}

// images share blocks of 64 MB; each block keeps a sorted list of free ranges
typedef struct { VkDeviceSize off, size; } Range;
typedef struct { VkDeviceMemory mem; u32 type, n, cap; Range *fr; } Block;
static Block *blocks;
static u32 nblocks;
typedef struct { u32 block; VkDeviceSize off, size; } MemRef;
#define BLOCK_SIZE (64ull << 20)

static int mem_take(Block *b, VkDeviceSize size, VkDeviceSize align, MemRef *out) {
    for (u32 k = 0; k < b->n; k++) {
        VkDeviceSize at = (b->fr[k].off + align - 1) & ~(align - 1), end = b->fr[k].off + b->fr[k].size;
        if (at + size > end) continue;
        Range head = {b->fr[k].off, at - b->fr[k].off}, tail = {at + size, end - at - size};
        if (b->n + 1 >= b->cap) { b->cap = b->cap * 2 + 16; b->fr = realloc(b->fr, b->cap * sizeof(Range)); }
        u32 keep = (head.size != 0) + (tail.size != 0);
        memmove(b->fr + k + keep, b->fr + k + 1, (b->n - k - 1) * sizeof(Range));
        if (head.size) b->fr[k++] = head;
        if (tail.size) b->fr[k] = tail;
        b->n += keep - 1;
        out->off = at; out->size = size;
        return 1;
    }
    return 0;
}
static int mem_get(const VkMemoryRequirements *rq, MemRef *out) {
    int type = mem_type(rq->memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type < 0) type = mem_type(rq->memoryTypeBits, 0);
    for (u32 k = 0; k < nblocks; k++)
        if (blocks[k].type == (u32)type && mem_take(&blocks[k], rq->size, rq->alignment, out)) { out->block = k; return 0; }
    VkDeviceSize sz = rq->size > BLOCK_SIZE ? rq->size : BLOCK_SIZE;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, sz, (u32)type};
    Block b = {0};
    if (vkAllocateMemory(dev, &ai, NULL, &b.mem) != VK_SUCCESS) { LOGE("[gfx] out of video memory (%u blocks)", nblocks); return -1; }
    b.type = (u32)type; b.n = 1; b.cap = 16; b.fr = malloc(16 * sizeof(Range));
    b.fr[0] = (Range){0, sz};
    blocks = realloc(blocks, (nblocks + 1) * sizeof(Block));
    blocks[nblocks] = b;
    out->block = nblocks++;
    return mem_take(&blocks[out->block], rq->size, rq->alignment, out) ? 0 : -1;
}
static void mem_put(const MemRef *m) {
    Block *b = &blocks[m->block];
    u32 k = 0;
    while (k < b->n && b->fr[k].off < m->off) k++;
    if (b->n + 1 >= b->cap) { b->cap = b->cap * 2 + 16; b->fr = realloc(b->fr, b->cap * sizeof(Range)); }
    memmove(b->fr + k + 1, b->fr + k, (b->n - k) * sizeof(Range));
    b->fr[k] = (Range){m->off, m->size};
    b->n++;
    // alignment gaps stay in the list as their own ranges, so neighbours always touch
    if (k + 1 < b->n && b->fr[k].off + b->fr[k].size == b->fr[k + 1].off) {
        b->fr[k].size += b->fr[k + 1].size;
        memmove(b->fr + k + 1, b->fr + k + 2, (b->n - k - 2) * sizeof(Range));
        b->n--;
    }
    if (k && b->fr[k - 1].off + b->fr[k - 1].size == b->fr[k].off) {
        b->fr[k - 1].size += b->fr[k].size;
        memmove(b->fr + k, b->fr + k + 1, (b->n - k - 1) * sizeof(Range));
        b->n--;
    }
}

// ---------------------------------------------------------------- batches
typedef struct {
    VkImage img;
    VkImageView view;        // what shaders sample: all levels and faces, depth only for depth targets
    VkImageView rt;          // attachment view (render targets)
    MemRef mem;
    u32 w, h, levels, layers;
    VkFormat fmt;
    VkImageLayout layout;
} Img;

typedef struct { VkBuffer buf; VkDeviceMemory mem; u8 *map; VkDeviceSize size, used; } Chunk;
typedef struct {
    VkCommandPool pool;
    VkCommandBuffer up, cmd;
    VkFence fence;
    int busy;
    VkSemaphore acquired;
    Chunk *ch; u32 nch, cur;
    VkDescriptorPool *dp; u32 ndp, dpcur, dpused;
    Img *dead; u32 ndead, dcap;
    VkQueryPool q;
} Batch;
#define NB 3
static Batch batches[NB], *bt;
static u32 bt_i;
static u64 bt_serial = 1;    // number of the batch being recorded
#define CHUNK (16ull << 20)
#define SETS_PER_POOL 512

static VkDescriptorSetLayout dsl;
static VkPipelineLayout playout;

static int buffer_new(Chunk *c, VkDeviceSize size, VkBufferUsageFlags use, int readback) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = use;
    CHECK(vkCreateBuffer(dev, &bi, NULL, &c->buf));
    VkMemoryRequirements rq;
    vkGetBufferMemoryRequirements(dev, c->buf, &rq);
    VkMemoryPropertyFlags base = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    int t = mem_type(rq.memoryTypeBits, base | (readback ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT));
    if (t < 0) t = mem_type(rq.memoryTypeBits, base);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, (u32)t};
    if (vkAllocateMemory(dev, &ai, NULL, &c->mem) != VK_SUCCESS) {   // a small device-local window can be full
        ai.memoryTypeIndex = (u32)mem_type(rq.memoryTypeBits, base);
        for (u32 k = 0; k < memp.memoryTypeCount; k++)
            if ((rq.memoryTypeBits >> k & 1) && (memp.memoryTypes[k].propertyFlags & (base | 1)) == base) ai.memoryTypeIndex = k;
        CHECK(vkAllocateMemory(dev, &ai, NULL, &c->mem));
    }
    CHECK(vkBindBufferMemory(dev, c->buf, c->mem, 0));
    CHECK(vkMapMemory(dev, c->mem, 0, VK_WHOLE_SIZE, 0, (void **)&c->map));
    c->size = size;
    c->used = 0;
    return 0;
}

typedef struct { VkBuffer buf; VkDeviceSize off; u8 *p; } Slice;
// memory that lives until the batch has run
static Slice ring(VkDeviceSize size, VkDeviceSize align) {
    for (;; bt->cur++) {
        if (bt->cur == bt->nch) {
            bt->ch = realloc(bt->ch, (bt->nch + 1) * sizeof(Chunk));
            buffer_new(&bt->ch[bt->nch], size > CHUNK ? size : CHUNK, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                       VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, 0);
            bt->nch++;
        }
        Chunk *c = &bt->ch[bt->cur];
        VkDeviceSize at = (c->used + align - 1) & ~(align - 1);
        if (at + size > c->size) continue;
        c->used = at + size;
        return (Slice){c->buf, at, c->map + at};
    }
}

static void img_kill_now(Img *i) {
    if (i->view) vkDestroyImageView(dev, i->view, NULL);
    if (i->rt) vkDestroyImageView(dev, i->rt, NULL);
    if (i->img) { vkDestroyImage(dev, i->img, NULL); mem_put(&i->mem); }
}
static void img_retire(Img *i) {   // destroyed when the current batch has run
    if (!i->img) return;
    if (bt->ndead == bt->dcap) { bt->dcap = bt->dcap * 2 + 32; bt->dead = realloc(bt->dead, bt->dcap * sizeof(Img)); }
    bt->dead[bt->ndead++] = *i;
    memset(i, 0, sizeof *i);
}

static void invalidate_state(void);

static void batch_begin(void) {
    bt = &batches[bt_i];
    if (bt->busy) {
        CHECK(vkWaitForFences(dev, 1, &bt->fence, VK_TRUE, 5000000000ull));
        bt->busy = 0;
        u64 t[2];
        if (vkGetQueryPoolResults(dev, bt->q, 0, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] > t[0])
            gpu_ns += (u64)((double)(t[1] - t[0]) * limits.timestampPeriod);
        gpu_n++;
    }
    CHECK(vkResetFences(dev, 1, &bt->fence));
    CHECK(vkResetCommandPool(dev, bt->pool, 0));
    for (u32 k = 0; k < bt->ndead; k++) img_kill_now(&bt->dead[k]);
    bt->ndead = 0;
    for (u32 k = 0; k < bt->nch; k++) bt->ch[k].used = 0;
    bt->cur = 0;
    for (u32 k = 0; k < bt->ndp; k++) CHECK(vkResetDescriptorPool(dev, bt->dp[k], 0));
    bt->dpcur = bt->dpused = 0;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHECK(vkBeginCommandBuffer(bt->up, &bi));
    CHECK(vkBeginCommandBuffer(bt->cmd, &bi));
    vkCmdResetQueryPool(bt->up, bt->q, 0, 2);
    vkCmdWriteTimestamp(bt->up, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, bt->q, 0);
    invalidate_state();
}

static void end_pass(void);

static void batch_submit(VkSemaphore wait, VkSemaphore signal) {
    end_pass();
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                          VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    vkCmdPipelineBarrier(bt->up, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    vkCmdWriteTimestamp(bt->cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, bt->q, 1);
    CHECK(vkEndCommandBuffer(bt->up));
    CHECK(vkEndCommandBuffer(bt->cmd));
    VkCommandBuffer cb[2] = {bt->up, bt->cmd};
    VkPipelineStageFlags st = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 2;
    si.pCommandBuffers = cb;
    if (wait) { si.waitSemaphoreCount = 1; si.pWaitSemaphores = &wait; si.pWaitDstStageMask = &st; }
    if (signal) { si.signalSemaphoreCount = 1; si.pSignalSemaphores = &signal; }
    CHECK(vkQueueSubmit(queue, 1, &si, bt->fence));
    bt->busy = 1;
}
static void batch_next(void) { bt_i = (bt_i + 1) % NB; bt_serial++; batch_begin(); }

// everything recorded so far has run when this returns
static void gpu_finish(void) {
    batch_submit(VK_NULL_HANDLE, VK_NULL_HANDLE);
    CHECK(vkWaitForFences(dev, 1, &bt->fence, VK_TRUE, 5000000000ull));
    batch_next();
}

// order everything before against everything after, between passes and copies
static void barrier(void) {
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                          VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    VkPipelineStageFlags st = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                              VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    vkCmdPipelineBarrier(bt->cmd, st, st, 0, 1, &mb, 0, NULL, 0, NULL);
}

// ---------------------------------------------------------------- images
static int is_depth(VkFormat f) { return f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT; }

static void img_layout(VkCommandBuffer c, Img *i, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = from == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = i->img;
    b.subresourceRange = (VkImageSubresourceRange){is_depth(i->fmt) ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
                                                   0, i->levels, 0, i->layers};
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    i->layout = to;
}

static int img_new(Img *i, VkFormat fmt, u32 w, u32 h, u32 levels, int cube, VkImageUsageFlags use, const VkComponentMapping *map) {
    memset(i, 0, sizeof *i);
    i->w = w; i->h = h; i->levels = levels; i->layers = cube ? 6 : 1; i->fmt = fmt;
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = (VkExtent3D){w, h, 1};
    ci.mipLevels = levels;
    ci.arrayLayers = i->layers;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = use;
    if (vkCreateImage(dev, &ci, NULL, &i->img) != VK_SUCCESS) { memset(i, 0, sizeof *i); vk_fail("vkCreateImage", -1); return -1; }
    VkMemoryRequirements rq;
    vkGetImageMemoryRequirements(dev, i->img, &rq);
    if (mem_get(&rq, &i->mem)) { vkDestroyImage(dev, i->img, NULL); memset(i, 0, sizeof *i); return -1; }
    CHECK(vkBindImageMemory(dev, i->img, blocks[i->mem.block].mem, i->mem.off));
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = i->img;
    vi.viewType = cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    if (map) vi.components = *map;
    vi.subresourceRange = (VkImageSubresourceRange){is_depth(fmt) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, i->layers};
    CHECK(vkCreateImageView(dev, &vi, NULL, &i->view));
    if (use & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
        if (is_depth(fmt)) vi.subresourceRange.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
        CHECK(vkCreateImageView(dev, &vi, NULL, &i->rt));
    }
    return 0;
}

static u32 px_size(VkFormat f) { return f == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : f == VK_FORMAT_R32G32B32A32_SFLOAT ? 16 : 4; }

// read part of a color image back; waits for the GPU. The result is valid until the next call.
static const u8 *img_read(Img *i, u32 layer, u32 x, u32 y, u32 w, u32 h) {
    static Chunk rb;
    VkDeviceSize need = (VkDeviceSize)w * h * px_size(i->fmt);
    if (rb.size < need) {
        if (rb.buf) { gpu_finish(); vkDestroyBuffer(dev, rb.buf, NULL); vkFreeMemory(dev, rb.mem, NULL); }
        buffer_new(&rb, need < (4u << 20) ? 4u << 20 : need, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1);
    }
    end_pass();
    barrier();
    VkBufferImageCopy c = {0};
    c.imageSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1};
    c.imageOffset = (VkOffset3D){(s32)x, (s32)y, 0};
    c.imageExtent = (VkExtent3D){w, h, 1};
    vkCmdCopyImageToBuffer(bt->cmd, i->img, i->layout, rb.buf, 1, &c);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(bt->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    gpu_finish();
    return rb.map;
}

// ---------------------------------------------------------------- render targets
typedef struct {
    u32 off, w, h, fmt;      // off: offset, | 1 << 31 in main memory; fmt: RSX color format (or 0x100 | depth format for depth surfaces)
    Img im;
    u64 used;
    u32 pitch;               // in guest memory; 0 = swizzled
    int dirty;               // in main memory and drawn to since gfx_sync
    u64 mem;                 // color: surf_mem() when it was drawn
    u32 mem_epoch;           // the last epoch in which mem was compared
} Surf;
static int any_dirty;
#define MAX_SURF 512         // reflection cubes are drawn once and used for minutes: do not let them fall out
static Surf surfs[MAX_SURF];
static u64 use_clock;
static u32 surf_gen = 1;     // bumped when a target is created, dropped or drawn to in a new pass

// the render pass being recorded; "open" between vkCmdBeginRendering and vkCmdEndRendering
static struct {
    Surf *c[4], *z;
    u32 n, w, h;
    int open, wrote_c, wrote_z;
    int clear_c, clear_z, clear_s;   // clears to do when the pass opens
    VkClearValue cv, zv;
} rp;

// Rendering never reaches guest video memory here, so when the memory below a target changes, the game has loaded
// something else there and the target is gone.
static u64 surf_mem(const Surf *s) {
    u64 sum = FNV0;
    u32 ea = rsx_ea(s->off >> 31, s->off & 0x7FFFFFFF), bpp = s->fmt == 0xB ? 8 : s->fmt == 0xC ? 16 : 4, pitch = s->pitch ? s->pitch : s->w * bpp;
    for (u32 k = 0; k < 64; k++) { sum ^= rd32(ea + (s->h * k / 64) * pitch + (s->w * ((k * 37) & 63) / 64) * bpp); sum *= 1099511628211ull; }
    return sum;
}

static void surf_drop(Surf *s) {
    if (rp.z == s || rp.c[0] == s || rp.c[1] == s || rp.c[2] == s || rp.c[3] == s) { end_pass(); memset(&rp, 0, sizeof rp); }
    img_retire(&s->im);
    memset(s, 0, sizeof *s);
    surf_gen++;
}

static VkFormat surf_vkfmt(u32 fmt) {
    if (fmt & 0x100) return depth_fmt;
    return fmt == 0xB ? VK_FORMAT_R16G16B16A16_SFLOAT : fmt == 0xC || fmt == 0xD ? VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
}

static Surf *surf_get(u32 off, u32 w, u32 h, u32 fmt) {
    Surf *hit = NULL, *lru = NULL;
    for (int k = 0; k < MAX_SURF; k++) {
        Surf *s = &surfs[k];
        if (s->im.img && s->off == off && s->fmt == fmt && s->w == w && s->h == h) { hit = s; break; }
        if (!lru || (lru->im.img && (!s->im.img || s->used < lru->used))) lru = s;
    }
    if (!hit) {
        if (lru->im.img) surf_drop(lru);
        hit = lru;
        memset(hit, 0, sizeof *hit);
        hit->off = off; hit->w = w; hit->h = h; hit->fmt = fmt;
        VkImageUsageFlags use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                (fmt & 0x100 ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        if (img_new(&hit->im, surf_vkfmt(fmt), w, h, 1, 0, use, NULL)) return NULL;
        img_layout(bt->up, &hit->im, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        if (fmt & 0x100) {
            VkClearDepthStencilValue v = {1.0f, 0};
            VkImageSubresourceRange r = {VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
            vkCmdClearDepthStencilImage(bt->up, hit->im.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
        } else {
            VkClearColorValue v = {{0}};
            VkImageSubresourceRange r = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(bt->up, hit->im.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
        }
        surf_gen++;
        LOGI("[gfx] surface %s @0x%x %ux%u fmt 0x%x%s", fmt & 0x100 ? "depth" : "color", off & 0x7FFFFFFF, w, h, fmt, off >> 31 ? " in main memory" : "");
    }
    hit->used = ++use_clock;
    return hit;
}

// the game reuses one address for targets of several sizes: prefer the size asked for, then the one drawn last
static Surf *surf_find(u32 off, u32 depth, u32 w, u32 h) {
    Surf *best = NULL;
    int fit = 0;
    for (int k = 0; k < MAX_SURF; k++) {
        Surf *s = &surfs[k];
        if (s->off != off || !s->im.img || (s->fmt & 0x100) != depth) continue;
        if (!depth && s->mem_epoch != epoch) {
            s->mem_epoch = epoch;
            if (s->mem != surf_mem(s)) {
                static u32 n;
                if (n++ < 20) LOGI("[gfx] surface 0x%x %ux%u dropped, its memory was written", s->off, s->w, s->h);
                surf_drop(s);
                continue;
            }
        }
        int m = s->w == w && s->h == h;
        if (!best || m > fit || (m == fit && s->used > best->used)) { best = s; fit = m; }
    }
    return best;
}

static void end_pass(void) {
    void open_pass(void);
    if (!rp.open && (rp.clear_c || rp.clear_z || rp.clear_s)) open_pass();   // cleared but never drawn to
    if (rp.open) vkCmdEndRendering(bt->cmd);
    rp.open = rp.wrote_c = rp.wrote_z = 0;
}

void open_pass(void) {
    if (rp.open) return;
    barrier();
    VkRenderingAttachmentInfo c[4], z = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, st;
    for (u32 k = 0; k < rp.n; k++) {
        c[k] = (VkRenderingAttachmentInfo){VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        c[k].imageView = rp.c[k]->im.rt;
        c[k].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        c[k].loadOp = rp.clear_c ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        c[k].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        c[k].clearValue = rp.cv;
    }
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.extent = (VkExtent2D){rp.w, rp.h};
    ri.layerCount = 1;
    ri.colorAttachmentCount = rp.n;
    ri.pColorAttachments = c;
    if (rp.z) {
        z.imageView = rp.z->im.rt;
        z.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        z.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        z.clearValue = rp.zv;
        st = z;
        z.loadOp = rp.clear_z ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        st.loadOp = rp.clear_s ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        ri.pDepthAttachment = &z;
        ri.pStencilAttachment = &st;
    }
    vkCmdBeginRendering(bt->cmd, &ri);
    rp.open = 1;
    rp.wrote_c = rp.clear_c;
    rp.wrote_z = rp.clear_z || rp.clear_s;
    rp.clear_c = rp.clear_z = rp.clear_s = 0;
    n_pass++;
}

// texture unit state: fragment shaders are translated per sampler kind (2D, cube, depth buffer read as a color)
static int unit_on(u32 u) {
    u32 b = NV4097_SET_TEXTURE_OFFSET + 0x20 * u;
    return REG(b + 0xC) >> 31 && REG(b + 0x18) >> 16 && REG(b + 0x18) & 0xFFFF;
}
static int unit_cube(u32 u) { return unit_on(u) && REG(NV4097_SET_TEXTURE_OFFSET + 0x20 * u + 4) & 4; }
static Surf *unit_depth(u32 u) {
    u32 b = NV4097_SET_TEXTURE_OFFSET + 0x20 * u, fr = REG(b + 4), off = REG(b) & 0x7FFFFFFF, r = REG(b + 0x18);
    if (!unit_on(u) || (fr & 3) != 1 || (fr & 4) || ((fr >> 8) & 0x9F) != 0x85) return NULL;
    Surf *z = surf_find(off, 0x100, r >> 16, r & 0xFFFF), *c = z ? surf_find(off, 0, r >> 16, r & 0xFFFF) : NULL;
    return z && (!c || z->used > c->used) ? z : NULL;
}

void gfx_prof(void) {
    LOGW("[prof]   draws %llu in %llu ms (textures %llu in %llu ms, cube faces %llu, %llu shaders and %llu pipelines in %llu ms, %llu k vertices), "
         "image copies %llu in %llu ms, %llu passes, GPU %llu ms in %llu batches",
         (unsigned long long)pn[0], (unsigned long long)pt[0] / 1000, (unsigned long long)pn[1], (unsigned long long)pt[1] / 1000,
         (unsigned long long)pn[2], (unsigned long long)pn[4], (unsigned long long)n_pipe, (unsigned long long)pt[4] / 1000,
         (unsigned long long)pn[5] / 1000, (unsigned long long)pn[3], (unsigned long long)pt[3] / 1000,
         (unsigned long long)n_pass, (unsigned long long)gpu_ns / 1000000, (unsigned long long)gpu_n);
    memset(pt, 0, sizeof pt); memset(pn, 0, sizeof pn);
    gpu_ns = gpu_n = n_pass = n_pipe = 0;
}

// select the render targets described by the surface registers; returns 0 if nothing can be drawn
static int bind_targets(void) {
    static u32 last[16], last_gen;
    u32 fmt = REG(NV4097_SET_SURFACE_FORMAT);
    u32 w = REG(NV4097_SET_SURFACE_CLIP_HORIZONTAL) >> 16, h = REG(NV4097_SET_SURFACE_CLIP_VERTICAL) >> 16;
    static const u32 offreg[4] = {NV4097_SET_SURFACE_COLOR_AOFFSET, NV4097_SET_SURFACE_COLOR_BOFFSET,
                                  NV4097_SET_SURFACE_COLOR_COFFSET, NV4097_SET_SURFACE_COLOR_DOFFSET};
    static const u32 preg[4] = {NV4097_SET_SURFACE_PITCH_A, NV4097_SET_SURFACE_PITCH_B, NV4097_SET_SURFACE_PITCH_C, NV4097_SET_SURFACE_PITCH_D};
    static const u32 dreg[4] = {NV4097_SET_CONTEXT_DMA_COLOR_A, NV4097_SET_CONTEXT_DMA_COLOR_B,
                                NV4097_SET_CONTEXT_DMA_COLOR_C, NV4097_SET_CONTEXT_DMA_COLOR_D};
    u32 tgt = REG(NV4097_SET_SURFACE_COLOR_TARGET), now[16] = {fmt, w, h, tgt, REG(NV4097_SET_SURFACE_ZETA_OFFSET)};
    for (int k = 0; k < 4; k++) { now[5 + k] = REG(offreg[k]) | REG(dreg[k]) << 31; now[9 + k] = REG(preg[k]); }
    if (rp.w && last_gen == surf_gen && !memcmp(now, last, sizeof now)) {
        if (rp.n && rp.c[0]->off >> 31) rp.c[0]->dirty = any_dirty = 1;
        return 1;
    }
    if (!w || !h || w > 4096 || h > 4096) return 0;
    u32 cfmt = fmt & 0x1F, zfmt = (fmt >> 5) & 7, list[4], n = 0;
    switch (tgt) {
    case 1: list[n++] = 0; break;
    case 2: list[n++] = 1; break;
    case 0x13: list[n++] = 0; list[n++] = 1; break;
    case 0x17: list[n++] = 0; list[n++] = 1; list[n++] = 2; break;
    case 0x1F: list[n++] = 0; list[n++] = 1; list[n++] = 2; list[n++] = 3; break;
    default: break;
    }
    if (!n && !zfmt) return 0;
    Surf *c[4] = {0}, *z = NULL;
    for (u32 k = 0; k < n; k++) {
        u32 loc = REG(dreg[list[k]]) & 1;   // 0xFEED0001 = main memory
        Surf *s = c[k] = surf_get(REG(offreg[list[k]]) | loc << 31, w, h, cfmt);
        if (!s) return 0;
        s->pitch = ((fmt >> 8) & 15) == 2 ? 0 : REG(preg[list[k]]);
        if (loc) s->dirty = any_dirty = 1;
        s->mem = surf_mem(s);
        s->mem_epoch = epoch;
    }
    if (zfmt && !(z = surf_get(REG(NV4097_SET_SURFACE_ZETA_OFFSET), w, h, 0x100 | zfmt))) return 0;
    if (memcmp(c, rp.c, sizeof c) || z != rp.z || w != rp.w || h != rp.h) {
        end_pass();
        memset(&rp, 0, sizeof rp);
        memcpy(rp.c, c, sizeof c);
        rp.z = z; rp.n = n; rp.w = w; rp.h = h;
        surf_gen++;
    }
    memcpy(last, now, sizeof now);
    last_gen = surf_gen;
    return 1;
}

static VkRect2D scissor(void) {
    u32 sh = REG(NV4097_SET_SCISSOR_HORIZONTAL), sv = REG(NV4097_SET_SCISSOR_VERTICAL);
    u32 vh = REG(NV4097_SET_VIEWPORT_HORIZONTAL), vv = REG(NV4097_SET_VIEWPORT_VERTICAL);
    int x0 = sh & 0xFFFF, x1 = x0 + (int)(sh >> 16), y0 = sv & 0xFFFF, y1 = y0 + (int)(sv >> 16);
    int vx = vh & 0xFFFF, vw = vh >> 16, vy = vv & 0xFFFF, vhh = vv >> 16;
    if (vw && vhh) {   // the viewport rectangle also clips
        if (vx > x0) x0 = vx;
        if (vy > y0) y0 = vy;
        if (vx + vw < x1) x1 = vx + vw;
        if (vy + vhh < y1) y1 = vy + vhh;
    }
    if (x1 > (int)rp.w) x1 = (int)rp.w;
    if (y1 > (int)rp.h) y1 = (int)rp.h;
    if (x1 < x0 || y1 < y0) return (VkRect2D){{0, 0}, {0, 0}};
    return (VkRect2D){{x0, y0}, {(u32)(x1 - x0), (u32)(y1 - y0)}};
}

volatile int gfx_list;
static u32 list_target;
static int listing(void) { return gfx_list == 2 || (list_target && REG(NV4097_SET_SURFACE_COLOR_AOFFSET) == list_target); }

static void fill_rect(VkRect2D r, u32 cmask, const float col[4]);

void gfx_clear(u32 mask) {
    if (listing()) LOGW("[draw] clear mask 0x%x color 0x%x target 0x%x", mask, REG(NV4097_SET_COLOR_CLEAR_VALUE), REG(NV4097_SET_SURFACE_COLOR_AOFFSET));
    if (!bind_targets()) return;
    VkRect2D r = scissor();
    if (!r.extent.width || !r.extent.height) return;
    int full = r.extent.width == rp.w && r.extent.height == rp.h;
    u32 cc = REG(NV4097_SET_COLOR_CLEAR_VALUE), z = REG(NV4097_SET_ZSTENCIL_CLEAR_VALUE), zfmt = (REG(NV4097_SET_SURFACE_FORMAT) >> 5) & 7;
    float col[4] = {((cc >> 16) & 255) / 255.0f, ((cc >> 8) & 255) / 255.0f, (cc & 255) / 255.0f, (cc >> 24) / 255.0f};
    int dc = rp.n && (mask & 0xF0) == 0xF0, dz = rp.z && (mask & 1), ds = rp.z && (mask & 2) && zfmt == 2;
    float d = zfmt == 1 ? (z & 0xFFFF) / 65535.0f : (z >> 8) / 16777215.0f;
    if (rp.open && full && !rp.wrote_c && !rp.wrote_z) end_pass();
    if (!rp.open && full) {   // becomes the load operation of the pass
        if (dc) { rp.clear_c = 1; memcpy(rp.cv.color.float32, col, sizeof col); }
        if (dz) { rp.clear_z = 1; rp.zv.depthStencil.depth = d; }
        if (ds) { rp.clear_s = 1; rp.zv.depthStencil.stencil = z & 0xFF; }
        dz = ds = 0;
        if (dc) return;
    }
    if (dc || dz || ds) {
        open_pass();
        VkClearAttachment a[5];
        u32 n = 0;
        for (u32 k = 0; dc && k < rp.n; k++) {
            a[n] = (VkClearAttachment){VK_IMAGE_ASPECT_COLOR_BIT, k};
            memcpy(a[n++].clearValue.color.float32, col, sizeof col);
        }
        if (dz || ds) {
            a[n] = (VkClearAttachment){(dz ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (ds ? VK_IMAGE_ASPECT_STENCIL_BIT : 0), 0};
            a[n++].clearValue.depthStencil = (VkClearDepthStencilValue){d, z & 0xFF};
        }
        VkClearRect cr = {r, 0, 1};
        vkCmdClearAttachments(bt->cmd, n, a, 1, &cr);
        rp.wrote_c |= dc;
        rp.wrote_z |= dz || ds;
    }
    if (!dc && rp.n && (mask & 0xF0)) fill_rect(r, (mask >> 4) & 15, col);   // some channels only
}

// ---------------------------------------------------------------- shaders
typedef struct {
    u64 vkey, fkey;
    VkShaderModule vs, fs;   // 0 = failed
    int used;
    FPInfo *fp;
    u32 vp_inputs;
} Prog;
#define PROG_SLOTS 4096
static Prog progs[PROG_SLOTS];
static u32 prog_gen = 1;

static char vsrc[1 << 18], fsrc[1 << 18];

static VkShaderModule compile(int stage, const char *body, const char *tag) {
    static char src[(1 << 18) + 64];
    const char *ext = stage ? "frag" : "vert";
    snprintf(src, sizeof src, "#version 450\n%s", body);
    char path[128], log[2048] = "";
    if (dump_shaders) {
        snprintf(path, sizeof path, "run/shaders/%s.%s", tag, ext);
        FILE *f = fopen(path, "wb");
        if (f) { fputs(src, f); fclose(f); }
    }
    // SPIR-V from earlier runs
    size_t words = 0;
    unsigned int *spv = NULL;
    snprintf(path, sizeof path, "run/spirv/%016llx.spv", (unsigned long long)fnv(src, strlen(src), FNV0 + stage));
    FILE *f = fopen(path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n > 20 && !(n & 3)) { spv = malloc(n); words = n / 4; if (fread(spv, 1, n, f) != (size_t)n || spv[0] != 0x07230203) { free(spv); spv = NULL; } }
        fclose(f);
    }
    if (!spv) {
        spv = glsl_to_spirv(stage, src, &words, log, sizeof log);
        if (!spv) {
            LOGW("[gfx] shader %s.%s failed to compile: %s", tag, ext, log);
            snprintf(path, sizeof path, "run/shaders/%s.%s", tag, ext);
            if ((f = fopen(path, "wb"))) { fputs(src, f); fclose(f); }
            return VK_NULL_HANDLE;
        }
        if ((f = fopen(path, "wb"))) { fwrite(spv, 4, words, f); fclose(f); }
    }
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, words * 4, spv};
    VkShaderModule m = VK_NULL_HANDLE;
    CHECK(vkCreateShaderModule(dev, &ci, NULL, &m));
    free(spv);
    return m;
}

// Shader debugging, control word "fpedit": build all programs again. run/edit_<fkey>.txt holds GLSL that is put into that
// fragment program: "@N" on the first line = before slot N, otherwise after the whole program.
volatile int gfx_fpedit;
static void edit_fs(u64 fkey) {
    char path[64], txt[4096];
    snprintf(path, sizeof path, "run/edit_%016llx.txt", (unsigned long long)fkey);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    size_t n = fread(txt, 1, sizeof txt - 2, f), m;
    fclose(f);
    txt[n] = '\n'; txt[n + 1] = 0;
    char mark[32] = "  prog();\n", *at, *t = txt;
    if (*t == '@') { snprintf(mark, sizeof mark, "  // slot %d:", atoi(t + 1)); t = strchr(t, '\n') + 1; }
    if (!(at = strstr(fsrc, mark))) { LOGW("[gfx] %s: no place \"%s\"", path, mark); return; }
    if (*txt != '@') at += strlen(mark);
    m = strlen(t);
    if (strlen(fsrc) + m + 1 > sizeof fsrc) return;
    memmove(at + m, at, strlen(at) + 1);
    memcpy(at, t, m);
    LOGW("[gfx] %s used", path);
}

static void pipes_clear(void);

static Prog *get_program(void) {
    if (gfx_fpedit) {
        gfx_fpedit = 0;
        gpu_finish();
        pipes_clear();
        for (u32 k = 0; k < PROG_SLOTS; k++) {
            if (progs[k].vs) vkDestroyShaderModule(dev, progs[k].vs, NULL);
            if (progs[k].fs) vkDestroyShaderModule(dev, progs[k].fs, NULL);
            free(progs[k].fp);
        }
        memset(progs, 0, sizeof progs);
        prog_gen++;
    }
    // vertex program key: start + the words up to the first end bit
    static u32 vgen, vstart = ~0u, vend;
    static u64 vk;
    u32 start = REG(NV4097_SET_TRANSFORM_PROGRAM_START) & 511;
    if (vstart != start || vgen != rsx_vp_ucode_gen) {
        vend = start;
        while (vend < 511 && !(rsx_vp_ucode[vend * 4 + 3] & 1)) vend++;
        vk = fnv(&rsx_vp_ucode[start * 4], (vend - start + 1) * 16, FNV0 ^ start);
        vstart = start; vgen = rsx_vp_ucode_gen;
    }
    // fragment program: hashing it is costly, so remember the result per address until the game may have changed it
    static struct { u32 fea, epoch, mask; u64 hash; } fc[1024];
    static FPInfo fi;
    u32 sp = REG(NV4097_SET_SHADER_PROGRAM), fea = rsx_ea((sp & 3) - 1, sp & ~3u), ctrl = REG(NV4097_SET_SHADER_CONTROL), fs = (fea >> 6) & 1023;
    if (fc[fs].fea != fea || fc[fs].epoch != epoch) {
        if (rsx_fp_scan(fea, &fi)) return NULL;
        fc[fs].fea = fea; fc[fs].epoch = epoch; fc[fs].mask = fi.tex_mask; fc[fs].hash = fi.hash;
    }
    u64 dims = 0;
    for (u32 u = 0; u < 16; u++)
        if (fc[fs].mask >> u & 1) dims |= unit_cube(u) ? 1ull << (32 + u) : unit_depth(u) ? 1ull << (48 + u) : 0;
    u64 fkey = (fc[fs].hash ^ ((u64)(ctrl & 0x4E) << 56)) + (dims >> 32) * 0x9E3779B97F4A7C15ull;
    u32 slot = (u32)((vk * 31 + fkey) % PROG_SLOTS);
    for (u32 k = 0; k < PROG_SLOTS; k++) {
        Prog *p = &progs[(slot + k) % PROG_SLOTS];
        if (p->used && p->vkey == vk && p->fkey == fkey) return p->fs ? p : NULL;
        if (p->used) continue;
        p->used = 1; p->vkey = vk; p->fkey = fkey;
        p->fp = malloc(sizeof(FPInfo));
        char tag[64];
        snprintf(tag, sizeof tag, "%016llx_%016llx", (unsigned long long)vk, (unsigned long long)fkey);
        u32 ninsn;
        u64 t0 = plat_usec();
        if (rsx_vp_translate(rsx_vp_ucode, start, vsrc, sizeof vsrc, &p->vp_inputs, &ninsn) ||
            rsx_fp_translate(fea, ctrl, dims, fsrc, sizeof fsrc, p->fp)) {
            LOGW("[gfx] shader translation overflow (%s)", tag);
            return NULL;
        }
        if (dump_shaders) edit_fs(fkey);
        if (rsx_split_regs(vsrc, sizeof vsrc) || rsx_split_regs(fsrc, sizeof fsrc)) { LOGW("[gfx] shader registers (%s)", tag); return NULL; }
        p->vs = compile(0, vsrc, tag);
        p->fs = compile(1, fsrc, tag);
        if (!p->vs) p->fs = VK_NULL_HANDLE;
        pt[4] += plat_usec() - t0; pn[4]++;
        static int nprog;
        LOGI("[gfx] program %d: vp %u insns @%u, fp %u bytes, %u consts, tex 0x%x", ++nprog, ninsn, start, p->fp->size, p->fp->nconst, p->fp->tex_mask);
        return p->fs ? p : NULL;
    }
    return NULL;
}

// ---------------------------------------------------------------- pipelines
enum { VF_NONE, VF_F1, VF_F2, VF_F3, VF_F4, VF_S2, VF_S4, VF_H2, VF_H4, VF_B4, VF_CONST };
static const struct { VkFormat f; u32 size; } vfmts[] = {
    {0, 0}, {VK_FORMAT_R32_SFLOAT, 4}, {VK_FORMAT_R32G32_SFLOAT, 8}, {VK_FORMAT_R32G32B32_SFLOAT, 12}, {VK_FORMAT_R32G32B32A32_SFLOAT, 16},
    {VK_FORMAT_R16G16_SNORM, 4}, {VK_FORMAT_R16G16B16A16_SNORM, 8}, {VK_FORMAT_R16G16_SFLOAT, 4}, {VK_FORMAT_R16G16B16A16_SFLOAT, 8},
    {VK_FORMAT_R8G8B8A8_UNORM, 4}, {VK_FORMAT_R32G32B32A32_SFLOAT, 0}};
typedef struct {
    VkShaderModule vs, fs;
    u8 vf[16];
    VkFormat cfmt, zfmt;
    u32 sf, df, eq;          // blend factors and equations, 0 = off
    u8 topo, n, cmask, pad[5];
} PKey;
typedef struct { PKey k; VkPipeline p; int used; } Pipe;
#define PIPE_SLOTS 8192
static Pipe pipes[PIPE_SLOTS];
static VkPipelineCache pcache;
static u64 pcache_new;       // flip of the last new pipeline, 0 = all saved

static void pipes_clear(void) {
    for (u32 k = 0; k < PIPE_SLOTS; k++) if (pipes[k].p) vkDestroyPipeline(dev, pipes[k].p, NULL);
    memset(pipes, 0, sizeof pipes);
}

static VkBlendFactor blend_factor(u32 f) {
    switch (f) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 0x300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
    }
}
static VkBlendOp blend_op(u32 e) {
    switch (e) {
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkPipeline get_pipeline(const PKey *key) {
    u32 slot = (u32)(fnv(key, sizeof *key, FNV0) % PIPE_SLOTS);
    Pipe *e = NULL;
    for (u32 k = 0; k < PIPE_SLOTS; k++) {
        e = &pipes[(slot + k) % PIPE_SLOTS];
        if (!e->used) break;
        if (!memcmp(&e->k, key, sizeof *key)) return e->p;
    }
    u64 t0 = plat_usec();
    VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = key->vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = key->fs; st[1].pName = "main";
    VkVertexInputBindingDescription vb[16];
    VkVertexInputAttributeDescription va[16];
    u32 nv = 0;
    for (u32 k = 0; k < 16; k++) {
        if (!key->vf[k]) continue;
        vb[nv] = (VkVertexInputBindingDescription){nv, vfmts[key->vf[k]].size, VK_VERTEX_INPUT_RATE_VERTEX};
        va[nv] = (VkVertexInputAttributeDescription){k, nv, vfmts[key->vf[k]].f, 0};
        nv++;
    }
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, nv, vb, nv, va};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, (VkPrimitiveTopology)key->topo};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState ba[4];
    memset(ba, 0, sizeof ba);
    VkFormat cf[4];
    for (u32 k = 0; k < key->n; k++) {
        cf[k] = key->cfmt;
        ba[k].colorWriteMask = key->cmask;
        if (!key->eq) continue;
        ba[k].blendEnable = VK_TRUE;
        ba[k].srcColorBlendFactor = blend_factor(key->sf & 0xFFFF); ba[k].srcAlphaBlendFactor = blend_factor(key->sf >> 16);
        ba[k].dstColorBlendFactor = blend_factor(key->df & 0xFFFF); ba[k].dstAlphaBlendFactor = blend_factor(key->df >> 16);
        ba[k].colorBlendOp = blend_op(key->eq & 0xFFFF); ba[k].alphaBlendOp = blend_op(key->eq >> 16);
    }
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = key->n;
    cb.pAttachments = ba;
    static const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_CULL_MODE,
        VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
        VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, sizeof dyn / sizeof *dyn, dyn};
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = key->n;
    ri.pColorAttachmentFormats = cf;
    ri.depthAttachmentFormat = ri.stencilAttachmentFormat = key->zfmt;
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
    ci.stageCount = 2; ci.pStages = st;
    ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia; ci.pViewportState = &vp; ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms; ci.pDepthStencilState = &ds; ci.pColorBlendState = &cb; ci.pDynamicState = &dy;
    ci.layout = playout;
    e->used = 1;
    e->k = *key;
    e->p = VK_NULL_HANDLE;
    CHECK(vkCreateGraphicsPipelines(dev, pcache, 1, &ci, NULL, &e->p));
    pt[4] += plat_usec() - t0;
    n_pipe++;
    pcache_new = flips + 1;
    return e->p;
}

static void pcache_save(void) {
    size_t n = 0;
    if (vkGetPipelineCacheData(dev, pcache, &n, NULL) != VK_SUCCESS || !n) return;
    void *d = malloc(n);
    if (vkGetPipelineCacheData(dev, pcache, &n, d) == VK_SUCCESS) {
        FILE *f = fopen("run/pipelines.tmp", "wb");
        if (f) {
            int ok = fwrite(d, 1, n, f) == n;
            fclose(f);
            if (ok) { remove("run/pipelines.bin"); rename("run/pipelines.tmp", "run/pipelines.bin"); }
        }
    }
    free(d);
}

// state already set in the command buffer
static struct { VkPipeline pipe; u32 dyn[12]; int valid; VkDescriptorSet set; u32 off[2]; VkRect2D sc; u32 vw, vh; } cs;
static VkDescriptorSet cur_set;
static u32 cur_mask;
static VkBuffer cur_ub[2];
static VkImageView cur_view[16];
static VkSampler cur_smp[16];
static Slice vc_slice;
static u32 vc_gen;

static void invalidate_state(void) {
    memset(&cs, 0, sizeof cs);
    cur_set = VK_NULL_HANDLE;
    vc_gen = rsx_vp_const_gen - 1;
}

static void set_area(VkRect2D sc) {
    if (cs.vw != rp.w || cs.vh != rp.h) {
        VkViewport v = {0, 0, (float)rp.w, (float)rp.h, 0, 1};
        vkCmdSetViewport(bt->cmd, 0, 1, &v);
        cs.vw = rp.w; cs.vh = rp.h;
    }
    if (memcmp(&sc, &cs.sc, sizeof sc)) { vkCmdSetScissor(bt->cmd, 0, 1, &sc); cs.sc = sc; }
}

static VkStencilOp stencil_op(u32 o) {
    switch (o) {
    case 0: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

// everything that is not part of the pipeline
static void set_dynamic(void) {
    u32 ff = REG(NV4097_SET_FRONT_FACE), zf = REG(NV4097_SET_DEPTH_FUNC), cull = REG(NV4097_SET_CULL_FACE);
    int st = rp.z && REG(NV4097_SET_STENCIL_TEST_ENABLE);
    u32 d[12] = {REG(NV4097_SET_CULL_FACE_ENABLE) ? cull == 0x404 ? VK_CULL_MODE_FRONT_BIT : cull == 0x408 ? VK_CULL_MODE_FRONT_AND_BACK : VK_CULL_MODE_BACK_BIT : 0,
                 ff == 0x900 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE,
                 rp.z && REG(NV4097_SET_DEPTH_TEST_ENABLE) != 0, REG(NV4097_SET_DEPTH_MASK) != 0, zf ? zf & 7 : VK_COMPARE_OP_LESS, (u32)st,
                 st ? REG(NV4097_SET_STENCIL_FUNC) & 7 : 0, st ? REG(NV4097_SET_STENCIL_FUNC_REF) & 0xFF : 0, st ? REG(NV4097_SET_STENCIL_FUNC_MASK) & 0xFF : 0,
                 st ? REG(NV4097_SET_STENCIL_MASK) & 0xFF : 0,
                 st ? stencil_op(REG(NV4097_SET_STENCIL_OP_FAIL)) | stencil_op(REG(NV4097_SET_STENCIL_OP_ZFAIL)) << 8 | stencil_op(REG(NV4097_SET_STENCIL_OP_ZPASS)) << 16 : 0,
                 REG(NV4097_SET_BLEND_COLOR)};
    u32 *o = cs.dyn;
    int all = !cs.valid;
    if (all || d[0] != o[0]) vkCmdSetCullMode(bt->cmd, d[0]);
    if (all || d[1] != o[1]) vkCmdSetFrontFace(bt->cmd, (VkFrontFace)d[1]);
    if (all || d[2] != o[2]) vkCmdSetDepthTestEnable(bt->cmd, d[2]);
    if (all || d[3] != o[3]) vkCmdSetDepthWriteEnable(bt->cmd, d[3]);
    if (all || d[4] != o[4]) vkCmdSetDepthCompareOp(bt->cmd, (VkCompareOp)d[4]);
    if (all || d[5] != o[5]) vkCmdSetStencilTestEnable(bt->cmd, d[5]);
    if (all || d[7] != o[7]) vkCmdSetStencilReference(bt->cmd, VK_STENCIL_FACE_FRONT_AND_BACK, d[7]);
    if (all || d[8] != o[8]) vkCmdSetStencilCompareMask(bt->cmd, VK_STENCIL_FACE_FRONT_AND_BACK, d[8]);
    if (all || d[9] != o[9]) vkCmdSetStencilWriteMask(bt->cmd, VK_STENCIL_FACE_FRONT_AND_BACK, d[9]);
    if (all || d[10] != o[10] || d[6] != o[6])
        vkCmdSetStencilOp(bt->cmd, VK_STENCIL_FACE_FRONT_AND_BACK, (VkStencilOp)(d[10] & 255), (VkStencilOp)(d[10] >> 16 & 255), (VkStencilOp)(d[10] >> 8 & 255), (VkCompareOp)d[6]);
    if (all || d[11] != o[11]) {
        float bc[4] = {((d[11] >> 16) & 255) / 255.0f, ((d[11] >> 8) & 255) / 255.0f, (d[11] & 255) / 255.0f, (d[11] >> 24) / 255.0f};
        vkCmdSetBlendConstants(bt->cmd, bc);
    }
    memcpy(o, d, sizeof d);
    cs.valid = 1;
}

static void bind_pipeline(VkPipeline p) {
    if (cs.pipe != p) { vkCmdBindPipeline(bt->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p); cs.pipe = p; }
}

// clear of some color channels: a triangle over the scissor rectangle with a write mask
static void fill_rect(VkRect2D r, u32 m, const float col[4]) {   // m: bits R G B A
    static VkShaderModule vs, fs;
    if (!vs) {
        vs = compile(0, "void main() { gl_Position = vec4(gl_VertexIndex == 1 ? 3.0 : -1.0, gl_VertexIndex == 2 ? 3.0 : -1.0, 0.0, 1.0); }\n", "fill");
        fs = compile(1, "layout(push_constant) uniform P { vec4 col; };\nlayout(location = 0) out vec4 o0;\nlayout(location = 1) out vec4 o1;\n"
                        "layout(location = 2) out vec4 o2;\nlayout(location = 3) out vec4 o3;\nvoid main() { o0 = o1 = o2 = o3 = col; }\n", "fill");
    }
    PKey k;
    memset(&k, 0, sizeof k);
    k.vs = vs; k.fs = fs;
    k.topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    k.n = (u8)rp.n; k.cfmt = rp.c[0]->im.fmt; k.zfmt = rp.z ? depth_fmt : VK_FORMAT_UNDEFINED;
    k.cmask = (u8)m;
    VkPipeline p = get_pipeline(&k);
    if (!p) return;
    open_pass();
    set_dynamic();
    vkCmdSetCullMode(bt->cmd, 0);
    vkCmdSetDepthTestEnable(bt->cmd, 0);
    vkCmdSetStencilTestEnable(bt->cmd, 0);
    vkCmdSetPrimitiveRestartEnable(bt->cmd, 0);
    cs.valid = 0;
    set_area(r);
    bind_pipeline(p);
    vkCmdPushConstants(bt->cmd, playout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, col);
    vkCmdDraw(bt->cmd, 3, 1, 0, 0);
    rp.wrote_c = 1;
}

// ---------------------------------------------------------------- textures
typedef struct {
    u32 ea, fmt, w, h, pitch, remap, cube, levels;
    int surf;                // cube copied from render targets
    u32 epoch;               // the last epoch in which the contents were compared
    u64 sum, used;
    Img im;
} Tex;
#define MAX_TEX 1024
static Tex texs[MAX_TEX];
static Img dummy_2d, dummy_cube;

static VkComponentMapping remap_view(u32 remap, int argb) {
    // in[] = A,R,G,B; the bytes of an uncompressed A8R8G8B8 texel are uploaded as they are, so there A sits in the R channel
    static const VkComponentSwizzle rgba[4] = {VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B},
                                    raw[4] = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A};
    VkComponentSwizzle r[4];
    for (int c = 0; c < 4; c++) {
        u32 op = (remap >> (8 + 2 * c)) & 3;
        r[c] = op == 0 ? VK_COMPONENT_SWIZZLE_ZERO : op == 1 ? VK_COMPONENT_SWIZZLE_ONE : (argb ? raw : rgba)[(remap >> (2 * c)) & 3];
    }
    return (VkComponentMapping){r[1], r[2], r[3], r[0]};
}

static VkFormat tex_vkfmt(u32 f) {
    if (f >= 0x86 && f <= 0x88 && has_bc)
        return f == 0x86 ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK : f == 0x87 ? VK_FORMAT_BC2_UNORM_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
    return f == 0x9A ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
}

// one image of a texture (face and level) -> buffer contents for tex_vkfmt(f)
static size_t level_size(u32 f, u32 w, u32 h) {
    if (f >= 0x86 && f <= 0x88 && has_bc) return (size_t)((w + 3) / 4) * ((h + 3) / 4) * (f == 0x86 ? 8 : 16);
    return (size_t)w * h * (f == 0x9A ? 8 : 4);
}
static void level_read(u8 *o, u32 f, int ln, u32 ea, u32 w, u32 h, u32 pitch) {
    if (f >= 0x86 && f <= 0x88) {
        if (!has_bc) {
            static u8 *tmp;
            static size_t cap;
            size_t n = (size_t)w * h * 4;
            if (n > cap) { cap = n; tmp = realloc(tmp, n); }
            decode_dxt(f, ea, w, h, pitch, tmp);
            memcpy(o, tmp, n);
            return;
        }
        u32 row = (w + 3) / 4 * (f == 0x86 ? 8 : 16), rows = (h + 3) / 4;
        if (row == pitch) memcpy(o, G + ea, (size_t)row * rows);
        else for (u32 y = 0; y < rows; y++) memcpy(o + (size_t)y * row, G + ea + y * pitch, row);
        return;
    }
    u32 bpp = tex_bpp(f), mx[4096], lw = ilog2(w), lh = ilog2(h);
    if (!ln) for (u32 x = 0; x < w; x++) mx[x] = morton(x, 0, lw, lh);
    for (u32 y = 0; y < h; y++) {
        u32 my = ln ? 0 : morton(0, y, lw, lh);
        if (f == 0x85) {
            u32 *d = (u32 *)(o + (size_t)y * w * 4);
            if (ln) memcpy(d, G + ea + y * pitch, w * 4);
            else for (u32 x = 0; x < w; x++) memcpy(d + x, G + ea + (mx[x] | my) * 4, 4);
        } else if (f == 0x9A) {
            u16 *d = (u16 *)(o + (size_t)y * w * 8);
            for (u32 x = 0; x < w; x++) {
                u32 p = ln ? ea + y * pitch + x * 8 : ea + (mx[x] | my) * 8;
                for (int c = 0; c < 4; c++) *d++ = rd16(p + 2 * c);
            }
        } else {
            u8 *d = o + (size_t)y * w * 4, in[4];
            for (u32 x = 0; x < w; x++, d += 4) {
                texel(f, ln ? ea + y * pitch + x * bpp : ea + (mx[x] | my) * bpp, in);
                d[0] = in[1]; d[1] = in[2]; d[2] = in[3]; d[3] = in[0];
            }
        }
    }
}

static void upload_level(Img *i, u32 face, u32 level, u32 w, u32 h, Slice s) {
    VkBufferImageCopy c = {0};
    c.bufferOffset = s.off;
    c.imageSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, level, face, 1};
    c.imageExtent = (VkExtent3D){w, h, 1};
    vkCmdCopyBufferToImage(bt->up, s.buf, i->img, i->layout, 1, &c);
}

static void dummy_new(Img *i, int cube, const u8 px[4]) {
    img_new(i, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, cube, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, NULL);
    img_layout(bt->up, i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    Slice s = ring(4, 16);
    memcpy(s.p, px, 4);
    for (u32 k = 0; k < i->layers; k++) upload_level(i, k, 0, 1, 1, s);
}

static VkSamplerAddressMode wrap_mode(u32 v) {
    switch (v) {
    case 1: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4: case 7: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}
static VkSampler get_sampler(u32 ws, u32 wt, u32 mag, u32 mn, int mips) {
    static struct { u32 key; VkSampler s; } c[256];
    static u32 n;
    u32 key = ws | wt << 4 | mag << 8 | mn << 12 | (u32)mips << 16;
    for (u32 k = 0; k < n; k++) if (c[k].key == key) return c[k].s;
    VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    ci.addressModeU = wrap_mode(ws);
    ci.addressModeV = wrap_mode(wt);
    ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    ci.magFilter = mag == 1 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    ci.minFilter = mn == 1 || mn == 3 || mn == 5 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    ci.mipmapMode = mn == 5 || mn == 6 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.maxLod = mips ? VK_LOD_CLAMP_NONE : 0.0f;
    ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    VkSampler s = VK_NULL_HANDLE;
    CHECK(vkCreateSampler(dev, &ci, NULL, &s));
    if (n < 256) { c[n].key = key; c[n++].s = s; }
    return s;
}

typedef struct { VkImageView view; VkSampler smp; VkImageLayout layout; float sc[2]; Surf *surf; Tex *tex; Img *im; } Unit;

// what texture unit u shows
static void find_texture(u32 u, Unit *o) {
    u32 base = NV4097_SET_TEXTURE_OFFSET + 0x20 * u;
    u32 off = REG(base) & 0x7FFFFFFF, fr = REG(base + 4), remap = REG(base + 0x10) & 0xFFFF;
    u32 rect = REG(base + 0x18), addr = REG(base + 8), filt = REG(base + 0x14);
    u32 w = rect >> 16, h = rect & 0xFFFF, fmt = (fr >> 8) & 0xFF, f = fmt & ~0x60u, loc = (fr & 3) - 1;
    u32 pitch = REG(NV4097_SET_TEXTURE_CONTROL3 + 4 * u) & 0xFFFFF, want = (fr >> 16) & 15;
    int cube = unit_cube(u), ln = (fmt & 0x20) != 0;
    memset(o, 0, sizeof *o);
    o->sc[0] = o->sc[1] = 1.0f;
    if (fmt & 0x40) { o->sc[0] = w ? 1.0f / w : 1; o->sc[1] = h ? 1.0f / h : 1; }   // unnormalized coordinates
    o->im = cube ? &dummy_cube : &dummy_2d;
    o->smp = get_sampler(3, 3, 1, 1, 0);
    u32 ea = rsx_ea(loc, off), levels = 1, mag = (filt >> 24) & 7, mn = (filt >> 16) & 7;
    if (!unit_on(u) || w > 4096 || h > 4096 || (!cube && ((fr >> 4) & 15) == 3)) {
        static u32 n;
        if (((fr >> 4) & 15) == 3 && n++ < 8) LOGW("[gfx] unit %u: volume texture not supported (format 0x%x, %ux%u)", u, fr, w, h);
        goto done;
    }
    Surf *z = unit_depth(u), *rt = loc == 0 && !cube && !z ? surf_find(off, 0, w, h) : z;
    if (rt) {   // render to texture
        o->im = &rt->im;
        o->surf = rt;
        if (fmt & 0x40) { o->sc[0] = 1.0f / rt->w; o->sc[1] = 1.0f / rt->h; }
        o->smp = get_sampler(addr & 15, (addr >> 8) & 15, z ? 1 : mag, z ? 1 : mn, 0);
        goto done;
    }
    // layout: mip levels one after the other, the faces of a cube aligned to 128 bytes
    u32 loff[16], size = 0;
    if (!want) want = 1;
    for (levels = 0; levels < want; levels++) {
        u32 lw = w >> levels, lh = h >> levels;
        if (!lw && !lh) break;
        if (!lw) lw = 1;
        if (!lh) lh = 1;
        loff[levels] = size;
        size += img_pitch(f, ln, lw, pitch) * img_rows(f, lh);
    }
    u32 fstride = (size + 127) & ~127u, faces = cube ? 6 : 1;
    if ((u64)ea + (u64)fstride * faces > 0x100000000ull) goto done;
    Surf *cf = cube && loc == 0 ? surf_find(off, 0, w, h) : NULL;
    Tex *t = NULL, *lru = &texs[0];
    static Tex *hint[256];       // where this address was found last time
    Tex **hp = &hint[(ea >> 7 ^ ea >> 15) & 255];
#define SAME(c) ((c)->im.img && (c)->ea == ea && (c)->fmt == fmt && (c)->w == w && (c)->h == h && (c)->pitch == pitch && (c)->remap == remap && \
                 (c)->cube == (u32)cube && (c)->levels == levels)
    if (*hp && SAME(*hp)) t = *hp;
    for (int k = 0; k < MAX_TEX && !t; k++) {
        Tex *c = &texs[k];
        if (SAME(c)) { t = c; break; }
        if (!c->im.img) { if (lru->im.img) lru = c; }
        else if (lru->im.img && c->used < lru->used) lru = c;
    }
    u64 sum = FNV0;
    if (cf) {   // a rendered cube changes when one of its faces is drawn
        for (u32 k = 0; k < 6; k++)
            for (u32 l = 0; l < levels; l++) {
                Surf *s = surf_find(off + k * fstride + loff[l], 0, w >> l ? w >> l : 1, h >> l ? h >> l : 1);
                if (s) { sum ^= s->used; sum *= 1099511628211ull; }
            }
    } else if (t && t->epoch == epoch) sum = t->sum;
    else {      // up to 2048 words spread over the image
        u32 total = fstride * faces - (fstride - size), step = total / 2048 & ~3u;
        if (step < 4) step = 4;
        for (u32 q = 0; q + 4 <= total; q += step) { sum ^= rd32(ea + q); sum *= 1099511628211ull; }
    }
    if (!t) {
        t = lru;
        img_retire(&t->im);
        memset(t, 0, sizeof *t);
        LOGI("[gfx] texture unit %u @0x%x (%s) fmt 0x%x %ux%u pitch %u remap 0x%x%s, %u levels", u, off, loc ? "main" : "local", fmt, w, h,
             pitch, remap, cube ? " cube" : "", levels);
        t->ea = ea; t->fmt = fmt; t->w = w; t->h = h; t->pitch = pitch; t->remap = remap; t->cube = cube; t->levels = levels; t->sum = ~sum;
    }
    *hp = t;
    t->used = ++use_clock;
    t->epoch = epoch;
    if (t->sum != sum || t->surf != (cf != NULL) || !t->im.img) {
        u64 t0 = plat_usec();
        VkImageUsageFlags use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        t->sum = sum;
        if (cf) {
            if (!t->im.img || !t->surf || t->im.fmt != cf->im.fmt) {
                img_retire(&t->im);
                if (img_new(&t->im, cf->im.fmt, w, h, levels, 1, use, NULL)) goto done;
                img_layout(bt->up, &t->im, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
                VkClearColorValue v = {{0}};
                VkImageSubresourceRange r = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 6};
                vkCmdClearColorImage(bt->up, t->im.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
            }
            end_pass();
            barrier();
            for (u32 k = 0; k < 6; k++)
                for (u32 l = 0; l < levels; l++) {
                    u32 lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
                    Surf *s = surf_find(off + k * fstride + loff[l], 0, lw, lh);
                    if (!s || s->w != lw || s->h != lh || s->im.fmt != t->im.fmt) continue;
                    VkImageCopy c = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0}, {VK_IMAGE_ASPECT_COLOR_BIT, l, k, 1}, {0}, {lw, lh, 1}};
                    vkCmdCopyImage(bt->cmd, s->im.img, VK_IMAGE_LAYOUT_GENERAL, t->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
                    pn[2]++;
                }
        } else {
            img_retire(&t->im);
            VkComponentMapping map = remap_view(f == 0x9A ? 0xAAE4 : remap, f == 0x85);
            if (img_new(&t->im, tex_vkfmt(f), w, h, levels, cube, use, &map)) goto done;
            img_layout(bt->up, &t->im, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            for (u32 k = 0; k < faces; k++)
                for (u32 l = 0; l < levels; l++) {
                    u32 lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
                    Slice s = ring(level_size(f, lw, lh), 16);
                    level_read(s.p, f, ln, ea + k * fstride + loff[l], lw, lh, img_pitch(f, ln, lw, pitch));
                    upload_level(&t->im, k, l, lw, lh, s);
                }
            img_layout(bt->up, &t->im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            pn[1]++;
        }
        t->surf = cf != NULL;
        pt[1] += plat_usec() - t0;
    }
    o->im = &t->im;
    o->tex = t;
    o->smp = get_sampler(cube ? 3 : addr & 15, cube ? 3 : (addr >> 8) & 15, mag, mn, levels > 1 && mn >= 3 && mn <= 6);
done:
    o->view = o->im->view;
    o->layout = o->im->layout;
}

// the same, remembered while neither the registers nor anything they refer to changed
static Unit *bind_texture(u32 u) {
    static struct { u32 r[9], epoch, gen; Unit o; } c[16];
    u32 base = NV4097_SET_TEXTURE_OFFSET + 0x20 * u, r[9];
    memcpy(r, &REG(base), 32);
    r[8] = REG(NV4097_SET_TEXTURE_CONTROL3 + 4 * u);
    Unit *o = &c[u].o;
    if (c[u].epoch != epoch || c[u].gen != surf_gen || memcmp(r, c[u].r, sizeof r) || o->view != o->im->view) {
        find_texture(u, o);
        memcpy(c[u].r, r, sizeof r);
        c[u].epoch = epoch;
        c[u].gen = surf_gen;
    } else if (o->tex) o->tex->used = ++use_clock;
    // a target drawn to in this very pass: finish the pass first
    if (o->surf && rp.open && ((rp.wrote_z && o->surf == rp.z) ||
        (rp.wrote_c && (o->surf == rp.c[0] || o->surf == rp.c[1] || o->surf == rp.c[2] || o->surf == rp.c[3])))) end_pass();
    return o;
}

// ---------------------------------------------------------------- vertices
static u32 *ebuf;
static size_t ebuf_cap;

// how an attribute is stored for the GPU: the guest's own type when Vulkan has it, otherwise floats
static u32 attr_format(u32 type, u32 size) {
    switch (type) {
    case 1: return size <= 2 ? VF_S2 : VF_S4;
    case 2: return VF_F1 + (size > 4 ? 4 : size) - 1;
    case 3: return size <= 2 ? VF_H2 : VF_H4;
    case 4: return VF_B4;
    default: return VF_F4;
    }
}
static void attr_read(u32 type, u32 size, u32 ea, u32 stride, u32 n, u8 *o) {
    const u8 *p = G + ea;
    u16 a, b, c, d;
#define R16(v, k) (memcpy(&v, p + 2 * (k), 2), v = __builtin_bswap16(v))
    switch (type) {
    case 1: case 3: {
        u16 one = type == 1 ? 0x7FFF : 0x3C00, *q = (u16 *)o;
        if (size <= 2) for (; n--; p += stride, q += 2) { R16(a, 0); b = 0; if (size == 2) R16(b, 1); q[0] = a; q[1] = b; }
        else for (; n--; p += stride, q += 4) { R16(a, 0); R16(b, 1); R16(c, 2); d = one; if (size > 3) R16(d, 3); q[0] = a; q[1] = b; q[2] = c; q[3] = d; }
        return;
    }
    case 2: {
        u32 *q = (u32 *)o, v;
        if (size > 4) size = 4;
        for (; n--; p += stride) for (u32 k = 0; k < size; k++) { memcpy(&v, p + 4 * k, 4); *q++ = __builtin_bswap32(v); }
        return;
    }
    case 4:
        if (size >= 4) for (; n--; p += stride, o += 4) memcpy(o, p, 4);
        else for (; n--; p += stride, o += 4) { u8 t[4] = {0, 0, 0, 255}; memcpy(t, p, size); memcpy(o, t, 4); }
        return;
    default:
        for (u32 k = 0; k < n; k++, o += 16) { float f[4]; fetch(type, size, ea + k * stride, f); memcpy(o, f, 16); }
    }
}

// Models in video memory stay converted from frame to frame. A few words of the source tell whether the game has loaded
// something else there; attributes that keep changing go through the ring instead.
typedef struct { u32 ea, n, ts, epoch; u16 changes, used; u64 sum; Slice s; } Keep;
#define KEEP_SLOTS 65536
#define KEEP_MAX (192ull << 20)
static Keep *keeps;
static u32 nkeep;
static Chunk *kch;
static u32 nkch, kcur;
static u64 keep_bytes;

static u64 attr_sum(u32 ea, u32 stride, u32 n) {
    u64 h = FNV0;
    u32 step = n > 12 ? n / 12 : 1;
    for (u32 k = 0; k < n; k += step) { h ^= rd32(ea + k * stride); h *= 1099511628211ull; }
    return h ^ rd32(ea + (n - 1) * stride);
}

static int keep_slice(u32 type, u32 size, u32 ea, u32 stride, u32 n, u32 esz, u32 ts, Slice *out) {
    if (!keeps) keeps = calloc(KEEP_SLOTS, sizeof *keeps);
    u32 h = (ea * 2654435761u ^ n * 2246822519u ^ ts * 3266489917u);
    h ^= h >> 15;
    Keep *e = NULL;
    for (u32 k = 0; k < 64; k++) {
        e = &keeps[(h + k) % KEEP_SLOTS];
        if (!e->used || (e->ea == ea && e->n == n && e->ts == ts)) break;
        e = NULL;
    }
    if (!e) return 0;
    if (e->used && e->epoch == epoch && e->s.buf) { *out = e->s; return 1; }
    if (e->changes > 2) return 0;
    u64 sum = attr_sum(ea, stride, n);
    if (e->used && e->sum == sum) { e->epoch = epoch; *out = e->s; return 1; }
    if (e->used && ++e->changes > 2) { e->s.buf = VK_NULL_HANDLE; return 0; }
    VkDeviceSize need = ((VkDeviceSize)n * esz + 15) & ~15ull;
    if (need > CHUNK) return 0;
    if (kcur < nkch && kch[kcur].used + need > kch[kcur].size) kcur++;
    if (kcur == nkch) {
        kch = realloc(kch, (nkch + 1) * sizeof(Chunk));
        buffer_new(&kch[nkch++], CHUNK, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, 0);
    }
    Chunk *c = &kch[kcur];
    if (!e->used) { e->used = 1; e->changes = 0; nkeep++; }
    e->ea = ea; e->n = n; e->ts = ts; e->epoch = epoch; e->sum = sum;
    e->s = (Slice){c->buf, c->used, c->map + c->used};
    c->used += need;
    keep_bytes += need;
    attr_read(type, size, ea, stride, n, e->s.p);
    pn[5] += n;
    *out = e->s;
    return 1;
}

// between frames: start over when the kept models take too much memory
static void keep_trim(void) {
    if (keep_bytes < KEEP_MAX && nkeep < KEEP_SLOTS * 3 / 4) return;
    LOGI("[gfx] %u kept vertex arrays dropped (%llu MB)", nkeep, (unsigned long long)keep_bytes >> 20);
    gpu_finish();
    memset(keeps, 0, KEEP_SLOTS * sizeof *keeps);
    for (u32 k = 0; k < nkch; k++) kch[k].used = 0;
    nkeep = kcur = 0;
    keep_bytes = 0;
}

// passes draw the same models again (shadow, depth, reflection, main): reuse attributes already copied in this batch
static Slice attr_slice(u32 type, u32 size, u32 ea, u32 stride, u32 n, u32 esz, int local) {
    static struct { u32 ea, n, ts, epoch; u64 serial; Slice s; } c[4096];
    u32 ts = type | size << 4 | stride << 8, k = ((ea >> 2) * 2654435761u ^ n * 40503u ^ ts * 97u) >> 20;
    if (c[k].ea == ea && c[k].n == n && c[k].ts == ts && c[k].epoch == epoch && c[k].serial == bt_serial) return c[k].s;
    Slice s;
    if (local && keep_slice(type, size, ea, stride, n, esz, ts, &s)) return s;
    s = ring((VkDeviceSize)n * esz, 16);
    attr_read(type, size, ea, stride, n, s.p);
    pn[5] += n;
    c[k].ea = ea; c[k].n = n; c[k].ts = ts; c[k].epoch = epoch; c[k].serial = bt_serial; c[k].s = s;
    return s;
}

// ---------------------------------------------------------------- listing (control word "draws")
static void list_draw(const RsxDraw *d, const Prog *p, u32 vmin, u32 vmax, u32 total) {
    u32 fmt = REG(NV4097_SET_VERTEX_DATA_ARRAY_FORMAT), ar = REG(NV4097_SET_VERTEX_DATA_ARRAY_OFFSET), t = fmt & 15, sz = (fmt >> 4) & 15;
    float v[4] = {0};
    if (sz) fetch(t, sz, rsx_ea(ar >> 31, ar & 0x7FFFFFFF) + REG(0x1738) + vmin * ((fmt >> 8) & 0xFF), v);
    LOGW("[draw] %ux%u c 0x%x z 0x%x | prim %u idx %d n %u (%u ranges) v %u..%u | vp %016llx fp %016llx in 0x%x | a0 t%u s%u st%u @%x (%g %g %g %g) | cull %u/%x/%x z %u/%x/%u blend %u mask %x at %u",
         rp.w, rp.h, REG(NV4097_SET_SURFACE_COLOR_AOFFSET), REG(NV4097_SET_SURFACE_ZETA_OFFSET), d->prim, d->indexed, total, d->nranges, vmin, vmax,
         (unsigned long long)p->vkey, (unsigned long long)p->fkey, p->vp_inputs, t, sz, (fmt >> 8) & 0xFF, ar, v[0], v[1], v[2], v[3],
         REG(NV4097_SET_CULL_FACE_ENABLE), REG(NV4097_SET_CULL_FACE), REG(NV4097_SET_FRONT_FACE), REG(NV4097_SET_DEPTH_TEST_ENABLE),
         REG(NV4097_SET_DEPTH_FUNC), REG(NV4097_SET_DEPTH_MASK), REG(NV4097_SET_BLEND_ENABLE) & 1, REG(NV4097_SET_COLOR_MASK), REG(NV4097_SET_ALPHA_TEST_ENABLE));
}

// the textures (with the average of the middle of level 0) and constants of the draw just listed
static void list_inputs(const Prog *p) {
    for (u32 u = 0; u < 16; u++) {
        if (!(p->fp->tex_mask >> u & 1)) continue;
        u32 base = NV4097_SET_TEXTURE_OFFSET + 0x20 * u, fr = REG(base + 4);
        Unit o;
        find_texture(u, &o);
        Img *i = o.im;
        u32 n = i->w < 256 ? i->w : 256, m = i->h < 256 ? i->h : 256;
        double s[4] = {0};
        int ok = (o.surf || (o.tex && o.tex->surf)) && (i->fmt == VK_FORMAT_R8G8B8A8_UNORM || i->fmt == VK_FORMAT_R16G16B16A16_SFLOAT);
        if (ok) {
            const u8 *q = img_read(i, i->layers > 2 ? 2 : 0, (i->w - n) / 2, (i->h - m) / 2, n, m);
            for (u32 k = 0; k < n * m * 4; k++) s[k & 3] += i->fmt == VK_FORMAT_R8G8B8A8_UNORM ? q[k] / 255.0 : h2f(((const u16 *)q)[k]);
        }
        LOGW("[draw]   tex%u @0x%x/%u fmt 0x%x %ux%u remap 0x%x ctl0 0x%x%s%s%s mean %.3f %.3f %.3f %.3f%s", u, REG(base) & 0x7FFFFFFF, fr & 3, fr,
             REG(base + 0x18) >> 16, REG(base + 0x18) & 0xFFFF, REG(base + 0x10), REG(base + 12), i->layers > 1 ? " cube" : "",
             is_depth(i->fmt) ? " depth" : "", o.surf ? " surface" : "", s[0] / (n * m), s[1] / (n * m), s[2] / (n * m), s[3] / (n * m), ok ? "" : " (not read)");
    }
    u32 sp = REG(NV4097_SET_SHADER_PROGRAM), fea = rsx_ea((sp & 3) - 1, sp & ~3u);
    char b[4096]; int k = 0;
    for (u32 i = 0; i < p->fp->nconst && k < 3900; i++) {
        float f[4];
        for (int c = 0; c < 4; c++) { u32 w = rd32(fea + p->fp->const_off[i] + 4 * c); w = (w << 16) | (w >> 16); memcpy(&f[c], &w, 4); }
        k += snprintf(b + k, sizeof b - k, " fc%u(%g %g %g %g)", i, f[0], f[1], f[2], f[3]);
    }
    if (k) LOGW("[draw]  %s", b);
}

// ---------------------------------------------------------------- draws
static VkDescriptorSet new_set(void) {
    if (bt->dpcur == bt->ndp) {
        VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 * SETS_PER_POOL}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16 * SETS_PER_POOL}};
        VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, SETS_PER_POOL, 2, ps};
        bt->dp = realloc(bt->dp, (bt->ndp + 1) * sizeof *bt->dp);
        CHECK(vkCreateDescriptorPool(dev, &pi, NULL, &bt->dp[bt->ndp]));
        bt->ndp++;
    }
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, bt->dp[bt->dpcur], 1, &dsl};
    VkDescriptorSet s = VK_NULL_HANDLE;
    CHECK(vkAllocateDescriptorSets(dev, &ai, &s));
    if (++bt->dpused == SETS_PER_POOL) { bt->dpused = 0; bt->dpcur++; }
    return s;
}

static void bind_set(u32 mask, Unit *un[16], Slice ub) {
    int same = cur_set && cur_mask == mask && cur_ub[0] == vc_slice.buf && cur_ub[1] == ub.buf;
    for (u32 u = 0; same && u < 16; u++) if ((mask >> u & 1) && (cur_view[u] != un[u]->view || cur_smp[u] != un[u]->smp)) same = 0;
    if (!same) {
        cur_set = new_set();
        cur_mask = mask;
        cur_ub[0] = vc_slice.buf;
        cur_ub[1] = ub.buf;
        VkDescriptorBufferInfo bi[2] = {{vc_slice.buf, 0, 468 * 16}, {ub.buf, 0, sizeof(RsxDrawBlock) + FP_MAX_CONST * 16}};
        VkDescriptorImageInfo ii[16];
        VkWriteDescriptorSet w[18];
        u32 n = 0;
        for (u32 k = 0; k < 2; k++) {
            w[n] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, cur_set, k, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC};
            w[n++].pBufferInfo = &bi[k];
        }
        for (u32 u = 0; u < 16; u++) {
            if (!(mask >> u & 1)) continue;
            cur_view[u] = un[u]->view;
            cur_smp[u] = un[u]->smp;
            ii[u] = (VkDescriptorImageInfo){un[u]->smp, un[u]->view, un[u]->layout};
            w[n] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, cur_set, 2 + u, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER};
            w[n++].pImageInfo = &ii[u];
        }
        vkUpdateDescriptorSets(dev, n, w, 0, NULL);
    }
    u32 off[2] = {(u32)vc_slice.off, (u32)ub.off};
    if (cs.set == cur_set && !memcmp(off, cs.off, sizeof off)) return;
    vkCmdBindDescriptorSets(bt->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, 1, &cur_set, 2, off);
    cs.set = cur_set;
    memcpy(cs.off, off, sizeof off);
}

static void draw(const RsxDraw *d) {
    if (d->indexed == 2) {
        static int once;
        if (!once++) LOGW("[gfx] inline vertex arrays not supported yet");
        return;
    }
#define DROP(why) do { if (listing()) LOGW("[draw] DROPPED (%s): prim %u idx %d ranges %u n %u, target sel 0x%x fmt 0x%x clip %x/%x c 0x%x z 0x%x fp 0x%x", why, \
    d->prim, d->indexed, d->nranges, d->nranges ? d->count[0] : 0, REG(NV4097_SET_SURFACE_COLOR_TARGET), REG(NV4097_SET_SURFACE_FORMAT), \
    REG(NV4097_SET_SURFACE_CLIP_HORIZONTAL), REG(NV4097_SET_SURFACE_CLIP_VERTICAL), REG(NV4097_SET_SURFACE_COLOR_AOFFSET), \
    REG(NV4097_SET_SURFACE_ZETA_OFFSET), REG(NV4097_SET_SHADER_PROGRAM)); return; } while (0)
    if (!bind_targets()) DROP("target");
    Prog *p = get_program();
    if (!p) DROP("program");

    // vertex range; indices are collected relative to the first vertex used
    static const u8 topos[11] = {0, VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
        VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN};
    if (!d->prim || d->prim > 10) DROP("primitive");
    int list = d->prim == 1 || d->prim == 2 || d->prim == 5 || d->prim == 8;
    u32 vmin = ~0u, vmax = 0, total = 0, isz = d->index_type == 1 ? 2 : 4, restart_idx = REG(0x1DB0);
    int restart = (REG(0x1DAC) & 1) != 0;
    for (u32 r = 0; r < d->nranges; r++) total += d->count[r];
    if (!total || total > 4000000) DROP("count");
    int use_index = d->indexed || d->prim == 8 || d->prim == 3;
    if (use_index && (size_t)total + d->nranges > ebuf_cap) { ebuf_cap = ((size_t)total + d->nranges) * 2; ebuf = realloc(ebuf, ebuf_cap * 4); }
    u32 n = 0, at[RSX_MAX_RANGES], cnt[RSX_MAX_RANGES], parts = 0;
    if (d->indexed) {
        for (u32 r = 0; r < d->nranges; r++) {
            const u8 *q = G + d->index_ea + d->first[r] * isz;
            u32 start = n;
            for (u32 k = 0; k < d->count[r]; k++, q += isz) {
                u32 v;
                if (isz == 2) { u16 t; memcpy(&t, q, 2); v = __builtin_bswap16(t); } else { memcpy(&v, q, 4); v = __builtin_bswap32(v); }
                if (restart && v == restart_idx) { if (!list) ebuf[n++] = ~0u; continue; }   // a list has nothing to restart
                if (v < vmin) vmin = v;
                if (v > vmax) vmax = v;
                ebuf[n++] = v;
            }
            if (d->prim == 3 && n > start) ebuf[n] = ebuf[start], n++;
            if (!list || !parts) { at[parts] = start; cnt[parts++] = n - start; } else cnt[0] = n;
        }
        if (vmin == ~0u) DROP("no vertices");
    } else {
        for (u32 r = 0; r < d->nranges; r++) {
            if (d->first[r] < vmin) vmin = d->first[r];
            if (d->first[r] + d->count[r] - 1 > vmax) vmax = d->first[r] + d->count[r] - 1;
            if (!use_index) continue;
            u32 start = n;
            for (u32 k = 0; k < d->count[r]; k++) ebuf[n++] = d->first[r] + k;
            if (d->prim == 3) ebuf[n] = ebuf[start], n++;
            if (!list || !parts) { at[parts] = start; cnt[parts++] = n - start; } else cnt[0] = n;
        }
    }
    u32 nv = vmax - vmin + 1;
    if (listing()) list_draw(d, p, vmin, vmax, total);
    if (nv > 2000000) DROP("range");

    // textures first: they may end the pass or the batch
    Unit *un[16] = {0};
    u32 mask = p->fp->tex_mask;
    for (u32 u = 0; u < 16; u++) if (mask >> u & 1) un[u] = bind_texture(u);
    if (listing()) list_inputs(p);

    // attributes
    PKey key;
    memset(&key, 0, sizeof key);
    VkBuffer vb[16];
    VkDeviceSize vo[16];
    u32 nvb = 0;
    for (u32 k = 0; k < 16; k++) {
        if (!(p->vp_inputs >> k & 1)) continue;
        u32 fmt = REG(NV4097_SET_VERTEX_DATA_ARRAY_FORMAT + 4 * k), type = fmt & 15, size = (fmt >> 4) & 15, stride = (fmt >> 8) & 0xFF;
        u32 ar = REG(NV4097_SET_VERTEX_DATA_ARRAY_OFFSET + 4 * k), ea = rsx_ea(ar >> 31, ar & 0x7FFFFFFF) + REG(0x1738);
        Slice s;
        if (!size || !stride) {
            float v[4];
            u32 c = NV4097_SET_VERTEX_DATA4F_M + 16 * k;
            if (size) fetch(type, size, ea, v); else for (int j = 0; j < 4; j++) v[j] = REGF(c + 4 * j);
            s = ring(16, 16);
            memcpy(s.p, v, 16);
            key.vf[k] = VF_CONST;
        } else {
            key.vf[k] = (u8)attr_format(type, size);
            u32 esz = vfmts[key.vf[k]].size, v0 = vmin, v1 = vmax + 1;
            // the game culls parts of a model, so the range changes every frame: whole blocks of 512 vertices are found again
            if (!(ar >> 31)) { v0 &= ~511u; v1 = (v1 + 511) & ~511u; }
            s = attr_slice(type, size, ea + v0 * stride, stride, v1 - v0, esz, !(ar >> 31));
            s.off += (VkDeviceSize)(vmin - v0) * esz;
        }
        vb[nvb] = s.buf;
        vo[nvb++] = s.off;
    }

    // indices
    Slice is = {0};
    int wide = nv > 0xFFFF;
    if (use_index) {
        u32 m = d->prim == 8 ? n / 4 * 6 : n;
        if (!m) return;
        is = ring((VkDeviceSize)m * (wide ? 4 : 2), 4);
        u16 *o16 = (u16 *)is.p;
        u32 *o32 = (u32 *)is.p;
        if (d->prim == 8) {   // quads -> triangles
            static const u8 q[6] = {0, 1, 2, 2, 3, 0};
            for (u32 k = 0, j = 0; j + 5 < m; k += 4, j += 6)
                for (u32 e = 0; e < 6; e++) { u32 v = ebuf[k + q[e]] - vmin; if (wide) o32[j + e] = v; else o16[j + e] = (u16)v; }
            cnt[0] = m;
        } else if (wide) for (u32 k = 0; k < m; k++) o32[k] = ebuf[k] == ~0u ? ~0u : ebuf[k] - vmin;
        else for (u32 k = 0; k < m; k++) o16[k] = ebuf[k] == ~0u ? 0xFFFF : (u16)(ebuf[k] - vmin);
    }

    // uniforms
    if (vc_gen != rsx_vp_const_gen) {
        vc_slice = ring(468 * 16, limits.minUniformBufferOffsetAlignment);
        memcpy(vc_slice.p, rsx_vp_const, 468 * 16);
        vc_gen = rsx_vp_const_gen;
    }
    // the descriptor covers the largest block, so leave room for it in the chunk
    Slice ub;
    {
        VkDeviceSize need = sizeof(RsxDrawBlock) + p->fp->nconst * 16, max = sizeof(RsxDrawBlock) + FP_MAX_CONST * 16;
        ub = ring(max, limits.minUniformBufferOffsetAlignment);
        bt->ch[bt->cur].used -= max - need;
        RsxDrawBlock b;
        for (int k = 0; k < 4; k++) { b.vp_scale[k] = REGF(NV4097_SET_VIEWPORT_SCALE + 4 * k); b.vp_offset[k] = REGF(NV4097_SET_VIEWPORT_OFFSET + 4 * k); }
        b.vp_window[0] = 2.0f / rp.w; b.vp_window[1] = 2.0f / rp.h; b.vp_window[2] = b.vp_window[3] = 0;
        b.fp_alpha[0] = REG(NV4097_SET_ALPHA_TEST_ENABLE) ? (float)((REG(NV4097_SET_ALPHA_FUNC) & 7) + 1) : 0.0f;
        b.fp_alpha[1] = (REG(NV4097_SET_ALPHA_REF) & 0xFF) / 255.0f;
        b.fp_alpha[2] = b.fp_alpha[3] = 0;
        b.vp_branch[0] = REG(0x1EA4); b.vp_branch[1] = b.vp_branch[2] = b.vp_branch[3] = 0;
        for (u32 u = 0; u < 16; u++) {
            b.tex_scale[u][0] = un[u] ? un[u]->sc[0] : 1.0f;
            b.tex_scale[u][1] = un[u] ? un[u]->sc[1] : 1.0f;
            b.tex_scale[u][2] = b.tex_scale[u][3] = 1.0f;
        }
        memcpy(ub.p, &b, sizeof b);
        u32 sp = REG(NV4097_SET_SHADER_PROGRAM), fea = rsx_ea((sp & 3) - 1, sp & ~3u), *o = (u32 *)(ub.p + sizeof b);
        for (u32 k = 0; k < p->fp->nconst; k++)
            for (int c = 0; c < 4; c++) { u32 w = rd32(fea + p->fp->const_off[k] + 4 * c); *o++ = (w << 16) | (w >> 16); }
    }

    // pipeline
    u32 cm = REG(NV4097_SET_COLOR_MASK);
    key.vs = p->vs; key.fs = p->fs;
    key.topo = topos[d->prim];
    key.n = (u8)rp.n;
    key.cfmt = rp.n ? rp.c[0]->im.fmt : VK_FORMAT_UNDEFINED;
    key.zfmt = rp.z ? depth_fmt : VK_FORMAT_UNDEFINED;
    key.cmask = (cm & 0x10000 ? 1 : 0) | (cm & 0x100 ? 2 : 0) | (cm & 1 ? 4 : 0) | (cm & 0x1000000 ? 8 : 0);
    if (REG(NV4097_SET_BLEND_ENABLE) & 1) {
        key.sf = REG(NV4097_SET_BLEND_FUNC_SFACTOR);
        key.df = REG(NV4097_SET_BLEND_FUNC_DFACTOR);
        key.eq = REG(NV4097_SET_BLEND_EQUATION);
        if (!key.eq) key.eq = 0x80068006;   // 0 means off here
    }
    VkPipeline pipe = get_pipeline(&key);
    if (!pipe) DROP("pipeline");
    VkRect2D sc = scissor();
    if (!sc.extent.width || !sc.extent.height) return;

    open_pass();
    set_area(sc);
    set_dynamic();
    vkCmdSetPrimitiveRestartEnable(bt->cmd, restart && !list);
    bind_pipeline(pipe);
    bind_set(mask, un, ub);
    if (nvb) vkCmdBindVertexBuffers(bt->cmd, 0, nvb, vb, vo);
    if (use_index) {
        vkCmdBindIndexBuffer(bt->cmd, is.buf, is.off, wide ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        for (u32 k = 0; k < parts; k++) vkCmdDrawIndexed(bt->cmd, cnt[k], 1, at[k], 0, 0);
    } else for (u32 r = 0; r < d->nranges; r++) vkCmdDraw(bt->cmd, d->count[r], 1, d->first[r] - vmin, 0);
    if (key.cmask && rp.n) rp.wrote_c = 1;
    if (rp.z && ((REG(NV4097_SET_DEPTH_MASK) && REG(NV4097_SET_DEPTH_TEST_ENABLE)) || REG(NV4097_SET_STENCIL_TEST_ENABLE))) rp.wrote_z = 1;
}

void gfx_draw(const RsxDraw *d) { u64 t0 = plat_usec(); draw(d); pt[0] += plat_usec() - t0; pn[0]++; }

// ---------------------------------------------------------------- pictures the CPU reads
// Before the GPU tells the CPU that it is done (label, reference): render targets in main memory go to guest memory,
// because the game reads them there (the paint of an AC is drawn, then compressed to DXT). Targets in video memory are
// only used as textures or copied with the 2D engine.
void gfx_sync(void) {
    epoch++;
    if (!any_dirty) return;
    any_dirty = 0;
    for (int k = 0; k < MAX_SURF; k++) {
        Surf *s = &surfs[k];
        if (!s->im.img || !s->dirty) continue;
        s->dirty = 0;
        if (s->im.fmt != VK_FORMAT_R8G8B8A8_UNORM || (s->pitch && s->pitch < s->w * 4)) {
            static int warned;
            if (!warned++) LOGW("[gfx] target in main memory not written back: format 0x%x, %ux%u pitch %u", s->fmt, s->w, s->h, s->pitch);
            continue;
        }
        u32 ea = rsx_ea(s->off >> 31, s->off & 0x7FFFFFFF), lw = ilog2(s->w), lh = ilog2(s->h);
        const u8 *o = img_read(&s->im, 0, 0, 0, s->w, s->h);
        for (u32 y = 0; y < s->h; y++)
            for (u32 x = 0; x < s->w; x++, o += 4) {
                u8 *g = G + ea + (s->pitch ? y * s->pitch + x * 4 : morton(x, y, lw, lh) * 4);
                g[0] = o[3]; g[1] = o[0]; g[2] = o[1]; g[3] = o[2];
            }
        s->mem = surf_mem(s);
        static u32 n;
        if (n++ < 40) LOGI("[gfx] surface 0x%x %ux%u written to memory (pitch %u)", ea, s->w, s->h, s->pitch);
    }
    epoch++;
}

// ---------------------------------------------------------------- 2D copies
// color surface that holds the w x h rectangle of an image in video memory; ox/oy = where it starts in the surface
static Surf *surf_find_rect(const RsxImg *i, u32 w, u32 h, u32 *ox, u32 *oy) {
    Surf *best = NULL;
    u32 at = i->off + i->y * i->pitch + i->x * 4;
    if (i->loc || !i->pitch) return NULL;
    for (int k = 0; k < MAX_SURF; k++) {
        Surf *s = &surfs[k];
        if (!s->im.img || (s->fmt & 0x100) || at < s->off || (best && best->used > s->used)) continue;
        u32 d = at - s->off, x = d % i->pitch / 4, y = d / i->pitch;
        if (x + w > s->w || y + h > s->h) continue;
        best = s; *ox = x; *oy = y;
    }
    return best;
}

int gfx_on_surface(const RsxImg *i, u32 w, u32 h) { u32 x, y; return surf_find_rect(i, w, h, &x, &y) != NULL; }

// Small results also land in guest memory: the CPU and SPUs read them (emblems are compressed there).
static void image_copy(const RsxImg *dst, const RsxImg *src, u32 w, u32 h, u32 bpp, u32 du, u32 dv) {
    static u8 *in, *out;
    static size_t cap;
    u32 sw = (u32)(((u64)(w - 1) * du) >> 20) + 1, sh = (u32)(((u64)(h - 1) * dv) >> 20) + 1, x, y;
    if (w > 4096 || h > 4096 || sw > 4096 || sh > 4096 || !dst->pitch) return;
    size_t need = (size_t)(sw > w ? sw : w) * (sh > h ? sh : h) * 4;
    if (need > cap) { cap = need; in = realloc(in, cap); out = realloc(out, cap); }
    u32 dea = rsx_ea(dst->loc, dst->off) + dst->y * dst->pitch + dst->x * bpp;
    Surf *s = bpp == 4 ? surf_find_rect(src, sw, sh, &x, &y) : NULL;
    static u32 ncp;
    if (ncp++ < 60) LOGI("[gfx] image copy %u:0x%x (%u %u) %ux%u%s -> %u:0x%x (%u %u) %ux%u bpp %u", src->loc, src->off, src->x, src->y, sw, sh,
                         s ? " target" : "", dst->loc, dst->off, dst->x, dst->y, w, h, bpp);
    if (s && !dst->loc && w * h > 512 * 512) {   // large pictures within video memory stay on the GPU: reading them back waits for the whole frame
        u32 dx = 0, dy = 0;
        Surf *d = surf_find_rect(dst, w, h, &dx, &dy);
        if (!d && (d = surf_get(dst->off + dst->y * dst->pitch + dst->x * 4, w, h, 8))) { d->pitch = dst->pitch; d->mem = surf_mem(d); }
        if (d && d != s) {
            end_pass();
            barrier();
            VkImageBlit b = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{(s32)x, (s32)y, 0}, {(s32)(x + sw), (s32)(y + sh), 1}},
                             {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{(s32)dx, (s32)dy, 0}, {(s32)(dx + w), (s32)(dy + h), 1}}};
            vkCmdBlitImage(bt->cmd, s->im.img, VK_IMAGE_LAYOUT_GENERAL, d->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
            d->used = ++use_clock;
            surf_gen++;
            return;
        }
    }
    if (s && s->im.fmt == VK_FORMAT_R8G8B8A8_UNORM) memcpy(in, img_read(&s->im, 0, x, y, sw, sh), (size_t)sw * sh * 4);
    else {
        u32 sea = rsx_ea(src->loc, src->off) + src->y * src->pitch + src->x * bpp;
        for (u32 j = 0; j < sh; j++)
            for (u32 i = 0; i < sw; i++) {
                u8 *o = in + (j * sw + i) * 4;
                const u8 *p = G + sea + j * src->pitch + i * bpp;
                if (bpp == 4) { o[0] = p[1]; o[1] = p[2]; o[2] = p[3]; o[3] = p[0]; } else { o[0] = p[0]; o[1] = p[1]; }
            }
    }
    for (u32 j = 0; j < h; j++) {
        const u8 *row = in + (size_t)(((u64)j * dv) >> 20) * sw * 4;
        for (u32 i = 0; i < w; i++) {
            const u8 *p = row + (((u64)i * du) >> 20) * 4;
            u8 *g = G + dea + j * dst->pitch + i * bpp, *o = out + (j * w + i) * 4;
            memcpy(o, p, 4);
            if (bpp == 4) { g[0] = p[3]; g[1] = p[0]; g[2] = p[1]; g[3] = p[2]; } else { g[0] = p[0]; g[1] = p[1]; }
        }
    }
    s = bpp == 4 ? surf_find_rect(dst, w, h, &x, &y) : NULL;
    if (s && s->im.fmt == VK_FORMAT_R8G8B8A8_UNORM) {   // keep a render target at the destination in step
        end_pass();
        barrier();
        Slice q = ring((VkDeviceSize)w * h * 4, 16);
        memcpy(q.p, out, (size_t)w * h * 4);
        VkBufferImageCopy c = {0};
        c.bufferOffset = q.off;
        c.imageSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageOffset = (VkOffset3D){(s32)x, (s32)y, 0};
        c.imageExtent = (VkExtent3D){w, h, 1};
        vkCmdCopyBufferToImage(bt->cmd, q.buf, s->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    for (int k = 0; k < MAX_SURF; k++) {   // all targets over the destination: the memory changed because of this copy
        Surf *o = &surfs[k];
        u32 a = rsx_ea(o->off >> 31, o->off & 0x7FFFFFFF);
        if (o->im.img && !(o->fmt & 0x100) && a < dea + h * dst->pitch && dea < a + o->h * (o->pitch ? o->pitch : o->w * 4)) o->mem = surf_mem(o);
    }
    epoch++;
}

void gfx_copy(const RsxImg *dst, const RsxImg *src, u32 w, u32 h, u32 bpp, u32 du, u32 dv) {
    u64 t0 = plat_usec(); image_copy(dst, src, w, h, bpp, du, dv); pt[3] += plat_usec() - t0; pn[3]++;
}

// ---------------------------------------------------------------- present
static struct {
    VkSurfaceKHR surf;
    VkSwapchainKHR sc;
    VkImage img[8];
    VkSemaphore done[8];
    u32 n, w, h;
} sw;

static void swap_free(int surface) {
    if (sw.surf || sw.sc) CHECK(vkDeviceWaitIdle(dev));
    for (u32 k = 0; k < 8; k++) if (sw.done[k]) { vkDestroySemaphore(dev, sw.done[k], NULL); sw.done[k] = VK_NULL_HANDLE; }
    if (sw.sc) { vkDestroySwapchainKHR(dev, sw.sc, NULL); sw.sc = VK_NULL_HANDLE; }
    if (surface && sw.surf) { vkDestroySurfaceKHR(inst, sw.surf, NULL); sw.surf = VK_NULL_HANDLE; }
}

static int swap_make(void) {
    swap_free(0);
    if (!sw.surf && vkplat_surface(inst, gipa, &sw.surf)) { sw.surf = VK_NULL_HANDLE; return -1; }
    VkSurfaceCapabilitiesKHR cap;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, sw.surf, &cap) != VK_SUCCESS) return -1;
    int w, h;
    vkplat_size(&w, &h);
    if (cap.currentExtent.width != ~0u) { w = (int)cap.currentExtent.width; h = (int)cap.currentExtent.height; }
    if (w <= 0 || h <= 0) return -1;
    VkSurfaceFormatKHR fm[64];
    VkPresentModeKHR pm[16];
    u32 nf = 64, np = 16, want = cap.minImageCount + 1;
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys, sw.surf, &nf, fm);
    vkGetPhysicalDeviceSurfacePresentModesKHR(phys, sw.surf, &np, pm);
    VkSurfaceFormatKHR f = fm[0];
    for (u32 k = 0; k < nf; k++) if (fm[k].format == VK_FORMAT_R8G8B8A8_UNORM || fm[k].format == VK_FORMAT_B8G8R8A8_UNORM) { f = fm[k]; break; }
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;   // the game paces itself on vblank / flip: do not block
    for (u32 k = 0; k < np; k++) if (pm[k] == VK_PRESENT_MODE_MAILBOX_KHR) mode = pm[k];
    for (u32 k = 0; k < np; k++) if (pm[k] == VK_PRESENT_MODE_IMMEDIATE_KHR && mode == VK_PRESENT_MODE_FIFO_KHR) mode = pm[k];
    if (cap.maxImageCount && want > cap.maxImageCount) want = cap.maxImageCount;
    VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = sw.surf;
    ci.minImageCount = want;
    ci.imageFormat = f.format;
    ci.imageColorSpace = f.colorSpace;
    ci.imageExtent = (VkExtent2D){(u32)w, (u32)h};
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.preTransform = cap.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : cap.currentTransform;
    ci.compositeAlpha = cap.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    ci.presentMode = mode;
    ci.clipped = VK_TRUE;
    if (vkCreateSwapchainKHR(dev, &ci, NULL, &sw.sc) != VK_SUCCESS) { sw.sc = VK_NULL_HANDLE; LOGW("[gfx] no swapchain"); return -1; }
    sw.n = 8;
    vkGetSwapchainImagesKHR(dev, sw.sc, &sw.n, sw.img);
    VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (u32 k = 0; k < sw.n; k++) CHECK(vkCreateSemaphore(dev, &si, NULL, &sw.done[k]));
    sw.w = (u32)w; sw.h = (u32)h;
    LOGW("[gfx] swapchain %dx%d, %u images, format %d, present mode %d", w, h, sw.n, f.format, mode);
    return 0;
}

static void swap_layout(VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = from == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = to == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR ? 0 : VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(bt->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static void present(Img *src, u32 w, u32 h) {
    if (vkplat_window_changed()) { batch_submit(VK_NULL_HANDLE, VK_NULL_HANDLE); batch_next(); swap_free(1); }
    static u64 retry;
    if (!sw.sc && (flips < retry || swap_make())) {
        if (flips >= retry) retry = flips + 10;
        batch_submit(VK_NULL_HANDLE, VK_NULL_HANDLE);
        batch_next();
        return;
    }
    u32 k = 0;
    VkResult r = vkAcquireNextImageKHR(dev, sw.sc, 100000000ull, bt->acquired, VK_NULL_HANDLE, &k);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        batch_submit(VK_NULL_HANDLE, VK_NULL_HANDLE);
        batch_next();
        if (r != VK_TIMEOUT && r != VK_NOT_READY) swap_free(r == VK_ERROR_SURFACE_LOST_KHR);
        return;
    }
    end_pass();
    barrier();
    swap_layout(sw.img[k], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    // letterbox to the source aspect
    s32 dw = (s32)sw.w, dh = (s32)((u64)sw.w * h / w);
    if (dh > (s32)sw.h) { dh = (s32)sw.h; dw = (s32)((u64)sw.h * w / h); }
    s32 dx = ((s32)sw.w - dw) / 2, dy = ((s32)sw.h - dh) / 2;
    if (dx || dy) {
        VkClearColorValue black = {{0, 0, 0, 1}};
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(bt->cmd, sw.img[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
        swap_layout(sw.img[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    }
    VkImageBlit b = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(s32)w, (s32)h, 1}}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{dx, dy, 0}, {dx + dw, dy + dh, 1}}};
    vkCmdBlitImage(bt->cmd, src->img, src->layout, sw.img[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);
    swap_layout(sw.img[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    batch_submit(bt->acquired, sw.done[k]);
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &sw.done[k];
    pi.swapchainCount = 1;
    pi.pSwapchains = &sw.sc;
    pi.pImageIndices = &k;
    VkResult q = vkQueuePresentKHR(queue, &pi);
    batch_next();
    if (q == VK_ERROR_OUT_OF_DATE_KHR || q == VK_ERROR_SURFACE_LOST_KHR) swap_free(q == VK_ERROR_SURFACE_LOST_KHR);
    else if (q == VK_SUBOPTIMAL_KHR) {
        int ww, wh;
        vkplat_size(&ww, &wh);
        if (ww != (int)sw.w || wh != (int)sw.h) swap_free(0);
    }
}

static void dump_bmp(const char *path, int w, int h, const u8 *rgba) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    u32 row = w * 3, pad = (4 - row % 4) % 4, size = 54 + (row + pad) * h;
    u8 hd[54] = {'B', 'M'};
    memcpy(hd + 2, &size, 4);
    hd[10] = 54; hd[14] = 40;
    memcpy(hd + 18, &w, 4); memcpy(hd + 22, &h, 4);
    hd[26] = 1; hd[28] = 24;
    fwrite(hd, 1, 54, f);
    u8 *line = malloc(row + pad);
    memset(line, 0, row + pad);
    for (int y = 0; y < h; y++) {   // rgba rows are top-down; BMP rows bottom-up
        const u8 *s = rgba + (size_t)(h - 1 - y) * w * 4;
        for (int x = 0; x < w; x++) { line[3 * x] = s[4 * x + 2]; line[3 * x + 1] = s[4 * x + 1]; line[3 * x + 2] = s[4 * x]; }
        fwrite(line, 1, row + pad, f);
    }
    free(line);
    fclose(f);
}

void gfx_flip(u32 off, u32 pitch, u32 w, u32 h) {
    flips++;
    epoch++;
    vkplat_pump();
    keep_trim();
    if (gfx_list) gfx_list = gfx_list == 1 ? 2 : 0;
    if (!w || !h || w > 4096 || h > 4096) return;
    static Img mem_im;
    Img *src;
    Surf *s = surf_find(off, 0, w, h);
    if (s) {
        src = &s->im;
        w = s->w < w ? s->w : w;
        h = s->h < h ? s->h : h;
    } else {   // nothing rendered there: show guest memory (X8R8G8B8, big-endian)
        img_retire(&mem_im);
        if (img_new(&mem_im, VK_FORMAT_R8G8B8A8_UNORM, w, h, 1, 0, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, NULL)) return;
        img_layout(bt->up, &mem_im, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        Slice q = ring((VkDeviceSize)w * h * 4, 16);
        u32 ea = rsx_local_ea(off);
        for (u32 y = 0; y < h; y++)
            for (u32 x = 0; x < w; x++) {
                const u8 *g = G + ea + y * pitch + x * 4;
                u8 *o = q.p + (y * w + x) * 4;
                o[0] = g[1]; o[1] = g[2]; o[2] = g[3]; o[3] = 255;
            }
        upload_level(&mem_im, 0, 0, w, h, q);
        src = &mem_im;
    }
    if (dump_every && flips % dump_every == 0 && src->fmt == VK_FORMAT_R8G8B8A8_UNORM) {
        char path[96];
        snprintf(path, sizeof path, "run/frames/frame_%05llu.bmp", (unsigned long long)flips);
        dump_bmp(path, (int)w, (int)h, img_read(src, 0, 0, 0, w, h));
    }
    present(src, w, h);
    if (pcache_new && flips > pcache_new + 300) { pcache_new = 0; pcache_save(); }
}

// ---------------------------------------------------------------- init
static int fmt_ok(VkFormat f, VkFormatFeatureFlags want) {
    VkFormatProperties p;
    vkGetPhysicalDeviceFormatProperties(phys, f, &p);
    return (p.optimalTilingFeatures & want) == want;
}

int gfx_init(void) {
    const char *e = getenv("ACVD_GFX"), *sext = NULL;
    if (e && *e == '0') return -1;
    gipa = vkplat_init(1280, 720, &sext);
    if (!gipa) { LOGW("[gfx] no window or no Vulkan; rendering disabled"); return -1; }
#define LOAD_G(n) n = (PFN_##n)gipa(NULL, #n);
    VK_GLOBAL(LOAD_G)
    u32 ver = VK_API_VERSION_1_0;
    if (vkEnumerateInstanceVersion) vkEnumerateInstanceVersion(&ver);
    if (!vkCreateInstance || ver < VK_API_VERSION_1_3) { LOGE("[gfx] Vulkan 1.3 is needed, the loader has %u.%u", VK_API_VERSION_MAJOR(ver), VK_API_VERSION_MINOR(ver)); return -1; }
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "acvd", 1, "acvd", 1, VK_API_VERSION_1_3};
    const char *iext[2] = {VK_KHR_SURFACE_EXTENSION_NAME, sext}, *layer = "VK_LAYER_KHRONOS_validation";
    VkInstanceCreateInfo ii = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai, 0, NULL, 2, iext};
    if (getenv("ACVD_VK_VALIDATE")) { ii.enabledLayerCount = 1; ii.ppEnabledLayerNames = &layer; }
    VkResult r = vkCreateInstance(&ii, NULL, &inst);
    if (r == VK_ERROR_LAYER_NOT_PRESENT) { LOGW("[gfx] no validation layer"); ii.enabledLayerCount = 0; r = vkCreateInstance(&ii, NULL, &inst); }
    if (r != VK_SUCCESS) { LOGE("[gfx] vkCreateInstance: %d", r); return -1; }
#define LOAD_I(n) if (!(n = (PFN_##n)gipa(inst, #n))) { LOGE("[gfx] missing %s", #n); return -1; }
    VK_INSTANCE(LOAD_I)
    VkPhysicalDevice pd[8];
    u32 n = 8, nq = 16;
    vkEnumeratePhysicalDevices(inst, &n, pd);
    VkPhysicalDeviceProperties pp;
    for (u32 k = 0; k < n; k++) {   // the first usable one, better a discrete GPU
        vkGetPhysicalDeviceProperties(pd[k], &pp);
        if (pp.apiVersion >= VK_API_VERSION_1_3 && (!phys || pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)) phys = pd[k];
    }
    if (!phys) { LOGE("[gfx] no device with Vulkan 1.3"); return -1; }
    vkGetPhysicalDeviceProperties(phys, &pp);
    limits = pp.limits;
    if (limits.minUniformBufferOffsetAlignment < 16) limits.minUniformBufferOffsetAlignment = 16;
    LOGW("[gfx] Vulkan %u.%u.%u on %s, driver 0x%x", VK_API_VERSION_MAJOR(pp.apiVersion), VK_API_VERSION_MINOR(pp.apiVersion),
         VK_API_VERSION_PATCH(pp.apiVersion), pp.deviceName, pp.driverVersion);
    vkGetPhysicalDeviceMemoryProperties(phys, &memp);
    VkQueueFamilyProperties qf[16];
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qf);
    for (qfam = 0; qfam < nq && !(qf[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT); qfam++) {}
    if (qfam == nq) return -1;
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13};
    vkGetPhysicalDeviceFeatures2(phys, &f2);
    if (!f13.dynamicRendering) { LOGE("[gfx] no dynamic rendering"); return -1; }
    has_bc = f2.features.textureCompressionBC;
    VkPhysicalDeviceVulkan13Features w13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    w13.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceFeatures2 w2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &w13};
    w2.features.textureCompressionBC = f2.features.textureCompressionBC;
    w2.features.robustBufferAccess = f2.features.robustBufferAccess;
    float prio = 1;
    VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    const char *dext = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    VkDeviceCreateInfo di = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &w2, 0, 1, &qi, 0, NULL, 1, &dext};
    if ((r = vkCreateDevice(phys, &di, NULL, &dev)) != VK_SUCCESS) { LOGE("[gfx] vkCreateDevice: %d", r); return -1; }
#define LOAD_D(n) if (!(n = (PFN_##n)vkGetDeviceProcAddr(dev, #n))) { LOGE("[gfx] missing %s", #n); return -1; }
    VK_DEVICE(LOAD_D)
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    VkFormatFeatureFlags zw = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    depth_fmt = fmt_ok(VK_FORMAT_D24_UNORM_S8_UINT, zw) ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
    LOGW("[gfx] compressed textures %s, depth format %d", has_bc ? "on the GPU" : "unpacked by the CPU", depth_fmt);

    e = getenv("ACVD_DUMP_FRAMES");
    dump_every = e ? atoi(e) : 0;
    e = getenv("ACVD_LIST_TARGET");
    list_target = e ? (u32)strtoul(e, NULL, 0) : 0;
    dump_shaders = getenv("ACVD_DUMP_SHADERS") != NULL;
    plat_mkdir("run");
    if (dump_every) plat_mkdir("run/frames");
    plat_mkdir("run/shaders");
    plat_mkdir("run/spirv");

    // one descriptor layout for all programs, see rsx_shader.h
    VkDescriptorSetLayoutBinding lb[18];
    for (u32 k = 0; k < 18; k++)
        lb[k] = (VkDescriptorSetLayoutBinding){k, k < 2 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                               k == 0 ? VK_SHADER_STAGE_VERTEX_BIT : k == 1 ? VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_FRAGMENT_BIT};
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 18, lb};
    CHECK(vkCreateDescriptorSetLayout(dev, &li, NULL, &dsl));
    VkPushConstantRange pr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &pr};
    CHECK(vkCreatePipelineLayout(dev, &pl, NULL, &playout));

    // compiled pipelines from earlier runs (the driver ignores data of another driver or version)
    VkPipelineCacheCreateInfo pc = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    FILE *f = fopen("run/pipelines.bin", "rb");
    void *old = NULL;
    if (f) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz > 32 && (old = malloc(sz)) && fread(old, 1, sz, f) == (size_t)sz) { pc.initialDataSize = sz; pc.pInitialData = old; }
        fclose(f);
    }
    if (vkCreatePipelineCache(dev, &pc, NULL, &pcache) != VK_SUCCESS) { pc.initialDataSize = 0; CHECK(vkCreatePipelineCache(dev, &pc, NULL, &pcache)); }
    free(old);

    for (u32 k = 0; k < NB; k++) {
        Batch *b = &batches[k];
        VkCommandPoolCreateInfo cp = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, qfam};
        CHECK(vkCreateCommandPool(dev, &cp, NULL, &b->pool));
        VkCommandBuffer cb[2];
        VkCommandBufferAllocateInfo ca = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, b->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2};
        CHECK(vkAllocateCommandBuffers(dev, &ca, cb));
        b->up = cb[0]; b->cmd = cb[1];
        VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        CHECK(vkCreateFence(dev, &fi, NULL, &b->fence));
        VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        CHECK(vkCreateSemaphore(dev, &si, NULL, &b->acquired));
        VkQueryPoolCreateInfo qp = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2};
        CHECK(vkCreateQueryPool(dev, &qp, NULL, &b->q));
    }
    batch_begin();
    static const u8 white[4] = {255, 255, 255, 255}, grey[4] = {64, 64, 64, 255};
    dummy_new(&dummy_2d, 0, white);
    dummy_new(&dummy_cube, 1, grey);
    return 0;
}

void gfx_shutdown(void) {}
