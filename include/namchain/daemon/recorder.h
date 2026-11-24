#pragma once

// A diagnostic recorder for the daemon: what the device delivered and what the engine gave back, a
// period at a time, as two WAV files a person can line up and compare.
//
// The question it exists to answer is "where does a click come from": the engine (the rig), the
// backend's queue (a dropped or inserted period, which is not an xrun and so is invisible in the
// xrun count), or something downstream of the daemon. So it records the device's own bytes -- every
// capture channel, which on an interface with a loopback return also carries what the interface
// received -- and the playback period the render loop offered, and it logs, per period, whether the
// backend dropped it or inserted periods after it.
//
// Extended for multi-track verification and sub-millisecond switch telemetry:
//   * per-node tap capture from RenderPlan::execute (zero-alloc via TapSink);
//   * lock-free SPSC trace rings from render, warm, and control threads (trace.jsonl);
//   * writer-thread RAM switch-window snapshot ring flushed to switch_NNN/ on stop();
//   * non-RT binary TCP streaming from the writer thread (NCRS framing) to offload SD I/O.
//
// The render thread only copies into a preallocated ring; a writer thread of its own does the file
// and network I/O. Nothing on the render side allocates, locks or blocks.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "namchain/graph/plan.h"
#include "namchain/pcm.h"
#include "namchain/rt/spsc_ring.h"

