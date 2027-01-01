// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "bbport_toggles.h"
#include "common/debug.h"
#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/singleton.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "sdl_window.h"
#include "video_core/buffer_cache/vram_pressure.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderdoc.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "bbport_game_menu.h"
#include "bbport_live.h"
#include "bbport_overlay.h"
#include "bbport_timeline.h"
#include "video_core/renderer_vulkan/vk_temporal_upscaler.h"
#include "video_core/renderer_vulkan/vk_frame_latency.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
#include "core/libraries/avplayer/avplayer.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/texture_cache/image.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csetjmp>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <span>
#include <sstream>
#include <system_error>
#include <thread>
#include <vector>
#include <vk_mem_alloc.h>

namespace Vulkan {

bool CanBlitToSwapchain(const vk::PhysicalDevice physical_device, vk::Format format) {
    const vk::FormatProperties props{physical_device.getFormatProperties(format)};
    return static_cast<bool>(props.optimalTilingFeatures & vk::FormatFeatureFlagBits::eBlitDst);
}

[[nodiscard]] vk::ImageSubresourceLayers MakeImageSubresourceLayers() {
    return vk::ImageSubresourceLayers{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .mipLevel = 0,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
}

[[nodiscard]] vk::ImageBlit MakeImageBlit(s32 frame_width, s32 frame_height, s32 dst_width,
                                          s32 dst_height, s32 offset_x, s32 offset_y) {
    return vk::ImageBlit{
        .srcSubresource = MakeImageSubresourceLayers(),
        .srcOffsets =
            std::array{
                vk::Offset3D{
                    .x = 0,
                    .y = 0,
                    .z = 0,
                },
                vk::Offset3D{
                    .x = frame_width,
                    .y = frame_height,
                    .z = 1,
                },
            },
        .dstSubresource = MakeImageSubresourceLayers(),
        .dstOffsets =
            std::array{
                vk::Offset3D{
                    .x = offset_x,
                    .y = offset_y,
                    .z = 0,
                },
                vk::Offset3D{
                    .x = offset_x + dst_width,
                    .y = offset_y + dst_height,
                    .z = 1,
                },
            },
    };
}

[[nodiscard]] vk::ImageBlit MakeImageBlitStretch(s32 frame_width, s32 frame_height,
                                                 s32 swapchain_width, s32 swapchain_height) {
    return MakeImageBlit(frame_width, frame_height, swapchain_width, swapchain_height, 0, 0);
}

static vk::Rect2D FitImage(s32 frame_width, s32 frame_height, s32 swapchain_width,
                           s32 swapchain_height) {
    float frame_aspect = static_cast<float>(frame_width) / frame_height;
    float swapchain_aspect = static_cast<float>(swapchain_width) / swapchain_height;

    u32 dst_width = swapchain_width;
    u32 dst_height = swapchain_height;

    if (frame_aspect > swapchain_aspect) {
        dst_height = static_cast<s32>(swapchain_width / frame_aspect);
    } else {
        dst_width = static_cast<s32>(swapchain_height * frame_aspect);
    }

    const s32 offset_x = (swapchain_width - dst_width) / 2;
    const s32 offset_y = (swapchain_height - dst_height) / 2;

    return vk::Rect2D{{offset_x, offset_y}, {dst_width, dst_height}};
}

[[nodiscard]] vk::ImageBlit MakeImageBlitFit(s32 frame_width, s32 frame_height, s32 swapchain_width,
                                             s32 swapchain_height) {
    const auto& dst_rect = FitImage(frame_width, frame_height, swapchain_width, swapchain_height);

    return MakeImageBlit(frame_width, frame_height, dst_rect.extent.width, dst_rect.extent.height,
                         dst_rect.offset.x, dst_rect.offset.y);
}

// bbport: screenshot capture and ImGui overlays removed; the port presents directly.

Presenter::Presenter(Frontend::WindowSDL& window_, AmdGpu::Liverpool* liverpool_)
    : window{window_}, liverpool{liverpool_},
      instance{window, EmulatorSettings.GetGpuId(), EmulatorSettings.IsVkValidationEnabled(),
               EmulatorSettings.IsVkCrashDiagnosticEnabled()},
      draw_scheduler{instance, true}, present_scheduler{instance}, flip_scheduler{instance},
#ifdef __ANDROID__
      // bbport: Lossless Scaling frame generation first: the multiplier that runs at start sets the
      // swapchain's buffer count and the app's presentation mode (the state file, bb_lsfg_state.h).
      lsfg_requested{BbLsfgState::Initial()}, lsfg_watch{lsfg_requested},
      lsfg{Lsfg::Create(instance, lsfg_requested)},
      swapchain{instance, window, lsfg ? lsfg->Multiplier() : 0},
#else
      swapchain{instance, window},
#endif
      runtime{instance, draw_scheduler},
      rasterizer{std::make_unique<Rasterizer>(instance, draw_scheduler, runtime, liverpool)},
      texture_cache{rasterizer->GetTextureCache()} {
#ifdef __ANDROID__
    // bbport: the pools below are sized for the most buffers the swapchain can have (frame
    // generation can be turned on while the game runs: multiplier + 3).
    const u32 num_images = std::max(swapchain.GetImageCount(), Swapchain::MaxImageCount());
#else
    const u32 num_images = swapchain.GetImageCount();
#endif
    const vk::Device device = instance.GetDevice();

    // Create presentation frames.
    // bbport: two more with frame generation (a generated and a real frame per flip).
    const u32 frame_count = num_images + 2;
    present_frames.resize(frame_count);
    for (u32 i = 0; i < frame_count; i++) {
        Frame& frame = present_frames[i];
        frame.id = i;
        auto fence = Check<"create present done fence">(
            device.createFence({.flags = vk::FenceCreateFlagBits::eSignaled}));
        frame.present_done = fence;
        free_queue.push(&frame);
    }

#ifdef __ANDROID__
    ApplyFramesCap();
#endif
    fsr_settings.enable = EmulatorSettings.IsFsrEnabled();
    fsr_settings.use_rcas = EmulatorSettings.IsRcasEnabled();
    fsr_settings.rcas_attenuation =
        static_cast<float>(EmulatorSettings.GetRcasAttenuation() / 1000.f);

    fsr_pass.Create(device, instance.GetAllocator(), num_images);
    pp_pass.Create(device, swapchain.GetSurfaceFormat().format);
    BbOverlay::Init(instance, swapchain.GetSurfaceFormat().format, num_images);
}

Presenter::~Presenter() {

    draw_scheduler.Finish();
    present_scheduler.Finish();
    flip_scheduler.Finish();
    Check(draw_scheduler.CommandBuffer().reset());
    Check(present_scheduler.CommandBuffer().reset());
    Check(flip_scheduler.CommandBuffer().reset());

    const vk::Device device = instance.GetDevice();
    for (auto& frame : present_frames) {
        vmaDestroyImage(instance.GetAllocator(), frame.image, frame.allocation);
        device.destroyImageView(frame.image_view);
        device.destroyFence(frame.present_done);
    }
}

bool Presenter::IsVideoOutSurface(const AmdGpu::ColorBuffer& color_buffer) const {
    return std::ranges::find(vo_buffers_addr, color_buffer.Address()) != vo_buffers_addr.cend();
}

void Presenter::RecreateFrame(Frame* frame, u32 width, u32 height) {
    const vk::Device device = instance.GetDevice();
    if (frame->image_view) {
        device.destroyImageView(frame->image_view);
    }
    if (frame->image) {
        vmaDestroyImage(instance.GetAllocator(), frame->image, frame->allocation);
    }

    const vk::Format format = swapchain.GetSurfaceFormat().format;
    const vk::ImageCreateInfo image_info = {
        .flags = vk::ImageCreateFlagBits::eMutableFormat,
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferDst |
                 vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eSampled,
    };

    const VmaAllocationCreateInfo alloc_info = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .requiredFlags = 0,
        .preferredFlags = 0,
        .pool = VK_NULL_HANDLE,
        .pUserData = nullptr,
    };

    VkImage unsafe_image{};
    VkImageCreateInfo unsafe_image_info = static_cast<VkImageCreateInfo>(image_info);

    VkResult result = VideoCore::VramPressure::CreateImage(
        instance.GetAllocator(), unsafe_image_info, alloc_info, &unsafe_image, &frame->allocation,
        nullptr);
    if (result != VK_SUCCESS) [[unlikely]] {
        LOG_CRITICAL(Render_Vulkan, "Failed allocating texture with error {}",
                     vk::to_string(vk::Result{result}));
        UNREACHABLE();
    }
    frame->image = vk::Image{unsafe_image};
    SetObjectName(device, frame->image, "Frame image #{}", frame->id);

    const vk::ImageViewCreateInfo view_info = {
        .image = frame->image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
    auto view = Check<"create frame image view">(device.createImageView(view_info));
    frame->image_view = view;
    frame->width = width;
    frame->height = height;

    frame->is_hdr = swapchain.GetHDR();
}

Frame* Presenter::PrepareLastFrame() {
    if (last_submit_frame == nullptr) {
        return nullptr;
    }

    Frame* frame = last_submit_frame;

    while (true) {
        vk::Result result = instance.GetDevice().waitForFences(frame->present_done, false,
                                                               std::numeric_limits<u64>::max());
        if (result == vk::Result::eSuccess) {
            break;
        }
        if (result == vk::Result::eTimeout) {
            continue;
        }
        if (result == vk::Result::eErrorDeviceLost) {
            Breadcrumbs::ReportDeviceLost("waiting for a frame");
        }
        ASSERT_MSG(result != vk::Result::eErrorDeviceLost,
                   "Device lost during waiting for a frame");
    }

    auto& scheduler = flip_scheduler;
    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();

    const auto frame_subresources = vk::ImageSubresourceRange{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };

    const auto pre_barrier =
        vk::ImageMemoryBarrier2{.srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
                                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                                .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                                .newLayout = vk::ImageLayout::eGeneral,
                                .image = frame->image,
                                .subresourceRange{frame_subresources}};

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    // Flush frame creation commands.
    frame->ready_semaphore = scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return frame;
}

static vk::Format GetFrameViewFormat(const Libraries::VideoOut::PixelFormat format) {
    switch (format) {
    case Libraries::VideoOut::PixelFormat::A8B8G8R8Srgb:
        return vk::Format::eR8G8B8A8Srgb;
    case Libraries::VideoOut::PixelFormat::A8R8G8B8Srgb:
        return vk::Format::eB8G8R8A8Srgb;
    case Libraries::VideoOut::PixelFormat::A2R10G10B10:
    case Libraries::VideoOut::PixelFormat::A2R10G10B10Srgb:
    case Libraries::VideoOut::PixelFormat::A2R10G10B10Bt2020Pq:
        return vk::Format::eA2R10G10B10UnormPack32;
    default:
        break;
    }
    UNREACHABLE_MSG("Unknown format={}", static_cast<u32>(format));
    return {};
}

/// bbport: the same format with red and blue exchanged, eUndefined for any other format.
static vk::Format RedBlueExchanged(vk::Format format) {
    switch (format) {
    case vk::Format::eR8G8B8A8Unorm:
        return vk::Format::eB8G8R8A8Unorm;
    case vk::Format::eB8G8R8A8Unorm:
        return vk::Format::eR8G8B8A8Unorm;
    case vk::Format::eR8G8B8A8Srgb:
        return vk::Format::eB8G8R8A8Srgb;
    case vk::Format::eB8G8R8A8Srgb:
        return vk::Format::eR8G8B8A8Srgb;
    case vk::Format::eA2R10G10B10UnormPack32:
        return vk::Format::eA2B10G10R10UnormPack32;
    case vk::Format::eA2B10G10R10UnormPack32:
        return vk::Format::eA2R10G10B10UnormPack32;
    default:
        return vk::Format::eUndefined;
    }
}

/// bbport: whether red is in the low bits.
static bool IsRedFirst(vk::Format format) {
    return format == vk::Format::eR8G8B8A8Unorm || format == vk::Format::eR8G8B8A8Srgb ||
           format == vk::Format::eA2B10G10R10UnormPack32;
}

/// bbport: the game renders its display buffer in one channel order and shows it in the other, and
/// the view did that exchange by its format. StevenMXZ's Turnip V41 keeps mutable images tiled, where
/// Adreno ignores a format's channel order: such a view reads red as blue (issue #259). So the view
/// takes the image's own order and the exchange is a swizzle; the same colours on every driver.
static void KeepChannelOrder(vk::Format image_format, VideoCore::ImageViewInfo& info) {
    const vk::Format exchanged = RedBlueExchanged(info.format);
    if (exchanged == vk::Format::eUndefined ||
        RedBlueExchanged(image_format) == vk::Format::eUndefined ||
        IsRedFirst(image_format) == IsRedFirst(info.format)) {
        return;
    }
    info.format = exchanged;
    info.mapping.r = vk::ComponentSwizzle::eB;
    info.mapping.b = vk::ComponentSwizzle::eR;
}

Frame* Presenter::PrepareFrame(const Libraries::VideoOut::BufferAttributeGroup& attribute,
                               VAddr cpu_address) {
    BbTimeline::Note(BbTimeline::PipeTask, 4, draw_scheduler.CurrentTick());
    // bbport: scaled upscaler presets: the output-size display buffer drawn by the port.
    TemporalUpscaler::Display display{};
    const bool upscaled = rasterizer->GetUpscaler().DisplayOverride(cpu_address, display);
    // bbport: FSR 3.1 frame generation: a frame between the last one and this, recorded first.
    TemporalUpscaler::Display generated{};
    const bool has_generated =
        upscaled && rasterizer->GetUpscaler().RecordFrameGeneration(display, generated);
    VideoCore::ImageId image_id{};
    if (!upscaled) {
        auto desc = VideoCore::TextureCache::ImageDesc{attribute, cpu_address};
        image_id = texture_cache.FindImage(desc);
        texture_cache.UpdateImage(image_id);
    }

    Frame* frame = GetRenderFrame(true);

    const auto frame_subresources = vk::ImageSubresourceRange{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };

    // bbport: recorded like draws, on the recording threads. CommandBuffer() would first wait
    // for them to record everything handed over before (~90 us a frame of the draw recording
    // thread) and then submit from this thread.
    draw_scheduler.EndRendering();

    VideoCore::ImageViewInfo view_info{};
    view_info.format = GetFrameViewFormat(attribute.attrib.pixel_format);
    // Exclude alpha from output frame to avoid blending with UI.
    view_info.mapping.a = vk::ComponentSwizzle::eOne;

    vk::ImageView image_view{};
    vk::Extent2D image_size{};
    if (upscaled) {
        const auto device = instance.GetDevice();
        VideoCore::ImageViewInfo shown = view_info;
        KeepChannelOrder(display.format, shown);
        image_view = Check(device.createImageView({
            .image = display.image,
            .viewType = vk::ImageViewType::e2D,
            .format = shown.format,
            .components = shown.mapping,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
        draw_scheduler.DeferOperation([device, image_view] { device.destroyImageView(image_view); });
        image_size = vk::Extent2D{display.width, display.height};
        draw_scheduler.Record([image = display.image](vk::CommandBuffer cmdbuf) {
            const vk::ImageMemoryBarrier2 to_read{
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = image,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_read});
        });
    } else {
        auto& image = texture_cache.GetImage(image_id);
        VideoCore::ImageViewInfo shown = view_info;
        KeepChannelOrder(image.info.pixel_format, shown);
        image_view = *image.FindView(shown).image_view;
        image_size = vk::Extent2D{image.info.size.width, image.info.size.height};
        // bbport: BB_PRESENT_DUMP_TRIGGER for the game's own display buffer too.
        if (auto& upscaler = rasterizer->GetUpscaler(); upscaler.PresentDumpDue()) {
            runtime.Transit(&image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eTransfer,
                            vk::AccessFlagBits2::eTransferRead);
            runtime.FlushBarriers();
            upscaler.DumpPresented(image.GetImage(), image_size.width, image_size.height,
                                   view_info.format);
        }
        runtime.Transit(&image, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eFragmentShader,
                        vk::AccessFlagBits2::eShaderRead);
        runtime.FlushBarriers();
    }
    expected_ratio = static_cast<float>(image_size.width) / static_cast<float>(image_size.height);

    // Vulkan has no sRGB variant of the 10-bit format, so an A2R10G10B10Srgb buffer reaches
    // the post process pass still sRGB encoded and has to be decoded there instead.
    pp_settings.srgb_input =
        attribute.attrib.pixel_format == Libraries::VideoOut::PixelFormat::A2R10G10B10Srgb;

    // bbport: the passes into a presentation frame, flushed (the generated frame, then this one).
    const auto render_frame = [&](Frame* frame, vk::ImageView image_view, vk::Extent2D image_size) {
        // Numbered here, in command order; marked where the commands are recorded.
        const u32 stream = draw_scheduler.CrumbStream();
        const bool crumbs = Breadcrumbs::Enabled();
        const u32 fsr_crumb = crumbs ? Breadcrumbs::Note(stream, {.name = "presenter FSR"}) : 0;
        const u32 pp_crumb = crumbs ? Breadcrumbs::Note(stream, {.name = "presenter post process"}) : 0;
        draw_scheduler.Record([this, frame, image_view, image_size, frame_subresources, stream,
                               fsr_crumb, pp_crumb, fsr = fsr_settings,
                               pp = pp_settings](vk::CommandBuffer cmdbuf) {
            // Frames of different submissions may be recorded on two threads at once.
            std::scoped_lock lock{passes_mutex};
            const auto pre_barrier = vk::ImageMemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .image = frame->image,
                .subresourceRange{frame_subresources},
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .imageMemoryBarrierCount = 1,
                .pImageMemoryBarriers = &pre_barrier,
            });
            if (fsr_crumb) {
                Breadcrumbs::Mark(cmdbuf, stream, fsr_crumb, false);
            }
            const vk::ImageView input = fsr_pass.Render(cmdbuf, image_view, image_size,
                                                        {frame->width, frame->height}, fsr,
                                                        frame->is_hdr);
            if (fsr_crumb) {
                Breadcrumbs::Mark(cmdbuf, stream, fsr_crumb, true);
                Breadcrumbs::Mark(cmdbuf, stream, pp_crumb, false);
            }
            pp_pass.Render(cmdbuf, input, image_size, *frame, pp);
            if (pp_crumb) {
                Breadcrumbs::Mark(cmdbuf, stream, pp_crumb, true);
            }
        });

        // Flush frame creation commands.
        BbStats::frame_number.fetch_add(1, std::memory_order_relaxed); // bbport: game frames shown
        BbStats::hot_epoch.fetch_add(1, std::memory_order_relaxed);    // bbport: hot pages (RegionManager)
        frame->ready_semaphore = draw_scheduler.GetWorkSemaphore()->Handle();
        frame->ready_tick = draw_scheduler.CurrentTick();
        SubmitInfo info{};
        draw_scheduler.Flush(info);
    };
    if (has_generated) {
        Frame* gen = GetRenderFrame();
        draw_scheduler.EndRendering();
        // The game's display buffer view: sRGB when it is, the generated frame's bits likewise.
        const bool srgb = vk::to_string(view_info.format).find("Srgb") != std::string::npos;
        // The game frame is shown in the video out format's channel order (view_info.format),
        // which may differ from the order it was rendered in (display.format): the generated
        // frame holds the rendered order, so red and blue swap here when the two differ (else
        // every generated frame flickers with swapped colours).
        const auto bgra = [](vk::Format f) {
            return f == vk::Format::eB8G8R8A8Srgb || f == vk::Format::eB8G8R8A8Unorm;
        };
        const bool swap_rb = bgra(view_info.format) != bgra(display.format);
        static std::once_flag logged;
        std::call_once(logged, [&] {
            std::printf("Frame generation: shown as %s, rendered as %s%s\n",
                        vk::to_string(view_info.format).c_str(),
                        vk::to_string(display.format).c_str(),
                        swap_rb ? ": red and blue swapped for generated frames" : "");
        });
        const auto red = swap_rb ? vk::ComponentSwizzle::eB : vk::ComponentSwizzle::eIdentity;
        const auto blue = swap_rb ? vk::ComponentSwizzle::eR : vk::ComponentSwizzle::eIdentity;
        const auto device = instance.GetDevice();
        const vk::ImageView gen_view = Check(device.createImageView({
            .image = generated.image,
            .viewType = vk::ImageViewType::e2D,
            .format = srgb ? vk::Format::eR8G8B8A8Srgb : vk::Format::eR8G8B8A8Unorm,
            .components = {red, vk::ComponentSwizzle::eIdentity, blue, vk::ComponentSwizzle::eOne},
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
        draw_scheduler.DeferOperation([device, gen_view] { device.destroyImageView(gen_view); });
        draw_scheduler.Record([image = generated.image](vk::CommandBuffer cmdbuf) {
            const vk::ImageMemoryBarrier2 to_read{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = image,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_read});
        });
        render_frame(gen, gen_view, {generated.width, generated.height});
        BbOverlay::NoteGeneratedFrame();
        generated_frame = gen;
    }
    render_frame(frame, image_view, image_size);
    BbOverlay::NoteGameFrame();
    BbTimeline::Note(BbTimeline::PipeTask, 5, frame->ready_tick);

    // bbport: the GPU command thread runs at most BB_FRAMES_AHEAD (default 1) guest frames
    // ahead of the GPU: it waits here for the frame that many flips back. When the GPU is the
    // bottleneck it finishes frames at an even rate; without this bound the command thread ran
    // ahead and then blocked wherever a resource ran out, so flips (and the guest's frame
    // timing) came in bursts: 12.5/25 ms alternation at 80 FPS. 0 turns it off.
    static const u32 frames_ahead = [] {
        const char* env = std::getenv("BB_FRAMES_AHEAD");
        return env ? u32(std::max(0, std::atoi(env))) : 1u;
    }();
    if (frames_ahead) {
        recent_frame_ticks.push_back(frame->ready_tick);
        while (recent_frame_ticks.size() > frames_ahead) {
            const u64 tick = recent_frame_ticks.front();
            recent_frame_ticks.pop_front();
            if (recent_frame_ticks.size() == frames_ahead) {
                BbStats::WaitTimer timer{BbStats::present_wait_ns};
                draw_scheduler.Wait(tick);
            }
        }
    }
    return frame;
}

Frame* Presenter::PrepareBlankFrame(bool present_thread) {
    // Request a free presentation frame.
    Frame* frame = GetRenderFrame();

    auto& scheduler = present_thread ? present_scheduler : draw_scheduler;
    scheduler.EndRendering();

    const auto cmdbuf = scheduler.CommandBuffer();

    constexpr vk::ImageSubresourceRange simple_subresource = {
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .levelCount = 1,
        .layerCount = 1,
    };
    const auto pre_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .image = frame->image,
        .subresourceRange = simple_subresource,
    };

    const auto post_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
        .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = frame->image,
        .subresourceRange = simple_subresource,
    };

    const vk::RenderingAttachmentInfo attachment = {
        .imageView = frame->image_view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eClear,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    const vk::RenderingInfo rendering_info = {
        .renderArea =
            {
                .extent = {frame->width, frame->height},
            },
        .layerCount = 1,
        .colorAttachmentCount = 1u,
        .pColorAttachments = &attachment,
    };

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    cmdbuf.beginRendering(rendering_info);
    cmdbuf.endRendering();

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &post_barrier,
    });

    // Flush frame creation commands.
    frame->ready_semaphore = scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return frame;
}

namespace {
// bbport: BB_PRESENT_TRACE=1: the steps of the first presents (a layer in vkQueuePresentKHR).
void PresentTrace(const char* step) {
    static const bool on = std::getenv("BB_PRESENT_TRACE") != nullptr;
    static std::atomic<int> lines{0};
    if (on && lines.fetch_add(1) < 160) {
        std::printf("PresentTrace: %s\n", step);
        std::fflush(stdout);
    }
}
} // namespace

void Presenter::WaitRendered(const Frame* frame) {
    if (!frame || !frame->ready_semaphore) {
        return;
    }
    const vk::SemaphoreWaitInfo info{
        .semaphoreCount = 1,
        .pSemaphores = &frame->ready_semaphore,
        .pValues = &frame->ready_tick,
    };
    // A lost device ends the wait (the presenter reports it); a timeout waits again.
    while (instance.GetDevice().waitSemaphores(&info, 1'000'000'000) == vk::Result::eTimeout) {
    }
}

void Presenter::Present(Frame* frame, bool is_reusing_frame, bool is_game_frame) {
    // Free the frame for reuse
    const auto free_frame = [&] {
        if (!is_reusing_frame) {
            last_submit_frame = frame;
            std::scoped_lock fl{free_mutex};
            free_queue.push(frame);
            free_cv.notify_one();
        }
    };

    // bbport: nothing to present to while the window is minimised (a 0x0 surface, issue #31).
    if (window.GetWidth() == 0 || window.GetHeight() == 0) {
        free_frame();
        return;
    }
#ifdef __ANDROID__
    HandOver(true); // the last frame's, if this one comes early: in order, no buffer held below
    static const bool frame_stats = std::getenv("BB_FRAME_STATS") != nullptr;
    if (frame_stats) {
        static auto since = std::chrono::steady_clock::now();
        static u32 frames = 0;
        ++frames;
        if (const auto now = std::chrono::steady_clock::now(); now - since >= std::chrono::seconds(5)) {
            std::printf("Screen buffers: %u; generated frames left out: %u of %u; per frame: waited %.1f ms for a buffer, the game %.1f ms for "
                        "a frame and %.1f ms for its last use\n",
                        swapchain.GetImageCount(), std::exchange(lsfg_skipped, 0u),
                        lsfg ? frames * (lsfg->Multiplier() - 1) : 0u, swapchain.TakeWaitMs() / frames,
                        double(frame_wait_us.exchange(0)) / 1000.0 / frames,
                        double(fence_wait_us.exchange(0)) / 1000.0 / frames);
            since = now;
            frames = 0;
        }
    }
    // bbport: a change of the app's Lossless Scaling settings applies here, between two frames.
    PollLsfgState();
    // VSync changed in the app's settings: its presentation mode follows.
    if (static bool vsync = BbLive::Vsync(); vsync != BbLive::Vsync()) {
        vsync = BbLive::Vsync();
        ApplyLsfgOutputMode();
    }
#endif
    // bbport: BB_LSFG_LATENCY (vk_frame_latency.h): a game frame's steps from here on.
    const u64 latency_id = is_game_frame && !is_reusing_frame ? frame->latency_id : 0;
    frame->latency_id = 0;
    if (latency_id) {
        FrameLatency::Mark(latency_id, FrameLatency::Stage::PresentStart);
        FrameLatency::WatchTimeline(latency_id, FrameLatency::Stage::GpuDone, instance.GetDevice(),
                                    frame->ready_semaphore, frame->ready_tick);
    }
    // Recreate the swapchain if the window was resized (or was minimised at the last try).
    if (window.GetWidth() != swapchain.GetWidth() || window.GetHeight() != swapchain.GetHeight() ||
        !swapchain.IsPresentable()) {
        // bbport: recreating waits for the device (vkDeviceWaitIdle): no thread may submit to its
        // queues meanwhile (upstream bloodborne_pc PR #211: device lost on resize). SendToApp's
        // recreation already holds submit_mutex.
        std::scoped_lock submit_lock{Scheduler::submit_mutex};
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
        if (!swapchain.IsPresentable()) {
            free_frame();
            return;
        }
    }

#ifdef __ANDROID__
    // bbport: Lossless Scaling frame generation (vk_lsfg.h): the generated frames, then this one. Only
    // for frames of the size the output wants (the first frames, made before the output was known, are
    // not: the frame generation context is made once, for the right size).
    if (lsfg && !lsfg_paused && is_game_frame && !is_reusing_frame) {
        const vk::Extent2D extent = swapchain.GetExtent();
        SetExpectedGameSize(s32(extent.width), s32(extent.height));
        if (frame->width == expected_frame_width && frame->height == expected_frame_height &&
            PresentWithLsfg(frame, latency_id)) {
            free_frame();
            DebugState.IncFlipFrameNum();
            return;
        }
        if (!lsfg) {
            ApplyLsfgOutputMode(); // it failed and is off now: normal buffers and mode again
        }
    }
#endif

    if (!SubmitToSwapchain({.image = frame->image,
                            .width = frame->width,
                            .height = frame->height,
                            .frame = frame})) {
        FrameLatency::Finish(latency_id, 0);
        free_frame();
        return;
    }
    FrameLatency::WatchTimeline(latency_id, FrameLatency::Stage::RealReady, instance.GetDevice(),
                                present_scheduler.GetWorkSemaphore()->Handle(), last_present_tick);
    SendToApp();
    FrameLatency::Mark(latency_id, FrameLatency::Stage::RealHanded);
    FrameLatency::Finish(latency_id, 0);
    PresentTrace("presented");
    free_frame();
    if (!is_reusing_frame && is_game_frame) {
        DebugState.IncFlipFrameNum();
    }
}

bool Presenter::SubmitToSwapchain(const PresentSource& source) {
    PresentTrace("acquire");
    if (!swapchain.AcquireNextImage()) {
        {
            std::scoped_lock submit_lock{Scheduler::submit_mutex}; // bbport: as in Present
            swapchain.Recreate(window.GetWidth(), window.GetHeight());
        }
        if (!swapchain.AcquireNextImage()) {
            // User resizes the window too fast and GPU can't keep up. Skip this frame.
            LOG_WARNING(Render_Vulkan, "Skipping frame!");
            return false;
        }
    }

    // Reset fence for queue submission. Do it here instead of GetRenderFrame() because we may
    // skip frame because of slow swapchain recreation. If a frame skip occurs, we skip signal
    // the frame's present fence and future GetRenderFrame() call will hang waiting for this frame.
    PresentTrace("acquired");
    Frame* const frame = source.frame;
    const vk::Fence done = frame ? frame->present_done : source.done;
    if (done) { // bbport: a generated frame of chained frame generation has none (vk_lsfg.h)
        const auto reset_result = instance.GetDevice().resetFences(done);
        ASSERT_MSG(reset_result == vk::Result::eSuccess,
                   "Unexpected error resetting present done fence: {}", vk::to_string(reset_result));
    }

    // bbport: the game frame is blitted (letterboxed) straight into the swapchain image.
    const vk::Image swapchain_image = swapchain.Image();
    auto& scheduler = present_scheduler;
    const auto cmdbuf = scheduler.CommandBuffer();
    if (frame) {
        DumpFinalFrameIfDue(instance, scheduler, cmdbuf, frame->image, frame->width, frame->height,
                            swapchain.GetSurfaceFormat().format);
    }

    if (EmulatorSettings.IsVkHostMarkersEnabled()) {
        cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
            .pLabelName = "Present",
        });
    }

