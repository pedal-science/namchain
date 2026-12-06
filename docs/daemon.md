# namchaind: the reference daemon

**Status:** built and tested, M2 in progress. `namchaind` starts an audio backend, compiles a
**document of up to eight chains** into one plan per chain, runs them on a dedicated real-time
thread, and serves a Unix-socket control protocol. A parameter edit is ramped inside its node with no
recompile, and so is a bypass, crossfaded inside the running plan; a structural change — a reload, a
patch that alters the graph, a model swap — fades only what changed, or crossfades the whole chain, one
chain at a time. Bypass keeps the node running so its state stays warm. Every node's output is guarded for non-finite samples. The daemon reloads on
`SIGHUP` and survives the interface being unplugged. §"What is built, and what is not" is the honest
list.

The pieces:

| file | what it is |
|---|---|
| `tools/daemon/namchaind.cpp` | argument handling and the exit code; everything else is in the library |
| `include/namchain/daemon/{config,daemon}.h`, `src/daemon/{config,daemon}.cpp` | config parsing, rig resolution, the render thread and the control loop |
| `packaging/systemd/namchaind.service` | the unit: rlimits, `Restart=always`, `RuntimeDirectory` |
| `packaging/namchaind.json` | an example config to install at `/etc/namchain/namchaind.json` |
| `tests/test_document.cpp` | the document envelope and node identity, without a daemon |
| `tests/test_daemon.cpp` | config, protocol and end-to-end tests against the `null` and `file` backends |

## Run it

```
cmake --build build --target namchaind
./build/namchaind --help
```

A daemon with no device, for a smoke test:

```
mkdir -p /tmp/nc/rigs
cp build/generated/two-chains.json /tmp/nc/rigs/
./build/namchaind --backend null --no-lock-memory \
  --rigs-root /tmp/nc/rigs --rig two-chains.json \
  --socket /tmp/nc/namchaind.sock --verbose
```

`--backend null` is a paced clock with no hardware: it is the fastest way to see whether the
threads, the plan publication and the socket work before a device is in the picture. The default
backend is `alsa_raw`.

`--backend coreaudio` is the macOS device backend: the engine's output to a CoreAudio output device
and its capture from a live CoreAudio input device or a WAV on a loop, in one process.
§"The CoreAudio backend" below has what it promises.

`--backend file` renders a document offline, start to finish, with the same engine, the same channel
binding and the same summing as the device path — `--capture-path in.wav --playback-path out.wav`,
with `--capture-channels 2 --playback-channels 2` for a two-chain rig. It stops when the input runs
out and writes the output WAV on the way out, which is how the multi-chain tests assert where each
chain's audio landed rather than only that it ran.

The startup sequence is the one plan.md §8.2 asks for: read and compile the rig, prewarm every node
on the control thread, publish the plan, **then** open and start the device. The first block never
pays a node's cold-start cost.

## Configuration

Every field has a long flag and a JSON key of the same name (`--period-size` / `"period_size"`). The
file is read first and the command line overrides it in order, so a unit can carry the appliance
settings and an operator can vary one of them for a run. An unknown key is an error rather than
silently ignored.

| field | default | meaning |
|---|---|---|
| `backend` | `alsa_raw` | `alsa_raw`, `coreaudio`, `null`, `file`, `pipe`, or `pipewire` (refused by name) |
| `device` | *(empty)* | the device to open. On Linux an ALSA spec: `hw:CARD=<id>[,DEV=<d>]`, `hw:<id>,<d>`, `hw:4,0`, `4,0`, or a `/dev/snd` path — prefer an id (the names in `/proc/asound`, e.g. `II` for the SSL 2+ Mk II), because card numbers follow probe order and change across reboots. On macOS the **output** CoreAudio device **UID**, empty asking for the system's default output device |
| `sample_rate` | `48000` | |
| `period_size` | `64` | quantum in frames. On `coreaudio` it is a **ceiling**, not a request: see "The CoreAudio backend" below |
| `periods` | `4` | device buffer length in periods |
| `capture_channels` | `1` | requested; the daemon decodes the channel each chain names. On `coreaudio` with `input_device` this is the width of the capture bus, and the device must offer at least this many input channels |
| `playback_channels` | `1` | requested; each chain writes the channel it names, and the rest is zeroed |
| `capture_path` | *(empty)* | `file`, `pipe` and `coreaudio`: the WAV read as input. `pipe` and `coreaudio` loop it. On `coreaudio` it is the alternative to `input_device`, and giving both is refused |
| `input_device` | *(empty)* | `coreaudio` only: a CoreAudio input device **UID** to capture from live. Empty means the capture comes from `capture_path`. Reading a device is what makes macOS ask for microphone permission, so this happens only when the key is set |
| `device_buffer_frames` | `0` | `coreaudio` only: the device's own IO buffer to ask it for, in frames; 0 leaves it as it is found. This is where most of the monitoring latency lives — 512 frames is 10.67 ms at 48 kHz — and the daemon **puts the previous value back** when it stops |
| `playback_path` | *(empty)* | `file`: the output WAV, written when the input runs out. `pipe`: the FIFO the output is streamed to |
| `rig` | *(empty)* | startup rig; empty starts silent and waits for `rig.load` |
| `rigs_root` | `/etc/namchain/rigs` | the directory a `rig.load` **name** resolves under |
| `models_root` | `/etc/namchain/models` | the device's `.nam` model library; a document names a model by id (docs/assets.md) |
| `irs_root` | `/etc/namchain/irs` | the device's `.nam`/`.wav` impulse responses |
| `socket` | `/run/namchain/namchaind.sock` | Unix `SOCK_SEQPACKET` control socket |
| `socket_mode` | `"0660"` | octal string |
| `rt_priority` | `80` | `SCHED_FIFO` for the render thread; `0` leaves the policy alone |
| `cpu` | `-1` | pin the render thread to one CPU; `-1` leaves the affinity alone. With `render_threads` above 1 this is the first core of the render set |
| `render_threads` | `1` | cores the render path uses: one coordinator plus this many minus one workers; `1` is the single-threaded engine. See "Render threads" below |
| `warm_cpus` | *(empty)* | the cores a warm thread may be pinned to: an array, or a string like `"1,2"`. Empty means the warm set is off, and `rig.warm` is refused as `warm_disabled`. `cpu` may not appear here — the device core already renders the audible document — and `warm_cpus` together with `render_threads` above 1 is refused at startup. See "The warm set" below |
| `warm_priority` | `70` | `SCHED_FIFO` for a warm thread: below `rt_priority`, so a warm rig can never delay the audible one, and below the audio interrupt's 85, which on the pedal shares a warm core |
| `warm_max_behind_blocks` | `8` | how far behind the audible document a warm one may fall before `engine.status` carries the `warm_behind` issue. Nothing is refused or dropped at this number: it is where the health light starts saying "the rig you are about to switch to is not current" |
| `lock_memory` | `true` | `mlockall(MCL_CURRENT)`, never `MCL_FUTURE` (plan.md §14.10) |
| `output_queue_periods` | `0` | output-ring cap in periods; `0` is off |
| `output_queue_floor_periods` | `0` | queue floor in periods; `0` is off |
| `fade_ms` | `5.0` | equal-power crossfade for a structural plan transition |
| `cost_table` | `/etc/namchain/cost.json` | this device's measured cost table: what each unit costs on one core here. A rig over the table's `headroom` has its dearest models trimmed Full -> Lite, and one that still does not fit is refused. A table that cannot be read leaves every unit at its `unknown` cost, which is the safe direction. See "Cost and admission" below |
| `device_retry_ms` | `250` | backoff between attempts to open a lost device |
| `reclamation_timeout_ms` | `20` | the control `poll` timeout, i.e. the reclamation window |
| `tcp_listen` | `false` | serve control connections on TCP as well |
| `tcp_address` | `127.0.0.1` | TCP address to bind; numeric only (no DNS at startup) |
| `tcp_port` | `47810` | TCP port; `0` lets the kernel choose, and `engine.status` reports it |
| `tcp_max_connections` | `4` | TCP connections open at once, authenticated or not |
| `tcp_max_message_bytes` | `1048576` | largest framed request accepted, checked before the body is read. Replies have their own limit, 16 MiB ("The wire, byte for byte") |
| `tcp_token` | *(empty)* | pre-shared token a TCP client presents in `engine.hello` |
| `tcp_token_file` | *(empty)* | read the token from the first line of this file instead |
| `tcp_auth_timeout_ms` | `10000` | how long a connection may stay unauthenticated; `0` disables |
| `record_dir` | `/var/lib/namchain/recordings` | where `engine.record` writes, one directory per recording; empty disables it |
| `verbose` | `false` | log lifecycle events to stderr |

The daemon refuses a device that does not give the configured quantum and rate exactly
(`require_exact_period`): a plan is compiled for one quantum, and running it at another would read
past every node's buffers. That refusal is a configuration error, not a device failure, and it is
reported with both numbers.

### The CoreAudio backend

`--backend coreaudio` is the other half of `pipe`, for a Mac with no board attached: it plays the
engine's output through `--device` (a CoreAudio UID, or the default output device when empty) and
takes its capture from `--input-device` (a live CoreAudio input) or `--capture-path` (a WAV on a
loop) — **in one process**, with no FIFO and no external player. The engine's render plan is
unchanged: the device's IOProc produces capture periods into a lock-free ring and drains processed
periods from another, so the render thread keeps its `wait_capture → read → DSP → write` loop.

What is worth knowing before quoting a number from it:

- **The device's own period is the engine's quantum, and it is measured, not requested.**
  `kAudioDevicePropertyBufferFrameSize` reads back as whatever was written to it while the callback
  is handed something else entirely. So the backend runs a short probe IOProc at open time and takes
  the *smallest* callback it sees; that number is what `engine.status` reports as `period_size`, and
  on this machine it is 512 while `--period-size 1024` is the configured ceiling.
- **`--period-size` is therefore a ceiling here.** A plan compiled for 1024 carries a device that
  runs at 512: `RenderPlan::execute` takes a frame count and every node's buffers were sized for the
  maximum, so a smaller period runs the plan inside its own limit. A device that wants *more* than
  the plan was built for is refused, because there is genuinely nowhere for those frames to go. This
  is a deliberate departure from §9.2's "quantum = device period, clamped to [32, 256]", and it is
  bounded: the configured value is the plan's buffer size, so nothing overflows.
- **The device's buffer layout decides the indexing, and the two are not the same thing.** This
  machine presents **one interleaved buffer** holding both channels (`mNumberBuffers == 1`,
  `mNumberChannels == 2`), so channel `c` of frame `f` is `mData[f * channels + c]`. The callback
  originally advanced by `period` floats per period and addressed `mBuffers[b]` as though each
  channel had its own buffer. On an interleaved device that writes the source's sample *k* at index
  `2k`: the left channel hears samples 0, 2, 4 …, the right channel is never written at all and stays
  silent, the pitch doubles, and there is a one-sample offset between the channels. Reported as
  "harsh, metallic, digital", and the gating at the device period comes from the buffer never being
  filled past its first half.
- **A channel the engine never wrote is silence, and repeating it is the backend's job.** A document
  with one chain fills output channel 0 and leaves the rest of the bus at zero — correctly, because
  no chain having that channel means silence. A device with more channels than the document uses must
  be sent the *last channel the engine actually wrote*, repeated, rather than that zero. The backend
  remembers which channel that was, from the engine's own bytes.
- **The capture instrument has to read the buffer in the layout the callback wrote it in.** The
  recorder takes planar slices; handed an interleaved buffer as though it were one channel it reads
  both channels as consecutive frames, which duplicates every sample — a 1 kHz tone recorded as
  500 Hz with every value repeated. That misreading accused the engine of a bug for a while before
  the instrument was fixed, which is worth remembering: a measurement that cannot be wrong in the
  direction the bug would take it is not a measurement.
- **A callback is not always one period, and the backend does not assume it is.** A device is free to
  present a larger IO buffer than the engine's quantum: on this project's machine the probe sees 512
  frames per callback and the stream's own IOProc is then handed 1024. So the callback converts frames
  into *periods* — one callback carrying two periods' worth hands the engine two and asks for two back
  — and both directions are quantised to the engine's period. What must agree over a second is the
  frame count the device consumes and the frame count the engine produces, and that is what is
  checked. An equality test on the frame count, which is what this used to do, refuses a device that
  is working perfectly.
- **Frames, not samples.** `mBuffers[0].mDataByteSize` counts every channel: 4096 bytes at 2 channels
  of float is 1024 samples and **512 frames**. Dividing by the sample size alone doubles every figure
  derived from it, and that mistake was made here — it produced a "the device delivers 96,000 frames a
  second" reading that led to a rate check refusing perfectly good hardware. The channel count is read
  from the buffer and is not optional.
- **The live device path can be null-tested, when the build allows it.** An empty chain
  (`nc.input` → `nc.output`) is bit-exact end to end: offline through `--backend file`, through
  `--backend pipe` against the looping source, and through `coreaudio` itself when built with
  `-DNAMCHAIN_COREAUDIO_CAPTURE=ON`, which adds `--capture-device-path FILE` and records what the
  callback hands the device. Measured on the file used for it — 5 whole passes, 960,000 frames, every
  frame compared, `max|a-b| = 0` — with the two output channels identical, as a mono signal into a
  stereo device should be.

  The recording is not real-time safe (it can block on a slow disk) and is off by default for that
  reason; a build without it refuses `--capture-device-path` by name rather than running unrecorded.
  What the recording starts with is one period of silence: the backend primes the output ring before
  starting the device, so the first thing the device is handed is that priming period.

- **The probe runs the device for a few callback periods before the stream's own IOProc is created.**
  That is the only way to know the number, it writes no device property and changes no setting, and
  the device is returned to the system between the two.
- **Block times measured here include the device's buffer**, so a 1024-frame period means a ~21 ms
  block even when the engine's work is a fraction of it. Compare against `file` when the question is
  the engine's own cost.
- **Capture is a live input device or a file, in that order of preference, and they are alternatives.**
  `--input-device UID` captures from a CoreAudio input device: a guitar through an interface on the
  Mac, with no board and no fifth process. `--capture-path FILE` loops a WAV instead, for a machine
  with no interface attached. Giving both is refused by name, and so is giving neither, because one of
  them silently winning (or an engine running on silence for ever) is not something the sound would
  tell you. **The permission is the reason this is a flag and not a default**: opening an input device
  is what makes macOS ask for microphone access, the grant belongs to the process that *spawns* this
  one, and a monitoring backend that asked for the microphone because somebody wanted to hear a WAV
  would be asking on the wrong authority. Whoever spawns `namchaind` therefore needs
  `NSMicrophoneUsageDescription` and — under the hardened runtime — the
  `com.apple.security.device.audio-input` entitlement, and the prompt appears on first use. A refused
  microphone is **silence**, not an error: the HAL hands zeros, which is why `engine.status` cannot
  say whether the room was quiet or the permission was never granted. When the input and the output
  are *different* devices the backend makes a **private aggregate** of the two — see below.
