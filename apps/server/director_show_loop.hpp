#pragma once

// The Director's frame loops, split into named phases.
//
// run_director_show owns every piece of show state and builds it in the order
// start-up needs. DirectorShowLoop names that state by reference, and two
// threads work on it:
//
//   The sealing thread (control_loop) wakes at every show boundary, paces,
//   seals the control frames that are due, retires the ones the cohort has
//   finished and samples the camera trackers. Nothing else: it never draws,
//   evaluates a scene or opens a file, because what it sends is what every
//   node presents.
//
//   The show thread (show_loop) does the rest, in this order: evaluate the
//   committed frame, refresh the editor, present, author the operator's input
//   onto the next control frame, report. It is as slow as the scene, the GPU
//   and the operator's panels make it.
//
// They take turns through `authority_gate` (authority_gate.hpp). The show
// thread is inside the gate for all of its document work and leaves it -
// AuthorityGate::Away - around what can block: drawing the editor,
// presenting, and writing files. Reading a project is on neither thread;
// ProjectLoader does it and the show thread adopts the answer.
//
// What the sealing thread touches is listed at control_loop. The show thread
// may leave the gate only while nothing it handed out refers to that state;
// what the sealing thread has to tell the operator therefore goes through
// SealerNotes and is taken over inside the gate, never written into a string
// the editor may be drawing.
//
// Values that only live for one iteration are in DirectorTick and
// ControlTick; the editor projection's inputs are in EditorViewInputs.

#include "authority_gate.hpp"

#include "camera_prediction.hpp"
#include "clip_clipboard.hpp"
#include "cluster_observability.hpp"
#include "edit_coalescing_policy.hpp"
#include "key_clipboard.hpp"
#include "playback.hpp"
#include "playback_media.hpp"
#include "playback_runtime.hpp"
#include "project_assets.hpp"
#include "project_autosave.hpp"
#include "project_loader.hpp"
#include "proxy_playback.hpp"
#include "renderer_lockstep.hpp"
#include "status_message.hpp"
#include "tracker_listener.hpp"

#include <mediaserver/assets/asset_model.hpp>
#include <mediaserver/assets/asset_registry.hpp>
#include <mediaserver/cmd/director_scheduler.hpp>
#include <mediaserver/compositor/compositor_model.hpp>
#include <mediaserver/core/asset_publication.hpp>
#include <mediaserver/net/director_frame_barrier.hpp>
#include <mediaserver/net/director_session_hub.hpp>
#include <mediaserver/net/director_session_service.hpp>
#include <mediaserver/output/feed_map_model.hpp>
#include <mediaserver/persist/command_log.hpp>
#include <mediaserver/persist/durable_director.hpp>
#include <mediaserver/scene/scene_model.hpp>
#include <mediaserver/scene/selection_set.hpp>
#include <mediaserver/show/presenter.hpp>
#include <mediaserver/show/show_clock.hpp>
#include <mediaserver/show/switcher_state.hpp>
#include <mediaserver/show/test_pattern.hpp>
#include <mediaserver/show/transport_authority.hpp>
#include <mediaserver/show/transport_state.hpp>
#include <mediaserver/sync/sync_policy_model.hpp>
#include <mediaserver/sync/sync_readiness.hpp>
#include <mediaserver/sync/sync_status.hpp>
#include <mediaserver/topology/hardware_map_model.hpp>
#include <mediaserver/topology/hardware_runtime.hpp>

#include "blender_links.hpp"
#include "cluster_lifecycle_controller.hpp"
#include "director_live_data.hpp"
#include "history_labels.hpp"
#include "plateset_motion_service.hpp"
#include "thumbnail_service.hpp"
#include <mediaserver/editor/editor_shell.hpp>
#include <mediaserver/net/cluster_discovery.hpp>
#include <mediaserver/devices/processor_monitor.hpp>
#include <mediaserver/render/blender_discovery.hpp>
#include <mediaserver/render/linked_publication.hpp>
#include <mediaserver/render/linked_scene_ingest.hpp>
#include <mediaserver/render/media_source.hpp>
#include <mediaserver/render/render_conformance.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace mediaserver::app {

// How often the editor is redrawn when the show itself does not ask sooner.
constexpr auto editor_refresh_interval = std::chrono::nanoseconds{16'666'667};

struct PendingClipPaste final {
    editor::ClipClipboardRequest request;
    ClipClipboard snapshot;
};

struct PendingKeyPaste final {
    editor::KeyClipboardRequest request;
    KeyClipboard snapshot;
};

// The latest evaluated physical-timing picture. It is refreshed once per
// Director tick and read by both the operator surface and the diagnostic
// stream, so those two can never disagree about what was proven.
struct DirectorSyncView final {
    sync::SyncPolicy policy{};
    sync::SyncTopology topology{};
    sync::SyncStatusSnapshot status{};
    sync::SyncReadiness readiness{};
};

