#include "playback.hpp"
#include "director_show_loop.hpp"
#include "render_node_exit.hpp"

#include "asset_activation.hpp"
#include "director_documents.hpp"
#include "output_deployment.hpp"
#include "output_frame_submission.hpp"
#include "output_playback_buffer.hpp"
#include "output_window_config.hpp"
#include "proxy_generation_service.hpp"
#include "system_hardware_probe.hpp"
#include "tracked_camera_bridge.hpp"

#include <mediaserver/assets/derivative.hpp>
#include <mediaserver/assets/derivative_cache.hpp>
#include <mediaserver/cmd/command.hpp>
#include <mediaserver/cmd/node_command_bus.hpp>
#include <mediaserver/compositor/compositor_graph.hpp>
#include <mediaserver/core/output_limits.hpp>
#include <mediaserver/doc/document.hpp>
#include <mediaserver/doc/ids.hpp>
#include <mediaserver/net/cluster_lifecycle.hpp>
#include <mediaserver/net/frame_commit_sink.hpp>
#include <mediaserver/net/node_session_service.hpp>
#include <mediaserver/net/session_protocol.hpp>
#include <mediaserver/output/feed_map.hpp>
#include <mediaserver/scene/canvas.hpp>
#include <mediaserver/scene/linked_publication.hpp>
#include <mediaserver/scene/scene.hpp>
#include <mediaserver/show/frame_boundary_driver.hpp>
#include <mediaserver/show/frame_root_mailbox.hpp>
#include <mediaserver/sync/sync_policy.hpp>
#include <mediaserver/topology/hardware_map.hpp>
#include <mediaserver/track/pose_channel.hpp>

#include "director_project_load.hpp"
#include <mediaserver/editor/live_data_panel.hpp>
#include <mediaserver/editor/mapping_panels.hpp>
#include <mediaserver/editor/source_replacement.hpp>
#include <mediaserver/editor/timeline_panel.hpp>
#include <mediaserver/editor/workspace_panels.hpp>
#include <mediaserver/persist/settings.hpp>
#include <mediaserver/ui/sdl_presenter.hpp>

#include <algorithm>
#include <array>
#include <iostream>
#include <limits>
#include <new>
#include <stdexcept>
#include <thread>
#include <variant>

namespace mediaserver::app {

bool window_output_available() noexcept {
    return true;
}

bool gpu_output_available() noexcept {
    return ui::gpu_output_available();
}

bool scene_output_available() noexcept {
    return ui::scene_output_available();
}

bool output_output_available() noexcept {
    return ui::output_output_available();
}

bool editor_available() noexcept {
    return editor::editor_available();
}

bool parse_frame_rate(std::string_view value, show::FrameRate &rate) noexcept {
    const auto separator = value.find('/');
    core::u64 numerator{};
    core::u64 denominator{1U};
    if (separator == std::string_view::npos) {
        if (!parse_u64(value, numerator)) {
            return false;
        }
    } else if (!parse_u64(value.substr(0U, separator), numerator) ||
               !parse_u64(value.substr(separator + 1U), denominator)) {
        return false;
    }

    if (numerator == 0U || numerator > show::max_rate_numerator ||
        denominator == 0U || denominator > show::max_rate_denominator) {
        return false;
    }
    rate = show::FrameRate{static_cast<core::u32>(numerator),
                           static_cast<core::u32>(denominator)};
    return true;
}

bool parse_show_range(std::string_view value, show::ShowFrame &first,
                      show::ShowFrame &last) noexcept {
    const auto separator = value.find(':');
    if (separator == std::string_view::npos) {
        return false;
    }
    core::u64 begin{};
    core::u64 end{};
    if (!parse_u64(value.substr(0U, separator), begin) ||
        !parse_u64(value.substr(separator + 1U), end) || end < begin ||
        end - begin == std::numeric_limits<core::u64>::max()) {
        return false;
    }
    first = show::ShowFrame{begin};
    last = show::ShowFrame{end};
    return true;
}

bool valid_playback_options(const PlaybackOptions &options) noexcept {
    return show::ShowClock::valid_configuration(clock_config(options)) &&
           options.surface_width != 0U && options.surface_height != 0U &&
           options.surface_width <= core::max_output_dimension &&
           options.surface_height <= core::max_output_dimension;
}

namespace {

// One output a node drives, and how it is doing.
struct NodeOutputPresenter final {
    DeployedOutput output;
    std::unique_ptr<show::Presenter> presenter;
    OutputFrameSubmission submission{};
    // This presenter's failure count when the node last looked, so a new
    // failure is attributed to the output that had it.
    core::u64 seen_failures{};
};

// The worst state across this process's outputs. A group is only joined
// when every one of its members is, so any output that is not joined
// decides the report; the ordering below is by how badly it fails.
[[nodiscard]] net::RuntimeBarrierState
aggregate_barrier(net::RuntimeBarrierState current,
                  show::PresenterBarrierState observed) noexcept {
    const auto mapped = [observed]() noexcept {
        switch (observed) {
        case show::PresenterBarrierState::Unknown:
            return net::RuntimeBarrierState::Unknown;
        case show::PresenterBarrierState::Unsupported:
            return net::RuntimeBarrierState::Unsupported;
        case show::PresenterBarrierState::NotJoined:
            return net::RuntimeBarrierState::NotJoined;
        case show::PresenterBarrierState::Joining:
            return net::RuntimeBarrierState::Joining;
        case show::PresenterBarrierState::Joined:
            return net::RuntimeBarrierState::Joined;
        case show::PresenterBarrierState::Left:
            return net::RuntimeBarrierState::Left;
        case show::PresenterBarrierState::Failed:
            return net::RuntimeBarrierState::Failed;
        }
        return net::RuntimeBarrierState::Unknown;
    }();
    const auto severity =
        [](net::RuntimeBarrierState state) noexcept -> int {
        switch (state) {
        case net::RuntimeBarrierState::Failed:
            return 6;
        case net::RuntimeBarrierState::Left:
            return 5;
        case net::RuntimeBarrierState::Unsupported:
            return 4;
        case net::RuntimeBarrierState::NotJoined:
            return 3;
        case net::RuntimeBarrierState::Joining:
            return 2;
        case net::RuntimeBarrierState::Unknown:
            return 1;
        case net::RuntimeBarrierState::Joined:
            return 0;
        }
        return 1;
    };
    return severity(mapped) > severity(current) ? mapped : current;
}

[[nodiscard]] net::RuntimeReferenceClockState
runtime_reference_state(show::VideoReferenceState state) noexcept {
    switch (state) {
    case show::VideoReferenceState::Unsupported:
        return net::RuntimeReferenceClockState::Unsupported;
    case show::VideoReferenceState::Waiting:
        return net::RuntimeReferenceClockState::Waiting;
    case show::VideoReferenceState::Locked:
        return net::RuntimeReferenceClockState::Locked;
    case show::VideoReferenceState::Lost:
        return net::RuntimeReferenceClockState::Lost;
    case show::VideoReferenceState::Failed:
        return net::RuntimeReferenceClockState::Failed;
    case show::VideoReferenceState::Unknown:
        return net::RuntimeReferenceClockState::Unknown;
    }
    return net::RuntimeReferenceClockState::Unknown;
}

// What the node presents through: its output windows and the deployment
// that placed them.
struct NodeOutputs final {
    PresenterWindowSettings active_presenter_settings;
    std::vector<NodeOutputPresenter> output_presenters;
    OutputDeployment active_deployment{};
};

// What the node tells the Director it has adopted: whether its outputs,
// feed bindings, assets and proxies are in force, and the media it can
// decode.
struct NodeAdoption final {
    bool node_deployment_runtime_ready = true;
    // Reported separately from readiness so the Director can say which
    // physical thing failed instead of inferring "not ready yet" from a
    // process that has no presenters to report a renderer for.
    net::RuntimeOutputDeploymentState node_output_deployment{};
    bool node_feed_bindings_runtime_ready = true;
    bool node_asset_runtime_ready = false;
    bool node_proxy_runtime_ready = true;
    std::array<net::RuntimeMediaAssetStatus, net::max_runtime_media_assets>
        node_media_status{};
    std::size_t node_media_status_count{};
    Clock::time_point next_node_media_status_refresh{
        Clock::time_point::min()};
};

// The working-proxy services and the decode-support check behind every
// output.
struct NodeProxies final {
    std::unique_ptr<server::ProxyGenerationService> node_proxy_artifacts{};
    std::unique_ptr<ProxyGenerationWorker> node_proxy_generator{};
    MediaDecodeSupportWorker node_decode_support{};
    // Holds a plain pointer to node_proxy_artifacts, which is built before
    // it and outlives it.
    ProxyPlaybackService node_proxy_playback;
    std::vector<ProxyPlacementObservation> node_proxy_observations{};
};

// The committed frame stream: the pacer and its mailbox, the frame being
// presented, the frame the outputs draw from the playback buffer, and the
// loop's own counters.
struct NodeStream final {
    // The node clock is a pacer, not the transport: it decides when a
    // boundary occurs, while what is presented comes from the committed
    // document.
    show::FrameBoundaryDriver driver;
    show::RootRetirementRing retired;
    core::u64 interval{};
    show::PublishedFrame presented{};
    core::u64 boundaries = 0U;
    core::u64 presented_frames = 0U;
    core::u64 since_status = 0U;
    show::FrameCommitOutcome last_outcome = show::FrameCommitOutcome::Idle;
    bool closed = false;
    bool node_checkpoint_waiting = false;
    OutputPlaybackBuffer output_playback_buffer;
    net::RuntimePlayhead published_playhead{};
    show::FrameWaiter frame_waiter{};
    show::BoundaryLateness boundary_lateness{};
    core::u64 pacer_restarts = 0U;
};

// The pose channel for this node, and the laser pointer.
//
// Fed from the session, never from a socket: there is no tracker here, and
// that is structural rather than incidental. A frame with no pose holds the
// previous one - every node holds the same one, so the wall stays whole - and
// never extrapolates, because two nodes guessing would guess differently.
struct NodePoses final {
    TrackedCameraChannels node_pose_channels{};
    // The operator's laser pointer, each picture held until the frame the
    // Director stamped it for, so every node changes it on the same frame.
    show::PointerOverlayChannel node_pointer{};
    // The Director's pose-stream ordinal this node last saw, and how many it
    // never saw at all. A gap is a pose that was replaced in this node's
    // mailbox before the session drained it: not a fault, but it means this
    // node's plate is running behind its neighbours', and nothing else on
    // either end can tell.
    core::u64 node_last_pose_sequence = 0U;
    core::u64 node_missed_poses = 0U;
    net::RuntimeTracking node_tracking{};
    net::RuntimeTracking published_tracking{};
};

// 3D scene state, used only when the presenter renders scenes. The model is
// reset when the committed document changes and evaluated every frame, so a
// playing show re-parses nothing and two nodes evaluate byte-identical scenes
// from the same show frame.
struct NodeModels final {
    scene::SceneModel scene_model{};
    core::u64 scene_version = 0U;
    bool scene_loaded = false;
    compositor::CompositorModel compositor_model{};
    core::u64 compositor_version = 0U;
    bool compositor_loaded = false;
    // Feed-map state, used only on the output path. Reset on a document
    // change like the scene, and evaluated the same way, so two nodes derive
    // the same map from the same committed revision.
    output::FeedMapModel feed_model{};
    core::u64 feed_version = 0U;
    bool feed_loaded = false;
};

// The assets the committed document needs and whether this machine can open
// them.
struct NodeAssets final {
    assets::AssetModel node_asset_model{};
    assets::AssetRegistry node_asset_registry{};
    core::u64 node_asset_version = 0U;
    core::u64 node_asset_registry_digest = 0U;
    core::u64 node_asset_manifest_digest = 0U;
    bool node_assets_loaded = false;
    // Whether this machine can open what the show needs is asked on a thread
    // of its own: the present loop hands the manifest over and adopts the
    // answer on the frame that finds it, and never waits on a disk or a file
    // server. It is asked when the manifest changes and when the operator
    // presses RESCAN, and at no other time.
    ProjectAssetReadiness node_asset_check{};
    // A function and not a self-referencing member: in NodePlayback's
    // aggregate initialisation MSVC bound such a reference against
    // NodePlayback's address instead of this struct's, and the node crashed
    // reading the vector it found there.
    [[nodiscard]] const ProjectAssetAvailability &
    node_asset_availability() const noexcept {
        return node_asset_check.availability();
    }
    // The RESCAN generation last seen in the committed document.
    std::optional<core::u64> node_asset_refresh_generation{};
    core::AssetCommit node_asset_commit{};
};

// Output-window placement is authored in the replicated Hardware Mapping
// document. It is evaluated on version changes and only rebuilds the
// presenter when the effective settings for this exact node index change.
struct NodeHardware final {
    topology::HardwareMapModel node_hardware_model{};
    core::u64 node_hardware_version{};
    bool node_hardware_loaded{};
    topology::HardwareMap node_hardware{};
    SystemHardwareProbe local_hardware_probe{};
    core::u64 local_inventory_generation{};
    Clock::time_point next_inventory_check{Clock::time_point::min()};
};

// Physical synchronization: the project-wide policy and what the outputs
// report against it. The policy is replicated document state like everything
// else, so a node adopts a changed policy at a frame boundary rather than
// being told out of band.
struct NodeSync final {
    sync::SyncPolicyModel node_sync_model{};
    core::u64 node_sync_version{};
    bool node_sync_loaded{};
    sync::SyncPolicy node_sync_policy{};
    show::PresenterSyncRequest node_sync_request{};
    bool node_sync_request_pending{true};
    net::RuntimeOutputSync node_output_sync{};
    net::RuntimeOutputSync published_output_sync{};
    // Boundaries where the group late-frame policy repeated the previous
    // complete frame instead of advancing part of a wall.
    core::u64 policy_held_boundaries{};
    core::u64 late_boundaries{};
    core::u64 missed_boundaries{};
    // Transitions out of an aggregate Joined state observed here. Kept apart
    // from the presenter leave counts, which are already cumulative totals:
    // folding the two into one running sum would count each loss again on
    // every refresh.
    core::u64 barrier_loss_transitions{};
    show::VideoReferenceSample latest_video_reference{};
    // The picture is being held because the reference the sync policy asks
    // for is not supplying frames.
    bool node_reference_hold{};
    core::u64 present_failures = 0U;
    // The latest failed frame's cause, reported to the Director so the
    // Output Monitor can say why this node is holding its picture.
    core::PresentFailure node_present_failure{};
};

// The renderer the outputs agree on, and the linked-publication check.
struct NodeRenderer final {
    render::RenderConformanceService node_conformance{};
    render::PublicationVerification node_publication_verification{};
    net::RuntimeRendererReadiness node_renderer_readiness{};
    net::RuntimeRendererReadiness published_renderer_readiness{};
};

// Values one iteration of the node loop derives and several stages read.
struct NodeTick final {
    Clock::time_point now{};
    show::FrameBoundaryReport report{};
    // The sync policy asks for an external reference and it is not
    // supplying frames.
    bool reference_hold{};
    bool paced_by_reference{};
    // The loop wakes more often than the show rate, so frame accounting
    // only counts on an actual boundary.
    bool at_boundary{};
    std::size_t skipped = 0U;
    core::u64 asset_frame{};
    std::optional<show::TransportAnchor> transport;
    show::TestPatternInput input{};
    // A Loop cue's crossfade, from the same anchor as the position.
    std::optional<show::TransportBlend> loop_blend;
    bool render_output{};
    bool render_scene{};
    scene::Scene scene_frame;
    core::u64 authored_scene_digest{};
    scene::Scene transition_from_frame;
    scene::Scene transition_to_frame;
    // Compositor graphs are scene-scoped, so a dissolve mixes two pictures
    // that were each composited through their own graph.
    compositor::CompositorGraph compositor_graph;
    compositor::CompositorGraph transition_from_graph;
    compositor::CompositorGraph transition_to_graph;
    show::SwitcherProgress switcher_progress{};
    output::FeedMap feed_map;
    show::PresenterStatus status{show::PresenterStatus::Skipped};
    bool output_frame_attempted{};
    bool output_frame_complete{};
};

// How a wake of the node loop's pacer went.
enum class NodePace : core::u8 {
    Ready,
    // The pacer was re-anchored after a stall; wake again.
    Again,
    Failed,
};

// A render node's frame loop: the state it keeps across boundaries, in the
// order it is built and torn down, and the stages each wake runs through.
struct NodePlayback final {
    net::NodeSessionService &service;
    const PlaybackOptions &options;
    const volatile std::sig_atomic_t &stop_requested;
    // When the Director's answer is next compared with the card this process
    // opened its outputs for. Once a second: a rebinding is an operator edit,
    // and the Director only notices it on a heartbeat anyway.
    std::chrono::steady_clock::time_point next_assignment_check{};

