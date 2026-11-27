#pragma once

#include <mediaserver/core/output_limits.hpp>

#include <mediaserver/core/types.hpp>
#include <mediaserver/doc/ids.hpp>

#include <span>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The authored hardware topology: configured machines, processors, walls, and
// the cables between their typed ports.
//
// This is deliberately not a live-device registry. A configured device may be
// offline, and runtime health belongs in a separate transient snapshot. Keeping
// those domains apart prevents a saved project from claiming a machine is live
// merely because its icon exists.
namespace mediaserver::topology {

enum class HardwareDeviceKind : core::u8 {
  RenderServer,
  OperatorMachine,
  LedProcessor,
  LedWall,
};

[[nodiscard]] constexpr std::string_view
device_kind_name(HardwareDeviceKind kind) noexcept {
  switch (kind) {
  case HardwareDeviceKind::RenderServer:
    return "Render Server";
  case HardwareDeviceKind::OperatorMachine:
    return "Operator Machine";
  case HardwareDeviceKind::LedProcessor:
    return "LED Processor";
  case HardwareDeviceKind::LedWall:
    return "LED Wall";
  }
  return "Device";
}

// How the Director talks to an LED processor. A generic processor is a
// passive box on the map - a name and its cables, nothing asked of it. A
// vendor protocol makes the Director ask the processor itself what it
// receives, what its inputs advertise, and how its screen is laid out.
enum class HardwareProcessorProtocol : core::u8 {
  Generic,
  // NovaStar COEX controllers (MX40 Pro, MX30, MX20, KU20, CX40 Pro...),
  // through their HTTP API on port 8001.
  NovastarCoex,
  // Brompton Tessera processors (M2, S4, S8, T1, T8, SX40) running software
  // 3.1 or later, through their IP control API on port 80.
  BromptonTessera,
};

[[nodiscard]] constexpr std::string_view
processor_protocol_name(HardwareProcessorProtocol protocol) noexcept {
  switch (protocol) {
  case HardwareProcessorProtocol::Generic:
    return "Generic";
  case HardwareProcessorProtocol::NovastarCoex:
    return "NovaStar COEX";
  case HardwareProcessorProtocol::BromptonTessera:
    return "Brompton Tessera";
  }
  return "Generic";
}

enum class HardwareSignal : core::u8 {
  Network,
  Video,
};

enum class HardwarePortDirection : core::u8 {
  Input,
  Output,
};

enum class HardwareWindowMode : core::u8 {
  // Legacy projects and command-line development launches keep their current
  // presenter settings until an operator explicitly authors a window mode.
  Inherit,
  Windowed,
  Borderless,
  Fullscreen,
};

struct HardwarePort final {
  core::u8 index{};
  std::string_view name;
  HardwareSignal signal{HardwareSignal::Video};
  HardwarePortDirection direction{HardwarePortDirection::Input};

  bool operator==(const HardwarePort &) const = default;
};

// A Render Server keeps a bounded set of authored-compatible logical video
// slots. Runtime discovery decides which slots are currently presented, but it
// never changes whether a saved cable remains structurally valid.
inline constexpr core::u8 max_hardware_video_outputs = 32U;
inline constexpr core::u8 first_render_server_video_port = 1U;
inline constexpr core::u8 last_render_server_video_port =
    max_hardware_video_outputs;

// An LED processor takes up to this many video inputs. Input one keeps port 0
// and LED OUT keeps port 1, where the single-input processor had them, so
// input two onward take the port of their own number.
inline constexpr core::u8 max_processor_video_inputs = 16U;
inline constexpr core::u8 processor_led_output_port = 1U;

// The port a processor's 1-based video input number is cabled to.
[[nodiscard]] constexpr core::u8
processor_input_port(core::u8 input) noexcept {
  return input <= 1U ? 0U : input;
}

// The 1-based video input a processor port is, or zero for LED OUT and
// ports a processor does not have.
[[nodiscard]] constexpr core::u8
processor_input_number(core::u8 port) noexcept {
  if (port == 0U) {
    return 1U;
  }
  return port >= 2U && port <= max_processor_video_inputs ? port : 0U;
}

// These are the baseline ports shown without runtime observations. Render
// Servers expose CONTROL IN plus legacy VIDEO OUT 1 here; find_port also
// describes logical video outputs 2..32 so saved links remain valid offline.
// Processors likewise show VIDEO IN 1 and LED OUT; find_port describes
// inputs 2..16.
[[nodiscard]] std::span<const HardwarePort>
ports_for(HardwareDeviceKind kind) noexcept;

[[nodiscard]] const HardwarePort *find_port(HardwareDeviceKind kind,
                                            core::u8 index) noexcept;

// A render machine's ID: generated once on that machine and sent at hello.
// A Render Server card is bound to one, which is how the Director knows which
// card a connecting render process renders for.
struct HardwareMachineId final {
  core::u64 high{};
  core::u64 low{};

