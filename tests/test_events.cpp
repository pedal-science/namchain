// Tests for namchaind's events (docs/daemon.md, "Events"): a subscriber is told what changed and who
// changed it, values are coalesced without losing the last one or the order, a slow reader is bounded
// and resynchronised, and a connection that never subscribed never hears anything it did not ask for.
//
// Every case runs the real control loop against the paced `null` backend and talks to it over the
// local socket -- SEQPACKET on Linux, a framed stream on the Mac -- because events are a transport
// property: a unit test of the request handler would never see a frame that is not a reply.
#include <doctest.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include <json.hpp>

#include "namchain/daemon/config.h"
#include "namchain/daemon/daemon.h"
#include "namchain/daemon/framing.h"
#include "namchain/daemon/platform.h"

namespace
{

using namchain::BackendKind;
using namchain::daemon::Config;
using namchain::daemon::Daemon;
namespace platform = namchain::daemon::platform;

constexpr std::chrono::seconds kWaitBudget{120};

struct TempDir
{
  TempDir()
  {
    static std::atomic<unsigned> counter{0};
    path = std::filesystem::temp_directory_path() /
           ("namchaind-events-" + std::to_string(::getpid()) + "-" + std::to_string(counter.fetch_add(1)));
    std::filesystem::create_directories(path);
  }
  ~TempDir()
  {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  std::filesystem::path path;
};

void write_file(const std::filesystem::path& path, const std::string& contents)
{
  std::filesystem::create_directories(path.parent_path());
  std::ofstream file(path);
  REQUIRE(file.good());
  file << contents;
}

std::string gain_rig(const char* name, double gain)
{
  return std::string(R"({"name": ")") + name + R"(", "nodes": [
    { "id": "in", "type": "nc.input" },
    { "id": "g", "type": "nc.gain", "gain": )" + std::to_string(gain) + R"( },
    { "id": "out", "type": "nc.output" }
  ], "connections": [ { "from": "in", "to": "g" }, { "from": "g", "to": "out" } ]})";
}

const char* const kMacroRig = R"({
  "name": "macros",
  "nodes": [
    { "id": "in", "type": "nc.input" },
    { "element": "dly", "type": "fx.delay.feedback", "time": 200, "feedback": 0.4, "mix": 0.5 },
    { "id": "out", "type": "nc.output" }
  ],
  "connections": [ { "from": "in", "to": "dly" }, { "from": "dly", "to": "out" } ]
})";

/// \brief One connection that stays open, so it can hear frames it did not ask for.
///
/// Replies and events arrive on the same socket. `call` sends a request and reads until the reply
/// with its id, keeping every event it passes in `events`, in arrival order.
struct Client
{
  int fd = -1;
  bool framed = platform::local_transport_is_stream;
  std::vector<char> pending;
  std::deque<nlohmann::json> events;
  unsigned next_id = 0;

  explicit Client(const std::string& path, int receive_buffer = 0)
  {
    fd = ::socket(AF_UNIX, platform::local_socket_type(), 0);
    REQUIRE(fd >= 0);
    if (receive_buffer > 0)
      ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer));
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
  }
  ~Client()
  {
    if (fd >= 0)
      ::close(fd);
  }
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  void send(const nlohmann::json& message)
  {
    const std::string body = message.dump();
    std::vector<char> bytes;
    if (framed)
      namchain::daemon::append_frame(bytes, body);
    else
      bytes.assign(body.begin(), body.end());
    std::size_t sent = 0;
    while (sent < bytes.size())
    {
      const ssize_t wrote = ::send(fd, bytes.data() + sent, bytes.size() - sent, 0);
      if (wrote < 0 && errno == EINTR)
        continue;
      REQUIRE(wrote > 0);
      sent += static_cast<std::size_t>(wrote);
    }
  }

  /// The next message, or null when none arrives within \p timeout_ms.
  nlohmann::json receive(int timeout_ms)
  {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;)
    {
      if (framed && pending.size() >= namchain::daemon::kFrameHeaderBytes)
      {
        const std::uint32_t length = namchain::daemon::frame_length(pending.data());
        if (pending.size() >= namchain::daemon::kFrameHeaderBytes + length)
        {
          const std::string body(pending.data() + namchain::daemon::kFrameHeaderBytes, length);
          pending.erase(pending.begin(),
                        pending.begin() + static_cast<std::ptrdiff_t>(namchain::daemon::kFrameHeaderBytes + length));
          return nlohmann::json::parse(body);
        }
      }
      const auto left =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
      if (left <= 0)
        return nlohmann::json();
      pollfd entry{fd, POLLIN, 0};
      const int ready = ::poll(&entry, 1, static_cast<int>(left));
      if (ready <= 0)
        continue;
      std::vector<char> buffer(1 << 20);
      const ssize_t got = ::recv(fd, buffer.data(), buffer.size(), 0);
      REQUIRE(got > 0);
      if (!framed)
        return nlohmann::json::parse(std::string(buffer.data(), static_cast<std::size_t>(got)));
      pending.insert(pending.end(), buffer.data(), buffer.data() + got);
    }
  }

  nlohmann::json call(nlohmann::json request)
  {
    const std::string id = "r" + std::to_string(next_id++);
    request["id"] = id;
    send(request);
    const auto deadline = std::chrono::steady_clock::now() + kWaitBudget;
    while (std::chrono::steady_clock::now() < deadline)
    {
      nlohmann::json message = receive(1000);
      if (message.is_null())
        continue;
      if (message.contains("event"))
      {
        CHECK_FALSE(message.contains("id")); // an event never pretends to be a reply
        events.push_back(std::move(message));
        continue;
      }
      REQUIRE(message.value("id", std::string()) == id);
      return message;
    }
    FAIL("no reply to " << request.dump());
    return nlohmann::json();
  }

  /// Read until an event named \p name arrives (keeping the others), or give up after \p timeout_ms.
  nlohmann::json wait_event(const std::string& name, int timeout_ms = 5000)
  {
    for (auto it = events.begin(); it != events.end(); ++it)
    {
      if ((*it)["event"] == name)
      {
        nlohmann::json found = *it;
        events.erase(it);
        return found;
      }
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline)
    {
      nlohmann::json message = receive(50);
      if (message.is_null())
        continue;
      if (message["event"] == name)
        return message;
      events.push_back(std::move(message));
    }
    return nlohmann::json();
  }

  /// Everything that arrives in the next \p ms, added to `events`.
  void drain(int ms)
  {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < deadline)
    {
      nlohmann::json message = receive(10);
      if (!message.is_null())
        events.push_back(std::move(message));
    }
  }

  std::vector<nlohmann::json> take(const std::string& name)
  {
    std::vector<nlohmann::json> out;
    for (auto it = events.begin(); it != events.end();)
    {
      if ((*it)["event"] == name)
      {
        out.push_back(*it);
        it = events.erase(it);
      }
      else
        ++it;
    }
    return out;
  }

  nlohmann::json hello(const std::string& name)
  {
    const auto reply = call({{"method", "engine.hello"}, {"client", {{"name", name}, {"version", "test"}}}});
    REQUIRE(reply["ok"] == true);
    return reply;
  }
};

/// A running daemon on the null backend, with its loop thread, stopped on destruction.
struct Running
{
  TempDir dir;
  Config config;
  std::unique_ptr<Daemon> daemon;
  std::thread loop;

  explicit Running(const std::function<void(Config&, const std::filesystem::path&)>& setup = nullptr)
  {
    const auto root = dir.path / "rigs";
    write_file(root / "clean.json", gain_rig("Clean", 0.5));
    write_file(root / "crunch.json", gain_rig("Crunch", 0.25));
    write_file(root / "macros.json", kMacroRig);
    config.backend = BackendKind::Null;
    config.socket_path = (dir.path / "namchaind.sock").string();
    config.rigs_root = root.string();
    config.rig = (root / "clean.json").string();
    config.device_retry_ms = 20;
    config.reclamation_timeout_ms = 5;
    config.lock_memory = false;
    config.rt_priority = 0;
    if (setup)
      setup(config, root);
    daemon = std::make_unique<Daemon>(config);
    std::string error;
    REQUIRE_MESSAGE(daemon->start(error), error);
    loop = std::thread([this] { daemon->run(); });
  }
  ~Running()
  {
    daemon->request_stop();
    if (loop.joinable())
      loop.join();
  }

  void wait_running(Client& client)
  {
    const auto deadline = std::chrono::steady_clock::now() + kWaitBudget;
    while (std::chrono::steady_clock::now() < deadline)
    {
      const auto status = client.call({{"method", "engine.status"}});
      if (status["status"]["state"] == "running" && status["status"]["blocks"].get<uint64_t>() > 0)
        return;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    FAIL("the engine never reached running");
  }
};

nlohmann::json set_gain(double value, const std::string& tag = std::string())
{
  nlohmann::json request = {{"method", "rig.patch"},
                            {"ops", {{{"op", "set_param"}, {"node", "g"}, {"param", "gain"}, {"value", value}}}}};
  if (!tag.empty())
    request["tag"] = tag;
  return request;
}

nlohmann::json live_permit(Client& client, const nlohmann::json& rig, unsigned ttl_ms = 1000)
{
  const auto reply = client.call({{"method", "rig.live.permit"}, {"if_load", rig["load_id"]},
                                  {"if_seq", rig["seq"]}, {"ttl_ms", ttl_ms}});
  REQUIRE(reply["ok"] == true);
  return reply.at("permit");
}

nlohmann::json live_gain(double value, const nlohmann::json& rig, nlohmann::json live)
{
  auto request = set_gain(value);
  request["if_load"] = rig["load_id"];
  request["live"] = std::move(live);
  return request;
}

nlohmann::json terminal_outcome(Client& observer, const nlohmann::json& hello, unsigned request)
{
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline)
  {
    const auto outcome = observer.call({{"method", "rig.live.outcomes"}, {"engine_run_id", hello["engine_run_id"]},
                                       {"connection", hello["connection"]}, {"request", request}});
    REQUIRE(outcome["ok"] == true);
    if (outcome["status"] != "queued")
      return outcome;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  FAIL("live edit never reached a terminal outcome");
  return nullptr;
}

double observed_gain(Client& client)
{
  const auto snapshot = client.call({{"method", "rig.get"}});
  for (const auto& node : snapshot["document"]["chains"][0]["nodes"])
    if (node["id"] == "g")
      return node.at("gain").get<double>();
  FAIL("gain node is missing");
  return 0.0;
}

} // namespace

