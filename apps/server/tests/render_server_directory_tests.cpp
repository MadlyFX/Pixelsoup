#include "../render_server_directory.hpp"

#include <array>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>

// Which Render Server card a connecting render process renders for: the
// Director's answer at hello, read from the published hardware map.
namespace {

namespace app = mediaserver::app;
namespace core = mediaserver::core;
namespace doc = mediaserver::doc;
namespace net = mediaserver::net;
namespace topology = mediaserver::topology;

#define DIRECTORY_CHECK(condition)                                           \
    do {                                                                     \
        if (!(condition)) {                                                  \
            throw std::runtime_error{                                        \
                std::string{"line "} + std::to_string(__LINE__) +           \
                ": " #condition};                                           \
        }                                                                    \
    } while (false)

constexpr net::Id128 wall_machine{0x1111'2222'3333'4444ULL,
                                  0x5555'6666'7777'8888ULL};
constexpr net::Id128 spare_machine{0x0A0B'0C0D'0E0F'1011ULL,
                                   0x1213'1415'1617'1819ULL};

[[nodiscard]] topology::HardwareDevice card(core::u64 id, core::u32 slot,
                                            net::Id128 machine) {
    topology::HardwareDevice value{};
    value.node = doc::NodeId{id};
    value.kind = topology::HardwareDeviceKind::RenderServer;
    value.name = "Card " + std::to_string(id);
    value.node_index = slot;
    value.machine_id = app::machine_id_of(machine);
    return value;
}

// A card is a cluster member once an output binding names it.
[[nodiscard]] topology::HardwareOutputBinding bound_output(core::u64 id,
                                                           core::u64 server,
                                                           core::u32 feed) {
    topology::HardwareOutputBinding value{};
    value.node = doc::NodeId{id};
    value.render_server = doc::NodeId{server};
    value.feed_index = feed;
    value.target = topology::HardwareDisplayTargetKey{0x77ULL + id, 3U, 1U};
    value.width = 2560U;
    value.height = 1440U;
    return value;
}

// Two walls: card 10 (slot 4) bound to the wall machine, card 20 (slot 9)
// with no machine. Both wired.
[[nodiscard]] topology::HardwareMap two_walls() {
    topology::HardwareMap map{};
    map.devices.push_back(card(10U, 4U, wall_machine));
    map.devices.push_back(card(20U, 9U, net::Id128{}));
    map.output_bindings.push_back(bound_output(100U, 10U, 2U));
    map.output_bindings.push_back(bound_output(200U, 20U, 5U));
    return map;
}

void a_bound_machine_gets_its_cards_id_and_slot() {
    const net::NodeAssignment assigned = app::assign_render_node(
        two_walls(), wall_machine, net::no_requested_node_index);
    DIRECTORY_CHECK(assigned.status == net::NodeAssignmentStatus::Assigned);
    DIRECTORY_CHECK(assigned.render_server == 10U);
    DIRECTORY_CHECK(assigned.node_index == 4U);
    // A request never overrides the card the machine is bound to.
    const net::NodeAssignment requested =
        app::assign_render_node(two_walls(), wall_machine, 9U);
    DIRECTORY_CHECK(requested == assigned);
}

void an_unbound_or_switched_off_machine_stands_by() {
    const net::NodeAssignment unbound = app::assign_render_node(
        two_walls(), spare_machine, net::no_requested_node_index);
    DIRECTORY_CHECK(unbound.status == net::NodeAssignmentStatus::Standby);

    topology::HardwareMap off = two_walls();
    off.devices[0].in_use = false;
    const net::NodeAssignment switched_off = app::assign_render_node(
        off, wall_machine, net::no_requested_node_index);
    DIRECTORY_CHECK(switched_off.status ==
                    net::NodeAssignmentStatus::Standby);

    // Parked (no cables, no outputs) stands by too.
    topology::HardwareMap parked = two_walls();
    parked.output_bindings.erase(parked.output_bindings.begin());
    DIRECTORY_CHECK(!app::assign_render_node(parked, wall_machine,
                                             net::no_requested_node_index)
                         .assigned());
}

void a_command_line_request_gets_a_free_window_only() {
    // Slot 6 belongs to no card: a demo launch with no card may use it.
    const net::NodeAssignment free_window =
        app::assign_render_node(two_walls(), spare_machine, 6U);
    DIRECTORY_CHECK(free_window.status == net::NodeAssignmentStatus::Assigned);
    DIRECTORY_CHECK(free_window.render_server == 0U);
    DIRECTORY_CHECK(free_window.node_index == 6U);
    // Slot 9 is card 20's, even though no machine is bound to it yet.
    DIRECTORY_CHECK(!app::assign_render_node(two_walls(), spare_machine, 9U)
                         .assigned());
    // Once card 20 is switched off, its slot is free for a request again.
    topology::HardwareMap off = two_walls();
    off.devices[1].in_use = false;
    DIRECTORY_CHECK(
        app::assign_render_node(off, spare_machine, 9U).node_index == 9U);
}

void switching_a_card_off_leaves_the_cluster_and_changes_the_digest() {
    const topology::HardwareMap on = two_walls();
    topology::HardwareMap off = on;
    off.devices[0].in_use = false;
    DIRECTORY_CHECK(topology::cluster_render_servers(on).size() == 2U);
    const auto members = topology::cluster_render_servers(off);
    DIRECTORY_CHECK(members.size() == 1U);
    DIRECTORY_CHECK(members.front()->node == doc::NodeId{20U});
    DIRECTORY_CHECK(topology::digest(on) != topology::digest(off));
    // Its cables and outputs stay on the card.
    DIRECTORY_CHECK(off.output_bindings == on.output_bindings);
}

void rebinding_changes_only_the_machine() {
    const topology::HardwareMap before = two_walls();
    topology::HardwareMap after = before;
    after.devices[0].machine_id = app::machine_id_of(spare_machine);
    DIRECTORY_CHECK(after.output_bindings == before.output_bindings);
    DIRECTORY_CHECK(after.links == before.links);
    DIRECTORY_CHECK(topology::digest(after) != topology::digest(before));
    // The spare now gets the card; the old machine stands by.
    DIRECTORY_CHECK(app::assign_render_node(after, spare_machine,
                                            net::no_requested_node_index)
                        .render_server == 10U);
    DIRECTORY_CHECK(!app::assign_render_node(after, wall_machine,
                                             net::no_requested_node_index)
                         .assigned());
}

void the_directory_answers_from_the_last_published_map() {
    app::RenderServerDirectory directory;
    const net::NodeAssignmentResolver resolve = directory.resolver();
    // Nothing published: an empty map, so only a request is answered.
    DIRECTORY_CHECK(!resolve(wall_machine, net::no_requested_node_index)
                         .assigned());
    DIRECTORY_CHECK(resolve(wall_machine, 3U).node_index == 3U);

    directory.publish(two_walls());
    DIRECTORY_CHECK(resolve(wall_machine, net::no_requested_node_index)
                        .render_server == 10U);

    topology::HardwareMap off = two_walls();
    off.devices[0].in_use = false;
    directory.publish(off);
    DIRECTORY_CHECK(!resolve(wall_machine, net::no_requested_node_index)
                         .assigned());
}

void a_machine_id_round_trips_as_32_hex_digits() {
    const topology::HardwareMachineId id = app::machine_id_of(wall_machine);
    const std::string text = topology::format_machine_id(id);
    DIRECTORY_CHECK(text == "11112222333344445555666677778888");
    DIRECTORY_CHECK(topology::parse_machine_id(text) == id);
    DIRECTORY_CHECK(topology::parse_machine_id(
                        "0a0b0c0d0e0f10111213141516171819") ==
                    app::machine_id_of(spare_machine));
    DIRECTORY_CHECK(!topology::parse_machine_id(
                         "00000000000000000000000000000000"));
    DIRECTORY_CHECK(!topology::parse_machine_id("1111222233334444"));
    DIRECTORY_CHECK(!topology::parse_machine_id(
                         "1111222233334444555566667777888G"));
}

void a_manual_address_wins_and_discovery_finds_the_rest() {
    topology::HardwareMap map = two_walls();
    map.control.base_port = 47'840U;
    map.control.authored = true;
    const std::array<topology::DiscoveredRenderMachine, 1U> found{{
        {app::machine_id_of(wall_machine), "10.0.0.7:47843"},
    }};
    DIRECTORY_CHECK(topology::lifecycle_endpoint_for(map, map.devices[0],
                                                     found) ==
                    std::optional<std::string>{"10.0.0.7:47843"});
    // Not heard by discovery, and no machine at all: no endpoint.
    DIRECTORY_CHECK(!topology::lifecycle_endpoint_for(map, map.devices[0]));
    DIRECTORY_CHECK(
        !topology::lifecycle_endpoint_for(map, map.devices[1], found));
    // A machine on another subnet keeps a manual address, with or without
    // its own port.
    map.devices[0].address = "192.168.20.5";
    DIRECTORY_CHECK(topology::lifecycle_endpoint_for(map, map.devices[0],
                                                     found) ==
                    std::optional<std::string>{"192.168.20.5:47840"});
    map.devices[0].address = "192.168.20.5:47851";
    DIRECTORY_CHECK(topology::lifecycle_endpoint_for(map, map.devices[0]) ==
                    std::optional<std::string>{"192.168.20.5:47851"});
    map.devices[0].address = "fe80::1";
    DIRECTORY_CHECK(topology::lifecycle_endpoint_for(map, map.devices[0]) ==
                    std::optional<std::string>{"[fe80::1]:47840"});
    map.devices[0].address = "[fe80::1]:47852";
    DIRECTORY_CHECK(topology::lifecycle_endpoint_for(map, map.devices[0]) ==
                    std::optional<std::string>{"[fe80::1]:47852"});
    map.devices[0].address = "10.0.0.1:0";
    DIRECTORY_CHECK(!topology::lifecycle_endpoint_for(map, map.devices[0]));
}

struct Case final {
    const char* name;
    void (*run)();
};

constexpr std::array<Case, 8U> cases{{
    {"a bound machine gets its card's id and slot",
     &a_bound_machine_gets_its_cards_id_and_slot},
    {"an unbound or switched-off machine stands by",
     &an_unbound_or_switched_off_machine_stands_by},
    {"a command-line request gets a free window only",
     &a_command_line_request_gets_a_free_window_only},
    {"switching a card off leaves the cluster and changes the digest",
     &switching_a_card_off_leaves_the_cluster_and_changes_the_digest},
    {"rebinding changes only the machine",
     &rebinding_changes_only_the_machine},
    {"the directory answers from the last published map",
     &the_directory_answers_from_the_last_published_map},
    {"a machine id round-trips as 32 hex digits",
     &a_machine_id_round_trips_as_32_hex_digits},
    {"a manual address wins and discovery finds the rest",
     &a_manual_address_wins_and_discovery_finds_the_rest},
}};

} // namespace

int main() {
    std::size_t failures{};
    for (const auto& test : cases) {
        try {
            test.run();
            std::cout << "[pass] " << test.name << '\n';
        } catch (const std::exception& error) {
            ++failures;
            std::cerr << "[fail] " << test.name << ": " << error.what()
                      << '\n';
        }
    }
    std::cout << cases.size() - failures << '/' << cases.size()
              << " tests passed\n";
    return failures == 0U ? 0 : 1;
}
