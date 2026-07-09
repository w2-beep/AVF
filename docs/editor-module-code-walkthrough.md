# 编辑模块代码现状梳理

本文按当前源码梳理编辑模块的功能逻辑。结论以代码为准；若旧 ADR、issue 文档或注释与实现不一致，应优先相信这里列出的源码入口。

## 1. 代码范围

编辑模块的 Native 门面是 `avf::Editor`：

- Public API：`include/avf/api/editor.h`
- 实现：`src/api/editor.cc`

Android 后端承担实际预览、合成、音频混合和导出：

- 视频时间线：`include/avf/platforms/android/track_clip.h`
- 单条视频轨：`include/avf/platforms/android/video_track.h`、`src/platforms/android/video_track.cc`
- 单 clip 视频源：`include/avf/platforms/android/video_track_source.h`、`src/platforms/android/video_track_source.cc`
- 预览解码提前泵：`include/avf/platforms/android/video_track_pump.h`、`src/platforms/android/video_track_pump.cc`
- 视频合成根：`include/avf/platforms/android/compositor.h`、`src/platforms/android/compositor.cc`
- 单条音频轨：`include/avf/platforms/android/audio_track.h`、`src/platforms/android/audio_track.cc`
- 单 clip 音频源：`include/avf/platforms/android/audio_track_source.h`、`src/platforms/android/audio_track_source.cc`
- 音频混合根：`include/avf/platforms/android/mixer.h`、`src/platforms/android/mixer.cc`
- 导出：`include/avf/platforms/android/export_session.h`、`src/platforms/android/export_session.cc`、`include/avf/platforms/android/android_video_encoder.h`/`android_audio_encoder.h`、`include/avf/platforms/ffmpeg/ffmpeg_mux_sink.h`

Demo 侧只是薄包装和操作面板：

- Kotlin 包装：`AudioVideoFrameworkDemo/app/src/main/java/com/example/audio_video_framework_demo/NativeEditor.kt`
- JNI 桥：`AudioVideoFrameworkDemo/app/src/main/cpp/native_editor.cc`
- Demo 页面：`AudioVideoFrameworkDemo/app/src/main/java/com/example/audio_video_framework_demo/EditorActivity.kt`

非 Android 编译下，`Editor` 的预览和导出 API 返回 `NotSupported`，`duration()` / `position()` 返回无效时间，`scrub_proxy_count()` 返回 0。

注意：`include/avf/api/editor.h` 顶部 banner 注释仍写着“单视频轨 / export stubbed”等旧范围描述；当前 Android 实现已经包含 multi-track compositing、Mixer 音频预览和 `ExportSession` 视频导出。这里按实现代码记录，旧 banner 不应作为现状依据。

## 2. Timeline 数据模型

`Editor` 内部用 `Editor::Impl` 保存三类时间线状态：

- `tracks`：显式声明的轨道栈，`TrackKind` 可为 `Video`、`Audio`、`Effect`。声明顺序是 z-order，越后声明越靠上。空 track id 规范化为 `"track-0"`。
- `clips`：用户添加的 `ClipDescriptor`。每个 clip 包含 `track_id`、`source_uri`、`source_in`、`source_out`、`timeline_start`、Clip Effect 列表、音频 `gain`、视频 `opacity`、归一化目标矩形 `dst_rect`。
- `effect_spans`：Effect Track 上的时间范围效果。`target_track_id` 为空表示 global，非空表示只作用于某条 media track 的画面。

`Editor::add_track()` 只记录第一次出现的轨道，重复声明是 no-op，不改变 z-order。`Editor::remove_track()` 只从声明列表删除轨道；它不会清理已有 clip。

`Editor::add_clip()` 会自动声明 clip 所属的 Video track。若同名轨道已经存在但不是 `TrackKind::Video`，调用失败。clip 的顺序不要求用户提前排好，真正的排序和校验发生在 `build_timeline_inputs()`。

`Editor::add_effect_span()` 会校验：

- effect name 不能为空。
- `[start, end)` 必须有效且 `start < end`。
- Android 下若内置 effect 列表可用，则 effect name 必须在 `available_effects()` 中。
- owning track 必须是 Effect track；不存在时自动声明为 Effect track。
- 非空 `target_track_id` 必须引用已声明的非 Effect track，不能引用 owning Effect track，也不会为 typo 自动创建目标轨道。

`Editor::Impl::build_timeline_inputs()` 是预览和导出共享的 timeline flatten/validate 入口：