  [[nodiscard]] bool valid() const noexcept { return high != 0U || low != 0U; }
  bool operator==(const HardwareMachineId &) const = default;
  auto operator<=>(const HardwareMachineId &) const = default;
};

// 32 uppercase hexadecimal digits, as the render machine stores it.
[[nodiscard]] std::string format_machine_id(HardwareMachineId id);
// 32 hexadecimal digits in either case; nothing for anything else, zero
// included.
[[nodiscard]] std::optional<HardwareMachineId>
parse_machine_id(std::string_view encoded) noexcept;

struct HardwareDevice final {
  // Document provenance, needed by selection and edits. Runtime identities
  // are separate and may be rebound without changing this authored object.
  doc::NodeId node{};
  HardwareDeviceKind kind{HardwareDeviceKind::RenderServer};
  std::string name;
  core::i32 grid_x{};
  core::i32 grid_y{};
  // A manual numeric IPv4/IPv6 address for a machine discovery cannot reach
  // (another subnet), optionally ADDRESS:PORT or [IPV6]:PORT. Blank: the
  // address discovery finds for the bound machine. Hostname resolution is
  // deliberately not implied by this field.
  std::string address;
  std::string lifecycle_endpoint;
  // The card's output slot: the Director's runtime arrays (frame barrier,
  // sync status, lockstep) use it, and it reaches the render process at
  // hello. Chosen once when the card is placed and never shown or edited;
  // the machine binding below is what ties a render machine to the card.
  core::u32 node_index{};
  core::u32 width{1920U};
  core::u32 height{1080U};
  core::u32 refresh_numerator{60U};
  core::u32 refresh_denominator{1U};
  HardwareWindowMode window_mode{HardwareWindowMode::Inherit};
  // Signed desktop coordinates support monitors arranged left/above the
  // primary display. They are applied only when window_mode is not Inherit.
  core::i32 desktop_x{};
  core::i32 desktop_y{};
  // The Render Server whose playhead the editor's Timeline draws beside its
  // own. One per show; the Director clears the others when one is chosen.
  bool main_node{};
  // LED Processors only: how the Director reaches it. A vendor protocol
  // talks to `address` (a numeric IP, optionally with a :port for a
  // simulator); Generic leaves the processor unmonitored.
  HardwareProcessorProtocol protocol{HardwareProcessorProtocol::Generic};
  // Render Servers only: the render machine bound to this card, or none.
  HardwareMachineId machine_id{};
  // Render Servers only: an authored choice about today's show. A card that
  // is not in use keeps its cables, bindings and mapping but is never
  // launched and never a cluster member. Never set automatically.
  bool in_use{true};

  bool operator==(const HardwareDevice &) const = default;
};

inline constexpr core::u32 default_hardware_control_base_port = 47'840U;
inline constexpr core::u32 max_hardware_node_index = 4'095U;
inline constexpr core::u32 max_hardware_control_base_port =
    65'535U - max_hardware_node_index;
// Live presenter limits, used by launch resolution and new-value authoring.
// They are deliberately not document parse limits: an older project may hold
// larger dimensions and must stay evaluable so the operator can repair it.
inline constexpr core::u32 max_hardware_output_width = core::max_output_dimension;
inline constexpr core::u32 max_hardware_output_height = core::max_output_dimension;

struct HardwareControlSettings final {
  // Zero/authored=false means an older project has no settings node. Its
  // hidden per-device lifecycle_endpoint remains the compatibility fallback.
  doc::NodeId node{};
  core::u32 base_port{default_hardware_control_base_port};
  bool authored{};