// One wake of the sealing thread: when it woke and how many frames are due.
struct ControlTick final {
    Clock::time_point now{};
    core::u64 due{};
    core::u64 sealed{};
};

// What the sealing thread has to say to the operator or hand to the show
// thread. Written and taken inside the gate.
struct SealerNotes final {
    std::optional<StatusMessage> project_message;
    std::optional<std::string> publication_message;
    // The sealing thread stopped, with the process exit code it stopped on,
    // or with the exception that stopped it.
    std::optional<int> exit;
    std::exception_ptr failure;
    // It sealed the last of --run-frames and will seal no more.
    bool finished{};
};

// Which camera follows which tracker feed, as of the frame the show thread
// last evaluated. The sealing thread samples every feed against it at each
// boundary; it is at most the show thread's own lag behind the document.
struct TrackingPlan final {
    std::vector<scene::TrackingSource> sources;
    std::vector<scene::TrackedCameraView> cameras;
    scene::IcvfxSettings icvfx{};
};

// Values one show-thread iteration derives and several phases read: the
// committed frame the Director evaluated, and what it found there.
struct DirectorTick final {
    Clock::time_point now{};
    // Control frames sealed since the previous iteration looked.
    core::u64 sealed_this_iteration = 0U;

    cmd::FrameNumber control_frame{};
    show::TestPatternInput input{};
    show::ShowFrame stage_show_frame{};
    bool stage_playing{};
    bool render_scene{};
    bool needs_scene{};
    scene::Scene scene_frame;
    core::u64 authored_scene_digest{};
    scene::Scene stage_scene_frame;
    // The Stage scene at a dragged Timeline edit's edit point with the edit
    // applied, drawn by the Stage views in place of stage_scene_frame.
    // Editor-only: never replicated, digested or put on an output.
    std::optional<scene::Scene> stage_view_frame;
    // Said over the Stage while it draws stage_view_frame.
    std::string stage_view_caption;
    scene::Scene transition_from_frame;
    scene::Scene transition_to_frame;
    std::vector<scene::SceneInfo> scene_infos;
    std::optional<show::SwitcherAnchor> switcher_anchor;
    show::SwitcherProgress switcher_progress{};
    // A Loop cue's crossfade on Program, mixed through the same frames
    // as a switcher dissolve without being one.
    std::optional<show::TransportBlend> loop_blend;
    output::FeedMap feed_map;
    topology::HardwareMap hardware_map;
    // The graph of the scene on the Stage - the one the Compositor panel
    // edits. Program renders its own, which is the same object except while
    // Preview is showing a different scene.
    compositor::CompositorGraph compositor_graph;
    compositor::CompositorGraph program_compositor_graph;
    compositor::CompositorGraph transition_from_graph;
    compositor::CompositorGraph transition_to_graph;
    scene::SceneId stage_scene{};
    show::PresenterStatus status{show::PresenterStatus::Skipped};
    bool handled = false;
    bool fast_show{};
};

// What operator input is authored against on the first frame of a batch.
struct OperatorFrame final {
    cmd::FrameNumber frame{};
    core::u64 through{};
    bool project_loaded_this_frame = false;
    // The switcher as authored before any of this frame's edits.
    std::optional<show::SwitcherAnchor> projected_switcher;
    bool scene_edits_locked = false;
};

// Everything one editor refresh hands to EditorShell::frame. The shell
// borrows these (and views into them) for the duration of the call, so they
// live together until it returns.
struct EditorViewInputs final {
    editor::EditorTimeline timeline{};
    std::vector<scene::ClipPlacement> stage_clips;
    std::vector<scene::TimelineLane> stage_lanes;
    std::vector<scene::TimelineMarker> stage_markers;
    std::vector<scene::SelectionSetSummary> selection_set_summaries;
    std::vector<scene::TrackingSource> authored_tracking_sources;
    std::vector<editor::ElementInfo> elements;
    std::vector<scene::EffectInstance> effects;
    std::vector<scene::ChannelKeyframes> keyframes;
    editor::EditorSwitcherState switcher_view{};
    std::shared_ptr<const render::BlenderDiscoveryState> blender_state;
    std::string blender_preview_instance;
    editor::EditorProjectState project_view{};
    std::vector<editor::OutputMonitorState::Node> output_nodes;
    topology::HardwareRuntimeSnapshot hardware_runtime;
    scene::RendererSettings renderer{};
    editor::OutputMonitorState output_monitor{};
    editor::ProjectSettingsState project_settings_view{};
    std::vector<editor::LibraryThumbnailObservation> thumbnail_observations;
    std::vector<editor::TimelineFilmstripObservation> filmstrip_observations;
    editor::AssetViewerInput asset_viewer{};
};