- 将 `ClipDescriptor` 转为 Android `TrackClip`。
- 按 `track_id` 和 `timeline_start` 排序。
- 同一 track 多 clip 时，每个 clip 都必须有显式 `source_out`。
- 同一 track 内 clip 不能重叠；不同 track 可以重叠。
- 输出 media track 的 z-order：先按 `tracks` 中非 Effect track 顺序，再补齐 clip 里出现但未在声明列表中的 track。

## 3. Editor 生命周期和线程

`Editor` 构造时创建 `notify_thread`。所有用户回调通过 `post_to_notify()` 投递到这个线程，避免在 bus watcher、timeline worker 或 export worker 上重入用户代码。

析构时按顺序清理：

1. 若 timeline 已 prepare 或 active，调用 `teardown_timeline()`。
2. 若还有 pipeline，切到 `State::Null`，关闭 bus watcher，释放 pipeline。
3. 停止 notify loop 并 join `notify_thread`。

Android 预览涉及三条主要线程/执行流：

- `notify_thread`：派发 `on_error`、`on_eos`、`on_first_frame_rendered`、export progress/done 等用户回调。
- `tl_thread`：`Editor::Impl::timeline_loop()`，负责 seek/play/step 命令、按 Composition Rate 采样 `Compositor` 并调用 GL sink present。
- `audio_thread`：`Editor::Impl::audio_loop()`，从 `Mixer` 拉取 f32 canonical audio block，转换成 S16，写入 `AndroidAudioSink` 外部 ring。

视频 decode 不在 `tl_thread` 中直接发生。`timeline_loop()` 调用 `Compositor::start_pumps()` 后，每条视频 track 被移动进一个 `VideoTrackPump`，pump 自己的线程负责打开 `VideoTrack`、seek 和 decode-ahead。`tl_thread` 播放时只做采样、合成和 present。

## 4. prepare：建立预览图

`Editor::prepare()` 是 Android 预览的入口。它是幂等的：已 prepared 时直接返回 ok。

执行步骤：

1. 检查至少已有 clip。
2. 调用 `build_timeline_inputs()` flatten 并校验 timeline。
3. 找到 timeline_start 最早的 clip，用于 prepare 后首帧 seek。
4. 调用 `build_preview_graph()` 创建 lean preview pipeline：
   - `AndroidGLVideoSink`：只用于 EGL + present，sink-level effects 被清空，Clip Effect 改由 `Compositor` 按当前 clip 应用。
   - `AndroidAudioSink`：设置 48 kHz stereo，作为 audio master clock provider。
   - pipeline 切到 `Paused`，若 audio sink 有 clock，则设置为 pipeline clock。
   - bus watcher 只处理 Error/EOS；第一帧回调由 timeline worker 第一次成功 present 触发。
5. 检查 GL sink 的 EGL display/context/config 是否可用。
6. 创建 `Compositor`：
   - 设置 clips 和 track order。
   - 将 `effect_spans` 转成 Android `EffectSpan`。
   - 共享 GL sink 的 EGL context。
   - 设置 frame-ready callback，用于 pump 发布新帧后唤醒 timeline worker，让 paused interactive seek 从 proxy 收敛到 exact frame。
7. 创建并打开 `Mixer`，启动 `audio_thread`。
8. 初始化 timeline worker 状态，启动 `tl_thread`。
9. 阻塞等待 `Compositor::open()` 完成；open 失败会同步返回 `prepare: source open failed`。
10. 标记 `prepared_tl = true`。
11. 调用 `seek(first.timeline_start)` 呈现首帧。

`set_preview_surface()` 必须在 `prepare()` 前调用。prepare 后再次设置 surface 会返回 `InvalidState`。

## 5. 视频预览链路

### 5.1 VideoTrackSource：单 clip 随机访问和流式解码

`VideoTrackSource` 是单个 clip 的视频叶子节点，不是 pipeline element。它内部拥有 demux/decoder 和 GL texture cache。

核心能力：

- `get_frame_at(source_time, out, force_decode=false)`：同步阻塞，返回覆盖 source_time 的帧。cache miss 时 seek 到 keyframe 并解码 GOP。
- `advance_next(out, reached_eos)`：不做每帧 seek，沿当前解码位置顺序输出下一帧。
- `step_forward()` / `step_backward()`：按实际 PTS 邻居帧步进，支持 VFR；后退时优先命中缓存，否则 seek prior GOP。
- 每个返回的 `CachedFrame` 携带 GL 2D texture、尺寸、PTS、black 标记和 `texture_lease`，用于保证 pump ring / compositor hold-last / sink present 期间纹理不被提前释放。

