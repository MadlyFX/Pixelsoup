#include "render_server_directory.hpp"

#include <optional>
#include <utility>

namespace mediaserver::app {

topology::HardwareMachineId machine_id_of(net::Id128 id) noexcept {
    return topology::HardwareMachineId{id.high, id.low};
}

net::Id128 id128_of(topology::HardwareMachineId id) noexcept {
    return net::Id128{id.high, id.low};
}

net::NodeAssignment
assign_render_node(const topology::HardwareMap& map, net::Id128 machine_id,
                   core::u32 requested_node_index) noexcept {
    const topology::RenderNodeAssignment found = topology::assign_render_node(
        map, machine_id_of(machine_id),
        requested_node_index == net::no_requested_node_index
            ? std::nullopt
            : std::optional<core::u32>{requested_node_index});
    if (!found.assigned) {
        return net::NodeAssignment{};
    }
    return net::NodeAssignment{
        net::NodeAssignmentStatus::Assigned,
        found.card != nullptr ? found.card->node.value() : 0U,
        found.node_index,
    };
}

void RenderServerDirectory::publish(const topology::HardwareMap& map) {
    const core::u64 digest = topology::digest(map);
    {
        const std::lock_guard lock{mutex_};
        if (published_ && digest == digest_) {
            return;
        }
    }
    auto copy = std::make_shared<const topology::HardwareMap>(map);
    const std::lock_guard lock{mutex_};
    map_ = std::move(copy);
    digest_ = digest;
    published_ = true;
}

net::NodeAssignment
RenderServerDirectory::assign(net::Id128 machine_id,
                              core::u32 requested_node_index) const {
    std::shared_ptr<const topology::HardwareMap> map;
    {
        const std::lock_guard lock{mutex_};
        map = map_;
    }
    if (!map) {
        // Nothing published yet: the same answer an empty map gives.
        return assign_render_node(topology::HardwareMap{}, machine_id,
                                  requested_node_index);
    }
    return assign_render_node(*map, machine_id, requested_node_index);
}

net::NodeAssignmentResolver RenderServerDirectory::resolver() const {
    return [this](net::Id128 machine_id, core::u32 requested_node_index) {
        return assign(machine_id, requested_node_index);
    };
}

} // namespace mediaserver::app
