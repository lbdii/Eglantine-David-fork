# Splitting the GPU back thread (design notes, 2026-12-18)

Goal: the back thread (GPUBack) is the single-thread limit in heavy scenes (OoT Kokiri Forest:
~4,800 draws/frame at ~3.4 µs/draw, GPU at 55-75 %). Split its work so FPS can follow the GPU.

## Where the back's time goes (v156 sampler, inclusive)

| Part | Share |
|---|---|
| RasterizerVulkan::Draw (from DrawEnd) | ~59 % |
| - GraphicsPipeline::ConfigureImpl | ~47 % |
| - - uniform binds (BindHostGraphicsUniformBuffer) | ~11 % |
| - - texture handles (handle programs) + FillImageViews | ~8-10 % |
| - - DoUpdateGraphicsBuffers / geometry buffers | ~9 % |
| Kepler compute (QMD dispatches, ~22/frame) | ~10 % |
| Register replay outside draws (CallMethod, StateMethod runs, cb binds, cb data) | ~10-15 % |
| Query reports (~0.8 per draw) | ~3-4 % |
| Idle spin (front not ahead) | ~8 % |

## CPU budget (i5-12600KF, 6 P + 4 E cores)

pq layout: emulated cores 0-3 on P0-P3 first hardware threads, 4-5 and VulkanWorker on their
second ones, front alone on P4, back alone on P5. P4/P5 second hardware threads are idle.
A render thread can only take one of those: sharing a physical core through SMT gives ~+20-30 %
combined throughput, so the split is worth about +20-30 % FPS at best on this CPU.

## Existing step 1

`EDEN_NX2_RENDER_THREAD=1` (nx2_render_thread.h, gpu_split.cpp): every draw runs on "GPURender"
while the back waits. Works in OoT; costs ~12 % (hand-over without overlap).

## Hazards found

1. Draw N reads Maxwell registers, cbuf bindings, draw_state and dirty flags while the back
   replays draw N+1's writes: needs a render-side copy of that state (delta of changed registers
   per hand-over, dirty flags OR-ed and cleared on the back side).
2. Draw N reads guest memory (uniforms, texture handles, TIC/TSC, vertex/index data) while the back
   writes the next draw's constant buffer data (~17 words per draw, ReplayConstBufferWords ->
   WriteBlockCached). Either the cb writes become ordered jobs on the render thread, or uniform
   bytes are snapshotted on the back at hand-over.