所有 pull 方法都会阻塞，调用方必须是 worker 线程，不能是 UI 线程。

### 5.2 VideoTrack：单条视频轨 clip sequencer

`VideoTrack` 接收同一 track 的多个非重叠 `TrackClip`，按 timeline-time 工作：

- `get_frame_at(t)`：查找覆盖 timeline time 的 clip；若在 gap 或范围外，返回 black frame，并记录下一个 clip，方便后续 play 从 gap 后继续。
- 命中 clip 时，将 timeline time 映射为 `source_in + (t - timeline_start)`，再调用 active `VideoTrackSource::get_frame_at()`。
- `advance_next()`：在当前 active clip 内顺序解码；clip 结束后进入下一个 clip，gap 用 black frame 表示；所有 clip 结束后 `reached_eos = true`。
- `step_forward()` 复用 `advance_next()`；`step_backward()` 在当前 clip 内后退，越过 in-point 时切到前一个 clip 的最后一帧，越过开头时钳到第一帧。

`open()` 会：

- 激活第一个 clip。
- 对单 clip 且 `source_out` 无效的情况，用 source duration 解析 `source_out`。
- 计算每个 clip 的 `timeline_end`。
- 若有 EGL 共享上下文，创建 persistent `ScrubCache` 并启动后台 fill 线程。

`VideoTrack` 还维护一个独立的 Scrub Cache fill 源。fill 线程在 `fill_active` 为 true 时按 Scrub Window 做一次 forward sweep，把下采样 proxy frame 放入 `ScrubCache`；播放时 `Compositor::play()` 会关闭 fill source，暂停时 `Compositor::pause()` 会重新打开，以避免播放 decoder 和 fill decoder 竞争 codec 预算。

### 5.3 VideoTrackPump：预览 decode-ahead

`VideoTrackPump` 包装一个已配置但未打开的 `VideoTrack`。`start()` 会创建 pump 线程，并在线程内打开 `VideoTrack`，保证这个 track 及其 GL context 只被 pump 线程访问。

pump 的状态和队列：

- `ring`：有界 ready-ring，按 timeline PTS 升序保存 exact decoded frames。
- `playhead_ns`：consumer 当前播放头，驱动 decode-ahead 边界和 ring eviction。
- 命令：`play()`、`pause()`、`seek(t)`、`advance_to(grid_t)`、`stop()`。

播放时，pump 持续调用 `VideoTrack::advance_next()` 维持 decode-ahead。预读深度按 **timeline 时长**度量：`kAheadNs`（500 ms）是想保持的 ahead 时长，`kRingMaxFrames`（24）只是纹理内存上限。这样 decode-ahead 在任意 Speed 下都对应相同的“可播放时长”——倍速时帧在 timeline 上更密、慢速时更疏，但缓冲的秒数一致（ADR-0018）。ring 同时保留播放头附近的一小段历史。

eviction 由播放头驱动：`set_playhead()` 和 `push_frame()` 都会调用 `evict_locked()`。这修掉了原先“ring 满 → 停止 decode → 不再 push → 不再 evict”的死锁（2x 卡死的根因）。

seek 时：

- 清空 ring。
- 调用 `VideoTrack::get_frame_at(t)` 解出 preview frame。
- 使用 `seek_seq_`/`ready_seq_` 实现 latest-wins：如果解码期间有更新的 seek 到来，旧帧不会发布，避免画面闪回。
- 发布成功后触发 frame-ready callback，唤醒 timeline worker 重新 sample。

paused frame step 的 forward 路径通过 `advance_to(grid_t)` 同步命令执行。pump 顺序 decode 到 ring 覆盖目标 grid time；若 floor frame 没有推进或没有可用 floor，会强制 `get_frame_at(grid_t, force_decode=true)` 打破卡住状态。

`sample(t, out, bracketed)` 是 consumer 侧只读操作：返回 ring 中最新的 `pts <= t` 的帧（ADR-0011 的零阶保持）；如果 t 早于所有 ring frame，则返回最早帧，避免冷启动黑屏。它不做 decode 或 GL 工作。可选的 `bracketed` 出参表示 t 是否被 ring 严格夹住（同时存在 `pts <= t` 和 `pts > t` 的解码帧）。因为 ring 内的帧是连续解码的，bracketed 即意味着返回帧就是覆盖 t 的真实帧——与 timeline 上的帧间距（即 Speed）无关，供合成器做 exact 判定（ADR-0018）。

