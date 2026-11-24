// Tests for the daemon's diagnostic recorder: what it writes is what it was given, period for period,
// and the events land at the right positions.
#include <doctest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "namchain/daemon/recorder.h"
#include "namchain/graph/graph.h"
#include "namchain/graph/plan.h"
#include "namchain/rt/arena.h"
#include "namchain/rt_check.h"
#include "namchain/wav.h"

using namchain::PcmFormat;
using namchain::daemon::Recorder;
using namchain::daemon::RecorderEvents;
using namchain::daemon::RecorderFormat;
using namchain::daemon::RecorderOptions;
using namchain::daemon::RecorderPeriodMeta;
using namchain::daemon::RecorderSlotHeader;
using namchain::daemon::RecorderTapData;
using namchain::daemon::StreamPacketHeader;
using namchain::daemon::StreamPacketType;

namespace
{

std::string fresh_dir(const char* name)
{
  const std::string path = std::string("/tmp/namchain-test-recorder-") + name + "-" + std::to_string(::getpid());
  std::filesystem::remove_all(path);
  return path;
}

RecorderFormat small_format()
{
  RecorderFormat format;
  format.sample_rate = 48000;
  format.period_size = 16;
  format.capture_channels = 3;
  format.playback_channels = 2;
  format.format = PcmFormat::S32_LE;
  return format;
}

/// A period whose every sample says where it is: period, frame and channel.
std::vector<int32_t> period_of(unsigned period, unsigned frames, unsigned channels, int32_t salt)
{
  std::vector<int32_t> out(static_cast<std::size_t>(frames) * channels);
  for (unsigned f = 0; f < frames; ++f)
    for (unsigned c = 0; c < channels; ++c)
      out[static_cast<std::size_t>(f) * channels + c] =
        static_cast<int32_t>((period * frames + f) * 256 + c * 16 + salt) << 8;
  return out;
}

std::string read_text(const std::string& path)
{
  std::ifstream in(path);
  std::stringstream text;
  text << in.rdbuf();
  return text.str();
}

} // namespace

TEST_CASE("recorder: both files hold exactly the periods pushed, with events at their positions")
{
  const std::string dir = fresh_dir("roundtrip");
  const RecorderFormat format = small_format();
  std::string error;
  std::unique_ptr<Recorder> recorder = Recorder::start(dir, format, 10.0, "{\"test\": true}", error);
  REQUIRE_MESSAGE(recorder != nullptr, error);

  constexpr unsigned kPeriods = 50;
  for (unsigned p = 0; p < kPeriods; ++p)
  {
    const std::vector<int32_t> capture = period_of(p, format.period_size, format.capture_channels, 1);
    const std::vector<int32_t> playback = period_of(p, format.period_size, format.playback_channels, 2);
    RecorderEvents events;
    if (p == 7)
      events.dropped = 1;
    if (p == 20)
      events.inserted = 2;
    CHECK(recorder->push(capture.data(), capture.size() * 4, playback.data(), playback.size() * 4, events));
  }
  recorder->stop();
  CHECK(recorder->periods() == kPeriods);
  CHECK(recorder->dropped() == 1);
  CHECK(recorder->inserted() == 2);
  CHECK(recorder->overflows() == 0);
  CHECK(recorder->write_error().empty());

  std::vector<float> samples;
  unsigned channels = 0;
  double rate = 0;
  REQUIRE_MESSAGE(namchain::load_wav(dir + "/capture.wav", samples, channels, rate, error), error);
  CHECK(channels == format.capture_channels);
  CHECK(rate == 48000.0);
  REQUIRE(samples.size() == static_cast<std::size_t>(kPeriods) * format.period_size * format.capture_channels);

  // The raw bytes, not just the decode: a recording is for comparing bit for bit.
  std::ifstream raw(dir + "/playback.wav", std::ios::binary);
  std::vector<char> bytes((std::istreambuf_iterator<char>(raw)), std::istreambuf_iterator<char>());
  REQUIRE(bytes.size() == 44 + static_cast<std::size_t>(kPeriods) * format.period_size * format.playback_channels * 4);
  const std::vector<int32_t> expected = period_of(33, format.period_size, format.playback_channels, 2);
  const std::size_t offset = 44 + static_cast<std::size_t>(33) * format.period_size * format.playback_channels * 4;
  CHECK(std::memcmp(bytes.data() + offset, expected.data(), expected.size() * 4) == 0);

  const std::string events = read_text(dir + "/events.tsv");
  CHECK(events.find("7\t112\tdropped\t1\n") != std::string::npos);
  CHECK(events.find("20\t320\tinserted\t2\n") != std::string::npos);
  CHECK(read_text(dir + "/meta.json") == "{\"test\": true}\n");
  std::filesystem::remove_all(dir);
}

