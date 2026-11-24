# Live video: how it works, and what it taught us

The goal: watch **any** monitor of a Windows PC live in a phone browser, through a $9 microcontroller that can't decode
video, without ever making it unresponsive. It works; it took a few non-obvious fixes, listed below because you'll
hit the same walls if you change anything here.

## The path

```
gdigrab ──► scale (≤1920 px long edge) ──► H.264 encoder (GPU) ──► fragmented MP4 on a pipe
   ffmpeg, in your logged-in session, spawned by the service
                                  │
              service pump (paced, 2 KB pieces ≤150 KB/s)
                                  ▼
        ESP32-S3 native-USB CDC port ("video channel", raw bytes, no framing)
                                  │
              loop() → videoPump(): 15 ms slices, copy to the HTTP client
                                  ▼
        browser: fetch() body reader → MediaSource SourceBuffer → <video>
```

The board never touches the pixels: it is a **byte relay** with a USB-CDC input and a TCP output.

## Encoder settings

Default (NVIDIA NVENC):

```
-c:v h264_nvenc -pix_fmt yuv420p -profile:v main -g {gop} -strict_gop 0 -rc constqp -cq 28 -preset p4 -bf 0
```

followed by `-flush_packets 1 -movflags frag_every_frame+empty_moov+default_base_moof -f mp4 pipe:1`.

- **`frag_every_frame`**: every frame closes its own `moof`/`mdat` fragment. We first used `frag_keyframe` +
  `-frag_duration`; with a long keyframe interval the muxer produced *one never-finished fragment*, so nothing was
  playable. Verified by dumping the box structure of a real capture.
- **Sparse keyframes** (`-g` ≈ 180 × fps, `-strict_gop 0`, so the encoder only inserts a keyframe on a real scene
  change): a mostly-static desktop at 1 fps is a handful of KB per frame, but a forced keyframe every few seconds would
  dominate the bandwidth. Consequence: a stream can't be trimmed from the middle (everything depends on the first
  keyframe), so the page **stops the stream when its tab is hidden** and starts a fresh one on return, and restarts after
  ~20 minutes of buffered video.
- **No B-frames, yuv420p, `main` profile**: what MSE decoders accept.
- **Downscale to ≤ 1920 px long edge** (never upscales): a 2160×3840 monitor's first keyframe was ~414 KB, which this
  link needs ~15 s to deliver; at 1920 it's ~180 KB and arrives in under 3 s.

### No NVIDIA GPU?

Set `EncoderArgs` in `service/appsettings.json` (use `{gop}` where the keyframe ceiling goes). A software x264 variant:

```json
"EncoderArgs": "-c:v libx264 -preset ultrafast -tune zerolatency -pix_fmt yuv420p -profile:v main -g {gop} -bf 0 -crf 28"
```

**Verified** offline against a real desktop capture: valid fragmented MP4, one `moof`/`mdat` per frame, decodes cleanly.
**Not verified** in a browser. Intel QSV / AMD AMF equivalents are untested. Requirements: H.264, no B-frames, yuv420p,
keyframes only when needed. If the picture doesn't start in your browser, check the codec strings in `pickVideoMime()`.

## The ESP32 relay (and why the obvious design didn't work)

`WebServer` handles one request at a time. A live stream can last minutes, so doing the relay inside the request handler
freezes the whole portal. Two earlier attempts moved the relay into a FreeRTOS task: every write "succeeded" and not one
byte reached the browser. The cause was *not* thread safety:

> When a handler that used `server.send()` with an unknown length (chunked) **returns**, `WebServer::_finalizeResponse()`
> writes the terminating `0\r\n\r\n` chunk — the browser considers the stream finished, and everything the task writes
> afterwards goes into a response that's already over.

The fix is simple and needs no second thread: write the **HTTP headers by hand** (`Connection: close`, no chunking, so
there is nothing to finalize), keep a **copy of the accepted `WiFiClient`** (it shares the socket, so it survives the
handler returning), return immediately, and let `loop()` pump bytes in 15 ms slices between normal requests. The portal
answers in ~20–40 ms while a stream is running.

## The USB-CDC receive path

The Arduino core's USB-CDC delivers bytes through a **one-byte-item FreeRTOS queue** (default 256 bytes). When it fills,
every dequeue wakes the blocked USB task on the other core (~26 µs per byte → ~35 KB/s) and, after 10 ms of being full,
the core **drops bytes** — which corrupts the MP4. We measured both. The fixes:

- The **service paces its writes** (`MaxBytesPerSecond` = 150 KB/s, 2 KB pieces, next-send-time anchored so idle gaps
  don't build credit) so the queue never fills.
- The queue is enlarged to 16 KB (`VideoSerial.setRxBufferSize(16384)` before `begin()`).
- `/status` exposes `videoRxOverflow` / `videoRxDropped`: both should stay at 0.
- Stale bytes from a previous stream are **drained** before a new `START_STREAM`, otherwise the new stream begins
  mid-fragment and nothing decodes.
- `WiFi.setSleep(false)`: the default modem-sleep mode gave 5–175 ms pings and capped TCP throughput.

## Starting and stopping reliably

Most "Stream lost" errors came from slow, racy teardown:

- **Stop takes ~50 ms**, not ~4 s. The service kills ffmpeg immediately (nothing to finalize for a live capture) and
  aborts a blocked write; the pump uses `TryEnter` + cancellation instead of a plain `lock`, because the stop routine
  held that lock while waiting for the pump to exit — they waited on each other until a timeout.
- **Replies are matched, not assumed.** A late `STREAM_STOPPED` used to be read as the answer to the *next* command.
  While waiting for a stop acknowledgement the board also keeps draining the video port (the service's pump is usually
  blocked writing to it).
- A browser abort closes with a TCP **reset**, and the S3 resets any new stream request that arrives within ~150 ms. The
  page waits **300 ms** after aborting, and **retries a failed start up to 4 times** before showing "Stream lost".
- Thumbnail screenshots (each blocks the board ~0.5–1 s) are never fetched while a stream is starting or running.

## Browser side (Media Source Extensions)

`fetch()` → `response.body.getReader()` → `SourceBuffer.appendBuffer()` in `sequence` mode. The page picks the first
`avc1` codec string `MediaSource.isTypeSupported` accepts, jumps to the live edge if more than 2 s behind, and nudges a
stalled player. A hidden `<video>` stops playing while the stream keeps buffering behind the paused playhead, so the
page stops the stream whenever the Screens tab or the whole page is hidden.

## Numbers

~1.5 s from tap to first byte (ffmpeg start-up), first keyframe ~180 KB at 1920 px (~2.7 s on this link), then ~7–11 KB/s
for a typical static desktop at 1 fps. Link throughput ~65 KB/s with paced writes. Verified over a 60 s stream: every
fragment well-formed, zero dropped bytes, portal still responsive.