enum class PaceOutcome : core::u8 {
    Ready,
    Retry,
    Failed,
};

// A phase that can end the show returns the process exit code it ends with.
using PhaseExit = std::optional<int>;

struct DirectorShowLoop final {
    cmd::DirectorScheduler &scheduler;
    persist::CommandLog &command_log;
    persist::FrameDurability &frame_durability;
    net::DirectorSessionHub &hub;
    net::DirectorFrameBarrier &barrier;
    net::DirectorSessionService *const session_service;
    const PlaybackOptions &options;
    const volatile std::sig_atomic_t &stop_requested;

    std::unique_ptr<show::Presenter> &presenter;
    std::unique_ptr<ProxyGenerationWorker> &director_proxy_generator;
    ProxyPlaybackService &director_proxy_playback;
    std::vector<ProxyPlacementObservation> &director_proxy_observations;
    server::TrackerListenerPool &tracker_listeners;
    TrackedCameraChannels &director_pose_channels;
    server::DirectorPosePredictors &director_pose_predictors;
    core::u64 &director_poses_sent;
    core::u64 &last_replicated_pose_frame;
    std::unique_ptr<editor::EditorShell> &editor;
    std::unique_ptr<ClusterLifecycleController> &lifecycle_controller;
    std::unique_ptr<net::ClusterDiscoveryBrowser> &discovery_browser;
    std::error_code &discovery_error;
    // Polls the LED processors on the map and searches for more.
    std::unique_ptr<devices::ProcessorMonitor> &processor_monitor;
    std::unique_ptr<server::ThumbnailService> &thumbnail_service;
    std::unique_ptr<server::PlatesetMotionService> &plateset_motion;
    std::vector<assets::DerivativeKey> &retained_thumbnail_keys;
    std::vector<assets::DerivativeKey> &retained_filmstrip_keys;
    std::vector<editor::LibraryProxyRuntimeObservation> &library_proxy_runtime;
    Clock::time_point &next_output_media_projection;
    Clock::time_point &next_editor_refresh;
    std::optional<cmd::FrameNumber> &last_editor_control_frame;
    core::u64 &editor_frame_calls;
    std::optional<std::filesystem::path> &workspace_layout_file;
    show::ShowClock &pacer;
    sync::DirectorClockStatus &director_clock;
    show::VideoReferenceCadence &director_reference;
    show::TransportAuthority &transport;
    std::deque<net::DirectorFrameBarrierId> &tracked;
    std::vector<show::PresenterCommand> &operator_commands;
    std::vector<editor::EditIntent> &pending_edits;
    std::vector<editor::WorldEdit> &pending_world_edits;
    std::optional<editor::HistoryRequest> &pending_history;
    std::optional<core::u64> &pending_seek;
    std::optional<core::u64> &pending_preview_seek;
    std::vector<show::PresenterCommand> &preview_commands;
    std::optional<editor::TimelineEditPreview> &stage_edit_request;
    std::optional<scene::SoloFilter> &stage_solo_request;
    std::optional<editor::RangeRequest> &pending_range;
    std::optional<editor::ShowRateRequest> &pending_show_rate;
    std::vector<editor::KeyIntent> &pending_keys;
    std::vector<editor::KeyMove> &pending_key_moves;
    std::optional<editor::KeyDuplicateRequest> &pending_key_duplicate;
    std::optional<editor::KeyBatchRequest> &pending_key_batch;
    std::optional<editor::TimelineKeyScalePreview> &key_scale_preview;
    std::optional<editor::ProjectSettingsEdit> &pending_project_settings;
    std::vector<editor::ClipTimingEdit> &pending_clip_timings;
    std::vector<editor::ClipSplitIntent> &pending_clip_splits;
    std::vector<editor::PlatesetPlaceIntent> &pending_plateset_places;
    std::vector<editor::PlatesetSwapIntent> &pending_plateset_swaps;
    std::vector<editor::TimelineLaneEditIntent> &pending_lane_edits;
    std::vector<editor::TimelineMarkerEditIntent> &pending_marker_edits;
    std::optional<bool> &pending_cues_armed;
    std::vector<editor::TimelineLayerOrderIntent> &pending_layer_orders;
    std::vector<editor::ElementFlagIntent> &pending_element_flags;
    std::vector<editor::ElementRenameIntent> &pending_renames;
    std::vector<editor::ElementHighlightIntent> &pending_highlights;
    bool &pending_asset_rescan;
    std::vector<editor::TimelineEditIntent> &pending_timeline_edits;
    std::optional<editor::GroupEditIntent> &pending_group_edit;
    std::optional<editor::SelectionSetEditIntent> &pending_selection_set_edit;
    std::optional<editor::MaskEditIntent> &pending_mask_edit;
    ClipClipboard &clip_clipboard;
    std::optional<doc::Root> &linked_clipboard;
    std::optional<editor::ClipClipboardRequest> &pending_linked_paste;
    std::optional<PendingClipPaste> &pending_clip_paste;
    std::vector<editor::SceneDuplicateRequest> &pending_scene_duplicates;
    KeyClipboard &key_clipboard;
    std::optional<PendingKeyPaste> &pending_key_paste;
    std::vector<editor::PropertyEdit> &pending_properties;
    std::vector<editor::GenericEdit> &pending_generics;
    std::vector<editor::LockEdit> &pending_locks;
    std::vector<editor::AddIntent> &pending_adds;
    std::vector<editor::AssetImportIntent> &pending_asset_imports;
    std::vector<editor::AssetRevisionIntent> &pending_asset_revisions;
    std::vector<editor::AssetDeleteIntent> &pending_asset_deletes;
    std::vector<editor::AssetProxyEditIntent> &pending_asset_proxy_edits;
    std::vector<editor::AssetLibraryEditIntent> &pending_asset_library_edits;
    std::vector<editor::SourceReplacementIntent> &pending_source_replacements;
    std::vector<editor::EffectIntent> &pending_effects;
    std::vector<editor::FilmGrainEffectEditIntent> &pending_film_grain_effect_edits;
    std::vector<editor::EffectDeleteIntent> &pending_effect_deletes;
    std::optional<editor::SwitcherRequest> &pending_switcher;
    std::vector<editor::HardwarePlaceRequest> &pending_hardware_places;
    std::vector<editor::HardwareMoveRequest> &pending_hardware_moves;
    std::vector<editor::HardwareLinkRequest> &pending_hardware_links;
    std::vector<editor::HardwarePropertyEdit> &pending_hardware_properties;
    std::vector<editor::HardwareLinkRegionEdit> &pending_hardware_link_regions;
    std::vector<editor::HardwareWallsRequest> &pending_hardware_walls;
    std::optional<editor::HardwareControlPortEdit> &pending_hardware_control_port;
    std::optional<editor::HardwareCanvasEdit> &pending_hardware_canvas;
    std::optional<editor::HardwareSyncPolicyEdit> &pending_sync_policy;
    std::vector<editor::HardwareOutputBindingEdit> &pending_hardware_output_binding_edits;
    std::vector<editor::HardwareOutputBindingDelete> &pending_hardware_output_binding_deletes;
    std::vector<editor::HardwareDeleteRequest> &pending_hardware_deletes;
    std::vector<editor::FeedMapAddRequest> &pending_feed_map_adds;
    std::vector<editor::FeedMapRectEdit> &pending_feed_map_edits;
    std::vector<editor::FeedMapDeleteRequest> &pending_feed_map_deletes;
    std::vector<editor::FeedProjectionEdit> &pending_feed_projection_edits;
    std::vector<editor::FeedOrganizeRequest> &pending_feed_organize;
    std::optional<editor::FeedLayoutRequest> &pending_feed_layout;
    std::optional<editor::FeedStageEditRequest> &pending_feed_stage;
    std::vector<editor::FeedSurfaceAddRequest> &pending_feed_surface_adds;
    std::vector<editor::FeedSurfaceEditRequest> &pending_feed_surface_edits;
    std::vector<editor::FeedSurfaceDeleteRequest> &pending_feed_surface_deletes;
    std::vector<editor::CompositorAddIntent> &pending_compositor_adds;
    std::vector<editor::CompositorMoveIntent> &pending_compositor_moves;
    std::optional<editor::CompositorClipboardIntent> &pending_compositor_clipboard;
    std::optional<editor::CompositorRenameIntent> &pending_compositor_rename;
    std::optional<editor::CompositorCommentIntent> &pending_compositor_comment;
    std::optional<editor::CompositorCollapseIntent> &pending_compositor_collapse;
    std::optional<editor::CompositorBypassIntent> &pending_compositor_bypass;
    std::optional<editor::CompositorReorderIntent> &pending_compositor_reorder;
    // The Compositor's copied nodes, wires and comment boxes: Director-local,
    // never replicated, and cleared when another project is loaded.
    std::vector<doc::Node> &compositor_clipboard;
    std::optional<editor::CompositorConnectIntent> &pending_compositor_connect;
    std::optional<editor::CompositorRewireIntent> &pending_compositor_rewire;
    std::optional<editor::CompositorWaypointIntent> &pending_compositor_waypoints;
    std::optional<editor::CompositorPropertyEditIntent> &pending_compositor_property;
    std::optional<editor::CompositorDeleteIntent> &pending_compositor_delete;
    core::u64 &pending_compositor_gesture;
    std::vector<doc::NodeId> &pending_deletes;
    core::u64 &pending_delete_gesture;
    std::optional<editor::ProjectFileRequest> &pending_project_save;
    std::optional<editor::ProjectFileRequest> &pending_project_load;
    EditCoalescingPolicy &editor_coalescing_policy;
    std::map<core::u64, EditCoalescingPlan> &pending_editor_coalescing;
    bool &pending_editor_coalescing_close;
    // The scene and compositor history the editor draws, rebuilt only when a
    // context's history revision moves.
    HistoryDescriptions &history_descriptions;
    editor::HistoryState &history_state;
    std::optional<doc::Root> &pending_preloaded_project;
    std::optional<std::filesystem::path> &recent_project_settings_file;
    std::vector<std::string> &recent_project_paths;
    std::string &project_path;
    StatusMessage &project_message;
    doc::Root &saved_project_snapshot;
    bool &project_explicitly_dirty;
    core::u64 &project_generation;
    // Recovery copies of unsaved work, and the copy found at start-up that
    // the operator has not answered for yet.
    std::unique_ptr<ProjectAutosave> &project_autosave;
    std::optional<ProjectRecovery> &project_recovery;
    render::LinkedSceneIngest &linked_ingest;
    BlenderLinks &blender_links;
    std::string &blender_store_project;
    core::u64 &blender_link_transactions;
    std::string &unsaved_blender_name;
    std::deque<BlenderLinks::Created> &blender_scene_requests;
    std::optional<BlenderLinks::Created> &blender_scene_creating;
    std::vector<BlenderAssociation> &blender_associations;
    doc::Root &blender_association_root;
    std::string &deferred_blender_connect;
    std::string &deferred_blender_resync;
    std::optional<scene::SceneId> &deferred_blender_open;
    std::string &blender_connection_error;
    render::LinkedPublication &linked_publication;
    render::PublicationVerification &director_publication_verification;
    std::optional<std::string> &pending_publication_storage;
    bool &pending_publication;
    bool &pending_publication_cancel;
    bool &pending_publication_rollback;
    bool &publication_staging;
    core::u64 &publication_project;
    core::u64 &publication_activation;
    doc::NodeId &publication_program;
    std::string &publication_message;
    std::string &publication_storage;
    std::string &publication_message_shown;
    std::string &scene_link_details;
    std::string &scene_link_diagnostics;
    std::vector<BlenderLinks::View> &blender_views;
    std::vector<scene::SceneInfo> &listed_scenes;
    std::vector<editor::BlenderSceneState> &blender_scene_states;
    std::vector<std::pair<std::string, std::string>> &blender_bound_names;
    std::string &publication_default_storage;
    doc::Root &linked_ingest_base;
    scene::SceneId &linked_ingest_target;
    core::u64 &linked_ingest_project;
    core::u64 &linked_ingest_gesture;
    core::u64 &next_new_node;
    bool &rehearsal_mode;
    std::optional<show::TransportAuthority> &preview_transport;
    std::optional<show::TransportAnchor> &authored;
    core::u64 &interval;
    core::u64 &sealed;
    core::u64 &since_status;
    core::u64 &anchors;
    core::u64 &present_failures;
    core::u32 &configured_cluster_nodes;
    bool &cluster_configuration_authored;
    ClusterDiagnosticLog &cluster_diagnostics;
    DirectorSyncView &director_sync;
    std::vector<editor::NodeTrackingObservation> &director_node_tracking;
    sync::SyncPolicyModel &director_sync_model;
    core::u64 &director_sync_version;
    bool &director_sync_loaded;
    net::RuntimeRendererReadiness &observed_local_renderer;
    server::RendererLockstep &director_renderer_lockstep;
    core::u64 &conformance_request;
    render::RenderConformanceService &director_conformance;
    std::optional<std::pair<doc::NodeId, core::u64>> &pending_asset_commit;
    core::u64 &last_asset_commit_frame;
    core::u64 &last_asset_commit_digest;
    doc::NodeId &last_asset_commit_stage;
    core::AssetCohort &director_asset_cohort;
    std::optional<core::u32> &asset_waiting_node;
    core::AssetCohort &logged_asset_cohort;
    bool &autoplay_pending;
    bool &closed;
    scene::SceneModel &scene_model;
    core::u64 &scene_version;
    bool &scene_loaded;
    std::optional<core::u64> &cue_version;
    bool &cued_preview;
    show::FrameRate &cued_rate;
    output::FeedMapModel &feed_model;
    core::u64 &feed_version;
    bool &feed_loaded;
    topology::HardwareMapModel &hardware_model;
    core::u64 &hardware_version;
    bool &hardware_loaded;
    assets::AssetModel &asset_model;
    assets::AssetRegistry &director_asset_registry;
    assets::AssetRegistry &director_playback_asset_registry;
    core::u64 &asset_version;
    core::u64 &asset_registry_digest;
    core::u64 &asset_manifest_digest;
    bool &assets_loaded;
    ProjectAssetAvailability &director_asset_availability;
    // Library sources found changed by the last RESCAN, and those of them
    // the document still records at their old revision.
    std::vector<ChangedLibrarySource> &changed_library_sources;
    std::vector<doc::NodeId> &changed_library_assets;
    editor::EditorPreferencesState &preferences_view;
    std::string &stored_password_key;
    compositor::CompositorModel &compositor_model;
    core::u64 &compositor_version;
    bool &compositor_loaded;