TEST_CASE("recorder: ends itself at its length, and on a change of shape")
{
  const RecorderFormat format = small_format();
  const std::vector<int32_t> capture = period_of(0, format.period_size, format.capture_channels, 1);
  const std::vector<int32_t> playback = period_of(0, format.period_size, format.playback_channels, 2);
  std::string error;

  const std::string dir = fresh_dir("length");
  // Ten periods' worth of seconds.
  std::unique_ptr<Recorder> recorder =
    Recorder::start(dir, format, 10.0 * format.period_size / format.sample_rate, "{}", error);
  REQUIRE_MESSAGE(recorder != nullptr, error);
  unsigned accepted = 0;
  for (unsigned p = 0; p < 25; ++p)
    accepted += recorder->push(capture.data(), capture.size() * 4, playback.data(), playback.size() * 4, {}) ? 1 : 0;
  CHECK(accepted == 10);
  CHECK(recorder->complete());
  recorder->stop();
  std::filesystem::remove_all(dir);

  const std::string other = fresh_dir("shape");
  recorder = Recorder::start(other, format, 10.0, "{}", error);
  REQUIRE_MESSAGE(recorder != nullptr, error);
  CHECK(recorder->push(capture.data(), capture.size() * 4, playback.data(), playback.size() * 4, {}));
  CHECK_FALSE(recorder->push(capture.data(), capture.size() * 4 - 4, playback.data(), playback.size() * 4, {}));
  CHECK(recorder->complete());
  recorder->stop();
  std::filesystem::remove_all(other);
}

TEST_CASE("recorder: refuses a directory that already exists, and a stream that is not running")
{
  const std::string dir = fresh_dir("exists");
  std::filesystem::create_directories(dir);
  std::string error;
  CHECK(Recorder::start(dir, small_format(), 1.0, "{}", error) == nullptr);
  CHECK(error.find("already exists") != std::string::npos);
  std::filesystem::remove_all(dir);

  RecorderFormat idle;
  CHECK(Recorder::start(fresh_dir("idle"), idle, 1.0, "{}", error) == nullptr);
}

TEST_CASE("RenderPlan TapSink captures every node output without RT allocations")
{
  namchain::graph::Graph graph;
  graph.nodes = {
    namchain::graph::NodeSpec{"in", "nc.input"},
    namchain::graph::NodeSpec{"g", "nc.gain", {{"gain", 0.5}}},
    namchain::graph::NodeSpec{"out", "nc.output"},
  };
  graph.connections = {{"in", 0, "g", 0}, {"g", 0, "out", 0}};

  namchain::rt::Arena arena(64 * 1024);
  std::string error;
  auto plan = namchain::graph::RenderPlan::compile(graph, 32, arena, error);
  REQUIRE_MESSAGE(plan != nullptr, error);
  plan->prewarm();

  std::vector<float> tap_samples(32 * 8, 0.0f);
  std::vector<namchain::graph::NodeTap> tap_entries(8);
  namchain::graph::TapSink sink;
  sink.sample_base = tap_samples.data();
  sink.sample_capacity = tap_samples.size();
  sink.entries = tap_entries.data();
  sink.entry_capacity = static_cast<uint32_t>(tap_entries.size());
  sink.chain_index = 1;
  sink.now_ns = &namchain::daemon::monotonic_raw_ns;

  std::array<float, 32> input{};
  std::array<float, 32> output{};
  for (std::size_t i = 0; i < input.size(); ++i)
    input[i] = 0.25f * static_cast<float>(i + 1) / 32.0f;

  namchain::rt_reset_counters();
  {
    namchain::RtScope scope;
    sink.reset();
    plan->execute(input.data(), output.data(), 32, &sink);
  }
  if (namchain::rt_check_available())
  {
    CHECK(namchain::rt_allocation_count() == 0);
    CHECK(namchain::rt_deallocation_count() == 0);
  }

  REQUIRE(sink.entry_count == 2); // nc.output has 0 outputs; nc.input and nc.gain emit buffers
  CHECK(sink.entries[0].chain_index == 1);
  CHECK(sink.entries[0].frames == 32);
  CHECK(sink.entries[0].end_ns >= sink.entries[0].start_ns);
  CHECK(sink.entries[1].end_ns >= sink.entries[1].start_ns);

  const float* in_tap = tap_samples.data() + sink.entries[0].samples_offset;
  const float* gain_tap = tap_samples.data() + sink.entries[1].samples_offset;
  for (std::size_t i = 0; i < 32; ++i)
  {
    CHECK(in_tap[i] == doctest::Approx(input[i]));
    CHECK(gain_tap[i] == doctest::Approx(input[i] * 0.5f));
    CHECK(output[i] == doctest::Approx(input[i] * 0.5f));
  }
}

