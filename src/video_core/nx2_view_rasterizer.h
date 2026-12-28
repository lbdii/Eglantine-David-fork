// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdlib>
// v180 (EDEN_NX2_RENDER_THREAD=2): what the engines of a channel see as their rasterizer. Each
// call from the GPU back thread first brings the channel's render view (the Maxwell3D copy the
// caches and the rasterizer read) up to date, then forwards. Step 1 of the overlapped split:
// the render thread will read the view while the back writes the engine.

#include "video_core/engines/maxwell_3d.h"
#include "video_core/gpu_split.h"
#include "common/logging.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/nx2_render_queue.h"

namespace VideoCommon {

class Nx2ViewRasterizer final : public VideoCore::RasterizerInterface {
public:
    Nx2ViewRasterizer(VideoCore::RasterizerInterface& real_, Tegra::Engines::Maxwell3D& engine_,
                      Tegra::Engines::Maxwell3D& view_)
        : real{real_}, engine{engine_}, view{view_} {
        last_created = this;
        LOG_INFO(HW_GPU, "nx2 render: proxy {} for engine {} view {}", static_cast<const void*>(this),
                 static_cast<const void*>(&engine_), static_cast<const void*>(&view_));
    }
    static inline RasterizerInterface* last_created = nullptr;

    void Sync(u32 site = 0, const char* who = __builtin_FUNCTION()) {
        if (Nx2Render::Queueing()) {
            // Mode 3: a call that needs its result now (or touches memory the back reads).
            Nx2Render::RenderQueue::Get().NoteSyncCaller(who);
            Nx2Render::RenderQueue::Get().Drain(site);
            engine.Nx2SyncView(view);
        } else if (GpuSplit::OnBackThread()) {
            engine.Nx2SyncView(view);
        }
    }
    /// Mode 3: runs `fn` on the render thread after the state changes made so far.
    template <typename F>
    void Async(F&& fn, const char* who = __builtin_FUNCTION()) {
        if (Nx2Render::Queueing()) {
            auto delta = engine.Nx2TakeDelta(view);
            Nx2Render::RenderQueue::Get().Post(
                [this, delta = std::move(delta), fn = std::forward<F>(fn)]() mutable {
                    Nx2Render::RenderQueue::Get().current_job.store(__PRETTY_FUNCTION__,
                                                                    std::memory_order_relaxed);
                    Tegra::Engines::Maxwell3D::Nx2ApplyDelta(view, *delta);
                    fn();
                },
                who);
            return;
        }
        Sync();
        fn();
    }

    /// v213: for jobs that read none of the 3D engine's state (cache upkeep, barriers): no delta
    /// (taking one copied the draw state, vectors included, for each of ~700k jobs/s). The
    /// state changes so far go with the next stateful job, still ahead of any draw.
    template <typename F>
    void AsyncNoState(F&& fn, const char* who = __builtin_FUNCTION()) {
        if (Nx2Render::Queueing()) {
            Nx2Render::RenderQueue::Get().Post(std::forward<F>(fn), who);
            return;
        }
        Sync();
        fn();
    }