    {
        const vk::Extent2D extent = swapchain.GetExtent();
        SetExpectedGameSize(s32(extent.width), s32(extent.height));
        // The image's layout and owner when it goes to the display: ePresentSrcKHR for a swapchain;
        // for an AHardwareBuffer (Bionic) general, released to the foreign queue family.
        const auto acquire_queues = swapchain.AcquireQueues();
        const auto release_queues = swapchain.ReleaseQueues();
        const vk::ImageLayout present_layout = swapchain.PresentLayout();
        const vk::ImageSubresourceRange color_range{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        };
        // bbport: a generated frame (Lossless Scaling) is an AHardwareBuffer image of the frame
        // generation's device: taken from and given back to the queue family EXTERNAL.
        const u32 graphics_family = instance.GetGraphicsQueueFamilyIndex();
        const u32 source_acquire_from = source.external ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED;
        const u32 source_acquire_to = source.external ? graphics_family : VK_QUEUE_FAMILY_IGNORED;
        const std::array pre_barriers{
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eNone,
                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .srcQueueFamilyIndex = acquire_queues.first,
                .dstQueueFamilyIndex = acquire_queues.second,
                .image = swapchain_image,
                .subresourceRange = color_range,
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = source.external ? vk::AccessFlagBits::eNone
                                                 : vk::AccessFlagBits::eColorAttachmentWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = source_acquire_from,
                .dstQueueFamilyIndex = source_acquire_to,
                .image = source.image,
                .subresourceRange = color_range,
            },
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                               vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlagBits::eByRegion,
                               {}, {}, pre_barriers);
        const vk::ClearColorValue black{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}};
        cmdbuf.clearColorImage(swapchain_image, vk::ImageLayout::eTransferDstOptimal, black, color_range);
        const vk::MemoryBarrier clear_done{
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
                               vk::DependencyFlagBits::eByRegion, clear_done, {}, {});
        cmdbuf.blitImage(source.image, vk::ImageLayout::eTransferSrcOptimal, swapchain_image,
                         vk::ImageLayout::eTransferDstOptimal,
                         MakeImageBlitFit(source.width, source.height, extent.width, extent.height),
                         vk::Filter::eLinear);
        // bbport: the settings menu / FPS counter over the frame, at display resolution.
        BbGameMenu::Poll(); // the port's pages in the game's System menu
        const bool overlay = BbOverlay::Visible();
        const std::array post_barriers{
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = overlay ? vk::AccessFlagBits::eColorAttachmentRead |
                                               vk::AccessFlagBits::eColorAttachmentWrite
                                         : vk::AccessFlagBits::eNone,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = overlay ? vk::ImageLayout::eColorAttachmentOptimal : present_layout,
                .srcQueueFamilyIndex = overlay ? VK_QUEUE_FAMILY_IGNORED : release_queues.first,
                .dstQueueFamilyIndex = overlay ? VK_QUEUE_FAMILY_IGNORED : release_queues.second,
                .image = swapchain_image,
                .subresourceRange = color_range,
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferRead,
                .dstAccessMask = source.external ? vk::AccessFlagBits::eNone
                                                 : vk::AccessFlagBits::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = source.external ? graphics_family : VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = source.external ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED,
                .image = source.image,
                .subresourceRange = color_range,
            },
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                               vk::PipelineStageFlagBits::eAllCommands,
                               vk::DependencyFlagBits::eByRegion, {}, {}, post_barriers);
        if (overlay) {
            BbOverlay::Render(cmdbuf, swapchain.ImageView(), extent);
            const vk::ImageMemoryBarrier to_present{
                .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .dstAccessMask = vk::AccessFlagBits::eNone,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = present_layout,
                .srcQueueFamilyIndex = release_queues.first,
                .dstQueueFamilyIndex = release_queues.second,
                .image = swapchain_image,
                .subresourceRange = color_range,
            };
            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                   vk::PipelineStageFlagBits::eBottomOfPipe,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, to_present);
        }
    }
    if (EmulatorSettings.IsVkHostMarkersEnabled()) {
        cmdbuf.endDebugUtilsLabelEXT();
    }

    // Flush vulkan commands.

    // bbport: the frame's submission goes out from a recording thread (BB_ASYNC_SUBMIT); this
    // one, waiting for it on the same queue, must not get there first.
    if (frame && frame->ready_semaphore == draw_scheduler.GetWorkSemaphore()->Handle()) {
        draw_scheduler.WaitSubmitted(frame->ready_tick);
    }
    SubmitInfo info{};
    if (const vk::Semaphore acquired = swapchain.GetImageAcquiredSemaphore()) { // none: nothing to wait for
        info.AddWait(acquired);
    }
    if (frame) {
        info.AddWait(frame->ready_semaphore, frame->ready_tick);
    }
    if (source.wait) { // bbport: a generated frame is complete when the frame generation says so
        info.AddWait(source.wait);
    }
    info.AddSignal(swapchain.GetPresentReadySemaphore());
    if (done) {
        info.AddSignal(done);
    }
    scheduler.Flush(info);
    last_present_tick = scheduler.CurrentTick() - 1;
    // bbport: a Vulkan layer in vkQueuePresentKHR (Lossless Scaling frame generation, BB_LSFG)
    // waits there for the present-ready semaphore of that submission. Sent by a recording thread
    // (BB_ASYNC_SUBMIT), it needs submit_mutex, held below for the present: a deadlock unless
    // it is in the queue first.
    // bbport: so does the AHB swapchain (Bionic): the sync file of the present-ready semaphore can only
    // be exported once its signal is submitted.