### 5.4 Compositor：视频合成根

`Compositor` 是视频 pull-tree root。`open()` 会：

- 按 `track_id` 将 clips 分桶。
- 用显式 `track_order` 决定 bottom-to-top 顺序；未出现在 order 里的 clip track 会追加到最上方。
- 为每个非空 track 创建并打开 `VideoTrack`。

合成前，`Compositor::Impl::synthesise_plan()` 每帧生成 `FramePlan`。其中“哪些 track/clip 入选”的纯判定逻辑下沉到 host-testable core `core/render_plan_synth`（`synthesise_render_plan`），`Compositor` 只作 GL Adapter：

- 纯判定（core）：逐 track 决定是否入选——gate 顺序为 black/empty → 无 active clip（gap/past-end） → opacity≤0；返回入选 track/clip 的索引、clamp 后的 opacity、命中的 track/global Effect Track span 索引，以及每 track 的 gate 原因。画布尺寸由 `resolve_project_resolution` 给出（未设置时固定默认 720×1280，与任何 source 尺寸无关，ADR-0016）。
- Adapter（`Compositor`）：把 pulled 的 `CachedFrame`、`dst_rect`、Clip `effects`、`EffectInstance` 按 core 返回的索引回填进 `FramePlan`；并按 gate 原因的“跳变”打印预览闪烁诊断日志。

core 的判定分支由 `tests/test_render_plan_synth.cc` 在 host 上覆盖（black/no-clip/zero-opacity gate、gate 顺序、span 半开区间与 scope 匹配、索引保序等）。

`execute_plan()` 执行 GL 合成。单 track 也走同一条 IR 路径，因此 Clip Effects、Layout、Effect Track 在单轨和多轨上逻辑一致。

预览模式下，`Editor::timeline_loop()` 在 `Compositor::open()` 后调用 `start_pumps()`。此后同步 pull 方法不应再用于这些 tracks，播放只走：

- `Compositor::play()` / `pause()`：转发给每个 pump，并切换 Scrub Cache fill active。
- `Compositor::seek(t)`：设置 scrub center、转发 pump seek、清掉 hold-last。
- `Compositor::set_playhead(t)`：更新 playhead 并转发给 pump。
- `Compositor::sample_composite(t, out, all_eos, allow_proxy)`：每条 track 先从 pump ring sample exact frame；若 exact 不够接近且允许 proxy，则尝试 Scrub Cache proxy；再 fallback 到 hold-last；最后才 black。拿到每轨 frame 后统一 synthesize + execute。

`sample_composite()` 的 exact 判定（ADR-0018）是 `bracketed || reached_eos() || diff <= 200 ms`：

- **bracketed**：t 被 ring 严格夹住，返回帧就是覆盖 t 的真实帧，任意 Speed 下都判 exact。这是播放主体段的常态，修掉了旧的“慢速下相邻帧间距 >200 ms 被误判成 proxy”。
- **reached_eos()**：泵已解码到结尾，最新帧就是正确的尾帧保持帧；慢速下尾帧驻留可能 >200 ms，这条避免片尾退化成低分代理。
- **200 ms 容差**：仅在“未夹住且非 EOS”的前沿帧上参考，含义变成“前沿帧是否仍算 live 而非 underrun”。真正解码欠载（如极高倍速吞吐不够）超过 200 ms 才退代理，这是预期行为。

interactive seek 默认允许 proxy；step 会传 `allow_proxy=false`，避免先显示稀疏 proxy 再跳回 exact 的抖动。

## 6. 音频链路

### 6.1 AudioTrackSource

`AudioTrackSource` 是单 clip 音频叶子节点。它内部用 demux + Android audio decoder 解码，并用 libswresample 转成 canonical mixing domain：

- sample rate：48 kHz
- channels：stereo
- format：interleaved float32
- block size：1024 frames

能力：

- `get_block_at(source_time)`：seek 并返回 source_time 起的 canonical block。
- `advance_next()`：顺序输出下一个 block。

它不是 pipeline element，pull 方法阻塞，只能在 audio mix worker 上调用。

### 6.2 AudioTrack

`AudioTrack` 是音频版 `VideoTrack`。它对同一 track 的 clip 做 timeline-time sequencer：

