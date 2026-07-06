# AVF Android Backend

A first-cut implementation that maps AVF abstractions onto Android NDK APIs.
All sources live under `src/platforms/android/` and are compiled only when the
toolchain has `ANDROID` defined.

## Component map

| AVF element                | Backed by                       | Mode                                 |
|----------------------------|---------------------------------|--------------------------------------|
| `AndroidVideoDecoder`      | `AMediaCodec` (NDK)             | Surface output (zero-copy) or ImageReader |
| `AndroidAudioDecoder`      | `AMediaCodec` (NDK)             | PCM output — `Hardware` audio backend (ADR-0047) |
| `FfmpegAudioDecoder`       | libavcodec (FFmpeg 7.x)         | PCM output — `Software` audio backend, **default** (ADR-0047); no MediaCodec warmup silence |
| `AndroidVideoEncoder`      | `AMediaCodec` (NDK)             | Surface input (default) or Buffer    |
| `AndroidVideoSink`         | App-provided `ANativeWindow`    | Drives display timing via `AMediaCodec_releaseOutputBufferAtTime` (Surface mode); does not need EGL |
| `AndroidAudioSink`         | Oboe (AAudio + OpenSL ES)       | SPSC ring, low latency               |
| `AndroidAudioSrc`          | Oboe (input)                    | Microphone capture                   |
| `AndroidCameraSrc`         | Camera2 NDK                     | Direct-to-surface capture            |
| `AndroidAudioClock`        | `oboe::AudioStream::getTimestamp` | Master clock when audio sink present |
| `FfmpegDemux`              | libavformat (FFmpeg 7.x)        | Universal container demuxer (mp4, flv, mkv, mpegts, mp3, …); auto-rewrites AVC → Annex-B |

## Build

```bash
cmake -S . -B build-android \
  -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-26 \
  -DAVF_BUILD_TESTS=OFF
cmake --build build-android -j
```

Oboe is pulled in via `FetchContent` by default. Pass
`-DAVF_ANDROID_FETCH_OBOE=OFF` to use a `find_package`-discoverable copy
instead.

## Scenarios

### 1. Local playback (file → decode → present + speakers)

```text
FfmpegDemux ─┬─► AndroidVideoDecoder ─► AndroidVideoSink (Surface)
             └─► AndroidAudioDecoder ─► AndroidAudioSink (Oboe, master clock)
```

`FfmpegDemux` opens the source URL itself (no upstream file source needed) and
exposes dynamic src pads named `video_0` / `audio_0` after `READY → PAUSED`.

#### High-level facade: `avf::Player`

For typical "just play a file" use cases, use the `avf::Player` facade
(`include/avf/api/player.h`) — it owns the whole pipeline above, handles
dynamic pad linking, replays CAPS to newly-linked decoders, picks the
`AndroidAudioClock` as master clock, and forwards bus messages (EOS / Error /
StateChanged) to user callbacks:

```cpp
#include "avf/api/player.h"

avf::Player player;
player.set_uri("file:/sdcard/foo.mp4");
// Or:  player.set_uri("https://example.com/stream.m3u8");
// Or:  player.set_uri("rtsp://192.168.1.10/stream");
player.set_video_surface(app_surface_window);  // from SurfaceView::getHolder().getSurface()

player.on_eos([] { /* end of stream */ });
player.on_error([](int code, const std::string& msg) { /* ... */ });

// --- Async prepare (recommended on UI threads) ---------------------------
player.on_prepared([&player](int code, const std::string& msg) {
    if (code != 0) { /* report msg */ return; }
    // Now on a worker thread — hop back to your app's main loop if needed.
    (void)player.play();
});
if (auto rc = player.prepare_async(); !rc) {
    // handle rc.error()  (e.g. URI not set, or prepare already in flight)
}

// --- Or the simple sync path: play() does a synchronous prepare when Idle.
// if (auto rc = player.play(); !rc) { /* handle rc.error() */ }

// later:
player.pause();
player.seek(avf::ClockTime::from_seconds(30.0));   // re-PLAYING resumes from there
player.stop();
```