3. The per-draw forwarded macro (FrontRunMacro ForwardCall thunk) reads guest memory on the back
   (ForwardRead) that pending cb-write jobs may target: needs an overlay of pending cb writes
   (like the front's cb overlay) or a barrier (which kills the overlap).
4. Query reports and semaphore releases: the front's acquire logic waits for "consumed by the
   back"; with an asynchronous render thread it must wait for "executed by the render thread".
5. Buffer/texture/query caches are single-threaded: only the render thread may touch them; every
   other rasterizer call from the back needs a barrier (render idle) or must become a job.

## Plan (each step behind a switch, A/B-able live where possible)

1. Render-side Maxwell3D state copy + changed-register bitmap (ProcessDirtyRegisters and the other
   register write paths mark it); sync at every hand-over and before every barrier call.
2. Draws, cb binds, cb data writes and query reports as ordered jobs; everything else barriers.
3. Overlay of pending cb writes for back-side guest memory reads (ForwardRead and the like).
4. "Executed" position for the front's waits (acquires, drains) = render thread progress.
5. Placement: render thread on P5's second hardware thread (beside the back).

## 2026-12-19 update (v175-v177)

- Heavy market view (user's live camera): 3,170 draws/frame, back 95 % busy, 46-48 fps even
  unlocked: back-bound. v175 removed the dynamic-resolution render target churn there (~10 % of
  the back: Clear -> FindOrInsertImage -> JoinImages; creations 570-1,500 -> ~70 per 600 frames).
- Save-load view (camera behind Link): ~1,900 draws, back ~70 %, front ~60 %, guest cores ~85 %:
  limited by the game's own frame preparation (first submit ~16 ms after the previous present).
- Guest JIT profile (EDEN_NX2_JIT_MAP=1 + nx2_sample on CPUCore_N, v177): flat, >1,600 blocks;
  hottest = nn::os mutex lock/unlock (CASA/CASL, ~7 %). LSE atomics end the JIT block
  (AtomicFinish); global monitor already skipped (Auto). cpu_accuracy Unsafe: no gain.

## Shadow-state design for an overlapped render thread (next)

Access census in the draw path: maxwell3d->regs 90, ->draw_manager 29, ->dirty 21, ->state 11,
->root_tables 2, ->engine_state 1 (renderer_vulkan, buffer_cache, texture_cache, shader_cache).

1. A second Maxwell3D ("render view") the rasterizer binds instead of the channel's engine.
   The back replays into the real engine; Maxwell3D::CallMethod / ProcessDirtyRegisters mark a
   written-register bitmap. Hand-over (per draw, clear, query, compute dispatch): copy written
   registers, OR dirty flags into the view and clear them on the engine, copy state.shader_stages
   cb bindings that changed, draw_manager draw_state (incl. inline index data), root tables,
   engine_state. Step 1 = do this with RunSync (no overlap) to validate the view.
2. Ordered job queue to the render thread: draws, clears, cb data writes (ReplayConstBufferWords
   becomes a job carrying its words), query reports, compute dispatches, any other rasterizer
   call. Back-side guest-memory reads (ForwardRead, macro reads) consult an overlay of queued cb
   writes or wait for the render thread to drain (barrier).
3. Front's waits (acquire/drain) use the render thread's executed position.
4. Placement: render thread on P5's second hardware thread.

## 2026-12-20: render thread (mode 3) after the owner check

- v200 owner check found the back flushing the Vulkan scheduler from the idle hook while the
  render thread recorded (likely BSOD cause: dxgmms2.sys IRQL fault). v202 runs the idle hook
  only when the queue is idle.
- Deadlock (v202-v206): an InnerInvalidation posted to the render thread waited for a cache lock
  the back held while draining. Posting reverted; FlushCaching drains only when the accumulator
  is non-empty; accumulator + page_stash guarded by a spin lock; Post/Flush/Drain on the render
  thread run in place; rasterizer entry points drain before taking cache locks (v205).
- Sampling GPURender with EDEN_NX2_SAMPLE froze the process (suspended while holding a lock):
  do not sample the render thread.
- Drain removal: AccelerateConditionalRendering posted when no host compare (v208),
  MustFlushRegion/GetFlushArea no longer drain (v211), I2M split guest write / caches (v212),
  stateless jobs skip the delta (v213), cb writes + uniform binds as arena "light ops" (v215).
  5 fps -> 22-24 fps at the heavy market view.
- Remaining: every KeplerCompute dispatch (~150/frame) drains (back ~33% waiting); render thread
  only ~34% in jobs; back otherwise waits for the front. Even without compute drains the estimate
  is ~33 fps, below mode 0 (~52; ~40 with the user's background app). Mode 3 parked; config 0.
  Posting computes needs a KeplerCompute render twin (native state, exceptions used for rejected
  programs, ProcessOcarinaUpscale mutates the engine).

## 2026-12-20: sampler made safe (v217), mode 0 profile at the heavy view

- The sampler froze the emulator (boot, and GPURender): it called RtlLookupFunctionEntry,
  GetModuleHandleEx and the heap while the target was suspended. v217 unwinds with its own copy
  of each image's .pdata table, copies the stack top, and does everything else after resuming.
- Mode 0, market view (~40 fps with the user's background app): GPUBack 6252 samples/10 s, of
  which ~2700 (43%) waiting for work (atomic wait + BackLoop spin). DrawEnd/PrepareDraw 26%,
  compute ~4%. The back is not the limit there; guest cores 47-67% each, none saturated:
  guest-side latency (JIT, kernel waits/wakes) sets the frame time.

## 2026-12-20 (PC idle): native LSE atomics, back profile again

- v218: dynarmic A64 32/64-bit CAS/LDADD/LDCLR/LDEOR/LDSET/LD*MAX/MIN/SWP as one host atomic
  (A64AtomicCAS/RMW opcodes; fault stub runs them through the callbacks). Stable. A/B at the
  market view: 51-52.5 fps both ways, guest 129-130 ms CPU per frame both ways: neutral.
  Config keeps EDEN_JIT_NATIVE_LSE=0.
- The ~40 fps/"back 43% idle" profile earlier was taken with the user's other app running. PC
  idle: ~52 fps, GPUBack 87%, sampler 6359/10 s: ~25% waiting for the front (atomic wait +
  spin), DrawEnd 43% (PrepareDraw 35%), compute ~5%; ~1.75 us of back time per draw, flat.

## 2026-12-20 afternoon: back profile breakdown, page churn

- Zone profiler (EDEN_NX2_GPU_PROFILE, distorts: turns off the fast Maxwell path): per draw the
  back spends most in update buffers, configure, read handles, bind stage buffers, fill image
  views, pipeline lookup, dynamic state; no zone dominates.
- Sampler (PC idle): ~21% of back samples in system DLLs, of which ~11% the idle wait; ~1.5%
  VirtualProtect (HostMemory::Protect), ~1.7% UpdatePagesCachedBatch.
- EDEN_NX2_CACHE_STATS=1 (v219-v221): ~3.7k page protect + 3.8k unprotect calls/s, nearly all
  from buffer pages (~1 page each). Flap histogram: almost all on pages already past the volatile
  threshold: pages written by both CPU and GPU (a GPU write drops them from volatile and
  re-protects them; needed so GPU data is not overwritten by a stale re-upload). Removing this
  churn would need per-page CPU/GPU byte ranges; worth ~3% of back time at most.

## 2026-12-20: draw repeat measurement (v222, EDEN_NX2_DRAW_STATS=1)

- Market view: ~130k draws/s (~2600/frame). Same pipeline as the previous draw: 60%. Same
  pipeline AND identical descriptor payload: 0.5%. Draws are distinct objects (their own uniform
  data, often their own textures): a cache that replays a whole unchanged draw would almost never
  hit. Descriptor-buffer path unused here (descriptor sets / push descriptors).

## 2026-12-20: uniform binds, acquire options

- EDEN_NX2_BIND_STATS (OnDraw call added in v223): 5.6 small uniform binds/draw, 59% equal to the
  slot's previous bytes; probes say ~1 us/draw but the probe timers inflate it: the sampler puts
  all uniform-bind self time at 2.4% of the back (CopyBytesAvx2 into the stream buffer ~1.4%).
- acquire_back_wait + acquire_skip_writer switched on live at the market: 8 fps, then the
  emulator froze. They stay off for OoT.
- Back idle ~11% (2000 front acquire-trigger waits/s, ~55 us gap each); eager publish already
  exists. No single back item above ~2.5% remains.

## 2026-12-20: PLAN — mode 3 (render thread) completed: asynchronous compute

Goal: GPUBack = register replay + 3D state; GPURender = all cache work, Vulkan recording, and now
compute dispatches too. In mode 3 at the market every compute dispatch (~150/frame) drained the
render queue and ran on the back: ~33% of the back waiting; mode 3 reached 22-24 fps (mode 0 ~52).

### Step 1: compute twin (posted dispatches)
- State the Vulkan DispatchCompute path reads from KeplerCompute: regs (code_loc, tic, tsc,
  const buffers...), launch_description (QMD), GetIndirectComputeAddress() (indirect_compute /
  pending_indirect_grid), IsNativeMode(), IsDlssDispatch(), GetTICEntry/GetTSCEntry (via regs),
  ProcessOcarinaUpscale (mutates engine: check what), compute pipeline Configure(KeplerCompute&).
- Readers: RasterizerVulkan (vk_rasterizer.cpp ~2670-2760), PipelineCache (CurrentComputePipeline,
  ~1271/1383/4468), ShaderCache (shader_cache.cpp 115/312), BufferCache (858, 2793), TextureCache
  (1322-1330), ComputePipeline::Configure. Each holds its own kepler_compute pointer
  (ChannelSetupCaches, set at BindChannel).
- Twin: a second KeplerCompute per channel (like render_dma for MaxwellDMA). A posted job copies
  the snapshot (regs, launch_description, indirect address, mode flags) into the twin, points the
  four caches' kepler_compute at the twin, dispatches, points them back.
- Results: the native path (kepler_compute.cpp ~840-930) uses DispatchCompute's exceptions
  (rejected programs, DLSS chain, photo upscale, Star Fox network). Post only when the program
  dispatched fine before and no DLSS chain / photo upscale is active; return true (predicted).
  First-time programs and special cases keep the sync path (drain, run on the back).
- ProcessLaunch (non-native) path: same.
### Step 2: cheaper handoff
- Mode 3 back cost per frame was ~2x mode 0 even with draws moved: per-job Nx2TakeDelta copies
  (draw_state with vectors, State), std::function allocations. Copy only dirty registers; move
  draw_state buffers; pool jobs.
### Step 3: measure, then remove the next drains (DispatchCompute busy waits, inline, channel).

### Step 1 done (v225): posted compute dispatches
- KeplerCompute::Nx2TryPostDispatch / Nx2NoteSyncDispatch (kepler_compute.cpp end), twin built in
  ChannelState::BindRasterizer (render_compute), RasterizerVulkan::Nx2DispatchComputeOn swaps the
  four caches' kepler_compute to the twin. Programs post after 2 plain runs; a posted run that is
  not plain revokes the program. EDEN_NX2_POST_COMPUTE=0 turns it off.
- Mode 3, same spot: 99.3% of dispatches posted, compute waits ~0; 22-24 -> 29 fps; image OK.
- New picture (sampler, mode 3): GPUBack ~57% idle (BackLoop spin + atomic wait), Drain ~14%
  (Nx2BackRead: back reads overlapping pending writes ~8%); GPURender ~48% in jobs. Neither thread
  is saturated: latency chain front -> back -> render (semaphore releases and fences now land on
  the render thread, the front's acquires wait for them). Next: find what the front waits on in
  mode 3 (GPU profile front waits by site) and let it see releases earlier.

### 2026-12-20: why mode 3 stalls on acquires (v226)
- EDEN_NX2_ACQUIRE_STATS in mode 3: the front waits ~640 ms/s at acquire triggers, ~1500 waits/s,
  for "writer" entries ahead of it (compute launches 0x107/0xb0, 3D draw ends 0x585): their
  memory effects now happen on the render thread, so each wait is the back + render queue
  latency (0.5-1 ms) instead of the back's alone. GPUBack and GPURender then both idle ~50%.
- acquire_skip_writer: no effect (the slots are GPU-written). acquire_back_wait: 7 fps; v226
  drains the render queue in BackWaitAcquire, still 7 fps: the awaited releases come later in the
  stream (other channels / later entries), so the back waits for its 8 ms limit each time.
- Conclusion: OoT synchronises the command stream with GPU-side writes ~50 times a frame; any
  split that moves recording behind another queue adds that queue's latency to every sync. Mode 3
  stays experimental (config 0). Keep v225's posted compute (helps mode 3 if a future design
  removes the writer waits, e.g. marking writer ranges GPU-modified on the back at post time).

## 2026-12-20 evening (unattended): mode 0 crumbs
- v227 EDEN_NX2_ALLOC_STATS (global operator new per-thread caller stats): GPUBack makes ~61k
  heap allocations/s (std::function in kepler_compute.cpp:419/452 QMD tracing lambdas, RangeSet
  impl allocations in BufferCache::CommitAsyncFlushes, InnerFence make_shared, word_manager range
  vectors, VertexInputState cache misses ~2.4k/s): ~0.6% of back time at most.
- Live A/B at the latest save (~55 fps): storage_binding_cache, preflush_aging (also 70 s on):
  neutral; preflush_aging adds stalled reads of dropped blocks. All stay off.
- v228: memory manager accumulator spin lock only in mode 3 (it was 0.7% of the back in mode 0).
- Remaining back self-time items are each <2% (cache lock contention with the fencing thread
  1.9%, uniform copies 1.4%, shared_ptr refcounts 1%).

## 2026-12-20 22h: PLAN — parallel draw lookups ("lookahead window")

User approved (after the corrected estimate: +5-10% fps, +13% at best). Design:

1. Window: at DrawEnd (mode 0), instead of PrepareDraw now, the back keeps up to K (8-16) draws
   pending. For each it takes a compact snapshot of what the lookups read (per stage: const
   buffer addresses/enables, program addresses, TIC/TSC pool bases and limits, via_header_index,
   render target registers needed for the pipeline key) — NOT the 14 KiB register file.
2. Workers (2-3 threads) run the pure part per pending draw: pipeline key + lookup (read-only
   find in the pipeline map; a miss = "needs serial"), texture handle reads from guest memory
   (read_handle / handle programs: guest memory reads only), descriptor table resolution of
   handles to TIC/TSC entries (guest memory), sampler ids (GetSamplerId: map find), image view
   ids (lookup only; any creation/refresh = "needs serial").
3. Commit on the back, in order: if the cache generation (bumped by every mutation of the
   texture/buffer/pipeline maps and slot vectors) is unchanged since the worker ran, use its
   results; else redo serially. Then buffers, uploads, descriptors, Vulkan recording as today.
4. Flush the window (commit all) at every sync point: any non-draw rasterizer call (clear,
   compute, queries, fences, memory flush/invalidate, channel bind), FlushCaching, and when the
   front waits for the back (FrontWaitsForBack), so acquires never wait on a pending draw.
5. Read-side safety: workers may run while the back mutates caches only if the structures they
   read are stable: SlotVector storage must not move (reserve/chunked), hash maps need a
   read-safe variant (open addressing with generation, or a copy published per window).
   Simplest first cut: workers only run while the back is NOT mutating caches — the back keeps
   replaying registers (which touches no cache) while workers resolve the window, and the window
   commits after workers finish. This needs no concurrent containers.
Milestones: (a) measure per-draw time split of the lookups on the hit path (Nx2Profile zones
with the fast Maxwell path kept on); (b) snapshot + serial "worker" in place (same thread) to
validate correctness; (c) real worker threads; (d) A/B; EDEN_NX2_DRAW_WINDOW=0 off switch.
- Milestone (a) measured (sampler, mode 0, self time by inline chain, v218 market): texture
  handle reads + image view/sampler lookups 4.1%, pipeline lookup 1.2% of GPUBack samples
  (~5-9% once the untruncated tail is counted); buffers 6.7% (mostly uploads/copies: serial),
  outside DLLs 20.8%, idle 11.6%. The parallelizable part is below 10% of the back: after the
  window's own costs (snapshots, handoff, validation) the net gain would be ~0-4%.

## 2026-12-20 23h: KEY FINDING — at the latest save GPUBack does not set the frame rate
- v229 EDEN_NX2_PASS_STATS: 3218 draws/frame; main 1080p pass 666+736 draws; sun shadow = three
  1600x1600 depth-only cascades, 460+539+225 draws (38% of draws); 960x540 passes ~190.
- v230 EDEN_NX2_OOT_SHADOW_SKIP=7 (cascades redrawn every other frame, staggered; image looked
  right): 608 draws/frame skipped, fps 55 -> 54.3 (no gain).
- v231 EDEN_NX2_DEBUG_DRAW_SKIP=3 (3 of 4 draws skipped, debug only), speed limit off: 55.7 fps.
- Presents never block on the GPU fence (0 us); frame 18.3 ms. Guest threads (list_threads x25):
  sead::MainThread waits on arbitration 64%, runnable 20%; BaseProcExecutor0-5 runnable ~40%,
  ModuleSystemWorker1-5 ~30%: the game's own CPU frame (job system on 6 emulated cores, ~4 busy)
  is the limit here. Next lever: guest CPU emulation (JIT, scheduling, wake latency), not GPUBack.
- Wake stats (EDEN_NX2_WAKE_STATS, v231, latest save): ~40k wakes/s, runnable-but-waiting time
  ~0.8 s/s, per emulated core ms/s ~90 255 60 85 115 170: threads queue behind others pinned to
  the same core (BaseProcExecutorN, ModuleSystemWorkerN, NavMesh, audio share cores 1-5).
- v232 EDEN_NX2_WIDE_AFFINITY=1 (OoT threads may run on any process core, guest still sees its
  mask): the game crashed right after the save loaded (jump to address 0): OoT relies on its
  threads staying on their cores. Off; do not retry.
- Emulated cores already run one per P-core (hybrid layout), other threads on E-cores. The
  remaining lever for this spot is the emulated cores' speed (JIT code quality).

## 2026-12-21 (night): guest CPU side at the ranch save (~55 fps, frame 18.1 ms)

- EDEN_NX2_TIMELINE: first GPU submit 15.2 ms after the previous present, last 0.1 ms before
  it; front/back done at the present, waited 0: the frame is the game's own CPU preparation.
- v235 EDEN_NX2_BUSY_STATS (share of time with N emulated cores busy): 6:39% 5:17% 4:5% 3:7%
  2:12% 1:15% 0:4%, mean 4.1 cores. CPUCore_1 samples: JIT 66%, idle 27%, kernel ~5%.
- SVCs/s: SleepThread ~20k (yield(-1) 17.6k real after coalescing; ~10k polls of ~20 us by
  the job workers, lr in a scan-then-sleep loop), WaitForAddress/SignalToAddress ~17k each,
  ArbitrateLock/Unlock ~6k each.
- Neutral or worse (all ~55 fps, noise +-1): idle spin 30/200 us (1000 us: 42 fps), v233
  EDEN_NX2_OOT_SHORT_SLEEP_US=5 (polls 25 -> 11 us), layouts pg (55-57) / v234 "pc" (54-55,
  back 97-99%), v236 EDEN_NX2_OOT_MAIN_BOOST=1 (MainThread 44 -> 43), speed limit off,
  v232 wide affinity (crash). Config back to pq, none of these switches set.
- Conclusion: the critical path is guest code itself (main thread + workers on cores 0-1,
  already alone on their P-cores). Next: JIT code quality for core 0's hot code (profile
  CPUCore_0 with EDEN_NX2_JIT_MAP=1, group blocks by guest function, look for HLE candidates).

## 2026-12-21 (evening): JIT code quality (dynarmic x64), ranch save

Dynamic profile: v239 sampler writes, for each dumped block, the sampled host offsets
(EDEN_NX2_SAMPLE=CPUCore_N + EDEN_NX2_JIT_MAP=1 + EDEN_NX2_JIT_DUMP=<dir>: <pc>.bin + <pc>.off).
Classified with objdump (scripts in the session: ana.py/dyn.py).

| version | switch | fps (limiter on / off) | notes |
| --- | --- | --- | --- |
| v236 | - | 55 / 55 | baseline |
| v237 | EDEN_JIT_REG_MOVES=2 (move value to a free reg in SpillRegister) | crash after load | some emitter relies on unallocated regs; not found |
| v238 | EDEN_JIT_REG_MOVES=1 (UseScratch copies into a free reg instead of spilling the value) | 56.5-57.1 (off: 54.6-54.9) | stack spills 11% -> 4% of host insns |
| v239 | EDEN_JIT_ZEXT_ALIAS=1 (ZeroExtendWordToLong of GetW / VectorGetElement32 aliases) | no change | kept |
| v240 | EDEN_JIT_NO_FRAME=1 (no per-block rbp frame) | 59.0 (off: 56.2-57.0) | ~12% of samples sat on those 3 insns |
| v241 | exclusive monitor slots one per 128 B (no switch) | 58-59 / 59.4-60.0 | atomics samples 7.3% -> 3.5% (false sharing) |
| v242 | EDEN_JIT_FAST_FORWARD_LINK=1 (forward direct links skip the halt check) | 60 (capped) / 61.8-62.2 | |

Remaining (core 1, v241): ~10% of samples on block entry (offset 0), guest state traffic,
NZCV store+reload around conditional terminals (lahf/seto/store, load/sahf), a stack spill
when lahf needs rax. arm64/loongarch64/riscv64 exclusive_monitor.cpp still use the old fields
(not built for Windows x64).
| v243 | EDEN_JIT_NZCV_REUSE=1 (conditional branch/select right after the NZCV store take it from the register) | 60 / 62.3-62.6 | neutral, kept |

Installed: v243, config with EDEN_JIT_REG_MOVES=1, EDEN_JIT_ZEXT_ALIAS=1, EDEN_JIT_NO_FRAME=1,
EDEN_JIT_FAST_FORWARD_LINK=1, EDEN_JIT_NZCV_REUSE=1 (all removable one by one if a game breaks).

## 2026-12-22 night: market fountain save (user saved there; load.sh 58 loads it)

- Baseline v243/v244 at the fountain: ~57 fps unlimited, 56.3 limited. Timeline: first submit
  15.1 ms after the previous present (frame 17.5 ms): still the guest CPU. Busy cores: 0:6.7%
  1:16.8% ... 6:30%, mean 3.7. GPUBack 93-95% (not limiting yet).
- v244 EDEN_JIT_SUPERBLOCK=1 (follow B) / =2 (B and BL): works, no gain (55-57). Off.
- EDEN_NX2_IPC_MIN_US=0 (no HLE reply hold): no change.
- EDEN_NX2_IPC_TIMING=1: nx2:nvsrv::11 (Ioctl2 = GPFIFO submit) 632/s at 69 us each = 0.76 ms
  a frame, the pushbuffer snapshot copy (MKW fix). v245 EDEN_NX2_OOT_PB_SNAPSHOT=0 skips it for
  OoT only: 9 us a submit, 58-59.7 fps unlimited (+3%). Image fine at the fountain; to watch in
  play: anything drawn with the next frame's data (flicker at frame ends).
- v246-v248 EDEN_NX2_BUSY_STATS adds "alone:" (thread running while only one core is busy) and
  "all idle until:" (thread whose wake ends a stretch with every core idle, via the scheduler's
  highest-priority thread). Fountain: alone time spread (MainThread 88, BaseProcExecutor0/2/3,
  NavMesh, Presentation ~1-2% each); all idle (7.5-9.5%) ends with Presentation Thread (2.7%)
  and MainThread (2%): the game waits for its vsync/present signal (frames just over 16.7 ms
  miss a vblank).
- v249 EDEN_JIT_REG_MOVES=3 (move a value out of a fixed register to a free one in ScratchImpl,
  not in HostCall): works, no gain (57-58.4). Back to 1.
- Spike frames (28-46 ms) every 2-5 s at the fountain: EDEN_NX2_IDLE_DUMP=1 shows the back
  starved while the front waits in ReadGpuWrittenCommandList -> WaitSubmittedTick (GPU-written
  command lists: the front waits for the GPU to finish the compute that writes them); List
  speculation: 0 parsed without waiting, ~15k refreshed/s, 3% changed. Next lead for the
  spikes (and maybe Pokopia's 2 s stutter).
Config now: v249 installed, EDEN_JIT_REG_MOVES=1, ZEXT_ALIAS, NO_FRAME, FAST_FORWARD_LINK,
NZCV_REUSE, EDEN_NX2_OOT_PB_SNAPSHOT=0.
- Spike frames at the fountain (12-30 a minute, 28-46 ms): v250 EDEN_NX2_FRONT_HITCH_MS=<ms>
  (front waits for the back logged from that many ms; list copy waits too), v251/v254
  EDEN_NX2_IDLE_DUMP=1 + EDEN_NX2_IDLE_DUMP_AFTER=<s> (stacks when the front waited 12 ms for the
  back), v252 EDEN_NX2_LIST_MISS_LOG=1 (FlushGpuWrittenCommands counts, copy miss reasons),
  v253 EDEN_NX2_FINISH_LOG=<ms> (Scheduler::Finish waits with caller).
  * The spikes are the front waiting 10-25 ms for the back at acquire triggers (the game's
    semaphore acquires), then the back starving while the front catches up.
  * During loading (first ~105 s incl. boot) the back waits in Scheduler::Finish (buffer/texture
    downloads, FlushGpuWrittenCommands of new list pages). In steady play: no Finish over 5 ms,
    no FlushGpuWrittenCommands flush; the back is simply busy with draws (ordinary stacks).
  * So in heavy frames GPUBack itself is too slow (93-95% busy on average): the spikes are
    GPUBack throughput again. vsync mode (Mailbox) changes nothing. list copy waits: mean
    0.42 ms, ~13 submissions in flight.
- GPUBack sampler at the fountain (v254): flat. Draws (PrepareDraw and below) ~44% inclusive,
  compute dispatches ~5%, ntdll/ucrtbase ~15% self (QueryCache CounterReport std::function ->
  ntdll 2.9%, HostMemory::Protect 1.3%, memcpy/memcmp). No single hot spot. Installed: v254
  (diagnostics only behind switches), config clean.
- v255: QueryCache::CounterReport operation captured 32 bytes: libstdc++ std::function keeps 16
  inline, so every report allocated and freed (ntdll heap ~3% of GPUBack). Now 16 bytes (query and
  pointer looked up again). Always on. EDEN_NX2_VI_SKIP=1: UpdateVertexInput skips the lookup and
  SetVertexInputEXT when the layout is the one recorded last in this command buffer (reset by
  Dirty::VertexInput and by pipelines with static vertex input). Fountain: 57.4-59.3 fps, spikes
  ~12 per 45 s, image fine; no clear gain measured. Kept on.
- Backups on the user's PC: D:\SWITCH 2\eglantine-za\notes\ (this journal as "Journal emulation
  OoT.md" and eglantine-source-modifs-vNNN.tar.gz = git diff against f0acd825 + untracked files).
- v256 EDEN_NX2_SAMPLE_GATE=<ms> (with EDEN_NX2_SAMPLE=GPUBack): samples only while the front has
  waited that long for the back. Found the back ASLEEP in 56% of those samples.
- v257 FIXED THE SPIKES. This libstdc++ (MinGW) has no native std::atomic::wait: it sleeps on a
  condition variable shared by hash bucket. Front and back slept at the same time until another
  event woke one, 10-25 ms later. The exact race inside the library was not traced; the A/B
  below is the evidence. common/nx2_wait_address.h uses WaitOnAddress/WakeByAddressAll for
  GpuSplit wake/front_wake; EDEN_NX2_NATIVE_WAIT=0 goes back. Fountain, same exe:
  native 59.7-60.0 fps, 1 spike/60 s (twice); off 58.5-59.5 fps, 17 spikes/60 s. Unlimited 61.1-61.4.
  CORRECTION: the v250-v254 conclusion above ("the spikes are GPUBack throughput") was wrong.
  Not specific to OoT. nx2_render_thread.h / RenderThread (mode 3) still use std::atomic::wait:
  mode 3 measurements may have suffered from it. Pokopia's 2 s stutter: to retest with v257.

## 2026-12-22 (03h): fountain, WALKING with the camera moving (user plays, bin/mv.sh measures)
- Standing 59-60 fps, ~1 spike/min; walking 52-58 fps, 42-59 spikes per ~110 s (one later run
  47-57 with 94 in 77 s: large run-to-run variation, compare several runs).
- v258: TickFrame freed idle feedback shadows after runtime.Finish() (7 waits, up to 30 ms): now
  freed once the GPU passed a tick, no wait. Collector was in high-priority mode (expected 8.5 GB)
  and downloaded images synchronously (29 waits): EDEN_NX2_TC_EXPECTED_MIB=11500 /
  _CRITICAL_MIB=12500 -> 0 collector downloads. Both waits gone; fps in motion unchanged.
- EDEN_NX2_TC_MIN_AGE=1200: no effect (evictions of old textures are not the problem). Removed.
- v259 EDEN_NX2_TC_CHURN=1 (nx2_image_churn.h): walking, 14-18k images created AND deleted per
  600 frames (0 standing), 85% render targets of a fixed set of shapes (per frame: 10x 384x384
  depth, 3x 960x540 f16, 2x 960x540 f0, 1x each 1080p/960x540/640x360/480x270 colour+depth): the
  game's transient allocator gives them another address each frame.
- GPUBack sampled walking (nx2_sample, live, no restart; log/sample_v259.txt): draws 52%
  (pipeline Configure 40%), InsertImage 3.7%, TickFrame collector 3.1%, new views ~1%: ~8% for
  this churn.
- NEXT: re-home an idle transient render target of the same shape at the new address (keep
  VkImage, views, framebuffers) instead of delete + create. Expected ~5% of GPUBack.
- Largest spikes (40-58 ms): the front waits for new lists from the game 20-36 ms; cause not
  found. Service host times are small (nvsrv, IStorage max 2 ms); "am" = service thread 30.
- A restart during play makes the game log a PANIC 2010-0212 (audio session closed): not a crash.

## 2026-12-22 afternoon: v260-v264 (OoT, market fountain)

### v260: parked render targets (EDEN_NX2_TC_PARK=1)
- Collector parks plain RT images (2D, 1 level/layer/sample, no special flags, no pending download)
  instead of DeleteImage: DetachImage (out of every table) keeps VkImage, views, framebuffers.
  JoinImages takes one of the same shape back (TakeParkedImage: identical ImageInfo, GPU past
  its park tick). Moving: ~85% of created RTs are reused; pool <= 512 images / 2 GiB / 300 frames.
- The game's heap is one sparse region: do not refuse Nx2InSparseRegion, only >= 32 MiB images.
- Standing 57.3 -> 59.2 fps uncapped. RemoveFramebuffers: bit filter + one walk per batch.

### v261: the PGO profile was stale
- video_core is built with ThinLTO + -fprofile-use=/home/claude/xbuild/vc.profdata. Functions edited
  since the profile lose it (hash mismatch): ConfigureImpl (hottest of GPUBack) had none.
  CHECK: /tmp/mm.sh-like command with "-mllvm -no-pgo-warn-mismatch=false -Wbackend-plugin".
- New training build: cp -a b b-gen, build.ninja flags -fprofile-generate -DEDEN_PGO_GEN=1, link
  /home/claude/profrt/libclang_rt.profile-x86_64.a. Only video_core: `common` with
  LTO/profile breaks ZBIC decompression (game hangs at frame 0).
- Capture: bridge nx2_pgo {"reset":false} once (sets the file name: the 20 s writer otherwise merges the
  file into its own counters, doubling them each time), then reset:true, play, reset:false.
  Merge: new weight 50 + vc-dec18.profdata weight 1.
- The exact counts also show useless loops: UsageTracker (rewritten: intervals + chunk bitmap, 4% of
  the back), WriteWordsCached (640k accumulator Adds a frame -> 2 per run), disabled profile
  scopes (compiled out, EDEN_NX2_PROFILE_BUILD brings them back), VertexRepackMask (skipped for OoT).
- 59.9 -> 61.4 fps standing, back cost per frame -5%.

### v262: moving profile, lock work
- EDEN_NX2_LOCK_STATS=1: who waits for whose lock. GPUFencing pops ~100 downloads a frame:
  PopAsyncBuffers without per-call allocations, SubtractMany in place for <= 8 cuts.
- EDEN_NX2_FRAME_LOG=1: frame time follows the draw count: ~2000 draws 59 fps, ~3200 draws 50 fps
  (2.6 us per draw). NPCs close to the camera = ~1000 more draws (user's observation).
- EDEN_NX2_WAKE_TRACE=1 (common/nx2_wake_trace.h): guest threads that woke after > 3 ms, printed
  with each spike. Big spikes: 5 of the 6 job workers wait 15-25 ms for the last one, which runs
  one long job alone on its core. The GPU threads only starve.

### v263: emulated cores sleep with WaitOnAddress (EDEN_NX2_NATIVE_IDLE=0 goes back)
- Standing: 60.0-60.2 with the limiter, 10 samples of 10 s. Moving: frames > 35 ms 21.6 -> 12.1 a
  minute, spikes 49 -> 37 a minute, average unchanged (55 fps).
- EDEN_NX2_STALL_SAMPLE=1 (+ EDEN_NX2_JIT_MAP=1): samples the core that works alone. Diffuse guest
  code (0x809fbxxx/0x809fdxxx lr 0x8047b710/0x80482890, 0x80a24axx lr 0x80a247a8,
  0x8055c3xx-c5xx), but also cores asleep in OnCPURead -> GetFlushArea -> buffer_cache.mutex.

### v264: fair cache lock (EDEN_NX2_FAIR_LOCK=0 goes back)
- GPUBack unlocks and locks again within ns: a sleeping waiter lost every race. A waiter past ~30 us
  now marks the lock `starving`; the next lock() gives way. Bench: p99 4.8 ms -> 35 us.

### Still open
- Flicker on NPC clothes (elbow patch dark/white on alternate frames, hood trim): stale data.
  Suspects to A/B with the user: EDEN_NX2_BANK_TRUST=3 (skips compares of uniform pages up to 8 frames),
  then EDEN_NX2_PREDICT_QMD, EDEN_NX2_SAMPLED_BINDINGS, EDEN_NX2_READ_TRAPS=0 / OOT_FAST bit 4.
- ~1M guest stores/s take the slow path (pages the GPU caches): HandleRasterizerWrite.

## 2026-12-22 evening: flicker, freeze, HLE try (v265-v268)
- v265: a waiter of the fair lock asks for its turn after ~5 us (was ~40). Not measured moving yet.
- Flicker (elbow patch of the old woman, light on screen at the fountain). NOT the cause: BANK_TRUST,
  read traps (OOT_FAST=8), DOWNLOAD_SMALL=4096. With frame ahead off (debug_knobs 0 or 512, live) the user
  no longer saw the light flicker (elbow: "still a bit"), at 40-43 fps instead of 60. The Kokiri mist
  flicker is gone with the current build. User: not important now.
- v266 EDEN_NX2_HAZARD=1 "bytes a bind uses": ~14 storage binds a frame (0x2b4xxxxx, 0x305xxxxx) take
  bytes the CPU wrote for the next frame.
- v267 EDEN_NX2_FRAME_SHADOW (copy of the pages at each present): lost all texts and 5 fps. Its first
  finding was wrong: the 384-byte uniform 0x40f4000 is updated in the command stream, draw by draw.
  Rewritten in v268 (only 64-byte units with a trapped later CPU write); off, never tried.
- v266 capture: EDEN_NX2_FRAME_CAPTURE=<dir>, file "burst" with "m N" = N presents 640x360 in memory.
- FREEZE (v266, 17:43): the back stuck 1.1 s, 1.1 s, 12.3 s, 2.6 s, whole desktop frozen. Not the
  VRAM as far as known (10 of 16 GB just after, 6.1 GB in the next run). Cause unknown; suspected: huge GPU job
  from a command list read while the guest rewrites it. EDEN_NX2_OOT_PB_SNAPSHOT=0 removed (safety, about
  -4 fps standing). v268: "Huge draw/dispatch" guard and "Black box" stacks (150 ms, 1 s, 4 s).
- EDEN_NX2_NVN_HLE=1 (native NVN path): title and videos fine, market load hung on the host GPU
  (seq 109590), AMD driver had to be reset by the user. Do not retry as is. Log: hle_try1.txt.

## 2026-12-23 night (unattended): JIT code, GPUBack data structures (v302-v314)
Bench: market fountain save, frame rate unlocked. `bin/norm.sh 40` prints the GPU thread's busy time per
draw (+-0.02 us over 40 s; +-3% between two runs of the same build). `test_a=3` in nx2_live.txt skips 3
draws of 4: what is left is the CPU side (front + emulated cores).

### v302-v305: x64 code of the recompiler (EDEN_JIT_OPT mask, all on by default)
- 37.4 -> 21.0 host instructions per guest block on the hot blocks, hot code 265 -> 113 bytes per block:
  folded addresses, state kept in registers over a block, scaled adds, no frame. v304 hung at boot (fixed).
- Checked with a differential harness (random blocks, old and new code, state compared).
- Layout `1b` (nx2_layout.txt) stayed the best.

### v306-v307: exact instruction counts instead of samples
- The PGO counters give instructions per frame by source line (scripts/lcount.py): the samples hide work
  spread over thousands of inlined lines. Their totals are wrong for gpu_split (counters merged twice by the
  periodic writer, removed in v311).
- v307: vertex input keys without the streams no attribute reads, owner of the cache locks from the TEB, inline
  GPU address translation, small constant buffer writes in place, small uniforms streamed from guest memory
  without a cached buffer. 80/67 fps (draws skipped/normal) -> 81/71.

### v308-v313: fewer cache lines per draw
- The GPU thread runs at ~0.7 instructions a cycle: it waits for memory, fewer instructions alone gain little.
- SampledTextureCache (vk_sampled_textures.h): texture handle -> view and sampler in two cache lines, header and
  sampler still compared with guest memory. EDEN_NX2_SAMPLED_TEXTURES=0 / =verify. HandleProgramGroup: the
  handle programs of a stage evaluated together. TargetsStillPrepared, TargetMemo (EDEN_NX2_TARGET_MEMOS=0).
- Storage slots kept while the descriptor is the same (EDEN_NX2_STORAGE_SLOTS=0). v309 crashed in it: a lookup that
  deletes the buffer of a slot resolved a moment before marks every slot unresolved, and the marks were cleared after
  the loop. The uniform slots had the same hole since v29x (a rare crash on loading?). Marks are now cleared
  before each lookup.
- UsageLog: list of used ranges per buffer instead of bitmaps cleared every tick. GeometryBinding: index and vertex
  registers -> buffer (EDEN_NX2_GEOMETRY_BINDINGS=0).
- The Vulkan worker and the fence thread sleep with WaitOnAddress.
- RingScout (EDEN_NX2_RING_SCOUT=1): prefetches 50 ring entries ahead. SLOWER (4.24 against 4.12 us a draw): off.
- EDEN_NX2_SAMPLED_BINDINGS=1 kept the draws without handle programs away from SampledTextureCache until v311.

### v314-v316: acquires that wait for nothing they do not need (OoT only)
- The front stopped for the whole back at ~20 semaphore acquires a frame (4.3-5.4 ms). NVN keeps its semaphores
  in memory of its own: an acquire now depends on the releases queued to its word only (split_write_tracker.h
  SemaphoreTarget, Effect::Data). Unmet: the channel is suspended at once and the front goes on with the others.
  EDEN_NX2_RELAXED_ACQUIRES=0 goes back. v316 notes the exact bytes of releases, not their page.
- Front waits: 0.7-1.0 ms a frame. The diagnostics (STALL_SAMPLE, TC_CHURN, TC_LOG, VRAM_STATS, GPU_PAUSE) cost 5%.

### v317: new PGO profile
- scripts/mkgen.sh makes the training build's ninja file from the normal one. common/assert.h -> video_core/fast_assert.h
  (inline test, the failure is a cold call). 77.5 -> 79 fps.

### v318-v322: what the threads wait for, seen on a timeline
- `debug_knobs 6` records the guest scheduler AND the GPU threads (common/nx2_sched_trace.h, Type::Gpu). Scripts:
  gputl.py (one frame), gapcause.py (what the front does while the back is idle), acq.py, critlong.py (critical path).
- v318: OoT's main thread waits for the previous frame through the gsv syncpoint page; the emulator answered those
  waits only every 500 us (HostTiming poll): 0.45 ms a frame on the critical path. Now the increment itself answers
  (nx2_gsv.h AnswerSyncptWait, EDEN_NX2_SYNCPT_DIRECT=0 goes back). All titles.
- v319: every resume of a suspended channel copied all the words of all its queued lists again. Parsed entries are
  no longer copied (all titles); OoT parses the lists behind a suspension from memory (EDEN_NX2_RESNAPSHOT=1: copies).
- v321: GPU-written draw counts. The front waited 2-5 times a frame (0.26 ms each) for the host GPU to finish the
  culling dispatch, copy the count and signal. The indirect path existed (EDEN_NX2_INDIRECT_TASK=1,
  EDEN_NX2_LIST_BUDGET_US) but made the grass flicker: with native mesh shaders the draw used the count the registers
  held, the GPU's count was only wired to the compute emulation. Now vkCmdDrawMeshTasksIndirectEXT with a clamped copy
  of the count (RecordNativeMeshCount). Checked frame by frame: the bushes and the vine behind the fountain stay (in the healthy state only: see v333).
  Checked with counts read back: 15,000 of 15,000 the same as the CPU path's.
- v322: OoT's command words are no longer copied at submit (0.6 ms a frame of the service thread on emulated core 3,
  ahead of the game's threads there). Entries within one page are parsed in place. EDEN_NX2_OOT_PB_SNAPSHOT=1: copies.
  (Was on in v245-v266; off since the freeze of 2026-12-22 17:43, whose cause was never found.)
- Fountain, frame rate unlocked: v316 77.5, v317 79, v319 80.4, v321 82.5, v322 83.4 fps. With 3 draws of 4 skipped: 84.
  Standing there the game's own code on the emulated cores is the limit (9.7 of 12 ms of the critical path).

### v323-v335: the foliage that went away (v314-v332) and its cause
- Seen: after any stall of the present (a scheduler trace being written, or the load itself) all the vases and
  flowers of the fountain were missing in 70-90% of the images, at random, until the next start. `fol.py` counts the
  green pixels of four vases at the fixed camera, `folt.sh` loads the save, makes stalls and counts.
- Not the cause (each tested): relaxed page reads, command copies, QMD prediction, the 500 us poll, one frame ahead,
  late CPU writes (v326 applies them before every list, kept), order of the dispatches and draws, barriers.
- Cause (v332 trace of the driver's constant ring): `uniform_buffer_skip_cache_size` fell to 0. BufferCache::TickFrame
  picks "bind small constants from the cached buffer" when hits * 256 >= shots * 251, which 0 >= 0 satisfies: the
  short uniform path (v307) counts no shot, so one quiet frame window was enough. With skip_cpu_inner_invalidation (the
  user's global setting) the cache never hears of the lists' inline writes to pages the GPU has not written: every bind is
  a hit, the constants stay those of the first upload (another dispatch's), and nothing ever switches back.
  v333: the choice is off with that setting, and with no shots. Healthy after 3 stalls (0 images of 90 without leaves).
- The trace events 36-46 and the watch code are gone (v335); 27-35 stay.
- ASLR: main's base moves at every start (0x800fe000 on 2026-12-22, 0x80755000 in v335's profile). scripts/gfun.py groups
  the emulated cores' samples by guest function. Fountain: 3.0 host instructions per guest instruction, 47-49% of the
  samples wait for a guest load, 13-15% sit on a block's first instruction; flat (100 functions 54%, 400 78%, 800 88%).

### v350-v356 (2026-12-23 evening): flashes, first visits of an area
- Screen flashes (brightness jumps, more of them the higher the frame rate): the guest a whole frame ahead rewrote lighting
  data the back had not read. EDEN_NX2_BACK_WAIT is now on for OoT (debug_knobs must be 0): wait for the back, not for the
  frame's fence. 34 jumps of 800 images -> 1 of 3,800; fountain 85 against 86 fps; frames ahead 0 gave 57-74 fps.
- One-time work skipped while its pipeline was built stayed missing until the next start:
  * compute: RasterizerVulkan::KeepSkippedDispatch / ReplaySkippedDispatches (EDEN_NX2_COMPUTE_REPLAY=0), with the constant
    buffers as they were (MemoryManager::PageOverlay). Suspected cause of the white rings around Kokiri's fireflies.
  * shadow maps: depth-only draws into square targets wait for their pipeline (EDEN_NX2_SHADOW_WAIT, 1; 2 = mesh ones too).
- Compute programs are translated on the workers (EDEN_NX2_COMPUTE_TRANSLATION=0 goes back): 36 of 0.4 s in all -> 0 on the back.
- Build queue by cost (Common::ThreadWorker): SPIR-V words, compute /4, three threads for programs under 24k words, a pipeline
  whose draws are skipped 16/128/1024 times moves ahead. EDEN_NX2_PQ_BUILD=2: builders on every core's second hardware thread.
  Kakariko without a cache: 95% built 33 s -> 16 s after the scene.
- Pipelines linked from parts are replaced by whole ones in the background (EDEN_NX2_GPL_REBUILD=0).
- Uploads and device buffers: 64 MiB pool blocks (the stash serves them); volatile pages protected again in one call.
- Tried and left off: EDEN_NX2_QUEUE_PRIORITY=1 (high global queue priority): 75 fps instead of 88.
- GPU timer, Kakariko's gate: busy 7.8 of 11.6 ms, ~33 submissions: a third of the time the GPU waits for the back.
- PC scripts: cold.sh (cache aside), bilan.py, fini.py, rec.sh (keeps slow samples), lum.py (brightness of a burst).
