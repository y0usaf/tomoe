#include "gfx.h"
#include "drm.h"
#include "upload.h"
#include <dirent.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#if defined(__x86_64__)
#include <immintrin.h>
#endif
#include <vulkan/vulkan.h>
#include "shaders/scene.vert.h"
#include "shaders/scene.frag.h"
#include "shaders/scene.frag.kill.h"
#include "shaders/quad_local.vert.h"
#include "shaders/quad_solid.vert.h"
#include "shaders/solid.frag.h"
#include "shaders/tex_plain.frag.h"
#include "shaders/tex_opaque.frag.h"
#include "shaders/shadow.frag.h"
#include "shaders/blur.vert.h"
#include "shaders/down.frag.h"
#include "shaders/up.frag.h"
#include "shaders/down.comp.h"
#include "shaders/up.comp.h"
#include "shaders/lut.frag.h"
#include "shaders/ext.frag.h"
#include "shaders/ext.frag.kill.h"
#include "shaders/glass.frag.h"
#include "shader-vk.h"
enum {
    BLENDS = 3, TARGET_FORMATS = 8, POOL_SETS = 64, CHUNK_MIN = 64 << 10,
    CHUNK_RECYCLE_MAX = 256 << 10, CHUNK_SPARE_MAX = 4, SCENE_RESERVE = 256,
    BATCH_LIMIT = 32, BATCH_ACQUIRED_INLINE = 16, BATCH_WAITS_INLINE = 8, POOLS_INLINE = 8,
    GRAVES_INLINE = 32, IMAGES_INLINE = 64, TEXTURES_INLINE = 64, CHUNKS_INLINE = 32,
    LEVEL_POOL = 4, LEVEL_POOL_MAX_BYTES = 12 << 20, LEVEL_POOL_ITEM_MAX = 8 << 20,
    YUV_FORMATS = 3, YUV_POOL_SETS = 32, LEVEL_FORMAT = VK_FORMAT_B8G8R8A8_UNORM,
};
enum scene_pipe { PIPE_SOLID, PIPE_TEX_PLAIN, PIPE_TEX_OPAQUE, PIPE_SHADOW, PIPE_SCENE, SCENE_PIPES };
enum vert_layout { VLAYOUT_NONE, VLAYOUT_SCENE, VLAYOUT_LOCAL, VLAYOUT_TEX, VLAYOUT_SOLID };
struct spv_blob { const uint32_t *code; size_t bytes; };
#define SPV(arr) ((struct spv_blob){ arr, sizeof(arr) })
#define VKS(T, ...) { .sType = VK_STRUCTURE_TYPE_##T, __VA_ARGS__ }
#define VKS0(T) { .sType = VK_STRUCTURE_TYPE_##T }
#define VK_DEL(fn, h) do { if (h) fn(v->dev, h, NULL); } while (0)
#define ST_COLOR VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT
#define ST_FRAG  VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT
#define ST_COMP  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
#define ST_COPY  VK_PIPELINE_STAGE_2_COPY_BIT
#define ST_BLIT  VK_PIPELINE_STAGE_2_BLIT_BIT
#define ST_CLEAR VK_PIPELINE_STAGE_2_CLEAR_BIT
#define ST_ALL   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT
#define AC_CR    VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT
#define AC_CW    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
#define AC_SR    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT
#define AC_SW    VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
#define AC_TR    VK_ACCESS_2_TRANSFER_READ_BIT
#define AC_TW    VK_ACCESS_2_TRANSFER_WRITE_BIT
#define AC_MR    VK_ACCESS_2_MEMORY_READ_BIT
#define AC_MW    VK_ACCESS_2_MEMORY_WRITE_BIT
struct vk;
struct vk_image {
    struct addon addon;
    struct wl_list link;
    struct vk *v;
    VkImage image; VkDeviceMemory memory; VkImageView view, sample; VkDescriptorSet set, storage_set;
    VkDescriptorPool pool, storage_pool; VkFormat format; VkImageUsageFlags usage;
    uint32_t drm_format; int width, height, fd, yuv; bool foreign, target, owned, used, alpha_one, pooled;
    uint64_t batch, written, copied, sync_rw;
    struct vk_image *pool_next;
};
struct vk_texture {
    struct texture base; struct vk *v; struct vk_image *image; struct buffer *buffer;
    uint32_t format; bool alpha, external, pooled; uint64_t bytes;
    struct vk_texture *pool_next;
};
struct grave {
    struct grave *next; uint64_t serial; struct chunk *chunk;
    VkImage image; VkDeviceMemory memory; VkImageView view, sample;
    VkDescriptorSet set, storage_set; VkDescriptorPool pool, storage_pool;
    VkShaderModule module; VkPipeline pipelines[TARGET_FORMATS]; bool pooled;
};
struct chunk {
    struct chunk *next; VkDescriptorSet ubo; VkBuffer buffer; VkDeviceMemory memory;
    unsigned char *map; VkDeviceSize size, used; bool pooled;
};
struct batch {
    VkCommandBuffer pre, main; VkFence fence; VkSemaphore signal;
    VkSemaphoreSubmitInfo *wait_infos, waits_inline[BATCH_WAITS_INLINE];
    size_t wait_cap; uint32_t wait_count, wait_made;
    struct chunk *chunks; VkDeviceSize staged;
    struct vk_image **acquired, *acquired_inline[BATCH_ACQUIRED_INLINE];
    size_t acquired_len, acquired_cap; VkQueryPool queries; int64_t submit_ns; uint64_t serial; bool busy, has_ts, is_frame;
};
struct quad_local_in { float pos[8], local[8]; };
struct scene_instance { float pos[8], local[8], tex[8], color[4], tint[4], params[4], extra[4], shape[4]; };
struct scene_item { struct scene_instance in; struct vk_image *image; int filter, blend, pipe; int32_t scissor[4]; };
struct scene { struct scene_item *items; size_t count, cap; struct pass *owner; };
struct ext_push { float tint[4], size[2], alpha, opaque, clip, radius; };
struct yuv_path {
    bool supported, midpoint, linear; uint64_t modifiers[32]; int modifier_count;
    VkSamplerYcbcrConversion conversion; VkSampler sampler; VkDescriptorSetLayout set_layout; VkPipelineLayout layout;
    VkDescriptorPool *pools; size_t pool_count; VkFormat targets[TARGET_FORMATS]; VkPipeline pipelines[TARGET_FORMATS];
};
struct blur_push { float half_pixel[2], offset, grain, vibrancy; };
struct blur_comp_push { float half_pixel[2], uv_step[2], uv_origin[2], uv_min[2], uv_max[2]; int32_t rect_off[2], rect_end[2]; float offset, grain, vibrancy; };
struct glass_push { float box[4], resolution[2], bend; };
struct gfx_prog {
    int builtin, refs; struct gfx_prog *next; struct vk *v; uint64_t hash; uint32_t *code; size_t words; uint32_t reads; bool opaque;
    VkShaderModule frag; VkFormat formats[TARGET_FORMATS]; VkPipeline pipelines[TARGET_FORMATS];
};
struct user_uniforms {
    float mouse[4], marks_box[4], beneath_box[4], frost_box[4], resolution[3], time; int32_t frame, trail_count, window_count, reserved;
    float trail[POINTER_TRAIL][4], data[SHADER_DATA / 4][4], windows[SHADER_WINDOWS][4], selection[4][4];
};
_Static_assert(sizeof(struct user_uniforms) == 2080, "std140 TomoeUniforms is 2080 bytes");
struct target_pipelines { VkFormat format; VkPipeline scene[SCENE_PIPES][BLENDS], lut, glass; };
struct vk {
    struct render base;
    VkInstance instance; VkPhysicalDevice phys; VkDevice dev; VkQueue queue; uint32_t family;
    VkPhysicalDeviceMemoryProperties memory; VkDeviceSize atom, ubo_align; uint32_t max_extent;
    VkPipelineCache pipeline_cache; char *pipeline_cache_path; size_t pipeline_cache_bytes;
    uint32_t vendor_id, device_id; uint8_t cache_uuid[VK_UUID_SIZE];
    PFN_vkGetMemoryFdPropertiesKHR memory_fd_properties; PFN_vkGetMemoryFdKHR memory_fd;
    PFN_vkGetImageDrmFormatModifierPropertiesEXT image_modifier; PFN_vkGetSemaphoreFdKHR semaphore_fd;
    PFN_vkImportSemaphoreFdKHR import_semaphore;
    bool sync_fd, nvidia_drm, ycbcr, queue_compute, compute_blur, demote, software, lost, rendering, need_trim, timestamps, in_target;
    VkCommandPool command_pool;
    struct batch batches[BATCH_LIMIT], *open; size_t batch_count;
    uint64_t serial, done, latches, submits, lose_at;
    uint64_t chunks_made, chunk_bytes, images_made, fence_waits, levels_made, imports_made;
    struct grave *graves, *grave_free, graves_inline[GRAVES_INLINE];
    struct vk_image *image_free_list, images_inline[IMAGES_INLINE];
    struct vk_texture *tex_free_list, textures_inline[TEXTURES_INLINE];
    struct chunk *chunk_free_list, chunks_inline[CHUNKS_INLINE], *spare;
    VkDescriptorSetLayout image_layout, sampler_layout, storage_layout, ubo_layout;
    VkDescriptorPool sampler_pool, ubo_pool, *pools, *storage_pools, pools_inline[POOLS_INLINE], storage_pools_inline[POOLS_INLINE];
    size_t pool_count, storage_pool_count; VkSampler samplers[2]; VkDescriptorSet sampler_sets[2];
    VkPipelineLayout layout, blur_layout, blur_comp_layout, lut_layout, glass_layout, user_layout;
    struct yuv_path yuv[YUV_FORMATS];
    struct gfx_prog *user_progs, glass_program;
    VkPipeline down, up, down_comp, up_comp;
    struct target_pipelines targets[TARGET_FORMATS];
    struct wl_list images;
    struct vk_image *dummy, *target, *bound, *pool[LEVEL_POOL];
    VkRect2D render_area; int pooled; uint64_t pooled_bytes;
    struct { struct chunk *chunk; uint64_t serial[UPLOAD_FENCES], limit[UPLOAD_FENCES]; int fences; bool failed, unfenced; } staging;
    double ts_period; uint32_t ts_bits; FILE *ts_log;
    struct scene scene;
};
static uint64_t serials;
static struct vk *current_vk;
static void heap_trim(void) {
#ifdef __GLIBC__
    malloc_trim(0);
#endif
}
static inline bool format_xrgb8(uint32_t fmt) { return fmt == DRM_FORMAT_XRGB8888 || fmt == DRM_FORMAT_XBGR8888; }
#if defined(__x86_64__)
#define OR512(d, s, o) _mm512_storeu_si512((d) + (o), _mm512_or_si512(_mm512_loadu_si512((s) + (o)), m))
#define OR256(d, s, o) _mm256_storeu_si256((__m256i *)((d) + (o)), _mm256_or_si256(_mm256_loadu_si256((const __m256i *)((s) + (o))), m))
#define OR128(d, s, o) _mm_storeu_si128((__m128i *)((d) + (o)), _mm_or_si128(_mm_loadu_si128((const __m128i *)((s) + (o))), m))
__attribute__((target("avx512f")))
static void or_alpha_avx512(unsigned char *dst, const unsigned char *src, size_t pixels) {
    __m512i m = _mm512_set1_epi32((int)0xff000000u); size_t k = 0;
    if (dst == src) {
        for (; k + 256 <= pixels; k += 256) {
            unsigned char *p = dst + k * 4;
            OR512(p, p, 0); OR512(p, p, 64); OR512(p, p, 128); OR512(p, p, 192);
            OR512(p, p, 256); OR512(p, p, 320); OR512(p, p, 384); OR512(p, p, 448);
            OR512(p, p, 512); OR512(p, p, 576); OR512(p, p, 640); OR512(p, p, 704);
            OR512(p, p, 768); OR512(p, p, 832); OR512(p, p, 896); OR512(p, p, 960);
        }
    } else for (; k + 64 <= pixels; k += 64) {
        unsigned char *d = dst + k * 4; const unsigned char *s = src + k * 4;
        OR512(d, s, 0); OR512(d, s, 64); OR512(d, s, 128); OR512(d, s, 192);
    }
    for (; k + 16 <= pixels; k += 16) OR512(dst + k * 4, src + k * 4, 0);
    for (; k < pixels; k++) { uint32_t px; memcpy(&px, src + k * 4, 4); px |= 0xff000000u; memcpy(dst + k * 4, &px, 4); }
}
__attribute__((target("avx2")))
static void or_alpha_avx2(unsigned char *dst, const unsigned char *src, size_t pixels) {
    __m256i m = _mm256_set1_epi32((int)0xff000000u); size_t k = 0;
    for (; k + 32 <= pixels; k += 32) {
        unsigned char *d = dst + k * 4; const unsigned char *s = src + k * 4;
        OR256(d, s, 0); OR256(d, s, 32); OR256(d, s, 64); OR256(d, s, 96);
    }
    for (; k + 8 <= pixels; k += 8) OR256(dst + k * 4, src + k * 4, 0);
    for (; k < pixels; k++) { uint32_t px; memcpy(&px, src + k * 4, 4); px |= 0xff000000u; memcpy(dst + k * 4, &px, 4); }
}
static void copy_xrgb_row(unsigned char *dst, const unsigned char *src, size_t pixels) {
    if (__builtin_cpu_supports("avx512f")) { or_alpha_avx512(dst, src, pixels); return; }
    if (__builtin_cpu_supports("avx2")) { or_alpha_avx2(dst, src, pixels); return; }
    __m128i m = _mm_set1_epi32((int)0xff000000u); size_t k = 0;
    for (; k + 16 <= pixels; k += 16) {
        unsigned char *d = dst + k * 4; const unsigned char *s = src + k * 4;
        OR128(d, s, 0); OR128(d, s, 16); OR128(d, s, 32); OR128(d, s, 48);
    }
    for (; k + 4 <= pixels; k += 4) OR128(dst + k * 4, src + k * 4, 0);
    for (; k < pixels; k++) { uint32_t px; memcpy(&px, src + k * 4, 4); px |= 0xff000000u; memcpy(dst + k * 4, &px, 4); }
}
#else
static void copy_xrgb_row(unsigned char *dst, const unsigned char *src, size_t pixels) {
    for (size_t k = 0; k < pixels; k++) { uint32_t px; memcpy(&px, src + k * 4, 4); px |= 0xff000000u; memcpy(dst + k * 4, &px, 4); }
}
#endif
static void level_pool_drain(struct vk *v);
static void staging_poll(struct vk *v, bool wait);
static void staging_free(struct vk *v);
static VkShaderModule shader_module(struct vk *v, const uint32_t *code, size_t bytes);
static bool wait_fd(struct vk *v, int fd);
static void external_quad(struct pass *pass, struct vk_texture *t, const float pos[8], const float local[8], const float texcoords[8], const struct region *clip,
    const struct ext_push *push);