- **Two devices have two clocks, and the answer is an aggregate.** `--input-device` and `--device`
  naming different HAL devices would mean two independent clocks with no resampler anywhere in this
  engine: at an ordinary 100 ppm that is a period dropped or inserted every couple of minutes, counted
  as an xrun and indistinguishable from the engine being late. So the backend asks the HAL for a
  private aggregate device instead: one clock (the **output**, because the plan is compiled for its
  period and its callback paces the engine) with the input drift-compensated, which is the HAL
  resampling it to follow. Private, so it never appears in Audio MIDI Setup, and destroyed when the
  daemon closes the device. When one device serves both directions — the common case for an interface
  — no aggregate is made at all. `engine.status.backend_diagnostics` says which happened
  (`live_input`, `aggregate_device`, `device_period_frames`).
- **The device's buffer is the latency knob, and it is put back.** `--device-buffer-frames 32` asks the
  device for a 32-frame IO buffer (0.67 ms at 48 kHz) instead of whatever it had, which is most of the
  monitoring latency; the request is checked against the device's own range and read back, so
  `engine.status.backend_diagnostics.device_buffer_frames` reports what the device actually took. The
  value it had before is restored in `stop()`, because a monitoring tool that leaves somebody's
  interface — and every other application that opens it — at 32 frames has taken a decision that was
  not its to take. A crash between the write and the restore leaves it set; that is the price of
  writing a device property at all, and Audio MIDI Setup is where it is put right.
- **The render thread asks macOS for real-time scheduling, and it gets it.** There is no settable
  `SCHED_FIFO` for an unprivileged process the way Linux has one — but `pthread_setschedparam` with
  `SCHED_FIFO` *does* work here, and it is **read back** (`engine.status.realtime`, `rt_policy 4`).
  On top of that the thread is given a `THREAD_TIME_CONSTRAINT_POLICY` window sized to the audio
  period (the configured ceiling at start-up, then the device's measured period as soon as it is
  known), which is the facility CoreAudio's own IO threads use; macOS accepts it and then reports it
  back as the default, so the report says "accepted, and these are the numbers asked for" rather than
  pretending to have read it. Two things about it are not obvious and were measured on macOS 27:
  a further `pthread_setschedparam` **fails with `EINVAL`** once a window is in force (so the daemon
  skips the call when the thread is already what was asked for — it re-applies scheduling on every
  device open), and the window's period must be converted with the mach timebase **the other way round
  from the way it reads** (`ticks = ns * denom / numer`), or the `uint32_t` overflows and the kernel
  answers `KERN_INVALID_ARGUMENT`.
- **A UID is matched by reading every device's UID, not by `kAudioHardwarePropertyTranslateUIDToDevice`.**
  That property is the documented way and it refuses every size this code can offer it on macOS 27
  (`kAudioHardwareBadPropertySizeError`, `!siz`), including the size of `AudioValueTranslation`
  itself. Nothing noticed for a while because everything opened the *default* output device — an empty
  UID — and the one refusal test passes a deliberately bogus UID, which fails the same way a working
  call refuses a bad string. Live input is what made it visible, because there is no "default input"
  to fall back on.
- **A device that dies or is unplugged is a device loss**, exactly as it is on ALSA: the daemon
  closes it, reports `lost`, and reopens on its `device_retry_ms` backoff. A change to the *default*
  output device while running does not migrate the stream — the opened device is the one being
  driven until it goes away.

## Two transports

One protocol, two ways to reach it. The JSON bodies are identical — the same `engine.status`, the same
`rig.apply`, the same error codes, the same tests on both sides — so a client is written once and the
transport is a detail it picks at startup.

| | Unix socket (default) | TCP (opt-in) |
|---|---|---|
| Framing | none: `SOCK_SEQPACKET` preserves message boundaries | **u32 little-endian length prefix** + one JSON body |
| Auth | filesystem permissions (`socket_mode`) | **pre-shared token** in `engine.hello`, constant-time compare |
| Trust | the local operator | untrusted network; off unless `tcp_listen` |
| Caps | 16 connections, 256 KiB request, a reply no larger than one datagram (below) | `tcp_max_connections` (4), `tcp_max_message_bytes` (1 MiB request), 16 MiB reply, 3 auth failures then close |
| Bind | `socket` | `tcp_address`/`tcp_port`, **loopback by default** |

**On Linux, the Unix socket carries each reply as one datagram.** A datagram can be no larger than
the socket's send buffer, so namchaind asks for 2 MiB on each local connection. The kernel doubles
that and clamps it to `net.core.wmem_max`: about 426 KiB on a stock kernel, 4 MiB on vip. A reply that
still doesn't fit is answered `reply_too_large`, saying the size and the limit, and the connection
stays open; ask over TCP instead, on the device itself if need be:
`namchainctl --host 127.0.0.1 --token-file /etc/namchain/token assets`. An event that doesn't fit is
dropped and the subscriber is sent `resync`. A client must read with a buffer as large as the largest
reply it wants, because a short read of a datagram loses the rest. On macOS the local socket is a
stream with the length prefix, so none of this applies there.

TCP is off unless an operator turns it on, and the daemon **refuses to start** with `tcp_listen` set
and no token: an unauthenticated control port that can rewrite the rig and mute the output is worse
than a daemon that will not start. A token shorter than 16 characters is refused outright, so a
four-digit PIN cannot be configured by accident.

The client side is `namchainctl` (slice C), which is both the operator's tool and the reference for
whoever writes the next client:

```console
$ namchainctl --socket /run/namchain/namchaind.sock status --compact
$ namchainctl --host 127.0.0.1 --port 47810 --token-file /etc/namchain/token get
$ namchainctl --host studio.local --token-file /etc/namchain/token set --node g --param gain_db --value -6
{"applied":1,"chain":"main","generation":4,"kind":"smooth","ok":true}
```

`set` is the shape a UI uses while a knob is being dragged: it is one `set_param` op, and the answer's
`kind` says whether the engine ramped it (`smooth`) or had to rebuild the plan (`structural`).
`namchainctl` exits 0 when the daemon said yes, 1 when the command line or the connection failed, and
2 when the daemon answered with an error — printing the error's code and message on stderr.

### The wire, byte for byte

A request body is one JSON object; on TCP it is preceded by its length:

```
+--------+--------+--------+--------+--------------------------------+
| len & 0xff | len >> 8 | len >> 16 | len >> 24 | len bytes of JSON  |
+--------+--------+--------+--------+--------------------------------+
```

Three consequences a client has to get right, and the daemon's own tests assert:

- **A message may arrive in pieces, or several may arrive together.** Bytes are reassembled by the
  length prefix; one `recv` is not one message, and code that assumes it works in a test on a loopback
  and fails on a network.
- **The length is checked before the body is read.** A message declaring more than
  `tcp_max_message_bytes` is answered with `message_too_large` from the header alone, and the
  connection is then closed — a stream cannot be resynchronised after a framing error, so
  "keep reading and hope" is not an option.
- **Writes are non-blocking, and a reply may be queued rather than sent.** A client that stops reading
  fills its own socket buffer and then the daemon's per-connection outbox. Past 16 MiB of undelivered
  reply (`kMaxReplyBytes`, in `framing.h`) the connection is closed. The control loop never waits for
  a client, which is what keeps a slow reader from being everyone's problem.
- **A reply can be much larger than a request.** Replies have their own limit because they list what
  the daemon holds. `engine.assets` and `engine.schema` carry the whole library, about 1 MB each for
  1,500 impulse responses, while `tcp_max_message_bytes` bounds only what a client may send. A client
  has to be ready to read a reply of up to 16 MiB.

`engine.status` reports the transports as they are, not as configured — `control` carries
`unix_socket`, `unix_connections`, `tcp_listening`, `tcp_address`, `tcp_port`, `tcp_connections`,
`tcp_max_connections`, `tcp_max_message_bytes` and `tcp_token_required`. A client that cannot connect
gets a better answer from `namchainctl --socket … status` than from a failed `connect`.

### Threat model

What the transport defends, and what it does not. Written down because a control port that can mute
the output and rewrite the rig deserves an explicit account of itself rather than a promise.

**Defended:**

- **No unauthenticated port.** The listener will not start without a token, the token is compared in
  constant time, three failures close the connection, and a connection that does not authenticate
  within `tcp_auth_timeout_ms` is dropped — so four idle connections cannot hold every slot.
- **Bounded work per peer.** A message size, a connection count, a bounded outbox, and a bounded
  receive buffer (the length prefix is checked before the body is read). None of these is a rate
  limit; together they mean no single peer can make the daemon allocate without bound.
- **No arbitrary file access from the network.** A document or patch arriving over TCP may not name an
  absolute path: model and IR parameters resolve relative to `rigs_root`, which is the same boundary a
  `rig.load` name lives behind. Refused as `path_refused`, naming the path, before anything is
  compiled. On the Unix socket an absolute path is still the operator's business — the filesystem
  already decided who may talk to the daemon.
- **No remote file writes at all.** Nothing in the protocol writes a file; the daemon's only outputs
  are the audio device and, with the `file` backend, a WAV the operator configured.

**Not defended, deliberately:**

- **The wire is plaintext, and the token travels in it.** Anyone who can read the traffic can read the
  token and the whole rig. TLS is out of scope; for anything past a trusted LAN the answer is a
  tunnel (`ssh -L`, WireGuard, a TLS terminator), and `tcp_address` defaults to loopback so that
  exposure is a decision rather than an accident.
- **Three guesses per connection is not a rate limit.** A client can reconnect and guess again. The
  bound that matters is the token's own entropy: 16 characters minimum, and a generated 32-byte secret
  is what an appliance should use. There is no lockout, no fail2ban hook and no per-address memory.
- **`--tcp-token` on a command line is visible** to every local user through `/proc/<pid>/cmdline`.
  `tcp_token_file` exists for that reason, and the daemon warns at startup when the file is readable
  by anyone but its owner.
- **A token holder can do anything the protocol allows**: rewrite the rig, mute the output, and load
  any model under `rigs_root`. There are no roles, no per-method scopes and no audit log. This is one
  credential for one appliance, not an account system.
- **Denial of service is only partly addressed.** The audio thread is separate and unaffected by the
  control loop, and a full connection table is answered with `too_many_connections` rather than a
  silent hangup — but an attacker on the path can still flood the listener, and there is no admission
  control on expensive operations (a large document apply costs what it costs).

## The control protocol

One JSON object per message in each direction, over either transport above. A request is:

```json
{ "id": "7", "method": "rig.load", "rig": "two-chains.json" }
```

`id` is optional and echoed. A response is `{"ok": true, ...}` or:

```json
{ "ok": false, "error": { "code": "compile_failed", "message": "…" } }
```