TEST_CASE("events: hello names the connection, and a change carries its origin and tag")
{
  Running running;
  Client viewer(running.config.socket_path);
  Client pedald(running.config.socket_path);
  running.wait_running(viewer);

  const auto seen = viewer.hello("rigpa");
  const auto actor = pedald.hello("pedald");
  CHECK(seen["connection"].get<uint64_t>() > 0);
  CHECK(actor["connection"] != seen["connection"]);
  for (const char* feature : {"events", "client_name", "op_tag", "if_seq", "if_load", "live_params"})
    CHECK(std::find(seen["features"].begin(), seen["features"].end(), feature) != seen["features"].end());

  const auto subscribed = viewer.call({{"method", "engine.subscribe"}});
  REQUIRE(subscribed["ok"] == true);
  CHECK(subscribed["subscribed"].size() == 4);
  const uint64_t seq = subscribed["seq"].get<uint64_t>();
  CHECK(seq >= 1); // the startup rig is the first change

  // A footswitch, as pedald would send it: the cause and the result arrive together.
  const auto switched = pedald.call({{"method", "rig.load"}, {"rig", "crunch.json"}, {"tag", "footswitch:81"}});
  REQUIRE_MESSAGE(switched["ok"] == true, switched.dump());
  CHECK(switched["seq"] == seq + 1);
  const auto replaced = viewer.wait_event("rig.replaced");
  REQUIRE_FALSE(replaced.is_null());
  CHECK(replaced["why"] == "load");
  CHECK(replaced["seq"] == seq + 1);
  CHECK(replaced["name"] == "Crunch");
  CHECK(replaced["origin"]["client"] == "pedald");
  CHECK(replaced["origin"]["connection"] == actor["connection"]);
  CHECK(replaced["origin"]["tag"] == "footswitch:81");
  CHECK(replaced["document"]["chains"][0]["nodes"].size() == 3);

  // rig.get agrees with the event about where the document is.
  const auto got = viewer.call({{"method", "rig.get"}});
  CHECK(got["seq"] == seq + 1);

  // An explicit load starts a new incarnation even when the renderer can reuse the plan.
  const auto same = pedald.call({{"method", "rig.load"}, {"rig", "crunch.json"}});
  REQUIRE(same["ok"] == true);
  CHECK(same["seq"] == seq + 2);
  CHECK(same["generation"] == switched["generation"]);
  CHECK(same["load_id"] != switched["load_id"]);
  CHECK(viewer.wait_event("rig.replaced")["load_id"] == same["load_id"]);
}

TEST_CASE("events: a ramped value names the document node it landed on, a macro's included")
{
  Running running([](Config& config, const std::filesystem::path& root) {
    config.rig = (root / "macros.json").string();
  });
  Client viewer(running.config.socket_path);
  Client editor(running.config.socket_path);
  running.wait_running(viewer);
  viewer.hello("viewer");
  editor.hello("ljoss");
  REQUIRE(viewer.call({{"method", "engine.subscribe"}, {"events", {"params"}}})["ok"] == true);

  const auto patched = editor.call(
    {{"method", "rig.patch"},
     {"tag", "knob"},
     {"ops", {{{"op", "set_param"}, {"element", "dly"}, {"param", "feedback"}, {"value", 0.6}}}}});
  REQUIRE_MESSAGE(patched["ok"] == true, patched.dump());
  CHECK(patched["kind"] == "smooth");
  const auto params = viewer.wait_event("rig.params");
  REQUIRE_FALSE(params.is_null());
  REQUIRE(params["values"].size() == 1);
  const auto& value = params["values"][0];
  CHECK(value["param"] == "feedback");
  CHECK(value["value"].get<double>() == doctest::Approx(0.6));
  CHECK(value["address"]["element"] == "dly");
  CHECK(value["origin"]["tag"] == "knob");
  CHECK(value["origin"]["client"] == "ljoss");
  CHECK(value["seq"] == patched["seq"]);
  // The node the value landed on is the macro's own node in the document.
  const auto document = viewer.call({{"method", "rig.get"}})["document"];
  std::string macro_node;
  for (const auto& node : document["chains"][0]["nodes"])
  {
    if (node.value("element", std::string()) == "dly")
      macro_node = node["id"].get<std::string>();
  }
  REQUIRE_FALSE(macro_node.empty());
  CHECK(value["node"] == macro_node);
}

TEST_CASE("events: a structural patch carries its ops and the document, after any waiting values")
{
  Running running;
  Client viewer(running.config.socket_path);
  Client editor(running.config.socket_path);
  running.wait_running(viewer);
  viewer.hello("viewer");
  editor.hello("ljoss");
  // A long interval, so the value is still waiting when the structural change comes.
  REQUIRE(viewer.call({{"method", "engine.subscribe"}, {"min_interval_ms", 1000}})["ok"] == true);
  viewer.drain(50);
  viewer.events.clear();

  REQUIRE(editor.call(set_gain(0.3))["ok"] == true);  // goes at once (first after quiet)
  REQUIRE(editor.call(set_gain(0.31))["ok"] == true); // waits for the interval
  const auto bypass = editor.call({{"method", "rig.patch"}, {"ops", {{{"op", "bypass"}, {"node", "g"}, {"bypass", true}}}}});
  REQUIRE_MESSAGE(bypass["ok"] == true, bypass.dump());
  CHECK(bypass["kind"] == "structural");

  viewer.drain(300);
  std::vector<std::string> order;
  for (const auto& event : viewer.events)
    order.push_back(event["event"].get<std::string>());
  REQUIRE(order.size() >= 3);
  // The waiting 0.31 is sent before the patch, though its interval had not passed.
  CHECK(order[0] == "rig.params");
  CHECK(order[1] == "rig.params");
  CHECK(order[2] == "rig.patched");
  CHECK(viewer.events[1]["values"][0]["value"].get<double>() == doctest::Approx(0.31));
  const auto& patch = viewer.events[2];
  CHECK(patch["ops"][0]["op"] == "bypass");
  CHECK(patch["seq"] == bypass["seq"]);
  bool bypassed = false;
  for (const auto& node : patch["document"]["chains"][0]["nodes"])
  {
    if (node["id"] == "g")
      bypassed = node.value("bypass", false);
  }
  CHECK(bypassed);
}

TEST_CASE("events: coalescing keeps the last value and bounds the frames")
{
  Running running;
  Client viewer(running.config.socket_path);
  Client editor(running.config.socket_path);
  running.wait_running(viewer);
  viewer.hello("viewer");
  editor.hello("ljoss");
  REQUIRE(viewer.call({{"method", "engine.subscribe"}, {"events", {"params"}}, {"min_interval_ms", 100}})["ok"] ==
          true);

  // 100 values, as fast as they can go; the test's own budget is 50 ms, and a slow host is given the
  // frames its time allows rather than a failure.
  const auto started = std::chrono::steady_clock::now();
  for (int i = 1; i <= 100; ++i)
    REQUIRE(editor.call(set_gain(i / 100.0))["ok"] == true);
  const auto took = std::chrono::steady_clock::now() - started;
  viewer.drain(400);
  const auto frames = viewer.take("rig.params");
  REQUIRE_FALSE(frames.empty());
  const auto allowed = 2 + std::chrono::duration_cast<std::chrono::milliseconds>(took).count() / 100;
  CHECK(static_cast<long long>(frames.size()) <= allowed);
  if (took < std::chrono::milliseconds(50))
    CHECK(frames.size() <= 2);
  // The last value is always the one that arrives last, and the seq only climbs.
  CHECK(frames.back()["values"][0]["value"].get<double>() == doctest::Approx(1.0));
  uint64_t last = 0;
  for (const auto& frame : frames)
  {
    CHECK(frame["seq"].get<uint64_t>() > last);
    last = frame["seq"].get<uint64_t>();
  }
}

TEST_CASE("events: echo false leaves out a connection's own changes")
{
  Running running;
  Client editor(running.config.socket_path);
  Client other(running.config.socket_path);
  running.wait_running(editor);
  editor.hello("ljoss");
  other.hello("rigpa");
  REQUIRE(editor.call({{"method", "engine.subscribe"}, {"echo", false}, {"events", {"params", "rig"}}})["ok"] ==
          true);

  REQUIRE(editor.call(set_gain(0.2))["ok"] == true);
  editor.drain(200);
  CHECK(editor.take("rig.params").empty());

  REQUIRE(other.call(set_gain(0.4))["ok"] == true);
  const auto heard = editor.wait_event("rig.params");
  REQUIRE_FALSE(heard.is_null());
  CHECK(heard["values"][0]["origin"]["client"] == "rigpa");
}