    NodeOutputs outputs;
    NodeAdoption adoption_state;
    NodeProxies proxies;
    NodeStream stream;
    NodePoses poses{};
    NodeModels models{};
    NodeAssets asset_state{};
    NodeHardware hardware_state{};
    NodeSync sync_state{};
    NodeRenderer renderer_state{};

    // Runs until stopped, closed or out of run frames; returns the exit
    // code.
    [[nodiscard]] int run();

    // Each wake, in order.
    [[nodiscard]] NodePace pace(NodeTick &tick);
    void follow_reference_hold(NodeTick &tick);
    void adopt_committed_frame(NodeTick &tick);
    [[nodiscard]] PhaseExit follow_sync_policy(NodeTick &tick);
    void follow_hardware_map(NodeTick &tick);
    void redeploy_outputs(OutputDeployment wanted);
    void update_launch_window();
    [[nodiscard]] PhaseExit derive_frame_input(NodeTick &tick);
    void receive_poses_and_pointer(NodeTick &tick);
    void track_assets(NodeTick &tick);
    void evaluate_scene(NodeTick &tick);
    void present_frame(NodeTick &tick);
    void account_present_status(NodeTick &tick);
    void report_frame(NodeTick &tick);
    void print_status(NodeTick &tick);
    void wait_for_next_wake(NodeTick &tick);
    void report_stopping();

