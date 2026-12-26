#include "app.h"
#include "achievement_icons.h"
#include "custom_achievements.h"
#include "custom_civilization_probe.h"
#include "game_language.h"
#include "gfx_movie_rows.h"
#include "gotw_settings.h"
#include "gpu/completion/guest_progress_hooks.h"
#include "gpu/present/native_performance.h"

#if defined(_WIN32)
#include <Windows.h>
#include <rex/ui/d3d12/d3d12_presenter.h>
#include <timeapi.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <SDL3/SDL_clipboard.h>
#include <api/gameplay_state.h>
#include <fmt/format.h>
#include <rex/crypto/sha256.h>
#include <rex/cvar.h>
#include <rex/discord_rpc.h>
#include <rex/filesystem.h>
#include <rex/input/input_system.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/session_data.h>
#include <rex/system.h>
#include <rex/system/game_data_selector.h>
#include <rex/system/xmemory.h>
#include <rex/ui/keybinds.h>
#include <rex/ui/monitors.h>
#include <rex/ui/notifications.h>
#include <rex/ui/presenter.h>
#include <rex/ui/window.h>
#include <rex/ui/windowed_app_context.h>

#include "build_info.h"
#include "button_icons.h"
#include "close_deadline.h"
#include "discord_presence.h"
#include "display_aspect.h"
#include "game_content.h"
#include "gameplay_session_settings.h"
#include "gpu/d3d12/native_renderer_d3d12.h"
#include "gpu/d3d12/native_texture_upload.h"
#include "gpu/guest_d3d/clear_consume.h"
#include "gpu/guest_d3d/clear_derive.h"
#include "support_log.h"
#if REREVVED_DEVELOPER
#include "gpu/guest_d3d/draw_effect_probe.h"
#endif
#include "gpu/guest_d3d/drain_census.h"
#include "gpu/guest_d3d/gamma_observer.h"
#include "gpu/guest_d3d/guest_memory.h"
#include "gpu/guest_d3d/indexed_buffer_consume.h"
#include "gpu/guest_d3d/indexed_buffer_draw_inputs.h"
#include "gpu/guest_d3d/label_draw_adapter.h"
#include "gpu/guest_d3d/leader_draw_adapter.h"
#include "gpu/guest_d3d/leaf_setter_hooks.h"
#include "gpu/guest_d3d/lean_hooks.h"
#include "gpu/guest_d3d/lowerer_consume.h"
#include "gpu/guest_d3d/native_draw_families.h"
#include "gpu/guest_d3d/native_draw_profile.h"
#include "gpu/guest_d3d/native_scene_lane.h"
#include "gpu/guest_d3d/owned_state_hooks.h"
#include "gpu/guest_d3d/resolve_consume.h"
#include "gpu/guest_d3d/resolve_derive.h"
#include "gpu/guest_d3d/resolve_surface_registry.h"
#include "gpu/guest_d3d/resource_mirror_registry.h"
#include "gpu/guest_d3d/ring_stubs.h"
#include "gpu/guest_d3d/scene_draw_adapter.h"
#include "gpu/guest_d3d/scene_draw_coverage.h"
#include "gpu/guest_d3d/set_predication_consume.h"
#include "gpu/guest_d3d/shadow_race_probe.h"
#include "gpu/guest_d3d/ui_draw_fast.h"
#include "gpu/guest_d3d/user_pointer_consume.h"
#include "gpu/guest_d3d/window_writer_consume.h"
#include "gpu/guest_gpu_service.h"
#include "gpu/guest_memory_watch.h"
#include "gpu/native_shader_format.h"
#include "gpu/native_shader_pack_pins.h"
#if REREVVED_DEVELOPER
#include "gpu/present/native_cadence_trace.h"
#endif
#if defined(_WIN32)
#include "gpu/plume/native_pipeline_precache.h"
#include "gpu/plume/native_plume_helpers.h"
#include "gpu/plume/native_plume_producer.h"
#include "gpu/present/native_app_session.h"
#include "gpu/present/native_immediate_drawer.h"
#include "gpu/present/vulkan_pipeline_cache.h"
#include "tools/presentation_fixture.h"
#endif
#include "host_mod_match.h"
#include "host_settings.h"
#include "keybind_defaults.h"
#include "keyboard_icons.h"
#include "lobby_content_watch.h"
#include "main_menu_logo_asset.h"
#include "map_packs.h"
#include "maps_tab.h"
#include "mod_script_rules.h"
#include "native_settings.h"
#include "online_host.h"
#include "options_page.h"
#include "overlay_settings.h"
#include "pause_menu.h"
#include "portable_mode.h"
#include "release_id.h"
#include "retail_audio.h"
#include "retail_dlc.h"
#include "screenshots.h"
#include "xenos_frame_counter.h"
#if REREVVED_DEVELOPER
#include "gpu/diagnostics/label_draw_capture.h"
#include "gpu/diagnostics/route_trace.h"
#include "gpu/diagnostics/scene_resource_capture.h"
#include "gpu/diagnostics/shader_harvest.h"
#include "gpu/diagnostics/swap_record.h"
#include "gpu/diagnostics/thread_cpu_report.h"
#if defined(_WIN32)
#include "gpu/diagnostics/thread_pc_sampler.h"
#endif
#include "gpu/diagnostics/xenos_frame_reference.h"
#include "gpu/guest_d3d/completion_probe.h"
#include "gpu/guest_d3d/frame_capture.h"
#include "gpu/guest_d3d/guest_api_census.h"
#include "gpu/guest_d3d/original_census.h"
#include "gpu/guest_d3d/original_residue_probe.h"
#include "gpu/guest_d3d/tiling_probe.h"
#include "gpu/guest_d3d/tiling_restore_consume.h"
#include "gpu/guest_d3d/video_display_mode_stub.h"
#include "gpu/guest_d3d/video_import_stub_table.h"
#include "gpu/guest_d3d/video_scaler_stub.h"
#include "gpu/guest_d3d/vs_code_watch.h"
#include "gpu/guest_d3d/vs_readback_probe.h"
#endif

namespace
{

void openLogFolder()
{
    const std::filesystem::path logFile = rex::GetLogFilePath();
    if (logFile.empty())
    {
        REXLOG_WARN("Open Log Folder: no log file is active");
        return;
    }
    rex::LaunchFileExplorer(logFile.parent_path());
}

constexpr std::array<std::pair<std::string_view, std::string_view>, 7> kXenosDefaults{ {
    { "render_target_path_d3d12", "rtv" },
    { "d3d12_transfer_assume_color_stencil_zero", "true" },
    { "d3d12_submit_on_primary_buffer_end", "false" },
    { "d3d12_tiled_shared_memory", "false" },
    { "clear_memory_page_state", "false" },
    { "occlusion_query_enable", "false" },
    { "readback_memexport", "false" },
} };

#if REREVVED_DEVELOPER
struct NativeBuildReads
{
    bool          building = false, textureRead = false, textureResolve = false;
    std::uint32_t caller = 0;
};

NativeBuildReads& CurrentNativeBuildReads() noexcept
{
    thread_local NativeBuildReads reads;
    return reads;
}
#endif

} // namespace

REXCVAR_DECLARE(std::string, game_data_root);
REXCVAR_DECLARE(bool, window_hidden);
REXCVAR_DEFINE_STRING(native_present_fixture, "", "ReRevved", "Admitted rgba8-32-tiled shader catalog; no guest launch")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
#if REREVVED_DEVELOPER
REXCVAR_DEFINE_STRING(native_present_trace, "", "ReRevved", "New TOML presentation event log")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(main_thread_pc_samples, "", "ReRevved", "Developer builds on Windows, either renderer: new text file of the guest main thread's program counter samples, one with .gpu appended for the Xenos command thread, one with .rec appended for the native recording thread, and one with .worker appended for the native draw worker, each with a .stacks file, written at close; empty is off");
REXCVAR_DEFINE_UINT32(main_thread_pc_samples_min_mirror_kib, 0, "ReRevved", "With main_thread_pc_samples and renderer=native: keep only samples from about one-second windows whose read mirror misses per swap reach this many KiB; 0 keeps every sample");
REXCVAR_DEFINE_UINT32(main_thread_pc_samples_min_draws, 0, "ReRevved", "With main_thread_pc_samples and renderer=native: keep only samples from about one-second windows whose recorded draws per swap reach this count; 0 keeps every sample");

