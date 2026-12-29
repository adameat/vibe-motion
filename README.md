# vibe-motion

`vibe-motion` is a clean-room C++20 network-camera motion daemon built with the
LLVM toolchain (Clang 22, libc++, libc++abi, and LLD). Its first
compatibility target covers RTMP/RTSP input, motion masks and event grouping,
snapshots, best event pictures, passthrough event movies, hourly or daily timelapse,
hooks, and an integrated MJPEG/status HTTP server.

The daemon accepts network camera inputs. The optional event processor uses MySQL.
Unknown Motion options are reported; `--check-config` can be used before a
service migration.

## Build

The daemon requires Clang 22 with libc++ experimental timezone support, pkg-config,
the development packages for libcurl, libxml2, json-c, and a MySQL client
(mysqlclient or MariaDB Connector/C), and a coherent
FFmpeg development installation containing `libavformat`, `libavcodec`, `libavutil`, and
`libswscale`. Native Baichuan input is enabled by default and uses the cryptographic
primitives already supplied by `libavutil`. On this development host the FFmpeg
installation lives under `/usr/local`.

```sh
cmake -S . -B build-clang \
  -DCMAKE_TOOLCHAIN_FILE=cmake/clang-toolchain.cmake \
  -DVIBE_FFMPEG_ROOT=/usr/local
cmake --build build-clang -j
cd build-clang && ctest --output-on-failure
```

The repository includes `.clangd`, `.clang-format`, and `.clang-tidy`. Useful
quality targets are `format-check` and `tidy`. A sanitizer build is configured
with `-DVIBE_ENABLE_SANITIZERS=ON`.

Deployment builds can opt in to CPU-specific code generation with
`-DVIBE_ENABLE_NATIVE_OPTIMIZATION=ON` and to Clang ThinLTO with
`-DVIBE_ENABLE_LTO=ON`. Both options are disabled by default so ordinary builds
remain portable. Native binaries should only be moved to machines with a
compatible CPU. LTO and sanitizers intentionally cannot be enabled in the same
build directory; keep separate deployment and sanitizer builds.

Do not point headers at one FFmpeg installation and libraries at another.  The
CMake configuration intentionally searches only below `VIBE_FFMPEG_ROOT`.

The Baichuan client is implemented directly in C++ and links into the
`vibe-motion` executable. Build with `-DVIBE_ENABLE_BAICHUAN=OFF` when
Baichuan is not needed.

## Run

```sh
./build-clang/vibe-motion --check-config -c examples/motion.conf
./build-clang/vibe-motion --check-config --strict-config -c examples/motion.conf
./build-clang/vibe-motion --dump-effective-config -c examples/motion.conf
./build-clang/vibe-motion -n -c examples/motion.conf
```

`SIGTERM` and `SIGINT` perform a graceful stop. `SIGHUP` validates and reloads
the configuration by replacing camera workers only after the new graph parses
successfully. Network URLs are redacted from logs and config dumps.

The web listener serves a small status page and JSON status plus Motion-style
MJPEG routes such as `/1/mjpg` and `/1/mjpg/stream`. It serves read-only status and media. The JSON
includes shared hook-executor health and counters (`pending`, `running`,
`submitted`, `completed`, `timed_out`, `failed`, `dropped`, `coalesced`,
`backpressure`, and supervisor restart/error state). The
`/<camera>/timelapse.mp4` route mirrors packets from the active timelapse
encoder without another camera connection or encode; a new client waits for
the next timelapse keyframe before receiving media packets. This route requires
`timelapse_codec h264` or `timelapse_codec hevc`; MPEG-4 Part 2 timelapses cannot
be served in this fragmented MP4 stream and the route returns HTTP 503.

## Camera connection and automatic transport

Each camera has one address in `camera_url` and one credential set in
`camera_userpass`. Use an ONVIF Device Service endpoint such as
`http://camera/onvif/device_service` when the camera supports ONVIF, or an
RTSP/RTMP/HTTP media URL for a direct-only camera.

`media_transport auto` probes the host for a working authenticated native
Reolink Baichuan service first. If it is unavailable, an ONVIF `camera_url`
falls back to ONVIF media discovery and a direct media URL is opened directly.
An authentication failure is not silently downgraded. `direct`, `onvif`, and
`baichuan` can be selected explicitly for diagnostics.