    // What the node publishes to the Director.
    void publish_runtime_adoption() noexcept;
    [[nodiscard]] show::VideoReferenceSample read_video_reference() noexcept;
    void refresh_output_sync() noexcept;
    void publish_output_sync(bool force) noexcept;
    void refresh_tracking() noexcept;
    void publish_tracking(bool force) noexcept;
    void publish_renderer_readiness(bool force) noexcept;
    void apply_sync_policy() noexcept;
};

void NodePlayback::publish_runtime_adoption() noexcept {
    try {
        net::RuntimeAssetAdoption adoption{
            asset_state.node_asset_manifest_digest,
            adoption_state.node_asset_runtime_ready && adoption_state.node_proxy_runtime_ready &&
                adoption_state.node_deployment_runtime_ready &&
                adoption_state.node_feed_bindings_runtime_ready};
        adoption.deployment = adoption_state.node_output_deployment;
        adoption.media_assets.assign(
            adoption_state.node_media_status.begin(),
            adoption_state.node_media_status.begin() +
                static_cast<std::ptrdiff_t>(adoption_state.node_media_status_count));
        service.publish_runtime_asset_adoption(std::move(adoption));
    } catch (const std::bad_alloc &) {
    }
}

show::VideoReferenceSample NodePlayback::read_video_reference() noexcept {
    show::VideoReferenceSample result{};
    bool have_output = false;
    bool locked_counter_seen = false;
    core::u32 locked_counter{};
    bool counter_disagreement = false;
    const auto map = [](show::PresenterVideoReference observed) noexcept {
        show::VideoReferenceSample mapped{};
        mapped.frame_counter = observed.frame_counter;
        switch (observed.state) {
        case show::PresenterVideoReferenceState::Unsupported:
            mapped.state = show::VideoReferenceState::Unsupported;
            break;
        case show::PresenterVideoReferenceState::Waiting:
            mapped.state = show::VideoReferenceState::Waiting;
            break;
        case show::PresenterVideoReferenceState::Locked:
            mapped.state = show::VideoReferenceState::Locked;
            break;
        case show::PresenterVideoReferenceState::Lost:
            mapped.state = show::VideoReferenceState::Lost;
            break;
        case show::PresenterVideoReferenceState::Failed:
            mapped.state = show::VideoReferenceState::Failed;
            break;
        case show::PresenterVideoReferenceState::Unknown:
            mapped.state = show::VideoReferenceState::Unknown;
            break;
        }
        return mapped;
    };
    const auto severity = [](show::VideoReferenceState state)
        noexcept -> int {
        switch (state) {
        case show::VideoReferenceState::Failed:
            return 5;
        case show::VideoReferenceState::Lost:
            return 4;
        case show::VideoReferenceState::Unsupported:
            return 3;
        case show::VideoReferenceState::Waiting:
            return 2;
        case show::VideoReferenceState::Unknown:
            return 1;
        case show::VideoReferenceState::Locked:
            return 0;
        }
        return 1;
    };
    for (const NodeOutputPresenter& slot : outputs.output_presenters) {
        const show::VideoReferenceSample observed =
            map(slot.presenter->video_reference());
        if (observed.state == show::VideoReferenceState::Locked) {
            if (!locked_counter_seen) {
                locked_counter_seen = true;
                locked_counter = observed.frame_counter;
            } else {
                // The reads are sequential and can straddle one hardware
                // edge. More than that one-frame ambiguity is not a
                // common source, so do not pick one and let the other
                // free-run: the show clock must hold.
                const core::u32 delta =
                    observed.frame_counter - locked_counter;
                if (delta != 0U && delta != 1U &&
                    delta != std::numeric_limits<core::u32>::max()) {
                    counter_disagreement = true;
                }
            }
        }
        if (!have_output || severity(observed.state) > severity(result.state)) {
            have_output = true;
            result = observed;
        }
    }
    if (counter_disagreement) {
        return show::VideoReferenceSample{
            show::VideoReferenceState::Lost, 0U};
    }
    return result;
}

void NodePlayback::refresh_output_sync() noexcept {
    const auto previous = sync_state.node_output_sync.barrier;
    net::RuntimeOutputSync sync{};
    sync.barrier = net::RuntimeBarrierState::Joined;
    sync.group = sync_state.node_sync_policy.group;
    sync.barrier_id = sync_state.node_sync_policy.barrier;
    sync.expected_outputs =
        static_cast<core::u32>(outputs.output_presenters.size());
    sync.reference_clock = runtime_reference_state(sync_state.latest_video_reference.state);
    sync.reference_frame_counter = sync_state.latest_video_reference.frame_counter;
    if (outputs.output_presenters.empty()) {
        sync.barrier = net::RuntimeBarrierState::Unknown;
    }
    for (const NodeOutputPresenter &slot : outputs.output_presenters) {
        const show::PresenterSyncReport report =
            slot.presenter->sync_report();
        sync.barrier = aggregate_barrier(sync.barrier, report.barrier);
        if (report.barrier == show::PresenterBarrierState::Joined) {
            ++sync.joined_outputs;
        }
        if (report.presents != 0U &&
            report.presents_in_sync < report.presents) {
            sync.barrier = aggregate_barrier(
                sync.barrier, show::PresenterBarrierState::Left);
        }
        sync.barrier_presents += report.presents;
        sync.barrier_presents_in_sync += report.presents_in_sync;
        sync.barrier_flips_in_sync += report.flips_in_sync;
        sync.repeated_frames += report.repeated;
        sync.loss_of_sync_events += report.leave_events;
    }
    sync.presented_frames = stream.presented_frames;
    sync.missed_frames = sync_state.missed_boundaries;
    sync.late_frames = sync_state.late_boundaries;
    sync.held_frames = sync_state.policy_held_boundaries;
    sync.present_failure = sync_state.node_present_failure;
    if (previous == net::RuntimeBarrierState::Joined &&
        sync.barrier != net::RuntimeBarrierState::Joined) {
        ++sync_state.barrier_loss_transitions;
    }
    sync.loss_of_sync_events += sync_state.barrier_loss_transitions;
    sync_state.node_output_sync = sync;
}

void NodePlayback::publish_output_sync(bool force) noexcept {
    refresh_output_sync();
    // Publishing takes the session resource lock, so the per-frame path
    // only does it when the state an operator acts on actually changed.
    const bool changed =
        sync_state.node_output_sync.barrier != sync_state.published_output_sync.barrier ||
        sync_state.node_output_sync.group != sync_state.published_output_sync.group ||
        sync_state.node_output_sync.barrier_id != sync_state.published_output_sync.barrier_id ||
        sync_state.node_output_sync.joined_outputs !=
            sync_state.published_output_sync.joined_outputs ||
        sync_state.node_output_sync.expected_outputs !=
            sync_state.published_output_sync.expected_outputs ||
        sync_state.node_output_sync.loss_of_sync_events !=
            sync_state.published_output_sync.loss_of_sync_events ||
        sync_state.node_output_sync.barrier_presents !=
            sync_state.published_output_sync.barrier_presents ||
        sync_state.node_output_sync.barrier_presents_in_sync !=
            sync_state.published_output_sync.barrier_presents_in_sync ||
        sync_state.node_output_sync.reference_clock !=
            sync_state.published_output_sync.reference_clock ||
        // A node starting or stopping failing, or failing differently,
        // is told at once; the running count rides the status cadence.
        sync_state.node_output_sync.present_failure.ongoing !=
            sync_state.published_output_sync.present_failure.ongoing ||
        sync_state.node_output_sync.present_failure.step !=
            sync_state.published_output_sync.present_failure.step ||
        sync_state.node_output_sync.present_failure.refusal !=
            sync_state.published_output_sync.present_failure.refusal ||
        sync_state.node_output_sync.present_failure.map_node !=
            sync_state.published_output_sync.present_failure.map_node;
    if (!force && !changed) {
        return;
    }
    sync_state.published_output_sync = sync_state.node_output_sync;
    service.publish_runtime_output_sync(sync_state.node_output_sync);
}

// What this node is doing with the poses it was sent, gathered from the
// three places that actually know: the receive path's sequence tracking,
// the pose channels that answer each frame, and the presenters that draw
// the plate. Assembled here rather than counted separately, so the report
// cannot drift from what the node did.
void NodePlayback::refresh_tracking() noexcept {
    net::RuntimeTracking tracking{};
    tracking.pose_sequence = poses.node_last_pose_sequence;
    tracking.poses_missed = poses.node_missed_poses;
    tracking.poses_coalesced = service.tracked_poses_coalesced();
    for (const TrackedCameraChannels::Entry &entry :
         poses.node_pose_channels.entries()) {
        const track::PoseChannelCounters &counters =
            entry.channel.counters();
        tracking.poses_applied += counters.exact_frames;
        tracking.held_frames += counters.held_frames;
    }
    for (const NodeOutputPresenter &slot : outputs.output_presenters) {
        const show::PresenterPlateStats plates = slot.presenter->plates();
        tracking.plates_drawn += plates.drawn;
        tracking.plates_skipped += plates.skipped;
        tracking.plate_refusals += plates.refusals;
    }
    poses.node_tracking = tracking;
}

void NodePlayback::publish_tracking(bool force) noexcept {
    refresh_tracking();
    if (!force && poses.node_tracking == poses.published_tracking) {
        return;
    }
    poses.published_tracking = poses.node_tracking;
    service.publish_runtime_tracking(poses.node_tracking);
}

void NodePlayback::publish_renderer_readiness(bool force) noexcept {
    net::RuntimeRendererReadiness aggregate{};
    bool first = true;
    for (const NodeOutputPresenter &slot : outputs.output_presenters) {
        const net::RuntimeRendererReadiness observed =
            runtime_renderer_readiness(
                slot.presenter->renderer_readiness());
        if (first) {
            aggregate = observed;
            first = false;
        } else {
            auto profile = observed;
            profile.assets = aggregate.assets;
            profile.timing = aggregate.timing;
            profile.temporal_restarts = aggregate.temporal_restarts;
            profile.temporal_restart_frame = aggregate.temporal_restart_frame;
            if (profile != aggregate) {
                aggregate = {};
                break;
            }
            const bool all_timed = aggregate.timing.sequence != 0U && observed.timing.sequence != 0U;
            const bool all_current = aggregate.timing.profile_digest == aggregate.profile_digest
                && observed.timing.profile_digest == aggregate.profile_digest;
            const bool all_gpu = aggregate.timing.gpu_valid && observed.timing.gpu_valid;
            const auto cpu_max = std::max(aggregate.timing.cpu_record_ns, observed.timing.cpu_record_ns);
            if (observed.timing.gpu_ns > aggregate.timing.gpu_ns) aggregate.timing = observed.timing;
            aggregate.timing.cpu_record_ns = cpu_max;
            if (!all_timed) aggregate.timing.sequence = 0U;
            if (!all_current) aggregate.timing.profile_digest = 0U;
            aggregate.timing.gpu_valid = all_gpu;
            aggregate.temporal_restarts = std::max(aggregate.temporal_restarts, observed.temporal_restarts);
            aggregate.temporal_restart_frame = std::max(aggregate.temporal_restart_frame, observed.temporal_restart_frame);
            if (aggregate.conformance.adapter != observed.conformance.adapter)
                aggregate.conformance.adapter = {};
            aggregate.assets.ready = aggregate.assets.ready && observed.assets.ready &&
                aggregate.assets.digest == observed.assets.digest;
            aggregate.assets.visible_commit = aggregate.assets.visible_commit == observed.assets.visible_commit
                ? aggregate.assets.visible_commit : 0;
        }
    }
    if (aggregate.selected == net::RuntimeRendererBackend::Advanced) {
        const auto adapter = aggregate.conformance.adapter;
        renderer_state.node_conformance.poll(adapter, service.conformance_request(), aggregate.conformance);
    }
    renderer_state.node_renderer_readiness = aggregate;
    if (!force && renderer_state.node_renderer_readiness ==
                      renderer_state.published_renderer_readiness) {
        return;
    }
    renderer_state.published_renderer_readiness = renderer_state.node_renderer_readiness;
    service.publish_runtime_renderer_readiness(renderer_state.node_renderer_readiness);
}

void NodePlayback::apply_sync_policy() noexcept {
    sync_state.node_sync_request = show::PresenterSyncRequest{
        sync_state.node_sync_policy.requires_physical_sync(), sync_state.node_sync_policy.group,
        sync_state.node_sync_policy.barrier};
    for (NodeOutputPresenter &slot : outputs.output_presenters) {
        static_cast<void>(slot.presenter->apply_sync(sync_state.node_sync_request));
    }
    sync_state.node_sync_request_pending = false;
    publish_output_sync(true);
}

int NodePlayback::run() {
    while (stop_requested == 0 && !stream.closed) {
        NodeTick tick{};
        switch (pace(tick)) {
        case NodePace::Ready:
            break;
        case NodePace::Again:
            continue;
        case NodePace::Failed:
            return 1;
        }
        if (!service.running()) {
            const auto session_status = service.snapshot();
            if (session_status.state == net::NodeSessionServiceState::Faulted) {
                std::cerr << "node session faulted (reason "
                          << static_cast<unsigned>(session_status.last_failure)
                          << "); stopping the render process so Output Monitor "
                             "can report and restart it\n";
                return 1;
            }
        }
        if (const auto now = std::chrono::steady_clock::now();
            now >= next_assignment_check) {
            next_assignment_check = now + std::chrono::seconds{1};
            const net::NodeAssignment assignment = service.snapshot().assignment;
            // Standing by, or a different card: this machine was dragged to
            // another card or its card was switched off. The process leaves
            // so its agent starts a fresh one, which stands by or opens the
            // outputs of the card it is now bound to.
            if (!assignment.assigned() ||
                assignment.render_server != options.render_server ||
                assignment.node_index != options.node_index) {
                std::cerr << "node " << options.node_index
                          << ": the Director "
                          << (assignment.assigned()
                                  ? "assigned this machine a different card"
                                  : "put this machine on standby")
                          << "; restarting the render process to rejoin\n";
                return render_node_rejoin_exit_code;
            }
        }
        follow_reference_hold(tick);
        adopt_committed_frame(tick);
        if (const PhaseExit exit = follow_sync_policy(tick)) {
            return *exit;
        }
        follow_hardware_map(tick);
        if (const PhaseExit exit = derive_frame_input(tick)) {
            return *exit;
        }
        receive_poses_and_pointer(tick);
        track_assets(tick);
        evaluate_scene(tick);
        present_frame(tick);
        account_present_status(tick);
        report_frame(tick);
        print_status(tick);

        // Off-boundary housekeeping: this is the only place a superseded trie
        // is actually released.
        static_cast<void>(stream.retired.drain());

        if (options.run_frames != 0U && stream.boundaries >= options.run_frames) {
            break;
        }
        wait_for_next_wake(tick);
    }
    report_stopping();
    return 0;
}

NodePace NodePlayback::pace(NodeTick &tick) {
    tick.now = Clock::now();
    stream.boundary_lateness.observe(tick.now);
    if (stream.driver.config().timing_authority ==
        show::FrameBoundaryDriverConfig::TimingAuthority::VideoReference) {
        sync_state.latest_video_reference = read_video_reference();
    } else {
        sync_state.latest_video_reference = {};
    }
    auto ticked =
        stream.driver.config().timing_authority ==
                show::FrameBoundaryDriverConfig::TimingAuthority::VideoReference
            ? stream.driver.tick_from_video_reference(tick.now, sync_state.latest_video_reference)
            : stream.driver.tick(tick.now);
    if (!ticked) {
        // A stall long enough to invalidate the pacer is a local timing
        // fault, never a reason to present unapproved state. Re-anchor and
        // keep holding whatever the Director last approved.
        if (ticked.error() == show::ShowClockError::TimeOverflow) {
            static_cast<void>(stream.driver.seek(stream.driver.clock().frame(), tick.now));
            return NodePace::Again;
        }
        std::cerr << "node frame pacer refused a time observation (code "
                  << static_cast<unsigned>(ticked.error()) << ")\n";
        return NodePace::Failed;
    }

    tick.report = std::move(ticked).value();
    // Nothing on a node pauses its pacer, and everything below is gated on
    // the boundaries it reports: commits, acknowledgements, checkpoint
    // adoption and the status line. A pacer found stopped is therefore
    // restarted and reported, never left to go quiet. Its frame number
    // means nothing here, so it is rewound to keep it clear of its end.
    // Restarting also gives the wait at the bottom of this loop a future
    // boundary again; a stopped pacer's hint is a time already past, which
    // would spin a core.
    if (stream.driver.clock().state() != show::TransportState::Playing) {
        const auto parked_at = stream.driver.clock().frame().value();
        const bool restarted =
            stream.driver.seek(stream.driver.clock().config().first_frame, tick.now)
                .has_value() &&
            stream.driver.play(tick.now).has_value();
        if (stream.pacer_restarts++ == 0U) {
            std::cerr << "node frame pacer stopped at its frame "
                      << parked_at
                      << (restarted ? "; restarted it\n"
                                    : "; could not restart it\n");
        }
    }
    return NodePace::Ready;
}

void NodePlayback::follow_reference_hold(NodeTick &tick) {
    // The sync policy asks for an external reference and it is not
    // supplying frames. The boundaries in this report came from the system
    // clock, so everything below still runs - this node commits,
    // acknowledges, adopts checkpoints, follows the document and reports -
    // and the one thing withheld is a new picture. That is what lets the
    // edit that relaxes the policy, or redeploys an output, reach a node
    // whose reference has gone.
    tick.reference_hold = tick.report.unreferenced;
    tick.paced_by_reference =
        stream.driver.config().timing_authority ==
        show::FrameBoundaryDriverConfig::TimingAuthority::VideoReference;
    if (tick.paced_by_reference) {
        // What the driver made of the reading, not the reading itself: a
        // source that answers with a counter that stopped is not locked.
        sync_state.latest_video_reference.state = tick.report.reference;
    }
    if (tick.reference_hold != sync_state.node_reference_hold) {
        sync_state.node_reference_hold = tick.reference_hold;
        // One line per change, and the Director is told at once.
        std::cerr << "node " << options.node_index;
        if (tick.reference_hold) {
            std::cerr << " is holding its picture: video reference "
                      << video_reference_label(tick.report.reference);
        } else if (tick.paced_by_reference) {
            std::cerr << " is drawing again: video reference "
                      << video_reference_label(tick.report.reference);
        } else {
            std::cerr << " is drawing again: the sync policy no longer "
                         "asks for a video reference";
        }
        std::cerr << '\n';
        if (!tick.reference_hold) {
            // No output frame completed during the hold, so the playback
            // buffer's cursor stood still while the control stream ran
            // on. Left alone it would walk forward from there at normal
            // speed and this node would draw that far behind its
            // neighbours from now on. It starts again at its ordinary
            // headroom, as it does for a new document stream.
            stream.output_playback_buffer = OutputPlaybackBuffer{
                options.active_preferences.output_buffer_frames};
        }
        publish_output_sync(false);
    }
    stream.boundaries += tick.report.boundaries;
    stream.last_outcome = tick.report.last_outcome;
    // The loop wakes more often than the show rate so shutdown stays
    // responsive, so frame accounting only counts on an actual boundary.
    // Counting per iteration would report thousands of missed frames a
    // second on a perfectly healthy node.
    tick.at_boundary = tick.report.boundaries != 0U;
    // More than one boundary crossed by a single wake-up means this
    // process missed a raster deadline it should have hit. That is the
    // one late-frame signal available without a scan-out timestamp, and
    // it is reported as such rather than being folded into "held".
    if (tick.report.boundaries > 1U) {
        sync_state.late_boundaries += tick.report.boundaries - 1U;
    }
}

void NodePlayback::adopt_committed_frame(NodeTick &tick) {
    show::PublishedFrame incoming{};
    if (tick.report.checkpoint_activated) {
        stream.node_checkpoint_waiting = true;
        // A checkpoint can rewind the stream. If this tick published no
        // new approved frame, the mailbox contains only the old stream.
        // Retire it while the connector keeps its last complete image.
        if (tick.report.published == 0U &&
            stream.driver.mailbox().consume_latest(incoming, tick.skipped, &stream.retired)) {
            static_cast<void>(stream.retired.retire(std::move(incoming.root)));
            incoming = {};
        }
    }
    // Only a cabled Render Server the Hardware Map lists is in the
    // Director's asset cohort. Any other output is never sent a retry, so
    // it holds no activation: it shows a set as soon as its own renderer
    // has it.
    //
    // Nor is one held while the picture is held for the reference: the
    // renderer reveals a set by drawing it, so a retained activation
    // would never be let go, and this node would stop reading the very
    // frames that could end the hold.
    tick.asset_frame =
        !stream.node_checkpoint_waiting && !tick.reference_hold &&
                outputs.active_deployment.render_server != doc::NodeId{}
            ? held_asset_activation(renderer_state.node_renderer_readiness.assets,
                                    asset_state.node_asset_commit,
                                    stream.presented.control_frame.value(),
                                    show::read_transport(stream.presented.root))
            : 0U;
    const bool retain_activation =
        tick.asset_frame != 0 && tick.asset_frame == stream.presented.control_frame.value();
    if (!retain_activation &&
        stream.driver.mailbox().consume_latest(incoming, tick.skipped, &stream.retired,
                                        cmd::FrameNumber{tick.asset_frame})) {
        if (stream.node_checkpoint_waiting ||
            (incoming.version == stream.presented.version &&
             !incoming.root.same_snapshot(stream.presented.root))) {
            // Versions are local to a document stream. A replacement
            // root can reuse the same number with different content.
            models.scene_loaded = models.compositor_loaded = models.feed_loaded = false;
            asset_state.node_assets_loaded = hardware_state.node_hardware_loaded = sync_state.node_sync_loaded = false;
            poses.node_pose_channels.reset();
            poses.node_last_pose_sequence = 0U;
            poses.node_pointer.clear();
            stream.output_playback_buffer = OutputPlaybackBuffer{
                options.active_preferences.output_buffer_frames};
            for (NodeOutputPresenter &slot : outputs.output_presenters) {
                slot.submission.reset();
                slot.presenter->begin_document_stream();
                slot.presenter->set_pointer_overlay(nullptr);
            }
        }
        stream.node_checkpoint_waiting = false;
        // The outgoing root is parked rather than released here; the ring
        // is drained below, away from the boundary.
        static_cast<void>(stream.retired.retire(std::move(stream.presented.root)));
        stream.presented = std::move(incoming);
        // A frame followed while the picture is held never reached an
        // output, so it is not counted as presented.
        if (!tick.reference_hold) {
            ++stream.presented_frames;
        }
    }
}

PhaseExit NodePlayback::follow_sync_policy(NodeTick &tick) {
    if (!sync_state.node_sync_loaded ||
        stream.presented.version.value() != sync_state.node_sync_version) {
        sync_state.node_sync_model.reset(stream.presented.root);
        sync_state.node_sync_version = stream.presented.version.value();
        sync_state.node_sync_loaded = true;
        const sync::SyncPolicy updated = sync_state.node_sync_model.evaluate();
        if (updated != sync_state.node_sync_policy) {
            sync_state.node_sync_policy = updated;
            sync_state.node_sync_request_pending = true;
            const auto authority =
                sync_state.node_sync_policy.requires_external_reference()
                ? show::FrameBoundaryDriverConfig::TimingAuthority::
                      VideoReference
                : show::FrameBoundaryDriverConfig::TimingAuthority::
                      SystemClock;
            auto changed = stream.driver.set_timing_authority(authority, tick.now);
            if (!changed) {
                std::cerr << "could not switch node timing authority "
                          << "(code "
                          << static_cast<unsigned>(changed.error())
                          << ")\n";
                return 1;
            }
        }
    }
    return std::nullopt;
}

void NodePlayback::follow_hardware_map(NodeTick &tick) {
    const bool hardware_changed =
        !hardware_state.node_hardware_loaded ||
        stream.presented.version.value() != hardware_state.node_hardware_version;
    if (hardware_changed) {
        hardware_state.node_hardware_model.reset(stream.presented.root);
        hardware_state.node_hardware_version = stream.presented.version.value();
        hardware_state.node_hardware_loaded = true;
        hardware_state.node_hardware = hardware_state.node_hardware_model.evaluate();
    }

    std::shared_ptr<const net::ClusterMachineInfo> local_inventory;
    bool inventory_changed{};
    if (options.output && tick.now >= hardware_state.next_inventory_check) {
        hardware_state.next_inventory_check = tick.now + std::chrono::seconds{1};
        local_inventory = hardware_state.local_hardware_probe.snapshot();
        const core::u64 generation =
            local_inventory != nullptr ? local_inventory->sample_generation
                                       : 0U;
        inventory_changed = generation != hardware_state.local_inventory_generation;
        hardware_state.local_inventory_generation = generation;
    }
    if (hardware_changed || inventory_changed) {
        if (options.output) {
            if (local_inventory == nullptr) {
                local_inventory = hardware_state.local_hardware_probe.snapshot();
            }
            OutputDeployment wanted = resolve_output_deployment(
                options, hardware_state.node_hardware, local_inventory.get());
            redeploy_outputs(std::move(wanted));
        } else {
            update_launch_window();
        }
    }
}

void NodePlayback::redeploy_outputs(OutputDeployment wanted) {
    if (!wanted.ready()) {
        for (const auto &problem : wanted.issues) {
            std::cerr << "output deployment for node "
                      << options.node_index << ": "
                      << problem.message << '\n';
        }
        outputs.output_presenters.clear();
        adoption_state.node_output_deployment =
            runtime_output_deployment_state(wanted);
        outputs.active_deployment = std::move(wanted);
        adoption_state.node_deployment_runtime_ready = false;
        adoption_state.node_feed_bindings_runtime_ready = false;
        sync_state.node_sync_request_pending = true;
        publish_runtime_adoption();
    } else if (wanted != outputs.active_deployment) {
        std::vector<NodeOutputPresenter> replacements;
        bool created_all = true;
        try {
            replacements.reserve(wanted.outputs.size());
        } catch (const std::bad_alloc &) {
            created_all = false;
        }
        for (const DeployedOutput &deployed : wanted.outputs) {
            if (!created_all) {
                break;
            }
            const PlaybackOptions applied =
                presenter_options(options, deployed.window);
            auto replacement = make_presenter(
                applied,
                "Pixelsoup node " +
                    std::to_string(options.node_index) +
                    " output " +
                    std::to_string(deployed.logical_port) +
                    " feed " + std::to_string(deployed.feed_index),
                false, &deployed.window);
            if (replacement == nullptr) {
                created_all = false;
                break;
            }
            replacements.push_back(NodeOutputPresenter{
                deployed, std::move(replacement)});
        }
        if (!created_all) {
            // Never retain an old physical binding after the
            // project requests another target or mode. A black/
            // absent output is safer than driving the wrong wall.
            outputs.output_presenters.clear();
            adoption_state.node_deployment_runtime_ready = false;
            // The bindings resolved; the presenter refused them.
            // That is a different fault from a display that is
            // missing or mirrored, and it is the one an operator
            // reaches by checking the saved mode against what the
            // display actually advertises.
            adoption_state.node_output_deployment = net::
                RuntimeOutputDeploymentState::PresenterUnavailable;
            adoption_state.node_feed_bindings_runtime_ready = false;
            sync_state.node_sync_request_pending = true;
            std::cerr << "could not apply the complete output "
                         "deployment for node "
                      << options.node_index << '\n';
        } else {
            outputs.output_presenters = std::move(replacements);
            adoption_state.node_output_deployment =
                runtime_output_deployment_state(wanted);
            outputs.active_deployment = std::move(wanted);
            adoption_state.node_deployment_runtime_ready = true;
            // A new swapchain is not a barrier member. Rejoin on
            // the next tick rather than assuming the replacement
            // inherited the old window's membership.
            sync_state.node_sync_request_pending = true;
            // Feed references are verified against the evaluated
            // Feed Map later in this same render tick.
            adoption_state.node_feed_bindings_runtime_ready = false;
        }
        publish_runtime_adoption();
    }
}

void NodePlayback::update_launch_window() {
    const auto wanted = presenter_window_update(
        options, hardware_state.node_hardware,
        hardware_state.node_hardware_model.counters().rejected);
    if (!wanted.has_value()) {
        std::cerr << "retained output window because authored "
                     "hardware for node "
                  << options.node_index
                  << " is rejected or ambiguous\n";
    } else if (*wanted != outputs.active_presenter_settings) {
        auto replacement =
            make_presenter(presenter_options(options, *wanted),
                           "Pixelsoup node " +
                               std::to_string(options.node_index),
                           false, &*wanted);
        if (replacement == nullptr) {
            std::cerr << "could not apply authored output window "
                         "configuration for node "
                      << options.node_index << '\n';
        } else {
            outputs.output_presenters.front().presenter =
                std::move(replacement);
            outputs.output_presenters.front().submission.reset();
            outputs.output_presenters.front().output.window = *wanted;
            outputs.active_presenter_settings = *wanted;
            sync_state.node_sync_request_pending = true;
        }
    }
}

PhaseExit NodePlayback::derive_frame_input(NodeTick &tick) {
    // An operator's stop, pause or seek can arrive ahead of the frames
    // this node is still working through. It then decides the position
    // until the committed document carries it, so the wall answers the
    // operator however far behind on frames this node is.
    tick.transport = show::presented_anchor(
        stream.presented.transport, service.priority_transport());
    const bool priority_transport = tick.transport != stream.presented.transport;
    // The position was derived from the anchor at the exact control frame
    // that carried it, so the two can never be a mismatched pair.
    tick.input.show_frame =
        !tick.transport ? options.first_frame
        : priority_transport
            ? show::derive_show_frame(*tick.transport, stream.presented.control_frame)
            : stream.presented.show_frame;
    tick.input.control_frame = stream.presented.control_frame;
    tick.input.rate = tick.transport ? tick.transport->rate : options.rate;
    tick.input.state =
        tick.transport ? tick.transport->state : show::TransportState::Stopped;
    tick.input.node_index = options.node_index;
    tick.input.held = tick.report.held;
    tick.input.needs_resync =
        tick.report.last_outcome == show::FrameCommitOutcome::NeedsResync;
    // A Loop cue's crossfade, from the same anchor as the position.
    tick.loop_blend =
        tick.transport ? show::derive_transport_blend(*tick.transport,
                                                 stream.presented.control_frame)
                  : std::nullopt;
    if (tick.transport && stream.driver.config().clock.rate != tick.transport->rate) {
        if (!stream.driver.reconfigure_rate(tick.transport->rate, tick.now)) {
            std::cerr << "node frame pacer refused the replicated show "
                         "rate\n";
            return 1;
        }
        stream.interval = status_interval(options, tick.transport->rate);
        stream.since_status = 0U;
    }
    if (options.output && tick.transport.has_value()) {
        const OutputPlaybackBuffer::Selection buffered =
            stream.output_playback_buffer.select(
                *tick.transport, stream.presented.control_frame, tick.at_boundary,
                cmd::FrameNumber{tick.asset_frame});
        tick.input.control_frame = buffered.control_frame;
        tick.input.show_frame = buffered.show_frame;
        tick.loop_blend = buffered.blend;
    }
    return std::nullopt;
}

void NodePlayback::receive_poses_and_pointer(NodeTick &tick) {
    // The poses the Director stamped for one control frame, taken off the
    // session and handed to each camera's channel. Nothing here decides
    // which frame they belong to: the Director already did, and the frame
    // is in the message. The whole stack lands together, so this node
    // never composites one camera's new pose over another's previous one.
    if (const auto received = service.take_tracked_camera_pose()) {
        // Gaps in the pose stream, before anything is applied. The
        // ordinal is assigned when the Director publishes, so one that
        // never arrived still consumed a number and shows up here as a
        // hole.
        //
        // This is not the only way a pose is lost, and the two must not be
        // confused: a pose this node received and overwrote before
        // draining also leaves a hole here, and that one is this node's
        // own backlog rather than anything the Director or the network
        // did. The session counts those separately - see
        // `poses-coalesced` below - so the hole this counts is what is
        // left after they are accounted for.
        if (received->pose_sequence != 0U) {
            if (poses.node_last_pose_sequence != 0U
                && received->pose_sequence > poses.node_last_pose_sequence + 1U) {
                poses.node_missed_poses += received->pose_sequence
                    - poses.node_last_pose_sequence - 1U;
            }
            poses.node_last_pose_sequence =
                std::max(poses.node_last_pose_sequence, received->pose_sequence);
        }
        for (const net::TrackedCameraSample &sample : received->samples) {
            auto &entry = poses.node_pose_channels.open(
                doc::NodeId{sample.camera_node});
            entry.lens = server::tracked_camera_lens(sample);
            if (entry.channel.accept(server::stamped_pose(
                    sample, received->control_frame))
                == track::PoseChannelOutcome::Accepted) {
                ++entry.accepted;
            }
        }
    }

    // The laser pointer for this frame: whatever pictures arrived, then
    // the newest whose frame has come. Every presenter draws the same one.
    for (show::PointerOverlay &overlay : service.take_pointer_overlays()) {
        static_cast<void>(poses.node_pointer.accept(std::move(overlay)));
    }
    {
        const show::PointerOverlay *const pointer =
            poses.node_pointer.at(tick.input.control_frame.value());
        for (NodeOutputPresenter &slot : outputs.output_presenters) {
            slot.presenter->set_pointer_overlay(pointer);
        }
    }
}

void NodePlayback::track_assets(NodeTick &tick) {
    // A node draws its slice of the replicated scene through its feed map,
    // or draws the raw slice, or shows the test pattern - decided once at
    // start-up by which renderers the presenter was built with. A node that
    // could not build the path it was asked for never reaches here:
    // make_presenter refuses it. The output path implies the scene path,
    // which is the source it transforms.
    tick.render_output = options.output;
    tick.render_scene = options.scene;
    // Source readiness is checked against the exact authored bytes. A
    // later proxy resolution may replace only the evaluated runtime path;
    // the document path and persistent asset id are never rewritten.
    if (tick.render_scene || tick.render_output) {
        const bool document_changed =
            !asset_state.node_assets_loaded ||
            stream.presented.version.value() != asset_state.node_asset_version;
        bool digest_changed = false;
        if (document_changed) {
            asset_state.node_asset_model.reset(stream.presented.root);
            asset_state.node_asset_registry = asset_state.node_asset_model.evaluate();
            const core::u64 registry_digest =
                assets::digest(asset_state.node_asset_registry);
            if (!asset_state.node_assets_loaded ||
                registry_digest != asset_state.node_asset_registry_digest) {
                // Proxy policy and requested profile are authored asset
                // state but intentionally do not change the content
                // manifest. Clear only session materializations whenever
                // that complete registry identity changes.
                proxies.node_proxy_playback.reset();
                asset_state.node_asset_registry_digest = registry_digest;
                if (options.output && proxies.node_proxy_generator != nullptr) {
                    for (const assets::Asset &entry :
                         asset_state.node_asset_registry.assets) {
                        const auto *const media =
                            std::get_if<assets::MediaAsset>(&entry);
                        if (media != nullptr) {
                            proxies.node_proxy_generator->request(*media);
                        }
                    }
                }
                adoption_state.next_node_media_status_refresh = Clock::time_point::min();
            }
            const ProjectAssetManifest manifest =
                collect_project_asset_manifest(stream.presented.root,
                                               asset_state.node_asset_registry);
            digest_changed = !asset_state.node_assets_loaded ||
                             manifest.digest != asset_state.node_asset_manifest_digest;
            if (digest_changed) {
                asset_state.node_asset_manifest_digest = manifest.digest;
                // Asked, not answered. Until it is, what was already
                // known stands and anything new is taken to be there;
                // readiness for this manifest is not claimed.
                static_cast<void>(asset_state.node_asset_check.require(manifest));
                adoption_state.node_asset_runtime_ready = false;
                if (!asset_state.node_asset_check.checking()) {
                    std::cerr << "node " << options.node_index
                              << " could not queue its asset check\n";
                }
                adoption_state.node_media_status_count = 0U;
                if (options.output) {
                    proxies.node_decode_support.replace(manifest.digest,
                                                asset_state.node_asset_registry);
                }
                adoption_state.next_node_media_status_refresh = Clock::time_point::min();
            }
            asset_state.node_asset_version = stream.presented.version.value();
            asset_state.node_assets_loaded = true;
        }
        // The scanner's answer, on whichever frame it is found. One for a
        // question since replaced - an older manifest, or the check a
        // RESCAN superseded - carries another ticket and is dropped.
        if (const auto answer = asset_state.node_asset_check.poll()) {
            const bool first_answer = answer->first_for_manifest;
            const bool ready = asset_state.node_asset_check.render_ready();
            const bool readiness_changed =
                ready != adoption_state.node_asset_runtime_ready;
            adoption_state.node_asset_runtime_ready = ready;
            adoption_state.next_node_media_status_refresh = Clock::time_point::min();
            // The report carries the digest it answers, so a new manifest
            // has to be republished even when this node was already ready:
            // otherwise the Director keeps comparing against the digest
            // this node last named and the Program gate never opens.
            if (first_answer || readiness_changed) {
                publish_runtime_adoption();
            }
            // One line per actual change, not per retry. The ongoing state
            // belongs on the Output Monitor, not in a five-second log.
            if (!asset_state.node_asset_availability().ready() && (first_answer || readiness_changed)) {
                for (const ProjectAssetPresence &presence :
                     asset_state.node_asset_availability().assets) {
                    if (!presence.present) {
                        std::cerr << "node " << options.node_index
                                  << " cannot open asset "
                                  << presence.source << '\n';
                    }
                }
            }
        }
        if (options.output && asset_state.node_assets_loaded &&
            tick.now >= adoption_state.next_node_media_status_refresh) {
            std::array<net::RuntimeMediaAssetStatus,
                       net::max_runtime_media_assets>
                refreshed{};
            std::size_t refreshed_count{};
            if (build_node_media_status(
                    asset_state.node_asset_registry, asset_state.node_asset_availability(),
                    proxies.node_proxy_artifacts.get(), proxies.node_proxy_generator.get(),
                    proxies.node_decode_support, asset_state.node_asset_manifest_digest,
                    refreshed, refreshed_count)) {
                const bool changed =
                    refreshed_count != adoption_state.node_media_status_count ||
                    !std::equal(
                        refreshed.begin(),
                        refreshed.begin() +
                            static_cast<std::ptrdiff_t>(refreshed_count),
                        adoption_state.node_media_status.begin());
                if (changed) {
                    adoption_state.node_media_status = refreshed;
                    adoption_state.node_media_status_count = refreshed_count;
                    publish_runtime_adoption();
                }
            }
            adoption_state.next_node_media_status_refresh =
                tick.now + library_proxy_retry_interval;
        }
    }
}

void NodePlayback::evaluate_scene(NodeTick &tick) {
    // Barrier membership is applied before this boundary presents, so a
    // policy change or a rebuilt swapchain never spends a frame silently
    // outside the group it is supposed to be in.
    if (sync_state.node_sync_request_pending) {
        apply_sync_policy();
    }
    if (tick.render_scene) {
        if (!models.scene_loaded || stream.presented.version.value() != models.scene_version) {
            // The node parses only what the committed edit changed, and
            // ends where a rebuild would: see SceneModel::update.
            models.scene_model.update(stream.presented.root);
            models.scene_version = stream.presented.version.value();
            models.scene_loaded = true;
        }
        if (!models.compositor_loaded ||
            stream.presented.version.value() != models.compositor_version) {
            models.compositor_model.update(stream.presented.root, models.scene_model);
            models.compositor_version = stream.presented.version.value();
            models.compositor_loaded = true;
        }
        const scene::SceneTime time{tick.input.show_frame.value(),
                                    tick.input.rate.numerator,
                                    tick.input.rate.denominator};
        // The show's repeat, so a clip still on air across the wrap has the
        // frames it lands on decoded before it gets there. The range rides
        // the transport anchor, so this node warms exactly what the
        // Director does, on the same frame.
        const scene::ShowLoop show_loop =
            tick.transport ? scene::ShowLoop{tick.transport->first_frame.value(),
                                        tick.transport->last_frame.value(),
                                        tick.transport->loop}
                      : scene::ShowLoop{};
        const auto switcher = show::read_switcher(stream.presented.root);
        if (switcher.has_value()) {
            tick.switcher_progress = show::derive_switcher_progress(
                *switcher, tick.input.control_frame);
            tick.scene_frame = models.scene_model.evaluate(switcher->program_scene,
                                               time, show_loop);
            tick.compositor_graph = models.compositor_model.evaluate(
                switcher->program_scene);
            const auto publication_scene=scene::publication::render_scene(stream.presented.root,switcher->program_scene);
            if (publication_scene != switcher->program_scene) {
                tick.scene_frame=models.scene_model.evaluate(publication_scene,time,show_loop);
                tick.compositor_graph=models.compositor_model.evaluate(publication_scene);
            }
            if (publication_scene != switcher->program_scene || !tick.scene_frame.publication_revision.empty()) {
                const auto keep=publication_scene != switcher->program_scene ? switcher->program_scene
                    : doc::NodeId{scene::publication::integer(stream.presented.root.get(publication_scene),scene::publication::rollback)};
                if (keep.value()) tick.scene_frame.publication_retained_models=models.scene_model.evaluate(keep,time,show_loop).models;
            }
            if (tick.switcher_progress.active) {
                tick.transition_from_frame = models.scene_model.evaluate(
                    tick.switcher_progress.from, time, show_loop);
                tick.transition_to_frame = models.scene_model.evaluate(
                    tick.switcher_progress.to, time, show_loop);
                tick.transition_from_graph = models.compositor_model.evaluate(
                    tick.switcher_progress.from);
                tick.transition_to_graph = models.compositor_model.evaluate(
                    tick.switcher_progress.to);
                // A canvas edited while a dissolve runs can leave an
                // impossible pair, exactly as the Director sees it. Never
                // hand one to Presenter; promote Program as a cut.
                if (!show::dissolve_canvases_compatible(
                        tick.transition_from_frame.canvas,
                        tick.transition_to_frame.canvas)) {
                    tick.switcher_progress.active = false;
                }
            }
        } else {
            tick.scene_frame = models.scene_model.evaluate(time, show_loop);
            tick.compositor_graph = models.compositor_model.evaluate(
                tick.scene_frame.id);
        }
        // A Loop cue's crossfade is a dissolve within one scene: the
        // scene at the show frame the loop is leaving, mixed into the one
        // it went round to. A switcher dissolve owns the mix while one
        // runs.
        if (!tick.switcher_progress.active && tick.loop_blend.has_value()) {
            tick.transition_from_frame = models.scene_model.evaluate(
                tick.scene_frame.id,
                scene::SceneTime{tick.loop_blend->from.value(),
                                 tick.input.rate.numerator,
                                 tick.input.rate.denominator},
                show_loop);
            tick.transition_to_frame = tick.scene_frame;
            tick.transition_from_graph = tick.compositor_graph;
            tick.transition_to_graph = tick.compositor_graph;
            tick.switcher_progress = show::SwitcherProgress{
                tick.scene_frame.id, tick.scene_frame.id, tick.loop_blend->elapsed,
                tick.loop_blend->frames, true};
        }

        for (auto* candidate : {&tick.scene_frame, &tick.transition_from_frame, &tick.transition_to_frame}) {
            // A dissolve publishes one asset set. Both input scenes use
            // the permit authored on the current Program stage.
            candidate->asset_commit = tick.scene_frame.asset_commit;
            candidate->asset_manifest_digest = asset_state.node_asset_manifest_digest;
            candidate->control_frame = tick.input.control_frame.value();
            candidate->asset_cohort_required =
                outputs.active_deployment.render_server != doc::NodeId{};
        }
        asset_state.node_asset_commit = tick.scene_frame.asset_commit;
        // RESCAN reaches a node as a generation on the committed stage.
        // The operator asked for the files to be looked at again, so
        // this machine looks too - a file copied over after the show was
        // loaded is found now, and one that went away is reported.
        // What is known stands until the answer arrives.
        if (asset_state.node_asset_refresh_generation.has_value() &&
            *asset_state.node_asset_refresh_generation !=
                tick.scene_frame.asset_refresh_generation &&
            asset_state.node_assets_loaded) {
            static_cast<void>(asset_state.node_asset_check.recheck());
        }
        asset_state.node_asset_refresh_generation =
            tick.scene_frame.asset_refresh_generation;
        tick.scene_frame.publication_verified=renderer_state.node_publication_verification.observe(stream.presented.root,tick.scene_frame.id);

        // The pose this node was given for the frame it is drawing.
        //
        // Received, never sampled: there is no tracker on a render node,
        // and a node that read one would get a different pose from its
        // neighbour and open a seam mid-wall. A frame with no pose holds
        // the previous one, which every node does identically.
        //
        // Injected before the digest so this node's agreement check
        // compares the scene it actually draws against the Director's.
        inject_tracked_poses(tick.scene_frame, poses.node_pose_channels,
                             tick.input.control_frame.value(), true);
        tick.authored_scene_digest = scene::digest(tick.scene_frame);

        std::vector<ProxyPlacementObservation> observations;
        bool proxies_ready = resolve_scene_proxies(
            proxies.node_proxy_playback, tick.scene_frame, asset_state.node_asset_registry,
            asset_state.node_asset_availability(), observations);
        if (tick.switcher_progress.active) {
            proxies_ready = resolve_scene_proxies(
                                proxies.node_proxy_playback, tick.transition_from_frame,
                                asset_state.node_asset_registry,
                                asset_state.node_asset_availability(), observations) &&
                            proxies_ready;
            proxies_ready = resolve_scene_proxies(
                                proxies.node_proxy_playback, tick.transition_to_frame,
                                asset_state.node_asset_registry,
                                asset_state.node_asset_availability(), observations) &&
                            proxies_ready;
        }
        report_proxy_status_changes("node", observations,
                                    proxies.node_proxy_observations);
        proxies.node_proxy_observations = std::move(observations);
        if (proxies_ready != adoption_state.node_proxy_runtime_ready) {
            adoption_state.node_proxy_runtime_ready = proxies_ready;
            publish_runtime_adoption();
        }
    }
}

void NodePlayback::present_frame(NodeTick &tick) {
    if (stream.node_checkpoint_waiting || tick.reference_hold) {
        // The checkpoint's root is staged state, not an image permit.
        // Keep the last complete connector image until a frame from the
        // replacement stream has actually been committed and published.
        //
        // Without its reference a node has no frame it may draw either:
        // every output repeats its last complete image, and each boundary
        // that passes is counted as held by policy.
        if (tick.reference_hold && tick.at_boundary) {
            sync_state.policy_held_boundaries += tick.report.boundaries;
            sync_state.missed_boundaries += tick.report.boundaries;
        }
        for (NodeOutputPresenter &slot : outputs.output_presenters) {
            if (slot.presenter->hold() == show::PresenterStatus::Closed) {
                tick.status = show::PresenterStatus::Closed;
                break;
            }
        }
    } else if (tick.render_output) {
        if (!models.feed_loaded || stream.presented.version.value() != models.feed_version) {
            models.feed_model.reset(stream.presented.root);
            models.feed_version = stream.presented.version.value();
            models.feed_loaded = true;
        }
        tick.feed_map = models.feed_model.evaluate(
            scene::SceneTime{tick.input.show_frame.value(), tick.input.rate.numerator,
                             tick.input.rate.denominator});
        const bool feeds_ready =
            std::all_of(
                outputs.active_deployment.outputs.begin(),
                outputs.active_deployment.outputs.end(),
                [&](const DeployedOutput &deployed) {
                    return !tick.feed_map.maps_for(deployed.feed_index).empty();
                });
        if (feeds_ready != adoption_state.node_feed_bindings_runtime_ready) {
            adoption_state.node_feed_bindings_runtime_ready = feeds_ready;
            if (!feeds_ready) {
                std::cerr << "output deployment for node "
                          << options.node_index
                          << " references a missing Feed Map index\n";
            }
            publish_runtime_adoption();
        }
        // The group late-frame rule. When one output of this process has
        // no complete frame, HOLD GROUP repeats the previous complete
        // frame on every output instead of advancing the rest: on an LED
        // wall one repeated frame everywhere is far less visible than one
        // segment moving while its neighbour stands still.
        //
        // This holds the outputs one render process owns. Holding across
        // machines is what the present barrier and the existing frame
        // barrier are for; neither is replaced by this rule.
        const bool outputs_complete = std::all_of(
            outputs.output_presenters.begin(), outputs.output_presenters.end(),
            [&](const NodeOutputPresenter &slot) {
                return !tick.feed_map.maps_for(slot.output.feed_index).empty();
            });
        const bool hold_group =
            !outputs_complete &&
            sync_state.node_sync_policy.late_frame == sync::LateFramePolicy::HoldGroup;
        tick.status = show::PresenterStatus::Skipped;
        if (hold_group) {
            if (tick.at_boundary) {
                sync_state.policy_held_boundaries += tick.report.boundaries;
                sync_state.missed_boundaries += tick.report.boundaries;
            }
            for (NodeOutputPresenter &slot : outputs.output_presenters) {
                if (slot.presenter->hold() ==
                    show::PresenterStatus::Closed) {
                    tick.status = show::PresenterStatus::Closed;
                    break;
                }
            }
        } else {
            tick.output_frame_attempted = !outputs.output_presenters.empty();
            const OutputFrameKey frame_key{
                tick.input.control_frame.value(), tick.input.show_frame.value(),
                stream.presented.version.value(), scene::digest(tick.scene_frame),
                tick.switcher_progress.active
                    ? scene::digest(tick.transition_from_frame) : 0U,
                tick.switcher_progress.active
                    ? scene::digest(tick.transition_to_frame) : 0U,
                output::digest(tick.feed_map), asset_state.node_asset_manifest_digest};
            bool output_deferred = false;
            for (NodeOutputPresenter &slot : outputs.output_presenters) {
                const auto maps = tick.feed_map.maps_for(slot.output.feed_index);
                show::PresenterStatus slot_status =
                    show::PresenterStatus::Skipped;
                if (!maps.empty()) {
                    slot_status = slot.submission.present(
                        frame_key,
                        [&]() noexcept {
                            if (tick.switcher_progress.active) {
                                return slot.presenter->present(
                                    tick.transition_from_frame,
                                    tick.transition_to_frame,
                                    static_cast<float>(tick.switcher_progress.mix()),
                                    tick.transition_from_graph,
                                    tick.transition_to_graph, maps);
                            }
                            return slot.presenter->present(
                                tick.scene_frame, tick.compositor_graph, maps);
                        },
                        [&]() noexcept { return slot.presenter->hold(); });
                }
                if (slot_status == show::PresenterStatus::Closed) {
                    tick.status = slot_status;
                    break;
                }
                if (slot_status == show::PresenterStatus::Deferred) {
                    output_deferred = true;
                    continue;
                }
                if (slot_status == show::PresenterStatus::Failed ||
                    (slot_status == show::PresenterStatus::Presented &&
                     tick.status == show::PresenterStatus::Skipped)) {
                    tick.status = slot_status;
                }
            }
            if (output_deferred && tick.status != show::PresenterStatus::Closed &&
                tick.status != show::PresenterStatus::Failed) {
                tick.status = show::PresenterStatus::Deferred;
            }
            tick.output_frame_complete =
                tick.output_frame_attempted &&
                (tick.status == show::PresenterStatus::Presented ||
                 tick.status == show::PresenterStatus::Skipped);
        }
    } else if (tick.render_scene) {
        // The node's own rectangle of the canvas, from the document. A node
        // the feed map does not bind draws the whole canvas rather than
        // guessing.
        const auto *const bound = tick.scene_frame.slice_for(options.node_index);
        const auto slice =
            bound != nullptr ? *bound : scene::whole(tick.scene_frame.canvas);
        show::Presenter &scene_presenter =
            *outputs.output_presenters.front().presenter;
        tick.status =
            tick.switcher_progress.active
                ? scene_presenter.present(
                      tick.transition_from_frame, tick.transition_to_frame,
                      static_cast<float>(tick.switcher_progress.mix()),
                      tick.transition_from_graph, tick.transition_to_graph, slice)
                : scene_presenter.present(tick.scene_frame, tick.compositor_graph,
                                          slice);
    } else {
        tick.status = outputs.output_presenters.front().presenter->present(tick.input);
    }
}

void NodePlayback::account_present_status(NodeTick &tick) {
    switch (tick.status) {
    case show::PresenterStatus::Closed:
        adoption_state.node_deployment_runtime_ready = false;
        // A window that went away is no longer driving its display, so
        // the deployment is no longer in force either.
        adoption_state.node_output_deployment =
            net::RuntimeOutputDeploymentState::PresenterUnavailable;
        publish_runtime_adoption();
        stream.closed = true;
        break;
    case show::PresenterStatus::Failed: {
        ++sync_state.present_failures;
        if (tick.at_boundary) {
            sync_state.missed_boundaries += tick.report.boundaries;
        }
        // The output whose own count moved had the failure and knows
        // where. None moving means it refused before drawing anything:
        // the output was not set up for what it was given.
        core::PresentFailure latest{};
        latest.step = core::PresentStep::Setup;
        for (NodeOutputPresenter &slot : outputs.output_presenters) {
            const core::PresentFailure seen =
                slot.presenter->present_failure();
            if (seen.failed_frames != slot.seen_failures) {
                slot.seen_failures = seen.failed_frames;
                latest = seen;
            }
        }
        latest.failed_frames = sync_state.present_failures;
        latest.ongoing = true;
        const bool changed =
            !sync_state.node_present_failure.ongoing ||
            latest.step != sync_state.node_present_failure.step ||
            latest.refusal != sync_state.node_present_failure.refusal ||
            latest.map_node != sync_state.node_present_failure.map_node;
        sync_state.node_present_failure = latest;
        if (changed) {
            // One line per change, not per frame: a refusal repeats on
            // every frame that asks for the same work.
            std::cerr << "node " << options.node_index
                      << " cannot draw its frames: "
                      << core::present_failure_text(latest) << '\n';
            publish_output_sync(false);
        }
        break;
    }
    case show::PresenterStatus::Deferred:
        if (tick.at_boundary) {
            sync_state.missed_boundaries += tick.report.boundaries;
        }
        break;
    case show::PresenterStatus::Presented:
    case show::PresenterStatus::Skipped:
        // A picture held for the reference is not a frame drawn, so it
        // does not end a failure that was going on when the hold began.
        if (sync_state.node_present_failure.ongoing && !tick.reference_hold) {
            sync_state.node_present_failure.ongoing = false;
            std::cerr << "node " << options.node_index
                      << " is drawing its frames again after "
                      << sync_state.node_present_failure.failed_frames
                      << " failed\n";
            publish_output_sync(false);
        }
        break;
    }
}

void NodePlayback::report_frame(NodeTick &tick) {
    if (tick.render_output && tick.transport.has_value()) {
        stream.output_playback_buffer.observe(tick.output_frame_complete);
        // The Director's Timeline draws this node where its wall is,
        // which trails the control stream by the decode headroom. Only
        // a complete frame moves it: a held boundary left the previous
        // picture up, so the previous position still stands.
        if (tick.output_frame_complete) {
            const net::RuntimePlayhead playhead{
                true, tick.input.show_frame.value(),
                tick.input.control_frame.value(),
                stream.output_playback_buffer.latency_frames(
                    stream.presented.control_frame)};
            if (playhead != stream.published_playhead) {
                stream.published_playhead = playhead;
                service.publish_runtime_playhead(playhead);
            }
        }
    }

    // Only on a real boundary: a vendor barrier query is a driver call,
    // and this loop wakes far more often than the show rate. Only a
    // changed barrier state then takes the session lock; the counters
    // ride along at the status cadence below.
    if (tick.at_boundary) {
        publish_output_sync(false);
        publish_renderer_readiness(false);
    }
}

void NodePlayback::print_status(NodeTick &tick) {
    stream.since_status += tick.report.boundaries;
    if (stream.since_status >= stream.interval) {
        stream.since_status = 0U;
        publish_output_sync(true);
        publish_renderer_readiness(true);
        publish_tracking(true);
        std::cout
            << "node " << options.node_index
            << " show-frame=" << tick.input.show_frame.value()
            << " control-frame=" << stream.presented.control_frame.value()
            << " output-control-frame=" << tick.input.control_frame.value()
            << " output-buffer-lag="
            << (tick.render_output ? stream.output_playback_buffer.latency_frames(
                                    stream.presented.control_frame)
                              : 0U)
            << " version=" << stream.presented.version.value()
            << " transport=" << transport_label(tick.input.state)
            << " state=" << outcome_label(tick.report.last_outcome)
            << " boundaries=" << stream.boundaries
            << " presented=" << stream.presented_frames
            << " held=" << stream.driver.counters().held_boundaries
            << " skipped=" << tick.skipped << " overflows="
            << stream.driver.counters().mailbox_overflows
            // Tracking, from the node's own side. Until this existed a
            // node reported nothing about the poses it was drawing from,
            // so a plate stuck on a stale sample looked exactly like a
            // show with no tracking.
            << " pose-seq=" << poses.node_last_pose_sequence
            << " poses-missed=" << poses.node_missed_poses
            << " poses-coalesced=" << poses.node_tracking.poses_coalesced
            << " poses-applied=" << poses.node_tracking.poses_applied
            << " pose-holds=" << poses.node_tracking.held_frames
            << " plates=" << poses.node_tracking.plates_drawn
            << " plates-skipped=" << poses.node_tracking.plates_skipped
            << " plate-refusals=" << poses.node_tracking.plate_refusals
            // The scene digest compares the replicated state itself,
            // not a rendering of it, so it agrees across nodes drawing
            // different slices - which the frame-buffer digest cannot.
            << " digest="
            << (tick.render_scene
                    ? tick.authored_scene_digest
                    : show::frame_buffer_digest(
                          outputs.output_presenters.front().presenter->surface()));
        // The feed-map digest agrees across nodes for the same reason the
        // scene one does: it is the replicated parameters, not a rendering.
        if (tick.render_output) {
            std::cout << " feed=" << output::digest(tick.feed_map);
        }
        if (!outputs.output_presenters.empty()) {
            std::cout << gpu_timing_text(
                outputs.output_presenters.front().presenter->timing());
            // The OS reports local and system usage for the whole
            // process, so any presenter's sample covers every output;
            // the renderer's committed count is per device and is summed.
            auto memory = outputs.output_presenters.front().presenter->memory();
            for (std::size_t index = 1U; index < outputs.output_presenters.size();
                 ++index) {
                memory.committed +=
                    outputs.output_presenters[index].presenter->memory().committed;
            }
            std::cout << memory_text(memory, process_private_bytes());
        } else {
            std::cout << memory_text({}, process_private_bytes());
        }
        std::cout << boundary_wake_text(stream.boundary_lateness.take());
        std::cout << " sync=" << sync_mode_label(sync_state.node_sync_policy.mode)
                  << " reference="
                  << video_reference_label(sync_state.latest_video_reference.state)
                  << (tick.reference_hold ? "/holding" : "")
                  << " barrier="
                  << runtime_barrier_label(sync_state.node_output_sync.barrier) << '/'
                  << sync_state.node_output_sync.joined_outputs << 'x'
                  << sync_state.node_output_sync.expected_outputs
                  << " missed=" << sync_state.node_output_sync.missed_frames
                  << " late=" << sync_state.node_output_sync.late_frames
                  << " policy-held=" << sync_state.node_output_sync.held_frames
                  << " repeated=" << sync_state.node_output_sync.repeated_frames
                  << " sync-loss=" << sync_state.node_output_sync.loss_of_sync_events
                  << " renderer="
                  << static_cast<unsigned>(renderer_state.node_renderer_readiness.state)
                  << '/' << renderer_state.node_renderer_readiness.profile_digest
                  << " assets=" << renderer_state.node_renderer_readiness.assets.digest
                  << '/' << renderer_state.node_renderer_readiness.assets.ready
                  << '/' << renderer_state.node_renderer_readiness.assets.visible_commit
                  << " permit=" << asset_state.node_asset_commit.digest << '/' << asset_state.node_asset_commit.control_frame
                  << '/' << asset_state.node_asset_commit.show_frame;
        std::cout << '\n' << std::flush;
    }
}

void NodePlayback::wait_for_next_wake(NodeTick &tick) {
    if (stream.driver.config().timing_authority ==
            show::FrameBoundaryDriverConfig::TimingAuthority::
                VideoReference &&
        !tick.reference_hold) {
        // This is merely a responsive poll for the hardware counter, not
        // a pacing source. While the reference is counting, the counter
        // above is the only way a frame boundary is created.
        stream.frame_waiter.sleep_for(std::chrono::milliseconds{1});
    } else {
        // On the system clock - always, or for as long as the reference
        // supplies no frames - the next boundary is known, so the loop
        // sleeps until it. The reference is read again on that wake,
        // which is soon enough to notice it return.
        stream.boundary_lateness.arm(stream.driver.clock().next_boundary_at());
        sleep_until_boundary(stream.frame_waiter,
                             stream.driver.clock().next_boundary_at());
    }
}

void NodePlayback::report_stopping() {
    std::cout << "node " << options.node_index << " stopping"
              << " show-frame="
              << (stream.presented.transport ? stream.presented.show_frame.value()
                                      : options.first_frame.value())
              << " control-frame=" << stream.presented.control_frame.value()
              << " version=" << stream.presented.version.value()
              << " boundaries=" << stream.boundaries
              << " presented=" << stream.presented_frames
              << " committed=" << stream.driver.counters().committed_frames
              << " held=" << stream.driver.counters().held_boundaries
              << " checkpoints=" << stream.driver.counters().checkpoint_activations
              << " present-failures=" << sync_state.present_failures
              << " outputs=" << outputs.output_presenters.size();
    if (!outputs.output_presenters.empty()) {
        std::cout << " window="
                  << (outputs.output_presenters.front().presenter->windowed()
                          ? "closed"
                          : "headless")
                  << gpu_timing_text(
                         outputs.output_presenters.front().presenter->timing())
                  << memory_text(outputs.output_presenters.front().presenter->memory(),
                                 process_private_bytes());
    }
    std::cout << " last=" << outcome_label(stream.last_outcome) << '\n' << std::flush;
}

// The launch output: the window the command line asked for, until the
// Hardware Map deploys others.
[[nodiscard]] NodeOutputs
launch_node_outputs(const PlaybackOptions &options,
                    const PresenterWindowSettings &active_presenter_settings,
                    std::unique_ptr<show::Presenter> presenter) {
    NodeOutputs outputs{active_presenter_settings};
    outputs.output_presenters.push_back(NodeOutputPresenter{
        DeployedOutput{{},
                       topology::first_render_server_video_port,
                       options.node_index,
                       {},
                       active_presenter_settings,
                       "launch output"},
        std::move(presenter)});
    outputs.active_deployment.node_index = options.node_index;
    outputs.active_deployment.outputs.push_back(
        outputs.output_presenters.front().output);
    return outputs;
}

struct NodePacer final {
    show::FrameBoundaryDriver driver;
    show::RootRetirementRing retired;
};

// The frame-boundary driver over the session's commit sink, its root
// retirement ring, and the pacer started. Nothing when start-up has to stop.
[[nodiscard]] std::optional<NodePacer>
start_node_pacer(const PlaybackOptions &options,
                 net::NodeServiceFrameCommitSink &sink) {
    auto created = show::FrameBoundaryDriver::create(
        node_pacer_config(options), sink, Clock::now());
    if (!created) {
        std::cerr << "invalid node frame-boundary driver configuration\n";
        return std::nullopt;
    }
    auto driver = std::move(created).value();

    auto retirement = show::RootRetirementRing::create(32U);
    if (!retirement) {
        std::cerr << "could not allocate the node root retirement ring\n";
        return std::nullopt;
    }
    auto retired = std::move(retirement).value();

    // The node clock is a pacer, not the transport: it decides when a boundary
    // occurs, while what is presented comes from the committed document.
    if (!driver.play(Clock::now())) {
        std::cerr << "could not start the node frame pacer\n";
        return std::nullopt;
    }
    return NodePacer{std::move(driver), std::move(retired)};
}

} // namespace

int run_node_playback(net::NodeSessionService &service,
                      cmd::NodeCommandBus &node, const PlaybackOptions &options,
                      const volatile std::sig_atomic_t &stop_requested) {
    // A node output window is input-inert on purpose: what it shows is
    // replicated state, so keyboard transport there would be a lie.
    auto presenter = make_presenter(
        options, "Pixelsoup node " + std::to_string(options.node_index),
        false);
    if (presenter == nullptr) {
        return 1;
    }
    PresenterWindowSettings active_presenter_settings{
        options.surface_width,
        options.surface_height,
        options.window_x,
        options.window_y,
        options.window_position_explicit,
        options.windowed,
        options.fullscreen,
        options.borderless};

    std::unique_ptr<server::ProxyGenerationService> node_proxy_artifacts;
    if (options.scene || options.output) {
        node_proxy_artifacts = open_proxy_playback_artifacts(options, "node");
    }
    std::unique_ptr<ProxyGenerationWorker> node_proxy_generator;
    if (options.output) {
        auto generation_artifacts =
            open_proxy_playback_artifacts(options, "node proxy generator");
        if (generation_artifacts != nullptr) {
            node_proxy_generator = std::make_unique<ProxyGenerationWorker>(
                std::move(generation_artifacts), true);
        }
    }

    // The session's commit sink outlives the driver that commits through it.
    net::NodeServiceFrameCommitSink sink{service, node};
    std::optional<NodePacer> pacer = start_node_pacer(options, sink);
    if (!pacer.has_value()) {
        return 1;
    }
    const core::u64 interval =
        status_interval(options, pacer->driver.config().clock.rate);

    server::ProxyGenerationService *const proxy_artifacts =
        node_proxy_artifacts.get();
    NodePlayback playback{
        .service = service,
        .options = options,
        .stop_requested = stop_requested,
        .outputs = launch_node_outputs(options, active_presenter_settings,
                                       std::move(presenter)),
        .adoption_state =
            {
                .node_output_deployment =
                    options.output
                        ? net::RuntimeOutputDeploymentState::Unknown
                        : net::RuntimeOutputDeploymentState::Ready,
            },
        .proxies =
            {
                .node_proxy_artifacts = std::move(node_proxy_artifacts),
                .node_proxy_generator = std::move(node_proxy_generator),
                .node_proxy_playback = ProxyPlaybackService{proxy_artifacts},
            },
        .stream =
            {
                .driver = std::move(pacer->driver),
                .retired = std::move(pacer->retired),
                .interval = interval,
                .output_playback_buffer = OutputPlaybackBuffer{
                    options.active_preferences.output_buffer_frames},
            },
    };
    return playback.run();
}

namespace {

// What the Director opens before its show state exists, in the order it opens
// it. Moved into the show state once start-up has nothing left that can fail.
struct DirectorServices final {
    std::unique_ptr<show::Presenter> presenter;
    std::string clip_source;
    std::unique_ptr<server::ProxyGenerationService> director_proxy_artifacts;
    std::unique_ptr<ProxyGenerationWorker> director_proxy_generator;
    std::unique_ptr<editor::EditorShell> editor;
    std::unique_ptr<ClusterLifecycleController> lifecycle_controller;
    // Finds render machines for the Hardware Map's DETECTED ON NETWORK strip.
    std::unique_ptr<net::ClusterDiscoveryBrowser> discovery_browser;
    std::unique_ptr<devices::ProcessorMonitor> processor_monitor;
    std::error_code discovery_error;
    std::unique_ptr<server::ThumbnailService> thumbnail_service;
    std::unique_ptr<server::PlatesetMotionService> plateset_motion;
    std::optional<std::filesystem::path> workspace_layout_file;
};

// The operator's saved panel layout, when there is one to restore.
persist::WorkspaceLayoutBytes
load_director_workspace_layout(DirectorServices &services) {
    persist::WorkspaceLayoutBytes workspace_layout;
    const auto located_layout = persist::default_workspace_layout_file();
    if (!located_layout) {
        std::cerr << "could not locate workspace layout settings (code "
                  << static_cast<unsigned>(located_layout.error().code)
                  << ")\n";
    } else {
        services.workspace_layout_file = located_layout.value();
        auto loaded_layout =
            persist::load_workspace_layout(*services.workspace_layout_file);
        if (!loaded_layout) {
            std::cerr << "could not load workspace layout (code "
                      << static_cast<unsigned>(loaded_layout.error().code)
                      << ')';
            if (loaded_layout.error().system_error) {
                std::cerr << ": "
                          << loaded_layout.error().system_error.message();
            }
            std::cerr << '\n';
        } else {
            workspace_layout = std::move(loaded_layout).value();
        }
    }
    return workspace_layout;
}

// Plateset motion signatures are cached beside the other derivatives;
// without a cache root they are only kept this session.
void start_plateset_motion(const PlaybackOptions &options,
                           DirectorServices &services) {
    std::error_code motion_path_error;
    std::filesystem::path motion_root =
        derivative_cache_root(options, motion_path_error);
    if (motion_path_error) {
        motion_root.clear();
    } else {
        motion_root /= "motion-v1";
    }
    try {
        services.plateset_motion =
            std::make_unique<server::PlatesetMotionService>(
                std::move(motion_root));
    } catch (const std::system_error &error) {
        std::cerr << "could not start plateset analysis: " << error.what()
                  << '\n';
    } catch (const std::bad_alloc &) {
        std::cerr << "could not start plateset analysis: "
                     "allocation failed\n";
    }
}

void start_thumbnail_service(const PlaybackOptions &options,
                             DirectorServices &services) {
    std::error_code cache_path_error;
    const std::filesystem::path cache_root =
        derivative_cache_root(options, cache_path_error) / "thumbnails";
    constexpr core::u64 thumbnail_cache_bytes = 512U * 1'024U * 1'024U;
    if (cache_path_error) {
        std::cerr << "could not locate the thumbnail cache root: "
                  << cache_path_error.message() << '\n';
    } else {
        auto cache = assets::DerivativeCache::open(
            assets::DerivativeCacheConfig{cache_root, thumbnail_cache_bytes});
        if (!cache) {
            std::cerr << "could not open the thumbnail cache (code "
                      << static_cast<unsigned>(cache.error().code) << ")\n";
        } else {
            try {
                services.thumbnail_service =
                    std::make_unique<server::ThumbnailService>(
                        std::move(cache).value());
            } catch (const std::bad_alloc &) {
                std::cerr << "could not initialize thumbnail workers: "
                             "allocation failed\n";
            } catch (const std::system_error &error) {
                std::cerr << "could not initialize thumbnail workers: "
                          << error.what() << '\n';
            }
        }
    }
}

[[nodiscard]] bool start_lifecycle_controller(const PlaybackOptions &options,
                                              DirectorServices &services) {
    try {
        ClusterLifecycleControllerConfig lifecycle_config{};
        lifecycle_config.shared_secret = options.lifecycle_secret;
        services.lifecycle_controller =
            std::make_unique<ClusterLifecycleController>(
                std::move(lifecycle_config));
    } catch (const std::bad_alloc &) {
        std::cerr << "could not initialize cluster lifecycle controller: "
                     "allocation failed\n";
        return false;
    } catch (const std::system_error &error) {
        std::cerr << "could not initialize cluster lifecycle controller: "
                  << error.what() << '\n';
        return false;
    }
    return true;
}

void start_discovery_browser(const PlaybackOptions &options,
                             DirectorServices &services) {
    if (options.lifecycle_discovery_port == 0U) {
        return;
    }
    static_assert(net::cluster_discovery_port == 47'839U,
                  "PlaybackOptions documents the discovery port");
    try {
        net::ClusterDiscoveryBrowserConfig discovery_config{};
        discovery_config.port = options.lifecycle_discovery_port;
        services.discovery_browser =
            std::make_unique<net::ClusterDiscoveryBrowser>(
                std::move(discovery_config));
        services.discovery_error = services.discovery_browser->start();
    } catch (const std::bad_alloc &) {
        services.discovery_error =
            std::make_error_code(std::errc::not_enough_memory);
    }
    if (services.discovery_error) {
        std::cerr << "render machine discovery is unavailable: "
                  << services.discovery_error.message() << '\n';
    }
}

void start_processor_monitor(DirectorServices &services) {
    try {
        services.processor_monitor =
            std::make_unique<devices::ProcessorMonitor>();
        services.processor_monitor->start();
    } catch (const std::exception &error) {
        std::cerr << "LED processor monitoring is unavailable: "
                  << error.what() << '\n';
        services.processor_monitor.reset();
    }
}

// The operator's editor window and the services its panels drive.
[[nodiscard]] PhaseExit open_director_editor(const PlaybackOptions &options,
                                             DirectorServices &services) {
    const persist::WorkspaceLayoutBytes workspace_layout =
        load_director_workspace_layout(services);
    editor::EditorConfig editor_config{};
    editor_config.title = "Pixelsoup editor";
    // Honour an explicit --surface, but keep the editor usably large when
    // the caller left the small test-pattern default in place.
    editor_config.width =
        options.surface_width >= 1024U ? options.surface_width : 1400U;
    editor_config.height =
        options.surface_height >= 640U ? options.surface_height : 900U;
    editor_config.position_x = options.window_x;
    editor_config.position_y = options.window_y;
    editor_config.workspace_layout = workspace_layout;
    auto created_editor = editor::EditorShell::create(editor_config);
    if (!created_editor) {
        std::cerr << "could not open the operator editor window\n";
        return 1;
    }
    services.editor = std::move(created_editor).value();
    start_plateset_motion(options, services);
    start_thumbnail_service(options, services);
    if (!start_lifecycle_controller(options, services)) {
        return 1;
    }
    start_discovery_browser(options, services);
    start_processor_monitor(services);
    services.clip_source = write_demo_clip();
    return std::nullopt;
}

// The proxy services, then the editor (with --edit) or else the Director's
// own output. The editor replaces the preview presenter when asked for: it is
// the operator's surface, not an output window. Everything else - the seal
// loop, the transport, replication - is identical either way.
[[nodiscard]] PhaseExit open_director_services(const PlaybackOptions &options,
                                               DirectorServices &services) {
    if (options.scene || options.output || options.edit) {
        services.director_proxy_artifacts =
            open_proxy_playback_artifacts(options, "Director");
    }
    if (options.edit) {
        auto generation_artifacts =
            open_proxy_playback_artifacts(options, "proxy generator");
        if (generation_artifacts != nullptr) {
            services.director_proxy_generator =
                std::make_unique<ProxyGenerationWorker>(
                    std::move(generation_artifacts));
        }
    }
    if (options.edit) {
        if (const PhaseExit exit = open_director_editor(options, services)) {
            return exit;
        }
    }
    if (!options.edit) {
        services.presenter =
            make_presenter(options, "Pixelsoup director", true);
        if (services.presenter == nullptr) {
            return 1;
        }
    }
    return std::nullopt;
}

struct DirectorClocks final {
    show::ShowClock pacer;
    show::TransportAuthority transport;
    bool restored_recovered_transport{};
};

// The pacer and the transport, started, with a recovered session's timing
// restored. Nothing when start-up has to stop.
[[nodiscard]] std::optional<DirectorClocks>
start_director_clocks(cmd::DirectorScheduler &scheduler,
                      const PlaybackOptions &options, bool recovered_session) {
    const auto start = Clock::now();

    // One clock, and it is a pacer: see DirectorTiming::pacer.
    auto paced =
        show::ShowClock::create(show::pacer_clock_config(options.rate), start);
    auto created = show::TransportAuthority::create(clock_config(options),
                                                    scheduler.sealed_through());
    if (!paced || !created) {
        std::cerr << "invalid Director show clock configuration\n";
        return std::nullopt;
    }
    auto pacer = std::move(paced).value();
    auto transport = std::move(created).value();
    bool restored_recovered_transport = false;

    if (!pacer.play(start)) {
        std::cerr << "could not start the Director frame pacer\n";
        return std::nullopt;
    }
    if (options.edit && recovered_session) {
        const doc::Node *const raw_transport =
            scheduler.projected_document().get(show::transport_node_id);
        const auto recovered_transport =
            show::read_transport(scheduler.projected_document());
        if (raw_transport != nullptr &&
            std::string_view{raw_transport->type} ==
                show::transport_node_type &&
            !recovered_transport.has_value()) {
            std::cerr << "recovered project transport state is invalid\n";
            return std::nullopt;
        }
        if (recovered_transport.has_value()) {
            const cmd::FrameNumber through = scheduler.sealed_through();
            if (!restore_project_transport(transport, *recovered_transport,
                                           through) ||
                !pacer.seek(show::ShowFrame{through.value()}, start) ||
                !pacer.reconfigure_rate(recovered_transport->rate, start)) {
                std::cerr << "could not restore recovered project timing\n";
                return std::nullopt;
            }
            restored_recovered_transport = true;
        }
    }
    return DirectorClocks{std::move(pacer), std::move(transport),
                          restored_recovered_transport};
}

// The built-in scene and feed map are authored once, as ordinary
// node-creation commands on the first frame this Director will seal. From
// there they are document state like any other: they replicate to the
// cohort, and a playing show adds no further edits because every motion is
// a rate the nodes integrate against the show frame themselves, and the
// feed map does not move at all.
[[nodiscard]] bool author_built_in_documents(cmd::DirectorScheduler &scheduler,
                                             const PlaybackOptions &options,
                                             bool recovered_session,
                                             const std::string &clip_source) {
    if (options.scene || options.output || options.edit) {
        const cmd::FrameNumber first{scheduler.sealed_through().value() + 1U};
        if (options.scene && !author_scene_document(scheduler, first)) {
            std::cerr << "could not author the built-in scene document\n";
            return false;
        }
        const InitialFeedMapPlan feed_map_plan =
            initial_feed_map_plan(options, recovered_session);
        if (feed_map_plan.kind != InitialFeedMapKind::None &&
            !author_feed_map_document(scheduler, first, feed_map_plan)) {
            std::cerr << "could not author the built-in feed map document\n";
            return false;
        }
        if (options.edit && !recovered_session &&
            !author_edit_document(scheduler, first, clip_source)) {
            std::cerr << "could not author the edit scene document\n";
            return false;
        }
    }
    return true;
}

// The project the editor opens with: the recent project, staged for the
// first frame, or a recovered session's baseline; and any recovery copy of
// unsaved work a previous run left.
[[nodiscard]] DirectorProject
open_director_project(cmd::DirectorScheduler &scheduler,
                      const PlaybackOptions &options, bool recovered_session) {
    std::optional<editor::ProjectFileRequest> pending_project_load;
    std::optional<doc::Root> pending_preloaded_project;
    std::optional<std::filesystem::path> recent_project_settings_file;
    std::vector<std::string> recent_project_paths;
    std::string project_path;
    StatusMessage project_message = recovered_session
                                        ? std::string{"RECOVERED UNSAVED CHANGES"}
                                        : std::string{};
    doc::Root saved_project_snapshot = scheduler.projected_document();
    bool project_explicitly_dirty{recovered_session};

    // A recovered Director WAL can contain edits made after the last explicit
    // project save. It is the newer, lossless source of truth, so never replace
    // it merely because a recent-project preference exists. The default WAL
    // may recover its path only when the saved content is identical; an
    // explicit WAL never borrows the global recent path. A fresh log may safely
    // stage the remembered project.
    if (options.edit) {
        const auto settings_file =
            persist::default_recent_project_settings_file();
        if (!settings_file) {
            report_recent_project_error("could not locate",
                                        settings_file.error());
        } else {
            recent_project_settings_file = settings_file.value();
            auto paths = persist::load_recent_project_paths(*recent_project_settings_file);
            if (paths) {
                for (const auto &path : paths.value()) {
                    recent_project_paths.push_back(native_path_to_utf8(path));
                }
            } else {
                report_recent_project_error("could not read", paths.error());
            }
            auto recent =
                persist::open_recent_project(*recent_project_settings_file);
            if (!recent) {
                if (recent.error().settings_error.has_value()) {
                    report_recent_project_error("could not read",
                                                *recent.error().settings_error);
                } else if (recent.error().project_error.has_value()) {
                    const auto &error = *recent.error().project_error;
                    std::cerr << "recent project is unavailable or invalid "
                                 "(code "
                              << static_cast<unsigned>(error.code) << ')';
                    if (error.system_error) {
                        std::cerr << ": " << error.system_error.message();
                    }
                    std::cerr << '\n';
                }
            } else if (recent.value().has_value()) {
                auto candidate = std::move(*recent.value());
                if (!recovered_session) {
                    pending_project_load = editor::ProjectFileRequest{
                        native_path_to_utf8(candidate.path)};
                    pending_preloaded_project = std::move(candidate.project);
                    project_message = "REOPENING PROJECT...";
                } else if (options.associate_recent_project_after_recovery &&
                           recovered_project_matches_saved_baseline(
                               candidate.project,
                               scheduler.projected_document())) {
                    // The recovered document agrees with the complete saved
                    // project content (apart from transient transport state),
                    // so this is a safe baseline and ordinary Ctrl+S target.
                    project_path = native_path_to_utf8(candidate.path);
                    saved_project_snapshot = std::move(candidate.project);
                    project_explicitly_dirty = false;
                    project_message = "RECOVERED PROJECT";
                    std::cerr << "recovered Director session matched the "
                                 "recent saved-project baseline\n";
                } else {
                    // A global recent pointer is not proof that a recovered WAL
                    // belongs to that file: the last recent-setting update may
                    // have failed after a successful save of another project.
                    // Keep recovery untitled and dirty so Ctrl+S cannot
                    // overwrite an unrelated project.
                    std::cerr << "recovered WAL left untitled; recent-project "
                                 "content/ownership was not verified\n";
                }
            }
        }
    }
    // Work a previous run changed and never saved. The copy is looked for
    // here, before the frame loop, and from then on only the autosave thread
    // touches the recovery folder.
    std::unique_ptr<ProjectAutosave> project_autosave;
    std::optional<ProjectRecovery> project_recovery;
    if (options.edit && recent_project_settings_file.has_value()) {
        try {
            const std::filesystem::path recovery_directory =
                recent_project_settings_file->parent_path() / "recovery";
            const std::string &opening = pending_project_load.has_value()
                                             ? pending_project_load->path
                                             : project_path;
            const doc::Root *const saved =
                pending_preloaded_project.has_value()
                    ? &*pending_preloaded_project
                    : !project_path.empty() ? &saved_project_snapshot
                                            : nullptr;
            project_recovery =
                find_project_recovery(recovery_directory, opening, saved);
            if (project_recovery.has_value()) {
                std::cerr << "found unsaved changes from "
                          << project_recovery->saved_at << " for "
                          << (project_recovery->project_path.empty()
                                  ? std::string{"an untitled project"}
                                  : project_recovery->project_path)
                          << '\n';
            }
            project_autosave =
                std::make_unique<ProjectAutosave>(recovery_directory);
        } catch (const std::exception &error) {
            std::cerr << "project recovery is unavailable: " << error.what()
                      << '\n';
        }
    }
    return DirectorProject{
        .pending_project_load = std::move(pending_project_load),
        .pending_preloaded_project = std::move(pending_preloaded_project),
        .recent_project_settings_file = std::move(recent_project_settings_file),
        .recent_project_paths = std::move(recent_project_paths),
        .project_path = std::move(project_path),
        .project_message = std::move(project_message),
        .saved_project_snapshot = std::move(saved_project_snapshot),
        .project_explicitly_dirty = project_explicitly_dirty,
        .project_autosave = std::move(project_autosave),
        .project_recovery = std::move(project_recovery),
    };
}

// What the Preferences panel shows: the stored settings, the ones this run
// is using, and which arguments displaced a stored value.
[[nodiscard]] editor::EditorPreferencesState
director_preferences_view(const PlaybackOptions &options) {
    editor::EditorPreferencesState preferences_view{};
    const auto &stored = options.stored_preferences;
    const auto &active = options.active_preferences;
    const auto editor_priority = [](persist::ProxyTranscodePriority value) {
        switch (value) {
        case persist::ProxyTranscodePriority::Background:
            return editor::EditorPreferences::TranscodePriority::Background;
        case persist::ProxyTranscodePriority::Balanced:
            return editor::EditorPreferences::TranscodePriority::Balanced;
        case persist::ProxyTranscodePriority::Fast:
            return editor::EditorPreferences::TranscodePriority::Fast;
        }
        return editor::EditorPreferences::TranscodePriority::Background;
    };
    preferences_view.stored = editor::EditorPreferences{
        stored.director_listen,
        stored.show_id,
        stored.director_epoch,
        !stored.lifecycle_password_key.empty(),
        stored.wal_path,
        stored.proxy_cache_directory,
        stored.proxy_cache_next_to_source,
        stored.proxy_cache_gibibytes,
        stored.output_buffer_frames,
        stored.output_read_ahead_frames,
        stored.playback_cache_mebibytes,
        stored.playback_trail_frames,
        editor_priority(stored.proxy_transcode_priority)};
    preferences_view.active = editor::EditorPreferences{
        active.director_listen,
        active.show_id,
        active.director_epoch,
        !net::lifecycle_key_is_unsecured(options.lifecycle_secret),
        active.wal_path,
        active.proxy_cache_directory,
        active.proxy_cache_next_to_source,
        active.proxy_cache_gibibytes,
        active.output_buffer_frames,
        active.output_read_ahead_frames,
        active.playback_cache_mebibytes,
        active.playback_trail_frames,
        editor_priority(active.proxy_transcode_priority)};
    // A field is only "overridden" when an argument actually displaced a
    // stored value; an argument matching the setting is not a conflict.
    const auto displaced = [](bool from_command_line,
                              std::string_view stored_value,
                              std::string_view active_value) {
        return from_command_line && !stored_value.empty() &&
               stored_value != active_value;
    };
    preferences_view.director_listen_overridden =
        displaced(options.director_listen_from_command_line,
                  stored.director_listen, active.director_listen);
    preferences_view.show_id_overridden = displaced(
        options.show_id_from_command_line, stored.show_id, active.show_id);
    preferences_view.director_epoch_overridden =
        displaced(options.director_epoch_from_command_line,
                  stored.director_epoch, active.director_epoch);
    preferences_view.render_node_password_overridden =
        options.lifecycle_password_from_command_line;
    preferences_view.wal_path_overridden =
        displaced(options.wal_path_from_command_line, stored.wal_path,
                  active.wal_path);
    return preferences_view;
}

} // namespace

// Start-up builds the show state in the order it needs and stops on the
// first thing that fails; nothing after the documents are authored can.
// The show state then runs both of its threads until the show ends, and is
// torn down in reverse of the order it was built in.
int run_director_show(cmd::DirectorScheduler &scheduler,
                      persist::CommandLog &command_log,
                      persist::FrameDurability frame_durability,
                      net::DirectorSessionHub &hub,
                      net::DirectorFrameBarrier &barrier,
                      net::DirectorSessionService *session_service,
                      const PlaybackOptions &options,
                      const volatile std::sig_atomic_t &stop_requested) {
    // Recovery affects whether either build may author demo fallback content;
    // it is not a GUI-only project-loading concern.
    const bool recovered_session =
        command_log.recovery_report().entry_count != 0U;

    DirectorServices services;
    if (const PhaseExit exit = open_director_services(options, services)) {
        return *exit;
    }
    std::optional<DirectorClocks> clocks =
        start_director_clocks(scheduler, options, recovered_session);
    if (!clocks.has_value()) {
        return 1;
    }
    if (!author_built_in_documents(scheduler, options, recovered_session,
                                   services.clip_source)) {
        return 1;
    }

    server::ProxyGenerationService *const proxy_artifacts =
        services.director_proxy_artifacts.get();
    const core::u64 interval =
        status_interval(options, clocks->transport.anchor().rate);
    // Built member by member in declaration order; the project is opened in
    // its place in that order, after the linked-scene services and before
    // the cluster diagnostics.
    DirectorShowLoop loop{
        .scheduler = scheduler,
        .command_log = command_log,
        .frame_durability = frame_durability,
        .hub = hub,
        .barrier = barrier,
        .session_service = session_service,
        .options = options,
        .stop_requested = stop_requested,
        .presentation =
            {
                .presenter = std::move(services.presenter),
                .director_proxy_artifacts =
                    std::move(services.director_proxy_artifacts),
                .director_proxy_generator =
                    std::move(services.director_proxy_generator),
                .director_proxy_playback =
                    ProxyPlaybackService{proxy_artifacts},
            },
        .camera_tracking = {},
        .editor_ui =
            {
                .editor = std::move(services.editor),
                .lifecycle_controller = std::move(services.lifecycle_controller),
                .discovery_browser = std::move(services.discovery_browser),
                .processor_monitor = std::move(services.processor_monitor),
                .discovery_error = services.discovery_error,
                .thumbnail_service = std::move(services.thumbnail_service),
                .plateset_motion = std::move(services.plateset_motion),
                .workspace_layout_file =
                    std::move(services.workspace_layout_file),
                .preferences_view = director_preferences_view(options),
                .stored_password_key =
                    options.stored_preferences.lifecycle_password_key,
            },
        .timing =
            {
                .pacer = std::move(clocks->pacer),
                .transport = std::move(clocks->transport),
                .interval = interval,
                .autoplay_pending = options.autoplay &&
                                    !clocks->restored_recovered_transport,
            },
        .linked_scenes =
            {
                .blender_links =
                    BlenderLinks{path_utf8(link_resource_directory({}))},
            },
        .project = open_director_project(scheduler, options, recovered_session),
        .cluster_state =
            {
                .cluster_diagnostics = ClusterDiagnosticLog{
                    cluster_diagnostics_path(command_log.path())},
            },
    };
    if (!loop.cluster_state.cluster_diagnostics.available()) {
        std::cerr << "cluster diagnostics unavailable at "
                  << loop.cluster_state.cluster_diagnostics.path().string()
                  << '\n';
    }
    return loop.run();
}

} // namespace mediaserver::app