REXCVAR_DEFINE_BOOL(thread_cpu_summary, false, "ReRevved", "Developer builds on Windows, either renderer: log every ten seconds each thread's CPU time as a share of wall time (Thread CPU:), busiest first");
REXCVAR_DEFINE_BOOL(thread_cpu_machine_1s, false, "ReRevved", "Developer builds on Windows, either renderer: log every second this process's CPU time against the whole machine's and other programs' (Machine CPU:)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(main_thread_pc_samples_timeline, false, "ReRevved", "With main_thread_pc_samples: also write each kept sample's swap index and time to a .timeline file beside each sample file, and with a window floor keep the samples of every swap of at least native_long_swap_ms whatever its window")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_swap_records, false, "ReRevved", "With native_frame_timing: keep a record of each guest swap's parts and log the window's slowest swaps (Native swap record:) after a timing line whose longest swap reaches native_long_swap_ms")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_long_swap_ms, 25, "ReRevved", "The swap length in ms from which native_swap_records logs a window's records and main_thread_pc_samples_timeline keeps a swap's samples")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_draw_memo_sightings, false, "ReRevved", "With native_frame_timing: split each window's scene draw memo misses into first and second sightings, re-misses after a sweep or clear dropped the template, and unserved templates (Native draw memo window:)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(native_thread_cpu_report, false, "ReRevved", "Add each thread's CPU time to the native frame timing line, sampled once a window on the swap thread")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(native_swap_pc_samples, "", "ReRevved", "New text file of the swap thread's program counter samples in timing windows below 35 FPS with draw builds, written at close; empty is off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(native_cadence_trace, "", "ReRevved", "New TOML file of timestamped swap, publication and present events, with swap-attempt, publication and distinct-shown-frame rates and shown-frame interval percentiles written at close; empty is off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(native_draw_effect_probe, "", "ReRevved", "New TOML file of the guest device bytes the IndexedBuffer draw entry changes on untiled draws, sampled one root in 16 and written at close; empty is off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(native_present_script, "", "ReRevved", "Hidden lifecycle harness: lifecycle or empty")
    .allowed({ "", "lifecycle" })
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
#endif

namespace
{

#if REREVVED_DEVELOPER && defined(_WIN32)
struct MainThreadSamples
{
    std::mutex                     mutex;
    rerevved::gpu::ThreadPcSampler sampler;
    rerevved::gpu::ThreadPcSampler gpuSampler;
    rerevved::gpu::ThreadPcSampler recorderSampler;
    rerevved::gpu::ThreadPcSampler workerSampler;
    bool                           written = false;
};

MainThreadSamples*         mainThreadSamples = nullptr;
std::atomic<std::uint64_t> sampleSwapMark{ 0 };
#endif
#if REREVVED_DEVELOPER
bool                       swapRecordsOn = false;
std::atomic<std::uint32_t> swapsInFlight{ 0 };
#endif

bool NativeScriptActive()
{
#if REREVVED_DEVELOPER
    return !REXCVAR_GET(native_present_script).empty();
#else
    return false;
#endif
}

} // namespace

REXCVAR_DEFINE_STRING(combat_speed, "normal", "ReRevved", "Combat presentation speed")
    .allowed({ "normal", "fast" });
REXCVAR_DEFINE_STRING(unit_movement, "normal", "ReRevved", "Unit movement presentation speed. Network games always use normal")
    .allowed({ "normal", "fast", "instant" });
REXCVAR_DEFINE_BOOL(show_research_prompt, true, "ReRevved", "Open the technology prompt at turn start and after a village; when off, choose research from the technology window");
REXCVAR_DEFINE_BOOL(show_popup_rival_war_peace, true, "ReRevved", "Show reports of wars declared and peace signed between other civilizations");
REXCVAR_DEFINE_BOOL(show_popup_rival_government, true, "ReRevved", "Show reports of other civilizations changing government");
REXCVAR_DEFINE_BOOL(show_popup_city_captures, true, "ReRevved", "Show reports of cities taken or recaptured");
REXCVAR_DEFINE_BOOL(show_popup_victory_warnings, true, "ReRevved", "Show warnings that a rival is close to a victory or that the game is ending");
REXCVAR_DEFINE_BOOL(show_popup_rival_great_people, true, "ReRevved", "Show reports of rival Great People");
REXCVAR_DEFINE_BOOL(show_popup_rankings, true, "ReRevved", "Show strongest economy, greatest city and culture conversion reports");
REXCVAR_DEFINE_BOOL(show_popup_artifacts, true, "ReRevved", "Show artifact rumors and ancient site discoveries");
REXCVAR_DEFINE_BOOL(show_popup_combat_reports, true, "ReRevved", "Show Great General, capture, promotion and SDI reports");
REXCVAR_DEFINE_BOOL(show_popup_spy_reports, true, "ReRevved", "Show reports of stolen gold and kidnapped Great People");
REXCVAR_DEFINE_BOOL(show_popup_city_status, true, "ReRevved", "Show disorder, celebration, culture and blockade reports");
REXCVAR_DEFINE_BOOL(show_popup_discoveries, true, "ReRevved", "Show new technology, era, milestone, trade and road reports");
REXCVAR_DEFINE_BOOL(show_popup_villages, true, "ReRevved", "Show the result of entering a village");
REXCVAR_DEFINE_BOOL(show_popup_save_reminder, true, "ReRevved", "Show the save reminder. Turning it off does not save the game.");
REXCVAR_DEFINE_BOOL(show_popup_trophy_room, true, "ReRevved", "Offer to visit the Trophy Room");
REXCVAR_DEFINE_BOOL(show_barbarian_messages, true, "ReRevved", "Show the Barbarian leader message on first contact with a Barbarian tribe. A network game always shows it");
REXCVAR_DEFINE_BOOL(show_village_barbarian_messages, true, "ReRevved", "Show the Barbarian leader message that names the reward for capturing a Barbarian village; the reward is granted either way");
REXCVAR_DEFINE_INT32(ai_civilizations, 4, "ReRevved", "Number of AI civilizations in a new game. A game with one human keeps at least one AI civilization. Multiplayer uses the host's value for all players, reduced so the humans, AI and Barbarians fit in eight slots")
    .range(0, 6);
REXCVAR_DEFINE_COMMAND(open_log_folder, openLogFolder, "ReRevved", "Open the folder that holds the log file and crash dumps");
REXCVAR_DEFINE_BOOL(xenos_frame_counter, false, "ReRevved", "Log one-second VdSwap return counts and decoded swap intervals")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(renderer, "xenos", "ReRevved", "Renderer backend: xenos or experimental native rendering on Windows")
    .allowed({ "xenos", "native" })
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(native_diagnostics, false, "ReRevved", "Log additional timing and draw details for experimental native rendering")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
#if REREVVED_DEVELOPER
// No .allowed list: the SDK drops an unlisted value with a warning and keeps the default, so startup never sees it.
REXCVAR_DEFINE_STRING(native_executor, "plume", "ReRevved", "Developer builds only, for renderer=native: draw executor, raw (D3D12 recorder) or plume (records through Plume; refused at startup until it can run a frame)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_STRING(native_api, "d3d12", "ReRevved", "Developer builds only, for renderer=native: graphics API, d3d12 or vulkan (vulkan needs native_executor=plume; refused at startup until it can run a frame)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
#endif
REXCVAR_DEFINE_BOOL(native_draw_skip, false, "ReRevved", "Developer builds only, for renderer=native: skip guest draws without a native route and label their completion partial")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
#if REREVVED_DEVELOPER
REXCVAR_DEFINE_BOOL(native_frame_timing, false, "ReRevved", "Bring-up only for renderer=native: log once a second where guest frame time goes: swaps, resolved reads, encodes, producer recording, fences and pipelines, and guest D3D calls by role")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
#endif
REXCVAR_DEFINE_BOOL(native_resolve_graph, true, "ReRevved", "Bring-up only for renderer=native: record off-screen resolves inside the frame's command stream with host readbacks; false replays each resolve in a frame of its own")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_surface_registry, true, "ReRevved", "On by default for renderer=native: keep each off-screen resolve as a host surface by destination range across frames and bind it at draws, ended by write locks, unlocked guest stores and frees")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_stream_queue, true, "ReRevved", "Bring-up only for renderer=native: queue the next draw stream request while one records, admitted by the stream when it takes it; false makes each request wait for the stream to drain")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_direct_stream, true, "ReRevved", "On by default for renderer=native: the draw stream charges each request's own bytes to a running total instead of walking every owner, holds up to two terminal frames instead of two requests, and destroys retired frames on a deleter thread")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_direct_held_terminals, 3, "ReRevved", "renderer=native with native_direct_stream: terminal frames the draw stream holds at once before the guest waits to queue the next; 1 to 4")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_frame_command_owners, 4, "ReRevved", "renderer=native: command owners the draw stream rotates frame chunks through; 0 keeps the built-in 2, any other value is clamped to 2..4")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_eager_graph_segments, true, "ReRevved", "Bring-up only for renderer=native with native_resolve_graph: send recorded graph passes as segments during the frame; false leaves the open resolves to the swap, which sends them as one segment")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_guest_page_proof_hosts, false, "ReRevved", "renderer=native: each page proof also keeps its page's host address, and the draw checks read and store a proven word through it instead of translating the address again; the same proofs answer; read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_guest_device_pin, true, "ReRevved", "renderer=native: ask the memory system once per frame and device whether the 0x3500-byte guest device shadow is readable, and answer the draw checks' reads and the draw views inside it from that")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_dirty_clear_block, true, "ReRevved", "renderer=native: a consumed draw proves its 0x28-byte dirty clear readable and writable with one page check and zeroes it with one store instead of ten word checks and ten word stores")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_ledger_draw_slot, true, "ReRevved", "renderer=native: the completion ledger keeps each thread's open draw in a reused slot instead of a map node per draw, and skips its census lock when no form is queued")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_ledger_begin_contention, false, "ReRevved", "renderer=native: counts the draw begins on the game thread that find the completion ledger lock held, by the thread site holding it, and the time they then wait, on the GPU completion line; diagnostic only, the begin still takes the lock")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_ledger_pump_idle_skip, true, "ReRevved", "renderer=native: the GPU completion thread skips the completion ledger lock on a pass while the previous pass ended waiting for host work that is still short of its target and no ledger call that could change that has run since; completions, fence and RPTR writes are seen at the same poll as without it; counted as pump_skipped on the GPU completion line")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_hit_direct_admit, true, "ReRevved", "renderer=native: the draw worker builds each fast-served scene draw's recipe once, as a copy of the draw's plan inside its admission, instead of copying it into the thread's draft and moving it into the admission")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(native_hit_direct_admit_verify, 0, "ReRevved", "renderer=native: with native_hit_direct_admit, also build every Nth such draw's recipe the draft's way, count differences and use the draft's recipe on a difference; 0 is off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_draw_drain_help, false, "ReRevved", "renderer=native with a draw worker and native_hit_direct_admit: each queued fast-served scene draw's constant join (in draw order) and admission (in any order) are split off its finish, and a resolve that waits for the worker first admits the queued draws itself while the worker finishes them in order; the frame is the same, the resolve waits less; counted as drain_help_drains, drain_help_jobs, drain_help_worker_ahead and drain_help_worker_waits on the Native draw sequencer line")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_draw_prepare_worker, false, "ReRevved", "renderer=native with native_hit_direct_admit, and not native_draw_sequencer: a second thread joins and admits the queued fast-served scene draws ahead of the draw worker, which still finishes every draw in order and prepares any draw the second thread has not published; the frame is the same, the resolve waits less; counted as prepare_worker_jobs, prepare_worker_steals, prepare_worker_wakes and prepare_worker_spin_ns on the Native draw sequencer line; read only at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(native_draw_prepare_audit, 0, "ReRevved", "renderer=native with native_draw_drain_help or native_draw_prepare_worker: the draw worker admits every Nth draw that another thread admitted again from the same joined constants, counts differences and uses its own answer on a difference; prepare_audited and prepare_mismatch on the Native draw sequencer line; 0 is off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_owned_state_compare, false, "ReRevved", "renderer=native: keeps a host copy of the device shadow words that stored draws read from the guest setters (targets, streams, index, shaders, declaration, texture dispatch, viewport, scissor, render-state registers), refreshed from every hooked writer and replay, and compares it with the device at each draw root (the indexed-buffer, indexed-up and nonindexed-up draws and the lowerer and sinks called directly); a mismatch is counted per group and word offset with the last refresh site and logged, the copy resyncs, and the draw is unchanged; counted on the Native owned state line")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_scene_lane, true, "ReRevved", "renderer=native with native_hit_direct_admit, native_hit_constant_delta, native_dirty_clear_block and native_ledger_draw_slot: the IndexedBuffer draw hook begins the root of an established scene repeat draw in one straight line, doing what the hook scope, assembler and families do at its begin, and then runs the same consume, Original and root end as for any root; any other draw runs as without it, and diagnostic options turn the lane off; counted on the Native scene lane line")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_scene_lane_epoch, true, "ReRevved", "with native_scene_lane: a scene entry whose pack, stamp and resolved-texture checks already ran in this frame under a scene input epoch that has not moved (any change to a mirrored resource, shader epoch, corpus pack, surface registry entry, fast table or installed device moves it) replays what they came to instead of running them again; every other root, and any entry whose queries did more than look up, runs them as without it; counted on the Native scene lane line (epoch_fast, epoch_slow_*, target_fast, target_slow, epoch_bump_*)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_scene_lane_renew, true, "ReRevved", "with native_scene_lane: the first root of each scene entry's shader record in each frame is renewed in the lane, on the check the chain renews it by (every byte the record's shader reads took, the literals included, still holds in guest memory under an unmoved shader epoch), instead of being left to the chain; a record whose bytes changed, whose epoch moved or that another family filed still runs the chain; native_draw_fast_verify then sends every Nth such renewal through the chain, which builds it fresh and compares; counted on the Native scene lane line (renew_served, renew_verify_armed, renew_verified, renew_mismatches, not_taken_renew_*)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_lane_listed_memo, true, "ReRevved", "with native_scene_lane: a template's listed pack stages are proved once per pack generation instead of on every lane hit; changes no served byte and no counter; read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_lane_successor_prefetch, true, "ReRevved", "with native_scene_lane: each lane hit under the table's lock records which entry followed the previous lane hit and prefetches that entry's lines (entry, read set and its words, template, record, plan) for the next one; changes no served byte and no guest-visible state; counted on the Native scene lane line (prefetch_pred_hit, prefetch_pred_miss); read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_lane_run_stats, false, "ReRevved", "with native_scene_lane: count runs of consecutive lane draws that share a thread, hook and caller with no other ledger record between them, and print them on the Native scene lane line (run_runs, run_draws, run_len_*, run_break_*); changes no served byte and no guest-visible state; read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_lane_draw_runs, true, "ReRevved", "with native_scene_lane: consecutive lane draws of one thread, hook and caller join one completion ledger draw run (one ledger record, one pending hold) instead of each taking its own record; every draw is still settled by its own verdict, in the worker; a sealing event that finds a counted draw still unpublished after the publish limit fails the session (draw_run_publish_timeout); excludes native_lane_run_stats; read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_lean_hooks, true, "ReRevved", "renderer=native: the first thread in the IndexedBuffer draw hook stores its diagnostic counts (call census, scene lane, consume, page proof, device pin, dirty clear, family and alias counts) with plain stores in a part of each counter only it writes, instead of atomic adds; totals and log lines are unchanged; a developer build also skips its per-draw draft self-check")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_shadow_race_probe, false, "ReRevved", "developer measurement, changes no served byte: before each slotted fast hit releases the table lock for its resolved-texture queries it copies the shadow words its capture and key consume (constants, dirty masks, clip plane, keyed words, sampled fetch words, index header), compares them after the queries and counts the roots in which each class changed; the draw hooks also count draws arriving on a thread other than the one that first used the device; read at startup, counted on the Native chain draws line (shadow_race_*), and the first changes of each class are logged")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(native_dirty_clear_block_verify, 0, "ReRevved", "renderer=native with native_dirty_clear_block: every Nth block proof also runs the per-word checks and re-reads the cleared words, counting any disagreement as dirty_clear_block_mismatch; 0 is off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_reserve_surface_binding, true, "ReRevved", "renderer=native with native_eager_graph_segments: a draw binds a posted resolve's texture without waiting for the helper thread to submit it, and the flush that follows submits that resolve before the draw or the resolve that replays it")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_resolve_reserve_assembled, true, "ReRevved", "renderer=native with native_reserve_surface_binding: a draw also binds an assembled (multi-tile) resolve whose tiles the helper thread was all asked to submit, and the flush cuts before the draw until the newest unadmitted tile is submitted; a tile not yet posted keeps the waiting lookup; read at startup and counted as reserved_assembled and reserved_assembled_refused on the Native resolve graph line")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_read_mirror_min_kib, 64, "ReRevved", "Bring-up only for renderer=native: retain, compare and watch guest memory reads of at least this many KiB; smaller reads are copied")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_texture_fast_untile, false, "ReRevved", "renderer=native: decode tiled guest textures by copying and swapping each block directly instead of through the SDK's per-block callback, for the block sizes and endian swaps where both write the same bytes; others keep the SDK's untile")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(native_texture_fast_untile_verify, 0, "ReRevved", "renderer=native: every Nth tiled texture untile that native_texture_fast_untile can serve runs both ways, serves the SDK's bytes and counts a difference, logged at close; with native_texture_fast_untile off this is a compare alone; 0 is off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_resource_mirrors, true, "ReRevved", "On by default for renderer=native: keep host copies of the textures and buffers guest draws bind, refreshed after locks, unlocks and guest writes, and bind them at draws instead of reading guest memory")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_resource_mirror_share_read, false, "ReRevved", "renderer=native with native_resource_mirrors: a mirror refresh whose read returns a buffer the read mirror retains keeps that buffer as the copy instead of copying it again")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(native_resource_mirror_share_read_verify, 0, "ReRevved", "renderer=native with native_resource_mirrors and native_resource_mirror_share_read off: copy as before, hold the read mirror's buffer beside the copy and compare the two at every Nth bind served from the copy, counted in the frame timing line; 0 is off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_census, false, "ReRevved", "For renderer=native: log each distinct unsupported draw, clear, resolve or completion failure once (census:), skip it and keep completing; overrides native_draw_skip. Release builds always run this way")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_pipeline_precache, false, "ReRevved", "Developer builds only, for renderer=native with native_executor=plume: after the shader pack loads, create the guest-draw pipelines named by the shipped key file beside the pack and the recorded one in the cache root on a background pool, and let the stream thread adopt them instead of creating them at first use; read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_pipeline_precache_record, false, "ReRevved", "Developer builds only, for renderer=native with native_executor=plume: note every guest-draw pipeline the stream thread creates that the precache set lacks, and at a clean exit write the union with the earlier recording to native-pipeline-keys.bin in the cache root; read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_pipeline_precache_threads, 2, "ReRevved", "Threads of the native_pipeline_precache pool, run below normal priority; at least 1, at most 4 and the hardware threads minus 2")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(native_draw_memo_verify, 0, "ReRevved", "renderer=native: also build every Nth reused scene draw fresh and count differences, logged at close; 0 is off");
REXCVAR_DEFINE_UINT32(native_draw_memo_idle_sweeps, 3, "ReRevved", "renderer=native: how many sweeps in a row a reused scene draw may go unseen before its saved build is dropped; a sweep runs every 4096 scene draws, about every two gameplay frames");
REXCVAR_DEFINE_UINT32(native_draw_memo_proven_idle_sweeps, 0, "ReRevved", "renderer=native: how many sweeps in a row a saved scene draw build that was reused at least once may go unseen before it is dropped; 0 is native_draw_memo_idle_sweeps")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_draw_memo_classify, false, "ReRevved", "renderer=native: classify why reused scene draw lookups missed, logged at close");
REXCVAR_DEFINE_INT32(native_draw_fast_verify, 0, "ReRevved", "renderer=native: also build every Nth fast-served draw through the families and count differences, logged at close; 0 is off");
REXCVAR_DEFINE_BOOL(native_leader_rebind, true, "ReRevved", "renderer=native: a leader model draw of index and stream buffers the guest recreated with bytes the content store holds is filed a fast entry made from the one kept with them, and served as a hit, instead of being read and built again; needs native_leader_content_reuse; the counts are on the Native leader draws line");
REXCVAR_DEFINE_BOOL(native_leader_content_reuse, true, "ReRevved", "renderer=native: a leader model draw built fresh takes the decoded vertices and indices of an earlier build whose index bytes, stream bytes, attributes and index controls equal its own, instead of decoding, and shares them; the counts are on the Native leader draws line");
REXCVAR_DEFINE_BOOL(native_particle_plan, false, "ReRevved", "renderer=native: keep a particle batch's build without its geometry and serve a later batch of the same state from the scene fast table at its commit, decoding only that batch's own indices and vertices")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_particle_plan_compare, false, "ReRevved", "renderer=native: with native_particle_plan, also build each particle batch the plan serves through the families from the plan's samples and count where the served answer differs, logged at close; the served answer stays the batch's; inputs_moved counts only a stamp, shader epoch or unsampled read that moved by the end of that build, not a write restored before it")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_hit_constant_delta, true, "ReRevved", "renderer=native: stage each fast-served scene draw's float constants as the groups the guest marked changed since the previous staged draw, with a full copy at each chain start; needs native_surface_registry")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(native_hit_constant_delta_verify, 0, "ReRevved", "renderer=native: with native_hit_constant_delta, send every Nth delta draw as a full copy that the worker checks against its delta, logged at close; 0 is off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_shadow_record, false, "ReRevved", "Bring-up only for renderer=native: at every root draw, build a record of the 0x3500-byte device shadow from its dirty words and apply it to a running copy kept per game thread and device, never changing the draw; counted on the Native shadow record line")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_shadow_record_verify, 1, "ReRevved", "Bring-up only for renderer=native with native_shadow_record: compare the running copy with the shadow on one record in N, logging the first 32 mismatches; 0 never compares")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_shadow_worker, false, "ReRevved", "Bring-up only for renderer=native with native_shadow_record and a draw worker: post each root's shadow record to the worker, which keeps the running copies, compares the sampled ones, and repeats the scene fast table's lookup from its copy; never changing the draw; counted on the Native shadow worker line")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_draw_ui_fast, true, "ReRevved", "renderer=native: serve a repeated panel, label or GFx draw from a table keyed by its call shape");
REXCVAR_DEFINE_BOOL(native_draw_ui_texture_cache, true, "ReRevved", "renderer=native: keep several decoded panel, label and GFx textures and match a retained read buffer without comparing");
REXCVAR_DEFINE_INT32(native_draw_ui_fast_verify, 0, "ReRevved", "renderer=native: also build every Nth UI-table-served draw through the families and count differences, logged at close; 1 is every draw; 0 follows native_draw_fast_verify");
REXCVAR_DEFINE_BOOL(native_draw_ui_fast_group_reads, true, "ReRevved", "renderer=native: with native_draw_ui_fast, check a UI table entry's journaled reads that lie in one 4 KiB block of guest memory with one view of the block's span instead of one view each; journal_views against journal_reads on the UI draw fast path line shows the saving");
REXCVAR_DEFINE_BOOL(native_draw_ui_fast_admission, false, "ReRevved", "renderer=native: with native_draw_ui_fast, a UI draw the table serves reaches the frame as the admission its way holds for it, which the way reuses while the draw's constant words are those it was made for, instead of a recipe copied and admitted for each hit; admission_reused, admission_built and admission_refused on the UI draw fast path line count the hits each way");
REXCVAR_DEFINE_BOOL(native_ui_hit_split, false, "ReRevved", "renderer=native with native_draw_ui_fast: a UI table hit is checked on the game thread as before, then captured for the draw worker, which copies the entry's recipe, admits it and records it in order as it does a scene hit; counted as ui_split_* on the Native frame timing line; read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_ui_hit_split_compare, false, "ReRevved", "renderer=native with native_draw_ui_fast: serve every UI table hit as without native_ui_hit_split, and check on the draw worker that the captured hit finishes and admits to the same recipe; ui_split_compared and ui_split_mismatch on the Native frame timing line; overrides native_ui_hit_split; read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_ui_state_patch, false, "ReRevved", "renderer=native with native_draw_ui_fast: a GFx draw whose UI table ways all differ in state words is built again from a way's held reader inputs on the new shadow, when the words those inputs depend on and the way's reads and stamps still hold, instead of through the families; patch_served, patch_refused and patch_filed on the UI draw fast path line; read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_ui_state_patch_compare, false, "ReRevved", "renderer=native with native_draw_ui_fast: build every UI state miss through the families as without native_ui_state_patch, and compare the draw the patch would have served; patch_compared and patch_mismatch on the UI draw fast path line; overrides native_ui_state_patch; read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_draw_sequencer, false, "ReRevved", "Bring-up only for renderer=native: build guest draws on one sequencer thread from snapshots the guest copies at each draw, in draw order, draining before each clear, resolve and swap")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(native_draw_worker_spin_us, 50, "ReRevved", "renderer=native: microseconds the draw worker keeps polling for the next draw, and the game thread keeps polling for the worker to finish (for longer, up to eight times, while jobs keep finishing), before either sleeps; 0 sleeps at once, at most 1000")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_draw_drain_stats, false, "ReRevved", "Bring-up only for renderer=native with a draw worker: count each drain of the worker by call site (the jobs outstanding and the worker's state at entry, the wait by how it ended) and time each job the worker runs; the drain_ fields are on the Native draw sequencer line and the final GPU draw drain stats line")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
#if REREVVED_DEVELOPER
REXCVAR_DEFINE_BOOL(native_drain_census, false, "ReRevved", "Diagnostic only for renderer=native with native_frame_timing in a developer build: counts the guest events before which a reader of deferred draw records would wait for that reader (locks, unlocks, destroys, physical frees, shader fetch patches, guest store faults on armed watches, overlapping mirror registrations, shader epoch moves, device resets, runs of non-indexed-buffer draws) and the draw worker jobs outstanding at each, with the projected reader wait and its bounds; logged as a Native drain census line after each Native frame timing line; read only at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(native_guest_adapter_output, "", "ReRevved", "Fresh directory under out for the label adapter capture, armed at start")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(native_route_trace, "", "ReRevved", "Fresh directory under out/diagnostics for cold-boot guest entry and caller counts")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(native_scene_capture, "", "ReRevved", "Fresh directory under out/diagnostics for scene resource provenance")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_scene_capture_frames, 2, "ReRevved", "Complete VdSwap intervals captured after scene arm")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_scene_capture_arm_frame, 0, "ReRevved", "Arm the scene capture at this VdSwap boundary count; 0 keeps file arming")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(native_scene_capture_arm_ps_digest, "", "ReRevved", "Arm the scene capture at the first draw whose pixel shader word digest starts with these 8 to 64 hex digits; the window opens native_scene_capture_arm_delay + 1 VdSwap boundaries after that draw's frame")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_scene_capture_arm_delay, 0, "ReRevved", "Extra VdSwap boundaries between the pixel digest draw and the scene capture window")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_scene_capture_windows, 1, "ReRevved", "Scene capture windows, 1..16; window k >= 2 opens when <capture>/arm-<k> exists and writes <capture>/window-<k>")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_scene_capture_payloads, false, "ReRevved", "Retain scene CPU input bytes in an identity-bound payload manifest")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_scene_capture_payload_bytes, 268435456, "ReRevved", "Hard byte budget for unique scene payloads including pre-arm history")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_scene_capture_effects, false, "ReRevved", "Record bounded guest effects in the armed scene window")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_scene_capture_targets, false, "ReRevved", "Request lossless Xenos target seeds and frame references; unavailable SDK readbacks remain gaps")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_scene_capture_target_bytes, 67108864, "ReRevved", "Hard byte budget for lossless target and reference receipts")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(native_xenos_frame_reference, "", "ReRevved", "Fresh directory under out/diagnostics for one owned Xenos frame with its RGB10 output")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_xenos_frame_reference_arm_frame, 0, "ReRevved", "Request the Xenos frame reference at this VdSwap boundary count; 0 leaves the arm file and digest triggers")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(native_xenos_frame_reference_arm_ps_digest, "", "ReRevved", "Request the Xenos frame reference at the first draw whose pixel shader word digest starts with these 8 to 64 hex digits, native_xenos_frame_reference_arm_delay + 1 VdSwap boundaries after that draw's frame")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_xenos_frame_reference_arm_delay, 0, "ReRevved", "Extra VdSwap boundaries between the pixel digest draw and the Xenos frame reference request")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_xenos_frame_reference_windows, 1, "ReRevved", "Xenos frame reference windows, 1..16; window k >= 2 opens when <reference>/arm-<k> exists and writes <reference>/window-<k>")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(native_shader_harvest, "", "ReRevved", "Fresh directory under out/diagnostics for the first draw of each distinct caller and shader pair")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(native_shader_harvest_caller, "", "ReRevved", "Harvest only draws from this 0x-prefixed 8-digit caller address; empty keeps every caller")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_shader_harvest_frame_forms, 0, "ReRevved", "Shader harvest frames written per new frame signature, 0..16; 0 records no frame forms")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_shader_harvest_frame_mib, 1024, "ReRevved", "MiB budget for harvest frame forms, 1..65536; frames whose first draw precedes every clear have a separate budget of the same size")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(native_shader_harvest_known, "", "ReRevved", "Prior shader harvest directories, separated by ';': frames they wrote or whose content they cover are only counted, and schema 3 key records are reused")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(native_shader_harvest_arm, "", "ReRevved", "Write harvest frames only once this file exists, relative to the harvest directory; keys and signatures are counted from the start")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(native_frame_capture, "", "ReRevved", "For renderer=native: fresh directory under out/diagnostics for the draw path's reads and registry events of consecutive frames, which a replay test measures offline; the draw memo and fast table are off while a set records")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_frame_capture_frames, 4, "ReRevved", "Consecutive frames per native_frame_capture set, 1..16")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_frame_capture_sets, 3, "ReRevved", "Sets per native_frame_capture session, 1..16; a set starts 30 s after the last, at a frame with at least 1000 draw builds before it")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(native_frame_capture_min_draws, 1000, "ReRevved", "Draw builds the frame before a native_frame_capture set must have had for the set to start there, 1..100000; raise it to capture only heavy frames")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
#endif

REXCVAR_DEFINE_BOOL(system_link_trace, false, "ReRevved", "Log System Link datagram kinds, sizes and ports, never payloads")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_plume_offthread_release, true, "ReRevved", "renderer=native with native_executor=plume: the stream thread hands each frame it has recorded to a thread of the producer's own to destroy, instead of destroying it itself (refused and canceled frames and the prefix chain state stay with the stream thread); the thread starts and ends with the stream and is joined before the executor is released; read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_plume_validate_memo, true, "ReRevved", "renderer=native with native_executor=plume: the Plume stream thread's prefix chain validation skips the owner-set lookup for an owner equal to the one the same call last put in for that role (exact pointer equality, never a hash); verdicts, error text and charged bytes are unchanged; read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_plume_shared_cube_set, true, "ReRevved", "renderer=native with native_executor=plume on a DXIL device: a texture table with no cube slot shares one cube descriptor set per batch with every other such table of its slot count (and, with filler views, its integer slots) instead of writing a cube set of its own; the descriptors the GPU sees are the same; read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_plume_admission_diagnostics, false, "ReRevved", "renderer=native with native_executor=plume: log a 'Native Plume admission wait' line for each wait of 10 ms or more to queue a request, with the stream thread's state, the release thread's state and the slot holders at the wait's start and end, and add the slot release latency fields to the native_frame_timing line; read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_plume_handoff_slot_release, false, "ReRevved", "renderer=native with native_executor=plume and native_plume_offthread_release: release a recorded request's admission slot when the stream thread hands its frame to the release thread, instead of after that thread destroyed it; the frame's bytes stay charged until it is destroyed; read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_plume_framebuffer_dedupe, false, "ReRevved", "renderer=native with native_executor=plume on a Vulkan device: the stream thread's recorder skips a framebuffer bind that repeats the one the command list holds while no barrier came after it, so the render pass stays open across the draws instead of ending and beginning again at each one; read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_plume_view_cache, false, "ReRevved", "renderer=native with native_executor=plume on a Vulkan device: a texture view a table needs (another format, a swizzle, the stencil plane or a cube) is kept for later tables and batches, keyed by texture and view, instead of made per table and released with its batch; a texture's views are destroyed with it; read at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rerevved::xenos_frames
{
namespace
{

int64_t steadyNow(void*)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void logBins(const std::vector<Bin>& bins)
{
    for (const auto& bin : bins)
    {
        REXLOG_INFO("xenos_frames,{},{},{},{},{},{:.6f},{:.6f},{:.6f},{:.6f},{},{},{},{},{}",
                    bin.startNs,
                    bin.endNs,
                    bin.attempts,
                    bin.returns,
                    bin.totalReturns,
                    bin.returnsPerSecond,
                    bin.dtMinMs,
                    bin.dtMeanMs,
                    bin.dtMaxMs,
                    bin.intervals[0],
                    bin.intervals[1],
                    bin.intervals[2],
                    bin.intervals[3],
                    bin.partial ? 1 : 0);
    }
}

struct Reporter
{
    std::mutex              mutex;
    std::condition_variable wake;
    Counter                 counter{ true, steadyNow, nullptr };
    bool                    stopping{};
    std::once_flag          stopOnce;
    std::thread             thread;

    Reporter()
    {
        REXLOG_INFO("xenos_frames metric=VdSwap returns/s; timestamps=steady_clock nanoseconds; decoded/presented frames are not measured");
        REXLOG_INFO("xenos_frames,start_ns,end_ns,attempts,returns,total_returns,returns_per_s,dt_min_ms,dt_mean_ms,dt_max_ms,interval0,interval1,interval2,interval_other,partial");
        thread = std::thread([this]
                             {
                                 run();
                             });
    }

    ~Reporter()
    {
        Stop();
    }

    void Stop()
    {
        std::call_once(stopOnce, [this]
                       {
                           {
                               std::lock_guard lock(mutex);
                               counter.Finish();
                               stopping = true;
                           }
                           wake.notify_one();
                           thread.join();
                       });
    }

    void run()
    {
        for (;;)
        {
            std::unique_lock lock(mutex);
            wake.wait_for(lock, std::chrono::seconds(1), [this]
                          {
                              return stopping;
                          });
            counter.Poll();
            const auto bins     = counter.TakeBins();
            const bool finished = stopping;
            const auto summary  = counter.GetSummary();
            lock.unlock();
            logBins(bins);
            if (finished)
            {
                REXLOG_INFO("xenos_frames_summary metric=VdSwap returns/s start_ns={} end_ns={} total_returns={} segment_mean={:.6f} one_second_min={:.6f} one_second_max={:.6f} full_bins={}",
                            summary.startNs,
                            summary.endNs,
                            summary.totalReturns,
                            summary.meanReturnsPerSecond,
                            summary.minReturnsPerSecond,
                            summary.maxReturnsPerSecond,
                            summary.fullBins);
                return;
            }
        }
    }
};

std::atomic<Reporter*> activeReporter{};

} // namespace

void Start()
{
    // Never destroyed: a guest exit() leaves swap threads running past static teardown, so atexit
    // flushes the final bin while the reporter stays valid.
    static Reporter* reporter = []
    {
        auto* created = new Reporter;
        std::atexit(Finalize);
        return created;
    }();
    activeReporter.store(reporter, std::memory_order_release);
}

void Finalize()
{
    if (auto* reporter = activeReporter.load(std::memory_order_acquire))
    {
        reporter->Stop();
    }
}

void RecordAttempt()
{
    if (auto* reporter = activeReporter.load(std::memory_order_acquire))
    {
        std::lock_guard lock(reporter->mutex);
        reporter->counter.Attempt();
    }
}

void RecordReturn(uint32_t decodedInterval)
{
    if (auto* reporter = activeReporter.load(std::memory_order_acquire))
    {
        std::lock_guard lock(reporter->mutex);
        reporter->counter.Return(decodedInterval);
    }
}

} // namespace rerevved::xenos_frames

namespace
{

constexpr std::size_t   kMaxReportedErrors            = 10;
constexpr const char*   kNativeGuestTitle             = "ReRevved - Native D3D12";
constexpr auto          kDiscordJoinWait              = std::chrono::seconds{ 10 };
constexpr auto          kScreenshotToast              = std::chrono::seconds{ 3 };
constexpr const char*   kCompletionDebtTitleSuffix    = " - waiting for GPU completion: ";
constexpr const char*   kCompletionFailureTitleSuffix = " - native bring-up stopped: ";
constexpr std::uint32_t kLoggedRejections             = 8;
constexpr std::uint64_t kLoggedNativeSwaps            = 8;

std::array<std::uint32_t, 256> identityGammaTable()
{
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < table.size(); ++i)
    {
        const auto value = (i * 1023U + 127U) / 255U;
        table[i]         = rerevved::gpu::PackGammaEntry(value, value, value);
    }
    return table;
}

#if REREVVED_DEVELOPER
bool isContainedPath(const std::filesystem::path& root,
                     const std::filesystem::path& path)
{
    const std::filesystem::path relative = path.lexically_relative(root);
    if (relative.empty() || relative.is_absolute())
    {
        return false;
    }
    return *relative.begin() != "..";
}

bool containsExistingReparsePoint(const std::filesystem::path& root,
                                  const std::filesystem::path& path)
{
#if defined(_WIN32)
    if (!isContainedPath(root, path))
    {
        return true;
    }

    auto isReparsePoint = [](const std::filesystem::path& candidate)
    {
        const DWORD attributes = GetFileAttributesW(candidate.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES)
        {
            const DWORD error = GetLastError();
            return error != ERROR_FILE_NOT_FOUND &&
                   error != ERROR_PATH_NOT_FOUND;
        }
        return (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    };

    if (isReparsePoint(root))
    {
        return true;
    }
    std::filesystem::path current = root;
    for (const auto& component : path.lexically_relative(root))
    {
        current /= component;
        if (isReparsePoint(current))
        {
            return true;
        }
    }
    return false;
#else
    if (!isContainedPath(root, path))
    {
        return true;
    }

    auto isSymlink = [](const std::filesystem::path& candidate)
    {
        std::error_code error;
        const auto      status = std::filesystem::symlink_status(candidate, error);
        if (error)
        {
            return true;
        }
        return status.type() == std::filesystem::file_type::symlink;
    };

    if (isSymlink(root))
    {
        return true;
    }
    std::filesystem::path current = root;
    for (const auto& component : path.lexically_relative(root))
    {
        current /= component;
        if (isSymlink(current))
        {
            return true;
        }
    }
    return false;
#endif
}

bool resolveShadowDirectory(std::string_view       configured,
                            bool                   fresh,
                            std::filesystem::path& output)
{
    std::error_code error;
    const auto      root = std::filesystem::absolute("out", error).lexically_normal();
    if (error || configured.empty())
    {
        return false;
    }
    const auto path = std::filesystem::absolute(configured, error).lexically_normal();
    if (error || !isContainedPath(root, path) || containsExistingReparsePoint(root, path))
    {
        return false;
    }
    const bool exists = std::filesystem::exists(path, error);
    if (error || (fresh ? exists : !std::filesystem::is_directory(path, error)) || error)
    {
        return false;
    }
    output = path;
    return true;
}
#endif

#if defined(_WIN32)
rerevved::gpu::NativePipelinePrecacheOptions PipelinePrecacheOptions()
{
    // Player sessions learn from first use even with detailed logging off.
    // Developer runs can isolate recording and warmup independently.
    rerevved::gpu::NativePipelinePrecacheOptions options;
    options.build   = !REREVVED_DEVELOPER || REXCVAR_GET(native_pipeline_precache);
    options.record  = !REREVVED_DEVELOPER || REXCVAR_GET(native_pipeline_precache_record);
    options.threads = REXCVAR_GET(native_pipeline_precache_threads);
    return options;
}
#endif

rerevved::gpu::guest_d3d::NativeDrawMode NativeDrawModeFromFlags()
{
    return rerevved::gpu::guest_d3d::SelectNativeDrawMode(REREVVED_DEVELOPER != 0, REXCVAR_GET(native_census), REXCVAR_GET(native_draw_skip));
}

// native_draw_sequencer moves whole builds off the guest thread, so it wins over the split worker.
bool NativeDrawSplitWorker()
{
    return !REXCVAR_GET(native_draw_sequencer);
}

void ApplySceneDrawMemoFlags(bool bypass)
{
    rerevved::gpu::guest_d3d::SetSceneCorpusDrawMemo(!bypass, static_cast<std::uint32_t>(std::max(0, REXCVAR_GET(native_draw_memo_verify))), REXCVAR_GET(native_draw_memo_classify), true, static_cast<std::uint32_t>(std::max(0, REXCVAR_GET(native_draw_fast_verify))), false);
    rerevved::gpu::guest_d3d::SetSceneCorpusDrawMemoIdleSweeps(REXCVAR_GET(native_draw_memo_idle_sweeps));
    rerevved::gpu::guest_d3d::SetSceneCorpusDrawMemoProvenIdleSweeps(REXCVAR_GET(native_draw_memo_proven_idle_sweeps));
    rerevved::gpu::guest_d3d::SetSceneCorpusParticlePlan(!bypass && REXCVAR_GET(native_particle_plan), REXCVAR_GET(native_particle_plan_compare));
#if REREVVED_DEVELOPER
    rerevved::gpu::guest_d3d::SetSceneCorpusDrawMemoSightings(REXCVAR_GET(native_draw_memo_sightings));
#endif
    rerevved::gpu::guest_d3d::SetShadowRaceProbe(REXCVAR_GET(native_shadow_race_probe));
    rerevved::gpu::guest_d3d::SetSceneLaneOptions(REXCVAR_GET(native_lane_listed_memo), REXCVAR_GET(native_lane_successor_prefetch));
    rerevved::gpu::guest_d3d::SetSceneLaneRunStats(REXCVAR_GET(native_lane_run_stats));
    rerevved::gpu::guest_d3d::SetSceneLaneDrawRuns(REXCVAR_GET(native_lane_draw_runs));
    rerevved::gpu::guest_d3d::SetSceneCorpusLeaderFast(true);
    rerevved::gpu::guest_d3d::SetLeaderContentReuse(REXCVAR_GET(native_leader_content_reuse));
    rerevved::gpu::guest_d3d::SetSceneCorpusLeaderRebind(REXCVAR_GET(native_leader_rebind));
    rerevved::gpu::guest_d3d::SetUiDrawFastClassify(REXCVAR_GET(native_draw_memo_classify));
    rerevved::gpu::guest_d3d::SetUiTextureCacheRoute(REXCVAR_GET(native_draw_ui_texture_cache));
    rerevved::gpu::guest_d3d::SetUiDrawFastRoute(REXCVAR_GET(native_draw_ui_fast), static_cast<std::uint32_t>(std::max(0, REXCVAR_GET(native_draw_ui_fast_verify))));
    rerevved::gpu::guest_d3d::SetUiDrawFastGroupReads(REXCVAR_GET(native_draw_ui_fast_group_reads));
    rerevved::gpu::guest_d3d::SetUiHitSplit(REXCVAR_GET(native_ui_hit_split), REXCVAR_GET(native_ui_hit_split_compare), REXCVAR_GET(native_hit_direct_admit));
    rerevved::gpu::guest_d3d::SetUiStatePatch(REXCVAR_GET(native_ui_state_patch), REXCVAR_GET(native_ui_state_patch_compare));
}

rex::ui::VirtualKey SettingsOverlayKey()
{
    return rex::ui::ParseVirtualKey(rex::cvar::GetFlagByName("bind_settings"));
}

void logDrawProfile(const std::string& when)
{
    using Class       = rerevved::gpu::guest_d3d::DrawProfileClass;
    const auto counts = rerevved::gpu::guest_d3d::SnapshotDrawProfile();
    if (const auto ui = rerevved::gpu::guest_d3d::FormatDrawProfile(counts, Class::UiHit, Class::LeaderHit); !ui.empty())
        REXLOG_INFO("Native UI draws: {}{}", when, ui);
    const auto other = rerevved::gpu::guest_d3d::FormatDrawProfile(counts, Class::LeaderHit, Class::Count);
    const auto race  = rerevved::gpu::guest_d3d::FormatShadowRaceCounts(rerevved::gpu::guest_d3d::SnapshotShadowRaceCounts());
    if (!other.empty() || !race.empty())
        REXLOG_INFO("Native chain draws: {}{}{}", when, other, race);
}

#if REREVVED_DEVELOPER
void logDrawFastPath()
{
    const auto fast = rerevved::gpu::guest_d3d::SceneCorpusDrawFastCounters();
    if (fast.lookups)
        REXLOG_INFO("Draw fast path: lookups={} hits={} no_entry={} key={} stamp={} shader_epoch={} frame_change={} frames={} hook_advances={} slot={} facts={} ineligible={} verified={} mismatches={} entries={} revalidated={} hook_skips={} hook_causes={}/{}/{}/{}/{} deferred_lookups={} deferred_hits={}", fast.lookups, fast.hits, fast.noEntry, fast.keyBytes, fast.stamp, fast.shaderEpoch, fast.frameChange, fast.framesSeen, fast.hookAdvances, fast.slotPattern, fast.facts, fast.ineligible, fast.verified, fast.mismatches, fast.entries, fast.revalidated, fast.hookSkips, fast.hookAdvanceCauses[0], fast.hookAdvanceCauses[1], fast.hookAdvanceCauses[2], fast.hookAdvanceCauses[3], fast.hookAdvanceCauses[4], fast.deferredLookups, fast.deferredHits);
    for (const auto& cause : fast.causes)
        REXLOG_INFO("Draw fast path mismatch cause: {}", cause);
    if (fast.leader.lookups || fast.leader.filed)
        REXLOG_INFO("Leader draw fast path: lookups={} hits={} scene_hits={} no_entry={} key={} stamp={} other_misses={} filed={} unmirrored={} no_scope={} not_filed={} entries={} verified={} mismatches={}", fast.leader.lookups, fast.leader.hits, fast.leader.sceneHits, fast.leader.noEntry, fast.leader.keyBytes, fast.leader.stamp, fast.leader.otherMisses, fast.leader.filed, fast.leader.unmirrored, fast.leader.noScope, fast.leader.notFiled, fast.leader.entries, fast.leader.verified, fast.leader.mismatches);
    if (!fast.keyWords.empty())
        REXLOG_INFO("Draw fast path key misses:\n{}", fast.keyWords);
    if (const auto ui = rerevved::gpu::guest_d3d::UiDrawFastCountersSnapshot(); ui.lookups)
    {
        REXLOG_INFO("UI draw fast path: {}", ui.Format());
        for (const auto& cause : ui.causes)
            REXLOG_INFO("UI draw fast path mismatch cause: {}", cause);
        if (!ui.stateWords.empty())
            REXLOG_INFO("UI draw fast path state-miss words: {}", ui.stateWords);
    }
    REXLOG_INFO("{}", rerevved::gpu::guest_d3d::FormatLabelTextureCacheCounters());
    if (const auto untile = rerevved::gpu::NativeTextureUntileCountsSnapshot(); untile.fast || untile.sdk || untile.verified)
        REXLOG_INFO("Native texture untile: fast={} sdk={} verified={} mismatches={}", untile.fast, untile.sdk, untile.verified, untile.mismatches);
    if (const auto report = rerevved::gpu::guest_d3d::SceneCorpusDrawMissReport(); report.classified)
        REXLOG_INFO("Draw memo misses:\n{}", report.Format());
}
#endif

// Shared with the registry so the close report reads these without a lock after the registry is gone.
std::shared_ptr<rerevved::gpu::guest_d3d::GuestResourceMirrorShareVerify> shareVerifyCounters;

void reportCompareTotals()
{
    static std::atomic<bool> reported{ false };
    if (reported.exchange(true))
        return;
    if (REXCVAR_GET(native_texture_fast_untile_verify) > 0)
    {
        const auto untile = rerevved::gpu::NativeTextureUntileCountsSnapshot();
        REXLOG_WARN("Native texture untile compare: verified={} mismatches={}", untile.verified, untile.mismatches);
    }
    if (REXCVAR_GET(native_particle_plan))
    {
        // Kept past the scene family and read without its lock: a draw that never withdrew may still hold it.
        const auto particle = rerevved::gpu::guest_d3d::SceneCorpusParticlePlanCounters();
        REXLOG_WARN("Native particle plan: lookups={} hits={} misses={} busy={} memo_hits={} refresh_failed={} first_sightings={} compared={} mismatches={} inputs_moved={} fallbacks={}", particle.lookups, particle.hits, particle.misses, particle.busy, particle.memoHits, particle.refreshFailed, particle.firstSightings, particle.compared, particle.mismatches, particle.inputsMoved, particle.fallbacks);
        for (const auto& cause : particle.causes)
            REXLOG_WARN("Native particle plan mismatch cause: {}", cause);
    }
    if (const auto& counters = shareVerifyCounters)
    {
        counters->LogPendingWarning();
        const auto totals = counters->Snapshot();
        REXLOG_WARN("Native resource mirror share read compare: compared={} mismatched={} open={} skipped={}", totals.compared, totals.mismatched, totals.open, totals.skipped);
    }
}

} // namespace

namespace rerevved
{

namespace
{

void PublishModSnapshot(rex::Runtime& activeRuntime)
{
    host_settings::InvalidateLocalModSnapshot();
    host_settings::LocalModSnapshot snapshot;
    bool                            matchable = true;
    for (const auto& active : activeRuntime.active_mod_states())
    {
        const auto& packages = activeRuntime.active_mods_info();
        const auto  package  = std::ranges::find(packages, active.id, &rex::system::ModPackage::id);
        matchable            = matchable && package != packages.end() && host_settings::CanMatchPayload(package->payload_kind);
        snapshot.mods.push_back({ active.id, package != packages.end() ? package->version : std::string{}, package != packages.end() ? package->display_name : std::string{}, static_cast<uint32_t>(active.order) });
    }
    const auto& digest          = activeRuntime.active_mod_script_digest();
    snapshot.rulesDigestPresent = matchable && digest.size() == 64;
    for (size_t index = 0; snapshot.rulesDigestPresent && index < snapshot.rulesDigest.size(); ++index)
    {
        const auto digit = [](char value) -> int
        {
            if (value >= '0' && value <= '9')
                return value - '0';
            if (value >= 'a' && value <= 'f')
                return value - 'a' + 10;
            if (value >= 'A' && value <= 'F')
                return value - 'A' + 10;
            return -1;
        };
        const int high = digit(digest[2 * index]), low = digit(digest[2 * index + 1]);
        snapshot.rulesDigestPresent = high >= 0 && low >= 0;
        if (snapshot.rulesDigestPresent)
            snapshot.rulesDigest[index] = static_cast<uint8_t>(16 * high + low);
    }
    host_settings::PublishLocalModSnapshot(std::move(snapshot));
}

#if defined(_WIN32)
double MedianOneMillisecondSleep()
{
    std::array<double, 9> elapsed{};
    for (auto& value : elapsed)
    {
        const auto start = std::chrono::steady_clock::now();
        ::Sleep(1);
        value = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    }
    std::ranges::sort(elapsed);
    return elapsed[elapsed.size() / 2];
}

// Windows rounds every sleep up to its timer period (about 15.6 ms) unless asked for less;
// guest delays and the vblank worker sleep 1 ms.
void RequestFineTimerResolution()
{
    const double before  = MedianOneMillisecondSleep();
    const bool   granted = timeBeginPeriod(1) == TIMERR_NOERROR;
    REXLOG_INFO("Timer resolution: 1 ms request {}; a 1 ms sleep took {:.2f} ms before and {:.2f} ms after", granted ? "granted" : "refused", before, MedianOneMillisecondSleep());
}
#endif

} // namespace

struct App::NativeLog
{
    using Clock = gpu::NativePerformance::Clock;

    explicit NativeLog(bool detailed)
    : performance(detailed)
    {
    }

    std::mutex             mutex;
    gpu::NativePerformance performance;

    void Present(const gpu::PresentResult& result)
    {
        std::lock_guard lock(mutex);
        performance.Present(Clock::now(), result);
    }

    void Report(const gpu::guest_d3d::NativeAssembledFrame* frame = nullptr, Clock::duration assembly = {})
    {
        std::optional<gpu::NativePerformance::Window> sample;
        {
            // A guest stopped during hard exit may still own the lock.
            std::unique_lock lock(mutex, std::defer_lock);
            if (frame)
                lock.lock();
            else if (!lock.try_lock())
                return;
            const auto now = Clock::now();
            if (frame)
                performance.Swap(now, *frame, assembly);
            sample = performance.Take(now, !frame);
        }
        if (!sample)
            return;
        const auto& w  = *sample;
        const auto  ms = [](Clock::duration value)
        {
            return std::chrono::duration<double, std::milli>(value).count();
        };
        const auto seconds = std::chrono::duration<double>(w.elapsed).count();
        REXLOG_INFO("Native performance: window_ms={:.1f} shown={} fps={:.1f} avg_frame_ms={:.2f} longest_frame_ms={:.2f} frames_over_33ms={} swaps={} longest_swap_ms={:.2f} partial={} failed={} final={}",
                    ms(w.elapsed),
                    w.shown,
                    seconds > 0 ? w.shown / seconds : 0,
                    w.intervals ? ms(w.frameTime) / w.intervals : 0,
                    ms(w.longestFrame),
                    w.over33ms,
                    w.swaps,
                    ms(w.longestSwap),
                    w.partial,
                    w.failed,
                    !frame);
        if (performance.Detailed())
            REXLOG_INFO("Native diagnostics: swaps={} assembly_ms={:.2f} longest_assembly_ms={:.2f} attempted={} admitted={} skipped={} rejected={}",
                        w.swaps,
                        ms(w.assembly),
                        ms(w.longestAssembly),
                        w.attempted,
                        w.admitted,
                        w.skipped,
                        w.rejected);
    }
};

void App::OnPreSetup(rex::RuntimeConfig& config)
{
#if defined(_WIN32)
    RequestFineTimerResolution();
#endif
    config.game_version = REREVVED_VERSION;

    rex::session_data::SetHostDataProvider([]
                                           {
                                               host_mod_match::RestoreBeforeHosting(std::chrono::seconds{ 2 });
                                               return host_settings::Encode(host_settings::LocalSettings());
                                           });

    config.mod_script_host = CreateModScriptRulesHost();

    rex::ui::SetBindDefault("bind_settings", "F1");
    rex::ui::SetBindDefault("bind_mod_manager", "F2");
    rex::ui::SetBindDefault("bind_achievements", "F3");
    rex::ui::SetBindDefault("bind_fps_counter", "F4");
    rex::ui::SetBindDefault("bind_debug_overlay", "");

    if (rendererBackend == rerevved::gpu::RendererBackend::Native)
    {
        config.graphics.reset();
        config.gpu_plugin.clear();
    }
}

std::filesystem::path App::GetDefaultUserDataRoot() const
{
    return portable_mode::PortableRoot(rex::filesystem::GetExecutableFolder());
}

void App::OnConfigurePaths(rex::PathConfig& paths)
{
    // Apply before config loading and the System Link startup snapshot.
    rex::cvar::SetFlagAsApplicationDefault("live_sessions", "true");
    // The SDK resolves this file against the working directory, which a
    // launcher may not set to the game folder holding the packaged copy.
    rex::cvar::SetFlagAsApplicationDefault(
        "hid_mappings_file",
        rex::path_to_utf8(rex::filesystem::GetExecutableFolder() / "gamecontrollerdb.txt"));
    rerevved::keybind_defaults::Apply();
    // Keyboard icons show whenever no controller is connected, so the keys must work without a toggle.
    rex::cvar::SetFlagAsApplicationDefault("mnk_mode", "true");
    // The game zeroes the right stick while both axes stay inside about 7864
    // (0x82C14920), so a slow drag must still deflect past it.
    rex::cvar::SetFlagAsApplicationDefault("mnk_drag_min_deflection", "8192");
    rex::cvar::SetFlagAsApplicationDefault("mnk_drag_sensitivity", "2.0");

    rex::cvar::SetFlagAsApplicationDefault("log_redact_user_folder", "true");

    paths.config_path = paths.user_data_root / "rerevved.toml";
}

void App::OnConfigureSettings(rex::ui::SettingsLayout& layout)
{
    rerevved::ConfigureSettingsLayout(layout);
    rerevved::ApplyHostingRows(layout, rex::cvar::Query<bool>("online_host"));
}

void App::OnConfigureModManager(std::vector<rex::ui::AssetOverlayLoadoutSource>& tabs)
{
    if (!runtime())
        return;
    tabs.push_back(rerevved::maps_tab::MakeLoadoutSource(
        std::filesystem::path(runtime()->user_data_root()),
        rerevved::map_packs::StartupOrder(),
        []
        {
            return rex::system::DiscoverAssetOverlayCatalog(rex::filesystem::GetExecutableFolder() / rerevved::map_packs::kMapsDirectory);
        }));
}

std::optional<rex::system::ProfileCopySpecification> App::GetProfileCopySpecification() const
{
    return rex::system::ProfileCopySpecification{
        .config_relative_path    = "rerevved.toml",
        .title_id                = rerevved::kTitleId,
        .optional_relative_files = { std::filesystem::path(rerevved::map_packs::kOrderFileName) },
    };
}

bool App::SetupEnvironment()
{
    std::optional<std::filesystem::path> portableRoot;
    if (std::string(REXCVAR_GET(user_data_root)).empty())
    {
        portableRoot             = portable_mode::PortableRoot(rex::filesystem::GetExecutableFolder());
        const std::string reason = portable_mode::PrepareRoot(*portableRoot);
        if (!reason.empty())
        {
            const std::string message = fmt::format(
                "ReRevved keeps its saves and settings in a userdata folder beside the game, but cannot use "
                "it:\n\n{}\n\n{}\n\nMove the game to a folder you can write to, or start it with "
                "--user_data_root=<folder>.",
                portableRoot->string(),
                reason);
            REXLOG_ERROR("{}", message);
            rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, message);
            return false;
        }
    }

    if (!rex::ReXApp::SetupEnvironment())
    {
        return false;
    }

    // Game of the Week and Leaderboards need a Live sign-in; the SDK reports one without contacting
    // a service. Config and CLI still win.
    rex::cvar::SetFlagAsApplicationDefault("live_signin", "true");

    const std::string configuredRenderer = REXCVAR_GET(renderer);
#if REREVVED_DEVELOPER
    rendererBackend = rerevved::gpu::LatchRendererBackend(configuredRenderer);
    if (rendererBackend == rerevved::gpu::RendererBackend::Invalid)
    {
        REXLOG_ERROR("Invalid ReRevved renderer '{}'; expected xenos or native", configuredRenderer);
        return false;
    }
    const bool native = rendererBackend == gpu::RendererBackend::Native;
    if (const std::string nativeError = gpu::NativeStartupError(REXCVAR_GET(native_executor), REXCVAR_GET(native_api), native); !nativeError.empty())
    {
        REXLOG_ERROR("{}", nativeError);
        rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, nativeError);
        return false;
    }
    auto admission = gpu::AdmitNativeAppRoute(native, []<typename T>(std::string_view name, T)
                                              {
                                                  return rex::cvar::Query<T>(name);
                                              });
    if (!admission.empty())
    {
        REXLOG_ERROR("{}", admission);
        rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, admission);
        return false;
    }