    // Owned by the loop rather than bound to playback.cpp locals.

    // The turn-taking between the two threads; see the top of this file.
    AuthorityGate authority_gate{};
    // Each thread's own waiter. The other thread only ever calls notify():
    // the sealing thread on the show thread's after sealing, and the show
    // thread on the sealing thread's to stop it.
    show::FrameWaiter frame_waiter{};
    show::FrameWaiter seal_waiter{};
    std::atomic<bool> sealing_stopped{};
    SealerNotes sealer_notes{};
    // How many sealed frames the show thread had seen when it last evaluated.
    core::u64 evaluated_sealed{};
    // The control frame operator input was last authored onto. One pass per
    // frame: a second would author into a transaction the first already
    // closed, so input that arrives meanwhile waits for the next frame, as it
    // always waited for the next boundary.
    std::optional<cmd::FrameNumber> operator_input_frame{};
    // The rate the frame carrying that input changes the show to. The
    // sealing thread re-anchors its pacer once that frame is sealed.
    std::optional<show::FrameRate> repace_after_seal{};
    // The Director's own house reference, read from its presenter by the show
    // thread - the only thread that may call the presenter - and paced from
    // by the sealing thread.
    show::VideoReferenceSample director_video_reference{
        show::VideoReferenceState::Unsupported, 0U};
    TrackingPlan tracking_plan{};
    show::BoundaryLateness boundary_lateness{};
    ControlBacklogWatch backlog_watch{};
    core::u64 reported_lockstep_demotions{};
    // Whether the editor's Program and Stage views last asked for the
    // source instead of working proxies. Director-local and never part of a
    // digest: a render node always decodes what the project asks for.
    bool editor_program_full_media{};
    bool editor_stage_full_media{};
    // What those views drew on the last evaluated frame.
    ViewProxySummary program_view_proxies{};
    ViewProxySummary stage_view_proxies{};
    // The Timeline's cache bar. A placement off air has no evaluated media
    // to say which file it decodes, so the last one seen on air is kept.
    struct TimelineDecodeSource final {
        std::string document_source;
        std::string decode_source;
        core::i64 offset{};
    };
    std::map<doc::NodeId, TimelineDecodeSource> timeline_decode_sources{};
    // The newest decode-residency snapshot, held while the scheduler is busy.
    std::vector<std::string> timeline_ready_sources{};
    std::vector<render::MediaReadyFrames> timeline_ready_frames{};
    // The Asset Viewer: what it last asked to see, the scene that shows it
    // and which file that is, and the ranges it cut into tracks that wait
    // for the next sealed frame. Director-local; nothing here is replicated.
    std::optional<editor::AssetViewerRequest> asset_viewer_request{};
    // The plateset the Asset Viewer had open last frame.
    std::optional<doc::NodeId> plateset_viewed{};
    std::optional<scene::Scene> asset_viewer_frame{};
    editor::AssetViewerRendition asset_viewer_rendition{
        editor::AssetViewerRendition::None};
    std::vector<editor::SourceRangeEditIntent> pending_source_edits{};
    // The laser pointer picture the editor last reported, waiting for the
    // next authoring pass to stamp it with its control frame and send it;
    // and the last one sent, so an unchanged picture is not sent again.
    std::optional<show::PointerOverlay> queued_pointer_overlay{};
    std::optional<show::PointerOverlay> sent_pointer_overlay{};
    // Who asked for the project load now pending. The start-up reopen and a
    // recovery leave the recovery copy alone; an operator's own Open or New
    // gave the previous project's changes up, so its copy goes.
    enum class ProjectLoadOrigin : core::u8 { Startup, Operator, Recovery };
    ProjectLoadOrigin pending_load_origin{ProjectLoadOrigin::Startup};
    // Reads and prepares a project off both loops. The request in flight is
    // the only one whose answer is adopted.
    ProjectLoader project_loader{};
    struct ProjectLoadInFlight final {
        core::u64 ticket{};
        ProjectLoadOrigin origin{ProjectLoadOrigin::Operator};
    };
    std::optional<ProjectLoadInFlight> project_load_in_flight{};
    // A Save the authoring pass prepared: the document as it will be written
    // and the projected document it was taken from. Written to disk by
    // write_project_files, outside the gate.
    struct ProjectWrite final {
        editor::ProjectFileRequest request;
        doc::Root content;
        doc::Root projected;
    };
    std::optional<ProjectWrite> project_write{};
    // A project path to put at the head of the recent list, likewise.
    std::optional<std::string> recent_project_to_remember{};
    core::u64 reported_autosave_failures{};
    // What the project needs on disk, as the editor's panels read it. Kept
    // across wakes and collected again only when the document or the asset
    // registry changes.
    // The Director's own asset check, asked on a thread of its own, and
    // whether a RESCAN is waiting for the frame that carries it to be
    // evaluated.
    ProjectAssetReadiness asset_check{};
    bool asset_check_requested{};
    ProjectAssetManifest editor_asset_manifest{};
    core::u64 editor_asset_manifest_version{};
    bool editor_asset_manifest_stale{true};
    // Operator requests refused since start-up, for the stopping report.
    core::u64 refused_operator_requests{};
    // The complete curved and UV-mesh wall geometry the Live Data panel
    // reports plate rectangles over. Read on the editor refresh; imported
    // files load on the projection cache's own worker.
    DirectorSurfaceMeshes live_data_surface_meshes{};