- 命中 clip 时映射到 source-time 并拉取 `AudioTrackSource`。
- gap 产出 silent block。
- clip 之间最多预取 active/next 两个 source，控制解码器数量。
- 每个 clip 的 `gain` 在 canonical domain 中应用。

### 6.3 Mixer 和 audio_loop

`Mixer` 是音频 pull-tree root。`open()` 按 `TrackClip::track_id` 分组，每组创建一个 `AudioTrack`。空 track id 作为隐式 `"track-0"` 的语义在文档中声明，但当前 `Mixer::open()` 直接按 `c.track_id` 分组；因为 `Editor::build_timeline_inputs()` 传入的 `TrackClip::track_id` 来自原始 descriptor，默认空 id 会自然聚到同一个空 key。

`Mixer::get_block_at(t)` 会 rewind 每个 track 到 timeline time t，然后调用 `advance_next()` 产出对齐后的 block。

`Mixer::advance_next()` 每次目标输出 `kAudioBlockFrames`：

- 每个 track 通过 `MixTrackPuller` 拉取并缓存 pending tail，确保所有 track 对齐到同一个 summing window。
- 对各 track 样本逐点相加。
- 若全 silent，则清空 samples 并标记 `out.silent = true`。
- 若有非 silent 样本，则用 `soft_limit()` 限制回 [-1, 1]。
- 只有所有 track 都 EOS 且无 pending 时，`reached_eos = true`。

`Editor::Impl::audio_loop()` 是预览音频生产者：

1. 等待 `audio_running = true`。
2. flush `AndroidAudioSink` 外部 ring。
3. `Mixer::get_block_at(audio_start)` 重新锚定。
4. 将 f32 block 转 S16，写入 sink ring；ring 满时短睡眠等待空位。
5. 顺序 `advance_next()`，直到暂停、seek、stop 或 timeline audio EOS。

音频 sink 的 device clock 是预览主时钟，视频 timeline worker 通过它进行 pacing。

## 7. seek / play / pause / step

### 7.1 timeline_loop 事件模型

`Editor::Impl::timeline_loop()` 是 timeline worker 主循环。它等待：

- stop
- seek target
- frame step pending
- pump frame-ready repaint request
- play
- pause pending edge

优先级是：seek > step > paused repaint > play/pause。

seek 和 step 的目标时间都会 snap 到 Composition Rate 的绝对网格：`k * project_frame_dur_ns`。默认 project fps 为 30，`set_project_fps()` 会 clamp 到 `[1, 240]`。

### 7.2 seek

`Editor::seek(position, interactive)` 要求已 prepare。

它把 latest target 写入 timeline worker 状态并清空 pending step。若当前在播放：

- reset audio clock anchor。
- 调用 `invalidate_clock_anchor(target_ns, 150ms grace)`，让视频在新音频真正可听前 hold 住 post-seek frame。
- 通知 audio loop 以 `audio_start = position` 重新拉取音频。

若当前暂停：

- 不启动音频 reader。
- 只标记 `tl_audio_dirty = true`，下次 play 时在当前 cursor 重新锚定音频。

timeline worker 收到 seek 后：

- snap 到 composition grid。
- 调用 `Compositor::seek(g)`，这会转发给每个 pump。
- `interactive=false` 时等待 pumps 最多 600 ms，以优先显示 exact frame。
- 调用 `sample_composite(g)` 并 present。

interactive seek 允许 proxy，适合拖动；committed seek 会短暂等 exact frame，避免松手后画面先显示粗 proxy 再跳动。

### 7.3 play

`Editor::play()` 要求已 prepare；已播放时 no-op。

流程：

1. 读取当前 `tl_last_applied` 作为 cursor。
2. reset audio clock anchor。
3. pipeline 切到 `State::Playing`。
4. 用 cursor 重新设置 master clock anchor；若暂停期间 seek/step 过且 cursor > 0，会给 150 ms grace。
5. 设置 `tl_playing = true` 并唤醒 timeline worker。
6. 设置 `audio_start = cursor`、`audio_dirty = true`、`audio_running = true`，唤醒 audio loop。

timeline worker 播放时：

- 首次进入播放会调用 `Compositor::play()`，关闭 scrub fill source 并启动 pumps。
- 每 tick 增加一个 `project_frame_dur_ns`。
- 若落后 audio master clock 超过 300 ms，直接追到 `now` 所在 composition grid，并计入 `tl_frames_dropped`。
- `Compositor::set_playhead(t)` 更新 pump decode-ahead 边界。
- `pace_until(t)` 按 audio clock 或 wall-clock fallback 等待到帧该展示的时间。
- `sample_composite(t)` 取每轨帧并合成，最后 present 到 `AndroidGLVideoSink`。
- `all_eos` 且 tick 到达 timeline duration 后，暂停 compositor，清 `tl_playing`，发 EOS 回调。

