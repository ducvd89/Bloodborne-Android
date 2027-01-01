// SPDX-License-Identifier: GPL-2.0-or-later
// The guard against trails (scene_moved.comp) and GSR 2 with it, on a real Vulkan device (MoltenVK on the Mac; no window):
// a scene traced here pixel by pixel, a box moving by itself in front of a wall, the camera still or moving, and the
// game's own chain: camera_motion.comp, scene_moved.comp, gsr2_convert.comp, gsr2_upscale.comp.
// Run: tests/run_scene_moved.sh
#undef NDEBUG
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <string>
#include <vector>
#include <vulkan/vulkan.h>

#define VK(x) do { const VkResult r = (x); if (r != VK_SUCCESS) { std::printf("%s: %d\n", #x, r); std::exit(1); } } while (0)

static VkDevice dev;
static VkPhysicalDevice phys;
static VkQueue queue;
static VkCommandPool pool;
static PFN_vkCmdPushDescriptorSetKHR push_set;
static VkSampler nearest_s, linear_s;

static uint32_t MemoryType(uint32_t bits, VkMemoryPropertyFlags flags) {
    VkPhysicalDeviceMemoryProperties p;
    vkGetPhysicalDeviceMemoryProperties(phys, &p);
    for (uint32_t i = 0; i < p.memoryTypeCount; ++i)
        if (bits >> i & 1 && (p.memoryTypes[i].propertyFlags & flags) == flags) return i;
    std::abort();
}

struct Buffer {
    VkBuffer buffer;
    VkDeviceMemory memory;
    float* mapped;
};
static Buffer MakeBuffer(size_t size) {
    Buffer b{};
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VK(vkCreateBuffer(dev, &bi, nullptr, &b.buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, b.buffer, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size,
                            MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VK(vkAllocateMemory(dev, &ai, nullptr, &b.memory));
    vkBindBufferMemory(dev, b.buffer, b.memory, 0);
    void* p;
    VK(vkMapMemory(dev, b.memory, 0, size, 0, &p));
    b.mapped = static_cast<float*>(p);
    return b;
}

struct Image {
    VkImage image;
    VkImageView view;
    uint32_t w, h;
    VkFormat format;
};

static void Submit(const std::function<void(VkCommandBuffer)>& record) {
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool,
                                   VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmd;
    VK(vkAllocateCommandBuffers(dev, &ai, &cmd));
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VK(vkBeginCommandBuffer(cmd, &begin));
    record(cmd);
    VK(vkEndCommandBuffer(cmd));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    VK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
    VK(vkQueueWaitIdle(queue));
    vkFreeCommandBuffers(dev, pool, 1, &cmd);
}
static void Barrier(VkCommandBuffer cmd) {
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT,
                      VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 1, &b, 0, nullptr, 0, nullptr);
}
static Image MakeImage(VkFormat format, uint32_t w, uint32_t h) {
    Image img{{}, {}, w, h, format};
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent = {w, h, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
               VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VK(vkCreateImage(dev, &ci, nullptr, &img.image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev, img.image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size,
                            MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VkDeviceMemory memory;
    VK(vkAllocateMemory(dev, &ai, nullptr, &memory));
    vkBindImageMemory(dev, img.image, memory, 0);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VK(vkCreateImageView(dev, &vi, nullptr, &img.view));
    Submit([&](VkCommandBuffer cmd) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img.image;
        b.subresourceRange = vi.subresourceRange;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    });
    return img;
}
static void Copy(const Image& img, const Buffer& buf, bool to_image) {
    Submit([&](VkCommandBuffer cmd) {
        VkBufferImageCopy r{};
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.imageExtent = {img.w, img.h, 1};
        if (to_image)
            vkCmdCopyBufferToImage(cmd, buf.buffer, img.image, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        else
            vkCmdCopyImageToBuffer(cmd, img.image, VK_IMAGE_LAYOUT_GENERAL, buf.buffer, 1, &r);
    });
}

/// kinds: one letter a binding: C sampler with image, S image alone, W storage image.
struct Pass {
    VkPipeline pipeline;
    VkPipelineLayout layout;
    std::string kinds;
};
static VkDescriptorType Kind(char c) {
    return c == 'C' ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
         : c == 'S' ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
}
static Pass MakePass(const std::string& path, const std::string& kinds, uint32_t push) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    assert(f);
    std::vector<uint32_t> code(size_t(f.tellg()) / 4);
    f.seekg(0);
    f.read(reinterpret_cast<char*>(code.data()), std::streamsize(code.size() * 4));
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, code.size() * 4, code.data()};
    VkShaderModule module;
    VK(vkCreateShaderModule(dev, &mi, nullptr, &module));
    std::vector<VkDescriptorSetLayoutBinding> b(kinds.size());
    for (uint32_t i = 0; i < b.size(); ++i) b[i] = {i, Kind(kinds[i]), 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo si{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr,
                                       VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, uint32_t(b.size()), b.data()};
    VkDescriptorSetLayout set;
    VK(vkCreateDescriptorSetLayout(dev, &si, nullptr, &set));
    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, push};
    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &set, 1, &range};
    Pass pass{{}, {}, kinds};
    VK(vkCreatePipelineLayout(dev, &li, nullptr, &pass.layout));
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
    ci.layout = pass.layout;
    VK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &pass.pipeline));
    return pass;
}
static void Dispatch(const Pass& pass, std::vector<const Image*> images, const void* push, uint32_t push_size, uint32_t w,
                     uint32_t h, uint32_t linear_mask = 0) {
    assert(images.size() == pass.kinds.size());
    Submit([&](VkCommandBuffer cmd) {
        std::vector<VkDescriptorImageInfo> infos(images.size());
        std::vector<VkWriteDescriptorSet> writes(images.size());
        for (uint32_t i = 0; i < images.size(); ++i) {
            infos[i] = {linear_mask >> i & 1 ? linear_s : nearest_s, images[i]->view, VK_IMAGE_LAYOUT_GENERAL};
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = Kind(pass.kinds[i]);
            writes[i].pImageInfo = &infos[i];
        }
        Barrier(cmd);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pass.pipeline);
        push_set(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pass.layout, 0, uint32_t(writes.size()), writes.data());
        vkCmdPushConstants(cmd, pass.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, push_size, push);
        vkCmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);
        Barrier(cmd);
    });
}