    // Runs both threads until stopped, closed or out of run frames; returns
    // the exit code. The caller's thread becomes the show thread.
    [[nodiscard]] int run();

    // director_show_loop.cpp: the sealing thread.
    //
    // Inside the gate it reads and writes: scheduler, hub, barrier, tracked,
    // pacer, director_clock and the reference counters, transport and
    // preview_transport (settling), authored, anchors, sealed, interval,
    // since_status, repace_after_seal, the asset commit and publication
    // permit state (pending_asset_commit, last_asset_commit_*,
    // publication_activation), pending_asset_rescan, asset_check_requested,
    // the editor coalescing policy and its pending close, boundary_lateness,
    // backlog_watch, reported_lockstep_demotions and sealer_notes; and for
    // tracking, tracker_listeners (sampling), director_pose_predictors,
    // director_pose_channels, director_poses_sent and
    // last_replicated_pose_frame. It reads options, director_sync.policy,
    // director_video_reference, tracking_plan and
    // observed_local_renderer.assets.
    void control_loop();
    [[nodiscard]] PaceOutcome pace(ControlTick &tick);
    [[nodiscard]] PhaseExit seal_due_frames(ControlTick &tick);
    void sample_tracked_cameras(cmd::FrameNumber control_frame);

    // director_show_loop.cpp: the show thread's loop and shared evaluations.
    [[nodiscard]] int show_loop();
    void adopt_sealer_notes();
    void sample_director_video_reference() noexcept;
    [[nodiscard]] PhaseExit author_operator_input();
    [[nodiscard]] PhaseExit apply_operator_input(cmd::FrameNumber frame,
                                                 core::u64 through);
    [[nodiscard]] server::RendererLockstep
    evaluate_renderer_lockstep(const scene::RendererSettings &source,
                               const topology::HardwareMap &hardware) noexcept;
    [[nodiscard]] sync::SyncReadiness evaluate_sync_gate(bool assets_adopted,
                                                         bool renderer_ready);
    [[nodiscard]] bool program_sync_held() noexcept;
    [[nodiscard]] ClusterObservation observe_cluster(core::u64 show_frame);