static inline struct vk *V(struct render *r) { return (struct vk *)r; }
static bool clamp_rect(struct rect r, int w, int h, int *x1, int *y1, int *x2, int *y2) {
    *x1 = r.x1 < 0 ? 0 : r.x1; *y1 = r.y1 < 0 ? 0 : r.y1;
    *x2 = r.x2 > w ? w : r.x2; *y2 = r.y2 > h ? h : r.y2;
    return *x2 > *x1 && *y2 > *y1;
}
static const struct pixel {
    uint32_t drm; VkFormat vk; bool alpha;
} pixels[] = {
    { DRM_FORMAT_ARGB8888, VK_FORMAT_B8G8R8A8_UNORM, true },
    { DRM_FORMAT_XRGB8888, VK_FORMAT_B8G8R8A8_UNORM, false },
    { DRM_FORMAT_ABGR8888, VK_FORMAT_R8G8B8A8_UNORM, true },
    { DRM_FORMAT_XBGR8888, VK_FORMAT_R8G8B8A8_UNORM, false },
    { DRM_FORMAT_ARGB2101010, VK_FORMAT_A2R10G10B10_UNORM_PACK32, true },
    { DRM_FORMAT_XRGB2101010, VK_FORMAT_A2R10G10B10_UNORM_PACK32, false },
    { DRM_FORMAT_ABGR2101010, VK_FORMAT_A2B10G10R10_UNORM_PACK32, true },
    { DRM_FORMAT_XBGR2101010, VK_FORMAT_A2B10G10R10_UNORM_PACK32, false },
    { DRM_FORMAT_ABGR16161616F, VK_FORMAT_R16G16B16A16_SFLOAT, true },
    { DRM_FORMAT_XBGR16161616F, VK_FORMAT_R16G16B16A16_SFLOAT, false },
    { DRM_FORMAT_RGB565, VK_FORMAT_R5G6B5_UNORM_PACK16, false },
};
static const struct yuv_format {
    uint32_t drm; VkFormat vk;
} yuv_formats[YUV_FORMATS] = {
    { DRM_FORMAT_NV12, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM },
    { DRM_FORMAT_P010, VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 },
    { DRM_FORMAT_YUV420, VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM },
};
static int yuv_for(uint32_t drm) {
    for (int i = 0; i < YUV_FORMATS; i++) if (yuv_formats[i].drm == drm) return i;
    return -1;
}
static const struct pixel *pixel_for(uint32_t drm) {
    for (size_t i = 0; i < sizeof(pixels) / sizeof(pixels[0]); i++) if (pixels[i].drm == drm) return &pixels[i];
    return NULL;
}
static bool shm_format(uint32_t drm) { return drm == DRM_FORMAT_ARGB8888 || drm == DRM_FORMAT_XRGB8888 || drm == DRM_FORMAT_ABGR8888 || drm == DRM_FORMAT_XBGR8888; }
static bool format_alpha(uint32_t format) { const struct pixel *p = pixel_for(format); return p && p->alpha; }
static int memory_type(struct vk *v, uint32_t bits, VkMemoryPropertyFlags need, VkMemoryPropertyFlags want) {
    int fallback = -1;
    for (uint32_t i = 0; i < v->memory.memoryTypeCount; i++) {
        if (!(bits & (1u << i))) continue;
        VkMemoryPropertyFlags flags = v->memory.memoryTypes[i].propertyFlags;
        if ((flags & need) != need) continue;
        if ((flags & want) == want) return (int)i;
        if (fallback < 0) fallback = (int)i;
    }
    return fallback;
}
static void stage_barrier(VkCommandBuffer cb, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
    VkMemoryBarrier2 m = VKS(MEMORY_BARRIER_2, .srcStageMask = src_stage, .srcAccessMask = src_access, .dstStageMask = dst_stage, .dstAccessMask = dst_access );
    VkDependencyInfo info = VKS(DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &m ); vkCmdPipelineBarrier2(cb, &info);
}
static void memory_barrier(struct vk *v, VkCommandBuffer cb, VkPipelineStageFlags2 ss, VkAccessFlags2 sa, VkPipelineStageFlags2 ds, VkAccessFlags2 da) {
    (void)v; stage_barrier(cb, ss, sa, ds, da);
}
static void full_barrier(struct vk *v, VkCommandBuffer cb) { memory_barrier(v, cb, ST_ALL, AC_MW, ST_ALL, AC_MR | AC_MW); }
static void image_sync(VkCommandBuffer cb, VkImage image, VkPipelineStageFlags2 ss, VkAccessFlags2 sa,
        VkPipelineStageFlags2 ds, VkAccessFlags2 da, VkImageLayout from, VkImageLayout to,
        uint32_t sf, uint32_t df) {
    VkImageMemoryBarrier2 b = VKS(IMAGE_MEMORY_BARRIER_2, .srcStageMask = ss, .srcAccessMask = sa, .dstStageMask = ds, .dstAccessMask = da,
        .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = sf, .dstQueueFamilyIndex = df,
        .image = image, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } );
    VkDependencyInfo info = VKS(DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b );
    vkCmdPipelineBarrier2(cb, &info);
}
static void image_barrier(VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to, uint32_t sf, uint32_t df) {
    image_sync(cb, image, ST_ALL, AC_MW, ST_ALL, AC_MR | AC_MW, from, to, sf, df);
}
static bool set_layout_make(struct vk *v, VkDescriptorType type, VkShaderStageFlags stages, const VkSampler *imm, VkDescriptorSetLayout *out) {
    VkDescriptorSetLayoutBinding b = { .descriptorType = type, .descriptorCount = 1, .stageFlags = stages, .pImmutableSamplers = imm };
    VkDescriptorSetLayoutCreateInfo ci = VKS(DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b );
    if (vkCreateDescriptorSetLayout(v->dev, &ci, NULL, out) != VK_SUCCESS) { *out = VK_NULL_HANDLE; return false; }
    return true;
}
static bool pipe_layout_make(struct vk *v, const VkDescriptorSetLayout *sets, uint32_t nsets, VkShaderStageFlags push_stage, uint32_t push_size, VkPipelineLayout *out) {
    VkPushConstantRange pr = { push_stage, 0, push_size };
    VkPipelineLayoutCreateInfo ci = VKS(PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = nsets, .pSetLayouts = sets,
        .pushConstantRangeCount = push_size ? 1 : 0, .pPushConstantRanges = push_size ? &pr : NULL );
    if (vkCreatePipelineLayout(v->dev, &ci, NULL, out) != VK_SUCCESS) { *out = VK_NULL_HANDLE; return false; }
    return true;
}
static bool desc_pool_make(struct vk *v, VkDescriptorType type, uint32_t n, bool free_bit, VkDescriptorPool *out) {
    VkDescriptorPoolSize sz = { type, n };
    VkDescriptorPoolCreateInfo ci = VKS(DESCRIPTOR_POOL_CREATE_INFO, .flags = free_bit ? VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT : 0,
        .maxSets = n, .poolSizeCount = 1, .pPoolSizes = &sz );
    if (vkCreateDescriptorPool(v->dev, &ci, NULL, out) != VK_SUCCESS) { *out = VK_NULL_HANDLE; return false; }
    return true;
}
static bool desc_alloc(struct vk *v, VkDescriptorPool pool, VkDescriptorSetLayout layout, VkDescriptorSet *out) {
    VkDescriptorSetAllocateInfo ai = VKS(DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &layout );
    if (vkAllocateDescriptorSets(v->dev, &ai, out) != VK_SUCCESS) { *out = VK_NULL_HANDLE; return false; }
    return true;
}
#define POOL_DEFINE(name, type, list, link) \
static type *name##_alloc_obj(struct vk *v) { \
    if (v->list) { type *o = v->list; v->list = o->link; *o = (type){ .pooled = true }; return o; } \
    return calloc(1, sizeof(type)); \
} \
static void name##_release_obj(struct vk *v, type *o) { \
    if (o->pooled) { o->link = v->list; v->list = o; } else free(o); \
}
POOL_DEFINE(chunk, struct chunk, chunk_free_list, next)
POOL_DEFINE(image, struct vk_image, image_free_list, pool_next)
POOL_DEFINE(tex, struct vk_texture, tex_free_list, pool_next)
static void chunk_free(struct vk *v, struct chunk *c) {
    if (!c) return;
    if (c->ubo) vkFreeDescriptorSets(v->dev, v->ubo_pool, 1, &c->ubo);
    if (c->map) vkUnmapMemory(v->dev, c->memory);
    vkDestroyBuffer(v->dev, c->buffer, NULL); vkFreeMemory(v->dev, c->memory, NULL); chunk_release_obj(v, c);
}
static struct chunk *chunk_new(struct vk *v, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags want) {
    struct chunk *c = chunk_alloc_obj(v);
    if (!c) return NULL;
    VkBufferCreateInfo info = VKS(BUFFER_CREATE_INFO, .size = size, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE );
    if (vkCreateBuffer(v->dev, &info, NULL, &c->buffer) != VK_SUCCESS) { chunk_release_obj(v, c); return NULL; }
    VkMemoryRequirements req; vkGetBufferMemoryRequirements(v->dev, c->buffer, &req);
    int type = memory_type(v, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, want);
    VkMemoryAllocateInfo alloc = VKS(MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = (uint32_t)type );
    void *map = NULL;
    if (type < 0 || vkAllocateMemory(v->dev, &alloc, NULL, &c->memory) != VK_SUCCESS) {
        vkDestroyBuffer(v->dev, c->buffer, NULL); chunk_release_obj(v, c); return NULL;
    }
    if (vkBindBufferMemory(v->dev, c->buffer, c->memory, 0) != VK_SUCCESS || vkMapMemory(v->dev, c->memory, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS) {
        chunk_free(v, c); return NULL;
    }
    c->map = map; c->size = size; v->chunks_made++; v->chunk_bytes += size; return c;
}
static void bury_now(struct vk *v, struct grave *g) {
    if (g->chunk) chunk_free(v, g->chunk);
    for (int i = 0; i < TARGET_FORMATS; i++) if (g->pipelines[i]) { vkDestroyPipeline(v->dev, g->pipelines[i], NULL); v->need_trim = true; }
    VK_DEL(vkDestroyShaderModule, g->module);
    if (g->set) vkFreeDescriptorSets(v->dev, g->pool, 1, &g->set);
    if (g->storage_set) vkFreeDescriptorSets(v->dev, g->storage_pool, 1, &g->storage_set);
    if (g->sample && g->sample != g->view) vkDestroyImageView(v->dev, g->sample, NULL);
    VK_DEL(vkDestroyImageView, g->view); VK_DEL(vkDestroyImage, g->image); VK_DEL(vkFreeMemory, g->memory);
}
static void graves_sweep(struct vk *v, bool all) {
    for (struct grave **link = &v->graves; *link;) {
        struct grave *g = *link;
        if (!all && g->serial > v->done) { link = &g->next; continue; }
        *link = g->next; bury_now(v, g);
        if (g->pooled) { g->next = v->grave_free; v->grave_free = g; } else free(g);
    }
}
static int64_t ts_now_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now); return (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;
}
static void batch_recycle(struct vk *v, struct batch *b) {
    size_t spare_count = 0;
    for (struct chunk *s = v->spare; s; s = s->next) spare_count++;
    while (b->chunks) {
        struct chunk *c = b->chunks;
        b->chunks = c->next;
        if (c->size > CHUNK_RECYCLE_MAX || spare_count >= CHUNK_SPARE_MAX) { chunk_free(v, c); continue; }
        c->used = 0; c->next = v->spare; v->spare = c; spare_count++;
    }
    b->acquired_len = 0; b->wait_count = 0; b->staged = 0; b->has_ts = false; b->is_frame = false; b->submit_ns = 0;
}
static void device_lost(struct vk *v, const char *where) {
    if (v->lost) return;
    v->lost = true;
    tomoe_log(LOG_ERROR, "tomoe: the Vulkan device was lost (%s); Tomoe exits so its supervisor "
        "can start it on a fresh device", where);
    loop_request_fail("the Vulkan device was lost");
}
static VkResult fence_wait(struct vk *v, VkFence fence) {
    if (v->lost) return VK_ERROR_DEVICE_LOST;
    VkResult r = vkWaitForFences(v->dev, 1, &fence, VK_TRUE, UINT64_MAX);
    if (r == VK_ERROR_DEVICE_LOST) device_lost(v, "a fence wait");
    return r;
}
static void staging_pop_fence(struct vk *v) {
    if (v->base.upload) v->base.upload->gpu_done = v->staging.limit[0];
    v->staging.fences--;
    memmove(v->staging.serial, v->staging.serial + 1, sizeof(uint64_t) * (size_t)v->staging.fences);
    memmove(v->staging.limit, v->staging.limit + 1, sizeof(uint64_t) * (size_t)v->staging.fences);
}
static bool staging_trim_idle(struct vk *v) {
    struct upload *u = v->base.upload;
    if (!v->staging.chunk || v->staging.chunk->size <= (1 << 20) || v->staging.fences || v->staging.unfenced || !u || !upload_idle(u) || upload_pending(u)) return false;
    staging_free(v); u->resume = UPLOAD_MIN_STAGING; u->stats.trims++; return true;
}
static void retire(struct vk *v, bool wait) {
    for (size_t i = 0; i < v->batch_count; i++) {
        struct batch *b = &v->batches[i];
        if (!b->busy) continue;
        if (v->lost) { b->busy = false; continue; }
        if (wait) fence_wait(v, b->fence);
        VkResult status = v->lost ? VK_ERROR_DEVICE_LOST : vkGetFenceStatus(v->dev, b->fence);
        if (status == VK_ERROR_DEVICE_LOST) { device_lost(v, "a fence status"); b->busy = false; continue; }
        if (status != VK_SUCCESS) continue;
        if (b->has_ts && b->is_frame && b->queries && !v->lost) {
            uint64_t ts[2] = { 0, 0 };
            if (vkGetQueryPoolResults(v->dev, b->queries, 0, 2, sizeof(ts), ts, sizeof(ts[0]), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
                uint64_t mask = v->ts_bits >= 64 ? UINT64_MAX : ((1ULL << v->ts_bits) - 1);
                uint64_t ns = (uint64_t)llround((double)((ts[1] - ts[0]) & mask) * v->ts_period);
                v->base.gpu_frames++; v->base.gpu_ns += ns;
                if (v->ts_log) fprintf(v->ts_log, "%" PRId64 " %" PRIu64 "\n", b->submit_ns ? b->submit_ns : ts_now_ns(), ns);
            }
        }
        vkResetFences(v->dev, 1, &b->fence); b->busy = false;
        if (b->serial > v->done) v->done = b->serial;
        batch_recycle(v, b);
    }
    graves_sweep(v, false); bool freed_staging = false;
    if (!wait && v->staging.chunk && v->staging.chunk->size > (1 << 20)) {
        while (v->staging.fences > 0 && v->staging.serial[0] <= v->done) { staging_pop_fence(v); }
        freed_staging = staging_trim_idle(v);
    }
    if (!wait && (v->need_trim || freed_staging)) { v->need_trim = false; heap_trim(); }
}
static VkSemaphore sync_fd_semaphore_new(struct vk *v) {
    VkExportSemaphoreCreateInfo ex = VKS(EXPORT_SEMAPHORE_CREATE_INFO, .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT );
    VkSemaphoreCreateInfo ci = VKS(SEMAPHORE_CREATE_INFO, .pNext = &ex ); VkSemaphore s = VK_NULL_HANDLE;
    return vkCreateSemaphore(v->dev, &ci, NULL, &s) == VK_SUCCESS ? s : VK_NULL_HANDLE;
}
static bool batch_init(struct vk *v, struct batch *b) {
    *b = (struct batch){ .wait_infos = b->waits_inline, .wait_cap = BATCH_WAITS_INLINE };
    VkCommandBuffer bufs[2];
    VkCommandBufferAllocateInfo ai = VKS(COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = v->command_pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2 );
    if (vkAllocateCommandBuffers(v->dev, &ai, bufs) != VK_SUCCESS) return false;
    b->pre = bufs[0]; b->main = bufs[1]; VkFenceCreateInfo fi = VKS0(FENCE_CREATE_INFO);
    if (vkCreateFence(v->dev, &fi, NULL, &b->fence) != VK_SUCCESS) { vkFreeCommandBuffers(v->dev, v->command_pool, 2, bufs); return false; }
    if (v->sync_fd) b->signal = sync_fd_semaphore_new(v);
    if (v->timestamps) {
        VkQueryPoolCreateInfo qp = VKS(QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 );
        if (vkCreateQueryPool(v->dev, &qp, NULL, &b->queries) != VK_SUCCESS) b->queries = VK_NULL_HANDLE;
    }
    return true;
}
static void batch_finish(struct vk *v, struct batch *b) {
    batch_recycle(v, b);
    if (b->queries) vkDestroyQueryPool(v->dev, b->queries, NULL);
    VkCommandBuffer bufs[2] = { b->pre, b->main };
    vkFreeCommandBuffers(v->dev, v->command_pool, 2, bufs); vkDestroyFence(v->dev, b->fence, NULL);
    if (b->signal) vkDestroySemaphore(v->dev, b->signal, NULL);
    for (uint32_t i = 0; i < b->wait_made; i++) vkDestroySemaphore(v->dev, b->wait_infos[i].semaphore, NULL);
    if (b->wait_infos != b->waits_inline) free(b->wait_infos);
    free(b->acquired);
}
static inline struct vk_image **batch_acquired(struct batch *b) { return b->acquired ? b->acquired : b->acquired_inline; }
static struct batch *batch_free(struct vk *v) {
    for (size_t i = 0; i < v->batch_count; i++) if (!v->batches[i].busy) return &v->batches[i];
    if (v->batch_count < BATCH_LIMIT) {
        struct batch *b = &v->batches[v->batch_count];
        if (!batch_init(v, b)) return NULL;
        v->batch_count++; return b;
    }
    struct batch *pick = &v->batches[0];
    for (size_t i = 1; i < v->batch_count; i++) if (v->batches[i].serial < pick->serial) pick = &v->batches[i];
    fence_wait(v, pick->fence); v->fence_waits++; retire(v, false); return pick->busy ? NULL : pick;
}
static struct batch *batch(struct vk *v) {
    if (v->open) return v->open;
    retire(v, false);
    struct batch *b = batch_free(v);
    if (!b) { tomoe_log(LOG_ERROR, "tomoe: vulkan cannot open a command batch"); return NULL; }
    VkCommandBufferBeginInfo begin = VKS(COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT );
    vkResetCommandBuffer(b->pre, 0); vkResetCommandBuffer(b->main, 0);
    if (vkBeginCommandBuffer(b->pre, &begin) != VK_SUCCESS || vkBeginCommandBuffer(b->main, &begin) != VK_SUCCESS) return NULL;
    b->serial = ++v->serial; b->is_frame = v->in_target; v->open = b;
    if (v->timestamps && b->queries) {
        vkCmdResetQueryPool(b->pre, b->queries, 0, 2);
        vkCmdWriteTimestamp2(b->pre, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, b->queries, 0); b->has_ts = true;
    }
    return b;
}
static void bury(struct vk *v, struct grave g) {
    g.serial = v->open ? v->open->serial : v->serial;
    if (g.serial <= v->done) { bury_now(v, &g); return; }
    struct grave *copy = v->grave_free;
    if (copy) { v->grave_free = copy->next; g.pooled = true; }
    else { copy = malloc(sizeof(*copy)); g.pooled = false; }
    if (!copy) { vkDeviceWaitIdle(v->dev); bury_now(v, &g); return; }
    *copy = g; copy->next = v->graves; v->graves = copy;
}
static void *stage_alloc_in(struct vk *v, VkDeviceSize size, VkDeviceSize align, struct chunk **chunk, VkDeviceSize *offset) {
    struct batch *b = batch(v);
    if (!b) return NULL;
    size = (size + 15) & ~(VkDeviceSize)15;
    struct chunk *c = b->chunks;
    VkDeviceSize at = c ? (c->used + align - 1) / align * align : 0;
    if (!c || at > c->size || c->size - at < size) {
        c = NULL;
        for (struct chunk **link = &v->spare; *link; link = &(*link)->next) {
            if ((*link)->size >= size) { c = *link; *link = c->next; break; }
        }
        if (!c) {
            VkDeviceSize want = size <= CHUNK_MIN ? CHUNK_MIN : ((size + CHUNK_MIN - 1) / CHUNK_MIN) * CHUNK_MIN;
            c = chunk_new(v, want, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, 0);
            if (!c) { tomoe_log(LOG_ERROR, "tomoe: vulkan cannot allocate %llu staging bytes", (unsigned long long)want); return NULL; }
        }
        c->used = 0; c->next = b->chunks; b->chunks = c; at = 0;
    }
    *chunk = c; *offset = at; b->staged += size + (at - c->used); c->used = at + size; return c->map + at;
}
static void *stage_alloc(struct vk *v, VkDeviceSize size, VkBuffer *buffer, VkDeviceSize *offset) {
    struct chunk *c;
    void *at = stage_alloc_in(v, size, 16, &c, offset);
    if (at) *buffer = c->buffer;
    return at;
}
static void rendering_close(struct vk *v) {
    if (!v->rendering) return;
    vkCmdEndRendering(v->open->main); v->rendering = false; v->bound = NULL;
}
static void rendering_end(struct vk *v) {
    if (!v->rendering) return;
    VkCommandBuffer cb = v->open->main; rendering_close(v);
    memory_barrier(v, cb, ST_FRAG | ST_COLOR, AC_CW, ST_FRAG | ST_COLOR | ST_COPY | ST_BLIT | ST_CLEAR, AC_SR | AC_CR | AC_CW | AC_TR | AC_TW);
}
static bool image_use_mode(struct vk *v, struct vk_image *image, bool write) {
    struct batch *b = batch(v);
    if (!b) return false;
    if (!image->foreign) return true;
    if (image->batch == b->serial) {
        if (write && !image->owned && image->fd >= 0 && v->sync_fd && image->sync_rw != b->serial) {
            struct dma_buf_export_sync_file ex = { .flags = DMA_BUF_SYNC_RW, .fd = -1 };
            if (ioctl(image->fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &ex) == 0 && ex.fd >= 0) wait_fd(v, ex.fd);
            image->sync_rw = b->serial;
        }
        return true;
    }
    size_t cap = b->acquired ? b->acquired_cap : BATCH_ACQUIRED_INLINE;
    if (b->acquired_len == cap) {
        size_t ncap = cap * 2;
        struct vk_image **grown = b->acquired ? realloc(b->acquired, ncap * sizeof(*grown)) : malloc(ncap * sizeof(*grown));
        if (!grown) return false;
        if (!b->acquired) memcpy(grown, b->acquired_inline, b->acquired_len * sizeof(*grown));
        b->acquired = grown; b->acquired_cap = ncap;
    }
    batch_acquired(b)[b->acquired_len++] = image; image->batch = b->serial;
    VkImageLayout from = (image->used || !image->owned) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
    image_barrier(b->pre, image->image, from, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_FOREIGN_EXT, v->family); image->used = true;
    if (!image->owned && image->fd >= 0 && v->sync_fd) {
        struct dma_buf_export_sync_file ex = { .flags = write ? DMA_BUF_SYNC_RW : DMA_BUF_SYNC_READ, .fd = -1 };
        if (ioctl(image->fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &ex) == 0 && ex.fd >= 0) wait_fd(v, ex.fd);
        if (write) image->sync_rw = b->serial;
    }
    return true;
}
static bool image_use(struct vk *v, struct vk_image *image) { return image_use_mode(v, image, false); }
static bool image_use_write(struct vk *v, struct vk_image *image) { return image_use_mode(v, image, true); }
static void release_foreign(struct vk *v, struct batch *b) {
    struct vk_image **acq = batch_acquired(b);
    for (size_t i = 0; i < b->acquired_len; i++)
        if (acq[i])
            image_barrier(b->main, acq[i]->image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, v->family, VK_QUEUE_FAMILY_FOREIGN_EXT);
}
static int submit(struct vk *v, bool export) {
    if (!v->open && !export) return -1;
    struct batch *b = batch(v);
    if (!b) return -1;
    rendering_end(v); release_foreign(v, b);
    if (b->has_ts && b->queries) { vkCmdWriteTimestamp2(b->main, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, b->queries, 1); b->submit_ns = ts_now_ns(); }
    v->open = NULL;
    if (vkEndCommandBuffer(b->pre) != VK_SUCCESS || vkEndCommandBuffer(b->main) != VK_SUCCESS) {
        tomoe_log(LOG_ERROR, "tomoe: vulkan cannot end a command buffer"); batch_recycle(v, b); return -1;
    }
    VkCommandBufferSubmitInfo bufs[2] = {
        VKS(COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = b->pre ),
        VKS(COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = b->main ),
    };
    bool signal = export && b->signal && v->sync_fd;
    VkSemaphoreSubmitInfo sig = VKS(SEMAPHORE_SUBMIT_INFO, .semaphore = b->signal, .stageMask = ST_ALL );
    VkSubmitInfo2 info = VKS(SUBMIT_INFO_2, .waitSemaphoreInfoCount = b->wait_count, .pWaitSemaphoreInfos = b->wait_infos,
        .commandBufferInfoCount = 2, .pCommandBufferInfos = bufs,
        .signalSemaphoreInfoCount = signal ? 1 : 0, .pSignalSemaphoreInfos = &sig );
    VkResult res = v->lost ? VK_ERROR_DEVICE_LOST : vkQueueSubmit2(v->queue, 1, &info, b->fence);
    if (res == VK_SUCCESS && v->lose_at && ++v->submits >= v->lose_at) { vkQueueWaitIdle(v->queue); res = VK_ERROR_DEVICE_LOST; }
    if (res == VK_ERROR_DEVICE_LOST) { device_lost(v, "a queue submit"); batch_recycle(v, b); return -1; }
    if (res != VK_SUCCESS) { tomoe_log(LOG_ERROR, "tomoe: vulkan submit failed (%d)", (int)res); vkDeviceWaitIdle(v->dev); batch_recycle(v, b); return -1; }
    b->busy = true;
    if (!signal) return -1;
    int fd = -1;
    VkSemaphoreGetFdInfoKHR get = VKS(SEMAPHORE_GET_FD_INFO_KHR, .semaphore = b->signal, .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT );
    if (v->semaphore_fd(v->dev, &get, &fd) != VK_SUCCESS) {
        tomoe_log(LOG_ERROR, "tomoe: vulkan cannot export a render fence");
        vkWaitForFences(v->dev, 1, &b->fence, VK_TRUE, UINT64_MAX); vkDestroySemaphore(v->dev, b->signal, NULL);
        b->signal = sync_fd_semaphore_new(v); return -1;
    }
    struct vk_image **acq = batch_acquired(b);
    for (size_t i = 0; fd >= 0 && i < b->acquired_len; i++) {
        if (!acq[i] || acq[i]->fd < 0) continue;
        struct dma_buf_import_sync_file imp = {
            .flags = acq[i]->written == b->serial ? DMA_BUF_SYNC_WRITE : DMA_BUF_SYNC_READ, .fd = fd };
        ioctl(acq[i]->fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &imp);
    }
    return fd;
}
static void finish(struct vk *v) { submit(v, false); retire(v, true); }
enum { IDLE_SUBMIT_BYTES = 64 << 20 };
static void idle_submit(struct vk *v) { if (v->open && v->open->staged > IDLE_SUBMIT_BYTES) submit(v, false); }
static VkDescriptorSet pool_alloc_image_set(struct vk *v, VkDescriptorPool **pools, VkDescriptorPool *inline_pools, size_t *pool_count, VkDescriptorSetLayout layout,
        VkDescriptorType type, uint32_t max_sets, uint32_t desc_mult, VkImageView view,
        VkDescriptorPool *from) {
    VkDescriptorSet set = VK_NULL_HANDLE;
    for (size_t i = *pool_count; i > 0; i--) if (desc_alloc(v, (*pools)[i - 1], layout, &set)) { *from = (*pools)[i - 1]; break; }
    if (!set) {
        if (inline_pools && !*pools) *pools = inline_pools;
        if (!inline_pools || *pool_count >= POOLS_INLINE) {
            VkDescriptorPool *grown = (*pools && *pools != inline_pools) ? realloc(*pools, (*pool_count + 1) * sizeof(*grown)) :
                malloc((*pool_count + 1) * sizeof(*grown));
            if (!grown) return VK_NULL_HANDLE;
            if (inline_pools && *pools == inline_pools) memcpy(grown, inline_pools, *pool_count * sizeof(*grown));
            *pools = grown;
        }
        VkDescriptorPoolSize sz = { type, max_sets * desc_mult };
        VkDescriptorPoolCreateInfo ci = VKS(DESCRIPTOR_POOL_CREATE_INFO, .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, .maxSets = max_sets,
            .poolSizeCount = 1, .pPoolSizes = &sz );
        VkDescriptorPool pool;
        if (vkCreateDescriptorPool(v->dev, &ci, NULL, &pool) != VK_SUCCESS) return VK_NULL_HANDLE;
        (*pools)[(*pool_count)++] = pool;
        if (!desc_alloc(v, pool, layout, &set)) return VK_NULL_HANDLE;
        *from = pool;
    }
    VkDescriptorImageInfo img = { .imageView = view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet w = VKS(WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 1, .descriptorType = type, .pImageInfo = &img );
    vkUpdateDescriptorSets(v->dev, 1, &w, 0, NULL); return set;
}
static bool image_view(struct vk *v, struct vk_image *image, bool opaque) {
    if (image->yuv >= 0) {
        struct yuv_path *y = &v->yuv[image->yuv];
        VkSamplerYcbcrConversionInfo conv = VKS(SAMPLER_YCBCR_CONVERSION_INFO, .conversion = y->conversion );
        VkImageViewCreateInfo ci = VKS(IMAGE_VIEW_CREATE_INFO, .pNext = &conv, .image = image->image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = image->format,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } );
        if (vkCreateImageView(v->dev, &ci, NULL, &image->view) != VK_SUCCESS) return false;
        image->sample = image->view;
        image->set = pool_alloc_image_set(v, &y->pools, NULL, &y->pool_count, y->set_layout,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, YUV_POOL_SETS, 3, image->view, &image->pool);
        return image->set != VK_NULL_HANDLE;
    }
    VkImageViewCreateInfo ci = VKS(IMAGE_VIEW_CREATE_INFO, .image = image->image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = image->format,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } );
    if (vkCreateImageView(v->dev, &ci, NULL, &image->view) != VK_SUCCESS) return false;
    image->sample = image->view;
    if (opaque) {
        ci.components.a = VK_COMPONENT_SWIZZLE_ONE;
        if (vkCreateImageView(v->dev, &ci, NULL, &image->sample) != VK_SUCCESS) { image->sample = image->view; return false; }
    }
    if ((image->usage & VK_IMAGE_USAGE_STORAGE_BIT) && v->storage_layout) {
        image->storage_set = pool_alloc_image_set(v, &v->storage_pools, v->storage_pools_inline,
            &v->storage_pool_count, v->storage_layout, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            POOL_SETS, 1, image->view, &image->storage_pool);
        if (!image->storage_set) return false;
    }
    if (!(image->usage & VK_IMAGE_USAGE_SAMPLED_BIT)) return true;
    image->set = pool_alloc_image_set(v, &v->pools, v->pools_inline, &v->pool_count, v->image_layout,
        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, POOL_SETS, 1, image->sample, &image->pool);
    return image->set != VK_NULL_HANDLE;
}
static void image_free(struct vk_image *image) {
    struct vk *v = image->v;
    if (image->fd >= 0) close(image->fd);
    if (v->bound == image) rendering_end(v);
    bury(v, (struct grave){ .image = image->image, .memory = image->memory, .view = image->view, .sample = image->sample, .set = image->set, .pool = image->pool,
        .storage_set = image->storage_set, .storage_pool = image->storage_pool });
    if (v->target == image) v->target = NULL;
    if (v->open) {
        struct vk_image **acq = batch_acquired(v->open);
        for (size_t i = 0; i < v->open->acquired_len; i++) if (acq[i] == image) acq[i] = NULL;
    }
    image_release_obj(v, image);
}
static VkResult make_image_2d(struct vk *v, VkFormat fmt, int w, int h, VkImageTiling tiling, VkImageUsageFlags usage, const void *pnext, VkImage *out) {
    VkImageCreateInfo ci = VKS(IMAGE_CREATE_INFO, .pNext = pnext, .imageType = VK_IMAGE_TYPE_2D, .format = fmt, .extent = { (uint32_t)w, (uint32_t)h, 1 },
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = tiling, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE );
    return vkCreateImage(v->dev, &ci, NULL, out);
}
static bool alloc_dev_mem(struct vk *v, uint32_t bits, VkDeviceSize size, const void *pnext, VkDeviceMemory *out) {
    int type = memory_type(v, bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (type < 0) type = memory_type(v, bits, 0, 0);
    VkMemoryAllocateInfo ai = VKS(MEMORY_ALLOCATE_INFO, .pNext = pnext, .allocationSize = size, .memoryTypeIndex = (uint32_t)type );
    return type >= 0 && vkAllocateMemory(v->dev, &ai, NULL, out) == VK_SUCCESS;
}
static struct vk_image *image_new(struct vk *v, VkFormat format, int width, int height, VkImageUsageFlags usage, bool opaque) {
    if (width < 1 || height < 1 || (uint32_t)width > v->max_extent || (uint32_t)height > v->max_extent) {
        tomoe_log(LOG_ERROR, "tomoe: vulkan refuses a %dx%d image", width, height); return NULL;
    }
    struct batch *b = batch(v);
    struct vk_image *image = b ? image_alloc_obj(v) : NULL;
    if (!image) return NULL;
    image->v = v; image->format = format; image->usage = usage;
    image->width = width; image->height = height; image->fd = -1; image->yuv = -1; wl_list_init(&image->link);
    if (make_image_2d(v, format, width, height, VK_IMAGE_TILING_OPTIMAL, usage, NULL, &image->image) != VK_SUCCESS) { image_release_obj(v, image); return NULL; }
    VkMemoryRequirements req; vkGetImageMemoryRequirements(v->dev, image->image, &req);
    if (!alloc_dev_mem(v, req.memoryTypeBits, req.size, NULL, &image->memory) ||
            vkBindImageMemory(v->dev, image->image, image->memory, 0) != VK_SUCCESS || !image_view(v, image, opaque)) {
        tomoe_log(LOG_ERROR, "tomoe: vulkan cannot create a %dx%d image", width, height); image_free(image); return NULL;
    }
    v->images_made++;
    VkPipelineStageFlags2 dst_stage = ST_FRAG | ST_COLOR | ST_COPY | ST_BLIT | ST_CLEAR | ((usage & VK_IMAGE_USAGE_STORAGE_BIT) ? ST_COMP : 0);
    VkAccessFlags2 dst_access = AC_SR | AC_CR | AC_CW | AC_TR | AC_TW | ((usage & VK_IMAGE_USAGE_STORAGE_BIT) ? AC_SW : 0);
    if (usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) {
        image_sync(b->pre, image->image, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, ST_CLEAR, AC_TW,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
        VkClearColorValue zero = {{ 0, 0, 0, opaque ? 1.0f : 0.0f }};
        VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(b->pre, image->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
        image_sync(b->pre, image->image, ST_CLEAR, AC_TW,
            dst_stage, dst_access, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
    } else {
        image_sync(b->pre, image->image, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
            dst_stage, dst_access, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
    }
    image->alpha_one = opaque; return image;
}
static void import_destroy(struct vk_image *image) { addon_finish(&image->addon); wl_list_remove(&image->link); image_free(image); }
static void import_addon_destroy(struct addon *addon) { struct vk_image *image = wl_container_of(addon, image, addon); import_destroy(image); }
static bool same_file(int a, int b) {
    struct stat sa, sb;
    return a == b || (fstat(a, &sa) == 0 && fstat(b, &sb) == 0 && sa.st_ino == sb.st_ino && sa.st_dev == sb.st_dev);
}
static VkImageUsageFlags import_usage(struct vk *v, uint32_t format, uint64_t modifier) {
    return format_set_has(&v->base.render_formats, format, modifier) ?
        (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) :
        (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
}
static struct vk_image *import(struct vk *v, struct buffer *buffer) {
    struct addon *addon = addon_find(&buffer->addons, &v->base, import_addon_destroy);
    if (addon) { struct vk_image *image = wl_container_of(addon, image, addon); return image; }
    struct dmabuf_attributes d;
    if (!buffer_get_dmabuf(buffer, &d)) return NULL;
    const struct pixel *p = pixel_for(d.format); int yuv = yuv_for(d.format);
    if (yuv >= 0 && !v->yuv[yuv].conversion) yuv = -1;
    if ((!p && yuv < 0) || d.modifier == DRM_FORMAT_MOD_INVALID || d.n_planes < 1 || d.n_planes > DMABUF_MAX_PLANES) {
        tomoe_log(LOG_ERROR, "tomoe: vulkan cannot import format 0x%08x modifier 0x%016llx", d.format, (unsigned long long)d.modifier); return NULL;
    }
    if (d.width < 1 || d.height < 1 || (uint32_t)d.width > v->max_extent || (uint32_t)d.height > v->max_extent) {
        tomoe_log(LOG_ERROR, "tomoe: vulkan refuses a %dx%d dmabuf", d.width, d.height); return NULL;
    }
    for (int i = 1; i < d.n_planes; i++) if (!same_file(d.fd[0], d.fd[i])) { tomoe_log(LOG_ERROR, "tomoe: vulkan cannot import a disjoint dmabuf"); return NULL; }
    struct vk_image *image = image_alloc_obj(v);
    if (!image) return NULL;
    image->v = v; image->format = yuv >= 0 ? yuv_formats[yuv].vk : p->vk; image->yuv = yuv;
    image->drm_format = d.format; image->width = d.width; image->height = d.height; image->foreign = true; image->fd = -1;
    image->usage = yuv >= 0 ? VK_IMAGE_USAGE_SAMPLED_BIT : import_usage(v, d.format, d.modifier);
    image->target = image->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT; image->owned = render_owns(buffer);
    VkSubresourceLayout layouts[DMABUF_MAX_PLANES] = {0};
    for (int i = 0; i < d.n_planes; i++) { layouts[i].offset = d.offset[i]; layouts[i].rowPitch = d.stride[i]; }
    VkImageDrmFormatModifierExplicitCreateInfoEXT mod = VKS(IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
        .drmFormatModifier = d.modifier, .drmFormatModifierPlaneCount = (uint32_t)d.n_planes, .pPlaneLayouts = layouts );
    VkExternalMemoryImageCreateInfo ext = VKS(EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .pNext = &mod, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT );
    VkResult res = make_image_2d(v, image->format, d.width, d.height, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, image->usage, &ext, &image->image);
    if (res != VK_SUCCESS) {
        tomoe_log(LOG_ERROR, "tomoe: vulkan dmabuf image failed (%d): %dx%d format 0x%08x modifier 0x%016llx",
            (int)res, d.width, d.height, d.format, (unsigned long long)d.modifier);
        image_release_obj(v, image); return NULL;
    }
    VkMemoryFdPropertiesKHR fp = VKS0(MEMORY_FD_PROPERTIES_KHR); VkMemoryRequirements req;
    vkGetImageMemoryRequirements(v->dev, image->image, &req);
    uint32_t bits = v->memory_fd_properties(v->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, d.fd[0], &fp) == VK_SUCCESS ?
        (req.memoryTypeBits & fp.memoryTypeBits) : 0;
    int fd = bits ? fcntl(d.fd[0], F_DUPFD_CLOEXEC, 0) : -1;
    VkMemoryDedicatedAllocateInfo ded = VKS(MEMORY_DEDICATED_ALLOCATE_INFO, .image = image->image );
    VkImportMemoryFdInfoKHR imp = VKS(IMPORT_MEMORY_FD_INFO_KHR, .pNext = &ded, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, .fd = fd );
    if (fd < 0 || !alloc_dev_mem(v, bits, req.size, &imp, &image->memory)) {
        if (fd >= 0) close(fd);
        tomoe_log(LOG_ERROR, "tomoe: vulkan dmabuf memory import failed: %dx%d format 0x%08x", d.width, d.height, d.format);
        vkDestroyImage(v->dev, image->image, NULL); image_release_obj(v, image); return NULL;
    }
    if (vkBindImageMemory(v->dev, image->image, image->memory, 0) != VK_SUCCESS || !image_view(v, image, false)) {
        tomoe_log(LOG_ERROR, "tomoe: vulkan cannot bind a dmabuf image");
        bury_now(v, &(struct grave){ .image = image->image, .memory = image->memory,
            .view = image->view, .sample = image->sample, .set = image->set, .pool = image->pool });
        image_release_obj(v, image); return NULL;
    }
    v->imports_made++; image->fd = fcntl(d.fd[0], F_DUPFD_CLOEXEC, 0);
    addon_init(&image->addon, &buffer->addons, &v->base, import_addon_destroy);
    wl_list_insert(&v->images, &image->link); return image;
}
static struct vk_texture *texture_of(struct texture *base) { struct vk_texture *t = wl_container_of(base, t, base); return t; }
static void copy_barrier(struct vk *v, VkCommandBuffer cb) { memory_barrier(v, cb, ST_COPY, AC_TW, ST_FRAG | ST_COPY | ST_BLIT | ST_CLEAR, AC_SR | AC_TR | AC_TW); }
static bool upload_rects(struct vk_texture *t, const void *data, size_t stride, const struct rect *rects, int count) {
    struct vk *v = t->v;
    bool force_a = t->image->alpha_one, copied = false;
    for (int i = 0; i < count; i++) {
        int x, y, x2, y2;
        if (!clamp_rect(rects[i], (int)t->base.width, (int)t->base.height, &x, &y, &x2, &y2)) continue;
        size_t w = (size_t)(x2 - x), row = w * 4, rows = (size_t)(y2 - y);
        size_t max_rows = (!v->target && row * rows > (2u << 20)) ? (1u << 20) / row : rows;
        if (max_rows < 1) max_rows = 1;
        for (size_t off = 0; off < rows; off += max_rows) {
            size_t cr = rows - off < max_rows ? rows - off : max_rows;
            struct batch *b = batch(v);
            if (!b) return false;
            rendering_end(v); VkBuffer buffer; VkDeviceSize offset; unsigned char *dst = stage_alloc(v, row * cr, &buffer, &offset);
            if (!dst) return false;
            const unsigned char *src = (const unsigned char *)data + (size_t)(y + (int)off) * stride + (size_t)x * 4;
            if (stride == row) {
                if (force_a) copy_xrgb_row(dst, src, w * cr);
                else memcpy(dst, src, row * cr);
            } else for (size_t j = 0; j < cr; j++) {
                if (force_a) copy_xrgb_row(dst + j * row, src + j * stride, w);
                else memcpy(dst + j * row, src + j * stride, row);
            }
            VkBufferImageCopy copy = { .bufferOffset = offset, .bufferRowLength = (uint32_t)w, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .imageOffset = { x, y + (int)off, 0 }, .imageExtent = { (uint32_t)w, (uint32_t)cr, 1 } };
            vkCmdCopyBufferToImage(b->main, buffer, t->image->image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
            v->base.uploads++; v->base.upload_bytes += row * cr; copied = true;
            if (cr < rows && off + cr < rows) { copy_barrier(v, b->main); submit(v, false); retire(v, true); copied = false; }
        }
    }
    if (copied && v->open) copy_barrier(v, v->open->main);
    return true;
}
static void staging_poll(struct vk *v, bool wait) {
    if (!v->staging.fences) return;
    if (wait && v->open && v->staging.serial[0] >= v->open->serial) submit(v, false);
    retire(v, false);
    while (v->staging.fences > 0) {
        if (v->staging.serial[0] > v->done) {
            if (!wait) break;
            retire(v, true);
            if (v->staging.serial[0] > v->done) break;
        }
        wait = false;
        staging_pop_fence(v);
    }
}
static void staging_free(struct vk *v) {
    staging_poll(v, true);
    if (v->staging.fences || v->staging.unfenced) {
        submit(v, false); vkDeviceWaitIdle(v->dev); retire(v, true); v->staging.fences = 0; v->staging.unfenced = false;
        if (v->base.upload) v->base.upload->gpu_done = v->base.upload->alloc;
    }
    if (!v->staging.chunk) return;
    chunk_free(v, v->staging.chunk); v->staging.chunk = NULL;
    if (v->base.upload) upload_set_staging(v->base.upload, NULL, 0);
}
static void staging_retire(struct vk *v) {
    if (!v->staging.chunk) return;
    staging_poll(v, false);
    struct chunk *old = v->staging.chunk;
    if (!old) return;
    bool busy = v->staging.fences > 0 || v->staging.unfenced;
    v->staging.chunk = NULL; v->staging.fences = 0; v->staging.unfenced = false;
    if (v->base.upload) upload_set_staging(v->base.upload, NULL, 0);
    if (busy) bury(v, (struct grave){ .chunk = old }); else chunk_free(v, old);
}
static bool staging_alloc(struct vk *v, uint64_t size) {
    v->staging.chunk = chunk_new(v, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 0);
    if (!v->staging.chunk) { tomoe_log(LOG_ERROR, "tomoe: cannot map a %llu MiB upload staging buffer", (unsigned long long)(size >> 20)); return false; }
    upload_set_staging(v->base.upload, v->staging.chunk->map, size); return true;
}
static void staging_resize(struct vk *v) {
    struct upload *u = v->base.upload;
    uint64_t want = (u && v->staging.chunk && upload_idle(u)) ? upload_wanted(u) : 0;
    if (!want) return;
    staging_retire(v); u->stats.resizes++; staging_alloc(v, want);
}
static struct upload *staging(struct vk *v) {
    struct render *r = &v->base;
    if (!r->upload) return NULL;
    if (!v->staging.chunk && !v->staging.failed && !staging_alloc(v, upload_wanted(r->upload)))
        v->staging.failed = true;
    else staging_resize(v);
    return v->staging.chunk ? r->upload : NULL;
}
static bool latch_jobs(struct vk *v, bool ready);
static void reclaim(void *data) {
    struct vk *v = data;
    if (v->base.upload && upload_pending(v->base.upload)) latch_jobs(v, true);
    if (v->staging.fences) {
        if (v->open && !v->target && v->staging.serial[0] >= v->open->serial) submit(v, false);
        staging_poll(v, false);
    }
}
static bool latch_jobs(struct vk *v, bool ready) {
    struct render *r = &v->base;
    struct upload *u = r->upload;
    if (!u || (!upload_pending(u) && (ready || (!v->staging.unfenced && !u->frame_bytes && !u->calm)))) return false;
    uint64_t start = timing_enabled ? timing_now() : 0, seq = ++v->latches; staging_poll(v, false); bool used = false;
    for (struct upload_job *job; (job = upload_latch_next(u, ready));) {
        struct vk_texture *t = wl_container_of(job->texture, t, base);
        struct batch *b = v->staging.chunk ? batch(v) : NULL;
        if (!b || !v->staging.chunk) continue;
        rendering_end(v); VkDeviceSize at = (VkDeviceSize)(job->src - u->base);
        VkBufferImageCopy copies[UPLOAD_RECTS]; uint32_t n = 0; size_t total_px = 0;
        for (int i = 0; i < job->count && i < UPLOAD_RECTS; i++) {
            int w = job->rects[i].x2 - job->rects[i].x1, h = job->rects[i].y2 - job->rects[i].y1;
            if (w > 0 && h > 0) {
                copies[n++] = (VkBufferImageCopy){ .bufferOffset = at, .bufferRowLength = (uint32_t)w, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                    .imageOffset = { job->rects[i].x1, job->rects[i].y1, 0 },
                    .imageExtent = { (uint32_t)w, (uint32_t)h, 1 } };
                total_px += (size_t)w * (size_t)h;
            }
            at += (VkDeviceSize)w * (VkDeviceSize)h * 4;
        }
        if (!n) continue;
        if (t->image->alpha_one) copy_xrgb_row(job->src, job->src, total_px);
        if (t->image->copied == seq) memory_barrier(v, b->main, ST_COPY, AC_TW, ST_COPY, AC_TW);
        t->image->copied = seq;
        vkCmdCopyBufferToImage(b->main, v->staging.chunk->buffer, t->image->image, VK_IMAGE_LAYOUT_GENERAL, n, copies);
        r->gl_calls++; used = true;
    }
    if (used && v->open) copy_barrier(v, v->open->main);
    bool fenced = false;
    if (ready && used && !v->target && v->open) {
        uint64_t limit = upload_pending(u) ? u->jobs[u->latch % UPLOAD_JOBS].start : u->alloc;
        bool merged = v->staging.fences == UPLOAD_FENCES; int at = merged ? UPLOAD_FENCES - 1 : v->staging.fences++;
        if (at > 0 && v->staging.limit[at - 1] > limit) limit = v->staging.limit[at - 1];
        if (merged && v->staging.limit[at] > limit) limit = v->staging.limit[at];
        v->staging.serial[at] = v->open->serial; v->staging.limit[at] = limit; used = false; fenced = true;
    }
    if (ready) {
        v->staging.unfenced |= used; upload_latch_end(u, false);
        if (timing_enabled) timing_add(TIMING_UPLOAD_LATCH, timing_now() - start);
        return fenced;
    }
    used |= v->staging.unfenced; v->staging.unfenced = false;
    if (used) {
        if (v->staging.fences == UPLOAD_FENCES) staging_poll(v, false);
        struct batch *b = batch(v);
        uint64_t serial = b ? b->serial : v->serial;
        int at = v->staging.fences == UPLOAD_FENCES ? UPLOAD_FENCES - 1 : v->staging.fences++;
        v->staging.serial[at] = serial; v->staging.limit[at] = u->alloc;
    } else if (v->staging.fences) {
        v->staging.limit[v->staging.fences - 1] = u->alloc;
    } else { u->gpu_done = u->alloc; }
    upload_latch_end(u, true);
    if (timing_enabled) timing_add(TIMING_UPLOAD_LATCH, timing_now() - start);
    return used;
}
static void latch(struct vk *v) { latch_jobs(v, false); }
void gfx_upload_latch(struct render *r) {
    struct vk *v = V(r);
    if (latch_jobs(v, true) && v->open && !v->target) submit(v, false);
    else idle_submit(v);
    if (staging_trim_idle(v)) heap_trim(); else staging_resize(v);
}
static bool stage(struct vk_texture *t, struct buffer *buffer, const struct region *damage) {
    struct vk *v = t->v;
    struct upload *u = staging(v);
    int count = 0; region_rectangles(damage, &count);
    if (!u || count <= 0) return false;
    size_t offset, stride; uint32_t format;
    struct wl_shm_view *view = buffer_shm_view(buffer, &offset, &format, &stride);
    if (view) {
        bool ok = format == t->format && stride % 4 == 0 && buffer->width == (int)t->base.width && buffer->height == (int)t->base.height;
        if (ok && upload_full(u)) latch(v);
        if (ok && upload_stage(u, &t->base, buffer, view, offset, stride, damage, reclaim, v)) return true;
        wl_shm_view_unref(view);
    }
    u->stats.sync++; latch(v); return false;
}
struct texture *texture_new(struct render *r, uint32_t format, uint32_t width, uint32_t height) {
    struct vk *v = V(r);
    const struct pixel *p = pixel_for(format);
    if (!p || !shm_format(format) || !width || !height) { tomoe_log(LOG_ERROR, "tomoe: unsupported pixel buffer format 0x%08x", format); return NULL; }
    struct vk_texture *t = tex_alloc_obj(v);
    if (!t) return NULL;
    t->image = image_new(v, p->vk, (int)width, (int)height, VK_IMAGE_USAGE_SAMPLED_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, format_xrgb8(format));
    if (!t->image) { tex_release_obj(v, t); return NULL; }
    t->base = (struct texture){ width, height, ++serials };
    t->v = v; t->format = format; t->alpha = p->alpha; t->bytes = (uint64_t)width * height * 4;
    r->textures++; r->texture_bytes += t->bytes; return &t->base;
}
bool texture_clear(struct texture *base) {
    struct vk_texture *t = texture_of(base);
    if (!t || t->buffer) return false;
    struct vk *v = t->v;
    struct batch *b = batch(v);
    if (!b) return false;
    rendering_end(v);
    VkClearColorValue zero = {{ 0, 0, 0, t->image->alpha_one ? 1.0f : 0.0f }};
    VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(b->main, t->image->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
    full_barrier(v, b->main); base->serial = ++serials; idle_submit(v); return true;
}
bool texture_upload(struct texture *base, const void *data, uint32_t format, uint32_t stride, const struct rect *rects, int count) {
    if (!base || !data || count <= 0 || stride % 4 != 0) return false;
    struct vk_texture *t = texture_of(base);
    if (t->buffer || format != t->format) return false;
    bool ok = upload_rects(t, data, stride, rects, count);
    if (ok) base->serial = ++serials;
    idle_submit(t->v); return ok;
}
struct texture *texture_from_pixels(struct render *r, uint32_t format, uint32_t stride, uint32_t width, uint32_t height, const void *data) {
    struct texture *tex = texture_new(r, format, width, height);
    if (!tex) return NULL;
    struct rect full = { 0, 0, (int32_t)width, (int32_t)height };
    if (!texture_upload(tex, data, format, stride, &full, 1)) { texture_destroy(tex); return NULL; }
    return tex;
}
struct texture *texture_from_buffer(struct render *r, struct buffer *buffer) {
    struct vk *v = V(r);
    struct dmabuf_attributes dmabuf;
    if (!buffer_get_dmabuf(buffer, &dmabuf)) {
        void *data; uint32_t format; size_t stride, offset;
        struct wl_shm_view *view = r->upload ? buffer_shm_view(buffer, &offset, &format, &stride) : NULL;
        if (view) {
            wl_shm_view_unref(view);
            struct texture *tex = texture_new(r, format, (uint32_t)buffer->width, (uint32_t)buffer->height);
            if (!tex) return NULL;
            struct region full;
            region_init_rect(&full, 0, 0, (uint32_t)buffer->width, (uint32_t)buffer->height);
            bool staged = stage(texture_of(tex), buffer, &full); region_fini(&full);
            if (staged) return tex;
            texture_destroy(tex);
        }
        if (!buffer_begin_access(buffer, BUFFER_READ, &data, &format, &stride)) return NULL;
        struct texture *tex = texture_from_pixels(r, format, (uint32_t)stride, (uint32_t)buffer->width, (uint32_t)buffer->height, data);
        buffer_end_access(buffer); return tex;
    }
    struct vk_image *image = import(v, buffer);
    if (!image || !(image->usage & VK_IMAGE_USAGE_SAMPLED_BIT)) return NULL;
    struct vk_texture *t = tex_alloc_obj(v);
    if (!t) return NULL;
    t->base = (struct texture){ buffer->width, buffer->height, ++serials };
    t->v = v; t->image = image; t->format = dmabuf.format;
    t->alpha = format_alpha(dmabuf.format); t->external = image->yuv >= 0; t->buffer = buffer_lock(buffer);
    idle_submit(v); return &t->base;
}
bool texture_update(struct texture *base, struct buffer *buffer, const struct region *damage) {
    struct vk_texture *t = texture_of(base);
    if (t->buffer) return false;
    if (stage(t, buffer, damage)) { base->serial = ++serials; return true; }
    void *data; uint32_t format; size_t stride;
    if (!buffer_begin_access(buffer, BUFFER_READ, &data, &format, &stride)) return false;
    bool ok = format == t->format && stride % 4 == 0 && buffer->width == (int)base->width && buffer->height == (int)base->height;
    if (ok) {
        int count = 0; const struct rect *rects = region_rectangles(damage, &count); ok = upload_rects(t, data, stride, rects, count);
        if (ok) base->serial = ++serials;
    }
    buffer_end_access(buffer); idle_submit(t->v); return ok;
}
bool texture_read_pixels(struct texture *base, const struct read_options *options) {
    struct vk_texture *t = texture_of(base);
    struct vk *v = t->v;
    latch(v); bool want_bgra = options->format == DRM_FORMAT_ARGB8888 || options->format == DRM_FORMAT_XRGB8888;
    bool want_rgba = options->format == DRM_FORMAT_ABGR8888 || options->format == DRM_FORMAT_XBGR8888;
    struct vk_image *image = t->image;
    if ((!want_bgra && !want_rgba) || !image || !(image->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) return false;
    bool have_bgra = image->format == VK_FORMAT_B8G8R8A8_UNORM;
    if (!have_bgra && image->format != VK_FORMAT_R8G8B8A8_UNORM) return false;
    struct box src = box_empty(&options->src_box) ? (struct box){ 0, 0, base->width, base->height } : options->src_box;
    if (src.x < 0 || src.y < 0 || src.width <= 0 || src.height <= 0 || src.x + src.width > image->width || src.y + src.height > image->height) return false;
    struct chunk *rb = chunk_new(v, (VkDeviceSize)src.width * (VkDeviceSize)src.height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (!rb) return false;
    struct batch *b = batch(v);
    if (!b || !image_use(v, image)) { chunk_free(v, rb); return false; }
    rendering_end(v);
    VkBufferImageCopy copy = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { src.x, src.y, 0 }, .imageExtent = { (uint32_t)src.width, (uint32_t)src.height, 1 } };
    vkCmdCopyImageToBuffer(b->main, image->image, VK_IMAGE_LAYOUT_GENERAL, rb->buffer, 1, &copy);
    stage_barrier(b->main, ST_ALL, AC_MW, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
    struct vk_image *target = v->target;
    finish(v); v->target = target; VkMappedMemoryRange range = VKS(MAPPED_MEMORY_RANGE, .memory = rb->memory, .size = VK_WHOLE_SIZE );
    vkInvalidateMappedMemoryRanges(v->dev, 1, &range); bool swap = have_bgra != want_bgra; size_t row = (size_t)src.width * 4;
    for (int y = 0; y < src.height; y++) {
        const unsigned char *from = rb->map + (size_t)y * row;
        unsigned char *to = (unsigned char *)options->data + (size_t)y * options->stride;
        if (!swap) { memcpy(to, from, row); continue; }
        for (size_t x = 0; x < row; x += 4) { to[x] = from[x + 2]; to[x + 1] = from[x + 1]; to[x + 2] = from[x]; to[x + 3] = from[x + 3]; }
    }
    chunk_free(v, rb); return true;
}
void texture_destroy(struct texture *base) {
    if (!base) return;
    struct vk_texture *t = texture_of(base);
    struct vk *v = t->v;
    upload_cancel(v->base.upload, base);
    if (t->buffer) buffer_unlock(t->buffer);
    else { image_free(t->image); v->base.textures--; v->base.texture_bytes -= t->bytes; }
    tex_release_obj(v, t); idle_submit(v);
}
bool render_wait(struct render *r, struct timeline *timeline, uint64_t point) {
    struct vk *v = V(r);
    int fd = v->sync_fd ? timeline_export_sync_file(timeline, point) : -1; return fd >= 0 && wait_fd(v, fd);
}
static bool wait_fd(struct vk *v, int fd) {
    struct batch *b = batch(v);
    if (!b) { close(fd); return false; }
    VkSemaphoreSubmitInfo *waits = b->wait_infos;
    if (b->wait_count == b->wait_made) {
        size_t cap = b->wait_cap;
        if (b->wait_made == cap) {
            size_t next = cap > UINT32_MAX / 2 ? UINT32_MAX : cap * 2;
            if (next == cap || next > SIZE_MAX / sizeof(*waits)) { close(fd); return false; }
            bool spill = waits != b->waits_inline;
            VkSemaphoreSubmitInfo *grown = spill ? realloc(waits, next * sizeof(*grown)) : malloc(next * sizeof(*grown));
            if (!grown) { close(fd); return false; }
            if (!spill) memcpy(grown, waits, cap * sizeof(*grown));
            b->wait_infos = waits = grown; b->wait_cap = next;
        }
        VkSemaphoreCreateInfo ci = VKS0(SEMAPHORE_CREATE_INFO); VkSemaphore sem;
        if (vkCreateSemaphore(v->dev, &ci, NULL, &sem) != VK_SUCCESS) { close(fd); return false; }
        waits[b->wait_made++] = (VkSemaphoreSubmitInfo)VKS(SEMAPHORE_SUBMIT_INFO, .semaphore = sem, .stageMask = ST_ALL );
    }
    VkImportSemaphoreFdInfoKHR imp = VKS(IMPORT_SEMAPHORE_FD_INFO_KHR, .semaphore = waits[b->wait_count].semaphore, .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT, .fd = fd );
    if (v->import_semaphore(v->dev, &imp) != VK_SUCCESS) { close(fd); return false; }
    b->wait_count++; return true;
}
static VkPipeline pipeline_make(struct vk *v, VkFormat format, int blend, struct spv_blob vspv, struct spv_blob fspv, VkPipelineLayout layout, int vlayout) {
    VkShaderModule vert = shader_module(v, vspv.code, vspv.bytes);
    VkShaderModule frag = vert ? shader_module(v, fspv.code, fspv.bytes) : VK_NULL_HANDLE;
    if (!vert || !frag) { if (vert) vkDestroyShaderModule(v->dev, vert, NULL); return VK_NULL_HANDLE; }
    VkPipelineShaderStageCreateInfo stages[2] = {
        VKS(PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vert, .pName = "main" ),
        VKS(PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = frag, .pName = "main" ),
    };
    static const uint8_t vcnt[5] = { 0, 11, 4, 4, 3 };
    static const uint8_t voff[5][11] = { { 0 }, { 0, 16, 32, 48, 64, 80, 96, 112, 128, 144, 160 }, { 0, 16, 32, 48 }, { 0, 16, 64, 80 }, { 0, 16, 96 } };
    uint32_t nattr = vcnt[vlayout];
    VkVertexInputBindingDescription binding = { 0, vlayout == VLAYOUT_LOCAL ? sizeof(struct quad_local_in) : sizeof(struct scene_instance),
        VK_VERTEX_INPUT_RATE_INSTANCE };
    VkVertexInputAttributeDescription attrs[11];
    for (uint32_t i = 0; i < nattr; i++)
        attrs[i] = (VkVertexInputAttributeDescription){ i, 0, VK_FORMAT_R32G32B32A32_SFLOAT, voff[vlayout][i] };
    VkPipelineVertexInputStateCreateInfo input = VKS(PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = nattr ? 1 : 0, .pVertexBindingDescriptions = &binding,
        .vertexAttributeDescriptionCount = nattr, .pVertexAttributeDescriptions = attrs );
    VkPipelineInputAssemblyStateCreateInfo assembly = VKS(PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = nattr ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP );
    VkPipelineViewportStateCreateInfo vp = VKS(PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1 );
    VkPipelineRasterizationStateCreateInfo raster = VKS(PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1 );
    VkPipelineMultisampleStateCreateInfo ms = VKS(PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT );
    VkBlendFactor sf = blend == 2 ? VK_BLEND_FACTOR_ZERO : VK_BLEND_FACTOR_ONE;
    VkPipelineColorBlendAttachmentState att = { .blendEnable = blend ? VK_TRUE : VK_FALSE,
        .srcColorBlendFactor = sf, .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = sf, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT };
    VkPipelineColorBlendStateCreateInfo cb = VKS(PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &att );
    VkDynamicState states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dyn = VKS(PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = states );
    VkPipelineRenderingCreateInfo rend = VKS(PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &format );
    VkGraphicsPipelineCreateInfo info = VKS(GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rend,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &input, .pInputAssemblyState = &assembly,
        .pViewportState = &vp, .pRasterizationState = &raster, .pMultisampleState = &ms,
        .pColorBlendState = &cb, .pDynamicState = &dyn, .layout = layout );
    VkPipeline pipe = VK_NULL_HANDLE; VkResult res = vkCreateGraphicsPipelines(v->dev, v->pipeline_cache, 1, &info, NULL, &pipe);
    vkDestroyShaderModule(v->dev, frag, NULL); vkDestroyShaderModule(v->dev, vert, NULL);
    if (res != VK_SUCCESS) return VK_NULL_HANDLE;
    v->need_trim = true; return pipe;
}
static VkPipeline compute_pipeline_make(struct vk *v, struct spv_blob spv, VkPipelineLayout layout) {
    VkShaderModule mod = shader_module(v, spv.code, spv.bytes);
    if (!mod) return VK_NULL_HANDLE;
    VkComputePipelineCreateInfo info = VKS(COMPUTE_PIPELINE_CREATE_INFO, .stage = VKS(PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = mod, .pName = "main" ), .layout = layout );
    VkPipeline pipe = VK_NULL_HANDLE; VkResult res = vkCreateComputePipelines(v->dev, v->pipeline_cache, 1, &info, NULL, &pipe);
    vkDestroyShaderModule(v->dev, mod, NULL);
    if (res != VK_SUCCESS) return VK_NULL_HANDLE;
    v->need_trim = true; return pipe;
}
static struct target_pipelines *pipelines_for(struct vk *v, VkFormat format) {
    for (int i = 0; i < TARGET_FORMATS; i++) if (v->targets[i].format == format) return &v->targets[i];
    for (int i = 0; i < TARGET_FORMATS; i++) if (!v->targets[i].format) { v->targets[i].format = format; return &v->targets[i]; }
    tomoe_log(LOG_ERROR, "tomoe: vulkan has no scene pipeline for format %d", (int)format); return NULL;
}
static VkPipeline scene_pipeline(struct vk *v, struct target_pipelines *t, int pipe, int blend) {
    if (t->scene[pipe][blend]) return t->scene[pipe][blend];
    static const struct { struct spv_blob vs, fs; uint8_t vl; } spec[SCENE_PIPES] = {
        [PIPE_SOLID] = { SPV(quad_solid_vert), SPV(solid_frag), VLAYOUT_SOLID },
        [PIPE_TEX_PLAIN] = { SPV(quad_local_vert), SPV(tex_plain_frag), VLAYOUT_TEX },
        [PIPE_TEX_OPAQUE] = { SPV(quad_local_vert), SPV(tex_opaque_frag), VLAYOUT_TEX },
        [PIPE_SHADOW] = { SPV(scene_vert), SPV(shadow_frag), VLAYOUT_SCENE },
        [PIPE_SCENE] = { SPV(scene_vert), SPV(scene_frag), VLAYOUT_SCENE },
    };
    struct spv_blob fs = (pipe == PIPE_SCENE && !v->demote) ? SPV(scene_frag_kill) : spec[pipe].fs;
    t->scene[pipe][blend] = pipeline_make(v, t->format, blend, spec[pipe].vs, fs, v->layout, spec[pipe].vl);
    if (!t->scene[pipe][blend]) tomoe_log(LOG_ERROR, "tomoe: vulkan cannot build the scene pipeline");
    return t->scene[pipe][blend];
}
static VkPipeline lut_pipeline(struct vk *v, struct target_pipelines *t) {
    if (!t->lut && v->lut_layout) t->lut = pipeline_make(v, t->format, 1, SPV(scene_vert), SPV(lut_frag), v->lut_layout, VLAYOUT_SCENE);
    return t->lut;
}
static VkPipeline glass_pipeline(struct vk *v, struct target_pipelines *t) {
    if (!t->glass && v->glass_layout)
        t->glass = pipeline_make(v, t->format, 1, SPV(quad_local_vert), SPV(glass_frag), v->glass_layout, VLAYOUT_LOCAL);
    return t->glass;
}
static VkRect2D clamp_area(const struct vk_image *target, VkRect2D area) {
    int32_t x1 = area.offset.x < 0 ? 0 : area.offset.x, y1 = area.offset.y < 0 ? 0 : area.offset.y;
    int64_t x2 = (int64_t)area.offset.x + area.extent.width, y2 = (int64_t)area.offset.y + area.extent.height;
    x2 = x2 > target->width ? target->width : x2; y2 = y2 > target->height ? target->height : y2;
    return (x2 <= x1 || y2 <= y1) ? (VkRect2D){0} : (VkRect2D){ { x1, y1 }, { (uint32_t)(x2 - x1), (uint32_t)(y2 - y1) } };
}
static bool area_inside(VkRect2D a, VkRect2D b) {
    return a.offset.x >= b.offset.x && a.offset.y >= b.offset.y && (int64_t)a.offset.x + a.extent.width <= (int64_t)b.offset.x + b.extent.width &&
        (int64_t)a.offset.y + a.extent.height <= (int64_t)b.offset.y + b.extent.height;
}
static VkRect2D scene_area(const struct scene_item *items, size_t n, const struct vk_image *target) {
    VkRect2D full = { { 0, 0 }, { (uint32_t)target->width, (uint32_t)target->height } };
    int32_t x1 = target->width, y1 = target->height, x2 = 0, y2 = 0;
    for (size_t i = 0; i < n; i++) {
        const int32_t *sc = items[i].scissor;
        if (sc[2] <= sc[0]) return full;
        int ix1, iy1, ix2, iy2;
        if (!clamp_rect((struct rect){ sc[0], sc[1], sc[2], sc[3] }, target->width, target->height, &ix1, &iy1, &ix2, &iy2)) continue;
        x1 = ix1 < x1 ? ix1 : x1; y1 = iy1 < y1 ? iy1 : y1; x2 = ix2 > x2 ? ix2 : x2; y2 = iy2 > y2 ? iy2 : y2;
    }
    return (x2 <= x1 || y2 <= y1) ? (VkRect2D){0} : (VkRect2D){ { x1, y1 }, { (uint32_t)(x2 - x1), (uint32_t)(y2 - y1) } };
}
static bool rendering_begin_area(struct vk *v, struct vk_image *target, VkRect2D area, VkAttachmentLoadOp load_op, const float clear[4]) {
    if (!target) return false;
    area = clamp_area(target, area);
    if (!area.extent.width || !area.extent.height) return false;
    if (v->rendering && v->bound == target) {
        if (area_inside(area, v->render_area)) return true;
        load_op = VK_ATTACHMENT_LOAD_OP_LOAD; clear = NULL;
    }
    rendering_end(v);
    struct batch *b = batch(v);
    if (!b || !image_use_write(v, target)) return false;
    VkRenderingAttachmentInfo color = VKS(RENDERING_ATTACHMENT_INFO, .imageView = target->view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = load_op, .storeOp = VK_ATTACHMENT_STORE_OP_STORE );
    if (load_op == VK_ATTACHMENT_LOAD_OP_CLEAR && clear) memcpy(color.clearValue.color.float32, clear, 16);
    VkRenderingInfo info = VKS(RENDERING_INFO, .renderArea = area, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &color );
    vkCmdBeginRendering(b->main, &info); target->written = b->serial;
    if (load_op == VK_ATTACHMENT_LOAD_OP_CLEAR && clear && !area.offset.x && !area.offset.y &&
            area.extent.width == (uint32_t)target->width && area.extent.height == (uint32_t)target->height)
        target->alpha_one = clear[3] == 1.0f;
    VkViewport vp = { 0, 0, (float)target->width, (float)target->height, 0, 1 };
    vkCmdSetViewport(b->main, 0, 1, &vp);
    v->rendering = true; v->bound = target; v->render_area = area; v->base.gl_calls += 2; return true;
}
static bool rendering_begin_op(struct vk *v, struct vk_image *target, VkAttachmentLoadOp op, const float clear[4]) {
    return target && rendering_begin_area(v, target, (VkRect2D){ { 0, 0 }, { (uint32_t)target->width, (uint32_t)target->height } }, op, clear);
}
static bool rendering_begin(struct vk *v, struct vk_image *target) { return rendering_begin_op(v, target, VK_ATTACHMENT_LOAD_OP_LOAD, NULL); }
static struct vk_image *level_image(const struct gfx_level *level) { return level ? (struct vk_image *)(uintptr_t)level->token : NULL; }
static bool clip_copy(int *sx, int *sy, int *dx, int *dy, int *w, int *h, const struct vk_image *from, const struct vk_image *to);
static bool can_copy_image(const struct vk_image *from, const struct vk_image *to);
static VkImageCopy copy_region(int sx, int sy, int dx, int dy, int w, int h);
static void blit_barrier(struct vk *v, VkCommandBuffer cb);
static VkCommandBuffer transfer_begin(struct vk *v);
static void cmd_copy_img(VkCommandBuffer cb, struct vk_image *s, struct vk_image *d, uint32_t n, const VkImageCopy *r);
static bool near_int(float v, int *out) { int r = (int)(v >= 0.0f ? v + 0.5f : v - 0.5f); if (fabsf(v - (float)r) > 1e-4f) return false; *out = r; return true; }
static bool quad_is_1to1(const float pos[8], const float tex[8], int dst_w, int dst_h, int src_w, int src_h, int *sx, int *sy, int *dx, int *dy, int *w, int *h) {
    if (pos[0] != pos[4] || pos[2] != pos[6] || pos[1] != pos[3] || pos[5] != pos[7] || pos[2] <= pos[0] || pos[5] <= pos[1]) return false;
    if (tex[0] != tex[4] || tex[2] != tex[6] || tex[1] != tex[3] || tex[5] != tex[7] || tex[2] <= tex[0] || tex[5] <= tex[1]) return false;
    int dx0, dy0, dx1, dy1, sx0, sy0, sx1, sy1;
    if (!near_int((pos[0] + 1.0f) * 0.5f * (float)dst_w, &dx0) || !near_int((pos[1] + 1.0f) * 0.5f * (float)dst_h, &dy0) ||
            !near_int((pos[2] + 1.0f) * 0.5f * (float)dst_w, &dx1) || !near_int((pos[5] + 1.0f) * 0.5f * (float)dst_h, &dy1) ||
            !near_int(tex[0] * (float)src_w, &sx0) || !near_int(tex[1] * (float)src_h, &sy0) ||
            !near_int(tex[2] * (float)src_w, &sx1) || !near_int(tex[5] * (float)src_h, &sy1)) return false;
    int dw = dx1 - dx0, dh = dy1 - dy0;
    if (dw <= 0 || dh <= 0 || sx1 - sx0 != dw || sy1 - sy0 != dh) return false;
    if (sx) { *sx = sx0; *sy = sy0; *dx = dx0; *dy = dy0; *w = dw; *h = dh; }
    return true;
}
static bool item_copy_box(const struct scene_item *it, const struct vk_image *dst, int *sx, int *sy, int *dx, int *dy, int *w, int *h) {
    if (it->blend != 0 || !it->image) return false;
    if (it->pipe != PIPE_TEX_PLAIN && !(it->pipe == PIPE_TEX_OPAQUE && it->image->alpha_one)) return false;
    if (!can_copy_image(it->image, dst)) return false;
    int s_x, s_y, d_x, d_y, cw, ch;
    if (!quad_is_1to1(it->in.pos, it->in.tex, dst->width, dst->height, it->image->width, it->image->height, &s_x, &s_y, &d_x, &d_y, &cw, &ch)) return false;
    if (it->scissor[2] > it->scissor[0]) {
        int x0 = d_x > it->scissor[0] ? d_x : it->scissor[0], y0 = d_y > it->scissor[1] ? d_y : it->scissor[1];
        int x1 = d_x + cw < it->scissor[2] ? d_x + cw : it->scissor[2]; int y1 = d_y + ch < it->scissor[3] ? d_y + ch : it->scissor[3];
        if (x1 <= x0 || y1 <= y0) return false;
        s_x += x0 - d_x; s_y += y0 - d_y; d_x = x0; d_y = y0; cw = x1 - x0; ch = y1 - y0;
    }
    if (!clip_copy(&s_x, &s_y, &d_x, &d_y, &cw, &ch, it->image, dst)) return false;
    *sx = s_x; *sy = s_y; *dx = d_x; *dy = d_y; *w = cw; *h = ch; return true;
}
static bool item_writes_alpha_one(const struct scene_item *it) {
    return it->pipe == PIPE_TEX_OPAQUE || (it->pipe == PIPE_SOLID && it->in.color[3] == 1.0f) || (it->pipe == PIPE_TEX_PLAIN && it->image && it->image->alpha_one);
}
static void scene_emit(struct pass *pass, const struct scene_quad *quad, const struct rect *scissor, uint64_t pixels) {
    struct render *r = pass->r;
    struct vk *v = V(r);
    struct scene *s = &v->scene;
    if (s->count == s->cap && s->cap && s->owner == pass) { pass_flush(pass); s->owner = pass; }
    if (s->count == s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 64;
        struct scene_item *grown = realloc(s->items, cap * sizeof(*grown));
        if (!grown) return;
        s->items = grown; s->cap = cap;
    }
    struct scene_item *item = &s->items[s->count++];
    struct scene_instance *in = &item->in;
    memcpy(in->pos, quad->pos, sizeof(in->pos)); memcpy(in->local, quad->local, sizeof(in->local));
    memcpy(in->tex, quad->tex, sizeof(in->tex)); memcpy(in->color, quad->color, sizeof(in->color));
    memcpy(in->tint, quad->tint, sizeof(in->tint)); bool sdf = quad->kind != SCENE_RECT && quad->kind != SCENE_TEXTURE;
    in->params[0] = quad->alpha; in->params[1] = quad->opaque ? 1 : 0;
    in->params[2] = quad->radius; in->params[3] = quad->shader_clip ? 1 : 0;
    in->extra[0] = quad->width; in->extra[1] = quad->range; in->extra[2] = quad->power;
    in->extra[3] = sdf ? (float)(quad->kind - SCENE_BORDER) : (float)quad->kind;
    in->shape[0] = quad->size[0]; in->shape[1] = quad->size[1]; in->shape[2] = sdf ? 1 : 0; in->shape[3] = 0;
    if (scissor) { item->scissor[0] = scissor->x1; item->scissor[1] = scissor->y1; item->scissor[2] = scissor->x2; item->scissor[3] = scissor->y2; }
    else memset(item->scissor, 0, sizeof(item->scissor));
    item->image = quad->texture ? texture_of(quad->texture)->image : level_image(quad->level);
    item->filter = quad->filter == SCENE_FILTER_NEAREST ? 1 : 0; item->blend = quad->blend;
    if (quad->kind == SCENE_RECT && !quad->shader_clip) item->pipe = PIPE_SOLID;
    else if (quad->kind == SCENE_TEXTURE && !quad->shader_clip && quad->alpha == 1.0f && quad->tint[3] <= 0.0f) {
        item->pipe = (quad->opaque && !(item->image && item->image->alpha_one)) ? PIPE_TEX_OPAQUE : PIPE_TEX_PLAIN;
        if (!item->filter && item->image && v->target && quad_is_1to1(quad->pos, quad->tex, v->target->width, v->target->height,
                    item->image->width, item->image->height, NULL, NULL, NULL, NULL, NULL, NULL))
            item->filter = 1;
    } else if (quad->kind == SCENE_SHADOW && quad->blend != 0) item->pipe = PIPE_SHADOW;
    else item->pipe = PIPE_SCENE;
    r->fragments += pixels;
}
void pass_scene(struct pass *pass, const struct scene_quad *quad) {
    if (quad->kind == SCENE_TEXTURE && !quad->texture && !level_image(quad->level)) return;
    const struct region *clip = quad->clip ? quad->clip : pass->clip;
    if (!V(pass->r)->scene.count) V(pass->r)->scene.owner = pass;
    struct region both;
    if (quad->clip && pass->clip) { region_init(&both); region_intersect(&both, quad->clip, pass->clip); clip = &both; }
    struct rect bounds = position_bounds(pass, quad->pos, 4);
    if (!clip) {
        uint64_t px = bounds.x2 > bounds.x1 && bounds.y2 > bounds.y1 ? (uint64_t)(bounds.x2 - bounds.x1) * (uint64_t)(bounds.y2 - bounds.y1) : 0;
        scene_emit(pass, quad, NULL, px);
    } else {
        int count = 0; const struct rect *rects = region_rectangles((struct region *)clip, &count);
        for (int i = 0; i < count; i++) {
            int32_t l = bounds.x1 > rects[i].x1 ? bounds.x1 : rects[i].x1;
            int32_t t = bounds.y1 > rects[i].y1 ? bounds.y1 : rects[i].y1;
            int32_t r = bounds.x2 < rects[i].x2 ? bounds.x2 : rects[i].x2;
            int32_t b = bounds.y2 < rects[i].y2 ? bounds.y2 : rects[i].y2;
            if (r > l && b > t) scene_emit(pass, quad, &rects[i], (uint64_t)(r - l) * (uint64_t)(b - t));
        }
    }
    if (clip == &both) region_fini(&both);
}
struct scene_run { size_t first, count; struct vk_image *image; int filter, blend, pipe; int32_t scissor[4]; };
static void run_draw(struct vk *v, VkCommandBuffer cb, struct target_pipelines *pipes, const struct scene_run *run, int *pipe_bound, int *blend, VkDescriptorSet *set,
        int *filter, VkRect2D *last_scissor) {
    struct render *r = &v->base;
    if (*pipe_bound != run->pipe || *blend != run->blend) {
        VkPipeline p = scene_pipeline(v, pipes, run->pipe, run->blend);
        if (!p) return;
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p); *pipe_bound = run->pipe; *blend = run->blend; r->gl_calls++;
    }
    if (run->pipe != PIPE_SOLID && run->pipe != PIPE_SHADOW) {
        VkDescriptorSet want = run->image ? run->image->set : v->dummy->set;
        if (!want) return;
        if (*set != want) { vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, v->layout, 0, 1, &want, 0, NULL); *set = want; r->gl_calls++; }
        if (*filter != run->filter) { vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, v->layout, 1, 1, &v->sampler_sets[run->filter], 0, NULL); *filter = run->filter; r->gl_calls++; }
    }
    VkRect2D scissor = { { 0, 0 }, { (uint32_t)v->target->width, (uint32_t)v->target->height } };
    if (run->scissor[2] > run->scissor[0]) {
        int32_t x1 = run->scissor[0] < 0 ? 0 : run->scissor[0], y1 = run->scissor[1] < 0 ? 0 : run->scissor[1];
        int32_t x2 = run->scissor[2] > v->target->width ? v->target->width : run->scissor[2];
        int32_t y2 = run->scissor[3] > v->target->height ? v->target->height : run->scissor[3];
        if (x2 <= x1 || y2 <= y1) return;
        scissor = (VkRect2D){ { x1, y1 }, { (uint32_t)(x2 - x1), (uint32_t)(y2 - y1) } };
    }
    if (memcmp(last_scissor, &scissor, sizeof(scissor))) { vkCmdSetScissor(cb, 0, 1, &scissor); *last_scissor = scissor; r->gl_calls++; }
    vkCmdDraw(cb, 6, (uint32_t)run->count, 0, (uint32_t)run->first); r->gl_calls++; r->runs++; r->quads += run->count;
}
static bool item_covers_target(const struct scene_item *item, const struct vk_image *target) {
    if (item->blend != 0 || item->in.shape[2] >= 0.5f || item->in.params[3] >= 0.5f) return false;
    if (item->scissor[2] > item->scissor[0] && (item->scissor[0] > 0 || item->scissor[1] > 0 || item->scissor[2] < target->width || item->scissor[3] < target->height))
        return false;
    const float *p = item->in.pos;
    return p[0] <= -1.0f && p[1] <= -1.0f && p[2] >= 1.0f && p[3] <= -1.0f && p[4] <= -1.0f && p[5] >= 1.0f && p[6] >= 1.0f && p[7] >= 1.0f &&
        p[0] == p[4] && p[2] == p[6] && p[1] == p[3] && p[5] == p[7];
}
static size_t flush_copy_run(struct vk *v, const struct scene_item *items, size_t n, bool mid_scene) {
    struct vk_image *dst = v->target;
    int sx, sy, dx, dy, w, h;
    if (!n || !item_copy_box(&items[0], dst, &sx, &sy, &dx, &dy, &w, &h)) return 0;
    struct vk_image *src = items[0].image;
    size_t end = 0; uint64_t pixels = 0;
    while (end < n && items[end].image == src && item_copy_box(&items[end], dst, &sx, &sy, &dx, &dy, &w, &h)) { pixels += (uint64_t)w * (uint64_t)h; end++; }
    if (mid_scene && v->rendering && pixels < 16384) return 0;
    if (!image_use(v, src) || !image_use_write(v, dst)) return 0;
    bool was_rendering = v->rendering; VkCommandBuffer cb = transfer_begin(v);
    if (!cb) return 0;
    struct batch *b = v->open;
    if (was_rendering || !src->foreign || src->written == b->serial || dst->written == b->serial)
        stage_barrier(cb, ST_COLOR | ST_COPY | ST_BLIT, AC_CW | AC_TW, ST_COPY, AC_TR | AC_TW);
    VkImageCopy copies[32]; uint32_t queued = 0; bool covers = false;
    for (size_t i = 0; i < end; i++) {
        item_copy_box(&items[i], dst, &sx, &sy, &dx, &dy, &w, &h); copies[queued++] = copy_region(sx, sy, dx, dy, w, h);
        if (dx == 0 && dy == 0 && w == dst->width && h == dst->height) covers = true;
        if (queued == 32) { cmd_copy_img(cb, src, dst, queued, copies); queued = 0; v->base.gl_calls++; }
        v->base.quads++;
    }
    if (queued) { cmd_copy_img(cb, src, dst, queued, copies); v->base.gl_calls++; }
    dst->written = b->serial;
    if (covers) dst->alpha_one = src->alpha_one;
    else if (!src->alpha_one) dst->alpha_one = false;
    blit_barrier(v, cb); v->base.runs++; return end;
}
static void flush_draw_segment(struct vk *v, struct target_pipelines *pipes, const struct scene_item *items, size_t n) {
    struct render *r = &v->base;
    VkAttachmentLoadOp load_op = VK_ATTACHMENT_LOAD_OP_LOAD; const float *clear = NULL; size_t start = 0;
    if (!(v->rendering && v->bound == v->target) && item_covers_target(&items[0], v->target)) {
        if (items[0].in.extra[3] < 0.5f && items[0].in.params[0] == 1.0f && items[0].in.params[2] == 0.0f) {
            load_op = VK_ATTACHMENT_LOAD_OP_CLEAR; clear = items[0].in.color; start = 1;
        } else if (items[0].in.extra[3] < 0.5f || (items[0].image && items[0].image->set)) {
            load_op = VK_ATTACHMENT_LOAD_OP_DONT_CARE; v->target->alpha_one = item_writes_alpha_one(&items[0]);
        }
    }
    items += start; n -= start;
    if (!n) { rendering_begin_op(v, v->target, load_op, clear); return; }
    for (size_t i = 0; i < n; i++) {
        if (items[i].image && !image_use(v, items[i].image)) return;
        if (items[i].blend == 2 || (items[i].blend == 0 && !item_writes_alpha_one(&items[i]))) v->target->alpha_one = false;
    }
    VkBuffer buffer; VkDeviceSize offset;
    struct scene_instance *out = stage_alloc(v, n * sizeof(*out), &buffer, &offset);
    if (!out) return;
    for (size_t i = 0; i < n; i++) out[i] = items[i].in;
    r->uploads++; r->upload_bytes += n * sizeof(*out);
    VkRect2D area = load_op == VK_ATTACHMENT_LOAD_OP_LOAD ? scene_area(items, n, v->target) :
        (VkRect2D){ { 0, 0 }, { (uint32_t)v->target->width, (uint32_t)v->target->height } };
    if (!rendering_begin_area(v, v->target, area, load_op, clear)) return;
    VkCommandBuffer cb = v->open->main; vkCmdBindVertexBuffers(cb, 0, 1, &buffer, &offset); r->gl_calls++;
    int pipe_bound = -1, blend = -1, filter = -1; VkDescriptorSet set = VK_NULL_HANDLE;
    VkRect2D last_scissor = { { -1, -1 }, { 0, 0 } };
    struct scene_run run = {0};
    for (size_t i = 0; i < n; i++) {
        const struct scene_item *in = &items[i]; bool need_tex = in->pipe != PIPE_SOLID && in->pipe != PIPE_SHADOW;
        bool joins = run.count && run.pipe == in->pipe && run.blend == in->blend &&
            (!need_tex || !in->image || !run.image || (run.image == in->image && run.filter == in->filter)) &&
            !memcmp(run.scissor, in->scissor, sizeof(run.scissor));
        if (joins) {
            if (need_tex && !run.image && in->image) { run.image = in->image; run.filter = in->filter; }
            run.count++; continue;
        }
        if (run.count) run_draw(v, cb, pipes, &run, &pipe_bound, &blend, &set, &filter, &last_scissor);
        run = (struct scene_run){ .first = i, .count = 1, .image = need_tex ? in->image : NULL, .filter = in->filter, .blend = in->blend, .pipe = in->pipe };
        memcpy(run.scissor, in->scissor, sizeof(run.scissor));
    }
    if (run.count) run_draw(v, cb, pipes, &run, &pipe_bound, &blend, &set, &filter, &last_scissor);
}
void pass_flush(struct pass *pass) {
    struct vk *v = V(pass->r);
    struct scene *s = &v->scene;
    if (!s->count || s->owner != pass) return;
    s->owner = NULL; size_t count = s->count; s->count = 0;
    struct target_pipelines *pipes = v->target ? pipelines_for(v, v->target->format) : NULL;
    if (!pipes || !v->dummy) return;
    for (size_t pos = 0; pos < count;) {
        size_t copied = flush_copy_run(v, s->items + pos, count - pos, v->rendering);
        if (copied) { pos += copied; continue; }
        size_t seg_end = pos + 1;
        for (; seg_end < count; seg_end++) {
            int sx, sy, dx, dy, w, h;
            if (!item_copy_box(&s->items[seg_end], v->target, &sx, &sy, &dx, &dy, &w, &h)) continue;
            struct vk_image *src = s->items[seg_end].image; uint64_t px = 0;
            size_t k = seg_end;
            for (; k < count && s->items[k].image == src && item_copy_box(&s->items[k], v->target, &sx, &sy, &dx, &dy, &w, &h); k++)
                px += (uint64_t)w * (uint64_t)h;
            if (px >= 16384) break;
            seg_end = k - 1;
        }
        flush_draw_segment(v, pipes, s->items + pos, seg_end - pos); pos = seg_end;
    }
}
static bool quad_clip_area(struct pass *pass, const struct vk_image *target, const struct region *clip, const float pos[8], struct rect *qbox, VkRect2D *area,
        int *valid_rects, bool *covers_area) {
    struct rect b = position_bounds(pass, pos, 4);
    if (!clamp_rect(b, target->width, target->height, &b.x1, &b.y1, &b.x2, &b.y2)) return false;
    *qbox = b;
    int32_t x1 = target->width, y1 = target->height, x2 = 0, y2 = 0; int valid = 0;
    if (!clip) { x1 = b.x1; y1 = b.y1; x2 = b.x2; y2 = b.y2; valid = 1; }
    else {
        int count = 0; const struct rect *rects = region_rectangles((struct region *)clip, &count);
        for (int i = 0; i < count; i++) {
            int32_t rx1 = rects[i].x1 > b.x1 ? rects[i].x1 : b.x1, ry1 = rects[i].y1 > b.y1 ? rects[i].y1 : b.y1;
            int32_t rx2 = rects[i].x2 < b.x2 ? rects[i].x2 : b.x2, ry2 = rects[i].y2 < b.y2 ? rects[i].y2 : b.y2;
            if (rx2 <= rx1 || ry2 <= ry1) continue;
            x1 = rx1 < x1 ? rx1 : x1; y1 = ry1 < y1 ? ry1 : y1; x2 = rx2 > x2 ? rx2 : x2; y2 = ry2 > y2 ? ry2 : y2;
            valid++;
        }
    }
    if (!valid || x2 <= x1 || y2 <= y1) return false;
    *area = (VkRect2D){ { x1, y1 }, { (uint32_t)(x2 - x1), (uint32_t)(y2 - y1) } };
    if (valid_rects) *valid_rects = valid;
    if (covers_area) {
        bool upright = pos[0] == pos[4] && pos[2] == pos[6] && pos[1] == pos[3] && pos[5] == pos[7];
        *covers_area = upright && valid == 1 && (pos[0] + 1.0f) * 0.5f * (float)target->width <= (float)x1 + 1e-4f &&
            (pos[1] + 1.0f) * 0.5f * (float)target->height <= (float)y1 + 1e-4f &&
            (pos[2] + 1.0f) * 0.5f * (float)target->width >= (float)x2 - 1e-4f &&
            (pos[5] + 1.0f) * 0.5f * (float)target->height >= (float)y2 - 1e-4f;
    }
    return true;
}
static void draw_clipped_quad(struct pass *pass, VkCommandBuffer cb, const struct region *clip, const struct rect *qbox, bool count_frags) {
    struct render *r = pass->r;
    int count = 1; const struct rect *rects = clip ? region_rectangles((struct region *)clip, &count) : qbox;
    for (int i = 0; i < count; i++) {
        int32_t x1 = rects[i].x1 > qbox->x1 ? rects[i].x1 : qbox->x1; int32_t y1 = rects[i].y1 > qbox->y1 ? rects[i].y1 : qbox->y1;
        int32_t x2 = rects[i].x2 < qbox->x2 ? rects[i].x2 : qbox->x2; int32_t y2 = rects[i].y2 < qbox->y2 ? rects[i].y2 : qbox->y2;
        if (x2 <= x1 || y2 <= y1) continue;
        if (count_frags) r->fragments += (uint64_t)(x2 - x1) * (uint64_t)(y2 - y1);
        VkRect2D sc = { { x1, y1 }, { (uint32_t)(x2 - x1), (uint32_t)(y2 - y1) } };
        vkCmdSetScissor(cb, 0, 1, &sc); vkCmdDraw(cb, 6, 1, 0, 0); r->gl_calls += 2; r->quads++;
    }
    r->runs++;
}
void pass_trail(struct pass *pass, const struct trail_cell *cells, size_t count, uint64_t pixels) {
    if (!count) return;
    struct render *r = pass->r;
    pass_flush(pass);
    for (size_t i = 0; i < count; i++) {
        const struct trail_cell *c = &cells[i];
        struct scene_quad quad = { .kind = SCENE_RECT, .alpha = 1, .blend = 1, .radius = c->radius,
            .shader_clip = c->rounded > 0.5f, .size = { c->extent[0], c->extent[1] },
            .pos = { c->clip[0], c->clip[1], c->clip[2], c->clip[1], c->clip[0], c->clip[3], c->clip[2], c->clip[3] },
            .local = { 0, 0, c->extent[0], 0, 0, c->extent[1], c->extent[0], c->extent[1] } };
        memcpy(quad.color, c->color, sizeof(quad.color)); uint64_t before = r->fragments; pass_scene(pass, &quad);
        r->fragments = before;
    }
    pass_flush(pass); r->fragments += pixels;
}
void gfx_texture_draw(struct pass *pass, const struct texture_options *options, const float pos[8], const float texcoords[8], float alpha) {
    struct vk_texture *t = texture_of(options->texture);
    struct scene_quad quad = { .kind = SCENE_TEXTURE, .texture = options->texture, .alpha = alpha, .opaque = t->alpha ? 0 : 1, .clip = options->clip,
        .filter = options->filter_mode == FILTER_NEAREST ? SCENE_FILTER_NEAREST : SCENE_FILTER_LINEAR,
        .blend = (t->alpha || alpha < 1) && options->blend_mode == BLEND_PREMULTIPLIED };
    if (options->tint) memcpy(quad.tint, options->tint, sizeof(quad.tint));
    memcpy(quad.pos, pos, sizeof(quad.pos)); memcpy(quad.tex, texcoords, sizeof(quad.tex));
    if (!t->external && !options->lut) { pass_scene(pass, &quad); return; }
    pass_flush(pass);
    if (t->external) {
        struct ext_push push = { .alpha = alpha, .opaque = t->alpha ? 0 : 1 };
        memcpy(push.tint, quad.tint, sizeof(push.tint));
        external_quad(pass, t, pos, NULL, texcoords, options->clip ? options->clip : pass->clip, &push); return;
    }
    struct vk *v = V(pass->r); struct render *r = pass->r;
    struct vk_texture *lut = texture_of(options->lut);
    const struct region *clip = options->clip ? options->clip : pass->clip;
    struct rect qbox; VkRect2D area;
    if (!v->target || !quad_clip_area(pass, v->target, clip, pos, &qbox, &area, NULL, NULL)) return;
    struct target_pipelines *pipes = pipelines_for(v, v->target->format);
    VkPipeline lut_pipe = pipes ? lut_pipeline(v, pipes) : VK_NULL_HANDLE;
    if (!lut_pipe || !t->image->set || !lut->image->set || !image_use(v, t->image) || !image_use(v, lut->image)) return;
    VkBuffer buffer; VkDeviceSize offset;
    struct scene_instance *in = stage_alloc(v, sizeof(*in), &buffer, &offset);
    if (!in || !rendering_begin_area(v, v->target, area, VK_ATTACHMENT_LOAD_OP_LOAD, NULL)) return;
    memset(in, 0, sizeof(*in)); memcpy(in->pos, pos, sizeof(in->pos)); memcpy(in->tex, texcoords, sizeof(in->tex));
    memcpy(in->tint, quad.tint, sizeof(in->tint)); in->params[0] = alpha; in->params[1] = t->alpha ? 0 : 1;
    VkCommandBuffer cb = v->open->main; vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, lut_pipe);
    VkDescriptorSet sets[4] = { t->image->set, v->sampler_sets[quad.filter == SCENE_FILTER_NEAREST], lut->image->set, v->sampler_sets[1] };
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, v->lut_layout, 0, 4, sets, 0, NULL);
    vkCmdBindVertexBuffers(cb, 0, 1, &buffer, &offset); r->gl_calls += 3; draw_clipped_quad(pass, cb, clip, &qbox, false);
}
static bool has_extension(const VkExtensionProperties *list, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; i++) if (!strcmp(list[i].extensionName, name)) return true;
    return false;
}
static const char *const device_extensions[] = {
    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
    VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
};
static bool device_usable(VkPhysicalDevice phys, bool drm) {
    uint32_t count = 0; VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(phys, &props);
    if (props.apiVersion < VK_API_VERSION_1_3) return false;
    vkEnumerateDeviceExtensionProperties(phys, NULL, &count, NULL);
    VkExtensionProperties *list = calloc(count ? count : 1, sizeof(*list));
    if (!list) return false;
    vkEnumerateDeviceExtensionProperties(phys, NULL, &count, list);
    bool ok = !drm || has_extension(list, count, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);
    for (size_t i = 0; ok && i < sizeof(device_extensions) / sizeof(device_extensions[0]); i++) ok = has_extension(list, count, device_extensions[i]);
    free(list); return ok;
}
static bool device_software(VkPhysicalDevice phys) {
    VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(phys, &props);
    return props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && device_usable(phys, false);
}
static bool device_matches(VkPhysicalDevice phys, dev_t node) {
    if (!device_usable(phys, true)) return false;
    VkPhysicalDeviceDrmPropertiesEXT drm = VKS0(PHYSICAL_DEVICE_DRM_PROPERTIES_EXT);
    VkPhysicalDeviceProperties2 p2 = VKS(PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &drm ); vkGetPhysicalDeviceProperties2(phys, &p2);
    return (drm.hasRender && (dev_t)makedev(drm.renderMajor, drm.renderMinor) == node) || (drm.hasPrimary && (dev_t)makedev(drm.primaryMajor, drm.primaryMinor) == node);
}
static void share_append_dir(char **out, size_t *len, size_t *cap, const char *base, const char *subdir, const char *const *terms, size_t term_count, bool contains) {
    if (!base || !*base) return;
    char dirpath[PATH_MAX]; int n = snprintf(dirpath, sizeof(dirpath), "%s/%s", base, subdir);
    DIR *dir = (n > 0 && (size_t)n < sizeof(dirpath)) ? opendir(dirpath) : NULL;
    if (!dir) return;
    for (struct dirent *ent; (ent = readdir(dir));) {
        const char *name = ent->d_name; size_t nl = strlen(name);
        if (nl < 6 || strcmp(name + nl - 5, ".json") != 0) continue;
        bool match = false;
        for (size_t i = 0; i < term_count && !match; i++) {
            size_t tl = strlen(terms[i]);
            match = contains ? strstr(name, terms[i]) != NULL : (nl >= tl && strncmp(name, terms[i], tl) == 0);
        }
        char full[PATH_MAX]; int fn = match ? snprintf(full, sizeof(full), "%s/%s", dirpath, name) : 0;
        if (fn <= 0 || (size_t)fn >= sizeof(full) || (*out && strstr(*out, full))) continue;
        size_t need = *len + (size_t)fn + (*len ? 2 : 1);
        if (need > *cap) {
            size_t ncap = *cap ? *cap * 2 : 512;
            while (ncap < need) ncap *= 2;
            char *grown = realloc(*out, ncap);
            if (!grown) break;
            *out = grown; *cap = ncap;
        }
        if (*len) (*out)[(*len)++] = ':';
        memcpy(*out + *len, full, (size_t)fn + 1); *len += (size_t)fn;
    }
    closedir(dir);
}
static char *find_share_files(const char *subdir, const char *const *terms, size_t count, bool contains) {
    if (!count) return NULL;
    char *out = NULL; size_t len = 0, cap = 0; const char *xdg = getenv("XDG_DATA_DIRS");
    if (xdg && *xdg) {
        char *copy = strdup(xdg);
        for (char *tok = copy, *sep; tok; tok = sep) {
            sep = strchr(tok, ':'); if (sep) *sep++ = '\0'; share_append_dir(&out, &len, &cap, tok, subdir, terms, count, contains);
        }
        free(copy);
    }
    static const char *const fb[3] = { "/run/opengl-driver/share", "/etc", "/usr/share" };
    for (int i = 0; i < 3 && !len; i++) share_append_dir(&out, &len, &cap, fb[i], subdir, terms, count, contains);
    return out;
}
static void drm_driver_name(dev_t rdev, char *driver, size_t size) {
    driver[0] = '\0'; char path[128], line[256];
    snprintf(path, sizeof(path), "/sys/dev/char/%u:%u/device/uevent", major(rdev), minor(rdev)); FILE *f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "DRIVER=", 7) != 0) continue;
        char *nl = strchr(line + 7, '\n'); if (nl) *nl = '\0'; snprintf(driver, size, "%.*s", (int)(size - 1), line + 7); break;
    }
    fclose(f);
}
static char *find_driver_files(const char *driver, bool software, bool egl) {
    static const struct { const char *drv, *a, *b; } map[] = {
        { "nvidia", "nvidia_icd", NULL }, { "amdgpu", "radeon_icd", NULL }, { "radeon", "radeon_icd", NULL },
        { "i915", "intel_icd", "intel_hasvk_icd" }, { "xe", "intel_icd", "intel_hasvk_icd" },
        { "nouveau", "nouveau_icd", NULL }, { "virtio-pci", "virtio_icd", NULL }, { "virtio_gpu", "virtio_icd", NULL },
        { "panfrost", "panfrost_icd", NULL }, { "msm", "freedreno_icd", NULL }, { "v3d", "broadcom_icd", NULL },
    };
    const char *p[2]; size_t n = 0;
    if (egl) {
        if (software) p[n++] = "mesa";
        else for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
            if (!strcmp(driver, map[i].drv)) { p[n++] = i ? "mesa" : "nvidia"; break; }
        return find_share_files("glvnd/egl_vendor.d", p, n, true);
    }
    if (software) p[n++] = "lvp_icd";
    else for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (!strcmp(driver, map[i].drv)) { p[n++] = map[i].a;
        if (map[i].b) p[n++] = map[i].b;
        break; }
    return find_share_files("vulkan/icd.d", p, n, false);
}
static bool instance_pick(struct vk *v, const VkInstanceCreateInfo *instance, dev_t rdev) {
    if (vkCreateInstance(instance, NULL, &v->instance) != VK_SUCCESS) { v->instance = VK_NULL_HANDLE; return false; }
    uint32_t count = 0; vkEnumeratePhysicalDevices(v->instance, &count, NULL);
    VkPhysicalDevice *devs = calloc(count ? count : 1, sizeof(*devs));
    if (!devs) return false;
    vkEnumeratePhysicalDevices(v->instance, &count, devs);
    for (uint32_t i = 0; i < count && !v->phys; i++) if (device_matches(devs[i], rdev)) v->phys = devs[i];
    for (uint32_t i = 0; i < count && !v->phys && tomoe_test_flag("gfx-software"); i++) if (device_software(devs[i])) v->phys = devs[i];
    free(devs); return v->phys != VK_NULL_HANDLE;
}
static bool device_init(struct vk *v) {
    struct stat st;
    if (fstat(v->base.fd, &st) != 0) return false;
    VkApplicationInfo app = VKS(APPLICATION_INFO, .pApplicationName = "tomoe", .pEngineName = "tomoe", .apiVersion = VK_API_VERSION_1_3 );
    VkInstanceCreateInfo inst = VKS(INSTANCE_CREATE_INFO, .pApplicationInfo = &app );
    bool filtered = false, software = tomoe_test_flag("gfx-software");
    char driver[64]; drm_driver_name(st.st_rdev, driver, sizeof(driver));
    char *icds = (!getenv("VK_DRIVER_FILES") && !getenv("VK_ICD_FILENAMES")) ? find_driver_files(driver, software, false) : NULL;
    char *egls = (!getenv("__EGL_VENDOR_LIBRARY_FILENAMES") && !getenv("__EGL_VENDOR_LIBRARY_DIRS")) ? find_driver_files(driver, software, true) : NULL;
    bool set_vk = icds && *icds, set_egl = egls && *egls, set_layers = !getenv("VK_LOADER_LAYERS_DISABLE");
    if (set_vk || set_egl || set_layers) {
        if (set_vk) setenv("VK_DRIVER_FILES", icds, 1);
        if (set_egl) setenv("__EGL_VENDOR_LIBRARY_FILENAMES", egls, 1);
        if (set_layers) setenv("VK_LOADER_LAYERS_DISABLE", "~implicit~", 1);
        filtered = true; instance_pick(v, &inst, st.st_rdev);
        if (set_vk) unsetenv("VK_DRIVER_FILES");
        if (set_egl) unsetenv("__EGL_VENDOR_LIBRARY_FILENAMES");
        if (set_layers) unsetenv("VK_LOADER_LAYERS_DISABLE");
    }
    free(icds); free(egls);
    if (!v->phys) {
        if (v->instance) { vkDestroyInstance(v->instance, NULL); v->instance = VK_NULL_HANDLE; }
        if (filtered || !instance_pick(v, &inst, st.st_rdev)) { if (filtered) instance_pick(v, &inst, st.st_rdev); }
    }
    if (!v->instance) { tomoe_log(LOG_ERROR, "tomoe: vulkan instance creation failed"); return false; }
    if (!v->phys) { tomoe_log(LOG_ERROR, "tomoe: no Vulkan 1.3 device with dmabuf support matches %s", v->base.node ? v->base.node : "the render node"); return false; }
    VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(v->phys, &props);
    v->atom = props.limits.nonCoherentAtomSize; v->vendor_id = props.vendorID; v->device_id = props.deviceID;
    memcpy(v->cache_uuid, props.pipelineCacheUUID, VK_UUID_SIZE);
    v->ubo_align = props.limits.minUniformBufferOffsetAlignment < 16 ? 16 : props.limits.minUniformBufferOffsetAlignment;
    v->max_extent = props.limits.maxImageDimension2D; vkGetPhysicalDeviceMemoryProperties(v->phys, &v->memory);
    uint32_t families = 0, ts_bits = 0; vkGetPhysicalDeviceQueueFamilyProperties(v->phys, &families, NULL);
    VkQueueFamilyProperties *fam = calloc(families ? families : 1, sizeof(*fam));
    if (!fam) return false;
    vkGetPhysicalDeviceQueueFamilyProperties(v->phys, &families, fam); v->family = UINT32_MAX;
    for (uint32_t i = 0; i < families; i++) {
        if (!(fam[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
        bool hc = (fam[i].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
        if (v->family == UINT32_MAX || (!v->queue_compute && hc)) {
            v->family = i; v->queue_compute = hc; ts_bits = fam[i].timestampValidBits;
            if (hc) break;
        }
    }
    free(fam);
    if (v->family == UINT32_MAX) return false;
    float prio = 1;
    VkDeviceQueueCreateInfo queue = VKS(DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = v->family, .queueCount = 1, .pQueuePriorities = &prio );
    VkPhysicalDeviceVulkan13Features h13 = VKS0(PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
    VkPhysicalDeviceVulkan11Features h11 = VKS(PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &h13 );
    VkPhysicalDeviceFeatures2 have = VKS(PHYSICAL_DEVICE_FEATURES_2, .pNext = &h11 ); vkGetPhysicalDeviceFeatures2(v->phys, &have);
    v->ycbcr = h11.samplerYcbcrConversion; v->demote = h13.shaderDemoteToHelperInvocation;
    VkPhysicalDeviceVulkan11Features f11 = VKS(PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .samplerYcbcrConversion = v->ycbcr );
    VkPhysicalDeviceVulkan13Features f13 = VKS(PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &f11,
        .shaderDemoteToHelperInvocation = v->demote, .synchronization2 = VK_TRUE, .dynamicRendering = VK_TRUE );
    VkPhysicalDeviceFeatures sup = {0};
    vkGetPhysicalDeviceFeatures(v->phys, &sup); VkFormatProperties3 fp3 = VKS0(FORMAT_PROPERTIES_3);
    VkFormatProperties2 fp2 = VKS(FORMAT_PROPERTIES_2, .pNext = &fp3 );
    vkGetPhysicalDeviceFormatProperties2(v->phys, (VkFormat)LEVEL_FORMAT, &fp2);
    VkFormatFeatureFlags2 need_st = VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT;
    v->compute_blur = v->queue_compute && sup.shaderStorageImageWriteWithoutFormat && (fp3.optimalTilingFeatures & need_st) == need_st;
    VkPhysicalDeviceFeatures en = { .shaderStorageImageWriteWithoutFormat = v->compute_blur ? VK_TRUE : VK_FALSE };
    VkDeviceCreateInfo dev_ci = VKS(DEVICE_CREATE_INFO, .pNext = &f13, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
        .enabledExtensionCount = sizeof(device_extensions) / sizeof(device_extensions[0]),
        .ppEnabledExtensionNames = device_extensions, .pEnabledFeatures = &en );
    VkResult res = vkCreateDevice(v->phys, &dev_ci, NULL, &v->dev);
    if (res != VK_SUCCESS) { tomoe_log(LOG_ERROR, "tomoe: vulkan device creation failed (%d)", (int)res); v->dev = VK_NULL_HANDLE; return false; }
    vkGetDeviceQueue(v->dev, v->family, 0, &v->queue);
    #define LOAD_PFN(f, sym) v->f = (PFN_##sym)vkGetDeviceProcAddr(v->dev, #sym)
    LOAD_PFN(memory_fd_properties, vkGetMemoryFdPropertiesKHR); LOAD_PFN(memory_fd, vkGetMemoryFdKHR);
    LOAD_PFN(image_modifier, vkGetImageDrmFormatModifierPropertiesEXT);
    LOAD_PFN(semaphore_fd, vkGetSemaphoreFdKHR); LOAD_PFN(import_semaphore, vkImportSemaphoreFdKHR);
    #undef LOAD_PFN
    if (!v->memory_fd_properties || !v->memory_fd || !v->image_modifier) return false;
    VkPhysicalDeviceExternalSemaphoreInfo si = VKS(PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO, .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT );
    VkExternalSemaphoreProperties sp = VKS0(EXTERNAL_SEMAPHORE_PROPERTIES);
    vkGetPhysicalDeviceExternalSemaphoreProperties(v->phys, &si, &sp);
    VkExternalSemaphoreFeatureFlags both = VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT | VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT;
    v->sync_fd = v->semaphore_fd && v->import_semaphore && (sp.externalSemaphoreFeatures & both) == both;
    VkCommandPoolCreateInfo pool = VKS(COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = v->family );
    if (vkCreateCommandPool(v->dev, &pool, NULL, &v->command_pool) != VK_SUCCESS) return false;
    const char *ts_env = getenv("TOMOE_GPU_TIMESTAMPS");
    if (ts_env && *ts_env && strcmp(ts_env, "0") != 0) {
        if (ts_bits > 0 && props.limits.timestampPeriod > 0) {
            v->timestamps = true; v->ts_bits = ts_bits; v->ts_period = (double)props.limits.timestampPeriod;
            v->base.gpu_timestamps = true;
            if (ts_env[0] == '/') {
                int fd = open(ts_env, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
                if (fd >= 0 && !(v->ts_log = fdopen(fd, "a"))) close(fd);
                if (v->ts_log) { setvbuf(v->ts_log, NULL, _IOLBF, 0); fprintf(v->ts_log, "# vulkan %s period=%.6f bits=%u\n", props.deviceName, v->ts_period, v->ts_bits); }
            }
            tomoe_log(LOG_INFO, "tomoe: vulkan GPU timestamps enabled (period %.3f ns, %u bits)", v->ts_period, v->ts_bits);
        } else tomoe_log(LOG_WARNING, "tomoe: vulkan device does not support GPU timestamps");
    }
    tomoe_log(LOG_INFO, "tomoe: vulkan renderer on %s (%s)", props.deviceName, v->sync_fd ? "sync_file fences" : "no fence export");
    return true;
}
static VkDrmFormatModifierPropertiesEXT *query_modifiers(struct vk *v, VkFormat format, uint32_t *count) {
    VkDrmFormatModifierPropertiesListEXT list = VKS0(DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT);
    VkFormatProperties2 props = VKS(FORMAT_PROPERTIES_2, .pNext = &list );
    vkGetPhysicalDeviceFormatProperties2(v->phys, format, &props); *count = list.drmFormatModifierCount;
    if (!*count) return NULL;
    VkDrmFormatModifierPropertiesEXT *mods = calloc(*count, sizeof(*mods));
    if (!mods) return NULL;
    list.pDrmFormatModifierProperties = mods; vkGetPhysicalDeviceFormatProperties2(v->phys, format, &props); return mods;
}
static bool modifier_usable(struct vk *v, VkFormat format, uint64_t modifier,
        VkImageUsageFlags usage, VkExternalMemoryFeatureFlags need, uint32_t width, uint32_t height) {
    VkPhysicalDeviceImageDrmFormatModifierInfoEXT mod = VKS(PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
        .drmFormatModifier = modifier, .sharingMode = VK_SHARING_MODE_EXCLUSIVE );
    VkPhysicalDeviceExternalImageFormatInfo ext = VKS(PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
        .pNext = &mod, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT );
    VkPhysicalDeviceImageFormatInfo2 info = VKS(PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
        .pNext = &ext, .format = format, .type = VK_IMAGE_TYPE_2D, .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, .usage = usage );
    VkExternalImageFormatProperties ep = VKS0(EXTERNAL_IMAGE_FORMAT_PROPERTIES);
    VkImageFormatProperties2 props = VKS(IMAGE_FORMAT_PROPERTIES_2, .pNext = &ep );
    return vkGetPhysicalDeviceImageFormatProperties2(v->phys, &info, &props) == VK_SUCCESS &&
        props.imageFormatProperties.maxExtent.width >= width && props.imageFormatProperties.maxExtent.height >= height &&
        (ep.externalMemoryProperties.externalMemoryFeatures & need) == need;
}
static uint32_t modifier_planes(struct vk *v, VkFormat format, uint64_t modifier) {
    uint32_t count = 0, planes = 0; VkDrmFormatModifierPropertiesEXT *mods = query_modifiers(v, format, &count);
    for (uint32_t i = 0; mods && i < count; i++) if (mods[i].drmFormatModifier == modifier) { planes = mods[i].drmFormatModifierPlaneCount; break; }
    free(mods); return planes;
}
struct nv_drm_gem_alloc_nvkms_memory_params { uint32_t handle; uint8_t block_linear, compressible; uint16_t pad; uint64_t memory_size; uint32_t flags, pad2; };
#define TOMOE_DRM_IOCTL_NVIDIA_GEM_ALLOC_NVKMS_MEMORY _IOWR(DRM_IOCTL_BASE, DRM_COMMAND_BASE + 0x0b, struct nv_drm_gem_alloc_nvkms_memory_params)
static bool drm_is_nvidia(int fd) {
    if (fd < 0) return false;
    char name[32] = {0};
    struct drm_version ver = { .name_len = sizeof(name) - 1, .name = name };
    return drm_ioctl(fd, DRM_IOCTL_VERSION, &ver) == 0 && strcmp(name, "nvidia-drm") == 0;
}
static bool nvidia_mod_compressed(uint64_t mod) { return (mod >> 56) == DRM_FORMAT_MOD_VENDOR_NVIDIA && (mod & 0x10ull) != 0 && ((mod >> 23) & 0x7ull) != 0; }
static bool formats_init(struct vk *v) {
    struct render *r = &v->base;
    VkFormatFeatureFlags render_bits = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT;
    for (size_t i = 0; i < sizeof(pixels) / sizeof(pixels[0]); i++) {
        const struct pixel *p = &pixels[i]; uint32_t count = 0;
        VkDrmFormatModifierPropertiesEXT *mods = query_modifiers(v, p->vk, &count);
        if (count && !mods) return false;
        for (uint32_t j = 0; j < count; j++) {
            VkFormatFeatureFlags f = mods[j].drmFormatModifierTilingFeatures; uint64_t m = mods[j].drmFormatModifier;
            if (!(f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) continue;
            if (modifier_usable(v, p->vk, m, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT, 0, 0))
                format_set_add(&r->texture_formats, p->drm, m);
            if ((f & render_bits) == render_bits && (!v->nvidia_drm || (!nvidia_mod_compressed(m) && mods[j].drmFormatModifierPlaneCount == 1)) &&
                    modifier_usable(v, p->vk, m, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT | VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT, 0, 0))
                format_set_add(&r->render_formats, p->drm, m);
        }
        free(mods);
    }
    for (int i = 0; v->ycbcr && i < YUV_FORMATS; i++) {
        struct yuv_path *y = &v->yuv[i]; uint32_t count = 0;
        VkDrmFormatModifierPropertiesEXT *mods = query_modifiers(v, yuv_formats[i].vk, &count);
        if (count && !mods) return false;
        bool all_mid = true, all_lin = true;
        for (uint32_t j = 0; j < count; j++) {
            VkFormatFeatureFlags f = mods[j].drmFormatModifierTilingFeatures;
            bool mid = f & VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT, cos = f & VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT;
            if (!(f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) || (!mid && !cos) ||
                    !modifier_usable(v, yuv_formats[i].vk, mods[j].drmFormatModifier, VK_IMAGE_USAGE_SAMPLED_BIT,
                        VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT, 0, 0)) continue;
            if (y->modifier_count < 32) y->modifiers[y->modifier_count++] = mods[j].drmFormatModifier;
            y->supported = true; all_mid &= mid;
            all_lin &= (f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT) != 0;
        }
        y->midpoint = all_mid; y->linear = all_lin; free(mods);
    }
    static const uint32_t shm[4] = { DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888, DRM_FORMAT_ABGR8888, DRM_FORMAT_XBGR8888 };
    for (int i = 0; i < 4; i++) format_set_add(&r->shm_formats, shm[i], DRM_FORMAT_MOD_LINEAR);
    return r->render_formats.len > 0;
}
static VkShaderModule shader_module(struct vk *v, const uint32_t *code, size_t bytes) {
    VkShaderModuleCreateInfo ci = VKS(SHADER_MODULE_CREATE_INFO, .codeSize = bytes, .pCode = code ); VkShaderModule m = VK_NULL_HANDLE;
    return vkCreateShaderModule(v->dev, &ci, NULL, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
}
enum { USER_SETS = 5, UBO_SETS = 256, PIPELINE_CACHE_LIMIT = 64 << 20 };
static bool user_layouts_init(struct vk *v) {
    if (!set_layout_make(v, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VK_SHADER_STAGE_FRAGMENT_BIT, NULL, &v->ubo_layout) ||
            !desc_pool_make(v, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, UBO_SETS, true, &v->ubo_pool)) return false;
    VkDescriptorSetLayout sets[USER_SETS] = { v->ubo_layout, v->sampler_layout, v->image_layout, v->image_layout, v->image_layout };
    return pipe_layout_make(v, sets, USER_SETS, 0, 0, &v->user_layout);
}
static char *pipeline_cache_file(void) {
    const char *cache = getenv("XDG_CACHE_HOME"), *home = getenv("HOME"); char *base = NULL, *tomoe = NULL, *path = NULL;
    if (cache && *cache == '/') base = strdup(cache);
    else if (home && *home == '/' && asprintf(&base, "%s/.cache", home) < 0) base = NULL;
    if (base && asprintf(&tomoe, "%s/tomoe", base) >= 0 && (mkdir(base, 0700) == 0 || errno == EEXIST) &&
            (mkdir(tomoe, 0700) == 0 || errno == EEXIST) && asprintf(&path, "%s/vk-pipelines.bin", tomoe) < 0)
        path = NULL;
    free(tomoe); free(base); return path;
}
static bool pipeline_cache_matches(const struct vk *v, const uint8_t *data, size_t length) {
    if (length < 16 + VK_UUID_SIZE) return false;
    uint32_t h[4]; memcpy(h, data, sizeof(h));
    return h[0] >= 16 + VK_UUID_SIZE && h[0] <= length && h[1] == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
        h[2] == v->vendor_id && h[3] == v->device_id && !memcmp(data + 16, v->cache_uuid, VK_UUID_SIZE);
}
static void pipeline_cache_open(struct vk *v) {
    v->pipeline_cache_path = pipeline_cache_file(); uint8_t *data = NULL; size_t length = 0; struct stat st;
    int fd = v->pipeline_cache_path ? open(v->pipeline_cache_path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW) : -1;
    if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= PIPELINE_CACHE_LIMIT && (data = malloc((size_t)st.st_size))) {
        while (length < (size_t)st.st_size) {
            ssize_t n = read(fd, data + length, (size_t)st.st_size - length);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            length += (size_t)n;
        }
        if (length != (size_t)st.st_size || !pipeline_cache_matches(v, data, length)) length = 0;
    }
    if (fd >= 0) close(fd);
    VkPipelineCacheCreateInfo ci = VKS(PIPELINE_CACHE_CREATE_INFO, .initialDataSize = length, .pInitialData = length ? data : NULL );
    if (vkCreatePipelineCache(v->dev, &ci, NULL, &v->pipeline_cache) != VK_SUCCESS) {
        ci.initialDataSize = 0; ci.pInitialData = NULL; length = 0;
        if (vkCreatePipelineCache(v->dev, &ci, NULL, &v->pipeline_cache) != VK_SUCCESS) v->pipeline_cache = VK_NULL_HANDLE;
    }
    v->pipeline_cache_bytes = length; free(data);
}
static void pipeline_cache_save(struct vk *v) {
    size_t length = 0;
    if (!v->pipeline_cache || !v->pipeline_cache_path || vkGetPipelineCacheData(v->dev, v->pipeline_cache, &length, NULL) != VK_SUCCESS ||
            !length || length == v->pipeline_cache_bytes || length > PIPELINE_CACHE_LIMIT) return;
    uint8_t *data = malloc(length); char *tmp = NULL;
    if (data && vkGetPipelineCacheData(v->dev, v->pipeline_cache, &length, data) == VK_SUCCESS &&
            pipeline_cache_matches(v, data, length) && asprintf(&tmp, "%s.XXXXXX", v->pipeline_cache_path) >= 0) {
        int fd = mkostemp(tmp, O_CLOEXEC);
        if (fd >= 0) {
            size_t done = 0;
            while (done < length) {
                ssize_t n = write(fd, data + done, length - done);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                done += (size_t)n;
            }
            if (close(fd) == 0 && done == length && rename(tmp, v->pipeline_cache_path) == 0) v->pipeline_cache_bytes = length;
            else unlink(tmp);
        }
    }
    free(tmp); free(data);
}
static bool layouts_init(struct vk *v) {
    VkShaderStageFlags fc = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
    if (!set_layout_make(v, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, fc, NULL, &v->image_layout) ||
            !set_layout_make(v, VK_DESCRIPTOR_TYPE_SAMPLER, fc, NULL, &v->sampler_layout)) return false;
    VkDescriptorSetLayout sets[2] = { v->image_layout, v->sampler_layout };
    if (!pipe_layout_make(v, sets, 2, 0, 0, &v->layout) || !desc_pool_make(v, VK_DESCRIPTOR_TYPE_SAMPLER, 2, false, &v->sampler_pool)) return false;
    for (int i = 0; i < 2; i++) {
        if (!desc_alloc(v, v->sampler_pool, v->sampler_layout, &v->sampler_sets[i])) return false;
        VkFilter f = i ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        VkSamplerCreateInfo si = VKS(SAMPLER_CREATE_INFO, .magFilter = f, .minFilter = f,
            .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0.25f );
        if (vkCreateSampler(v->dev, &si, NULL, &v->samplers[i]) != VK_SUCCESS) return false;
        VkDescriptorImageInfo di = { .sampler = v->samplers[i] };
        VkWriteDescriptorSet w = VKS(WRITE_DESCRIPTOR_SET, .dstSet = v->sampler_sets[i],
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &di );
        vkUpdateDescriptorSets(v->dev, 1, &w, 0, NULL);
    }
    if (!pipe_layout_make(v, sets, 2, VK_SHADER_STAGE_FRAGMENT_BIT, sizeof(struct blur_push), &v->blur_layout)) return false;
    VkDescriptorSetLayout quad_sets[4] = { v->image_layout, v->sampler_layout, v->image_layout, v->sampler_layout };
    pipe_layout_make(v, quad_sets, 4, 0, 0, &v->lut_layout);
    pipe_layout_make(v, quad_sets, 4, VK_SHADER_STAGE_FRAGMENT_BIT, sizeof(struct glass_push), &v->glass_layout);
    if (!user_layouts_init(v)) tomoe_log(LOG_ERROR, "tomoe: vulkan cannot lay out user shaders; they will not draw");
    if (v->compute_blur) {
        VkDescriptorSetLayout csets[3] = { v->image_layout, v->sampler_layout, VK_NULL_HANDLE };
        bool ok = set_layout_make(v, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_SHADER_STAGE_COMPUTE_BIT, NULL, &v->storage_layout);
        if (ok) { csets[2] = v->storage_layout; ok = pipe_layout_make(v, csets, 3, VK_SHADER_STAGE_COMPUTE_BIT, sizeof(struct blur_comp_push), &v->blur_comp_layout); }
        if (!ok) v->compute_blur = false;
    }
    return true;
}
static bool yuv_init(struct vk *v, int index) {
    struct yuv_path *y = &v->yuv[index];
    VkFilter f = y->linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkChromaLocation loc = y->midpoint ? VK_CHROMA_LOCATION_MIDPOINT : VK_CHROMA_LOCATION_COSITED_EVEN;
    VkSamplerYcbcrConversionCreateInfo cci = VKS(SAMPLER_YCBCR_CONVERSION_CREATE_INFO,
        .format = yuv_formats[index].vk, .ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
        .ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW, .xChromaOffset = loc, .yChromaOffset = loc, .chromaFilter = f );
    if (vkCreateSamplerYcbcrConversion(v->dev, &cci, NULL, &y->conversion) != VK_SUCCESS) { y->conversion = VK_NULL_HANDLE; return false; }
    VkSamplerYcbcrConversionInfo ci = VKS(SAMPLER_YCBCR_CONVERSION_INFO, .conversion = y->conversion );
    VkSamplerCreateInfo si = VKS(SAMPLER_CREATE_INFO, .pNext = &ci, .magFilter = f, .minFilter = f,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE );
    if (vkCreateSampler(v->dev, &si, NULL, &y->sampler) != VK_SUCCESS ||
            !set_layout_make(v, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_SHADER_STAGE_FRAGMENT_BIT, &y->sampler, &y->set_layout) ||
            !pipe_layout_make(v, &y->set_layout, 1, VK_SHADER_STAGE_FRAGMENT_BIT, sizeof(struct ext_push), &y->layout)) {
        tomoe_log(LOG_ERROR, "tomoe: vulkan cannot set up YUV sampling for 0x%08x", yuv_formats[index].drm); return false;
    }
    return true;
}
static void yuv_finish(struct vk *v) {
    for (int i = 0; i < YUV_FORMATS; i++) {
        struct yuv_path *y = &v->yuv[i];
        for (int k = 0; k < TARGET_FORMATS; k++) VK_DEL(vkDestroyPipeline, y->pipelines[k]);
        for (size_t k = 0; k < y->pool_count; k++) vkDestroyDescriptorPool(v->dev, y->pools[k], NULL);
        free(y->pools);
        VK_DEL(vkDestroyPipelineLayout, y->layout); VK_DEL(vkDestroyDescriptorSetLayout, y->set_layout);
        VK_DEL(vkDestroySampler, y->sampler); VK_DEL(vkDestroySamplerYcbcrConversion, y->conversion);
        *y = (struct yuv_path){0};
    }
}
static VkPipeline yuv_pipeline(struct vk *v, int index, VkFormat format) {
    struct yuv_path *y = &v->yuv[index];
    for (int i = 0; i < TARGET_FORMATS; i++) if (y->pipelines[i] && y->targets[i] == format) return y->pipelines[i];
    for (int i = 0; i < TARGET_FORMATS; i++) {
        if (y->pipelines[i]) continue;
        y->pipelines[i] = pipeline_make(v, format, 1, SPV(scene_vert), v->demote ? SPV(ext_frag) : SPV(ext_frag_kill), y->layout, VLAYOUT_SCENE);
        y->targets[i] = format; return y->pipelines[i];
    }
    return VK_NULL_HANDLE;
}
static void external_quad(struct pass *pass, struct vk_texture *t, const float pos[8],
        const float local[8], const float texcoords[8], const struct region *clip, const struct ext_push *push) {
    struct vk *v = V(pass->r); struct render *r = pass->r; struct vk_image *image = t->image;
    struct rect qbox; VkRect2D area;
    if (!v->target || !image || image->yuv < 0 || !image->set || !quad_clip_area(pass, v->target, clip, pos, &qbox, &area, NULL, NULL)) return;
    pass_flush(pass); VkPipeline pipe = yuv_pipeline(v, image->yuv, v->target->format);
    if (!pipe || !image_use(v, image)) return;
    VkBuffer buffer; VkDeviceSize offset;
    struct scene_instance *in = stage_alloc(v, sizeof(*in), &buffer, &offset);
    if (!in || !rendering_begin_area(v, v->target, area, VK_ATTACHMENT_LOAD_OP_LOAD, NULL)) return;
    memset(in, 0, sizeof(*in)); memcpy(in->pos, pos, sizeof(in->pos));
    if (local) memcpy(in->local, local, sizeof(in->local));
    memcpy(in->tex, texcoords, sizeof(in->tex)); VkCommandBuffer cb = v->open->main;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, v->yuv[image->yuv].layout, 0, 1, &image->set, 0, NULL);
    vkCmdPushConstants(cb, v->yuv[image->yuv].layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(*push), push);
    vkCmdBindVertexBuffers(cb, 0, 1, &buffer, &offset); r->gl_calls += 4; draw_clipped_quad(pass, cb, clip, &qbox, true);
}
struct render *gfx_alloc(void) {
    struct vk *v = calloc(1, sizeof(*v));
    if (!v) return NULL;
    wl_list_init(&v->images);
    #define SEED(arr, n, head, lnk) for (int i = 0; i < (n); i++) { v->arr[i].lnk = v->head; v->head = &v->arr[i]; }
    SEED(graves_inline, GRAVES_INLINE, grave_free, next); SEED(images_inline, IMAGES_INLINE, image_free_list, pool_next);
    SEED(textures_inline, TEXTURES_INLINE, tex_free_list, pool_next); SEED(chunks_inline, CHUNKS_INLINE, chunk_free_list, next);
    #undef SEED
    return &v->base;
}
bool gfx_open(struct render *r) {
#ifdef __GLIBC__
    mallopt(M_MMAP_THRESHOLD, 128 * 1024); mallopt(M_TRIM_THRESHOLD, 128 * 1024);
#endif
    struct vk *v = V(r); current_vk = v;
    const char *lose = tomoe_test_flag_value("gfx-lose-device");
    if (lose) v->lose_at = strtoull(lose, NULL, 10);
    if (!device_init(v)) return false;
    v->nvidia_drm = drm_is_nvidia(r->fd);
    if (!formats_init(v)) { tomoe_log(LOG_ERROR, "tomoe: vulkan reports no renderable dmabuf formats"); return false; }
    r->read_bgra = true; return true;
}
bool gfx_ready(struct render *r) {
    struct vk *v = V(r);
    pipeline_cache_open(v);
    if (!layouts_init(v)) { tomoe_log(LOG_ERROR, "tomoe: vulkan pipeline setup failed"); return false; }
    for (int i = 0; i < YUV_FORMATS; i++) {
        if (!v->yuv[i].supported || !yuv_init(v, i)) continue;
        for (int k = 0; k < v->yuv[i].modifier_count; k++) format_set_add(&r->texture_formats, yuv_formats[i].drm, v->yuv[i].modifiers[k]);
    }
    v->dummy = image_new(v, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, false);
    if (!v->dummy) return false;
    v->scene.items = malloc(SCENE_RESERVE * sizeof(*v->scene.items));
    if (v->scene.items) v->scene.cap = SCENE_RESERVE;
    pipeline_cache_save(v); finish(v); r->upload = upload_create(); return true;
}
bool gfx_fences(struct render *r) { return V(r)->sync_fd; }
void gfx_stop(struct render *r) {
    struct vk *v = V(r);
    if (v->dev) finish(v);
    if (r->upload) { upload_report(r->upload); upload_destroy(r->upload); r->upload = NULL; }
}
void gfx_drop_images(struct render *r) {
    struct vk *v = V(r);
    if (!v->dev) return;
    finish(v); vkDeviceWaitIdle(v->dev);
    struct vk_image *image, *next;
    wl_list_for_each_safe(image, next, &v->images, link) import_destroy(image);
    graves_sweep(v, true);
}
struct gfx_bo { VkImage image; VkDeviceMemory memory; };
static void bo_collect_mods(struct vk *v, VkFormat vk, VkImageUsageFlags usage, uint32_t w, uint32_t h, const struct format *src, uint64_t *mods, uint32_t *mod_count) {
    for (size_t i = 0; src && i < src->len; i++) {
        uint64_t m = src->modifiers[i];
        if (m == DRM_FORMAT_MOD_INVALID) continue;
        bool dup = false;
        for (uint32_t k = 0; k < *mod_count; k++) if (mods[k] == m) { dup = true; break; }
        if (dup || (v->nvidia_drm && (nvidia_mod_compressed(m) || modifier_planes(v, vk, m) != 1))) continue;
        if (modifier_usable(v, vk, m, usage, VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT, w, h)) mods[(*mod_count)++] = m;
    }
}
struct gfx_bo *gfx_bo_alloc(struct render *r, int width, int height, const struct format *format, struct dmabuf_attributes *dmabuf) {
    struct vk *v = V(r);
    const struct pixel *p = (v && v->dev && format && dmabuf && width >= 1 && height >= 1 &&
        (uint32_t)width <= v->max_extent && (uint32_t)height <= v->max_extent) ? pixel_for(format->format) : NULL;
    if (!p) return NULL;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const struct format *fb = format_set_get(&r->render_formats, format->format);
    uint64_t *mods = calloc(format->len + (fb ? fb->len : 0) + 1, sizeof(*mods));
    if (!mods) return NULL;
    uint32_t mod_count = 0; bo_collect_mods(v, p->vk, usage, (uint32_t)width, (uint32_t)height, format, mods, &mod_count);
    if (!mod_count && format_has(format, DRM_FORMAT_MOD_INVALID)) {
        if (modifier_usable(v, p->vk, DRM_FORMAT_MOD_LINEAR, usage, VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT, (uint32_t)width, (uint32_t)height))
            mods[mod_count++] = DRM_FORMAT_MOD_LINEAR;
        else bo_collect_mods(v, p->vk, usage, (uint32_t)width, (uint32_t)height, fb, mods, &mod_count);
    }
    if (!mod_count) { free(mods); return NULL; }
    VkImageDrmFormatModifierListCreateInfoEXT ml = VKS(IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT, .drmFormatModifierCount = mod_count, .pDrmFormatModifiers = mods );
    VkExternalMemoryImageCreateInfo ext = VKS(EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .pNext = &ml, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT );
    VkImage image = VK_NULL_HANDLE;
    VkResult res = make_image_2d(v, p->vk, width, height, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, usage, &ext, &image); free(mods);
    if (res != VK_SUCCESS) return NULL;
    VkImageDrmFormatModifierPropertiesEXT chosen = VKS0(IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT);
    uint32_t planes = v->image_modifier(v->dev, image, &chosen) == VK_SUCCESS ? modifier_planes(v, p->vk, chosen.drmFormatModifier) : 0;
    if (planes < 1 || planes > DMABUF_MAX_PLANES) { vkDestroyImage(v->dev, image, NULL); return NULL; }
    VkMemoryDedicatedRequirements dreq = VKS0(MEMORY_DEDICATED_REQUIREMENTS);
    VkMemoryRequirements2 req = VKS(MEMORY_REQUIREMENTS_2, .pNext = &dreq );
    VkImageMemoryRequirementsInfo2 ri = VKS(IMAGE_MEMORY_REQUIREMENTS_INFO_2, .image = image );
    vkGetImageMemoryRequirements2(v->dev, &ri, &req);
    if (v->nvidia_drm) {
        if (planes != 1 || r->fd < 0) { vkDestroyImage(v->dev, image, NULL); return NULL; }
        VkImageSubresource sub = { .aspectMask = VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT };
        VkSubresourceLayout lay = {0};
        vkGetImageSubresourceLayout(v->dev, image, &sub, &lay); vkDestroyImage(v->dev, image, NULL);
        bool linear = chosen.drmFormatModifier == DRM_FORMAT_MOD_LINEAR;
        uint64_t stride = linear ? ((lay.rowPitch + 255ull) & ~255ull) : lay.rowPitch;
        if (lay.offset != 0 || stride == 0 || stride > UINT32_MAX) return NULL;
        uint64_t min_sz = req.memoryRequirements.size;
        if (linear && stride * (uint64_t)height > min_sz) min_sz = stride * (uint64_t)height;
        uint64_t align = req.memoryRequirements.alignment > 65536ull ? req.memoryRequirements.alignment : 65536ull;
        uint64_t alloc_sz = (min_sz + align - 1) & ~(align - 1);
        struct nv_drm_gem_alloc_nvkms_memory_params nv = { .block_linear = !linear, .memory_size = alloc_sz };
        if (alloc_sz < min_sz || drm_ioctl(r->fd, TOMOE_DRM_IOCTL_NVIDIA_GEM_ALLOC_NVKMS_MEMORY, &nv) != 0) return NULL;
        struct drm_prime_handle ph = { .handle = nv.handle, .flags = DRM_CLOEXEC | DRM_RDWR, .fd = -1 };
        int rc = drm_ioctl(r->fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph); drm_prime_close_handle(r->fd, nv.handle);
        struct gfx_bo *bo = (rc == 0 && ph.fd >= 0) ? calloc(1, sizeof(*bo)) : NULL;
        if (!bo) { if (ph.fd >= 0) close(ph.fd); return NULL; }
        *dmabuf = (struct dmabuf_attributes){ .width = width, .height = height, .format = format->format, .n_planes = 1, .modifier = chosen.drmFormatModifier };
        for (int i = 0; i < DMABUF_MAX_PLANES; i++) dmabuf->fd[i] = -1;
        dmabuf->stride[0] = (uint32_t)stride; dmabuf->fd[0] = ph.fd; return bo;
    }
    VkMemoryDedicatedAllocateInfo ded = VKS(MEMORY_DEDICATED_ALLOCATE_INFO, .image = image );
    VkExportMemoryAllocateInfo ex = VKS(EXPORT_MEMORY_ALLOCATE_INFO, .pNext = &ded, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT );
    VkDeviceMemory memory = VK_NULL_HANDLE; int fd0 = -1;
    if (!alloc_dev_mem(v, req.memoryRequirements.memoryTypeBits, req.memoryRequirements.size, &ex, &memory) ||
            vkBindImageMemory(v->dev, image, memory, 0) != VK_SUCCESS) {
        if (memory) vkFreeMemory(v->dev, memory, NULL);
        vkDestroyImage(v->dev, image, NULL); return NULL;
    }
    VkMemoryGetFdInfoKHR fi = VKS(MEMORY_GET_FD_INFO_KHR, .memory = memory, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT );
    if (v->memory_fd(v->dev, &fi, &fd0) != VK_SUCCESS || fd0 < 0) { vkFreeMemory(v->dev, memory, NULL); vkDestroyImage(v->dev, image, NULL); return NULL; }
    fcntl(fd0, F_SETFD, FD_CLOEXEC);
    *dmabuf = (struct dmabuf_attributes){ .width = width, .height = height, .format = format->format, .n_planes = (int)planes, .modifier = chosen.drmFormatModifier };
    for (int i = 0; i < DMABUF_MAX_PLANES; i++) dmabuf->fd[i] = -1;
    for (uint32_t i = 0; i < planes; i++) {
        VkImageSubresource sub = { .aspectMask = VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT << i };
        VkSubresourceLayout lay = {0};
        vkGetImageSubresourceLayout(v->dev, image, &sub, &lay);
        if (lay.offset > UINT32_MAX || lay.rowPitch == 0 || lay.rowPitch > UINT32_MAX) goto fail_fd;
        dmabuf->offset[i] = (uint32_t)lay.offset; dmabuf->stride[i] = (uint32_t)lay.rowPitch;
        dmabuf->fd[i] = (i == 0) ? fd0 : fcntl(fd0, F_DUPFD_CLOEXEC, 0);
        if (dmabuf->fd[i] < 0) goto fail_fd;
    }
    struct gfx_bo *bo = calloc(1, sizeof(*bo));
    if (!bo) goto fail_fd;
    bo->image = image; bo->memory = memory; return bo;
fail_fd:
    if (dmabuf->fd[0] < 0 && fd0 >= 0) close(fd0);
    dmabuf_attributes_finish(dmabuf); vkFreeMemory(v->dev, memory, NULL); vkDestroyImage(v->dev, image, NULL); return NULL;
}
void gfx_bo_destroy(struct render *r, struct gfx_bo *bo) {
    if (!bo) return;
    struct vk *v = V(r);
    if (v && v->dev && (bo->image || bo->memory)) bury(v, (struct grave){ .image = bo->image, .memory = bo->memory });
    free(bo);
}
static void spare_drain(struct vk *v, bool keep_one) {
    struct chunk *kept = NULL;
    while (v->spare) {
        struct chunk *c = v->spare; v->spare = c->next;
        if (keep_one && !kept && c->size <= CHUNK_MIN) { c->next = NULL; kept = c; }
        else chunk_free(v, c);
    }
    v->spare = kept;
}
void gfx_close(struct render *r) {
    struct vk *v = V(r);
    if (v->dev) {
        tomoe_log(LOG_INFO, "tomoe: vulkan staging chunks %llu (%llu MiB), images %llu, batches %zu, batch waits %llu, levels %llu, imports %llu",
            (unsigned long long)v->chunks_made, (unsigned long long)(v->chunk_bytes >> 20), (unsigned long long)v->images_made,
            v->batch_count, (unsigned long long)v->fence_waits, (unsigned long long)v->levels_made, (unsigned long long)v->imports_made);
        vkDeviceWaitIdle(v->dev); retire(v, true);
        if (v->ts_log) { fclose(v->ts_log); v->ts_log = NULL; }
        staging_free(v); level_pool_drain(v);
        if (v->dummy) { image_free(v->dummy); v->dummy = NULL; }
        graves_sweep(v, true);
        for (size_t i = 0; i < v->batch_count; i++) batch_finish(v, &v->batches[i]);
        spare_drain(v, false);
        for (int i = 0; i < TARGET_FORMATS; i++) {
            for (int p = 0; p < SCENE_PIPES; p++) for (int b = 0; b < BLENDS; b++) VK_DEL(vkDestroyPipeline, v->targets[i].scene[p][b]);
            VK_DEL(vkDestroyPipeline, v->targets[i].lut); VK_DEL(vkDestroyPipeline, v->targets[i].glass);
        }
        for (size_t i = 0; i < v->pool_count; i++) vkDestroyDescriptorPool(v->dev, v->pools[i], NULL);
        for (size_t i = 0; i < v->storage_pool_count; i++) vkDestroyDescriptorPool(v->dev, v->storage_pools[i], NULL);
        VK_DEL(vkDestroyDescriptorPool, v->sampler_pool); VK_DEL(vkDestroyDescriptorPool, v->ubo_pool);
        for (int i = 0; i < 2; i++) VK_DEL(vkDestroySampler, v->samplers[i]);
        yuv_finish(v);
        for (struct gfx_prog *p = v->user_progs; p; p = p->next) {
            for (int i = 0; i < TARGET_FORMATS; i++) VK_DEL(vkDestroyPipeline, p->pipelines[i]);
            VK_DEL(vkDestroyShaderModule, p->frag);
            p->frag = VK_NULL_HANDLE; memset(p->pipelines, 0, sizeof(p->pipelines)); p->v = NULL;
        }
        VkPipeline pipes[4] = { v->down_comp, v->up_comp, v->down, v->up };
        for (int i = 0; i < 4; i++) VK_DEL(vkDestroyPipeline, pipes[i]);
        VkPipelineLayout pl[6] = { v->lut_layout, v->glass_layout, v->user_layout, v->blur_comp_layout, v->blur_layout, v->layout };
        for (int i = 0; i < 6; i++) VK_DEL(vkDestroyPipelineLayout, pl[i]);
        VkDescriptorSetLayout dsl[4] = { v->ubo_layout, v->storage_layout, v->image_layout, v->sampler_layout };
        for (int i = 0; i < 4; i++) VK_DEL(vkDestroyDescriptorSetLayout, dsl[i]);
        VK_DEL(vkDestroyCommandPool, v->command_pool);
        if (!v->lost) pipeline_cache_save(v);
        VK_DEL(vkDestroyPipelineCache, v->pipeline_cache);
        vkDestroyDevice(v->dev, NULL);
    }
    if (v->instance) vkDestroyInstance(v->instance, NULL);
    if (current_vk == v) current_vk = NULL;
    free(v->pipeline_cache_path); free(v->scene.items);
    if (v->pools != v->pools_inline) free(v->pools);
    if (v->storage_pools != v->storage_pools_inline) free(v->storage_pools);
}
size_t gfx_image_count(struct render *r) { return (size_t)wl_list_length(&V(r)->images); }
void gfx_current(struct render *r) { (void)r; }
void gfx_flush(struct render *r) { submit(V(r), false); }
void gfx_upload_trim(struct render *r) {
    struct vk *v = V(r);
    if (v->open && !v->target) submit(v, false);
    level_pool_drain(v);
    if (v->staging.chunk) { staging_free(v);
    if (r->upload) r->upload->stats.trims++; }
    spare_drain(v, false);
}
static void common_trim(struct vk *v, bool idle) {
    struct render *r = &v->base;
    retire(v, false); graves_sweep(v, false); level_pool_drain(v);
    if (v->staging.chunk && !v->staging.fences && (idle || !v->staging.unfenced) && (!r->upload || (upload_idle(r->upload) && !upload_pending(r->upload)))) {
        staging_free(v);
        if (r->upload) { r->upload->resume = UPLOAD_MIN_STAGING; r->upload->stats.trims++; }
    }
    spare_drain(v, !idle);
    if (v->scene.count == 0 && v->scene.cap > SCENE_RESERVE) {
        struct scene_item *shrunk = realloc(v->scene.items, SCENE_RESERVE * sizeof(*shrunk));
        if (shrunk) { v->scene.items = shrunk; v->scene.cap = SCENE_RESERVE; }
    }
}
void gfx_active_trim(struct render *r) { common_trim(V(r), false); heap_trim(); }
bool gfx_idle_trim(struct render *r) {
    struct vk *v = V(r);
    common_trim(v, true);
    for (size_t i = 0; i < v->batch_count; i++) if (v->batches[i].busy) return false;
    if (!v->open && !v->lost && v->command_pool != VK_NULL_HANDLE) {
        vkResetCommandPool(v->dev, v->command_pool, VK_COMMAND_POOL_RESET_RELEASE_RESOURCES_BIT);
        for (size_t i = 0; i < v->batch_count; i++) {
            free(v->batches[i].acquired); v->batches[i].acquired = NULL; v->batches[i].acquired_len = 0; v->batches[i].acquired_cap = 0;
        }
    }
    heap_trim(); return v->graves == NULL;
}
void gfx_finish(struct render *r) { finish(V(r)); }
void gfx_retire(struct render *r) { struct vk *v = V(r); if (!v->dev) return; retire(v, false); if (v->ts_log) fflush(v->ts_log); }
int gfx_fence_export(struct render *r) { struct vk *v = V(r); return v->sync_fd ? submit(v, true) : -1; }
bool gfx_target_prepare(struct render *r, struct buffer *buffer) { struct vk_image *im = import(V(r), buffer); return im && im->target; }
static bool target_bind(struct vk *v, struct buffer *buffer) {
    struct vk_image *im = import(v, buffer);
    if (!im || !im->target) return false;
    if (v->bound && v->bound != im) rendering_end(v);
    v->target = im; return true;
}
bool gfx_target_begin(struct render *r, struct buffer *buffer) {
    struct vk *v = V(r);
    if (!target_bind(v, buffer)) return false;
    v->in_target = true; if (v->open) v->open->is_frame = true; latch(v); return true;
}
void gfx_target_end(struct render *r) { struct vk *v = V(r); rendering_end(v); v->target = NULL; v->in_target = false; }
void gfx_target_viewport(struct render *r, struct buffer *buffer) { target_bind(V(r), buffer); }
void gfx_target_rebind(struct render *r, struct buffer *buffer) { target_bind(V(r), buffer); }
void gfx_state_dirty(struct pass *pass) { (void)pass; }
bool gfx_tex_alpha(const struct texture *texture) { return texture_of((struct texture *)texture)->alpha; }
bool gfx_tex_external(const struct texture *texture) { return texture_of((struct texture *)texture)->external; }
bool gfx_tex_info(const struct texture *texture, bool *external, bool *alpha) {
    const struct vk_texture *t = texture ? texture_of((struct texture *)texture) : NULL;
    if (!t || !t->image) return false;
    if (external) *external = t->external;
    if (alpha) *alpha = t->alpha;
    return true;
}
bool gfx_external_ready(struct render *r) {
    struct vk *v = V(r);
    for (int i = 0; i < YUV_FORMATS; i++) if (v->yuv[i].conversion) return true;
    return false;
}
bool gfx_prog_reads(const struct gfx_prog *p, enum gfx_input input) { return p && !p->builtin && (p->reads & (1u << input)); }
static uint64_t image_bytes(const struct vk_image *im) { return (uint64_t)im->width * (uint64_t)im->height * 4; }
static void level_pool_put(struct vk *v, struct vk_image *im) {
    uint64_t bytes = image_bytes(im);
    if (bytes > LEVEL_POOL_ITEM_MAX) { image_free(im); return; }
    while (v->pooled > 0 && (v->pooled == LEVEL_POOL || v->pooled_bytes + bytes > LEVEL_POOL_MAX_BYTES)) {
        v->pooled_bytes -= image_bytes(v->pool[0]); image_free(v->pool[0]);
        memmove(v->pool, v->pool + 1, sizeof(v->pool[0]) * (size_t)(--v->pooled));
    }
    v->pool[v->pooled++] = im; v->pooled_bytes += bytes;
}
static struct vk_image *level_pool_take(struct vk *v, int w, int h) {
    for (int i = v->pooled - 1; i >= 0; i--) {
        struct vk_image *im = v->pool[i];
        if (im->width != w || im->height != h) continue;
        v->pooled_bytes -= image_bytes(im);
        memmove(v->pool + i, v->pool + i + 1, sizeof(v->pool[0]) * (size_t)(--v->pooled - i)); return im;
    }
    return NULL;
}
static void level_pool_drain(struct vk *v) {
    while (v->pooled > 0) image_free(v->pool[--v->pooled]);
    v->pooled_bytes = 0;
}
bool gfx_level_ensure(struct gfx_level *level, int width, int height) {
    struct vk *v = current_vk;
    if (!v || width < 1 || height < 1) return false;
    struct vk_image *im = level_image(level);
    if (im && level->width == width && level->height == height) return true;
    if (im) level_pool_put(v, im);
    level->token = 0; im = level_pool_take(v, width, height);
    if (!im) {
        VkImageUsageFlags u = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
            (v->compute_blur ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
        im = image_new(v, (VkFormat)LEVEL_FORMAT, width, height, u, true);
    }
    if (!im) { *level = (struct gfx_level){0}; return false; }
    level->token = (uint64_t)(uintptr_t)im; v->levels_made++; level->width = width; level->height = height; return true;
}
void gfx_level_release(struct gfx_level *level) {
    struct vk_image *im = level_image(level);
    if (im && current_vk) level_pool_put(current_vk, im);
    *level = (struct gfx_level){0};
}
static void cmd_copy_img(VkCommandBuffer cb, struct vk_image *s, struct vk_image *d, uint32_t n, const VkImageCopy *r) { vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, n, r); }
static void cmd_blit_img(VkCommandBuffer cb, struct vk_image *s, struct vk_image *d, uint32_t n, const VkImageBlit *r, VkFilter f) { vkCmdBlitImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, n, r, f); }
static bool clip_copy(int *sx, int *sy, int *dx, int *dy, int *w, int *h, const struct vk_image *from, const struct vk_image *to) {
    if (*sx < 0) { *dx -= *sx; *w += *sx; *sx = 0; }
    if (*sy < 0) { *dy -= *sy; *h += *sy; *sy = 0; }
    if (*dx < 0) { *sx -= *dx; *w += *dx; *dx = 0; }
    if (*dy < 0) { *sy -= *dy; *h += *dy; *dy = 0; }
    *w = *sx + *w > from->width ? from->width - *sx : *w; *h = *sy + *h > from->height ? from->height - *sy : *h;
    *w = *dx + *w > to->width ? to->width - *dx : *w; *h = *dy + *h > to->height ? to->height - *dy : *h;
    return *w > 0 && *h > 0;
}
enum { COPY_STACK = 32 };
static bool can_copy_image(const struct vk_image *from, const struct vk_image *to) {
    return from->format == to->format && from->yuv < 0 && to->yuv < 0 && (from->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) && (to->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT);
}
static VkImageCopy copy_region(int sx, int sy, int dx, int dy, int w, int h) {
    return (VkImageCopy){ { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { sx, sy, 0 }, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { dx, dy, 0 }, { (uint32_t)w, (uint32_t)h, 1 } };
}
static VkImageBlit blit_region(int sx0, int sy0, int sx1, int sy1, int dx0, int dy0, int dx1, int dy1) {
    return (VkImageBlit){ { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { { sx0, sy0, 0 }, { sx1, sy1, 1 } },
        { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { { dx0, dy0, 0 }, { dx1, dy1, 1 } } };
}
static bool rects_overlap(const struct rect *rects, int count) {
    for (int i = 0; i < count; i++)
        for (int j = i + 1; j < count; j++)
            if (rects[i].x1 < rects[j].x2 && rects[j].x1 < rects[i].x2 && rects[i].y1 < rects[j].y2 && rects[j].y1 < rects[i].y2) return true;
    return false;
}
static void blit_barrier(struct vk *v, VkCommandBuffer cb) {
    memory_barrier(v, cb, ST_COPY | ST_BLIT, AC_TW, ST_FRAG | ST_COLOR | ST_COPY | ST_BLIT | ST_COMP, AC_SR | AC_CR | AC_CW | AC_TR | AC_TW);
}
static VkCommandBuffer transfer_begin(struct vk *v) {
    struct batch *b = batch(v);
    if (!b) return VK_NULL_HANDLE;
    rendering_end(v); return b->main;
}
static bool transfer_boxes(struct vk *v, VkCommandBuffer cb, struct vk_image *from, struct vk_image *to,
        const struct box *boxes, int count, int sx_off, int sy_off, int dx_off, int dy_off, bool allow_blit) {
    bool direct = can_copy_image(from, to);
    if (!direct && !allow_blit) return false;
    struct rect cstack[COPY_STACK];
    struct rect *clipped = count > COPY_STACK ? malloc((size_t)count * sizeof(*clipped)) : cstack;
    int kept = 0;
    for (int i = 0; clipped && i < count; i++) {
        int sx = boxes[i].x - sx_off, sy = boxes[i].y - sy_off;
        int dx = boxes[i].x - dx_off, dy = boxes[i].y - dy_off; int w = boxes[i].width, h = boxes[i].height;
        if (clip_copy(&sx, &sy, &dx, &dy, &w, &h, from, to)) clipped[kept++] = (struct rect){ dx, dy, dx + w, dy + h };
    }
    struct region merged;
    bool use_merged = kept > 1 && rects_overlap(clipped, kept); const struct rect *rects = clipped; int rcount = kept;
    if (use_merged) {
        region_init(&merged);
        for (int i = 0; i < kept; i++)
            region_union_rect(&merged, &merged, clipped[i].x1, clipped[i].y1, (uint32_t)(clipped[i].x2 - clipped[i].x1), (uint32_t)(clipped[i].y2 - clipped[i].y1));
        rects = region_rectangles(&merged, &rcount);
    }
    int ox = dx_off - sx_off, oy = dy_off - sy_off; VkImageCopy copies[COPY_STACK]; VkImageBlit blits[COPY_STACK];
    uint32_t q = 0; bool done = false;
    for (int i = 0; i < rcount; i++) {
        int dx = rects[i].x1, dy = rects[i].y1, w = rects[i].x2 - dx, h = rects[i].y2 - dy;
        if (direct) {
            copies[q++] = copy_region(dx + ox, dy + oy, dx, dy, w, h);
            if (q == COPY_STACK) { cmd_copy_img(cb, from, to, q, copies); q = 0; done = true; }
        } else {
            blits[q++] = blit_region(dx + ox, dy + oy, dx + ox + w, dy + oy + h, dx, dy, dx + w, dy + h);
            if (q == COPY_STACK) { cmd_blit_img(cb, from, to, q, blits, VK_FILTER_NEAREST); q = 0; done = true; }
        }
    }
    if (q) {
        if (direct) cmd_copy_img(cb, from, to, q, copies);
        else cmd_blit_img(cb, from, to, q, blits, VK_FILTER_NEAREST);
        done = true;
    }
    if (use_merged) region_fini(&merged);
    if (clipped != cstack) free(clipped);
    if (done) blit_barrier(v, cb);
    return done;
}
bool gfx_buffer_copy(struct pass *pass, struct buffer *src, const struct region *region) {
    struct vk *v = pass ? V(pass->r) : NULL;
    if (!v || !src || !pass->buffer || src == pass->buffer || !region) return false;
    struct vk_image *from = import(v, src), *to = import(v, pass->buffer);
    if (!from || !to || from == to || from->width != to->width || from->height != to->height || from->format != to->format || from->drm_format != to->drm_format ||
            (from->owned && !from->used) || !can_copy_image(from, to)) return false;
    pass_flush(pass);
    if (!image_use(v, from) || !image_use_write(v, to)) return false;
    VkCommandBuffer cb = transfer_begin(v);
    if (!cb) return false;
    struct batch *b = v->open;
    if (!from->foreign || from->written == b->serial) stage_barrier(cb, ST_COLOR | ST_COPY | ST_BLIT, AC_CW | AC_TW, ST_COPY, AC_TR);
    int count = 0; const struct rect *rects = region_rectangles((struct region *)region, &count);
    VkImageCopy copies[COPY_STACK]; uint32_t q = 0; bool copied = false, covers = false;
    for (int i = 0; i < count; i++) {
        int x1, y1, x2, y2;
        if (!clamp_rect(rects[i], to->width, to->height, &x1, &y1, &x2, &y2)) continue;
        if (x1 == 0 && y1 == 0 && x2 == to->width && y2 == to->height) covers = true;
        copies[q++] = copy_region(x1, y1, x1, y1, x2 - x1, y2 - y1);
        if (q == COPY_STACK) { cmd_copy_img(cb, from, to, q, copies); q = 0; copied = true; }
    }
    if (q) { cmd_copy_img(cb, from, to, q, copies); copied = true; }
    if (copied) {
        to->written = b->serial;
        if (covers) to->alpha_one = from->alpha_one;
        else if (!from->alpha_one) to->alpha_one = false;
        full_barrier(v, cb);
    }
    return true;
}
void gfx_level_blit(const struct gfx_level *from, const struct gfx_level *to, const struct box *samples, int count, int sx, int sy, int dx, int dy) {
    struct vk *v = current_vk;
    struct vk_image *a = level_image(from), *b = level_image(to);
    if (!v || !a || !b || count <= 0 || (a == b && sx == dx && sy == dy)) return;
    VkCommandBuffer cb = transfer_begin(v);
    if (cb) transfer_boxes(v, cb, a, b, samples, count, sx, sy, dx, dy, false);
}
bool gfx_level_spill(const struct gfx_level *from, struct gfx_level *to, int width, int height, const struct box *samples, int count, int dx, int dy) {
    bool ok = gfx_level_ensure(to, width, height);
    if (ok) gfx_level_blit(from, to, samples, count, 0, 0, dx, dy);
    else gfx_level_release(to);
    return ok;
}
void gfx_blur_copy_in(struct render *r, struct buffer *buffer, struct gfx_level *level, struct box grown, const struct rect *copy, int copies, int shrink) {
    struct vk *v = V(r); struct vk_image *source = import(v, buffer), *dest = level_image(level);
    if (!source || !dest || copies <= 0 || !image_use(v, source)) return;
    VkCommandBuffer cb = transfer_begin(v);
    if (!cb) return;
    bool direct = !shrink && can_copy_image(source, dest), copied = false;
    VkFilter filter = shrink ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkImageCopy cr[COPY_STACK]; VkImageBlit br[COPY_STACK]; uint32_t n = 0;
    for (int i = 0; i < copies; i++) {
        int dx0 = copy[i].x1, dy0 = copy[i].y1, dx1 = copy[i].x2, dy1 = copy[i].y2;
        int sx0 = grown.x + (dx0 << shrink), sy0 = grown.y + (dy0 << shrink);
        int sx1 = grown.x + (dx1 << shrink), sy1 = grown.y + (dy1 << shrink), w = dx1 - dx0, h = dy1 - dy0;
        if (shrink) {
            if (sx0 < 0 || sy0 < 0 || sx1 > source->width || sy1 > source->height ||
                dx0 < 0 || dy0 < 0 || dx1 > dest->width || dy1 > dest->height || w <= 0 || h <= 0) continue;
        } else {
            if (!clip_copy(&sx0, &sy0, &dx0, &dy0, &w, &h, source, dest)) continue;
            sx1 = sx0 + w; sy1 = sy0 + h; dx1 = dx0 + w; dy1 = dy0 + h;
        }
        if (direct) cr[n++] = copy_region(sx0, sy0, dx0, dy0, w, h);
        else br[n++] = blit_region(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1);
        if (n == COPY_STACK) {
            if (direct) cmd_copy_img(cb, source, dest, n, cr);
            else cmd_blit_img(cb, source, dest, n, br, filter);
            n = 0; copied = true;
        }
    }
    if (n) {
        if (direct) cmd_copy_img(cb, source, dest, n, cr);
        else cmd_blit_img(cb, source, dest, n, br, filter);
        copied = true;
    }
    if (copied) blit_barrier(v, cb);
}
static void sample_pass(struct vk *v, VkPipeline pipeline, struct vk_image *from, struct vk_image *to, double offset, const struct region *where, float grain,
        float vibrancy, VkPipelineStageFlags2 src_stage, VkPipelineStageFlags2 dst_stage,
        VkAccessFlags2 dst_access) {
    int count = 0; const struct rect *rects = region_rectangles(where, &count);
    if (!count || !from->set) return;
    int32_t x1 = to->width, y1 = to->height, x2 = 0, y2 = 0; int valid = 0;
    for (int i = 0; i < count; i++) {
        int rx1, ry1, rx2, ry2;
        if (!clamp_rect(rects[i], to->width, to->height, &rx1, &ry1, &rx2, &ry2)) continue;
        x1 = rx1 < x1 ? rx1 : x1; y1 = ry1 < y1 ? ry1 : y1; x2 = rx2 > x2 ? rx2 : x2; y2 = ry2 > y2 ? ry2 : y2;
        valid++;
    }
    if (!valid) return;
    VkRect2D area = { { x1, y1 }, { (uint32_t)(x2 - x1), (uint32_t)(y2 - y1) } };
    if (!rendering_begin_area(v, to, area, valid == 1 ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD, NULL)) return;
    VkCommandBuffer cb = v->open->main; vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    VkDescriptorSet sets[2] = { from->set, v->sampler_sets[0] };
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, v->blur_layout, 0, 2, sets, 0, NULL);
    struct blur_push push = { { 0.5f / (float)to->width, 0.5f / (float)to->height }, (float)offset, grain, vibrancy };
    vkCmdPushConstants(cb, v->blur_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push); v->base.gl_calls += 3;
    for (int i = 0; i < count; i++) {
        int rx1, ry1, rx2, ry2;
        if (!clamp_rect(rects[i], to->width, to->height, &rx1, &ry1, &rx2, &ry2)) continue;
        VkRect2D sc = { { rx1, ry1 }, { (uint32_t)(rx2 - rx1), (uint32_t)(ry2 - ry1) } };
        vkCmdSetScissor(cb, 0, 1, &sc); vkCmdDraw(cb, 4, 1, 0, 0); v->base.gl_calls += 2;
    }
    rendering_close(v); memory_barrier(v, cb, src_stage, AC_CW, dst_stage, dst_access);
}
static bool blur_compute_dispatch(struct vk *v, VkCommandBuffer cb, struct vk_image *from,
        struct vk_image *to, const struct box *sub, double offset, const struct region *region,
        float grain, float vibrancy) {
    int count = 0; const struct rect *rects = region_rectangles(region, &count);
    if (!count || !from->set || !to->storage_set || !image_use(v, from) || !image_use(v, to)) return false;
    VkDescriptorSet sets[3] = { from->set, v->sampler_sets[0], to->storage_set };
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, v->blur_comp_layout, 0, 3, sets, 0, NULL);
    struct blur_comp_push push = { .offset = (float)offset, .grain = grain, .vibrancy = vibrancy };
    if (sub) {
        float fw = (float)from->width, fh = (float)from->height; push.uv_step[0] = (float)sub->width / (fw * (float)to->width);
        push.uv_step[1] = (float)sub->height / (fh * (float)to->height);
        push.uv_origin[0] = (float)sub->x / fw + 0.5f * push.uv_step[0];
        push.uv_origin[1] = (float)sub->y / fh + 0.5f * push.uv_step[1];
        push.half_pixel[0] = 0.5f * push.uv_step[0]; push.half_pixel[1] = 0.5f * push.uv_step[1];
        push.uv_min[0] = ((float)sub->x + 0.5f) / fw; push.uv_min[1] = ((float)sub->y + 0.5f) / fh;
        push.uv_max[0] = ((float)(sub->x + sub->width) - 0.5f) / fw; push.uv_max[1] = ((float)(sub->y + sub->height) - 0.5f) / fh;
    } else {
        push.uv_step[0] = 1.0f / (float)to->width; push.uv_step[1] = 1.0f / (float)to->height;
        push.uv_origin[0] = push.half_pixel[0] = 0.5f * push.uv_step[0];
        push.uv_origin[1] = push.half_pixel[1] = 0.5f * push.uv_step[1]; push.uv_max[0] = push.uv_max[1] = 1.0f;
    }
    v->base.gl_calls++; bool dispatched = false;
    for (int i = 0; i < count; i++) {
        int x1, y1, x2, y2;
        if (!clamp_rect(rects[i], to->width, to->height, &x1, &y1, &x2, &y2)) continue;
        push.rect_off[0] = x1; push.rect_off[1] = y1; push.rect_end[0] = x2; push.rect_end[1] = y2;
        vkCmdPushConstants(cb, v->blur_comp_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
        vkCmdDispatch(cb, (uint32_t)((x2 - x1 + 7) / 8), (uint32_t)((y2 - y1 + 7) / 8), 1); v->base.gl_calls += 2; dispatched = true;
    }
    return dispatched;
}
static bool blur_compute_passes(struct vk *v, struct vk_image *direct_src, const struct box *grown, struct gfx_level *const *levels, int passes, double offset, const struct region *down, const struct region *up, float noise, float vibrancy) {
    if (!v->compute_blur || !v->blur_comp_layout) return false;
    if (!v->down_comp) v->down_comp = compute_pipeline_make(v, SPV(down_comp), v->blur_comp_layout);
    if (!v->up_comp) v->up_comp = compute_pipeline_make(v, SPV(up_comp), v->blur_comp_layout);
    if (!v->down_comp || !v->up_comp) return false;
    if (direct_src && (!direct_src->set || !image_use(v, direct_src))) return false;
    for (int i = 0; i <= passes; i++) {
        struct vk_image *img = level_image(levels[i]);
        if (!img || !img->storage_set || !img->set) return false;
    }
    struct batch *b = batch(v);
    if (!b) return false;
    rendering_close(v); VkCommandBuffer cb = b->main;
    memory_barrier(v, cb, ST_COLOR | ST_FRAG | ST_COMP | ST_COPY | ST_BLIT | ST_CLEAR, AC_CW | AC_TW | AC_SW, ST_COMP, AC_SR | AC_SW);
    bool ran = false; vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, v->down_comp); v->base.gl_calls++;
    for (int i = 1; i <= passes; i++) {
        struct vk_image *from = (i == 1 && direct_src) ? direct_src : level_image(levels[i - 1]), *to = level_image(levels[i]);
        if (from && to && blur_compute_dispatch(v, cb, from, to, (i == 1 && direct_src) ? grown : NULL, offset, &down[i], 0, 1)) {
            ran = true; memory_barrier(v, cb, ST_COMP, AC_SW, ST_COMP, AC_SR | AC_SW);
        }
    }
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, v->up_comp); v->base.gl_calls++;
    for (int i = passes - 1; i >= 0; i--) {
        struct vk_image *from = level_image(levels[i + 1]), *to = level_image(levels[i]);
        if (from && to && blur_compute_dispatch(v, cb, from, to, NULL, offset, &up[i], i ? 0 : noise, i ? 1 : vibrancy)) {
            ran = true;
            if (i > 0) memory_barrier(v, cb, ST_COMP, AC_SW, ST_COMP, AC_SR | AC_SW);
        }
    }
    if (ran) memory_barrier(v, cb, ST_COMP, AC_SW, ST_FRAG | ST_COLOR | ST_COPY | ST_BLIT | ST_COMP, AC_SR | AC_CR | AC_CW | AC_TR | AC_TW | AC_SW);
    return true;
}
bool gfx_blur_direct(struct render *r, struct buffer *buffer, struct box grown, int shrink,
        struct gfx_level *const *levels, int passes, double offset, const struct region *down,
        const struct region *up, float noise, float vibrancy) {
    struct vk *v = V(r);
    struct vk_image *src = (!shrink && v->compute_blur) ? import(v, buffer) : NULL;
    return src && blur_compute_passes(v, src, &grown, levels, passes, offset, down, up, noise, vibrancy);
}
void gfx_blur_passes(struct render *r, struct gfx_level *const *levels, int passes, double offset,
        const struct region *down, const struct region *up, float noise, float vibrancy) {
    struct vk *v = V(r);
    if (v->compute_blur && blur_compute_passes(v, NULL, NULL, levels, passes, offset, down, up, noise, vibrancy)) return;
    if (!v->down && v->blur_layout) v->down = pipeline_make(v, (VkFormat)LEVEL_FORMAT, 0, SPV(blur_vert), SPV(down_frag), v->blur_layout, VLAYOUT_NONE);
    if (!v->up && v->blur_layout) v->up = pipeline_make(v, (VkFormat)LEVEL_FORMAT, 0, SPV(blur_vert), SPV(up_frag), v->blur_layout, VLAYOUT_NONE);
    if (!v->down || !v->up) return;
    VkPipelineStageFlags2 color = ST_COLOR, frag = ST_FRAG, both = frag | color; VkAccessFlags2 sample = AC_SR, attach = AC_CR | AC_CW;
    for (int i = 1; i <= passes; i++) {
        struct vk_image *from = level_image(levels[i - 1]), *to = level_image(levels[i]);
        if (from && to) sample_pass(v, v->down, from, to, offset, &down[i], 0, 1,
            i < passes ? color : both, i < passes ? frag : both, i < passes ? sample : (sample | attach));
    }
    for (int i = passes - 1; i >= 0; i--) {
        struct vk_image *from = level_image(levels[i + 1]), *to = level_image(levels[i]);
        if (from && to) sample_pass(v, v->up, from, to, offset, &up[i], i ? 0 : noise, i ? 1 : vibrancy, both, i ? both : (both | ST_BLIT | ST_COPY),
            i ? (sample | attach) : (sample | attach | AC_TR | AC_TW));
    }
}
void gfx_backdrop_grab(struct render *r, struct buffer *buffer, const struct gfx_level *level,
        struct box need, const struct box *shown, int shown_count, const struct box *clear, int count) {
    struct vk *v = V(r);
    struct vk_image *source = import(v, buffer), *dest = level_image(level);
    if (!source || !dest || !image_use(v, source)) return;
    bool any = false, full = false;
    for (int i = 0; i < count; i++) {
        if (box_empty(&clear[i])) continue;
        any = true;
        if (clear[i].x <= 0 && clear[i].y <= 0 && clear[i].x + clear[i].width >= dest->width && clear[i].y + clear[i].height >= dest->height) full = true;
    }
    static const VkClearColorValue clear_color = {{ 0, 0, 0, 1 }};
    if (full && !(v->rendering && v->bound == dest)) {
        if (rendering_begin_op(v, dest, VK_ATTACHMENT_LOAD_OP_CLEAR, clear_color.float32)) rendering_end(v);
    } else if (any && rendering_begin(v, dest)) {
        for (int i = 0; i < count; i++) {
            if (box_empty(&clear[i])) continue;
            int x1, y1, x2, y2;
            if (!clamp_rect((struct rect){ clear[i].x, clear[i].y, clear[i].x + clear[i].width, clear[i].y + clear[i].height }, dest->width, dest->height, &x1, &y1, &x2, &y2)) continue;
            VkClearAttachment att = { VK_IMAGE_ASPECT_COLOR_BIT, 0, { .color = clear_color } };
            VkClearRect rect = { { { x1, y1 }, { (uint32_t)(x2 - x1), (uint32_t)(y2 - y1) } }, 0, 1 };
            vkCmdClearAttachments(v->open->main, 1, &att, 1, &rect);
        }
    }
    if (shown && shown_count > 0) {
        VkCommandBuffer cb = transfer_begin(v);
        if (cb) transfer_boxes(v, cb, source, dest, shown, shown_count, 0, 0, need.x, need.y, true);
    }
    rendering_end(v);
}
static VkPipeline user_pipeline(struct vk *v, struct gfx_prog *p, VkFormat format) {
    int slot = -1;
    for (int i = 0; i < TARGET_FORMATS; i++) {
        if (p->pipelines[i] && p->formats[i] == format) return p->pipelines[i];
        if (!p->pipelines[i] && slot < 0) slot = i;
    }
    if (slot < 0) return VK_NULL_HANDLE;
    p->pipelines[slot] = pipeline_make(v, format, p->opaque ? 0 : 1, SPV(quad_local_vert), (struct spv_blob){ p->code, p->words * 4 }, v->user_layout, VLAYOUT_LOCAL);
    p->formats[slot] = format;
    if (!p->pipelines[slot]) tomoe_log(LOG_ERROR, "tomoe: vulkan cannot build a user shader pipeline");
    heap_trim(); return p->pipelines[slot];
}
static VkDescriptorSet chunk_ubo(struct vk *v, struct chunk *c) {
    if (c->ubo) return c->ubo;
    if (!desc_alloc(v, v->ubo_pool, v->ubo_layout, &c->ubo)) {
        for (struct chunk *s = v->spare; s; s = s->next) if (s->ubo) { vkFreeDescriptorSets(v->dev, v->ubo_pool, 1, &s->ubo); s->ubo = VK_NULL_HANDLE; }
        if (!desc_alloc(v, v->ubo_pool, v->ubo_layout, &c->ubo)) {
            tomoe_log(LOG_ERROR, "tomoe: vulkan ran out of user shader uniform sets"); return VK_NULL_HANDLE;
        }
    }
    VkDescriptorBufferInfo bi = { c->buffer, 0, sizeof(struct user_uniforms) };
    VkWriteDescriptorSet w = VKS(WRITE_DESCRIPTOR_SET, .dstSet = c->ubo,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi );
    vkUpdateDescriptorSets(v->dev, 1, &w, 0, NULL); return c->ubo;
}
static void ubo_copy_pad(void *dst, const void *src, int count, int cap, size_t elem) {
    int n = count < 0 ? 0 : count > cap ? cap : count;
    if (n && src) memcpy(dst, src, (size_t)n * elem);
    if (n < cap) memset((unsigned char *)dst + (size_t)n * elem, 0, (size_t)(cap - n) * elem);
}
static void user_uniforms_fill(struct user_uniforms *u, const struct gfx_shader_params *sp, uint32_t reads) {
    memset(u, 0, offsetof(struct user_uniforms, trail)); u->mouse[0] = (float)sp->mouse_x; u->mouse[1] = (float)sp->mouse_y;
    if (sp->marks_box) memcpy(u->marks_box, sp->marks_box, sizeof(u->marks_box));
    if (sp->beneath) memcpy(u->beneath_box, sp->beneath_box, sizeof(u->beneath_box));
    if (sp->frost && sp->frost->width > 0 && sp->frost->height > 0) {
        u->frost_box[0] = (float)-sp->box.x; u->frost_box[1] = (float)(sp->box.y + sp->box.height);
        u->frost_box[2] = (float)(1.0 / (double)(sp->frost->width << 1));
        u->frost_box[3] = (float)(-1.0 / (double)(sp->frost->height << 1));
    }
    u->resolution[0] = (float)sp->box.width; u->resolution[1] = (float)sp->box.height; u->resolution[2] = 1;
    u->time = (float)sp->time; u->frame = sp->frame; u->trail_count = sp->trail_count; u->window_count = sp->window_count;
    if (reads & (1u << GFX_IN_TRAIL)) ubo_copy_pad(u->trail, sp->trail, sp->trail_count, POINTER_TRAIL, sizeof(u->trail[0]));
    if (reads & (1u << GFX_IN_DATA)) ubo_copy_pad(u->data, sp->data, sp->data_count, SHADER_DATA, sizeof(float));
    if (reads & (1u << GFX_IN_WINDOWS)) ubo_copy_pad(u->windows, sp->windows, sp->window_count, SHADER_WINDOWS, sizeof(u->windows[0]));
    if (reads & (1u << GFX_IN_SELECTION)) ubo_copy_pad(u->selection, sp->selection, sp->selection ? 1 : 0, 1, sizeof(u->selection));
}
void gfx_shader_draw(struct pass *pass, struct gfx_prog *p, const struct gfx_shader_params *sp, const float pos[8], const float local[8]) {
    struct vk *v = V(pass->r); struct render *r = pass->r;
    struct rect qbox; VkRect2D area; int valid_rects = 0; bool covers_area = false;
    if (!p || p->builtin || p->v != v || !v->user_layout || !v->target || !v->dummy ||
            !quad_clip_area(pass, v->target, pass->clip, pos, &qbox, &area, &valid_rects, &covers_area)) return;
    VkPipeline pipe = user_pipeline(v, p, v->target->format);
    if (!pipe) return;
    struct vk_image *beneath = sp->beneath ? level_image(sp->beneath) : NULL;
    struct vk_image *frost = sp->frost && sp->frost_ok ? level_image(sp->frost) : NULL;
    struct vk_image *marks = NULL;
    if (sp->marks && (p->reads & (1u << GFX_IN_MARKS))) {
        struct vk_texture *t = texture_of(sp->marks);
        if (t->image && t->image->set && image_use(v, t->image)) marks = t->image;
    }
    pass_flush(pass);
    struct chunk *chunk; VkDeviceSize uoff, voff; VkBuffer vbuf;
    struct user_uniforms *u = stage_alloc_in(v, sizeof(*u), v->ubo_align, &chunk, &uoff);
    if (!u) return;
    user_uniforms_fill(u, sp, p->reads); VkDescriptorSet ubo = chunk_ubo(v, chunk);
    struct quad_local_in *in = stage_alloc(v, sizeof(*in), &vbuf, &voff);
    bool fresh = !(v->rendering && v->bound == v->target);
    VkAttachmentLoadOp load_op = (fresh && p->opaque && covers_area) ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
    if (!ubo || !in || !rendering_begin_area(v, v->target, area, load_op, NULL)) return;
    if (fresh && p->opaque && covers_area && !area.offset.x && !area.offset.y &&
            area.extent.width == (uint32_t)v->target->width && area.extent.height == (uint32_t)v->target->height)
        v->target->alpha_one = true;
    memcpy(in->pos, pos, sizeof(in->pos)); memcpy(in->local, local, sizeof(in->local));
    VkCommandBuffer cb = v->open->main; vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkDescriptorSet sets[USER_SETS] = { ubo, v->sampler_sets[0], beneath && beneath->set ? beneath->set : v->dummy->set,
        marks ? marks->set : v->dummy->set, frost && frost->set ? frost->set : v->dummy->set };
    uint32_t dyn = (uint32_t)uoff;
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, v->user_layout, 0, USER_SETS, sets, 1, &dyn);
    vkCmdBindVertexBuffers(cb, 0, 1, &vbuf, &voff); r->gl_calls += 4; draw_clipped_quad(pass, cb, pass->clip, &qbox, true);
}
void gfx_glass_draw(struct pass *pass, struct gfx_prog *p, struct texture *map, const struct gfx_level *glass, struct box grown, struct fbox box, double bend,
        const float pos[8], const float local[8]) {
    struct vk *v = V(pass->r); struct render *r = pass->r;
    struct vk_texture *lens = texture_of(map); struct vk_image *beneath = level_image(glass);
    struct rect qbox; VkRect2D area;
    if (!p || !v->target || !lens->image || !lens->image->set || !beneath || !beneath->set || grown.width < 1 || grown.height < 1 ||
            !quad_clip_area(pass, v->target, pass->clip, pos, &qbox, &area, NULL, NULL)) return;
    struct target_pipelines *pipes = pipelines_for(v, v->target->format);
    VkPipeline gpipe = pipes ? glass_pipeline(v, pipes) : VK_NULL_HANDLE;
    if (!gpipe || !image_use(v, lens->image)) return;
    pass_flush(pass); VkBuffer vbuf; VkDeviceSize voff;
    struct quad_local_in *in = stage_alloc(v, sizeof(*in), &vbuf, &voff);
    if (!in || !rendering_begin_area(v, v->target, area, VK_ATTACHMENT_LOAD_OP_LOAD, NULL)) return;
    memcpy(in->pos, pos, sizeof(in->pos)); memcpy(in->local, local, sizeof(in->local));
    struct glass_push push = {
        { (float)grown.x, (float)grown.y, 1.0f / (float)grown.width, 1.0f / (float)grown.height },
        { (float)box.width, (float)box.height }, (float)bend };
    VkCommandBuffer cb = v->open->main; vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gpipe);
    VkDescriptorSet sets[4] = { lens->image->set, v->sampler_sets[0], beneath->set, v->sampler_sets[0] };
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, v->glass_layout, 0, 4, sets, 0, NULL);
    vkCmdPushConstants(cb, v->glass_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    vkCmdBindVertexBuffers(cb, 0, 1, &vbuf, &voff); r->gl_calls += 4; draw_clipped_quad(pass, cb, pass->clip, &qbox, true);
}
struct gfx_prog *gfx_glass_program(struct render *r) {
    struct vk *v = V(r);
    if (!v->glass_layout) return NULL;
    v->glass_program.builtin = 1; return &v->glass_program;
}
void gfx_external_draw(struct pass *pass, const struct texture_options *options, bool alpha,
        struct fbox clip, double radius, const float pos[8], const float local[8], const float texcoords[8]) {
    struct vk_texture *t = texture_of(options->texture);
    if (!t->external) return;
    struct ext_push push = { .alpha = options->alpha ? *options->alpha : 1, .opaque = alpha ? 0 : 1,
        .clip = 1, .size = { (float)clip.width, (float)clip.height }, .radius = (float)radius };
    if (options->tint) memcpy(push.tint, options->tint, sizeof(push.tint));
    external_quad(pass, t, pos, local, texcoords, pass->clip, &push);
}
bool gfx_spirv_shaders(struct render *r) { return r && V(r)->user_layout; }
enum {
    SPV_CAP = 17, SPV_CONST = 43, SPV_FN = 54, SPV_PARAM = 55, SPV_FN_END = 56, SPV_CALL = 57,
    SPV_VAR = 59, SPV_LOAD = 61, SPV_STORE = 62, SPV_COPY_MEM = 63, SPV_ACCESS = 65,
    SPV_ACCESS_IB = 66, SPV_PTR_ACCESS = 67, SPV_DECO = 71, SPV_COMP = 80, SPV_DEMOTE = 238, SPV_KILL = 252,
    DECO_BUILTIN = 11, DECO_LOC = 30, DECO_BIND = 33, DECO_SET = 34,
    CLS_UC = 0, CLS_IN = 1, CLS_UNIF = 2, CLS_OUT = 3, CLS_PUSH = 9, CLS_STOR = 12,
};
struct spv_id { int32_t set, binding, location, constant; uint32_t load_src, last_comp; bool builtin, variable, is_f32_one; };
static bool spirv_capability(const uint32_t *code, size_t words, uint32_t cap) {
    for (size_t at = 5; at < words;) {
        uint32_t c = code[at] >> 16, op = code[at] & 0xffff;
        if (!c || at + c > words) return false;
        if (op == SPV_CAP && c == 2 && code[at + 1] == cap) return true;
        at += c;
    }
    return false;
}
static bool spirv_scan(const uint32_t *code, size_t words, uint32_t *reads, bool *opaque_out) {
    if (words < 5 || code[0] != 0x07230203u || code[1] > 0x00010600u || !code[3] || code[3] > (1u << 22)) return false;
    uint32_t bound = code[3];
    struct spv_id *ids = calloc(bound, sizeof(*ids));
    if (!ids) return false;
    for (uint32_t i = 0; i < bound; i++) ids[i] = (struct spv_id){ -1, -1, -1, -1, 0, 0, false, false, false };
    bool ok = true, has_discard = false; uint32_t out_var = 0, out_stores = 0, out_load = 0, out_val = 0, call_fn = 0, call_arg = 0;
    for (int pass = 0; pass < 2 && ok; pass++) {
        for (size_t at = 5; at < words;) {
            uint32_t c = code[at] >> 16, op = code[at] & 0xffff;
            if (!c || at + c > words) { ok = false; break; }
            const uint32_t *w = code + at;
            if (!pass) {
                if (op == SPV_DECO && c >= 3 && w[1] < bound) {
                    if (w[2] == DECO_SET && c >= 4) ids[w[1]].set = (int32_t)w[3];
                    else if (w[2] == DECO_BIND && c >= 4) ids[w[1]].binding = (int32_t)w[3];
                    else if (w[2] == DECO_LOC && c >= 4) ids[w[1]].location = (int32_t)w[3];
                    else if (w[2] == DECO_BUILTIN) ids[w[1]].builtin = true;
                } else if (op == SPV_CONST && c == 4 && w[2] < bound) {
                    ids[w[2]].constant = (int32_t)w[3];
                    if (w[3] == 0x3f800000u) ids[w[2]].is_f32_one = true;
                } else if (op == SPV_VAR && c >= 4 && w[2] < bound) ids[w[2]].variable = true;
                else if (op == SPV_COMP && c >= 4 && w[2] < bound) ids[w[2]].last_comp = w[c - 1];
                else if (op == SPV_LOAD && c >= 4 && w[2] < bound) ids[w[2]].load_src = w[3];
                else if (op == SPV_KILL || op == SPV_DEMOTE) has_discard = true;
            } else {
                if (op == SPV_VAR && c >= 4 && w[2] < bound) {
                    const struct spv_id *id = &ids[w[2]];
                    if (w[3] == CLS_UC || w[3] == CLS_UNIF) { if (id->binding != 0 || id->set < 0 || id->set >= USER_SETS) ok = false; }
                    else if (w[3] == CLS_IN) { if (!id->builtin && id->location != 5) ok = false; }
                    else if (w[3] == CLS_OUT) { if (id->location != 0) ok = false; else out_var = w[2]; }
                    else if (w[3] == CLS_PUSH || w[3] == CLS_STOR) ok = false;
                } else if ((op == SPV_LOAD && c >= 4) || op == SPV_COPY_MEM) {
                    uint32_t ptr = op == SPV_LOAD ? w[3] : c >= 3 ? w[2] : 0;
                    if (ptr < bound && ids[ptr].variable) {
                        static const uint32_t set_bits[5] = { ~0u, 0, 1u << GFX_IN_BENEATH, 1u << GFX_IN_MARKS, 1u << GFX_IN_FROST };
                        if (ids[ptr].set >= 0 && ids[ptr].set < 5) *reads |= set_bits[ids[ptr].set];
                    }
                } else if ((op == SPV_ACCESS || op == SPV_ACCESS_IB || op == SPV_PTR_ACCESS) && c >= 5 && w[3] < bound && ids[w[3]].variable && ids[w[3]].set == 0) {
                    uint32_t idx = op == SPV_PTR_ACCESS ? (c >= 6 ? w[5] : 0) : w[4]; int32_t m = idx < bound ? ids[idx].constant : -1;
                    static const uint32_t mbits[14] = {
                        [TOMOE_VK_MOUSE] = 1u << GFX_IN_MOUSE, [TOMOE_VK_MARKS_BOX] = 1u << GFX_IN_MARKS,
                        [TOMOE_VK_BENEATH_BOX] = 1u << GFX_IN_BENEATH, [TOMOE_VK_FROST_BOX] = 1u << GFX_IN_FROST,
                        [TOMOE_VK_RESOLUTION] = 0, [TOMOE_VK_TIME] = 1u << GFX_IN_TIME, [TOMOE_VK_FRAME] = 1u << GFX_IN_FRAME,
                        [TOMOE_VK_TRAIL_COUNT] = 1u << GFX_IN_TRAIL, [TOMOE_VK_WINDOW_COUNT] = 1u << GFX_IN_WINDOWS,
                        [9] = ~0u, [TOMOE_VK_TRAIL] = 1u << GFX_IN_TRAIL, [TOMOE_VK_DATA] = 1u << GFX_IN_DATA,
                        [TOMOE_VK_WINDOWS] = 1u << GFX_IN_WINDOWS, [TOMOE_VK_SELECTION] = 1u << GFX_IN_SELECTION,
                    };
                    *reads |= (m >= 0 && m < 14) ? mbits[m] : ~0u;
                } else if (op == SPV_STORE && c >= 3 && w[1] == out_var && out_var) {
                    out_stores++; out_val = w[2]; out_load = w[2] < bound ? ids[w[2]].load_src : 0;
                }
            }
            at += c;
        }
    }
    bool opaque = false;
    if (ok && !has_discard && out_var && out_stores == 1) {
        if (out_val < bound && ids[out_val].last_comp < bound && ids[ids[out_val].last_comp].is_f32_one) opaque = true;
        else if (out_load) {
            for (size_t at = 5; at < words; at += code[at] >> 16)
                if ((code[at] & 0xffff) == SPV_CALL && (code[at] >> 16) >= 5)
                    for (uint32_t k = 4; k < (code[at] >> 16); k++) if (code[at + k] == out_load) { call_fn = code[at + 3]; call_arg = k - 4; }
            if (call_fn) {
                bool in_fn = false, all_one = true; uint32_t pcnt = 0, pid = 0, pstores = 0;
                for (size_t at = 5; at < words; at += code[at] >> 16) {
                    uint32_t c = code[at] >> 16, op = code[at] & 0xffff; const uint32_t *w = code + at;
                    if (op == SPV_FN && c >= 3 && w[2] == call_fn) { in_fn = true; pcnt = 0; }
                    else if (in_fn && op == SPV_PARAM && c >= 3) { if (pcnt++ == call_arg) pid = w[2]; }
                    else if (in_fn && op == SPV_FN_END) break;
                    else if (in_fn && pid) {
                        if (op == SPV_STORE && c >= 3 && w[1] == pid) {
                            pstores++; uint32_t lc = w[2] < bound ? ids[w[2]].last_comp : 0;
                            if (!(lc < bound && ids[lc].is_f32_one)) all_one = false;
                        } else if ((op == SPV_ACCESS || op == SPV_ACCESS_IB || op == SPV_PTR_ACCESS) && c >= 4 && w[3] == pid) all_one = false;
                        else if (op == SPV_CALL && c >= 5) for (uint32_t k = 4; k < c; k++) if (w[k] == pid) all_one = false;
                    }
                }
                if (pstores > 0 && all_one) opaque = true;
            }
        }
    }
    if (opaque_out) *opaque_out = opaque;
    free(ids); return ok;
}
struct gfx_prog *gfx_user_shader(struct render *r, const void *bytes, size_t length) {
    struct vk *v = V(r);
    if (!v->user_layout || !bytes || length < 20 || length % 4 || length > (1u << 20)) return NULL;
    size_t words = length / 4; uint64_t hash = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < length; i++) hash = (hash ^ ((const unsigned char *)bytes)[i]) * UINT64_C(0x100000001b3);
    const uint32_t *src = bytes; uint32_t *code = malloc(length);
    if (!code || length < 20) { free(code); return NULL; }
    memcpy(code, src, 20); size_t out = 5;
    for (size_t at = 5; at < words;) {
        uint32_t c = src[at] >> 16, op = src[at] & 0xffff;
        if (!c || at + c > words) { free(code); return NULL; }
        if ((op < 1 || op > 8) && op != 317) { memcpy(code + out, src + at, c * 4); out += c; }
        at += c;
    }
    for (struct gfx_prog *p = v->user_progs; p; p = p->next) {
        if (p->hash != hash || p->words != out || memcmp(p->code, code, out * 4)) continue;
        free(code);
        if (p->refs == INT32_MAX) return NULL;
        p->refs++; return p;
    }
    struct gfx_prog *p = calloc(1, sizeof(*p));
    if (!p) { free(code); return NULL; }
    p->code = code; p->words = out; p->hash = hash;
    if (!spirv_scan(p->code, out, &p->reads, &p->opaque)) {
        tomoe_log(LOG_ERROR, "tomoe: a user shader declares inputs outside the Tomoe interface"); free(code); free(p); return NULL;
    }
    if (!v->demote && spirv_capability(p->code, out, 5379)) {
        tomoe_log(LOG_ERROR, "tomoe: a user shader discards, and this device cannot demote helper invocations");
        free(code); free(p); return NULL;
    }
    p->v = v; p->refs = 1; p->next = v->user_progs; v->user_progs = p; return p;
}
void render_shader_destroy(struct gfx_prog *program) {
    if (!program || program->builtin || --program->refs > 0) return;
    struct vk *v = program->v;
    if (v) {
        struct gfx_prog **link = &v->user_progs;
        while (*link && *link != program) link = &(*link)->next;
        if (*link) *link = program->next;
        struct grave g = { .module = program->frag };
        memcpy(g.pipelines, program->pipelines, sizeof(g.pipelines)); bury(v, g);
    }
    free(program->code); free(program);
}
int tomoe_warm_shaders(const char *node, const char *directory, const char *marker, const char *name) {
    (void)node; (void)directory; (void)marker; (void)name; return 0;
}