TEST_CASE("events: a large parameter revision stays in a single frame")
{
  constexpr int nodes = 257;
  Running running([](Config& config, const std::filesystem::path& root) {
    auto document = nlohmann::json::parse(gain_rig("Large patch", 0.5));
    auto& graph = document["nodes"];
    for (int i = 1; i < nodes; ++i)
      graph.push_back({{"id", "gain" + std::to_string(i)}, {"type", "nc.gain"}, {"gain", 0.5}});
    const auto path = root / "large.json";
    write_file(path, document.dump());
    config.rig = path.string();
  });
  Client viewer(running.config.socket_path);
  Client editor(running.config.socket_path);
  running.wait_running(viewer);
  REQUIRE(viewer.call({{"method", "engine.subscribe"}, {"events", {"params"}}})["ok"] == true);
  auto edit = set_gain(0.25);
  for (int i = 1; i < nodes; ++i)
    edit["ops"].push_back({{"op", "set_param"}, {"node", "gain" + std::to_string(i)},
                           {"param", "gain"}, {"value", 0.25}});
  const auto reply = editor.call(edit);
  REQUIRE_MESSAGE(reply["ok"] == true, reply.dump());
  REQUIRE(reply["kind"] == "smooth");
  const auto frame = viewer.wait_event("rig.params");
  REQUIRE_FALSE(frame.is_null());
  CHECK(frame["seq"] == reply["seq"]);
  CHECK(frame["values"].size() == nodes);
}

TEST_CASE("events: if_seq refuses a change made against a document that has moved on")
{
  Running running;
  Client a(running.config.socket_path);
  Client b(running.config.socket_path);
  running.wait_running(a);
  const uint64_t seq = a.call({{"method", "rig.get"}})["seq"].get<uint64_t>();

  auto first = set_gain(0.3);
  first["if_seq"] = seq;
  const auto ok = a.call(first);
  REQUIRE(ok["ok"] == true);
  CHECK(ok["seq"] == seq + 1);

  auto stale = set_gain(0.7);
  stale["if_seq"] = seq; // b never saw a's change
  const auto refused = b.call(stale);
  CHECK(refused["ok"] == false);
  CHECK(refused["error"]["code"] == "conflict");
  const auto got = b.call({{"method", "rig.get"}});
  CHECK(got["seq"] == seq + 1);
  for (const auto& node : got["document"]["chains"][0]["nodes"])
  {
    if (node["id"] == "g")
      CHECK(node["gain"].get<double>() == doctest::Approx(0.3));
  }
}

TEST_CASE("events: zero coalescing interval preserves every parameter revision")
{
  Running running;
  Client writer(running.config.socket_path);
  Client follower(running.config.socket_path);
  running.wait_running(writer);
  REQUIRE(follower.call({{"method", "engine.subscribe"}, {"events", {"params"}},
                         {"min_interval_ms", 0}})["ok"] == true);
  writer.send({{"id", "one"}, {"method", "rig.patch"}, {"ops", set_gain(0.3)["ops"]}});
  writer.send({{"id", "two"}, {"method", "rig.patch"}, {"ops", set_gain(0.7)["ops"]}});
  const auto first = follower.wait_event("rig.params");
  const auto second = follower.wait_event("rig.params");
  REQUIRE(first["values"].size() == 1);
  REQUIRE(second["values"].size() == 1);
  CHECK(first["values"][0]["value"].get<double>() == doctest::Approx(0.3));
  CHECK(second["values"][0]["value"].get<double>() == doctest::Approx(0.7));
  CHECK(second["seq"] == first["seq"].get<uint64_t>() + 1);
}

TEST_CASE("events: a load scope survives edits and rejects returning-rig replay")
{
  Running running;
  Client viewer(running.config.socket_path);
  Client pedal(running.config.socket_path);
  running.wait_running(viewer);
  const auto initial = viewer.call({{"method", "rig.get"}});
  REQUIRE(initial["load_id"].is_string());
  const auto scope = initial["load_id"];
  REQUIRE(viewer.call({{"method", "engine.subscribe"}, {"events", {"params"}}})["load_id"] == scope);

  auto edit = set_gain(0.3);
  edit["if_load"] = scope;
  CHECK(pedal.call(edit)["load_id"] == scope);
  CHECK(viewer.wait_event("rig.params")["load_id"] == scope);
  REQUIRE(pedal.call({{"method", "rig.load"}, {"rig", "crunch.json"}, {"if_load", scope}})["ok"] == true);
  const auto clean_again = pedal.call({{"method", "rig.load"}, {"rig", "clean.json"}});
  REQUIRE(clean_again["ok"] == true);
  CHECK(clean_again["load_id"] != scope);

  const auto rejected = pedal.call(edit);
  REQUIRE(rejected["ok"] == false);
  CHECK(rejected["error"]["code"] == "stale_load");
  const auto current = viewer.call({{"method", "rig.get"}});
  CHECK(current["seq"] == clean_again["seq"]);
  CHECK(current["load_id"] == clean_again["load_id"]);
  edit["if_load"] = current["load_id"];
  CHECK(pedal.call(edit)["ok"] == true);
}

TEST_CASE("events: an explicit in-memory activation gets a fresh load even for the same rig")
{
  Running running;
  Client viewer(running.config.socket_path);
  Client pedal(running.config.socket_path);
  running.wait_running(viewer);
  const auto initial = viewer.call({{"method", "rig.get"}});
  const auto old_load = initial.at("load_id");
  REQUIRE(viewer.call({{"method", "engine.subscribe"}, {"events", {"rig"}}})["ok"] == true);

  const auto loaded = pedal.call({{"method", "rig.apply"}, {"activate", true},
                                  {"document", initial.at("document")}, {"if_load", old_load}});
  REQUIRE(loaded["ok"] == true);
  CHECK(loaded["load_id"] != old_load);
  const auto event = viewer.wait_event("rig.replaced");
  CHECK(event["load_id"] == loaded["load_id"]);
  CHECK(event["why"] == "load");

  auto stale = set_gain(0.3);
  stale["if_load"] = old_load;
  CHECK(pedal.call(stale)["error"]["code"] == "stale_load");
}

TEST_CASE("events: a load scope from a previous engine run is refused")
{
  nlohmann::json old_scope;
  nlohmann::json old_run;
  {
    Running running;
    Client client(running.config.socket_path);
    running.wait_running(client);
    old_run = client.hello("rigpa")["engine_run_id"];
    old_scope = client.call({{"method", "rig.get"}})["load_id"];
    REQUIRE(old_scope.is_string());
  }
  Running restarted;
  Client client(restarted.config.socket_path);
  restarted.wait_running(client);
  auto edit = set_gain(0.75);
  edit["if_load"] = old_scope;
  CHECK(client.call(edit)["error"]["code"] == "stale_load");
  CHECK(client.call({{"method", "rig.live.outcomes"}, {"engine_run_id", old_run}, {"after", 0}})["error"]["code"]
        == "stale_run");
}

TEST_CASE("live handoff: the pending edit stays out of the snapshot until an exact applied outcome")
{
  Running running([](Config& config, const std::filesystem::path&) { config.warm_test_pace_us = 300000; });
  Client app(running.config.socket_path);
  Client viewer(running.config.socket_path);
  running.wait_running(app);
  const auto hello = app.hello("ljoss");
  REQUIRE(app.call({{"method", "engine.subscribe"}, {"events", {"outcomes"}}, {"echo", false}})["ok"] == true);
  REQUIRE(viewer.call({{"method", "engine.subscribe"}, {"events", {"params"}}})["ok"] == true);
  const auto rig = app.call({{"method", "rig.get"}});
  const auto permit = live_permit(app, rig);
  auto edit = live_gain(0.7, rig, {{"request", 1}, {"permit", permit}, {"gesture", 1}, {"sample", 1}, {"begin", true}});
  const auto queued = app.call(edit);
  REQUIRE(queued["status"] == "queued");
  CHECK_FALSE(queued.contains("change"));
  CHECK(observed_gain(viewer) == doctest::Approx(0.5));
  const auto before_apply = viewer.call({{"method", "rig.get"}, {"checkpoint", true}});
  REQUIRE(before_apply["ok"] == true);
  CHECK(before_apply["seq"] == rig["seq"]);

  const auto applied = terminal_outcome(viewer, hello, 1);
  REQUIRE(applied["status"] == "applied");
  CHECK(applied["block"].get<uint64_t>() > 0);
  CHECK(applied["load_id"] == rig["load_id"]);
  CHECK(applied["class"] == "edit");
  CHECK(applied["change"]["value"].get<double>() == doctest::Approx(0.7));
  CHECK(applied["change"]["seq"] == rig["seq"].get<uint64_t>() + 1);
  const auto push = app.wait_event("rig.live.outcome");
  REQUIRE_FALSE(push.is_null());
  CHECK(push["cursor"] == applied["cursor"]);
  CHECK(push["change"] == applied["change"]);
  CHECK(viewer.call({{"method", "rig.get"}})["outcome_cursor"] == applied["cursor"]);
  CHECK(observed_gain(viewer) == doctest::Approx(0.7));
  const auto checkpoint = viewer.call({{"method", "rig.get"}, {"checkpoint", true}});
  REQUIRE(checkpoint["ok"] == true);
  CHECK(checkpoint["seq"] == applied["change"]["seq"]);
  CHECK(checkpoint["load_id"] == applied["load_id"]);
  const auto event = viewer.wait_event("rig.params");
  REQUIRE_FALSE(event.is_null());
  REQUIRE(event["values"].size() == 1);
  CHECK(event["values"][0]["origin"]["class"] == "edit");

  edit["ops"][0]["value"] = 0.1;
  const auto duplicate = app.call(edit);
  CHECK(duplicate["cursor"] == applied["cursor"]);
  CHECK(duplicate["change"] == applied["change"]);
  const auto feed = viewer.call({{"method", "rig.live.outcomes"}, {"engine_run_id", hello["engine_run_id"]},
                                {"after", 0}});
  REQUIRE(feed["results"].size() == 1);
  CHECK(feed["results"][0]["cursor"] == applied["cursor"]);
  CHECK(observed_gain(viewer) == doctest::Approx(0.7));

  // The same app starts a deliberate second gesture before its live permit is renewed.
  edit["live"].update({{"request", 2}, {"gesture", 2}});
  REQUIRE(app.call(edit)["status"] == "queued");
  CHECK(terminal_outcome(viewer, hello, 2)["status"] == "applied");
  CHECK(observed_gain(viewer) == doctest::Approx(0.1));
}