namespace namchain
{
namespace daemon
{

/// Wall-clock nanoseconds from CLOCK_MONOTONIC_RAW (falling back to CLOCK_MONOTONIC). RT-safe.
uint64_t monotonic_raw_ns() noexcept;

/// Period flags recorded in RecorderPeriodMeta::flags.
inline constexpr uint32_t kPeriodFlagSwitchFading = 1u << 0;
inline constexpr uint32_t kPeriodFlagWarmHold = 1u << 1;

/// Framing constants for the binary TCP stream (writer thread -> external receiver).
inline constexpr char kStreamPacketMagic[4] = {'N', 'C', 'R', 'S'};
enum class StreamPacketType : uint32_t
{
  MetaJson = 1,
  Period = 2,
  TraceEvent = 3,
  EndJson = 4,
};

struct StreamPacketHeader
{
  char magic[4] = {'N', 'C', 'R', 'S'};
  uint32_t type = 0;
  uint32_t payload_len = 0;
};
static_assert(sizeof(StreamPacketHeader) == 12, "stream packet header must be 12 bytes");
static_assert(std::is_trivially_copyable_v<StreamPacketHeader>);

/// The stream a recording is of. Fixed for the recording's life: a device that reopens with a
/// different shape ends it rather than writing a file whose header lies.
struct RecorderFormat
{
  unsigned sample_rate = 0;
  unsigned period_size = 0;
  unsigned capture_channels = 0;
  unsigned playback_channels = 0;
  PcmFormat format = PcmFormat::Unknown;
};

/// What happened to one period beyond its audio: the deltas of the backend's counters across it.
struct RecorderEvents
{
  /// The period was not written (the output queue was full, or the target refused it).
  uint32_t dropped = 0;
  /// Periods the output-queue floor inserted after this one.
  uint32_t inserted = 0;
  /// Driver xruns (either direction) while this period was read or written.
  uint32_t xruns = 0;
  /// A capture release with two periods already waiting: the loop had fallen a period behind.
  uint32_t bursts = 0;
};
static_assert(sizeof(RecorderEvents) == 16);
static_assert(std::is_trivially_copyable_v<RecorderEvents>);

/// Optional features enabled when starting a recording.
struct RecorderOptions
{
  bool tap_nodes = false;
  uint32_t max_tap_nodes = 32;
  bool trace = false;
  bool switch_window_ram = false;
  double switch_window_pre_s = 0.5;
  double switch_window_post_s = 0.5;
  std::string stream_host;
  uint16_t stream_port = 0;
  /// Linux only: pin the writer thread to this housekeeping CPU when >= 0.
  int writer_cpu = -1;
};

/// Per-period wall-clock timestamps and crossfade state captured on the render thread.
struct RecorderPeriodMeta
{
  uint64_t t_capture_read_ns = 0;
  uint64_t t_render_start_ns = 0;
  uint64_t t_render_end_ns = 0;
  uint64_t t_playback_write_ns = 0;
  uint32_t active_doc = 0;
  uint32_t generation = 0;
  uint32_t output_queue_frames = 0;
  uint32_t flags = 0;
  float fade_alpha_start = 0.0f;
  float fade_alpha_end = 0.0f;
};
static_assert(sizeof(RecorderPeriodMeta) == 56);
static_assert(std::is_trivially_copyable_v<RecorderPeriodMeta>);

/// Fixed-layout period header stored inside the preallocated ring and sent in Period stream packets.
struct RecorderSlotHeader
{
  uint64_t sequence = 0;
  RecorderEvents events{};
  RecorderPeriodMeta period_meta{};
  uint32_t tap_count = 0;
  uint32_t tap_sample_count = 0;
  /// Floats per side (outgoing, then incoming) when both crossfade buses follow; 0 outside fades.
  uint32_t bus_floats = 0;
  uint32_t reserved = 0;
};
static_assert(sizeof(RecorderSlotHeader) == 96);
static_assert(sizeof(RecorderSlotHeader) % 8 == 0, "the slot header must keep the audio aligned");
static_assert(std::is_trivially_copyable_v<RecorderSlotHeader>);

/// Non-owning view of per-node taps and crossfade buses passed into push_extended on the render thread.
struct RecorderTapData
{
  const graph::NodeTap* entries = nullptr;
  uint32_t entry_count = 0;
  const float* samples = nullptr;
  std::size_t sample_count = 0;
  /// Planar floats (`playback_channels * period_size`) when a document switch fade is active.
  const float* outgoing_bus = nullptr;
  const float* incoming_bus = nullptr;
};

/// Fixed-size POD trace event queued without allocating or locking.
struct TraceEvent
{
  uint64_t t_ns = 0;
  uint64_t period = 0;
  uint64_t detail_u64 = 0;
  int32_t doc = -1;
  int32_t param_i32 = 0;
  float param_f0 = 0.0f;
  float param_f1 = 0.0f;
  char kind[24] = {};
  char label[40] = {};
  char thread[12] = {};
};
static_assert(std::is_trivially_copyable_v<TraceEvent>);

inline void copy_bounded_cstr(char* dst, std::size_t cap, const char* src) noexcept
{
  if (cap == 0)
    return;
  if (src == nullptr)
  {
    dst[0] = '\0';
    return;
  }
  std::size_t i = 0;
  for (; i + 1 < cap && src[i] != '\0'; ++i)
    dst[i] = src[i];
  dst[i] = '\0';
}

inline TraceEvent make_trace_event(const char* kind, const char* thread, uint64_t t_ns, uint64_t period,
                                   const char* label = nullptr, int32_t doc = -1, int32_t param_i32 = 0,
                                   uint64_t detail_u64 = 0, float f0 = 0.0f, float f1 = 0.0f) noexcept
{
  TraceEvent ev;
  ev.t_ns = t_ns;
  ev.period = period;
  ev.detail_u64 = detail_u64;
  ev.doc = doc;
  ev.param_i32 = param_i32;
  ev.param_f0 = f0;
  ev.param_f1 = f1;
  copy_bounded_cstr(ev.kind, sizeof(ev.kind), kind);
  copy_bounded_cstr(ev.label, sizeof(ev.label), label);
  copy_bounded_cstr(ev.thread, sizeof(ev.thread), thread);
  return ev;
}

class Recorder
{
public:
  /// \brief Create \p directory (which must not exist) and start the writer thread.
  ///
  /// Writes `capture.wav`, `playback.wav`, `events.tsv` and `meta.json` (the \p meta text, as given)
  /// there. The recording ends by itself after \p max_seconds of audio.
  static std::unique_ptr<Recorder> start(const std::string& directory, const RecorderFormat& format,
                                         double max_seconds, const std::string& meta, std::string& error);

