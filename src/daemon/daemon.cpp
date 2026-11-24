// namchaind: the reference daemon (plan.md §8.2) and the control thread of docs/rig-pipeline.md.
//
// Platform note: the control transport wants "block in one poll set", and signalfd, accept4 and a
// Unix SOCK_SEQPACKET listener are the Linux spelling of it. The four places that spelling shows
// through go via namchain/daemon/platform.h, so this file stays one implementation rather than two
// interleaved by preprocessor. Ports beyond Linux and macOS need that header, not this one.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#if defined(__linux__) || defined(__APPLE__)

#include "namchain/daemon/daemon.h"

#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <utility>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <set>
#include <system_error>

#include <json.hpp>

#include "namchain/daemon/platform.h"
#include "namchain/graph/carry.h"
#include "namchain/graph/macro.h"
#include "namchain/graph/rig.h"
#include "namchain/graph/patch.h"
#include "namchain/pcm.h"
#include "namchain/rt/scheduling.h"
#include "namchain/rt_check.h"
#include "namchain/version.h"

namespace namchain
{
namespace daemon
{
namespace
{

/// Every plan gets its own arena; 1 MiB is what the soak compiles any sane rig out of, and a rig
/// that needs more gets "arena exhausted" rather than a silently truncated graph.
constexpr std::size_t kArenaBytes = 1u << 20;

/// \brief \p N probes, each made with \p mode.
///
/// `std::array::fill` would be the obvious way and cannot be used: it assigns, and a Probe holds
/// atomics, so it is movable but deliberately not copy-assignable. Constructing each element in place
/// is the only way to give the whole array a publish mode, and the mode has to be a construction-time
/// decision anyway -- it is read in the per-sample fold.
template <std::size_t N>
std::array<level::Probe, N> probe_array(level::Probe::Publish mode)
{
  return [&]<std::size_t... I>(std::index_sequence<I...>) {
    (void)sizeof...(I);
    return std::array<level::Probe, N>{((void)I, level::Probe(mode))...};
  }(std::make_index_sequence<N>{});
}

/// \brief The catch-up thread's stage, as `catch_up.progress` spells it: written by that thread as a
/// pointer to one of these literals, so the control thread's read cannot allocate and cannot see a
/// half-built string. Index 0 is idle, and no job ever writes it.
constexpr const char* kCatchUpProgress[] = {"idle", "filling", "replaying", "mirroring", "done"};

/// \brief Why the fill loop stopped, as `catch_up.fill` spells it. `need_met` is the only one that
/// leaves a replay possible; `drained_head` is the ring emptied without a window that covers.
constexpr const char* kCatchUpFill[] = {"none", "need_met", "drained_head", "deadline", "unarmed", "quit"};

/// \brief Whether this peer's messages carry a length prefix rather than being one datagram each.
///
/// A TCP peer always does: a stream has no message boundaries of its own. A local peer does only
/// where the local socket is a stream too, which is everywhere `PF_LOCAL` has no `SOCK_SEQPACKET`
/// (see namchain/daemon/platform.h). The two carry identical bytes inside the envelope, so this is
/// the only thing the rest of the daemon needs to know about the difference.
constexpr bool peer_is_framed(PeerKind peer)
{
  return peer == PeerKind::Remote || platform::local_transport_is_stream;
}

/// One SEQPACKET message. A request names a rig, it does not carry one, so this is generous; a
/// message that fills it is refused rather than truncated into something that parses. The TCP
/// transport has its own cap (\ref Config::tcp_max_message_bytes), because a network peer is a
/// different kind of caller than a local one -- but a size that *is* accepted means the same thing on
/// both, which is why this is a byte count and not a message shape.
constexpr std::size_t kMaxUnixMessageBytes = 256u * 1024;

/// The protocol version this daemon speaks. Incremented when the request/response shape changes.
///
/// 2 added `rig.apply` (a whole document in memory), the document in `rig.get`, the per-chain array in
/// `engine.status`, a `chain` on `rig.patch` and `engine.mute`, and `features`. A version-1 client is
/// still served: every change is additive, and unknown fields are ignored by both sides, so the
/// negotiation accepts anything from 1 up to this (docs/ui-integration-plan.md §1.4).
constexpr int kProtocolVersion = 2;
constexpr int kOldestProtocolVersion = 1;

/// What this daemon can be relied on to do, so a client degrades rather than guesses. Grows as the
/// slices land (docs/ui-integration-plan.md §1.4): a client that does not see "stereo" does not offer
/// a pan control, and one that sees "schema" knows to build its inspector from `engine.schema`.
///
/// `measure_levels` is whether this daemon was started measuring (`Config::levels`). It is a
/// parameter rather than a constant because with the feature off the honest answer is that this
/// daemon does not do it: a client that sees "levels" polls a method that will refuse it, and a
/// client that does not see it has no meters, which is the truth.
nlohmann::json protocol_features(bool measure_levels)
{
  nlohmann::json features = nlohmann::json::array({"multi_chain", "documents", "rig_apply",
                                                   "rig_get_document", "structural_crossfade",
                                                   "smooth_params", "bypass", "guard",
                                                   "per_chain_mute", "schema", "tcp_transport",
                                                   "assets", "record", "local_transitions", "meta",
                                                   "bypass_ramp", "cost", "node_state", "events",
                                                   "client_name", "op_tag", "if_seq"});
  if (measure_levels)
    features.push_back("levels");
  return features;
}

/// The longest recording `engine.record` will make, so a client that forgets to stop one cannot fill
/// the disk with it. An hour of eight channels at 48 kHz is about 5 GB; the WAV format's 4 GiB
/// limit, which the recorder also enforces, is reached first on an interface that wide.
constexpr double kMaxRecordSeconds = 3600.0;
constexpr double kDefaultRecordSeconds = 600.0;

/// A recording's name: one plain path component, so it can only ever name a directory directly under
/// Config::record_dir. Letters, digits, '.', '_' and '-', not starting with '.', at most 64.
bool valid_recording_name(const std::string& name)
{
  if (name.empty() || name.size() > 64 || name[0] == '.')
    return false;
  for (char c : name)
  {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
                    c == '_' || c == '-';
    if (!ok)
      return false;
  }
  return true;
}

bool parse_stream_target(const std::string& spec, std::string& host, uint16_t& port)
{
  const std::size_t colon = spec.rfind(':');
  if (colon == std::string::npos || colon == 0 || colon + 1 >= spec.size())
    return false;
  std::string h = spec.substr(0, colon);
  if (h.size() >= 2 && h.front() == '[' && h.back() == ']')
    h = h.substr(1, h.size() - 2);
  if (h.empty())
    return false;
  const std::string p = spec.substr(colon + 1);
  for (char c : p)
  {
    if (c < '0' || c > '9')
      return false;
  }
  const unsigned long val = std::strtoul(p.c_str(), nullptr, 10);
  if (val == 0 || val > 65535)
    return false;
  host = std::move(h);
  port = static_cast<uint16_t>(val);
  return true;
}

std::string utc_now_iso8601()
{
  const std::time_t now = std::time(nullptr);
  std::tm parts{};
  gmtime_r(&now, &parts);
  char text[32];
  std::strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%SZ", &parts);
  return text;
}

/// One parameter as `engine.schema` reports it. One shape for the node's own parameters and for the
/// per-port ones, so a client builds a control the same way wherever it is addressed.
///
/// A parameter whose choices live in the asset registry (`options_from: "models"` / `"irs"`) is
/// resolved here rather than left for the client to join: the app gets a palette from one call, and
/// the answer cannot disagree with `engine.assets` because it is the same scan (slice D2).
nlohmann::json param_schema(const render::ParamDesc& param, const assets::Registry& registry)
{
  nlohmann::json p;
  p["id"] = param.id;
  p["name"] = param.name == nullptr ? param.id : param.name;
  switch (param.kind)
  {
  case render::ParamKind::Number: p["kind"] = "number"; break;
  case render::ParamKind::Option: p["kind"] = "option"; break;
  case render::ParamKind::Flag: p["kind"] = "flag"; break;
  }
  p["unit"] = param.unit == nullptr ? nlohmann::json(nullptr) : nlohmann::json(param.unit);
  // A required parameter, and one of a `one_of` group, have no default: publishing the zero they
  // happen to be stored with would be a value no node could be built from.
  p["default"] = (param.required || param.one_of != nullptr) ? nlohmann::json(nullptr)
                                                            : nlohmann::json(param.default_value);
  p["min"] = param.has_min ? nlohmann::json(param.min) : nlohmann::json(nullptr);
  p["min_inclusive"] = param.min_inclusive;
  p["max"] = param.has_max ? nlohmann::json(param.max) : nlohmann::json(nullptr);
  p["max_inclusive"] = param.max_inclusive;
  p["step"] = param.step > 0.0 ? nlohmann::json(param.step) : nlohmann::json(nullptr);
  p["snap"] = param.snap;
  p["scale"] = param.scale == render::ParamScale::Log ? "log" : "linear";
  p["rampable"] = param.rampable;
  p["patchable"] = param.patchable;
  p["hidden"] = param.hidden;
  p["required"] = param.required;
  p["one_of"] = param.one_of == nullptr ? nlohmann::json(nullptr) : nlohmann::json(param.one_of);
  p["one_of_required"] = param.one_of_required;
  p["options_from"] = param.options_from == nullptr ? nlohmann::json(nullptr) : nlohmann::json(param.options_from);

  assets::Kind kind = assets::Kind::Model;
  const bool from_registry = assets::kind_from_options_from(param.options_from, kind);
  if (param.options != nullptr)
  {
    nlohmann::json options = nlohmann::json::array();
    for (int o = 0; o < param.option_count; ++o)
      options.push_back({{"value", param.options[o].value}, {"label", param.options[o].label}});
    p["options"] = std::move(options);
  }
  else if (from_registry)
  {
    // The value is the registry id -- what a document names, and what a network client is allowed to
    // name. The label is the id too: prettifying "tweed/deluxe" into "Deluxe" is presentation, and
    // presentation is the app's job (docs/ui-integration-plan.md §1.9). An empty library is an empty
    // list, which is a true answer a client can show as "no models installed".
    nlohmann::json options = nlohmann::json::array();
    for (const assets::Asset* asset : registry.of_kind(kind))
      options.push_back({{"value", asset->id}, {"label", asset->id}});
    p["options"] = std::move(options);
  }
  else
  {
    p["options"] = nlohmann::json(nullptr);
  }
  return p;
}

/// One asset as `engine.assets` reports it.
nlohmann::json asset_json(const assets::Asset& asset)
{
  nlohmann::json entry;
  entry["id"] = asset.id;
  entry["relative"] = asset.relative;
  entry["path"] = asset.path;
  entry["name"] = asset.name;
  entry["group"] = asset.group;
  entry["kind"] = assets::kind_name(asset.kind);
  entry["size"] = asset.size;
  entry["mtime"] = asset.mtime;
  // Null rather than 0 for "the file did not say": a palette showing 0 Hz would be showing a lie,
  // and a client that wants a number can test for null once.
  entry["sample_rate"] = asset.sample_rate > 0.0 ? nlohmann::json(asset.sample_rate) : nlohmann::json(nullptr);
  entry["frames"] = asset.frames == 0 ? nlohmann::json(nullptr) : nlohmann::json(asset.frames);
  entry["architecture"] = asset.architecture.empty() ? nlohmann::json(nullptr)
                                                     : nlohmann::json(asset.architecture);
  return entry;
}

/// One library root as the scan found it.
nlohmann::json root_json(const assets::Root& root)
{
  nlohmann::json entry;
  entry["path"] = root.path;
  entry["readable"] = root.readable;
  entry["error"] = root.error.empty() ? nlohmann::json(nullptr) : nlohmann::json(root.error);
  entry["count"] = root.count;
  return entry;
}

/// The transform names `engine.schema` publishes, so the param map is legible to a client that wants
/// to know what a macro parameter actually drives.
const char* transform_name(graph::Transform transform)
{
  switch (transform)
  {
  case graph::Transform::Direct: return "direct";
  case graph::Transform::DbToLinear: return "db_to_linear";
  case graph::Transform::LinearToDb: return "linear_to_db";
  case graph::Transform::OneMinus: return "one_minus";
  case graph::Transform::ScaleBy: return "scale_by";
  }
  return "direct";
}

/// \brief One macro as `engine.schema` reports it.
///
/// The same fields as a node type -- so a palette lists both from one array and tells them apart by
/// `kind` -- plus two a primitive has no need for: the `roles` a client can address with
/// `element` + `role`, and, on each parameter, the `targets` it drives. Publishing the targets is not
/// required to use the API, but it is what makes "why did my knob move two nodes" answerable from the
/// daemon rather than from the source.
nlohmann::json macro_type_schema(const graph::MacroType& macro, const assets::Registry& registry)
{
  nlohmann::json entry;
  entry["id"] = macro.id;
  entry["kind"] = "macro";
  entry["name"] = macro.name;
  entry["category"] = macro.category;
  entry["inputs"] = macro.inputs;
  entry["outputs"] = macro.outputs;
  entry["channels"] = 1;
  entry["stereo"] = false;
  entry["bypass"] = macro.bypass == graph::MacroBypass::AllRolesCarry ? "roles" : "crossfade";

  nlohmann::json roles = nlohmann::json::array();
  for (int i = 0; i < macro.node_count; ++i)
    roles.push_back({{"role", macro.nodes[i].role}, {"type", macro.nodes[i].type}});
  entry["roles"] = std::move(roles);

  nlohmann::json params = nlohmann::json::array();
  for (int i = 0; i < macro.param_count; ++i)
  {
    nlohmann::json param = param_schema(macro.params[i].desc, registry);
    nlohmann::json targets = nlohmann::json::array();
    for (int t = 0; t < macro.params[i].target_count; ++t)
    {
      const graph::MacroTarget& target = macro.params[i].targets[t];
      targets.push_back({{"role", target.role},
                         {"param", target.param},
                         {"transform", transform_name(target.transform)},
                         {"scale", target.scale}});
    }
    param["targets"] = std::move(targets);
    params.push_back(std::move(param));
  }
  entry["params"] = std::move(params);
  return entry;
}

/// One node type as `engine.schema` reports it: what a palette offers and what an inspector lays out.
///
/// Every parameter carries its kind, unit, default, bounds (with inclusive/exclusive made explicit),
/// step and whether it can be ramped -- the catalogue a client would otherwise have to guess at, and
/// the thing that makes "the knob does nothing" impossible rather than merely unlikely
/// (docs/ui-integration-plan.md §1.4).
nlohmann::json node_type_schema(const render::NodeType& type, const assets::Registry& registry)
{
  nlohmann::json entry;
  entry["id"] = type.id;
  entry["name"] = type.name == nullptr ? type.id : type.name;
  entry["category"] = type.category == nullptr ? "utility" : type.category;
  entry["kind"] = "primitive";

  nlohmann::json in_ports = nlohmann::json::array();
  for (int i = 0; i < type.inputs; ++i)
  {
    // An unconnected input is legal and is bound to silence, which is what makes a dry lane a matter
    // of not wiring it rather than of wiring a special node.
    in_ports.push_back({{"name", "in" + std::to_string(i)}, {"channels", type.channels}, {"optional", true}});
  }
  nlohmann::json out_ports = nlohmann::json::array();
  for (int i = 0; i < type.outputs; ++i)
    out_ports.push_back({{"name", "out" + std::to_string(i)}, {"channels", type.channels}, {"optional", false}});
  entry["ports"] = {{"in", std::move(in_ports)}, {"out", std::move(out_ports)}};

  if (type.arity_param != nullptr)
  {
    entry["arity"] = {{"param", type.arity_param},
                      {"min", type.min_ports},
                      {"max", type.max_ports},
                      {"default", type.arity_param == std::string("inputs") ? type.inputs : type.outputs}};
  }
  else
  {
    entry["arity"] = nullptr;
  }

  entry["flags"] = {{"stateful", type.create != nullptr},
                    {"has_lookback", false},
                    {"has_tail", false},
                    {"bypassable", type.inputs == 1 && type.outputs == 1},
                    {"block_delay", type.block_delay},
                    // A palette should leave an in_palette:false type out: it is a client's node,
                    // mounted and removed around a view, not a block a player adds to a chain
                    // (docs/schema.md, docs/tuner.md).
                    {"in_palette", type.in_palette}};
  entry["latency_samples"] = 0;
  entry["tail_samples"] = 0;

  nlohmann::json params = nlohmann::json::array();
  for (int i = 0; i < type.param_count; ++i)
    params.push_back(param_schema(type.params[i], registry));
  entry["params"] = std::move(params);

  // Per-port parameters, declared once and addressed with a port. Same shapes as the node's own, so a
  // client builds one control per lane without a naming convention of its own.
  nlohmann::json per_port = nlohmann::json::array();
  for (int i = 0; i < type.per_port_param_count; ++i)
    per_port.push_back(param_schema(type.per_port_params[i], registry));
  entry["per_port_params"] = std::move(per_port);
  return entry;
}


/// \brief Compare a presented secret with the configured one without an early exit.
///
/// `presented == expected` stops at the first wrong byte, and how long it took says how much of the
/// token was right -- which over a LAN is enough to recover it a byte at a time. This folds every byte
/// into one accumulator and checks the length in the same pass, so the work depends only on the
/// token's length, which is not the secret. It is a real comparison, not a substitute for a long
/// token: three guesses per connection is a meaningful bound only if guessing is hopeless.
bool constant_time_equal(const std::string& presented, const std::string& expected)
{
  const std::size_t longest = std::max(presented.size(), expected.size());
  unsigned char difference = presented.size() == expected.size() ? 0u : 1u;
  for (std::size_t i = 0; i < longest; ++i)
  {
    const unsigned char a = i < presented.size() ? static_cast<unsigned char>(presented[i]) : 0u;
    const unsigned char b = i < expected.size() ? static_cast<unsigned char>(expected[i]) : 0u;
    difference = static_cast<unsigned char>(difference | static_cast<unsigned char>(a ^ b));
  }
  return difference == 0u;
}

/// The plan and the document chain a patch resolves against. Passed explicitly rather than reached
/// through the daemon, because resolving an edit is a pure question about what is running.
struct EditContext
{
  const PlanSlot* slot = nullptr;
  const graph::Chain* chain = nullptr;
  std::size_t chain_index = 0;
};

/// \brief One `set_param` op resolved against the live plan: the commands it becomes, and where the
/// value lands in the document.
///
/// Resolved before anything is pushed, so a patch that fails half way through leaves the rig exactly
/// as it was -- which is the rule the structural class already lives by, and there is no reason for
/// the smooth one to be different.
struct ResolvedEdit
{
  std::vector<PlanCommand> commands;
  /// The document node and parameter to record the value against, so `rig.get` and a later
  /// structural edit see what is playing. Empty `document_node` means "not a document parameter":
  /// a per-port setting, or a primitive inside a macro, both of which are runtime state.
  std::string document_node;
  std::string document_param;
  double value = 0.0;
  bool is_text = false;
  std::string text;
};

/// \brief Resolve one smooth-class op, or report that the patch has to go the structural way.
///
/// \param structural true when the op is well formed but cannot be a ramp -- a parameter that is not
/// rampable, an op that is not a `set_param` at all, a target the plan does not have. The structural
/// path then rebuilds the graph from the document, and it is the authority on *why* something is not
/// applicable; producing a second, differently worded complaint here would be worse than none.
/// \param error set only when the op is malformed, or when it addresses a per-port parameter that
/// does not exist -- which has no structural fallback, because a lane is state rather than a graph.
bool resolve_smooth_edit(const EditContext& context, const nlohmann::json& op, ResolvedEdit& edit,
                         bool& structural, std::string& error)
{
  structural = false;
  const PlanSlot* slot = context.slot;
  if (slot == nullptr || slot->plan == nullptr)
  {
    structural = true;
    return false;
  }

  if (!op.is_object() || !op.contains("op") || !op["op"].is_string() ||
      op["op"].get<std::string>() != "set_param")
  {
    structural = true;
    return false;
  }
  if (!op.contains("param") || !op["param"].is_string() || op["param"].get<std::string>().empty())
  {
    structural = true; // let apply_patch say what a set_param needs
    return false;
  }
  const std::string param = op["param"].get<std::string>();

  const bool is_text = op.contains("value") && op["value"].is_string();
  if (!op.contains("value") || !(op["value"].is_number() || op["value"].is_string()))
  {
    structural = true;
    return false;
  }
  const double value = op["value"].is_number() ? op["value"].get<double>() : 0.0;
  if (op["value"].is_number() && !std::isfinite(value))
  {
    error = "'" + param + "' is not finite";
    return false;
  }

  int port = -1;
  if (op.contains("port"))
  {
    if (!op["port"].is_number_integer() || op["port"].get<int>() < 0)
    {
      error = "'port' must be a non-negative integer";
      return false;
    }
    port = op["port"].get<int>();
  }

  const bool has_node = op.contains("node") || op.contains("id");
  std::string element;
  if (op.contains("element"))
  {
    if (!op["element"].is_string() || op["element"].get<std::string>().empty())
    {
      error = "'element' must be a non-empty string";
      return false;
    }
    element = op["element"].get<std::string>();
  }
  std::string role;
  if (op.contains("role"))
  {
    if (!op["role"].is_string() || op["role"].get<std::string>().empty())
    {
      error = "'role' must be a non-empty string";
      return false;
    }
    role = op["role"].get<std::string>();
  }

  const graph::Chain& chain = *context.chain;
  const std::vector<std::string>& node_ids = slot->plan->node_ids();

  // (a) A macro: the macro-level parameter, mapped onto every node it drives. Named by `element` alone,
  //     or by the macro node's own id, which says the same thing: `rig.get` hands a client both, and
  //     the answer should not be a recompile for one and a ramp for the other.
  //     Tried before the plan lookup, because a macro node is not *in* the plan -- it was lowered.
  std::string macro_element = has_node ? std::string() : element;
  if (has_node && role.empty() && port < 0)
  {
    const nlohmann::json& named = op.contains("node") ? op["node"] : op["id"];
    if (named.is_string())
      for (const graph::NodeSpec& spec : chain.graph.nodes)
        if (spec.id == named.get<std::string>() && graph::find_macro_type(spec.type) != nullptr)
          macro_element = spec.element;
  }
  if (!macro_element.empty() && role.empty())
  {
    const std::string& element = macro_element;
    const graph::MacroType* macro = nullptr;
    const graph::NodeSpec* macro_spec = nullptr;
    for (const graph::NodeSpec& spec : chain.graph.nodes)
    {
      if (spec.element != element)
        continue;
      if (const graph::MacroType* candidate = graph::find_macro_type(spec.type))
      {
        macro = candidate;
        macro_spec = &spec;
        break;
      }
    }
    if (macro != nullptr && macro_spec != nullptr)
    {
      const graph::MacroParamDecl* declared = graph::find_macro_param(*macro, param);
      if (declared == nullptr || declared->target_count == 0 || is_text)
      {
        // Not a parameter of this macro, or one the lowering itself consumes (a band count, a slope):
        // both are structural, and apply_patch gives the better message for the first.
        structural = true;
        return false;
      }
      for (int t = 0; t < declared->target_count; ++t)
      {
        const graph::MacroTarget& target = declared->targets[t];
        const int index = slot->plan->node_index_of_role(element, target.role);
        if (index < 0)
        {
          structural = true;
          return false;
        }
        std::size_t node_index = 0;
        uint32_t param_id = 0;
        if (!slot->plan->resolve_param(node_ids[static_cast<std::size_t>(index)], target.param, -1, node_index,
                                       param_id))
        {
          // A target that cannot ramp: the whole edit goes the structural way, because half a macro
          // parameter applied smoothly and half by a rebuild is not a state anybody asked for.
          structural = true;
          return false;
        }
        PlanCommand command;
        command.kind = PlanCommand::Kind::SetParam;
        command.slot = const_cast<PlanSlot*>(slot); // compared on the render thread, never dereferenced
        command.chain = static_cast<uint32_t>(context.chain_index);
        command.generation = slot->generation;
        command.node = static_cast<uint32_t>(node_index);
        command.param = param_id;
        command.value = static_cast<float>(graph::apply_transform(target.transform, value, target.scale));
        edit.commands.push_back(command);
      }
      edit.document_node = macro_spec->id;
      edit.document_param = param;
      edit.value = value;
      return true;
    }
  }

  // (b) A node of the plan, by id or by element (+ role).
  int index = -1;
  if (has_node)
  {
    std::string id;
    if (!op["node"].is_string() && op.contains("node"))
    {
      error = "'node' must be a string";
      return false;
    }
    id = op.contains("node") ? op["node"].get<std::string>() : op["id"].get<std::string>();
    if (id.empty())
    {
      error = "'node' must be a non-empty string";
      return false;
    }
    for (std::size_t i = 0; i < node_ids.size(); ++i)
    {
      if (node_ids[i] == id)
      {
        index = static_cast<int>(i);
        break;
      }
    }
  }
  else if (!element.empty())
  {
    index = slot->plan->node_index_of_role(element, role);
  }
  else
  {
    structural = true; // no address at all: apply_patch says what is missing
    return false;
  }

  if (index < 0)
  {
    // Either an id that is not in the plan (a macro's own id, or a node the plan does not have) or an
    // element that names several nodes. Both are the structural path's to explain: it works on the
    // document, where a macro still exists and where an ambiguous element has a different answer.
    if (port >= 0)
    {
      error = has_node ? "node '" + op["node"].get<std::string>() + "' port " + std::to_string(port) +
                           " has no settable param '" + param + "'"
                       : "element '" + element + "' has no single node to address a port on";
      return false;
    }
    structural = true;
    return false;
  }

  std::size_t node_index = 0;
  uint32_t param_id = 0;
  if (is_text || !slot->plan->resolve_param(node_ids[static_cast<std::size_t>(index)], param, port, node_index,
                                            param_id))
  {
    if (port >= 0 && !is_text)
    {
      // A port-addressed op has no structural fallback: a per-port parameter lives in the node's
      // state, not in the graph, so rewriting the graph could not express it. Falling through would
      // turn "lane 2 does not exist" into "the rig failed to compile", which is a worse answer.
      error = "node '" + node_ids[static_cast<std::size_t>(index)] + "' port " + std::to_string(port) +
              " has no settable param '" + param + "'";
      return false;
    }
    structural = true;
    return false;
  }

  PlanCommand command;
  command.kind = PlanCommand::Kind::SetParam;
  command.slot = const_cast<PlanSlot*>(slot); // compared on the render thread, never dereferenced
  command.chain = static_cast<uint32_t>(context.chain_index);
  command.generation = slot->generation;
  command.node = static_cast<uint32_t>(node_index);
  command.param = param_id;
  command.value = static_cast<float>(value);
  edit.commands.push_back(command);

  // The document is updated for a *document* parameter, and only then: a node the document holds, and
  // a parameter of that node rather than one of its ports. A lowered primitive inside a macro is not
  // in the document at all -- the macro's own parameter is what the document has to say about it --
  // and a per-port setting is runtime state by design (docs/daemon.md §"One document, several
  // chains"). Recording neither is deliberate; guessing a mapping back would be inventing one.
  if (port < 0)
  {
    const std::string& id = node_ids[static_cast<std::size_t>(index)];
    for (const graph::NodeSpec& spec : chain.graph.nodes)
    {
      if (spec.id == id)
      {
        edit.document_node = spec.id;
        edit.document_param = param;
        edit.value = value;
        break;
      }
    }
  }
  return true;
}

/// \brief The first absolute path in \p document, or an empty string.
///
/// A Unix client is the operator -- filesystem permissions already decided who may talk to the daemon
/// -- so an absolute path in a document it applies is the operator's own business. A network client is
/// not, and an absolute path there is an arbitrary-file-read primitive: model, IR and other string
/// parameters name files the daemon will open. Remote documents therefore name assets relative to the
/// rigs root, which is the same boundary a `rig.load` *name* already lives behind.
std::string first_absolute_path(const graph::Document& document)
{
  for (const graph::Chain& chain : document.chains)
  {
    for (const graph::NodeSpec& node : chain.graph.nodes)
    {
      for (const auto& [key, value] : node.strings)
      {
        if (value.size() > 1 && value.front() == '/')
          return value;
      }
    }
  }
  return {};
}

/// \brief The first absolute path among a patch's ops, or an empty string.
///
/// Checked on the *ops* rather than on the patched document on purpose: a remote client may edit a
/// document the operator loaded from a rig file that uses absolute paths, it may just not introduce
/// any of its own. Refusing the whole document would break the legitimate case; refusing only what the
/// client wrote is the rule it can actually satisfy.
std::string first_absolute_path_in_ops(const nlohmann::json& ops)
{
  for (const auto& op : ops)
  {
    if (!op.is_object())
      continue;
    for (const auto& [key, value] : op.items())
    {
      if (!value.is_string())
        continue;
      const std::string text = value.get<std::string>();
      if (text.size() > 1 && text.front() == '/')
        return text;
    }
  }
  return {};
}

/// A node's string parameter, or an empty string when it has none.
std::string string_param(const graph::NodeSpec& node, const char* name)
{
  const auto found = node.strings.find(name);
  return found == node.strings.end() ? std::string() : found->second;
}

/// Whether the cost table trimmed anything.
bool cost_slimmed(const CostOutcome& cost)
{
  for (const CostedNode& node : cost.nodes)
  {
    if (node.slimmed)
      return true;
  }
  return false;
}

/// The models a cost outcome trimmed, in the shape every reply's `slimmed_models` uses (D6). Takes the
/// outcome rather than reading `cost_`, because P8's Lite-first reply reports two of them: the Lite
/// that is standing in and the Full behind it.
nlohmann::json slimmed_models_json(const CostOutcome& cost)
{
  nlohmann::json list = nlohmann::json::array();
  for (const CostedNode& node : cost.nodes)
  {
    if (!node.slimmed)
      continue;
    list.push_back({{"chain", node.chain}, {"node", node.node}, {"element", node.element},
                    {"reference", node.reference}, {"cost", node.cost}, {"row", node.row},
                    {"full_cost", node.cost_full}, {"working_set_bytes", node.working_set_bytes}});
  }
  return list;
}

void delete_plan_slot(void* object)
{
  delete static_cast<PlanSlot*>(object);
}

/// mlockall(MCL_CURRENT), never MCL_FUTURE (§14.10). The soft limit is raised to the hard one first,
/// because on a host whose administrator has already granted a large LimitMEMLOCK the soft limit is
/// the only thing in the way.
bool lock_process_memory()
{
  rlimit limit{};
  if (::getrlimit(RLIMIT_MEMLOCK, &limit) == 0 && limit.rlim_cur != limit.rlim_max)
  {
    limit.rlim_cur = limit.rlim_max;
    ::setrlimit(RLIMIT_MEMLOCK, &limit); // best effort: the hard limit is the administrator's call
  }
  return ::mlockall(MCL_CURRENT) == 0;
}

std::string ok_response(const std::string& id, nlohmann::json body)
{
  body["ok"] = true;
  if (!id.empty())
    body["id"] = id;
  return body.dump();
}

std::string error_response(const std::string& id, const std::string& code, const std::string& message)
{
  nlohmann::json body;
  body["ok"] = false;
  if (!id.empty())
    body["id"] = id;
  body["error"] = {{"code", code}, {"message", message}};
  return body.dump();
}

} // namespace

const char* device_state_name(DeviceState state)
{
  switch (state)
  {
  case DeviceState::Closed:
    return "closed";
  case DeviceState::Running:
    return "running";
  case DeviceState::Lost:
    return "lost";
  }
  return "unknown";
}

Daemon::Daemon(Config config)
  : config_(std::move(config)),
    levels_first_frame_(config_.levels && config_.levels_first_frame),
    levels_publish_period_(config_.levels && config_.levels_publish_period),
    levels_publish_mode_(levels_publish_period_ ? level::Probe::Publish::Period
                                                : level::Probe::Publish::Sample),
    input_levels_(probe_array<kMaxLevelChannels>(levels_publish_mode_)),
    output_levels_(probe_array<kMaxLevelChannels>(levels_publish_mode_)),
    chain_levels_(probe_array<kMaxChains>(levels_publish_mode_)),
    levels_enabled_(config_.levels)
{
}

/// Add every device and chain window to its atomic fields, once per period.
///
/// Called from account_period, which the render loop calls exactly once per period, so this is the
/// single place the render thread writes these probes' atomics when publishing per period. With the
/// sample path it does nothing: those probes were written as they were folded.
void Daemon::publish_level_windows() noexcept
{
  if (!levels_publish_period_)
    return;
  const unsigned capture = active_capture_channels_.load();
  const unsigned playback = active_playback_channels_.load();
  for (unsigned c = 0; c < capture && c < input_levels_.size(); ++c)
    input_levels_[c].publish_window();
  for (unsigned c = 0; c < playback && c < output_levels_.size(); ++c)
    output_levels_[c].publish_window();
  const DocRuntime& active = active_document();
  for (int c = 0; c < active.chain_count.load(std::memory_order_relaxed) &&
                  c < static_cast<int>(chain_levels_.size());
       ++c)
    chain_levels_[static_cast<std::size_t>(c)].publish_window();
}

Daemon::~Daemon()
{
  stop();
}

void Daemon::request_stop()
{
  stop_requested_.store(true);
}

bool Daemon::setup_signals(std::string& error)
{
  sigset_t mask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGTERM);
  sigaddset(&mask, SIGINT);
  sigaddset(&mask, SIGHUP);

  // Blocked before the render thread exists, so every thread inherits the block and the reader is
  // the only consumer. Blocking after the thread started would leave a window where the default
  // disposition killed the process. The old mask is kept and restored by stop().
  if (::pthread_sigmask(SIG_BLOCK, &mask, &previous_mask_) != 0)
  {
    error = std::string("pthread_sigmask: ") + std::strerror(errno);
    return false;
  }
  mask_saved_ = true;
  const int fd = platform::open_signal_reader(mask, error);
  if (fd < 0)
    return false;
  signal_fd_ = fd;
  return true;
}

bool Daemon::bind_socket(std::string& error)
{
  const std::string& path = config_.socket_path;
  if (path.empty())
  {
    error = "the socket path is empty";
    return false;
  }

  // RuntimeDirectory= creates this in the unit; a hand-run needs it too, and creating it here makes
  // the socket path the only thing an operator has to get right.
  std::error_code ignored;
  const std::filesystem::path parent = std::filesystem::path(path).parent_path();
  if (!parent.empty())
    std::filesystem::create_directories(parent, ignored);

  // Non-blocking, because accepting is a loop until EAGAIN now that more than one connection can be
  // waiting; on a blocking listener that loop would stop in accept() rather than in the poll that
  // said there was something to accept.
  const int fd = platform::open_socket(AF_UNIX, platform::local_socket_type(), 0);
  if (fd < 0)
  {
    error = std::string("socket: ") + std::strerror(errno);
    return false;
  }

  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (path.size() >= sizeof(address.sun_path))
  {
    ::close(fd);
    error = "socket path is too long: " + path;
    return false;
  }
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);

  // A node left by a previous run is stale, and bind() would refuse it. Removing it before binding
  // is what makes `systemctl restart` work.
  ::unlink(path.c_str());
  if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
  {
    error = "bind " + path + ": " + std::strerror(errno);
    ::close(fd);
    return false;
  }
  if (::chmod(path.c_str(), static_cast<mode_t>(config_.socket_mode)) != 0)
  {
    error = "chmod " + path + ": " + std::strerror(errno);
    ::close(fd);
    ::unlink(path.c_str());
    return false;
  }
  if (::listen(fd, 8) != 0)
  {
    error = "listen " + path + ": " + std::strerror(errno);
    ::close(fd);
    ::unlink(path.c_str());
    return false;
  }
  listen_fd_ = fd;
  return true;
}

void Daemon::close_socket()
{
  for (const Connection& client : clients_)
    ::close(client.fd);
  clients_.clear();
  // The path is unlinked only when this process bound it: a failed bind must not remove a socket a
  // previous (or another) daemon is still serving.
  if (listen_fd_ >= 0)
  {
    ::close(listen_fd_);
    listen_fd_ = -1;
    if (!config_.socket_path.empty())
      ::unlink(config_.socket_path.c_str());
  }
  if (tcp_fd_ >= 0)
  {
    ::close(tcp_fd_);
    tcp_fd_ = -1;
    tcp_port_ = 0;
  }
}

bool Daemon::bind_tcp(std::string& error)
{
  if (!config_.tcp_listen)
    return true;

  // AI_NUMERICHOST: no DNS at startup. An address that resolves to something else tomorrow is not an
  // address an appliance should bind, and a name that fails to resolve at boot would take the daemon
  // down with it.
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE | AI_NUMERICHOST;
  addrinfo* candidates = nullptr;
  const std::string service = std::to_string(config_.tcp_port);
  const int resolved = ::getaddrinfo(config_.tcp_address.c_str(), service.c_str(), &hints, &candidates);
  if (resolved != 0)
  {
    error = "tcp_address '" + config_.tcp_address + "' is not a numeric address: " + ::gai_strerror(resolved);
    return false;
  }

  int fd = -1;
  std::string last;
  for (addrinfo* candidate = candidates; candidate != nullptr; candidate = candidate->ai_next)
  {
    fd = platform::open_socket(candidate->ai_family, candidate->ai_socktype, candidate->ai_protocol);
    if (fd < 0)
    {
      last = std::strerror(errno);
      continue;
    }
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (::bind(fd, candidate->ai_addr, candidate->ai_addrlen) != 0)
    {
      last = std::strerror(errno);
      ::close(fd);
      fd = -1;
      continue;
    }
    if (::listen(fd, static_cast<int>(config_.tcp_max_connections)) != 0)
    {
      last = std::strerror(errno);
      ::close(fd);
      fd = -1;
      continue;
    }
    break;
  }
  ::freeaddrinfo(candidates);
  if (fd < 0)
  {
    error = "cannot listen on tcp " + config_.tcp_address + ":" + service + ": " +
            (last.empty() ? "no usable address" : last);
    return false;
  }

  // A configured port of 0 means "pick one". Reading it back is what makes that reportable, and it is
  // also how a test gets a listener with no fixed port and so no collision with a parallel run.
  tcp_port_ = config_.tcp_port;
  sockaddr_storage bound{};
  socklen_t length = sizeof(bound);
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &length) == 0)
  {
    if (bound.ss_family == AF_INET)
      tcp_port_ = ntohs(reinterpret_cast<const sockaddr_in*>(&bound)->sin_port);
    else if (bound.ss_family == AF_INET6)
      tcp_port_ = ntohs(reinterpret_cast<const sockaddr_in6*>(&bound)->sin6_port);
  }
  tcp_fd_ = fd;
  return true;
}

void Daemon::close_transport()
{
  close_socket();
  if (signal_fd_ >= 0)
  {
    platform::close_signal_reader(signal_fd_);
    signal_fd_ = -1;
  }
  if (mask_saved_)
  {
    ::pthread_sigmask(SIG_SETMASK, &previous_mask_, nullptr);
    mask_saved_ = false;
  }
}

std::size_t Daemon::connection_count(PeerKind peer) const
{
  std::size_t count = 0;
  for (const Connection& connection : clients_)
    count += connection.session.peer == peer ? 1u : 0u;
  return count;
}

std::size_t Daemon::max_message_bytes(PeerKind peer) const
{
  return peer == PeerKind::Remote ? config_.tcp_max_message_bytes : kMaxUnixMessageBytes;
}

void Daemon::refuse_connection(int fd, PeerKind peer, const char* code, const std::string& message)
{
  // Best effort, and deliberately so. The useful part of `too_many_connections` is that the client is
  // told why, but a refusal that cannot be delivered is still a refusal: the socket is non-blocking,
  // a refusal is one small message, and anything the kernel will not take now is not worth a queue for
  // a connection that is being dropped.
  const std::string reply = error_response("", code, message);
  std::vector<char> bytes;
  if (peer_is_framed(peer))
    append_frame(bytes, reply);
  else
    bytes.assign(reply.begin(), reply.end());
  (void)::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
  ::close(fd);
}

void Daemon::accept_connections(int listener, PeerKind peer)
{
  const std::size_t cap = peer == PeerKind::Remote ? config_.tcp_max_connections : kMaxLocalClients;
  for (;;)
  {
    const int fd = platform::accept_socket(listener);
    if (fd < 0)
    {
      if (errno == EINTR)
        continue;
      if (errno != EAGAIN && errno != EWOULDBLOCK && config_.verbose)
        std::fprintf(stderr, "[namchaind] accept: %s\n", std::strerror(errno));
      return;
    }

    if (connection_count(peer) >= cap)
    {
      refuse_connection(fd, peer, "too_many_connections",
                        "this daemon serves at most " + std::to_string(cap) +
                          (peer == PeerKind::Remote ? " TCP control connections" : " local control connections"));
      continue;
    }

    Connection connection;
    connection.fd = fd;
    connection.session.peer = peer;
    connection.session.authorized = peer == PeerKind::Local;
    connection.accepted_at = std::chrono::steady_clock::now();
    connection.peer = peer == PeerKind::Remote ? config_.tcp_address : "unix";

    if (peer == PeerKind::Remote)
    {
      // A modest send buffer, for the two reasons in the header: bounded kernel memory, and a partial
      // write that shows up immediately rather than after megabytes of buffered reply.
      int send_buffer = kTcpSendBufferBytes;
      ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &send_buffer, sizeof(send_buffer));

      // An unauthenticated connection is on a clock. Four idle connections would otherwise hold every
      // slot this transport has, which turns "the port needs a token" into "the port needs a token,
      // unless somebody else got there first".
      if (config_.tcp_auth_timeout_ms > 0)
      {
        connection.deadline =
          connection.accepted_at + std::chrono::milliseconds(config_.tcp_auth_timeout_ms);
        connection.has_auth_deadline = true;
      }
    }
    else if (!peer_is_framed(peer))
    {
      // Each reply is one datagram, and the kernel refuses a datagram larger than the send buffer. The
      // default is about 208 KiB, smaller than engine.schema on a real library, so ask for more, and
      // read back what was given: the request is clamped to net.core.wmem_max. The kernel keeps 32
      // bytes of the buffer for itself (unix_dgram_sendmsg).
      int send_buffer = config_.local_send_buffer_bytes;
      ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &send_buffer, sizeof(send_buffer));
      int given = 0;
      socklen_t given_size = sizeof(given);
      if (::getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &given, &given_size) == 0 && given > 32)
        connection.datagram_limit = static_cast<std::size_t>(given) - 32;
    }
    connection.session.id = next_connection_id_++;
    clients_.push_back(std::move(connection));
  }
}

void Daemon::queue_reply(Connection& connection, std::string reply)
{
  // A reply that cannot be one datagram is refused in words, on a connection that stays open. Sending
  // it anyway gets EMSGSIZE, which is indistinguishable from a client being hung up on.
  if (connection.datagram_limit != 0 && reply.size() > connection.datagram_limit)
  {
    const nlohmann::json original = nlohmann::json::parse(reply, nullptr, false);
    const std::string id = original.is_object() && original.contains("id") && original["id"].is_string()
                             ? original["id"].get<std::string>()
                             : std::string();
    reply = error_response(id, "reply_too_large",
                           "the reply is " + std::to_string(reply.size()) + " bytes and this socket's limit is " +
                             std::to_string(connection.datagram_limit) +
                             " (net.core.wmem_max); ask over TCP, which has no such limit");
  }

  if (peer_is_framed(connection.session.peer))
    append_frame(connection.out, reply);
  else
    connection.out.insert(connection.out.end(), reply.begin(), reply.end());

  // A client that never reads would otherwise grow this buffer for as long as it keeps asking. One
  // reply's worth of undelivered bytes is the cap; past it the connection is finished, because a
  // peer that cannot absorb a single answer is not a peer this daemon can serve. It is the reply
  // limit, not the request limit: a reply lists what the daemon holds, and `engine.assets` alone is
  // about a megabyte for a real library.
  const std::size_t pending = connection.out.size() - connection.out_sent;
  const std::size_t cap = std::max(kMaxReplyBytes, max_message_bytes(connection.session.peer));
  if (pending > cap + kFrameHeaderBytes)
    connection.close_after_flush = true;
}

bool Daemon::write_connection(Connection& connection)
{
  while (connection.out_sent < connection.out.size())
  {
    const ssize_t sent = ::send(connection.fd, connection.out.data() + connection.out_sent,
                                connection.out.size() - connection.out_sent, MSG_NOSIGNAL);
    if (sent > 0)
    {
      connection.out_sent += static_cast<std::size_t>(sent);
      continue;
    }
    if (sent < 0 && errno == EINTR)
      continue;
    // EAGAIN is the whole point of the outbox: the kernel would not take the rest now, so the control
    // loop goes and does something else and comes back when poll says this socket is writable again.
    if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
      return true;
    return false; // the peer is gone
  }

  connection.out.clear();
  connection.out_sent = 0;
  return !connection.close_after_flush;
}

// --- events (docs/daemon.md, "Events") -------------------------------------
//
// Everything here runs on the control thread, after the change it describes has been made: an event
// is a report, never part of the change, so a slow or absent subscriber can delay nothing but its own
// events. The render thread is not involved at all.

nlohmann::json Daemon::origin_of(const Session& session, const std::string& tag) const
{
  nlohmann::json origin;
  origin["connection"] = session.id;
  origin["client"] = session.id == 0 ? std::string("namchaind") : session.client_name;
  if (!tag.empty())
    origin["tag"] = tag;
  return origin;
}

void Daemon::enqueue_event(Connection& connection, std::string frame)
{
  if (connection.overflowed)
    return; // dropped until it drains; a resync is owed (flush_subscriptions)
  const std::size_t unsent = connection.out.size() - connection.out_sent;
  if (unsent + connection.event_bytes + frame.size() > kEventHighWaterBytes)
  {
    // What is waiting is dropped with it: a client that missed one event cannot use the ones after it
    // without reading the state again, and holding them would only cost this daemon the memory.
    connection.events.clear();
    connection.event_bytes = 0;
    connection.params.clear();
    connection.param_keys.clear();
    connection.overflowed = true;
    return;
  }
  connection.event_bytes += frame.size();
  connection.events.push_back(std::move(frame));
}

void Daemon::flush_params(Connection& connection)
{
  if (connection.params.empty())
    return;
  nlohmann::json frame;
  frame["event"] = "rig.params";
  uint64_t seq = 0;
  for (const nlohmann::json& value : connection.params)
    seq = std::max<uint64_t>(seq, value.value("seq", uint64_t{0}));
  frame["seq"] = seq;
  frame["values"] = std::move(connection.params);
  connection.params.clear();
  connection.param_keys.clear();
  connection.params_sent = std::chrono::steady_clock::now();
  enqueue_event(connection, frame.dump());
}

void Daemon::emit_event(const char* kind, const nlohmann::json& frame, uint64_t origin,
                        const nlohmann::json& without_document)
{
  const std::string k = kind;
  std::string full;
  std::string slim;
  for (Connection& connection : clients_)
  {
    const Session::Subscription& sub = connection.session.subscription;
    const bool wanted = (k == "rig" && sub.rig) || (k == "state" && sub.state) || (k == "assets" && sub.assets);
    if (!wanted)
      continue;
    if (!sub.echo && origin != 0 && connection.session.id == origin)
      continue;
    // Values waiting to be coalesced go first: a value must never arrive after the document it
    // belonged to has been replaced.
    flush_params(connection);
    if (!sub.documents && !without_document.is_null())
    {
      if (slim.empty())
        slim = without_document.dump();
      enqueue_event(connection, slim);
    }
    else
    {
      if (full.empty())
        full = frame.dump();
      enqueue_event(connection, full);
    }
  }
}

void Daemon::emit_param(const nlohmann::json& value, const std::string& key, uint64_t origin)
{
  for (Connection& connection : clients_)
  {
    const Session::Subscription& sub = connection.session.subscription;
    if (!sub.params || connection.overflowed)
      continue;
    if (!sub.echo && origin != 0 && connection.session.id == origin)
      continue;
    // The value waiting under the same key is replaced in place, so the order a value first moved in
    // is the order it is sent in, and only the newest of a stream is ever sent.
    bool replaced = false;
    for (std::size_t i = 0; i < connection.param_keys.size(); ++i)
    {
      if (connection.param_keys[i] == key)
      {
        connection.params[i] = value;
        replaced = true;
        break;
      }
    }
    if (!replaced)
    {
      // A bounded wait list: past this many distinct values it is sent now rather than grown.
      if (connection.params.size() >= 256)
        flush_params(connection);
      connection.params.push_back(value);
      connection.param_keys.push_back(key);
    }
  }
}

bool Daemon::pump_events(Connection& connection)
{
  const bool framed = peer_is_framed(connection.session.peer);
  while (!connection.events.empty())
  {
    // One datagram per message: an event waits until the one before it (or the reply) has gone.
    if (!framed && connection.out_sent < connection.out.size())
      return true;
    if (!framed)
    {
      connection.out.clear();
      connection.out_sent = 0;
    }
    std::string frame = std::move(connection.events.front());
    connection.events.pop_front();
    connection.event_bytes -= frame.size();
    if (connection.datagram_limit != 0 && frame.size() > connection.datagram_limit)
    {
      // It cannot be delivered, so this subscriber has missed something, which is what resync is for.
      connection.events.clear();
      connection.event_bytes = 0;
      connection.params.clear();
      connection.param_keys.clear();
      connection.overflowed = true;
      return true;
    }
    if (framed)
      append_frame(connection.out, frame);
    else
      connection.out.assign(frame.begin(), frame.end());
    if (!write_connection(connection))
      return false;
  }
  return true;
}

void Daemon::flush_subscriptions()
{
  const auto now = std::chrono::steady_clock::now();

  bool anyone_watches_state = false;
  for (const Connection& connection : clients_)
    anyone_watches_state = anyone_watches_state || connection.session.subscription.state;
  if (anyone_watches_state && now - state_checked_ >= std::chrono::milliseconds(kStateEventIntervalMs))
  {
    state_checked_ = now;
    nlohmann::json snapshot = state_snapshot();
    if (snapshot != last_state_)
    {
      last_state_ = snapshot;
      nlohmann::json frame = snapshot;
      frame["event"] = "engine.state";
      emit_event("state", frame, 0);
    }
  }

  std::vector<std::size_t> dead;
  for (std::size_t i = 0; i < clients_.size(); ++i)
  {
    Connection& connection = clients_[i];
    if (!connection.session.subscription.any() && connection.events.empty())
      continue;
    if (connection.overflowed)
    {
      const std::size_t unsent = connection.out.size() - connection.out_sent;
      if (unsent < kEventLowWaterBytes)
      {
        connection.overflowed = false;
        enqueue_event(connection, nlohmann::json({{"event", "resync"}, {"seq", doc_seq_}}).dump());
      }
    }
    if (!connection.params.empty() &&
        now - connection.params_sent >= std::chrono::milliseconds(connection.session.subscription.min_interval_ms))
      flush_params(connection);
    if (!pump_events(connection))
      dead.push_back(i);
  }
  for (std::size_t i = dead.size(); i-- > 0;)
    close_connection(dead[i]);
}

int Daemon::subscription_timeout(int cap) const
{
  const auto now = std::chrono::steady_clock::now();
  int timeout = cap;
  for (const Connection& connection : clients_)
  {
    if (connection.params.empty())
      continue;
    const auto due = connection.params_sent +
                     std::chrono::milliseconds(connection.session.subscription.min_interval_ms);
    const auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(due - now).count();
    timeout = std::min<int>(timeout, static_cast<int>(std::max<long long>(0, wait)));
  }
  return timeout;
}

nlohmann::json Daemon::state_snapshot()
{
  nlohmann::json state;
  state["state"] = device_state_name(device_state());
  nlohmann::json issues = nlohmann::json::array();
  const char* health = "ok";
  for (const nlohmann::json& issue : issues_json())
  {
    // The counts move with every dropout; what a light binds to is which issues there are.
    nlohmann::json entry;
    entry["code"] = issue["code"];
    entry["severity"] = issue["severity"];
    if (issue.contains("chain"))
      entry["chain"] = issue["chain"];
    if (issue.contains("node"))
      entry["node"] = issue["node"];
    issues.push_back(std::move(entry));
    if (issue["severity"] == "error")
      health = "error";
    else if (issue["severity"] == "warn" && std::string(health) != "error")
      health = "warn";
  }
  state["health"] = health;
  state["issues"] = std::move(issues);
  state["rig"] = current_rig_;
  state["name"] = current_name_;
  state["generation"] = generation_;
  state["audible_generation"] = active_document().adopted_generation.load();
  state["mute"] = mute_.load();
  if (warm_enabled())
  {
    const nlohmann::json warm = warm_json();
    nlohmann::json set = nlohmann::json::array();
    for (const nlohmann::json& entry : warm["set"])
    {
      set.push_back({{"rig", entry.value("rig", std::string())},
                     {"name", entry.value("name", std::string())},
                     {"state", entry["state"]},
                     {"verdict", entry.value("verdict", std::string())}});
    }
    state["warm"] = {{"set", std::move(set)}, {"pressure_holding", warm["pressure_holding"]}};
  }
  state["cost"] = {{"cost", cost_.cost},
                   {"effective", cost_.cost * cost_table_.coexistence_factor(warm_documents())},
                   {"over", cost_.over},
                   {"verdict", cost_.verdict},
                   {"lite_first", cost_.lite_first}};
  return state;
}

std::string Daemon::document_identity() const
{
  if (current_document_.chains.empty())
    return current_rig_ + "\n" + current_source_;
  return current_rig_ + "\n" + current_source_ + "\n" + graph::document_to_json(current_document_);
}

void Daemon::note_replaced(const char* why, const std::string& before, const nlohmann::json& origin,
                           uint64_t origin_id)
{
  if (!before.empty() && before == document_identity())
    return; // a fixed point: nothing changed, so nothing moves and nobody is told
  ++doc_seq_;
  nlohmann::json frame;
  frame["event"] = "rig.replaced";
  frame["seq"] = doc_seq_;
  frame["generation"] = generation_;
  frame["why"] = why;
  frame["origin"] = origin;
  frame["rig"] = current_rig_;
  frame["source"] = current_source_;
  frame["name"] = current_name_;
  nlohmann::json slim = frame;
  frame["document"] = current_document_.chains.empty()
                        ? nlohmann::json()
                        : nlohmann::json::parse(graph::document_to_json(current_document_));
  emit_event("rig", frame, origin_id, slim);
}

void Daemon::note_assets(const nlohmann::json& origin, uint64_t origin_id)
{
  nlohmann::json frame;
  frame["event"] = "engine.assets";
  frame["origin"] = origin;
  frame["models"] = assets_.of_kind(assets::Kind::Model).size();
  frame["irs"] = assets_.of_kind(assets::Kind::Ir).size();
  frame["scan"] = assets_.scans();
  emit_event("assets", frame, origin_id);
}

void Daemon::close_connection(std::size_t index)
{
  ::close(clients_[index].fd);
  clients_.erase(clients_.begin() + static_cast<std::ptrdiff_t>(index));
}

void Daemon::drop_expired_connections()
{
  const auto now = std::chrono::steady_clock::now();
  for (std::size_t index = clients_.size(); index-- > 0;)
  {
    const Connection& connection = clients_[index];
    const bool auth_expired = connection.has_auth_deadline && !connection.session.authorized &&
                              now >= connection.deadline;
    const bool flush_expired = connection.has_flush_deadline && now >= connection.deadline;
    if (!auth_expired && !flush_expired)
      continue;
    if (config_.verbose)
      std::fprintf(stderr, "[namchaind] closing %s: %s\n", connection.peer.c_str(),
                   auth_expired ? "no authentication within the window" : "the last reply never drained");
    close_connection(index);
  }
}

/// Read every whole SEQPACKET message waiting on \p connection and answer each. One datagram is one
/// message, so there is no framing here at all -- which is the reason the local transport kept it.
bool Daemon::read_datagrams(Connection& connection)
{
  // A local connection's `in` is a scratch buffer for the datagram being read, not an accumulation:
  // one datagram is one message. It lives on the connection so it is allocated once per connection
  // rather than once per request, which is what the previous single shared buffer did without the
  // reentrancy problem of sharing it across connections.
  if (connection.in.size() != kMaxUnixMessageBytes)
    connection.in.assign(kMaxUnixMessageBytes, '\0');
  std::vector<char>& buffer = connection.in;

  for (;;)
  {
    const ssize_t got = ::recv(connection.fd, buffer.data(), buffer.size(), 0);
    if (got == 0)
      return false; // an orderly close
    if (got < 0)
    {
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return true;
      return false;
    }

    std::string reply;
    if (static_cast<std::size_t>(got) == buffer.size())
    {
      reply = error_response("", "message_too_large", "the request filled the message buffer");
    }
    else
    {
      reply = handle_request(std::string(buffer.data(), static_cast<std::size_t>(got)), connection.session);
      if (connection.session.auth_failures >= kMaxAuthFailures)
        connection.close_after_flush = true;
    }
    queue_reply(connection, std::move(reply));
    if (connection.close_after_flush)
    {
      connection.has_flush_deadline = true;
      connection.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kFlushDeadlineMs);
    }
    if (!write_connection(connection))
      return false;
    // Stop reading while a reply is still undelivered: that is backpressure, and it is what keeps a
    // client that asks faster than it reads from costing this daemon memory.
    if (!connection.out.empty())
      return true;
  }
}

/// Reassemble length-prefixed messages from a stream and answer each.
bool Daemon::read_framed(Connection& connection)
{
  // The cap follows the peer, not the transport. This read used to serve only TCP connections, so
  // naming tcp_max_message_bytes directly was the same thing; a local peer reaching it (which is
  // what a stream local socket does) would otherwise be measured against a limit meant for the
  // network, and queue_reply's matching check against max_message_bytes() would disagree with it.
  const std::size_t cap = max_message_bytes(connection.session.peer);
  for (;;)
  {
    // How many bytes the message being assembled needs. The length prefix is checked against the cap
    // *before* its body is read, so an oversized message costs a rejection instead of a buffer.
    std::size_t needed = kFrameHeaderBytes;
    if (connection.in.size() >= kFrameHeaderBytes)
    {
      const std::uint32_t declared = frame_length(connection.in.data());
      if (declared > cap)
      {
        queue_reply(connection, error_response("", "message_too_large",
                                               "the message declares " + std::to_string(declared) +
                                                 " bytes; the limit is " + std::to_string(cap)));
        connection.close_after_flush = true;
        connection.has_flush_deadline = true;
        connection.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kFlushDeadlineMs);
        connection.in.clear();
        // Deliberately not `true`: a stream cannot be resynchronised after a framing error, so the
        // refusal is the last thing this connection hears. Returning the write's own result closes it
        // as soon as that refusal has drained, and leaves it to the flush deadline if the peer will not
        // read even that.
        return write_connection(connection);
      }
      needed = kFrameHeaderBytes + declared;
    }

    if (connection.in.size() >= needed)
    {
      const std::uint32_t length = frame_length(connection.in.data());
      const std::string body(connection.in.data() + kFrameHeaderBytes, length);
      connection.in.erase(connection.in.begin(),
                          connection.in.begin() + static_cast<std::ptrdiff_t>(kFrameHeaderBytes + length));
      std::string reply = handle_request(body, connection.session);
      if (connection.session.auth_failures >= kMaxAuthFailures)
        connection.close_after_flush = true;
      queue_reply(connection, std::move(reply));
      if (connection.close_after_flush)
      {
        connection.has_flush_deadline = true;
        connection.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kFlushDeadlineMs);
      }
      if (!write_connection(connection))
        return false;
      if (!connection.out.empty())
        return true; // backpressure, as above
      continue;
    }

    // Read exactly what the message in flight still needs, which is what bounds this buffer at one
    // message plus its header rather than at whatever a peer feels like sending.
    const std::size_t before = connection.in.size();
    connection.in.resize(before + (needed - before));
    const ssize_t got = ::recv(connection.fd, connection.in.data() + before, needed - before, 0);
    if (got > 0)
    {
      connection.in.resize(before + static_cast<std::size_t>(got));
      continue;
    }
    connection.in.resize(before);
    if (got == 0)
      return false; // the peer closed, possibly mid-message: a client that vanishes is not an error
    if (errno == EINTR)
      continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK)
      return true;
    return false;
  }
}

bool Daemon::read_connection(Connection& connection)
{
  return peer_is_framed(connection.session.peer) ? read_framed(connection) : read_datagrams(connection);
}

bool Daemon::push_slot(uint32_t chain, uint32_t chain_count, PlanSlot* slot)
{
  PlanCommand command;
  command.kind = PlanCommand::Kind::PublishPlan;
  command.slot = slot;
  command.chain = chain;
  command.chain_count = chain_count;
  if (commands_.push(command))
    return true;
  // A full command ring means the render thread is not draining, which is an engine bug rather than
  // a load condition. Free the plan here rather than leaking it.
  delete slot;
  if (config_.verbose)
    std::fprintf(stderr, "[namchaind] publication ring is full; plan dropped\n");
  return false;
}

int Daemon::find_chain(const std::string& chain_id) const
{
  for (std::size_t i = 0; i < current_document_.chains.size(); ++i)
  {
    if (current_document_.chains[i].id == chain_id)
      return static_cast<int>(i);
  }
  return -1;
}

int Daemon::find_chain_with_node(const std::string& node) const
{
  int found = -1;
  for (std::size_t i = 0; i < published_slots_.size(); ++i)
  {
    const PlanSlot* slot = published_slots_[i];
    if (slot == nullptr || slot->plan == nullptr)
      continue;
    const std::vector<std::string>& ids = slot->plan->node_ids();
    if (std::find(ids.begin(), ids.end(), node) == ids.end())
      continue;
    if (found >= 0)
      return -2; // more than one chain holds it, and guessing would edit an arbitrary one
    found = static_cast<int>(i);
  }
  return found;
}

bool Daemon::publish_param(const std::string& chain_id, const std::string& node, int port,
                           const std::string& param, double value, std::string& error)
{
  int index = -1;
  if (!chain_id.empty())
  {
    index = find_chain(chain_id);
    if (index < 0)
    {
      error = "no chain '" + chain_id + "'";
      return false;
    }
  }
  else
  {
    index = find_chain_with_node(node);
    if (index == -2)
    {
      error = "node '" + node + "' is in more than one chain; name the chain";
      return false;
    }
    if (index < 0)
    {
      error = "no chain holds a node '" + node + "'";
      return false;
    }
  }

  PlanSlot* slot = published_slots_[static_cast<std::size_t>(index)];
  if (slot == nullptr || slot->plan == nullptr)
  {
    error = "no plan is loaded; rig.load first";
    return false;
  }
  if (!std::isfinite(value))
  {
    error = "'" + node + "." + param + "' is not finite";
    return false;
  }

  // resolve_param reads immutable plan structure only, so doing it on the control thread while the
  // render thread runs the same plan is safe. The *write* goes on the ring and happens on the render
  // thread; that is the whole point of the command.
  std::size_t node_index = 0;
  uint32_t param_id = 0;
  if (!slot->plan->resolve_param(node, param, port, node_index, param_id))
  {
    error = port < 0 ? "node '" + node + "' has no settable param '" + param + "'"
                     : "node '" + node + "' port " + std::to_string(port) + " has no settable param '" +
                         param + "'";
    return false;
  }

  PlanCommand command;
  command.kind = PlanCommand::Kind::SetParam;
  command.slot = slot; // compared on the render thread, never dereferenced
  command.chain = static_cast<uint32_t>(index);
  command.generation = slot->generation;
  command.node = static_cast<uint32_t>(node_index);
  command.param = param_id;
  command.value = static_cast<float>(value);
  if (!commands_.push(command))
  {
    error = "the command ring is full; the render thread is not consuming edits";
    return false;
  }
  return true;
}

bool Daemon::load_rig(const std::string& rig_path, std::string& error, std::string* error_code,
                      bool admit_over_budget, bool lite_first, nlohmann::json* steps)
{
  graph::Document document;
  if (!graph::load_document_json(rig_path, document, error))
    return false;
  const std::string base_dir = std::filesystem::path(rig_path).parent_path().string();
  if (!lite_first)
    return publish_document(document, rig_path, "file", base_dir, error, error_code, admit_over_budget);
  return publish_lite_first(document, rig_path, "file", base_dir, error, error_code, admit_over_budget, steps);
}

CatchUpPlan Daemon::catch_up_plan_for(const graph::Document& document, const std::string& base_dir)
{
  // The same resolution a publish does, on a copy, because the model paths the compile will load are
  // what the lookback has to be asked about -- a library id ("A2") is not a file, and a node whose
  // asset is missing plays as a bypass and has no memory at all.
  graph::Document resolved = document;
  graph::resolve_relative_paths(resolved, base_dir);
  std::vector<assets::MissingAsset> missing;
  std::string resolve_error;
  if (!assets::resolve_document(resolved, assets_, base_dir, resolve_error, &missing))
  {
    CatchUpPlan plan;
    plan.state = "unknown";
    plan.detail = resolve_error;
    return plan;
  }
  unsigned rate = active_rate_.load();
  if (rate == 0)
    rate = config_.sample_rate;
  return catch_up_plan(resolved, static_cast<double>(rate), static_cast<int>(config_.period_size), &units_);
}

bool Daemon::publish_lite_first(const graph::Document& document, const std::string& path, const std::string& source,
                                const std::string& base_dir, std::string& error, std::string* error_code,
                                bool admit_over_budget, nlohmann::json* report)
{
  // What the Full's state will need, worked out before anything is published: the input to replay has
  // to be recorded *while* the two compiles run, so the history covers the Lite's compile, the wait
  // for it to settle and the Full's -- the whole of a two-step publish (P8).
  const CatchUpPlan plan = catch_up_plan_for(document, base_dir);
  catch_up_report_ = CatchUpReport{};
  catch_up_report_.state = plan.state;
  catch_up_report_.detail = plan.detail;
  catch_up_report_.frames = plan.window_frames;
  catch_up_report_.full = "preparing";

  // Recording starts here and stops when the catch-up is over. A document whose memory cannot be
  // replayed is not recorded for at all: nothing is promised about it, and the reply says why.
  bool armed = plan.replayable && arm_catch_up(plan, static_cast<unsigned>(document.chains.size()));
  if (!plan.replayable && plan.state != "empty")
    std::fprintf(stderr, "[namchaind] lite-first: no catch-up replay (%s): %s\n", plan.state.c_str(),
                 plan.detail.c_str());

  // Step one: the Lite, whatever the budget says. It compiles in about a third of the time a Full
  // takes, and E2's listening verdict is that a Lite standing in for a Full is not audible -- so this
  // is the document that starts playing, and the Full is what is prepared behind it.
  //
  // A refusal here is the ordinary publish's refusal: a rig that is still over the headroom with
  // everything trimmed is over, and nothing about it has changed. "Lite first" is a compile-time
  // trick, not an exemption from D3.
  if (!publish_document(document, path, source, base_dir, error, error_code, admit_over_budget,
                        /*lite_first=*/true))
  {
    if (armed)
      disarm_catch_up();
    catch_up_report_.replay = "none";
    return false;
  }

  // The Lite's own outcome, taken before the Full's publish overwrites `cost_`: this is the
  // temporary rig a client is told about (D6 -- a trimmed rig is a different rig, however much it
  // may sound the same).
  const CostOutcome lite = cost_;
  const uint64_t lite_generation = generation_;

  nlohmann::json lite_json;
  lite_json["generation"] = lite_generation;
  lite_json["cost"] = lite.cost;
  lite_json["full_cost"] = lite.full_cost;
  lite_json["verdict"] = lite.verdict;
  lite_json["trimmed"] = lite.trimmed;
  lite_json["slimmed_models"] = slimmed_models_json(lite);

  // Nothing slimmable: the Lite document *is* the document as written, so there is no Full behind it
  // to compile and this publish was an ordinary one in every respect (P8's second case). The cost
  // outcome says `lite_first` because the *request* was for one, but nothing is standing in and
  // nothing is on its way, so the engine stops reporting a temporary Lite it does not have -- D6 asks
  // for the substitution to be visible, and there is no substitution here.
  if (!lite.trimmed)
  {
    cost_.lite_first = false;
    if (armed)
      disarm_catch_up();
    catch_up_report_.replay = "none";
    catch_up_report_.full = "nothing_to_trim";
    catch_up_report_.detail = "nothing to trim: the Lite is the document as written, so there is no Full to catch up";
    if (report != nullptr)
    {
      (*report)["lite_first"] = false;
      (*report)["full"] = {{"state", "nothing_to_trim"},
                           {"generation", lite_generation},
                           {"catch_up", catch_up_json()}};
    }
    return true;
  }

  // Wait for the Lite to be what the device is playing before compiling the Full. Two publishes back
  // to back would coalesce -- a plan that arrives while another is fading becomes `pending` and the
  // newer one retires it (doc_runtime.h) -- and the Lite would never be heard, which is the one thing
  // this request is for. Bounded, and no longer than the fade the Lite is already making: the same
  // wait a local transition makes, and this thread also frees retired plans while it waits.
  bool adopted = true;
  for (std::size_t i = 0; i < document.chains.size(); ++i)
  {
    if (!wait_until_settled(i))
    {
      // A chain that did not settle inside the bound is one the Lite may not be audible through: say
      // so and compile the Full rather than keeping a press waiting for longer than a fade.
      adopted = false;
      break;
    }
  }
  lite_json["adopted"] = adopted;

  // Step two: the Full, in the background. What the control thread does here is the *prepare* --
  // validate, resolve, cost, which chains changed -- which loads no model; the compile itself is the
  // catch-up thread's, and the control loop is free from the moment this returns. That is what makes
  // the Lite a state a client can poll rather than a step inside one call (D6), and it is also what
  // gives the catch-up its owner: the same thread compiles the Full and then replays the input into it.
  //
  // The Full is still an ordinary publish of the same document -- resolved and trimmed by the budget
  // rather than by the request -- and it is installed by `service_async_full` on this thread when the
  // compile lands, through exactly the publish path everything else uses. What the reply can say now is
  // therefore `compiling`, and `engine.status`'s `catch_up` is what says how it went.
  nlohmann::json full_json;
  std::string full_error;
  std::string full_code = "compile_failed";
  const CatchUpPlan full_plan = armed ? plan : CatchUpPlan{};
  if (start_async_full(document, path, source, base_dir, admit_over_budget, full_plan, full_error, &full_code))
  {
    full_json["state"] = "compiling";
    catch_up_report_.full = "compiling";
    catch_up_report_.replay = armed ? "running" : "none";
  }
  else
  {
    // The Full cannot follow the Lite: over the headroom at its own cost, an asset that has gone, a
    // document that no longer validates. The Lite is playing and the publish is not rolled back -- a
    // footswitch press never ends in silence -- so this is a success with the Full's failure named in
    // it, and `cost_.lite_first` stays true, which is what the status's cost object goes on reporting.
    full_json["state"] = "refused";
    full_json["generation"] = lite_generation;
    full_json["error"] = full_error;
    full_json["code"] = full_code;
    catch_up_report_.full = "refused";
    catch_up_report_.detail = full_error;
    if (armed)
      disarm_catch_up();
    catch_up_report_.replay = "none";
    std::fprintf(stderr, "[namchaind] lite-first: the Full did not publish (%s): %s\n", full_code.c_str(),
                 full_error.c_str());
  }

  if (report != nullptr)
  {
    full_json["catch_up"] = catch_up_json();
    (*report)["lite_first"] = true;
    (*report)["lite"] = std::move(lite_json);
    (*report)["full"] = std::move(full_json);
  }
  return true;
}

// ---------------------------------------------------------------------------
// The catch-up (P8): the input history, the replay, and holding the Full until its state is right
// ---------------------------------------------------------------------------

bool Daemon::arm_catch_up(const CatchUpPlan& plan, unsigned chains)
{
  if (plan.window_frames == 0 || chains == 0)
    return false;
  if (catch_up_busy_.load(std::memory_order_acquire))
  {
    // One history, one job at a time: a second two-step publish while the first Full is still being
    // caught up would need its own recording, and the honest answer is that this one gets no replay
    // rather than that it shares a window that is not its own.
    catch_up_report_.replay = "busy";
    catch_up_report_.detail = "another catch-up was still running";
    return false;
  }

  // The block size is the one the device is actually rendering: a replay is in whole blocks so that a
  // block-delay node's buffer comes back the right length, and the plan's quantum is what it takes.
  unsigned period = active_period_.load();
  if (period == 0)
    period = config_.period_size;
  const unsigned channels_now = active_capture_channels_.load();
  unsigned capture = channels_now != 0 ? channels_now : config_.capture_channels;
  if (capture == 0)
    capture = 1;

  const std::size_t window_frames = std::min(plan.window_frames, kMaxCatchUpFrames);
  const std::size_t want_blocks = (window_frames + kCatchUpSlackFrames + period - 1) / period + 1;
  if (!catch_up_input_.configured() || catch_up_input_.block_frames() != static_cast<int>(period) ||
      catch_up_input_.channels() < capture || catch_up_input_.blocks() < want_blocks)
    catch_up_input_.configure(static_cast<int>(period), capture, want_blocks);

  catch_up_input_.arm();
  catch_up_report_.running = true;
  catch_up_report_.replay.clear();
  catch_up_dropped_.store(0, std::memory_order_relaxed);
  // The counters below belong to the job that is about to run: each is reset at the arm, so a client
  // reads this press's numbers rather than the last one's -- except the ring's own `written`/
  // `consumed`/`head`/`tail`, which are cumulative since the ring was sized and are meant to be (a
  // second press on a sized ring must still show the producer writing).
  catch_up_period_mismatch_.store(0, std::memory_order_relaxed);
  catch_up_history_period_.store(catch_up_input_.block_frames(), std::memory_order_relaxed);
  catch_up_device_period_.store(0, std::memory_order_relaxed);
  catch_up_window_held_.store(0, std::memory_order_relaxed);
  catch_up_window_contiguous_.store(0, std::memory_order_relaxed);
  catch_up_window_blocks_.store(0, std::memory_order_relaxed);
  catch_up_window_need_.store(0, std::memory_order_relaxed);
  catch_up_progress_.store(nullptr, std::memory_order_relaxed);
  catch_up_fill_.store(nullptr, std::memory_order_relaxed);
  catch_up_fed_seq_.store(0, std::memory_order_relaxed);
  catch_up_executed_seq_.store(0, std::memory_order_relaxed);
  return true;
}

void Daemon::disarm_catch_up() noexcept
{
  catch_up_input_.disarm();
  catch_up_report_.running = false;
}

void Daemon::start_catch_up_job(const CatchUpJob& job)
{
  {
    std::lock_guard<std::mutex> lock(catch_up_mutex_);
    catch_up_job_ = job;
    catch_up_job_.id = catch_up_job_id_.fetch_add(1, std::memory_order_relaxed) + 1;
    catch_up_job_ready_ = true;
    async_full_.phase = AsyncFull::Phase::CatchingUp;
    // Busy from the handover, not from the thread's first instruction: the control thread's own report
    // pass runs between the two and must not read a job that has not started as a job that is over.
    catch_up_busy_.store(true, std::memory_order_release);
  }
  if (!catch_up_thread_.joinable())
  {
    catch_up_quit_.store(false, std::memory_order_release);
    // A thread, not a pool member: it exists only for the length of a two-step publish, and it must
    // never be a thread the render path shares a core with in a way it did not choose.
    catch_up_thread_ = std::thread([this] { catch_up_loop(); });
  }
  catch_up_wake_.notify_one();
}

void Daemon::stop_catch_up_thread() noexcept
{
  {
    std::lock_guard<std::mutex> lock(catch_up_mutex_);
    catch_up_quit_.store(true, std::memory_order_release);
    catch_up_input_.disarm();
  }
  catch_up_wake_.notify_all();
  if (catch_up_thread_.joinable())
    catch_up_thread_.join();
}

bool Daemon::start_async_full(const graph::Document& document, const std::string& path, const std::string& source,
                              const std::string& base_dir, bool admit_over_budget, const CatchUpPlan& catch_up,
                              std::string& error, std::string* error_code)
{
  // The prepare is the control thread's half, and it is the cheap half: nothing here loads a model.
  PreparedPublish prepared;
  const bool catching_up = catch_up.replayable;
  if (!prepare_publish(document, path, source, base_dir, admit_over_budget, /*lite_first=*/false, catching_up,
                       prepared, error, error_code))
    return false;

  {
    std::lock_guard<std::mutex> lock(catch_up_mutex_);
    if (async_full_.phase != AsyncFull::Phase::Idle)
    {
      // One Full at a time: a second two-step publish replaces the first, whose compile is no longer
      // the document anybody is waiting for (the thread notices at its next phase check and drops what
      // it built).
      async_full_ = AsyncFull{};
    }
    async_full_.document = document;
    async_full_.path = path;
    async_full_.source = source;
    async_full_.base_dir = base_dir;
    async_full_.admit_over_budget = admit_over_budget;
    async_full_.catch_up = catch_up;
    async_full_.stamp = prepared.stamp;
    async_full_.options = prepared.options;
    // `publish_document` builds its plans for `prepared.generation + 1`; the compile has to agree
    // with it, or the install would publish plans that claim to be the generation already playing.
    async_full_.generation = prepared.generation + 1;
    async_full_.graphs.reserve(prepared.resolved.chains.size());
    async_full_.input_channel.clear();
    async_full_.output_channel.clear();
    for (const graph::Chain& chain : prepared.resolved.chains)
    {
      async_full_.graphs.push_back(chain.graph);
      async_full_.input_channel.push_back(chain.input_channel);
      async_full_.output_channel.push_back(chain.output_channel);
    }
    async_full_.phase = AsyncFull::Phase::Compiling;
  }
  if (!catch_up_thread_.joinable())
  {
    catch_up_quit_.store(false, std::memory_order_release);
    catch_up_thread_ = std::thread([this] { catch_up_loop(); });
  }
  catch_up_wake_.notify_one();
  return true;
}

void Daemon::service_async_full()
{
  AsyncFull* full = nullptr;
  {
    std::lock_guard<std::mutex> lock(catch_up_mutex_);
    if (async_full_.phase != AsyncFull::Phase::AwaitingInstall)
      return;
    if (async_full_.prebuilt.empty())
    {
      // The compile itself failed -- a model that cannot be loaded, an arena exhausted. The Lite
      // stands; say which chain and why, and let the next two-step publish try again.
      const std::string why = async_full_.compile_error.empty() ? "the Full did not compile"
                                                                : async_full_.compile_error;
      async_full_ = AsyncFull{};
      catch_up_report_.full = "refused";
      catch_up_report_.detail = why;
      catch_up_report_.replay = "none";
      disarm_catch_up();
      std::fprintf(stderr, "[namchaind] lite-first: the Full did not compile: %s\n", why.c_str());
      return;
    }
    full = &async_full_;
  }

  // Install: the same `publish_document` every other publish goes through, with the plans the
  // catch-up thread compiled handed to it. Everything the install checks -- the ring's room, the
  // channels, the budget -- is checked here, on the thread that owns that state.
  PreparedPublish prepared;
  std::string error;
  std::string code = "compile_failed";
  const bool prepared_ok = prepare_publish(full->document, full->path, full->source, full->base_dir,
                                           full->admit_over_budget, /*lite_first=*/false,
                                           full->catch_up.replayable, prepared, error, &code);
  if (!prepared_ok)
  {
    // The document the Full was prepared for cannot be published now. The Lite stands, and the reply
    // that asked for the Full has already gone out saying it was on its way, so this is where a
    // client finds out -- `catch_up.full` and the detail.
    std::fprintf(stderr, "[namchaind] lite-first: the Full was refused (%s): %s\n", code.c_str(), error.c_str());
    const std::string why = error;
    {
      std::lock_guard<std::mutex> lock(catch_up_mutex_);
      async_full_ = AsyncFull{};
    }
    catch_up_report_.full = "refused";
    catch_up_report_.detail = why;
    disarm_catch_up();
    return;
  }
  if (prepared.unchanged)
  {
    // An ordinary publish of this rig compiles the document that is already playing: the Full *is* the
    // Lite, so there is nothing to catch up and nothing to crossfade. The Lite that is left is not a
    // temporary one, which is what `cost.lite_first` reports (false) and `cost.trimmed` carries.
    {
      std::lock_guard<std::mutex> lock(catch_up_mutex_);
      async_full_ = AsyncFull{};
    }
    catch_up_report_.full = "unchanged";
    catch_up_report_.detail = "an ordinary publish of this rig compiles the document that is already playing";
    // The Lite that is left is not standing in for anything: it *is* the budget's answer for this rig,
    // which `cost.trimmed` carries and `cost.lite_first` must not (D6's distinction). And nothing was
    // replayed into anything, because there is no second document.
    cost_.lite_first = false;
    catch_up_report_.replay = "none";
    disarm_catch_up();
    return;
  }

  // The stamp is the check that this Full is still the document that *would* be published now: the
  // library, the warm set, the budget's trimming and the generation all have to be what they were when
  // the compile started. **A mismatch means something else was published in the meantime, and that
  // publish is the one the client asked for last** -- so the Full is dropped rather than installed
  // over it. Publishing it anyway would undo somebody's newer rig, which is the one outcome a
  // background publish must never have. The Lite stands, and `catch_up.full` says `superseded`.
  if (prepared.stamp != full->stamp)
  {
    {
      std::lock_guard<std::mutex> lock(catch_up_mutex_);
      async_full_ = AsyncFull{};
    }
    catch_up_report_.full = "superseded";
    catch_up_report_.detail =
      "another publish landed while the Full was compiled; the Full was dropped rather than published over it";
    catch_up_report_.replay = "none";
    disarm_catch_up();
    std::fprintf(stderr, "[namchaind] lite-first: the Full was superseded by a later publish; it was dropped\n");
    return;
  }

  CatchUpPlan catch_up_plan = full->catch_up;
  PrebuiltPlans prebuilt;
  {
    std::lock_guard<std::mutex> lock(catch_up_mutex_);
    prebuilt = std::move(async_full_.prebuilt);
  }

  const uint64_t before = generation_;
  const bool published = publish_document(full->document, full->path, full->source, full->base_dir, error, &code,
                                          full->admit_over_budget, /*lite_first=*/false, &catch_up_plan, &prebuilt);
  if (!published)
  {
    std::fprintf(stderr, "[namchaind] lite-first: the Full was refused (%s): %s\n", code.c_str(), error.c_str());
    std::string why = error;
    {
      std::lock_guard<std::mutex> lock(catch_up_mutex_);
      async_full_ = AsyncFull{};
    }
    catch_up_report_.full = "refused";
    catch_up_report_.detail = std::move(why);
    disarm_catch_up();
    return;
  }

  const bool changed = generation_ != before;
  catch_up_report_.full = changed ? "published" : "unchanged";
  if (!changed)
  {
    // `publish_document` decided nothing would change after all (the Lite already compiles this
    // document): the Lite is not temporary and there is nothing to catch up.
    {
      std::lock_guard<std::mutex> lock(catch_up_mutex_);
      async_full_ = AsyncFull{};
    }
    disarm_catch_up();
    return;
  }

  // The Lite is what the device hears until the render thread takes the Full over, so the flag a panel
  // shows stays true across the catch-up as well; `clear_lite_first_when_adopted` is what ends it.
  cost_.lite_first = true;

  std::size_t hold_frames = 0;
  CatchUpJob job;
  job.window_frames = catch_up_plan.window_frames;
  for (std::size_t i = 0; i < published_slots_.size() && job.chain_count < kMaxChains; ++i)
  {
    PlanSlot* slot = published_slots_[i];
    if (slot == nullptr || !slot->catch_up.load(std::memory_order_acquire))
      continue;
    job.slots[job.chain_count] = slot;
    job.channel[job.chain_count] = slot->input_channel;
    job.frames[job.chain_count] =
      i < catch_up_plan.chains.size() ? catch_up_plan.chains[i].frames : catch_up_plan.window_frames;
    // P8's patience, per chain, before the render thread gives up on the replay (2026-10-10). The
    // window that covers a model's receptive field is filled at the speed of the audio clock, so the
    // hold has to be at least that long -- a fixed quarter second expired first on the pedal, and the
    // plan was taken over cold with the window one block short. Written atomically: the slot may
    // already be published and waiting, so the render thread can be reading this field as it is set.
    slot->catch_up_hold_frames.store(catch_up_hold_budget_frames(job.frames[job.chain_count]),
                                     std::memory_order_relaxed);
    hold_frames = std::max<std::size_t>(
        hold_frames, static_cast<std::size_t>(slot->catch_up_hold_frames.load(std::memory_order_relaxed)));
    ++job.chain_count;
  }
  if (job.chain_count == 0)
  {
    // Nothing was marked -- no catch-up was possible for this document -- so the Full is simply what
    // is playing from here, and the Lite's flag ends with it.
    {
      std::lock_guard<std::mutex> lock(catch_up_mutex_);
      async_full_ = AsyncFull{};
    }
    if (catch_up_report_.replay != "busy")
      catch_up_report_.replay = "none";
    catch_up_report_.full = "published";
    disarm_catch_up();
    return;
  }

  catch_up_report_.replay = "running";
  catch_up_report_.hold_frames = hold_frames;
  start_catch_up_job(job);
}

void Daemon::service_catch_up_report()
{
  const uint64_t want = catch_up_job_id_.load(std::memory_order_acquire);

  // The flight recorder is folded in on every pass, not only when the job is over: a catch-up that is
  // still filling is exactly the one worth looking at, and `progress`/`fill`/`window` are what say
  // which phase it is in and how far the window got.
  const char* progress = catch_up_progress_.load(std::memory_order_relaxed);
  const char* fill = catch_up_fill_.load(std::memory_order_relaxed);
  catch_up_report_.progress = progress == nullptr ? "idle" : progress;
  catch_up_report_.fill = fill == nullptr ? "none" : fill;
  catch_up_report_.window_held = catch_up_window_held_.load(std::memory_order_relaxed);
  catch_up_report_.window_contiguous = catch_up_window_contiguous_.load(std::memory_order_relaxed);
  catch_up_report_.window_blocks = catch_up_window_blocks_.load(std::memory_order_relaxed);
  catch_up_report_.window_need_blocks = catch_up_window_need_.load(std::memory_order_relaxed);
  catch_up_report_.history_block_frames = catch_up_history_period_.load(std::memory_order_relaxed);
  const int device_period = catch_up_device_period_.load(std::memory_order_relaxed);
  catch_up_report_.device_period_size =
    device_period != 0 ? device_period : static_cast<int>(active_period_.load(std::memory_order_relaxed));
  catch_up_report_.period_mismatch = catch_up_period_mismatch_.load(std::memory_order_relaxed);
  catch_up_report_.hold_exact = catch_up_hold_exact_.load(std::memory_order_relaxed);
  catch_up_report_.hold_abandoned = catch_up_hold_abandoned_.load(std::memory_order_relaxed);
  catch_up_report_.hold_exact_at = catch_up_hold_exact_at_.load(std::memory_order_relaxed);
  catch_up_report_.hold_abandoned_at = catch_up_hold_abandoned_at_.load(std::memory_order_relaxed);
  // The newest block the catch-up thread had fed and executed, from counters rather than from the
  // slots: a slot stops being a catch-up slot the moment the render thread takes it over, and this
  // report is built after that -- which is exactly when the numbers are worth reading.
  catch_up_report_.fed_seq = catch_up_fed_seq_.load(std::memory_order_relaxed);
  catch_up_report_.executed_seq = catch_up_executed_seq_.load(std::memory_order_relaxed);

  if (want == 0)
    return;
  catch_up_report_.running = catch_up_busy_.load(std::memory_order_acquire) ||
                             catch_up_done_id_.load(std::memory_order_acquire) != want;
  if (catch_up_done_id_.load(std::memory_order_acquire) == want)
  {
    switch (catch_up_done_outcome_.load(std::memory_order_relaxed))
    {
    case 1: catch_up_report_.replay = "exact"; break;
    case 2: catch_up_report_.replay = "gap"; break;
    case 3: catch_up_report_.replay = "no_input"; break;
    case 4: catch_up_report_.replay = "abandoned"; break;
    default: break;
    }
    catch_up_report_.blocks = catch_up_done_blocks_.load(std::memory_order_relaxed);
  }

  // The job is over when the catch-up thread is no longer in it -- which includes the handover, which
  // sets `busy` before the thread runs. Then the phase parks, so the next two-step publish can start.
  if (!catch_up_busy_.load(std::memory_order_acquire))
  {
    std::lock_guard<std::mutex> lock(catch_up_mutex_);
    if (async_full_.phase == AsyncFull::Phase::CatchingUp)
      async_full_ = AsyncFull{};
  }
}

void Daemon::clear_lite_first_when_adopted()
{
  if (!cost_.lite_first)
    return;
  // The Full has to have *landed*: while it is still compiling, the published document is the Lite and
  // the audible check below would pass trivially, clearing the flag the moment it was set.
  if (catch_up_report_.full != "published")
    return;
  const DocRuntime& doc = active_document();
  if (doc.audible_generation.load(std::memory_order_acquire) != generation_ ||
      doc.transition_active.load(std::memory_order_acquire))
    return;
  // The Full the Lite was standing in for is what the device is playing now: the trim is no longer a
  // thing the player is hearing, which is the moment D6's flag is about.
  cost_.lite_first = false;
}

nlohmann::json Daemon::catch_up_json() const
{
  nlohmann::json json;
  json["state"] = catch_up_report_.state;
  json["replay"] = catch_up_report_.replay.empty() ? "none" : catch_up_report_.replay;
  json["full"] = catch_up_report_.full.empty() ? "idle" : catch_up_report_.full;
  json["frames"] = catch_up_report_.frames;
  json["blocks"] = catch_up_report_.blocks;
  json["running"] = catch_up_report_.running;
  json["hold_frames"] = catch_up_report_.hold_frames;
  if (!catch_up_report_.detail.empty())
    json["detail"] = catch_up_report_.detail;

  // P8's flight recorder (2026-10-10): the input history as it stands, and what the catch-up thread
  // last made of it. `replay: no_input` on its own cannot say whether the ring was never written,
  // whether the window never covered it, or whether the replay refused the block size -- and the
  // pedal has no debugger and no ptrace, so this object is the only place that question can be asked.
  // Every field is a relaxed load of a counter that belongs to one thread.
  json["ring"] = {{"armed", catch_up_input_.armed()},
                  {"configured", catch_up_input_.configured()},
                  {"block_frames", catch_up_input_.block_frames()},
                  {"channels", catch_up_input_.channels()},
                  {"blocks", catch_up_input_.blocks()},
                  {"written", catch_up_input_.written()},
                  {"consumed", catch_up_input_.consumed()},
                  {"dropped", catch_up_input_.dropped()},
                  {"head", catch_up_input_.head()},
                  {"tail", catch_up_input_.tail()},
                  {"newest_seq", catch_up_input_.newest_seq()},
                  {"oldest_seq", catch_up_input_.oldest_seq()}};
  json["window"] = {{"held", catch_up_report_.window_held},
                    {"contiguous", catch_up_report_.window_contiguous},
                    {"blocks", catch_up_report_.window_blocks},
                    {"need", catch_up_report_.window_need_blocks}};
  json["progress"] = catch_up_report_.progress;
  json["fill"] = catch_up_report_.fill;
  json["history_block_frames"] = catch_up_report_.history_block_frames;
  json["device_period_size"] = catch_up_report_.device_period_size;
  json["period_mismatch"] = catch_up_report_.period_mismatch;
  json["hold"] = {{"exact", catch_up_report_.hold_exact},
                  {"abandoned", catch_up_report_.hold_abandoned},
                  {"exact_at", catch_up_report_.hold_exact_at},
                  {"abandoned_at", catch_up_report_.hold_abandoned_at}};
  json["seq"] = {{"fed", catch_up_report_.fed_seq}, {"executed", catch_up_report_.executed_seq}};
  return json;
}

int Daemon::catch_up_hold_frames() const noexcept
{
  unsigned period = active_period_.load();
  if (period == 0)
    period = config_.period_size;
  const std::size_t blocks = std::max<std::size_t>(1, kCatchUpHoldFrames / std::max(1u, period));
  return static_cast<int>(blocks * period);
}

int Daemon::catch_up_hold_budget_frames(std::size_t chain_frames) const noexcept
{
  // The chain's memory plus the margin, floored at the old fixed hold and bounded by
  // `kMaxCatchUpHoldFrames`. Rounded up to a whole block, because the render thread counts in blocks
  // and a budget that is not a multiple of the period can expire half a block early.
  unsigned period = active_period_.load();
  if (period == 0)
    period = config_.period_size;
  period = std::max(1u, period);
  const std::size_t want = std::min(kMaxCatchUpHoldFrames, chain_frames + kCatchUpHoldMarginFrames);
  const std::size_t at_least = std::max<std::size_t>(kCatchUpHoldFrames, want);
  const std::size_t blocks = (at_least + period - 1) / period;
  return static_cast<int>(blocks * period);
}

void Daemon::write_input_history() noexcept
{
  // The one line an ordinary block pays for this feature: a relaxed load of a flag that is false
  // unless a two-step publish is in flight.
  if (!catch_up_input_.armed())
    return;

  const BackendInfo& info = device_->info();
  const int block_frames = catch_up_input_.block_frames();
  if (static_cast<int>(info.period_size) != block_frames)
  {
    // A device whose period is not the one the history was sized for: the block cannot be recorded
    // without breaking the block alignment a replay depends on, so nothing is, and the catch-up will
    // say it had no input rather than replaying a window with the wrong seams in it. Counted, because
    // a ring that is never written and a window that never covers look identical from a client, and
    // this is the one cause of the first that leaves no trace anywhere else.
    catch_up_period_mismatch_.fetch_add(1, std::memory_order_relaxed);
    catch_up_device_period_.store(static_cast<int>(info.period_size), std::memory_order_relaxed);
    return;
  }

  float* block = catch_up_input_.acquire(input_sequence_.load(std::memory_order_relaxed));
  if (block == nullptr)
    return; // the ring is full: counted by the ring, and the catch-up will see the hole

  const std::size_t width = info.bytes_per_sample;
  const unsigned capture = info.capture_channels;
  for (unsigned c = 0; c < catch_up_input_.channels(); ++c)
  {
    float* plane = block + static_cast<std::size_t>(c) * block_frames;
    if (c >= capture)
    {
      std::fill(plane, plane + block_frames, 0.0f);
      continue;
    }
    for (unsigned i = 0; i < static_cast<unsigned>(block_frames); ++i)
      plane[i] = pcm_decode(capture_buffer_.data() +
                              (static_cast<std::size_t>(i) * capture + c) * width,
                            info.format);
  }
  catch_up_input_.publish();
}

void Daemon::catch_up_loop()
{
  for (;;)
  {
    CatchUpJob job;
    bool compile = false;
    {
      std::unique_lock<std::mutex> lock(catch_up_mutex_);
      catch_up_wake_.wait(lock, [this] {
        return catch_up_job_ready_ || async_full_.phase == AsyncFull::Phase::Compiling ||
               catch_up_quit_.load(std::memory_order_acquire);
      });
      if (catch_up_quit_.load(std::memory_order_acquire))
        return; // stop() is the only thing that sets it, and it is not waiting for this work
      if (async_full_.phase == AsyncFull::Phase::Compiling)
        compile = true;
      else if (catch_up_job_ready_)
      {
        job = catch_up_job_;
        catch_up_job_ready_ = false;
      }
      else
      {
        continue; // the phase moved under us: look again rather than serve nothing
      }
    }
    if (compile)
      compile_async_full();
    else
      serve_catch_up(job);
  }
}

void Daemon::compile_async_full()
{
  // The compile the control thread did not wait for: every chain of P8's Full, into its own plan.
  // Nothing here touches the daemon's published state -- that is the whole point of the split.
  PrebuiltPlans built;
  std::string error;
  std::vector<graph::Graph> graphs;
  render::CompileOptions options;
  std::vector<int> inputs;
  std::vector<int> outputs;
  uint64_t generation = 0;
  bool catching_up = false;
  {
    std::lock_guard<std::mutex> lock(catch_up_mutex_);
    graphs = async_full_.graphs;
    options = async_full_.options;
    inputs = async_full_.input_channel;
    outputs = async_full_.output_channel;
    generation = async_full_.generation;
    catching_up = async_full_.catch_up.replayable;
  }

  built.resize(graphs.size());
  for (std::size_t i = 0; i < graphs.size(); ++i)
  {
    built[i] = compile_chain_slot(graphs[i], options, generation, inputs[i], outputs[i], catching_up, error);
    if (built[i] == nullptr)
    {
      error = "chain " + std::to_string(i) + ": " + error;
      break;
    }
  }

  std::lock_guard<std::mutex> lock(catch_up_mutex_);
  if (async_full_.phase != AsyncFull::Phase::Compiling)
  {
    // Superseded while compiling: the plans are nobody's, and they go out of scope here.
    return;
  }
  if (built.empty() || built.back() == nullptr)
  {
    async_full_.compile_error = error;
    async_full_.prebuilt.clear();
  }
  else
  {
    async_full_.prebuilt = std::move(built);
    async_full_.compile_error.clear();
  }
  async_full_.compiled = true;
  async_full_.phase = AsyncFull::Phase::AwaitingInstall;
  // No wake: the control thread polls -- its own cadence, and every request -- and installs there.
}

void Daemon::serve_catch_up(const CatchUpJob& job)
{
  catch_up_busy_.store(true, std::memory_order_release);
  const uint64_t id = job.id;
  int outcome = 3; // "no_input" until a window is replayed
  std::size_t blocks = 0;
  std::size_t frames = 0;

  // The window the job needs, and the blocks the ring holds beyond it. The ring has been filling
  // since the request was armed -- through both compiles -- so the newest blocks are already history
  // by the time the plans exist; what is drained here is the tail of that.
  const std::size_t need = job.window_frames;
  // The block the replay feeds is the block the device renders, which is what a block-delay node's
  // state is pinned to; a plan compiled for a longer quantum still takes it.
  const std::size_t period =
    catch_up_input_.block_frames() > 0 ? static_cast<std::size_t>(catch_up_input_.block_frames()) : 64;
  catch_up_window_.configure(need, catch_up_input_.channels(), static_cast<int>(period));
  catch_up_scratch_.assign(period, 0.0f);

  const auto now = [] { return std::chrono::steady_clock::now(); };
  const auto deadline = now() + std::chrono::milliseconds(2000);
  float* scratch = catch_up_scratch_.data();

  // The flight recorder: what the window came to, and why the loop below stopped. Written as the loop
  // goes so a poll taken *while* a catch-up is stuck says which phase it is stuck in, not only what
  // the outcome was. `need_blocks` is what `covers` asks for, and reporting it beside what the window
  // actually held is the whole of "the window never covered" against "the window never filled".
  const auto publish_window = [this, need, period] {
    catch_up_window_held_.store(catch_up_window_.held(), std::memory_order_relaxed);
    catch_up_window_contiguous_.store(catch_up_window_.contiguous_blocks(), std::memory_order_relaxed);
    catch_up_window_blocks_.store(catch_up_window_.blocks(), std::memory_order_relaxed);
    catch_up_window_need_.store(period == 0 ? 0 : (need + period - 1) / period, std::memory_order_relaxed);
    catch_up_history_period_.store(catch_up_input_.block_frames(), std::memory_order_relaxed);
    catch_up_device_period_.store(static_cast<int>(active_period_.load(std::memory_order_relaxed)),
                                  std::memory_order_relaxed);
  };
  catch_up_progress_.store(kCatchUpProgress[1], std::memory_order_relaxed); // filling
  catch_up_fill_.store(kCatchUpFill[0], std::memory_order_relaxed);
  publish_window();

  // 1. Fill a window that covers what every chain needs, contiguously. The plan's state can only be
  //    made exact from a window with no holes in it, so a ring that dropped a block inside the
  //    window is waited out rather than papered over: the history rolls on and the next blocks are
  //    contiguous again.
  //
  // The window ends at the newest block that is *there* -- not at the newest the device has rendered:
  // a producer that is running ahead (an unpaced `file` or `null` backend) would otherwise keep this
  // loop chasing a head it can never reach. Whatever arrives after the window is fed by the mirror
  // phase below, which is the same input and the same plans, so stopping here costs nothing.
  std::size_t chased = 0;
  for (;;)
  {
    const float* data = nullptr;
    uint64_t seq = 0;
    if (catch_up_input_.take(data, seq))
    {
      catch_up_window_.append(data, seq);
      catch_up_input_.give_back();
      if (catch_up_window_.covers(need))
      {
        if (++chased > 64 || !catch_up_input_.has_data())
        {
          catch_up_fill_.store(kCatchUpFill[1], std::memory_order_relaxed); // need_met
          break; // a full, contiguous window: this is the history the Full is caught up from
        }
      }
      else
      {
        chased = 0;
      }
      continue;
    }
    if (catch_up_window_.covers(need))
    {
      catch_up_fill_.store(kCatchUpFill[1], std::memory_order_relaxed); // need_met
      break; // drained to the head, and what is held covers every chain
    }
    if (!catch_up_input_.armed())
    {
      catch_up_fill_.store(kCatchUpFill[4], std::memory_order_relaxed); // unarmed
      outcome = 3;
      break;
    }
    if (catch_up_quit_.load(std::memory_order_acquire))
    {
      catch_up_fill_.store(kCatchUpFill[5], std::memory_order_relaxed); // quit
      outcome = 3;
      break;
    }
    if (now() > deadline)
    {
      // No device rendering, or one too slow to fill a window: say so and let the render thread fade
      // the Full in cold rather than holding the press on the Lite.
      catch_up_fill_.store(kCatchUpFill[3], std::memory_order_relaxed); // deadline
      outcome = 3;
      break;
    }
    publish_window(); // a poll during a fill that is not finishing says what it has
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  publish_window();
  catch_up_progress_.store(kCatchUpProgress[2], std::memory_order_relaxed); // replaying
  // 2. Replay it, oldest block first, one plan at a time. Each plan is claimed for the duration, so
  //    the render thread cannot take one over while it is being fed. A chain is judged against *its
  //    own* memory rather than the longest chain's -- they are replayed together but they do not need
  //    the same history -- and "exact" is only claimed when every one of them was covered.
  bool any_replayed = false;
  bool all_covered = true;
  for (unsigned c = 0; c < job.chain_count; ++c)
  {
    PlanSlot* slot = job.slots[c];
    if (slot == nullptr || slot->plan == nullptr || slot->catch_up_abandoned.load(std::memory_order_acquire))
      continue;
    if (!claim_catch_up(slot->catch_up_owner, CatchUpOwner::CatchUp))
      continue; // the render thread has it: it has given up waiting and taken it over
    const ReplayResult replay =
      replay_window(*slot->plan, catch_up_window_, static_cast<unsigned>(job.channel[c]), job.frames[c], scratch);
    if (replay.covered)
    {
      // The state is "as of" the last block replayed, which is what the render thread's hand-over
      // reads (`catch_up_ready`); `catch_up_seq` records the same block as the state itself.
      slot->catch_up_seq.store(replay.last_seq, std::memory_order_release);
      slot->catch_up_ready.store(replay.last_seq, std::memory_order_release);
      catch_up_fed_seq_.store(replay.last_seq, std::memory_order_relaxed);
      catch_up_executed_seq_.store(replay.last_seq, std::memory_order_relaxed);
      slot->catch_up_blocks.fetch_add(replay.blocks, std::memory_order_relaxed);
      blocks = std::max(blocks, replay.blocks);
      frames = std::max(frames, replay.frames);
      any_replayed = true;
    }
    else
    {
      all_covered = false;
    }
    release_catch_up(slot->catch_up_owner);
  }
  if (any_replayed)
    outcome = all_covered ? 1 : 2;
  // Nothing replayed at all leaves `outcome` at "no input", which is what the fill loop decided.

  // The window as the replay left it: the fill loop's last snapshot is taken before the replay runs,
  // and what a `no_input` needs to be read against is what was held when it was refused.
  publish_window();

  // The render thread is told what the replay was worth before the mirroring starts: the device's
  // hold on the Full is released by the plan's own sequence, and `engine.status` reports the outcome
  // from that point on.
  catch_up_done_blocks_.store(blocks, std::memory_order_relaxed);
  catch_up_done_frames_.store(frames, std::memory_order_relaxed);
  catch_up_done_outcome_.store(outcome, std::memory_order_release);
  catch_up_done_id_.store(id, std::memory_order_release);
  catch_up_wake_.notify_all();

  // 3. Keep them current. From here the plans are fed every block the device renders until the render
  //    thread takes them over -- which it does when the plan's state is exactly one block behind what
  //    it is about to render -- or until it gives up and takes them anyway. This is what closes the
  //    gap between the window that was replayed and the moment the crossfade starts, which is not a
  //    gap a replay of the past can close on its own.
  catch_up_progress_.store(kCatchUpProgress[3], std::memory_order_relaxed); // mirroring
  std::size_t mirrored = 0;
  for (;;)
  {
    bool wanted = false;
    for (unsigned c = 0; c < job.chain_count; ++c)
    {
      PlanSlot* slot = job.slots[c];
      if (slot != nullptr && slot->catch_up.load(std::memory_order_acquire) &&
          !slot->catch_up_abandoned.load(std::memory_order_acquire))
        wanted = true;
    }
    if (!wanted || catch_up_quit_.load(std::memory_order_acquire))
      break;

    const float* data = nullptr;
    uint64_t seq = 0;
    if (!catch_up_input_.take(data, seq))
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      continue;
    }
    for (unsigned c = 0; c < job.chain_count; ++c)
    {
      PlanSlot* slot = job.slots[c];
      if (slot == nullptr || slot->plan == nullptr || !slot->catch_up.load(std::memory_order_acquire) ||
          slot->catch_up_abandoned.load(std::memory_order_acquire))
        continue;
      const unsigned channel = static_cast<unsigned>(job.channel[c]);
      if (channel >= catch_up_input_.channels())
        continue;
      if (!claim_catch_up(slot->catch_up_owner, CatchUpOwner::CatchUp))
        continue;
      const float* plane = data + static_cast<std::size_t>(channel) * period;
      slot->plan->execute(plane, scratch, static_cast<int>(period));
      // Published after the block has been fed, so a render thread that reads it can only ever be told
      // "not yet" for a block that is already there, never "yes" for one that is not. The two stores
      // are in this order for the same reason the hand-over reads the first of them.
      slot->catch_up_ready.store(seq, std::memory_order_release);
      catch_up_fed_seq_.store(seq, std::memory_order_relaxed);
      slot->catch_up_seq.store(seq, std::memory_order_release);
      catch_up_executed_seq_.store(seq, std::memory_order_relaxed);
      slot->catch_up_blocks.fetch_add(1, std::memory_order_relaxed);
      release_catch_up(slot->catch_up_owner);
      ++mirrored;
    }
    catch_up_input_.give_back();
  }

  catch_up_done_blocks_.store(blocks + mirrored, std::memory_order_relaxed);
  // The ring and the window are this thread's; `catch_up_report_` is the control thread's, and it
  // folds `catch_up_busy_` in on its own pass (service_catch_up_report).
  catch_up_progress_.store(kCatchUpProgress[4], std::memory_order_relaxed); // done
  catch_up_input_.disarm();
  catch_up_window_.clear();
  catch_up_busy_.store(false, std::memory_order_release);
}

void Daemon::advance_catch_up(DocRuntime& doc, int frames) noexcept
{
  const uint64_t sequence = input_sequence_.load(std::memory_order_relaxed);
  const uint64_t previous_block = sequence > 0 ? sequence - 1 : 0;
  for (int i = 0; i < doc.chain_count.load(std::memory_order_relaxed); ++i)
  {
    ChainRuntime& chain = doc.chains[i];
    PlanSlot* slot = chain.pending;
    if (slot == nullptr || !slot->catch_up.load(std::memory_order_acquire))
      continue;

    // Bounded patience: a catch-up that never arrives must not leave the player on the Lite for ever.
    // The bound is this chain's own -- its memory plus a margin, floored at `kCatchUpHoldFrames` --
    // because the window it is waiting for is filled at the speed of the audio clock (see
    // `PlanSlot::catch_up_hold_frames`). It is a *bound*, not a wait: the takeover below happens the
    // block the plan's own sequence becomes current, which is normally the same block the window
    // covers.
    if (!slot->catch_up_abandoned.load(std::memory_order_relaxed))
    {
      chain.catch_up_frames_held += frames;
      const int hold = slot->catch_up_hold_frames.load(std::memory_order_relaxed);
      const int budget = hold > 0 ? hold : catch_up_hold_frames();
      if (chain.catch_up_frames_held > budget)
      {
        slot->catch_up_abandoned.store(true, std::memory_order_release);
        catch_up_hold_abandoned_.fetch_add(1, std::memory_order_relaxed);
        catch_up_hold_abandoned_at_.store(static_cast<uint64_t>(chain.catch_up_frames_held),
                                          std::memory_order_relaxed);
      }
    }

    // The state is the state a plan that had been running would have when this has reached the block
    // just rendered: the catch-up thread feeds whole blocks in order, so "fed through N" is "holds
    // everything up to and including N" -- which is what the plan is about to be handed, with the
    // current block still to come. A comparison, not an equality, because the catch-up thread may be
    // behind rather than ahead (an unpaced producer runs the device far faster than the replay can
    // feed it): behind means wait, and waiting is bounded by the patience above.
    const uint64_t fed_through = slot->catch_up_ready.load(std::memory_order_acquire);
    const bool exact = fed_through >= previous_block;
    const bool abandoned = slot->catch_up_abandoned.load(std::memory_order_acquire);
    // With nothing playing for this chain there is no continuity to get right -- the plan is the
    // first one it has -- so it goes in as soon as the catch-up thread is out of it.
    const bool nothing_playing = chain.current == nullptr;
    if (!exact && !abandoned && !nothing_playing)
      continue; // still being caught up: the Lite plays on
    if (doc.transitioning_chain >= 0 && !nothing_playing)
      continue; // one structural transition at a time, as everywhere else

    // The claim is what makes this safe rather than merely likely: while it succeeds, the catch-up
    // thread is not inside the plan, and the last block it replayed is the one before this one.
    if (!claim_catch_up(slot->catch_up_owner, CatchUpOwner::Render))
      continue;
    if (exact)
    {
      catch_up_hold_exact_.fetch_add(1, std::memory_order_relaxed);
      catch_up_hold_exact_at_.store(static_cast<uint64_t>(chain.catch_up_frames_held), std::memory_order_relaxed);
    }
    slot->catch_up.store(false, std::memory_order_release);
    chain.pending = nullptr;
    chain.catch_up_frames_held = 0;

    if (chain.current == nullptr)
    {
      // The first plan of a chain, adopted rather than faded in -- the same path `drain_commands`
      // takes for one, kept here because this plan may not be touched until the claim above.
      PlanSlot* adopt = slot;
      if (adopt->then != nullptr)
      {
        PlanSlot* final_slot = adopt->then;
        adopt->then = nullptr;
        reclaimer_.retire(adopt, &delete_plan_slot);
        adopt = final_slot;
      }
      chain.next = nullptr;
      chain.current = adopt;
      chain.audible_generation.store(adopt->generation);
      chain.adopted_generation.store(adopt->generation);
      chain.target_generation.store(adopt->generation);
      chain.transition_active.store(false);
      update_aggregate_state(doc);
      continue;
    }
    start_transition(doc, i, slot);
  }
}

void Daemon::load_cost_table()
{
  cost_table_ = CostTable::load(config_.cost_table);
  if (!cost_table_.ok)
  {
    // Only when the daemon is being talkative: a missing table is not a fault, it is a device nobody
    // has measured (D8 charges every unit its unknown cost and the headroom still refuses what does
    // not fit), and `engine.status.cost` and the `cost_table_missing` issue both say so on demand.
    if (config_.verbose)
      std::fprintf(stderr,
                   "[namchaind] cost: no usable table at '%s' (%s): every unit costs its unknown value "
                   "(NAM %s, IR %s, node %s of a core) and a rig over the headroom is refused anyway\n",
                   config_.cost_table.c_str(), cost_table_.detail.c_str(),
                   format_cost(cost_table_.unknown_nam).c_str(), format_cost(cost_table_.unknown_ir).c_str(),
                   format_cost(cost_table_.unknown_node).c_str());
    return;
  }
  if (config_.verbose)
    std::fprintf(stderr, "[namchaind] cost: %zu row(s) from %s (host %s, measured %s, engine %s, %s)\n",
                 cost_table_.rows().size(), cost_table_.path.c_str(), cost_table_.host.c_str(),
                 cost_table_.measured.c_str(), cost_table_.engine_commit.c_str(), cost_table_.detail.c_str());
}

void Daemon::republish_after_rescan()
{
  if (missing_assets_.empty() || current_document_.chains.empty())
    return;
  // A copy: publishing assigns current_document_, and must not read from what it is overwriting.
  const graph::Document document = current_document_;
  std::string error;
  std::string code;
  // Nobody asked for this publish, so nobody can be told "no": a model that has arrived and puts the
  // document over the model budget plays, and says so, rather than staying stood in for.
  if (publish_document(document, current_rig_, current_source_, current_base_dir_, error, &code,
                       /*admit_over_budget=*/true))
  {
    if (config_.verbose)
      std::fprintf(stderr, "[namchaind] library rescanned: %zu asset%s still missing\n", missing_assets_.size(),
                   missing_assets_.size() == 1 ? "" : "s");
  }
  else
    std::fprintf(stderr, "[namchaind] library rescanned, but the rig did not republish: %s\n", error.c_str());
}

/// \brief What a prepare produced, as a string a second prepare can be compared against.
///
/// A publish prepared on one thread and installed on another (P8's Full) is only valid if nothing it
/// depended on moved in between: the resolved document, which models the budget trimmed, the warm
/// documents the charge was computed for, and the generation the plans were built for. This is that
/// check -- one string, built the same way both times.
std::unique_ptr<PlanSlot> Daemon::compile_chain_slot(const graph::Graph& graph, const render::CompileOptions& options,
                                                     uint64_t generation, int input_channel, int output_channel,
                                                     bool catch_up, std::string& error)
{
  auto slot = std::make_unique<PlanSlot>(kArenaBytes);
  slot->plan = graph::RenderPlan::compile(graph, options, slot->arena, error);
  if (slot->plan == nullptr)
    return nullptr;
  // The first process() call on a freshly built node is tens of times its steady-state cost, and a
  // stall that long can drain the device ring. It is control-thread work -- or catch-up-thread work,
  // which is also off the render path -- before publication (plan.md §3.3).
  slot->plan->prewarm();
  slot->input_channel = input_channel;
  slot->output_channel = output_channel;
  slot->generation = generation;
  // P8: this plan has never rendered, so its state is silence. The catch-up thread replays the input
  // the device has just been playing into it before the render thread is allowed to fade it in; until
  // then the render thread holds it in `pending`.
  if (catch_up)
    slot->catch_up.store(true, std::memory_order_release);
  return slot;
}

std::string Daemon::publish_stamp(const PreparedPublish& prepared)
{
  std::string stamp = graph::document_to_json(prepared.resolved);
  stamp += "\n#warm=" + std::to_string(prepared.cost.warm_documents);
  stamp += "\n#gen=" + std::to_string(prepared.generation);
  stamp += "\n#catch=" + std::string(prepared.catching_up ? "1" : "0");
  stamp += "\n#slim=";
  for (const CostedNode& node : prepared.cost.nodes)
  {
    if (node.slimmed)
      stamp += std::to_string(node.chain_index) + "," + std::to_string(node.node_index) + ";";
  }
  return stamp;
}

bool Daemon::prepare_publish(const graph::Document& document, const std::string& path, const std::string& source,
                             const std::string& base_dir, bool admit_over_budget, bool lite_first, bool catching_up,
                             PreparedPublish& prepared, std::string& error, std::string* error_code)
{
  const graph::Validation validation = graph::validate(document);
  if (!validation.ok)
  {
    error = validation.message;
    return false;
  }
  if (document.chains.size() > static_cast<std::size_t>(kMaxChains))
  {
    error = "a document may hold at most " + std::to_string(kMaxChains) + " chains, this one has " +
            std::to_string(document.chains.size());
    return false;
  }

  // Model and IR references are resolved on a *copy*: the document the engine remembers and hands
  // back is the one the client wrote, so applying what `rig.get` returned is a fixed point rather
  // than a rewrite of every reference -- and a client keeps seeing its own ids rather than this
  // device's paths (docs/assets.md).
  //
  // The order is worth stating, because the two steps can both answer. A reference that names a file
  // relative to the document is resolved first, exactly as it was before the registry existed, so a
  // hand-written rig that names the model sitting beside it keeps meaning that model. What is left
  // is looked up in the library: an id, or a relative filename that matches one exactly. The
  // alternative -- the library first -- would let a library entry shadow the file a rig was written
  // against, and would make the daemon and the offline tools resolve the same rig differently.
  graph::Document resolved = document;
  graph::resolve_relative_paths(resolved, base_dir);
  std::vector<assets::MissingAsset> missing;
  if (!assets::resolve_document(resolved, assets_, base_dir, error, &missing))
  {
    if (error_code != nullptr)
      *error_code = "asset_missing";
    return false;
  }

  // The cost table, on the resolved copy: what it trims is a different model compiled from the same
  // reference, so the chains it touches compare as changed below, and the document a client wrote
  // still names what it named (docs/daemon.md, "Cost and admission").
  //
  // The rig is the unit, not the chain (D1): a rig renders on one core, all of its chains, so what is
  // admitted is the whole document against one core's headroom. Where the cost model's added-up
  // assumption is wrong -- two models crowding one core's cache cost more than either alone -- the
  // measurement is what knows, because a row's 1/n was measured at the fit point (D2).
  //
  // `lite_first` (P8) trims every slimmable model whatever the budget says, so this publish compiles
  // in about a third of the time and starts playing; the Full is published over it afterwards
  // (publish_lite_first). It is still admission: a rig that is over with everything trimmed is over.
  CostOutcome cost = apply_cost_table(resolved, cost_table_, units_, static_cast<double>(config_.sample_rate),
                                      static_cast<int>(config_.period_size), warm_documents(), lite_first);
  {
    // The reference as the client wrote it, not this device's resolved path: a message that says
    // which block to swap has to name the block the user can see (docs/assets.md).
    const graph::Document& written = document;
    for (CostedNode& node : cost.nodes)
    {
      if (node.chain_index < written.chains.size() &&
          node.node_index < written.chains[node.chain_index].graph.nodes.size())
      {
        const graph::NodeSpec& declared = written.chains[node.chain_index].graph.nodes[node.node_index];
        const std::string reference =
          string_param(declared, declared.type == "nc.cab.ir" ? "ir" : "model");
        if (!reference.empty())
          node.reference = reference;
      }
    }
  }
  if (cost.over && !admit_over_budget)
  {
    error = "the units in this document cost " + format_cost(cost.cost) +
            " of a core together, more than the " + format_cost(cost.headroom) + " a rig may have";
    if (!cost.has_table)
      error += " (there is no readable cost table at '" + cost.table +
               "', so every unit costs its unknown value)";
    error += ", with every model that can be trimmed trimmed: " + describe_costs(cost, document.chains.size() > 1);
    if (error_code != nullptr)
      *error_code = "over_budget";
    return false;
  }

  render::CompileOptions options;
  options.max_quantum = static_cast<int>(config_.period_size);
  options.sample_rate = static_cast<double>(config_.sample_rate);
  // A plan built with the feature off has no probes at all, which is what makes `levels` cost
  // nothing per sample rather than a branch per node per quantum (CompileOptions::levels).
  options.levels = config_.levels;
  options.levels_first_frame = levels_first_frame_;
  options.levels_publish_period = levels_publish_period_;

  // Which chains actually changed. An unchanged chain keeps the plan it has: republishing it would
  // recompile it -- reloading every model on this thread -- and crossfade it, for an edit somebody
  // made to a different chain.
  //
  // Compared as resolved, not as written: a chain whose model has since arrived in the library (or
  // gone from it) reads the same but compiles to something else.
  std::vector<bool> changed(document.chains.size(), true);
  std::size_t changed_count = document.chains.size();
  if (resolved.chains.size() == current_resolved_.chains.size())
  {
    changed_count = 0;
    for (std::size_t i = 0; i < resolved.chains.size(); ++i)
    {
      const graph::Chain& before = current_resolved_.chains[i];
      const graph::Chain& after = resolved.chains[i];
      changed[i] = before.id != after.id || before.name != after.name ||
                   before.input_channel != after.input_channel ||
                   before.output_channel != after.output_channel || !graph::same_graph(before.graph, after.graph);
      if (changed[i])
        ++changed_count;
    }
  }

  prepared.unchanged = changed_count == 0 && published_slots_.size() == document.chains.size();

  for (const graph::Chain& chain : document.chains)
  {
    if (chain.input_channel >= static_cast<int>(config_.capture_channels))
    {
      error = "chain '" + chain.id + "' reads capture channel " + std::to_string(chain.input_channel) +
              ", but capture_channels is " + std::to_string(config_.capture_channels);
      return false;
    }
    if (chain.output_channel >= static_cast<int>(config_.playback_channels))
    {
      error = "chain '" + chain.id + "' writes playback channel " + std::to_string(chain.output_channel) +
              ", but playback_channels is " + std::to_string(config_.playback_channels);
      return false;
    }
  }

  // A crossfade is the same length wherever it is: inside a chain for a local transition, or across the
  // whole chain for the render thread's own.
  unsigned rate = active_rate_.load();
  if (rate == 0)
    rate = config_.sample_rate;
  const int fade_frames = std::clamp(
    static_cast<int>(std::llround(config_.fade_ms * static_cast<double>(rate) / 1000.0)), 1, kMaxTransitionFrames);


  prepared.document = document;
  prepared.resolved = std::move(resolved);
  prepared.missing = std::move(missing);
  prepared.cost = cost;
  prepared.changed = std::move(changed);
  prepared.changed_count = changed_count;
  prepared.fade_frames = fade_frames;
  prepared.generation = generation_;
  prepared.count = document.chains.size();
  prepared.options = options;
  prepared.path = path;
  prepared.source = source;
  prepared.base_dir = base_dir;
  prepared.name = document.name;
  prepared.admit_over_budget = admit_over_budget;
  prepared.lite_first = lite_first;
  prepared.catching_up = catching_up;
  prepared.stamp = publish_stamp(prepared);
  return true;
}

bool Daemon::publish_document(const graph::Document& document, const std::string& path, const std::string& source,
                              const std::string& base_dir, std::string& error, std::string* error_code,
                              bool admit_over_budget, bool lite_first, const CatchUpPlan* catch_up,
                              PrebuiltPlans* prebuilt)
{
  // A catch-up publish is the Full of a `lite_first` request: its plans are replayed into before they
  // are heard (P8), which is only possible if they are the plan's own state to begin with.
  const bool catching_up = catch_up != nullptr && catch_up->replayable;

  // Everything that needs this thread's caches and no model load: validate, resolve, cost, and which
  // chains changed. Separated because P8's Full is *compiled* on the catch-up thread and installed
  // here, and both halves have to agree about what is being published -- the stamp is how they check.
  PreparedPublish prepared;
  if (!prepare_publish(document, path, source, base_dir, admit_over_budget, lite_first, catching_up, prepared,
                       error, error_code))
    return false;

  if (prepared.unchanged)
  {
    // Nothing about the running document would change. Where it came from is still worth recording --
    // it is what a later patch republishes under -- but the generation does not advance, because no
    // new plan exists and a client that polls for adoption should not see one.
    current_rig_ = prepared.path;
    current_source_ = prepared.source;
    current_base_dir_ = prepared.base_dir;
    current_name_ = prepared.name;
    current_document_ = prepared.document;
    missing_assets_ = std::move(prepared.missing);
    cost_ = std::move(prepared.cost);
    last_publish_at_ = std::chrono::steady_clock::now();
    last_transitions_.clear();
    return true;
  }

  graph::Document& resolved = prepared.resolved;
  CostOutcome& cost = prepared.cost;
  std::vector<bool>& changed = prepared.changed;
  const int fade_frames = prepared.fade_frames;
  const uint64_t generation = prepared.generation + 1;
  const std::size_t count = prepared.count;
  const render::CompileOptions& options = prepared.options;

  // Per chain: the slot to push (none for a chain that is unchanged, or that only ramps), and what the
  // chain's published plan becomes. Ramps are pushed after every plan, resolved against the plan whose
  // node indices they carry.
  std::vector<std::unique_ptr<PlanSlot>> built(count);
  std::vector<PlanSlot*> finals(count, nullptr);
  std::vector<PlanCommand> ramp_commands;
  std::vector<ChainTransition> transitions;
  std::size_t plans_built = 0;

  const auto resolve_ramps = [&](std::size_t index, PlanSlot* slot, const std::vector<graph::CarriedRamp>& ramps,
                                 std::vector<PlanCommand>& commands, std::string& why) {
    for (const graph::CarriedRamp& ramp : ramps)
    {
      std::size_t node_index = 0;
      uint32_t param_id = 0;
      if (!slot->plan->resolve_param(ramp.node, ramp.param, -1, node_index, param_id))
      {
        why = "'" + ramp.node + "." + ramp.param + "' cannot be ramped";
        return false;
      }
      PlanCommand command;
      command.kind = PlanCommand::Kind::SetParam;
      command.slot = slot;
      command.chain = static_cast<uint32_t>(index);
      command.generation = slot->generation;
      command.node = static_cast<uint32_t>(node_index);
      command.param = param_id;
      command.value = static_cast<float>(ramp.value);
      commands.push_back(command);
    }
    return true;
  };
  const auto resolve_bypasses = [&](std::size_t index, PlanSlot* slot,
                                    const std::vector<graph::CarriedBypass>& bypasses,
                                    std::vector<PlanCommand>& commands, std::string& why) {
    for (const graph::CarriedBypass& bypass : bypasses)
    {
      const int node_index = slot->plan->index_of(bypass.node);
      if (node_index < 0 || !slot->plan->node_bypassable(static_cast<std::size_t>(node_index)))
      {
        why = "'" + bypass.node + "' cannot be bypassed as a ramp";
        return false;
      }
      PlanCommand command;
      command.kind = PlanCommand::Kind::SetBypass;
      command.slot = slot;
      command.chain = static_cast<uint32_t>(index);
      command.generation = slot->generation;
      command.node = static_cast<uint32_t>(node_index);
      command.param = static_cast<uint32_t>(fade_frames);
      command.value = bypass.bypass ? 1.0f : 0.0f;
      commands.push_back(command);
    }
    return true;
  };

  for (std::size_t i = 0; i < count; ++i)
  {
    if (!changed[i])
      continue;
    const graph::Chain& chain = resolved.chains[i];
    ChainTransition record;
    record.chain = chain.id;

    // A local transition keeps what the edit did not touch and fades only what it changed
    // (docs/transitions.md, "Local transitions"). It shares instances with the plan the render thread is
    // playing for this chain, so it is planned only against that plan, settled, and only when it is the
    // same chain: a different chain in the same position is a different rig, and is crossfaded whole.
    //
    // A catch-up publish never takes this path: a shared instance would be run by the catch-up thread
    // and the render thread at the same time, which is exactly what a plan's ownership exists to
    // prevent. The whole chain is compiled fresh, and the catch-up replays into that.
    PlanSlot* base = i < published_slots_.size() ? published_slots_[i] : nullptr;
    const bool same_chain = !catching_up && base != nullptr && base->plan != nullptr &&
                            i < current_resolved_.chains.size() &&
                            current_resolved_.chains[i].id == chain.id &&
                            base->input_channel == chain.input_channel &&
                            base->output_channel == chain.output_channel;
    bool planned = false;
    if (same_chain)
    {
      std::string why;
      graph::Graph before;
      graph::Graph after;
      graph::LocalPlan local;
      std::set<std::string> unusable;
      for (std::size_t n = 0; n < base->plan->node_ids().size(); ++n)
      {
        if (base->plan->node_failed(n))
          unusable.insert(base->plan->node_ids()[n]);
      }
      // Room is left for every other chain's plan, so a chain that ramps cannot crowd one out.
      const std::size_t room = commands_.capacity() - std::min(commands_.capacity(), commands_.size() + count);
      if (!wait_until_settled(i))
      {
        why = "the chain was still changing";
      }
      else if (!graph::lower_graph(current_resolved_.chains[i].graph, before, why) ||
               !graph::lower_graph(chain.graph, after, why))
      {
        // The whole-chain compile below meets the same problem and reports it.
      }
      else if (graph::plan_local_transition(before, after, unusable, fade_frames, local, why))
      {
        if (local.ramps_only)
        {
          std::vector<PlanCommand> commands;
          if (ramp_commands.size() + local.ramps.size() + local.bypasses.size() > room)
            why = "too many values moved at once to ramp them";
          else if (resolve_ramps(i, base, local.ramps, commands, why) &&
                   resolve_bypasses(i, base, local.bypasses, commands, why))
          {
            ramp_commands.insert(ramp_commands.end(), commands.begin(), commands.end());
            finals[i] = base;
            record.kind = "ramps";
            record.ramps = static_cast<int>(local.ramps.size());
            record.bypasses = static_cast<int>(local.bypasses.size());
            planned = true;
          }
        }
        else
        {
          auto first = std::make_unique<PlanSlot>(kArenaBytes);
          std::unique_ptr<PlanSlot> second = local.instant ? nullptr : std::make_unique<PlanSlot>(kArenaBytes);
          graph::CarriedPlans plans;
          if (!graph::build_carried_plans(*base->plan, local, options, first->arena,
                                          local.instant ? first->arena : second->arena, plans, why))
          {
            why = "the local transition did not compile: " + why;
          }
          else
          {
            first->local = true;
            first->base = base;
            first->generation = generation;
            first->input_channel = chain.input_channel;
            first->output_channel = chain.output_channel;
            first->on_adopt = std::move(plans.on_adopt);
            PlanSlot* final_slot = first.get();
            if (local.instant)
            {
              first->plan = std::move(plans.final_plan);
            }
            else
            {
              first->plan = std::move(plans.transitional);
              first->fade_frames = fade_frames;
              first->on_then = std::move(plans.on_final);
              second->plan = std::move(plans.final_plan);
              second->generation = generation;
              second->input_channel = chain.input_channel;
              second->output_channel = chain.output_channel;
              final_slot = second.get();
              first->then = second.release();
            }
            std::vector<PlanCommand> commands;
            if (ramp_commands.size() + local.ramps.size() > room)
              why = "too many values moved at once to ramp them";
            else if (resolve_ramps(i, final_slot, local.ramps, commands, why))
            {
              ramp_commands.insert(ramp_commands.end(), commands.begin(), commands.end());
              finals[i] = final_slot;
              built[i] = std::move(first);
              ++plans_built;
              record.kind = local.instant ? "instant" : "local";
              record.fades = local.fades;
              record.kept = local.kept;
              record.created = local.created;
              record.retiring = local.retiring;
              record.ramps = static_cast<int>(local.ramps.size());
              planned = true;
            }
          }
        }
      }
      if (!planned)
        record.reason = why;
    }

    if (!planned)
    {
      // The whole chain, as it always was: a fresh plan, dual-rendered and crossfaded by the render
      // thread. A plan already compiled for exactly this chain -- P8's Full, compiled on the catch-up
      // thread while the Lite played -- is taken instead; the caller has vouched for it by stamp.
      std::unique_ptr<PlanSlot> slot;
      if (prebuilt != nullptr && i < prebuilt->size() && (*prebuilt)[i] != nullptr)
        slot = std::move((*prebuilt)[i]);
      else
      {
        slot = compile_chain_slot(chain.graph, options, generation, chain.input_channel, chain.output_channel,
                                  catching_up, error);
        if (slot == nullptr)
        {
          error = "chain '" + chain.id + "': " + error;
          return false;
        }
      }
      finals[i] = slot.get();
      built[i] = std::move(slot);
      ++plans_built;
      record.kind = "crossfade";
    }
    transitions.push_back(std::move(record));
  }

  // Room for every chain's command before any of them is pushed: a document publish is all-or-nothing,
  // and half a document installed is the one outcome worse than a rejected one.
  if (commands_.size() + plans_built + ramp_commands.size() > commands_.capacity())
  {
    error = "the command ring is full; the render thread is not consuming plans";
    return false;
  }

  // Every plan exists, is prewarmed and is bound before any of them becomes visible. The pushes cannot
  // fail: the room for all of them was checked above and this thread is the only producer.
  std::vector<PlanSlot*> raw;
  raw.reserve(count);
  for (std::size_t i = 0; i < count; ++i)
  {
    if (built[i] == nullptr)
    {
      // Unchanged, or only ramped: the plan it has, still owned by the render thread or the reclaimer.
      raw.push_back(changed[i] ? finals[i] : published_slots_[i]);
      continue;
    }
    if (!push_slot(static_cast<uint32_t>(i), static_cast<uint32_t>(count), built[i].release()))
    {
      error = "the publication ring is full; the render thread is not consuming plans";
      return false;
    }
    raw.push_back(finals[i]);
  }
  // The ramps go after the plans, so one resolved against a local transition's final plan finds that
  // plan already taken up (or queued) when the render thread reaches it.
  for (const PlanCommand& command : ramp_commands)
    commands_.push(command);

  // Only now does anything about the running engine change. A failed compile, a chain whose channels
  // are not available, or a full ring leaves the previous document, plans and generation as they were.
  // A publish that only ramped built no plan, so the generation does not move: there is nothing new for
  // a client that polls for adoption to wait for.
  if (plans_built > 0)
    generation_ = generation;
  current_rig_ = path;
  current_source_ = source;
  current_base_dir_ = base_dir;
  current_name_ = document.name;
  current_document_ = document;
  current_resolved_ = std::move(resolved);
  missing_assets_ = std::move(prepared.missing);
  cost_ = std::move(cost);
  last_publish_at_ = std::chrono::steady_clock::now();
  published_slots_ = std::move(raw);
  last_published_ = &current_document_;
  last_transitions_ = std::move(transitions);

  if (config_.verbose)
  {
    const std::string what = path.empty() ? (document.name.empty() ? "(applied document)" : document.name) : path;
    std::string how;
    for (const ChainTransition& transition : last_transitions_)
    {
      how += how.empty() ? "" : ", ";
      how += transition.kind;
      if (transition.kind == "local")
        how += " (" + std::to_string(transition.fades) + " fade" + (transition.fades == 1 ? "" : "s") + ", " +
               std::to_string(transition.kept) + " kept, " + std::to_string(transition.created) + " new, " +
               std::to_string(transition.retiring) + " retiring)";
      if (!transition.reason.empty())
        how += " [" + transition.reason + "]";
    }
    std::fprintf(stderr, "[namchaind] published %s (generation %llu, %zu chain%s: %s)\n", what.c_str(),
                 static_cast<unsigned long long>(generation_), count, count == 1 ? "" : "s", how.c_str());
  }
  // What the cost table did is logged whether or not the daemon is verbose: a trimmed model sounds
  // different from the one the rig names (D6), and a document over the headroom may miss deadlines.
  if (cost_.over)
  {
    std::fprintf(stderr,
                 "[namchaind] cost: the document costs %s of a core, over the %s a rig may have, and plays "
                 "anyway: %s\n",
                 format_cost(cost_.cost).c_str(), format_cost(cost_.headroom).c_str(),
                 describe_costs(cost_, count > 1).c_str());
  }
  else if (cost_slimmed(cost_))
  {
    std::fprintf(stderr, "[namchaind] cost: %s of a core, as trimmed: %s\n", format_cost(cost_.cost).c_str(),
                 describe_costs(cost_, count > 1).c_str());
  }
  return true;
}

int Daemon::transition_frames() const noexcept
{
  unsigned rate = active_rate_.load();
  if (rate == 0)
    rate = config_.sample_rate;
  return std::clamp(static_cast<int>(std::llround(config_.fade_ms * static_cast<double>(rate) / 1000.0)), 1,
                    kMaxTransitionFrames);
}

bool Daemon::publish_warm(const graph::Document& document, const std::string& path, const std::string& source,
                          const std::string& base_dir, bool replace, std::string& error, std::string* error_code)
{
  if (!warm_enabled())
  {
    error = "warming is off: no warm_cpus are configured";
    if (error_code != nullptr)
      *error_code = "warm_disabled";
    return false;
  }
  if (!replace && warm_entry_.present)
  {
    error = "the warm set already holds '" + warm_entry_.rig + "'";
    if (error_code != nullptr)
      *error_code = "warm_full";
    return false;
  }
  // The failsafe's backoff (2026-10-09): a pressure cool just took the warm set away because the
  // audible rig was missing deadlines. Asking again immediately is how a service turns that into a
  // loop, so a new warm is refused for a few seconds -- the service's own retry is a minute, and a
  // cold switch in the meantime is what the pedal did before the ready set existed.
  if (warm_pressure_holds())
  {
    error = "the audible rig was missing the deadline with a warm document beside it, so the warm set "
            "was cooled and will not be refilled for a few seconds (D3's failsafe)";
    if (error_code != nullptr)
      *error_code = "warm_pressure";
    return false;
  }
  // D3's coexistence charge, at the moment the decision is made (2026-10-09): holding this rig warm
  // costs the rig the player is hearing real time, and T5 measured how much. Warming is refused when
  // the audible rig could not afford it -- the service falls back to a cold switch, which is the
  // behaviour it already has for a refused warm -- rather than quietly moving the deadline.
  if (!coexistence_affords_one_more_warm())
  {
    error = "holding another rig warm would put the audible rig over the headroom: its cost times the "
            "coexistence charge for " + std::to_string(warm_documents() + 1) + " warm documents is more "
            "than the table's " + format_cost(cost_table_.headroom) + " (D3, measured by T5)";
    if (error_code != nullptr)
      *error_code = "over_budget";
    return false;
  }

  // The same gate every publish goes through: a document that would not be accepted as the running rig
  // is not accepted as a warm one either -- it has to be able to play, because the whole point is that
  // a switch to it is instant.
  const graph::Validation validation = graph::validate(document);
  if (!validation.ok)
  {
    error = validation.message;
    return false;
  }
  if (document.chains.size() > static_cast<std::size_t>(kMaxChains))
  {
    error = "a document may hold at most " + std::to_string(kMaxChains) + " chains, this one has " +
            std::to_string(document.chains.size());
    return false;
  }

  graph::Document resolved = document;
  graph::resolve_relative_paths(resolved, base_dir);
  std::vector<assets::MissingAsset> missing;
  if (!assets::resolve_document(resolved, assets_, base_dir, error, &missing))
  {
    if (error_code != nullptr)
      *error_code = "asset_missing";
    return false;
  }

  CostOutcome cost = apply_cost_table(resolved, cost_table_, units_, static_cast<double>(config_.sample_rate),
                                      static_cast<int>(config_.period_size), warm_documents());
  for (CostedNode& node : cost.nodes)
  {
    if (node.chain_index < document.chains.size() &&
        node.node_index < document.chains[node.chain_index].graph.nodes.size())
    {
      const graph::NodeSpec& declared = document.chains[node.chain_index].graph.nodes[node.node_index];
      const std::string reference = string_param(declared, declared.type == "nc.cab.ir" ? "ir" : "model");
      if (!reference.empty())
        node.reference = reference;
    }
  }
  if (cost.over)
  {
    // Never admitted over the headroom, unlike the configured startup rig: a warm document shares its
    // core with whatever else is on it, and the pedal's rules put the rig that must fit first (D3).
    error = "the units in this document cost " + format_cost(cost.cost) +
            " of a core together, more than the " + format_cost(cost.headroom) + " a rig may have";
    if (!cost.has_table)
      error += " (there is no readable cost table at '" + cost.table + "', so every unit costs its unknown value)";
    error += ", with every model that can be trimmed trimmed: " + describe_costs(cost, document.chains.size() > 1);
    if (error_code != nullptr)
      *error_code = "over_budget";
    return false;
  }

  for (const graph::Chain& chain : document.chains)
  {
    if (chain.input_channel >= static_cast<int>(config_.capture_channels))
    {
      error = "chain '" + chain.id + "' reads capture channel " + std::to_string(chain.input_channel) +
              ", but capture_channels is " + std::to_string(config_.capture_channels);
      return false;
    }
    if (chain.output_channel >= static_cast<int>(config_.playback_channels))
    {
      error = "chain '" + chain.id + "' writes playback channel " + std::to_string(chain.output_channel) +
              ", but playback_channels is " + std::to_string(config_.playback_channels);
      return false;
    }
  }

  render::CompileOptions options;
  options.max_quantum = static_cast<int>(config_.period_size);
  options.sample_rate = static_cast<double>(config_.sample_rate);
  options.levels = config_.levels;
  options.levels_first_frame = levels_first_frame_;
  options.levels_publish_period = levels_publish_period_;

  const uint64_t generation = generation_ + 1;
  const std::size_t count = document.chains.size();
  std::vector<std::unique_ptr<PlanSlot>> built(count);
  for (std::size_t i = 0; i < count; ++i)
  {
    const graph::Chain& chain = resolved.chains[i];
    auto slot = std::make_unique<PlanSlot>(kArenaBytes);
    slot->plan = graph::RenderPlan::compile(chain.graph, options, slot->arena, error);
    if (slot->plan == nullptr)
    {
      error = "chain '" + chain.id + "': " + error;
      return false;
    }
    // The first process() call on a freshly built node is tens of times its steady-state cost, and a
    // stall that long can drain the device ring. It is control-thread work, and here it is what makes
    // the switch itself free of it.
    slot->plan->prewarm();
    slot->input_channel = chain.input_channel;
    slot->output_channel = chain.output_channel;
    slot->generation = generation;
    built[i] = std::move(slot);
  }

  WarmContent content;
  content.chain_count = static_cast<uint32_t>(count);
  content.generation = generation;
  for (std::size_t i = 0; i < count; ++i)
    content.slots[i] = built[i].get();

  // Which document takes it: the one the warm content is already in when there is one (a replacement
  // goes where the rig it replaces was), otherwise the document that is not audible. The warm thread
  // checks this again when it installs, because a switch can move a document in between.
  int target = warm_entry_.present ? document_with_content(warm_entry_.generation) : -1;
  if (target < 0 || target == active_doc_.load(std::memory_order_acquire))
  {
    target = -1;
    const int audible = active_doc_.load(std::memory_order_acquire);
    for (int i = 0; i < kMaxDocuments; ++i)
    {
      if (i != audible)
      {
        target = i;
        break;
      }
    }
  }
  if (target < 0)
  {
    error = "there is no document free to warm";
    if (error_code != nullptr)
      *error_code = "warm_full";
    return false;
  }
  content.doc = static_cast<uint32_t>(target);

  if (!warm_commands_.push(content))
  {
    error = "the warm mailbox is full; the warm thread is not consuming content";
    if (error_code != nullptr)
      *error_code = "warm_not_ready";
    return false;
  }
  wake_warm_thread();
  // The warm thread owns the plans from here: releasing them here would free a plan it is about to
  // render.
  for (auto& slot : built)
    (void)slot.release();

  warm_entry_ = WarmEntry{};
  warm_entry_.present = true;
  warm_entry_.document = document;
  warm_entry_.resolved = std::move(resolved);
  warm_entry_.missing = std::move(missing);
  warm_entry_.cost = std::move(cost);
  warm_entry_.rig = path;
  warm_entry_.source = source;
  warm_entry_.name = document.name;
  warm_entry_.base_dir = base_dir;
  warm_entry_.generation = generation;
  warm_entry_.doc = target;
  for (std::size_t i = 0; i < count; ++i)
    warm_entry_.slots.push_back(content.slots[i]);
  generation_ = generation;

  if (config_.verbose)
  {
    const std::string what = path.empty() ? (document.name.empty() ? "(applied document)" : document.name) : path;
    std::fprintf(stderr, "[namchaind] warming %s into document %d (generation %llu, %zu chain%s)\n", what.c_str(),
                 target, static_cast<unsigned long long>(generation), count, count == 1 ? "" : "s");
  }
  return true;
}

bool Daemon::cool_warm(const std::string& rig, std::string& error, std::string* error_code, nlohmann::json& cooled)
{
  cooled = nlohmann::json::array();
  if (!warm_enabled())
  {
    error = "warming is off: no warm_cpus are configured";
    if (error_code != nullptr)
      *error_code = "warm_disabled";
    return false;
  }
  if (!warm_entry_.present)
    return true; // nothing is warm, which is the state the caller asked for

  if (!rig.empty() && warm_entry_.rig != rig)
  {
    error = "'" + rig + "' is not the warm rig ('" + warm_entry_.rig + "' is)";
    if (error_code != nullptr)
      *error_code = "warm_not_ready";
    return false;
  }

  const int doc = document_with_content(warm_entry_.generation);
  cooled.push_back(warm_entry_.rig);
  if (doc >= 0)
  {
    // The warm thread does the retiring, because it owns the document: it clears what it holds, hands
    // the plans to its reclaimer and lets the document go. This thread then waits for that to be
    // visible, because the alternative -- freeing a plan a render thread might be inside -- is the
    // failure the reclaimer exists to prevent.
    warm_cool_.store(static_cast<unsigned>(doc + 1), std::memory_order_release);
    wake_warm_thread();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (std::chrono::steady_clock::now() < deadline)
    {
      if (docs_[doc].owner.load(std::memory_order_acquire) == DocOwner::Free &&
          docs_[doc].content.load(std::memory_order_acquire) == 0)
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      reclaimer_.collect();
      warm_reclaimer_.collect();
    }
    if (docs_[doc].owner.load(std::memory_order_acquire) != DocOwner::Free)
    {
      error = "the warm document has not been let go yet; cooling it is still in flight";
      if (error_code != nullptr)
        *error_code = "warm_not_ready";
      return false;
    }
  }
  warm_entry_ = WarmEntry{};
  return true;
}

bool Daemon::switch_to(const std::string& path, bool fallback, std::string& error, std::string* error_code,
                       nlohmann::json& body, bool lite_first, nlohmann::json* steps)
{
  if (!warm_enabled())
  {
    error = "warming is off: no warm_cpus are configured";
    if (error_code != nullptr)
      *error_code = "warm_disabled";
    return false;
  }

  const int warm_doc = warm_entry_.present ? document_with_content(warm_entry_.generation) : -1;
  const bool is_warm = warm_entry_.present && warm_entry_.rig == path && warm_doc >= 0 &&
                       docs_[warm_doc].owner.load(std::memory_order_acquire) == DocOwner::Warm;

  if (is_warm)
  {
    const uint64_t content = warm_entry_.generation;
    // Content first, then the sequence that publishes the request: the render thread reads the
    // sequence with acquire and the content only after it, so it can never act on a half-written pair.
    const uint64_t request = switch_request_seq_.load(std::memory_order_relaxed) + 1;
    switch_request_content_.store(content, std::memory_order_relaxed);
    switch_request_seq_.store(request, std::memory_order_release);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    bool done = false;
    while (std::chrono::steady_clock::now() < deadline)
    {
      if (switch_done_seq_.load(std::memory_order_acquire) >= request)
      {
        done = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      reclaimer_.collect();
      warm_reclaimer_.collect();
    }

    const int landed = switch_last_doc_.load(std::memory_order_acquire);
    body["switched"] = done && landed >= 0 ? "warm" : "cold";
    body["handover_blocks"] = landed >= 0 ? docs_[landed].handover_blocks.load(std::memory_order_relaxed) : 0;
    body["fade_ms"] = config_.fade_ms;
    body["completed"] = done && landed >= 0;
    if (!done || landed < 0)
    {
      // The request was withdrawn (the content was cooled or replaced under it) or it is still in
      // flight. Either way the honest answer is that this was not a warm switch, and the rig is
      // loaded the way any other rig is -- a footswitch press never ends in silence.
      if (!fallback)
      {
        error = "the warm rig was not switched to";
        if (error_code != nullptr)
          *error_code = "warm_not_ready";
        return false;
      }
      std::string code = "compile_failed";
      if (!load_rig(path, error, &code, /*admit_over_budget=*/false, lite_first, steps))
      {
        if (error_code != nullptr)
          *error_code = code;
        return false;
      }
      warm_cold_switches_.fetch_add(1, std::memory_order_relaxed);
      body["rig"] = path;
      body["generation"] = generation_;
      body["reason"] = done ? "the warm rig was replaced before the switch" : "the switch did not complete in time";
      return true;
    }

    sync_warm_switch();
    // A warm rig needs no Lite: it is compiled and rendering already, so the handover is faster than
    // any two-step publish could be. The flag was asked for and is not what happened, which the reply
    // says rather than leaving the client to guess.
    if (lite_first)
      body["lite_first"] = false;
    body["rig"] = current_rig_;
    body["generation"] = docs_[active_doc_.load(std::memory_order_relaxed)].content.load(std::memory_order_relaxed);
    body["doc"] = active_doc_.load(std::memory_order_relaxed);
    body["core"] = config_.cpu;
    return true;
  }

  if (!fallback)
  {
    error = "'" + path + "' is not the warm rig";
    if (error_code != nullptr)
      *error_code = "warm_not_ready";
    return false;
  }

  // The cold path, which is `rig.load`: parse, compile, crossfade. Warmth is what makes a switch
  // fast; it is not what makes it possible. `lite_first` is the press that would rather hear the rig
  // than wait for it (P8): the Lite plays while the Full is compiled behind it.
  std::string code = "compile_failed";
  if (!load_rig(path, error, &code, /*admit_over_budget=*/false, lite_first, steps))
  {
    if (error_code != nullptr)
      *error_code = code;
    return false;
  }
  warm_cold_switches_.fetch_add(1, std::memory_order_relaxed);
  body["switched"] = "cold";
  body["rig"] = path;
  body["generation"] = generation_;
  body["reason"] = warm_entry_.present ? "that rig is not the warm one" : "nothing is warm";
  return true;
}

bool Daemon::coexistence_affords_one_more_warm() const
{
  // Nothing charged when the table names no factors: a device measured before 2026-10-09 admits
  // exactly as it always did.
  if (cost_table_.coexistence_factors.empty())
    return true;
  if (!cost_.has_table)
    return false;
  const double factor = cost_table_.coexistence_factor(warm_documents() + 1);
  if (factor <= 1.0)
    return true;
  // What the audible rig costs now, charged as it would be with one more warm document beside it.
  return cost_.cost * factor <= cost_table_.headroom + 1e-9;
}

bool warm_pressure(const uint64_t* before, const uint64_t* now)
{
  uint64_t total = 0;
  uint64_t over_deadline = 0;
  uint64_t pressed = 0;
  for (std::size_t bucket = 0; bucket < kLoadBuckets; ++bucket)
  {
    if (now[bucket] <= before[bucket])
      continue; // a counter that did not move contributes nothing; one that went backwards is a reset
    const uint64_t delta = now[bucket] - before[bucket];
    total += delta;
    if (bucket == kLoadBuckets - 1)
      over_deadline += delta;
    else if (bucket >= 95)
      pressed += delta;
  }
  if (total == 0)
    return false;
  // One block over the deadline is a fault (D7's bar is zero overruns) and the failsafe's reason to
  // exist. A twentieth past 95% is the early warning: a tail pressed against the edge, which is not
  // what a busy pedal looks like -- measured with the housekeeping core at 100%, a 0.559 rig put a few
  // percent of its blocks above 90% and none over the deadline, and cooling on that cooled a warm
  // document every ten seconds for an hour.
  return over_deadline > 0 || pressed * 20 >= total;
}

void Daemon::check_warm_pressure()
{
  // A publish's own cost is not the warm set's fault (T11, 2026-10-09): compiling a heavy rig, paging
  // it in and fading to it puts a spike through the render tail, and judging the warm set on that
  // window cooled a warm document that had nothing to do with it -- which is why T11's hour ran with
  // cpu1 at 0.7% and no warm document in either half. The window right after a publish is therefore
  // taken as a baseline and not judged.
  constexpr auto kSettle = std::chrono::seconds(3);
  const bool settled = last_publish_at_.time_since_epoch().count() == 0 ||
                       std::chrono::steady_clock::now() - last_publish_at_ >= kSettle;
  if (!settled)
  {
    for (std::size_t bucket = 0; bucket < kLoadBuckets; ++bucket)
      pressure_histogram_[bucket] = load_histogram_[bucket].load(std::memory_order_relaxed);
    pressure_histogram_valid_ = true;
    return;
  }
  // The window is the blocks rendered since the last check, so a busy pedal and an idle one are both
  // judged on what actually happened rather than on wall-clock time.
  if (!pressure_histogram_valid_)
  {
    for (std::size_t bucket = 0; bucket < kLoadBuckets; ++bucket)
      pressure_histogram_[bucket] = load_histogram_[bucket].load(std::memory_order_relaxed);
    pressure_histogram_valid_ = true;
    return;
  }
  std::array<uint64_t, kLoadBuckets> now{};
  for (std::size_t bucket = 0; bucket < kLoadBuckets; ++bucket)
    now[bucket] = load_histogram_[bucket].load(std::memory_order_relaxed);
  const bool pressure = warm_pressure(pressure_histogram_.data(), now.data());
  pressure_histogram_ = now;
  if (!pressure || !warm_entry_.present)
    return;

  // The audible rig is missing deadlines while a warm document renders beside it: the charge was
  // wrong for this rig or this board, and the answer is to stop paying it. Cooling costs the next
  // press a cold switch, which is the behaviour the pedal had before the ready set existed.
  std::string error;
  std::string code;
  nlohmann::json cooled = nlohmann::json::array();
  if (cool_warm("", error, &code, cooled))
  {
    ++warm_pressure_cools_;
    warm_pressure_until_ = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    std::fprintf(stderr,
                 "[namchaind] warm pressure: the audible rig is missing the deadline with a warm "
                 "document beside it; cooled %s (D3's charge was not enough here)\n",
                 cooled.dump().c_str());
  }
}

bool Daemon::warm_pressure_holds() const
{
  return warm_pressure_cools_ > 0 && std::chrono::steady_clock::now() < warm_pressure_until_;
}

bool Daemon::sync_warm_switch()
{
  const int audible = active_doc_.load(std::memory_order_acquire);
  const uint64_t audible_content = docs_[audible].content.load(std::memory_order_acquire);
  if (!warm_entry_.present || audible_content == 0 || audible_content != warm_entry_.generation)
    return false;

  // A warm switch changes which document is audible without a publish, so everything that describes
  // "the running document" moves with it: the rig, its document, its plans, its cost. The two
  // compiled contents swap -- nothing is recompiled and nothing is freed.
  std::swap(current_document_, warm_entry_.document);
  std::swap(current_resolved_, warm_entry_.resolved);
  std::swap(published_slots_, warm_entry_.slots);
  std::swap(missing_assets_, warm_entry_.missing);
  std::swap(cost_, warm_entry_.cost);
  std::swap(current_rig_, warm_entry_.rig);
  std::swap(current_source_, warm_entry_.source);
  std::swap(current_name_, warm_entry_.name);
  std::swap(current_base_dir_, warm_entry_.base_dir);
  last_published_ = &current_document_;
  last_transitions_.clear();

  // What was audible a moment ago is the warm content now: it lives in the document the switch faded
  // out, and its content id says so.
  warm_entry_.doc = -1;
  warm_entry_.generation = 0;
  warm_entry_.present = false;
  for (int i = 0; i < kMaxDocuments; ++i)
  {
    if (i == audible)
      continue;
    const uint64_t content = docs_[i].content.load(std::memory_order_acquire);
    if (content == 0)
      continue;
    warm_entry_.doc = i;
    warm_entry_.generation = content;
    warm_entry_.present = true;
    break;
  }
  // `generation_` is deliberately not moved: it is the last content *allocated*, and a switch does
  // not allocate. What the device is hearing is `audible_generation`, and `rig.switch`'s reply
  // carries the content id a client should use.
  return true;
}

nlohmann::json Daemon::warm_json() const
{
  const int audible = active_doc_.load(std::memory_order_acquire);
  const uint64_t device_seq = input_sequence_published_.load(std::memory_order_relaxed);

  nlohmann::json set = nlohmann::json::array();
  for (int i = 0; i < kMaxDocuments; ++i)
  {
    const DocRuntime& doc = docs_[i];
    const uint64_t content = doc.content.load(std::memory_order_acquire);
    if (content == 0)
      continue;
    const uint64_t rendered = doc.input_seq.load(std::memory_order_relaxed);
    const uint64_t behind = device_seq > rendered ? device_seq - rendered : 0;
    nlohmann::json entry;
    entry["doc"] = i;
    entry["generation"] = content;
    entry["audible"] = i == audible;
    entry["state"] = i == audible ? "audible" : (doc.warm_blocks.load(std::memory_order_relaxed) == 0 ? "warming" : "warm");
    entry["core"] = i == audible ? config_.cpu : warm_.cpu.load(std::memory_order_relaxed);
    entry["blocks"] = doc.blocks.load(std::memory_order_relaxed);
    entry["warm_blocks"] = doc.warm_blocks.load(std::memory_order_relaxed);
    entry["behind_blocks"] = behind;
    entry["worst_behind_blocks"] = doc.worst_behind.load(std::memory_order_relaxed);
    entry["blocks_dropped"] = doc.drops.load(std::memory_order_relaxed);
    entry["publish_holds"] = doc.holds.load(std::memory_order_relaxed);
    entry["handover_blocks"] = doc.handover_blocks.load(std::memory_order_relaxed);
    if (warm_entry_.present && warm_entry_.generation == content)
    {
      entry["rig"] = warm_entry_.rig;
      entry["name"] = warm_entry_.name;
      entry["source"] = warm_entry_.source;
      entry["cost"] = warm_entry_.cost.cost;
      entry["verdict"] = warm_entry_.cost.verdict;
      entry["slimmed"] = warm_entry_.cost.trimmed;
    }
    else if (i == audible)
    {
      entry["rig"] = current_rig_;
      entry["name"] = current_name_;
      entry["source"] = current_source_;
      entry["cost"] = cost_.cost;
      entry["verdict"] = cost_.verdict;
      entry["slimmed"] = cost_.trimmed;
    }
    set.push_back(std::move(entry));
  }

  nlohmann::json warm;
  warm["enabled"] = warm_enabled();
  warm["device_core"] = config_.cpu;
  warm["cores"] = config_.warm_cpus;
  warm["priority"] = config_.warm_priority;
  warm["active_doc"] = audible;
  warm["switches"] = switches_.load(std::memory_order_relaxed);
  warm["cold_switches"] = warm_cold_switches_.load(std::memory_order_relaxed);
  warm["withdrawn"] = switches_withdrawn_.load(std::memory_order_relaxed);
  // The failsafe's count, and whether it is holding a new warm off right now (D3, 2026-10-09): a
  // service that sees `warm_pressure` climbing knows the charge is not enough for what is playing.
  warm["pressure_cools"] = warm_pressure_cools_;
  warm["pressure_holding"] = warm_pressure_holds();
  warm["max_behind_blocks"] = config_.warm_max_behind_blocks;
  if (warm_.cpu.load(std::memory_order_relaxed) >= 0)
    warm["thread_core"] = warm_.cpu.load(std::memory_order_relaxed);
  warm["set"] = std::move(set);
  return warm;
}

bool Daemon::chain_settled(std::size_t index) const
{
  if (index >= published_slots_.size() || index >= static_cast<std::size_t>(kMaxChains) ||
      published_slots_[index] == nullptr)
    return false;
  const uint64_t generation = published_slots_[index]->generation;
  const ChainRuntime& chain = active_document().chains[index];
  return !chain.transition_active.load() && chain.audible_generation.load() == generation &&
         chain.target_generation.load() == generation;
}

bool Daemon::wait_until_settled(std::size_t index)
{
  if (chain_settled(index))
    return true;
  // Only a running render thread moves a chain along: with no device there is nothing to wait for.
  if (device_state() != DeviceState::Running)
    return false;
  // Long enough for every chain of a document to finish its fade in turn, short enough that a client is
  // not kept waiting for a reply when something is wrong.
  const auto limit = std::chrono::milliseconds(
    50 + static_cast<long long>(std::ceil(config_.fade_ms)) * 2 * static_cast<long long>(kMaxChains));
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    // This thread is also the one that frees retired plans, and a fade retires them.
    reclaimer_.collect();
    if (chain_settled(index))
      return true;
  }
  return false;
}

bool Daemon::start(std::string& error)
{
  if (started_)
  {
    error = "the daemon is already started";
    return false;
  }
  if (config_.sample_rate == 0 || config_.period_size == 0 || config_.periods == 0)
  {
    error = "sample_rate, period_size and periods must all be non-zero";
    return false;
  }
  if (config_.capture_channels == 0 || config_.playback_channels == 0)
  {
    error = "capture_channels and playback_channels must both be non-zero";
    return false;
  }
  if (config_.rt_priority < 0 || config_.rt_priority > 99)
  {
    error = "rt_priority must be in [0, 99]";
    return false;
  }
  if (config_.render_threads > 1)
  {
    // Refused here rather than discovered by a worker that cannot pin itself: a pool that runs on
    // fewer cores than it was asked for is a different claim from one that runs on the cores the
    // configuration names, and the timing of the two is not comparable (docs/multi-core.md).
    if (config_.cpu < 0)
    {
      error = "render_threads above 1 needs cpu: the workers take the cores above it";
      return false;
    }
#if defined(__linux__)
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (::sched_getaffinity(0, sizeof(allowed), &allowed) == 0)
    {
      std::string missing;
      for (unsigned i = 0; i < config_.render_threads; ++i)
      {
        const int cpu = config_.cpu + static_cast<int>(i);
        if (cpu >= CPU_SETSIZE || !CPU_ISSET(cpu, &allowed))
          missing += (missing.empty() ? "" : ", ") + std::to_string(cpu);
      }
      if (!missing.empty())
      {
        error = "render_threads " + std::to_string(config_.render_threads) + " from cpu " +
                std::to_string(config_.cpu) + " needs cpus this process may not run on: " + missing +
                " (cgroup cpuset, or a cpu the kernel does not have)";
        return false;
      }
    }
#else
    // macOS has no process affinity to ask about: `sched_getaffinity` is Linux's, and the call the
    // pool pins its workers with at creation (`pthread_attr_setaffinity_np`) is Linux's too. So a CPU
    // this process may not run on cannot be named here, and the pool reports what it actually got
    // (`affinity_applied`, `render_degraded`) rather than this refusing a configuration it has no way
    // to check. Calibrating `render_threads` is a Linux-host activity either way; on a Mac the pool
    // runs its workers wherever the scheduler puts them and says so.
    (void)0;
#endif
  }
  if (!(config_.fade_ms >= 0.0))
  {
    error = "fade_ms must be >= 0";
    return false;
  }
  if (!config_.warm_cpus.empty())
  {
    // Warming renders a rig nobody is hearing on cores of its own, so what it needs from the
    // configuration is that those cores are real, are not the device's, and that a warm thread can
    // never outrank the audible one (docs/warm-set.md).
    if (config_.render_threads > 1)
    {
      error = "warm_cpus and render_threads above 1 cannot both be used: multi-core rendering splits "
              "one document's chains across cores, and a warm document beside it has never been measured";
      return false;
    }
    if (config_.warm_priority < 0 || config_.warm_priority > 99)
    {
      error = "warm_priority must be in [0, 99]";
      return false;
    }
    if (config_.rt_priority > 0 && config_.warm_priority >= config_.rt_priority)
    {
      error = "warm_priority " + std::to_string(config_.warm_priority) + " is not below rt_priority " +
              std::to_string(config_.rt_priority) +
              ": a warm rig must never be able to delay the rig the player is hearing";
      return false;
    }
    for (int cpu : config_.warm_cpus)
    {
      if (cpu == config_.cpu)
      {
        error = "cpu " + std::to_string(cpu) +
                " is both the device core and a warm core: the device core already renders the "
                "audible document";
        return false;
      }
#if defined(__linux__)
      // Is the cpu one the kernel has -- not "is it in my current affinity mask". systemd's
      // CPUAffinity= pins the whole process to the control thread's core (0 on the pedal), and the
      // render thread then *widens* its own mask to the device core, which CAP_SYS_NICE allows;
      // apply_scheduling does the same for a warm thread. Refusing over the initial mask stopped
      // namchaind from starting at all on vip with warm_cpus [1, 2] (2026-10-09) -- and a pedal
      // that refuses to start is a pedal that is silent, which is worse than any amount of missing
      // warmth. What no capability can conjure is a cpu the kernel does not have.
      const long online = ::sysconf(_SC_NPROCESSORS_ONLN);
      if (cpu < 0 || (online > 0 && cpu >= online))
      {
        error = "warm cpu " + std::to_string(cpu) + " is not a cpu this kernel has (" +
                std::to_string(online) + " online)";
        return false;
      }
#endif
    }
  }
  if (!config_.input_device.empty() && config_.backend != BackendKind::CoreAudio)
  {
    // Refused by name rather than ignored: a run that says "capture from device X" and then captures
    // from a file (or from nothing) is a claim nobody could check, which is the rule `pipewire`
    // already follows for the backend itself.
    error = std::string("--input-device is a coreaudio setting: ") +
            backend_kind_name(config_.backend) + " captures from --capture-path (or has no capture at all)";
    return false;
  }
  if (config_.output_queue_floor_periods > config_.output_queue_periods)
  {
    error = "output_queue_floor_periods cannot exceed output_queue_periods";
    return false;
  }
  if (config_.output_queue_periods != 0 && config_.output_queue_periods >= config_.periods)
  {
    // A cap at or above the ring's capacity can never bind, so it is a configuration mistake rather
    // than a no-op: the ring itself becomes the limit and the number means nothing.
    error = "output_queue_periods must be less than periods";
    return false;
  }
  if (config_.tcp_listen)
  {
    if (config_.tcp_max_connections == 0)
    {
      error = "tcp_max_connections must be at least 1";
      return false;
    }
    // A cap small enough to be a mistake is refused here rather than accepted and then never met: a
    // message has to hold a document, and one much over a few megabytes is a client bug that would
    // otherwise cost every connection a buffer of that size.
    if (config_.tcp_max_message_bytes < 1024 || config_.tcp_max_message_bytes > (64u << 20))
    {
      error = "tcp_max_message_bytes must be between 1024 and 67108864";
      return false;
    }
    if (config_.tcp_port > 65535)
    {
      error = "tcp_port must be a valid port number (0 picks one)";
      return false;
    }
  }
  // The token is resolved before anything is bound, so a daemon asked for a listener it cannot
  // authenticate never gets as far as opening one.
  if (!resolve_tcp_token(config_, error))
    return false;

  // The library is scanned before the startup rig is compiled, because compiling that rig is the
  // first thing that may need it. A root that is missing is not fatal here: it is an empty library,
  // and engine.status says so through `assets`.
  assets_.configure(config_.models_root, config_.irs_root);
  assets_.refresh();

  if (!setup_signals(error))
    return false;
  if (!bind_tcp(error))
  {
    close_transport();
    return false;
  }
  if (!bind_socket(error))
  {
    close_transport();
    return false;
  }

  // This device's cost table, before anything is published against it. A table that is missing or
  // unreadable is not fatal: every unit then costs its unknown value (D8), which is the conservative
  // direction, and `engine.status`'s `cost` object says the table is not there.
  load_cost_table();

  // The startup rig is compiled before the clock exists, so the first plan is there when the first
  // block runs (rig-pipeline.md §5.1 item 2). A failure here is fatal: the operator named a rig.
  if (!config_.rig.empty())
  {
    std::string path;
    // Admitted over the headroom, with a warning: refusing the configured rig would leave a pedal
    // with no sound at all, which no headroom is worth.
    if (!resolve_startup_rig(config_, config_.rig, path, error) ||
        !load_rig(path, error, nullptr, /*admit_over_budget=*/true))
    {
      // Both listeners are already up. Leaving them bound would mean the next start() -- the test
      // suite does exactly this -- trips over its own socket, which turns one clear failure into two
      // confusing ones.
      close_transport();
      return false;
    }
    note_replaced("startup", std::string(), origin_of(Session{}, std::string()), 0);
  }

  running_.store(true);
  render_thread_ = std::thread([this] { render_loop(); });
  started_ = true;
  return true;
}

void Daemon::stop()
{
  stop_requested_.store(true);
  running_.store(false);
  // The catch-up thread first: it may be inside a plan the render thread's `pending` slot owns, and
  // every one of those is deleted below. It is told to quit and joined before anything it could be
  // executing goes away.
  stop_catch_up_thread();
  if (render_thread_.joinable())
  {
    // The render thread may be inside the backend's wait for the device's next period, which for a
    // device paced at a large buffer is as long as that buffer. Asked to cut it short, so a daemon
    // answers a signal in its own quantum rather than in a second. Under the device lock, because
    // the render thread being joined is also the thread that closes and resets the backend: the
    // pointer cannot go away underneath this call. Released before the join, since the join is what
    // waits for that thread and the render thread takes the same lock on its way out.
    {
      std::lock_guard<std::mutex> lock(device_mutex_);
      if (device_ != nullptr)
        device_->interrupt();
    }
    render_thread_.join();
  }
  // After the join, so nothing can be pushing; the files are closed properly on a clean shutdown.
  end_recording();

  // Anything published but never adopted (a plan loaded before the render thread drained it) is
  // still owned by the command ring. Free it here; the loop has stopped, so nothing else can.
  PlanCommand command;
  while (commands_.pop(command))
    if (command.kind == PlanCommand::Kind::PublishPlan)
      delete command.slot;

  // Content that was compiled for the warm thread and never landed is still in its mailbox. Free it
  // here: the thread has been joined, so nothing else can.
  WarmContent pending;
  while (warm_commands_.pop(pending))
    retire_warm_content(pending);
  warm_have_pending_ = false;
  pending_warm_ = WarmContent{};

  for (DocRuntime& doc : docs_)
  {
    for (int i = 0; i < kMaxChains; ++i)
    {
      for (PlanSlot** slot : {&doc.chains[i].current, &doc.chains[i].next, &doc.chains[i].pending})
      {
        if (*slot == nullptr)
          continue;
        delete *slot;
        *slot = nullptr;
      }
    }
    doc.chain_count.store(0, std::memory_order_relaxed);
    doc.transitioning_chain = -1;
    doc.transition_active.store(false);
    doc.audible_generation.store(0);
    doc.target_generation.store(0);
    doc.adopted_generation.store(0);
    doc.owner.store(DocOwner::Free);
    doc.content.store(0);
  }
  active_doc_.store(0);
  switch_phase_ = SwitchPhase::Idle;
  switch_incoming_ = -1;
  switch_outgoing_ = -1;
  warm_entry_ = WarmEntry{};
  failed_nodes_.store(0);
  guard_trips_.store(0);
  last_published_ = nullptr;
  close_transport();
  reclaimer_.collect();
  started_ = false;
}

// ---------------------------------------------------------------------------
// Render thread
// ---------------------------------------------------------------------------

void Daemon::set_device_state(DeviceState state)
{
  const int prior = device_state_.exchange(static_cast<int>(state));
  if (prior == static_cast<int>(state))
    return;
  if (state == DeviceState::Lost)
    device_lost_.fetch_add(1);
  else if (state == DeviceState::Running && prior == static_cast<int>(DeviceState::Lost))
    device_restored_.fetch_add(1);
}

bool Daemon::open_device(std::string& error)
{
  BackendConfig backend;
  backend.sample_rate = config_.sample_rate;
  backend.period_size = config_.period_size;
  backend.periods = config_.periods;
  backend.capture_channels = config_.capture_channels;
  backend.playback_channels = config_.playback_channels;
  backend.device = config_.device;
  backend.require_exact_period = true; // §9.5: a silently rounded quantum is not acceptable
  backend.output_queue_periods = config_.output_queue_periods;
  backend.output_queue_floor_periods = config_.output_queue_floor_periods;
  backend.input_path = config_.capture_path;
  backend.input_device = config_.input_device;
  backend.device_buffer_frames = config_.device_buffer_frames;
  backend.output_path = config_.playback_path;
  backend.capture_device_path = config_.capture_device_path;
  backend.test_xruns_at_start = config_.test_xruns_at_start;
  backend.test_fail_read_at_period = config_.test_fail_read_at_period;

  {
    // Published under the lock the control thread reads it with. The backend is fully constructed
    // before the assignment, so a reader either sees the new one or null -- never one being built.
    std::lock_guard<std::mutex> lock(device_mutex_);
    device_ = open_backend(backend, config_.backend, error);
  }
  if (device_ == nullptr)
    return false;

  const BackendInfo& info = device_->info();
  // The plan was compiled for the configured quantum and rate. A backend that got something else
  // would run frames past every node's buffer, so refuse it rather than adopt it.
  //
  // *Smaller* is not "something else", and this is where that distinction is drawn. A plan compiled
  // for N frames carries any period up to N -- `RenderPlan::execute` takes a frame count and every
  // node's buffers were sized for the maximum -- so a device that hands over fewer frames than
  // configured is running the plan inside its own limit. The `coreaudio` backend measures the device's
  // real period and reports it, and the machine this was written on gives 512 frames for a configured
  // 1024; refusing that would refuse every device that does not happen to match the default. A device
  // that wants *more* than the plan was built for is still refused, because there is genuinely nowhere
  // for those frames to go.
  if (info.period_size > config_.period_size || info.sample_rate != config_.sample_rate)
  {
    error = "device gave " + std::to_string(info.period_size) + " frames at " +
            std::to_string(info.sample_rate) + " Hz, configured for " + std::to_string(config_.period_size) +
            " at " + std::to_string(config_.sample_rate) + " Hz";
    close_device();
    return false;
  }
  if (info.capture_bytes_per_frame == 0 || info.playback_bytes_per_frame == 0)
  {
    error = "device reports a zero bytes-per-frame";
    close_device();
    return false;
  }
  // A chain may read any channel the *configuration* promised, and each chain's channel was checked
  // against that at publish time. A device that gives fewer would make those reads read past the end
  // of a frame, so it is refused rather than silently remapped (the same argument as the period size).
  if (info.capture_channels < config_.capture_channels)
  {
    error = "device gave " + std::to_string(info.capture_channels) + " capture channels, configured for " +
            std::to_string(config_.capture_channels);
    close_device();
    return false;
  }
  if (info.playback_channels < config_.playback_channels)
  {
    error = "device gave " + std::to_string(info.playback_channels) + " playback channels, configured for " +
            std::to_string(config_.playback_channels);
    close_device();
    return false;
  }

  // Sized before the stream starts, and before mlockall covers them.
  device_finished_ = false;
  capture_buffer_.assign(static_cast<std::size_t>(config_.period_size) * info.capture_bytes_per_frame, 0);
  playback_buffer_.assign(static_cast<std::size_t>(config_.period_size) * info.playback_bytes_per_frame, 0);
  bus_.assign(static_cast<std::size_t>(config_.period_size) * info.playback_channels, 0.0f);
  switch_outgoing_bus_.assign(static_cast<std::size_t>(config_.period_size) * info.playback_channels, 0.0f);
  constexpr std::size_t kMaxTapNodes = 32;
  tap_samples_.assign(kMaxTapNodes * static_cast<std::size_t>(config_.period_size), 0.0f);
  tap_entries_.assign(kMaxTapNodes, graph::NodeTap{});
  tap_sink_.sample_base = tap_samples_.data();
  tap_sink_.sample_capacity = tap_samples_.size();
  tap_sink_.entries = tap_entries_.data();
  tap_sink_.entry_capacity = static_cast<uint32_t>(tap_entries_.size());
  tap_sink_.now_ns = &monotonic_raw_ns;
  tap_sink_.reset();
  // The document the device will render belongs to this thread from here. A switch is the only thing
  // that ever moves it, and it moves by release and claim like every other handover.
  if (!claim_document(docs_[active_doc_.load(std::memory_order_relaxed)].owner, DocOwner::Device))
    docs_[active_doc_.load(std::memory_order_relaxed)].owner.store(DocOwner::Device, std::memory_order_release);
  warm_input_channels_ = config_.capture_channels;
  warm_input_planes_.assign(static_cast<std::size_t>(config_.period_size) * warm_input_channels_, 0.0f);
  for (DocRuntime& doc : docs_)
  {
    doc.bus.assign(static_cast<std::size_t>(config_.period_size) * info.playback_channels, 0.0f);
    doc.published_bus.assign(doc.bus.size(), 0.0f);
    doc.bus_pool.configure(doc.bus.size());
    doc.publish_wanted.store(false, std::memory_order_relaxed);
    for (ChainRuntime& chain : doc.chains)
    {
      chain.in.assign(config_.period_size, 0.0f);
      chain.out.assign(config_.period_size, 0.0f);
      chain.old.assign(config_.period_size, 0.0f);
      chain.incoming.assign(config_.period_size, 0.0f);
    }
  }
  if (warm_enabled())
    warm_.inputs.configure(static_cast<std::size_t>(config_.period_size) * warm_input_channels_);

  active_rate_.store(info.sample_rate);
  active_period_.store(info.period_size);
  active_capture_channels_.store(info.capture_channels);
  active_playback_channels_.store(info.playback_channels);
  active_format_.store(static_cast<int>(info.format));
  // A new backend counts from zero, as its xruns do.
  last_queue_ = StreamQueueStats{};

  // Re-ask for real-time scheduling now that the device's own period is known. The start-up request
  // used the configured ceiling, which is an upper bound on the period and can be an order of
  // magnitude off it: at `--period-size 1024` with a device handing over 32 frames, a window sized
  // from the ceiling would give this thread thirty times the rope it needs. Nothing happens when no
  // priority was asked for or the platform ignores the period (Linux).
  if (config_.rt_priority > 0)
    promote_render_thread(static_cast<double>(info.period_size) / static_cast<double>(info.sample_rate));
  return true;
}

namespace
{
/// The bring-up's wait for its one period. Longer than the render loop's own wait, because this is
/// the first poll of a stream that has just been told to run and a device is entitled to take a
/// moment over it; the soak harness uses the same number for the same reason.
constexpr int kBringUpWaitMs = 2000;
/// The bring-up's read and write timeouts, once `wait_capture` says a period is there.
constexpr int kBringUpIoMs = 1000;
} // namespace

/// \brief Spend the artefact of starting the stream, then take the baseline later counts are against.
///
/// Called once per open, with the device started and everything it renders already in memory. Three
/// steps, in this order, for the reasons the soak harness records (`src/soak/soak.cpp`, plan.md §9.5
/// items 6 and 7 and §10.5.1).
///
/// One **bring-up cycle**, deliberately untimed and not counted as a block: `wait_capture`, a read and
/// a write of silence, no render. The first period after START fills an empty capture ring, so its
/// cost is a property of starting rather than of the render path -- every soak configuration,
/// passthrough included, showed exactly one overrun and it was always block 0. Gated on
/// \ref BackendInfo::needs_bringup_cycle, because a backend with no rings has nothing to bring up and
/// running the cycle on one writes a period of silence nobody asked for: that is the bug that left the
/// `file` backend's output one period longer than the renderer's.
///
/// The **baseline**. What the bring-up accounted for is published as `startup_xruns` and subtracted
/// from everything after it, so `engine.status`'s `xruns`, the recent-trouble bucket and the health
/// `warn` it feeds describe the render path and nothing else. The pedal is the reason: it resumes its
/// rig at power-up, so without this every power-on could bank the cost of starting into the one number
/// a player is meant to be able to trust. Ignored, in the sense that matters -- not called a fault --
/// and still reported, because this project reports an artefact rather than hiding it.
///
/// Retaken by **every** open, not once per process, which is what makes `startup_xruns` a fact about
/// the stream that is running rather than about the first one this daemon ever had. A daemon survives
/// device loss and reopens (`DeviceState::Lost` and the retry path), and the stream it brings up then
/// has a bring-up of its own to pay for. `open_device` says the same of the queue stats -- "a new
/// backend counts from zero, as its xruns do" -- and this is the other half of it. The recent-trouble
/// bucket needs no help here beyond that: `last_xruns_` is assigned every block regardless of the
/// comparison above it, so a stale value could only ever have cost the first block after a reopen.
///
/// The **output queue**, last. The bring-up above spends a period of whatever `start` primed without
/// writing one back, and a ring's contents are otherwise conserved: a queue that begins a period short
/// stays a period short for the whole run. It cannot be established any earlier than this.
///
/// \return false only when the queue could not be brought to its target, which is a real error. A
/// bring-up cycle that does not complete is not: the render loop's own `wait_capture` is where a
/// device that has stopped answering is diagnosed, so this leaves it to say so.
bool Daemon::bring_stream_up(std::string& error)
{
  const BackendInfo& info = device_->info();
  if (info.needs_bringup_cycle)
  {
    // A longer wait than the loop's own: this is the first poll of a stream that has only just been
    // told to run. Its outcome is not acted on here, so its error goes nowhere -- see the note above.
    std::string ignored;
    if (device_->wait_capture(kBringUpWaitMs, ignored))
    {
      // Silence out, and nothing rendered: the block this stands in for is an artefact of starting,
      // and putting audio through it would make the first real block the second one the player hears.
      // Both buffers were sized by `open_device` for the configured period, which the device's own
      // period cannot exceed, and neither this nor the two calls below allocates.
      std::fill(playback_buffer_.begin(), playback_buffer_.end(), 0);
      device_->read_capture(capture_buffer_.data(), info.period_size, kBringUpIoMs, ignored);
      device_->write_playback(playback_buffer_.data(), info.period_size, kBringUpIoMs, ignored);
    }
  }
  const uint64_t startup = device_->driver_xruns();
  startup_xruns_.store(startup);
  last_xruns_ = startup;
  xruns_.store(0);

  const uint64_t before = device_->queue_stats().prefill_frames;
  if (!device_->prefill_output_queue(error))
    return false;
  // What the cushion cost, in the one place it can be measured: the difference across the call, not
  // the backend's running total, so a reopen reports what *this* stream paid.
  prefill_frames_.store(device_->queue_stats().prefill_frames - before);
  return true;
}

/// \brief Ask for real-time scheduling with a window for \p period_seconds, and publish what happened.
///
/// Called twice for a device that opens: once at start-up with the configured period as the estimate,
/// and again from `open_device` with the period the device actually hands over.
void Daemon::promote_render_thread(double period_seconds)
{
  const rt::SchedulingState scheduling = rt::apply_scheduling(config_.rt_priority, config_.cpu, period_seconds);
  render_pool_.note_coordinator(scheduling);
  publish_render_state();
  rt_policy_.store(scheduling.policy);
  rt_priority_.store(scheduling.priority);
  rt_realtime_.store(scheduling.realtime);
  if (config_.verbose)
    std::fprintf(stderr, "[namchaind] render thread: %s\n", rt::describe_scheduling(scheduling).c_str());
}

void Daemon::account_period()
{
  // The one place the render thread writes the device and chain probes' atomics when publishing per
  // period: this runs once per period, so the fold and the publish stay in step by construction.
  publish_level_windows();

  const StreamQueueStats queue = device_->queue_stats();
  output_drops_.store(queue.output_drops);
  output_target_drops_.store(queue.output_target_drops);
  floor_insertions_.store(queue.floor_insertions);
  capture_bursts_.store(queue.capture_bursts);

  // Busy before the load, both sequentially consistent: if this thread saw the recorder, then
  // end_recording's store of null came later and its wait will see busy (recorder.h).
  recorder_busy_.store(true);
  Recorder* recorder = recorder_live_.load();
  if (recorder != nullptr)
  {
    const BackendInfo& info = device_->info();
    RecorderEvents events;
    events.dropped = static_cast<uint32_t>(queue.output_drops - last_queue_.output_drops);
    events.inserted = static_cast<uint32_t>(queue.floor_insertions - last_queue_.floor_insertions);
    events.bursts = static_cast<uint32_t>(queue.capture_bursts - last_queue_.capture_bursts);
    events.xruns = static_cast<uint32_t>(device_->driver_xruns() - last_xruns_);

    RecorderPeriodMeta meta;
    meta.t_capture_read_ns = period_t_capture_ns_;
    meta.t_render_start_ns = period_t_render_start_ns_;
    meta.t_render_end_ns = period_t_render_end_ns_;
    meta.t_playback_write_ns = period_t_playback_write_ns_;
    const int audible = active_doc_.load(std::memory_order_relaxed);
    meta.active_doc = audible >= 0 ? static_cast<uint32_t>(audible) : 0u;
    meta.generation = static_cast<uint32_t>(docs_[meta.active_doc].audible_generation.load(std::memory_order_relaxed));
    long long cap_q = 0;
    long long play_q = 0;
    if (recorder->options().trace && device_->ring_occupancy(cap_q, play_q) && play_q >= 0)
      meta.output_queue_frames = static_cast<uint32_t>(play_q);
    else
      meta.output_queue_frames = static_cast<uint32_t>(prefill_frames_.load(std::memory_order_relaxed));
    meta.flags = (period_switch_fading_ ? kPeriodFlagSwitchFading : 0u) |
                 (period_warm_hold_ ? kPeriodFlagWarmHold : 0u);
    meta.fade_alpha_start = period_fade_alpha_start_;
    meta.fade_alpha_end = period_fade_alpha_end_;

    const bool want_taps = recorder_taps_enabled_.load(std::memory_order_relaxed);
    const bool want_bus = period_switch_fading_ && (want_taps || recorder->options().switch_window_ram);
    if (want_taps || want_bus)
    {
      RecorderTapData taps;
      if (want_taps)
      {
        taps.entries = tap_sink_.entries;
        taps.entry_count = tap_sink_.entry_count;
        taps.samples = tap_sink_.sample_base;
        taps.sample_count = tap_sink_.sample_used;
      }
      if (want_bus)
      {
        taps.outgoing_bus = switch_outgoing_bus_.data();
        taps.incoming_bus = docs_[meta.active_doc].bus.data();
      }
      recorder->push_extended(capture_buffer_.data(),
                              static_cast<std::size_t>(info.period_size) * info.capture_bytes_per_frame,
                              playback_buffer_.data(),
                              static_cast<std::size_t>(info.period_size) * info.playback_bytes_per_frame, events, meta,
                              &taps);
    }
    else
    {
      recorder->push_extended(capture_buffer_.data(),
                              static_cast<std::size_t>(info.period_size) * info.capture_bytes_per_frame,
                              playback_buffer_.data(),
                              static_cast<std::size_t>(info.period_size) * info.playback_bytes_per_frame, events, meta,
                              nullptr);
    }
  }
  recorder_busy_.store(false);
  last_queue_ = queue;
}

bool Daemon::collect_levels_if_due()
{
  // Unlimited (the default) means every call drains: that is the behaviour this engine has always
  // had, and the rate switch must not change it by accident.
  if (config_.levels_rate_hz > 0.0 && levels_ever_taken_)
  {
    const auto interval = std::chrono::duration<double>(1.0 / config_.levels_rate_hz);
    const auto due = levels_taken_at_ + std::chrono::duration_cast<std::chrono::steady_clock::duration>(interval);
    if (std::chrono::steady_clock::now() < due)
      return false;
  }

  levels_cache_ = build_levels_json();
  levels_taken_at_ = std::chrono::steady_clock::now();
  levels_ever_taken_ = true;
  ++levels_drains_;
  return true;
}

nlohmann::json Daemon::levels_json()
{
  const bool drained = collect_levels_if_due();
  if (drained)
    ++levels_cache_misses_;
  else
    ++levels_cache_hits_;

  // The counters ride in the reply so a client -- or a campaign measuring what a poll costs -- can
  // check that the rate it asked for is the rate it got. One read, one answer: a caller that saw the
  // numbers and then asked again would be reading a second, later window.
  nlohmann::json reply = levels_cache_;
  reply["cache"] = nlohmann::json{{"hits", levels_cache_hits_},
                                  {"misses", levels_cache_misses_},
                                  {"drains", levels_drains_},
                                  {"rate_hz", config_.levels_rate_hz},
                                  {"first_frame", levels_first_frame_},
                                  {"publish", levels_publish_period_ ? "period" : "sample"}};
  return reply;
}

nlohmann::json Daemon::build_levels_json()
{
  // One reading per place, *taken* rather than peeked: two callers in a row then describe disjoint
  // windows instead of counting the same samples twice, which is what a meter wants and what makes
  // the numbers add up over a long run. A node's probe belongs to whatever plan is audible, so a
  // node in a plan fading *out* is still reported -- it is still playing.

  const auto stats = [](const level::Probe::Reading& r) {
    return nlohmann::json{{"peak", std::round(level::db_of_peak(r.peak) * 10.0) / 10.0},
                          {"rms", std::round(level::db_of_rms(r.rms) * 10.0) / 10.0},
                          {"frames", r.frames},
                          {"clipped", r.clipped}};
  };
  /// One device channel's window, taken **once**: `peak`, `rms`, `clipped` and `frames` all come
  /// from the same `Reading`.
  ///
  /// Splitting them over two reads is the bug this shape exists to make impossible: `take` empties
  /// the window as it reads, so a second read -- even a `peek` -- describes the *next* window, which
  /// the render thread has usually not filled yet. Read that way, the device's `rms` was always the
  /// floor and its `clipped` always zero, beside a `peak` from a window that did have samples in it.
  const auto device_channel_stats = [](const std::array<level::Probe, kMaxLevelChannels>& probes,
                                       unsigned channels) {
    nlohmann::json peak = nlohmann::json::array();
    nlohmann::json rms = nlohmann::json::array();
    nlohmann::json clipped = nlohmann::json::array();
    nlohmann::json frames = nlohmann::json::array();
    for (unsigned c = 0; c < channels && c < probes.size(); ++c)
    {
      const level::Probe::Reading r = const_cast<level::Probe&>(probes[c]).take();
      peak.push_back(std::round(level::db_of_peak(r.peak) * 10.0) / 10.0);
      rms.push_back(std::round(level::db_of_rms(r.rms) * 10.0) / 10.0);
      clipped.push_back(r.clipped);
      // Reported for the device too, so a client can apply the same rule it applies to a chain or a
      // node: a window with no samples in it is not a level, hold the display.
      frames.push_back(r.frames);
    }
    return nlohmann::json{{"peak", peak}, {"rms", rms}, {"clipped", clipped}, {"frames", frames}};
  };

  nlohmann::json levels;
  levels["blocks"] = blocks_.load();
  levels["generation"] = active_document().adopted_generation.load();
  levels["audible_generation"] = active_document().audible_generation.load();
  levels["sample_rate"] = active_rate_.load() == 0 ? config_.sample_rate : active_rate_.load();
  levels["period_size"] = active_period_.load() == 0 ? config_.period_size : active_period_.load();
  levels["state"] = device_state_name(device_state());

  // The device's own channels, per channel: which channel is silent is a wiring question, and a
  // summed level could not answer it.
  const unsigned capture = active_capture_channels_.load();
  const unsigned playback = active_playback_channels_.load();
  levels["input"] = device_channel_stats(input_levels_, capture ? capture : 0);
  levels["output"] = device_channel_stats(output_levels_, playback ? playback : 0);

  /// Each chain: its own output level and the level of every node in the plan it is playing.
  ///
  /// A node is labelled with `node` (its id), `element` (what the client named -- its own block, or
  /// the macro it was lowered from) and `role` (which primitive of that macro). A client that wants
  /// "the level of every block in the rig" groups by `element`; one that wants the primitive behind
  /// a block has the parts. Both are the same answer to two questions, and the alternative -- only
  /// elements -- would hide which half of a macro is hot.
  nlohmann::json chains = nlohmann::json::array();
  std::size_t node_count = 0;
  // The Unix transport's reply is one datagram of about 200 KiB: an eight-chain document of
  // pathological size is capped rather than sent and truncated by the kernel. The cap is on nodes,
  // and the answer says when it bit.
  constexpr std::size_t kMaxLevelNodes = 2000;
  bool truncated = false;
  const DocRuntime& level_doc = active_document();
  for (int c = 0; c < level_doc.chain_count.load(std::memory_order_relaxed) && c < kMaxChains; ++c)
  {
    const ChainRuntime& chain = level_doc.chains[c];
    // The plan the render thread last described, not the live `current` pointer: this walk is the
    // one report that reads the document's own state, and the owner may be changing `current` while
    // it runs (a transition, or a switch). Reading the copy the owner published is the difference
    // between a report and a data race (TSan, 2026-10-22).
    const PlanSlot* slot = chain.reported_slot.load(std::memory_order_acquire);
    if (slot == nullptr)
      continue;
    const graph::RenderPlan& plan = *slot->plan;
    nlohmann::json entry;
    entry["id"] = current_document_.chains.size() > static_cast<std::size_t>(c)
                    ? current_document_.chains[static_cast<std::size_t>(c)].id : std::string();
    entry["name"] = current_document_.chains.size() > static_cast<std::size_t>(c)
                      ? current_document_.chains[static_cast<std::size_t>(c)].name : std::string();
    entry["output_channel"] = slot->output_channel;
    entry["muted"] = chain.mute.load(std::memory_order_relaxed);
    {
      const level::Probe::Reading r = chain_levels_[c].take();
      entry["out"] = stats(r);
    }
    nlohmann::json nodes = nlohmann::json::array();
    for (std::size_t i = 0; i < plan.nodes().size(); ++i)
    {
      if (node_count >= kMaxLevelNodes)
      {
        // Past the cap the window is emptied anyway, so the next read is not a stale sum of
        // samples nobody reported. A truncated answer that also lies about the next one would be
        // two faults.
        if (level::Probe* dropped = const_cast<graph::RenderPlan&>(plan).level_of(i))
          dropped->take();
        truncated = true;
        continue;
      }
      level::Probe* probe = const_cast<graph::RenderPlan&>(plan).level_of(i);
      if (probe == nullptr)
        continue;
      const level::Probe::Reading r = probe->take();
      // A node the guard has failed is out of the signal path and its probe is empty: reporting it
      // as -200 dBFS would read as "this block is silent" and send somebody after the wrong thing,
      // so it is left out and the `node_failed` issue is what names it.
      if (plan.node_failed(i))
        continue;
      nodes.push_back(nlohmann::json{{"node", plan.nodes()[i].element.empty()
                                                ? std::string("?") : plan.nodes()[i].element},
                                     {"element", plan.nodes()[i].element},
                                     {"role", plan.nodes()[i].role},
                                     {"peak", std::round(level::db_of_peak(r.peak) * 10.0) / 10.0},
                                     {"rms", std::round(level::db_of_rms(r.rms) * 10.0) / 10.0},
                                     {"frames", r.frames}});
      ++node_count;
    }
    entry["nodes"] = std::move(nodes);
    chains.push_back(std::move(entry));
  }
  levels["chains"] = std::move(chains);

  levels["nodes"] = node_count;
  levels["truncated"] = truncated;
  return levels;
}

void Daemon::account_render_time(std::chrono::steady_clock::duration elapsed, const BackendInfo& info) noexcept
{
  if (info.sample_rate == 0)
    return;
  const uint64_t deadline = static_cast<uint64_t>(info.period_size) * 1'000'000'000ull / info.sample_rate;
  if (deadline == 0)
    return;
  deadline_ns_.store(deadline, std::memory_order_relaxed);
  const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
  const uint64_t took = ns > 0 ? static_cast<uint64_t>(ns) : 0;
  const std::size_t bucket = std::min<uint64_t>(took * 100 / deadline, kLoadBuckets - 1);
  load_histogram_[bucket].fetch_add(1, std::memory_order_relaxed);
  if (took > worst_block_ns_.load(std::memory_order_relaxed))
    worst_block_ns_.store(took, std::memory_order_relaxed);
}

void Daemon::end_recording()
{
  if (recorder_ == nullptr || recorder_live_.load() == nullptr)
    return;
  recorder_taps_enabled_.store(false, std::memory_order_release);
  recorder_trace_enabled_.store(false, std::memory_order_release);
  recorder_live_.store(nullptr);
  while (recorder_busy_.load() || recorder_warm_busy_.load())
    std::this_thread::yield();
  // Stopped but kept: `engine.record` and `engine.status` still describe the last recording until the
  // next one starts.
  recorder_->stop();
  if (config_.verbose)
    std::fprintf(stderr, "[namchaind] recording '%s' finished: %llu periods, %llu dropped, %llu inserted\n",
                 recording_name_.c_str(), static_cast<unsigned long long>(recorder_->periods()),
                 static_cast<unsigned long long>(recorder_->dropped()),
                 static_cast<unsigned long long>(recorder_->inserted()));
}

void Daemon::finish_device(std::string& /*error*/)
{
  // Under the lock for the same reason `close_device` is: a `file` backend writes its output here,
  // and the control thread may be asking it for diagnostics at the same moment.
  std::lock_guard<std::mutex> lock(device_mutex_);
  if (device_ == nullptr || device_finished_)
    return;
  device_finished_ = true;
  std::string reason;
  if (!device_->finish(reason) && config_.verbose)
    std::fprintf(stderr, "[namchaind] finishing the device failed: %s\n", reason.c_str());
}

void Daemon::close_device()
{
  // Before anything is resized: the warm thread renders from pools and into buses that `open_device`
  // is about to size again, and a document it was holding keeps its content for the next open.
  stop_warm_thread();
  if (device_ == nullptr)
    return;
  // A level window that spans a device restart is a window of two different streams: the peaks are
  // the peak of both and the RMS is a mean of neither. Cleared here rather than in open_device so a
  // closed device reports silence, which is what it is.
  for (level::Probe& probe : input_levels_)
    probe.take();
  for (level::Probe& probe : output_levels_)
    probe.take();
  for (level::Probe& probe : chain_levels_)
    probe.take();
  // Held across the stop and the reset, so a control thread that is reading the backend's diagnostics
  // or asking it to interrupt either finishes first or finds null afterwards -- never a half-destroyed
  // backend. The render thread is between blocks here, outside the `RtScope`.
  std::lock_guard<std::mutex> lock(device_mutex_);
  if (device_started_)
  {
    device_->stop();
    device_started_ = false;
  }
  device_.reset();
}

void Daemon::fail_device(const std::string& reason)
{
  if (config_.verbose)
    std::fprintf(stderr, "[namchaind] device: %s\n", reason.c_str());
  render_errors_.fetch_add(1);
  recent_render_errors_.fetch_add(1);
  close_device();
  set_device_state(DeviceState::Lost);
}

void Daemon::start_transition(DocRuntime& doc, int index, PlanSlot* next)
{
  ChainRuntime& chain = doc.chains[index];
  chain.next = next;
  unsigned rate = active_rate_.load();
  if (rate == 0)
    rate = config_.sample_rate;
  const int fade = static_cast<int>(std::llround(config_.fade_ms * static_cast<double>(rate) / 1000.0));
  chain.crossfade.start(fade);
  chain.target_generation.store(next->generation);
  // "Adopted" means the render thread has taken the plan up, which for a structural change is the
  // moment it starts fading in, not the moment the fade closes.
  chain.adopted_generation.store(next->generation);
  chain.transition_active.store(true);
  doc.transitioning_chain = index;
  transitions_started_.fetch_add(1);
  update_aggregate_state(doc);
}

void Daemon::finish_transition(DocRuntime& doc, int index)
{
  ChainRuntime& chain = doc.chains[index];
  if (chain.current != nullptr)
    reclaimer_.retire(chain.current, &delete_plan_slot);
  chain.current = chain.next;
  chain.next = nullptr;
  chain.transition_active.store(false);
  if (chain.current != nullptr)
    chain.audible_generation.store(chain.current->generation);
  if (doc.transitioning_chain == index)
    doc.transitioning_chain = -1;

  // A publish that arrived while this fade was in flight starts now, from the plan that has just
  // become audible. Nothing is lost and nothing nests: one structural transition at a time, so a
  // document apply works through its chains one after another rather than all at once.
  start_queued_transition(doc);
  update_aggregate_state(doc);
}

void Daemon::start_local_transition(DocRuntime& doc, int index, PlanSlot* slot)
{
  ChainRuntime& chain = doc.chains[index];
  chain.target_generation.store(slot->generation);
  chain.adopted_generation.store(slot->generation);
  transitions_started_.fetch_add(1);

  if (slot->base != chain.current)
  {
    // Planned against a plan that is not the one playing. The control thread plans a local transition
    // only against a settled chain, so this is not expected; but the slot shares instances with the plan
    // it was planned against, and running it beside anything else could run one of them twice. So go
    // straight to its final plan, which is safe whatever is playing, and count it.
    local_base_mismatches_.fetch_add(1);
    PlanSlot* final_slot = slot;
    if (slot->then != nullptr)
    {
      final_slot = slot->then;
      slot->then = nullptr;
      reclaimer_.retire(slot, &delete_plan_slot);
    }
    if (chain.current != nullptr)
      reclaimer_.retire(chain.current, &delete_plan_slot);
    chain.current = final_slot;
    chain.local_remaining = 0;
    chain.transition_active.store(false);
    chain.audible_generation.store(final_slot->generation);
    update_aggregate_state(doc);
    return;
  }

  // The plan this one shares its instances with stops in the block this one starts: nothing runs twice.
  // A block-delay node's state is its input buffer, which lives in the plan, so that is copied across.
  const std::size_t floats = static_cast<std::size_t>(slot->plan->max_quantum());
  for (const auto& [from, to] : slot->on_adopt)
    std::copy(from, from + floats, to);
  if (chain.current != nullptr)
    reclaimer_.retire(chain.current, &delete_plan_slot);
  chain.current = slot;
  local_transitions_.fetch_add(1);

  if (slot->then != nullptr)
  {
    chain.local_remaining = std::max(1, slot->fade_frames);
    chain.transition_active.store(true);
    doc.transitioning_chain = index;
  }
  else
  {
    // An instant one: nothing to fade, so this plan is already the final one.
    chain.local_remaining = 0;
    chain.transition_active.store(false);
    chain.audible_generation.store(slot->generation);
  }
  update_aggregate_state(doc);
}

void Daemon::finish_local_transition(DocRuntime& doc, int index)
{
  ChainRuntime& chain = doc.chains[index];
  chain.local_remaining = 0;
  PlanSlot* finished = chain.current;
  if (finished != nullptr && finished->then != nullptr)
  {
    PlanSlot* final_slot = finished->then;
    finished->then = nullptr;
    const std::size_t floats = static_cast<std::size_t>(finished->plan->max_quantum());
    for (const auto& [from, to] : finished->on_then)
      std::copy(from, from + floats, to);
    chain.current = final_slot;
    // What was going away goes with the transitional plan; what was kept lives on in the final one.
    reclaimer_.retire(finished, &delete_plan_slot);
  }
  chain.transition_active.store(false);
  if (chain.current != nullptr)
    chain.audible_generation.store(chain.current->generation);
  if (doc.transitioning_chain == index)
    doc.transitioning_chain = -1;
  start_queued_transition(doc);
  update_aggregate_state(doc);
}

void Daemon::start_queued_transition(DocRuntime& doc)
{
  if (doc.transitioning_chain >= 0)
    return;
  for (int i = 0; i < doc.chain_count.load(std::memory_order_relaxed); ++i)
  {
    ChainRuntime& chain = doc.chains[i];
    if (chain.pending == nullptr)
      continue;
    // P8: a plan being caught up is not started here -- it may not be run until its state is exactly
    // current, which is `advance_catch_up`'s question and is asked every block. It stays queued, and
    // any other chain's queued plan is still started in this pass.
    if (chain.pending->catch_up.load(std::memory_order_acquire))
      continue;
    PlanSlot* pending = chain.pending;
    chain.pending = nullptr;
    if (pending->local)
      start_local_transition(doc, i, pending);
    else
      start_transition(doc, i, pending);
    return;
  }
  update_aggregate_state(doc);
}

void Daemon::drop_chain(DocRuntime& doc, int index)
{
  ChainRuntime& chain = doc.chains[index];
  if (chain.current == nullptr && chain.next == nullptr && chain.pending == nullptr)
    return;

  // A chain the new document does not have stops now. Its plans are retired rather than faded: a
  // removal is not a transition from one plan to another, and fading it would mean inventing a
  // fade-to-silence path that nothing else needs (docs/ui-integration-plan.md §1.1). A client that
  // wants the removal to be gradual mutes the chain first, which is a ramp.
  if (chain.next != nullptr)
  {
    reclaimer_.retire(chain.next, &delete_plan_slot);
    chain.next = nullptr;
  }
  if (chain.pending != nullptr)
  {
    reclaimer_.retire(chain.pending, &delete_plan_slot);
    chain.pending = nullptr;
  }
  if (chain.current != nullptr)
  {
    reclaimer_.retire(chain.current, &delete_plan_slot);
    chain.current = nullptr;
  }
  chain.local_remaining = 0;
  chain.transition_active.store(false);
  chain.audible_generation.store(0);
  chain.target_generation.store(0);
  chain.adopted_generation.store(0);
  if (doc.transitioning_chain == index)
    doc.transitioning_chain = -1;
  start_queued_transition(doc);
}

void Daemon::update_aggregate_state(DocRuntime& doc)
{
  // The document-level fields answer one question each: is anything still moving, and what is the
  // device actually hearing. `audible_generation` is therefore the document generation only once
  // every chain has settled at it, and the previous one while a staggered apply is still working.
  bool moving = false;
  unsigned fading = 0;
  for (int i = 0; i < doc.chain_count.load(std::memory_order_relaxed); ++i)
  {
    if (doc.chains[i].transition_active.load())
      ++fading;
    if (doc.chains[i].transition_active.load() || doc.chains[i].pending != nullptr)
      moving = true;
  }
  if (fading > max_concurrent_transitions_.load())
    max_concurrent_transitions_.store(fading);
  doc.transition_active.store(moving);
  doc.audible_generation.store(moving ? doc.previous_generation : doc.rendered_generation);
  doc.target_generation.store(doc.rendered_generation);

  // "Adopted" is the document the render thread has taken up: every chain's command has been
  // processed, whether it started a fade or is waiting its turn.
  doc.adopted_generation.store(doc.rendered_generation);
}

void Daemon::drain_commands(DocRuntime& doc)
{
  bool published = false;
  PlanCommand command;
  while (commands_.pop(command))
  {
    if (command.kind == PlanCommand::Kind::SetParam || command.kind == PlanCommand::Kind::SetBypass)
    {
      // The command names the chain and the generation it was resolved against. During a transition
      // two plans are live for that chain, so the edit goes to whichever of them it names; a plan a
      // structural publish has already superseded is counted as stale rather than applied to the
      // wrong chain.
      if (command.chain >= static_cast<uint32_t>(kMaxChains))
      {
        params_stale_.fetch_add(1);
        continue;
      }
      // Matched by the slot it was resolved against, not only by generation: a local transition's two
      // plans share a generation, and a node's index differs between them. An edit resolved against a
      // local transition's final plan reaches it while the transitional plan is the one playing, which
      // is right -- the node is the same instance in both.
      ChainRuntime& chain = doc.chains[command.chain];
      const auto named = [&command](const PlanSlot* slot) {
        return slot != nullptr && slot == command.slot && slot->generation == command.generation;
      };
      graph::RenderPlan* plan = nullptr;
      if (named(chain.current))
        plan = chain.current->plan.get();
      else if (chain.current != nullptr && named(chain.current->then))
        plan = chain.current->then->plan.get();
      else if (named(chain.next))
        plan = chain.next->plan.get();
      else if (named(chain.pending))
        plan = chain.pending->plan.get();
      else if (chain.pending != nullptr && named(chain.pending->then))
        plan = chain.pending->then->plan.get();

      const bool applied =
        plan != nullptr && (command.kind == PlanCommand::Kind::SetParam
                              ? plan->set_param(command.node, command.param, command.value)
                              : plan->set_bypass(command.node, command.value > 0.5f, static_cast<int>(command.param)));
      if (applied)
        params_applied_.fetch_add(1);
      else
        params_stale_.fetch_add(1); // an unknown param is a control-side bug; counted, not fatal
      continue;
    }

    PlanSlot* next = command.slot;
    if (next == nullptr || command.chain >= static_cast<uint32_t>(kMaxChains))
      continue;

    // The document's shape comes from the commands themselves, so the render thread never reads a
    // count the control thread could move under it mid-drain. A slot from a generation this thread has
    // not seen is a new document: remember where the last settled one was, because
    // `audible_generation` reports that until every chain has moved (see update_aggregate_state).
    if (next->generation != doc.rendered_generation)
    {
      doc.previous_generation = doc.rendered_generation;
      doc.rendered_generation = next->generation;
      // Which content this document holds, as the control thread sees it: written by the owner when
      // it takes content up, and what a switch request names.
      doc.content.store(next->generation, std::memory_order_release);
    }
    if (command.chain_count > 0 && command.chain_count <= static_cast<uint32_t>(kMaxChains))
      doc.chain_count.store(static_cast<int>(command.chain_count), std::memory_order_relaxed);
    published = true;

    const int index = static_cast<int>(command.chain);
    ChainRuntime& chain = doc.chains[index];

    if (next->catch_up.load(std::memory_order_acquire))
    {
      // P8: a plan whose state is being rebuilt by the catch-up thread. It may not be executed here
      // -- that would run it twice, against the catch-up thread's own replay -- so it waits in
      // `pending` until `advance_catch_up` finds its state exactly current, or gives up waiting.
      // That is true whether or not something is playing for the chain: the catch-up thread may be
      // inside the plan right now, and only the claim that `advance_catch_up` takes can say it is not.
      if (chain.pending != nullptr && chain.pending != next)
      {
        // Superseded before it landed: tell the catch-up thread to stop touching it before the
        // reclaimer takes it (it stops within one block, and the grace window is longer than that).
        chain.pending->catch_up_abandoned.store(true, std::memory_order_release);
        reclaimer_.retire(chain.pending, &delete_plan_slot);
      }
      chain.pending = next;
      chain.catch_up_frames_held = 0;
      chain.target_generation.store(next->generation);
      continue;
    }

    if (chain.current == nullptr)
    {
      // Nothing to fade from: adopt it. This is the startup rig, and the first appearance of a chain
      // added by a document -- the device has not produced a block, or the chain is new. A local slot is
      // never planned against nothing, but if one arrives here its final plan is what to adopt.
      if (next->then != nullptr)
      {
        PlanSlot* final_slot = next->then;
        next->then = nullptr;
        reclaimer_.retire(next, &delete_plan_slot);
        next = final_slot;
      }
      chain.next = nullptr;
      chain.current = next;
      chain.audible_generation.store(next->generation);
      chain.adopted_generation.store(next->generation);
      chain.target_generation.store(next->generation);
      chain.transition_active.store(false);
      continue;
    }

    if (chain.next != nullptr || chain.local_remaining > 0 || doc.transitioning_chain >= 0)
    {
      // This chain is fading, or another one is and this daemon fades one chain at a time. A burst
      // coalesces to the newest request (the superseded plan is retired here) rather than nesting
      // fades, which is what rig-pipeline.md §5.3 asks for -- and staggering is what keeps the peak
      // cost of a document apply at two of the largest chain instead of two of the whole document,
      // with no admission control to lean on.
      if (chain.pending != nullptr)
        reclaimer_.retire(chain.pending, &delete_plan_slot);
      chain.pending = next;
      chain.target_generation.store(next->generation);
      continue;
    }

    if (next->local)
      start_local_transition(doc, index, next);
    else
      start_transition(doc, index, next);
  }

  // A document with fewer chains than the last one: the chains that are gone stop now. Done after the
  // drain rather than per command, so a document is never half-dropped while its own commands are
  // still arriving.
  if (published)
  {
    for (int i = doc.chain_count.load(std::memory_order_relaxed); i < kMaxChains; ++i)
      drop_chain(doc, i);
  }
  update_aggregate_state(doc);
}

void Daemon::render_loop()
{
  // The workers first, before this thread promotes and pins itself. A worker is born on its own core
  // (render_pool.h), but on a platform where that cannot be arranged it has to be able to run to pin
  // itself, and a SCHED_FIFO coordinator spinning on its core would never let it.
  std::string pool_error;
  if (!start_render_pool(pool_error))
  {
    std::fprintf(stderr, "[namchaind] %s\n", pool_error.c_str());
    render_pool_degraded_.store(true);
  }

  // The window's period is the configured ceiling here, because the device has not been opened yet
  // and the period it will hand over is not known. `open_device` asks again with the real one.
  promote_render_thread(static_cast<double>(config_.period_size) / static_cast<double>(config_.sample_rate > 0 ? config_.sample_rate : 1));

  std::string error;
  bool memory_locked = false;
  constexpr int kDeviceWaitMs = 1000;

  while (running_.load())
  {
    if (device_ == nullptr)
    {
      if (!open_device(error))
      {
        // Said out loud, once per attempt at the configured backoff. A device that will not open is
        // the failure an operator most needs the reason for, and "the device is not open" in
        // `engine.status` cannot say whether it is missing, busy, or refusing its rate.
        if (config_.verbose)
          std::fprintf(stderr, "[namchaind] device: %s\n", error.c_str());
        set_device_state(DeviceState::Lost);
        std::this_thread::sleep_for(std::chrono::milliseconds(std::max(1u, config_.device_retry_ms)));
        continue;
      }
      if (!device_->start(error))
      {
        if (config_.verbose)
          std::fprintf(stderr, "[namchaind] device start: %s\n", error.c_str());
        close_device();
        set_device_state(DeviceState::Lost);
        std::this_thread::sleep_for(std::chrono::milliseconds(std::max(1u, config_.device_retry_ms)));
        continue;
      }
      device_started_ = true;
      set_device_state(DeviceState::Running);
      // The warm thread, once there is a device to render for: it is born on its own core, and the
      // pools it reads and writes are sized by `open_device` -- so it is started after them and never
      // has to look at a half-built one.
      if (warm_enabled())
      {
        std::string warm_error;
        if (!start_warm_thread(warm_error))
          std::fprintf(stderr, "[namchaind] %s\n", warm_error.c_str());
      }
      // Last, so that the plan, the model and every stream buffer are covered by MCL_CURRENT.
      if (config_.lock_memory && !memory_locked)
      {
        memory_locked = lock_process_memory();
        memory_locked_.store(memory_locked);
        if (!memory_locked && config_.verbose)
          std::fprintf(stderr, "[namchaind] mlockall(MCL_CURRENT) refused; the run is not pinned\n");
      }
      // Last of all, so the bring-up absorbs everything an open does with the stream already
      // running: the warm thread's start and `mlockall` both happen after `start`, and neither of
      // them is the render path's fault.
      if (!bring_stream_up(error))
      {
        fail_device(error);
        std::this_thread::sleep_for(std::chrono::milliseconds(std::max(1u, config_.device_retry_ms)));
        continue;
      }
    }

    const BackendInfo& info = device_->info();
    if (info.capture_exhausted)
    {
      // A file backend that ran out of input. Not a device loss; there is simply no more audio.
      finish_device(error);
      close_device();
      set_device_state(DeviceState::Closed);
      break;
    }

    if (!device_->wait_capture(kDeviceWaitMs, error))
    {
      if (!running_.load())
        break;
      fail_device(error);
      continue;
    }
    const int captured = device_->read_capture(capture_buffer_.data(), info.period_size, 1000, error);
    if (captured < 0)
    {
      if (!running_.load())
        break;
      fail_device(error);
      continue;
    }
    if (captured == 0 && info.capture_exhausted)
    {
      // No frames, and there will be no more: rendering this period would write one period of
      // silence past the end of the input. That is the same artefact BackendInfo::needs_bringup_cycle
      // describes at the other end of the file -- "an output one period longer than the renderer's",
      // which would be blamed on the DSP -- and it is the reason a `--backend file` run could not be
      // compared with namchain-render without trimming it first. A short read is still rendered: its
      // tail is defined silence and it is the last real audio there is.
      continue;
    }
    // A test hook, never parsed from a configuration file: the `file` backend renders flat out, so a
    // test that wants to drive a switch mid-render needs the device thread to spend wall time on a
    // block. Outside the measured block, so it cannot flatter the render time.
    if (config_.warm_test_pace_us != 0)
      std::this_thread::sleep_for(std::chrono::microseconds(config_.warm_test_pace_us));

    // The block's clock starts once its input is in hand: waiting for the device is not render time.
    const auto block_start = std::chrono::steady_clock::now();
    const bool recording_now = recorder_live_.load(std::memory_order_relaxed) != nullptr;
    period_t_capture_ns_ = recording_now ? monotonic_raw_ns() : 0;
    period_t_render_start_ns_ = 0;
    period_t_render_end_ns_ = 0;
    period_t_playback_write_ns_ = 0;
    period_switch_fading_ = false;
    period_warm_hold_ = false;
    period_fade_alpha_start_ = 0.0f;
    period_fade_alpha_end_ = 0.0f;
    tap_sink_.reset();

    {
      // The render path proper: everything here was bound before publication, so it must not touch
      // the allocator, take a lock or make a syscall (namchain/rt_check.h).
      RtScope scope;
      DocRuntime& active = docs_[active_doc_.load(std::memory_order_relaxed)];

      // Commands first, and against the document that is audible at the top of the block: a plan a
      // client published is resolved against *that* document's chains, so it is drained into it even
      // if a switch takes the device thread somewhere else later in this same block.
      drain_commands(active);

      // 0a. A catch-up plan (P8) whose state has become exactly current is taken over here: the same
      //     block the Lite would otherwise play. Before the plans run, so a Full that is ready this
      //     block is crossfaded this block.
      advance_catch_up(active, static_cast<int>(info.period_size));

      const std::size_t width = info.bytes_per_sample;
      const int frames = static_cast<int>(info.period_size);
      std::fill(bus_.begin(), bus_.end(), 0.0f);
      input_sequence_.store(blocks_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
      input_sequence_published_.store(input_sequence_.load(std::memory_order_relaxed),
                                      std::memory_order_relaxed);

      // 0. A switch that is waiting for the warm thread to let go of the incoming document, or for
      //    its own fade, advances here -- before the plans run, so a document taken over this block
      //    is rendered this block rather than the next one.
      switch_begin();

      // 0b. The warm thread's input: one decoded copy of the capture, into a free block of the pool.
      //     Nothing is decoded when nothing is warm, which is what keeps the cost of the feature at
      //     zero until somebody uses it.
      publish_warm_input();

      // 1. Every chain's input, on the coordinator. The decode is a per-sample conversion and a
      //    chain's plan cannot start before its input exists, so this is not worth sharing out.
      for (DocRuntime& doc : docs_)
      {
        if (doc.owner.load(std::memory_order_acquire) != DocOwner::Device)
          continue;
        for (int c = 0; c < doc.chain_count.load(std::memory_order_relaxed); ++c)
        {
          ChainRuntime& chain = doc.chains[c];
          if (chain.current == nullptr)
            continue;

          // Which channel a chain reads is the *incoming* plan's business when a transition is
          // running: a document that moved a chain to another input channel means the new plan hears
          // the new channel from the moment it starts fading in, rather than a fade between two
          // inputs.
          const PlanSlot* source = chain.next != nullptr ? chain.next : chain.current;
          const unsigned channel = static_cast<unsigned>(source->input_channel);
          for (unsigned i = 0; i < info.period_size; ++i)
            chain.in[i] = pcm_decode(capture_buffer_.data() +
                                       (static_cast<std::size_t>(i) * info.capture_channels + channel) * width,
                                     info.format);
        }
      }

      // 1b. What the device actually handed over, per channel and before any routing or mute: the
      //     input level a meter shows has to be the ADC's, not the chain's, or a routing mistake
      //     reads as a dead input. The decode above walks the same buffer, so the extra work is one
      //     decode per channel the chains do not use. Skipped entirely when this daemon does not
      //     measure levels (Config::levels); with `levels_first_frame` only the period's first frame
      //     is decoded and folded, which is the same reading for a fraction of the work -- the point
      //     of that switch is to find out what the per-sample work is worth.
      for (unsigned c = 0; levels_enabled_ && c < info.capture_channels && c < input_levels_.size(); ++c)
      {
        level::Probe& probe = input_levels_[c];
        for (unsigned i = 0; i < info.period_size && (!levels_first_frame_ || i == 0); ++i)
          probe.accumulate(pcm_decode(capture_buffer_.data() +
                                        (static_cast<std::size_t>(i) * info.capture_channels + c) * width,
                                      info.format));
      }

      // 2. The plans, on the pool: one participant per core, each taking every `participants`-th
      //    chain. With `render_threads` at 1 this is the same call it has always been, made inline.
      if (recording_now)
        period_t_render_start_ns_ = monotonic_raw_ns();
      render_pool_.run(this, &Daemon::run_chains_entry, frames);

      // 3. Everything that must keep one owner, in the order it has always run: the crossfade mixes,
      //    the transition bookkeeping and the output bus -- now per document, because a warm document
      //    has a bus of its own. This is what makes a parallel render identical to a serial one
      //    rather than merely similar.
      for (DocRuntime& doc : docs_)
      {
        if (doc.owner.load(std::memory_order_acquire) != DocOwner::Device)
          continue;
        finish_document_block(doc, frames);
      }

      // 4. What the device is being handed: the audible document's bus, or the crossfade between two
      //    of them while a switch runs. This is also where a switch that has faded out is closed.
      switch_mix(frames);
      if (recording_now)
        period_t_render_end_ns_ = monotonic_raw_ns();

      // 4b. The catch-up's input history (P8): one decoded copy of this block's capture into a ring,
      //     and nothing at all when no two-step publish is in flight. The position matters, and it is
      //     the whole of the hand-over's correctness (2026-10-10):
      //
      //     It was written before the plans ran, next to the warm pool. That makes the ring's newest
      //     block the one the device is rendering *now*, and the catch-up thread -- which feeds the
      //     Full's plans from it as fast as they are published -- is therefore always one block ahead
      //     of the condition the render thread takes the plan over on (`catch_up_seq == the block just
      //     rendered`). The condition could then only be satisfied by winning a race between two
      //     threads inside one 1.33 ms block, which is lost in the steady state: measured on the pedal,
      //     the render thread saw `catch_up_seq` exactly one block past the comparison on every check
      //     of the whole catch-up. The plan was taken over on the patience bound instead, and only
      //     after that did the comparison agree -- `hold.abandoned: 1`, `hold.exact: 0`.
      //
      //     Written here, at the end of the block, the newest block in the ring is the one just
      //     rendered, so the check at the top of the next block sees exactly the state it requires as
      //     soon as the catch-up thread has fed it: no race, and the hand-over happens the block the
      //     window covers. Nothing else reads the ring, and the replay's own block alignment is
      //     unaffected -- the sequence recorded is the block's either way.
      write_input_history();

      // Global mute, after every chain has run, for the same reason a per-chain mute is a skip.
      if (mute_.load())
        std::fill(bus_.begin(), bus_.end(), 0.0f);

      // One encode for the whole bus: two chains writing one channel are summed, and pcm_encode
      // clamps, so a sum that exceeds full scale saturates rather than wrapping.
      std::fill(playback_buffer_.begin(), playback_buffer_.end(), 0);
      for (unsigned i = 0; i < info.period_size; ++i)
      {
        for (unsigned c = 0; c < info.playback_channels; ++c)
        {
          const float sample = bus_[static_cast<std::size_t>(c) * info.period_size + i];
          if (levels_enabled_ && c < output_levels_.size() && (!levels_first_frame_ || i == 0))
            output_levels_[c].accumulate(sample);
          pcm_encode(playback_buffer_.data() +
                       (static_cast<std::size_t>(i) * info.playback_channels + c) * width,
                     info.format, sample);
        }
      }
    }

    // Outside the RT scope: the guard's counters are read for a report, not needed to render a block,
    // and the scope is kept to the work that has a deadline. Summed across the audible chains, because
    // "a node is failed" is a fact about the rig rather than about one chain.
    {
      unsigned failed = 0;
      uint64_t trips = 0;
      DocRuntime& guard_doc = active_document();
      for (int c = 0; c < guard_doc.chain_count.load(std::memory_order_relaxed); ++c)
      {
        ChainRuntime& chain = guard_doc.chains[c];
        if (chain.current == nullptr)
          continue;
        failed += chain.current->plan->failed_node_count();
        trips += chain.current->plan->guard_trips();
        chain.failed_nodes.store(static_cast<unsigned>(chain.current->plan->failed_node_count()));
        chain.guard_trips.store(chain.current->plan->guard_trips());
      }
      failed_nodes_.store(failed);
      guard_trips_.store(trips);
    }

    if (device_->try_write_playback(playback_buffer_.data(), info.period_size, error) < 0)
    {
      if (!running_.load())
        break;
      fail_device(error);
      continue;
    }
    if (recording_now)
      period_t_playback_write_ns_ = monotonic_raw_ns();
    account_render_time(std::chrono::steady_clock::now() - block_start, info);
    account_period();

    reclaimer_.advance_epoch();
    blocks_.fetch_add(1);
    const uint64_t xruns = device_->driver_xruns();
    // Steady-state only: what bring-up accounted for is reported as `startup_xruns` and is not a
    // missed deadline. Without the subtraction a pedal that resumes its rig at power-up banks the
    // artefact of starting into the number a player is meant to be able to trust.
    xruns_.store(xruns - std::min(xruns, startup_xruns_.load(std::memory_order_relaxed)));

    // The recent-trouble buckets: what arrived since the last block, drained periodically so the
    // number means "lately" rather than "ever".
    if (xruns > last_xruns_)
      recent_xruns_.fetch_add(xruns - last_xruns_);
    last_xruns_ = xruns;
    if (blocks_.load() % kRecentDecayBlocks == 0)
    {
      recent_xruns_.store(decay_recent_trouble(recent_xruns_.load()));
      recent_render_errors_.store(decay_recent_trouble(recent_render_errors_.load()));
    }
  }

  // Give the backend its chance to write what it accumulated (a `file` backend's output WAV) before
  // the object is destroyed. A device backend has nothing to finish, and says so by doing nothing.
  finish_device(error);
  close_device();
  stop_warm_thread();
  render_pool_.stop();
  render_threads_active_.store(1);
}

bool Daemon::start_render_pool(std::string& error)
{
  error.clear();
  render_threads_active_.store(1);
  render_cores_mask_.store(0);

  if (config_.render_threads <= 1)
    return true; // one participant: `run` calls the work inline, and nothing is started

  std::string pool_error;
  // The period the workers are asked to finish inside: the configured ceiling, because the device has
  // not been opened yet. A worker's window is set when it is created and is not revised afterwards
  // (the coordinator's is, in `open_device`), which is why the estimate is conservative.
  const double estimate = static_cast<double>(config_.period_size) /
                          static_cast<double>(config_.sample_rate > 0 ? config_.sample_rate : 1);
  if (!render_pool_.start(config_.render_threads, config_.cpu, config_.rt_priority, pool_error, estimate))
  {
    error = pool_error;
    return false;
  }
  if (!render_pool_.degraded_reason().empty())
  {
    // Started, but smaller than asked for. Not a refusal: the render path runs, and every report of
    // this run has to say it was not the multi-core configuration it was configured to be.
    error = render_pool_.degraded_reason();
    std::fprintf(stderr, "[namchaind] %s\n", error.c_str());
    return false;
  }
  return true;
}

void Daemon::publish_render_state()
{
  uint64_t mask = 0;
  for (const RenderParticipant& participant : render_pool_.participants())
  {
    if (config_.verbose)
      std::fprintf(stderr, "[namchaind] render participant %u: %s\n", participant.index,
                   rt::describe_scheduling(participant.scheduling).c_str());
    if (participant.scheduling.cpu >= 0 && participant.scheduling.cpu < 64)
      mask |= (uint64_t{1} << participant.scheduling.cpu);
  }
  render_threads_active_.store(render_pool_.threads());
  render_cores_mask_.store(mask);
}

void Daemon::run_chains(unsigned participant, unsigned participants, int frames) noexcept
{
  // Every document this thread owns, which is one of them in every configuration but the block a
  // switch is taking over in. A warm document is not here at all: it is rendered by its own thread on
  // its own core, and this one may not touch it.
  for (DocRuntime& doc : docs_)
  {
    if (doc.owner.load(std::memory_order_acquire) == DocOwner::Device)
      run_document_chains(doc, participant, participants, frames);
  }
}

void Daemon::run_document_chains(DocRuntime& doc, unsigned participant, unsigned participants,
                                 int frames) noexcept
{
  // Every `participants`-th chain. Nothing here may touch another participant's chain, and nothing
  // here may touch the transition bookkeeping: `current` and `next` are read, never written, and the
  // coordinator does not move them until every participant has finished this block.
  const bool collect_taps =
    (participants == 1) && (&doc == &active_document()) && recorder_taps_enabled_.load(std::memory_order_relaxed);
  for (int c = static_cast<int>(participant); c < doc.chain_count.load(std::memory_order_relaxed);
       c += static_cast<int>(participants))
  {
    ChainRuntime& chain = doc.chains[c];
    if (chain.current == nullptr)
      continue;

    if (collect_taps)
      tap_sink_.chain_index = static_cast<uint32_t>(c);
    if (chain.next != nullptr)
    {
      // Dual-render: both plans run on the same input, in the order they always have (the outgoing
      // one first), and their chain outputs are equal-power crossfaded later on the coordinator.
      chain.current->plan->execute(chain.in.data(), chain.old.data(), frames);
      chain.next->plan->execute(chain.in.data(), chain.incoming.data(), frames,
                                collect_taps ? &tap_sink_ : nullptr);
    }
    else
    {
      chain.current->plan->execute(chain.in.data(), chain.out.data(), frames,
                                   collect_taps ? &tap_sink_ : nullptr);
    }
  }
}

void Daemon::finish_document_block(DocRuntime& doc, int frames) noexcept
{
  // One owner for everything that must not be shared: the crossfade mixes, the transition bookkeeping
  // and the sum into this document's bus. With one document and no transition this is the loop that
  // has always run, in the order it has always run.
  const bool audible = &doc == &active_document();
  std::fill(doc.bus.begin(), doc.bus.end(), 0.0f);
  for (int c = 0; c < doc.chain_count.load(std::memory_order_relaxed); ++c)
  {
    ChainRuntime& chain = doc.chains[c];
    if (chain.current == nullptr)
      continue;
    const PlanSlot* source = chain.next != nullptr ? chain.next : chain.current;
    // What `engine.levels` will describe: published here, by the owner, so the control thread reads
    // a pointer that is not moving under it. The slot outlives this by the reclaimer's grace window,
    // which is what makes the reader's copy usable after it is taken.
    chain.reported_slot.store(chain.current, std::memory_order_relaxed);

    if (chain.next != nullptr)
    {
      // Dual-render: both plans ran on the same participant, and their chain outputs are equal-power
      // crossfaded here. mix() has finished reading old, so the outgoing plan can be retired; the
      // control thread frees it after the reclaimer's grace window.
      chain.crossfade.mix(chain.old.data(), chain.incoming.data(), chain.out.data(), frames);
      if (!chain.crossfade.active())
        finish_transition(doc, c);
    }
    else if (chain.local_remaining > 0)
    {
      // One plan, also during a local transition: its crossfades sit inside it, at the inputs the
      // edit changed, and everything the edit did not touch runs once.
      chain.local_remaining -= frames;
      if (chain.local_remaining <= 0)
        finish_local_transition(doc, c);
    }

    // Mute is a zeroing of the *emitted* copy, applied after execute so the chain keeps running:
    // a muted chain whose inference is skipped freezes state and clicks on unmute (G14). It is
    // also why this is a skip rather than a reason not to execute at all.
    if (chain.mute.load())
      continue;

    float* destination = doc.bus.data() + static_cast<std::size_t>(source->output_channel) * frames;
    // The meter follows the audible document: a warm rig's levels are not what the player is hearing,
    // and a document being faded out is not either.
    level::Probe* out_level = audible && levels_enabled_ && c < static_cast<int>(chain_levels_.size())
                                ? &chain_levels_[c]
                                : nullptr;
    for (int i = 0; i < frames; ++i)
    {
      destination[i] += chain.out[static_cast<std::size_t>(i)];
      // The sum above is the audio and always runs; the fold is the measurement and does not.
      if (out_level != nullptr && (!levels_first_frame_ || i == 0))
        out_level->accumulate(chain.out[static_cast<std::size_t>(i)]);
    }
  }

  // What this document last rendered, for the other thread: the outgoing side of a switch is read
  // from here before a fade has published anything, and the fade itself reads the pool below.
  doc.published_bus = doc.bus;
  doc.blocks.fetch_add(1, std::memory_order_relaxed);
  doc.input_seq.store(input_sequence_.load(std::memory_order_relaxed), std::memory_order_relaxed);
  if (doc.owner.load(std::memory_order_relaxed) == DocOwner::Warm)
    doc.warm_blocks.fetch_add(1, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// The warm set (docs/warm-set.md)
// ---------------------------------------------------------------------------

int Daemon::document_with_content(uint64_t content) const
{
  if (content == 0)
    return -1;
  for (int i = 0; i < kMaxDocuments; ++i)
  {
    if (docs_[i].content.load(std::memory_order_acquire) == content)
      return i;
  }
  return -1;
}

void Daemon::publish_warm_input() noexcept
{
  if (!warm_.inputs.configured())
    return;

  // Only when there is a warm document to render: an idle warm thread costs the render path nothing,
  // and neither does a configured but unused warm core.
  bool wanted = false;
  for (DocRuntime& doc : docs_)
  {
    if (doc.owner.load(std::memory_order_acquire) == DocOwner::Warm)
    {
      wanted = true;
      break;
    }
  }
  if (!wanted)
    return;

  const BackendInfo& info = device_->info();
  uint32_t index = 0;
  float* block = warm_.inputs.acquire(input_sequence_.load(std::memory_order_relaxed), index);
  if (block == nullptr)
  {
    // Every block is in flight: the warm thread is behind by the whole pool. Counted against the
    // documents it is holding, because "this rig is not current" is what the number means.
    for (DocRuntime& doc : docs_)
    {
      if (doc.owner.load(std::memory_order_acquire) == DocOwner::Warm)
        doc.drops.fetch_add(1, std::memory_order_relaxed);
    }
    return;
  }

  const std::size_t width = info.bytes_per_sample;
  for (unsigned c = 0; c < warm_input_channels_ && c < info.capture_channels; ++c)
  {
    float* plane = block + static_cast<std::size_t>(c) * info.period_size;
    for (unsigned i = 0; i < info.period_size; ++i)
      plane[i] = pcm_decode(capture_buffer_.data() +
                              (static_cast<std::size_t>(i) * info.capture_channels + c) * width,
                            info.format);
  }
  warm_.inputs.publish(index);
  wake_warm_thread();
}

void Daemon::switch_begin() noexcept
{
  const int audible = active_doc_.load(std::memory_order_relaxed);

  if (switch_phase_ == SwitchPhase::Idle)
  {
    const uint64_t request = switch_request_seq_.load(std::memory_order_acquire);
    if (request == switch_seen_seq_ || request == 0)
      return;
    switch_seen_seq_ = request;

    const uint64_t content = switch_request_content_.load(std::memory_order_acquire);
    const int target = document_with_content(content);
    // A warm thread that is not running -- no device has been open yet, or one was lost -- cannot let
    // go of anything, so the request is withdrawn rather than left to time out.
    const bool warm_running = warm_.thread.joinable();
    if (!warm_running || target < 0 || target == audible ||
        docs_[target].owner.load(std::memory_order_acquire) != DocOwner::Warm)
    {
      // Not warm any more: the client cooled it, warmed something else over it, or it is already the
      // document being heard. Withdrawn and reported rather than served -- the control thread knows
      // what to do next (it falls back to a cold load).
      take_request_.store(-1, std::memory_order_release);
      switches_withdrawn_.fetch_add(1, std::memory_order_relaxed);
      switch_last_doc_.store(-1, std::memory_order_relaxed);
      switch_done_seq_.store(request, std::memory_order_release);
      switch_request_content_.store(0, std::memory_order_relaxed);
      return;
    }

    // The outgoing side of the fade starts as this document's own last block, which is in hand and
    // cannot be being written by anyone else: this thread rendered it, last block.
    switch_outgoing_ = audible;
    std::copy(docs_[audible].published_bus.begin(), docs_[audible].published_bus.end(),
              switch_outgoing_bus_.begin());
    docs_[audible].publish_wanted.store(true, std::memory_order_release);
    switch_incoming_ = target;
    switch_phase_ = SwitchPhase::AwaitingRelease;
    // The document is spoken for from here: the warm thread lets go of it and must not pick it up
    // again before this thread has taken it, or the handover would be a race the warm thread wins by
    // being faster.
    take_request_.store(target, std::memory_order_release);
    warm_release_.store(static_cast<unsigned>(target + 1), std::memory_order_release);
    wake_warm_thread();
    if (recorder_trace_enabled_.load(std::memory_order_relaxed))
    {
      recorder_busy_.store(true);
      if (Recorder* r = recorder_live_.load(std::memory_order_acquire))
        r->push_trace_render(make_trace_event("warm_release_req", "render", monotonic_raw_ns(),
                                              blocks_.load(std::memory_order_relaxed), nullptr, target));
      recorder_busy_.store(false);
    }
    return;
  }

  if (switch_phase_ == SwitchPhase::AwaitingRelease)
  {
    DocRuntime& incoming = docs_[switch_incoming_];
    if (!claim_document(incoming.owner, DocOwner::Device))
    {
      // Still the warm thread's. It lets go in `warm_service`'s second step, which runs between
      // passes -- and a warm block can be held for milliseconds (`warm_test_hold_ms` is the test
      // that asks what a starved warm thread does) -- so the answer is to wait a block and ask
      // again, not to take the document anyway. Falling through here released a document another
      // thread was still rendering, then made it audible and faded it in underneath that thread:
      // both wrote the same bus (TSan, 2026-10-22), and the switch raced the warm set.
      return;
    }

    // Content, not owner, is what the request named: if the document was warmed with something else
    // between the request and this claim, this is a different rig and the request is withdrawn.
    if (incoming.content.load(std::memory_order_acquire) !=
        switch_request_content_.load(std::memory_order_acquire))
    {
      release_document(incoming.owner);
      wake_warm_thread(); // it is free again: whatever was warmed there is warm again
      take_request_.store(-1, std::memory_order_release);
      switches_withdrawn_.fetch_add(1, std::memory_order_relaxed);
      switch_phase_ = SwitchPhase::Idle;
      switch_incoming_ = -1;
      switch_outgoing_ = -1;
      docs_[switch_outgoing_ >= 0 ? switch_outgoing_ : active_doc_.load(std::memory_order_relaxed)]
        .publish_wanted.store(false, std::memory_order_release);
      switch_done_seq_.store(switch_seen_seq_, std::memory_order_release);
      switch_request_content_.store(0, std::memory_order_relaxed);
      return;
    }

    DocRuntime& outgoing = docs_[switch_outgoing_];
    // Let go of the outgoing document before anything else touches it: the warm thread picks it up
    // from `Free` and keeps it current, which is what the rest of the fade is mixed against. It has
    // to be told: nothing else about this block looks like work to it.
    release_document(outgoing.owner);
    // The new active document *before* the wake: a warm thread woken between the release and the
    // store would see the outgoing document still marked audible, decline to claim it, and -- since
    // the device publishes no warm input while nothing is warm -- never be woken again.
    active_doc_.store(switch_incoming_, std::memory_order_release);
    wake_warm_thread();

    take_request_.store(-1, std::memory_order_release);
    const int fade = transition_frames();
    for (std::size_t ch = 0; ch < kMaxLevelChannels; ++ch)
      switch_fades_[ch].fade.start(fade);
    switch_started_block_ = blocks_.load(std::memory_order_relaxed);
    switches_.fetch_add(1, std::memory_order_relaxed);
    switch_last_doc_.store(switch_incoming_, std::memory_order_relaxed);
    switch_phase_ = SwitchPhase::Fading;
    if (recorder_trace_enabled_.load(std::memory_order_relaxed))
    {
      recorder_busy_.store(true);
      if (Recorder* r = recorder_live_.load(std::memory_order_acquire))
        r->push_trace_render(make_trace_event("warm_claimed", "render", monotonic_raw_ns(),
                                              blocks_.load(std::memory_order_relaxed), nullptr, switch_incoming_,
                                              fade));
      recorder_busy_.store(false);
    }
    return;
  }
}

void Daemon::switch_mix(int frames) noexcept
{
  const int audible = active_doc_.load(std::memory_order_relaxed);
  DocRuntime& active = docs_[audible];

  if (switch_phase_ != SwitchPhase::Fading)
  {
    std::copy(active.bus.begin(), active.bus.end(), bus_.begin());
    return;
  }

  // The outgoing document's audio for this block: whatever the warm thread has published since the
  // last block, or the block already in hand when it has published nothing. A hold is a plateau on
  // the side that is fading *out*, never a stall on the audible one, and it is counted.
  DocRuntime& outgoing = docs_[switch_outgoing_];
  bool warm_hold = false;
  if (outgoing.bus_pool.configured())
  {
    uint32_t index = 0;
    uint64_t seq = 0;
    const float* block = nullptr;
    bool fresh = false;
    while (outgoing.bus_pool.take(index, seq, block))
    {
      std::copy(block, block + switch_outgoing_bus_.size(), switch_outgoing_bus_.begin());
      outgoing.bus_pool.give_back(index);
      fresh = true;
    }
    if (!fresh)
    {
      outgoing.holds.fetch_add(1, std::memory_order_relaxed);
      warm_hold = true;
    }
  }

  const unsigned channels = active_playback_channels_.load(std::memory_order_relaxed);
  const std::size_t plane = static_cast<std::size_t>(frames);
  period_switch_fading_ = true;
  period_warm_hold_ = warm_hold;
  period_fade_alpha_start_ = switch_fades_[0].fade.progress();
  for (unsigned c = 0; c < channels && c < kMaxLevelChannels; ++c)
  {
    const float* from = switch_outgoing_bus_.data() + static_cast<std::size_t>(c) * plane;
    const float* to = active.bus.data() + static_cast<std::size_t>(c) * plane;
    float* out = bus_.data() + static_cast<std::size_t>(c) * plane;
    switch_fades_[c].fade.mix(from, to, out, frames);
  }
  period_fade_alpha_end_ = switch_fades_[0].fade.progress();

  if (!switch_fades_[0].fade.active())
  {
    // The fade has closed: this document is the audible one, and the document that faded out is the
    // warm one. Nothing has to be published for it any more.
    outgoing.publish_wanted.store(false, std::memory_order_release);
    // On the document the switch landed in: that is the one a client asked about, and the one whose
    // entry in `engine.status` reports how long the handover took.
    const uint64_t hb = blocks_.load(std::memory_order_relaxed) - switch_started_block_;
    docs_[audible].handover_blocks.store(hb, std::memory_order_relaxed);
    if (recorder_trace_enabled_.load(std::memory_order_relaxed))
    {
      recorder_busy_.store(true);
      if (Recorder* r = recorder_live_.load(std::memory_order_acquire))
        r->push_trace_render(make_trace_event("fade_complete", "render", monotonic_raw_ns(),
                                              blocks_.load(std::memory_order_relaxed), nullptr, audible,
                                              static_cast<int32_t>(hb)));
      recorder_busy_.store(false);
    }
    const uint64_t request = switch_seen_seq_;
    switch_phase_ = SwitchPhase::Idle;
    switch_incoming_ = -1;
    switch_outgoing_ = -1;
    switch_done_seq_.store(request, std::memory_order_release);
    switch_request_content_.store(0, std::memory_order_relaxed);
  }
}

bool Daemon::start_warm_thread(std::string& error)
{
  error.clear();
  if (!warm_enabled() || warm_.thread.joinable())
    return true;
  if (config_.render_threads > 1)
  {
    error = "warm_cpus and render_threads above 1 cannot both be used: multi-core rendering splits "
            "one document's chains across cores, and a warm document beside it has never been measured";
    return false;
  }
  if (!docs_[active_doc_.load(std::memory_order_relaxed)].bus_pool.configured() || !warm_.inputs.configured())
  {
    // Nothing to render from or into: this can only mean the device is not open, and the caller starts
    // the thread when it is.
    return true;
  }

  warm_.cpu.store(config_.warm_cpus.front(), std::memory_order_relaxed);
  warm_quit_.store(false, std::memory_order_relaxed);

  const int cpu = warm_.cpu.load(std::memory_order_relaxed);
  const int priority = config_.warm_priority;
  const double period = static_cast<double>(config_.period_size) /
                        static_cast<double>(config_.sample_rate > 0 ? config_.sample_rate : 1);
  pthread_t handle{};
  pthread_attr_t attr;
  pthread_attr_init(&attr);
#if defined(__linux__)
  // Born on its own core, like a render worker: a thread inherits its creator's affinity, and the
  // device thread is already pinned and already real-time by the time this runs.
  if (cpu >= 0 && cpu < CPU_SETSIZE)
  {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    pthread_attr_setaffinity_np(&attr, sizeof(set), &set);
  }
#endif
  warm_.thread = std::thread([this, priority, cpu, period] {
    warm_.scheduling = rt::apply_scheduling(priority, cpu, period);
    if (config_.verbose)
      std::fprintf(stderr, "[namchaind] warm thread: %s\n", rt::describe_scheduling(warm_.scheduling).c_str());
    warm_loop();
  });
  pthread_attr_destroy(&attr);
  (void)handle;
  if (config_.verbose)
    std::fprintf(stderr, "[namchaind] warm thread on cpu %d at priority %d\n", cpu, config_.warm_priority);
  return true;
}

void Daemon::stop_warm_thread() noexcept
{
  if (!warm_.thread.joinable())
    return;
  warm_quit_.store(true, std::memory_order_release);
  warm_.sequence.fetch_add(1, std::memory_order_release);
  warm_.sequence.notify_all();
  warm_.thread.join();
}

void Daemon::warm_loop()
{
  for (;;)
  {
    {
      // The warm path: the same no-allocation, no-lock, no-syscall discipline as the device thread's
      // render path. It runs on its own core, at a priority below the render thread and below the
      // audio interrupt that shares its core on the pedal.
      RtScope scope;
      warm_service();
    }
    if (warm_quit_.load(std::memory_order_acquire))
      return;

    const uint64_t seen = warm_.sequence.load(std::memory_order_acquire);
    warm_.parked.store(true, std::memory_order_release);
    if (warm_.sequence.load(std::memory_order_acquire) != seen)
    {
      warm_.parked.store(false, std::memory_order_release);
      continue;
    }
    if (warm_quit_.load(std::memory_order_acquire))
      return;

    // Before sleeping, look at the state a wake would have been about: a document this thread can
    // pick up. A wake that arrives while `warm_service` is running above is *consumed* by the
    // `seen` load -- that pass has already run and did not act on it -- and nothing wakes this
    // thread again until an input arrives for a document it holds. If it holds none, that never
    // happens: the device stops publishing warm input while no document is warm, so there is no
    // second wake. Claiming here also gives the device somebody to feed on its next block.
    //
    // The check has to come after `seen` is read, not before: a state change before the read is in
    // `seen` and would otherwise sleep through it. One that happens after the read bumps the
    // sequence, and `wait(seen)` then returns at once -- which is why the check is repeated just
    // before the wait.
    const auto claim_if_any = [this] {
      if (warm_doc_ >= 0 && docs_[warm_doc_].owner.load(std::memory_order_acquire) == DocOwner::Warm)
        return false; // already ours; with no input there is nothing to do
      return claim_warm_document(warm_doc_) != nullptr;
    };
    if (claim_if_any())
    {
      warm_.parked.store(false, std::memory_order_release);
      continue;
    }

    unsigned spins = 0;
    while (spins < 20000 && warm_.sequence.load(std::memory_order_acquire) == seen &&
           !warm_quit_.load(std::memory_order_acquire))
    {
      std::atomic_signal_fence(std::memory_order_seq_cst);
      ++spins;
    }
    if (warm_.sequence.load(std::memory_order_acquire) == seen && !warm_quit_.load(std::memory_order_acquire))
    {
      if (claim_if_any())
      {
        warm_.parked.store(false, std::memory_order_release);
        continue;
      }
      warm_.sequence.wait(seen, std::memory_order_acquire);
    }
    warm_.parked.store(false, std::memory_order_release);
  }
}

void Daemon::warm_service() noexcept
{
  // 1. The mailbox: compiled content, newest wins. Older commands are retired here rather than at the
  //    control thread, which may not free a plan a render thread could be inside.
  WarmContent command = pending_warm_;
  bool have_command = warm_have_pending_;
  warm_have_pending_ = false;
  WarmContent newer;
  while (warm_commands_.pop(newer))
  {
    if (have_command)
      retire_warm_content(command);
    command = newer;
    have_command = true;
  }

  // 2. A document let go of, either because a switch is taking it over (keep the content) or because
  //    the control thread is cooling it (retire it).
  const unsigned release = warm_release_.load(std::memory_order_acquire);
  if (release != 0)
  {
    const int index = static_cast<int>(release) - 1;
    if (index >= 0 && index < kMaxDocuments && docs_[index].owner.load(std::memory_order_acquire) == DocOwner::Warm)
    {
      release_warm_document(docs_[index], /*retire=*/false);
      warm_release_.store(0, std::memory_order_release);
      if (recorder_trace_enabled_.load(std::memory_order_relaxed))
      {
        recorder_warm_busy_.store(true);
        if (Recorder* r = recorder_live_.load(std::memory_order_acquire))
          r->push_trace_warm(make_trace_event("warm_released", "warm", monotonic_raw_ns(),
                                              blocks_.load(std::memory_order_relaxed), nullptr, index));
        recorder_warm_busy_.store(false);
      }
    }
  }
  const unsigned cool = warm_cool_.load(std::memory_order_acquire);
  if (cool != 0)
  {
    const int index = static_cast<int>(cool) - 1;
    if (index >= 0 && index < kMaxDocuments && docs_[index].owner.load(std::memory_order_acquire) == DocOwner::Warm)
    {
      release_warm_document(docs_[index], /*retire=*/true);
      warm_cool_.store(0, std::memory_order_release);
    }
  }

  // 3. Install content into the document the control thread named for it, when that document is
  //    ours or empty. It is checked here rather than trusted because a switch can have moved the
  //    document between the control thread's decision and this block.
  if (have_command)
  {
    const int target = static_cast<int>(command.doc);
    const int audible = active_doc_.load(std::memory_order_acquire);
    if (target >= 0 && target < kMaxDocuments && target != audible)
    {
      DocRuntime& doc = docs_[target];
      const DocOwner owner = doc.owner.load(std::memory_order_acquire);
      const bool ours = owner == DocOwner::Warm;
      if (ours || (owner == DocOwner::Free && doc.content.load(std::memory_order_acquire) == 0))
      {
        if (ours)
          retire_warm_content_of(doc);
        doc.chain_count.store(static_cast<int>(command.chain_count), std::memory_order_relaxed);
        doc.transitioning_chain = -1;
        doc.rendered_generation = command.generation;
        doc.previous_generation = command.generation;
        doc.audible_generation.store(command.generation, std::memory_order_relaxed);
        doc.target_generation.store(command.generation, std::memory_order_relaxed);
        doc.adopted_generation.store(command.generation, std::memory_order_relaxed);
        doc.transition_active.store(false, std::memory_order_relaxed);
        for (int c = 0; c < kMaxChains; ++c)
        {
          ChainRuntime& chain = doc.chains[c];
          chain.current = c < static_cast<int>(command.chain_count) ? command.slots[c] : nullptr;
          chain.next = nullptr;
          chain.pending = nullptr;
          chain.local_remaining = 0;
          chain.mute.store(false, std::memory_order_relaxed);
          chain.transition_active.store(false, std::memory_order_relaxed);
          chain.audible_generation.store(chain.current == nullptr ? 0 : command.generation,
                                         std::memory_order_relaxed);
          chain.target_generation.store(chain.current == nullptr ? 0 : command.generation,
                                        std::memory_order_relaxed);
          chain.adopted_generation.store(chain.current == nullptr ? 0 : command.generation,
                                         std::memory_order_relaxed);
        }
        doc.content.store(command.generation, std::memory_order_release);
        have_command = false;
      }
    }
    // Not installed this pass: it stays in hand and is retried on the next one. Nothing is lost -- the
    // content is compiled and owned by this thread -- and `rig.warm` reports `warming` until it lands.
  }
  pending_warm_ = have_command ? command : WarmContent{};
  warm_have_pending_ = have_command;


  // 4. Render: one block per input the device thread has published, as many as it takes to catch up.
  DocRuntime* doc = claim_warm_document(warm_doc_);
  uint32_t index = 0;
  uint64_t seq = 0;
  const float* planes = nullptr;
  while (warm_.inputs.take(index, seq, planes))
  {
    if (doc != nullptr && doc->chain_count.load(std::memory_order_relaxed) > 0)
      render_warm_document(*doc, planes, seq);
    // A test hook, never parsed from a configuration file: a warm thread that cannot keep up is the
    // failure T8 falsifies, and an engineered one is the only way to test that it is *reported*
    // rather than merely survived.
    if (config_.warm_test_hold_ms != 0)
      std::this_thread::sleep_for(std::chrono::milliseconds(config_.warm_test_hold_ms));
    warm_.inputs.give_back(index);
    // A switch has asked for this document: let go of it now, even mid-drain. The request is
    // otherwise only read at the top of `warm_service`, and a warm thread that is behind never gets
    // back there -- it always has another input to render -- so the device thread would wait for a
    // release that only arrives when the audio stops. That is the starvation this path exists for,
    // and the device cannot take the document from under this thread instead: both render its bus.
    const int held = doc != nullptr ? static_cast<int>(doc - docs_) : -1;
    if (held >= 0 && take_request_.load(std::memory_order_acquire) == held)
    {
      release_warm_document(*doc, /*retire=*/false);
      // The request this answered is spent. Clearing it keeps the next pass -- or whatever holds
      // that index next -- from reading a stale release as a fresh one.
      if (warm_release_.load(std::memory_order_acquire) == static_cast<unsigned>(held + 1))
        warm_release_.store(0, std::memory_order_release);
      if (recorder_trace_enabled_.load(std::memory_order_relaxed))
      {
        recorder_warm_busy_.store(true);
        if (Recorder* r = recorder_live_.load(std::memory_order_acquire))
          r->push_trace_warm(make_trace_event("warm_released", "warm", monotonic_raw_ns(),
                                              blocks_.load(std::memory_order_relaxed), nullptr, held));
        recorder_warm_busy_.store(false);
      }
      doc = nullptr;
      continue;
    }
    // A document taken over by the device thread mid-drain is not ours to render any more.
    if (doc != nullptr && doc->owner.load(std::memory_order_acquire) != DocOwner::Warm)
    {
      doc = claim_warm_document(warm_doc_);
    }
  }
}

void Daemon::render_warm_document(DocRuntime& doc, const float* planes, uint64_t seq) noexcept
{
  const int frames = static_cast<int>(active_period_.load(std::memory_order_relaxed));
  if (frames <= 0)
    return;
  const std::size_t plane = static_cast<std::size_t>(frames);

  // Each chain's input, from the decoded planes the device thread published -- the same samples, from
  // the same decode, that the audible document is being fed.
  for (int c = 0; c < doc.chain_count.load(std::memory_order_relaxed); ++c)
  {
    ChainRuntime& chain = doc.chains[c];
    if (chain.current == nullptr)
      continue;
    const unsigned channel = static_cast<unsigned>(chain.current->input_channel);
    if (channel >= warm_input_channels_)
      continue;
    const float* source = planes + static_cast<std::size_t>(channel) * plane;
    std::copy(source, source + frames, chain.in.begin());
  }

  // One plan per chain: no crossfade and no transition bookkeeping, because a document that is not
  // audible has nothing to fade between -- warming a rig replaces its content whole.
  for (int c = 0; c < doc.chain_count.load(std::memory_order_relaxed); ++c)
  {
    ChainRuntime& chain = doc.chains[c];
    if (chain.current == nullptr)
      continue;
    chain.current->plan->execute(chain.in.data(), chain.out.data(), frames);
  }

  std::fill(doc.bus.begin(), doc.bus.end(), 0.0f);
  for (int c = 0; c < doc.chain_count.load(std::memory_order_relaxed); ++c)
  {
    ChainRuntime& chain = doc.chains[c];
    if (chain.current == nullptr || chain.mute.load())
      continue;
    float* destination = doc.bus.data() + static_cast<std::size_t>(chain.current->output_channel) * plane;
    for (int i = 0; i < frames; ++i)
      destination[i] += chain.out[static_cast<std::size_t>(i)];
  }
  std::copy(doc.bus.begin(), doc.bus.end(), doc.published_bus.begin());

  // Published only when a switch is listening: outside a fade nobody reads it, and a warm thread that
  // published anyway would spend its core on audio nobody will hear.
  if (doc.publish_wanted.load(std::memory_order_acquire) && doc.bus_pool.configured())
  {
    uint32_t index = 0;
    float* block = doc.bus_pool.acquire(seq, index);
    if (block != nullptr)
    {
      std::copy(doc.bus.begin(), doc.bus.end(), block);
      doc.bus_pool.publish(index);
      wake_warm_thread();
    }
  }

  doc.blocks.fetch_add(1, std::memory_order_relaxed);
  doc.warm_blocks.fetch_add(1, std::memory_order_relaxed);
  doc.input_seq.store(seq, std::memory_order_relaxed);
  const uint64_t sequence = input_sequence_.load(std::memory_order_relaxed);
  const uint64_t seen = sequence - (seq > sequence ? 0 : seq);
  if (seen > doc.worst_behind.load(std::memory_order_relaxed))
    doc.worst_behind.store(seen, std::memory_order_relaxed);
  if (doc.first_block_ns.load(std::memory_order_relaxed) == 0)
  {
    const uint64_t now = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count());
    doc.first_block_ns.store(now, std::memory_order_relaxed);
  }
  warm_.blocks.fetch_add(1, std::memory_order_relaxed);
}

DocRuntime* Daemon::claim_warm_document(int& index) noexcept
{
  // Already ours: a claim is for taking a document *up*, and one this thread is already rendering is
  // not free to claim. Without this the warm thread would find its own document unclaimable on every
  // pass after the first and render nothing at all.
  if (warm_doc_ >= 0 && warm_doc_ < kMaxDocuments)
  {
    DocRuntime& mine = docs_[warm_doc_];
    if (mine.owner.load(std::memory_order_acquire) == DocOwner::Warm &&
        mine.content.load(std::memory_order_acquire) != 0)
    {
      index = warm_doc_;
      return &mine;
    }
  }

  const int audible = active_doc_.load(std::memory_order_acquire);
  // A document the device thread has asked for is not one to pick up, however free it looks: it is
  // between owners, which is exactly what the claim protocol makes a window rather than a race.
  const int spoken_for = take_request_.load(std::memory_order_acquire);
  for (int i = 0; i < kMaxDocuments; ++i)
  {
    if (i == audible || i == spoken_for)
      continue;
    DocRuntime& doc = docs_[i];
    if (doc.content.load(std::memory_order_acquire) == 0)
      continue; // nothing compiled into it: there is nothing to keep warm
    if (claim_document(doc.owner, DocOwner::Warm))
    {
      index = i;
      return &doc;
    }
  }
  return nullptr;
}

void Daemon::release_warm_document(DocRuntime& doc, bool retire) noexcept
{
  if (retire)
    retire_warm_content_of(doc);
  release_document(doc.owner);
}

void Daemon::retire_warm_content_of(DocRuntime& doc) noexcept
{
  for (int c = 0; c < kMaxChains; ++c)
  {
    PlanSlot*& slot = doc.chains[c].current;
    if (slot == nullptr)
      continue;
    if (doc.chains[c].next != nullptr)
    {
      warm_reclaimer_.retire(doc.chains[c].next, &delete_plan_slot);
      doc.chains[c].next = nullptr;
    }
    if (doc.chains[c].pending != nullptr)
    {
      warm_reclaimer_.retire(doc.chains[c].pending, &delete_plan_slot);
      doc.chains[c].pending = nullptr;
    }
    warm_reclaimer_.retire(slot, &delete_plan_slot);
    slot = nullptr;
  }
  doc.chain_count.store(0, std::memory_order_relaxed);
  doc.content.store(0, std::memory_order_release);
  doc.publish_wanted.store(false, std::memory_order_relaxed);
}

void Daemon::retire_warm_content(const WarmContent& content) noexcept
{
  for (uint32_t c = 0; c < content.chain_count && c < static_cast<uint32_t>(kMaxChains); ++c)
  {
    if (content.slots[c] != nullptr)
      warm_reclaimer_.retire(content.slots[c], &delete_plan_slot);
  }
}

void Daemon::run_chains_entry(void* context, unsigned participant, unsigned participants, int frames) noexcept
{
  static_cast<Daemon*>(context)->run_chains(participant, participants, frames);
}

// ---------------------------------------------------------------------------
// Control loop and protocol
// ---------------------------------------------------------------------------

// The health summary, as engine.status reports it and engine.state compares it.
// The health summary: one field for a light to bind to, and the reasons behind it as stable codes a
// client maps to its own words rather than parsing (docs/ui-integration-plan.md §1.6). Issues are
// *current state*: one that stops being true disappears, which is why the cumulative counters are
// not what this reads.
nlohmann::json Daemon::issues_json()
{
  nlohmann::json issues = nlohmann::json::array();
  const auto add = [&issues](const char* code, const char* severity, std::string message, uint64_t count,
                             const std::string& chain = std::string(), const std::string& node = std::string()) {
    nlohmann::json issue;
    issue["code"] = code;
    issue["severity"] = severity;
    issue["message"] = std::move(message);
    issue["count"] = count;
    if (!chain.empty())
      issue["chain"] = chain;
    if (!node.empty())
      issue["node"] = node;
    issues.push_back(std::move(issue));
  };

  if (device_state() == DeviceState::Lost)
  {
    add("device_lost", "error",
        "the audio device is not open; the render thread is retrying every " +
          std::to_string(config_.device_retry_ms) + " ms",
        device_lost_.load());
  }
  for (std::size_t i = 0; i < current_document_.chains.size() && i < static_cast<std::size_t>(kMaxChains); ++i)
  {
    if (active_document().chains[i].failed_nodes.load() == 0)
      continue;
    std::string node;
    if (published_slots_[i] != nullptr && published_slots_[i]->plan != nullptr)
    {
      const std::vector<std::string>& ids = published_slots_[i]->plan->node_ids();
      for (std::size_t n = 0; n < ids.size() && n < active_document().chains[i].failed_nodes.load(); ++n)
      {
        // The first failed node is the useful one to name; the counters carry the rest.
        if (published_slots_[i]->plan->node_failed(n))
        {
          node = ids[n];
          break;
        }
      }
    }
    add("node_failed", "error",
        "a node returned a non-finite sample and has been taken out of the signal path",
        active_document().chains[i].guard_trips.load(), current_document_.chains[i].id, node);
  }
  // The warm set's own state: a rig nobody is hearing yet is not trouble, but a rig that is not
  // current is exactly the thing the player would notice on the next press.
  if (warm_enabled())
  {
    const uint64_t device_seq = input_sequence_published_.load(std::memory_order_relaxed);
    for (int i = 0; i < kMaxDocuments; ++i)
    {
      const DocRuntime& doc = docs_[i];
      if (doc.content.load(std::memory_order_acquire) == 0)
        continue;
      if (i == active_doc_.load(std::memory_order_acquire))
        continue;
      if (doc.warm_blocks.load(std::memory_order_relaxed) == 0)
      {
        add("warm_not_ready", "info", "a warmed rig has not rendered a block yet", 1);
        continue;
      }
      const uint64_t rendered = doc.input_seq.load(std::memory_order_relaxed);
      const uint64_t behind = device_seq > rendered ? device_seq - rendered : 0;
      if (behind > config_.warm_max_behind_blocks)
      {
        add("warm_behind", "warn",
            "the warm rig is " + std::to_string(behind) + " blocks behind the audible one, so a "
            "switch to it would not be current",
            behind);
      }
    }
  }
  if (recent_xruns_.load() > 0)
    add("xruns", "warn", "the device has missed deadlines recently", recent_xruns_.load());
  if (recent_render_errors_.load() > 0)
    add("render_errors", "warn", "the render thread has reported errors recently", recent_render_errors_.load());
  if (!rt_realtime_.load() && config_.rt_priority > 0)
  {
    add("not_realtime", "warn",
        "the render thread is not running under the real-time policy that was asked for", 1);
  }
  if (config_.lock_memory && !memory_locked_.load() && device_state() != DeviceState::Closed)
    add("memory_not_locked", "warn", "mlockall was refused, so the run is not pinned in memory", 1);
  if (active_document().transition_active.load())
    add("transition", "info", "a structural change is being crossfaded", 1);

  // A block whose model or IR is not in the library plays as if bypassed. A warning, one per block,
  // naming the block's element so a client can mark it: the rig plays, just not as written.
  for (const assets::MissingAsset& miss : missing_assets_)
  {
    add("asset_missing", "warn", "node '" + miss.node + "' plays as if bypassed: " + miss.message, 1, miss.chain,
        miss.node);
    nlohmann::json& issue = issues.back();
    issue["element"] = miss.element;
    issue["param"] = miss.param;
    issue["kind"] = assets::kind_name(miss.kind);
    issue["reference"] = miss.reference;
  }

  // The cost table (docs/daemon.md, "Cost and admission"). A trimmed model is the table doing what
  // it was configured to do -- a two-amp rig on a small core is not a fault -- so it is
  // informational, but it names the block, because it sounds different from the model the rig names
  // (D6). A document admitted over the headroom, and a unit charged `unknown`, are warnings: either
  // may miss deadlines, and the second is what D8 says an unmeasured unit costs.
  for (const CostedNode& node : cost_.nodes)
  {
    if (!node.slimmed && node.measured)
      continue;
    bool named = false;
    if (node.slimmed)
    {
      add("model_slimmed", "info",
          "node '" + node.node + "' plays its Lite model to fit the cost table: " + format_cost(node.cost) +
            " of a core instead of " + format_cost(node.cost_full) + " (" + node.row + ")",
          1, node.chain, node.node);
      named = true;
    }
    else if (cost_.has_table)
    {
      // One warning per node with no row -- but only when the *device* has a table. A device with
      // no table at all is one condition, not one per node, and `cost_table_missing` below already
      // says it: a pedal whose light is amber for every rig it plays is a pedal whose light says
      // nothing. With no table, `status.cost.nodes[].measured` is still false for every node, so
      // the per-node truth is not lost, it is just not repeated.
      add("cost_unknown", "warn",
          "node '" + node.node + "' is charged the unknown cost " + format_cost(node.cost) +
            " of a core: this device has no measured row for it (" + node.row +
            "), so admission is guessing in the expensive direction (D8)",
          1, node.chain, node.node);
      named = true;
    }
    // Only this node's issue is annotated: a node that added none (an unmeasured unit on a device
    // with no table) would otherwise annotate whatever issue happened to be last.
    if (named)
    {
      issues.back()["element"] = node.element;
      issues.back()["reference"] = node.reference;
      issues.back()["row"] = node.row;
    }
  }
  if (cost_.over)
  {
    add("cost_over", "warn",
        "the document's units cost " + format_cost(cost_.cost) + " of a core together, over the " +
          format_cost(cost_.headroom) + " a rig may have, so the render may miss deadlines: " +
          describe_costs(cost_, current_document_.chains.size() > 1),
        1);
  }
  if (!cost_.has_table)
  {
    // Informational, not a warning: D8 makes an unmeasured device safe (every unit is charged its
    // unknown, expensive value and a rig that does not fit is refused), so a pedal with no table
    // plays and does not miss deadlines -- it just cannot play what it has not measured.
    add("cost_table_missing", "info",
        "there is no readable cost table at '" + cost_.table +
          "', so every unit is charged its unknown cost: measure this device (scripts/measure-core) and "
          "install devices/<host>/cost.json",
        0);
  }

  // A library root that is configured and not there is worth saying out loud: the palette is empty,
  // and "no amps installed" and "the amps directory moved" look identical from a client otherwise.
  // Informational, not a warning: a device with no IRs is a device with no IRs.
  for (const assets::Kind kind : {assets::Kind::Model, assets::Kind::Ir})
  {
    const assets::Root& root = assets_.root(kind);
    if (root.readable || root.path.empty())
      continue;
    add(kind == assets::Kind::Model ? "models_root_missing" : "irs_root_missing", "info",
        "the " + std::string(assets::kind_name(kind)) +
          " library is empty because its directory is not there: " + root.error + " (" + root.path + ")",
        0);
  }
  return issues;
}

std::string Daemon::handle_request(const std::string& request)
{
  Session session;
  return handle_request(request, session);
}

std::string Daemon::handle_request(const std::string& request, Session& session)
{
  // The control thread's housekeeping, done before it answers anything: a Full the catch-up thread has
  // finished compiling is installed here (its install is a publish, which needs this thread), and the
  // two-step publish's report is folded in from the catch-up thread's counters. It is what makes a
  // `lite_first` publish finish even when nobody is polling -- and what makes `engine.status` describe
  // the Lite while the Full is still being compiled (D6).
  service_async_full();
  service_catch_up_report();
  clear_lite_first_when_adopted();

  // The recording, as `engine.record` and `engine.status` both describe it.
  auto recording_json = [this]() {
    nlohmann::json out;
    out["active"] = recorder_live_.load() != nullptr;
    out["enabled"] = !config_.record_dir.empty();
    if (recorder_ == nullptr)
      return out;
    const RecorderFormat& format = recorder_->format();
    out["name"] = recording_name_;
    out["path"] = recorder_->directory();
    out["periods"] = recorder_->periods();
    out["seconds"] = static_cast<double>(recorder_->periods()) * format.period_size / format.sample_rate;
    out["overflows"] = recorder_->overflows();
    out["dropped"] = recorder_->dropped();
    out["inserted"] = recorder_->inserted();
    out["xruns"] = recorder_->xruns();
    out["tap_nodes"] = recorder_->options().tap_nodes;
    out["trace"] = recorder_->options().trace;
    out["switch_window_ram"] = recorder_->options().switch_window_ram;
    out["streaming"] = recorder_->streaming();
    out["trace_events"] = recorder_->trace_events();
    out["trace_overflows"] = recorder_->trace_overflows();
    out["stream_bytes"] = recorder_->stream_bytes();
    out["switches_captured"] = recorder_->switches_captured();
    const std::string failure = recorder_->write_error();
    if (!failure.empty())
      out["error"] = failure;
    return out;
  };

  // The blocks standing in as a bypass for an asset the library lacks, in every reply that says which
  // generation is running: the client that sent the rig learns it at once, not at the next poll.
  auto missing_json = [this]() {
    nlohmann::json list = nlohmann::json::array();
    for (const assets::MissingAsset& miss : missing_assets_)
      list.push_back({{"chain", miss.chain}, {"node", miss.node}, {"element", miss.element}, {"param", miss.param},
                      {"kind", assets::kind_name(miss.kind)}, {"reference", miss.reference},
                      {"message", miss.message}});
    return list;
  };

  // The models the cost table trimmed, beside the missing assets and for the same reason: the client
  // that sent the rig learns at once that a block plays a smaller model than it names (D6).
  auto slimmed_json = [this]() { return slimmed_models_json(cost_); };

  // One shape for the per-chain array wherever it appears, so a client can read the same entry from
  // `engine.status` and from `rig.get` and not learn two vocabularies for one thing.
  auto chains_json = [this]() {
    nlohmann::json list = nlohmann::json::array();
    for (std::size_t i = 0; i < current_document_.chains.size() && i < static_cast<std::size_t>(kMaxChains); ++i)
    {
      const graph::Chain& chain = current_document_.chains[i];
      const ChainRuntime& runtime = active_document().chains[i];
      nlohmann::json entry;
      entry["id"] = chain.id;
      entry["name"] = chain.name;
      entry["input_channel"] = chain.input_channel;
      entry["output_channel"] = chain.output_channel;
      entry["generation"] = published_slots_[i] == nullptr ? 0 : published_slots_[i]->generation;
      entry["audible_generation"] = runtime.audible_generation.load();
      entry["adopted_generation"] = runtime.adopted_generation.load();
      entry["target_generation"] = runtime.target_generation.load();
      entry["transition_active"] = runtime.transition_active.load();
      entry["muted"] = runtime.mute.load();
      entry["failed_nodes"] = runtime.failed_nodes.load();
      entry["guard_trips"] = runtime.guard_trips.load();
      // The blocks of this chain standing in as a bypass for a model or IR the library lacks.
      nlohmann::json missing = nlohmann::json::array();
      for (const assets::MissingAsset& miss : missing_assets_)
      {
        if (miss.chain != chain.id)
          continue;
        missing.push_back({{"node", miss.node}, {"element", miss.element}, {"param", miss.param},
                           {"kind", assets::kind_name(miss.kind)}, {"reference", miss.reference}});
      }
      entry["missing_assets"] = std::move(missing);
      // And the models the cost table trimmed.
      nlohmann::json slimmed = nlohmann::json::array();
      for (const CostedNode& node : cost_.nodes)
      {
        if (node.slimmed && node.chain == chain.id)
          slimmed.push_back({{"node", node.node}, {"element", node.element}, {"reference", node.reference},
                             {"row", node.row}, {"cost", node.cost}, {"full_cost", node.cost_full}});
      }
      entry["slimmed_models"] = std::move(slimmed);
      list.push_back(std::move(entry));
    }
    return list;
  };

  // What the newest publish did with each chain it changed: kept what it could and faded locally, kept
  // everything, only ramped, or crossfaded the whole chain -- and why, when it had to be the last.
  auto transitions_json = [this]() {
    nlohmann::json list = nlohmann::json::array();
    for (const ChainTransition& transition : last_transitions_)
    {
      nlohmann::json entry{{"chain", transition.chain}, {"kind", transition.kind}};
      if (transition.kind == "local" || transition.kind == "instant")
      {
        entry["fades"] = transition.fades;
        entry["kept"] = transition.kept;
        entry["created"] = transition.created;
        entry["retiring"] = transition.retiring;
      }
      if (transition.ramps > 0)
        entry["ramps"] = transition.ramps;
      if (transition.bypasses > 0)
        entry["bypasses"] = transition.bypasses;
      if (!transition.reason.empty())
        entry["reason"] = transition.reason;
      list.push_back(std::move(entry));
    }
    return list;
  };

  nlohmann::json doc;
  try
  {
    doc = nlohmann::json::parse(request);
  }
  catch (const std::exception& e)
  {
    return error_response("", "bad_json", std::string("not valid JSON: ") + e.what());
  }
  if (!doc.is_object())
    return error_response("", "bad_request", "the request must be a JSON object");

  std::string id;
  if (doc.contains("id"))
  {
    if (!doc["id"].is_string())
      return error_response("", "bad_request", "'id' must be a string");
    id = doc["id"].get<std::string>();
  }
  if (!doc.contains("method") || !doc["method"].is_string())
    return error_response(id, "bad_request", "the request needs a string 'method'");
  const std::string method = doc["method"].get<std::string>();

  // --- authorisation, before anything else ---------------------------------
  //
  // A remote connection that has not authenticated may say `engine.hello` and nothing else. Checking
  // it here rather than in each method is the difference between a rule and a habit: a method added
  // later is covered by construction, and the transport closes the connection after
  // \ref kMaxAuthFailures of these regardless of which method was tried.
  if (session.peer == PeerKind::Remote && !session.authorized && method != "engine.hello")
  {
    ++session.auth_failures;
    return error_response(id, "unauthorized",
                          "'" + method + "' needs an authenticated session: send `engine.hello` with the "
                                          "transport token first");
  }

  // --- who is asking, and against what (docs/daemon.md, "Events") ---------
  //
  // `tag` is the client's own reason, returned in every event this request causes and never read.
  // `if_seq` makes a change conditional on the document being the one the client last saw, so two
  // views editing one pedal cannot silently overwrite each other.
  std::string tag;
  if (doc.contains("tag"))
  {
    if (!doc["tag"].is_string() || doc["tag"].get<std::string>().size() > 128)
      return error_response(id, "bad_request", "'tag' must be a string of at most 128 bytes");
    tag = doc["tag"].get<std::string>();
  }
  const nlohmann::json origin = origin_of(session, tag);
  const bool changes_document =
    method == "rig.load" || method == "rig.apply" || method == "rig.switch" || method == "rig.patch";
  if (changes_document && doc.contains("if_seq"))
  {
    if (!doc["if_seq"].is_number_unsigned() && !doc["if_seq"].is_number_integer())
      return error_response(id, "bad_request", "'if_seq' must be a sequence number");
    const uint64_t expected = doc["if_seq"].get<uint64_t>();
    if (expected != doc_seq_)
      return error_response(id, "conflict",
                            "the document has moved on: it is at seq " + std::to_string(doc_seq_) +
                              ", and this request was made against " + std::to_string(expected));
  }

  // --- engine.hello: authenticate, then negotiate the protocol version -----
  if (method == "engine.hello")
  {
    if (session.peer == PeerKind::Remote && !session.authorized)
    {
      // The token is checked first, and the answer says only that it was wrong: a peer that does not
      // hold the token learns nothing about which protocol versions this daemon speaks, whether the
      // token was missing or merely incorrect, or how close it was.
      std::string presented;
      if (doc.contains("token"))
      {
        if (!doc["token"].is_string())
          return error_response(id, "bad_request", "'token' must be a string");
        presented = doc["token"].get<std::string>();
      }
      if (!constant_time_equal(presented, config_.tcp_token))
      {
        ++session.auth_failures;
        return error_response(id, "unauthorized", "the transport token is missing or wrong");
      }
      session.authorized = true;
      session.auth_failures = 0;
    }

    int protocol = kProtocolVersion;
    if (doc.contains("protocol"))
    {
      if (!doc["protocol"].is_number_integer())
        return error_response(id, "bad_request", "'protocol' must be an integer");
      protocol = doc["protocol"].get<int>();
    }
    if (protocol < kOldestProtocolVersion || protocol > kProtocolVersion)
    {
      return error_response(id, "unsupported_protocol",
                            "namchaind speaks protocol " + std::to_string(kOldestProtocolVersion) + " to " +
                              std::to_string(kProtocolVersion) + ", the client asked for " +
                              std::to_string(protocol));
    }
    nlohmann::json body;
    body["protocol"] = kProtocolVersion;
    body["role"] = "namchaind";
    body["version"] = NAMCHAIN_VERSION_STRING;
    body["features"] = protocol_features(config_.levels);
    // Which transport answered, and whether this session is authenticated. On the local transport the
    // second is always true (filesystem permissions decided it); on TCP it becomes true here and
    // nowhere else, which is what makes a client able to tell "wrong token" from "wrong method".
    body["transport"] = session.peer == PeerKind::Remote ? "tcp" : "unix";
    body["authenticated"] = session.authorized;

    // What the client calls itself, for the origin of the events it causes. Bounded and optional:
    // a name is for a person reading a log, and nothing is decided by it.
    if (doc.contains("client"))
    {
      const nlohmann::json& client = doc["client"];
      const auto text = [&client](const char* key, std::string& out) {
        if (!client.contains(key))
          return true;
        if (!client[key].is_string() || client[key].get<std::string>().size() > 64)
          return false;
        out = client[key].get<std::string>();
        return true;
      };
      if (!client.is_object() || !text("name", session.client_name) || !text("version", session.client_version) ||
          !text("instance", session.client_instance))
        return error_response(id, "bad_request", "'client' is an object of strings of at most 64 bytes: "
                                                 "name, version, instance");
    }
    body["connection"] = session.id;
    return ok_response(id, body);
  }

  // --- engine.subscribe / engine.unsubscribe --------------------------------
  if (method == "engine.subscribe" || method == "engine.unsubscribe")
  {
    Connection* self = nullptr;
    for (Connection& connection : clients_)
    {
      if (connection.session.id == session.id && session.id != 0)
        self = &connection;
    }
    if (self == nullptr)
      return error_response(id, "bad_request", "only a connection can subscribe");

    Session::Subscription subscription;
    if (method == "engine.subscribe")
    {
      std::vector<std::string> kinds = {"rig", "params", "state", "assets"};
      if (doc.contains("events"))
      {
        if (!doc["events"].is_array())
          return error_response(id, "bad_request", "'events' is an array of rig, params, state, assets");
        kinds.clear();
        for (const nlohmann::json& kind : doc["events"])
        {
          const std::string name = kind.is_string() ? kind.get<std::string>() : std::string();
          if (name != "rig" && name != "params" && name != "state" && name != "assets")
            return error_response(id, "bad_request", "unknown event kind " + kind.dump() +
                                                       "; the kinds are rig, params, state, assets");
          kinds.push_back(name);
        }
      }
      for (const std::string& kind : kinds)
      {
        subscription.rig = subscription.rig || kind == "rig";
        subscription.params = subscription.params || kind == "params";
        subscription.state = subscription.state || kind == "state";
        subscription.assets = subscription.assets || kind == "assets";
      }
      for (const char* flag : {"echo", "documents"})
      {
        if (doc.contains(flag) && !doc[flag].is_boolean())
          return error_response(id, "bad_request", std::string("'") + flag + "' must be a boolean");
      }
      subscription.echo = doc.value("echo", true);
      subscription.documents = doc.value("documents", true);
      if (doc.contains("min_interval_ms"))
      {
        if (!doc["min_interval_ms"].is_number_integer() || doc["min_interval_ms"].get<int>() < 0 ||
            doc["min_interval_ms"].get<int>() > 1000)
          return error_response(id, "bad_request", "'min_interval_ms' is a whole number from 0 to 1000");
        subscription.min_interval_ms = doc["min_interval_ms"].get<unsigned>();
      }
    }
    session.subscription = subscription;
    self->session.subscription = subscription;
    if (!subscription.params)
    {
      self->params.clear();
      self->param_keys.clear();
    }
    if (!subscription.any())
    {
      self->events.clear();
      self->event_bytes = 0;
      self->overflowed = false;
    }
    nlohmann::json kinds = nlohmann::json::array();
    for (const auto& [name, on] : {std::pair<const char*, bool>{"rig", subscription.rig},
                                   {"params", subscription.params},
                                   {"state", subscription.state},
                                   {"assets", subscription.assets}})
    {
      if (on)
        kinds.push_back(name);
    }
    // A new state subscriber starts from the state as it is, sent after this reply. If that is news to
    // the others too, they all hear it now, so the comparison in the loop does not send it twice.
    if (subscription.state)
    {
      nlohmann::json snapshot = state_snapshot();
      nlohmann::json frame = snapshot;
      frame["event"] = "engine.state";
      if (snapshot != last_state_)
      {
        last_state_ = std::move(snapshot);
        emit_event("state", frame, 0);
      }
      else
      {
        enqueue_event(*self, frame.dump());
      }
    }
    nlohmann::json body;
    body["subscribed"] = std::move(kinds);
    body["min_interval_ms"] = subscription.min_interval_ms;
    body["echo"] = subscription.echo;
    body["documents"] = subscription.documents;
    body["seq"] = doc_seq_;
    return ok_response(id, body);
  }

  // --- engine.status ------------------------------------------------------
  if (method == "engine.schema")
  {
    // The catalogue. A palette, an inspector and a validator all come from this one answer, so a
    // node type cannot be invisible to a client or described differently by two of them.
    nlohmann::json nodes = nlohmann::json::array();
    for (const render::NodeType* type : render::all_node_types())
      nodes.push_back(node_type_schema(*type, assets_));
    // Macros in the same array, told apart by `kind`: a palette wants one list in one order, and a
    // client that does not know what a macro is can still show it.
    for (const graph::MacroType* macro : graph::all_macro_types())
      nodes.push_back(macro_type_schema(*macro, assets_));
    nlohmann::json body;
    body["protocol"] = kProtocolVersion;
    body["nodes"] = std::move(nodes);
    body["max_chains"] = kMaxChains;
    body["stereo"] = false; // declared and refused: see NodeType::channels
    return ok_response(id, body);
  }
  // --- engine.assets: what is in the device's library ----------------------
  if (method == "engine.assets")
  {
    // Answered from the scan rather than from the filesystem, so a client can diff two answers and
    // know that a difference is a difference on disk. `refresh` before the answer is the one way to
    // ask for the disk again, and it is cheap when nothing changed: an unchanged file costs a stat,
    // not a read (docs/assets.md).
    if (doc.contains("refresh"))
    {
      if (!doc["refresh"].is_boolean())
        return error_response(id, "bad_request", "'refresh' must be a boolean");
      if (doc["refresh"].get<bool>())
      {
        assets_.refresh();
        republish_after_rescan();
        note_assets(origin, session.id);
      }
    }

    nlohmann::json models = nlohmann::json::array();
    for (const assets::Asset* asset : assets_.of_kind(assets::Kind::Model))
      models.push_back(asset_json(*asset));
    nlohmann::json irs = nlohmann::json::array();
    for (const assets::Asset* asset : assets_.of_kind(assets::Kind::Ir))
      irs.push_back(asset_json(*asset));

    nlohmann::json body;
    body["models_root"] = assets_.models_root();
    body["irs_root"] = assets_.irs_root();
    body["roots"] = {{"models", root_json(assets_.root(assets::Kind::Model))},
                     {"irs", root_json(assets_.root(assets::Kind::Ir))}};
    body["scan"] = assets_.scans();
    body["files_parsed"] = assets_.last_scan().parsed;
    body["models"] = std::move(models);
    body["irs"] = std::move(irs);
    return ok_response(id, body);
  }
  if (method == "engine.status")
  {
    nlohmann::json status;
    status["role"] = "namchaind";
    status["version"] = NAMCHAIN_VERSION_STRING;
    status["protocol"] = kProtocolVersion;
    status["state"] = device_state_name(device_state());
    status["backend"] = backend_kind_name(config_.backend);
    status["device"] = config_.device;
    status["sample_rate"] = active_rate_.load() == 0 ? config_.sample_rate : active_rate_.load();
    status["period_size"] = active_period_.load() == 0 ? config_.period_size : active_period_.load();
    status["capture_channels"] = active_capture_channels_.load();
    status["playback_channels"] = active_playback_channels_.load();
    // The sample format the device was actually opened with, as ALSA's own name for it ("S32_LE").
    // It has always been known -- it is what the decode and encode loops switch on -- and it was
    // never reported, which left a diagnostic reading /proc to find it out.
    status["format"] = pcm_format_name(static_cast<PcmFormat>(active_format_.load()));
    status["rig"] = current_rig_;
    status["rig_source"] = current_source_;
    status["rig_name"] = current_name_;
    status["generation"] = generation_;
    status["adopted_generation"] = active_document().adopted_generation.load();
    status["blocks"] = blocks_.load();
    status["xruns"] = xruns_.load();
    // The artefact of starting the stream, separately: a startup overrun is reported, not hidden, and
    // not counted as a real-time fault. Rewritten by every open, so it describes the stream that is
    // running rather than every stream this daemon has had.
    status["startup_xruns"] = startup_xruns_.load();
    // Whatever the backend can say about itself, in its own words. Empty for most, and additive, so
    // a client that has never heard of a key keeps working — the same rule every response follows.
    // The lock is what makes the pointer's lifetime defined: the render thread may be closing the
    // backend while this status is being built (a device that has failed does exactly that).
    {
      std::lock_guard<std::mutex> lock(device_mutex_);
      if (device_ != nullptr)
      {
        nlohmann::json backend_diagnostics = nlohmann::json::object();
        for (const auto& [name, value] : device_->diagnostics())
          backend_diagnostics[name] = value;
        if (!backend_diagnostics.empty())
          status["backend_diagnostics"] = std::move(backend_diagnostics);
      }
    }
    status["device_lost"] = device_lost_.load();
    status["device_restored"] = device_restored_.load();
    status["render_errors"] = render_errors_.load();
    status["mute"] = mute_.load();
    status["memory_locked"] = memory_locked_.load();
    status["realtime"] = rt_realtime_.load();
    status["rt_policy"] = rt_policy_.load();
    status["rt_priority"] = rt_priority_.load();
    // How many cores the render path is actually using, which core each participant was confined to
    // (a bit per CPU, read back from the kernel rather than remembered), and whether the pool fell
    // short of what was configured. A run whose `render_threads` is below `render_threads_configured`
    // is not a multi-core measurement.
    status["render_threads"] = render_threads_active_.load();
    status["render_threads_configured"] = config_.render_threads;
    status["render_cores"] = render_cores_mask_.load();
    status["render_degraded"] = render_pool_degraded_.load();
    status["retired_pending"] = static_cast<std::uint64_t>(reclaimer_.pending());
    status["params_applied"] = params_applied_.load();
    status["params_stale"] = params_stale_.load();
    status["failed_nodes"] = failed_nodes_.load();
    status["guard_trips"] = guard_trips_.load();
    // The audio levels, as their own object. Embedded here AND a method of its own, because the two
    // callers want different shapes: a status poll is a snapshot of everything every second, and a
    // meter wants only these numbers, often, without building the rest of this JSON.
    // Absent rather than all-floor when this daemon does not measure levels: `-200 dBFS` would say
    // "silence" where the truth is "nobody is measuring", and absence is how a client degrades
    // (docs/daemon.md, "Absence is the feature flag").
    if (levels_enabled_)
      status["levels"] = levels_json();
    // Two honest labels: parameter edits are ramped inside the node (no recompile, no step); a
    // structural change is equal-power crossfaded for fade_ms -- where the edit is, when what it did not
    // touch can be kept (`local_transitions`), and across the whole chain when it cannot.
    status["param_edits"] = "ramped";
    status["structural_transitions"] = "crossfade";
    status["transition_active"] = active_document().transition_active.load();
    status["audible_generation"] = active_document().audible_generation.load();
    status["target_generation"] = active_document().target_generation.load();
    status["transitions_started"] = transitions_started_.load();
    // Of those, the ones that kept what the edit did not touch and faded only what it changed
    // (docs/transitions.md, "Local transitions"); and what the newest publish did, chain by chain.
    status["local_transitions"] = local_transitions_.load();
    status["local_base_mismatches"] = local_base_mismatches_.load();
    status["last_transitions"] = transitions_json();
    status["max_concurrent_transitions"] = max_concurrent_transitions_.load();
    status["fade_ms"] = config_.fade_ms;
    // The output queue's own losses. A dropped or an inserted period is a click, and neither is an xrun.
    status["queue"] = {{"output_queue_periods", config_.output_queue_periods},
                       {"output_queue_floor_periods", config_.output_queue_floor_periods},
                       {"output_drops", output_drops_.load()},
                       {"output_target_drops", output_target_drops_.load()},
                       {"floor_insertions", floor_insertions_.load()},
                       {"capture_bursts", capture_bursts_.load()},
                       {"prefill_frames", prefill_frames_.load()}};
    status["record"] = recording_json();
    // Each block's time from its capture read to its playback write, against the period's deadline.
    // `load_histogram` is [percent, blocks] for the buckets that have any; 100 is "at or past it".
    {
      nlohmann::json histogram = nlohmann::json::array();
      uint64_t over_90 = 0;
      for (std::size_t b = 0; b < kLoadBuckets; ++b)
      {
        const uint64_t count = load_histogram_[b].load(std::memory_order_relaxed);
        if (count == 0)
          continue;
        histogram.push_back({b, count});
        if (b >= 90)
          over_90 += count;
      }
      const uint64_t deadline = deadline_ns_.load(std::memory_order_relaxed);
      const uint64_t worst = worst_block_ns_.load(std::memory_order_relaxed);
      status["render"] = {{"deadline_us", static_cast<double>(deadline) / 1000.0},
                          {"worst_us", static_cast<double>(worst) / 1000.0},
                          {"worst_percent", deadline == 0 ? 0.0 : 100.0 * static_cast<double>(worst) / static_cast<double>(deadline)},
                          {"over_90_percent", over_90},
                          {"over_deadline", load_histogram_[kLoadBuckets - 1].load(std::memory_order_relaxed)},
                          {"load_histogram", std::move(histogram)}};
    }

    // One entry per chain, in the document's order. This is where a client learns what its document
    // became: the chain ids it owns, the channels it was bound to, and how far each chain has got
    // through its own transition. The document-level fields above are derived from these, so a client
    // can read either the whole picture or one chain's.
    status["chains"] = chains_json();
    // The warm set, absent when warming is off -- "absence is the feature flag", as `levels` is.
    if (warm_enabled())
      status["warm"] = warm_json();

    // The model budget as configured, and what the running document reads against it: 0 throughout when
    // it is off. `used_bytes` is as published, slimmed models at their slim size; `full_bytes` is what
    // the same document would read with none of them slimmed.
    // What the running rig costs and how it was admitted (D9: the engine owns the verdict). The rows
    // are the device's, so `table` and `table_rows` say which numbers were used and how many of them
    // there are -- a rig charged `unknown` because the device has never been measured says so here.
    nlohmann::json cost_nodes = nlohmann::json::array();
    for (const CostedNode& node : cost_.nodes)
    {
      cost_nodes.push_back({{"chain", node.chain},
                            {"node", node.node},
                            {"element", node.element},
                            {"reference", node.reference},
                            {"row", node.row},
                            {"cost", node.cost},
                            {"full_cost", node.cost_full},
                            {"measured", node.measured},
                            {"slimmed", node.slimmed},
                            {"working_set_bytes", node.working_set_bytes}});
    }
    status["cost"] = {{"cost", cost_.cost},
                      {"full_cost", cost_.full_cost},
                      {"headroom", cost_.headroom},
                      // The coexistence charge (D3, 2026-10-09): what the deadline actually sees is
                      // `effective`, the raw sum times the factor the table charges for the warm
                      // documents held *now* -- the warm set moves without a publish, so this is
                      // recomputed here rather than reported as it was when the rig was published.
                      // `verdict` and `trimmed` are what the publish decided, and stay that way. A
                      // client asking whether it can warm one more rig can charge `cost` with the
                      // factor for `coexistence_warm_documents` one higher and compare to `headroom`.
                      {"effective", cost_.cost * cost_table_.coexistence_factor(warm_documents())},
                      {"coexistence", cost_table_.coexistence_factor(warm_documents())},
                      {"coexistence_warm_documents", warm_documents()},
                      {"over", cost_.over},
                      {"verdict", cost_.verdict},
                      {"trimmed", cost_.trimmed},
                      // P8 (2026-10-09): this rig was trimmed to Lite because it was *asked* for that
                      // -- it is on its way to Full -- rather than because it had to be. D6 requires a
                      // temporary Lite to be visible, and this is the flag a panel shows.
                      {"lite_first", cost_.lite_first},
                      {"table", cost_.table},
                      {"table_ok", cost_.has_table},
                      {"table_detail", cost_table_.detail},
                      {"table_host", cost_table_.host},
                      {"table_measured", cost_table_.measured},
                      {"table_engine_commit", cost_table_.engine_commit},
                      {"table_rows", cost_table_.rows().size()},
                      {"unknown", {{"NAM", cost_table_.unknown_nam},
                                   {"IR", cost_table_.unknown_ir},
                                   {"node", cost_table_.unknown_node}}},
                      {"nodes", std::move(cost_nodes)}};

    // P8's catch-up (2026-10-10): whether the Full behind a Lite-first publish was replayed up to the
    // input being played before it was crossfaded in, and what the document's own memory needs. D6's
    // rule is that a rig playing trimmed must be *visible*; this is the same rule one step further --
    // a rig standing in while its Full is caught up says so, and says how it went.
    status["catch_up"] = catch_up_json();

    // The library at a glance. The listing is `engine.assets`; this is the size of it, so a client
    // that shows a palette can tell "no models installed" from "not asked yet".
    status["assets"] ={{"models_root", assets_.models_root()},
                        {"irs_root", assets_.irs_root()},
                        {"models", assets_.of_kind(assets::Kind::Model).size()},
                        {"irs", assets_.of_kind(assets::Kind::Ir).size()},
                        {"scan", assets_.scans()}};

    // The control transports as they actually are, not as configured: whether the TCP listener came up
    // and on which port (a configured 0 means the kernel chose), and how many connections each
    // transport is holding. A client that cannot connect gets a better answer from this over the Unix
    // socket than from a failed `connect`.
    nlohmann::json control;
    control["unix_socket"] = config_.socket_path;
    control["unix_connections"] = connection_count(PeerKind::Local);
    control["tcp_listening"] = tcp_fd_ >= 0;
    control["tcp_address"] = config_.tcp_address;
    control["tcp_port"] = tcp_port_;
    control["tcp_token_required"] = config_.tcp_listen;
    control["tcp_connections"] = connection_count(PeerKind::Remote);
    control["tcp_max_connections"] = config_.tcp_max_connections;
    control["tcp_max_message_bytes"] = config_.tcp_max_message_bytes;
    status["control"] = std::move(control);

    // `health` is derived from the issues rather than tracked beside them, so the two cannot disagree:
    // error beats warn beats ok, and informational issues do not colour it.
    nlohmann::json issues = issues_json();
    const char* health = "ok";
    for (const auto& issue : issues)
    {
      if (issue["severity"] == "error")
      {
        health = "error";
        break;
      }
      if (issue["severity"] == "warn")
        health = "warn";
    }
    status["health"] = health;
    status["issues"] = std::move(issues);
    status["max_chains"] = kMaxChains;
    status["features"] = protocol_features(config_.levels);
    nlohmann::json body;
    body["status"] = status;
    return ok_response(id, body);
  }

  // --- engine.record -------------------------------------------------------
  if (method == "engine.levels")
  {
    // The meter's method. Read-only and deliberately small: a client that polls this at 20 Hz must
    // not be building the whole of `engine.status` -- chains, issues, model budget, transitions --
    // twenty times a second, on the thread that compiles rigs. Everything here is an atomic read and
    // a string the plan already holds.
    //
    // Refused rather than answered with the floor when the daemon was started without measuring
    // (Config::levels): there are no probes to read, and a reply of -200 dBFS all round would say
    // "silence" where the truth is "nobody is measuring". A named code is what lets a client tell
    // that from a transport failure.
    if (!levels_enabled_)
      return error_response(id, "levels_disabled",
                            "this daemon was started with --no-levels and measures no levels");
    return ok_response(id, {{"levels", levels_json()}});
  }
  if (method == "engine.record")
  {
    std::string action = "status";
    if (doc.contains("action"))
    {
      if (!doc["action"].is_string())
        return error_response(id, "bad_request", "'action' must be a string");
      action = doc["action"].get<std::string>();
    }
    if (action == "status")
      return ok_response(id, {{"record", recording_json()}});
    if (action == "stop")
    {
      if (recorder_live_.load() == nullptr)
        return error_response(id, "not_recording", "nothing is being recorded");
      end_recording();
      return ok_response(id, {{"record", recording_json()}});
    }
    if (action == "mark")
    {
      if (recorder_live_.load() == nullptr || recorder_ == nullptr)
        return error_response(id, "not_recording", "nothing is being recorded");
      if (!doc.contains("label") || !doc["label"].is_string() || doc["label"].get<std::string>().empty())
        return error_response(id, "bad_request", "'label' must be a non-empty string");
      if (!recorder_->options().trace)
        return error_response(id, "trace_disabled", "recording was started without trace=true");
      const std::string label = doc["label"].get<std::string>();
      uint64_t trigger_ns = 0;
      if (doc.contains("trigger_ns") && doc["trigger_ns"].is_number_unsigned())
        trigger_ns = doc["trigger_ns"].get<uint64_t>();
      const uint64_t t_ns = monotonic_raw_ns();
      const uint64_t period = recorder_->periods();
      const bool queued = recorder_->push_trace_control(
        make_trace_event("slate_mark", "control", t_ns, period, label.c_str(), -1, 0, trigger_ns));
      return ok_response(id, {{"label", label}, {"t_ns", t_ns}, {"period", period}, {"queued", queued}});
    }
    if (action != "start")
      return error_response(id, "bad_request", "'action' is start, stop, mark or status, not '" + action + "'");

    RecorderOptions opts;
    if (doc.contains("tap_nodes"))
    {
      if (!doc["tap_nodes"].is_boolean())
        return error_response(id, "bad_request", "'tap_nodes' must be a boolean");
      opts.tap_nodes = doc["tap_nodes"].get<bool>();
    }
    if (doc.contains("trace"))
    {
      if (!doc["trace"].is_boolean())
        return error_response(id, "bad_request", "'trace' must be a boolean");
      opts.trace = doc["trace"].get<bool>();
    }
    if (doc.contains("switch_window_ram"))
    {
      if (!doc["switch_window_ram"].is_boolean())
        return error_response(id, "bad_request", "'switch_window_ram' must be a boolean");
      opts.switch_window_ram = doc["switch_window_ram"].get<bool>();
    }
    if (doc.contains("switch_window_pre_s"))
    {
      if (!doc["switch_window_pre_s"].is_number() || doc["switch_window_pre_s"].get<double>() < 0.0)
        return error_response(id, "bad_request", "'switch_window_pre_s' must be >= 0");
      opts.switch_window_pre_s = doc["switch_window_pre_s"].get<double>();
    }
    if (doc.contains("switch_window_post_s"))
    {
      if (!doc["switch_window_post_s"].is_number() || doc["switch_window_post_s"].get<double>() < 0.0)
        return error_response(id, "bad_request", "'switch_window_post_s' must be >= 0");
      opts.switch_window_post_s = doc["switch_window_post_s"].get<double>();
    }
    if (doc.contains("stream_to"))
    {
      if (!doc["stream_to"].is_string() ||
          !parse_stream_target(doc["stream_to"].get<std::string>(), opts.stream_host, opts.stream_port))
        return error_response(id, "bad_request", "'stream_to' must be 'host:port'");
    }
    if (config_.cpu > 0)
      opts.writer_cpu = 0;

    if (config_.record_dir.empty() && opts.stream_host.empty())
      return error_response(id, "record_disabled", "recording is off: record_dir is empty");
    if (recorder_live_.load() != nullptr)
      return error_response(id, "record_busy", "already recording '" + recording_name_ + "'");
    if (!doc.contains("name") || !doc["name"].is_string() ||
        !valid_recording_name(doc["name"].get<std::string>()))
      return error_response(id, "bad_request",
                            "'name' must be 1-64 of letters, digits, '.', '_' and '-', not starting with '.'");
    const std::string name = doc["name"].get<std::string>();
    double seconds = kDefaultRecordSeconds;
    if (doc.contains("seconds"))
    {
      if (!doc["seconds"].is_number() || !(doc["seconds"].get<double>() > 0.0))
        return error_response(id, "bad_request", "'seconds' must be a number greater than zero");
      seconds = std::min(doc["seconds"].get<double>(), kMaxRecordSeconds);
    }
    if (device_state() != DeviceState::Running)
      return error_response(id, "device_not_running", "the device is not running, so there is nothing to record");

    RecorderFormat format;
    format.sample_rate = active_rate_.load();
    format.period_size = active_period_.load();
    format.capture_channels = active_capture_channels_.load();
    format.playback_channels = active_playback_channels_.load();
    format.format = static_cast<PcmFormat>(active_format_.load());

    std::string record_subdir;
    if (!config_.record_dir.empty())
    {
      std::error_code ignored;
      std::filesystem::create_directories(config_.record_dir, ignored);
      record_subdir = config_.record_dir + "/" + name;
    }

    // Enough to read the files without this conversation: what the channels are and what was
    // running when the recording started.
    nlohmann::json meta;
    meta["name"] = name;
    meta["started"] = utc_now_iso8601();
    meta["device"] = config_.device;
    meta["backend"] = backend_kind_name(config_.backend);
    meta["sample_rate"] = format.sample_rate;
    meta["period_size"] = format.period_size;
    meta["format"] = pcm_format_name(format.format);
    meta["capture_channels"] = format.capture_channels;
    meta["playback_channels"] = format.playback_channels;
    meta["output_queue_periods"] = config_.output_queue_periods;
    meta["output_queue_floor_periods"] = config_.output_queue_floor_periods;
    meta["rig_name"] = current_name_;
    meta["generation"] = generation_;
    meta["chains"] = chains_json();

    nlohmann::json plan_nodes = nlohmann::json::array();
    const DocRuntime& active_doc = active_document();
    for (int c = 0; c < active_doc.chain_count.load(std::memory_order_relaxed) && c < kMaxChains; ++c)
    {
      const PlanSlot* slot = active_doc.chains[c].reported_slot.load(std::memory_order_acquire);
      if (slot == nullptr || slot->plan == nullptr)
        continue;
      const graph::RenderPlan& plan = *slot->plan;
      for (std::size_t ni = 0; ni < plan.nodes().size(); ++ni)
      {
        plan_nodes.push_back({{"chain", c},
                              {"node_index", ni},
                              {"id", ni < plan.node_ids().size() ? plan.node_ids()[ni] : std::string()},
                              {"element", plan.element_of(ni)},
                              {"role", plan.role_of(ni)}});
      }
    }
    meta["plan_nodes"] = std::move(plan_nodes);
    meta["options"] = {{"tap_nodes", opts.tap_nodes},
                       {"trace", opts.trace},
                       {"switch_window_ram", opts.switch_window_ram},
                       {"streaming", !opts.stream_host.empty()}};
    meta["files"] = {{"capture.wav", "every capture channel, as the device delivered it"},
                     {"playback.wav", "every playback period the render loop offered, dropped or not"},
                     {"events.tsv", "per period: dropped, inserted (after it), xrun, burst; gap = ring overflow"}};

    std::string error;
    recorder_.reset();
    recorder_ = Recorder::start(record_subdir, format, seconds, meta.dump(2), opts, error);
    if (recorder_ == nullptr)
      return error_response(id, "record_failed", error);
    recording_name_ = name;
    recorder_taps_enabled_.store(opts.tap_nodes, std::memory_order_release);
    recorder_trace_enabled_.store(opts.trace, std::memory_order_release);
    recorder_live_.store(recorder_.get(), std::memory_order_release);
    if (config_.verbose)
      std::fprintf(stderr, "[namchaind] recording '%s' for up to %.0f s in %s\n", name.c_str(), seconds,
                   recorder_->directory().empty() ? "(stream)" : recorder_->directory().c_str());
    return ok_response(id, {{"record", recording_json()}});
  }

  // --- engine.mute / engine.panic ----------------------------------------
  if (method == "engine.mute")
  {
    bool muted = true;
    if (doc.contains("mute"))
    {
      if (!doc["mute"].is_boolean())
        return error_response(id, "bad_request", "'mute' must be a boolean");
      muted = doc["mute"].get<bool>();
    }
    nlohmann::json body;
    if (doc.contains("chain"))
    {
      // Per-chain mute: the chain keeps running and keeps its state warm, and only its contribution
      // to the output bus is dropped (G14). Resolved here, so a chain that does not exist is an error
      // rather than a silently ignored mute.
      if (!doc["chain"].is_string())
        return error_response(id, "bad_request", "'chain' must be a string");
      const int index = find_chain(doc["chain"].get<std::string>());
      if (index < 0)
        return error_response(id, "unknown_chain", "no chain '" + doc["chain"].get<std::string>() + "'");
      active_document().chains[static_cast<std::size_t>(index)].mute.store(muted);
      body["mute"] = muted;
      body["chain"] = doc["chain"];
      emit_event("state", {{"event", "engine.mute"}, {"mute", muted}, {"chain", doc["chain"]}, {"origin", origin}},
                 session.id);
      return ok_response(id, body);
    }
    mute_.store(muted);
    body["mute"] = muted;
    emit_event("state", {{"event", "engine.mute"}, {"mute", muted}, {"origin", origin}}, session.id);
    return ok_response(id, body);
  }
  if (method == "engine.panic")
  {
    // The other route to silence, and the only one that is unconditional. There is no transition
    // machinery to abort yet (M2), so panic is mute plus a marker in the response.
    mute_.store(true);
    nlohmann::json body;
    body["mute"] = true;
    body["panic"] = true;
    emit_event("state", {{"event", "engine.mute"}, {"mute", true}, {"panic", true}, {"origin", origin}},
               session.id);
    return ok_response(id, body);
  }

  // --- rig.load / rig.cost / rig.get --------------------------------------
  if (method == "rig.cost")
  {
    // What a rig would cost *before* anyone plays it: the same table, the same verdict and the same
    // trimming the publish would apply, on a copy that is thrown away. It exists because the rigs the
    // player can reach are the service's bank, not the engine's (D9): `pedald` owns the bank, so it
    // asks this for each rig and skips the ones that cannot play -- and because a service that summed
    // costs itself would be the second cost model D9 rules out.
    //
    // Either a `rig` name (as rig.load takes) or a whole `document`, and no side effects: nothing is
    // published, nothing is compiled and no model is loaded.
    graph::Document document;
    std::string base_dir;
    std::string path;
    if (doc.contains("rig"))
    {
      if (!doc["rig"].is_string())
        return error_response(id, "bad_request", "'rig' must be a string");
      std::string error;
      if (!resolve_rig_name(config_, doc["rig"].get<std::string>(), path, error))
        return error_response(id, "rig_not_found", error);
      if (!graph::load_document_json(path, document, error))
        return error_response(id, "compile_failed", error);
      base_dir = std::filesystem::path(path).parent_path().string();
    }
    else if (doc.contains("document"))
    {
      if (!doc["document"].is_object())
        return error_response(id, "bad_request", "'document' must be an object");
      std::string error;
      if (!graph::parse_document_json(doc["document"].dump(), document, error))
        return error_response(id, "bad_request", error);
    }
    else
    {
      return error_response(id, "bad_request", "rig.cost needs a 'rig' name or a 'document'");
    }

    const graph::Validation validation = graph::validate(document);
    if (!validation.ok)
      return error_response(id, "bad_request", validation.message);

    graph::Document resolved = document;
    graph::resolve_relative_paths(resolved, base_dir);
    std::vector<assets::MissingAsset> missing;
    std::string error;
    if (!assets::resolve_document(resolved, assets_, base_dir, error, &missing))
      return error_response(id, "asset_missing", error);

    const CostOutcome cost = apply_cost_table(resolved, cost_table_, units_,
                                             static_cast<double>(config_.sample_rate),
                                             static_cast<int>(config_.period_size), warm_documents());
    nlohmann::json cost_nodes = nlohmann::json::array();
    for (const CostedNode& node : cost.nodes)
    {
      cost_nodes.push_back({{"chain", node.chain},
                            {"node", node.node},
                            {"element", node.element},
                            {"reference", node.reference},
                            {"row", node.row},
                            {"cost", node.cost},
                            {"full_cost", node.cost_full},
                            {"measured", node.measured},
                            {"slimmed", node.slimmed}});
    }
    nlohmann::json body;
    if (!path.empty())
      body["rig"] = path;
    body["cost"] = {{"cost", cost.cost},
                    {"full_cost", cost.full_cost},
                    {"headroom", cost.headroom},
                    // `rig.cost` answers for the device as it is: with a warm document held, the
                    // charge is in `effective` (D3, 2026-10-09). A client costing its bank to decide
                    // what to warm reads both.
                    {"effective", cost.effective},
                    {"coexistence", cost.coexistence},
                    {"coexistence_warm_documents", cost.warm_documents},
                    {"over", cost.over},
                    {"verdict", cost.verdict},
                    {"trimmed", cost.trimmed},
                    {"lite_first", cost.lite_first},
                    {"table", cost.table},
                    {"table_ok", cost.has_table},
                    {"nodes", std::move(cost_nodes)}};
    body["slimmed_models"] = [&cost]() {
      nlohmann::json list = nlohmann::json::array();
      for (const CostedNode& node : cost.nodes)
      {
        if (node.slimmed)
          list.push_back({{"chain", node.chain}, {"node", node.node}, {"element", node.element},
                          {"reference", node.reference}, {"row", node.row}, {"cost", node.cost},
                          {"full_cost", node.cost_full}});
      }
      return list;
    }();
    nlohmann::json missing_json_list = nlohmann::json::array();
    for (const assets::MissingAsset& miss : missing)
      missing_json_list.push_back({{"chain", miss.chain}, {"node", miss.node}, {"element", miss.element},
                                   {"param", miss.param}, {"kind", assets::kind_name(miss.kind)},
                                   {"reference", miss.reference}, {"message", miss.message}});
    body["missing_assets"] = std::move(missing_json_list);
    return ok_response(id, body);
  }
  if (method == "rig.load")
  {
    if (!doc.contains("rig") || !doc["rig"].is_string())
      return error_response(id, "bad_request", "rig.load needs a string 'rig'");
    const std::string name = doc["rig"].get<std::string>();
    std::string path;
    std::string error;
    if (!resolve_rig_name(config_, name, path, error))
      return error_response(id, "rig_not_found", error);
    // P8's two-step publish: with `lite_first` the rig starts playing as soon as its Lite compiles,
    // and the Full is compiled and crossfaded in behind it (publish_lite_first). `steps` is what that
    // did, and is merged into the reply so the client sees the temporary Lite as well as the end state.
    bool lite_first = false;
    if (doc.contains("lite_first"))
    {
      if (!doc["lite_first"].is_boolean())
        return error_response(id, "bad_request", "'lite_first' must be a boolean");
      lite_first = doc["lite_first"].get<bool>();
    }
    nlohmann::json steps = nlohmann::json::object();
    std::string code = "compile_failed";
    const std::string before = document_identity();
    if (!load_rig(path, error, &code, /*admit_over_budget=*/false, lite_first, &steps))
      return error_response(id, code, error);
    note_replaced("load", before, origin, session.id);
    nlohmann::json body;
    body["rig"] = path;
    body["generation"] = generation_;
    body["seq"] = doc_seq_;
    body["missing_assets"] = missing_json();
    body["slimmed_models"] = slimmed_json();
    body["transitions"] = transitions_json();
    if (lite_first)
      body.update(steps);
    return ok_response(id, body);
  }
  if (method == "rig.apply")
  {
    // A whole document, in memory. This is the path a UI takes: it owns the document, and a
    // structural edit is one publish rather than a sequence of graph ops it would have to get right
    // (docs/ui-integration-plan.md §1.1). The document is parsed by the same parser a rig file goes
    // through, so a document means the same thing however it arrived.
    if (!doc.contains("document") || !doc["document"].is_object())
      return error_response(id, "bad_request", "rig.apply needs an object 'document'");
    graph::Document document;
    std::string error;
    if (!graph::parse_document_json(doc["document"].dump(), document, error))
      return error_response(id, "bad_request", error);

    // Relative model/IR paths resolve against the rigs root, which is the same trust boundary a
    // rig.load name lives behind: a socket client may name a rig but may not point the daemon at an
    // arbitrary directory. An absolute path is the operator's business on the local transport and
    // nobody's business on the network one (docs/daemon.md, threat model).
    if (session.peer == PeerKind::Remote)
    {
      const std::string offender = first_absolute_path(document);
      if (!offender.empty())
      {
        return error_response(id, "path_refused",
                              "a document from a network client may not name the absolute path '" + offender +
                                "'; put the file under the rigs root and name it relatively");
      }
    }

    std::string code = "compile_failed";
    const std::string before = document_identity();
    if (!publish_document(document, /*path=*/"", "applied", config_.rigs_root, error, &code))
      return error_response(id, code, error);
    note_replaced("apply", before, origin, session.id);
    nlohmann::json body;
    body["name"] = document.name;
    body["generation"] = generation_;
    body["seq"] = doc_seq_;
    body["missing_assets"] = missing_json();
    body["slimmed_models"] = slimmed_json();
    body["chains"] = document.chains.size();
    body["transitions"] = transitions_json();
    return ok_response(id, body);
  }
  if (method == "rig.warm")
  {
    // Hold a rig ready to switch to: compiled, prewarmed and rendering on a core of its own, so that
    // the switch itself is a handover rather than a load (docs/warm-set.md, P6 of the pedal's
    // document). Nothing about the running document changes here -- that is the whole point.
    if (!warm_enabled())
      return error_response(id, "warm_disabled", "warming is off: no warm_cpus are configured");

    graph::Document document;
    std::string base_dir;
    std::string path;
    std::string source;
    if (doc.contains("rig"))
    {
      if (!doc["rig"].is_string())
        return error_response(id, "bad_request", "'rig' must be a string");
      std::string error;
      if (!resolve_rig_name(config_, doc["rig"].get<std::string>(), path, error))
        return error_response(id, "rig_not_found", error);
      if (!graph::load_document_json(path, document, error))
        return error_response(id, "compile_failed", error);
      base_dir = std::filesystem::path(path).parent_path().string();
      source = "file";
    }
    else if (doc.contains("document"))
    {
      if (!doc["document"].is_object())
        return error_response(id, "bad_request", "'document' must be an object");
      std::string error;
      if (!graph::parse_document_json(doc["document"].dump(), document, error))
        return error_response(id, "bad_request", error);
      if (session.peer == PeerKind::Remote)
      {
        const std::string offender = first_absolute_path(document);
        if (!offender.empty())
        {
          return error_response(id, "path_refused",
                                "a document from a network client may not name the absolute path '" + offender +
                                  "'; put the file under the rigs root and name it relatively");
        }
      }
      base_dir = config_.rigs_root;
      source = "applied";
    }
    else
    {
      return error_response(id, "bad_request", "rig.warm needs a 'rig' name or a 'document'");
    }

    bool replace = true;
    if (doc.contains("replace"))
    {
      if (!doc["replace"].is_boolean())
        return error_response(id, "bad_request", "'replace' must be a boolean");
      replace = doc["replace"].get<bool>();
    }

    const std::string previous = warm_entry_.present ? warm_entry_.rig : std::string();
    std::string error;
    std::string code = "compile_failed";
    if (!publish_warm(document, path, source, base_dir, replace, error, &code))
      return error_response(id, code, error);

    nlohmann::json body;
    body["rig"] = warm_entry_.rig;
    body["name"] = warm_entry_.name;
    body["generation"] = warm_entry_.generation;
    body["doc"] = warm_entry_.doc;
    body["core"] = config_.warm_cpus.empty() ? -1 : config_.warm_cpus.front();
    // `warming` until the warm thread has rendered a block of it: compiled is not the same claim as
    // rendering, and a client that switches immediately wants to know which it has.
    const int warm_doc = document_with_content(warm_entry_.generation);
    const bool rendered = warm_doc >= 0 && docs_[warm_doc].warm_blocks.load(std::memory_order_relaxed) > 0;
    body["state"] = rendered ? "warm" : "warming";
    body["replaced"] = previous.empty() ? nlohmann::json(nullptr) : nlohmann::json(previous);
    body["cost"] = {{"cost", warm_entry_.cost.cost},
                    {"full_cost", warm_entry_.cost.full_cost},
                    {"headroom", warm_entry_.cost.headroom},
                    // The charge this rig was admitted under (D3, 2026-10-09): with one more warm
                    // document held than when this one was warmed, and it is what let `rig.warm`
                    // succeed at all.
                    {"effective", warm_entry_.cost.effective},
                    {"coexistence", warm_entry_.cost.coexistence},
                    {"coexistence_warm_documents", warm_entry_.cost.warm_documents},
                    {"over", warm_entry_.cost.over},
                    {"verdict", warm_entry_.cost.verdict},
                    {"trimmed", warm_entry_.cost.trimmed},
                    {"lite_first", warm_entry_.cost.lite_first},
                    {"table", warm_entry_.cost.table},
                    {"table_ok", warm_entry_.cost.has_table}};
    body["missing_assets"] = missing_json();
    nlohmann::json slimmed = nlohmann::json::array();
    for (const CostedNode& node : warm_entry_.cost.nodes)
    {
      if (!node.slimmed)
        continue;
      slimmed.push_back({{"chain", node.chain}, {"node", node.node}, {"element", node.element},
                         {"reference", node.reference}, {"row", node.row}, {"cost", node.cost},
                         {"full_cost", node.cost_full}});
    }
    body["slimmed_models"] = std::move(slimmed);
    return ok_response(id, body);
  }
  if (method == "rig.cool")
  {
    // Stop holding a rig ready. The engine never guesses that a rig has stopped being a neighbour:
    // the service that owns the bank says so (D9).
    std::string path;
    if (doc.contains("rig"))
    {
      if (!doc["rig"].is_string())
        return error_response(id, "bad_request", "'rig' must be a string");
      std::string error;
      if (!resolve_rig_name(config_, doc["rig"].get<std::string>(), path, error))
        return error_response(id, "rig_not_found", error);
    }
    std::string error;
    std::string code = "warm_not_ready";
    nlohmann::json cooled;
    if (!cool_warm(path, error, &code, cooled))
      return error_response(id, code, error);
    nlohmann::json body;
    body["cooled"] = std::move(cooled);
    if (warm_enabled())
      body["warm"] = warm_json();
    return ok_response(id, body);
  }
  if (method == "rig.switch")
  {
    // Make a rig audible. A rig that is warm is a handover; one that is not is loaded the way any rig
    // is, unless the client asked for a refusal -- a footswitch press never ends in silence.
    if (!doc.contains("rig") || !doc["rig"].is_string())
      return error_response(id, "bad_request", "rig.switch needs a string 'rig'");
    std::string path;
    std::string error;
    if (!resolve_rig_name(config_, doc["rig"].get<std::string>(), path, error))
      return error_response(id, "rig_not_found", error);
    bool fallback = true;
    if (doc.contains("fallback"))
    {
      if (!doc["fallback"].is_boolean())
        return error_response(id, "bad_request", "'fallback' must be a boolean");
      fallback = doc["fallback"].get<bool>();
    }
    // `lite_first` as for `rig.load`, and it matters most here: a press that cold-loads a rig makes
    // the player wait for the whole compile, and the Lite is what they hear meanwhile. A warm rig
    // ignores it -- the handover is faster than any Lite could be -- and the reply says so.
    bool lite_first = false;
    if (doc.contains("lite_first"))
    {
      if (!doc["lite_first"].is_boolean())
        return error_response(id, "bad_request", "'lite_first' must be a boolean");
      lite_first = doc["lite_first"].get<bool>();
    }
    uint64_t trigger_ns = 0;
    if (doc.contains("trigger_ns") && doc["trigger_ns"].is_number_unsigned())
      trigger_ns = doc["trigger_ns"].get<uint64_t>();
    std::string trigger_source;
    if (doc.contains("trigger_source") && doc["trigger_source"].is_string())
      trigger_source = doc["trigger_source"].get<std::string>();
    if (recorder_trace_enabled_.load(std::memory_order_relaxed))
    {
      if (Recorder* r = recorder_live_.load(std::memory_order_acquire))
      {
        const std::string rig_name = doc["rig"].get<std::string>();
        r->push_trace_control(make_trace_event("trigger_rx",
                                               trigger_source.empty() ? "control" : trigger_source.c_str(),
                                               monotonic_raw_ns(), blocks_.load(), rig_name.c_str(), -1, 0,
                                               trigger_ns));
      }
    }
    nlohmann::json body;
    // An object rather than null, because it is merged into the reply: a warm switch fills nothing in
    // and must not make that an error.
    nlohmann::json steps = nlohmann::json::object();
    std::string code = "compile_failed";
    const std::string before = document_identity();
    if (!switch_to(path, fallback, error, &code, body, lite_first, &steps))
      return error_response(id, code, error);
    note_replaced("switch", before, origin, session.id);
    body["seq"] = doc_seq_;
    if (lite_first)
      body.update(steps);
    body["missing_assets"] = missing_json();
    body["slimmed_models"] = slimmed_json();
    body["transitions"] = transitions_json();
    return ok_response(id, body);
  }
  if (method == "rig.get")
  {
    nlohmann::json body;
    body["rig"] = current_rig_;
    body["source"] = current_source_;
    body["generation"] = generation_;
    body["seq"] = doc_seq_;
    body["missing_assets"] = missing_json();
    body["slimmed_models"] = slimmed_json();
    body["loaded"] = current_document_.chains.empty() ? false : true;
    if (!current_document_.chains.empty())
    {
      // The engine's own parse of what it is running, so a client can see the ids it minted and the
      // element/role of every node. A diagnostic, not a document store (§1.1).
      body["document"] = nlohmann::json::parse(graph::document_to_json(current_document_));
      // And the lowered view: the primitives each macro became, with the engine-minted ids, which is
      // the only place to see what a document actually runs (§1.5). Two views of one thing: the
      // document as the client wrote it, and the graph the render thread executes.
      nlohmann::json lowered = nlohmann::json::array();
      for (const graph::Chain& chain : current_document_.chains)
      {
        graph::Graph primitives;
        std::string reason;
        // A chain that lowered when it was published lowers again now: the function is deterministic,
        // and this is the control thread with nothing on a deadline.
        if (!graph::lower_graph(chain.graph, primitives, reason))
          continue;
        const nlohmann::json graph = nlohmann::json::parse(graph::graph_to_json(primitives));
        lowered.push_back({{"chain", chain.id}, {"nodes", graph["nodes"]}, {"connections", graph["connections"]}});
      }
      body["lowered"] = std::move(lowered);
      body["chains"] = chains_json();
    }
    return ok_response(id, body);
  }
  if (method == "rig.state")
  {
    // What the running nodes have *derived* from their parameters: a decoder's mode, a filter's own
    // coefficients, a gain that is being measured rather than set. A node type publishes it through
    // NodeType::describe_state, and only the types that have something to say appear -- absence is
    // the feature flag, as it is for `levels` (docs/daemon.md, "What a node has derived").
    //
    // Read from the *audible* plan, the one the render thread is running, not from the document: a
    // value a client sees here is one it could hear. The state is a node's own, so this is a control
    // thread question answered from whatever snapshot the node keeps (nc.eq.flow publishes one).
    nlohmann::json nodes = nlohmann::json::array();
    const DocRuntime& state_doc = active_document();
    for (int c = 0; c < state_doc.chain_count.load(std::memory_order_relaxed) &&
                    c < static_cast<int>(kMaxChains);
         ++c)
    {
      const ChainRuntime& chain = state_doc.chains[c];
      // The plan the owner last rendered, published for reports -- `current` belongs to the render
      // thread, for the same reason `engine.levels` reads the copy.
      const PlanSlot* slot = chain.reported_slot.load(std::memory_order_acquire);
      if (slot == nullptr || slot->plan == nullptr)
        continue;
      const graph::RenderPlan& plan = *slot->plan;
      const std::vector<std::string>& ids = plan.node_ids();
      for (std::size_t n = 0; n < plan.nodes().size() && n < ids.size(); ++n)
      {
        const graph::PlanNode& node = plan.nodes()[n];
        if (node.type == nullptr || node.type->describe_state == nullptr || node.state == nullptr)
          continue;
        std::string state;
        try
        {
          state = node.type->describe_state(node.state);
        }
        catch (const std::exception& e)
        {
          // A node that cannot describe itself is not a reason to fail the request: the other
          // nodes still have an answer, and this one is named in the log rather than dropped in
          // silence.
          std::fprintf(stderr, "[namchaind] rig.state: %s could not describe itself: %s\n",
                       node.type->id.c_str(), e.what());
          continue;
        }
        if (state.empty())
          continue;
        try
        {
          nodes.push_back({{"chain", current_document_.chains.size() > static_cast<std::size_t>(c)
                                      ? current_document_.chains[static_cast<std::size_t>(c)].id : std::string()},
                           {"node", ids[n]},
                           {"element", node.element},
                           {"role", node.role},
                           {"type", node.type->id},
                           {"state", nlohmann::json::parse(state)}});
        }
        catch (const std::exception&)
        {
          // The same rule as above for malformed JSON from a node: skip it, do not fail the read.
        }
      }
    }
    nlohmann::json body;
    body["generation"] = generation_;
    body["nodes"] = std::move(nodes);
    return ok_response(id, body);
  }
  if (method == "rig.patch")
  {
    if (!doc.contains("ops") || !doc["ops"].is_array())
      return error_response(id, "bad_request", "rig.patch needs an 'ops' array");
    if (current_document_.chains.empty() || published_slots_.empty())
      return error_response(id, "patch_rejected", "no plan is loaded; rig.load first");

    // Which chain this patch is against. With one chain it is obvious; with several it must be said,
    // because guessing would edit an arbitrary one of them (docs/ui-integration-plan.md §1.3).
    std::size_t chain_index = 0;
    if (doc.contains("chain"))
    {
      if (!doc["chain"].is_string())
        return error_response(id, "bad_request", "'chain' must be a string");
      const int found = find_chain(doc["chain"].get<std::string>());
      if (found < 0)
        return error_response(id, "unknown_chain", "no chain '" + doc["chain"].get<std::string>() + "'");
      chain_index = static_cast<std::size_t>(found);
    }
    else if (current_document_.chains.size() > 1)
    {
      return error_response(id, "unknown_chain",
                            "this rig has " + std::to_string(current_document_.chains.size()) +
                              " chains; rig.patch needs a 'chain'");
    }
    const std::string chain_id = current_document_.chains[chain_index].id;
    const PlanSlot* target = published_slots_[chain_index];
    if (target == nullptr || target->plan == nullptr)
      return error_response(id, "patch_rejected", "no plan is loaded; rig.load first");

    // The same rule as rig.apply, checked on the ops rather than on the patched document: a network
    // client may edit a document the operator loaded from a rig file that uses absolute paths, it may
    // just not introduce any of its own (docs/daemon.md, threat model).
    if (session.peer == PeerKind::Remote)
    {
      const std::string offender = first_absolute_path_in_ops(doc["ops"]);
      if (!offender.empty())
      {
        return error_response(id, "path_refused",
                              "a patch from a network client may not name the absolute path '" + offender +
                                "'; put the file under the rigs root and name it relatively");
      }
    }

    // Route by op class (§5.3). If every op is a `set_param` the live plan can dispatch, the whole
    // patch is the smooth class: a vtable dispatch on the render thread, no compile, no fade. Any
    // other op means the graph changes, so the whole patch is structural and all-or-nothing: it is
    // applied to a copy and published, which the render thread crossfades into.
    //
    // Every op is resolved before any of them is pushed. A patch is one edit from the client's point
    // of view -- a knob drag is a stream of single-op patches, but a batch is a batch -- and leaving
    // half of one applied because the fourth op turned out to be structural is the kind of state that
    // is nobody's intent and everybody's bug report.
    EditContext context;
    context.slot = target;
    context.chain = &current_document_.chains[chain_index];
    context.chain_index = chain_index;

    bool smooth = true;
    std::vector<ResolvedEdit> edits;
    for (std::size_t i = 0; smooth && i < doc["ops"].size(); ++i)
    {
      ResolvedEdit edit;
      bool structural = false;
      std::string reason;
      if (resolve_smooth_edit(context, doc["ops"][i], edit, structural, reason))
      {
        edits.push_back(std::move(edit));
        continue;
      }
      if (!structural)
        return error_response(id, "patch_rejected", "ops[" + std::to_string(i) + "]: " + reason);
      smooth = false;
    }

    if (smooth)
    {
      for (const ResolvedEdit& edit : edits)
      {
        for (const PlanCommand& command : edit.commands)
        {
          if (!commands_.push(command))
            return error_response(id, "patch_rejected",
                                  "the command ring is full; the render thread is not consuming edits");
        }
      }
      // The document follows what is playing. Without this, `rig.get` would report the values the
      // document arrived with rather than the ones the user has been turning, and the next structural
      // edit -- which is built from this document -- would silently revert every ramped parameter
      // (docs/macros.md §"What a macro edit records").
      //
      // And the resolved copy follows too: it is what the next publish is compared against, node by
      // node, to find what changed (docs/transitions.md, "Local transitions"). A ramp is never a model
      // or IR reference, so the two copies agree about every value a ramp can move.
      for (const ResolvedEdit& edit : edits)
      {
        if (edit.document_node.empty())
          continue;
        for (graph::Document* copy : {&current_document_, &current_resolved_})
        {
          if (chain_index >= copy->chains.size())
            continue;
          for (graph::NodeSpec& spec : copy->chains[chain_index].graph.nodes)
          {
            if (spec.id != edit.document_node)
              continue;
            if (edit.is_text)
              spec.strings[edit.document_param] = edit.text;
            else
              spec.params[edit.document_param] = edit.value;
            break;
          }
        }
      }

      // One change to the document, whatever the batch held, and each value to whoever follows them:
      // named by the document node it landed on, so a macro addressed by element reports its node.
      ++doc_seq_;
      for (std::size_t i = 0; i < edits.size(); ++i)
      {
        const ResolvedEdit& edit = edits[i];
        const nlohmann::json& op = doc["ops"][i];
        nlohmann::json address = nlohmann::json::object();
        for (const char* key : {"node", "element", "role", "port"})
        {
          if (op.contains(key))
            address[key] = op[key];
        }
        nlohmann::json value;
        value["chain"] = chain_id;
        value["node"] = edit.document_node.empty() ? nlohmann::json() : nlohmann::json(edit.document_node);
        value["param"] = op["param"];
        value["value"] = edit.is_text ? nlohmann::json(edit.text) : nlohmann::json(edit.value);
        value["address"] = address;
        value["origin"] = origin;
        value["seq"] = doc_seq_;
        emit_param(value, chain_id + "\n" + address.dump() + "\n" + op["param"].get<std::string>(), session.id);
      }

      nlohmann::json body;
      body["kind"] = "smooth";
      body["seq"] = doc_seq_;
      body["applied"] = edits.size();
      body["chain"] = chain_id;
      body["generation"] = generation_;
      body["missing_assets"] = missing_json();
      body["slimmed_models"] = slimmed_json();
      return ok_response(id, body);
    }

    // The structural class. Only the named chain's graph changes, so only that chain is replanned and
    // crossfaded: publish_document compares each chain and leaves the others' plans alone.
    graph::Document patched = current_document_;
    graph::PatchContext patch_context;
    // A model path in a patch is relative to the rig being patched, the same rule a rig's own model
    // paths follow, so the two agree about where models live.
    patch_context.base_dir = current_base_dir_;
    std::string error;
    if (!graph::apply_patch(patched.chains[chain_index].graph, doc["ops"].dump(), patch_context, error))
      return error_response(id, "patch_rejected", error);
    std::string code = "compile_failed";
    const std::string before = document_identity();
    if (!publish_document(patched, current_rig_, current_source_, current_base_dir_, error, &code))
      return error_response(id, code, error);
    if (before != document_identity())
    {
      ++doc_seq_;
      nlohmann::json frame;
      frame["event"] = "rig.patched";
      frame["seq"] = doc_seq_;
      frame["generation"] = generation_;
      frame["chain"] = chain_id;
      frame["ops"] = doc["ops"];
      frame["origin"] = origin;
      nlohmann::json slim = frame;
      frame["document"] = nlohmann::json::parse(graph::document_to_json(current_document_));
      emit_event("rig", frame, session.id, slim);
    }

    nlohmann::json body;
    body["kind"] = "structural";
    body["seq"] = doc_seq_;
    body["applied"] = static_cast<unsigned>(doc["ops"].size());
    body["chain"] = chain_id;
    body["generation"] = generation_;
    body["missing_assets"] = missing_json();
    body["slimmed_models"] = slimmed_json();
    body["transitions"] = transitions_json();
    return ok_response(id, body);
  }

  return error_response(id, "unknown_method", "unknown method '" + method + "'");
}

int Daemon::run()
{
  if (!started_)
  {
    std::fprintf(stderr, "[namchaind] run() called before start()\n");
    return 1;
  }

  while (!stop_requested_.load())
  {
    // The poll set: both listeners, the signal fd, then one entry per client. The client entries carry
    // POLLOUT only while that connection still owes the peer bytes, so a drained connection costs one
    // readable fd and nothing else.
    std::vector<pollfd> fds;
    fds.push_back(pollfd{listen_fd_, POLLIN, 0});
    fds.push_back(pollfd{signal_fd_, POLLIN, 0});
    if (tcp_fd_ >= 0)
      fds.push_back(pollfd{tcp_fd_, POLLIN, 0});
    const std::size_t tcp_listener = tcp_fd_ >= 0 ? 2 : 0;
    const std::size_t first_client = fds.size();
    for (const Connection& connection : clients_)
    {
      // While a connection owes its peer bytes it is not read: a reply or an event is still on its way,
      // and on the datagram transport a reply cannot be queued behind one (each is its own send).
      const bool owes = connection.out_sent < connection.out.size();
      const short events = static_cast<short>(owes ? POLLOUT : POLLIN);
      fds.push_back(pollfd{connection.fd, events, 0});
    }

    // A value waiting to be coalesced may be due before the reclamation window ends.
    const int timeout = subscription_timeout(std::max(1, config_.reclamation_timeout_ms));
    const int ready = ::poll(fds.data(), fds.size(), timeout);
    if (ready < 0)
    {
      if (errno == EINTR)
        continue;
      std::fprintf(stderr, "[namchaind] poll: %s\n", std::strerror(errno));
      stop();
      return 1;
    }

    if ((fds[0].revents & POLLIN) != 0 && listen_fd_ >= 0)
      accept_connections(listen_fd_, PeerKind::Local);
    if ((fds[1].revents & POLLIN) != 0)
    {
      int signo = 0;
      while (platform::read_signal(signal_fd_, signo))
      {
        if (signo == SIGTERM || signo == SIGINT)
          stop_requested_.store(true);
        else if (signo == SIGHUP)
        {
          // A reload is also the moment an operator expects a newly copied model to appear in the
          // palette -- and a re-measured cost table to take effect -- so both are re-read.
          load_cost_table();
          assets_.refresh();
          const nlohmann::json engine_origin = origin_of(Session{}, std::string());
          note_assets(engine_origin, 0);
          std::string path;
          std::string error;
          const std::string before = document_identity();
          // The configured rig again, under the startup's rule: admitted over the headroom.
          if (!config_.rig.empty() && resolve_startup_rig(config_, config_.rig, path, error) &&
              load_rig(path, error, nullptr, /*admit_over_budget=*/true))
          {
            note_replaced("reload", before, engine_origin, 0);
            if (config_.verbose)
              std::fprintf(stderr, "[namchaind] SIGHUP: reloaded %s\n", path.c_str());
          }
          else
          {
            std::fprintf(stderr, "[namchaind] SIGHUP reload failed: %s\n", error.c_str());
          }
        }
      }
    }
    if (stop_requested_.load())
      break;
    if (tcp_listener != 0 && (fds[tcp_listener].revents & POLLIN) != 0)
      accept_connections(tcp_fd_, PeerKind::Remote);

    // A client can vanish at any point in the walk below; collect the dead indices and erase them
    // after it, so the index arithmetic stays honest. `clients_` does not change during the walk --
    // only this vector of indices does.
    //
    // The walk is bounded by the poll set, not by `clients_`: a connection accepted above was not in
    // `fds` when it was built, so it has no revents to read and is picked up on the next pass.
    // Bounding by `clients_.size()` would index past the end of `fds` -- into whatever the allocator
    // freed when `fds` last grew.
    const std::size_t polled_clients = fds.size() - first_client;
    std::vector<std::size_t> dead;
    for (std::size_t i = 0; i < std::min(clients_.size(), polled_clients); ++i)
    {
      Connection& connection = clients_[i];
      const short revents = fds[first_client + i].revents;
      // POLLOUT belongs in this guard, not only in the branch below. A connection whose *only*
      // ready event is "writable" is one that owes the peer bytes and has nothing more to say --
      // which is exactly a reply too big for the socket's send buffer, waiting for room. Skipping
      // it here left that reply in the outbox for ever and the caller blocked in recv.
      //
      // It took a stream socket with an 8 KiB buffer to show: a Unix SOCK_SEQPACKET reply is one
      // datagram and fits, and a TCP connection is given its own SO_SNDBUF and answers small
      // requests. A large answer -- engine.schema, engine.assets -- over a stream whose buffer is
      // smaller than the answer is the case none of those cover.
      if ((revents & (POLLIN | POLLOUT | POLLHUP | POLLERR)) == 0)
        continue;

      bool alive = true;
      if ((revents & (POLLIN | POLLHUP | POLLERR)) != 0)
        alive = read_connection(connection);
      if (alive && (revents & POLLOUT) != 0)
        alive = write_connection(connection);
      if (!alive)
        dead.push_back(i);
    }
    for (std::size_t i = dead.size(); i-- > 0;)
      close_connection(dead[i]);

    drop_expired_connections();

    // A recording that has all its audio is finished here rather than when someone next asks, so its
    // files are complete on disk as soon as they can be.
    if (recorder_live_.load() != nullptr && recorder_->complete())
      end_recording();

    // The reclamation window of rig-pipeline.md §5.3: this is the "somebody" that frees a plan once
    // its grace has closed, and the reason the poll timeout is neither zero nor infinite. Both
    // reclaimers are collected: a plan is retired by whichever thread owned the document it played in.
    reclaimer_.collect();
    warm_reclaimer_.collect();

    // A warm switch moves which document is audible without a publish, so this is where the control
    // thread's view of "the running document" catches up with it. Cheap when nothing moved. One caught
    // here is one no request is waiting for -- the switch completed after its request gave up -- so
    // the engine is its origin.
    if (sync_warm_switch())
      note_replaced("switch", std::string(), origin_of(Session{}, std::string()), 0);

    // P8's Full, on its way in without this thread having compiled it: install it when the catch-up
    // thread has finished, fold in what the replay did, and end `cost.lite_first` once the render
    // thread is playing the Full rather than the Lite that stood in for it (D6).
    service_async_full();
    service_catch_up_report();
    clear_lite_first_when_adopted();

    // D3's failsafe (2026-10-09): the coexistence charge is a measurement, and this is what happens
    // when the measurement was wrong for this rig -- the warm set goes rather than the deadline.
    check_warm_pressure();

    // The level probes, on their own cadence (Config::levels_rate_hz). Here rather than only in the
    // read path so the cache is warm whether or not a client is reading: with a rate set, a poll
    // should cost a lookup instead of costing a measurement at whatever moment the client chose. The
    // poll timeout above is what bounds the accuracy, and it is deliberately not touched -- its job
    // is reclamation latency, and a meter's freshness is not worth a slower reclaim.
    if (levels_enabled_)
      collect_levels_if_due();

    // Events last, so everything this pass changed is reported in this pass.
    flush_subscriptions();
  }

  stop();
  return 0;
}

} // namespace daemon
} // namespace namchain

#endif // __linux__ || __APPLE__