#else
    rendererBackend   = gpu::LatchPlayerRendererBackend(configuredRenderer, rex::cvar::GetFlagSource("renderer") == rex::cvar::Source::kCommandLine);
    const bool native = rendererBackend == gpu::RendererBackend::Native;
    if (native)
    {
        // A shared developer profile can enable probes and experimental draw paths.
        // Restore player defaults in memory before any native services read them.
        for (const auto& flag : rex::cvar::GetRegistry())
            if (flag.category == "ReRevved" && flag.name.starts_with("native_") && flag.name != "native_diagnostics")
                rex::cvar::ResetToDefault(flag.name);
        if (const auto error = gpu::NativeStartupError("plume", "d3d12", true); !error.empty())
        {
            REXLOG_ERROR("{}", error);
            rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, error);
            return false;
        }
        std::error_code packError;
        if (!std::filesystem::is_regular_file(rex::filesystem::GetExecutableFolder() / "native-shaders" / "pack.toml", packError))
        {
            constexpr auto missing = "Experimental native rendering needs the native-shaders folder beside rerevved.exe. Check Files in the launcher or turn off native rendering to use Xenos.";
            REXLOG_ERROR("{}", missing);
            rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, missing);
            return false;
        }
    }
    else if (configuredRenderer != "xenos")
        REXLOG_WARN("Ignoring renderer '{}'; experimental native rendering requires a Windows launch option", configuredRenderer);
    if (!std::string(REXCVAR_GET(native_present_fixture)).empty())
        REXLOG_WARN("Ignoring developer-only native_present_fixture");
    // A saved gpu_plugin = "" outranks the Xenos default below and leaves a black window.
    if (const auto plugin = rex::cvar::Query<std::string>("gpu_plugin"); !native && plugin != "xenos")
    {
        REXLOG_WARN("Ignoring gpu_plugin '{}'; this build renders with Xenos", plugin);
        rex::cvar::SetFlagByName("gpu_plugin", "xenos");
    }
#endif
    gpu::guest_d3d::SetGammaNativeRenderer(native);
    if (native)
    {
        rex::cvar::SetFlagByName("gpu_plugin", "");
#if REREVVED_DEVELOPER
        nativeFixture = !std::string(REXCVAR_GET(native_present_fixture)).empty();
#endif
        REXLOG_INFO("ReRevved renderer selected: native ({})", nativeFixture ? "fixture" : "guest boot");
        const bool detailed = rex::cvar::GetFlagSource("native_diagnostics") == rex::cvar::Source::kCommandLine && REXCVAR_GET(native_diagnostics);
        if (!nativeFixture && (!REREVVED_DEVELOPER || detailed))
        {
            nativeLog = std::make_shared<NativeLog>(detailed);
            REXLOG_INFO("Experimental native rendering: diagnostics={}", detailed);
        }
        return nativeFixture || selectGameData();
    }
    else if (rendererBackend == rerevved::gpu::RendererBackend::Xenos)
    {
        rex::cvar::SetFlagAsApplicationDefault("gpu_plugin", "xenos");
    }
    REXLOG_INFO("ReRevved renderer selected: {}",
                rerevved::gpu::RendererBackendName(rendererBackend));
    // Before the graphics system reads the guest video mode.
    rerevved::display_aspect::LatchNarrow();

#if REREVVED_DEVELOPER
    const std::string adapterOutput = REXCVAR_GET(native_guest_adapter_output);
    if (!adapterOutput.empty())
    {
        std::filesystem::path resolved;
        if (rendererBackend != rerevved::gpu::RendererBackend::Xenos || !resolveShadowDirectory(adapterOutput, true, resolved))
        {
            REXLOG_ERROR("Label adapter capture requires Xenos and a fresh output directory under out");
            return false;
        }
    }

    const std::string sceneOutput = REXCVAR_GET(native_scene_capture);
    if (REXCVAR_GET(native_scene_capture_targets) &&
        (sceneOutput.empty() || !REXCVAR_GET(native_scene_capture_payloads) ||
         !REXCVAR_GET(native_scene_capture_target_bytes) || rendererBackend != rerevved::gpu::RendererBackend::Xenos))
    {
        REXLOG_ERROR("Scene targets require Xenos, scene payloads, a scene directory and a nonzero target byte budget");
        return false;
    }
    if (REXCVAR_GET(native_scene_capture_effects) &&
        (sceneOutput.empty() || !REXCVAR_GET(native_scene_capture_payloads) || std::string(REXCVAR_GET(native_route_trace)).empty()))
    {
        REXLOG_ERROR("Scene effects require native_scene_capture, native_scene_capture_payloads and native_route_trace");
        return false;
    }
    if (!sceneOutput.empty())
    {
        std::filesystem::path output;
        std::string           error;
        const auto            diagnostics = std::filesystem::absolute("out/diagnostics").lexically_normal();
        bool                  separate    = true;
        for (const auto& other : { adapterOutput, std::string(REXCVAR_GET(native_route_trace)) })
        {
            if (other.empty())
                continue;
            std::filesystem::path otherPath;
            if (!resolveShadowDirectory(other, true, otherPath) ||
                !resolveShadowDirectory(sceneOutput, true, output) || output == otherPath ||
                isContainedPath(output, otherPath) || isContainedPath(otherPath, output))
                separate = false;
        }
        if (rendererBackend != rerevved::gpu::RendererBackend::Xenos || !separate ||
            !resolveShadowDirectory(sceneOutput, true, output) || !isContainedPath(diagnostics, output) ||
            !rerevved::gpu::diagnostics::StartSceneResourceCapture(output, REXCVAR_GET(native_scene_capture_frames), REREVVED_GIT_COMMIT " " REREVVED_GIT_DIRTY, REXGLUE_GIT_REVISION " " REXGLUE_GIT_DIRTY, error, REXCVAR_GET(native_scene_capture_payloads), REXCVAR_GET(native_scene_capture_payload_bytes), REXCVAR_GET(native_scene_capture_effects), REXCVAR_GET(native_scene_capture_targets), REXCVAR_GET(native_scene_capture_target_bytes), REXCVAR_GET(native_scene_capture_arm_frame), { REXCVAR_GET(native_scene_capture_arm_ps_digest), REXCVAR_GET(native_scene_capture_arm_delay), REXCVAR_GET(native_scene_capture_windows) }))
        {
            REXLOG_ERROR("Scene capture requires Xenos and a fresh separate directory under out/diagnostics: {}", error);
            return false;
        }
    }

    const std::string referenceOutput = REXCVAR_GET(native_xenos_frame_reference);
    if (!referenceOutput.empty() || REXCVAR_GET(native_xenos_frame_reference_arm_frame) || !REXCVAR_GET(native_xenos_frame_reference_arm_ps_digest).empty())
    {
        std::filesystem::path                                        output;
        std::string                                                  error;
        const auto                                                   diagnostics = std::filesystem::absolute("out/diagnostics").lexically_normal();
        const rerevved::gpu::diagnostics::XenosFrameReferenceOptions options{ REXCVAR_GET(native_xenos_frame_reference_arm_frame), REXCVAR_GET(native_xenos_frame_reference_arm_ps_digest), REXCVAR_GET(native_xenos_frame_reference_arm_delay), REXCVAR_GET(native_xenos_frame_reference_windows) };
        if (rendererBackend != rerevved::gpu::RendererBackend::Xenos ||
            !resolveShadowDirectory(referenceOutput, true, output) || !isContainedPath(diagnostics, output) ||
            !rerevved::gpu::diagnostics::StartXenosFrameReference(output, options, error))
        {
            REXLOG_ERROR("Xenos frame reference requires Xenos and a fresh directory under out/diagnostics: {}", error);
            return false;
        }
    }

    const std::string harvestOutput = REXCVAR_GET(native_shader_harvest);
    const std::string harvestCaller = REXCVAR_GET(native_shader_harvest_caller);
    if (!harvestOutput.empty() || !harvestCaller.empty())
    {
        std::filesystem::path        output;
        std::string                  error;
        std::optional<std::uint32_t> caller;
        std::uint32_t                parsed      = 0;
        const auto                   diagnostics = std::filesystem::absolute("out/diagnostics").lexically_normal();
        bool                         separate    = resolveShadowDirectory(harvestOutput, true, output);
        for (const auto& other : { adapterOutput, sceneOutput, referenceOutput, std::string(REXCVAR_GET(native_route_trace)) })
        {
            std::error_code pathError;
            const auto      otherPath = std::filesystem::absolute(other, pathError).lexically_normal();
            if (!other.empty() && (pathError || output == otherPath || isContainedPath(output, otherPath) || isContainedPath(otherPath, output)))
                separate = false;
        }
        if (!harvestCaller.empty())
        {
            if (!rerevved::gpu::diagnostics::ParseShaderHarvestCaller(harvestCaller, parsed))
                separate = false;
            caller = parsed;
        }
        const auto                                       frameForms = REXCVAR_GET(native_shader_harvest_frame_forms);
        const auto                                       frameMiB   = REXCVAR_GET(native_shader_harvest_frame_mib);
        rerevved::gpu::diagnostics::ShaderHarvestOptions options{ caller, frameForms, std::uint64_t(frameMiB) << 20 };
        const std::string                                knownList = REXCVAR_GET(native_shader_harvest_known);
        for (std::size_t begin = 0; begin <= knownList.size();)
        {
            const auto end  = std::min(knownList.find(';', begin), knownList.size());
            const auto item = knownList.substr(begin, end - begin);
            if (!item.empty())
                options.known.push_back(std::filesystem::absolute(item).lexically_normal());
            begin = end + 1;
        }
        if (const std::string arm = REXCVAR_GET(native_shader_harvest_arm); !arm.empty())
            options.armFile = std::filesystem::path(arm).is_absolute() ? std::filesystem::path(arm) : output / arm;
        for (const auto& known : options.known)
            if (known == output || isContainedPath(known, output))
                separate = false;
        if (rendererBackend != rerevved::gpu::RendererBackend::Xenos || !separate || !isContainedPath(diagnostics, output) || frameForms > 16 || frameMiB < 1 ||
            frameMiB > 65536 || (!options.armFile.empty() && !frameForms) ||
            !rerevved::gpu::diagnostics::StartShaderHarvest(output, options, rerevved::gpu::guest_d3d::ReadGuestMemory, error))
        {
            REXLOG_ERROR("Shader harvest requires Xenos, a fresh separate directory under out/diagnostics, an optional 0x-prefixed 8-digit caller, 0..16 frame forms "
                         "(at least 1 with an arm file), 1..65536 MiB and readable known harvests: {}",
                         error);
            return false;
        }
    }

    const std::string routeOutput = REXCVAR_GET(native_route_trace);
    if (!routeOutput.empty())
    {
        std::filesystem::path output;
        std::filesystem::path adapterDirectory;
        std::string           error;
        const auto            diagnostics = std::filesystem::absolute("out/diagnostics").lexically_normal();
        if (!resolveShadowDirectory(routeOutput, true, output) ||
            !isContainedPath(diagnostics, output) ||
            (!adapterOutput.empty() &&
             (!resolveShadowDirectory(adapterOutput, true, adapterDirectory) ||
              output == adapterDirectory || isContainedPath(output, adapterDirectory) ||
              isContainedPath(adapterDirectory, output))) ||
            !rerevved::gpu::diagnostics::StartRouteTrace(output,
                                                         REREVVED_GIT_COMMIT " " REREVVED_GIT_DIRTY,
                                                         REXGLUE_GIT_REVISION " " REXGLUE_GIT_DIRTY,
                                                         error))
        {
            REXLOG_ERROR("Route trace requires a fresh directory under out/diagnostics: {}", error);
            return false;
        }
    }
#endif

    return selectGameData();
}

bool App::selectGameData()
{
    if (!game_data_root().empty())
    {
        return true;
    }

    auto releases = rerevved::Releases();

    rex::system::GameDataSelectorSettings settings;
    settings.default_xex_sha256 = releases.front().fileSha256;
    for (const auto& release : releases.subspan(1))
    {
        settings.alternate_default_xex_sha256.emplace_back(release.fileSha256);
    }
    settings.sibling_xexp_sha256 = rerevved::kUpdateXexpSha256;
    settings.config_path         = user_data_root() / "rerevved.toml";
    return rex::system::GameDataSelector::EnsureGameData(settings);
}

bool App::ConstructRuntime(const rex::PathConfig& paths)
{
    rerevved::game_language::ApplyAtBoot();
    // Only UI-thread GOTW seeds update the unchecked Week initialized here.
    rerevved::gotw::SeedWeekFromClock();
    rerevved::gotw::SetSeedDispatcher([this](std::function<void()> update)
                                      {
                                          app_context().CallInUIThreadDeferred(std::move(update));
                                      },
                                      gameplayUiAlive);
    if (rendererBackend == gpu::RendererBackend::Native)
    {
        if (nativeFixture)
            return false;
        return rex::ReXApp::ConstructRuntime(paths) && startGuestVideoServices();
    }
    return rex::ReXApp::ConstructRuntime(paths);
}

std::unique_ptr<rex::ui::ImmediateDrawer> App::OnCreateImmediateDrawer()
{
#if defined(_WIN32)
    if (rendererBackend == gpu::RendererBackend::Native)
    {
        nativeOverlays = std::make_shared<gpu::NativeOverlayMailbox>();
        return std::make_unique<gpu::NativeImmediateDrawer>(nativeOverlays);
    }
#endif
    return nullptr;
}

bool App::SetupPresentation()
{
    if (!rex::ReXApp::SetupPresentation())
    {
#if REREVVED_DEVELOPER
        if (rendererBackend == gpu::RendererBackend::Native && !window() &&
            !REXCVAR_GET(native_present_trace).empty() && !std::filesystem::exists(REXCVAR_GET(native_present_trace)))
        {
            std::ofstream trace(REXCVAR_GET(native_present_trace));
            trace << "[[event]]\nname = 'unavailable'\nframe = 0\nvalue = 0\n";
        }
#endif
        return false;
    }

    if (rendererBackend == rerevved::gpu::RendererBackend::Native)
    {
        // Before the native session and the guest start, so every failure path can arm it.
        enableBoundedClose();
        return setupNativePresentation();
    }
    // The Xenos plugin owns this cvar, so it is not registered until the base
    // presentation setup loads the plugin.
    else
    {
        for (const auto& [name, value] : kXenosDefaults)
        {
            rex::cvar::SetFlagAsApplicationDefault(name, value);
        }
        rerevved::display_aspect::Initialize(REREVVED_GIT_COMMIT " " REREVVED_GIT_DIRTY, REXGLUE_GIT_REVISION " " REXGLUE_GIT_DIRTY);
    }

#if REREVVED_DEVELOPER
    if (const std::string adapterOutput = REXCVAR_GET(native_guest_adapter_output); !adapterOutput.empty())
    {
        std::filesystem::path output;
        std::string           error;
        if (!resolveShadowDirectory(adapterOutput, true, output) ||
            !rerevved::gpu::diagnostics::StartLabelAdapterCapture(output, { rerevved::gpu::guest_d3d::ReadGuestMemory }, error))
        {
            REXLOG_ERROR("Label adapter setup failed: {}", error);
            return false;
        }
    }
#endif
    if (REXCVAR_GET(xenos_frame_counter) && rendererBackend == rerevved::gpu::RendererBackend::Xenos)
    {
        rerevved::xenos_frames::Start();
    }
    return true;
}

std::optional<rex::PathConfig> App::OnFinalizePaths(const rex::PathConfig& defaults, std::function<void(rex::PathConfig)> resume)
{
    (void)resume;
    if (rendererBackend == gpu::RendererBackend::Native && nativeFixture)
        return std::nullopt;

    auto paths = defaults;
    if (paths.game_data_root.empty())
    {
        paths.game_data_root = std::filesystem::path(std::string(REXCVAR_GET(game_data_root)));
    }

    auto result = rerevved::VerifyContentRoot(paths.game_data_root, rerevved::ContentDepth::Quick);
    if (!result.ok)
    {
        std::string message = fmt::format("The game content folder failed validation:\n{}\n\n", paths.game_data_root.string());
        for (std::size_t index = 0; index < result.errors.size(); ++index)
        {
            REXLOG_ERROR("Content validation: {}", result.errors[index]);
            if (index < kMaxReportedErrors)
            {
                message += result.errors[index] + "\n";
            }
        }
        if (result.errors.size() > kMaxReportedErrors)
        {
            message += fmt::format("... and {} more (see log).\n", result.errors.size() - kMaxReportedErrors);
        }
        for (const auto& error : result.errors)
        {
            // The GFX_ files ship with the title update, not the disc.
            if (error.find("GFX_") != std::string::npos)
            {
                message += "\nThe missing GFX_ files come from the version 1.3 title update; copy its Resource folder over the content folder.\n";
                break;
            }
        }
        message += "\nFix the folder, or remove game_data_root from rerevved.toml to run the selector again.";
        rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, message);
        app_context().RequestDeferredQuit();
        return std::nullopt;
    }

    return paths;
}

void App::OnPreSystemLinkInit()
{
    rerevved::support_log::LogStartup(user_data_root());

    if (!rerevved::DiscordInvitesEnabled() || !REXCVAR_GET(discord_join_launch))
    {
        return;
    }

    // Discord sends the join event only after this launch connects, so wait
    // for it before the System Link settings freeze.
    const std::string secret =
        rex::discord_rpc::WaitForJoin(rerevved::kDiscordClientId, kDiscordJoinWait);
    if (secret.empty())
    {
        REXLOG_INFO("Discord join launch: no join arrived; starting normally");
        return;
    }
    const bool applied = rex::cvar::SetFlagByName("live_invite", secret);
    REXLOG_INFO("Discord join launch: invite {}", applied ? "applied" : "rejected");
}

void App::OnPostLoadXexImage()
{
    rex::ReXApp::OnPostLoadXexImage();
    rerevved::gfx_movie_rows::SetGameRoot(game_data_root());
    if (!rerevved::custom_achievements::Register())
    {
        REXLOG_WARN("Custom achievements: registration failed");
    }
    std::vector<rerevved::achievement_icons::Source> wanted;
    for (const auto& achievement : rerevved::custom_achievements::AllAchievements())
    {
        if (auto source = rerevved::achievement_icons::ParseIconPath(achievement.icon_path))
            wanted.push_back(std::move(*source));
    }
    const auto customRead = [](const rerevved::achievement_icons::CustomSource& source) -> std::optional<rerevved::retail_ui_art::Image>
    {
        if (source.packageId != "canada" || source.entry != rerevved::custom_civilization::kAchievementWinFile)
            return std::nullopt;
        for (size_t slot = 0; slot < rerevved::custom_civilization::LoadedCount(); ++slot)
        {
            const int32_t civilization = rerevved::custom_civilization::kFirstCustomCivilization + static_cast<int32_t>(slot);
            if (rerevved::custom_civilization::PackageId(civilization) != source.packageId)
                continue;
            const auto* definition = rerevved::custom_civilization::Find(civilization);
            if (!definition || definition->achievementWin.empty())
                return std::nullopt;
            std::string error;
            return rerevved::retail_ui_art::DecodeDds(definition->achievementWin, &error);
        }
        return std::nullopt;
    };
    auto icons = std::make_shared<rerevved::achievement_icons::Provider>(rerevved::achievement_icons::GameReader(game_data_root(), std::move(wanted)), customRead);
    rex::ui::AchievementIconCache::SetProvider([icons](const rex::system::AchievementInfo& info)
                                               {
                                                   return (*icons)(info);
                                               });
}

bool App::overlaysReady() const
{
#if defined(_WIN32)
    return !nativeOverlays || nativeOverlays->Ready();
#else
    return true;
#endif
}