  /// Extended overload with per-node taps, event tracing, RAM switch-window capture, or TCP stream.
  /// When streaming, \p directory may be empty to disable local disk files.
  static std::unique_ptr<Recorder> start(const std::string& directory, const RecorderFormat& format,
                                         double max_seconds, const std::string& meta,
                                         const RecorderOptions& options, std::string& error);

  ~Recorder();
  Recorder(const Recorder&) = delete;
  Recorder& operator=(const Recorder&) = delete;

  /// \brief Render thread: queue one period. Never allocates, locks or blocks.
  ///
  /// \p capture and \p playback are the device's interleaved bytes, of exactly the sizes the format
  /// implies. \return false when the period was not queued: the recording is complete, or the ring
  /// was full (counted as an overflow, and logged as a gap by the writer).
  bool push(const void* capture, std::size_t capture_bytes, const void* playback, std::size_t playback_bytes,
            const RecorderEvents& events) noexcept;

  /// Render thread: queue one period with wall-clock timing metadata and optional per-node taps.
  bool push_extended(const void* capture, std::size_t capture_bytes, const void* playback,
                     std::size_t playback_bytes, const RecorderEvents& events, const RecorderPeriodMeta& meta,
                     const RecorderTapData* taps) noexcept;

  /// Lock-free trace pushers (each ring has one dedicated producer thread and one writer consumer).
  bool push_trace_render(const TraceEvent& ev) noexcept;
  bool push_trace_warm(const TraceEvent& ev) noexcept;
  /// Control-thread trace pusher (serialized by an internal non-RT mutex for multi-caller safety).
  bool push_trace_control(const TraceEvent& ev) noexcept;

  /// \brief Control thread: stop taking periods, write out what is queued, and close the files.
  /// Idempotent.
  void stop();

  /// True once the recording has all the audio it will get (its length, or a format change).
  bool complete() const noexcept { return complete_.load(std::memory_order_acquire); }

  const std::string& directory() const noexcept { return directory_; }
  const RecorderFormat& format() const noexcept { return format_; }
  const RecorderOptions& options() const noexcept { return options_; }
  /// Periods queued by the render thread, and those refused because the ring was full.
  uint64_t periods() const noexcept { return periods_.load(std::memory_order_relaxed); }
  uint64_t overflows() const noexcept { return overflows_.load(std::memory_order_relaxed); }
  /// Totals of the events recorded so far, for a summary.
  uint64_t dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }
  uint64_t inserted() const noexcept { return inserted_.load(std::memory_order_relaxed); }
  uint64_t xruns() const noexcept { return xruns_.load(std::memory_order_relaxed); }
  uint64_t trace_events() const noexcept { return trace_events_.load(std::memory_order_relaxed); }
  uint64_t trace_overflows() const noexcept
  {
    return render_trace_.refused() + warm_trace_.refused() + control_trace_.refused();
  }
  uint64_t stream_bytes() const noexcept { return stream_bytes_.load(std::memory_order_relaxed); }
  uint64_t switches_captured() const noexcept { return switches_captured_.load(std::memory_order_relaxed); }
  bool streaming() const noexcept { return !options_.stream_host.empty(); }
  /// Why the writer failed (a full disk, say), or empty. A failed recording stops taking periods.
  std::string write_error() const;

private:
  struct SwitchWindow
  {
    std::vector<uint64_t> periods;
    std::vector<std::vector<unsigned char>> payloads;
  };

  Recorder();
  void writer_loop();
  bool write_slot(const unsigned char* slot);
  void drain_traces();
  bool emit_trace_event(const TraceEvent& ev);
  void record_switch_window(const RecorderSlotHeader& header, const unsigned char* wire_payload,
                            std::size_t wire_len, uint64_t period_index);
  void flush_switch_windows();
  bool send_packet(StreamPacketType type, const void* data, std::size_t len);
  void finish_files();

