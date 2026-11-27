#include <mediaserver/net/node_assignment.hpp>

#include <random>
#include <stdexcept>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#endif

namespace mediaserver::net {

NodeAssignment unmanaged_node_assignment(
    core::u32 requested_node_index) noexcept {
    return NodeAssignment{
        NodeAssignmentStatus::Assigned,
        0U,
        requested_node_index == no_requested_node_index ? 0U
                                                        : requested_node_index,
    };
}

Id128 new_render_machine_id() {
    Id128 id;
#if defined(_WIN32)
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&id), sizeof(id),
                       BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        throw std::runtime_error("Could not generate this render machine's identity.");
    }
#else
    std::random_device random;
    id = {(static_cast<core::u64>(random()) << 32U) | random(),
          (static_cast<core::u64>(random()) << 32U) | random()};
#endif
    if (!id) throw std::runtime_error("Could not generate this render machine's identity.");
    return id;
}

} // namespace mediaserver::net