void App::OnPostSetup()
{
    rex::ReXApp::OnPostSetup();
    // Only guest user 0 has a profile; a pad on another slot loops the game's sign-in prompt.
    if (auto* input = dynamic_cast<rex::input::InputSystem*>(runtime()->input_system()))
    {
        input->SetDeviceAssignment(std::make_unique<rex::input::SharedAssignment>());
        // An overlay that cannot be drawn never closes, so it must not capture the pad or guest input.
        input->SetActiveCallback([this]
                                 {
                                     return !(overlaysReady() && IsOverlayInputCaptured());
                                 });
        input->SetGamepadCaptureCallback([this]
                                         {
                                             return overlaysReady() && imgui_drawer() && imgui_drawer()->WantsGamepad();
                                         });
    }
    ApplySceneDrawMemoFlags(false);
#if REREVVED_DEVELOPER && defined(_WIN32)
    if (!REXCVAR_GET(main_thread_pc_samples).empty())
    {
        mainThreadSamples = new MainThreadSamples; // Never freed: its thread outlives the app.
        mainThreadSamples->sampler.EnableStacks(48);
        mainThreadSamples->sampler.EnableTag(gpu::guest_d3d::guestSampleTag, gpu::guest_d3d::SampleTagNames());
        if (!REXCVAR_GET(native_frame_timing) && (REXCVAR_GET(main_thread_pc_samples_min_draws) || REXCVAR_GET(main_thread_pc_samples_min_mirror_kib)))
            REXLOG_WARN("main_thread_pc_samples with a window floor keeps no sample without native_frame_timing, which ends the windows");
        mainThreadSamples->gpuSampler.EnableStacks(48);
        mainThreadSamples->recorderSampler.EnableStacks(48);
        mainThreadSamples->workerSampler.EnableStacks(48);
        if (REXCVAR_GET(main_thread_pc_samples_timeline))
        {
            if (!REXCVAR_GET(native_frame_timing))
                REXLOG_WARN("main_thread_pc_samples_timeline marks samples by swap only with native_frame_timing; every mark stays 0");
            mainThreadSamples->sampler.EnableMarks(sampleSwapMark);
            mainThreadSamples->gpuSampler.EnableMarks(sampleSwapMark);
            mainThreadSamples->recorderSampler.EnableMarks(sampleSwapMark);
            mainThreadSamples->workerSampler.EnableMarks(sampleSwapMark);
        }
        std::thread([samples = mainThreadSamples]
                    {
                        for (bool found = false, recorderFound = false, workerFound = false;;)
                        {
                            std::this_thread::sleep_for(std::chrono::seconds(found ? 10 : 1));
                            std::lock_guard lock(samples->mutex);
                            if (samples->written)
                                return;
                            if (found)
                            {
                                if (!REXCVAR_GET(main_thread_pc_samples_min_draws) && !REXCVAR_GET(main_thread_pc_samples_min_mirror_kib))
                                {
                                    samples->sampler.EndWindow(true);
                                    samples->gpuSampler.EndWindow(true);
                                    samples->recorderSampler.EndWindow(true);
                                    samples->workerSampler.EndWindow(true);
                                }
                                if (recorderFound && workerFound)
                                    continue;
                            }
                            for (const auto& thread : gpu::SampleProcessThreadCpu())
                            {
                                if (thread.id == gpu::kThreadCpuWholeProcess)
                                    continue;
                                const auto name = gpu::ThreadCpuName(thread.id);
                                if (name.starts_with("CivConsole"))
                                {
                                    samples->sampler.Retarget(thread.id);
                                    found = true;
                                }
                                else if (name.starts_with("GPU_Commands"))
                                    samples->gpuSampler.Retarget(thread.id);
                                else if (name.starts_with("NativeRecorder") || name.starts_with("NativePlumeStream"))
                                {
                                    samples->recorderSampler.Retarget(thread.id);
                                    recorderFound = true;
                                }
                                else if (name.starts_with("NativeDrawWorker"))
                                {
                                    samples->workerSampler.Retarget(thread.id);
                                    workerFound = true;
                                }
                            }
                        }
                    })
            .detach();
    }
    if (REXCVAR_GET(thread_cpu_summary))
        std::thread([]
                    {
                        auto earlier        = gpu::SampleProcessThreadCpu();
                        auto earlierMachine = gpu::SampleMachineCpu();
                        auto start          = std::chrono::steady_clock::now();
                        for (;;)
                        {
                            std::this_thread::sleep_for(std::chrono::seconds(10));
                            auto       later        = gpu::SampleProcessThreadCpu();
                            const auto now          = std::chrono::steady_clock::now();
                            auto       laterMachine = gpu::SampleMachineCpu();
                            REXLOG_INFO("Thread CPU: {}{}", gpu::FormatThreadCpuSummary(earlier, later, std::chrono::duration<double, std::milli>(now - start).count(), &gpu::ThreadCpuName), gpu::FormatMachineCpu(earlierMachine, laterMachine));
                            earlierMachine = laterMachine;
                            earlier        = std::move(later);
                            start          = now;
                        }
                    })
            .detach();
    if (REXCVAR_GET(thread_cpu_machine_1s))
        std::thread([]
                    {
                        auto earlier = gpu::SampleMachineCpu();
                        auto start   = std::chrono::steady_clock::now();
                        for (;;)
                        {
                            std::this_thread::sleep_for(std::chrono::seconds(1));
                            auto       later = gpu::SampleMachineCpu();
                            const auto now   = std::chrono::steady_clock::now();
                            if (const auto fields = gpu::FormatMachineCpuLine(earlier, later, std::chrono::duration<double, std::milli>(now - start).count()); !fields.empty())
                                REXLOG_INFO("Machine CPU: {}", fields);
                            earlier = later;
                            start   = now;
                        }
                    })
            .detach();
    if ((REXCVAR_GET(native_swap_records) || REXCVAR_GET(native_draw_memo_sightings)) && !REXCVAR_GET(native_frame_timing))
        REXLOG_WARN("native_swap_records and native_draw_memo_sightings log only with native_frame_timing, which ends the windows");
#endif
    window()->AddInputListener(&keybindCapture, rerevved::keybind_capture::kListenerZ);
    (void)rerevved::screenshots::EnsureFolder(rerevved::screenshots::Folder(user_data_root()));
    rex::ui::RegisterBind(rerevved::screenshots::kBindName, rerevved::screenshots::kDefaultKey, "Take screenshot", [this]
                          {
                              if (!keyDownRepeat)
                                  takeScreenshot();
                          });
    runtime()->SetModLoadoutChangedCallback([this]
                                            {
                                                PublishModSnapshot(*runtime());
                                            });
    // Live rule replacement is refused for the same network game, so the overlay locks loadout edits.
    runtime()->SetModLoadoutLockProvider([]() -> std::optional<std::string>
                                         {
                                             if (!rerevved::gameplay_session::RuleReplacementAllowed())
                                             {
                                                 return std::string(rerevved::gameplay_session::kModsLockedReason);
                                             }
                                             if (rerevved::host_mod_match::Active())
                                             {
                                                 return std::string(rerevved::host_mod_match::kLockedReason);
                                             }
                                             return std::nullopt;
                                         });

    // Resolve selected package assets after the SDK builds the loadout and before the guest main thread resumes.
    (void)rerevved::main_menu_logo::ResolveSelectedLogo(
        runtime()->active_asset_overlays(),
        nullptr,
        rerevved::display_aspect::NarrowLatched() ? rerevved::main_menu_logo::kNarrowScale : 1.0f);
    rerevved::retail_dlc::RegisterFolder(rex::filesystem::GetExecutableFolder() /
                                         rerevved::retail_dlc::kDlcDirectory);
    rerevved::map_packs::RegisterSelected(
        rerevved::map_packs::SelectEnabled(
            runtime()->user_data_root(),
            rex::filesystem::GetExecutableFolder() / rerevved::map_packs::kMapsDirectory));

    if (rerevved::button_icons::ActiveFamily() == rerevved::button_icons::Family::kKeyboard)
    {
        (void)rerevved::keyboard_icons::Prepare(rex::filesystem::GetExecutableFolder() / "button-icons" / "xelu-light",
                                                [](std::string_view keybind)
                                                {
                                                    return rex::cvar::Query<std::string>(keybind);
                                                });
    }

    // Exit Game arrives on the guest thread; close runs on the UI thread.
    rerevved::pause_menu::SetHostActions({
        .quit = [this, alive = std::weak_ptr(gameplayUiAlive)]
        {
            app_context().CallInUIThreadDeferred([this, alive]
                                                 {
                                                     const auto live = alive.lock();
                                                     if (!live || !live->load())
                                                         return;
                                                     if (OnWindowCloseRequested())
                                                         window()->RequestClose();
                                                 });
        },
        .nativeSession = [this]
        {
            return nativePresentation != nullptr;
        },
    });

    rerevved::online_host::SetHostActions({
        .quit = [this, alive = std::weak_ptr(gameplayUiAlive)]
        {
            app_context().CallInUIThreadDeferred([this, alive]
                                                 {
                                                     const auto live = alive.lock();
                                                     if (!live || !live->load())
                                                         return;
                                                     if (OnWindowCloseRequested())
                                                         window()->RequestClose();
                                                 });
        },
        .copy = [this](std::string text)
        {
            app_context().CallInUIThreadDeferred([text = std::move(text)]
                                                 {
                                                     SDL_SetClipboardText(text.c_str());
                                                 });
        },
    });

    rerevved::retail_audio::PublishOverrides();
    rerevved::retail_audio::RegisterChangeCallbacks();

    {
        auto layout = std::make_shared<rex::ui::SettingsLayout>();
        rerevved::ConfigureSettingsLayout(*layout);
        rerevved::ApplyHostingRows(*layout, rex::cvar::Query<bool>("online_host"));
        const auto alive = std::weak_ptr(gameplayUiAlive);
        rerevved::native_settings::SetHost({
            .post = [this, alive](std::function<void()> job)
            {
                const auto live = alive.lock();
                if (!live || !live->load())
                    return false;
                app_context().CallInUIThreadDeferred([alive, job = std::move(job)]
                                                     {
                                                         const auto live = alive.lock();
                                                         if (live && live->load())
                                                             job();
                                                     });
                return true;
            },
            .alive = [alive]
            {
                const auto live = alive.lock();
                return live && live->load();
            },
            .configPath     = user_data_root() / "rerevved.toml",
            .monitorChoices = []
            {
                return rex::ui::MonitorChoiceLabels();
            },
            .openOptionsPage = [this]
            {
                CloseBuiltinOverlay(BuiltinOverlay::kSettings);
                return openOptionsPage();
            },
            .optionsPageOpen = [gate = optionsGate](std::uint64_t id)
            {
                return gate->IsOpen(id);
            },
            // Queued through post: UI thread only, never after title shutdown.
            .closeOptionsPage = [this](std::uint64_t id)
            {
                if (id == optionsPageId)
                    releaseOptionsPage();
            },
            .layout = layout,
        });
    }

    rerevved::StartPresence();
    rerevved::host_mod_match::SetAppHooks({
        .post = [this, alive = std::weak_ptr(gameplayUiAlive)](std::function<void()> job)
        {
            const auto live = alive.lock();
            if (!live || !live->load())
                return false;
            return app_context().CallInUIThreadDeferred([alive, job = std::move(job)]
                                                        {
                                                            const auto live = alive.lock();
                                                            if (live && live->load())
                                                                job();
                                                        });
        },
        .inFrontend = []
        {
            GameplayState state{};
            return GetGameplayState(&state, sizeof(state)) == GAMEPLAY_OK && (state.validFields & GAMEPLAY_VALID_FRONTEND) != 0 && !state.gameplayActive;
        },
    });
    rerevved::lobby_content_watch::Start();

    window()->SetTitle(rendererBackend == rerevved::gpu::RendererBackend::Native
                           ? kNativeGuestTitle
                           : "ReRevved");
}

void App::OnPostLaunchModule(rex::system::XThread* thread)
{
    rex::ReXApp::OnPostLaunchModule(thread);
    // Script dispatch has decided which mods are active. This must run before the guest main thread starts.
    std::vector<rerevved::map_packs::ModContent> modContent;
    for (const auto& mod : runtime()->active_mods_info())
    {
        auto            root = mod.mod_root / rerevved::map_packs::kModContentDirectory;
        std::error_code ec;
        if (std::filesystem::is_regular_file(root / rerevved::map_packs::kArchiveName, ec))
        {
            const auto* entry = runtime()->mod_catalog().Find(mod.id);
            modContent.push_back({ mod.id, std::move(root), entry && entry->active });
        }
    }
    rerevved::map_packs::RegisterModArchives(modContent, game_data_root(), rerevved::retail_dlc::RegisteredEntryNames());
    rerevved::custom_civilization_probe::LoadFromPackages(runtime()->mod_catalog());
    PublishModSnapshot(*runtime());
    rerevved::support_log::LogLoadout(*runtime());
    rerevved::support_log::EnterPhase("guest launched");
}

void App::OnGuestThreadExit(rex::system::XThread* thread)
{
    (void)thread;
    rerevved::support_log::EnterPhase("shutting down");
    rerevved::xenos_frames::Finalize();
    rerevved::display_aspect::Shutdown();
}

std::uint64_t App::openOptionsPage()
{
    if (optionsPage)
    {
        if (!optionsPage->Closing())
            return optionsPageId;
        releaseOptionsPage();
    }
    auto* drawer = imgui_drawer();
    auto  host   = rerevved::native_settings::Host();
    if (!drawer || !host || !host->layout || !overlaysReady())
        return 0;
    rerevved::OptionsPageEnv env;
    env.host     = std::move(*host);
    env.gameRoot = [this]
    {
        return game_data_root();
    };
    env.captureKeys    = &keybindCapture.Keys();
    env.keyboardArtDir = []
    {
        return rex::filesystem::GetExecutableFolder() / "button-icons" / "xelu-light";
    };
    env.immediateDrawer = [this]
    {
        return immediate_drawer();
    };
    // Close is requested inside draw; reset next UI turn only if no newer page replaced it.
    const auto generation = ++optionsPageGeneration;
    env.requestClose      = [this, alive = std::weak_ptr(gameplayUiAlive), generation]
    {
        app_context().CallInUIThreadDeferred([this, alive, generation]
                                             {
                                                 const auto live = alive.lock();
                                                 if (live && live->load() && generation == optionsPageGeneration)
                                                     resetOptionsPage();
                                             });
    };
    // Defer Settings until Mods edits are discarded; the generation keeps queued requests from outliving the page.
    env.closeSettings = [this, alive = std::weak_ptr(gameplayUiAlive), generation]
    {
        app_context().CallInUIThreadDeferred([this, alive, generation]
                                             {
                                                 const auto live = alive.lock();
                                                 if (live && live->load() && generation == optionsPageGeneration)
                                                     CloseBuiltinOverlay(BuiltinOverlay::kSettings);
                                             });
    };
    env.openSettings = [this, alive = std::weak_ptr(gameplayUiAlive), generation]
    {
        app_context().CallInUIThreadDeferred([this, alive, generation]
                                             {
                                                 const auto live = alive.lock();
                                                 if (live && live->load() && generation == optionsPageGeneration)
                                                     OpenBuiltinOverlay(BuiltinOverlay::kSettings);
                                             });
    };
    env.appContext = &app_context();
    REXLOG_INFO("Opening the Options page");
    optionsPage   = std::make_unique<rerevved::OptionsPage>(drawer, std::move(env));
    optionsPageId = optionsGate->Opened();
    return optionsPageId;
}

void App::resetOptionsPage()
{
    optionsPage.reset();
    optionsGate->Closed(optionsPageId);
}

void App::releaseOptionsPage()
{
    ++optionsPageGeneration;
    resetOptionsPage();
}

// Never waits: with the state busy only the atomic counters print. Setter hooks may still be running
// after producer shutdown, so complete=true does not prove every hook has returned.
static void reportFinalOwnedState(const char* incompleteReason)
{
    if (!gpu::guest_d3d::OwnedStateEnabled())
        return;
    try
    {
        bool       busy   = false;
        const auto fields = gpu::guest_d3d::FormatOwnedStateBounded(&busy);
        REXLOG_INFO("Native owned state: final complete={} reason={}{}", (!busy && !incompleteReason) ? "true" : "false", busy ? "busy" : (incompleteReason ? incompleteReason : "none"), fields);
    }
    catch (...)
    {
    }
}

static void reportFinalShadowRecord()
{
    if (!REXCVAR_GET(native_shadow_record))
        return;
    try
    {
        REXLOG_INFO("Native shadow record: final {}", gpu::guest_d3d::FormatShadowRecordCounts(gpu::guest_d3d::SnapshotNativeDrawShadowRecordCounts()));
        if (REXCVAR_GET(native_shadow_worker))
            REXLOG_INFO("Native shadow worker: final {}", gpu::guest_d3d::FormatShadowWorkerCounts(gpu::guest_d3d::SnapshotNativeDrawShadowWorkerCounts()));
    }
    catch (...)
    {
    }
}

static void reportFinalDrainStats()
{
    if (!REXCVAR_GET(native_draw_drain_stats))
        return;
    try
    {
        REXLOG_INFO("GPU draw drain stats: final{}", gpu::guest_d3d::FormatNativeDrawDrainStats(gpu::guest_d3d::SnapshotNativeDrawDrainStats()));
    }
    catch (...)
    {
    }
}

#if REREVVED_DEVELOPER
// Both exits report because a window close can bypass OnShutdown. The first report always logs;
// later ones log only new counts. Guest threads may still run at a window close.
static void reportFinalOriginalCensus(bool producersStopped)
{
    namespace census = rerevved::gpu::guest_d3d;
    if (!census::OriginalCensusRequested())
        return;
    using namespace std::chrono_literals;
    static std::atomic<bool> reported{ false };
    const bool               first  = !reported.exchange(true);
    const bool               quiet  = first && census::WaitForCensusQuiet(50ms, 500ms);
    const auto               fields = census::FormatCensusCounts(census::TakeCensusCounts());
    const auto               depths = census::SnapshotHookDepths();
    if (first || !fields.empty())
        REXLOG_INFO("Original census final: n5_final_producers_stopped={} n5_final_quiet={}{}{}{}{}{}{}{}{}{}",
                    producersStopped ? 1 : 0,
                    quiet ? 1 : 0,
                    fields,
                    census::FormatIndexedBufferConsumeCounts(census::TakeIndexedBufferConsumeCounts()),
                    census::FormatUserPointerConsumeCounts(census::TakeUserPointerConsumeCounts()),
                    census::FormatLowererConsumeCounts(census::TakeLowererConsumeCounts()),
                    census::FormatWindowWriterConsumeCounts(census::TakeWindowWriterConsumeCounts()),
                    census::FormatResolveConsumeCounts(census::TakeResolveConsumeCounts()),
                    census::FormatClearConsumeCounts(census::TakeClearConsumeCounts()),
                    census::FormatSetPredicationConsumeCounts(census::TakeSetPredicationConsumeCounts()),
                    census::FormatHookDepths(depths));
}
#endif

void App::OnShutdown()
{
    optionsGate->Shutdown();
    releaseOptionsPage();
    if (window())
        window()->RemoveInputListener(&keybindCapture);
    rex::ui::UnregisterBind(rerevved::screenshots::kBindName);
    rerevved::gotw::SetSeedDispatcher({});
    rerevved::pause_menu::SetHostActions({});
    rerevved::online_host::SetHostActions({});
    rerevved::native_settings::SetHost({});
#if REREVVED_DEVELOPER
    rerevved::gpu::guest_d3d::ReportCompletionProbe(true);
    rerevved::gpu::guest_d3d::ReportTilingRestore(true);
    rerevved::gpu::guest_d3d::ReportVsReadbackProbe(true);
    rerevved::gpu::guest_d3d::ReportVideoScalerStub(true);
    rerevved::gpu::guest_d3d::ReportVideoDisplayModeStub(true);
    rerevved::gpu::guest_d3d::ReportVideoImportStubs(true);
    writeNativePcSamples();
    writeMainThreadPcSamples();
    if (const auto memo = gpu::guest_d3d::SceneCorpusDrawMemoCounters(); memo.hits + memo.misses)
        REXLOG_INFO("Draw memo: hits={} misses={} stores={} evictions={} disqualified={} over_budget=0 verified={} mismatches={} first_sightings={}", memo.hits, memo.misses, memo.stores, memo.evictions, memo.disqualified, memo.verified, memo.mismatches, memo.firstSightings);
    logDrawFastPath();
#endif
    // The guest has exited: stop the ledger and producers, then the draw dispatcher, then MMIO,
    // and release title video services before the Runtime.
    bool guestVideoStopped = true;
    if (guestVideo)
    {
        closeNativeCompletion();
        guestVideoStopped    = guestVideo->StopProducers(gpu::kVblankJoinTimeout);
        const bool withdrawn = removeNativeDraws();
        reportFinalOwnedState(!guestVideoStopped ? "producers_not_stopped" : (!withdrawn ? "draws_not_withdrawn" : nullptr));
        if (runtime())
            runtime()->SetDetachedVideoDelegate(nullptr);
        if (guestVideoStopped)
        {
            guestVideo->Shutdown(std::chrono::milliseconds::zero());
            guestVideo.reset();
        }
        releaseNativeFrames(withdrawn && guestVideoStopped);
    }
    reportCompareTotals();
    if (guestVideoStopped)
    {
#if REREVVED_DEVELOPER
        rerevved::gpu::guest_d3d::CloseOriginalResidueProbe();
        rerevved::gpu::guest_d3d::ReportOriginalResidueProbe(true);
#endif
#if REREVVED_DEVELOPER
        if (rerevved::gpu::guest_d3d::RingConsumeCvar())
            rerevved::gpu::guest_d3d::ReportRingConsume();
#endif
    }
    reportFinalShadowRecord();
    reportFinalDrainStats();
#if REREVVED_DEVELOPER
    reportFinalOriginalCensus(guestVideoStopped);
#endif
#if defined(_WIN32)
    if (nativePresentation)
    {
        {
            // Retained workers must not post through a destroyed app context.
            std::lock_guard lock(*nativeDispatchMutex);
            gameplayUiAlive->store(false);
        }
        if (!nativeDrain)
            nativeDrain = nativePresentation->Close();
        nativeDrain->result.wait_until(nativeDrain->deadline.Expiry());
        if (nativeLog)
            nativeLog->Report();
        if (!guestVideoStopped)
            hardExitAfterMissedVblankJoin();
        releaseOptionsPage();
        ShutdownOverlays();
        nativePresentation->FlushTrace();
#if REREVVED_DEVELOPER
        {
            std::string cadenceError;
            if (!gpu::CloseNativeCadenceTrace(cadenceError))
                REXLOG_ERROR("Native cadence trace close failed: {}", cadenceError);
        }
        {
            std::string effectError;
            if (!gpu::guest_d3d::CloseDrawEffectProbe(effectError))
                REXLOG_ERROR("Native draw effect probe close failed: {}", effectError);
        }
#endif
        nativePresentation.reset();
        return;
    }
#endif
    if (!guestVideoStopped)
        hardExitAfterMissedVblankJoin();
    rerevved::xenos_frames::Finalize();
    rerevved::display_aspect::Shutdown();
    gameplayUiAlive->store(false);
    SetGuestFrameStats({});
#if REREVVED_DEVELOPER
    rerevved::gpu::diagnostics::StopRouteTrace();
    rerevved::gpu::diagnostics::StopSceneResourceCapture();
    rerevved::gpu::diagnostics::StopShaderHarvest();
    rerevved::gpu::diagnostics::StopXenosFrameReference();
    rerevved::gpu::diagnostics::StopLabelAdapterCapture();
#endif
    rerevved::StopPresence();
    rerevved::lobby_content_watch::Stop();
    nativeRenderer.Shutdown();
}

bool App::OnWindowCloseRequested()
{
#if defined(_WIN32)
    if (nativePresentation && boundedClose)
    {
        // This close is accepted, never vetoed: the first delivered request starts the deadline, before any log or lock.
        if (ArmCloseDeadline())
            close_deadline::MarkCommitted();
        // The bounded close drains and stops after this returns; the completion source, guest admission
        // and the presentation stream stay open until the guests have stopped.
        gpu::LogExitSnapshotOnce(guestVideo.get());
        nativePresentation->Event("close_accept");
        return true;
    }
    if (nativePresentation)
    {
        gpu::LogExitSnapshotOnce(guestVideo.get());
        closeNativeCompletion();
        const auto decision = nativeClose.Request();
        if (decision == gpu::NativeAppClose::Decision::Accept)
        {
            // The SDK terminates the title after this returns; stop vblank first.
            stopGuestVideoProducers();
            nativePresentation->Event("close_accept");
            return true;
        }
        nativePresentation->Event("close_veto");
        if (decision == gpu::NativeAppClose::Decision::Veto)
            return false;
        nativeClosing            = true;
        const auto alive         = gameplayUiAlive;
        const auto dispatchMutex = nativeDispatchMutex;
        auto*      context       = &app_context();
        nativeDrain              = nativePresentation->Close([this, alive, context, dispatchMutex](bool drained)
                                                             {
                                                    std::lock_guard lock(*dispatchMutex);
                                                    if (!alive->load())
                                                        return;
                                                    context->CallInUIThreadDeferred([this, alive, drained]
                                                                                    {
                                                                                        if (!alive->load())
                                                                                            return;
                                                                                        nativeClose.Complete([this]
                                                                                                             {
                                                                                                                 releaseOptionsPage();
                                                                                                                 ShutdownOverlays();
                                                                                                                 nativePresentation->Event("overlays_shutdown");
                                                                                                             });
                                                                                        if (!drained)
                                                                                            REXLOG_ERROR("Native shutdown deadline expired or drain failed; owners retained");
                                                                                        if (OnWindowCloseRequested())
                                                                                            window()->RequestClose();
                                                                                    });
                                                             });
        return false;
    }
#endif
    rerevved::xenos_frames::Finalize();
    rerevved::display_aspect::Shutdown();
    gameplayUiAlive->store(false);
    SetGuestFrameStats({});
#if REREVVED_DEVELOPER
    rerevved::gpu::diagnostics::StopRouteTrace();
    rerevved::gpu::diagnostics::StopSceneResourceCapture();
    rerevved::gpu::diagnostics::StopShaderHarvest();
    rerevved::gpu::diagnostics::StopXenosFrameReference();
    rerevved::gpu::diagnostics::StopLabelAdapterCapture();
#endif
    rerevved::StopPresence();
    rerevved::lobby_content_watch::Stop();
    nativeRenderer.Shutdown();
    return true;
}

void App::OnWindowFocusChanged(bool focused)
{
#if defined(_WIN32)
    if (nativePresentation && !nativeClosing)
        nativePresentation->RequestRepaint();
#endif
}

void App::OnWindowPixelSizeChanged(uint32_t pixelWidth, uint32_t pixelHeight)
{
#if defined(_WIN32)
    if (nativePresentation && !nativeClosing)
        nativePresentation->RequestExtent({ pixelWidth, pixelHeight });
#endif
    if (nativeRenderer.Initialized() && pixelWidth != 0 && pixelHeight != 0 &&
        !nativeRenderer.Resize(pixelWidth, pixelHeight))
    {
        REXLOG_ERROR("Native renderer resize failed: {}x{}", pixelWidth, pixelHeight);
        rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error,
                                  "Native D3D12 resize failed. See the log for details.");
        app_context().RequestDeferredQuit();
    }
}

bool App::setupNativePresentation()
{
    std::string error;
#if defined(_WIN32)
    gpu::NativeRendererD3D12::SetDefaultDrawStreamQueueDepth(REXCVAR_GET(native_stream_queue) ? gpu::NativeRendererD3D12::kDrawStreamQueueDepth : 1);
    gpu::NativeRendererD3D12::SetDefaultDirectStream(REXCVAR_GET(native_direct_stream));
    gpu::NativeRendererD3D12::SetDefaultDirectHeldTerminals(REXCVAR_GET(native_direct_held_terminals));
    if (gpu::SelectedNativeExecutor() == gpu::NativeExecutor::Plume)
    {
        gpu::NativePlumeApplyStreamCvars(REXCVAR_GET(native_stream_queue), REXCVAR_GET(native_direct_stream), REXCVAR_GET(native_direct_held_terminals));
        gpu::NativePlumeProducer::SetDefaultRecorderCost(REXCVAR_GET(native_plume_offthread_release), REXCVAR_GET(native_plume_shared_cube_set), REXCVAR_GET(native_plume_validate_memo));
        gpu::NativePlumeProducer::SetDefaultAdmissionOptions(REXCVAR_GET(native_plume_admission_diagnostics), REXCVAR_GET(native_plume_handoff_slot_release));
        gpu::NativePlumeProducer::SetDefaultFramebufferDedupe(REXCVAR_GET(native_plume_framebuffer_dedupe));
        gpu::NativePlumeProducer::SetDefaultViewCache(REXCVAR_GET(native_plume_view_cache));
        const auto precache = PipelinePrecacheOptions();
        gpu::NativePlumeProducer::SetDefaultPipelinePrecache(precache.build, precache.record);
        REXLOG_INFO("{}", gpu::NativePlumeStreamOptionsStatement());
    }
    gpu::NativeRendererD3D12::SetDefaultFrameCommandOwners(REXCVAR_GET(native_frame_command_owners));
    gpu::NativeRenderFrame                   frame;
    std::shared_ptr<gpu::NativeAppEventSink> events;
    const std::filesystem::path              pipelineCacheFile = cache_root().empty() ? std::filesystem::path() : cache_root() / gpu::kVulkanPipelineCacheFileName;
#if REREVVED_DEVELOPER
    const auto cadencePath   = REXCVAR_GET(native_cadence_trace);
    const bool cadenceFailed = !cadencePath.empty() && !gpu::OpenNativeCadenceTrace(cadencePath, error);
    const bool cadenceOpen   = !cadencePath.empty() && !cadenceFailed;
    const auto effectPath    = REXCVAR_GET(native_draw_effect_probe);
    const bool effectFailed  = !cadenceFailed && !effectPath.empty() && !gpu::guest_d3d::OpenDrawEffectProbe(effectPath, error);
    const bool effectOpen    = !cadenceFailed && !effectPath.empty() && !effectFailed;
    const auto tracePath     = REXCVAR_GET(native_present_trace);
    const bool traceFailed   = !cadenceFailed && !effectFailed && !tracePath.empty() && !(events = gpu::OpenNativeAppTraceFile(tracePath, error));
    if (cadenceFailed)
        error += ": " + cadencePath;
    else if (effectFailed)
        error += ": " + effectPath;
    const bool recordersOpen = !cadenceFailed && !effectFailed && !traceFailed;
#else
    const bool recordersOpen = true;
#endif
    if (!recordersOpen)
    {
    }
    else if (runtime())
        error = "Native presentation must start before the Runtime.";
    else if (!nativeFixture)
        nativePresentation = gpu::NativeAppSession::CreateGuest(window()->GetNativeWindowHandle(), events, pipelineCacheFile, error);
    else if (gpu::LoadPresentationFixture(REXCVAR_GET(native_present_fixture), frame, error))
        nativePresentation = gpu::NativeAppSession::Create(window()->GetNativeWindowHandle(), std::move(frame), events, pipelineCacheFile, error);
    if (nativePresentation)
    {
        nativePresentation->Event("detached", 0, 1);
        nativePresentation->SetOverlayMailbox(nativeOverlays);
        if (nativeFixture)
            window()->SetTitle("ReRevved - Native fixture");
        const auto alive         = gameplayUiAlive;
        const auto dispatchMutex = nativeDispatchMutex;
        const auto frameRate     = nativeFrameRate;
        auto*      context       = &app_context();
        // The SDK counter reads presenter refreshes, which native mode never produces.
        SetGuestFrameStats([frameRate]
                           {
                               return frameRate->Snapshot(rex::ui::FrameRateMeter::Clock::now());
                           });
        nativePresentation->Start([this, alive, context, dispatchMutex, frameRate, log = nativeLog](gpu::PresentResult result)
                                  {
                                      if (gpu::ShowsNewFrame(result))
                                          frameRate->Record(rex::ui::FrameRateMeter::Clock::now());
                                      if (log)
                                          log->Present(result);
                                      std::lock_guard lock(*dispatchMutex);
                                      if (!alive->load())
                                          return;
                                      context->CallInUIThreadDeferred([this, alive, result]
                                                                      {
                                                                          if (alive->load())
                                                                              nativePresentationTick(result);
                                                                      });
                                  });
        return true;
    }
#if REREVVED_DEVELOPER
    if (cadenceOpen)
    {
        std::string closeError;
        gpu::CloseNativeCadenceTrace(closeError);
    }
    if (effectOpen)
    {
        std::string closeError;
        gpu::guest_d3d::CloseDrawEffectProbe(closeError);
    }
#endif
#else
    error = "Native presentation currently requires Windows D3D12.";
#endif
    const std::string failure = std::string(nativeFixture ? "Native fixture startup failed: " : "Native presentation startup failed: ") + error;
    REXLOG_ERROR("{}", failure);
    if (!NativeScriptActive())
        rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, failure);
    // Returning false ends the process: the deadline starts after the dialog is dismissed.
    close_deadline::Arm();
    return false;
}

bool App::startGuestVideoServices()
{
    using rex::X_STATUS;
    if (!createNativeFrames())
    {
        close_deadline::Arm();
        return false;
    }
    guestVideo = std::make_shared<gpu::GuestVideoServices>();
#if defined(_WIN32)
    if (nativePresentation)
        nativePresentation->SetCompletionNotify(guestVideo->CompletionWakeHook());
#endif
    gpu::GuestVideoServices::Options options;
    const auto                       alive         = gameplayUiAlive;
    const auto                       dispatchMutex = nativeDispatchMutex;
    auto*                            context       = &app_context();
    options.drawMode                               = NativeDrawModeFromFlags();
    options.draws                                  = nativeFrames.get();
    options.reservedDrawSlot                       = REXCVAR_GET(native_ledger_draw_slot);
    options.ledgerBeginContention                  = REXCVAR_GET(native_ledger_begin_contention);
    options.ledgerPumpIdleSkip                     = REXCVAR_GET(native_ledger_pump_idle_skip);
#if defined(_WIN32)
    if (nativeCompletion && options.drawMode == gpu::guest_d3d::NativeDrawMode::Census)
        options.pollDrawFailure = [source = nativeCompletion, reported = std::make_shared<bool>(false)]() -> std::optional<gpu::GuestVideoServices::DrawFailure>
        {
            source->Completed();
            source->ObserveCompletedOutputs();
            if (auto skipped = source->TakeSkippedFailure())
                return gpu::GuestVideoServices::DrawFailure{ std::move(*skipped), false };
            auto failure = source->Failure();
            if (!failure || std::exchange(*reported, true))
                return std::nullopt;
            return gpu::GuestVideoServices::DrawFailure{ std::move(*failure), true };
        };
    else if (nativeCompletion)
        options.pollDrawFailure = [source = nativeCompletion]() -> std::optional<gpu::GuestVideoServices::DrawFailure>
        {
            source->Completed();
            source->ObserveCompletedOutputs();
            if (auto failure = source->Failure())
                return gpu::GuestVideoServices::DrawFailure{ std::move(*failure), true };
            return std::nullopt;
        };
#endif
    options.assembleSwap = [this](const rex::system::DetachedVideoSwap& swap)
    {
        return assembleNativeSwap(swap);
    };
    options.reportDebt = [this, alive, context, dispatchMutex](const gpu::CompletionDebt& debt)
    {
        std::lock_guard lock(*dispatchMutex);
        if (!alive->load())
            return;
        context->CallInUIThreadDeferred([this, alive, debt]
                                        {
                                            if (!alive->load())
                                                return;
#if defined(_WIN32)
                                            if (nativePresentation)
                                                nativePresentation->Event("completion_debt", debt.swapCount, debt.writePointer);
#endif
                                            if (!nativeCompletionFailed)
                                                window()->SetTitle(std::string(kNativeGuestTitle) + kCompletionDebtTitleSuffix +
                                                                   (debt.ledger.unowned.empty() ? debt.ledger.oldestRecord : debt.ledger.unowned));
                                        });
    };
    options.reportFailure = [this, alive, context, dispatchMutex](const gpu::completion::LedgerFailure& failure)
    {
        std::lock_guard lock(*dispatchMutex);
        if (!alive->load())
            return;
        context->CallInUIThreadDeferred([this, alive, failure]
                                        {
                                            if (!alive->load())
                                                return;
                                            nativeCompletionFailed = true;
#if defined(_WIN32)
                                            if (nativePresentation)
                                                nativePresentation->Event("completion_failed", static_cast<std::uint64_t>(failure.kind), failure.address);
#endif
                                            window()->SetTitle(std::string(kNativeGuestTitle) + kCompletionFailureTitleSuffix + failure.detail);
                                        });
    };
    rex::X_STATUS status = guestVideo->Start(*runtime(), std::move(options));
    bool          freed  = true;
    if (XSUCCEEDED(status) && !installNativeDraws())
    {
        status = X_STATUS_UNSUCCESSFUL;
        freed  = guestVideo->Shutdown();
    }
    if (XSUCCEEDED(status))
    {
        status = runtime()->SetDetachedVideoDelegate(guestVideo);
        if (XFAILED(status))
        {
            closeNativeCompletion();
            const bool stopped = guestVideo->StopProducers(gpu::kVblankJoinTimeout);
            freed              = removeNativeDraws() && stopped;
            guestVideo->Shutdown();
        }
    }
    if (XFAILED(status))
    {
        REXLOG_ERROR("Native guest video services failed to start: {:08X}", status);
        guestVideo.reset();
        closeNativeCompletion();
        releaseNativeFrames(freed);
        close_deadline::Arm();
        return false;
    }
#if defined(_WIN32)
    if (nativePresentation)
        nativePresentation->Event("guest_video_started");
#endif
    return true;
}