#ifdef __ANDROID__
    static const bool present_layer = true;
#else
    static const bool present_layer = std::getenv("BB_LSFG") != nullptr;
#endif
    PresentTrace("flushed");
    if (present_layer) {
        scheduler.WaitSubmitted(scheduler.CurrentTick() - 1);
    }
    PresentTrace("submitted");
    return true;
}

bool Presenter::SendToApp() {
    // Present to swapchain.
    std::scoped_lock submit_lock{Scheduler::submit_mutex};
    PresentTrace("present");
    if (!swapchain.Present()) {
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
        return false;
    }
    return true;
}

#ifdef __ANDROID__
void Presenter::PollLsfgState() {
    // bbport: frame generation pauses while a movie plays (an AvPlayer started and active). With it the GPU
    // command thread is held at each flip until the paced hand-over has freed a frame (frames_cap): the GPU
    // stays busy for a display interval and a game submission waits for it (the submission lock, ~32 ms at x2
    // and 60 Hz). Bloodborne's movie step draws into the render thread's command buffer 20 ms after handing it
    // a frame, trusting it to be done by then, so the render thread, held in the middle of its frame, and the
    // movie step wrote one command buffer at once (docs/CRASH_NEWGAME_CUTSCENE.md). Paused, frames go out as
    // with frame generation off (no frame cap); the framegen context, its buffers and the swapchain stay as
    // they are, so pausing and resuming cost nothing. A 30 fps video gains nothing from generated frames.
    if (lsfg) {
        // It resumes a while after the player is stopped: the game takes the movie down meanwhile (its audio
        // thread and the movie step), and that, too, is timed by sleeps.
        using Clock = std::chrono::steady_clock;
        static constexpr auto ResumeAfter = std::chrono::milliseconds(1500);
        bool movie = Libraries::AvPlayer::PlayingCount() > 0;
        if (movie) {
            lsfg_movie_seen = Clock::now();
        } else if (lsfg_paused && Clock::now() - lsfg_movie_seen < ResumeAfter) {
            movie = true;
        }
        if (movie != lsfg_paused) {
            lsfg_paused = movie;
            ApplyFramesCap();
            std::printf(movie ? "LSFG: paused while a movie plays\n" : "LSFG: resumed (the movie ended)\n");
            std::fflush(stdout);
        }
    }
    BbLsfgState::State next;
    if (!lsfg_watch.Poll(next)) {
        return;
    }
    // The same as before is nothing to do, unless it is on and not running: the file was written
    // again (the player added Lossless.dll and pressed Apply), so try once more.
    if (next == lsfg_requested && (lsfg || !next.On())) {
        return;
    }
    ApplyLsfgState(next);
}