TEST_CASE("recorder: tap_nodes and trace write per-node WAVs, periods.tsv, and trace.jsonl")
{
  const std::string dir = fresh_dir("taps-trace");
  const RecorderFormat format = small_format();
  RecorderOptions opts;
  opts.tap_nodes = true;
  opts.trace = true;
  std::string error;
  std::unique_ptr<Recorder> recorder = Recorder::start(dir, format, 10.0, "{\"taps\":true}", opts, error);
  REQUIRE_MESSAGE(recorder != nullptr, error);

  CHECK(recorder->push_trace_control(
    namchain::daemon::make_trace_event("slate_mark", "control", 1000, 0, "slate_head", -1, 0, 999)));
  CHECK(recorder->push_trace_render(
    namchain::daemon::make_trace_event("warm_claimed", "render", 2000, 3, nullptr, 1, 8)));
  CHECK(recorder->push_trace_warm(
    namchain::daemon::make_trace_event("warm_released", "warm", 1500, 2, nullptr, 1)));

  std::vector<float> tap_samples(format.period_size * 2);
  for (unsigned i = 0; i < format.period_size; ++i)
  {
    tap_samples[i] = 0.25f;
    tap_samples[format.period_size + i] = -0.5f;
  }
  std::array<namchain::graph::NodeTap, 2> entries{{
    {0, 0, format.period_size, 0, 100, 200},
    {0, 1, format.period_size, format.period_size, 200, 350},
  }};
  RecorderTapData taps;
  taps.entries = entries.data();
  taps.entry_count = 2;
  taps.samples = tap_samples.data();
  taps.sample_count = tap_samples.size();

  const std::vector<int32_t> capture = period_of(0, format.period_size, format.capture_channels, 1);
  const std::vector<int32_t> playback = period_of(0, format.period_size, format.playback_channels, 2);
  for (unsigned p = 0; p < 5; ++p)
  {
    RecorderPeriodMeta meta;
    meta.t_capture_read_ns = 1000 + p;
    meta.t_render_start_ns = 1010 + p;
    meta.t_render_end_ns = 1050 + p;
    meta.t_playback_write_ns = 1060 + p;
    meta.active_doc = 0;
    meta.generation = 42;
    meta.output_queue_frames = 32;
    CHECK(recorder->push_extended(capture.data(), capture.size() * 4, playback.data(), playback.size() * 4, {}, meta,
                                  &taps));
  }
  recorder->stop();
  CHECK(recorder->trace_events() == 3);
  CHECK(recorder->trace_overflows() == 0);

  std::vector<float> n0, n1;
  double rate0 = 0.0, rate1 = 0.0;
  REQUIRE_MESSAGE(namchain::load_wav_mono(dir + "/blocks/c0_n0.wav", n0, rate0, error), error);
  REQUIRE_MESSAGE(namchain::load_wav_mono(dir + "/blocks/c0_n1.wav", n1, rate1, error), error);
  REQUIRE(n0.size() == 5 * format.period_size);
  REQUIRE(n1.size() == 5 * format.period_size);
  CHECK(n0[0] == doctest::Approx(0.25f));
  CHECK(n1[0] == doctest::Approx(-0.5f));

  const std::string periods_tsv = read_text(dir + "/periods.tsv");
  CHECK(periods_tsv.find("t_capture_read_ns") != std::string::npos);
  CHECK(periods_tsv.find("1004\t1014\t1054\t1064") != std::string::npos);

  const std::string trace = read_text(dir + "/trace.jsonl");
  CHECK(trace.find("\"kind\":\"slate_mark\"") != std::string::npos);
  CHECK(trace.find("\"label\":\"slate_head\"") != std::string::npos);
  CHECK(trace.find("\"kind\":\"warm_claimed\"") != std::string::npos);
  CHECK(trace.find("\"kind\":\"warm_released\"") != std::string::npos);
  std::filesystem::remove_all(dir);
}