### 7.4 pause

`Editor::pause()` 要求已 prepare；已暂停时 no-op。

它会：

- 设置 `tl_playing = false` 和 `tl_pause_pending = true`，唤醒 timeline worker，让 worker 在同一循环里调用 `Compositor::pause()`。
- pipeline 切到 `State::Paused`。
- reset audio clock anchor。
- 设置 `audio_running = false`，停止 audio loop 继续填 ring。

`Compositor::pause()` 会暂停 pumps，并把 Scrub Window center snap 到当前 playhead，再打开 scrub fill active，让后台 proxy 缓存围绕暂停位置填充。

### 7.5 step

`Editor::step(frames)` 要求已 prepare 且当前不在播放。`frames == 0` 是 no-op；播放中调用返回 `InvalidState`。

step 请求用 `tl_step_pending` 带符号累加，快速多次调用会合并成净位移。timeline worker 每轮消费一步：

- 基于当前 tick 或 last applied snap 到 grid。
- `gt = base + dir * frame_dur`，下限 clamp 到 0。
- 调用 `Compositor::step_grid(gt, dir, out, all_eos)`。
- forward 方向让每个 pump 顺序 `advance_to(gt)`，backward 方向通过 pump seek/cache 命中。
- 再用 `sample_composite(..., allow_proxy=false)` 产出画面并 present。

step 后会标记 `tl_audio_dirty = true`，所以下次 play 会从 step 后的 cursor 重新锚定音频。

## 8. Scrub Cache / Proxy Frame

Scrub Cache 是 C++ core 内部填充的 proxy frame 缓存。Kotlin demo 只读取 `scrubProxyCount()`，不再主动填充。

关键实现点：

- `VideoTrack` 拥有 persistent `ScrubCache`，不随 active/next `VideoTrackSource` 切换而丢失。
- 每条 track 有一个 fill thread，使用独立 `VideoTrackSource` 做 GPU 下采样 proxy。
- `Compositor` 拥有 timeline-time Scrub Window 状态，并 fan out 到每个 pump/track。
- seek 时 Scrub Window center 跟随目标时间；pause 时 center snap 到 live playhead。
- play 时 fill active = false，关闭 fill source；pause 时 fill active = true。
- interactive seek 如果 exact ring frame 未准备好，`sample_composite()` 会按 scrub 方向取 at-or-before 或 at-or-after proxy，之后 pump 发布 exact frame 时通过 frame-ready callback 触发 repaint 收敛。
- fill 密度和 eviction 是 **Speed-aware** 的（ADR-0018）：`VideoTrack::pick_interval()` 和 `run_sweep()` 用 `ClipTimeMap::timeline_at()` 把 source PTS 映射到 timeline，再决定采样密度；`ScrubCache::timeline_pts_locked()` 用每 clip 的 `speed` 做 source→timeline 换算，使驱逐 metric 也跟随 Speed。当前覆盖 **uniform speed**（M1）；speed 曲线（M2）需要把完整 `ClipTimeMap` 传入 `ScrubCache`，已在 `timeline_pts_locked` 留有 `TODO(ADR-0017 M2)`。

## 9. 特效、Layout、Opacity

内置 effect 名称来自 Android GL sink 的 `builtin_effects()`，`Editor::available_effects()` 只是将其 name 列出来。

Clip Effect：

- 存在 `ClipDescriptor::effects` / `TrackClip::effects` 中。
- `Compositor::synthesise_plan()` 在 active clip 被采样时把 effect chain 拷入 `ClipRenderItem`。
- 在该 clip 合成前应用，preview 和 export 都走同一个 Compositor 路径。

Effect Track span：

- `Editor::add_effect_span()` 记录为 `effect_spans`。
- `prepare()` 转成 `android::EffectSpan` 传给 `Compositor`。
- `core::active_span_index` / `active_span_indices`（`synthesise_render_plan` 调用）在合成网格上找覆盖当前 timeline time 且 Scope 匹配的 span：track-scoped 取第一个（single），global 取全部（按声明序叠加，ADR-0046）。span 起点按合成网格 floor（`core::snap_to_grid`）激活，与 clip 激活一致（ADR-0016）。
- track-scoped span 放入该 track 的 `track_fx`，global span 放入 `global_fx`；Compositor hydration 时把 span 起点也 snap 到网格，使 `u_time` 与激活相位一致。