#if REREVVED_DEVELOPER
struct App::NativeFrameTiming
{
    struct Totals
    {
        gpu::NativeDrawReplayTimingStats                      timing{};
        gpu::NativeDrawReplayCacheStats                       cache{};
        std::pair<std::uint64_t, std::uint64_t>               encodes{}, graphPeeks{};
        std::uint64_t                                         graphPeekRecording = 0;
        gpu::guest_d3d::NativeResolveGraphStats               graph{};
        std::uint64_t                                         reads = 0, readNanoseconds = 0, builds = 0, buildNanoseconds = 0;
        gpu::guest_d3d::NativeFrameAssembler::ReadMirrorStats mirror{};
    };

    std::atomic<std::uint64_t> reads{ 0 }, readNanoseconds{ 0 }, builds{ 0 }, buildNanoseconds{ 0 };

    struct BuildCell
    {
        std::atomic<std::uint64_t> count{ 0 }, nanoseconds{ 0 };
    };

    std::array<std::array<BuildCell, gpu::guest_d3d::kNativeDrawHookCount>, gpu::guest_d3d::kDrawProfileClassCount> buildCells;

    std::string TakeBuildFields()
    {
        std::string perClass, cells;
        for (std::size_t cls = 0; cls < buildCells.size(); ++cls)
        {
            std::uint64_t count = 0, nanoseconds = 0;
            for (std::size_t hook = 0; hook < buildCells[cls].size(); ++hook)
            {
                // Count is taken before time, the reverse of the writer. A build caught between its adds shows its
                // time a window early, and time taken with a zero count is dropped.
                const auto cellCount = buildCells[cls][hook].count.exchange(0, std::memory_order_acquire);
                const auto cellNs    = buildCells[cls][hook].nanoseconds.exchange(0, std::memory_order_relaxed);
                if (!cellCount)
                    continue;
                count += cellCount;
                nanoseconds += cellNs;
                cells += fmt::format(" draw_build_{0}_{1}={2} draw_build_{0}_{1}_ms={3:.1f}", gpu::guest_d3d::kDrawProfileClassNames[cls], gpu::guest_d3d::NativeDrawHookName(static_cast<gpu::guest_d3d::NativeDrawHook>(hook)), cellCount, double(cellNs) / 1e6);
            }
            if (count)
                perClass += fmt::format(" draw_build_{0}={1} draw_build_{0}_ms={2:.1f}", gpu::guest_d3d::kDrawProfileClassNames[cls], count, double(nanoseconds) / 1e6);
        }
        return perClass + cells;
    }

    std::mutex                            mutex;
    std::chrono::steady_clock::time_point windowStart{}, lastSwap{};
    std::chrono::steady_clock::duration   assembly{}, longestSwap{};
    std::vector<gpu::ThreadCpuSample>     threadCpu;
#if defined(_WIN32)
    std::unique_ptr<gpu::ThreadPcSampler> pcSampler;
#endif
    std::uint64_t                             swaps = 0;
    gpu::guest_d3d::GuestApiCounts            apiCalls{};
    gpu::guest_d3d::NativeDrawCensus          drawCensus{};
    Totals                                    totals;
    gpu::guest_d3d::LeaderFastCounters        leaderFast{};
    gpu::guest_d3d::SceneParticlePlanCounters particlePlan{};
    std::unique_ptr<gpu::SwapRecorder>        swapRecorder;
    gpu::SwapCounters                         swapReading{};
    std::uint64_t                             swapMirrorNsTaken = 0, swapMirrorBytesTaken = 0, swapFenceUsTaken = 0;
    bool                                      sampleMarks = false;
    gpu::LongSwapList                         longSwaps;
    gpu::LongSwapList                         longSwapsBefore;
    gpu::guest_d3d::SceneDrawMemoCounters     memoSightings{};

    struct ReadSite
    {
        std::atomic<std::uint64_t> reads{ 0 }, nanoseconds{ 0 }, lockNanoseconds{ 0 }, viewNanoseconds{ 0 }, bytes{ 0 }, images{ 0 }, flushes{ 0 }, surfaces{ 0 };
        std::atomic<bool>          logged{ false };
    };

    static constexpr std::size_t                                                              kOutsideBuild = gpu::guest_d3d::kGuestReadSiteCount;
    std::array<ReadSite, gpu::guest_d3d::kGuestReadSiteCount + 1>                             readSites;
    std::mutex                                                                                versionsMutex;
    std::unordered_map<const void*, std::weak_ptr<const gpu::NativeDrawReplayTextureVersion>> versions;
    std::array<std::atomic<std::uint64_t>, 3>                                                 freshVersions{}, freshBytes{};
#if defined(_WIN32)
    std::weak_ptr<gpu::NativeAppSession>      producer;
    std::weak_ptr<gpu::D3D12CompletionSource> completion;
#endif
};
#endif

bool App::createNativeFrames()
{
    namespace guest = gpu::guest_d3d;
    guest::SetLeanHooks(REXCVAR_GET(native_lean_hooks));
    guest::SetOwnedStateCompare(REXCVAR_GET(native_owned_state_compare), &guest::ReadOwnedShadowRanges);
    if (REXCVAR_GET(native_owned_state_compare) && !guest::kHookLeafSetters)
        REXLOG_WARN("native_owned_state_compare: the render state and declaration setters are unhooked in this build, so their words report as mismatches");
#if REREVVED_DEVELOPER
    if (REXCVAR_GET(native_frame_timing))
    {
        nativeFrameTiming = std::make_shared<NativeFrameTiming>();
#if defined(_WIN32)
        if (!REXCVAR_GET(native_swap_pc_samples).empty())
            nativeFrameTiming->pcSampler = std::make_unique<gpu::ThreadPcSampler>();
        nativeFrameTiming->sampleMarks = REXCVAR_GET(main_thread_pc_samples_timeline) && !REXCVAR_GET(main_thread_pc_samples).empty();
#endif
        if (REXCVAR_GET(native_swap_records))
        {
            nativeFrameTiming->swapRecorder = std::make_unique<gpu::SwapRecorder>(std::uint64_t(REXCVAR_GET(native_long_swap_ms)) * 1'000'000);
            swapRecordsOn                   = true;
        }
        guest::EnableGuestApiCensus(true);
        guest::EnableNativeDrawCensus(true);
        guest::SetLeaderBuildProfile(true);
    }
#endif
    guest::NativeFrameAssemblerConfig config;
    config.readTarget = [](std::uint32_t address, std::uint32_t& word)
    {
        const auto held   = guest::GuestReadSnapshotScope::View(address, 4);
        const auto viewed = held ? held : guest::ViewPinnedDeviceMemory(address, 4);
        const auto bytes  = viewed ? *viewed : gpu::guest_d3d::ViewGuestMemory(address, 4, false);
        if (bytes.size() != 4)
            return false;
        word = (std::uint32_t(bytes[0]) << 24) | (std::uint32_t(bytes[1]) << 16) | (std::uint32_t(bytes[2]) << 8) | bytes[3];
        return true;
    };
    const auto viewTarget = [](std::uint32_t address, std::uint32_t size) -> std::span<const std::uint8_t>
    {
        try
        {
            if (const auto held = guest::GuestReadSnapshotScope::View(address, size))
                return *held;
            if (const auto pinned = guest::ViewPinnedDeviceMemory(address, size))
                return *pinned;
            return gpu::guest_d3d::ViewGuestMemory(address, size, false);
        }
        catch (const std::exception&)
        {
            return {};
        }
    };
    config.viewTarget             = viewTarget;
    config.viewTargetDirect       = viewTarget;
    guest::ReadMemory shaderReads = gpu::guest_d3d::ReadGuestMemory;
    auto              shaderCache = std::make_shared<guest::GuestShaderReadCache>();
    shaderReads.shaderCache       = shaderCache;
    shaderReads.view              = [](std::uint64_t address, std::uint64_t size, bool physical)
    {
        if (!physical)
            if (const auto pinned = guest::ViewPinnedDeviceMemory(address, size))
                return *pinned;
        return gpu::guest_d3d::ViewGuestMemory(address, size, physical);
    };
    if (REXCVAR_GET(native_draw_sequencer))
        shaderReads = guest::SnapshotReads(std::move(shaderReads));
    config.readShaders = [shaderReads = std::move(shaderReads)](const guest::NativeDrawSubmission& submission, guest::NativeDrawShaderWords& words, std::string& error)
    {
        return guest::ReadNativeDrawShaderWords(submission, shaderReads, words, error);
    };
#if REREVVED_DEVELOPER
    if (guest::VsCodeWatchRequested())
    {
        // The watch runs on a guest thread at draw entry; pages can become inaccessible after the access query.
        guest::InstallVsCodeWatch([](std::uint64_t address, std::uint64_t size, bool physical)
                                  {
                                      const auto                view = gpu::guest_d3d::ViewGuestMemory(address, size, physical);
                                      std::vector<std::uint8_t> bytes(view.size());
                                      if (!guest::CopyGuestGuarded(bytes.data(), view.data(), bytes.size()))
                                          throw std::runtime_error("vs_watch_memory_unreadable");
                                      return guest::GuestBytes(std::move(bytes));
                                  });
    }
#endif
    config.mode                     = NativeDrawModeFromFlags();
    config.resolveGraph             = REXCVAR_GET(native_resolve_graph);
    config.eagerGraphSegments       = config.resolveGraph && REXCVAR_GET(native_eager_graph_segments);
    config.eagerFlushThread         = config.eagerGraphSegments;
    config.reserveSurfaceBinding    = config.eagerFlushThread && REXCVAR_GET(native_reserve_surface_binding);
    config.reserveAssembledSurfaces = config.reserveSurfaceBinding && REXCVAR_GET(native_resolve_reserve_assembled);
    config.splitHits                = NativeDrawSplitWorker();
    config.hitDirectAdmit           = REXCVAR_GET(native_hit_direct_admit);
    config.hitDirectAdmitVerify     = static_cast<std::uint32_t>(std::max(0, REXCVAR_GET(native_hit_direct_admit_verify)));
    config.drainHelp                = REXCVAR_GET(native_draw_drain_help);
    config.prepareWorker            = REXCVAR_GET(native_draw_prepare_worker);
    config.prepareAudit             = static_cast<std::uint32_t>(std::max(0, REXCVAR_GET(native_draw_prepare_audit)));
    config.uiFastAdmission          = REXCVAR_GET(native_draw_ui_fast_admission);
    config.adoptGammaWithoutWork    = gpu::guest_d3d::GammaApplyRequested();
    if (REXCVAR_GET(native_surface_registry))
    {
        config.surfaces = std::make_shared<guest::ResolveSurfaceRegistry>();
        if (REXCVAR_GET(native_draw_sequencer) || NativeDrawSplitWorker())
            config.surfaces->SetBarrier([]
                                        {
                                            guest::DrainNativeDraws(guest::NativeDrawDrainSite::Other);
                                        });
        guest::PublishResolveSurfaces(config.surfaces);
    }
#if REREVVED_DEVELOPER
    config.timing = nativeFrameTiming != nullptr;
#endif
    config.mirroredReadMinBytes = std::size_t(REXCVAR_GET(native_read_mirror_min_kib)) << 10;
    gpu::SetNativeTextureFastUntile(REXCVAR_GET(native_texture_fast_untile), static_cast<std::uint32_t>(std::max(0, REXCVAR_GET(native_texture_fast_untile_verify))));
    const auto refuse = [](const std::string& failure)
    {
        REXLOG_ERROR("{}", failure);
        rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, failure);
        return false;
    };
    auto frames = std::make_shared<std::atomic<guest::NativeFrameAssembler*>>(nullptr);
#if REREVVED_DEVELOPER
    const auto readBytes = [frames, timing = nativeFrameTiming, surfaces = config.surfaces](std::uint64_t address, std::uint64_t size, bool physical)
    {
        auto* assembler = frames->load(std::memory_order_acquire);
        if (!assembler || !physical || address > UINT32_MAX || size > UINT32_MAX)
            return guest::GuestBytes(gpu::guest_d3d::ReadGuestMemory(address, size, physical));
        guest::GuestBytes                              bytes;
        std::string                                    failure;
        guest::NativeFrameAssembler::ReadResolvedTrace trace;
        std::uint64_t                                  viewed = 0;
        const struct Timed
        {
            NativeFrameTiming*                                    timing;
            const guest::ResolveSurfaceRegistry*                  surfaces;
            std::uint64_t                                         address, size;
            const guest::NativeFrameAssembler::ReadResolvedTrace& trace;
            const std::uint64_t&                                  viewed;
            std::chrono::steady_clock::time_point                 started;
            ~Timed()
            {
                if (!timing)
                    return;
                const auto elapsed = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
                timing->reads.fetch_add(1, std::memory_order_relaxed);
                timing->readNanoseconds.fetch_add(elapsed, std::memory_order_relaxed);
                auto&      build   = CurrentNativeBuildReads();
                const auto site    = guest::CurrentGuestReadSite();
                const bool outside = !build.building && site == guest::GuestReadSite::Other;
                auto&      counted = timing->readSites[outside ? NativeFrameTiming::kOutsideBuild : std::size_t(site)];
                const auto entry   = surfaces ? surfaces->Overlapping(address, address + size) : std::nullopt;
                const bool range   = trace.overlapped || entry;
                const bool texture = site == guest::GuestReadSite::Texture || site == guest::GuestReadSite::MirrorTexture;
                counted.reads.fetch_add(1, std::memory_order_relaxed);
                counted.nanoseconds.fetch_add(elapsed, std::memory_order_relaxed);
                counted.lockNanoseconds.fetch_add(trace.lockNanoseconds, std::memory_order_relaxed);
                counted.viewNanoseconds.fetch_add(viewed, std::memory_order_relaxed);
                counted.bytes.fetch_add(size, std::memory_order_relaxed);
                counted.images.fetch_add(trace.overlapped, std::memory_order_relaxed);
                counted.flushes.fetch_add(trace.flushed, std::memory_order_relaxed);
                counted.surfaces.fetch_add(entry.has_value(), std::memory_order_relaxed);
                build.textureRead    = build.textureRead || texture;
                build.textureResolve = build.textureResolve || (texture && range);
                if (range && !counted.logged.exchange(true, std::memory_order_relaxed))
                    try
                    {
                        const auto found = entry.value_or(std::array<std::uint64_t, 3>{});
                        REXLOG_INFO("Native frame reads: first resolve-range read site={} range={:08X}+{:X} caller={:08X} building={} image_mark={} image={:08X}-{:08X} flushed={} surface_mark={} surface={:08X}-{:08X}",
                                    outside ? "outside" : guest::kGuestReadSiteNames[std::size_t(site)],
                                    address,
                                    size,
                                    build.caller,
                                    build.building,
                                    trace.mark,
                                    trace.begin,
                                    trace.end,
                                    trace.flushed,
                                    found[0],
                                    found[1],
                                    found[2]);
                    }
                    catch (...)
                    {
                    }
            }
        } timed{ timing.get(), timing ? surfaces.get() : nullptr, address, size, trace, viewed, timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{} };
        if (!assembler->ReadResolved(static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(size), [&]
                                     {
                                         if (!timing)
                                             return gpu::guest_d3d::ViewGuestMemory(address, size, physical);
                                         const auto viewing = std::chrono::steady_clock::now();
                                         const auto view    = gpu::guest_d3d::ViewGuestMemory(address, size, physical);
                                         viewed += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - viewing).count());
                                         return view;
                                     },
                                     bytes,
                                     failure,
                                     timing ? &trace : nullptr))
        {
            if (!assembler->Stopped())
                REXLOG_ERROR("Native draws: resolved read at {:08X}+{:X}: {}", address, size, failure);
            return guest::GuestBytes{};
        }
        return bytes;
    };
#else
    const auto readBytes = [frames](std::uint64_t address, std::uint64_t size, bool physical)
    {
        auto* assembler = frames->load(std::memory_order_acquire);
        if (!assembler || !physical || address > UINT32_MAX || size > UINT32_MAX)
            return guest::GuestBytes(gpu::guest_d3d::ReadGuestMemory(address, size, physical));
        guest::GuestBytes bytes;
        std::string       failure;
        if (!assembler->ReadResolved(static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(size), [&]
                                     {
                                         return gpu::guest_d3d::ViewGuestMemory(address, size, physical);
                                     },
                                     bytes,
                                     failure))
        {
            if (!assembler->Stopped())
                REXLOG_ERROR("Native draws: resolved read at {:08X}+{:X}: {}", address, size, failure);
            return guest::GuestBytes{};
        }
        return bytes;
    };
#endif
    guest::ReadMemory read = readBytes;
    // Cached shader objects stay while guest memory holds their bytes. A range under an unwritten
    // resolve image reads differently, so it has no view.
    read.view            = guest::MakeResolvedGuestView([frames]() -> const guest::NativeFrameAssembler*
                                                        {
                                                 return frames->load(std::memory_order_acquire);
                                                        },
                                                        [](std::uint64_t address, std::uint64_t size, bool physical)
                                                        {
                                                 return gpu::guest_d3d::ViewGuestMemory(address, size, physical);
                                                        });
    read.shaderCache     = std::move(shaderCache);
    const auto askFrames = [](const void* context, const std::array<std::uint32_t, 6>& fetch, std::uint64_t opMark, guest::NativeResolvedTextureMiss& miss) -> std::optional<guest::NativeResolvedTexture>
    {
        if (auto* assembler = static_cast<const std::atomic<guest::NativeFrameAssembler*>*>(context)->load(std::memory_order_acquire))
            return assembler->ResolvedTexture(fetch, opMark, miss);
        miss = guest::NativeResolvedTextureMiss::Unmodeled;
        return std::nullopt;
    };
    read.resolvedTexture = [frames, askFrames](const std::array<std::uint32_t, 6>& fetch, std::uint64_t opMark, guest::NativeResolvedTextureMiss& miss) -> std::optional<guest::NativeResolvedTexture>
    {
        return askFrames(frames.get(), fetch, opMark, miss);
    };
    read.resolvedTexture.SetDirect(askFrames, frames.get());
    if (REXCVAR_GET(native_resource_mirrors))
    {
        auto*                               mirrorMemory = runtime() ? runtime()->memory() : nullptr;
        guest::GuestResourceMirrors::Config mirrorConfig;
        mirrorConfig.shareRead       = REXCVAR_GET(native_resource_mirror_share_read);
        mirrorConfig.shareReadVerify = static_cast<std::uint32_t>(std::max(0, REXCVAR_GET(native_resource_mirror_share_read_verify)));
        if (mirrorMemory)
            mirrorConfig.watch = [mirrorMemory](std::uint32_t physical, std::uint32_t length)
            {
                return gpu::WatchGuestPhysicalWrites(*mirrorMemory, physical, length);
            };
        const auto mirrors = std::make_shared<guest::GuestResourceMirrors>(std::move(mirrorConfig));
        if (mirrorMemory)
            mirrors->Hold(std::shared_ptr<void>(mirrorMemory->RegisterPhysicalMemoryInvalidationCallback(&guest::GuestResourceMirrors::WriteNotice, mirrors.get()),
                                                [mirrorMemory](void* handle)
                                                {
                                                    mirrorMemory->UnregisterPhysicalMemoryInvalidationCallback(handle);
                                                }));
        read.mirroredResource = [mirrors, readBytes](const guest::GuestResourceRead& request)
        {
            return mirrors->Bind(request, [&](std::uint32_t address, std::uint32_t size)
                                 {
                                     return readBytes(address, size, true);
                                 });
        };
        config.resourceWritten = [mirrors](std::uint64_t begin, std::uint64_t end, bool resolve)
        {
            mirrors->Written(begin, end, resolve);
        };
        guest::PublishGuestResourceMirrors(mirrors);
        shareVerifyCounters = mirrors->ShareVerifyCounters();
    }
    if (REXCVAR_GET(native_draw_sequencer))
        read = guest::SnapshotReads(std::move(read));
    const gpu::NativePackPin pin{ guest::kPublishedShaderPackCorpusDigest, guest::kPublishedShaderPackAdapterDigest, guest::kPublishedShaderPackCompiler, guest::kPublishedShaderPackDigest };
#if REREVVED_DEVELOPER
    std::shared_ptr<guest::FrameCapture> frameCapture;
    if (const std::string captureOutput = REXCVAR_GET(native_frame_capture); !captureOutput.empty())
    {
        std::filesystem::path      captureDirectory;
        guest::FrameCaptureOptions captureOptions;
        std::string                captureError;
        const auto                 diagnostics = std::filesystem::absolute("out/diagnostics").lexically_normal();
        if (!resolveShadowDirectory(captureOutput, true, captureDirectory) || !isContainedPath(diagnostics, captureDirectory))
            return refuse("native_frame_capture requires a fresh directory under out/diagnostics");
        captureOptions.directory = captureDirectory;
        captureOptions.frames    = std::clamp<std::uint32_t>(REXCVAR_GET(native_frame_capture_frames), 1, 16);
        captureOptions.sets      = std::clamp<std::uint32_t>(REXCVAR_GET(native_frame_capture_sets), 1, 16);
        captureOptions.minDraws  = std::clamp<std::uint32_t>(REXCVAR_GET(native_frame_capture_min_draws), 1, 100000);
        captureOptions.bypass    = [](bool bypass)
        {
            ApplySceneDrawMemoFlags(bypass);
        };
        captureOptions.notes = { { "shader_pack_digest", std::string(pin.pack) }, { "build", REREVVED_GIT_COMMIT " " REREVVED_GIT_DIRTY } };
        frameCapture         = guest::FrameCapture::Open(captureOptions, captureError);
        if (!frameCapture)
            return refuse("native_frame_capture failed: " + captureError);
        REXLOG_INFO("Frame capture: {} frames per set, {} sets, into {}; the draw memo and fast table are off while a set records", captureOptions.frames, captureOptions.sets, captureDirectory.string());
        read = frameCapture->WrapReads(std::move(read));
    }
#endif
    std::vector<guest::NativeDrawFamily>         families;
    std::string                                  error;
    const auto                                   packRoot = rex::filesystem::GetExecutableFolder() / "native-shaders";
    const gpu::NativeCorpusPackIdentity          trusted{ std::string(pin.corpus), std::string(pin.adapter), std::string(pin.compiler), std::string(pin.pack) };
    std::vector<std::string>                     summaries;
    std::shared_ptr<const gpu::NativeCorpusPack> loadedPack;
    if (!guest::AdmitNativeDrawFamiliesFromPack(packRoot, read, gpu::SelectedNativeShaderFormat(), trusted, families, summaries, error, guest::NativeDrawFamilyRegistry(), &loadedPack, gpu::NativeShaderSource::Guest))
        return refuse(fmt::format("{} is not a usable native shader pack: {}", packRoot.string(), error));
    guest::PublishGuestShaderPack(loadedPack);
#if defined(_WIN32)
    auto precacheOptions = PipelinePrecacheOptions();
    if (nativePresentation && gpu::SelectedNativeExecutor() == gpu::NativeExecutor::Plume && (precacheOptions.build || precacheOptions.record))
    {
        gpu::NativePipelineKeyFileIdentity keyIdentity;
        gpu::NativePipelineKeyFileIdentityOf(loadedPack->identity().packDigest, keyIdentity);
        precacheOptions.shaderFormat = gpu::NativePlumeShaderFormatFor(gpu::SelectedNativeApi());
        // An unset cache root records nothing rather than writing to the working directory.
        const std::filesystem::path recordedFile = cache_root().empty() ? std::filesystem::path() : cache_root() / gpu::kNativePipelineKeyFileName;
        const auto                  report       = [](const std::filesystem::path& file, const gpu::NativePipelineKeyFileLoadResult& loaded, std::size_t rejectedEntries, std::size_t overCapEntries)
        {
            if (loaded.status == gpu::NativePipelineKeyFileLoad::Rejected || loaded.status == gpu::NativePipelineKeyFileLoad::Unreadable)
                REXLOG_WARN("Native pipeline precache: {} is ignored: {}", file.string(), loaded.detail);
            if (rejectedEntries)
                REXLOG_WARN("Native pipeline precache: {} entries of {} are out of range and dropped", rejectedEntries, file.string());
            if (overCapEntries)
                REXLOG_WARN("Native pipeline precache: {} entries of {} are past the {}-entry cap and dropped", overCapEntries, file.string(), gpu::kMaxNativePipelineKeyEntries);
        };
        std::vector<gpu::NativePipelineKeyEntry> shipped, recorded;
        if (precacheOptions.build)
        {
            const auto file   = packRoot / gpu::kNativeShippedPipelineKeyFileName;
            auto       loaded = gpu::LoadNativePipelineKeyFile(file, keyIdentity);
            report(file, loaded, loaded.rejectedEntries, loaded.overCapEntries);
            shipped = std::move(loaded.entries);
        }
        if (!recordedFile.empty())
        {
            auto loaded = gpu::LoadNativePipelineKeyFile(recordedFile, keyIdentity);
            report(recordedFile, loaded, loaded.rejectedEntries, loaded.overCapEntries);
            recorded = std::move(loaded.entries);
        }
        const auto shippedCount  = shipped.size();
        const auto recordedCount = recorded.size();
        auto       precache      = std::make_shared<gpu::NativePipelinePrecache>(precacheOptions, gpu::NativePipelineShaderIndex(*loadedPack), keyIdentity, std::move(shipped), std::move(recorded));
        const auto planned       = precache->Stats();
        if (std::string precacheError; !nativePresentation->StartPipelinePrecache(precache, recordedFile, precacheError))
            REXLOG_WARN("Native pipeline precache not started: {}", precacheError);
        else
            REXLOG_INFO("Native pipeline precache: {} shipped and {} recorded key(s), {} to build, {} unresolved, worker limit {}, recording {}", shippedCount, recordedCount, planned.entries - planned.unresolved, planned.unresolved, gpu::NativePipelinePrecacheThreads(precacheOptions.threads, std::max(1U, std::thread::hardware_concurrency())), precacheOptions.record ? "on" : "off");
    }
#endif
    for (std::size_t index = 0; index < families.size(); ++index)
    {
        const auto& summary = summaries[index];
        REXLOG_INFO("Native draws: {} family admitted from {}{}{}", guest::NativeDrawFamilyRegistry()[index].name, packRoot.string(), summary.empty() ? "" : " ", summary);
    }
    nativeSceneLane.reset();
    for (std::size_t index = 0; REXCVAR_GET(native_scene_lane) && index < families.size(); ++index)
        if (const auto* const scene = families[index].target<guest::SceneCorpusFamily>(); scene && scene->Vouched() == index)
        {
            nativeSceneLane = std::make_unique<guest::SceneLaneParts>(guest::SceneLaneParts{ nullptr, nullptr, *scene, index, REXCVAR_GET(native_scene_lane_epoch), REXCVAR_GET(native_scene_lane_renew) });
            break;
        }
    if (!families.empty())
    {
        config.build = guest::ComposeNativeDrawFamilies(std::move(families));
#if REREVVED_DEVELOPER
        if (nativeFrameTiming)
            config.build = [build = std::move(config.build), timing = nativeFrameTiming](const guest::NativeDrawSubmission& submission, gpu::NativeDrawReplayRecipe& draw, std::string& detail)
            {
                const auto started = std::chrono::steady_clock::now();
#if defined(_WIN32)
                const gpu::ThreadPcSampler::BuildScope sampled(timing->pcSampler.get());
#endif
                struct Scope
                {
                    NativeBuildReads& reads;
                    NativeBuildReads  outer;
                    ~Scope()
                    {
                        reads = outer;
                    }
                } scope{ CurrentNativeBuildReads(), std::exchange(CurrentNativeBuildReads(), NativeBuildReads{ true, false, false, submission.caller }) };
                const guest::SampleTagScope sampleTag(guest::kSampleTagDrawBuild);
                const auto                  outerClass = guest::DrawProfileCurrentClass();
                guest::DrawProfileClassify(guest::DrawProfileClass::Other);
                const bool built = build(submission, draw, detail);
                const auto cls   = guest::DrawProfileCurrentClass();
                if (cls == guest::DrawProfileClass::Other)
                    guest::DrawProfileClassify(outerClass);
                const auto own     = scope.reads;
                const auto elapsed = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
                timing->builds.fetch_add(1, std::memory_order_relaxed);
                timing->buildNanoseconds.fetch_add(elapsed, std::memory_order_relaxed);
                auto& cell = timing->buildCells[static_cast<std::size_t>(cls)][static_cast<std::size_t>(submission.hook)];
                cell.nanoseconds.fetch_add(elapsed, std::memory_order_relaxed);
                cell.count.fetch_add(1, std::memory_order_release);
                if (built)
                {
                    const std::size_t source = own.textureResolve ? 0 : own.textureRead ? 1
                                                                                        : 2;
                    std::lock_guard   lock(timing->versionsMutex);
                    for (const auto& texture : draw.textures)
                        if (texture.textureVersion)
                            if (auto& seen = timing->versions[texture.textureVersion.get()]; seen.expired())
                            {
                                seen = texture.textureVersion;
                                timing->freshVersions[source].fetch_add(1, std::memory_order_relaxed);
                                timing->freshBytes[source].fetch_add(texture.textureVersion->Payload()->size(), std::memory_order_relaxed);
                            }
                }
                return built;
            };
        if (frameCapture)
            config.build = frameCapture->WrapBuild(std::move(config.build));
        // The capture observes each build, which a lane hit does not make. Frame timing only leaves a
        // lane root out of its build counts.
        if (frameCapture)
            nativeSceneLane.reset();
#endif
        config.coverage      = guest::MakeSceneDrawCoverage(read);
        config.coverageWords = guest::SceneDrawCoverageWords;
        config.observeDraw   = [](unsigned ordinal, const guest::NativeDrawSubmission& submission, const gpu::NativeDrawReplayRecipe& draw)
        {
            try
            {
                REXLOG_INFO("Native visibility: admitted draw={} {}", ordinal, guest::DescribeNativeDrawVisibility(submission, draw));
            }
            catch (const std::exception& exception)
            {
                REXLOG_INFO("Native visibility: admitted draw={} diagnostic_unavailable={}", ordinal, exception.what());
            }
        };
    }