Async lifecycle states (via `player.prepare_state()`):

```
                       ┌──────────── prepare_async() (retry) ────────────┐
                       │                                                  │
Idle ──prepare_async()──► InProgress ──worker OK──► Ready  ◄──play()/pause()/seek()
  ▲                          │     ──worker FAIL──► Failed                │
  │                          │                       │                    │
  └────── stop() ────────────┴───────────────────────┴────────────────────┘
```

`prepare_async()` is idempotent in `InProgress` / `Ready` (returns `ok` without
spawning a new worker), and self-retries from `Failed` (the failed worker has
already torn down its half-built pipeline). The only failure-mode return is
`InvalidArgument` when no URI is set.

`play()` / `pause()` / `seek()` return `InvalidState` while `InProgress`. Wait for
`on_prepared` (or poll `prepare_state()`) before driving the player. `stop()`
sets `cancel_prepare` and joins the worker, so it is always safe to call —
including from the UI thread to abort a slow network probe.

#### Manual wiring (when you need topology control)

```cpp
auto pipeline = std::make_shared<Pipeline>("playback");

auto demux = std::make_shared<ffmpeg::FfmpegDemux>("demux");
demux->set_source_url("file:/sdcard/foo.mp4");

auto vdec  = std::make_shared<android::AndroidVideoDecoder>("vdec");
auto adec  = std::make_shared<android::AndroidAudioDecoder>("adec");
auto vsink = std::make_shared<android::AndroidVideoSink>("vsink");
auto asink = std::make_shared<android::AndroidAudioSink>("asink");

vdec->set_output_surface(app_surface_window);

pipeline->add(demux);
// Advance demuxer alone so video_0 / audio_0 come into existence:
demux->change_state(State::Paused);

pipeline->add(vdec); pipeline->add(adec);
pipeline->add(vsink); pipeline->add(asink);

Pad::link(demux->video_pad(), vdec->sink_pad());
Pad::link(vdec->src_pad(),    vsink->sink_pad());
Pad::link(demux->audio_pad(), adec->sink_pad());
Pad::link(adec->src_pad(),    asink->sink_pad());

// Replay CAPS to newly-linked decoder sink pads (demuxer already emitted
// CAPS when its pads were created, before any peer was attached).
auto vcaps = demux->video_pad()->current_caps();
vdec->sink_pad()->event_fn()(vdec->sink_pad(), Event::make_caps(vcaps));
auto acaps = demux->audio_pad()->current_caps();
adec->sink_pad()->event_fn()(adec->sink_pad(), Event::make_caps(acaps));

pipeline->set_clock(asink->audio_clock());
pipeline->change_state(State::Paused);   // brings everything else up
pipeline->change_state(State::Playing);

Pad::link(src->src_pad(),         demux->sink_pad());
Pad::link(demux->find_pad("video"), vdec->sink_pad());
Pad::link(demux->find_pad("audio"), adec->sink_pad());
Pad::link(vdec->src_pad(),  vsink->sink_pad());
Pad::link(adec->src_pad(),  asink->sink_pad());

// Use the audio clock as the master so A/V stays in sync.
pipeline->install_clock(asink->audio_clock());

pipeline->change_state(State::Playing);
```

### 2. Capture and stream (camera + mic → encode → publish)

```text
AndroidCameraSrc ───surface──► AndroidVideoEncoder ─► RtmpSink
AndroidAudioSrc  ─pcm─► AacEncoder ─► RtmpSink
```