Layout / dst_rect：

- 每个 clip 有 `dst_rect`，归一化 [0..1]，top-left origin。
- `Compositor::synthesise_plan()` 将其转成 render item layout。
- 当前实现把画面 aspect-fit 进目标矩形（保持 source 宽高比，居中加 letterbox/pillarbox），由 core `fit_clip_viewport` 计算（ADR-0016/0024）；不再 stretch 变形。

Opacity：

- 每个 clip 的 `opacity` 在合成时 clamp 到 [0, 1]。
- `opacity <= 0` 的 track item 会被跳过。
- z-order 由 track order 决定，后声明 / 更靠后的 track 在上层。

## 10. Export

`Editor::start_export(config, progress_cb, done_cb)` 是 modal export：

1. 校验 `output_url` 非空。
2. 若已有 export session running，返回 `InvalidState`。
3. 调用 `build_timeline_inputs()`，复用与 preview 相同的 timeline 校验。
4. 若 preview timeline 正在运行，先 `teardown_timeline()`；export 和 preview 不并发。
5. 创建 `android::ExportSession(config, track_clips, z_order)`。
6. progress/done callback 先由 `ExportSession` worker 调用，再经 `Editor::post_to_notify()` 转到 notify thread。
7. `session->start()` 启动 export worker 并立即返回。

`ExportSession::run_()` 的 A/V 导出链路（ADR-0009）：

- 创建 window-capable master EGL context，配置包含 `EGL_RECORDABLE_ANDROID`，用于 video encoder input Surface。
- 创建 `AndroidVideoEncoder`，Surface input mode，mime 由 `video_encoder` 判断为 H.264 或 HEVC。
- 创建 `AndroidAudioEncoder`，Buffer input mode (interleaved S16LE)，mime `audio/mp4a-latm`，采样率 `kAudioRate=48000`、`kAudioChannels=2`。
- 创建多 sink-pad `FfmpegMuxSink`，调用 `set_video_format` + `set_audio_format` 启用两路；分别 link 两个 encoder 的 src pad 到 `video_sink_pad()` / `audio_sink_pad()`。
- 三者依次 `change_state(Paused)` → `change_state(Playing)`：muxer 在 Playing 时启动 writer thread；video encoder 暴露 input Surface，被 EGL window surface 包裹；audio encoder 启动 input/output looper。
- 创建 export-side `Compositor`，设置 clips、z-order、共享 export EGL context，调用 `open()`，但不调用 `start_pumps()`。
- 创建 export-side `Mixer`，传入与 Compositor 相同的 clips（音频缺失的视频 clip 会贡献静音 block），调用 `open()`。
- 视频 grid loop（main worker thread）：按 export fps 生成 `T = N/fps` grid，每步调 `Compositor::advance_to(T)` 取 composited texture，blit 到 encoder Surface，`eglPresentationTimeANDROID` 写 PTS，`eglSwapBuffers` 由 encoder BufferQueue 反压。
- 音频 worker thread：`Mixer::get_block_at(0)` 锚定起点，循环 `advance_next` 拉 canonical f32 block，本地做 f32→S16 clamp/convert，`feed_pcm()` 推入 AAC encoder；时间线尾部到 EOS 后 `signal_eos()`，让 MediaCodec 把尾部 sample drain 出来。
- 视频 grid loop 结束后 `enc->signal_eos()`，再 `audio_thread.join()`；此时双流都已进入 drain。
- 等 `mux->finished()`，最多 15 秒。muxer writer thread 在两路 EOS 都到达且队列清空后写 trailer。
- 成功时 progress 发 1.0，done message 为 `"export complete"`；失败时返回具体错误。

`FfmpegMuxSink` 双 sink-pad 设计（ADR-0009）：