    // director_frame_evaluation.cpp: the committed frame after sealing.
    void begin_frame(DirectorTick &tick);
    [[nodiscard]] PhaseExit evaluate_scene(DirectorTick &tick);
    void evaluate_feed_and_sync(DirectorTick &tick);
    void observe_asset_cohort(DirectorTick &tick);
    [[nodiscard]] PhaseExit present_output(DirectorTick &tick);

    // director_show_status.cpp: console status lines.
    void print_status(DirectorTick &tick);
    void report_backlog(ControlBacklogEvent event);
    void report_lockstep_demotions();
    void report_stopping();

    // director_operator_input.cpp: project, transport and switcher requests.
    [[nodiscard]] EditCoalescingPlan *coalescing_for(core::u64 gesture);
    void remember_recent_project(std::string_view path);
    void clear_pending_project_authoring();
    // Drops every queued editor request, keeping the clipboards and views.
    void drop_pending_requests();
    // Turns a request the document refused into a message for the operator
    // instead of the end of the show.
    void refuse_operator_request(std::string_view what, cmd::FrameNumber frame);
    // Queues a recovery copy of a changed project; never touches the disk.
    void autosave_project(const DirectorTick &tick);
    void enter_preview(cmd::FrameNumber at);
    void leave_preview() noexcept;
    [[nodiscard]] doc::NodeId scene_being_authored(const OperatorFrame &op);
    [[nodiscard]] PhaseExit apply_project_load(OperatorFrame &op);
    void adopt_loaded_project(OperatorFrame &op, LoadedProject loaded,
                              ProjectLoadOrigin origin);
    // Whether a project is on its way in: asked for, or being read.
    [[nodiscard]] bool project_load_pending() const noexcept {
        return pending_project_load.has_value() ||
               project_load_in_flight.has_value();
    }
    void apply_preview_transport(OperatorFrame &op);
    void prepare_authoring_context(OperatorFrame &op);
    [[nodiscard]] PhaseExit apply_switcher_request(OperatorFrame &op);
    [[nodiscard]] PhaseExit apply_show_timing_requests(OperatorFrame &op);
    [[nodiscard]] PhaseExit apply_history_request(OperatorFrame &op);
    void refresh_history_state();
    [[nodiscard]] PhaseExit apply_project_save(OperatorFrame &op);
    // Writes what the authoring pass left for the disk: a Save, and the
    // recent-project list. Leaves the gate for each write.
    void write_project_files();