```cpp
auto enc = std::make_shared<android::AndroidVideoEncoder>("enc");
android::VideoEncoderConfig vc;
vc.width = 1280; vc.height = 720; vc.bitrate_bps = 4'000'000; vc.framerate = 30;
enc->set_config(vc);
enc->set_input_mode(android::VideoEncoderInputMode::Surface);

// After change_state(Ready) the encoder owns its input surface.
pipeline->change_state(State::Ready);

auto cam = std::make_shared<android::AndroidCameraSrc>("cam");
android::CameraConfig cc;
cc.width = 1280; cc.height = 720; cc.framerate = 30;
cam->set_config(cc);
cam->set_target_surface(enc->input_surface());   // zero-copy hand-off

pipeline->add(cam); pipeline->add(enc);
Pad::link(cam->src_pad(), enc->sink_pad());      // pacing pad

auto mic = std::make_shared<android::AndroidAudioSrc>("mic");
mic->set_format(48000, 1);
mic->set_buffer_frames(960);                     // 20 ms at 48k

auto aenc = std::make_shared<AacEncoder>("aenc");
auto rtmp = std::make_shared<RtmpSink>("rtmp");  rtmp->set_url("rtmp://...");

pipeline->add(mic); pipeline->add(aenc); pipeline->add(rtmp);
Pad::link(mic->src_pad(),  aenc->sink_pad());
Pad::link(enc->src_pad(),  rtmp->find_pad("video"));
Pad::link(aenc->src_pad(), rtmp->find_pad("audio"));

pipeline->change_state(State::Playing);
```

### 3. Re-encode / transcode (file → decode → re-encode → file)

```text
FileSrc → MP4Demux → AndroidVideoDecoder (ImageReader)
                              │
                              ▼
              AndroidVideoEncoder (Buffer input) → Mp4Mux → FileSink
```

Use `VideoDecoderOutputMode::ImageReader` so decoded NV12 frames flow through
the pad chain, then feed them into `AndroidVideoEncoder` with
`VideoEncoderInputMode::Buffer`. Higher overhead than the camera surface path
but enables custom filters in between.

## Threading model

| Thread                              | Owner                  | Driving work                                              |
|-------------------------------------|------------------------|-----------------------------------------------------------|
| Pipeline `Task` per pad             | `avf::DefaultTaskPool` | `chain_fn` invocation, file reads, demuxing               |
| MediaCodec async callback thread    | Android framework      | input/output buffer ready notifications                   |
| Oboe high-priority audio callback   | AAudio / OpenSL ES     | pulls from `SpscByteRing` in `AndroidAudioSink`           |
| Camera2 internal threads            | Android framework      | feeds frames directly to encoder input surface            |
| Bus watcher (optional)              | `avf::Bus`             | delivers `Message` to the application                     |

Cross-thread hand-off points:

- **Decoder.output → q-v-render → Sink.chain_fn**: the MediaCodec callback
  thread emits a Buffer carrying an `AndroidVideoFrameMeta` (codec + output
  buffer index + generation) and pushes through the `q-v-render` queue. The
  sink's drain task picks it up and calls
  `meta->release_at(base_time + pts)`; SurfaceFlinger then commits the frame
  at the requested wall time. Late frames are dropped via
  `meta->release_now(false)`; far-future targets are clamped to `now + 1s` so
  the codec's output pool doesn't starve.
- **AudioDecoder.output → AudioSink ring write**: same as above; the AudioSink
  also takes a brief `std::this_thread::yield()` while waiting for ring space.
- **Oboe callback → ring read**: lock-free; the SPSC ring guarantees
  single-producer / single-consumer ordering.

### Video render path (Surface mode)

```text
AndroidVideoDecoder                q-v-render               AndroidVideoSink
  on_output_available()             (decouple)                render()
  └─ Buffer + VideoFrameMeta ─► [queue, ≤120ms] ─► find_meta + decide:
     (codec, index, gen)                              early ─► release_at(target)
                                                      late  ─► release_now(false) + QoS
                                                      preroll ─► release_now(true)

                                                                    │
                                                                    ▼
                                                          SurfaceFlinger commits
                                                          frame at target ns
```

The decoder never calls `releaseOutputBuffer(render=true)` itself; that
authority lives entirely in the sink so the master audio clock actually drives
display timing. `AndroidVideoFrameMeta` carries a shared `CodecHandle` that is
mutex-serialized with the decoder's `destroy_codec` / `handle_flush_start`, so
stale meta releases after a flush or pipeline teardown are no-ops.

