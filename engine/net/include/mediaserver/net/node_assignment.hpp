#pragma once

#include <mediaserver/net/session_protocol.hpp>

#include <functional>

namespace mediaserver::net {

// What the Director tells a node at hello: which Render Server card it
// renders for, or that it stands by. The card is found by the node's machine
// ID in the sealed document, so no second record of node indexes exists to
// disagree with it.
enum class NodeAssignmentStatus : core::u8 {
    // No card in use is bound to this machine. The session is not a fault:
    // the node waits and asks again.
    Standby,
    Assigned,
};

struct NodeAssignment final {
    NodeAssignmentStatus status{NodeAssignmentStatus::Standby};
    // The card's document node, or zero for a command-line launch with no
    // card that asked for an output window.
    core::u64 render_server{};
    // The output slot the Director's runtime arrays use for this card.
    core::u32 node_index{};

    [[nodiscard]] bool assigned() const noexcept {
        return status == NodeAssignmentStatus::Assigned;
    }
    bool operator==(const NodeAssignment&) const = default;
};

// Called on a network worker at every hello and validated heartbeat, so it
// must be a bounded in-memory lookup. requested_node_index is
// no_requested_node_index unless a command-line launch asked for a window.
using NodeAssignmentResolver =
    std::function<NodeAssignment(Id128 machine_id, core::u32 requested_node_index)>;

// Without a resolver (tests, and a Director with no hardware map) a node gets
// the window it asked for, or window 0, and no card.
[[nodiscard]] NodeAssignment unmanaged_node_assignment(
    core::u32 requested_node_index) noexcept;

// Generated once when the render-machine setup is saved, never per frame or
// per connection. Failure throws; an identity must never use a clock fallback.
[[nodiscard]] Id128 new_render_machine_id();

} // namespace mediaserver::net