// ---- The scene: a wall at z = 20 with a smooth pattern, sky above it, a still post, a box that moves by itself.
using V3 = std::array<double, 3>;
struct Camera { double yaw = 0, pitch = 0; V3 at{}; }; // view z forward
/// View from world, rows 3x4; and its inverse.
struct Rows { double m[3][4]; };
static Rows Inverse(const Camera& c) {
    const double cy = std::cos(c.yaw), sy = std::sin(c.yaw), cp = std::cos(c.pitch), sp = std::sin(c.pitch);
    return {{{cy, sy * sp, sy * cp, c.at[0]}, {0, cp, -sp, c.at[1]}, {-sy, cy * sp, cy * cp, c.at[2]}}};
}
static Rows View(const Camera& c) {
    const Rows i = Inverse(c);
    Rows v{};
    for (int r = 0; r < 3; ++r) {
        for (int k = 0; k < 3; ++k) v.m[r][k] = i.m[k][r];
        v.m[r][3] = -(i.m[0][r] * c.at[0] + i.m[1][r] * c.at[1] + i.m[2][r] * c.at[2]);
    }
    return v;
}
static Rows Mul(const Rows& a, const Rows& b) {
    Rows o{};
    for (int r = 0; r < 3; ++r)
        for (int k = 0; k < 4; ++k) {
            for (int j = 0; j < 3; ++j) o.m[r][k] += a.m[r][j] * b.m[j][k];
            if (k == 3) o.m[r][k] += a.m[r][3];
        }
    return o;
}
static bool figure = false; ///< the mover has fine detail and vectors of its own (object motion)
constexpr uint32_t W = 320, H = 180, OW = 640, OH = 360;
// As the game's: depth = zs + zo / z; the y scale carries the sign that makes +y go down the screen.
constexpr float PX = 1.42799f, PY = -2.53865f, ZS = 1.00002f, ZO = -0.0500679f;
enum What { Sky, Wall, Post, Mover };
struct Hit { What what; double z; float color[3]; };
static double mover_z = 6;
static Hit Trace(const Camera& c, double box, double px, double py, double w, double h) {
    const Rows inv = Inverse(c);
    const V3 v{(px / w * 2 - 1) / PX, (py / h * 2 - 1) / PY, 1};
    V3 d{};
    for (int r = 0; r < 3; ++r) d[size_t(r)] = inv.m[r][0] * v[0] + inv.m[r][1] * v[1] + inv.m[r][2];
    const auto at = [&](double plane, double& x, double& y) {
        const double t = (plane - c.at[2]) / d[2]; // the view distance, as v's z is 1
        x = c.at[0] + d[0] * t;
        y = c.at[1] + d[1] * t;
        return t;
    };
    double x, y, t = at(mover_z, x, y);
    if (std::abs(x - box) < 0.7 && std::abs(y) < 1.0) {
        if (!figure) return {Mover, t, {0.9f, 0.25f, 0.1f}};
        const double u = x - box; // a figure with fine detail, as a face
        const float d = float(0.30 + 0.12 * std::sin(u * 31) * std::cos(y * 27) + 0.10 * std::sin(u * 11 + y * 17));
        return {Mover, t, {d, d * 0.8f, d * 0.6f}};
    }
    t = at(9, x, y);
    if (std::abs(x - 4.5) < 0.35 && y < 2.5) return {Post, t, {0.1f, 0.5f, 0.2f}};
    t = at(20, x, y);
    if (y > 5.5) return {Sky, 0, {0.5f, 0.6f, 0.8f}};
    const float s = float(0.35 + 0.15 * std::sin(x * 1.3) * std::cos(y * 1.1));
    return {Wall, t, {s, s, s * 1.1f}};
}
static float Halton(int i, int b) {
    float f = 1, r = 0;
    for (; i > 0; i /= b) r += (f /= float(b)) * float(i % b);
    return r;
}