For CPU-readout (ImageReader) mode the decoder still copies pixels into a
plain Buffer and releases the codec slot internally; the sink falls back to
"render-on-arrival" since there is no codec slot to time-gate.

## FfmpegDemux

A single universal demuxer covering every container libavformat understands.
Lives under `src/platforms/ffmpeg/` (not `android/`) because the implementation
is platform-agnostic — it's only built on Android today because that's where
the prebuilt FFmpeg static libs ship.

### Topology

- **0 sink pads.** The demuxer opens the source itself via `avformat_open_input`,
  which transparently handles `file:`, `http(s)`, `rtsp`, `rtmp`, `srt`, custom
  protocols, etc.
- **Dynamic src pads** named `video_0` and `audio_0`, created during
  `READY → PAUSED` after `avformat_find_stream_info` completes.

### Stream format published on each pad

| Source codec | Caps name      | Notes                                                     |
|--------------|----------------|-----------------------------------------------------------|
| H.264        | `video/x-h264` | mp4-style `avcC` extradata is auto-rewritten to byte-stream Annex-B via the `h264_mp4toannexb` bsf so MediaCodec accepts it directly. `stream-format=byte-stream`, `alignment=au` |
| H.265        | `video/x-h265` | same, via `hevc_mp4toannexb`                              |
| VP8/VP9/AV1  | `video/x-vp8` / `video/x-vp9` / `video/x-av1` | pass-through            |
| AAC          | `audio/mpeg`   | `mpegversion=4`, `stream-format=raw`; `codec_data` carries AudioSpecificConfig |
| MP3          | `audio/mpeg`   | `mpegversion=1`                                           |
| Opus / FLAC  | `audio/x-opus` / `audio/x-flac` | pass-through                              |

Width, height, framerate, sample rate, channels, and `codec_data` are placed
into the Caps structure so downstream decoders can configure themselves
without any further negotiation round-trips.

### Threading

A dedicated `avf::Task` runs the `av_read_frame` loop:

- `READY → PAUSED`: opens the source, finds streams, creates pads, sends CAPS +
  SEGMENT events. Task is started but immediately paused.
- `PAUSED → PLAYING`: task resumes; packets flow downstream.
- `PLAYING → PAUSED`: task pauses (the file stays open, ready to resume).
- `EOS / fatal read error`: task self-pauses; EOS is sent on both src pads and
  posted as a bus message.

Downstream `chain_fn` (the decoder) supplies natural backpressure — when the
decoder's input ring is full, `push()` blocks the demuxer's read thread.

### Seek

Upstream `EventType::Seek` carrying `segment().position` (nanoseconds), or
`FfmpegDemux::seek()` called from `Player::seek`, sets a pending seek flag.
The next pass through `run_loop`:
1. Calls `av_seek_frame(... AVSEEK_FLAG_BACKWARD)` to land on the nearest
   preceding keyframe.
2. Updates `accumulated_base_ns_ += (last_emitted_pts - current_segment_start)`
   so the next segment's `base` is a continuous running-time across the cut.
3. Sends `FlushStart` + `FlushStop(reset_time=true)` + a fresh `Segment`
   `{start=target, position=target, base=accumulated_base, rate=1.0}` on each
   src pad. Decoders flush their codec on `FlushStart` (so stale post-flush
   output never reaches the sink); sinks store the new segment and set
   `need_rebase`.
4. Flushes the bsf chain so no stale Annex-B residue is forwarded.