void Presenter::ApplyLsfgState(const BbLsfgState::State& next) {
    lsfg_requested = next;
    // At a frame boundary: this runs on the present thread, between two Present() calls, so no
    // buffer of a cycle is held and nothing of the old frame generation is in use. Its flow scale,
    // model and generated-frame count are fixed when the framegen starts, so every change of an
    // on state is a new Lsfg: the old one waits for its last batch and the game device, destroys
    // its context, the shared buffers and the framegen runtime (the library stays loaded); the new
    // one starts its runtime and makes its context with the next real frame (the first frames after
    // that only fill its history, as at start).
    lsfg.reset();
    if (next.On()) {
        lsfg = Lsfg::Create(instance, next);
    }
    // The swapchain follows what runs, not what was asked: the buffer count for the multiplier and
    // FIFO (frame generation needs every frame shown for a refresh) only while it is on.
    ApplyLsfgOutputMode();
    if (lsfg) {
        std::printf("LSFG: now x%u, flow %.2f, performance %d, fp16 %d, model %s\n", next.multiplier,
                    static_cast<double>(next.flow), next.performance ? 1 : 0, next.fp16 ? 1 : 0,
                    BbLsfgState::ModelName(lsfg->RunningModel()));
    } else {
        std::printf("LSFG: off\n");
    }
    std::fflush(stdout);
}