    void Draw(bool is_indexed, u32 instance_count) override { Async([this, is_indexed, instance_count] { real.Draw(is_indexed, instance_count); }); }
    void DrawIndirect() override { Async([this] { real.DrawIndirect(); }); }
    void DrawTexture() override { Async([this] { real.DrawTexture(); }); }
    void Clear(u32 layer_count) override { Async([this, layer_count] { real.Clear(layer_count); }); }
    void DispatchCompute() override { Sync(6); real.DispatchCompute(); }
    bool Nx2DispatchComputeOn(Tegra::Engines::KeplerCompute& engine) override {
        Sync(6);
        return real.Nx2DispatchComputeOn(engine);
    }
    [[nodiscard]] bool Nx2LastDispatchPlain() const override { return real.Nx2LastDispatchPlain(); }
    void ResetCounter(VideoCommon::QueryType type) override { Async([this, type] { real.ResetCounter(type); }); }
    void Query(GPUVAddr gpu_addr, VideoCommon::QueryType type, VideoCommon::QueryPropertiesFlags flags,
               u32 payload, u32 subreport) override {
        Async([this, gpu_addr, type, flags, payload, subreport] {
            real.Query(gpu_addr, type, flags, payload, subreport);
        });
    }
    void BindGraphicsUniformBuffer(size_t stage, u32 index, GPUVAddr gpu_addr, u32 size) override {
        if (Nx2Render::Queueing()) {
            // v215: a light op, run with the next job.
            Nx2Render::RenderQueue::Get().PostBindUniform(&real, static_cast<u32>(stage), index,
                                                          gpu_addr, size);
            return;
        }
        Sync();
        real.BindGraphicsUniformBuffer(stage, index, gpu_addr, size);
    }
    void DisableGraphicsUniformBuffer(size_t stage, u32 index) override {
        AsyncNoState([this, stage, index] { real.DisableGraphicsUniformBuffer(stage, index); });
    }
    void SignalFence(std::function<void()>&& func, bool force_completion) override {
        AsyncNoState([this, func = std::move(func), force_completion]() mutable {
            real.SignalFence(std::move(func), force_completion);
        });
    }
    void SyncOperation(std::function<void()>&& func) override {
        AsyncNoState([this, func = std::move(func)]() mutable { real.SyncOperation(std::move(func)); });
    }
    void SignalSyncPoint(u32 value) override { AsyncNoState([this, value] { real.SignalSyncPoint(value); }); }
    void SignalReference() override { AsyncNoState([this] { real.SignalReference(); }); }
    void ReleaseFences(bool force) override { AsyncNoState([this, force] { real.ReleaseFences(force); }); }
    void FlushAll() override { Sync(); real.FlushAll(); }
    void FlushRegion(DAddr addr, u64 size, VideoCommon::CacheType which) override {
        Sync();
        real.FlushRegion(addr, size, which);
    }
    void FlushQueryResults(DAddr addr, u64 size) override { Sync(); real.FlushQueryResults(addr, size); }
    GpuWrittenList ReadGpuWrittenCommandList(DAddr addr, std::span<u8> out, bool past_sync) override {
        Sync();
        return real.ReadGpuWrittenCommandList(addr, out, past_sync);
    }
    void NoteGpuWrittenCommandListSynced(DAddr page) override { Sync(); real.NoteGpuWrittenCommandListSynced(page); }
    bool MustFlushRegion(DAddr addr, u64 size, VideoCommon::CacheType which) override {
        Sync();
        return real.MustFlushRegion(addr, size, which);
    }
    VideoCore::RasterizerDownloadArea GetFlushArea(DAddr addr, u64 size) override {
        Sync();
        return real.GetFlushArea(addr, size);
    }
    void InvalidateRegion(DAddr addr, u64 size, VideoCommon::CacheType which) override {
        Sync();
        real.InvalidateRegion(addr, size, which);
    }
    void PrepareRegionWrite(DAddr addr, u64 size, VideoCommon::CacheType which) override {
        Sync();
        real.PrepareRegionWrite(addr, size, which);
    }
    void InnerInvalidation(std::span<const std::pair<DAddr, std::size_t>> sequences) override {
        Sync();
        real.InnerInvalidation(sequences);
    }
    void OnCacheInvalidation(PAddr addr, u64 size) override { Sync(); real.OnCacheInvalidation(addr, size); }
    void OnCacheInvalidations(std::span<const std::pair<DAddr, u64>> ranges) override {
        Sync();
        real.OnCacheInvalidations(ranges);
    }
    bool TryCacheInvalidation(DAddr addr, u64 size) override { Sync(); return real.TryCacheInvalidation(addr, size); }
    bool OnCPUWrite(PAddr addr, u64 size) override { Sync(); return real.OnCPUWrite(addr, size); }
    void InvalidateGPUCache() override { AsyncNoState([this] { real.InvalidateGPUCache(); }); } // v208
    void UnmapMemory(DAddr addr, u64 size) override { Sync(); real.UnmapMemory(addr, size); }
    void ModifyGPUMemory(size_t as_id, GPUVAddr addr, u64 size) override {
        Sync();
        real.ModifyGPUMemory(as_id, addr, size);
    }
    void FlushAndInvalidateRegion(DAddr addr, u64 size, VideoCommon::CacheType which) override {
        Sync();
        real.FlushAndInvalidateRegion(addr, size, which);
    }
    void WaitForIdle() override { AsyncNoState([this] { real.WaitForIdle(); }); } // v208: a GPU barrier, in order
    void FragmentBarrier() override { AsyncNoState([this] { real.FragmentBarrier(); }); }
    void TiledCacheBarrier() override { AsyncNoState([this] { real.TiledCacheBarrier(); }); }
    void FlushCommands() override { AsyncNoState([this] { real.FlushCommands(); }); }
    void TickFrame() override { AsyncNoState([this] { real.TickFrame(); }); }
    bool AccelerateConditionalRendering() override {
        // v208: with no host conditional rendering to compare (override or mode True/False), the
        // call only ends host conditional rendering and answers false: post it, don't drain.
        // It was 9k drains/s, ~70% of the back's wait.
        if (Nx2Render::Queueing()) {
            using RE = Tegra::Engines::Maxwell3D::Regs::RenderEnable;
            const auto& r = engine.regs;
            if (r.render_enable_override != RE::Override::UseRenderEnable ||
                r.render_enable.mode == RE::Mode::True || r.render_enable.mode == RE::Mode::False) {
                Async([this] { (void)real.AccelerateConditionalRendering(); });
                return false;
            }
        }
        Sync();
        return real.AccelerateConditionalRendering();
    }
    bool AccelerateSurfaceCopy(const Tegra::Engines::Fermi2D::Surface& src,
                               const Tegra::Engines::Fermi2D::Surface& dst,
                               const Tegra::Engines::Fermi2D::Config& copy_config) override {
        Sync();
        return real.AccelerateSurfaceCopy(src, dst, copy_config);
    }
    bool AccelerateTemporalUpscale(const Tegra::Engines::Fermi2D::Surface& src,
                                   const Tegra::Engines::Fermi2D::Surface& dst,
                                   const Tegra::Engines::Fermi2D::Surface& motion_vectors,
                                   const Tegra::Texture::TICEntry* depth, std::array<f32, 2> jitter,
                                   std::array<f32, 2> motion_scale) override {
        Sync();
        return real.AccelerateTemporalUpscale(src, dst, motion_vectors, depth, jitter, motion_scale);
    }
    bool AccelerateCameraMotionUpscale(const Tegra::Engines::Fermi2D::Surface& src,
                                       const Tegra::Engines::Fermi2D::Surface& dst) override {
        Sync();
        return real.AccelerateCameraMotionUpscale(src, dst);
    }
    bool SupportsGameDlssNetwork() const override { return real.SupportsGameDlssNetwork(); }
    bool UsesNvidiaDlss() const override { return real.UsesNvidiaDlss(); }
    bool CanProbeGameDlssOutput() const override { return real.CanProbeGameDlssOutput(); }
    std::optional<VideoCore::GameDlssProbe> ProbeGameDlssOutput(
        const Tegra::Engines::Fermi2D::Surface& src, const Tegra::Engines::Fermi2D::Surface& dst) override {
        Sync();
        return real.ProbeGameDlssOutput(src, dst);
    }
    Tegra::Engines::AccelerateDMAInterface& AccessAccelerateDMA() override {
        Sync();
        return real.AccessAccelerateDMA();
    }
    void Nx2OnListEpoch(u64 epoch) override {
        real.Nx2OnListEpoch(epoch);
    }
    void AccelerateInlineToMemory(GPUVAddr address, size_t copy_size, std::span<const u8> memory) override {
        if (false) {
            // v194 (off: the front then read these bytes before the render thread wrote them).
            Nx2Render::RenderQueue::Get().NotePendingWrite(address, address + copy_size);
            std::vector<u8> bytes(memory.begin(), memory.end());
            Async([this, address, copy_size, bytes = std::move(bytes)] {
                real.AccelerateInlineToMemory(address, copy_size, bytes);
            });
            return;
        }
        // v212: guest words now on the back (the guest CPU polls some of them), caches later on
        // the render thread. It was ~3k waits/s, a third of the back's time. EDEN_NX2_I2M_SPLIT=0
        // goes back to waiting.
        static const bool split = [] {
            const char* v = std::getenv("EDEN_NX2_I2M_SPLIT");
            return v == nullptr || v[0] != '0';
        }();
        if (split && Nx2Render::Queueing() && real.Nx2InlineWriteGuest(address, copy_size, memory)) {
            std::vector<u8> bytes(memory.begin(), memory.end());
            AsyncNoState([this, address, copy_size, bytes = std::move(bytes)] {
                real.Nx2InlineCaches(address, copy_size, bytes);
            });
            return;
        }
        Sync(7);
        real.AccelerateInlineToMemory(address, copy_size, memory);
    }
    void LoadDiskResources(u64 title_id, std::stop_token stop_loading,
                           const VideoCore::DiskResourceLoadCallback& callback) override {
        real.LoadDiskResources(title_id, stop_loading, callback);
    }
    void InitializeChannel(Tegra::Control::ChannelState& channel) override { real.InitializeChannel(channel); }
    void BindChannel(Tegra::Control::ChannelState& channel) override { real.BindChannel(channel); }
    void ReleaseChannel(s32 channel_id) override { real.ReleaseChannel(channel_id); }
    void RegisterTransformFeedback(GPUVAddr tfb_object_addr) override {
        Sync();
        real.RegisterTransformFeedback(tfb_object_addr);
    }
    bool HasDrawTransformFeedback() override { Sync(); return real.HasDrawTransformFeedback(); }

private:
    VideoCore::RasterizerInterface& real;
    Tegra::Engines::Maxwell3D& engine;
    Tegra::Engines::Maxwell3D& view;
};

} // namespace VideoCommon