```text
FfmpegDemux                Queue           Decoder            Queue        Sink
  ┌───────────┐
  │ seek pending │
  │ av_seek_frame│
  │ FlushStart  ───push─►(clear deque, flushing=true)─►FlushStart─►(clear, AMediaCodec_flush, gen++)─►...─►(reset stats)
  │ FlushStop   ───push─►(flushing=false)──────────────►FlushStop ─────────────────────────────►...─►(need_rebase=true)
  │ Segment     ───push─►(enqueue serialized)──drain─►(forward)──►(enqueue serialized)──drain─►Sink.segment_ = ...
  │ Buffer×N    ───push─►(enqueue serialized)──drain─►(decode)───►Buffer + meta────────────►Sink.render():
  │             │                                                                              if need_rebase:
  │             │                                                                                base_time_ = clk->now() - running_time(pts)
  │             │                                                                              releaseOutputBufferAtTime(base_time_+running_time)
```

The sinks rebase against the clock on the **first post-flush frame**, not on
the FlushStop arrival — that way the running-time math accounts for decode
warm-up and the picture appears immediately after seek. A 500 ms grace window
following each rebase suppresses QoS-drops so the first decode batch is never
discarded as "late".

### Build flag

`-DAVF_HAS_FFMPEG` is added by the FFmpeg subdir as a public compile
definition; downstream code can do `#if AVF_HAS_FFMPEG` to enable demuxer-based
code paths.

## Clock policy

- If the pipeline has an `AndroidAudioSink`, install
  `asink->audio_clock()` on the pipeline. The audio device's hardware
  timestamp pacing is the most stable reference for A/V sync.
- Otherwise the default `SystemClock` (steady_clock) is used.

## TODOs / next steps

- [x] Demuxer element — done: `FfmpegDemux` (`src/platforms/ffmpeg/`).
- [ ] Muxer element (mp4 / fmp4 / mpegts) — same approach (libavformat,
      0 sink-pad linking pattern but reversed: N sink pads + 1 byte stream).
- [ ] Optional GL-based sink (`AndroidGlVideoSink`) for cases that need
      shaders / overlays / multi-stream compositing — EGL context bound to the
      app surface, MediaCodec configured with a `SurfaceTexture` (OES texture)
      instead of the display Surface. Current Surface-direct path covers the
      "just play it" case without EGL.
- [ ] AAC audio encoder element (the encoder side mirrors
      `AndroidVideoEncoder`; reuse `AMediaCodec_createEncoderByType("audio/mp4a-latm")`).
- [ ] Network sinks (RtmpSink, RtpSink).
- [ ] Camera2 capture sequence callbacks for accurate per-frame timestamps
      (currently we synthesize pts from steady_clock).
- [ ] JNI boilerplate for camera permissions and Activity lifecycle wiring.

## Why these choices

| Decision                              | Reason                                                                       |
|---------------------------------------|------------------------------------------------------------------------------|
| Oboe (vs Java AudioTrack)             | No JNI cost, lower latency, hardware timestamp accessible                    |
| MediaCodec async API (vs sync)        | No per-frame `dequeueInput` polling; integrates cleanly with AVF event loop  |
| Surface mode for decoder & encoder    | Zero-copy on the GPU; matches typical Android playback / capture pipelines   |
| Sink-driven `releaseOutputBufferAtTime` | Decoder used to call `releaseOutputBuffer(true)` immediately, so video was on-screen before the sink's `wait_until` ran — A/V drift was invisible. Moving the release into the sink lets SurfaceFlinger commit each frame at `base_time + running_time(pts)` (ns, `CLOCK_MONOTONIC`), so the audio master clock actually paces video. |
| Segment-driven running-time math       | `wall_target = base_time + pts` only works when pts starts at 0. After a seek the pts jumps (e.g. to 30 s) and the legacy formula would freeze video for ≈1 s, then permanently lag. The demux now publishes a fresh Segment after every flush; sinks compute `running_time = base + (pts - start) / rate` and rebase `base_time` on the first post-flush frame. Same machinery underpins future trick-play (rate≠1) and multi-segment playback. |
| Camera2 NDK (vs CameraX/Java)         | Avoids JVM round-trips; gives direct ANativeWindow target                    |
| SPSC ring for AudioSink               | Lock-free hot path matches Oboe's real-time callback constraints             |