TEST_CASE("live handoff: expression takes over a staged app sample and fences its remaining gesture")
{
  Running running([](Config& config, const std::filesystem::path&) { config.warm_test_pace_us = 300000; });
  Client app(running.config.socket_path);
  Client pedal(running.config.socket_path);
  running.wait_running(app);
  const auto app_hello = app.hello("ljoss");
  const auto pedal_hello = pedal.hello("pedald");
  const auto rig = app.call({{"method", "rig.get"}});
  const auto permit = live_permit(app, rig);
  const auto app_edit =
    live_gain(0.7, rig, {{"request", 1}, {"permit", permit}, {"gesture", 1}, {"sample", 1}, {"begin", true}});
  REQUIRE(app.call(app_edit)["status"] == "queued");
  REQUIRE(pedal.call(live_gain(0.2, rig, {{"request", 1}, {"physical", true}}))["status"] == "queued");
  const auto superseded = terminal_outcome(pedal, app_hello, 1);
  CHECK(superseded["status"] == "superseded");
  CHECK_FALSE(superseded.contains("change"));
  const auto moved = terminal_outcome(app, pedal_hello, 1);
  REQUIRE(moved["status"] == "applied");
  CHECK(moved["block"] == superseded["block"]);
  CHECK(moved["class"] == "performance");
  CHECK(observed_gain(app) == doctest::Approx(0.2));

  auto late = app_edit;
  late["live"].update({{"request", 2}, {"sample", 2}, {"begin", false}});
  CHECK(app.call(late)["error"]["code"] == "superseded");
  late["live"].update({{"request", 3}, {"gesture", 2}, {"sample", 1}, {"begin", true}});
  CHECK(app.call(late)["error"]["code"] == "superseded");
  const auto confirmed = app.call({{"method", "rig.get"}});
  late["live"].update({{"request", 4}, {"permit", live_permit(app, confirmed)}});
  REQUIRE(app.call(late)["status"] == "queued");
  CHECK(terminal_outcome(pedal, app_hello, 4)["status"] == "applied");
  CHECK(observed_gain(app) == doctest::Approx(0.7));
}

TEST_CASE("retained edit feed: exact updates survive a lost consumer without blocking physical control")
{
  Running running([](Config& config, const std::filesystem::path&) { config.retain_edit_outcomes = true; });
  Client app(running.config.socket_path);
  Client pedal(running.config.socket_path);
  running.wait_running(app);
  const auto app_hello = app.hello("ljoss");
  const auto pedal_hello = pedal.hello("pedald");
  const auto run = app_hello["engine_run_id"];
  const auto load = app.call({{"method", "rig.get"}});
  const auto binding = pedal.call({{"method", "rig.edit.bind"}, {"engine_run_id", run},
                                   {"if_load", load["load_id"]}, {"seq", load["seq"]}, {"preset_id", "first"}});
  REQUIRE(binding["ok"] == true);
  CHECK(pedal.call({{"method", "rig.get"}})["edit_feed"]["preset_id"] == "first");
  auto edit = live_gain(0.7, load, {{"request", 1}, {"permit", live_permit(app, load)},
                                   {"gesture", 1}, {"sample", 1}, {"begin", true}});
  for (unsigned request = 1; request <= 64; ++request)
  {
    if (request % 8 == 1)
      edit["live"]["permit"] = live_permit(app, app.call({{"method", "rig.get"}}));
    edit["live"].update({{"request", request}, {"sample", request}, {"begin", request == 1}});
    REQUIRE(app.call(edit)["status"] == "queued");
    const auto result = terminal_outcome(app, app_hello, request);
    REQUIRE(result["status"] == "applied");
    CHECK(result["change"]["edit_position"] == request);
  }
  edit["live"].update({{"request", 65}, {"sample", 65}});
  CHECK(app.call(edit)["error"]["code"] == "busy");

  // The current sound moves on, and the ordinary outcome ring can evict the original edit.
  for (unsigned request = 1; request <= 257; ++request)
  {
    REQUIRE(pedal.call(live_gain(0.2, load, {{"request", request}, {"physical", true}}))["status"] == "queued");
    if (request % 16 == 0 || request == 257)
      REQUIRE(terminal_outcome(app, pedal_hello, request)["status"] == "applied");
  }
  CHECK(observed_gain(app) == doctest::Approx(0.2));
  CHECK(app.call({{"method", "rig.live.outcomes"}, {"engine_run_id", run}, {"connection", app_hello["connection"]},
                  {"request", 1}})["error"]["code"] == "outcome_unknown");
  Client recovered(running.config.socket_path);
  const auto read = nlohmann::json{{"method", "rig.edit.read"}, {"engine_run_id", run}};
  const auto first = recovered.call(read);
  REQUIRE(first["records"].size() == 8);
  CHECK(first["head"] == 64);
  CHECK(first["through"] == 8);
  const auto record = first["records"][0];
  CHECK(record["position"] == 1);
  CHECK(record["request"] == 1);
  CHECK(record["connection"] == app_hello["connection"]);
  CHECK(record["load_id"] == load["load_id"]);
  CHECK(record["preset_id"] == "first");
  CHECK(record["graph_revision"] == binding["graph_revision"]);
  CHECK(record["change"]["origin"]["gesture"] == 1);
  CHECK(record["change"]["node_type"] == "nc.gain");
  CHECK(record["change"]["value"].get<double>() == doctest::Approx(0.7));
  CHECK(recovered.call(read)["records"] == first["records"]);

  auto ack = nlohmann::json{{"method", "rig.edit.ack"}, {"engine_run_id", "earlier"}, {"through", 8}};
  CHECK(recovered.call(ack)["error"]["code"] == "stale_run");
  ack.update({{"engine_run_id", run}, {"through", 65}});
  CHECK(recovered.call(ack)["error"]["code"] == "outcome_gap");
  ack["through"] = 8;
  CHECK(recovered.call(ack)["acknowledged"] == 8);
  CHECK(recovered.call(ack)["acknowledged"] == 8);
  CHECK(recovered.call(read)["records"][0]["position"] == 9);
  auto already_acked = read;
  already_acked["after"] = 7;
  CHECK(recovered.call(already_acked)["error"]["code"] == "outcome_gap");

  const auto reload = recovered.call({{"method", "rig.load"}, {"rig", "clean.json"}});
  REQUIRE(reload["ok"] == true);
  CHECK(reload["load_id"] != load["load_id"]);
  const auto current = recovered.call({{"method", "rig.get"}});
  CHECK_FALSE(current["edit_feed"].contains("preset_id"));
  edit = live_gain(0.8, current, {{"request", 66}, {"permit", live_permit(app, current)},
                                 {"gesture", 2}, {"sample", 1}, {"begin", true}});
  CHECK(app.call(edit)["error"]["code"] == "busy");
  REQUIRE(recovered.call({{"method", "rig.edit.bind"}, {"engine_run_id", run},
                          {"if_load", current["load_id"]}, {"seq", current["seq"]},
                          {"preset_id", "second"}})["ok"] == true);
  edit["live"]["request"] = 67;
  REQUIRE(app.call(edit)["status"] == "queued");
  REQUIRE(terminal_outcome(app, app_hello, 67)["status"] == "applied");
  auto tail = read;
  tail["after"] = 64;
  const auto rebound = recovered.call(tail)["records"][0];
  CHECK(rebound["position"] == 65);
  CHECK(rebound["load_id"] == reload["load_id"]);
  CHECK(rebound["preset_id"] == "second");
}

nlohmann::json guarded_document(Client& app, const nlohmann::json& rig, unsigned request, unsigned ttl = 1000)
{
  auto candidate = rig["document"];
  auto& chain = candidate["chains"][0];
  chain["nodes"].push_back({{"id", "boost"}, {"type", "nc.gain"}, {"gain", 2.0}});
  chain["connections"] = {{{"from", "in"}, {"to", "g"}}, {{"from", "g"}, {"to", "boost"}},
                          {{"from", "boost"}, {"to", "out"}}};
  return {{"method", "rig.apply"}, {"document", candidate}, {"if_load", rig["load_id"]}, {"if_seq", rig["seq"]},
          {"live", {{"request", request}, {"permit", live_permit(app, rig, ttl)}}}};
}