#if defined(_WIN32)
    if (nativePresentation)
    {
        gpu::D3D12CompletionSourceConfig source;
        source.producer = nativePresentation;
        source.census   = NativeDrawModeFromFlags() == guest::NativeDrawMode::Census;
#if REREVVED_DEVELOPER
        source.timeEncodes = nativeFrameTiming != nullptr;
        nativePresentation->EnableProducerTiming(nativeFrameTiming != nullptr);
#endif
        source.failed = [](const std::string& detail)
        {
            REXLOG_ERROR("Native completion source failed: {}", detail);
        };
        source.observeOutput = [](const gpu::NativeDrawReplayResult& result)
        {
            bool        nonBlack = false, nonTransparent = false;
            const auto& pixels = result.resolvedOutput;
            // The gamma readback is packed little-endian R10G10B10A2.
            for (std::size_t i = 0; i + 3 < pixels.size(); i += 4)
            {
                nonBlack |= pixels[i] || pixels[i + 1] || pixels[i + 2] || (pixels[i + 3] & 0x3F);
                nonTransparent |= (pixels[i + 3] & 0xC0) != 0;
                if (nonBlack && nonTransparent)
                    break;
            }
            REXLOG_INFO("Native visibility: published frame={} gamma_pixels={} non_black={} non_transparent={}",
                        result.presenterToken,
                        pixels.size() / 4,
                        unsigned(nonBlack),
                        unsigned(nonTransparent));
        };
        nativeCompletion          = std::make_shared<gpu::D3D12CompletionSource>(std::move(source));
        config.completion         = nativeCompletion.get();
        config.castableGuestWords = nativePresentation->ProducerCastableGuestWords();
    }
#endif
    // The SDK reports the first frontbuffer write after scanout; before swap it
    // makes form unknown. Callbacks and unregister share the global memory
    // lock, so no callback outlives its handle.
    auto* memory = runtime() ? runtime()->memory() : nullptr;
    if (memory)
    {
        config.watchWrites = [memory](std::uint32_t physical, std::uint32_t length)
        {
            memory->EnablePhysicalMemoryAccessCallbacks(physical, length, true, false);
        };
        config.watchMirror = [memory](std::uint32_t physical, std::uint32_t length)
        {
            return gpu::WatchGuestPhysicalWrites(*memory, physical, length);
        };
    }
    nativeFrames = std::make_shared<guest::NativeFrameAssembler>(std::move(config));
    if (nativeSceneLane)
        nativeSceneLane->assembler = nativeFrames.get();
    frames->store(nativeFrames.get(), std::memory_order_release);
#if REREVVED_DEVELOPER && defined(_WIN32)
    if (nativeFrameTiming)
    {
        nativeFrameTiming->producer   = nativePresentation;
        nativeFrameTiming->completion = nativeCompletion;
    }
#endif
    if (memory)
    {
        nativeWriteWatch = std::shared_ptr<void>(memory->RegisterPhysicalMemoryInvalidationCallback(&guest::NativeFrameAssembler::WriteNotice, nativeFrames.get()),
                                                 [memory](void* handle)
                                                 {
                                                     memory->UnregisterPhysicalMemoryInvalidationCallback(handle);
                                                 });
    }
    gpu::completion::PublishGuestRenderAssembler(nativeFrames);
    return true;
}

std::optional<std::string> App::assembleNativeSwap(const rex::system::DetachedVideoSwap& swap)
{
    static const auto               gamma = identityGammaTable();
    gpu::guest_d3d::NativeFrameSwap frame;
#if REREVVED_DEVELOPER
    // Recorded before the drain, so a swap stalled in it is still an arrival.
    gpu::cadence::SwapArrived();
    std::chrono::steady_clock::time_point swapEntry;
    if (swapRecordsOn)
    {
        swapEntry = std::chrono::steady_clock::now();
        swapsInFlight.fetch_add(1, std::memory_order_relaxed);
    }
#endif
    if (nativeDraws)
        nativeDraws->Drain(gpu::guest_d3d::NativeDrawDrainSite::Swap);
    if (gpu::guest_d3d::DrainCensusOn())
        gpu::guest_d3d::NoteDrainCensusSwap();
    frame.sequence = ++nativeSwapSequence;
#if REREVVED_DEVELOPER
    gpu::guest_d3d::NoteDrawEffectSwap(frame.sequence);
#endif
    frame.numberedThrough     = nativeDraws ? nativeDraws->NumberedThrough() : 0;
    frame.frontbufferVirtual  = swap.frontbuffer_virtual;
    frame.frontbufferPhysical = swap.frontbuffer_physical;
    std::copy(std::begin(swap.fetch), std::end(swap.fetch), frame.fetch.begin());
    frame.textureFormat = swap.texture_format;
    frame.colorSpace    = swap.color_space;
    frame.width         = swap.width;
    frame.height        = swap.height;
    std::optional<gpu::guest_d3d::GammaSwapView> gammaView;
    if (gpu::guest_d3d::GammaObserveRequested())
        gammaView = gpu::guest_d3d::PublishedGammaObserver().BeginSwap(gamma);
    const auto gammaChoice = gpu::guest_d3d::ChooseSwapGamma(gpu::guest_d3d::GammaApplyRequested(), gammaView, gamma);
    frame.gammaTable       = gammaChoice.table;
    frame.gammaAssumed     = gammaChoice.assumed;
    if (nativeDraws)
        nativeDraws->CloseFrame();
    const bool detailed    = REREVVED_DEVELOPER || (nativeLog && nativeLog->performance.Detailed());
    const bool reportDraws = detailed && frame.sequence % 600 == 0;
    if (nativeDraws && reportDraws && (REXCVAR_GET(native_draw_sequencer) || NativeDrawSplitWorker()))
    {
        const auto sequencer = nativeDraws->Sequencer();
        REXLOG_INFO("Native draw sequencer: VdSwap {} deferred={} drains={} drain_ms={:.1f} full_ms={:.1f} late_reads={}{}{}",
                    frame.sequence,
                    sequencer.posted,
                    sequencer.drains,
                    sequencer.drainNanoseconds / 1e6,
                    sequencer.fullNanoseconds / 1e6,
                    nativeFrames->ReadTemplates().LateReads(),
                    NativeDrawSplitWorker() ? gpu::guest_d3d::FormatNativeDrawSplit(sequencer) : std::string(),
                    REXCVAR_GET(native_draw_drain_stats) ? gpu::guest_d3d::FormatNativeDrawDrainStats(gpu::guest_d3d::SnapshotNativeDrawDrainStats()) : std::string());
    }
    if (nativeDraws && reportDraws && REXCVAR_GET(native_dirty_clear_block))
    {
        const auto clears = gpu::guest_d3d::SnapshotNativeDrawDirtyClearCounts();
        REXLOG_INFO("Native dirty clear block: VdSwap {} dirty_clear_blocks={} dirty_clear_words={} dirty_clear_block_mismatch={}", frame.sequence, clears.blocks, clears.words, clears.mismatches);
    }
    gpu::guest_d3d::NoteOwnedPath(gpu::guest_d3d::OwnedPath::Swap);
    if (gpu::guest_d3d::OwnedStateEnabled() && reportDraws)
        REXLOG_INFO("Native owned state: VdSwap {}{}", frame.sequence, gpu::guest_d3d::FormatOwnedState());
    if (nativeDraws && reportDraws && gpu::guest_d3d::SceneLaneEnabled())
        REXLOG_INFO("Native scene lane: VdSwap {}{}", frame.sequence, gpu::guest_d3d::FormatSceneLaneCounts(gpu::guest_d3d::SnapshotSceneLaneCounts()));
    if (nativeDraws && reportDraws)
        logDrawProfile(fmt::format("VdSwap {}", frame.sequence));
    if (nativeDraws && reportDraws && REXCVAR_GET(native_shadow_record))
    {
        try
        {
            REXLOG_INFO("Native shadow record: VdSwap {} {}", frame.sequence, gpu::guest_d3d::FormatShadowRecordCounts(gpu::guest_d3d::SnapshotNativeDrawShadowRecordCounts()));
            if (REXCVAR_GET(native_shadow_worker))
                REXLOG_INFO("Native shadow worker: VdSwap {} {}", frame.sequence, gpu::guest_d3d::FormatShadowWorkerCounts(gpu::guest_d3d::SnapshotNativeDrawShadowWorkerCounts()));
        }
        catch (...)
        {
        }
    }
    bool timeAssembly = nativeLog && nativeLog->performance.Detailed();
#if REREVVED_DEVELOPER
    timeAssembly |= nativeFrameTiming != nullptr;
#endif
    const auto assemblyStart = timeAssembly ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const auto result        = nativeFrames->Swap(frame);
    if (nativeLog)
        nativeLog->Report(&result, timeAssembly ? std::chrono::steady_clock::now() - assemblyStart : std::chrono::steady_clock::duration{});
    if (gammaView && result.status != gpu::guest_d3d::NativeFrameStatus::Failed && result.status != gpu::guest_d3d::NativeFrameStatus::Stopped)
        gpu::guest_d3d::PublishedGammaObserver().EndSwap(*gammaView, result.status == gpu::guest_d3d::NativeFrameStatus::Empty);
#if REREVVED_DEVELOPER
    if (gpu::NativeCadenceEnabled())
        gpu::cadence::RecordSwapAssembled(frame.sequence, gpu::guest_d3d::NativeFrameStatusName(result.status));
    if (nativeFrameTiming)
        reportNativeFrameTiming(std::chrono::steady_clock::now() - assemblyStart, frame.sequence, swapEntry);
#endif
    if (frame.sequence <= kLoggedNativeSwaps)
    {
        const auto&   coverage = result.coverage;
        std::uint64_t skipped = 0, rejected = 0;
        for (std::size_t i = 0; i < coverage.skipped.size(); ++i)
        {
            skipped += coverage.skipped[i];
            rejected += coverage.rejected[i];
        }
        REXLOG_INFO("Native frames: VdSwap {} epoch {} status={} attempted={} admitted={} skipped={} rejected={} host_n={} gamma_assumed={} detail={}",
                    frame.sequence,
                    result.epoch,
                    gpu::guest_d3d::NativeFrameStatusName(result.status),
                    coverage.attempted,
                    coverage.admitted,
                    skipped,
                    rejected,
                    result.hostFence,
                    result.assumptions.gammaAssumed,
                    result.detail.empty() ? std::string("none") : result.detail);
    }
    if (result.status != gpu::guest_d3d::NativeFrameStatus::Failed)
        return std::nullopt;
    return result.detail.empty() ? std::string("frame_failed") : result.detail;
}

#if REREVVED_DEVELOPER
void App::reportNativeFrameTiming(std::chrono::steady_clock::duration assembly, std::uint64_t sequence, std::chrono::steady_clock::time_point entry)
{
    auto&           t = *nativeFrameTiming;
    std::lock_guard lock(t.mutex);
    // Swaps may run on several guest threads, so per-swap state is used under t.mutex; the mark only grows.
    const std::uint64_t swapIndex  = sequence;
    bool                concurrent = false;
    if (t.swapRecorder)
        concurrent = swapsInFlight.fetch_sub(1, std::memory_order_relaxed) > 1;
#if defined(_WIN32)
    // A sample belongs to the swap whose mark it read. The mark moves on just before the timing point
    // that starts the next swap's interval.
    if (t.sampleMarks && swapIndex + 1 > sampleSwapMark.load(std::memory_order_relaxed))
        sampleSwapMark.store(swapIndex + 1, std::memory_order_relaxed);
#endif
    const auto now   = std::chrono::steady_clock::now();
    const bool graph = REXCVAR_GET(native_resolve_graph);
#if defined(_WIN32)
    if (t.pcSampler)
        t.pcSampler->Retarget(GetCurrentThreadId());
#endif
    const auto noteReport = [&]
    {
        t.swapRecorder->NoteReport(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - now).count()));
    };
    const auto steadyNs = [](std::chrono::steady_clock::time_point at)
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(at.time_since_epoch()).count());
    };
    // Running totals for native_swap_records, read at each swap. Nothing here may change state another
    // reader sees, so the producer's statistics are read only by the window.
    const auto swapCounters = [&]
    {
        gpu::SwapCounters counters;
        counters.buildNs     = t.buildNanoseconds.load(std::memory_order_relaxed);
        counters.builds      = t.builds.load(std::memory_order_relaxed);
        counters.mirrorNs    = t.swapMirrorNsTaken;
        counters.mirrorBytes = t.swapMirrorBytesTaken;
        for (const auto site : { gpu::guest_d3d::GuestReadSite::MirrorTexture, gpu::guest_d3d::GuestReadSite::MirrorVertexBuffer, gpu::guest_d3d::GuestReadSite::MirrorIndexBuffer })
        {
            counters.mirrorNs += t.readSites[std::size_t(site)].nanoseconds.load(std::memory_order_relaxed);
            counters.mirrorBytes += t.readSites[std::size_t(site)].bytes.load(std::memory_order_relaxed);
        }
        counters.fenceWaitUs = t.swapFenceUsTaken + gpu::guest_d3d::PeekFenceWaitUs();
#if defined(_WIN32)
        ULONG64 cycles = 0;
        if (QueryThreadCycleTime(GetCurrentThread(), &cycles))
        {
            counters.gameCycles  = cycles;
            counters.cycleThread = GetCurrentThreadId();
            counters.cyclesRead  = true;
        }
#endif
        return counters;
    };
    // Read at the timing point, so work that ends while this report runs charges the next swap.
    if (t.swapRecorder)
        t.swapReading = swapCounters();
    const auto current = [&]
    {
        NativeFrameTiming::Totals totals;
        totals.reads            = t.reads.load(std::memory_order_relaxed);
        totals.readNanoseconds  = t.readNanoseconds.load(std::memory_order_relaxed);
        totals.builds           = t.builds.load(std::memory_order_relaxed);
        totals.buildNanoseconds = t.buildNanoseconds.load(std::memory_order_relaxed);
#if defined(_WIN32)
        if (const auto producer = t.producer.lock())
        {
            totals.timing = producer->ProducerTiming();
            totals.cache  = producer->ProducerCache();
        }
        if (const auto completion = t.completion.lock())
        {
            totals.encodes = completion->GuestImageEncodes();
            if (graph)
            {
                totals.graphPeeks         = completion->GraphPeekWaits();
                totals.graphPeekRecording = completion->GraphPeekRecordingNanoseconds();
            }
        }
#endif
        if (graph && nativeFrames)
            totals.graph = nativeFrames->ResolveGraphStats();
        if (nativeFrames)
            totals.mirror = nativeFrames->ReadMirror();
        return totals;
    };
    const auto apiCalls  = gpu::guest_d3d::TakeGuestApiCounts();
    const auto drawRoute = gpu::guest_d3d::TakeNativeDrawCensus();
    if (t.windowStart == std::chrono::steady_clock::time_point{})
    {
        t.windowStart = t.lastSwap = now;
        t.totals                   = current();
        gpu::guest_d3d::TakeLeaderBuildCounts();
        t.TakeBuildFields();
        t.leaderFast = gpu::guest_d3d::SceneCorpusLeaderFastCounters();
        if (gpu::guest_d3d::DrainCensusOn())
            gpu::guest_d3d::TakeDrainCensus();
#if defined(_WIN32)
        if (REXCVAR_GET(native_thread_cpu_report))
            t.threadCpu = gpu::SampleProcessThreadCpu();
#endif
        if (t.swapRecorder)
        {
            t.swapRecorder->Begin(steadyNs(now), t.swapReading);
            noteReport();
        }
        if (REXCVAR_GET(native_draw_memo_sightings))
            t.memoSightings = gpu::guest_d3d::SceneCorpusDrawMemoCounters();
        return;
    }
    ++t.swaps;
    for (std::size_t role = 0; role < apiCalls.size(); ++role)
        t.apiCalls[role] += apiCalls[role];
    for (std::size_t hook = 0; hook < gpu::guest_d3d::kNativeDrawHookCount; ++hook)
    {
        t.drawCensus.roots[hook] += drawRoute.roots[hook];
        t.drawCensus.nested[hook] += drawRoute.nested[hook];
        t.drawCensus.unread[hook] += drawRoute.unread[hook];
        for (std::size_t flags = 0; flags < 256; ++flags)
            t.drawCensus.tile[hook][flags] += drawRoute.tile[hook][flags];
    }
    t.assembly += assembly;
    t.longestSwap = std::max(t.longestSwap, now - t.lastSwap);
    if (t.swapRecorder)
        t.swapRecorder->Swap(swapIndex, steadyNs(now), now > entry ? static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - entry).count()) : 0, t.swapReading, concurrent);
    if (t.sampleMarks && now - t.lastSwap >= std::chrono::milliseconds(REXCVAR_GET(native_long_swap_ms)))
        t.longSwaps.Note(swapIndex);
    t.lastSwap = now;
    if (now - t.windowStart < std::chrono::seconds(1))
    {
        if (t.swapRecorder)
            noteReport();
        return;
    }
    const auto  totals = current();
    const auto& last   = t.totals;
    const auto  ms     = [](auto duration)
    {
        return std::chrono::duration<double, std::milli>(duration).count();
    };
    std::optional<gpu::guest_d3d::DrainCensusWindow> drainCensus;
    if (gpu::guest_d3d::DrainCensusOn())
        drainCensus = gpu::guest_d3d::TakeDrainCensus();
    const auto nsMs = [](std::uint64_t later, std::uint64_t earlier)
    {
        return double(later - earlier) / 1e6;
    };
    const double window = ms(now - t.windowStart);
    std::string  phases;
#if defined(_WIN32)
    if (t.pcSampler)
        t.pcSampler->EndWindow(double(t.swaps) * 1000.0 / window < 35.0 && totals.builds != last.builds);
    if (const auto floor = REXCVAR_GET(main_thread_pc_samples_min_draws), mirrorFloor = REXCVAR_GET(main_thread_pc_samples_min_mirror_kib); (floor || mirrorFloor) && mainThreadSamples)
    {
        std::lock_guard samples(mainThreadSamples->mutex);
        if (!mainThreadSamples->written)
        {
            const bool keep = t.swaps && totals.timing.recordedDraws - last.timing.recordedDraws >= std::uint64_t(floor) * std::uint64_t(t.swaps) &&
                              totals.mirror.missBytes - last.mirror.missBytes >= std::uint64_t(mirrorFloor) * 1024 * std::uint64_t(t.swaps);
            if (t.sampleMarks)
            {
                // Samples of listed long swaps are kept whatever the window's draws. Samples of the next swap,
                // marked since this report began, wait for its window.
                std::array<std::uint64_t, 2 * gpu::LongSwapList::kCapacity> joined;
                const auto                                                  longSwaps = gpu::JoinLongSwaps(t.longSwapsBefore, t.longSwaps, joined);
                const auto                                                  lastMark  = std::max<std::uint64_t>(sampleSwapMark.load(std::memory_order_relaxed), 1) - 1;
                mainThreadSamples->sampler.EndWindow(keep, longSwaps, lastMark);
                mainThreadSamples->gpuSampler.EndWindow(keep, longSwaps, lastMark);
                mainThreadSamples->recorderSampler.EndWindow(keep, longSwaps, lastMark);
                mainThreadSamples->workerSampler.EndWindow(keep, longSwaps, lastMark);
            }
            else
            {
                mainThreadSamples->sampler.EndWindow(keep);
                mainThreadSamples->gpuSampler.EndWindow(keep);
                mainThreadSamples->recorderSampler.EndWindow(keep);
                mainThreadSamples->workerSampler.EndWindow(keep);
            }
        }
    }
    if (REXCVAR_GET(native_thread_cpu_report))
    {
        const auto sampling = std::chrono::steady_clock::now();
        auto       sampled  = gpu::SampleProcessThreadCpu();
        phases += gpu::FormatThreadCpu(t.threadCpu, sampled, GetCurrentThreadId(), totals.timing.streamThreadId);
        phases += fmt::format(" thread_cpu_sample_ms={:.1f}", ms(std::chrono::steady_clock::now() - sampling));
        t.threadCpu = std::move(sampled);
    }