  bool operator==(const HardwareControlSettings &) const = default;
};

struct HardwareEndpoint final {
  doc::NodeId device{};
  core::u8 port{};

  bool operator==(const HardwareEndpoint &) const = default;
};

// A rectangle of a Render Server output, in its pixels.
struct HardwareOutputRegion final {
  core::u32 x{};
  core::u32 y{};
  core::u32 width{};
  core::u32 height{};

  [[nodiscard]] bool empty() const noexcept {
    return width == 0U || height == 0U;
  }
  bool operator==(const HardwareOutputRegion &) const = default;
};

struct HardwareLink final {
  doc::NodeId node{};
  HardwareEndpoint from;
  HardwareEndpoint to;
  // The part of the output this cable carries. One output may feed several
  // inputs - an NVIDIA Mosaic surface spanning one connector per processor -
  // and each cable then carries a tile of it. Empty means unauthored: the
  // cable takes the share link_output_region gives it.
  HardwareOutputRegion region{};

  bool operator==(const HardwareLink &) const = default;
};

// Stable Windows display-target identity reported by the machine-resident
// lifecycle listener. It is intentionally not a sequential display number:
// adapter/target ordinals and connector instance are the strongest bounded
// identity available from the cross-vendor Windows display configuration API.
// A missing target remains authored so the operator can repair the binding.
struct HardwareDisplayTargetKey final {
  core::u64 adapter_id{};
  core::u32 target_id{};
  core::u32 connector_instance{};

  [[nodiscard]] bool valid() const noexcept { return adapter_id != 0U; }
  bool operator==(const HardwareDisplayTargetKey &) const = default;
  auto operator<=>(const HardwareDisplayTargetKey &) const = default;
};

// One real output owned by a render process. The RenderServer's node_index
// identifies the supervised process; this object binds one feed and one
// logical hardware-map port to one observed display target. Mode settings are
// per output so heterogeneous multi-head machines do not inherit one scalar
// size from the server card.
struct HardwareOutputBinding final {
  doc::NodeId node{};
  doc::NodeId render_server{};
  core::u8 logical_port{first_render_server_video_port};
  core::u32 feed_index{};
  HardwareDisplayTargetKey target;
  core::u32 width{1920U};
  core::u32 height{1080U};
  core::u32 refresh_numerator{60U};
  core::u32 refresh_denominator{1U};
  HardwareWindowMode window_mode{HardwareWindowMode::Fullscreen};
  core::u32 output_bit_depth{8U};

  bool operator==(const HardwareOutputBinding &) const = default;
};

inline constexpr core::u32 max_hardware_devices = 256U;
inline constexpr core::u32 max_hardware_links = 512U;
inline constexpr core::u32 max_hardware_output_bindings = 512U;

struct HardwareMap final {
  // Both arrays are sorted by document node id. Invalid/dangling links never
  // enter this evaluated value; the model reports them in its counters.
  std::vector<HardwareDevice> devices;
  std::vector<HardwareLink> links;
  // Stable document-id order. Invalid, duplicate, or dangling bindings are
  // omitted deterministically; transient display discovery never edits this
  // array.
  std::vector<HardwareOutputBinding> output_bindings;
  HardwareControlSettings control;