Set `media_probe_timeout` in the main configuration or override it per camera
to limit the Baichuan connection and login probe in `media_transport auto`.
The value is in seconds (1–60, default 15). Use `media_probe_timeout 5` to
keep the previous five-second limit. Explicit transports skip this probe.

Opening a Baichuan video stream has a separate timeout of twice the media
I/O timeout. For example, `media_options interrupt=20` allows 40 seconds
to open the stream and 20 seconds per subsequent I/O operation.

For ONVIF media, vibe-motion discovers the Media service, gets the available
profiles, and uses `GetStreamUri`. `media_profile` optionally selects an exact
profile `Name` (a token is also accepted); without it the profile with the
largest `width × height` is selected. `width` and `height` may be omitted and
then come from the selected profile or native stream. Explicit dimensions
remain an analysis-scaling override. A camera file can use `width auto` and
`height auto` to undo dimensions inherited from the main file.

ONVIF event polling runs independently from successful stream discovery, so it
can connect while media discovery or Baichuan is retrying:

```conf
camera_url http://192.0.2.20/onvif/device_service
camera_userpass user:password
camera_auth auto
media_transport auto
events on
motion_detection off
decode_frames auto
events_topics Motion,MotionAlarm,CellMotionDetector,PeopleDetect,VehicleDetect,DogCatDetect,FaceDetect
```

`events on` creates a PullPoint subscription without a server-side topic filter and
locally accepts the comma-separated topic fragments in `events_topics`. This works
with common topics such as `RuleEngine/CellMotionDetector/Motion` and
`VideoSource/MotionAlarm`, plus Reolink smart topics such as `PeopleDetect`, `VehicleDetect`,
`DogCatDetect`, and `FaceDetect`, while allowing other vendor topics to be added. Boolean
`IsMotion`, `Motion`, `State`, `Alarm`, or `LogicalState` data items are recognized. Base
`Motion` and `MotionAlarm` topics hold the event state and multiple rules/sources are combined
by OR. Smart analytics such as `PeopleDetect` and `VehicleDetect` are edge triggers: they can
start an event, but a missing smart-topic `false` cannot hold it open indefinitely.
`onvif_state_timeout` is a hard lifetime in seconds for each active base state. A repeated
`true` does not extend it; if the camera omits `false`, the state is cleared and an ONVIF-only
event is stopped when the timeout expires. The default is 3600 seconds.
In this hard-limit mode an expired topic remains suppressed until its matching `false` arrives (or the
subscription reconnects); repeated `true` cannot restart it through the edge-trigger path.

For cameras that omit motion-end notifications, opt into `onvif_state_ttl 30` per camera
(default `0`, disabled). In this mode **all accepted topics**, including smart detections,
hold independent renewable states keyed by topic and Source/Key. Each received `true`
renews its state, `false` clears only that state, and silence expires it after the TTL.
This replaces `onvif_state_timeout` for that camera. Expiry uses the normal `event_gap`
tail instead of immediately stopping recording: TTL 30 plus gap 30 closes a stale event
about 60 seconds after the last `true` (subject to frame cadence). Repeated notifications
can sustain a genuine long event; `movie_max_time` still splits its recordings.
This adds no video decoding. A camera that sends only one `true` for a long real motion
will also expire, so enable this only for cameras whose repeat notifications are suitable.
See `examples/camera-tapo.conf` for the cam15 Motion/People/Pet profile. Other cameras
keep their existing behavior unless explicitly opted in.

On pearl, set `onvif_state_ttl 30` in `/etc/vibe-motion/camera15.conf`. This Tapo
can report `IsPet=false` while leaving its separate `IsMotion=true` state open.
With pearl's `event_gap 30`, a missing motion clear then leaves about a minute
of recording after the last motion assertion. When restoring the camera config,
check that cam15 shows `onvif_state_ttl 30` in the effective configuration:

```sh
sudo -u motion /usr/local/bin/vibe-motion -c /etc/vibe-motion/motion.conf --dump-effective-config |
  awk '$1 == "camera_id" { cam = $2 } cam == 15 && $1 == "onvif_state_ttl" { print }'
```