| method | request | response |
|---|---|---|
| `engine.hello` | `{"protocol": 2, "token": "…"?, "client": {"name": "pedald", "version": "…"?, "instance": "…"?}?}` | `role`, `version`, `protocol` (what the server speaks), `features`, `transport` (`unix`/`tcp`), `authenticated` and `connection` (this connection's number, which every event's `origin` uses); anything from 1 to the server's version is accepted, and anything else is `unsupported_protocol`. On TCP the token is required and is checked **before** the version, so a peer without it learns nothing else |
| `engine.schema` | — | the catalogue: every node type **and every macro** in one array, told apart by `kind` (`primitive`/`macro`), with ports, flags, arity and parameters — kinds, units, defaults, bounds and whether each can be ramped. A macro additionally carries the `roles` it lowers to and, per parameter, the `targets` it drives. A parameter whose choices live in the library carries them, resolved from the same scan `engine.assets` reports. See docs/schema.md and docs/macros.md |
| `engine.assets` | `{"refresh": true?}` | the model and impulse-response library: an entry per file with its `id`, where it is, its size and mtime, and the rate/architecture/length when the file's own header says so. See docs/assets.md |
| `engine.status` | — | device state, backend, channels, rig/generation, blocks, `xruns` (since the stream came up) and `startup_xruns` (what starting it cost, reported separately so it is not charged to the render path and does not raise the `xruns` health warning; rewritten by every open, since a reopened device's counter starts at zero), a `queue` object (the output queue's cap and floor, and its `output_drops`, `output_target_drops`, `floor_insertions`, `capture_bursts` and `prefill_frames` — the silence written at open to bring the queue to its target, which is output latency paid once), a `record` object (as `engine.record`), a `render` object (each block's time from its capture read to its playback write against the period's deadline: `deadline_us`, `worst_us`, `worst_percent`, `over_90_percent`, `over_deadline`, and `load_histogram` as `[percent, blocks]` pairs for the non-empty 1% buckets, 100 meaning at or past the deadline; all cumulative, so a poller takes deltas), device lost/restored counts, mute, RT state, retired-pending, `params_applied`/`params_stale`, `failed_nodes`/`guard_trips`, a `chains` array (below), a `control` object (the transports, above), a `cost` object ("Cost and admission", below), `health`/`issues` (below), the PCM `format` the device was opened with, the audio `levels` ("Levels", below, with the same shape `engine.levels` returns), and — for ALSA — a `backend_diagnostics` object that splits the one `xruns` number into `capture_overruns` and `playback_underruns` beside `recoveries`, `gate_capture_xruns`, `floor_inserted_frames`, `settle_discarded_frames`, `occupancy_mismatches` and `period_exact` |
| `engine.levels` | — | the audio levels, and only them: `state`, `blocks`, `generation`/`audible_generation`, `sample_rate`, `period_size`, `input` and `output` (per device channel: a `peak` in dBFS, an `rms`, a `clipped` count and a `frames` count), and a `chains` array of `{id, name, output_channel, muted, out: {peak, rms, frames, clipped}, nodes: [{node, element, role, peak, rms, frames}]}`. **Read-only and small**, which is why it is a method of its own: a meter polls this rather than building the whole of `engine.status` twenty times a second. Each read *takes* its window (see "Levels", below) |
| `engine.mute` | `{"mute": true\|false, "chain": "id"?}`, with the live scope described below | whole-output mute or per-chain mute |
| `engine.panic` | live scope described below | whole-output mute |
| `engine.record` | `{"action": "start", "name": "…", "seconds": 600?, "tap_nodes": false?, "trace": false?, "switch_window_ram": false?, "switch_window_pre_s": 0.5?, "switch_window_post_s": 0.5?, "stream_to": "host:port"?}`, `{"action": "mark", "label": "…", "trigger_ns": …?}`, `{"action": "stop"}`, or `{}` | `record`: whether one is running, its name and path, periods and seconds so far, ring overflows, `trace_events`, `trace_overflows`, `stream_bytes`, `switches_captured`, and the dropped/inserted/xrun totals (or `label`, `t_ns`, `period`, `queued` for `mark`). See "Recording what the device heard", below |
| `rig.load` | `{"rig": "name.json"}`, with `{"lite_first": true}` to publish the rig's Lite first and its Full behind it | compiled and published; returns `rig`, `generation`. With `lite_first`, the reply also carries `lite_first`, `lite` and `full` — what each of the two publishes did — because the temporary Lite cannot be seen from a later poll ("Lite-first publishes", below) |
| `rig.apply` | `{"document": { … }}` — a whole document, parsed by the same parser a rig file goes through. Local callers can add `activate: true` when `rig_apply_activate` is advertised. | `name`, `chains`, `generation`; relative model paths resolve against the rigs root |
| `rig.patch` | `{"ops": [...], "chain": "id"?}` — `set_param`, `add_node`, `remove_node`, `connect`, `disconnect`, `rewire`, `swap_model`, `bypass`. A target is named by `node`, or by `element` with an optional `role` (and `port` for a per-port parameter) | `kind` (`smooth` or `structural`), `applied`, `chain`, `generation` |
| `rig.get` | — | the rig path (empty for an applied document), `source` (`file`/`applied`), `generation`, `loaded`, the current `document` as the engine parsed it, the `lowered` graph it became (macros expanded, with the engine-minted ids), and a per-chain summary |
| `rig.state` | — | what the running nodes have *derived* from their parameters or from the audio they have heard, for the node types that report: `generation`, and a `nodes` array of `{chain, node, element, role, type, state}`, where `state` is the node type's own vocabulary. Empty when no node reports. See "What a node has derived", below |
| `rig.warm` | `{"rig": "name.json"}`, or `{"document": { … }}`, with `{"replace": false}` to refuse rather than displace a warm rig | hold a rig ready to switch to: compiled, prewarmed and rendering on a warm core, without touching the audible document. Returns `rig`, `name`, `generation`, `doc`, `core`, `state` (`warming` until it has rendered a block, then `warm`), `replaced` (what it displaced, or null), the same `cost` object `rig.cost` returns, and `slimmed_models`/`missing_assets`. Refused as `warm_disabled`, `warm_full` (`replace` was false), `over_budget`, `asset_missing` or `compile_failed` |
| `rig.cool` | `{"rig": "name.json"}`, or `{}` for whatever is warm | stop holding a rig ready. Returns `cooled` (the rigs that stopped being warm) and the `warm` object. `warm_disabled` when warmth is off, `warm_not_ready` when the named rig is not the warm one or the document has not been let go yet |
| `rig.switch` | `{"rig": "name.json"}`, with `{"fallback": false}` to refuse instead of loading cold, `{"lite_first": true}` for the same two-step publish on a cold switch, and optional `{"trigger_ns": …, "trigger_source": "…"}` for switch-trace correlation | make a rig audible: `switched` (`warm` when it was a handover, `cold` when it was a load), `rig`, `generation` (of the content now audible), `doc`, `core`, `handover_blocks`, `fade_ms`, `completed`, and `reason` when it was cold. A rig that is not warm is published exactly as `rig.load` does it, so a footswitch press never ends in silence; `fallback: false` turns that into `warm_not_ready`. `lite_first` is ignored for a rig that *is* warm — a handover beats any Lite compile — and the reply says `lite_first: false` ("Lite-first publishes", below) |
| `rig.cost` | `rig` (a name, as `rig.load` takes) or `document` (a whole document) | what that rig would cost on this device, and the verdict: the same table, trimming and `over` a publish would apply, on a copy that is thrown away. Nothing is published, compiled or loaded. `cost` is the object `engine.status` reports, and `slimmed_models`/`missing_assets` come with it, so a service can cost its whole bank without a second cost model of its own (D9) |
| `engine.subscribe` | `{"events": ["rig", "params", "state", "assets"]?, "min_interval_ms": 50?, "echo": true?, "documents": true?}` | the subscription as it now stands, and `seq`. From here on the connection also receives **event frames** ("Events", below). Subscribing again replaces the subscription |
| `engine.unsubscribe` | — | `subscribed: []`; nothing unsolicited is sent on this connection again, and whatever was waiting is dropped |

Unknown fields are ignored; an unknown method is `unknown_method`. A malformed message never kills
the connection or the daemon.

`chain` is optional for a document with one chain and **required** when there are several: a patch or
a mute that did not say which chain would otherwise edit an arbitrary one, and guessing is not a
service. An unknown chain is `unknown_chain` and names the one that was asked for.

An op names its target one of three ways (`docs/ui-integration-plan.md` §1.3):

```jsonc
{ "op": "set_param", "element": "b3", "param": "feedback", "value": 0.6 }        // a macro parameter
{ "op": "set_param", "element": "b3", "role": "line", "param": "ms", "value": 250 } // one lowered node
{ "op": "set_param", "node": "gain2", "param": "gain_db", "value": -6 }         // a node by id
```

`element` is the client's own identity for a block and `role` is the engine's name for one node of it
(docs/macros.md). An element with several nodes and no role is refused with the roles to choose from,
and an address that names nothing is refused with what exists — no op ever silently does nothing. A
value may be a number or, for an option parameter, a string.

**Every request that changes the document** (`rig.load`, `rig.apply`, `rig.switch`, `rig.patch`) may
also carry:

- `tag`, a string of at most 128 bytes the engine never reads. It comes back in the `origin` of every
  event the request causes, which is how a service says *why* it asked: pedald sends
  `"tag": "footswitch:81"` with the `rig.switch` a press became, and a view shows "footswitch → Crunch".
- `if_seq`, the document sequence the client last saw. If the document has moved on since, the request
  is refused as `conflict` and nothing changes; the client reads again and decides.
- `if_load`, the opaque `load_id` from the snapshot the request targets. This precondition is scoped
  to an engine run and one activation of a rig. It refuses an old load as `stale_load` and an
  unresolved warm handover as `busy`. A fresh activation gets a new ID even when the renderer can
  reuse its plans. Edits within that load keep the ID. Use `if_seq` as well when the edit depends on
  the document contents. `engine.hello` advertises `if_load` and gives the `engine_run_id`.

Their replies, `rig.get` and `engine.subscribe` carry **`seq`**: a counter of changes to the running
document, one per request that changed it (a patch of ten knob values is one), per replacement, and per
warm switch. It is not the generation: a ramped parameter changes the document without compiling
anything, so it moves `seq` and leaves `generation` alone. Applying what `rig.get` returned
within the same load is a fixed point. Explicit activation advances the sequence and replaces
the load ID. The replies, `rig.get`, the subscription response and rig events carry the load ID.
The scope check happens on the control thread. A smooth reply acknowledges queue publication.

An explicit in-memory activation through `rig.apply` is a selection. It assigns a fresh load ID
even when the document's name and contents match, and emits `rig.replaced` with `why: "load"`.
Use `if_load` to scope the selection to the observed playing context. This supports selecting a
working preset during a delayed storage write.

When `rig_checkpoint` is advertised, `rig.get` with `checkpoint: true` returns the document,
load and sequence without the lowered graph. It returns `busy` while published graph work or
a warm transition is unresolved. Guarded parameter writes enter this view on renderer adoption,
so a queued sample leaves the earlier confirmed document available. A checkpoint describes a
renderer state, including its parameter targets. Queued output frames can still be playing.

### Device output bypass

`engine.output_bypass` with no arguments reads the route reported in `engine.status` and
`engine.state`. Local callers can pass `on: true|false` or `toggle: true`. A timed request
sets an explicit value and carries `engine_run_id`, `if_revision` and `deadline_ns` in the
engine host's monotonic raw clock. The renderer checks that the next block can reach the
output in time, budgeting a render period and the device's output buffer.

A successful reply can describe a queued change. `resolved_revision` identifies the most
recent route selection the renderer resolved, with `expired` set if it missed the deadline.
`active` is the dry-route selection. `render_route` can be `rig`, `dry`, `muted` or `unknown`
and describes the output being rendered. Previously rendered audio can still be queued.

The route operates after rig rendering and switching, with a single block's linear transition
between rig output and the first capture channel sent dry to the configured outputs. The rig
continues rendering behind dry bypass. Master mute and panic silence either route. A new
engine run starts on rig output.

`output_bypass_hold` allows a persistent local connection to send `hold: "<press-token>"` with
the same engine run, revision field and deadline. A newer latch revision leaves the hold eligible
because the hold leaves the latch intact. The renderer adopts a temporary dry route. The
owner sends `release: "<press-token>"` to uncover the current latched route. Release has a
reserved queue slot, remains eligible after the press window, and applies on owner disconnect.
A different connection or token receives `stale_hold`. `held` and `latched` report the renderer's
two inputs to the effective dry route. Preset selection and rig edits preserve both.

### Momentary effect bypass

`effect_bypass_hold` adds `rig.effect_hold`. With no arguments it returns the latest
`effect_hold` receipt. A persistent local connection may send `hold`, an opaque press token,
with `element`, `if_load`, `if_seq` and `deadline_ns` in the host monotonic raw clock. An
eligible element resolves to one bypassable render node. The renderer verifies the load,
compiled plan and time available for queued audio before adoption.

The matching `release` token and `if_load` from the same connection clear that hold at a render
boundary. Release remains eligible after the press deadline. Connection loss cancels the hold.
The renderer also clears it when its load or compiled target changes. The scoped override stays
outside the editable document, checkpoint and retained edit feed. `engine.state`, `engine.status`
and command replies report its `load_id`, `element`, `serial`, `held` and `status`. Queued audio
can still reflect the former route after a renderer confirmation.

### Guarded live parameter handoff

The `live_params` capability adds the `live` envelope to `rig.patch` for a numeric `set_param`.
With `live_batches`, a guarded patch can set up to 16 numeric document values and dispatch up to
16 rendered parameters in total. A macro can drive several of those parameters. With
`live_cross_chain`, the same batch can span chains. Omit the request's top-level `chain` and give
every operation its own `chain` string. The single-chain form still accepts a top-level `chain`
and permits omission for a one-chain rig. The two forms cannot be mixed. Duplicate rendered
targets are refused, including alternate spellings of one control. Structural edits and
runtime-only per-port changes still use their existing paths.

1. Read the current `rig.get` revision. On the connection that will send app samples, call
   `rig.live.permit` with that snapshot's `if_load` and `if_seq` and a `ttl_ms` from 1 to 1000.
   The reply gives a `permit` tied to that connection, load, graph and observed control authority.
   It expires on the engine's monotonic clock, measured from when the engine issued it. Attach the
   permit held when the sample was created. Refresh permits from current state for future samples.
2. Send the patch with `if_load` and `"live": {"request": 1, "permit": 12, "gesture": 1, "sample": 1,
   "begin": true}`. Use strictly increasing positive request numbers on the connection and
   gesture numbers for deliberate starts. Use strictly increasing positive sample numbers within
   a gesture. Set `begin: false` on its later samples. A deliberate gesture starting from a current
   permit can claim a control. The current owner can start a new gesture under the same valid
   permit. A superseded gesture cannot regain its old claim.
   A batch's continuation must cover the same rendered targets. Taking over any member ends
   the whole gesture, including its queued and delayed samples.
3. A mapped physical source sends `"live": {"request": 1, "physical": true}` with `if_load`.
   This requires a Unix socket connection or authenticated TCP accepted from a loopback address.
   The engine marks the source class `performance` and fences queued conflicting app samples.
   Part of the bounded renderer queue is reserved for physical commands.

`status: queued` confirms staging. The renderer checks the live scope, deadline and every target
before claiming the whole batch at one render boundary. If any chain or parameter fails
preflight, no value takes effect. An applied result carries each value's chain and one common
applied revision. For a timed edit the renderer budgets a device output buffer plus one period
against the permit deadline. The resulting block number identifies adoption or refusal, and actual playback
at the output remains a separate observation.

`rig.live.outcomes` takes the `engine_run_id` from `engine.hello` and either the original
`connection` and `request` numbers or an `after` cursor, starting at zero. It can be read on a
different connection. Terminal outcomes are `applied`, `expired`, `superseded`, `stale_load`
or `target_unavailable`. Each carries a cursor, load ID, class and block. An applied outcome
carries one normalized `change` or the complete `changes` array, with a server-assigned
`origin.class` on each member. When the current document changes, the outcome and all its values
share one document sequence. A value may carry `remove_param` when it replaces an alternate
spelling in the document. Only applied values are published in
the coalesced `rig.params` stream. To receive terminal results as they happen, explicitly include
`outcomes` in the `engine.subscribe` event list. The `rig.live.outcome` event carries the same
cursor and fields as the queried result. It has its own order and includes the subscriber's own
outcomes even with `echo: false`. After subscribing, read `rig.get` for a snapshot and its
`outcome_cursor`. Use the cursor to identify new outcomes and to catch up after a stream gap.
If the acknowledgement is lost, query the original identity.
A repeated request number on the original connection returns the retained result or
`outcome_unknown`, with no second application. A refused admission may only have its immediate
error reply. A new connection is a new request scope.

The request result reader retains the latest 256 terminal results in memory. A cursor outside the
retained range yields `outcome_gap`, and a different engine run yields `stale_run`. Start a new
view from a current snapshot after either error. Legacy `rig.apply` and `rig.patch` may return
`busy` while guarded handoffs await a result.

### Guarded structural document edit

With `live_documents`, a client can submit a guarded `rig.apply` for the current preset. Send the
full `document`, `if_load`, `if_seq`, and `"live": {"request": 42, "permit": 12}`. Use the permit
issued against that exact document revision and the same increasing request numbers as guarded
parameters. The selected preset name and load stay the same. The command is a preset edit.

The reply is `queued` while the worker compiles the changed chains. Query or subscribe through
`rig.live.outcomes` using the original request identity. A queued lookup may report `stage`
`preparing` or `renderer`. The engine rechecks the base document and preparation inputs at
handoff. At the render boundary it checks the scope and budgets the output queue and staggered
fades against the permit deadline. An eligible physical movement can supersede the entire
publication until the renderer claims it. Submitting a superseded or expired candidate again
requires fresh intent and a permit from the current snapshot.

`applied` identifies the adopted block, revision and plan generation. The `rig.replaced` event
carries the applied document and its edit origin, including for the sender. Other terminal
outcomes include `superseded`, `stale_load`, `expired`, `target_unavailable` and `compile_failed`.
Only one candidate owns compiler resources at a time. With retention enabled, admission also
requires a managed preset binding and room in the feed. An applied change identifies its
`edit_position` in the replacement event and terminal outcome.