#endif
    for (std::size_t phase = 0; phase < totals.timing.recordingPhaseNanoseconds.size(); ++phase)
        phases += fmt::format(" rec_{}_ms={:.1f}", gpu::NativeDrawReplayTimingStats::kRecordingPhases[phase], nsMs(totals.timing.recordingPhaseNanoseconds[phase], last.timing.recordingPhaseNanoseconds[phase]));
    for (std::size_t stage = 0; stage < totals.timing.streamStageNanoseconds.size(); ++stage)
        phases += fmt::format(" stream_stage_{}_ms={:.1f}", gpu::NativeDrawReplayTimingStats::kStreamStages[stage], nsMs(totals.timing.streamStageNanoseconds[stage], last.timing.streamStageNanoseconds[stage]));
    for (std::size_t split = 0; split < totals.timing.uploadSplitNanoseconds.size(); ++split)
        phases += fmt::format(" upload_split_{}_ms={:.1f}", gpu::NativeDrawReplayTimingStats::kUploadSplits[split], nsMs(totals.timing.uploadSplitNanoseconds[split], last.timing.uploadSplitNanoseconds[split]));
    for (std::size_t bind = 0; bind < totals.timing.bindCounts.size(); ++bind)
        phases += fmt::format(" bind_{}={} bind_{}_repeat={} bind_{}_skipped={}", gpu::NativeDrawReplayTimingStats::kBindKinds[bind], totals.timing.bindCounts[bind] - last.timing.bindCounts[bind], gpu::NativeDrawReplayTimingStats::kBindKinds[bind], totals.timing.bindRepeats[bind] - last.timing.bindRepeats[bind], gpu::NativeDrawReplayTimingStats::kBindKinds[bind], totals.timing.bindSkips[bind] - last.timing.bindSkips[bind]);
    phases += fmt::format(" pipeline_lookups={} pipeline_lookup_steps={}", totals.timing.pipelineLookups - last.timing.pipelineLookups, totals.timing.pipelineLookupSteps - last.timing.pipelineLookupSteps);
    phases += fmt::format(" gpu_ms={:.1f} gpu_frames={} gpu_submissions={}", nsMs(totals.timing.gpuNanoseconds, last.timing.gpuNanoseconds), totals.timing.gpuFrames - last.timing.gpuFrames, totals.timing.gpuSubmissions - last.timing.gpuSubmissions);
    {
        static gpu::guest_d3d::NativeDrawFamilyTallies before{};
        const auto                                     tallies  = gpu::guest_d3d::NativeDrawFamilyTally();
        const auto                                     registry = gpu::guest_d3d::NativeDrawFamilyRegistry();
        for (std::size_t i = 0; i < tallies.size(); ++i)
        {
            const auto built = tallies[i][0] - before[i][0], other = tallies[i][1] - before[i][1];
            if (!built && !other)
                continue;
            std::string name = i < registry.size() ? std::string(registry[i].name) : std::string("none");
            std::ranges::replace(name, ' ', '_');
            phases += fmt::format(" family_{}={}/{}", name, built, other);
        }
        before = tallies;
    }
    for (std::size_t kind = 0; kind < totals.timing.drawUploadBytes.size(); ++kind)
        phases += fmt::format(" draw_upload_{}_mb={:.1f}", gpu::NativeDrawReplayTimingStats::kDrawUploadKinds[kind], double(totals.timing.drawUploadBytes[kind] - last.timing.drawUploadBytes[kind]) / 1e6);
    for (std::size_t outcome = 0; outcome < totals.timing.textureOutcomes.size(); ++outcome)
    {
        const auto name = gpu::NativeDrawReplayTimingStats::kTextureOutcomes[outcome];
        phases += fmt::format(" tex_{}={}", name, totals.timing.textureOutcomes[outcome] - last.timing.textureOutcomes[outcome]);
        if (outcome >= gpu::NativeDrawReplayTimingStats::kFirstUploadOutcome)
            phases += fmt::format(" tex_{}_mb={:.1f}", name, double(totals.timing.textureOutcomeBytes[outcome] - last.timing.textureOutcomeBytes[outcome]) / 1e6);
    }
    phases += fmt::format(" upload_pool_hits={} upload_pool_new={} upload_pool_evictions={} upload_pool_idle_mb={:.1f} upload_pool_live_mb={:.1f}",
                          totals.cache.uploadPoolHits - last.cache.uploadPoolHits,
                          totals.cache.uploadPoolCreations - last.cache.uploadPoolCreations,
                          totals.cache.uploadPoolEvictions - last.cache.uploadPoolEvictions,
                          double(totals.cache.uploadPoolIdleBytes) / 1e6,
                          double(totals.cache.uploadPoolLiveBytes) / 1e6);
    phases += fmt::format(" texture_pool_hits={} texture_pool_evictions={} texture_pool_idle_mb={:.1f} texture_pool_pending_mb={:.1f}"
                          " attachment_pool_hits={} attachment_pool_evictions={} attachment_pool_idle_mb={:.1f}"
                          " resolve_pool_hits={} resolve_pool_evictions={} resolve_pool_idle_mb={:.1f} resolve_pool_pending_mb={:.1f}"
                          " readback_creations={} readback_pool_hits={} readback_pool_evictions={} readback_pool_idle_mb={:.1f} readback_pool_pending_mb={:.1f}"
                          " surface_texture_creations={} surface_texture_destroys={} surface_pool_hits={} surface_pool_returns={} surface_pool_evictions={}"
                          " version_texture_hits={} version_texture_uploads={} version_texture_evictions={} version_texture_mb={:.1f}",
                          totals.cache.texturePoolHits - last.cache.texturePoolHits,
                          totals.cache.texturePoolEvictions - last.cache.texturePoolEvictions,
                          double(totals.cache.texturePoolIdleBytes) / 1e6,
                          double(totals.cache.texturePoolPendingBytes) / 1e6,
                          totals.cache.attachmentPoolHits - last.cache.attachmentPoolHits,
                          totals.cache.attachmentPoolEvictions - last.cache.attachmentPoolEvictions,
                          double(totals.cache.attachmentPoolIdleBytes) / 1e6,
                          totals.cache.resolvePoolHits - last.cache.resolvePoolHits,
                          totals.cache.resolvePoolEvictions - last.cache.resolvePoolEvictions,
                          double(totals.cache.resolvePoolIdleBytes) / 1e6,
                          double(totals.cache.resolvePoolPendingBytes) / 1e6,
                          totals.cache.readbackCreations - last.cache.readbackCreations,
                          totals.cache.readbackPoolHits - last.cache.readbackPoolHits,
                          totals.cache.readbackPoolEvictions - last.cache.readbackPoolEvictions,
                          double(totals.cache.readbackPoolIdleBytes) / 1e6,
                          double(totals.cache.readbackPoolPendingBytes) / 1e6,
                          totals.cache.surfaceTextureCreations - last.cache.surfaceTextureCreations,
                          totals.cache.surfaceTextureDestroys - last.cache.surfaceTextureDestroys,
                          totals.cache.surfacePoolHits - last.cache.surfacePoolHits,
                          totals.cache.surfacePoolReturns - last.cache.surfacePoolReturns,
                          totals.cache.surfacePoolEvictions - last.cache.surfacePoolEvictions,
                          totals.cache.versionTextureHits - last.cache.versionTextureHits,
                          totals.cache.versionTextureUploads - last.cache.versionTextureUploads,
                          totals.cache.versionTextureEvictions - last.cache.versionTextureEvictions,
                          double(totals.cache.versionTextureBytes) / 1e6);
    phases += fmt::format(" stream_queue_waits={} stream_queue_wait_ms={:.1f} stream_future_waits={} stream_future_wait_ms={:.1f} stream_busy_ms={:.1f} draw_upload_resident_vertex_mb={:.1f} draw_upload_resident_index_mb={:.1f}"
                          " constant_repeat_prev_vertex_mb={:.1f} constant_repeat_prev_pixel_mb={:.1f} constant_repeat_prev_shared_mb={:.1f}"
                          " constant_repeat_chunk_vertex_mb={:.1f} constant_repeat_chunk_pixel_mb={:.1f} constant_repeat_chunk_shared_mb={:.1f}"
                          " texture_descriptor_reuses={} texture_srv_writes={} rtv_writes={} srv_table_reuses={} forecast_verified={} forecast_mismatches={}",
                          totals.timing.streamQueueWaits - last.timing.streamQueueWaits,
                          nsMs(totals.timing.streamQueueWaitNanoseconds, last.timing.streamQueueWaitNanoseconds),
                          totals.timing.streamFutureWaits - last.timing.streamFutureWaits,
                          nsMs(totals.timing.streamFutureWaitNanoseconds, last.timing.streamFutureWaitNanoseconds),
                          nsMs(totals.timing.streamBusyNanoseconds, last.timing.streamBusyNanoseconds),
                          double(totals.timing.residentGeometryBytes[0] - last.timing.residentGeometryBytes[0]) / 1e6,
                          double(totals.timing.residentGeometryBytes[1] - last.timing.residentGeometryBytes[1]) / 1e6,
                          double(totals.timing.constantRepeatPreviousBytes[0] - last.timing.constantRepeatPreviousBytes[0]) / 1e6,
                          double(totals.timing.constantRepeatPreviousBytes[1] - last.timing.constantRepeatPreviousBytes[1]) / 1e6,
                          double(totals.timing.constantRepeatPreviousBytes[2] - last.timing.constantRepeatPreviousBytes[2]) / 1e6,
                          double(totals.timing.constantRepeatChunkBytes[0] - last.timing.constantRepeatChunkBytes[0]) / 1e6,
                          double(totals.timing.constantRepeatChunkBytes[1] - last.timing.constantRepeatChunkBytes[1]) / 1e6,
                          double(totals.timing.constantRepeatChunkBytes[2] - last.timing.constantRepeatChunkBytes[2]) / 1e6,
                          totals.timing.textureDescriptorReuses - last.timing.textureDescriptorReuses,
                          totals.timing.textureSrvWrites - last.timing.textureSrvWrites,
                          totals.timing.rtvWrites - last.timing.rtvWrites,
                          totals.timing.srvTableReuses - last.timing.srvTableReuses,
                          totals.timing.forecastVerified - last.timing.forecastVerified,
                          totals.timing.forecastMismatches - last.timing.forecastMismatches);
    phases += fmt::format(" texture_set_memo_hits={}", totals.timing.textureSetMemoHits - last.timing.textureSetMemoHits);
    phases += fmt::format(" stream_queue_wait_slot={} stream_queue_wait_slot_ms={:.1f} stream_queue_wait_bytes={} stream_queue_wait_bytes_ms={:.1f} stream_queue_wait_other={} stream_queue_wait_other_ms={:.1f}",
                          totals.timing.streamQueueCauseWaits[0] - last.timing.streamQueueCauseWaits[0],
                          nsMs(totals.timing.streamQueueCauseNanoseconds[0], last.timing.streamQueueCauseNanoseconds[0]),
                          totals.timing.streamQueueCauseWaits[1] - last.timing.streamQueueCauseWaits[1],
                          nsMs(totals.timing.streamQueueCauseNanoseconds[1], last.timing.streamQueueCauseNanoseconds[1]),
                          totals.timing.streamQueueCauseWaits[2] - last.timing.streamQueueCauseWaits[2],
                          nsMs(totals.timing.streamQueueCauseNanoseconds[2], last.timing.streamQueueCauseNanoseconds[2]));
    phases += fmt::format(" stream_queue_peak_requests={} stream_queue_peak_terminals={}", totals.timing.streamQueuePeakRequests, totals.timing.streamQueuePeakTerminals);
    if (REXCVAR_GET(native_plume_admission_diagnostics))
        phases += gpu::FormatNativePlumeSlotReleaseFields(totals.timing.plumeSlotRelease, last.timing.plumeSlotRelease);
    for (std::size_t kind = 0; kind < totals.timing.streamSlotHolds.size(); ++kind)
        phases += fmt::format(" slot_wait_held_{}={}", gpu::NativeDrawReplayTimingStats::kSlotHolds[kind], totals.timing.streamSlotHolds[kind] - last.timing.streamSlotHolds[kind]);
    for (std::size_t stage = 0; stage < totals.timing.streamStageSlotWaitNanoseconds.size(); ++stage)
        phases += fmt::format(" slot_wait_stage_{}_ms={:.1f}", gpu::NativeDrawReplayTimingStats::kStreamStages[stage], nsMs(totals.timing.streamStageSlotWaitNanoseconds[stage], last.timing.streamStageSlotWaitNanoseconds[stage]));
    for (std::size_t stage = 0; stage < totals.timing.streamStageFenceWaitNanoseconds.size(); ++stage)
        phases += fmt::format(" fence_wait_stage_{}_ms={:.1f}", gpu::NativeDrawReplayTimingStats::kStreamStages[stage], nsMs(totals.timing.streamStageFenceWaitNanoseconds[stage], last.timing.streamStageFenceWaitNanoseconds[stage]));
    phases += fmt::format(" chunk_submissions={} sampler_tables={} sampler_table_hits={} sampler_table_flushes={}",
                          totals.timing.chunkSubmissions - last.timing.chunkSubmissions,
                          totals.cache.samplerTables - last.cache.samplerTables,
                          totals.cache.samplerTableHits - last.cache.samplerTableHits,
                          totals.cache.samplerTableFlushes - last.cache.samplerTableFlushes);
    phases += fmt::format(" owned_mb={:.1f} owned_peak_mb={:.1f} attachment_pool_misses={} attachment_pool_evicted_mb={:.1f}"
                          " attachment_pool_cap_evictions=0 attachment_pool_release_evictions={} attachment_pool_idle_peak_mb={:.1f} attachment_retained_peak_mb={:.1f}"
                          " attachment_pool_cap_mb=0 attachment_pool_age_evictions={} frame_command_owners={}",
                          double(totals.cache.ownedChargeBytes) / 1e6,
                          double(totals.cache.ownedChargePeakBytes) / 1e6,
                          totals.cache.attachmentPoolMisses - last.cache.attachmentPoolMisses,
                          double(totals.cache.attachmentPoolEvictedBytes - last.cache.attachmentPoolEvictedBytes) / 1e6,
                          totals.cache.attachmentPoolReleaseEvictions - last.cache.attachmentPoolReleaseEvictions,
                          double(totals.cache.attachmentPoolIdlePeakBytes) / 1e6,
                          double(totals.cache.attachmentRetainedPeakBytes) / 1e6,
                          totals.cache.attachmentPoolAgeEvictions - last.cache.attachmentPoolAgeEvictions,
                          totals.cache.frameCommandOwners);
    phases += fmt::format(" attachment_creates={} attachment_create_ms={:.1f}", totals.timing.attachmentCreations - last.timing.attachmentCreations, nsMs(totals.timing.attachmentCreateNanoseconds, last.timing.attachmentCreateNanoseconds));
    phases += fmt::format(" resident_hits={} resident_bytes_avoided={} resident_misses={} resident_copy_bytes={} resident_fallbacks={}",
                          totals.timing.residentHits - last.timing.residentHits,
                          totals.timing.residentBytesAvoided - last.timing.residentBytesAvoided,
                          totals.timing.residentMisses - last.timing.residentMisses,
                          totals.timing.residentCopyBytes - last.timing.residentCopyBytes,
                          totals.timing.residentFallbacks - last.timing.residentFallbacks);
    for (std::size_t reason = 0; reason < totals.timing.residentFallbackReasons.size(); ++reason)
        phases += fmt::format(" resident_fallback_{}={}", gpu::NativeDrawReplayTimingStats::kResidentFallbackReasons[reason], totals.timing.residentFallbackReasons[reason] - last.timing.residentFallbackReasons[reason]);
    phases += fmt::format(" resident_bytes={} resident_entries={} resident_payload_bytes={} resident_retired_bytes={} resident_evictions={} resident_expiries={} resident_clears={} resident_upload_failures={} resident_init_failures={}",
                          totals.timing.residentBytes,
                          totals.timing.residentEntries,
                          totals.timing.residentPayloadBytes,
                          totals.timing.residentRetiredBytes,
                          totals.timing.residentEvictions - last.timing.residentEvictions,
                          totals.timing.residentExpiries - last.timing.residentExpiries,
                          totals.timing.residentClears - last.timing.residentClears,
                          totals.timing.residentUploadFailures - last.timing.residentUploadFailures,
                          totals.timing.residentInitFailures - last.timing.residentInitFailures);
    phases += fmt::format(" resident_index_hits={} resident_index_bytes_avoided={} resident_index_misses={} resident_index_copy_bytes={} resident_index_fallbacks={}",
                          totals.timing.residentIndexHits - last.timing.residentIndexHits,
                          totals.timing.residentIndexBytesAvoided - last.timing.residentIndexBytesAvoided,
                          totals.timing.residentIndexMisses - last.timing.residentIndexMisses,
                          totals.timing.residentIndexCopyBytes - last.timing.residentIndexCopyBytes,
                          totals.timing.residentIndexFallbacks - last.timing.residentIndexFallbacks);
    for (std::size_t reason = 0; reason < totals.timing.residentIndexFallbackReasons.size(); ++reason)
        phases += fmt::format(" resident_index_fallback_{}={}", gpu::NativeDrawReplayTimingStats::kResidentFallbackReasons[reason], totals.timing.residentIndexFallbackReasons[reason] - last.timing.residentIndexFallbackReasons[reason]);
    phases += fmt::format(" resident_index_bytes={} resident_index_entries={} resident_index_payload_bytes={} resident_index_retired_bytes={} resident_index_evictions={} resident_index_expiries={} resident_index_clears={} resident_index_upload_failures={} resident_index_init_failures={}",
                          totals.timing.residentIndexBytes,
                          totals.timing.residentIndexEntries,
                          totals.timing.residentIndexPayloadBytes,
                          totals.timing.residentIndexRetiredBytes,
                          totals.timing.residentIndexEvictions - last.timing.residentIndexEvictions,
                          totals.timing.residentIndexExpiries - last.timing.residentIndexExpiries,
                          totals.timing.residentIndexClears - last.timing.residentIndexClears,
                          totals.timing.residentIndexUploadFailures - last.timing.residentIndexUploadFailures,
                          totals.timing.residentIndexInitFailures - last.timing.residentIndexInitFailures);
    phases += gpu::guest_d3d::FormatGuestApiCounts(t.apiCalls);
    phases += gpu::guest_d3d::FormatNativeDrawCensus(t.drawCensus);
    phases += t.TakeBuildFields();
    const auto vsIdentity = gpu::guest_d3d::TakeVertexShaderIdentityCounts();
    phases += fmt::format(" vs_identity_hits={} vs_identity_misses={} vs_fetch_patches={} vs_identity_bytes={}",
                          vsIdentity.hits,
                          vsIdentity.misses,
                          vsIdentity.patches,
                          vsIdentity.guestBytes);
    {
        const auto proofs = gpu::guest_d3d::TakeNativeDrawPageProofCounts();
        phases += fmt::format(" page_proof_hits={} page_proof_queries={}", proofs.hits, proofs.queries);
        if (REXCVAR_GET(native_guest_device_pin))
            phases += fmt::format(" device_pin_hits={} device_pin_proofs={}", proofs.pinHits, proofs.pinProofs);
    }
    if (gpu::guest_d3d::IndexedBufferConsumeRequested())
        phases += gpu::guest_d3d::FormatIndexedBufferConsumeCounts(gpu::guest_d3d::TakeIndexedBufferConsumeCounts());
    if (gpu::guest_d3d::UserPointerConsumeRequested())
        phases += gpu::guest_d3d::FormatUserPointerConsumeCounts(gpu::guest_d3d::TakeUserPointerConsumeCounts());
    if (REXCVAR_GET(native_dirty_clear_block))
    {
        const auto clears = gpu::guest_d3d::TakeNativeDrawDirtyClearCounts();
        phases += fmt::format(" dirty_clear_blocks={} dirty_clear_words={} dirty_clear_block_mismatch={}", clears.blocks, clears.words, clears.mismatches);
    }
    if (gpu::guest_d3d::VsCodeWatchRequested())
        phases += gpu::guest_d3d::FormatVsCodeWatchCounts(gpu::guest_d3d::TakeVsCodeWatchCounts());
    if (gpu::guest_d3d::LowererConsumeRequested())
        phases += gpu::guest_d3d::FormatLowererConsumeCounts(gpu::guest_d3d::TakeLowererConsumeCounts());
    if (gpu::guest_d3d::LowererExitCheckRequested())
        phases += gpu::guest_d3d::FormatLowererExitCounts(gpu::guest_d3d::TakeLowererExitCounts());
    if (gpu::guest_d3d::WindowWriterConsumeRequested())
        phases += gpu::guest_d3d::FormatWindowWriterConsumeCounts(gpu::guest_d3d::TakeWindowWriterConsumeCounts());
    if (gpu::guest_d3d::WindowWriterExitCheckRequested())
        phases += gpu::guest_d3d::FormatWindowWriterExitCounts(gpu::guest_d3d::TakeWindowWriterExitCounts());
    if (gpu::guest_d3d::ResolveConsumeRequested())
        phases += gpu::guest_d3d::FormatResolveConsumeCounts(gpu::guest_d3d::TakeResolveConsumeCounts());
    if (gpu::guest_d3d::ClearConsumeRequested())
        phases += gpu::guest_d3d::FormatClearConsumeCounts(gpu::guest_d3d::TakeClearConsumeCounts());
    if (gpu::guest_d3d::SetPredicationConsumeRequested())
        phases += gpu::guest_d3d::FormatSetPredicationConsumeCounts(gpu::guest_d3d::TakeSetPredicationConsumeCounts());
    if (gpu::guest_d3d::SetPredicationExitCheckRequested())
        phases += gpu::guest_d3d::FormatSetPredicationExitCounts(gpu::guest_d3d::TakeSetPredicationExitCounts());
    if (gpu::guest_d3d::SetPredicationPreSwapReportingRequested())
        phases += gpu::guest_d3d::FormatSetPredicationPreSwapCounts(gpu::guest_d3d::TakeSetPredicationPreSwapCounts());
    if (gpu::guest_d3d::GammaObserveRequested())
        phases += gpu::guest_d3d::FormatGammaCounts(gpu::guest_d3d::PublishedGammaObserver().Take());
    if (gpu::guest_d3d::TilingProbeRequested())
        phases += gpu::guest_d3d::FormatTilingProbeCounts(gpu::guest_d3d::PublishedTilingProbe().Take());
    if (gpu::guest_d3d::CompletionProbeRequested())
        phases += gpu::guest_d3d::ReportCompletionProbe();
    if (gpu::guest_d3d::OriginalResidueProbeRequested())
        gpu::guest_d3d::ReportOriginalResidueProbe();
    if (gpu::guest_d3d::TilingRestoreReportingRequested())
        phases += gpu::guest_d3d::ReportTilingRestore();
    if (gpu::guest_d3d::VsReadbackProbeRequested())
        phases += gpu::guest_d3d::ReportVsReadbackProbe();
    if (gpu::guest_d3d::ResolveDeriveCheckRequested())
        phases += gpu::guest_d3d::FormatResolveDeriveCounts(gpu::guest_d3d::TakeResolveDeriveCounts());
    if (gpu::guest_d3d::ResolveEffectCheckRequested())
        phases += gpu::guest_d3d::FormatResolveEffectCounts(gpu::guest_d3d::TakeResolveEffectCounts());
    if (gpu::guest_d3d::ClearDeriveCheckRequested())
        phases += gpu::guest_d3d::FormatClearDeriveCounts(gpu::guest_d3d::TakeClearDeriveCounts());
    if (gpu::guest_d3d::ClearEffectCheckRequested())
    {
        phases += gpu::guest_d3d::FormatClearEffectCounts(gpu::guest_d3d::TakeClearEffectCounts());
        phases += gpu::guest_d3d::FormatClearExitCounts(gpu::guest_d3d::TakeClearExitCounts());
    }
    if (const auto mirrors = gpu::guest_d3d::PublishedGuestResourceMirrors())
        phases += gpu::guest_d3d::FormatGuestResourceMirrorCounts(mirrors->TakeCounts());
    phases += gpu::guest_d3d::FormatRingStubCounts(gpu::guest_d3d::TakeRingStubCounts());
    if (gpu::guest_d3d::UiHitSplitReported())
        phases += gpu::guest_d3d::FormatUiHitSplitCounts(gpu::guest_d3d::TakeUiHitSplitCounts());
#if REREVVED_DEVELOPER
    if (totals.timing.completionGpuWakes != last.timing.completionGpuWakes || totals.timing.completionOtherNotifies != last.timing.completionOtherNotifies)
        phases += fmt::format(" rc_completion_wake_gpu={} rc_completion_wake_other={}",
                              totals.timing.completionGpuWakes - last.timing.completionGpuWakes,
                              totals.timing.completionOtherNotifies - last.timing.completionOtherNotifies);
    if (gpu::guest_d3d::RingConsumeCvar())
        phases += gpu::guest_d3d::FormatRingConsumeCounts(gpu::guest_d3d::TakeRingConsumeCounts());
    {
        const auto fence = gpu::guest_d3d::TakeFenceWaitCounts();
        if (t.swapRecorder)
            for (const auto us : fence.totalUs)
                t.swapFenceUsTaken += us;
        phases += gpu::guest_d3d::FormatFenceWaitCounts(fence);
    }
    if (gpu::guest_d3d::VideoScalerStubReportingRequested())
        phases += gpu::guest_d3d::ReportVideoScalerStub();
    if (gpu::guest_d3d::VideoDisplayModeStubReportingRequested())
        phases += gpu::guest_d3d::ReportVideoDisplayModeStub();
    if (gpu::guest_d3d::VideoImportStubsReportingRequested())
        phases += gpu::guest_d3d::ReportVideoImportStubs();
    if (gpu::guest_d3d::OriginalCensusRequested())
        phases += gpu::guest_d3d::FormatCensusCounts(gpu::guest_d3d::TakeCensusCounts());
#endif
    if (gpu::guest_d3d::TileListObservationRequested())
        phases += gpu::guest_d3d::FormatTileListCounts(gpu::guest_d3d::TakeTileListCounts());
    // The observer bit first, so without the registry no publication lock is taken.
    if (gpu::guest_d3d::guestResourceObservers.load(std::memory_order_relaxed) & gpu::guest_d3d::kGuestResolveSurfaces)
        if (const auto surfaces = gpu::guest_d3d::PublishedResolveSurfaces())
        {
            phases += gpu::guest_d3d::FormatResolveSurfaceCounts(surfaces->TakeCounts());
            phases += fmt::format(" surface_conversions={} surface_conversion_ms={:.1f}", totals.timing.surfaceConversions - last.timing.surfaceConversions, nsMs(totals.timing.surfaceConversionNanoseconds, last.timing.surfaceConversionNanoseconds));
            for (const auto& pair : surfaces->TakeNewFormPairs())
                REXLOG_INFO("Native surface form miss: {}", pair.Describe(gpu::guest_d3d::kNativeAliasFormNames));
            for (const auto& [shader, caller] : surfaces->TakeNewDepthConsumers())
                REXLOG_INFO("Native surface k_24_8 view bound by ps {:016X} from {:08X}", shader, caller);
        }
    REXLOG_INFO("Native frame timing: window_ms={:.0f} swaps={} fps={:.1f} longest_swap_ms={:.1f} swap_assembly_ms={:.1f} resolved_reads={} resolved_read_ms={:.1f} "
                "encodes={} encode_ms={:.1f} submissions={} recorded_draws={} recording_ms={:.1f} fence_wait_ms={:.1f} texture_upload_ms={:.1f} "
                "draw_upload_ms={:.1f} pipelines={} pipeline_ms={:.1f} textures={} texture_uploads={} texture_matches={} texture_prepare_ms={:.1f} "
                "draw_builds={} draw_build_ms={:.1f}{}",
                window,
                t.swaps,
                double(t.swaps) * 1000.0 / window,
                ms(t.longestSwap),
                ms(t.assembly),
                totals.reads - last.reads,
                nsMs(totals.readNanoseconds, last.readNanoseconds),
                totals.encodes.first - last.encodes.first,
                nsMs(totals.encodes.second, last.encodes.second),
                totals.timing.queueSubmissions - last.timing.queueSubmissions,
                totals.timing.recordedDraws - last.timing.recordedDraws,
                nsMs(totals.timing.recordingNanoseconds, last.timing.recordingNanoseconds),
                nsMs(totals.timing.fenceWaitNanoseconds, last.timing.fenceWaitNanoseconds),
                nsMs(totals.timing.textureUploadNanoseconds, last.timing.textureUploadNanoseconds),
                nsMs(totals.timing.drawUploadNanoseconds, last.timing.drawUploadNanoseconds),
                totals.cache.pipelineCreations - last.cache.pipelineCreations,
                nsMs(totals.timing.pipelineNanoseconds, last.timing.pipelineNanoseconds),
                totals.cache.textureCreations - last.cache.textureCreations,
                totals.cache.textureUploadCreations - last.cache.textureUploadCreations,
                totals.cache.textureContentReuses - last.cache.textureContentReuses,
                nsMs(totals.timing.texturePrepareNanoseconds, last.timing.texturePrepareNanoseconds),
                totals.builds - last.builds,
                nsMs(totals.buildNanoseconds, last.buildNanoseconds),
                phases);
    if (drainCensus)
        REXLOG_INFO("Native drain census: window_ms={:.0f} swaps={}{}", window, t.swaps, gpu::guest_d3d::FormatDrainCensus(*drainCensus, t.swaps));
#if defined(_WIN32)
    if (const auto precache = nativePresentation ? nativePresentation->PipelinePrecache() : nullptr)
    {
        const auto p = precache->Stats();
        REXLOG_INFO("Native pipeline precache: entries={} precache_created={} precache_refusals={} precache_failures={} precache_ms={:.1f} precache_wall_ms={:.1f} precache_finished={} precache_adopted={} "
                    "precache_duplicates={} precache_waits={} precache_wait_ms={:.1f} precache_taken={} precache_unknown={} precache_mismatches={} precache_recorded={}",
                    p.entries - p.unresolved,
                    p.created,
                    p.refusals,
                    p.failures,
                    double(p.buildNs) / 1e6,
                    double(p.wallNs) / 1e6,
                    p.finished,
                    p.adopted,
                    p.duplicates,
                    p.waits,
                    double(p.waitNs) / 1e6,
                    p.taken,
                    p.unknown,
                    p.mismatches,
                    p.recorded);
    }
#endif
    if (t.swapRecorder)
    {
        if (!t.swapRecorder->LongSwaps().empty())
        {
            std::array<char, 512> text;
            REXLOG_INFO("Native swap window: {}", std::string_view(text.data(), t.swapRecorder->FormatWindow(text)));
            std::array<const gpu::SwapRecord*, gpu::SwapRecorder::kLongCapacity> ranked;
            const auto                                                           count = t.swapRecorder->Ranked(ranked);
            for (std::size_t rank = 0; rank < count; ++rank)
                REXLOG_INFO("Native swap record: {}", std::string_view(text.data(), t.swapRecorder->FormatRecord(*ranked[rank], rank + 1, text)));
        }
        t.swapRecorder->EndWindow();
    }
    if (t.sampleMarks && t.longSwaps.Dropped() && (REXCVAR_GET(main_thread_pc_samples_min_draws) || REXCVAR_GET(main_thread_pc_samples_min_mirror_kib)))
        REXLOG_WARN("Native long swaps: the window kept the samples of {} long swaps whatever its draws; those of {} more were dropped unless the window met its floor",
                    t.longSwaps.Swaps().size(),
                    t.longSwaps.Dropped());
    if (REXCVAR_GET(native_draw_memo_sightings))
    {
        const auto memo = gpu::guest_d3d::SceneCorpusDrawMemoCounters();
        REXLOG_INFO("Native draw memo window: window_ms={:.0f} swaps={}{}", window, t.swaps, gpu::guest_d3d::FormatDrawMemoSightings(memo, t.memoSightings));
        t.memoSightings = memo;
    }
    if (totals.cache.attachmentPoolMisses != last.cache.attachmentPoolMisses)
    {
        const auto& cache  = totals.cache;
        auto        missed = fmt::format("frames={} untracked={}", cache.attachmentMissFrames, cache.attachmentMissUntracked);
        for (std::size_t site = 0; site < cache.attachmentSiteMisses.size(); ++site)
            missed += fmt::format(" site_{}={}", gpu::NativeDrawReplayCacheStats::kAttachmentTakeSites[site], cache.attachmentSiteMisses[site]);
        for (const auto& shape : cache.attachmentMissShapes)
            if (shape.misses)
            {
                missed += fmt::format(" miss_{}x{}x{}_f{}_g{:x}{}={}", shape.width, shape.height, shape.samples, shape.format, shape.flags, shape.castable ? "_c" : "", shape.misses);
                for (std::size_t gap = 0; gap < shape.gaps.size(); ++gap)
                    missed += fmt::format("{}{}", gap ? '/' : ':', shape.gaps[gap]);
            }
        REXLOG_INFO("Native attachment misses: {}", missed);
    }
    {
        std::string sites;
        for (std::size_t site = 0; site < t.readSites.size(); ++site)
        {
            auto&      counted = t.readSites[site];
            const auto reads   = counted.reads.exchange(0, std::memory_order_relaxed);
            const auto name    = site < gpu::guest_d3d::kGuestReadSiteNames.size() ? gpu::guest_d3d::kGuestReadSiteNames[site] : "outside";
            const auto ns      = counted.nanoseconds.exchange(0, std::memory_order_relaxed);
            const auto lockNs  = counted.lockNanoseconds.exchange(0, std::memory_order_relaxed);
            const auto viewNs  = counted.viewNanoseconds.exchange(0, std::memory_order_relaxed);
            const auto bytes   = counted.bytes.exchange(0, std::memory_order_relaxed);
            const auto images  = counted.images.exchange(0, std::memory_order_relaxed);
            const auto flushes = counted.flushes.exchange(0, std::memory_order_relaxed);
            const auto entries = counted.surfaces.exchange(0, std::memory_order_relaxed);
            if (t.swapRecorder && site >= std::size_t(gpu::guest_d3d::GuestReadSite::MirrorTexture) && site <= std::size_t(gpu::guest_d3d::GuestReadSite::MirrorIndexBuffer))
            {
                t.swapMirrorNsTaken += ns;
                t.swapMirrorBytesTaken += bytes;
            }
            if (reads)
                sites += fmt::format(" read_{0}={1} read_{0}_ms={2:.1f} read_{0}_lock_ms={3:.1f} read_{0}_view_ms={4:.1f} read_{0}_mb={5:.1f} read_{0}_images={6} read_{0}_flushes={7} read_{0}_surfaces={8}",
                                     name,
                                     reads,
                                     double(ns) / 1e6,
                                     double(lockNs) / 1e6,
                                     double(viewNs) / 1e6,
                                     double(bytes) / 1e6,
                                     images,
                                     flushes,
                                     entries);
        }
        constexpr std::array<const char*, 3> kSources{ "resolve", "read", "mirror" };
        for (std::size_t source = 0; source < kSources.size(); ++source)
            sites += fmt::format(" tex_fresh_{0}={1} tex_fresh_{0}_mb={2:.1f}", kSources[source], t.freshVersions[source].exchange(0, std::memory_order_relaxed), double(t.freshBytes[source].exchange(0, std::memory_order_relaxed)) / 1e6);
        {
            std::lock_guard versions(t.versionsMutex);
            std::erase_if(t.versions, [](const auto& entry)
                          {
                              return entry.second.expired();
                          });
        }
        REXLOG_INFO("Native frame reads: window_ms={:.0f} swaps={}{}", window, t.swaps, sites);
    }
    {
        const auto  counts = gpu::guest_d3d::TakeLeaderBuildCounts();
        const auto  fast   = gpu::guest_d3d::SceneCorpusLeaderFastCounters();
        const auto& was    = t.leaderFast;
        if (fast.lookups != was.lookups || counts.reads || counts.builds)
        {
            const auto rebinding = gpu::guest_d3d::SceneCorpusLeaderRebind() ? std::format(" rebind_kept={} rebind_attempts={} rebind_us={:.1f}", fast.rebindKept - was.rebindKept, fast.rebindAttempts - was.rebindAttempts, fast.rebindAttempts > was.rebindAttempts ? double(fast.rebindNanoseconds - was.rebindNanoseconds) / double(fast.rebindAttempts - was.rebindAttempts) / 1e3 : 0.0) + gpu::guest_d3d::FormatRebindFaults(fast, was) : std::string{};
            REXLOG_INFO("Native leader draws: window_ms={:.0f} swaps={} lookups={} hits={} scene_hits={} miss_no_entry={} miss_key={} miss_stamp={} miss_other={} filed={} not_filed={} unmirrored={} no_scope={} entries={} evicted={} rebound={} rebind_filed={} rebind_none={} rebind_decl={} rebind_size={} rebind_words={} rebind_content={} rebind_unmirrored={} rebind_failed={} rebind_raced={} rebind_hashed={} rebind_compared={}{}{}", window, t.swaps, fast.lookups - was.lookups, fast.hits - was.hits, fast.sceneHits - was.sceneHits, fast.noEntry - was.noEntry, fast.keyBytes - was.keyBytes, fast.stamp - was.stamp, fast.otherMisses - was.otherMisses, fast.filed - was.filed, fast.notFiled - was.notFiled, fast.unmirrored - was.unmirrored, fast.noScope - was.noScope, fast.entries, fast.evicted - was.evicted, fast.rebound - was.rebound, fast.rebindFiled - was.rebindFiled, fast.rebindNoCandidate - was.rebindNoCandidate, fast.rebindDeclaration - was.rebindDeclaration, fast.rebindSize - was.rebindSize, fast.rebindWords - was.rebindWords, fast.rebindContent - was.rebindContent, fast.rebindUnmirrored - was.rebindUnmirrored, fast.rebindFailed - was.rebindFailed, fast.rebindRaced - was.rebindRaced, fast.rebindHashed - was.rebindHashed, fast.rebindCompared - was.rebindCompared, rebinding, gpu::guest_d3d::FormatLeaderBuildCounts(counts));
        }
        t.leaderFast = fast;
    }
    if (REXCVAR_GET(native_particle_plan))
    {
        const auto  particle  = gpu::guest_d3d::SceneCorpusParticlePlanCounters();
        const auto& was       = t.particlePlan;
        const bool  restarted = particle.lookups < was.lookups;
        const auto  delta     = [restarted](std::uint64_t now, std::uint64_t before)
        {
            return restarted ? now : now - before;
        };
        if (particle.lookups != was.lookups || particle.firstSightings != was.firstSightings)
            REXLOG_INFO("Native particle draws: window_ms={:.0f} swaps={} lookups={} hits={} misses={} busy={} refresh_failed={} memo_hits={} first_sightings={}", window, t.swaps, delta(particle.lookups, was.lookups), delta(particle.hits, was.hits), delta(particle.misses, was.misses), delta(particle.busy, was.busy), delta(particle.refreshFailed, was.refreshFailed), delta(particle.memoHits, was.memoHits), delta(particle.firstSightings, was.firstSightings));
        t.particlePlan = particle;
    }
    if (graph)
    {
        auto aliasMisses = std::format(" castable={}", unsigned(totals.graph.castable));
        for (std::size_t which = 0; which < gpu::guest_d3d::kNativeAliasMissNames.size(); ++which)
            aliasMisses += std::format(" alias_miss_{}={}", gpu::guest_d3d::kNativeAliasMissNames[which], totals.graph.aliasMisses[which] - last.graph.aliasMisses[which]);
        for (std::size_t which = 0; which < gpu::guest_d3d::kNativeAliasFormNames.size(); ++which)
            aliasMisses += std::format(" alias_form_{}={}", gpu::guest_d3d::kNativeAliasFormNames[which], totals.graph.aliasForms[which] - last.graph.aliasForms[which]);
        if (REXCVAR_GET(native_resolve_reserve_assembled))
            aliasMisses += std::format(" reserved_assembled={} reserved_assembled_refused={}", totals.graph.reservedAssembled - last.graph.reservedAssembled, totals.graph.reservedAssembledRefused - last.graph.reservedAssembledRefused);
        REXLOG_INFO("Native resolve graph: continuations={} replays={} fallback_not_ready={} fallback_rg16snorm={} "
                    "fallback_no_source={} fallback_swap_batch={} eager_posted={} eager_flushes={} eager_terminal_posted={} lookup_flush_unposted={} lookup_flush_posted={} lookup_flush_ms={:.1f} "
                    "lookup_flush_presented_single={} lookup_flush_presented_assembled={} lookup_flush_other_single={} lookup_flush_other_assembled={} "
                    "reserved={} reserved_presented={} reserved_source={} reserve_cuts={} reserve_guards={} reserve_swap_splits={} reserve_refused_census={} reserve_refused_no_helper={} "
                    "reserve_refused_assembled={} reserve_refused_not_posted={} reserve_refused_tiled_clear={} "
                    "peek_waits={} peek_wait_ms={:.1f} peek_recording_ms={:.1f}{}",
                    totals.graph.continuations - last.graph.continuations,
                    totals.graph.replays - last.graph.replays,
                    totals.graph.notReady - last.graph.notReady,
                    totals.graph.signed16 - last.graph.signed16,
                    totals.graph.noSource - last.graph.noSource,
                    totals.graph.swapBatch - last.graph.swapBatch,
                    totals.graph.eagerPosted - last.graph.eagerPosted,
                    totals.graph.eagerFlushes - last.graph.eagerFlushes,
                    totals.graph.eagerTerminalPosted - last.graph.eagerTerminalPosted,
                    totals.graph.lookupFlushUnposted - last.graph.lookupFlushUnposted,
                    totals.graph.lookupFlushPosted - last.graph.lookupFlushPosted,
                    nsMs(totals.graph.lookupFlushNs, last.graph.lookupFlushNs),
                    totals.graph.lookupFlushPresentedSingle - last.graph.lookupFlushPresentedSingle,
                    totals.graph.lookupFlushPresentedAssembled - last.graph.lookupFlushPresentedAssembled,
                    totals.graph.lookupFlushOtherSingle - last.graph.lookupFlushOtherSingle,
                    totals.graph.lookupFlushOtherAssembled - last.graph.lookupFlushOtherAssembled,
                    totals.graph.reserved - last.graph.reserved,
                    totals.graph.reservedPresented - last.graph.reservedPresented,
                    totals.graph.reservedSource - last.graph.reservedSource,
                    totals.graph.reserveCuts - last.graph.reserveCuts,
                    totals.graph.reserveGuards - last.graph.reserveGuards,
                    totals.graph.reserveSwapSplits - last.graph.reserveSwapSplits,
                    totals.graph.reserveRefusedCensus - last.graph.reserveRefusedCensus,
                    totals.graph.reserveRefusedNoHelper - last.graph.reserveRefusedNoHelper,
                    totals.graph.reserveRefusedAssembled - last.graph.reserveRefusedAssembled,
                    totals.graph.reserveRefusedNotPosted - last.graph.reserveRefusedNotPosted,
                    totals.graph.reserveRefusedTiledClear - last.graph.reserveRefusedTiledClear,
                    totals.graphPeeks.first - last.graphPeeks.first,
                    nsMs(totals.graphPeeks.second, last.graphPeeks.second),
                    nsMs(totals.graphPeekRecording, last.graphPeekRecording),
                    aliasMisses);
    }
    const auto plain = [&](std::size_t slot)
    {
        return std::pair{ totals.mirror.smallReads[slot] - last.mirror.smallReads[slot], double(totals.mirror.smallBytes[slot] - last.mirror.smallBytes[slot]) / 1e6 };
    };
    REXLOG_INFO("Native read mirror: hits={} hit_mb={:.1f} watched={} watched_mb={:.1f} misses={} miss_mb={:.1f} small_4k={} small_4k_mb={:.1f} "
                "small_64k={} small_64k_mb={:.1f} small_256k={} small_256k_mb={:.1f} small_1m={} small_1m_mb={:.1f}",
                totals.mirror.hits - last.mirror.hits,
                double(totals.mirror.hitBytes - last.mirror.hitBytes) / 1e6,
                totals.mirror.watchedHits - last.mirror.watchedHits,
                double(totals.mirror.watchedHitBytes - last.mirror.watchedHitBytes) / 1e6,
                totals.mirror.misses - last.mirror.misses,
                double(totals.mirror.missBytes - last.mirror.missBytes) / 1e6,
                plain(0).first,
                plain(0).second,
                plain(1).first,
                plain(1).second,
                plain(2).first,
                plain(2).second,
                plain(3).first,
                plain(3).second);
    t.windowStart = now;
    t.swaps       = 0;
    t.apiCalls    = {};
    t.drawCensus  = {};
    t.assembly = t.longestSwap = {};
    t.totals                   = totals;
    if (t.sampleMarks)
    {
        t.longSwapsBefore = t.longSwaps;
        t.longSwaps.Clear();
    }
    if (t.swapRecorder)
        noteReport();
}