    // director_linked_scenes.cpp: publication and Blender links.
    [[nodiscard]] PhaseExit apply_publication_requests(OperatorFrame &op);
    [[nodiscard]] PhaseExit apply_blender_links(OperatorFrame &op);

    // director_operator_edits.cpp: queued editor edits, by domain.
    [[nodiscard]] PhaseExit apply_scene_edits(OperatorFrame &op);
    [[nodiscard]] PhaseExit apply_asset_imports(OperatorFrame &op);
    [[nodiscard]] PhaseExit apply_key_requests(OperatorFrame &op);
    [[nodiscard]] PhaseExit apply_clip_requests(OperatorFrame &op);
    [[nodiscard]] PhaseExit apply_element_and_lane_requests(OperatorFrame &op);
    [[nodiscard]] PhaseExit apply_group_selection_and_mask_requests(
        OperatorFrame &op);
    [[nodiscard]] PhaseExit apply_timeline_edits(OperatorFrame &op);
    [[nodiscard]] PhaseExit apply_property_and_effect_requests(
        OperatorFrame &op);
    [[nodiscard]] PhaseExit apply_hardware_requests(OperatorFrame &op);
    [[nodiscard]] PhaseExit apply_feed_map_requests(OperatorFrame &op);
    [[nodiscard]] PhaseExit apply_compositor_and_delete_requests(
        OperatorFrame &op);