Set `require_guarded_rig_writes` to true to enforce this contract. The engine advertises the
active setting as a feature and returns `unsupported` for legacy `rig.patch`, `rig.apply`,
`rig.load` and `rig.switch` on both Unix and TCP. With retained outcomes enabled, a selection
also requires the local preset service's `edit_recall` scope. `SIGHUP` refreshes the cost table
and asset inventory while keeping the playing load. This setting defaults to false.

### Guarded output mute and panic

With `live_mute`, send `engine.mute` or `engine.panic` with `live: {request, permit}` from
the issuing connection. A per-chain mute also sends the observed `if_load`. The permit is
issued by `rig.live.permit` against the playing snapshot, including the empty snapshot at
startup. An intervening mute invalidates the earlier permit for mute writes. A per-chain handoff
also checks the load and render plan again at the output block.

Look up the original request using `rig.live.outcomes`. The queued receipt means the renderer
has yet to decide. The terminal outcome says whether the mute took effect, expired or lost
its target. A repeated request number retrieves the original outcome. It cannot mute again.
Whole-output mute applies to processed and dry audio. The dry latch, playing preset and undo
history are independent, and earlier buffered audio still plays out. A chain mute affects
only that chain's contribution to the processed bus. Unguarded mute and panic return
`unsupported` when `require_guarded_rig_writes` is active.

With `conditional_master_mute`, an applied master mute or panic receipt includes
`previous_mute` and `mute_revision`. A guarded master mute can include both
`engine_run_id` and `if_mute_revision` to require that exact master state. Every applied
master change advances it, including a panic while already muted. Per-chain mute and
tuner changes are independent of this revision.

An eligible panic supersedes a conditional master unmute while it is still awaiting
the renderer. The restore receives a `superseded` outcome. The panic has its own
renderer outcome and deadline. Once the renderer has claimed a restore, the engine
uses the ordinary busy and revision checks.

### Guarded block and history edits

With `live_document_patches`, the same handoff also accepts a single-chain `rig.patch`. Send
`ops`, `chain` when required, the same `if_load` and `if_seq`, and
`"live": {"document": true, "request": 42, "permit": 12}`. A bypass, model swap or other
discrete patch uses the usual patch validation and the current document's asset base. The
entire candidate enters the structural handoff and has one document outcome. Rampable
batches use the numeric gesture envelope.

With `live_effect_toggle`, the local input service can send `rig.effect_toggle` with `element`,
the observed `if_load` and `if_seq`, and a live request and permit carrying `deadline_ns`.
The engine takes the inverse of the block's current bypass state across its members and publishes
one timed outcome. The change has performance provenance and stays outside preset history.
The local service also uses `rig.rename` with `name`, `if_load` and `if_seq` after a library
rename. It updates the playing label without changing the load, render generation or edit binding.

`live_history` extends guarded `rig.apply` for the authenticated local service when edit retention
is enabled. Supply `live.history` with `{head: uint, direction: "undo" | "redo"}` alongside the
normal request and permit, the exact `if_load` and `if_seq`, and `live.deadline_ns` in the engine
host's monotonic raw clock. The service owns and validates the history head. The engine uses the
earlier deadline from the permit or request and reports `operation: "history"` in the outcome.
An adopted step retains `origin.history` with its before and after documents and advances the
document sequence even when a temporary performance setting masks the audible change. The
service uses this record to reconstruct the same history movement after a restart.

### Timed preset selection

An engine advertising `live_selection` accepts a `live` request on `rig.load`,
`rig.switch`, and local `rig.apply` with `activate: true`. Send the observed `if_load`
and `"live": {"request": 42, "permit": 12}`. Selection uses the load scope of the
permit. Its document revision may advance as a result of changes to the outgoing
preset. An explicit `if_seq` still opts into an exact document precondition.

A local selector can also supply `live.deadline_ns`, expressed in the engine host's
monotonic raw clock. The earlier of the permit and trigger deadlines applies. A
service can therefore account for elapsed time before it obtained the engine permit.

`queued` reports preparation or renderer handoff. Cold selection compiles a complete
candidate on a worker. It rechecks the preset file and any `edit_recall` coverage when
the candidate is ready. `rig.switch` uses matching prepared warm content if available.
With `fallback: false`, missing warm content returns `warm_not_ready`. A staged warm
handover that misses its deadline is withdrawn.

`rig.live.outcomes` reports `operation: "selection"`. An applied outcome carries the
new load ID, revision, render block, and warm or cold result. The engine broadcasts the
same applied load and cause in `rig.replaced`. Expiry leaves the previous load in place.
With `lite_first: true`, a cold selection can adopt the Lite and then promote the Full
in the background under the same load. The deadline covers the first activation.

A local selection authority can send `rig.live.cancel_selection` with the original
`engine_run_id`, `connection` and `request`. A `superseded` response guarantees that the
request cannot adopt. `selection_committed` means the renderer has already claimed it.
Read its outcome before changing any scheduling context that depends on the selection.

### Retained applied edit feed

Set `retain_edit_outcomes` to `true` in the daemon configuration when a local durable consumer
is present. The engine then advertises `edit_feed`. It reserves one of 64 slots before admitting
a guarded preset edit. A declined or superseded handoff releases its reservation. Only applied
edits enter the feed. A full feed or a graph awaiting its preset binding returns `busy` to guarded
preset edits. Retained before/after document payloads have a combined 4 MiB budget. A single
effect larger than the budget returns `too_large`. Physical input continues to use the renderer
queue with its existing reserved capacity.

Use a Unix connection or authenticated loopback TCP for these methods. Supply `engine_run_id`
from `engine.hello` with every call. The engine run bounds the lifetime of the feed.

| Method | Contract |
|---|---|
| `rig.edit.bind` | Bind an opaque `preset_id` to the currently observed graph with `if_load` and `seq`. Guarded document edits carry the binding to the adopted graph through their retained position. A new activation or a graph changed outside the feed requires a new binding. |
| `rig.edit.read` | Read at most eight records after the optional `after` position, which defaults to the last acknowledgement. Returns `acknowledged`, the last position returned in `through`, and the current `head`. Repeated reads leave the feed intact. A record too large for one Unix packet can be read over authenticated loopback TCP. |
| `rig.edit.ack` | Release the contiguous prefix ending at `through` after its effects or recovery classifications are durable. Repeating an acknowledgement returns the current acknowledged position. |

A record identifies the connection, request, rig, load, graph revision and render block.
Numeric records carry the complete normalized change or batch. Every member includes its node
type, original gesture identity and the edit's position. Structural records carry the normalized
`document_edit.before` and `document_edit.after` and the edit origin. A record with
`graph_position` depends on the graph produced by the structural edit at that earlier position
under the same `preset_id` binding. Local `rig.get` reports the feed positions, current graph
revision and any binding. Its `load_position`, when present, is the latest outstanding applied
edit for the current load. A position outside the available range returns `outcome_gap`. A new engine run
returns `stale_run` for the old cursor. The consumer accounts for any unresolved work from
the previous run using its durable records and the current snapshot.

When `edit_recall` is advertised, local selection requests can include an `edit_recall` object.
Send `engine_run_id` and `identity_key`, the document metadata key the local library uses for
preset identity. The library uses the identity alone in that field and `identity:graph` for
the bound `preset_id`. The engine checks the identity on the selected file, with the document
name as a fallback for older files without metadata. `rig.load` and `rig.switch` return
`edit_recovery_pending` if this preset has an outstanding retained handoff or an unacknowledged
edit. A guarded warm switch reuses its prepared content only when it matches the checked file.
An unrelated preset remains eligible.

A local `rig.apply` with `activate: true` can additionally give `working_scope` and `through`
in `edit_recall`. Supply these only with the verified working document that includes the exact
effects through that position. The engine refuses newer edits. If a structural effect changed
the graph, recall uses the stable preset identity and verified feed position. On success the
engine binds the new load to the supplied working scope.

### Where a document comes from, and what a client can read back

Two ways in, and they differ only in where the bytes live:

- **`rig.load`** names a file under `rigs_root`. Relative model/IR paths in it resolve against *that
  file's own directory* first, which is what lets a rig be checked in next to its models.
- **`rig.apply`** carries the document itself, which is the path a UI takes: it owns the document, so
  a structural edit is one publish rather than a sequence of graph ops it would have to get right
  (docs/ui-integration-plan.md §1.1). Relative paths resolve against `rigs_root`, the same trust
  boundary a `rig.load` name lives behind. An absolute path is the operator's business on the Unix
  socket and is refused (`path_refused`) for a document that arrived over TCP — see "Rig names and
  trust" below.

`engine.status` reports which one it was as `rig_source`, with `rig` (the path, empty for an applied
document) and `rig_name` (the document's own name) beside it.

**`rig.get` hands back the engine's parse of the document it is running**: every chain with its id,
name and channels, and every node with its `id`, `element`, `role`, `type`, `bypass` and parameters —
including the node ids the engine *minted*, which is the only place a client can learn them. It is
**what is playing**, kept exactly: every ramped value a client turned is in it, and with `seq` and the
events below it is what a view of the pedal starts from and then follows. It is still not the rig
*library* — which rigs exist, which is saved, what undo remembers belong to the pedal service
(pedal.project, D17) — but a client that wants to know what the engine is running reads it here rather
than trusting its own copy.

It is also a **fixed point**: applying what `rig.get` returned changes nothing, so it does not advance
the generation. That is what makes the read-back usable for reconciliation rather than something to
be careful with.

**What a node has *derived* is `rig.state`.** `rig.get` says what the document asked for. Some node
types compute something further -- flowEQ decodes three latent values into the thirteen parameters of
a five band EQ and then into a response curve; the tuner reads the audio it has heard into a note and
a few cents -- and that is what a client draws, so the engine serves it rather than making every
client re-run the model, or run one of its own:

```json
{ "id": "s", "method": "rig.state" }
```
```jsonc
{ "ok": true, "generation": 7,
  "nodes": [ { "chain": "main", "node": "eq", "element": "eq", "role": "",
               "type": "nc.eq.flow",
               "state": { "model": "vae3d_beta_0.0010", "latent": [0.5, 0.0, 0.0],
                          "strength": 0.5, "extend": false, "auto_gain": false,
                          "in_db": 0.0, "out_db": 0.0, "gain_db": 0.0,
                          "bands": [ { "type": "lowshelf", "gain_db": -0.25, "freq": 150.48, "q": 0.71 }, … ],
                          "curve": { "f_min": 20.0, "f_max": 20000.0, "points": [ … ] } } } ] }
```

`nodes` holds one entry per node whose type reports and nothing else -- a node type with no state of
its own is simply absent, and the array is empty when nothing in the rig reports. The values come
from the **audible plan**, not from the document, so what a client sees is what it could hear; a
node's `state` is its own vocabulary and its own documentation (docs/floweq.md for `nc.eq.flow`,
docs/tuner.md for `nc.tuner`). It is not a document and cannot be applied back: `rig.get` stays the
only read that is a fixed point. The `node_state` feature flag says the daemon serves the method at
all.

A node's state may be derived from its parameters or from **the audio it has heard**. `nc.eq.flow`
is the first kind: its answer changes when a control moves. `nc.tuner` is the second: it reports the
newest reading of a note, so in a rig that holds one the answer changes 750 times a second, and a
client that polls it is drawing a moving thing rather than reading a settled one. The mechanism is
the same -- the render thread writes a snapshot, `describe_state` reads it on the control thread --
but a client should poll the second kind at the rate it draws (`nc.tuner` publishes a `blocks`
counter so a held reading can be told from a live one).

**A client's own data goes in `meta`.** The document, each chain and each node may carry a `meta`
object, which the engine keeps exactly as written, returns from `rig.get` (and keeps through a
`rig.patch`), and never reads. A version, a colour, a layout hint: whatever the client needs to find
again. A change to `meta` alone compiles to the same plan, so it rebuilds nothing and the generation
stays where it was. `meta` must be an object. **Every other key is checked**: on a node, any key that
isn't `id`, `type`, `element`, `role`, `bypass`, `params`, `strings` or `meta` is a parameter, checked
against the node's schema; on the document, a chain or a connection, a key the engine doesn't define
is refused (`bad_request`, naming the key), so a misspelt `output_chanel` is an error rather than a
chain quietly playing on channel 0.

`features` in `engine.hello` and `engine.status` is the list of what a client can rely on:
`multi_chain`, `documents`, `rig_apply`, `rig_get_document`, `structural_crossfade`, `smooth_params`,
`bypass`, `guard`, `per_chain_mute`, `schema`, `tcp_transport`, `assets`, `record`, `local_transitions`,
`meta`, `bypass_ramp`, `cost`, `node_state`, `events`, `client_name`, `op_tag`, `if_seq`, `if_load`, `levels`. It grows as the slices land, and
absence is how a client degrades rather than guesses: a client that does not see `levels` hides its
meters rather than drawing a floor.

The error codes a client may have to act on are `bad_json`, `bad_request`, `unknown_method`,
`unknown_chain`, `rig_not_found`, `patch_rejected`, `compile_failed`, `asset_missing`, `over_budget`,
`path_refused`, `unauthorized`, `message_too_large`, `reply_too_large`, `too_many_connections`, `unsupported_protocol`
and `conflict`. A refusal is a normal answer:
the connection stays open (except after a framing error, a third failed authentication, or a full
connection table) and the running plan is untouched.

A parameter name the engine does not know is refused with the list of what it takes, at load and at
patch time alike: `node 'g' (nc.gain) has no parameter 'gainz'; it takes 'gain_db', 'gain', 'ramp_ms'
(alias)`. The catalogue those names come from is `engine.schema`, and docs/schema.md is the reference
for it — including which parameters a client may stream (a slider) and which it must commit on release
(a structural edit).

### Events: what changed, and who changed it

A connection that sends `engine.subscribe` is told about changes as they happen, instead of polling
`rig.get` to find out. An **event frame** is a message the client did not ask for: it has `event` and
no `id`, and it travels on the same connection, in the same framing, as the replies. A client tells
the two apart by that, and nothing else changes for it: a reply still answers its request, in order.

```jsonc
{ "event": "rig.replaced", "seq": 12, "generation": 5, "why": "switch",
  "origin": { "connection": 3, "client": "pedald", "tag": "footswitch:81" },
  "rig": "/var/lib/pedal/rigs/crunch.json", "source": "file", "name": "Crunch",
  "document": { … } }
```