struct Passes { Pass motion, moved, convert, upscale; };
struct Options {
    bool camera = false, guard = true;
    double speed = 0.12;
    double ahead = 0;    ///< the mover runs away this far a frame and the camera follows it
    bool figure = false;
};
struct Result {
    int revealed = 0, found = 0; ///< pixels the mover has just left whole, and those of them marked
    int wrong = 0;               ///< marked with nothing nearer there last frame (camera still)
    int whole = 0, lost = 0;     ///< the mover's own pixels, and those of them marked
    double inside = 0, rim = 0;  ///< colour error on the mover, and at its outline
    double trail = 0, still = 0; ///< colour error where the mover was in the last frames, and elsewhere
};
static Camera CameraAt(const Options& o, int f) {
    if (!o.camera) return {0, 0, {0, 0, o.ahead * f}};
    return {0.10 * std::sin(f * 0.11), 0.06 * std::sin(f * 0.17 + 1), {0.04 * f - 0.6, 0.3 * std::sin(f * 0.09), 0.02 * f}};
}
static double BoxAt(const Options& o, int f) { return (o.ahead > 0 ? -1.0 : -2.5) + o.speed * f; }

static Result Run(const Passes& p, const Options& o) {
    Image color = MakeImage(VK_FORMAT_R32G32B32A32_SFLOAT, W, H), depth = MakeImage(VK_FORMAT_R32_SFLOAT, W, H);
    Image motion = MakeImage(VK_FORMAT_R16G16_SFLOAT, W, H), moved = MakeImage(VK_FORMAT_R8_UNORM, W, H);
    Image dist[2] = {MakeImage(VK_FORMAT_R32_SFLOAT, W, H), MakeImage(VK_FORMAT_R32_SFLOAT, W, H)};
    Image mdc = MakeImage(VK_FORMAT_R16G16B16A16_SFLOAT, W, H), ycc = MakeImage(VK_FORMAT_R32_UINT, W, H);
    Image hist[2] = {MakeImage(VK_FORMAT_R16G16B16A16_SFLOAT, OW, OH), MakeImage(VK_FORMAT_R16G16B16A16_SFLOAT, OW, OH)};
    Image out = MakeImage(VK_FORMAT_R16G16B16A16_SFLOAT, OW, OH), out32 = MakeImage(VK_FORMAT_R32G32B32A32_SFLOAT, OW, OH);
    Buffer cb = MakeBuffer(W * H * 16), db = MakeBuffer(W * H * 4), mb = MakeBuffer(W * H * 4), ob = MakeBuffer(OW * OH * 16);
    Result r;
    std::array<float, 2> before{};
    double trail_sum = 0, still_sum = 0;
    size_t trail_n = 0, still_n = 0;
    double in_sum = 0, rim_sum = 0;
    size_t in_n = 0, rim_n = 0;
    Image object = MakeImage(VK_FORMAT_R32G32B32A32_SFLOAT, W, H), motion32 = MakeImage(VK_FORMAT_R32G32_SFLOAT, W, H);
    Buffer jb = MakeBuffer(W * H * 16), vb = MakeBuffer(W * H * 8);
    figure = o.figure;
    constexpr int frames = 32;
    for (int f = 0; f < frames; ++f) {
        const std::array<float, 2> jitter{Halton(f % 8 + 1, 2) - 0.5f, Halton(f % 8 + 1, 3) - 0.5f};
        mover_z = 6 + o.ahead * f;
        const Camera cam = CameraAt(o, f), last = CameraAt(o, f ? f - 1 : 0);
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const Hit h = Trace(cam, BoxAt(o, f), x + 0.5 - jitter[0], y + 0.5 - jitter[1], W, H);
                for (int k = 0; k < 3; ++k) cb.mapped[(y * W + x) * 4 + uint32_t(k)] = h.color[k];
                cb.mapped[(y * W + x) * 4 + 3] = 1;
                db.mapped[y * W + x] = h.what == Sky ? 1.0f : float(double(ZS) + double(ZO) / h.z);
            }
        Copy(color, cb, true);
        Copy(depth, db, true);
        const Rows again = Mul(View(last), Inverse(cam));
        struct { float reproject[3][4], proj[4], prev_proj[4], size[2], jitter[2], previous[2]; uint32_t mode; } mp{};
        for (int i = 0; i < 3; ++i)
            for (int k = 0; k < 4; ++k) mp.reproject[i][k] = float(again.m[i][k]);
        const float proj[4] = {PX, PY, ZS, ZO};
        for (int k = 0; k < 4; ++k) mp.proj[k] = mp.prev_proj[k] = proj[k];
        mp.size[0] = W; mp.size[1] = H;
        for (size_t k = 0; k < 2; ++k) mp.jitter[k] = jitter[k], mp.previous[k] = before[k];
        static_assert(sizeof(mp) == 108);
        Dispatch(p.motion, {&depth, &motion, &depth}, &mp, sizeof(mp), W, H);
        if (o.figure && f) { // the draw's own vectors, as camera_motion.comp would take them (the camera does not turn here)
            const auto blit = [&](const Image& from, const Image& to) {
                Submit([&](VkCommandBuffer cmd) {
                    VkImageBlit b{};
                    b.srcSubresource = b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    b.srcOffsets[1] = b.dstOffsets[1] = {int(W), int(H), 1};
                    vkCmdBlitImage(cmd, from.image, VK_IMAGE_LAYOUT_GENERAL, to.image, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
                });
            };
            blit(motion, motion32);
            Copy(motion32, vb, false);
            const double z = mover_z - cam.at[2], before_z = mover_z - o.ahead - last.at[2];
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x) {
                    const double sx = x + 0.5 - jitter[0], sy = y + 0.5 - jitter[1];
                    const bool on = Trace(cam, BoxAt(o, f), sx, sy, W, H).what == Mover;
                    jb.mapped[(y * W + x) * 4 + 2] = on;
                    jb.mapped[(y * W + x) * 4 + 3] = on ? db.mapped[y * W + x] : 0;
                    if (!on) continue;
                    const double vx = (sx / W * 2 - 1) / double(PX) * z - o.speed, vy = (sy / H * 2 - 1) / double(PY) * z;
                    vb.mapped[(y * W + x) * 2] = float((vx * double(PX) / before_z * 0.5 + 0.5) * W - sx);
                    vb.mapped[(y * W + x) * 2 + 1] = float((vy * double(PY) / before_z * 0.5 + 0.5) * H - sy);
                }
            Copy(object, jb, true);
            Copy(motion32, vb, true);
            blit(motion32, motion);
        }
        struct { float proj[4], previous_z[4], jitter[2], previous[2]; uint32_t reset, inputs; } gp{};
        gp.inputs = o.figure && f ? 2 : 0;
        for (int k = 0; k < 4; ++k) gp.proj[k] = proj[k], gp.previous_z[k] = mp.reproject[2][k];
        for (size_t k = 0; k < 2; ++k) gp.jitter[k] = jitter[k], gp.previous[k] = before[k];
        gp.reset = f == 0;
        static_assert(sizeof(gp) == 56);
        Dispatch(p.moved, {&depth, &motion, &dist[(f + 1) & 1], &motion, &moved, &dist[f & 1], &object}, &gp, sizeof(gp), W, H);
        Copy(moved, mb, false);
        const auto* mark = reinterpret_cast<const unsigned char*>(mb.mapped);
        if (f == 0) {
            for (uint32_t i = 0; i < W * H; ++i) assert(mark[i] == 0); // no last frame: nothing marked
        } else {
            for (uint32_t y = 2; y + 2 < H; ++y)
                for (uint32_t x = 2; x + 2 < W; ++x) {
                    // The point now, and all around it in the last frame (the scene itself, without the guard's own sums).
                    const double sx = x + 0.5 - jitter[0], sy = y + 0.5 - jitter[1];
                    const Hit now = Trace(cam, BoxAt(o, f), sx, sy, W, H);
                    if (now.what == Mover) ++r.whole, r.lost += mark[y * W + x] != 0;
                    bool beside = false; // what is right beside something nearer is left for the next frame
                    for (int j = 0; j < 9; ++j) {
                        const What u = Trace(cam, BoxAt(o, f), sx + (j % 3 - 1), sy + (j / 3 - 1), W, H).what;
                        beside |= u == Mover || u == Post;
                    }
                    if (beside && now.what != Mover) continue;
                    if (o.figure) continue; // (only the figure itself is checked there)
                    if (o.camera) { // what the camera's own motion uncovers counts too, so only the sure ones are checked
                        if (now.what != Wall) continue;
                        const double vx = (sx / W * 2 - 1) / double(PX) * now.z, vy = (sy / H * 2 - 1) / double(PY) * now.z;
                        double q[3];
                        for (int i = 0; i < 3; ++i) q[i] = again.m[i][0] * vx + again.m[i][1] * vy + again.m[i][2] * now.z + again.m[i][3];
                        const double lx = (q[0] * double(PX) / q[2] * 0.5 + 0.5) * W, ly = (q[1] * double(PY) / q[2] * 0.5 + 0.5) * H;
                        int near = 0;
                        for (int j = 0; j < 9; ++j) {
                            const What u = Trace(last, BoxAt(o, f - 1), lx + (j % 3 - 1) * 1.6, ly + (j / 3 - 1) * 1.6, W, H).what;
                            near += u == Mover || u == Post;
                        }
                        if (near == 9) ++r.revealed, r.found += mark[y * W + x] == 255;
                        if (near == 0) r.wrong += mark[y * W + x] != 0;
                        continue;
                    }
                    int around = 0;
                    for (int j = 0; j < 9; ++j)
                        around += Trace(last, BoxAt(o, f - 1), sx + (j % 3 - 1) * 1.6, sy + (j / 3 - 1) * 1.6, W, H).what == Mover;
                    if (now.what != Mover && around == 9) ++r.revealed, r.found += mark[y * W + x] == 255;
                    if (around == 0 || now.what == Mover) r.wrong += mark[y * W + x] != 0;
                }
        }
        struct { uint32_t rs[2], ds[2]; float rr[2], dr[2], jitter[2], exposure, fov, lerp; uint32_t same, reset, last; } q{};
        q.rs[0] = W; q.rs[1] = H; q.ds[0] = OW; q.ds[1] = OH;
        q.rr[0] = 1.0f / W; q.rr[1] = 1.0f / H; q.dr[0] = 1.0f / OW; q.dr[1] = 1.0f / OH;
        q.jitter[0] = jitter[0]; q.jitter[1] = jitter[1]; // as RecordGsr2 gives it
        q.exposure = 1; q.fov = 1.0f / -PY * float(W) / float(H); q.lerp = 0.25f; q.same = 1; q.reset = f == 0;
        q.last = o.guard;
        static_assert(sizeof(q) == 64);
        Dispatch(p.convert, {&color, &depth, &motion, &mdc, &ycc, o.guard ? &moved : &motion}, &q, sizeof(q), W, H);
        q.last = 3; // Catmull-Rom, steady
        Dispatch(p.upscale, {&hist[(f + 1) & 1], &mdc, &ycc, &out, &hist[f & 1]}, &q, sizeof(q), OW, OH, 1);
        before = jitter;
        if (f < 12) continue;
        Submit([&](VkCommandBuffer cmd) {
            VkImageBlit b{};
            b.srcSubresource = b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            b.srcOffsets[1] = b.dstOffsets[1] = {int(OW), int(OH), 1};
            vkCmdBlitImage(cmd, out.image, VK_IMAGE_LAYOUT_GENERAL, out32.image, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
        });
        Copy(out32, ob, false);
        for (uint32_t y = 8; y + 8 < OH; ++y)
            for (uint32_t x = 8; x + 8 < OW; ++x) {
                const Hit now = Trace(cam, BoxAt(o, f), x + 0.5, y + 0.5, OW, OH);
                if (now.what == Mover) {
                    bool edge = false;
                    for (int j = 0; j < 9; ++j)
                        edge |= Trace(cam, BoxAt(o, f), x + 0.5 + (j % 3 - 1) * 3, y + 0.5 + (j / 3 - 1) * 3, OW, OH).what != Mover;
                    double e = 0;
                    for (uint32_t k = 0; k < 3; ++k) {
                        const double v = double(ob.mapped[(y * OW + x) * 4 + k]) - double(now.color[k]);
                        e += v * v / 3;
                    }
                    (edge ? rim_sum : in_sum) += e;
                    ++(edge ? rim_n : in_n);
                }
                if (now.what != Wall) continue;
                bool was = false, near = false;
                for (int k = 1; k <= 6 && !was; ++k) was = Trace(cam, BoxAt(o, f - k), x + 0.5, y + 0.5, OW, OH).what == Mover;
                for (int j = 0; j < 9; ++j)
                    near |= Trace(cam, BoxAt(o, f), x + 0.5 + (j % 3 - 1) * 4, y + 0.5 + (j / 3 - 1) * 4, OW, OH).what != Wall;
                if (near) continue; // an edge: softness, not a trail
                double e = 0;
                for (uint32_t k = 0; k < 3; ++k) {
                    const double v = double(ob.mapped[(y * OW + x) * 4 + k]) - double(now.color[k]);
                    e += v * v / 3;
                }
                (was ? trail_sum : still_sum) += e;
                ++(was ? trail_n : still_n);
            }
    }
    r.inside = in_n ? std::sqrt(in_sum / double(in_n)) : 0;
    r.rim = rim_n ? std::sqrt(rim_sum / double(rim_n)) : 0;
    r.trail = trail_n ? std::sqrt(trail_sum / double(trail_n)) : 0;
    r.still = std::sqrt(still_sum / double(still_n));
    return r;
}