TEST_CASE("recorder: TCP streaming emits MetaJson, Period, TraceEvent, and EndJson packets")
{
  const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
  REQUIRE(listen_fd >= 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  REQUIRE(::bind(listen_fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
  REQUIRE(::listen(listen_fd, 1) == 0);
  socklen_t len = sizeof(addr);
  REQUIRE(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
  const uint16_t port = ntohs(addr.sin_port);

  struct ReceivedPacket
  {
    uint32_t type = 0;
    std::vector<unsigned char> payload;
  };
  std::vector<ReceivedPacket> packets;
  std::thread server([listen_fd, &packets]() {
    const int client_fd = ::accept(listen_fd, nullptr, nullptr);
    if (client_fd < 0)
      return;
    auto read_exact = [client_fd](void* dst, std::size_t n) {
      auto* p = static_cast<unsigned char*>(dst);
      std::size_t got = 0;
      while (got < n)
      {
        const ssize_t r = ::recv(client_fd, p + got, n - got, 0);
        if (r <= 0)
          return false;
        got += static_cast<std::size_t>(r);
      }
      return true;
    };
    for (;;)
    {
      StreamPacketHeader hdr;
      if (!read_exact(&hdr, sizeof(hdr)))
        break;
      std::vector<unsigned char> payload(hdr.payload_len);
      if (hdr.payload_len > 0 && !read_exact(payload.data(), hdr.payload_len))
        break;
      packets.push_back(ReceivedPacket{hdr.type, std::move(payload)});
      if (hdr.type == static_cast<uint32_t>(StreamPacketType::EndJson))
        break;
    }
    ::close(client_fd);
    ::close(listen_fd);
  });

  const RecorderFormat format = small_format();
  RecorderOptions opts;
  opts.tap_nodes = true;
  opts.trace = true;
  opts.stream_host = "127.0.0.1";
  opts.stream_port = port;

  std::string error;
  std::unique_ptr<Recorder> recorder = Recorder::start("", format, 10.0, "{\"stream\":true}", opts, error);
  REQUIRE_MESSAGE(recorder != nullptr, error);

  CHECK(recorder->push_trace_control(
    namchain::daemon::make_trace_event("slate_mark", "control", 777, 0, "head")));

  std::vector<float> tap_samples(format.period_size, 0.75f);
  namchain::graph::NodeTap entry{0, 0, format.period_size, 0, 10, 20};
  RecorderTapData taps;
  taps.entries = &entry;
  taps.entry_count = 1;
  taps.samples = tap_samples.data();
  taps.sample_count = tap_samples.size();

  const std::vector<int32_t> capture = period_of(2, format.period_size, format.capture_channels, 3);
  const std::vector<int32_t> playback = period_of(2, format.period_size, format.playback_channels, 4);
  for (int i = 0; i < 4; ++i)
    CHECK(recorder->push_extended(capture.data(), capture.size() * 4, playback.data(), playback.size() * 4, {}, {},
                                  &taps));
  recorder->stop();
  server.join();

  CHECK(recorder->write_error().empty());
  CHECK(recorder->stream_bytes() > 0);
  REQUIRE(packets.size() >= 7);
  CHECK(packets.front().type == static_cast<uint32_t>(StreamPacketType::MetaJson));
  CHECK(std::string(packets.front().payload.begin(), packets.front().payload.end()) == "{\"stream\":true}");
  CHECK(packets.back().type == static_cast<uint32_t>(StreamPacketType::EndJson));

  int period_count = 0;
  int trace_count = 0;
  for (const auto& pkt : packets)
  {
    if (pkt.type == static_cast<uint32_t>(StreamPacketType::Period))
    {
      ++period_count;
      REQUIRE(pkt.payload.size() >= sizeof(RecorderSlotHeader) + capture.size() * 4 + playback.size() * 4);
      RecorderSlotHeader h;
      std::memcpy(&h, pkt.payload.data(), sizeof(h));
      CHECK(h.tap_count == 1);
      CHECK(h.tap_sample_count == format.period_size);
      const std::size_t cap_off = sizeof(RecorderSlotHeader);
      CHECK(std::memcmp(pkt.payload.data() + cap_off, capture.data(), capture.size() * 4) == 0);
    }
    else if (pkt.type == static_cast<uint32_t>(StreamPacketType::TraceEvent))
    {
      ++trace_count;
      const std::string line(pkt.payload.begin(), pkt.payload.end());
      CHECK(line.find("\"label\":\"head\"") != std::string::npos);
    }
  }
  CHECK(period_count == 4);
  CHECK(trace_count == 1);
}

TEST_CASE("recorder: switch_window_ram writes pre/post switch_001 with outgoing and incoming buses")
{
  const std::string dir = fresh_dir("switch-ram");
  const RecorderFormat format = small_format();
  RecorderOptions opts;
  opts.tap_nodes = false;
  opts.trace = false;
  opts.switch_window_ram = true;
  opts.switch_window_pre_s = 10.0 * format.period_size / format.sample_rate;
  opts.switch_window_post_s = 10.0 * format.period_size / format.sample_rate;

  std::string error;
  std::unique_ptr<Recorder> recorder = Recorder::start(dir, format, 10.0, "{}", opts, error);
  REQUIRE_MESSAGE(recorder != nullptr, error);

  const std::vector<int32_t> capture = period_of(0, format.period_size, format.capture_channels, 1);
  const std::vector<int32_t> playback = period_of(0, format.period_size, format.playback_channels, 2);
  const std::size_t bus_len = static_cast<std::size_t>(format.playback_channels) * format.period_size;
  std::vector<float> out_bus(bus_len, 0.25f);
  std::vector<float> in_bus(bus_len, -0.75f);

  for (int p = 0; p < 30; ++p)
  {
    RecorderPeriodMeta meta;
    RecorderTapData taps;
    const bool fading = (p >= 12 && p < 15);
    if (fading)
    {
      meta.flags = namchain::daemon::kPeriodFlagSwitchFading;
      meta.fade_alpha_start = 0.2f;
      meta.fade_alpha_end = 0.8f;
      taps.outgoing_bus = out_bus.data();
      taps.incoming_bus = in_bus.data();
    }
    CHECK(recorder->push_extended(capture.data(), capture.size() * 4, playback.data(), playback.size() * 4, {}, meta,
                                  fading ? &taps : nullptr));
  }
  recorder->stop();
  CHECK(recorder->switches_captured() == 1);

  const std::string win = dir + "/switch_001";
  std::vector<float> out_wav, in_wav;
  unsigned ch_out = 0, ch_in = 0;
  double r_out = 0, r_in = 0;
  REQUIRE_MESSAGE(namchain::load_wav(win + "/outgoing.wav", out_wav, ch_out, r_out, error), error);
  REQUIRE_MESSAGE(namchain::load_wav(win + "/incoming.wav", in_wav, ch_in, r_in, error), error);
  CHECK(ch_out == format.playback_channels);
  CHECK(ch_in == format.playback_channels);
  // 10 pre + 3 fading + 10 post = 23 periods
  const std::size_t expected_samples = 23 * bus_len;
  REQUIRE(out_wav.size() == expected_samples);
  REQUIRE(in_wav.size() == expected_samples);
  // Period 10 in the window (first fading period) carries the bus values.
  CHECK(out_wav[10 * bus_len] == doctest::Approx(0.25f));
  CHECK(in_wav[10 * bus_len] == doctest::Approx(-0.75f));
  CHECK(read_text(win + "/periods.tsv").find("fade_alpha_start") != std::string::npos);
  std::filesystem::remove_all(dir);
}