  [[nodiscard]] const HardwareDevice *device(doc::NodeId id) const noexcept;
  [[nodiscard]] const HardwareLink *link(doc::NodeId id) const noexcept;
  [[nodiscard]] const HardwareOutputBinding *
  output_binding(doc::NodeId id) const noexcept;
  [[nodiscard]] const HardwareOutputBinding *
  output_binding_for(doc::NodeId render_server,
                     core::u8 logical_port) const noexcept;
};

[[nodiscard]] std::string
format_display_adapter_id(core::u64 adapter_id);
[[nodiscard]] std::optional<core::u64>
parse_display_adapter_id(std::string_view encoded) noexcept;

// Where discovery currently finds a render machine's lifecycle listener, as
// "HOST:PORT". Transient: never saved into the project.
struct DiscoveredRenderMachine final {
  HardwareMachineId machine_id{};
  std::string endpoint;

  bool operator==(const DiscoveredRenderMachine &) const = default;
};

// Resolves a card's lifecycle listener. A manual address on the card wins,
// with the project's base control port unless it names a port. Otherwise the
// endpoint discovery found for the card's machine ID; nothing when the card
// has no machine or discovery has not heard it. An old lifecycle_endpoint is
// honored only while no settings node exists.
[[nodiscard]] std::optional<std::string>
lifecycle_endpoint_for(const HardwareMap &map, const HardwareDevice &device,
                       std::span<const DiscoveredRenderMachine> discovered = {});

// True only for a typed output-to-input cable between two different devices.
[[nodiscard]] bool compatible(const HardwareDevice &from_device,
                              core::u8 from_port,
                              const HardwareDevice &to_device,
                              core::u8 to_port) noexcept;

// Whether a Render Server takes part in the show: it is in use and wired.
// The map is a node graph, so a card no cable touches and no output binding
// names is parked: an alternative or future configuration kept on the map. A
// card switched out of use behaves the same while keeping its wiring. A parked card is never
// launched, never gates Program, never joins the asset cohort, and cannot make
// a wired card's node index ambiguous; the Director still asks its machine for
// status and displays so its outputs can be cabled. Always false for other
// device kinds.
[[nodiscard]] bool render_server_active(const HardwareMap &map,
                                        const HardwareDevice &device) noexcept;

// The active Render Server that owns a process node index. `duplicate` is set
// when more than one active card claims it; `device` is then the first in map
// order, which is the one the cluster cohort counts.
struct RenderServerLookup final {
  const HardwareDevice *device{};
  bool duplicate{};
};
[[nodiscard]] RenderServerLookup
render_server_for_node(const HardwareMap &map, core::u32 node_index) noexcept;

// The cluster's members: active Render Servers, the first card per node index,
// in map order.
[[nodiscard]] std::vector<const HardwareDevice *>
cluster_render_servers(const HardwareMap &map);

// The card bound to a machine ID, active or not, or nothing. Should two be
// bound - edits from two operators landing together - the lowest document id
// wins, so every reader agrees.
[[nodiscard]] const HardwareDevice *
render_server_for_machine(const HardwareMap &map,
                          HardwareMachineId machine_id) noexcept;

// What the Director tells a connecting render process. The card bound to
// its machine ID, when that card is a cluster member, assigns it the card's
// output slot. A command-line launch with no card that asked for a window
// gets it when no cluster member claims that slot. Everything else stands
// by: no card, a card not in use or parked, or a slot another card owns.
struct RenderNodeAssignment final {
  bool assigned{};
  // Null for a command-line launch with no card.
  const HardwareDevice *card{};
  core::u32 node_index{};
};
[[nodiscard]] RenderNodeAssignment
assign_render_node(const HardwareMap &map, HardwareMachineId machine_id,
                   std::optional<core::u32> requested_node_index) noexcept;

// The node index of the active Render Server marked as the main node, or
// nothing when none is. Should two be marked - edits from two operators
// landing together - the lowest document id wins, so every reader agrees.
[[nodiscard]] std::optional<core::u32>
main_render_node(const HardwareMap &map) noexcept;

// The lowest node index no Render Server card on the map uses, parked or not,
// so a newly placed card never starts out sharing one.
[[nodiscard]] core::u32 next_free_node_index(const HardwareMap &map) noexcept;

// FNV-1a over the evaluated authored topology in its deterministic order.
[[nodiscard]] core::u64 digest(const HardwareMap &map) noexcept;

} // namespace mediaserver::topology
