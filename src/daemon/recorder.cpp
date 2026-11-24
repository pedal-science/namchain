// The daemon's diagnostic recorder. See namchain/daemon/recorder.h for what it is for.
#include "namchain/daemon/recorder.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__linux__)
  #include <pthread.h>
  #include <sched.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <limits>

namespace namchain
{
namespace daemon
{

uint64_t monotonic_raw_ns() noexcept
{
  struct timespec ts{};
#if defined(CLOCK_MONOTONIC_RAW)
  ::clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
#else
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
  return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ull + static_cast<uint64_t>(ts.tv_nsec);
}

namespace
{

constexpr double kDefaultRingSeconds = 4.0;
constexpr double kTapOrStreamRingSeconds = 2.0;
constexpr int kWriterIdleMs = 5;
constexpr std::size_t kWavHeaderBytes = 44;
constexpr std::size_t kMaxRamSwitchWindows = 8;

constexpr std::size_t align8(std::size_t bytes) noexcept
{
  return (bytes + 7u) & ~std::size_t{7};
}

void put_u16(unsigned char* at, uint16_t value)
{
  at[0] = static_cast<unsigned char>(value & 0xFFu);
  at[1] = static_cast<unsigned char>(value >> 8);
}

void put_u32(unsigned char* at, uint32_t value)
{
  for (int i = 0; i < 4; ++i)
    at[i] = static_cast<unsigned char>((value >> (8 * i)) & 0xFFu);
}

/// The canonical 44-byte header. The sizes are patched when the file is closed; until then they say
/// "empty", which is what a file cut short by a crash then honestly is to a strict reader.
void wav_header(unsigned char* out, PcmFormat format, unsigned channels, unsigned rate, uint32_t data_bytes)
{
  const unsigned width = static_cast<unsigned>(pcm_bytes_per_sample(format));
  std::memcpy(out, "RIFF", 4);
  put_u32(out + 4, 36u + data_bytes);
  std::memcpy(out + 8, "WAVEfmt ", 8);
  put_u32(out + 16, 16);
  put_u16(out + 20, format == PcmFormat::F32_LE ? 3 : 1);
  put_u16(out + 22, static_cast<uint16_t>(channels));
  put_u32(out + 24, rate);
  put_u32(out + 28, rate * channels * width);
  put_u16(out + 32, static_cast<uint16_t>(channels * width));
  put_u16(out + 34, static_cast<uint16_t>(8 * width));
  std::memcpy(out + 36, "data", 4);
  put_u32(out + 40, data_bytes);
}

bool write_all(std::FILE* file, const void* data, std::size_t bytes)
{
  return bytes == 0 || std::fwrite(data, 1, bytes, file) == bytes;
}

std::FILE* open_wav(const std::string& path, PcmFormat pcm_format, unsigned sample_rate, unsigned channels,
                    std::string& error)
{
  std::FILE* file = std::fopen(path.c_str(), "wb");
  if (file == nullptr)
  {
    error = "cannot create " + path + ": " + std::strerror(errno);
    return nullptr;
  }
  unsigned char header[kWavHeaderBytes];
  wav_header(header, pcm_format, channels, sample_rate, 0);
  if (!write_all(file, header, sizeof(header)))
  {
    error = "cannot write " + path + ": " + std::strerror(errno);
    std::fclose(file);
    return nullptr;
  }
  return file;
}

void close_wav(std::FILE* file, PcmFormat pcm_format, unsigned sample_rate, unsigned channels, uint64_t data_bytes)
{
  if (file == nullptr)
    return;
  unsigned char header[kWavHeaderBytes];
  wav_header(header, pcm_format, channels, sample_rate, static_cast<uint32_t>(data_bytes));
  std::fflush(file);
  if (std::fseek(file, 0, SEEK_SET) == 0)
    write_all(file, header, sizeof(header));
  std::fclose(file);
}

int connect_tcp(const std::string& host, uint16_t port, std::string& error)
{
  struct addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;

  const std::string port_text = std::to_string(port);
  struct addrinfo* res = nullptr;
  const int gai = ::getaddrinfo(host.c_str(), port_text.c_str(), &hints, &res);
  if (gai != 0)
  {
    error = "cannot resolve stream target '" + host + ":" + port_text + "': " + ::gai_strerror(gai);
    return -1;
  }

  int fd = -1;
  int last_errno = 0;
  for (struct addrinfo* rp = res; rp != nullptr; rp = rp->ai_next)
  {
    fd = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
    if (fd < 0)
    {
      last_errno = errno;
      continue;
    }
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    if (::connect(fd, rp->ai_addr, rp->ai_addrlen) == 0)
      break;
    last_errno = errno;
    ::close(fd);
    fd = -1;
  }
  ::freeaddrinfo(res);

  if (fd < 0)
  {
    error = "cannot connect stream target '" + host + ":" + port_text + "': " + std::strerror(last_errno);
    return -1;
  }
  return fd;
}

bool send_all(int fd, const void* data, std::size_t bytes, std::string& error)
{
  const auto* ptr = static_cast<const unsigned char*>(data);
  std::size_t sent = 0;
#ifdef MSG_NOSIGNAL
  constexpr int kFlags = MSG_NOSIGNAL;
#else
  constexpr int kFlags = 0;
#endif
  while (sent < bytes)
  {
    const ssize_t n = ::send(fd, ptr + sent, bytes - sent, kFlags);
    if (n < 0)
    {
      if (errno == EINTR)
        continue;
      error = std::string("stream send failed: ") + std::strerror(errno);
      return false;
    }
    if (n == 0)
    {
      error = "stream send closed by peer";
      return false;
    }
    sent += static_cast<std::size_t>(n);
  }
  return true;
}

void append_json_escaped(std::string& out, const char* text, std::size_t max_len)
{
  out.push_back('"');
  for (std::size_t i = 0; i < max_len && text[i] != '\0'; ++i)
  {
    const unsigned char ch = static_cast<unsigned char>(text[i]);
    switch (ch)
    {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (ch < 0x20)
      {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
        out += buf;
      }
      else
      {
        out.push_back(static_cast<char>(ch));
      }
      break;
    }
  }
  out.push_back('"');
}

void format_trace_json(const TraceEvent& ev, std::string& out)
{
  out.clear();
  char num[160];
  std::snprintf(num, sizeof(num), "{\"t_ns\":%llu,\"period\":%llu,\"kind\":",
                static_cast<unsigned long long>(ev.t_ns), static_cast<unsigned long long>(ev.period));
  out += num;
  append_json_escaped(out, ev.kind, sizeof(ev.kind));
  out += ",\"thread\":";
  append_json_escaped(out, ev.thread, sizeof(ev.thread));
  std::snprintf(num, sizeof(num), ",\"doc\":%d,\"param_i32\":%d,\"detail_u64\":%llu,\"f0\":%.6g,\"f1\":%.6g,\"label\":",
                ev.doc, ev.param_i32, static_cast<unsigned long long>(ev.detail_u64), static_cast<double>(ev.param_f0),
                static_cast<double>(ev.param_f1));
  out += num;
  append_json_escaped(out, ev.label, sizeof(ev.label));
  out.push_back('}');
}

std::FILE* open_periods_tsv(const std::string& path, std::string& error)
{
  std::FILE* file = std::fopen(path.c_str(), "w");
  if (file == nullptr)
  {
    error = "cannot create " + path + ": " + std::strerror(errno);
    return nullptr;
  }
  std::fprintf(file,
               "period\tsequence\tt_capture_read_ns\tt_render_start_ns\tt_render_end_ns\tt_playback_write_ns\t"
               "active_doc\tgeneration\toutput_queue_frames\tflags\tfade_alpha_start\tfade_alpha_end\n");
  return file;
}

void write_period_row(std::FILE* file, uint64_t period, const RecorderSlotHeader& header)
{
  const RecorderPeriodMeta& m = header.period_meta;
  std::fprintf(file, "%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%u\t%u\t%u\t%u\t%.6g\t%.6g\n",
               static_cast<unsigned long long>(period), static_cast<unsigned long long>(header.sequence),
               static_cast<unsigned long long>(m.t_capture_read_ns),
               static_cast<unsigned long long>(m.t_render_start_ns),
               static_cast<unsigned long long>(m.t_render_end_ns),
               static_cast<unsigned long long>(m.t_playback_write_ns), m.active_doc, m.generation,
               m.output_queue_frames, m.flags, static_cast<double>(m.fade_alpha_start),
               static_cast<double>(m.fade_alpha_end));
}

} // namespace

bool Recorder::append_node_tap_wav(std::vector<Recorder::NodeWav>& wavs, const std::string& blocks_dir,
                                     unsigned sample_rate, unsigned period_size, uint64_t period_index,
                                     uint32_t chain, uint32_t node, const float* samples, uint32_t frames,
                                     std::vector<float>& zeros, std::string& error)
{
  NodeWav* target = nullptr;
  for (NodeWav& entry : wavs)
  {
    if (entry.chain == chain && entry.node == node)
    {
      target = &entry;
      break;
    }
  }
  if (target == nullptr)
  {
    char name[64];
    std::snprintf(name, sizeof(name), "/c%u_n%u.wav", chain, node);
    std::FILE* f = open_wav(blocks_dir + name, PcmFormat::F32_LE, sample_rate, 1, error);
    if (f == nullptr)
      return false;
    wavs.push_back(NodeWav{chain, node, f, 0, 0});
    target = &wavs.back();
  }

  if (zeros.size() < period_size)
    zeros.assign(period_size, 0.0f);
  while (target->periods_written < period_index)
  {
    const std::size_t bytes = static_cast<std::size_t>(period_size) * sizeof(float);
    if (!write_all(target->file, zeros.data(), bytes))
    {
      error = "failed writing padding to node WAV";
      return false;
    }
    target->data_bytes += bytes;
    ++target->periods_written;
  }

  const std::size_t bytes = static_cast<std::size_t>(frames) * sizeof(float);
  if (!write_all(target->file, samples, bytes))
  {
    error = "failed writing node WAV";
    return false;
  }
  target->data_bytes += bytes;
  target->periods_written = period_index + 1;
  return true;
}

namespace
{

void interleave_planar(const float* planar, unsigned channels, unsigned frames, std::vector<float>& out)
{
  const std::size_t total = static_cast<std::size_t>(channels) * frames;
  out.resize(total);
  if (planar == nullptr)
  {
    std::fill(out.begin(), out.end(), 0.0f);
    return;
  }
  for (unsigned f = 0; f < frames; ++f)
  {
    for (unsigned c = 0; c < channels; ++c)
      out[static_cast<std::size_t>(f) * channels + c] = planar[static_cast<std::size_t>(c) * frames + f];
  }
}

} // namespace

Recorder::Recorder() : render_trace_(2048), warm_trace_(2048), control_trace_(2048) {}

std::unique_ptr<Recorder> Recorder::start(const std::string& directory, const RecorderFormat& format,
                                          double max_seconds, const std::string& meta, std::string& error)
{
  return start(directory, format, max_seconds, meta, RecorderOptions{}, error);
}

std::unique_ptr<Recorder> Recorder::start(const std::string& directory, const RecorderFormat& format,
                                          double max_seconds, const std::string& meta, const RecorderOptions& options,
                                          std::string& error)
{
  const std::size_t width = pcm_bytes_per_sample(format.format);
  if (width == 0 || format.sample_rate == 0 || format.period_size == 0 || format.capture_channels == 0 ||
      format.playback_channels == 0)
  {
    error = "the device is not running, so there is no stream to record";
    return nullptr;
  }
  if (!(max_seconds > 0.0))
  {
    error = "a recording needs a length greater than zero";
    return nullptr;
  }

  const bool streaming = !options.stream_host.empty();
  if (streaming && options.stream_port == 0)
  {
    error = "stream_port must be non-zero when stream_host is set";
    return nullptr;
  }
  if (directory.empty() && !streaming)
  {
    error = "a recording needs a directory or a stream target";
    return nullptr;
  }

  std::unique_ptr<Recorder> self(new Recorder());
  self->directory_ = directory;
  self->format_ = format;
  self->options_ = options;
  if (self->options_.max_tap_nodes == 0)
    self->options_.max_tap_nodes = 1;

  self->capture_bytes_ = static_cast<std::size_t>(format.period_size) * format.capture_channels * width;
  self->playback_bytes_ = static_cast<std::size_t>(format.period_size) * format.playback_channels * width;

  const std::size_t cap_off = sizeof(RecorderSlotHeader);
  const std::size_t play_off = cap_off + align8(self->capture_bytes_);
  std::size_t slot_bytes = play_off + align8(self->playback_bytes_);

  if (self->options_.tap_nodes || self->options_.switch_window_ram)
  {
    self->bus_bytes_ = static_cast<std::size_t>(format.playback_channels) * format.period_size * sizeof(float);
    slot_bytes += 2 * align8(self->bus_bytes_);
  }
  if (self->options_.tap_nodes)
  {
    self->tap_entries_offset_ = slot_bytes;
    self->tap_samples_offset_ =
      self->tap_entries_offset_ + align8(static_cast<std::size_t>(self->options_.max_tap_nodes) * sizeof(graph::NodeTap));
    self->max_tap_samples_ = static_cast<std::size_t>(self->options_.max_tap_nodes) * format.period_size;
    slot_bytes = self->tap_samples_offset_ + align8(self->max_tap_samples_ * sizeof(float));
  }
  self->slot_bytes_ = slot_bytes;

  const double ring_seconds =
    (self->options_.tap_nodes || self->options_.switch_window_ram || streaming) ? kTapOrStreamRingSeconds
                                                                                 : kDefaultRingSeconds;
  self->slot_count_ = static_cast<std::size_t>(ring_seconds * format.sample_rate / format.period_size) + 1;

  // A RIFF size is 32 bits, so the capture file (the wider of the two) bounds local WAV length.
  const uint64_t by_length = static_cast<uint64_t>(max_seconds * format.sample_rate / format.period_size + 0.5);
  const uint64_t by_riff = (std::numeric_limits<uint32_t>::max() - 36u) / self->capture_bytes_;
  self->max_periods_ = std::max<uint64_t>(1, streaming ? by_length : std::min(by_length, by_riff));

  if (streaming)
  {
    self->stream_fd_ = connect_tcp(options.stream_host, options.stream_port, error);
    if (self->stream_fd_ < 0)
      return nullptr;
    if (!self->send_packet(StreamPacketType::MetaJson, meta.data(), meta.size()))
    {
      error = self->write_error_.empty() ? "cannot write stream header" : self->write_error_;
      return nullptr;
    }
  }

  if (!directory.empty())
  {
    if (::mkdir(directory.c_str(), 0755) != 0)
    {
      error = errno == EEXIST ? "a recording called '" + directory + "' already exists"
                              : "cannot create " + directory + ": " + std::strerror(errno);
      return nullptr;
    }

    std::FILE* meta_file = std::fopen((directory + "/meta.json").c_str(), "w");
    if (meta_file == nullptr || !write_all(meta_file, meta.data(), meta.size()) || !write_all(meta_file, "\n", 1))
    {
      error = "cannot write " + directory + "/meta.json: " + std::strerror(errno);
      if (meta_file != nullptr)
        std::fclose(meta_file);
      return nullptr;
    }
    std::fclose(meta_file);

    if (!streaming)
    {
      self->capture_file_ =
        open_wav(directory + "/capture.wav", format.format, format.sample_rate, format.capture_channels, error);
      if (self->capture_file_ == nullptr)
        return nullptr;
      self->playback_file_ =
        open_wav(directory + "/playback.wav", format.format, format.sample_rate, format.playback_channels, error);
      if (self->playback_file_ == nullptr)
        return nullptr;
      self->events_file_ = std::fopen((directory + "/events.tsv").c_str(), "w");
      if (self->events_file_ == nullptr)
      {
        error = "cannot create " + directory + "/events.tsv: " + std::strerror(errno);
        return nullptr;
      }
      std::fprintf(self->events_file_, "period\tframe\tevent\tcount\n");

      if (self->options_.trace)
      {
        self->periods_file_ = open_periods_tsv(directory + "/periods.tsv", error);
        if (self->periods_file_ == nullptr)
          return nullptr;
        self->trace_file_ = std::fopen((directory + "/trace.jsonl").c_str(), "w");
        if (self->trace_file_ == nullptr)
        {
          error = "cannot create " + directory + "/trace.jsonl: " + std::strerror(errno);
          return nullptr;
        }
      }

      if (self->options_.tap_nodes)
      {
        const std::string blocks_dir = directory + "/blocks";
        if (::mkdir(blocks_dir.c_str(), 0755) != 0 && errno != EEXIST)
        {
          error = "cannot create " + blocks_dir + ": " + std::strerror(errno);
          return nullptr;
        }
        self->blocks_dir_created_ = true;
      }
    }
  }

  if (self->options_.switch_window_ram)
  {
    const double pre_s = std::max(0.0, self->options_.switch_window_pre_s);
    const double post_s = std::max(0.0, self->options_.switch_window_post_s);
    self->switch_pre_slots_ =
      std::max<std::size_t>(1, static_cast<std::size_t>(pre_s * format.sample_rate / format.period_size + 0.5));
    self->switch_post_slots_ =
      static_cast<std::size_t>(post_s * format.sample_rate / format.period_size + 0.5);
    self->switch_pre_ring_.resize(self->switch_pre_slots_);
    for (std::vector<unsigned char>& entry : self->switch_pre_ring_)
      entry.reserve(self->slot_bytes_);
    self->switch_pre_periods_.assign(self->switch_pre_slots_, 0);
  }

  // Last: the slab is the big allocation, and it is touched here so the render thread's first
  // copies do not take the page faults.
  self->slab_.assign(self->slot_bytes_ * self->slot_count_, 0);
  self->wire_buf_.reserve(self->slot_bytes_);
  self->trace_line_buf_.reserve(512);
  self->writer_ = std::thread([raw = self.get()] { raw->writer_loop(); });
  return self;
}

Recorder::~Recorder()
{
  stop();
}

bool Recorder::push(const void* capture, std::size_t capture_bytes, const void* playback, std::size_t playback_bytes,
                    const RecorderEvents& events) noexcept
{
  return push_extended(capture, capture_bytes, playback, playback_bytes, events, RecorderPeriodMeta{}, nullptr);
}

bool Recorder::push_extended(const void* capture, std::size_t capture_bytes, const void* playback,
                             std::size_t playback_bytes, const RecorderEvents& events, const RecorderPeriodMeta& meta,
                             const RecorderTapData* taps) noexcept
{
  if (complete_.load(std::memory_order_relaxed))
    return false;
  if (capture_bytes != capture_bytes_ || playback_bytes != playback_bytes_)
  {
    // The device came back with another shape. The files' headers describe the old one, so the
    // recording ends here rather than carrying on into audio they would misdescribe.
    complete_.store(true, std::memory_order_release);
    return false;
  }

  const uint64_t sequence = offered_++;
  if (offered_ >= max_periods_)
    complete_.store(true, std::memory_order_release);

  const uint64_t head = head_.load(std::memory_order_relaxed);
  const uint64_t tail = tail_.load(std::memory_order_acquire);
  if (head - tail >= slot_count_)
  {
    overflows_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  unsigned char* slot = slab_.data() + (head % slot_count_) * slot_bytes_;
  RecorderSlotHeader header;
  header.sequence = sequence;
  header.events = events;
  header.period_meta = meta;

  const std::size_t cap_off = sizeof(RecorderSlotHeader);
  const std::size_t play_off = cap_off + align8(capture_bytes_);
  std::memcpy(slot + cap_off, capture, capture_bytes_);
  std::memcpy(slot + play_off, playback, playback_bytes_);

  if (taps != nullptr && bus_bytes_ > 0 && (meta.flags & kPeriodFlagSwitchFading) != 0 &&
      taps->outgoing_bus != nullptr && taps->incoming_bus != nullptr)
  {
    const std::size_t bus_off = play_off + align8(playback_bytes_);
    std::memcpy(slot + bus_off, taps->outgoing_bus, bus_bytes_);
    std::memcpy(slot + bus_off + align8(bus_bytes_), taps->incoming_bus, bus_bytes_);
    header.bus_floats = static_cast<uint32_t>(bus_bytes_ / sizeof(float));
  }

  if (options_.tap_nodes && taps != nullptr)
  {
    uint32_t copied_entries = 0;
    std::size_t max_sample_end = 0;
    const uint32_t cap_entries = std::min(taps->entry_count, options_.max_tap_nodes);
    if (taps->entries != nullptr && taps->samples != nullptr && cap_entries > 0)
    {
      for (uint32_t i = 0; i < cap_entries; ++i)
      {
        const graph::NodeTap& e = taps->entries[i];
        const std::size_t end = static_cast<std::size_t>(e.samples_offset) + e.frames;
        if (end > taps->sample_count || end > max_tap_samples_)
          break;
        max_sample_end = std::max(max_sample_end, end);
        ++copied_entries;
      }
    }
    header.tap_count = copied_entries;
    header.tap_sample_count = static_cast<uint32_t>(max_sample_end);
    if (copied_entries > 0)
    {
      std::memcpy(slot + tap_entries_offset_, taps->entries, static_cast<std::size_t>(copied_entries) * sizeof(graph::NodeTap));
      if (max_sample_end > 0)
        std::memcpy(slot + tap_samples_offset_, taps->samples, max_sample_end * sizeof(float));
    }
  }

  std::memcpy(slot, &header, sizeof(header));
  head_.store(head + 1, std::memory_order_release);

  periods_.fetch_add(1, std::memory_order_relaxed);
  dropped_.fetch_add(events.dropped, std::memory_order_relaxed);
  inserted_.fetch_add(events.inserted, std::memory_order_relaxed);
  xruns_.fetch_add(events.xruns, std::memory_order_relaxed);
  return true;
}

bool Recorder::push_trace_render(const TraceEvent& ev) noexcept
{
  if (!options_.trace || complete_.load(std::memory_order_relaxed))
    return false;
  return render_trace_.push(ev);
}

bool Recorder::push_trace_warm(const TraceEvent& ev) noexcept
{
  if (!options_.trace || complete_.load(std::memory_order_relaxed))
    return false;
  return warm_trace_.push(ev);
}

bool Recorder::push_trace_control(const TraceEvent& ev) noexcept
{
  if (!options_.trace || complete_.load(std::memory_order_relaxed))
    return false;
  std::lock_guard<std::mutex> lock(control_trace_mutex_);
  return control_trace_.push(ev);
}

bool Recorder::send_packet(StreamPacketType type, const void* data, std::size_t len)
{
  if (stream_fd_ < 0)
    return false;
  StreamPacketHeader pkt;
  pkt.type = static_cast<uint32_t>(type);
  pkt.payload_len = static_cast<uint32_t>(len);
  std::string err;
  if (!send_all(stream_fd_, &pkt, sizeof(pkt), err) || (len > 0 && !send_all(stream_fd_, data, len, err)))
  {
    write_error_ = err;
    return false;
  }
  stream_bytes_.fetch_add(sizeof(pkt) + len, std::memory_order_relaxed);
  return true;
}

bool Recorder::emit_trace_event(const TraceEvent& ev)
{
  format_trace_json(ev, trace_line_buf_);
  if (stream_fd_ >= 0)
  {
    if (!send_packet(StreamPacketType::TraceEvent, trace_line_buf_.data(), trace_line_buf_.size()))
      return false;
  }
  if (trace_file_ != nullptr)
  {
    trace_line_buf_.push_back('\n');
    if (!write_all(trace_file_, trace_line_buf_.data(), trace_line_buf_.size()))
    {
      write_error_ = directory_ + "/trace.jsonl: " + std::strerror(errno);
      return false;
    }
  }
  trace_events_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

void Recorder::drain_traces()
{
  TraceEvent ev;
  auto drain_one = [this, &ev](rt::SpscRing<TraceEvent>& ring) {
    while (ring.pop(ev))
    {
      if (!failed_.load(std::memory_order_relaxed) && !emit_trace_event(ev))
      {
        failed_.store(true, std::memory_order_release);
        complete_.store(true, std::memory_order_release);
      }
    }
  };
  drain_one(render_trace_);
  drain_one(warm_trace_);
  drain_one(control_trace_);
}

void Recorder::record_switch_window(const RecorderSlotHeader& header, const unsigned char* wire_payload,
                                    std::size_t wire_len, uint64_t period_index)
{
  const bool fading = (header.period_meta.flags & kPeriodFlagSwitchFading) != 0;

  if (fading && !switch_capturing_ && completed_windows_.size() < kMaxRamSwitchWindows)
  {
    switch_capturing_ = true;
    switch_post_remaining_ = switch_post_slots_;
    active_window_.periods.clear();
    active_window_.payloads.clear();

    const std::size_t count = switch_pre_filled_;
    const std::size_t start =
      count < switch_pre_slots_ ? 0 : switch_pre_head_;
    active_window_.periods.reserve(count + switch_post_slots_ + 32);
    active_window_.payloads.reserve(count + switch_post_slots_ + 32);
    for (std::size_t i = 0; i < count; ++i)
    {
      const std::size_t idx = (start + i) % switch_pre_slots_;
      active_window_.periods.push_back(switch_pre_periods_[idx]);
      active_window_.payloads.push_back(switch_pre_ring_[idx]);
    }
  }

  if (switch_capturing_)
  {
    active_window_.periods.push_back(period_index);
    active_window_.payloads.emplace_back(wire_payload, wire_payload + wire_len);
    if (!fading)
    {
      if (switch_post_remaining_ > 0)
        --switch_post_remaining_;
      if (switch_post_remaining_ == 0)
      {
        completed_windows_.push_back(std::move(active_window_));
        active_window_ = SwitchWindow{};
        switch_capturing_ = false;
        switches_captured_.store(completed_windows_.size(), std::memory_order_relaxed);
      }
    }
  }

  // Always keep rolling pre-history updated for the next switch.
  if (switch_pre_slots_ > 0)
  {
    switch_pre_ring_[switch_pre_head_].assign(wire_payload, wire_payload + wire_len);
    switch_pre_periods_[switch_pre_head_] = period_index;
    switch_pre_head_ = (switch_pre_head_ + 1) % switch_pre_slots_;
    if (switch_pre_filled_ < switch_pre_slots_)
      ++switch_pre_filled_;
  }
}

void Recorder::flush_switch_windows()
{
  if (switch_capturing_ && !active_window_.payloads.empty() && completed_windows_.size() < kMaxRamSwitchWindows)
  {
    completed_windows_.push_back(std::move(active_window_));
    active_window_ = SwitchWindow{};
    switch_capturing_ = false;
    switches_captured_.store(completed_windows_.size(), std::memory_order_relaxed);
  }
  if (directory_.empty() || completed_windows_.empty())
  {
    completed_windows_.clear();
    return;
  }

  std::vector<float> interleaved;
  std::vector<float> zeros;
  for (std::size_t w = 0; w < completed_windows_.size(); ++w)
  {
    const SwitchWindow& win = completed_windows_[w];
    char dir_buf[32];
    std::snprintf(dir_buf, sizeof(dir_buf), "/switch_%03zu", w + 1);
    const std::string win_dir = directory_ + dir_buf;
    if (::mkdir(win_dir.c_str(), 0755) != 0 && errno != EEXIST)
    {
      if (write_error_.empty())
        write_error_ = "cannot create " + win_dir + ": " + std::strerror(errno);
      continue;
    }

    const std::string blocks_dir = win_dir + "/blocks";
    if (options_.tap_nodes)
      ::mkdir(blocks_dir.c_str(), 0755);

    std::string err;
    std::FILE* cap_f = open_wav(win_dir + "/capture.wav", format_.format, format_.sample_rate, format_.capture_channels, err);
    std::FILE* play_f =
      open_wav(win_dir + "/playback.wav", format_.format, format_.sample_rate, format_.playback_channels, err);
    std::FILE* out_f =
      open_wav(win_dir + "/outgoing.wav", PcmFormat::F32_LE, format_.sample_rate, format_.playback_channels, err);
    std::FILE* in_f =
      open_wav(win_dir + "/incoming.wav", PcmFormat::F32_LE, format_.sample_rate, format_.playback_channels, err);
    std::FILE* per_f = open_periods_tsv(win_dir + "/periods.tsv", err);

    uint64_t cap_bytes_written = 0;
    uint64_t play_bytes_written = 0;
    uint64_t bus_bytes_written = 0;
    std::vector<NodeWav> win_nodes;

    for (std::size_t i = 0; i < win.payloads.size(); ++i)
    {
      const std::vector<unsigned char>& pkt = win.payloads[i];
      if (pkt.size() < sizeof(RecorderSlotHeader) + capture_bytes_ + playback_bytes_)
        continue;
      RecorderSlotHeader h;
      std::memcpy(&h, pkt.data(), sizeof(h));
      std::size_t off = sizeof(RecorderSlotHeader);
      const unsigned char* cap_ptr = pkt.data() + off;
      off += capture_bytes_;
      const unsigned char* play_ptr = pkt.data() + off;
      off += playback_bytes_;

      const float* out_bus = nullptr;
      const float* in_bus = nullptr;
      if (h.bus_floats > 0 && off + 2 * static_cast<std::size_t>(h.bus_floats) * sizeof(float) <= pkt.size())
      {
        out_bus = reinterpret_cast<const float*>(pkt.data() + off);
        off += static_cast<std::size_t>(h.bus_floats) * sizeof(float);
        in_bus = reinterpret_cast<const float*>(pkt.data() + off);
        off += static_cast<std::size_t>(h.bus_floats) * sizeof(float);
      }

      if (cap_f != nullptr && write_all(cap_f, cap_ptr, capture_bytes_))
        cap_bytes_written += capture_bytes_;
      if (play_f != nullptr && write_all(play_f, play_ptr, playback_bytes_))
        play_bytes_written += playback_bytes_;

      interleave_planar(out_bus, format_.playback_channels, format_.period_size, interleaved);
      const std::size_t bus_interleaved_bytes = interleaved.size() * sizeof(float);
      if (out_f != nullptr)
        write_all(out_f, interleaved.data(), bus_interleaved_bytes);

      interleave_planar(in_bus, format_.playback_channels, format_.period_size, interleaved);
      if (in_f != nullptr)
        write_all(in_f, interleaved.data(), bus_interleaved_bytes);
      bus_bytes_written += bus_interleaved_bytes;

      if (per_f != nullptr)
        write_period_row(per_f, win.periods[i], h);

      if (options_.tap_nodes && h.tap_count > 0)
      {
        const std::size_t entries_bytes = static_cast<std::size_t>(h.tap_count) * sizeof(graph::NodeTap);
        const std::size_t samples_bytes = static_cast<std::size_t>(h.tap_sample_count) * sizeof(float);
        if (off + entries_bytes + samples_bytes <= pkt.size())
        {
          const auto* entries = reinterpret_cast<const graph::NodeTap*>(pkt.data() + off);
          const auto* samples = reinterpret_cast<const float*>(pkt.data() + off + entries_bytes);
          for (uint32_t t = 0; t < h.tap_count; ++t)
          {
            const graph::NodeTap& e = entries[t];
            if (static_cast<std::size_t>(e.samples_offset) + e.frames <= h.tap_sample_count)
            {
              append_node_tap_wav(win_nodes, blocks_dir, format_.sample_rate, format_.period_size, i, e.chain_index,
                                  e.node_index, samples + e.samples_offset, e.frames, zeros, err);
            }
          }
        }
      }
    }

    close_wav(cap_f, format_.format, format_.sample_rate, format_.capture_channels, cap_bytes_written);
    close_wav(play_f, format_.format, format_.sample_rate, format_.playback_channels, play_bytes_written);
    close_wav(out_f, PcmFormat::F32_LE, format_.sample_rate, format_.playback_channels, bus_bytes_written);
    close_wav(in_f, PcmFormat::F32_LE, format_.sample_rate, format_.playback_channels, bus_bytes_written);
    for (NodeWav& nw : win_nodes)
      close_wav(nw.file, PcmFormat::F32_LE, format_.sample_rate, 1, nw.data_bytes);
    if (per_f != nullptr)
      std::fclose(per_f);
  }
  completed_windows_.clear();
}

bool Recorder::write_slot(const unsigned char* slot)
{
  RecorderSlotHeader header;
  std::memcpy(&header, slot, sizeof(header));

  const std::size_t cap_off = sizeof(RecorderSlotHeader);
  const std::size_t play_off = cap_off + align8(capture_bytes_);
  const unsigned char* cap_ptr = slot + cap_off;
  const unsigned char* play_ptr = slot + play_off;

  const unsigned char* out_bus_ptr = nullptr;
  const unsigned char* in_bus_ptr = nullptr;
  const graph::NodeTap* tap_entries = nullptr;
  const float* tap_samples = nullptr;

  if (bus_bytes_ > 0 && header.bus_floats > 0)
  {
    const std::size_t bus_off = play_off + align8(playback_bytes_);
    out_bus_ptr = slot + bus_off;
    in_bus_ptr = slot + bus_off + align8(bus_bytes_);
  }
  if (options_.tap_nodes && header.tap_count > 0)
  {
    tap_entries = reinterpret_cast<const graph::NodeTap*>(slot + tap_entries_offset_);
    tap_samples = reinterpret_cast<const float*>(slot + tap_samples_offset_);
  }

  const bool need_wire = (stream_fd_ >= 0) || options_.switch_window_ram;
  if (need_wire)
  {
    wire_buf_.clear();
    const auto append_bytes = [this](const void* p, std::size_t n) {
      const auto* b = static_cast<const unsigned char*>(p);
      wire_buf_.insert(wire_buf_.end(), b, b + n);
    };
    append_bytes(&header, sizeof(header));
    append_bytes(cap_ptr, capture_bytes_);
    append_bytes(play_ptr, playback_bytes_);
    if (header.bus_floats > 0 && out_bus_ptr != nullptr && in_bus_ptr != nullptr)
    {
      const std::size_t b = static_cast<std::size_t>(header.bus_floats) * sizeof(float);
      append_bytes(out_bus_ptr, b);
      append_bytes(in_bus_ptr, b);
    }
    if (header.tap_count > 0 && tap_entries != nullptr)
    {
      append_bytes(tap_entries, static_cast<std::size_t>(header.tap_count) * sizeof(graph::NodeTap));
      if (header.tap_sample_count > 0 && tap_samples != nullptr)
        append_bytes(tap_samples, static_cast<std::size_t>(header.tap_sample_count) * sizeof(float));
    }
  }

  const uint64_t period = capture_data_bytes_ / capture_bytes_;

  if (options_.switch_window_ram)
    record_switch_window(header, wire_buf_.data(), wire_buf_.size(), period);

  if (stream_fd_ >= 0)
  {
    if (!send_packet(StreamPacketType::Period, wire_buf_.data(), wire_buf_.size()))
      return false;
    capture_data_bytes_ += capture_bytes_;
    playback_data_bytes_ += playback_bytes_;
    next_sequence_ = header.sequence + 1;
    return true;
  }

  const auto event = [this](uint64_t ev_period, const char* name, uint64_t count) {
    std::fprintf(events_file_, "%llu\t%llu\t%s\t%llu\n", static_cast<unsigned long long>(ev_period),
                 static_cast<unsigned long long>(ev_period * format_.period_size), name,
                 static_cast<unsigned long long>(count));
  };

  // A gap is periods the ring refused: they are missing from both files, so everything after it is
  // earlier in the files than in the device's timeline, by exactly this much.
  if (header.sequence != next_sequence_)
    event(next_sequence_, "gap", header.sequence - next_sequence_);
  next_sequence_ = header.sequence + 1;

  // Periods are numbered as the files have them, so `frame` is a position in capture.wav.
  if (header.events.dropped != 0)
    event(period, "dropped", header.events.dropped);
  if (header.events.inserted != 0)
    event(period, "inserted", header.events.inserted);
  if (header.events.xruns != 0)
    event(period, "xrun", header.events.xruns);
  if (header.events.bursts != 0)
    event(period, "burst", header.events.bursts);

  if (!write_all(capture_file_, cap_ptr, capture_bytes_) || !write_all(playback_file_, play_ptr, playback_bytes_))
  {
    write_error_ = directory_ + ": " + std::strerror(errno);
    return false;
  }

  if (periods_file_ != nullptr)
    write_period_row(periods_file_, period, header);

  if (options_.tap_nodes && blocks_dir_created_ && header.tap_count > 0 && tap_entries != nullptr &&
      tap_samples != nullptr)
  {
    std::vector<float> zeros;
    const std::string blocks_dir = directory_ + "/blocks";
    std::string err;
    for (uint32_t i = 0; i < header.tap_count; ++i)
    {
      const graph::NodeTap& e = tap_entries[i];
      if (!append_node_tap_wav(node_wavs_, blocks_dir, format_.sample_rate, format_.period_size, period, e.chain_index,
                               e.node_index, tap_samples + e.samples_offset, e.frames, zeros, err))
      {
        write_error_ = directory_ + "/blocks: " + err;
        return false;
      }
    }
  }

  capture_data_bytes_ += capture_bytes_;
  playback_data_bytes_ += playback_bytes_;
  return true;
}

void Recorder::writer_loop()
{
#if defined(__linux__)
  if (options_.writer_cpu >= 0 && options_.writer_cpu < CPU_SETSIZE)
  {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(options_.writer_cpu, &set);
    ::pthread_setaffinity_np(::pthread_self(), sizeof(set), &set);
  }
#endif

  for (;;)
  {
    drain_traces();

    const uint64_t tail = tail_.load(std::memory_order_relaxed);
    const uint64_t head = head_.load(std::memory_order_acquire);
    if (tail == head)
    {
      if (stopping_.load(std::memory_order_acquire))
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(kWriterIdleMs));
      continue;
    }
    const unsigned char* slot = slab_.data() + (tail % slot_count_) * slot_bytes_;
    // A failed writer keeps draining, so the render thread never sees a ring that will not empty.
    if (!failed_.load(std::memory_order_relaxed) && !write_slot(slot))
    {
      failed_.store(true, std::memory_order_release);
      complete_.store(true, std::memory_order_release);
    }
    tail_.store(tail + 1, std::memory_order_release);
  }

  drain_traces();
  if (stream_fd_ >= 0 && !failed_.load(std::memory_order_relaxed))
  {
    char end_json[256];
    std::snprintf(end_json, sizeof(end_json),
                  "{\"periods\":%llu,\"overflows\":%llu,\"dropped\":%llu,\"inserted\":%llu,\"xruns\":%llu,"
                  "\"trace_events\":%llu,\"switches_captured\":%llu}",
                  static_cast<unsigned long long>(periods_.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(overflows_.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(dropped_.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(inserted_.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(xruns_.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(trace_events_.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(switches_captured_.load(std::memory_order_relaxed)));
    send_packet(StreamPacketType::EndJson, end_json, std::strlen(end_json));
  }
  finish_files();
}

void Recorder::finish_files()
{
  if (options_.switch_window_ram)
    flush_switch_windows();

  if (stream_fd_ >= 0)
  {
    ::close(stream_fd_);
    stream_fd_ = -1;
  }

  close_wav(capture_file_, format_.format, format_.sample_rate, format_.capture_channels, capture_data_bytes_);
  close_wav(playback_file_, format_.format, format_.sample_rate, format_.playback_channels, playback_data_bytes_);
  capture_file_ = nullptr;
  playback_file_ = nullptr;

  for (NodeWav& nw : node_wavs_)
    close_wav(nw.file, PcmFormat::F32_LE, format_.sample_rate, 1, nw.data_bytes);
  node_wavs_.clear();

  if (events_file_ != nullptr)
    std::fclose(events_file_);
  events_file_ = nullptr;
  if (periods_file_ != nullptr)
    std::fclose(periods_file_);
  periods_file_ = nullptr;
  if (trace_file_ != nullptr)
    std::fclose(trace_file_);
  trace_file_ = nullptr;
}

void Recorder::stop()
{
  if (stopped_)
    return;
  stopped_ = true;
  complete_.store(true, std::memory_order_release);
  stopping_.store(true, std::memory_order_release);
  if (writer_.joinable())
    writer_.join();
  else
    finish_files();
}

std::string Recorder::write_error() const
{
  return failed_.load(std::memory_order_acquire) ? write_error_ : std::string();
}

} // namespace daemon
} // namespace namchain
