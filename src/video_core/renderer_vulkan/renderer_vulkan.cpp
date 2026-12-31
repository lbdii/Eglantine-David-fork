// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <fmt/ranges.h>

#include "common/nx2_front_wait.h"
#include "common/nx2_live.h"
#include "common/game_presets.h"
#include "common/driver_shader_cache.h"
#include "common/cpu_features.h"
#include "common/logging.h"
#include "common/spin_recursive_mutex.h"
#include "common/nx2_sampler.h"
#include "common/nx2_wake_trace.h"
#include <ranges>
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core_timing.h"
#include "core/frontend/graphics_context.h"
#include "video_core/capture.h"
#include "video_core/gpu.h"
#include "video_core/present.h"
#include "video_core/renderer_vulkan/present/util.h"
#ifdef HAS_RESHADE
#include "video_core/post_processing/fx_chain.h"
#endif
#include "video_core/renderer_vulkan/renderer_vulkan.h"
#include "video_core/gpu_split.h"
#include "video_core/renderer_vulkan/nvn/nvn_settings_notice.h"
#include "video_core/renderer_vulkan/vk_blit_screen.h"
#include "video_core/shader_log.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"
#include "video_core/textures/decoders.h"
#include "video_core/vulkan_common/vulkan_debug_callback.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_instance.h"
#include "video_core/vulkan_common/vulkan_library.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_surface.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"
#ifdef EGLANTINE_STREAMLINE
#include "video_core/vulkan_common/streamline.h"
#endif
#ifdef __ANDROID__
#include <jni.h>
#endif
namespace Vulkan {
namespace {

constexpr VkExtent2D CaptureImageSize{
    .width = VideoCore::Capture::LinearWidth,
    .height = VideoCore::Capture::LinearHeight,
};

#ifdef HAS_LSFG
[[nodiscard]] VkExtent2D GuestExtent(std::span<const Tegra::FramebufferConfig> framebuffers) {
    if (framebuffers.empty()) {
        return VkExtent2D{};
    }

    const auto& framebuffer = framebuffers.front();
    if (framebuffer.crop_rect.IsEmpty()) {
        return VkExtent2D{.width = framebuffer.width, .height = framebuffer.height};
    }
    return VkExtent2D{
        .width = static_cast<u32>(framebuffer.crop_rect.GetWidth()),
        .height = static_cast<u32>(framebuffer.crop_rect.GetHeight()),
    };
}
#endif

constexpr VkExtent3D CaptureImageExtent{
    .width = VideoCore::Capture::LinearWidth,
    .height = VideoCore::Capture::LinearHeight,
    .depth = VideoCore::Capture::LinearDepth,
};

constexpr VkFormat CaptureFormat = VK_FORMAT_A8B8G8R8_UNORM_PACK32;

std::string GetReadableVersion(u32 version) {
    return fmt::format("{}.{}.{}", VK_VERSION_MAJOR(version), VK_VERSION_MINOR(version),
                       VK_VERSION_PATCH(version));
}

std::string GetDriverVersion(const Device& device) {
    // Extracted from
    // https://github.com/SaschaWillems/vulkan.gpuinfo.org/blob/5dddea46ea1120b0df14eef8f15ff8e318e35462/functions.php#L308-L314
    const u32 version = device.GetDriverVersion();

    if (device.GetDriverID() == VK_DRIVER_ID_NVIDIA_PROPRIETARY) {
        const u32 major = (version >> 22) & 0x3ff;
        const u32 minor = (version >> 14) & 0x0ff;
        const u32 secondary = (version >> 6) & 0x0ff;
        const u32 tertiary = version & 0x003f;
        return fmt::format("{}.{}.{}.{}", major, minor, secondary, tertiary);
    }
    if (device.GetDriverID() == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS) {
        const u32 major = version >> 14;
        const u32 minor = version & 0x3fff;
        return fmt::format("{}.{}", major, minor);
    }
    return GetReadableVersion(version);
}

std::string BuildCommaSeparatedExtensions(
    const std::set<std::string, std::less<>>& available_extensions) {
    return fmt::format("{}", fmt::join(available_extensions, ","));
}

} // Anonymous namespace

Device CreateDevice(const vk::Instance& instance, const vk::InstanceDispatch& dld, VkSurfaceKHR surface) {
    const std::vector<VkPhysicalDevice> devices = instance.EnumeratePhysicalDevices();
    const u32 device_index = Settings::values.vulkan_device.GetValue();
    if (device_index >= u32(devices.size())) {
        LOG_ERROR(Render_Vulkan, "Invalid device index {}!", device_index);
        throw vk::Exception(VK_ERROR_INITIALIZATION_FAILED);
    }
    const vk::PhysicalDevice physical_device(devices[device_index], dld);
    return Device(*instance, physical_device, surface, dld);
}

RendererVulkan::RendererVulkan(Core::Frontend::EmuWindow& emu_window,
                               Tegra::MaxwellDeviceMemoryManager& device_memory_,
                               Tegra::GPU& gpu_,
                               std::unique_ptr<Core::Frontend::GraphicsContext> context_)
try
    : RendererBase(emu_window, std::move(context_))
    , device_memory(device_memory_)
    , gpu(gpu_)
    , library(OpenLibrary(context.get()))
    , dld()
#ifdef EGLANTINE_STREAMLINE
    , streamline_started(Streamline::Start())
#endif
    // Create raw Vulkan instance first
    , instance(CreateInstance(*library,
                            dld,
                            VK_API_VERSION_1_1,
                            render_window.GetWindowInfo().type,
                            Settings::values.renderer_debug.GetValue()))
    // Create debug messenger if debug is enabled
    , debug_messenger(Settings::values.renderer_debug ? CreateDebugUtilsCallback(instance)
                                                    : vk::DebugUtilsMessenger{})
    // Create surface
    , surface(CreateSurface(instance, render_window.GetWindowInfo()))
    , device(CreateDevice(instance, dld, *surface))
    , memory_allocator(device)
    , state_tracker()
    , scheduler(device, state_tracker)
    , swapchain(*surface,
                device,
                scheduler,
               render_window.GetFramebufferLayout().width,
               render_window.GetFramebufferLayout().height)
    , present_manager(instance,
                      render_window,
                      device,
                      memory_allocator,
                      scheduler,
                      swapchain,
                      surface)
    , frame_reader(memory_allocator, scheduler)
    , blit_swapchain(device_memory,
                   device,
                   memory_allocator,
                   present_manager,
                   scheduler,
                   PresentFiltersForDisplay)
    , blit_capture(device_memory,
                   device,
                   memory_allocator,
                   present_manager,
                   scheduler,
                   PresentFiltersForDisplay)
    , blit_applet(device_memory,
                  device,
                  memory_allocator,
                  present_manager,
                  scheduler,
                  PresentFiltersForAppletCapture)
    , rasterizer(render_window, gpu, device_memory, device, memory_allocator, state_tracker, scheduler)
#ifdef HAS_LSFG
    , frame_gen(memory_allocator, scheduler)
#endif
{

    Common::Nx2GpuSensors::Start();
    if (Settings::values.renderer_force_max_clock.GetValue() && device.ShouldBoostClocks()) {
        turbo_mode.emplace(instance, dld);
        scheduler.RegisterOnSubmit([this] { turbo_mode->QueueSubmitted(); });
    }

#ifdef HAS_RESHADE
    VideoCore::FxChain::Instance().LoadFromSettings();
#endif

    if (const Settings::NvnHleChoice choice = Settings::ResolveNvnHle(); choice.hle) {
        // The replay needs buffer device addresses and 64-bit shader integers (raw global
        // memory). A device without them runs the game on the emulated GPU instead.
        const bool device_ok = device.IsBufferDeviceAddressSupported() && device.IsShaderInt64Supported();
        if (!device_ok) {
            LOG_WARNING(Render_Vulkan,
                        "[nvn] graphics path: emulated GPU (the Vulkan device lacks buffer device "
                        "addresses or 64-bit shader integers, which the HLE needs)");
        } else {
            try {
                // Force maximum clocks: the replay submits to the queue itself, so it feeds
                // TurboMode (the scheduler's submit hook never fires for its work).
                nvn_context.emplace(
                    device, scheduler, present_manager, render_window, gpu.ShaderNotify(),
                    gpu.LoadProgress(),
                    turbo_mode ? std::function<void()>{[this] { turbo_mode->QueueSubmitted(); }}
                               : std::function<void()>{});
                nvn_context->SetScreenshotRequests(renderer_settings);
                LOG_INFO(Render_Vulkan, "[nvn] Vulkan replay context created");
                // Shader logging mode of the replay (EDEN_NX2_SHADER_LOG=1, video_core/shader_log.h).
                VideoCommon::ShaderLog::Start();
                // The replay decodes ASTC itself into RGBA8 stand-ins and re-encodes them to BC
                // per storage (Nvn::ToBcStandin, reading the saved setting directly), but
                // MaxwellToVK::SurfaceFormat (shared with the emulated path) picks its host
                // format from this setting: a saved Bc1/Bc3 would give every decoded stand-in a
                // BC image. Its saved value stays untouched.
                Settings::SetAstcRecompressionOverride(Settings::AstcRecompression::Uncompressed);
                if (const auto gaps = Nvn::SettingsNotApplied(Nvn::CurrentPresentSettings());
                    !gaps.empty()) {
                    LOG_WARNING(Render_Vulkan,
                                "[nvn] settings the HLE graphics path does not apply: {} (set "
                                "Graphics path to Emulated GPU to use them)",
                                fmt::join(gaps, "; "));
                }
                if (Settings::GetCurrentProgramID() == Settings::MarioKartWorldProgramId &&
                    !present_manager.UsesPresentThread()) {
                    present_manager.EnablePresentThread();
                    LOG_INFO(Render_Vulkan,
                             "[nvn] Mario Kart World: using the Vulkan presentation worker");
                }
            } catch (const std::exception& exception) {
                nvn_context.reset();
                LOG_ERROR(Render_Vulkan,
                          "[nvn] graphics path: emulated GPU (the Vulkan replay context failed: {})",
                          exception.what());
            }
        }
    }

    Report();
} catch (const vk::Exception& exception) {
    LOG_ERROR(Render_Vulkan, "Vulkan initialization failed with error: {}", exception.what());
    throw std::runtime_error{fmt::format("Vulkan initialization error {}", exception.what())};
}

RendererVulkan::~RendererVulkan() {
    // The VTX-HLE replay threads submit to the same queue: stop them before anything they use goes.
    nvn_context.reset();
    VideoCommon::ShaderLog::Stop();
    scheduler.RegisterOnSubmit([] {});
    void(device.GetLogical().WaitIdle());
}

void RendererVulkan::Composite(std::span<const Tegra::FramebufferConfig> framebuffers) {
    SCOPE_EXIT {
        render_window.OnFrameDisplayed();
    };
    Common::Nx2Live::g_frames.fetch_add(1, std::memory_order_relaxed);
    {
        // Spike frames: what the GPU threads did between this composite and the previous one.
        using Clock = std::chrono::steady_clock;
        static Clock::time_point last = Clock::now();
        static u64 last_wait{}, last_entries{}, last_front{}, last_draws{}, last_flush{},
            last_flushes{}, last_idle{}, last_pending{};
        static u64 spikes{};
        auto& f = VideoCommon::g_nx2_frame;
        const Clock::time_point now = Clock::now();
        const u64 wait = f.back_wait_ns.load(std::memory_order_relaxed);
        const u64 entries = f.back_entries.load(std::memory_order_relaxed);
        const u64 front = f.front_wait_ns.load(std::memory_order_relaxed);
        const u64 draws = f.draws.load(std::memory_order_relaxed);
        const u64 flush = f.flush_ns.load(std::memory_order_relaxed);
        const u64 flushes = f.flush_count.load(std::memory_order_relaxed);
        const u64 front_idle = f.front_idle_ns.load(std::memory_order_relaxed);
        const u64 front_pending = f.front_pending_ns.load(std::memory_order_relaxed);
        const double wall = std::chrono::duration<double, std::milli>(now - last).count();
        // v126: at most 30 lines per 10 s instead of 400 in all (they ran out in heavy areas).
        static Clock::time_point window_start = now;
        if (now - window_start > std::chrono::seconds(10)) {
            window_start = now;
            spikes = 0;
        }
        if (wall > 38.0) {
            Common::g_nx2_spike_us.store(static_cast<unsigned>(wall * 1000.0));
            Common::g_nx2_spike_count.fetch_add(1);
        }
        // A title running at 30 images/s isn't a spike at every image: those lines hid its real ones.
        static double usual = 16.7;
        const bool is_spike = wall > 28.0 && wall > usual * 1.35;
        usual += (std::clamp(wall, 4.0, 60.0) - usual) * 0.05;
        if (is_spike && spikes++ < 30) {
            LOG_WARNING(Render_Vulkan,
                        "Spike frame {:.1f} ms: back waited {:.1f} ms ({} entries), front waited "
                        "for the back {:.1f} ms, {} draws, CPU reads of GPU data {} ({:.1f} ms); "
                        "front waited for the game {:.1f} ms (new lists) + {:.1f} ms (CPU "
                        "semaphores)",
                        wall, (wait - last_wait) / 1e6, entries - last_entries,
                        (front - last_front) / 1e6, draws - last_draws, flushes - last_flushes,
                        (flush - last_flush) / 1e6, (front_idle - last_idle) / 1e6,
                        (front_pending - last_pending) / 1e6);
            if (Common::Nx2WakeTrace::Enabled()) [[unlikely]] {
                const auto wakes =
                    Common::Nx2WakeTrace::Recent(static_cast<u64>((wall + 30.0) * 1e6));
                LOG_WARNING(Render_Vulkan, "Spike wakes:{}",
                            Common::Nx2WakeTrace::Describe(wakes, Common::Nx2WakeTrace::Now()));
            }
        }
        // EDEN_NX2_FRAME_LOG=1 (diagnostic): the load of the last 30 frames, twice a second or so.
        static const bool frame_log = [] {
            const char* value = std::getenv("EDEN_NX2_FRAME_LOG");
            return value != nullptr && value[0] == '1';
        }();
        if (frame_log) [[unlikely]] {
            static u32 frames = 0;
            static double total = 0, longest = 0;
            static u64 sum_draws = 0, sum_entries = 0, sum_wait = 0, sum_front = 0;
            ++frames;
            total += wall;
            longest = (std::max)(longest, wall);
            sum_draws += draws - last_draws;
            sum_entries += entries - last_entries;
            sum_wait += wait - last_wait;
            sum_front += front - last_front;
            static u64 sum_idle = 0, sum_pending = 0;
            sum_idle += front_idle - last_idle;
            sum_pending += front_pending - last_pending;
            if (frames == 30) {
                static std::array<u64, 8> gaps_before{};
                std::array<double, 8> gaps{};
                for (size_t i = 0; i < 4; ++i) {
                    const u64 count = f.gap_count[i].load(std::memory_order_relaxed);
                    const u64 ns = f.gap_ns[i].load(std::memory_order_relaxed);
                    gaps[i] = static_cast<double>(count - gaps_before[i]) / 30.0;
                    gaps[4 + i] = static_cast<double>(ns - gaps_before[4 + i]) / 30e6;
                    gaps_before[i] = count;
                    gaps_before[4 + i] = ns;
                }
                LOG_INFO(Render_Vulkan,
                         "Gaps a frame: front without lists {:.2f} ms, on CPU semaphores {:.2f} ms; "
                         "back idle <20us {:.0f} = {:.2f} ms, <100us {:.0f} = {:.2f} ms, <1ms {:.1f} "
                         "= {:.2f} ms, longer {:.2f} = {:.2f} ms",
                         sum_idle / 30e6, sum_pending / 30e6, gaps[0], gaps[4], gaps[1], gaps[5],
                         gaps[2], gaps[6], gaps[3], gaps[7]);
                sum_idle = sum_pending = 0;
                // AMD: this thread's real clock (its core is its own, see cpu_layout.cpp).
                double ghz = 0;
#if defined(__x86_64__)
                if (Common::g_cpu_caps.rdpru) {
                    const auto read = [](u32 counter) {
                        u32 low, high;
                        asm volatile(".byte 0x0f, 0x01, 0xfd" : "=a"(low), "=d"(high) : "c"(counter));
                        return u64{high} << 32 | low;
                    };
                    static u64 last_mperf = 0, last_aperf = 0;
                    const u64 mperf = read(0), aperf = read(1);
                    if (last_mperf != 0 && mperf > last_mperf && aperf > last_aperf) {
                        ghz = static_cast<double>(aperf - last_aperf) /
                              static_cast<double>(mperf - last_mperf) *
                              static_cast<double>(
                                  Common::g_wall_clock.NsToTicks(std::chrono::microseconds{1})) /
                              1000.0;
                    }
                    last_mperf = mperf;
                    last_aperf = aperf;
                }
#endif
                LOG_INFO(Render_Vulkan,
                         "Frames: {:.2f} ms (longest {:.1f}), {} draws, {} entries, back idle "
                         "{:.2f} ms, front waited for the back {:.2f} ms, {:.2f} GHz, locks taken "
                         "back {}, given {}",
                         total / 30, longest, sum_draws / 30, sum_entries / 30, sum_wait / 30e6,
                         sum_front / 30e6, ghz, Common::SpinWait::g_revoked.exchange(0),
                         Common::SpinWait::g_biased.exchange(0));
                static const s64 bias_after = [] {
                    const char* value = std::getenv("EDEN_NX2_BIAS_LOCK");
                    return value != nullptr ? std::atoll(value) : 64;
                }();
                Common::SpinWait::g_bias_after.store(static_cast<u32>(
                    Common::Nx2Live::Get(Common::Nx2Live::TestF, bias_after)));
                frames = 0;
                total = longest = 0;
                sum_draws = sum_entries = sum_wait = sum_front = 0;
            }
        }
        last = now;
        last_wait = wait;
        last_entries = entries;
        last_front = front;
        last_draws = draws;
        last_flush = flush;
        last_flushes = flushes;
        last_idle = front_idle;
        last_pending = front_pending;
    }

    RenderAppletCaptureLayer(framebuffers);

    if (!render_window.IsShown()) {
        return;
    }

    RenderScreenshot(framebuffers);
    Frame* frame = present_manager.GetRenderFrame();
    frame->is_generated = false;
    frame->generation_index = 0;
    frame->generation_count = 0;

    scheduler.RequestOutsideRenderPassOperationContext();
    blit_swapchain.DrawToFrame(device, rasterizer, frame, framebuffers,
                               render_window.GetFramebufferLayout(),
                               present_manager.SwapchainImageCount(),
                               swapchain.GetImageViewFormat());
    frame_reader.Read(*frame, render_window.GetFramebufferLayout().screen);

#ifdef HAS_LSFG
    void(frame_gen.WantedGenerations(present_manager.MaxExtraFrames()));

    frame_gen.Process(device, frame, present_manager.SwapchainImageFormat(),
                      GuestExtent(framebuffers));

    const size_t generated_frames = frame_gen.GeneratedFrameCount();
    for (size_t generation = 0; generation < generated_frames; ++generation) {
        Frame* generated = present_manager.TryGetRenderFrame();
        if (!generated) {
            break;
        }
        generated->is_generated = true;
        generated->generation_index = static_cast<u32>(generation);
        generated->generation_count = static_cast<u32>(generated_frames);
        blit_swapchain.PrepareFrame(device, generated, render_window.GetFramebufferLayout());
        frame_gen.GenerateInto(device, generated, generation);
        scheduler.Flush(*generated->render_ready);
        present_manager.Present(generated);
    }
#endif

    scheduler.Flush(*frame->render_ready);

    present_manager.Present(frame);
#ifdef HAS_LSFG
    scheduler.DispatchWork();
#endif

    gpu.RendererFrameEndNotify();
    rasterizer.TickFrame();
}

void RendererVulkan::Report() const {
    using namespace Common::Literals;
    const std::string vendor_name{device.GetVendorName()};
    const std::string model_name{device.GetModelName()};
    const std::string driver_version = GetDriverVersion(device);
    const std::string driver_name = fmt::format("{} {}", vendor_name, driver_version);

    const std::string api_version = GetReadableVersion(device.ApiVersion());

    const std::string extensions = BuildCommaSeparatedExtensions(device.GetAvailableExtensions());

    const auto available_vram = static_cast<f64>(device.GetDeviceLocalMemory()) / f64{1_GiB};

    LOG_INFO(Render_Vulkan, "Driver: {}", driver_name);
    LOG_INFO(Render_Vulkan, "Device: {}", model_name);
    LOG_INFO(Render_Vulkan, "Vulkan: {}", api_version);
    LOG_INFO(Render_Vulkan, "Available VRAM: {:.2f} GiB", available_vram);
    LOG_INFO(Render_Vulkan, "{}", Common::DriverShaderCacheDescription());
}

vk::Buffer RendererVulkan::RenderToBuffer(std::span<const Tegra::FramebufferConfig> framebuffers,
                                          const Layout::FramebufferLayout& layout, VkFormat format,
                                          VkDeviceSize buffer_size) {
    auto frame = [&]() {
        Frame f{};
        f.image =
            CreateWrappedImage(memory_allocator, VkExtent2D{layout.width, layout.height}, format);
        f.image_view = CreateWrappedImageView(device, f.image, format);
        f.framebuffer = blit_capture.CreateFramebuffer(device, layout, *f.image_view, format);
        return f;
    }();

    auto dst_buffer = CreateWrappedBuffer(memory_allocator, buffer_size, MemoryUsage::Download);
    blit_capture.DrawToFrame(device, rasterizer, &frame, framebuffers, layout, 1, format);

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([&](vk::CommandBuffer cmdbuf) {
        DownloadColorImage(cmdbuf, *frame.image, *dst_buffer,
                           VkExtent3D{layout.width, layout.height, 1});
    });

    // Ensure the copy is fully completed before saving the capture
    scheduler.Finish();

    // Copy backing image data to the capture buffer
    dst_buffer.Invalidate();
    return dst_buffer;
}

void RendererVulkan::RenderScreenshot(std::span<const Tegra::FramebufferConfig> framebuffers) {
    if (!renderer_settings.ClaimScreenshot()) {
        return;
    }

    const auto screenshot_layers = Tegra::FilterLayerStack(
        framebuffers, renderer_settings.screenshot_layer_stack, screenshot_layer_scratch);

    const auto& layout{renderer_settings.screenshot_framebuffer_layout};
    const auto dst_buffer = RenderToBuffer(screenshot_layers, layout, VK_FORMAT_B8G8R8A8_UNORM,
                                           layout.width * layout.height * 4);

    std::memcpy(renderer_settings.screenshot_bits, dst_buffer.Mapped().data(),
                dst_buffer.Mapped().size());
    renderer_settings.screenshot_complete_callback(false);
    renderer_settings.FinishScreenshot();
}

std::vector<u8> RendererVulkan::GetAppletCaptureBuffer() {
    using namespace VideoCore::Capture;

    std::vector<u8> out(VideoCore::Capture::TiledSize);

    if (!applet_frame.image) {
        return out;
    }

    const auto dst_buffer =
        CreateWrappedBuffer(memory_allocator, VideoCore::Capture::TiledSize, MemoryUsage::Download);

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([&](vk::CommandBuffer cmdbuf) {
        DownloadColorImage(cmdbuf, *applet_frame.image, *dst_buffer, CaptureImageExtent);
    });

    // Ensure the copy is fully completed before writing the capture
    scheduler.Finish();

    // Swizzle image data to the capture buffer
    dst_buffer.Invalidate();
    Tegra::Texture::SwizzleTexture(out, dst_buffer.Mapped(), BytesPerPixel, LinearWidth,
                                   LinearHeight, LinearDepth, BlockHeight, BlockDepth);

    return out;
}

void RendererVulkan::RenderAppletCaptureLayer(
    std::span<const Tegra::FramebufferConfig> framebuffers) {
    const auto capture_layers = Tegra::FilterLayerStack(
        framebuffers, Service::Nvnflinger::LayerStackId::LastFrame, applet_capture_layers);

    if (capture_layers.empty())
        return;

    if (!applet_frame.image) {
        applet_frame.image = CreateWrappedImage(memory_allocator, CaptureImageSize, CaptureFormat);
        applet_frame.image_view = CreateWrappedImageView(device, applet_frame.image, CaptureFormat);
        applet_frame.framebuffer = blit_applet.CreateFramebuffer(device,
            VideoCore::Capture::Layout, *applet_frame.image_view, CaptureFormat);
    }

    scheduler.RequestOutsideRenderPassOperationContext();
    blit_applet.DrawToFrame(device, rasterizer, &applet_frame, capture_layers, VideoCore::Capture::Layout, 1,
                            CaptureFormat);
}

} // namespace Vulkan