| event | subscription | when, and what it carries |
|---|---|---|
| `rig.replaced` | `rig` | the running document was replaced: `why` is `load`, `apply`, `switch`, `reload` (SIGHUP) or `startup`. `rig`, `source`, `name`, `generation`, `seq`, and the whole `document` as `rig.get` would return it |
| `rig.patched` | `rig` | a structural or bypass patch landed: `chain`, the `ops` as sent, `generation`, `seq`, and the whole `document` after it |
| `rig.params` | `params` | ramped values moved: `values`, one entry per parameter, each `{chain, node, param, value, origin, seq}` plus `address` (the op's own `node`/`element`/`role`/`port`). `node` is the **document node the value landed on** — a macro addressed by `element` names the macro's node — and is null when the value is runtime state that is not in the document (a per-port setting, or one primitive inside a macro). Coalesced: see below |
| `engine.mute` | `state` | the engine, or one `chain`, was muted or unmuted (`mute`, and `panic: true` for `engine.panic`) |
| `engine.state` | `state` | something a status light binds to changed: `state`, `health`, `issues` (code, severity, chain, node: no counts), `rig`, `name`, `generation`, `audible_generation`, `mute`, `warm` (each document's rig, name, state and verdict, and `pressure_holding`) and `cost` (`cost`, `effective`, `over`, `verdict`, `lite_first`). Compared at most every 100 ms, sent only when it differs, and once straight after subscribing so a client starts from something. **DSP load and levels are not in it**: they move every block, and a meter polls `engine.levels` |
| `engine.assets` | `assets` | the library was rescanned (`engine.assets` with `refresh`, or SIGHUP): `models`, `irs` (counts) and `scan`. Read `engine.assets` for the list |
| `resync` | always | this connection missed events (below). Read `rig.get` and `engine.status` again |

**`origin`** is who caused it: the `connection` number `engine.hello` returned, the `client` name it
gave (or `""`), and the request's `tag` when there was one. A change nobody asked for — a SIGHUP
reload, the startup rig, a warm switch that completed after its request gave up — has
`{"connection": 0, "client": "namchaind"}`.

**`echo: false`** leaves out every event this connection caused itself: a knob it is turning does not
come back to it. The default is to echo, which is what a client that wants one code path for every
change wants. **`documents: false`** leaves `document` out of `rig.replaced` and `rig.patched`, for a
client that only shows names (a status light, a log).

**Parameter values are coalesced** per connection: a value that moves again before it has been sent
replaces the one waiting, and a connection is sent at most one `rig.params` frame per
`min_interval_ms` (default 50, 0 to 1000). The first change after a quiet spell goes at once. A knob
streamed at 100 Hz therefore reaches a 50 ms subscriber as about 20 frames a second, each with the
latest value, and the last value is always sent. **Order holds**: a connection's waiting values are
sent before any `rig.patched` or `rig.replaced`, so a value is never applied to a document that has
already gone. Set `min_interval_ms: 0` to deliver each revision as a complete frame without
coalescing it with another revision.

**A slow reader cannot cost the engine memory.** Each connection's unsent events are capped at 256 KiB;
past that, what is waiting is dropped and so is everything after it, until the connection has drained
below 64 KiB, when it gets one `resync` and events start again. The render thread never sees any of
this: events are made and sent on the control thread, after the change they describe.

A subscriber is a connection, and connections are counted: the pedal holds pedald's two, rigpa's
one, one per ljoss, and `namchainctl watch`. A pedal's `tcp_max_connections` should be at least 8.

### One document, several chains

A rig spec may hold up to `max_chains` (8) chains, each with an id the client owns, an input and an
output device channel, and its own graph (docs/rig-pipeline.md §2). What that means at runtime:

- **One plan per chain, one generation per document.** Every chain is compiled, prewarmed and bound
  before anything becomes visible, and a document that fails to compile anywhere fails whole — the
  running document keeps rendering.
- **Two chains may read the same input channel**, and **two chains writing one channel are summed**,
  with the sum clamped on the way to the device. That is what makes a guitar chain and a vocal chain
  two rows of one mixer rather than a fight over a channel.
- **A document apply crossfades its chains one at a time.** With no admission control, dual-rendering
  every changed chain at once is how a two-chain rig asks for three times the CPU it has; the stagger
  keeps the peak at two of the *largest* chain instead. `engine.status` reports
  `max_concurrent_transitions`, which is that rule as a number: 1 means it has never overlapped. The
  cost is that applying a document takes up to `chains × fade_ms` rather than `fade_ms`.
- **A structural edit fades only where it changed the chain.** What the edit did not touch keeps its
  instance and state, and a change only to values that ramp builds no plan at all
  (docs/transitions.md, "Local transitions"). The reply says what each changed chain got
  (`transitions`), and `engine.status` counts `local_transitions` and repeats the newest list as
  `last_transitions`. `local_base_mismatches` counts a local plan that found a different plan playing
  than the one it was built against and switched straight to its final plan, without a fade; it
  should stay 0.
- **A chain whose graph and channels did not change is not replanned and does not fade.** A patch to
  the guitar chain leaves the vocal chain's plan, its models and its generation exactly where they
  were. A publish that changes nothing at all does not advance the generation, so reloading the same
  file reports that nothing happened rather than leaving a client waiting for an adoption that will
  never come.
- **Per-chain mute keeps the chain running.** Its output is dropped from the bus after the chain has
  run, for the same reason `engine.mute` zeroes after the chain: a muted chain whose inference is
  skipped freezes its state and clicks on unmute (G14).
- **A chain the new document does not have stops immediately.** Its plans are retired rather than
  faded — a removal is not a transition between two plans, and inventing a fade-to-silence path for it
  would be a mechanism nothing else needs. A client that wants the removal to be gradual mutes the
  chain first, which is a ramp.
- **A chain's channels must exist.** A chain naming a capture or playback channel beyond
  `capture_channels`/`playback_channels` is refused at load with a message naming the chain, and a
  device that turns out to give fewer channels than configured is refused when it is opened — reading
  a channel that is not there is not something to discover on the audio thread.

`engine.status` therefore carries a `chains` array, in the document's order, one entry per chain:

```json
{ "id": "voc", "name": "Vocal", "input_channel": 1, "output_channel": 1,
  "generation": 3, "audible_generation": 3, "adopted_generation": 3, "target_generation": 3,
  "transition_active": false, "muted": false, "failed_nodes": 0, "guard_trips": 0 }
```

### Health, and what a status light binds to

`health` is one word — `ok`, `warn` or `error` — derived from `issues`, which is what a small control
binds to without parsing anything:

```json
"health": "error",
"issues": [ { "code": "device_lost", "severity": "error",
              "message": "the audio device is not open; the render thread is retrying every 250 ms",
              "count": 1 } ]
```

`code` is stable and machine-readable (the client maps it to its own words and icon); `severity` is
per issue and `health` is the worst of them, so the two cannot disagree; `count` accumulates; and
`chain`/`node` name the culprit where there is one. Issues are **current state, not a log** — one that
stops being true disappears, which is the property that makes the light worth having:

| code | severity | true while |
|---|---|---|
| `device_lost` | error | the device is not open and the render thread is retrying |
| `node_failed` | error | a node returned a non-finite sample and has been taken out of the path |
| `xruns` | warn | the device has missed deadlines *recently* — fed by the deltas and drained, not the driver's cumulative counter, which never clears. Counted from the baseline an open takes, so the cost of starting a stream (`startup_xruns`) never raises it: a pedal resumes its rig at power-up, and a warning at every power-on is a warning nobody can read |
| `render_errors` | warn | the render thread has reported errors recently |
| `not_realtime` | warn | a real-time policy was asked for and is not in force |
| `memory_not_locked` | warn | `mlockall` was refused while `lock_memory` is on |
| `asset_missing` | warn | a block's model or IR is not in the library, so it plays as if bypassed. One per block, with `element`, `param`, `kind` and `reference` besides `chain` and `node` (docs/assets.md) |
| `cost_over` | warn | the running document's units cost more than the table's `headroom` with every model that can be trimmed trimmed. Only the configured rig gets here (a client's publish is refused instead); it plays, and may miss deadlines |
| `cost_unknown` | warn | a node was charged its `unknown` cost because this device has no measured row for it: admission is guessing, in the expensive direction (D8). One per node, with `element`, `reference` and `row` |
| `cost_table_missing` | info | there is no readable cost table at `cost_table`, so every unit is charged its unknown cost. The rigs that fit still play; the device has simply not been measured |
| `model_slimmed` | info | a block plays its smallest model to fit the model budget. One per block, with `element` and `reference`: informational, because it is the budget doing its job, but named, because a Lite does not sound like the Full the rig names |
| `transition` | info | a structural change is being crossfaded (normal, and it does not colour `health`) |
| `warm_behind` | warn | a warm document is more than `warm_max_behind_blocks` behind the audible one, so switching to it would not be current. `count` is how far behind. The rig is still warm and still switchable: this is the live form of the falsifier in `docs/warm-set.md` |
| `warm_not_ready` | info | a rig has been warmed but has not rendered a block yet. It is compiled and prewarmed, so a switch to it is still a handover; it is simply not yet known to be keeping up |

Two things deliberately *not* issues: a daemon asked for no real-time priority that has none, and one
asked not to lock memory, are doing exactly what they were told — the test for a healthy daemon
asserts both are quiet. `params_stale` stays a counter, because a parameter that arrived after its
target generation was superseded is an ordinary consequence of an asynchronous edit rather than a
fault.

The document-level `generation`, `adopted_generation`, `audible_generation`, `transition_active` and
`failed_nodes`/`guard_trips` are derived from those: `audible_generation` is the *previous* document
generation while any chain is still moving, so it means "the generation the device is hearing" even
in the middle of an apply. `max_chains` is the limit, published rather than assumed.

`mute` zeroes the *emitted* copy **after** the chain has run: a muted chain whose inference is
skipped freezes the model's state and clicks on unmute (plan.md G14).

`rig.patch` **routes by op class** (plan.md §5.3), and says which path it took in `kind`:

- If every op is a `set_param` the live plan's vtable can dispatch, the whole patch is `"smooth"`: one
  POD record per op on the ring, ramped inside the node over its own smoothing time. No recompile and
  no step; `engine.status` reports `params_applied` once the render thread has taken it. The response
  is an acknowledgement, not a completion — adoption is asynchronous by design.
- Any other op — or a `set_param` the vtable cannot ramp, such as `gain_db`, which `nc.gain` only
  reads at build — makes the whole patch `"structural"`: the ops are applied to a *copy* of the
  current graph, and the copy is compiled and published only if every op succeeded. The render thread
  then dual-renders the old and new plans for `fade_ms` and equal-power crossfades their outputs
  (`rt::Crossfade`) before retiring the old one. `engine.status` reports `"structural_transitions":
  "crossfade"`, with `transition_active` and `audible_generation`/`target_generation` during the fade.
  A burst coalesces to the newest: one transition in flight, one pending.

`add_node` takes a node object in the rig's own syntax, parsed by the same parser, so a patched node
and a declared node mean the same thing. `rewire` repoints one input port. `bypass` sets a flag: the
node **keeps running** so its state stays warm, and its output becomes its dry input — which is why
un-bypassing does not step (plan.md G14). A patch that only bypasses (and ramps) answers
`"kind": "structural"`, because it changes the document, but builds no plan: its `transitions` say
`ramps`, with a `bypasses` count, the running plan crossfades each node between its output and its
input over `fade_ms`, and `generation` stays where it was. A patch is **all-or-nothing**: a rejected op or a graph the
compiler will not accept leaves the running plan rendering exactly as it was, and `generation`
unchanged. The full op list and semantics are in docs/transitions.md.

Every node's output is scanned for non-finite samples; a node that returns one is taken out of the
signal path for good and reported as `failed_nodes`/`guard_trips` in `engine.status`. A well-behaved
rig reports zero — which is the number to check first when audio is not what a patch expected.

### Rig names and trust

Two different trust levels, two different rules:

- The **operator** (`--rig`, config `rig`) may name any path; an absolute path or a path that exists
  relative to the working directory is taken as written, and a bare name resolves under `rigs_root`.
- A **socket client** (`rig.load`) may name only a file under `rigs_root`. Absolute paths, `..`
  traversal and symlinks that resolve outside the root are refused before any file is opened, and
  the target must be a regular file. A client must not be able to make the daemon read an arbitrary
  path and hand back the parse error (docs/rig-pipeline.md §5.1 item 1).
- A **network client** (`rig.apply`/`rig.patch` over TCP) may not name an absolute path *at all*:
  model and IR parameters in a document it applies, or in the ops it sends, must be relative to
  `rigs_root`. The local operator's absolute paths stay the operator's business, and a remote client
  may still *edit* a document that contains one — the rule is about what the client writes, not about
  what it can reach. Refused as `path_refused`, quoting the path, before anything is compiled.

### Macros: a block the engine lowers

A document may hold **macros** as well as primitives: `fx.eq.bands`, `fx.eq.tilt`, `fx.filter.cut`,
`fx.mix.drywet`, `fx.delay.feedback`, `fx.amp.tonestack`, `fx.cab.ir`. They are lowered into
primitives when a chain is compiled, so nothing on the render path — and no node type — knows that
macros exist. `rig.get` returns both views: the document with its macros, and the primitives they
became.

A macro is addressed by `element` or its node's `id` (its own parameters), or `element` + `role` (one node inside it), and
`engine.schema` publishes both its parameter map and its roles. docs/macros.md is the reference,
including what a macro-level `set_param` records and the two bypass rules.

### Assets: a model is an id, not a file

A `nc.nam` node's `model` and a `nc.cab.ir` node's `ir` are **references**, resolved when a document
is compiled: a file relative to the document first (as they always were), then the device's library by
id, then an absolute path. `engine.assets` lists the library and `engine.schema` resolves the same scan
into the palette's option lists, so an app never has to know the layout of the disk — and a document
that names `"model": "tweed/deluxe"` means the same thing on every device that has that model.

Resolution happens on the **copy the engine compiles**, never on the document it remembers: `rig.get`
hands back the ids the client wrote, and reapplying it is still a fixed point. A reference that
resolves nowhere makes its block play as if bypassed, reported as an `asset_missing` issue and in
`missing_assets` (in the rig replies and each chain of `engine.status`), naming the library, its size
and the nearest ids; a rescan republishes the rig, so a model copied in later takes over. Only a
reference on a node that isn't 1->1 still refuses the document as `asset_missing`.

docs/assets.md is the reference — ids, the two roots, what is read from a file (a header sniff, never
a load), and the `engine.assets` response in full.

### Render threads: how many cores the render path uses

`render_threads` is how many cores `namchaind` renders on. `1`, the default, is the engine that has
always run here: one render thread that reads the device, decodes each chain's input, executes every
chain's plan, crossfades, sums the output bus and writes the device. Above one, the chains are shared
out over that many threads pinned to `cpu` and the cores above it, and a block becomes:

1. **the coordinator** (the render thread, on `cpu`) reads the device and decodes every chain's input;
2. **every participant** executes its share of the chains — participant `p` takes chain `p`, `p+N`,
   `p+2N`, ... — including *both* plans of a chain that is mid-transition;
3. **the coordinator** mixes the crossfades, retires the plan that has faded out, skips muted chains,
   sums the output bus and writes the device.

What does not change: a chain is executed by exactly one thread, in its original node order, and only
the coordinator touches the transition bookkeeping, the reclaimer or the output bus. A document
rendered with `render_threads: 2` is therefore **bit-identical** to the same document rendered with
`1`, and `tests/test_daemon.cpp` asserts that sample by sample rather than approximately.

**What it does not help.** A chain cannot be split, so this shares out *chains* and nothing else. A
document whose weight is one long chain — an amp into an amp into a cabinet, which is what the pedal's
heaviest rig is — gets nothing from it, and the second half of a chain cannot start before the first
half has finished. The gain is for documents with more than one chain's worth of work: dual-mono rigs,
a guitar and a bass, a parallel path that exists for its own sake. The measurement and the trade-offs
are in `pedal.project/docs/multi-core.md` and its report.

`engine.status` reports `render_threads` (what the pool actually has), `render_threads_configured`
(what was asked for), `render_cores` (a bit per CPU the participants were confined to, read back from
the kernel rather than remembered) and `render_degraded`. A run whose `render_threads` is below its
configured value is not a multi-core measurement; a worker that cannot be created is reported rather
than silently dropped, and a configuration naming cores this process may not run on is refused at
startup, by name.

### The warm set: a rig rendered beside the one being heard

A rig can be **warm**: compiled, prewarmed and rendering on a core of its own, processing the same
input as the audible document, so that switching to it is a handover rather than a load, a parse and a
fade-in from silence. `rig.warm` asks for one, `rig.switch` makes one audible, `rig.cool` stops
holding one. `docs/warm-set.md` is the design — the ownership protocol, the handover, what is
guaranteed and what is not — and this is the surface.

```json
"warm": {
  "enabled": true, "device_core": 3, "cores": [1, 2], "priority": 70, "active_doc": 0,
  "switches": 4, "cold_switches": 1, "withdrawn": 0, "max_behind_blocks": 8,
  "set": [
    {"doc": 1, "generation": 7, "audible": false, "state": "warm", "core": 1,
     "rig": "/var/lib/pedal/library/rigs/next.json", "name": "next", "source": "file",
     "cost": 0.41, "verdict": "fits", "slimmed": false,
     "blocks": 9120, "warm_blocks": 9120, "behind_blocks": 0, "worst_behind_blocks": 2,
     "blocks_dropped": 0, "publish_holds": 0, "handover_blocks": 3}
  ]
}
```

Everything about it is absent when `warm_cpus` is empty, which is how `levels` says it is not
measuring. One entry per *document* rather than per rig, because that is what the engine holds: the
document the device is hearing (`state: "audible"`) and the ones being kept warm. `state` is `warming`
until a warmed document has rendered its first block, `warm` after that, and the numbers beside it are
what the health light and the switch's own latency are read from — `behind_blocks` (a gauge: the
device thread's input sequence minus the last one this document rendered), `blocks_dropped` (input
blocks the device thread could not hand over because the warm thread was behind by the whole pool),
`publish_holds` (fade blocks in which the outgoing document had published nothing new) and
`handover_blocks` (what the last switch into this document cost, request to fade closed).
`device_core` is the core the audible document renders on: the one a warm core may never be.

**What it guarantees.** A switch compiles nothing, loads nothing and allocates nothing on either
render thread: both documents are already rendering when the switch is asked for. The device thread
needs one block of setup — the warm thread has to let go of the incoming document — and then a
`fade_ms` crossfade, so a switch costs a block or two plus the fade (6.3–8 ms at 64 frames and 5 ms)
against the pedal's 50 ms budget. It can be *deferred* by any number of blocks, and the count is in
the status; it cannot be dropped, and it cannot make the device thread wait.

**What it does not guarantee.** That the warm rig is current to the last block, or that a rig's
history is the one the player would have heard had their foot been on that switch all along — that is
what `behind_blocks` measures and what the pedal's T8 falsifies. Nor that a rig is warm at all: a
client asks, the engine does what it is told, and a rig that is not warm is switched to cold. The
engine does not guess which rigs a player is one press away from; the service that owns the bank does
(D9), and the pedal's `pedald` is that service.

Warming is one document per warm thread in this slice. The configuration accepts a list of warm cores
because the pedal's layout has two, but only the first is used until D4's packing exists; the rest are
reported and idle.

### Cost and admission: what a rig costs on this device

A rig is admitted by what its units **cost**, measured on this device rather than assumed. The rules,
the units and the measurements are pedal.project
`docs/managing-processing-power-and-optimising-for-fast-switching.md` (D1–D9, P1–P9); this is the
engine's half of D9, which gives the engine the cost table, the per-document fit check and the
refusal, and gives the device the numbers.

**The table.** `cost_table` (default `/etc/namchain/cost.json`) is this device's measured table. A
**unit** is a NAM model at a submodel size (`NAM.<family>.<full|lite>`), an IR at a tap count
(`IR.<taps>`), or a node type (`node.<nc.type>`). Its cost is `1/n`, where `n` is the largest number
of copies of that unit that rendered a block within the deadline on one core with zero overruns, and
**costs add** (D2). The family of a NAM model is the architecture its file declares, or its
submodels' when it is a `SlimmableContainer` (which is a wrapper, not a network;
`model_family_from_file`). An IR is charged the cheapest row that is not shorter than it, so a
6000-tap cab pays the 8192 row. The format is the engine's; the numbers are the device's, measured by
`namchain-warm-bench measure` on the device and installed with `devices/<host>/cost.json`.

**Admission.** Every publish — `rig.load`, `rig.apply`, `rig.patch`, startup, SIGHUP, a rescan's
republish — costs the resolved document and applies D3's headroom, which is the table's own
`headroom` (0.8):

1. **Every node is charged**, in document order: chains in order, each chain's nodes as declared. A
   bypassed node counts, because it keeps running. What a charge needs — a model's family, an IR's
   taps — is read from the file and cached by path, size and mtime, so a publish does not reparse the
   library.
2. **A unit with no row costs `unknown`** (D8), never nothing: `unknown.NAM`, `unknown.IR` and
   `unknown.node`, each at least the dearest measured row of its kind. An unmeasured device therefore
   refuses heavy rigs rather than waving them through, and every node charged that way raises a
   `cost_unknown` warning naming it.
3. **Over the headroom, models are trimmed Full → Lite** (D6): the dearest saving first, as few nodes
   as it takes, and only nodes whose Lite row is measured. A trimmed node runs the submodel
   `SetSlimmableSize(0.0)` picks, chosen before the model is prepared, so the Full is never allocated
   or prewarmed. A node whose Lite row is not measured saves nothing and is not trimmed for show.
4. **If it is still over**, a client's publish is refused as `over_budget`, with the total, the
   headroom and every node's cost and row in the message. The running document keeps playing.
   The configured rig — at startup, on SIGHUP and on a rescan's republish — is **admitted anyway**,
   with a `cost_over` warning: refusing the rig a pedal powers up with would leave it silent, which is
   worse than a rig that may miss a deadline.

The rig is the unit, not the chain (D1): a rig renders on one core, all of its chains, so the whole
document is costed against one core's headroom. A chain is never split across cores, which is why
`render_threads > 1` is not part of this scheme.

**What a client sees.** `slimmed_models` in every rig reply (`rig.load`, `rig.apply`, `rig.patch`,
`rig.get`) and in each chain of `engine.status`, an entry per trimmed node with `chain` (in the
replies), `node`, `element`, `reference`, `row`, `cost` and `full_cost`; a `model_slimmed` issue per
trimmed node; and `cost` in `engine.status`, with `cost` (as it stands), `full_cost` (as written),
`headroom`, `over`, `verdict` (`fits`, `trimmed` or `over`), `trimmed`, `table` and `table_ok`,
`table_detail`, `table_host`, `table_measured`, `table_engine_commit`, `table_rows`, `unknown` and
`nodes` (every node's `row`, `cost`, `measured`, `slimmed` and `working_set_bytes`). `rig.cost` asks
the same question about a rig that is not playing, which is how the service costs its bank without a
second cost model of its own (D9).

The document `rig.get` returns is the one written: trimming is the engine's choice about the copy it
compiles, made afresh on every publish, so no document carries it and a stale choice never sticks.

### Lite-first publishes: the Lite now, the Full behind it

pedal.project `docs/managing-processing-power-and-optimising-for-fast-switching.md`, **P8**, settled
2026-10-09 after the owner listened to E2's fixed audition set and **could not hear a Lite standing in
for a Full**. That verdict is what licenses the substitution: a cold switch does not have to wait for
the whole rig to compile, because the Lite — about a third of the work — is not something the player
can tell from it. **P8 is in the engine**: the two-step publish, the catch-up replay that makes the
Full's state correct before it is crossfaded in, and the visibility D6 asks for. What is *not* in it is
at the end of this section.

`rig.load` and `rig.switch` take `"lite_first": true`. On a document with anything slimmable the
publish becomes two publishes, **on two threads**:

1. **The Lite**, on the control thread. The document is trimmed to Lite *whatever the budget says*
   (`CostOutcome::lite_first`) and published as usual, so the rig starts playing about a third of the
   compile time sooner. Every slimmable model goes to Lite, dearest first, whether or not it had to; a
   model whose Lite row is not measured saves nothing and is not trimmed for show.
2. **The Full**, prepared on the control thread and **compiled on the catch-up thread**. The same
   document is published again as an ordinary publish — resolved and trimmed by the budget rather than
   by the request — and crossfaded in by the transition machinery every other publish uses. What the
   control thread does for it is the *prepare* (validate, resolve, cost, which chains changed), which
   loads no model; the compile — the seconds a control loop would otherwise spend unable to answer
   anything — is not this thread's. That is what makes the Lite a state a client can **poll** rather
   than a step inside one call, which is D6's requirement; the request's reply therefore says
   `compiling` and `engine.status` says how it went.

Between the two the control thread **waits for the Lite to be what the device is playing** (bounded by
a fade; the same wait a local transition makes). Without that wait the second publish would arrive
while the first was still fading, and a plan that arrives mid-fade becomes *pending* — the newer one
retires it (`doc_runtime.h`) — so the Lite would be compiled, published and never heard, which is the
one thing the request is for.

**What the reply says.** `lite_first` is true when a Lite was published first, and then:

```jsonc
{ "ok": true, "rig": "…", "generation": 2,            // the Lite: what is audible when this is written
  "lite_first": true,
  "lite": { "generation": 2, "adopted": true,         // the render thread settled on it
            "cost": 0.17, "full_cost": 0.52, "verdict": "trimmed", "trimmed": true,
            "slimmed_models": [ { "chain": "main", "node": "a1", "row": "NAM.WaveNet.lite", … } ] },
  "full": { "state": "compiling",                     // compiled on the catch-up thread from here
            "catch_up": { "state": "exact", "replay": "running", "frames": 6347, … } } }
```

`full.state` is `nothing_to_trim` (the synchronous cases below), `compiling` (the Full is being built),
or `refused` (with `error`/`code`) when the Full cannot follow the Lite at all — over the headroom at
its own cost, an asset that has gone, a document that no longer validates. The cases worth knowing:

- **Nothing slimmable.** The Lite *is* the document as written, so there is nothing behind it to
  compile: one publish happens, not two, `lite_first` is false, `lite` is absent, and
  `full.state` is `nothing_to_trim`. A `lite_first` request on such a rig behaves exactly as an
  ordinary publish.
- **The Lite is already the budget's answer.** A rig that is over the headroom and has one slimmable
  model ends at the same document whether it was asked for a Lite or trimmed to fit, so the second
  publish has nothing to do: by the time it is prepared the document it would publish is the one
  already playing, and `engine.status`'s `catch_up.full` says `unchanged` (`generation` does not
  advance, because a publish that changes nothing is not one), while the reply's `lite_first` is true
  because a Lite *was* published first. The Lite that is left is not a temporary one, so `engine.status`'s
  `cost.lite_first` reports false and `cost.trimmed` carries D6's warning instead — the difference
  between "coming up to full" and "Lite: *blocks*", which are two different things to tell a player.
- **Over the headroom at Lite.** Refused as `over_budget`, naming the total, the headroom and every
  node, exactly as an ordinary publish refuses it: `lite_first` is a compile-time trick, not an
  exemption from D3. Nothing is published and the running rig is untouched — the first step is the
  only step that can succeed on its own, so it is the one that has to refuse.
- **The Full does not publish.** The Lite is playing and the Full is not, so the reply is still `ok`
  — what was published is not rolled back, a press never ends in silence — with `full.state` of
  `refused` and the reason in `full.error`/`full.code`. `engine.status`'s `cost.lite_first` stays true
  while that Lite stands in, which is the flag a panel shows.

**What a client can see (D6).** The temporary Lite is a **state**, not a step inside one call, and
there are two windows of it to observe:

- **While the Full is compiled** — `engine.status`'s `catch_up.full` is `compiling`, and `cost` is still
  the Lite's: `cost.lite_first` true, `cost.trimmed` true, `cost.cost` the Lite's, and the per-chain
  `slimmed_models` naming what was trimmed. `generation` is the Lite's, because the Lite *is* the
  published document until the Full lands; `chains[i].audible_generation` says the same thing from the
  render thread's side.
- **While the Full is caught up** (below) — `catch_up.full` is `published`, `catch_up.replay` is
  `running`, and `cost.lite_first` is still true: the Full's plans exist and its generation has
  advanced, but the device is hearing the Lite until the replay has made the Full's state current.
  `chains[i].audible_generation` is still the Lite's, which is what makes "coming up to full" a claim a
  client can check rather than believe.

`cost.lite_first` is cleared when the render thread is *playing* the Full — not when the Full is
published — so a panel that shows "Lite: coming up to full" shows it for exactly as long as it is true.
It is never true for a rig with nothing to trim, and in the `unchanged` case above it is false as soon
as the Full's own prepare has run, because the Lite that is left is not standing in for anything.

**Two questions, deliberately answered twice**: the reply's `lite_first` is about the publish that just
happened — a Lite went first, so the rig started playing sooner — while `engine.status`'s
`cost.lite_first` is about what is standing in *now*. They differ in the `unchanged` case, and nowhere
else. `lite.adopted` is what the engine read back from the render thread after that wait:
**false** means the Lite was published but this thread did not see the device settle on it inside the
wait's bound (no device is running, or the chain was still working through an earlier transition), and
the Full is compiled and published after it anyway.

**What a later publish does to a Full in flight.** The Full is compiled in the background, so a client
can publish something else while it is being built. Installing it afterwards would undo that publish —
the one the client asked for *last* — so a Full whose prepare no longer matches the engine's state is
**dropped**, not installed: `catch_up.full` is `superseded`, the Lite (or whatever the later publish
made audible) stands, and nothing is compiled in the control loop to paper over it. The check is the
stamp a prepare produces: the resolved document, the budget's trimming, the warm charge and the
generation it was built for.

**The catch-up replay is in.** E1/E2 measured that replaying about 170 ms per model into a cold
instance makes it bit-exact at depths 1–4, and that is what makes the Full's first 170 ms *correct*
rather than merely faded in. It is here now, in four pieces:

1. **The input history.** The device thread records the decoded capture it is already rendering into a
   ring (`InputRing`, `namchain/daemon/input_history.h`) — preallocated, single-producer, no lock and no
   allocation on the render path, and *off* entirely (one relaxed load per block) unless a two-step
   publish is in flight. The window it holds is sized per model from `nam/lookback.h`: `Ok` gives a
   finite exact length; `Unbounded` (an LSTM), an architecture the calculator does not know, or a node
   whose state a replay of input cannot restore (a biquad's IIR tail, a delay whose time may have moved)
   is **refused rather than approximated**, and the reply says which node and why. The ring is not the
   warm set's `BlockPool`, which holds four blocks and *drops* what does not fit: that is a hand-over
   buffer, and this is history.
2. **The replay.** A catch-up thread (started by the first two-step publish, parked when there is none)
   drains the ring into a window of its own, and replays the newest whole blocks of it — oldest first,
   in the device's own block alignment, so a block-delay node's buffer comes back the right length —
   into the Full's plans, discarding the output. The measurement is in `tests/test_catch_up.cpp`: a plan
   replayed this way produces the *same samples*, bit for bit, as one that has been running all along,
   and one that was not replayed does not.
3. **The hand-over.** The Full's plans are published marked `catch_up`, and the render thread holds them
   in `ChainRuntime::pending` — running nothing — until their state is exactly one block behind the block
   it is about to render. Until then the catch-up thread keeps feeding them every block the device
   produces, so the gap the compile left is closed by the same input the device is hearing rather than
   by a guess. A plan is only ever executed by one of the two: `PlanSlot::catch_up_owner` is claimed
   before each block and released after, the render thread claims it before it crossfades. Patience is
   bounded, and the bound is **the chain's own memory plus a quarter of a second**: past it the Full is
   crossfaded in with whatever state it has, and `catch_up.replay` says `abandoned`. It has to be at
   least the document's memory, because that is how long a covering window takes to *fill* — the ring
   holds the newest `frames` of input, so it reaches one at the speed of the audio clock. A fixed
   quarter of a second was shorter than the window for vip's model (14539 frames, 303 ms), so the render
   thread gave up before the replay could run and every `lite_first` press on the pedal published a cold
   Full: `catch_up.replay: no_input`, `catch_up.blocks: 0` (2026-10-10; `tests/test_daemon.cpp`, "a model
   whose memory outlasts the old fixed hold is still caught up exactly").
4. **The fade is the ordinary one, and the ordinary one is compensated.** `rt::Crossfade` normalises its
   equal-power weights by the correlation it measures from the first block, which is the law E2 measured
   (bench `--fade-shape compensated`, the bench's default); the bench's *unshaped* shape is its
   `equal-power` option, which is the one the engine does not use for this. So the Lite → Full crossfade
   needed no new shape — the doc's earlier note that it was "unshaped" was wrong about which of the two
   the engine implements.

**What the reply says.** `full.catch_up` is an object beside `full.state`:

```jsonc
"catch_up": { "state": "exact",     // the document's own answer: exact, inexact, empty, unbounded,
                                    // unknown or too_long
              "replay": "exact",    // what happened: exact, gap, no_input, busy, abandoned or none
              "full": "published",  // where the two-step publish's Full is: compiling, published,
                                    // unchanged, refused, ...
              "frames": 6347,       // engine frames of input the models need replayed
              "hold_frames": 18432, // how long the render thread will hold the Full for that replay
              "blocks": 101,        // blocks replayed and mirrored when the status was built
              "running": false, "detail": "…" }   // detail when something is not exact, or not exact enough
```

`engine.status`'s `catch_up` carries three more fields beside those, and they are the *history's* own
account rather than the plan's — the difference between a replay that never ran because the ring was
empty, one that never ran because the window never covered, and one that ran imperfectly. Every field is
a counter with one writer, so a poll can be read as a delta across a press:

```jsonc
"ring":   { "armed": true, "configured": true, "block_frames": 64, "channels": 2, "blocks": 1024,
            "written": 684, "consumed": 684, "dropped": 0, "head": 684, "tail": 684,
            "newest_seq": 59662, "oldest_seq": 59662 },  // one increment each on the render path,
                                                         // beside the store that was already there
"window": { "held": 228, "contiguous": 228, "blocks": 256, "need": 228 },  // what the catch-up thread
                                                         // built: `need` above `contiguous` is a hole,
                                                         // `need` above `held` is a window still filling
"progress": "done",              // idle, filling, replaying, mirroring, done: where that thread is
"fill": "need_met",              // why it left the fill: need_met, drained_head, deadline, unarmed, quit
"hold":   { "exact": 1, "abandoned": 0, "exact_at": 49152, "abandoned_at": 0 },  // which way the
                                 // hand-over went, and how many frames the render thread had held it:
                                 // `exact` is the replay making the plan current, `abandoned` is its
                                 // patience running out. `catch_up.replay` alone cannot say -- a plan
                                 // taken over as exact is briefly reportable as abandoned too
"seq":    { "fed": 49152, "executed": 49088 },  // the block the replay has fed the plan through,
                                 // against the last block it has executed: one apart is the steady
                                 // state, and a `fed` that stands still while the device renders is the
                                 // catch-up thread falling behind
"history_block_frames": 64,      // what the recording was sized for, against what the device renders:
"device_period_size": 64,        //   a device whose period is not the one the history was sized for
"period_mismatch": 0             //   records nothing, and this counter is the only trace that leaves
```

`engine.status` carries the same object as `catch_up`, which is what makes the stand-in and its outcome
things a client can *poll* rather than read once in a reply — the same distinction D6 draws for the trim
itself. A model that cannot be replayed at all is refused a catch-up with `state: "unbounded"` and the
node named, and the Full is published cold *and says so*: the rule is that the engine does not promise
what it cannot measure, never that it silently falls back.

**What it does not do yet**, each with the remedy drafted:

- **One row per architecture family.** Two WaveNets of different shapes are one family, which is the
  honest limit of what a file declares; a finer taxonomy needs the file to say more. Remedy: a family
  the model names itself, or a per-file row.
- **The dual render is not counted.** During a structural crossfade both plans render, so a
  transition between two documents that each fit costs up to twice the headroom for `fade_ms`. Remedy:
  the admission control of plan.md §5.3, which costs the fade; the doc's T4 tests the same boundary
  while switching.
- **Costs add, and that is an assumption.** D2's additive model is tested by the doc's T2, not
  assumed: two models crowding one core's cache cost more than either alone, which is why a row's
  `1/n` is measured at the fit point rather than from one model. `working_set_bytes` is reported
  beside every NAM node's cost so the working set against L2 stays visible as T2's falsifier.
- **Full or smallest, nothing between.** A container with more than two submodels is never trimmed
  part-way, and a `SlimmableWaveNet` (one model that slims by channels) counts at full size and is
  never trimmed. Remedy: a row per size the model offers and a trim that steps down one at a time.
- **The client cannot say which amp gives way.** The dearest is trimmed first and a tie goes to the
  later-declared node, so inserting an amp before an existing one can trim the existing one: a sound
  the player did not touch changes. Remedy: a per-node `size` parameter (`auto`, `full`, `smallest`),
  or a trim choice that sticks across publishes.
- **The offline tools do not apply it.** `namchain-render` and the soak render what they are given;
  admission is the daemon's.

## Levels

Every other number this protocol reports is about *timing* — how long a block took, how close it came
to its deadline, how many xruns there were. None of them can say what the audio is doing. A client
that wants a level meter, and a person asking "is the input dead or is the level just low", need a
different question answered: **how loud is the signal here, now** — at the device's input, at its
output, at each chain, and at every node inside each chain.

`engine.levels` answers it, and `engine.status.levels` carries the same object for a client that only
polls status. The answer is in **dBFS, one decimal**, with **-200.0 as the floor** — a number rather
than `-inf`, because the wire is JSON and a client doing arithmetic on a sentinel is a client that
works.

### What is measured, and where

| Place | Reported as | Why there |
|---|---|---|
| The device's input | `input.peak[c]`, `input.rms[c]`, `input.clipped[c]`, `input.frames[c]` per capture channel | The ADC's own level, before any chain routing or mute: a meter has to show what the device handed over, or a routing mistake reads as a dead input |
| The device's output | `output.peak[c]` … per playback channel | The sum of every chain on that channel, and `clipped` is the encode's own clamps — the saturation a listener hears |
| Each chain | `chains[].out` | What this chain contributed to the bus |
| Each node | `chains[].nodes[]` | Every primitive of every block, labelled with `node` (its id), `element` (what the client named — its own block, or the macro it was lowered from) and `role` (which primitive of that macro it is) |

A **macro has no runtime existence** — it is lowered into primitives that keep the client's
`element` — so "the level of every block in the rig" is a grouping by `element`, and the parts are
there for a client that wants to know which half of a cabinet block is hot. A node's float output is
*allowed* past 1.0 and routinely is, so a node's entry carries no `clipped`: full scale is the
device's limit, not the graph's.

A node's entry is its **output**, which is what the next node reads (the graph binds a producing
buffer straight to its consumers) — so "the level at the input of node X" is the entry of whatever
feeds X, and for the first node in a chain that is `nc.input`, whose output is the chain's block
input. The measurement runs after a bypass substitution, so a bypassed node's entry is the dry signal
its consumers actually see.

**Every entry carries `frames`**, the device's and a chain's as well as a node's, and all four numbers
of one entry come from **one read of one window**: `take` empties a probe as it reads it, so reading a
probe twice to fill in two fields would report the second field from the next, empty window.

`rms` is the **root of the mean square** of the window, in dBFS — the quantity a crest-factor reading
needs, rather than a rectified average (the two differ by 0.91 dB for a sine and agree for DC). It is a
level, not a loudness weighting: there is no attack, release or hold — that is the client's, and two
clients polling at different rates get different windows and so different means (the `peak` is the max
over the window and does not depend on how long the window was).

### Read and reset, and why

Every read **takes** its window: the accumulators are emptied as they are read, so two reads describe
disjoint windows and a poller's numbers add up over a long run. The alternative — a peak that holds
until it is cleared — makes "the peak since this client connected" the answer, which is not a meter.

The cost of that choice is one thing to know: **two reads in quick succession each get a window**, so
a client polling faster than the engine renders blocks will see empty (`frames: 0`) windows between
populated ones. A level with `frames: 0` is not a level; it is a window in which nothing was measured,
and a client should hold its display rather than draw the floor. (A test that reads `engine.status`
and then immediately reads `engine.levels` sees exactly this: the status call emptied the probes on its
way through.)

### What it costs the audio thread

The probes are **relaxed atomics written per sample**, in the loop the engine already walks:
`outputs_finite` scans every output sample for the non-finite guard, so a peak and a sum over the same
samples is a compare and an add on buffers that are already hot in cache. Per sample that is a
compare-exchange for the peak, an atomic add for the sum, another for the frame count, and — where
full scale means something — a third for the clip count. The square is accumulated as `x * x * 2^26` in
a `uint64_t`, each square clamped at `|x| = 16` so that a runaway or non-finite sample cannot wrap the
sum: exact, order-independent, and no floating-point accumulator shared between threads. There is **no
logarithm and no square root on the audio thread** — the mean, the root and the dB conversion all
happen on the control thread, where the JSON is built.

A node's probe lives in the plan, not in the daemon, because a plan is executed by whichever pool
worker owns its chain and it dies with the plan — a level from a plan nobody is running is not a
level. `render_threads` is 1 on the pedal today, and this is correct when it is not.

The probe is measuring **what the next node reads**: it runs after a bypass substitution, so a
bypassed node reports its dry level, which is what is actually there. A node the guard has failed is
left out of the answer entirely (its output is substituted dry, and reporting it as silence would send
somebody after the wrong thing) — the `node_failed` issue is what names it.

### Turning it off: `--levels` / `--no-levels`

Measuring is **on** by default, and the switch exists for the two cases where its per-sample cost is
not wanted: an appliance with no client polling levels at all, and a measurement that has to separate
the engine's own cost from the cost of watching it.

`--no-levels` (config key `"levels": false`) turns it off **at the source**, rather than answering
with floors:

| | measuring (default) | `--no-levels` |
|---|---|---|
| A node's probe | one per node, in the plan | none built — `CompileOptions::levels` |
| The render path | peak, sum, frames and clip per sample | no level work at all |
| `engine.levels` | the levels object | refused, `levels_disabled` |
| `engine.status.levels` | present | absent |
| `features` | includes `"levels"` | omits it |

It is **decided once**, when the daemon is constructed and when each plan is compiled, and it cannot
change while the daemon runs. That is not a limitation to work around: a plan is compiled on the
render path by a local transition, so a value that could change under it would be a probe that some
plans write and others do not — a meter reading a mixture of two engines.

The three absences are the point, and they are what the tests assert: a client that does not see
`"levels"` in `features` builds no meters, one that calls the method anyway is told why by name, and
`engine.status` does not carry a levels object full of `-200 dBFS`, which would say "silence" where
the truth is "nobody is measuring".

This is a switch for **cost**, not for safety: with it off, `engine.levels` is the only thing that
stops working. Nothing else in this document changes.

### When a probe is written, and how often it is read

Two knobs that decide what measuring costs. The first is **on by default** (2026-10-06); the second
defaults to **8 Hz**. Both came out of the campaign in the pedal repo's `bench-results/`, and are
documented because a knob nobody can find is a knob nobody can reproduce a number with.

| Option | Default | What it does | What it costs |
|---|---|---|---|
| `--levels-publish-period` / `--no-levels-publish-period` | **on** | A probe folds samples into `level::Window` — plain private memory — and adds that window to its atomics **once per period**, instead of writing them per sample | Latency: a reader can see a window that closed up to one period ago (1.33 ms at q=64). Nothing else: **every sample is still measured** |
| `--levels-rate-hz X` / `--no-levels-rate-hz` | **8** | Drains the probes at most X times a second; a read in between is answered from the held reply. `--no-levels-rate-hz` (or `0`) means every read is a real measurement | Freshness. At 8 Hz a level is up to 125 ms old — half what a 20 Hz meter can show, and below the point where a decaying bar reads as sluggish |
| `--levels-first-frame` / `--no-levels-first-frame` | off | A probe folds the period's **first** frame and skips the rest, on the device's input, each chain's output, the playback bus and every node | What the meter reads. One sample per period misses nearly every transient the peak exists to catch, and `rms` is that sample's magnitude rather than a mean over the window |

**Why publishing per period is the default.** A probe is four unpadded atomics, so probes share cache
lines; writing them per sample means the render thread loses those lines to its reader on every
sample. Folding into private memory and publishing once a period recovers **55% of the whole cost of
having meters** (5.40% → 3.66% of one core on a 34-node rig) *while measuring every sample* — unlike
`--levels-first-frame`, which buys a similar saving by not looking at 63 samples in 64. The meter
reads the same thing either way, because a publish **adds** rather than sets: add and max against the
zeroed reset a reader performs are order-independent, so no sample is lost or counted twice.

**Why 8 Hz.** The conversion — the square root, the logarithms, the JSON — is the one part of this
feature that buys nothing on the render core, and 8 Hz is half what a 20 Hz meter can show. ljoss
polls at 20 Hz, so five reads in six are answered from the held value. Raise it (or pass
`--no-levels-rate-hz`) for a client that wants a real window per read: a diagnostic counting windows,
or a measurement campaign, both of which want every one.

Four things worth knowing about the read path:

- **`--levels-rate-hz` does not change the render path at all.** The fold is the render thread's and
  it runs whoever is polling; only the *reading* is rate-limited, and reading happens on the control
  thread. If the question is render headroom, the publish mode is the knob and this is not.
- **The reply says which it gave you.** `cache.hits`, `cache.misses`, `cache.drains`, `cache.rate_hz`,
  `cache.first_frame` and `cache.publish` ride in the levels object, so a client — or a campaign
  measuring what a poll costs — can check that the configuration it asked for is the one it got
  instead of assuming it.
- **`frames` stays honest under first-frame.** It reports 1 per period rather than the period's
  length, because that is how many samples the level is a mean of. A client that reads `frames` (and
  ljoss does, to tell an empty window from a silent one) is told a sparse window from a full one.
- **A rate at or above the client's own changes nothing**, which is the point of choosing it rather
  than a fixed cap: a 20 Hz meter against a 20 Hz rate costs exactly what it costs with no limit.

Neither switch changes the audio. `--levels` alone decides whether the render path folds anything,
and the audio it renders is identical either way — pinned by a test that compares two plans compiled
with the flag on and off, sample for sample.

## Recording what the device heard

`engine.record` (`namchainctl record start NAME [--seconds S]`, `record stop`, `record`) answers "where
does this click come from". It writes `record_dir/NAME/`:

- `capture.wav`: every capture channel, exactly the bytes the device delivered, period after period.
  On an interface that returns its playback on a loopback channel, that channel is what the interface
  received.
- `playback.wav`: every playback period the render loop offered, all channels, whether or not the
  backend wrote it.
- `events.tsv`: one line per event, `period`, `frame` (in `capture.wav`), `event`, `count`. `dropped`
  means that period was not written (the output queue was full); `inserted` means the floor
  controller wrote that many periods of its own after it; `xrun` and `burst` are the driver's and the
  loop's. `gap` means the recorder's ring overflowed and that many periods are missing from both
  files, so everything after it is early by that much.
- `meta.json`: the format, the channels, and the rig and chains when it started.

The two WAVs are the same length and period-aligned: period *n* of one is period *n* of the other. A
drop or an insertion is a click that is not an xrun, which is why the queue counters are in
`engine.status` as well.

The render thread only copies each period into a preallocated ring (four seconds by default, two seconds when `tap_nodes`, `switch_window_ram`, or streaming is active); a writer thread does the I/O. A
recording ends at its length (default 600 s, at most 3600 s, and never past a local WAV's 4 GiB), on
`stop`, when the device reopens with another shape, or at shutdown. A name is one plain directory
component and an existing one is refused, so a client can create files under `record_dir` and nowhere
else, and cannot overwrite anything.

Optional flags on `start`:

- `tap_nodes: true`: captures every active node's output and wall-clock timestamps into `blocks/c<chain>_n<node>.wav` (or into `Period` packets when streaming). `meta.json` includes `plan_nodes` mapping `(chain, node_index)` to `id`, `element`, and `role`.
- `trace: true`: records `periods.tsv` (per-period `CLOCK_MONOTONIC_RAW` read/render/write timestamps, queue depth, active doc/generation, and fade alpha) and `trace.jsonl` (lock-free SPSC events from control, device-render, and warm threads, plus `engine.record {"action": "mark", "label": "…"}` slate anchors).
- `switch_window_ram: true`: buffers `switch_window_pre_s` (default 0.5 s) before and `switch_window_post_s` (default 0.5 s) after each switch handover in writer RAM, writing `switch_NNN/` (`capture.wav`, `playback.wav`, `outgoing.wav`, `incoming.wav`, `periods.tsv`, and `blocks/` if `tap_nodes`) only after `stop()`.
- `stream_to: "<host>:<port>"` (e.g. `192.0.2.10:47900`): connects the writer thread over TCP (`NCRS`-framed `MetaJson`, `Period`, `TraceEvent`, and `EndJson` packets) and skips continuous local `capture.wav`/`playback.wav`/`blocks/` disk writes to keep storage quiet during live takes. When `stream_to` is set, `record_dir` may be empty.

## Reload and device loss

- `SIGHUP` re-resolves and reloads the configured rig, exactly as `rig.load` does, and rescans the
  asset library at the same time. That is what
  `systemctl reload namchaind` means. Watch the rig file yourself and re-read on an explicit request;
  the daemon deliberately does **not** `inotify` the file (docs/rig-pipeline.md §5.2).
- `SIGTERM`/`SIGINT` stop the loop, stop the render thread and close the device. Exit code 0.
- A device that fails or is unplugged does **not** end the process. The render thread closes it,
  publishes `state: "lost"` and `device_lost++`, and reopens it every `device_retry_ms` until it
  returns, at which point `device_restored++` and streaming resumes. `engine.status` answers
  throughout. The systemd unit intentionally has no `BindsTo=`/`Requires=` on a `dev-snd-*` unit,
  which would stop the service at exactly the moment it is supposed to survive.

## A client

`namchainctl` is the reference implementation, over either transport (`tools/namchainctl/namchainctl.cpp`).
To record what a client sends and replay it later, as a repeatable test, see docs/sessions.md.
The smallest thing that works over the Unix socket is still four lines, because the datagram transport
has no framing to implement:

```python
import socket, json
s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
s.connect("/run/namchain/namchaind.sock")
def call(message):
    s.send(json.dumps(message).encode())
    return json.loads(s.recv(65536))
print(call({"id": "1", "method": "engine.hello", "protocol": 2}))
print(call({"id": "2", "method": "rig.load", "rig": "two-chains.json"}))
print(call({"id": "3", "method": "engine.status"})["status"])
```

Over TCP the handshake comes first — nothing else is answered until it succeeds — and every body
carries a length prefix:

```python
import socket, json, struct
s = socket.create_connection(("127.0.0.1", 47810))
def call(message):
    body = json.dumps(message).encode()
    s.sendall(struct.pack("<I", len(body)) + body)
    length = struct.unpack("<I", s.recv(4))[0]
    body = b""
    while len(body) < length:                 # one recv is not one message
        body += s.recv(length - len(body))
    return json.loads(body)
print(call({"method": "engine.hello", "protocol": 2, "token": open("/etc/namchain/token").read().strip()}))
print(call({"method": "engine.status"})["status"]["health"])
```

That is the whole client contract: a length prefix, a token, and the JSON above. A client that gets
those three right talks to the same daemon `namchainctl` does — which is asserted, not assumed:
`tests/cli/run_ctl.cmake` runs the daemon as a process and drives it with the real client over both
transports, and `tests/test_tcp.cpp` covers the framing and the token from the socket side.

## Install the unit

```
sudo install -Dm644 packaging/namchaind.json  /etc/namchain/namchaind.json
sudo install -Dm644 packaging/systemd/namchaind.service \
     /etc/systemd/system/namchaind.service
sudo install -Dm755 build/namchaind /usr/bin/namchaind
sudo install -Dm755 build/namchainctl /usr/bin/namchainctl
sudo install -d /etc/namchain/rigs          # put rig specs and models here
sudo systemctl daemon-reload
sudo systemctl enable --now namchaind
```

To drive it from another machine, turn the TCP transport on and give it a token **from a file** — a
token on the command line is visible to every local user in `ps`:

```
sudo install -Dm600 /dev/stdin /etc/namchain/token <<< "$(head -c 32 /dev/urandom | base64)"
# then in /etc/namchain/namchaind.json:
#   "tcp_listen": true, "tcp_address": "0.0.0.0", "tcp_token_file": "/etc/namchain/token"
sudo systemctl restart namchaind
namchainctl --host <this-host> --token-file /etc/namchain/token status
```

`tcp_address` defaults to `127.0.0.1`, so reaching the daemon across a network is a line an operator
writes deliberately. Off a trusted LAN, put it behind a tunnel rather than exposing the port: the
token travels in clear text, and the threat model above says what that does and does not cost.

The unit exists because a systemd service does not get `pam_limits`: without `LimitRTPRIO` and
`LimitMEMLOCK`, the render thread's `sched_setscheduler(SCHED_FIFO)` is refused and the daemon
silently runs `SCHED_OTHER` (docs/tuning.md). `RuntimeDirectory=namchain` creates `/run/namchain`
for the socket and removes it on stop, so a stale socket can never be the reason a start fails.
`Restart=always` is the coarse backstop; the daemon's own device handling is the fine one.

Run `systemd-analyze verify packaging/systemd/namchaind.service` after editing it. The two warnings
on an uninstalled tree (the binary is not at `/usr/bin/namchaind` yet, and there is no man page) are
expected.

## What is built, and what is not

Built: **the model budget** — a ceiling on what a document's models read per block, estimated from
each model's config, met by slimming slimmable models last-declared first and enforced by refusing a
client's publish that still does not fit (`over_budget`), with the configured rig admitted and
warned about, and `slimmed_models`, `cost` and three issue codes to show it ("Cost and admission",
above); **the macro layer** — seven macros (`fx.eq.bands`, `fx.eq.tilt`, `fx.filter.cut`,
`fx.mix.drywet`, `fx.delay.feedback`, `fx.amp.tonestack`, `fx.cab.ir`) lowered per compile into
biquads, gains, mixes and the existing delay line; a declared param map with a closed transform set,
so one knob drives as many node parameters as it means to and a macro-level `set_param` writes exactly
what the next compile produces; deterministic `element:role` ids; two bypass rules (`roles` and
`crossfade`) declared per macro; `element`/`role` addressing in `rig.patch`; macros published beside
primitives in `engine.schema` and expanded in `rig.get`'s `lowered` view; and an equivalence test per
macro against the hand-built graph it stands for (docs/macros.md); **the asset library** — `models_root` and `irs_root`, a cached recursive scan (id, relative
path, kind, size, mtime, and the sample rate/architecture/length a file's own header declares),
`engine.assets` with an explicit `refresh`, `options_from` resolved through the same scan in
`engine.schema`, model and IR references resolved by id with an `asset_missing` refusal that lists the
near misses, and the offline tools' path behaviour left exactly as it was (docs/assets.md); **the TCP transport** — length-prefixed framing over a non-blocking acceptor and per-connection
in/out buffers, a mandatory token with a constant-time compare, three authentication attempts per
connection, an authentication deadline, and the caps above, with `namchainctl` as the reference client
and `control` in `engine.status` reporting what actually came up; the lane mixer (`nc.mix` takes a
level, a mute and a polarity per input, addressed by port,
ramped, and refused by name when the port does not exist) and the health summary (`health` plus
`issues` with stable codes, derived from the state rather than tracked beside it); the node schema — every built-in declares its parameters (kind, unit, default, bounds with
inclusive/exclusive made explicit, step, scale, rampable), the compiler refuses a name it does not
declare, and `engine.schema` publishes the catalogue (docs/schema.md); and the smooth class across
every value a node has: gains by ramping, a filter by crossfading two coefficient sets, a delay time
by crossfading two read taps; the document protocol — `rig.apply` for a whole document in memory, `rig.get` returning the
engine's parse of what it is running, protocol 2 with `features`, and the per-chain array in
`engine.status`; the `smooth` op class (a `rig.patch` set_param ramps inside the node, no recompile, no step),
the offline scripted timeline that measures it (`namchain-render --graph rig.json --timeline
edits.json`, or `--torture N --seed S`, judged by the glitch detector), the structural dual-render
crossfade that a `rig.load`, a SIGHUP reload or a structural patch takes, the structural patch
protocol (`add_node`/`remove_node`/`connect`/`disconnect`/`rewire`/`swap_model`/`bypass` and a
non-rampable `set_param`), the per-node non-finite guard, and — since slice A2 of
docs/ui-integration-plan.md — documents of up to eight chains with per-chain plans, per-chain
generations, per-chain mute and device-channel binding, applied with staggered crossfades and with
unchanged chains left alone. See docs/transitions.md.

Not built, named in docs/rig-pipeline.md §7 so it is not mistaken for present:

- no `tail_hold` for a bypassed node with a tail (no built-in has one yet);
- no admission control or CPU cost model, so a plan too expensive to dual-render is not rejected before
  it runs, and the fade length is fixed rather than shortened under load — the staggered apply is what
  stands in for it. The model budget is the one rule that refuses a document for what it costs, and it
  costs memory read per block, not time;
- no *document-level* per-port setting: a lane's level, mute and polarity are runtime state addressed
  by port (`rig.patch`), so a rig file expresses them with a gain node in the lane rather than as a
  mixer setting (slice E's lowering is where that belongs);
- no option (string) parameter can be patched yet, so `mode` and `model` are changed by a reload or a
  `swap_model` rather than by `set_param` (slice B2's remainder);
- no macro that lowers to another macro, and no `nc.split` `mode` (`y`/`aB`/`crossover`/`dynamic`): a
  crossover is real DSP and is a macro of its own when something asks for one (docs/macros.md);
- no option parameter can be *ramped*, so changing a model, an IR or a filter mode is always a
  structural edit and a crossfade -- which is also the honest answer, a cabinet swap not being a knob;
- no TLS and no per-client identity on the TCP transport: one pre-shared token for one appliance, with
  a tunnel as the documented answer off-LAN (see the threat model above);
- no write path to the library and no `model.load`/`model.unload`/`model.list`: it is what the
  operator put on the device, listed by `engine.assets` (docs/assets.md §"What is not here");
- no presets, tags or favourites, and no amp/cab metadata beyond the directory tree;
- no `scene.*`, `model.*`, `bench.run` methods. Changes are pushed ("Events", above), but levels and
  DSP load are not: a meter polls `engine.levels` at whatever rate it draws, because a value that
  moves every block is not an event;
- no state-accurate NAM warm start (M3), so `swap_model` crossfades rather than replaying history.