void Presenter::ApplyLsfgOutputMode() {
    {
        // bbport: a new buffer count recreates the swapchain (vkDeviceWaitIdle): as in Present.
        std::scoped_lock submit_lock{Scheduler::submit_mutex};
        swapchain.SetFrameGeneration(lsfg ? lsfg->Multiplier() : 0);
    }
    ApplyFramesCap();
}

void Presenter::ApplyFramesCap() {
    {
        std::scoped_lock lock{free_mutex};
        frames_cap.store(lsfg && !lsfg_paused ? lsfg->FramesCap() : 0, std::memory_order_relaxed);
    }
    free_cv.notify_all();
}

bool Presenter::PresentWithLsfg(Frame* frame, u64 latency_id) {
    using Clock = std::chrono::steady_clock;
    // The frame's own submission may go out from a recording thread: it must be queued before the
    // copy of the frame (on this queue) waits for it.
    if (frame->ready_semaphore == draw_scheduler.GetWorkSemaphore()->Handle()) {
        draw_scheduler.WaitSubmitted(frame->ready_tick);
    }
    const int generated = lsfg->ProcessFrame(present_scheduler, frame->image, frame->width, frame->height,
                                             frame->ready_semaphore, frame->ready_tick, latency_id);
    if (generated < 0) {
        lsfg.reset(); // off for the rest of the run (said in the log): this frame goes the usual way
        return false;
    }
    // Every frame of the cycle is queued to the GPU at once, each into a buffer of its own: the
    // generated ones in order, then the real one. Only the hand-over to the app is spaced out.
    std::array<u32, 4> held{};
    u32 held_count = 0;
    const u32 buffer_set = swapchain.Generation();
    for (int i = 0; i < generated; ++i) {
        // The screen is behind: its buffers are still waiting to be shown. Waiting for one here would hold
        // the game back, hand this cycle over late and keep the screen behind. A generated frame can be
        // left out, and that refresh lets the screen catch up. Two buffers: this frame's and the real one's.
        if (!BbToggle::Experiment(8192) && !swapchain.IdleBuffersWithin(2, 4)) {
            lsfg_skipped += u32(generated - i);
            break;
        }
        const Lsfg::Output& output = lsfg->GetOutput(i);
        if (!SubmitToSwapchain({.image = output.image,
                                .width = frame->width,
                                .height = frame->height,
                                .external = true,
                                .wait = output.wait,
                                .done = output.done})) {
            break; // no buffer: the rest of the cycle's generated frames are not shown
        }
        lsfg->OutputSubmitted(u32(i), last_present_tick);
        BbOverlay::NoteGeneratedFrame();
        if (i == 0) {
            FrameLatency::WatchTimeline(latency_id, FrameLatency::Stage::GenReady, instance.GetDevice(),
                                        present_scheduler.GetWorkSemaphore()->Handle(), last_present_tick);
        }
        held[held_count++] = swapchain.CurrentIndex();
    }
    const bool real_queued = SubmitToSwapchain({.image = frame->image,
                                                .width = frame->width,
                                                .height = frame->height,
                                                .frame = frame});
    if (real_queued) {
        held[held_count++] = swapchain.CurrentIndex();
        FrameLatency::WatchTimeline(latency_id, FrameLatency::Stage::RealReady, instance.GetDevice(),
                                    present_scheduler.GetWorkSemaphore()->Handle(), last_present_tick);
    }
    if (swapchain.Generation() != buffer_set) {
        return true; // the buffers were made again meanwhile: the held ones are gone with them
    }
    const double spacing_ms =
        std::clamp(lsfg->FrameIntervalMs() / double(generated + 1), 2.0, 60.0);
    const auto base = Clock::now();
    for (u32 k = 0; k < held_count; ++k) {
        paced[k] = {held[k], lsfg->Paced() ? base + std::chrono::microseconds(s64(spacing_ms * 1000.0 * k))
                                           : base};
    }
    paced_next = 0;
    paced_count = held_count;
    paced_buffers = buffer_set;
    paced_multiplier = lsfg->Multiplier();
    paced_latency_id = latency_id;
    HandOver();
    return true;
}