    // director_editor_view.cpp: the editor projection and its results.
    [[nodiscard]] PhaseExit refresh_editor(DirectorTick &tick);
    [[nodiscard]] PhaseExit project_stage_contents(DirectorTick &tick,
                                                   EditorViewInputs &inputs);
    void project_switcher_and_links(DirectorTick &tick, EditorViewInputs &inputs);
    [[nodiscard]] PhaseExit project_output_monitor(DirectorTick &tick,
                                                   EditorViewInputs &inputs);
    void project_stage_settings(DirectorTick &tick, EditorViewInputs &inputs);
    [[nodiscard]] PhaseExit observe_library_thumbnails(EditorViewInputs &inputs);
    [[nodiscard]] PhaseExit
    observe_timeline_filmstrips(EditorViewInputs &inputs);
    void project_asset_viewer(EditorViewInputs &inputs);
    void observe_timeline_playback(DirectorTick &tick, EditorViewInputs &inputs);
    [[nodiscard]] PhaseExit project_output_media(DirectorTick &tick);
    [[nodiscard]] PhaseExit
    apply_editor_services(EditorViewInputs &inputs,
                          editor::EditorFrame &editor_frame);
    [[nodiscard]] PhaseExit
    request_library_thumbnails(editor::EditorFrame &editor_frame);
    [[nodiscard]] PhaseExit
    apply_preferences_request(editor::EditorFrame &editor_frame);
    [[nodiscard]] PhaseExit
    apply_proxy_cache_clear(editor::EditorFrame &editor_frame);

    // director_editor_intents.cpp: editor intents queued for the next frame.
    [[nodiscard]] PhaseExit
    queue_editor_edits(editor::EditorFrame &editor_frame);
    [[nodiscard]] PhaseExit
    queue_editor_requests(DirectorTick &tick,
                          editor::EditorFrame &editor_frame);
};

} // namespace mediaserver::app