void App::writeMainThreadPcSamples()
{
#if defined(_WIN32)
    if (!mainThreadSamples)
        return;
    // The timing lock is held from the long-swap snapshot through the final drain, so no swap adds a
    // long swap between them; it is taken before the samplers' lock, as the timing report takes them.
    const bool                   marked = REXCVAR_GET(main_thread_pc_samples_timeline);
    std::unique_lock<std::mutex> timing;
    if (marked && nativeFrameTiming)
        timing = std::unique_lock(nativeFrameTiming->mutex);
    std::lock_guard lock(mainThreadSamples->mutex);
    if (mainThreadSamples->written)
        return;
    mainThreadSamples->written = true;
    const bool keepTail        = !REXCVAR_GET(main_thread_pc_samples_min_draws) && !REXCVAR_GET(main_thread_pc_samples_min_mirror_kib);
    if (marked)
    {
        // Stopped before the snapshot so no more samples enter the rings.
        const auto samplers = { &mainThreadSamples->sampler, &mainThreadSamples->gpuSampler, &mainThreadSamples->recorderSampler, &mainThreadSamples->workerSampler };
        for (auto* sampler : samplers)
            sampler->Stop();
        std::array<std::uint64_t, 2 * gpu::LongSwapList::kCapacity> joined{};
        std::span<const std::uint64_t>                              longSwaps;
        if (timing.owns_lock())
            longSwaps = gpu::JoinLongSwaps(nativeFrameTiming->longSwapsBefore, nativeFrameTiming->longSwaps, joined);
        for (auto* sampler : samplers)
            sampler->EndWindow(keepTail, longSwaps, ~std::uint64_t{ 0 });
        if (timing.owns_lock())
            timing.unlock();
    }
    else
    {
        mainThreadSamples->sampler.EndWindow(keepTail);
        mainThreadSamples->gpuSampler.EndWindow(keepTail);
        mainThreadSamples->recorderSampler.EndWindow(keepTail);
        mainThreadSamples->workerSampler.EndWindow(keepTail);
    }
    const auto samplesPath = REXCVAR_GET(main_thread_pc_samples);
    if (!mainThreadSamples->sampler.Write(samplesPath) || !mainThreadSamples->gpuSampler.Write(samplesPath + ".gpu") || !mainThreadSamples->sampler.WriteStacks(samplesPath + ".stacks") ||
        !mainThreadSamples->gpuSampler.WriteStacks(samplesPath + ".gpu.stacks") || !mainThreadSamples->recorderSampler.Write(samplesPath + ".rec") ||
        !mainThreadSamples->recorderSampler.WriteStacks(samplesPath + ".rec.stacks") || !mainThreadSamples->workerSampler.Write(samplesPath + ".worker") ||
        !mainThreadSamples->workerSampler.WriteStacks(samplesPath + ".worker.stacks"))
        REXLOG_ERROR("Could not write main_thread_pc_samples");
    if (REXCVAR_GET(main_thread_pc_samples_timeline) &&
        (!mainThreadSamples->sampler.WriteTimeline(samplesPath + ".timeline") || !mainThreadSamples->gpuSampler.WriteTimeline(samplesPath + ".gpu.timeline") ||
         !mainThreadSamples->recorderSampler.WriteTimeline(samplesPath + ".rec.timeline") || !mainThreadSamples->workerSampler.WriteTimeline(samplesPath + ".worker.timeline")))
        REXLOG_ERROR("Could not write main_thread_pc_samples timelines");
#endif
}

void App::writeNativePcSamples()
{
#if defined(_WIN32)
    if (!nativeFrameTiming || !nativeFrameTiming->pcSampler)
        return;
    std::lock_guard lock(nativeFrameTiming->mutex);
    if (!nativeFrameTiming->pcSampler->Write(REXCVAR_GET(native_swap_pc_samples)))
        REXLOG_ERROR("Could not write native_swap_pc_samples");
#endif
}
#endif

// The assembler records a draw before the ledger can ask to flush it.
bool App::installNativeDraws()
{
    auto ledger = guestVideo->Ledger();
    if (!ledger || !nativeFrames)
        return false;
    namespace guest                                     = gpu::guest_d3d;
    auto*                                        frames = nativeFrames.get();
    const std::weak_ptr<gpu::GuestVideoServices> video  = guestVideo;

    struct Rejections
    {
        std::mutex    mutex;
        std::uint32_t ring = 0, logged = 0;
    };

    auto rejections = std::make_shared<Rejections>();
    frames->SetGuestImageWrites([weak = std::weak_ptr<gpu::completion::CompletionLedger>(ledger)](const std::function<void(const gpu::completion::GuestImageWriter&)>& body)
                                {
                                    const auto held = weak.lock();
                                    return held && held->WithImageWrites(body);
                                });
    guest::NativeDrawDispatchConfig dispatch;
    dispatch.numberOperation = [frames]
    {
        return frames->NumberOperation();
    };
    dispatch.mode  = NativeDrawModeFromFlags();
    dispatch.admit = [frames](const guest::NativeDrawSubmission& submission)
    {
        return frames->Admit(submission);
    };
    const bool sequenced = REXCVAR_GET(native_draw_sequencer);

    struct Deferred
    {
        guest::GuestReadSnapshot                                       snapshot;
        std::optional<gpu::completion::CompletionLedger::DetachedDraw> record;
    };

    const auto deferredOf = [](const guest::NativeDrawSubmission& submission)
    {
        return static_cast<const Deferred*>(submission.deferral.get());
    };
    dispatch.sequenced = sequenced;
    if (sequenced)
    {
        dispatch.defer = [frames, ledger](const guest::NativeDrawSubmission& submission) -> std::shared_ptr<const void>
        {
            auto       deferred = std::make_shared<Deferred>();
            const auto view     = [](std::uint64_t address, std::uint64_t size, bool physical)
            {
                return gpu::guest_d3d::ViewGuestMemory(address, size, physical);
            };
            if (!frames->ReadTemplates().Capture(submission, view, deferred->snapshot))
                return nullptr;
            deferred->record = ledger->BeginDetachedDraw(submission.hook, submission.caller);
            return deferred;
        };
        dispatch.abandoned = [ledger, deferredOf](const guest::NativeDrawSubmission& submission)
        {
            if (const auto* deferred = deferredOf(submission); deferred && deferred->record)
                ledger->AbandonDraw(*deferred->record);
        };
    }
    // A held direct lowerer root opens its ledger draw at its commit; one never committed is recorded
    // where its refusal arrives (FinishDraw without a begin).
    dispatch.began = [frames, ledger, sequenced, deferredOf](const guest::NativeDrawSubmission& submission)
    {
        const auto* deferred = deferredOf(submission);
        if (!sequenced)
            frames->Began(submission);
        else
            frames->BeganSequenced(submission, deferred ? &deferred->snapshot : nullptr);
        if (!deferred && !guest::NativeDrawDefersToCommit(submission.hook, submission.caller))
            guest::BeginDrawLedger(*ledger, submission.hook, submission.caller);
    };
    dispatch.committed = [frames, ledger](const guest::NativeDrawSubmission& submission)
    {
        frames->Committed(submission);
        ledger->BeginDraw(submission.hook, submission.caller);
    };
    const auto record = [frames, ledger, video, rejections](const guest::NativeDrawSubmission& submission, std::optional<guest::NativeDrawReason> verdict, const std::optional<gpu::completion::CompletionLedger::DetachedDraw>& detached, bool readsGuest = true)
    {
        std::string refusal;
        const auto  mark = frames->Recorded(submission, verdict, &refusal);
        if (detached)
            ledger->FinishDraw(*detached, mark, submission.hook, submission.caller, verdict, refusal);
        else
            ledger->FinishDraw(mark, submission.hook, submission.caller, verdict, refusal);
        if (!verdict)
            return;
        {
            std::lock_guard lock(rejections->mutex);
            const auto      service = video.lock();
            const auto      ring    = service ? service->RingGeneration() : 0;
            if (ring != rejections->ring)
            {
                rejections->ring   = ring;
                rejections->logged = 0;
            }
            if (rejections->logged >= kLoggedRejections)
                return;
            ++rejections->logged;
        }
        REXLOG_WARN("Native draws: rejected {}: {} refusal={}",
                    guest::NativeDrawReasonName(*verdict),
                    guest::DescribeNativeDrawSubmission(submission, readsGuest ? guest::ReadMemory(gpu::guest_d3d::ReadGuestMemory) : guest::ReadMemory{}),
                    refusal.empty() ? std::string("none") : refusal);
    };
    dispatch.recorded = [record, deferredOf](const guest::NativeDrawSubmission& submission, std::optional<guest::NativeDrawReason> verdict)
    {
        const auto* deferred = deferredOf(submission);
        record(submission, verdict, deferred ? deferred->record : std::nullopt);
    };
    dispatch.splitWorker            = NativeDrawSplitWorker();
    dispatch.hitConstantDelta       = REXCVAR_GET(native_hit_constant_delta);
    dispatch.hitConstantDeltaVerify = static_cast<std::uint32_t>(std::max(0, REXCVAR_GET(native_hit_constant_delta_verify)));
    dispatch.shadowRecord           = REXCVAR_GET(native_shadow_record);
    dispatch.shadowRecordVerify     = REXCVAR_GET(native_shadow_record_verify);
    dispatch.shadowWorker           = REXCVAR_GET(native_shadow_worker);
    if (dispatch.shadowWorker)
        dispatch.shadowIdentify = gpu::guest_d3d::SceneCorpusIdentifyRepeat;

    dispatch.sequencerSpinMicroseconds = static_cast<std::uint32_t>(std::clamp<std::int32_t>(REXCVAR_GET(native_draw_worker_spin_us), 0, 1000));
    dispatch.drainStats                = REXCVAR_GET(native_draw_drain_stats);
#if REREVVED_DEVELOPER
    dispatch.drainCensus = REXCVAR_GET(native_drain_census) && REXCVAR_GET(native_frame_timing);
    if (dispatch.drainCensus)
        gpu::guest_d3d::EnableDrainCensus(true);
#endif

    gpu::guest_d3d::SetNativeDrawPageProofHosts(REXCVAR_GET(native_guest_page_proof_hosts));
    dispatch.devicePin             = REXCVAR_GET(native_guest_device_pin);
    dispatch.dirtyClearBlock       = REXCVAR_GET(native_dirty_clear_block);
    dispatch.dirtyClearBlockVerify = static_cast<std::uint32_t>(std::max(0, REXCVAR_GET(native_dirty_clear_block_verify)));
#if REREVVED_DEVELOPER && defined(_WIN32)
    dispatch.sequencerStarted = []
    {
        SetThreadDescription(GetCurrentThread(), L"NativeDrawWorker");
    };
    dispatch.prepareWorkerStarted = []
    {
        SetThreadDescription(GetCurrentThread(), L"NativeDrawPrepare");
    };
#endif
    dispatch.hitBegan = [frames](const guest::NativeDrawSubmission& submission, guest::NativeDrawHit& hit)
    {
        frames->BeganHit(submission, hit);
    };
    dispatch.hitRecorded = [record](const guest::NativeDrawSubmission& submission, guest::NativeDrawHit& hit, std::optional<guest::NativeDrawReason> verdict)
    {
        gpu::guest_d3d::RecordNativeDrawHit(submission, hit, verdict, record);
    };
    if ((REXCVAR_GET(native_draw_drain_help) || REXCVAR_GET(native_draw_prepare_worker)) && REXCVAR_GET(native_hit_direct_admit))
    {
        dispatch.drainHelp     = REXCVAR_GET(native_draw_drain_help);
        dispatch.prepareWorker = REXCVAR_GET(native_draw_prepare_worker);
        dispatch.hitJoin       = [frames](guest::NativeDrawHit& hit, guest::NativeDrawHitPrepared& prepared)
        {
            frames->JoinHit(hit, prepared);
        };
        dispatch.hitPrepare = [frames](const guest::NativeDrawHit& hit, const guest::NativeDrawHitPrepared& prepared, guest::NativeDrawHitResult& out)
        {
            frames->PrepareHit(hit, prepared, out);
        };
    }
    dispatch.hitAbandoned = [ledger](const guest::NativeDrawSubmission&, guest::NativeDrawHit& hit)
    {
        if (hit.ledger.open)
            ledger->AbandonDraw({ hit.ledger.span, hit.ledger.index });
    };
    dispatch.failed = [](const gpu::guest_d3d::NativeDrawFailure&)
    {
    };
    nativeDraws = std::make_unique<gpu::guest_d3d::NativeDrawDispatcher>(std::move(dispatch));
    if (!gpu::guest_d3d::InstallNativeDrawDispatcher(*nativeDraws))
    {
        REXLOG_ERROR("Native draw dispatcher could not be installed: another dispatcher is active");
        nativeDraws.reset();
        nativeSceneLane.reset();
        return false;
    }
    if (nativeSceneLane && NativeDrawSplitWorker() && REXCVAR_GET(native_hit_direct_admit) && REXCVAR_GET(native_hit_constant_delta) &&
        REXCVAR_GET(native_dirty_clear_block) && REXCVAR_GET(native_ledger_draw_slot))
    {
        nativeSceneLane->ledger = ledger.get();
        guest::PublishSceneLane(*nativeDraws, nativeSceneLane.get());
        REXLOG_INFO("Native scene lane: on");
    }
    else
        nativeSceneLane.reset();
    return true;
}

bool App::removeNativeDraws()
{
    gpu::guest_d3d::PublishGuestShaderPack({});
    // Before the dispatcher goes, so no new root takes the lane's parts.
    const bool laneOn = gpu::guest_d3d::SceneLaneEnabled();
    if (nativeDraws)
        gpu::guest_d3d::PublishSceneLane(*nativeDraws, nullptr);
    if (!nativeDraws)
    {
        nativeSceneLane.reset();
        return true;
    }
    if (gpu::guest_d3d::RemoveNativeDrawDispatcher(gpu::kVblankJoinTimeout))
    {
        nativeDraws.reset();
        nativeSceneLane.reset();
        if (REREVVED_DEVELOPER || (nativeLog && nativeLog->performance.Detailed()))
        {
            if (laneOn)
                REXLOG_INFO("Native scene lane: final{}", gpu::guest_d3d::FormatSceneLaneCounts(gpu::guest_d3d::SnapshotSceneLaneCounts()));
            logDrawProfile("final");
        }
        return true;
    }
    // A hook may still hold it; the dispatcher and the lane's parts must outlive that hook.
    REXLOG_ERROR("Native draw dispatcher withdrawal timed out; it is retained until process exit");
    (void)nativeDraws.release();
    (void)nativeSceneLane.release();
    return false;
}

void App::closeNativeCompletion()
{
    if (guestVideo)
        guestVideo->BeginCompletionClose();
    if (nativeCompletion)
        nativeCompletion->Close();
}

// Draw hooks, the ledger and the VdSwap delegate reach the assembler and its source; without a
// proved withdrawal both are retained until process exit.
void App::releaseNativeFrames(bool destroy)
{
    if (!destroy)
    {
        if (nativeWriteWatch)
            (void)new std::shared_ptr<void>(nativeWriteWatch);
        if (nativeFrames)
            (void)new std::shared_ptr<gpu::guest_d3d::NativeFrameAssembler>(nativeFrames);
        if (nativeCompletion)
            (void)new std::shared_ptr<gpu::D3D12CompletionSource>(nativeCompletion);
    }
    nativeWriteWatch.reset();
    nativeFrames.reset();
    nativeCompletion.reset();
}

void App::hardExitAfterMissedVblankJoin()
{
    // Runtime teardown would free state a running vblank thread still uses, so exit the way the SDK
    // exits after closing a title.
#if defined(_WIN32)
    if (nativePresentation)
        nativePresentation->FlushTrace();
#if REREVVED_DEVELOPER
    {
        std::string cadenceError;
        if (!gpu::CloseNativeCadenceTrace(cadenceError))
            REXLOG_ERROR("Native cadence trace close failed: {}", cadenceError);
    }
    {
        std::string effectError;
        if (!gpu::guest_d3d::CloseDrawEffectProbe(effectError))
            REXLOG_ERROR("Native draw effect probe close failed: {}", effectError);
    }
#endif
#endif
    REXLOG_ERROR("Native vblank thread missed its join; hard-exiting before Runtime teardown");
    rerevved::StopPresence();
    rerevved::lobby_content_watch::Stop();
    rex::FlushLogging();
    std::_Exit(0);
}

void App::stopGuestVideoProducers()
{
    if (!guestVideo)
        return;
    const auto timeout = nativeDrain ? gpu::VblankJoinTimeout(std::chrono::steady_clock::now(), nativeDrain->deadline.Expiry()) : gpu::kVblankJoinTimeout;
    const bool stopped = guestVideo->StopProducers(timeout);
#if defined(_WIN32)
    if (nativePresentation)
        nativePresentation->Event("guest_video_stopped", 0, stopped ? 1 : 0);
#else
    (void)stopped;
#endif
}

void App::nativePresentationTick(gpu::PresentResult result)
{
#if defined(_WIN32)
    if (nativeClosing)
        return;
    using gpu::PresentOutcome;
    if (result.outcome == PresentOutcome::Failed || result.outcome == PresentOutcome::DeviceLost || result.outcome == PresentOutcome::Timeout)
    {
        REXLOG_ERROR("Native presentation failed: operation={} result={} code={}", result.operation, static_cast<unsigned>(result.outcome), result.nativeCode);
        if (!NativeScriptActive())
            rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, "Native presentation failed. See the log for details.");
        if (OnWindowCloseRequested())
            window()->RequestClose();
        return;
    }
#if REREVVED_DEVELOPER
    if (!REXCVAR_GET(native_present_script).empty())
    {
        if (result.newFrame)
            ++nativeScriptFrames;
        if (nativeScriptFrames == 1 && nativeScriptStage == 0)
        {
            nativeScriptStage = 1;
            nativePresentation->Event("script_resize");
            SetWindowPos(static_cast<HWND>(window()->GetNativeWindowHandle()), nullptr, 0, 0, 960, 640, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            requestNativeExtent();
            OnWindowFocusChanged(true);
        }
        else if (nativeScriptFrames == 2 && nativeScriptStage == 1)
        {
            nativeScriptStage = 2;
            nativePresentation->Event("script_minimize");
            OnWindowMinimized();
        }
        else if (nativeScriptStage == 2 && result.outcome == PresentOutcome::Suspended)
        {
            nativeScriptStage = 3;
            nativePresentation->Event("script_restore");
            OnWindowRestored();
        }
        else if (nativeScriptFrames >= 4 && nativeScriptStage == 3)
        {
            nativeScriptStage = 4;
            nativePresentation->Event("script_overlay_open");
            rex::ui::KeyEvent key(window(), SettingsOverlayKey(), 1, false, false, false, false, false);
            OnKeyDown(key);
        }
        else if (nativeScriptStage == 4 && result.overlayDraws)
        {
            nativeScriptStage       = 6;
            auto*             input = static_cast<rex::ui::WindowInputListener*>(imgui_drawer());
            rex::ui::KeyEvent key(window(), rex::ui::VirtualKey::kA, 1, false, false, false, false, false);
            input->OnKeyChar(key);
            const auto          wheel = imgui_drawer()->GetIO().MouseWheel;
            rex::ui::MouseEvent mouse(window(), rex::ui::MouseEvent::Button::kNone, 100, 100, 0, rex::ui::MouseEvent::kScrollPerDetent);
            input->OnMouseWheel(mouse);
            nativePresentation->Event("script_overlay_input", 0, (key.is_handled() ? 1 : 0) | (imgui_drawer()->GetIO().MouseWheel != wheel ? 2 : 0));
        }
        else if (nativeScriptStage == 6 && result.overlayDraws)
        {
            nativeScriptStage = 5;
            nativePresentation->Event("overlay_input_capture", 0, IsOverlayInputCaptured() ? 1 : 0);
            nativePresentation->Event("script_overlay_close");
            rex::ui::KeyEvent key(window(), SettingsOverlayKey(), 1, false, false, false, false, false);
            OnKeyDown(key);
        }
        else if (nativeScriptStage == 5 && result.overlaySequence && !result.overlayDraws && ++nativeScriptClearFrames == 3)
        {
            nativePresentation->Event("script_close");
            const auto handle = static_cast<HWND>(window()->GetNativeWindowHandle());
            PostMessageW(handle, WM_CLOSE, 0, 0);
            PostMessageW(handle, WM_CLOSE, 0, 0);
            return;
        }
    }
#endif
    if (auto* imgui = imgui_drawer())
    {
        auto*          drawer     = static_cast<gpu::NativeImmediateDrawer*>(immediate_drawer());
        const auto     previous   = nativeOverlays->Latest();
        const bool     hadOverlay = previous && !previous->batches.empty();
        const uint32_t width = window()->GetActualPhysicalWidth(), height = window()->GetActualPhysicalHeight();
        if (imgui->HasDialogs() && width && height && nativeOverlays->Ready())
        {
            rex::ui::AppUIDrawContext context(width, height);
            imgui->Draw(context);
            nativePresentation->RequestRepaint();
        }
        else if (hadOverlay)
        {
            drawer->Clear();
            nativePresentation->RequestRepaint();
        }
        if (nativeOverlays->Failed())
        {
            REXLOG_ERROR("Native overlay drawer failed");
            nativePresentation->Event("overlay_failed");
            if (!NativeScriptActive())
                rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, "Native presentation failed. See the log for details.");
            if (OnWindowCloseRequested())
                window()->RequestClose();
            return;
        }
    }
    nativePresentation->Advance();
#endif
}

void App::OnWindowMinimized()
{
#if defined(_WIN32)
    if (nativePresentation && !nativeClosing)
        nativePresentation->SetMinimized(true);
#endif
}

void App::OnWindowRestored()
{
#if defined(_WIN32)
    if (nativePresentation && !nativeClosing)
    {
        nativePresentation->SetMinimized(false);
        requestNativeExtent();
        nativePresentation->RequestRepaint();
    }
#endif
}

void App::OnDpiScaleChanged(float scale)
{
    (void)scale;
    requestNativeExtent();
}

void App::requestNativeExtent()
{
    if (rendererBackend == gpu::RendererBackend::Native && window())
        OnWindowPixelSizeChanged(window()->GetActualPhysicalWidth(), window()->GetActualPhysicalHeight());
}

void App::OnBeforeHardExit()
{
    if (nativeLog)
        nativeLog->Report();
    reportFinalOwnedState("hard_exit");
    reportCompareTotals();
#if REREVVED_DEVELOPER
    rerevved::gpu::guest_d3d::ReportCompletionProbe(true);
    rerevved::gpu::guest_d3d::ReportTilingRestore(true);
    rerevved::gpu::guest_d3d::ReportVsReadbackProbe(true);
    rerevved::gpu::guest_d3d::ReportVideoScalerStub(true);
    rerevved::gpu::guest_d3d::ReportVideoDisplayModeStub(true);
    rerevved::gpu::guest_d3d::ReportVideoImportStubs(true);
    writeNativePcSamples();
    writeMainThreadPcSamples();
    if (const auto memo = gpu::guest_d3d::SceneCorpusDrawMemoCounters(); memo.hits + memo.misses)
        REXLOG_INFO("Draw memo: hits={} misses={} stores={} evictions={} disqualified={} over_budget=0 verified={} mismatches={} first_sightings={}", memo.hits, memo.misses, memo.stores, memo.evictions, memo.disqualified, memo.verified, memo.mismatches, memo.firstSightings);
    logDrawFastPath();
#endif
#if defined(_WIN32)
    // No overlay teardown here: terminated guest threads may still poll input.
    if (runtime() && nativePresentation)
    {
        // A bounded close closed the source only after the guests stopped and the workers joined;
        // otherwise it stays, with its owners, until the process ends.
        if (!boundedClose)
            closeNativeCompletion();
        // Closing the presentation stream and producer needs the guests proved stopped: a straggler may
        // still submit to them, so a failed stop retains them.
        if (mayClosePresentation())
        {
            if (!nativeDrain)
                nativeDrain = nativePresentation->Close({}, sharedCloseDeadline());
            const bool finished = nativeDrain->result.wait_until(nativeDrain->deadline.Expiry()) == std::future_status::ready;
            recordPresentationDrain(finished && nativeDrain->result.get());
        }
        // The process exits without destructors, so buffered trace events are written now.
        nativePresentation->FlushTrace();
#if REREVVED_DEVELOPER
        {
            std::string cadenceError;
            if (!gpu::CloseNativeCadenceTrace(cadenceError))
                REXLOG_ERROR("Native cadence trace close failed: {}", cadenceError);
        }
        {
            std::string effectError;
            if (!gpu::guest_d3d::CloseDrawEffectProbe(effectError))
                REXLOG_ERROR("Native draw effect probe close failed: {}", effectError);
        }
#endif
    }
#endif
    [[maybe_unused]] const bool producersStopped = reportNativeExitProof();
#if REREVVED_DEVELOPER
    rerevved::gpu::guest_d3d::CloseOriginalResidueProbe();
    rerevved::gpu::guest_d3d::ReportOriginalResidueProbe(true);
    reportFinalOriginalCensus(producersStopped);
#endif
    reportFinalShadowRecord();
    reportFinalDrainStats();
#if REREVVED_DEVELOPER
    if (rerevved::gpu::guest_d3d::RingConsumeCvar())
        rerevved::gpu::guest_d3d::ReportRingConsume();
#endif
    // The SDK's Discord thread must be joined before the DLL detaches; the native close path reaches
    // here without OnShutdown. Repeated calls are no-ops.
    rerevved::StopPresence();
    rerevved::lobby_content_watch::Stop();
    rerevved::online_host::RelaunchIfRequested();
}

void App::OnKeyDown(rex::ui::KeyEvent& event)
{
    keyDownRepeat = event.prev_state();
    rex::ui::ProcessKeyEvent(event);
}

void App::takeScreenshot()
{
    auto*                 graphics  = runtime() ? runtime()->graphics_system() : nullptr;
    rex::ui::Presenter*   presenter = graphics ? graphics->presenter() : nullptr;
    rex::ui::RawImage     image;
    std::filesystem::path file;
    if (presenter && presenter->CaptureGuestOutput(image))
        file = rerevved::screenshots::Save(user_data_root(), image.width, image.height, image.stride, image.data);
    if (file.empty())
    {
        rex::ui::PostNotification("Screenshot failed", "The image could not be saved.", kScreenshotToast);
        return;
    }
    rex::ui::PostNotification("Screenshot saved", rex::path_to_utf8(file.filename()), kScreenshotToast);
}

} // namespace rerevved