void Presenter::HandOver(bool all) {
    while (paced_next < paced_count) {
        if (swapchain.Generation() != paced_buffers) {
            paced_next = paced_count; // the buffers were made again: these are gone with them
            return;
        }
        const PacedFrame& next = paced[paced_next];
        if (!all && std::chrono::steady_clock::now() < next.due) {
            return;
        }
        swapchain.SelectImage(next.buffer);
        SendToApp(); // (it makes the buffers again when it must)
        const bool first = paced_next == 0;
        const bool last = ++paced_next == paced_count;
        if (first || last) {
            FrameLatency::Mark(paced_latency_id, last ? FrameLatency::Stage::RealHanded
                                                      : FrameLatency::Stage::GenHanded);
        }
        if (last) {
            FrameLatency::Finish(paced_latency_id, paced_multiplier);
        }
    }
}
#endif


Frame* Presenter::GetRenderFrame(bool capped) {
    // Wait for free presentation frames
    Frame* frame;
    {
        const auto wait_start = std::chrono::steady_clock::now();
        std::unique_lock lock{free_mutex};
        // bbport: with frame generation on, a game frame also waits while frames_cap are out: the
        // present thread does more per frame then, and frames queued for it are frames of latency.
        free_cv.wait(lock, [this, capped] {
            const u32 cap = capped ? frames_cap.load(std::memory_order_relaxed) : 0;
            return !free_queue.empty() && (cap == 0 || present_frames.size() - free_queue.size() < cap);
        });
        LOG_DEBUG(Render_Vulkan, "Got render frame, remaining {}", free_queue.size() - 1);
        frame_wait_us += std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - wait_start).count();

        // Take the frame from the queue
        frame = free_queue.front();
        free_queue.pop();
    }

    const vk::Device device = instance.GetDevice();
    vk::Result result{};

    const auto wait = [&]() {
        result = device.waitForFences(frame->present_done, false, std::numeric_limits<u64>::max());
        return result;
    };

    // Wait for the presentation to be finished so all frame resources are free
    const auto fence_start = std::chrono::steady_clock::now();
    while (wait() != vk::Result::eSuccess) {
        if (result == vk::Result::eErrorDeviceLost) {
            Breadcrumbs::ReportDeviceLost("waiting for a frame");
        }
        ASSERT_MSG(result != vk::Result::eErrorDeviceLost,
                   "Device lost during waiting for a frame");
        // Retry if the waiting times out
        if (result == vk::Result::eTimeout) {
            continue;
        }
    }

    fence_wait_us += std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::steady_clock::now() - fence_start).count();

    if (frame->width != expected_frame_width || frame->height != expected_frame_height ||
        frame->is_hdr != swapchain.GetHDR()) {
        RecreateFrame(frame, expected_frame_width, expected_frame_height);
    }

    return frame;
}

void Presenter::SetExpectedGameSize(s32 width, s32 height) {
    if (width <= 0 || height <= 0) {
        return; // minimised: keep the last size (a 0x0 frame image cannot be made, issue #31)
    }
    const float ratio = (float)width / (float)height;

    expected_frame_height = height;
    expected_frame_width = width;
    if (ratio > expected_ratio) {
        expected_frame_width = static_cast<s32>(height * expected_ratio);
    } else {
        expected_frame_height = static_cast<s32>(width / expected_ratio);
    }
}

} // namespace Vulkan