  std::string directory_;
  RecorderFormat format_{};
  RecorderOptions options_{};
  std::size_t capture_bytes_ = 0;
  std::size_t playback_bytes_ = 0;
  std::size_t bus_bytes_ = 0;
  std::size_t tap_entries_offset_ = 0;
  std::size_t tap_samples_offset_ = 0;
  std::size_t max_tap_samples_ = 0;
  std::size_t slot_bytes_ = 0;
  std::size_t slot_count_ = 0;
  uint64_t max_periods_ = 0;
  std::vector<unsigned char> slab_;

  // The ring: slot indices, one producer (render) and one consumer (writer).
  alignas(64) std::atomic<uint64_t> head_{0};
  alignas(64) std::atomic<uint64_t> tail_{0};

  /// Render thread only: every period offered, queued or not, so the writer can see a gap.
  uint64_t offered_ = 0;
  alignas(64) std::atomic<uint64_t> periods_{0};
  std::atomic<uint64_t> overflows_{0};
  std::atomic<uint64_t> dropped_{0};
  std::atomic<uint64_t> inserted_{0};
  std::atomic<uint64_t> xruns_{0};
  std::atomic<uint64_t> trace_events_{0};
  std::atomic<uint64_t> stream_bytes_{0};
  std::atomic<uint64_t> switches_captured_{0};
  std::atomic<bool> complete_{false};
  std::atomic<bool> stopping_{false};
  std::atomic<bool> failed_{false};

  rt::SpscRing<TraceEvent> render_trace_;
  rt::SpscRing<TraceEvent> warm_trace_;
  rt::SpscRing<TraceEvent> control_trace_;
  std::mutex control_trace_mutex_;

  std::thread writer_;
  int stream_fd_ = -1;
  std::FILE* capture_file_ = nullptr;
  std::FILE* playback_file_ = nullptr;
  std::FILE* events_file_ = nullptr;
  std::FILE* periods_file_ = nullptr;
  std::FILE* trace_file_ = nullptr;
  struct NodeWav
  {
    uint32_t chain = 0;
    uint32_t node = 0;
    std::FILE* file = nullptr;
    uint64_t data_bytes = 0;
    uint64_t periods_written = 0;
  };
  static bool append_node_tap_wav(std::vector<NodeWav>& wavs, const std::string& blocks_dir, unsigned sample_rate,
                                  unsigned period_size, uint64_t period_index, uint32_t chain, uint32_t node,
                                  const float* samples, uint32_t frames, std::vector<float>& zeros,
                                  std::string& error);
  bool blocks_dir_created_ = false;
  std::vector<NodeWav> node_wavs_;

  std::vector<unsigned char> wire_buf_;
  std::string trace_line_buf_;

  // Writer-thread RAM switch-window state (never touched on render thread).
  std::size_t switch_pre_slots_ = 0;
  std::size_t switch_post_slots_ = 0;
  std::vector<std::vector<unsigned char>> switch_pre_ring_;
  std::vector<uint64_t> switch_pre_periods_;
  std::size_t switch_pre_head_ = 0;
  std::size_t switch_pre_filled_ = 0;
  bool switch_capturing_ = false;
  std::size_t switch_post_remaining_ = 0;
  SwitchWindow active_window_;
  std::vector<SwitchWindow> completed_windows_;

  uint64_t next_sequence_ = 0;  ///< writer: the sequence number it expects next, to log gaps
  uint64_t capture_data_bytes_ = 0;
  uint64_t playback_data_bytes_ = 0;
  /// Written by the writer once, before it sets \ref failed_; read only after seeing it set.
  std::string write_error_;
  bool stopped_ = false;        ///< control thread
};

} // namespace daemon
} // namespace namchain