TEST_CASE("guarded document: physical motion invalidates a compile and a fresh edit can adopt")
{
  bool retain = false;
  SUBCASE("a document edit without retention") {}
  SUBCASE("a document edit with retention") { retain = true; }
  Running running([&](Config& config, const std::filesystem::path&) {
    config.test_live_compile_ms = 120;
    config.retain_edit_outcomes = retain;
  });
  Client app(running.config.socket_path), pedal(running.config.socket_path);
  running.wait_running(app);
  const auto hello = app.hello("ljoss");
  const auto local = pedal.hello("pedald");
  CHECK(std::count(hello["features"].begin(), hello["features"].end(), "live_documents") == 1);
  REQUIRE(app.call({{"method", "engine.subscribe"}, {"events", {"rig", "outcomes"}}, {"echo", false}})["ok"] == true);
  const auto base = pedal.call({{"method", "rig.get"}});
  if (retain)
    REQUIRE(pedal.call({{"method", "rig.edit.bind"}, {"engine_run_id", hello["engine_run_id"]},
                       {"if_load", base["load_id"]}, {"seq", base["seq"]}, {"preset_id", "preset"}})["ok"] == true);
  auto first = guarded_document(app, base, 1);
  REQUIRE(app.call(first)["status"] == "queued");
  CHECK(app.call(first)["status"] == "queued");
  REQUIRE(pedal.call(live_gain(0.2, base, {{"request", 1}, {"physical", true}}))["status"] == "queued");
  const auto moved = terminal_outcome(pedal, local, 1);
  REQUIRE(moved["status"] == "applied");
  CHECK(terminal_outcome(pedal, hello, 1)["status"] == "superseded");
  auto current = pedal.call({{"method", "rig.get"}});
  REQUIRE(current["document"]["chains"][0]["nodes"].size() == 3);
  CHECK(observed_gain(pedal) == doctest::Approx(0.2));
  if (retain)
    CHECK(current["edit_feed"]["head"] == 0);

  // The new intent must use a permit for its own document revision. The old permit is
  // still within its lifetime but cannot authorize publication of a different snapshot.
  auto fresh = guarded_document(app, current, 2);
  const auto fresh_permit = fresh["live"]["permit"];
  fresh["live"]["permit"] = first["live"]["permit"];
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
  nlohmann::json refused;
  while (std::chrono::steady_clock::now() < deadline)
  {
    refused = app.call(fresh);
    if (refused["error"]["code"] != "busy")
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(refused["error"]["code"] == "conflict");
  fresh["live"]["permit"] = fresh_permit;
  REQUIRE(app.call(fresh)["status"] == "queued");
  CHECK(pedal.call({{"method", "rig.get"}})["seq"] == current["seq"]);
  const auto applied = terminal_outcome(pedal, hello, 2);
  REQUIRE_MESSAGE(applied["status"] == "applied", applied.dump());
  CHECK(applied["seq"].get<uint64_t>() == current["seq"].get<uint64_t>() + 1);
  CHECK(applied["load_id"] == current["load_id"]);
  CHECK(applied["block"].get<uint64_t>() > moved["block"].get<uint64_t>());
  const auto event = app.wait_event("rig.replaced");
  REQUIRE(!event.is_null());
  CHECK(event["seq"] == applied["seq"]);
  CHECK(event["origin"]["class"] == "edit");
  CHECK(event["document"]["chains"][0]["nodes"].size() == 4);
  CHECK(app.call(fresh)["cursor"] == applied["cursor"]);
  if (retain)
  {
    const auto feed = pedal.call({{"method", "rig.edit.read"}, {"engine_run_id", hello["engine_run_id"]}});
    REQUIRE(feed["records"].size() == 1);
    const auto& record = feed["records"][0];
    CHECK(record["position"] == event["edit_position"]);
    CHECK(record["position"] == applied["edit_position"]);
    CHECK(record["document_edit"]["before"] == current["document"]);
    CHECK(record["document_edit"]["after"] == event["document"]);
  }
}

TEST_CASE("guarded document: expiry and load changes discard prepared effects")
{
  unsigned ttl = 50;
  unsigned compile_ms = 0;
  unsigned periods = 100;
  bool switch_load = false;
  bool reached_render = true;
  SUBCASE("the output buffer cannot deliver it before expiry") {}
  SUBCASE("compilation outlives its permit") { compile_ms = 150; periods = 4; reached_render = false; }
  SUBCASE("another preset is selected during compilation")
  {
    compile_ms = 150;
    periods = 4;
    ttl = 1000;
    switch_load = true;
    reached_render = false;
  }
  Running running([&](Config& config, const std::filesystem::path&) {
    config.test_live_compile_ms = compile_ms;
    config.periods = periods;
  });
  Client app(running.config.socket_path), pedal(running.config.socket_path);
  running.wait_running(app);
  const auto hello = app.hello("ljoss");
  const auto base = app.call({{"method", "rig.get"}});
  REQUIRE(app.call(guarded_document(app, base, 1, ttl))["status"] == "queued");
  if (switch_load)
    REQUIRE(pedal.call({{"method", "rig.load"}, {"rig", "crunch.json"}})["ok"] == true);
  const auto missed = terminal_outcome(pedal, hello, 1);
  CHECK(missed["status"] == (switch_load ? "stale_load" : "expired"));
  CHECK(missed.contains("block") == reached_render);
  const auto after = pedal.call({{"method", "rig.get"}});
  CHECK(after["document"]["chains"][0]["nodes"].size() == 3);
  CHECK(observed_gain(pedal) == doctest::Approx(switch_load ? 0.25 : 0.5));
}

TEST_CASE("timed preset selection: a cold load has a renderer outcome")
{
  bool expire = false;
  bool cancel = false;
  SUBCASE("the new load adopts") {}
  SUBCASE("preparation expires without changing the live load") { expire = true; }
  SUBCASE("the service invalidates the selection before adoption") { cancel = true; }
  Running running([](Config& config, const std::filesystem::path&) { config.test_live_compile_ms = 140; });
  Client app(running.config.socket_path), observer(running.config.socket_path);
  running.wait_running(app);
  const auto hello = app.hello("pedald");
  REQUIRE(observer.call({{"method", "engine.subscribe"}, {"events", {"rig"}}})["ok"] == true);
  const auto base = app.call({{"method", "rig.get"}});
  const auto permit = live_permit(app, base, expire ? 50 : 1000);
  const nlohmann::json request{{"method", "rig.switch"}, {"rig", "crunch.json"}, {"if_load", base["load_id"]},
                              {"live", {{"request", 1}, {"permit", permit}}}, {"tag", "footswitch:next"}};
  auto late_trigger = request;
  late_trigger["live"]["deadline_ns"] = namchain::daemon::monotonic_raw_ns();
  CHECK(app.call(late_trigger)["error"]["code"] == "expired");
  const auto receipt = app.call(request);
  REQUIRE_MESSAGE(receipt["status"] == "queued", receipt.dump());
  CHECK(receipt["stage"] == "preparing");
  CHECK(observer.call({{"method", "rig.get"}})["load_id"] == base["load_id"]);
  if (cancel)
  {
    const auto reply = observer.call({{"method", "rig.live.cancel_selection"}, {"engine_run_id", hello["engine_run_id"]},
                                      {"connection", hello["connection"]}, {"request", 1}});
    CHECK(reply["status"] == "superseded");
  }
  const auto result = terminal_outcome(observer, hello, 1);
  REQUIRE_MESSAGE(result["status"] == (cancel ? "superseded" : expire ? "expired" : "applied"), result.dump());
  CHECK(app.call(request)["cursor"] == result["cursor"]);
  if (expire || cancel)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(observer.call({{"method", "rig.get"}})["load_id"] == base["load_id"]);
    CHECK(observed_gain(observer) == doctest::Approx(0.5));
    return;
  }
  CHECK(result["switched"] == "cold");
  CHECK(result["load_id"] != base["load_id"]);
  CHECK(result.contains("block"));
  CHECK(observed_gain(observer) == doctest::Approx(0.25));
  const auto event = observer.wait_event("rig.replaced");
  CHECK(event["load_id"] == result["load_id"]);
  CHECK(event["origin"]["tag"] == "footswitch:next");
  CHECK(app.call(live_gain(0.1, base, {{"request", 2}, {"physical", true}}))["error"]["code"] == "stale_load");
}