- `video_sink_pad()` 收 H.264 / HEVC byte-stream，第一个 buffer 是 `BufferFlag::HeaderConfig`（Annex-B SPS/PPS / VPS+SPS+PPS），mux 在内部解析为 `avcC` / `hvcC` extradata；后续 buffer 改写为 4-byte 长度前缀的 AVCC NAL。
- `audio_sink_pad()` 收 AAC raw access unit，第一个 buffer 是 `HeaderConfig`，载荷直接就是 `AudioSpecificConfig`（csd-0），原样作为 extradata；后续 buffer 直接写。
- chain 在各自 encoder 的 output task 上跑，只做轻量解析与入队；mux writer thread 是唯一调用 `av_interleaved_write_frame` / 写 trailer 的线程，按 PTS 在两路队列里挑 front packet 写入。
- 反压：每路队列 hard cap (`max_queue_packets_=256`) + bounded lead window (`lead_window_us_≈1s`)，当本路 last_queued_pts 超过对方 last_written_pts + lead window，且对方未 EOS 时阻塞；这样既不会 OOM，也不会一路远跑导致 mp4 interleave 失序。
- EOS：`mark_eos()` 标记本流；writer 等到所有 enabled 流都收到 EOS 且队列空，才调 `av_write_trailer`。video-only 导出依旧可用——只调 `set_video_format`，writer 只等 video EOS。

## 11. JNI 和 Demo 调用路径

`NativeEditor.kt` 是 Kotlin thin wrapper：

- `nativeCreate()` 返回 native `Holder*`。
- `addClip()` 有三个重载：简单 URI/effects、显式 trim/timeline、完整 track/gain/opacity/dst_rect。
- `addEffectSpan()` 传入 Effect Track span。
- `prepare()` / `seek()` / `play()` / `pause()` / `step()` / `setProjectFps()` 直接映射到 `avf::Editor`。
- `startExport()` 传入 output path、codec、width、height、fps、video bitrate。
- listener 的回调线程不是 Android main thread，Activity 必须自行切回 UI thread。

`native_editor.cc` 的 `Holder` 持有：

- `std::unique_ptr<avf::Editor>`
- Java listener global ref 和 method ids
- borrowed preview `ANativeWindow*`

`nativeSetPreviewSurface()` 先把新 `ANativeWindow` 交给 `Editor::set_preview_surface()`。只有 native editor 接受后才替换 Holder 里的旧 window；若 editor 拒绝，比如 prepare 后换 surface，则释放新 window 并保留旧 window，避免 GL sink 继续渲染到悬空 window。

`EffectInstance` 在 Kotlin 中是 `name + paramKeys + paramValues` 的平行数组。JNI 读取 `1..4` 个 float 并转成 `ParamValue::Float/Vec2/Vec3/Vec4`；长度不合法的参数会跳过。未知 effect name 最终由 C++ `Editor` 校验。

`EditorActivity` 的主要流程：

- Prepare：创建 `NativeEditor`，设置 listener 和 preview surface，添加 pending clips / effect spans，调用 `prepare()`。
- Play/Pause：根据本地 `playing` 状态调用 `play()` 或 `pause()`，并启动/停止 UI progress ticker。
- Seek：拖动时 `interactive=true`，松手或离散落点时 `interactive=false`。
- Step：仅暂停态调用 `step(±1)`，延迟刷新进度条。
- Export：要求 prepared 且未 playing；调用 `startExport()` 后把 UI 的 prepared 置 false，因为 native export 会 teardown preview timeline。export done 后仍需重新 Prepare 才能预览。
- Surface resize：paused preview 在 surface 尺寸变化后通过一次 debounced `seek(current_position)` 触发重绘。

## 12. 当前约束和注意点

- 预览和导出仅 Android 后端支持。
- 同一 track 内 clips 不允许重叠；不同 track 可以重叠。
- 多 clip track 每个 clip 必须显式 `source_out`；单 clip 可用 `kClockTimeNone` 表示到 source end。
- `set_preview_surface()` 只能在 prepare 前调用。
- `step()` 只能暂停时调用，播放中用 `seek()` 移动 cursor。
- export 是 modal，会 teardown preview timeline；导出后需要重新 prepare 才能预览。
- export 现在是 A/V 导出（ADR-0009 的 minimal A/V slice）：video Compositor + audio Mixer 同时驱动，AAC 编码与 H.264/HEVC 一起经多 sink-pad 的 `FfmpegMuxSink` 交错写 mp4。
- Composition Rate 由 `set_project_fps()` 控制，范围 clamp 到 1..240，默认 30 fps。
- Scrub Cache fill 由 C++ 内部控制，play 时关闭 fill source，pause/seek 时围绕 scrub window 填充。
- callback 不在 UI 线程；Android UI 层必须切回 main thread。
- MediaCodec 异步回调线程纪律仍适用：codec callback 只做事件通知，释放 codec slot、GL、阻塞业务逻辑必须在 worker/release 线程处理。

