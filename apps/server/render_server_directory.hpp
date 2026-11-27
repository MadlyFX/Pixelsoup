#pragma once

#include <mediaserver/net/node_assignment.hpp>
#include <mediaserver/topology/hardware_map.hpp>

#include <memory>
#include <mutex>

namespace mediaserver::app {

[[nodiscard]] topology::HardwareMachineId machine_id_of(net::Id128 id) noexcept;
[[nodiscard]] net::Id128 id128_of(topology::HardwareMachineId id) noexcept;

// The Director's view of which Render Server card each render machine is
// bound to, for its session workers. The show loop publishes the evaluated
// hardware map when it changes; workers look a machine up at hello and on
// every heartbeat. A lookup is a bounded scan under a short lock, never a
// document walk, so it is safe on network threads.
class RenderServerDirectory final {
public:
    // Keeps a copy only when the map's digest differs from the last one.
    void publish(const topology::HardwareMap& map);
    [[nodiscard]] net::NodeAssignment assign(net::Id128 machine_id,
                                             core::u32 requested_node_index) const;
    // A resolver for net::DirectorSessionConfig that reads this directory,
    // which must outlive every session that calls it.
    [[nodiscard]] net::NodeAssignmentResolver resolver() const;

private:
    mutable std::mutex mutex_;
    std::shared_ptr<const topology::HardwareMap> map_;
    core::u64 digest_{};
    bool published_{};
};

// The same decision, from a map in hand.
[[nodiscard]] net::NodeAssignment
assign_render_node(const topology::HardwareMap& map, net::Id128 machine_id,
                   core::u32 requested_node_index) noexcept;

} // namespace mediaserver::app