TEST_CASE("timed preset selection: a warm handover respects the playback window")
{
  bool expire = false;
  SUBCASE("warm adoption uses the existing content") {}
  SUBCASE("insufficient playback time leaves the warm content inaudible") { expire = true; }
  Running running([&](Config& config, const std::filesystem::path&) {
    config.warm_cpus = {0};
    config.warm_priority = 0;
    if (expire)
      config.periods = 100;
  });
  Client app(running.config.socket_path), observer(running.config.socket_path);
  running.wait_running(app);
  const auto hello = app.hello("pedald");
  REQUIRE(observer.call({{"method", "engine.subscribe"}, {"events", {"rig"}}})["ok"] == true);
  REQUIRE(app.call({{"method", "rig.warm"}, {"rig", "crunch.json"}})["ok"] == true);
  nlohmann::json warm;
  const auto deadline = std::chrono::steady_clock::now() + kWaitBudget;
  while (warm.is_null() && std::chrono::steady_clock::now() < deadline)
  {
    const auto status = app.call({{"method", "engine.status"}});
    for (const auto& entry : status["status"]["warm"]["set"])
      if (entry["state"] == "warm" && entry["warm_blocks"].get<uint64_t>() > 0)
        warm = entry;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  REQUIRE_FALSE(warm.is_null());
  const auto base = app.call({{"method", "rig.get"}});
  const auto ttl = expire ? 50 : 1000;
  const auto receipt = app.call({{"method", "rig.switch"}, {"rig", "crunch.json"}, {"if_load", base["load_id"]},
                                 {"live", {{"request", 1}, {"permit", live_permit(app, base, ttl)}}}});
  REQUIRE_MESSAGE(receipt["stage"] == "renderer", receipt.dump());
  const auto result = terminal_outcome(observer, hello, 1);
  REQUIRE_MESSAGE(result["status"] == (expire ? "expired" : "applied"), result.dump());
  if (expire)
  {
    CHECK(observer.call({{"method", "rig.get"}})["load_id"] == base["load_id"]);
    CHECK(observed_gain(observer) == doctest::Approx(0.5));
    return;
  }
  CHECK(result["switched"] == "warm");
  CHECK(result["generation"] == warm["generation"]);
  CHECK(result["load_id"] != base["load_id"]);
  const auto event = observer.wait_event("rig.replaced");
  CHECK(event["load_id"] == result["load_id"]);
  CHECK(event["origin"]["client"] == "pedald");
  CHECK(observed_gain(observer) == doctest::Approx(0.25));
}

TEST_CASE("guarded document: physical input can supersede a renderer handoff")
{
  Running running([](Config& config, const std::filesystem::path&) { config.warm_test_pace_us = 300000; });
  Client app(running.config.socket_path), pedal(running.config.socket_path);
  running.wait_running(app);
  const auto hello = app.hello("ljoss");
  const auto local = pedal.hello("pedald");
  const auto base = app.call({{"method", "rig.get"}});
  REQUIRE(app.call(guarded_document(app, base, 1))["status"] == "queued");
  const auto lookup = nlohmann::json{{"method", "rig.live.outcomes"}, {"engine_run_id", hello["engine_run_id"]},
                                    {"connection", hello["connection"]}, {"request", 1}};
  nlohmann::json status;
  const auto boundary = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
  do
  {
    status = pedal.call(lookup);
    if (status["stage"] == "renderer")
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  } while (std::chrono::steady_clock::now() < boundary);
  REQUIRE_MESSAGE(status["stage"] == "renderer", status.dump());
  REQUIRE(pedal.call(live_gain(0.2, base, {{"request", 1}, {"physical", true}}))["status"] == "queued");
  const auto moved = terminal_outcome(app, local, 1);
  const auto cancelled = terminal_outcome(pedal, hello, 1);
  CHECK(moved["status"] == "applied");
  CHECK(cancelled["status"] == "superseded");
  CHECK(moved["block"] == cancelled["block"]);
  CHECK(observed_gain(pedal) == doctest::Approx(0.2));
}

TEST_CASE("guarded parameter batch: whole adoption, render rejection and physical takeover")
{
  Running running([](Config& config, const std::filesystem::path& root) {
    config.warm_test_pace_us = 240000;
    config.retain_edit_outcomes = true;
    auto document = nlohmann::json::parse(gain_rig("Clean", 0.5));
    document["nodes"].push_back({{"id", "d"}, {"type", "nc.delay"}, {"samples", 12}, {"max_samples", 24}});
    document["connections"] = {{{"from", "in"}, {"to", "g"}}, {{"from", "g"}, {"to", "d"}},
                               {{"from", "d"}, {"to", "out"}}};
    write_file(root / "clean.json", document.dump());
  });
  Client app(running.config.socket_path), local(running.config.socket_path);
  running.wait_running(app);
  const auto hello = app.hello("ljoss");
  const auto local_hello = local.hello("pedald");
  auto rig = app.call({{"method", "rig.get"}});
  const auto run = hello["engine_run_id"];
  const auto bind = local.call({{"method", "rig.edit.bind"}, {"engine_run_id", run},
                               {"if_load", rig["load_id"]}, {"seq", rig["seq"]}, {"preset_id", "test"}});
  REQUIRE(bind["ok"] == true);
  auto batch = [&](unsigned request, double gain, int samples) {
    rig = app.call({{"method", "rig.get"}});
    auto patch = live_gain(gain, rig, {{"request", request}, {"permit", live_permit(app, rig)},
                                      {"gesture", request}, {"sample", 1}, {"begin", true}});
    patch["ops"].push_back({{"op", "set_param"}, {"node", "d"}, {"param", "samples"}, {"value", samples}});
    return patch;
  };
  REQUIRE(app.call(batch(1, 0.8, 48))["status"] == "queued");
  const auto rejected = terminal_outcome(local, hello, 1);
  CHECK(rejected["status"] == "target_unavailable");
  CHECK_FALSE(rejected.contains("changes"));
  CHECK(observed_gain(app) == doctest::Approx(0.5));

  auto staged = batch(2, 0.8, 23);
  REQUIRE(app.call(staged)["status"] == "queued");
  auto physical = live_gain(0.2, rig, {{"request", 1}, {"physical", true}});
  // dB and linear gain address the same rendered control.
  physical["ops"][0].update({{"param", "gain_db"}, {"value", -3}});
  REQUIRE(local.call(physical)["status"] == "queued");
  CHECK(terminal_outcome(local, hello, 2)["status"] == "superseded");
  REQUIRE(terminal_outcome(app, local_hello, 1)["status"] == "applied");
  auto after_takeover = app.call({{"method", "rig.get"}});
  CHECK(after_takeover["edit_feed"]["head"] == 0);
  const auto nodes = after_takeover["document"]["chains"][0]["nodes"];
  REQUIRE(nodes.size() == 4);
  for (auto node : nodes)
  {
    if (node["id"] == "d") CHECK(node["samples"] == 12);
    if (node["id"] == "g")
    {
      CHECK(node["gain_db"] == -3);
      CHECK_FALSE(node.contains("gain"));
    }
  }
  // Even a subset on the untouched target cannot continue the interrupted gesture.
  auto subset = staged;
  subset["ops"].erase(0);
  subset["live"].update({{"request", 3}, {"sample", 2}, {"begin", false},
                          {"permit", live_permit(app, after_takeover)}});
  CHECK(app.call(subset)["error"]["code"] == "superseded");

  REQUIRE(local.call({{"method", "engine.subscribe"}, {"events", {"params"}}, {"min_interval_ms", 0}})["ok"]);
  REQUIRE(app.call(batch(4, 0.7, 19))["status"] == "queued");
  const auto adopted = terminal_outcome(local, hello, 4);
  REQUIRE(adopted["status"] == "applied");
  REQUIRE(adopted["changes"].size() == 2);
  for (const auto& change : adopted["changes"])
  {
    CHECK(change["seq"] == adopted["seq"]);
    CHECK(change["edit_position"] == 1);
  }
  const auto frame = local.wait_event("rig.params");
  REQUIRE(frame["values"].size() == 2);
  const auto retained = local.call({{"method", "rig.edit.read"}, {"engine_run_id", run}});
  REQUIRE(retained["records"].size() == 1);
  CHECK(retained["records"][0]["changes"] == adopted["changes"]);
  CHECK(observed_gain(app) == doctest::Approx(0.7));
}

TEST_CASE("cross-chain parameter batch: one member can fence the whole gesture")
{
  Running running([](Config& config, const std::filesystem::path& root) {
    config.warm_test_pace_us = 300000;
    auto first = nlohmann::json::parse(gain_rig("Clean", 0.5));
    auto second = first;
    first["id"] = "guitar";
    second["id"] = "voice";
    write_file(root / "clean.json", nlohmann::json{{"name", "Clean"}, {"chains", {first, second}}}.dump());
  });
  Client app(running.config.socket_path), pedal(running.config.socket_path);
  running.wait_running(app);
  const auto hello = app.hello("ljoss");
  const auto local = pedal.hello("pedald");
  CHECK(std::count(hello["features"].begin(), hello["features"].end(), "live_cross_chain") == 1);
  const auto rig = app.call({{"method", "rig.get"}});
  auto batch = live_gain(0.8, rig, {{"request", 1}, {"permit", live_permit(app, rig)},
                                   {"gesture", 1}, {"sample", 1}, {"begin", true}});
  batch["ops"][0]["chain"] = "guitar";
  auto voice = batch["ops"][0];
  voice["chain"] = "voice";
  batch["ops"].push_back(voice);
  auto invalid = batch;
  invalid["ops"][1].erase("chain");
  CHECK(app.call(invalid)["error"]["code"] == "bad_request");
  invalid["ops"][1]["chain"] = "absent";
  CHECK(app.call(invalid)["error"]["code"] == "unknown_chain");
  invalid["chain"] = "guitar";
  CHECK(app.call(invalid)["error"]["code"] == "bad_request");
  invalid.erase("chain");
  invalid.erase("live");
  CHECK(app.call(invalid)["error"]["code"] == "bad_request");

  REQUIRE(app.call(batch)["status"] == "queued");
  auto physical = live_gain(0.2, rig, {{"request", 1}, {"physical", true}});
  physical["chain"] = "voice";
  REQUIRE(pedal.call(physical)["status"] == "queued");
  const auto missed = terminal_outcome(pedal, hello, 1);
  CHECK(missed["status"] == "superseded");
  CHECK_FALSE(missed.contains("changes"));
  const auto moved = terminal_outcome(app, local, 1);
  REQUIRE(moved["status"] == "applied");
  CHECK(moved["change"]["chain"] == "voice");
  CHECK(observed_gain(app) == doctest::Approx(0.5));

  const auto current = app.call({{"method", "rig.get"}});
  auto continuation = batch;
  continuation["ops"].erase(1);
  continuation["live"].update({{"request", 2}, {"sample", 2}, {"begin", false},
                                {"permit", live_permit(app, current)}});
  CHECK(app.call(continuation)["error"]["code"] == "superseded");
  batch["live"].update({{"request", 3}, {"gesture", 2}, {"permit", live_permit(app, current)}});
  REQUIRE(app.call(batch)["status"] == "queued");
  const auto reload = pedal.call({{"method", "rig.load"}, {"rig", "clean.json"}});
  REQUIRE(reload["ok"] == true);
  CHECK(reload["load_id"] != rig["load_id"]);
  const auto stale = terminal_outcome(pedal, hello, 3);
  CHECK(stale["status"] == "stale_load");
  CHECK_FALSE(stale.contains("changes"));
  CHECK(observed_gain(app) == doctest::Approx(0.5));
}

TEST_CASE("guarded parameter batch: a fan-out macro is one document effect")
{
  Running running([](Config& config, const std::filesystem::path& root) {
    config.rig = (root / "macros.json").string();
  });
  Client app(running.config.socket_path);
  running.wait_running(app);
  const auto hello = app.hello("rigpa");
  const auto rig = app.call({{"method", "rig.get"}});
  const auto permit = live_permit(app, rig);
  const auto reply = app.call({{"method", "rig.patch"}, {"if_load", rig["load_id"]},
                               {"ops", {{{"op", "set_param"}, {"element", "dly"}, {"param", "mix"}, {"value", 0.35}}}},
                               {"live", {{"request", 1}, {"permit", permit}, {"gesture", 1}, {"sample", 1}, {"begin", true}}}});
  REQUIRE(reply["status"] == "queued");
  const auto adopted = terminal_outcome(app, hello, 1);
  REQUIRE(adopted["status"] == "applied");
  CHECK_FALSE(adopted.contains("changes"));
  CHECK(adopted["change"]["param"] == "mix");
  CHECK(adopted["change"]["value"].get<double>() == doctest::Approx(0.35));
}

TEST_CASE("live handoff: expiry and rig reactivation fence edits already in the renderer queue")
{
  Running running([](Config& config, const std::filesystem::path&) {
    config.warm_test_pace_us = 300000;
    config.retain_edit_outcomes = true;
  });
  Client app(running.config.socket_path);
  Client pedal(running.config.socket_path);
  running.wait_running(app);
  const auto hello = app.hello("ljoss");
  const auto rig = app.call({{"method", "rig.get"}});
  REQUIRE(pedal.call({{"method", "rig.edit.bind"}, {"engine_run_id", hello["engine_run_id"]},
                      {"if_load", rig["load_id"]}, {"seq", rig["seq"]},
                      {"preset_id", "preset"}})["ok"] == true);
  const auto short_permit = live_permit(app, rig, 100);
  const auto expiring =
    live_gain(0.7, rig, {{"request", 1}, {"permit", short_permit}, {"gesture", 1}, {"sample", 1}, {"begin", true}});
  REQUIRE(app.call(expiring)["status"] == "queued");
  const auto expired = terminal_outcome(pedal, hello, 1);
  CHECK(expired["status"] == "expired");
  CHECK_FALSE(expired.contains("change"));
  CHECK(observed_gain(app) == doctest::Approx(0.5));

  auto old = expiring;
  old["live"].update({{"request", 2}, {"permit", live_permit(app, rig)}, {"gesture", 2}});
  REQUIRE(app.call(old)["status"] == "queued");
  const auto reload = pedal.call({{"method", "rig.load"}, {"rig", "clean.json"}});
  REQUIRE(reload["ok"] == true);
  CHECK(reload["load_id"] != rig["load_id"]);
  CHECK(terminal_outcome(pedal, hello, 2)["status"] == "stale_load");
  CHECK(observed_gain(app) == doctest::Approx(0.5));
  const auto replay = pedal.call({{"method", "rig.edit.read"}, {"engine_run_id", hello["engine_run_id"]}});
  REQUIRE(replay["ok"] == true);
  CHECK(replay["head"] == 0);
  CHECK(replay["records"].empty());
}

TEST_CASE("live handoff: an old cursor reports a gap when an outcome is no longer retained")
{
  Running running;
  Client pedal(running.config.socket_path);
  running.wait_running(pedal);
  const auto hello = pedal.hello("pedald");
  const auto rig = pedal.call({{"method", "rig.get"}});
  constexpr unsigned count = 257;
  for (unsigned request = 1; request <= count; ++request)
  {
    const auto edit = live_gain(0.2, rig, {{"request", request}, {"physical", true}});
    REQUIRE(pedal.call(edit)["status"] == "queued");
    if (request % 16 == 0 || request == count)
      REQUIRE(terminal_outcome(pedal, hello, request)["cursor"] == request);
  }

  const auto missed = pedal.call({{"method", "rig.live.outcomes"}, {"engine_run_id", hello["engine_run_id"]},
                                  {"after", 0}});
  CHECK(missed["error"]["code"] == "outcome_gap");
  const auto too_old = pedal.call(live_gain(0.7, rig, {{"request", 1}, {"physical", true}}));
  CHECK(too_old["error"]["code"] == "outcome_unknown");
  CHECK(observed_gain(pedal) == doctest::Approx(0.2));
  CHECK(pedal.call({{"method", "rig.get"}})["outcome_cursor"] == count);
}

TEST_CASE("events: mute, state and assets")
{
  Running running;
  Client viewer(running.config.socket_path);
  Client actor(running.config.socket_path);
  running.wait_running(viewer);
  viewer.hello("viewer");
  actor.hello("pedald");
  REQUIRE(viewer.call({{"method", "engine.subscribe"}, {"events", {"state", "assets"}}})["ok"] == true);

  // A state subscriber starts from the state as it is.
  const auto initial = viewer.wait_event("engine.state");
  REQUIRE_FALSE(initial.is_null());
  CHECK(initial["state"] == "running");
  CHECK(initial["name"] == "Clean");
  CHECK(initial["mute"] == false);
  CHECK_FALSE(initial.contains("blocks")); // nothing that moves every block

  REQUIRE(actor.call({{"method", "engine.mute"}, {"mute", true}, {"tag", "panel"}})["ok"] == true);
  const auto muted = viewer.wait_event("engine.mute");
  REQUIRE_FALSE(muted.is_null());
  CHECK(muted["mute"] == true);
  CHECK(muted["origin"]["tag"] == "panel");
  const auto changed = viewer.wait_event("engine.state", 2000);
  REQUIRE_FALSE(changed.is_null());
  CHECK(changed["mute"] == true);

  REQUIRE(actor.call({{"method", "engine.panic"}})["ok"] == true);
  const auto panic = viewer.wait_event("engine.mute");
  REQUIRE_FALSE(panic.is_null());
  CHECK(panic["panic"] == true);

  // Nothing moved, so nothing more is sent: state is a change, not a heartbeat.
  REQUIRE(actor.call({{"method", "engine.mute"}, {"mute", true}})["ok"] == true);
  viewer.drain(350);
  viewer.take("engine.mute");
  CHECK(viewer.take("engine.state").empty());

  REQUIRE(actor.call({{"method", "engine.assets"}, {"refresh", true}})["ok"] == true);
  const auto assets = viewer.wait_event("engine.assets");
  REQUIRE_FALSE(assets.is_null());
  CHECK(assets.contains("models"));
  CHECK(assets["origin"]["client"] == "pedald");
}

TEST_CASE("events: rig.replaced on apply, documents false, and a warm and a cold switch")
{
  Running running([](Config& config, const std::filesystem::path&) {
    config.warm_cpus = {0};
    config.warm_priority = 0;
  });
  Client viewer(running.config.socket_path);
  Client slim(running.config.socket_path);
  Client actor(running.config.socket_path);
  running.wait_running(viewer);
  viewer.hello("viewer");
  slim.hello("light");
  actor.hello("pedald");
  REQUIRE(viewer.call({{"method", "engine.subscribe"}, {"events", {"rig"}}})["ok"] == true);
  REQUIRE(slim.call({{"method", "engine.subscribe"}, {"events", {"rig"}}, {"documents", false}})["ok"] == true);

  const auto applied = actor.call({{"method", "rig.apply"}, {"document", nlohmann::json::parse(gain_rig("Applied", 0.9))}});
  REQUIRE_MESSAGE(applied["ok"] == true, applied.dump());
  const auto replaced = viewer.wait_event("rig.replaced");
  REQUIRE_FALSE(replaced.is_null());
  CHECK(replaced["why"] == "apply");
  CHECK(replaced["source"] == "applied");
  CHECK(replaced.contains("document"));
  const auto light = slim.wait_event("rig.replaced");
  REQUIRE_FALSE(light.is_null());
  CHECK(light["name"] == "Applied");
  CHECK_FALSE(light.contains("document"));

  // A cold switch: nothing is warm.
  const auto cold = actor.call({{"method", "rig.switch"}, {"rig", "crunch.json"}, {"tag", "footswitch:81"}});
  REQUIRE_MESSAGE(cold["ok"] == true, cold.dump());
  CHECK(cold["switched"] == "cold");
  const auto cold_event = viewer.wait_event("rig.replaced");
  REQUIRE_FALSE(cold_event.is_null());
  CHECK(cold_event["why"] == "switch");
  CHECK(cold_event["name"] == "Crunch");
  CHECK(cold_event["origin"]["tag"] == "footswitch:81");

  // A warm one: the handover changes the running document without a publish.
  REQUIRE(actor.call({{"method", "rig.warm"}, {"rig", "clean.json"}})["ok"] == true);
  const auto deadline = std::chrono::steady_clock::now() + kWaitBudget;
  bool warm = false;
  while (!warm && std::chrono::steady_clock::now() < deadline)
  {
    const auto status = actor.call({{"method", "engine.status"}});
    for (const auto& entry : status["status"]["warm"]["set"])
      warm = warm || (entry["state"] == "warm" && entry["blocks"].get<uint64_t>() > 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  REQUIRE(warm);
  const auto warm_switch = actor.call({{"method", "rig.switch"}, {"rig", "clean.json"}, {"tag", "footswitch:80"}});
  REQUIRE_MESSAGE(warm_switch["ok"] == true, warm_switch.dump());
  CHECK(warm_switch["switched"] == "warm");
  const auto warm_event = viewer.wait_event("rig.replaced");
  REQUIRE_FALSE(warm_event.is_null());
  CHECK(warm_event["why"] == "switch");
  CHECK(warm_event["name"] == "Clean");
  CHECK(warm_event["origin"]["tag"] == "footswitch:80");
  CHECK(warm_event["seq"] == warm_switch["seq"]);
}

TEST_CASE("guarded recall checks preset identity and the actual warm candidate")
{
  Running running([](Config& config, const std::filesystem::path& root) {
    config.retain_edit_outcomes = true;
    config.warm_cpus = {0};
    config.warm_priority = 0;
    auto clean = nlohmann::json::parse(gain_rig("Clean", 0.5));
    clean["meta"] = {{"library_key", "old-preset"}};
    write_file(root / "clean.json", clean.dump());
    auto renamed = clean;
    renamed["name"] = "Renamed";
    write_file(root / "renamed.json", renamed.dump());
  });
  Client app(running.config.socket_path), pedal(running.config.socket_path);
  running.wait_running(app);
  const auto hello = app.hello("ljoss");
  const auto local = pedal.hello("pedald");
  const auto run = hello["engine_run_id"];
  const auto active = app.call({{"method", "rig.get"}});
  REQUIRE(pedal.call({{"method", "rig.edit.bind"}, {"engine_run_id", run}, {"if_load", active["load_id"]},
                      {"seq", active["seq"]}, {"preset_id", "old-preset:shape"}})["ok"] == true);
  REQUIRE(app.call(live_gain(0.7, active, {{"request", 1}, {"gesture", 1}, {"sample", 1},
                                        {"begin", true}, {"permit", live_permit(app, active)}}))["status"] == "queued");
  REQUIRE(terminal_outcome(pedal, hello, 1)["status"] == "applied");
  REQUIRE(pedal.call(live_gain(0.9, active, {{"request", 1}, {"physical", true}}))["status"] == "queued");
  REQUIRE(terminal_outcome(app, local, 1)["status"] == "applied");

  REQUIRE(pedal.call({{"method", "rig.warm"}, {"rig", "crunch.json"}})["ok"] == true);
  const auto deadline = std::chrono::steady_clock::now() + kWaitBudget;
  bool warmed = false;
  while (!warmed && std::chrono::steady_clock::now() < deadline)
  {
    const auto status = pedal.call({{"method", "engine.status"}});
    for (const auto& entry : status["status"]["warm"]["set"])
      warmed = warmed || (entry["state"] == "warm" && entry["blocks"].get<uint64_t>() > 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  REQUIRE(warmed);
  const auto guard = nlohmann::json{{"engine_run_id", run}, {"identity_key", "library_key"}};
  auto recall = nlohmann::json{{"method", "rig.switch"}, {"rig", "crunch.json"}, {"edit_recall", guard}};
  const auto away = pedal.call(recall);
  REQUIRE_MESSAGE(away["switched"] == "warm", away.dump());
  recall["rig"] = "clean.json";
  CHECK(pedal.call(recall)["error"]["code"] == "edit_recovery_pending");
  auto renamed = recall;
  renamed.update({{"method", "rig.load"}, {"rig", "renamed.json"}});
  CHECK(pedal.call(renamed)["error"]["code"] == "edit_recovery_pending");
  CHECK(pedal.call({{"method", "rig.get"}})["load_id"] == away["load_id"]);

  // Once the preset commit is covered, the retained performance plan is still an older
  // playback projection. Only the checked stored version can make it to the next load.
  auto clean = nlohmann::json::parse(gain_rig("Clean", 0.7));
  clean["meta"] = {{"library_key", "old-preset"}};
  write_file(std::filesystem::path(running.config.rigs_root) / "clean.json", clean.dump());
  REQUIRE(pedal.call({{"method", "rig.edit.ack"}, {"engine_run_id", run}, {"through", 1}})["acknowledged"] == 1);
  const auto back = pedal.call(recall);
  REQUIRE_MESSAGE(back["switched"] == "cold", back.dump());
  CHECK(back["load_id"] != active["load_id"]);
  CHECK(observed_gain(app) == doctest::Approx(0.7));
}

TEST_CASE("events: a connection that never subscribed hears only its replies, and unsubscribe stops them")
{
  Running running;
  Client quiet(running.config.socket_path);
  Client listener(running.config.socket_path);
  Client actor(running.config.socket_path);
  running.wait_running(quiet);
  REQUIRE(listener.call({{"method", "engine.subscribe"}})["ok"] == true);

  for (int i = 0; i < 5; ++i)
    REQUIRE(actor.call(set_gain(0.1 * (i + 1)))["ok"] == true);
  REQUIRE(actor.call({{"method", "rig.load"}, {"rig", "crunch.json"}})["ok"] == true);
  REQUIRE(actor.call({{"method", "engine.mute"}, {"mute", true}})["ok"] == true);

  // The quiet connection asks something and gets exactly its reply, then nothing at all.
  REQUIRE(quiet.call({{"method", "engine.hello"}})["ok"] == true);
  quiet.drain(300);
  CHECK(quiet.events.empty());

  listener.drain(200);
  CHECK_FALSE(listener.events.empty());
  REQUIRE(listener.call({{"method", "engine.unsubscribe"}})["subscribed"].empty());
  listener.drain(150);
  listener.events.clear();
  REQUIRE(actor.call({{"method", "rig.load"}, {"rig", "clean.json"}})["ok"] == true);
  listener.drain(300);
  CHECK(listener.events.empty());
}

TEST_CASE("events: a reader that stops reading is bounded, then resynchronised")
{
  // A send buffer as small as the document, so what the kernel will hold doesn't hide the bound.
  Running running([](Config& config, const std::filesystem::path&) { config.local_send_buffer_bytes = 32 * 1024; });
  // A small receive buffer, so the daemon's side fills quickly when this client does not read.
  Client slow(running.config.socket_path, 4096);
  Client actor(running.config.socket_path);
  running.wait_running(actor);
  REQUIRE(slow.call({{"method", "engine.subscribe"}, {"events", {"rig"}}})["ok"] == true);

  // Each replacement carries a whole document; this many is well past 256 KiB of them.
  const std::string padding(4000, 'x');
  for (int i = 0; i < 160; ++i)
  {
    nlohmann::json document = nlohmann::json::parse(gain_rig("Big", 0.5 + (i % 2) * 0.1));
    document["meta"] = {{"padding", padding}, {"i", i}};
    REQUIRE(actor.call({{"method", "rig.apply"}, {"document", document}})["ok"] == true);
  }
  // The daemon is still answering everyone else promptly.
  const auto status = actor.call({{"method", "engine.status"}});
  REQUIRE(status["ok"] == true);

  // Now read: some replacements, then a resync, then the stream again.
  bool resynced = false;
  int replaced_after = 0;
  int replaced_before = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline)
  {
    const auto message = slow.receive(200);
    if (message.is_null())
    {
      if (resynced)
        break;
      continue;
    }
    if (message["event"] == "resync")
      resynced = true;
    else if (message["event"] == "rig.replaced")
      (resynced ? replaced_after : replaced_before) += 1;
  }
  CHECK(resynced);
  CHECK(replaced_before < 160); // some were dropped rather than held
  CHECK(replaced_before > 0);

  // After the resync, events flow again.
  REQUIRE(actor.call({{"method", "rig.load"}, {"rig", "crunch.json"}})["ok"] == true);
  CHECK_FALSE(slow.wait_event("rig.replaced").is_null());
}

TEST_CASE("a macro addressed by its node id ramps, as by element")
{
  Running running([](Config& config, const std::filesystem::path& root) { config.rig = (root / "macros.json").string(); });
  Client actor(running.config.socket_path);
  running.wait_running(actor);
  Client viewer(running.config.socket_path);
  REQUIRE(viewer.call({{"method", "engine.subscribe"}, {"events", {"params", "rig"}}, {"min_interval_ms", 0}})["ok"] == true);

  std::string macro_node;
  const auto before = actor.call({{"method", "rig.get"}});
  for (const auto& node : before["document"]["chains"][0]["nodes"])
    if (node.value("element", "") == "dly")
      macro_node = node["id"].get<std::string>();
  REQUIRE_FALSE(macro_node.empty());

  const auto reply = actor.call(
    {{"method", "rig.patch"}, {"ops", {{{"op", "set_param"}, {"node", macro_node}, {"param", "mix"}, {"value", 0.25}}}}});
  REQUIRE(reply["ok"] == true);
  CHECK(reply["kind"] == "smooth");

  const auto params = viewer.wait_event("rig.params");
  REQUIRE_FALSE(params.is_null());
  CHECK(params["values"][0]["node"] == macro_node);
  CHECK(params["values"][0]["address"]["node"] == macro_node);
  CHECK(params["values"][0]["seq"].get<uint64_t>() > before["seq"].get<uint64_t>());

  // Recorded on the macro, so a later structural edit doesn't revert it.
  bool recorded = false;
  const auto after = actor.call({{"method", "rig.get"}});
  for (const auto& node : after["document"]["chains"][0]["nodes"])
    if (node["id"] == macro_node)
      recorded = node["mix"] == 0.25;
  CHECK(recorded);

  // A parameter the macro doesn't have is still the structural path's to refuse.
  const auto wrong = actor.call(
    {{"method", "rig.patch"}, {"ops", {{{"op", "set_param"}, {"node", macro_node}, {"param", "nonsense"}, {"value", 1}}}}});
  CHECK(wrong["ok"] == false);
}

TEST_CASE("a large reply over the local socket arrives whole")
{
  // Larger than the kernel's default send buffer (208 KiB), which used to close the connection.
  const std::string padding(300 * 1024, 'x');
  Running running([&padding](Config& config, const std::filesystem::path& root) {
    nlohmann::json document = nlohmann::json::parse(gain_rig("Big", 0.5));
    document["meta"] = {{"padding", padding}};
    write_file(root / "big.json", document.dump());
    config.rig = (root / "big.json").string();
  });
  Client client(running.config.socket_path);
  running.wait_running(client);
  const auto reply = client.call({{"method", "rig.get"}});
  REQUIRE(reply["ok"] == true);
  CHECK(reply["document"]["meta"]["padding"].get<std::string>().size() == padding.size());
}

TEST_CASE("a reply or event too large for the socket is refused in words, and the connection stays")
{
  if (platform::local_transport_is_stream)
    return; // a stream has no datagram limit, and this is the case it never reaches

  const std::string padding(64 * 1024, 'x');
  Running running([](Config& config, const std::filesystem::path&) { config.local_send_buffer_bytes = 16 * 1024; });
  Client client(running.config.socket_path);
  running.wait_running(client);
  Client viewer(running.config.socket_path);
  REQUIRE(viewer.call({{"method", "engine.subscribe"}, {"events", {"rig"}}})["ok"] == true);

  nlohmann::json document = nlohmann::json::parse(gain_rig("Big", 0.5));
  document["meta"] = {{"padding", padding}};
  REQUIRE(client.call({{"method", "rig.apply"}, {"document", document}})["ok"] == true);

  // The event couldn't fit: the subscriber is told it missed something.
  CHECK_FALSE(viewer.wait_event("resync").is_null());

  // The reply can't fit: it says so, under the request's id (call() matches it), and carries on.
  const auto reply = client.call({{"method", "rig.get"}});
  CHECK(reply["ok"] == false);
  CHECK(reply["error"]["code"] == "reply_too_large");
  CHECK(client.call({{"method", "engine.status"}})["ok"] == true);
}