int main(int argc, char** argv) {
    const std::string spv = argc > 1 ? argv[1] : ".";
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_2;
    const char* ext[] = {"VK_KHR_portability_enumeration"};
    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr,
                            VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR, &app, 0, nullptr, 1, ext};
    VkInstance instance;
    VK(vkCreateInstance(&ii, nullptr, &instance));
    uint32_t n = 1;
    vkEnumeratePhysicalDevices(instance, &n, &phys);
    const float priority = 1;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &priority};
    std::vector<const char*> dext{"VK_KHR_portability_subset", "VK_KHR_push_descriptor"};
    VkPhysicalDeviceFeatures features{};
    features.shaderStorageImageExtendedFormats = VK_TRUE;
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &qi, 0, nullptr,
                          uint32_t(dext.size()), dext.data(), &features};
    VK(vkCreateDevice(phys, &di, nullptr, &dev));
    vkGetDeviceQueue(dev, 0, 0, &queue);
    push_set = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSetKHR"));
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, 0};
    VK(vkCreateCommandPool(dev, &pi, nullptr, &pool));
    for (auto* s : {&nearest_s, &linear_s}) {
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = s == &linear_s ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        VK(vkCreateSampler(dev, &si, nullptr, s));
    }
    const Passes p{MakePass(spv + "/camera_motion.spv", "SWS", 108), MakePass(spv + "/scene_moved.spv", "CCCCWWC", 56),
                   MakePass(spv + "/gsr2_convert.spv", "CCCWWC", 64), MakePass(spv + "/gsr2_upscale.spv", "CCCWW", 64)};
    bool ok = true;
    const auto expect = [&](bool good, const char* what) {
        if (!good) std::printf("FAIL: %s\n", what), ok = false;
    };
    for (const bool camera : {false, true}) {
        const Result with = Run(p, {camera, true}), without = Run(p, {camera, false});
        std::printf("camera %s: marked %d of %d uncovered pixels, %d wrongly; GSR 2 trail error %.4f -> %.4f, elsewhere %.4f -> %.4f\n",
                    camera ? "moving" : "still ", with.found, with.revealed, with.wrong, without.trail, with.trail, without.still, with.still);
        expect(with.revealed > 300 && with.found >= with.revealed * 99 / 100, "what the mover uncovers is marked");
        expect(with.wrong == 0, "nothing else is");
        expect(with.trail < without.trail, "a smaller trail");
        expect(with.still < without.still * 1.01, "the rest of the picture as before");
    }
    // A figure with vectors of its own that the camera follows: always as far away, so it is not what something uncovered.
    for (const double speed : {0.0, 0.05}) {
        const Result with = Run(p, {false, true, speed, 0.35, true}), without = Run(p, {false, false, speed, 0.35, true});
        std::printf("followed figure, %.2f sideways: %d of its %d pixels marked; GSR 2 error on it %.4f -> %.4f, at its outline %.4f -> %.4f\n",
                    speed, with.lost, with.whole, without.inside, with.inside, without.rim, with.rim);
        expect(with.whole > 10000 && with.lost == 0, "the figure keeps its history");
        expect(with.inside < without.inside * 1.01, "as sharp as without the guard");
        expect(with.rim < without.rim * 1.05 && with.rim < 0.025, "and so is its outline");
    }
    const Result still = Run(p, {false, true, 0.0}); // nothing moves: the jitter alone marks nothing
    expect(still.wrong == 0 && still.found == 0, "a still scene is left alone");
    std::puts(ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