Apply the validated change with `sudo systemctl reload vibe-motion` between
recordings when possible. Reloading reconnects all camera workers on pearl.

Set `events_log on` while commissioning a camera to write every received notification
as a single structured JSON object at info level. The record includes the raw topic, whether
it matched a configured motion topic, whether a boolean state was found, UTC time, operation,
Source/Key/Data items, and the serialized raw `NotificationMessage` XML subtree. This captures
vendor-specific nested elements without logging the SOAP request's WS-Security header. Treat
the payload as potentially sensitive camera metadata and disable this diagnostic option after
commissioning. Unmatched notifications are diagnostic only and never trigger a motion event.

`motion_detection on` (the default) keeps local pixel analysis enabled. With ONVIF events
also enabled, either source can trigger an event. Set it to `off` when the camera's own
analytics should be the only trigger; video decoding, snapshots, recording, timelapse, and
streaming continue normally. `event_gap` still controls how long recording remains active
after the external state becomes false.

`decode_frames` controls decoder CPU independently from compressed passthrough recording:

- `all` is the compatibility-preserving default and decodes every video frame;
- `keyframes` always decodes keyframes only;
- `auto` uses keyframe-only decoding while idle when ONVIF events are enabled and local
  `motion_detection` is off. An HTTP snapshot or MJPEG consumer requests full decoding; the
  camera worker switches after the next decoded keyframe without reconnecting and returns to
  keyframe-only decoding five seconds after the last consumer leaves.

Every compressed packet still enters the pre-capture ring and an active passthrough movie.
Snapshots, event pictures, and timelapse use decoded keyframes while idle, so their maximum
idle cadence is limited by the camera's GOP/keyframe interval. The JSON status exposes the
configured, requested, and active decode modes plus the latest observed keyframe interval.

`movie_preroll` sets the compressed event-video buffer in seconds and defaults to `2`.
The ring holds reference-counted encoded packets without decoding them. When an event starts,
the writer begins at the newest keyframe at or before the requested time boundary, flushes that
aligned window into the movie, and then continues with live camera packets. The actual lead-in
can exceed the configured duration by up to the camera's keyframe interval. This packet-time
setting is independent of the legacy frame-counted `pre_capture` option.
The safety cap budgets 240 packets/s for the requested duration plus 8192 packets
for keyframe alignment. If an exceptional rate/GOP exceeds that bound, the buffer
may be shorter; the movie writer still waits for a keyframe rather than writing
an undecodable opening.

The JSON status reports subscription health, aggregate motion state, profile token, event
count, last topic, UTC time, the last event's ONVIF Source/Data metadata, and separate
media-discovery and event-subscription errors. `camera_auth auto`
first tries HTTP Digest and falls back to WS-Security UsernameToken PasswordDigest for cameras
such as Reolink; `digest` and `wsse` force either mode. HTTPS certificates are verified by
default; `camera_tls_verify off` is available for explicitly trusted cameras with self-signed
certificates. ONVIF device connections bypass environment HTTP proxies.

See `examples/camera-onvif.conf` for a complete camera file.

## Native Reolink Baichuan input

The native Baichuan transport is built into the `vibe-motion` process: it opens
`media_port` (9000 by default), authenticates, receives the camera's H.264/HEVC
access units, and feeds them directly into the existing FFmpeg decoder, packet
ring, event writer, timelapse, and HTTP stream paths. It does not require
Neolink, GStreamer, an RTSP proxy, or another sidecar process.

```conf
camera_id 12
camera_name cam12

camera_url http://192.0.2.12/onvif/device_service
camera_userpass admin:password
media_transport auto
media_probe_timeout 15
media_port 9000
media_channel 0
media_stream main

# Optional camera-generated ONVIF motion events use the same URL and login.
events on
motion_detection off
decode_frames auto

width auto
height auto
movie_passthrough on
movie_codec copy
```

`media_stream` accepts `main`, `sub`, or `extern`. `media_channel` defaults to
zero. Baichuan media and ONVIF events remain independent even though they share
the same camera address and credentials.

Some Reolink models place an index rather than the real frame rate in their
stream-info block. The bridge measures the actual cadence from Baichuan frame
timestamps before exposing packets to FFmpeg, then supplies a monotonic
constant-rate packet timeline. JSON status reports `input_transport` as
`baichuan` and continues to report ONVIF subscription health separately.

See `examples/camera-baichuan.conf` for a complete camera file.

## Migration from an existing Motion deployment

The intended deployment sequence is:

1. Copy the existing main and camera config files without changing secrets.
2. Run `vibe-motion --check-config -c /etc/motion/motion.conf`.
3. Resolve every unsupported active-option warning.
4. Run against recorded/test streams and compare the hook ledger and generated
   media before stopping the existing service.
5. Install `packaging/vibe-motion.service` as a separate unit. Never run both
   daemons against the same output filenames during validation.

Hook child supervisors set their Linux process name to `motion` for compatibility
with integrations that inspect parent process names. They are started with
`posix_spawn`, monitored, and automatically replaced after an exit or response
timeout without restarting camera workers. The daemon executable and systemd
service remain visibly named `vibe-motion`.

For production diagnosis, `packaging/vibe-motion-graphite-exporter.py` can be
installed with its companion systemd service and timer. It exports process and
named-thread CPU, per-camera input/output byte counters, successful timelapse
frames, and timelapse write latency without changing camera, movie, event, or
encoder settings.

Event compression, Telegram live updates and final videos, snapshot thumbnails,
and event retention are included in every build. Set `event_processing on` for
the cameras to process. The recorder automatically starts and supervises the
event worker, which uses the existing MySQL event database. See the
[settings and pearl migration procedure](docs/event-processing.md).

Existing deployments that queue event-video conversion through
`/etc/motion/motion.py` can run that queue locally with
`vibe-motion-event-compression.service`. It processes one queued job per legacy
handler invocation, immediately checks for another completed job, waits ten
seconds after an empty check, and runs the legacy `periodic` handler once per
minute. Each queue handler and its child process group is terminated after the
configured two-hour timeout so one stuck encoder cannot block the worker forever.
This deployment-specific helper is opt-in: enable it separately, provision the
`motion` user's access to the legacy script, credentials and output/log directories,
and review its camera list. It runs as `motion`, not root. Starting the main
daemon alone does not start the helper or require its runtime directory.
A completed `on_movie_end` hook wakes an idle worker through
`/run/vibe-motion-event-worker/wake`. The worker is limited to one CPU and runs
with reduced CPU and I/O priority. Disable the legacy `motion_periodic` cron
entry when enabling this service. `vibe-motion-media-maintenance.timer`
replaces the legacy media-retention portion of `archive.sh`; review its paths
and retention periods before enabling it on a new host.

`vibe-motion-storage-graphite.timer` exports aggregate `/cam` space plus
per-camera timelapse, event, archive, and external-media sizes and file counts.
Set `GRAPHITE_PREFIX` in the service to preserve an existing metric namespace
when moving collection to another host.

`vibe-motion-timelapse-archive.timer` moves timelapses whose filename date is
older than the current local day to a remote archive. If the daemon has a `TZ`
override, give the archive unit the same `TZ`. Restart fragments (`-partN`) are
eligible under the same date rule. The worker copies each file
only if its `.complete` sidecar confirms a successful writer close. A camera
outage across midnight therefore cannot archive an encoder that still holds
delayed frames. The writer publishes this marker after flushing and closing the
media file; missing/failed/crashed completions are skipped even in destructive
mode. Pre-upgrade recordings without markers are deliberately skipped too:
inspect and finalize those offline before opting them into archival; do not
create markers based on age alone. The archive removes the marker with its
verified source file. The worker copies each eligible file
to a temporary remote name, verifies its size and SHA-256, atomically publishes
it, and only then removes the source. It is packaged in dry-run mode: pin the
archive host key, inspect the selected paths, and explicitly set
`TIMELAPSE_ARCHIVE_DRY_RUN=0` before enabling destructive operation.

## Compatibility notes

- Main options are inherited when each `camera` directive is encountered.
- Legacy `camera_id`/`camera_name`, `rtsp_uses_tcp`, and `lightswitch` aliases
  are accepted. Legacy per-camera `stream_port` is parsed but the current
  Motion 5 deployment ignores it; streaming uses the global web port.
- Event hooks run as argv without a shell. Quoted arguments are preserved and
  metacharacters introduced by filenames cannot execute shell fragments.
- Pending periodic snapshot hooks are coalesced per camera. Event lifecycle and
  movie completion hooks have priority and may evict a superseded snapshot when
  the bounded queue is full.
- Periodic snapshots use a stable camera-id phase on the system clock within
  `snapshot_interval`. Startup and reconnect arm the next phase instead of
  writing an immediate catch-up snapshot, so camera timestamp jumps cannot make
  the writers converge again.
- MP4/MKV passthrough begins from the latest buffered keyframe and rebases
  packet timestamps. `movie_codec copy` preserves the camera codec. A fixed
  `movie_codec h264|hevc` decodes and re-encodes the same packet stream;
  `movie_encoder libx265` can require x265. `movie_quality`, `movie_bitrate`,
  and `movie_keyframe_interval` control that encoder. HEVC in MP4 is tagged
  as `hvc1`. Validate passthrough for every camera codec before production
  cutover.
- `timelapse_mode hourly|daily` rotates output on the corresponding local-time
  boundary. With a filename template containing seconds, a process restart
  starts a new fragment instead of resuming the existing container. If the
  configured path exists, `-partN` is appended before the extension; the writer
  uses exclusive creation and never truncates an existing file or symlink.
  Close/flush failures are logged and counted in `timelapse_close_errors` even
  if opening the next period succeeds.
- `timelapse_container mkv` is recommended for timelapse output. The
  Motion-compatible `mpeg4` value writes AVI; MPEG Program Stream is not used
  for MPEG-4 timelapses.
- `timelapse_interval` controls wall-clock sampling cadence, while
  `timelapse_fps` controls only the playback rate of the output file. For
  example, an interval of one second and an output rate of 30 fps produce
  approximately 30x playback without encoding 30 source frames per second.
- `timelapse_codec mpeg4|h264|hevc` selects the encoded codec independently of
  the container. `timelapse_encoder libx264|libx265` requests a software
  encoder explicitly; an empty encoder prefers the matching x264/x265
  implementation. H.264 and HEVC support MKV and MP4, while the legacy
  `mpeg4` container means MPEG-4 Part 2 in AVI.
- `timelapse_quality 1..100` enables variable-bitrate encoding; `0`
  preserves bitrate mode. In bitrate mode, `timelapse_bitrate 0` keeps the
  resolution-derived default and a positive value selects an explicit number
  of bits per second. `timelapse_keyframe_interval` sets the maximum distance
  between keyframes in output-video seconds; its default is 10.
- `timelapse_preset` selects an x264/x265 speed preset.
  `timelapse_threads` limits encoder threads (`0` keeps the encoder default),
  and `timelapse_b_frames` enables bidirectionally predicted frames. For
  low-CPU archival HEVC, a single thread, an `ultrafast` preset, B-frames, and
  a long keyframe interval trade live-stream latency for much smaller files.
- `timelapse_pixel_format yuv420p|yuv420p10le` selects 8-bit Main or 10-bit
  Main10 HEVC input precision. `timelapse_x265_params` appends advanced,
  colon-separated libx265 parameters. Both settings are inherited normally,
  so a camera file can override the archival profile without affecting the
  other timelapse encoders.
- `stream_codec mjpeg` keeps only the Motion-compatible MJPEG routes.
  `stream_codec copy` enables packet-based fragmented-MP4 passthrough at
  `/<camera>/video.mp4`. A fixed `stream_codec h264|hevc` creates one
  transcoder per active web client, controlled by `stream_encoder`,
  `stream_quality`, `stream_bitrate`, and `stream_keyframe_interval`. Both
  modes reuse the existing camera connection. HEVC playback depends on
  OS/browser codec support; Safari on Apple platforms is commonly supported,
  while other browsers vary.
- Detection is behavior-compatible, not pixel-identical to Motion. Thresholds
  should be tuned against representative clips before migration.

See [docs/compatibility.md](docs/compatibility.md) for the implemented option
surface and remaining limits.
