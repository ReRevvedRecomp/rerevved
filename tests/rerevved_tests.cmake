# The unified native test executable, its Catch2 discovery and the fast tier.
#
# Included from CMakeLists.txt under BUILD_TESTING with include() so the
# targets and test registrations keep that directory's scope. Catch2 and
# Catch.cmake are already available. The render and hook include files under
# tests/gpu add their sources to rerevved_tests with target_sources().

find_package(Threads REQUIRED)

# Production sources whose test seam (RULES_BUNDLE_TESTING) must not reach the
# title, so they compile once here, apart from the shared production definitions.
add_library(rerevved_test_variants OBJECT
    src/rules_bundle.cpp
    src/mod_script_rules.cpp
)
target_include_directories(rerevved_test_variants PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/api
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(rerevved_test_variants PRIVATE
    RULES_BUNDLE_TESTING
)
target_link_libraries(rerevved_test_variants PRIVATE rex::runtime Threads::Threads)
rexglue_apply_target_settings(rerevved_test_variants)

# The C header checks stay C translation units; C++ cases call their renamed
# check functions.
add_library(rerevved_test_c_headers OBJECT
    tests/building_wonder_effect_rules_c_header_test.c
    tests/nation_select_text_c_header_test.c
    tests/terrain_yield_rules_c_header_test.c
    tests/unique_era_abilities_c_header_test.c
    tests/unique_unit_rules_c_header_test.c
    tests/unit_catalog_api_c_header_test.c
    tests/unit_combat_rules_c_header_test.c
    tests/unit_effect_rules_c_header_test.c
    tests/unit_movement_rules_c_header_test.c
    tests/unit_production_cost_rules_c_header_test.c
)
target_include_directories(rerevved_test_c_headers PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/api
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

add_executable(rerevved_tests
    tests/support/test_main.cpp
    tests/support/helper_commands.cpp
    tests/support/rules_fixtures.cpp
    tests/support/allocation_harness.cpp
    tests/support/guest_import_doubles.cpp

    src/building_wonder_effect_rules.cpp
    src/ai_economy_settings.cpp
    src/custom_achievements.cpp
    src/ai_civilization_setup.cpp
    src/ai_economy_hooks.cpp
    src/discord_invites.cpp
    src/discord_presence_text.cpp
    src/display_aspect.cpp
    src/city_founding_unit_rules.cpp
    src/naval_city_attack_rules.cpp
    src/shore_ship_attack_rules.cpp
    src/unit_stealth_rules.cpp
    src/naval_air_rank_rules.cpp
    src/naval_air_upgrade_rules.cpp
    src/building_veteran_rules.cpp
    src/building_veteran_hooks.cpp
    src/gotw_hooks.cpp
    src/game_language.cpp
    src/gotw_practice.cpp
    src/gotw_settings.cpp
    src/great_general_attachment.cpp
    src/gameplay_fixes.cpp
    src/gameplay_fixes_hooks.cpp
    src/always_at_war_hooks.cpp
    src/spy_mission_ai.cpp
    src/spy_mission_ai_hooks.cpp
    src/button_icons.cpp
    src/button_icons_hooks.cpp
    src/keybind_defaults.cpp
    src/keyboard_icons.cpp
    src/options_glyphs.cpp
    src/keybind_capture.cpp
    src/options_skin.cpp
    src/tab_bar_layout.cpp
    src/text_entry.cpp
    src/achievements_list.cpp
    src/achievement_icons.cpp
    src/maps_tab.cpp
    src/assets_list.cpp
    src/mods_list.cpp
    src/main_menu_logo_hooks.cpp
    src/intro_movie_hooks.cpp
    src/legal_screen_hooks.cpp
    src/version_label_hooks.cpp
    src/online_host_status.cpp
    src/pause_menu.cpp
    src/title_text.cpp
    src/main_menu_options.cpp
    src/options_modal.cpp
    src/native_settings.cpp
    src/native_settings_host.cpp
    src/retail_audio.cpp
    src/overlay_settings.cpp
    src/host_settings.cpp
    src/gameplay_session_settings.cpp
    src/gfx_movie_rows.cpp
    src/place_badges.cpp
    src/main_menu_logo_asset.cpp
    src/map_packs.cpp
    src/nation_select_text.cpp
    src/nation_select_text_hooks.cpp
    src/occ_hooks.cpp
    src/occ_settings.cpp
    src/portable_mode.cpp
    src/raging_barbarians_hooks.cpp
    src/civilization_bonus_rules.cpp
    src/custom_civilization_definition.cpp
    src/custom_civilization_figure.cpp
    src/custom_civilization_lobby.cpp
    src/custom_civilization_probe.cpp
    src/custom_civilization_probe_music.cpp
    src/raging_barbarians_settings.cpp
    src/screenshots.cpp
    src/capital_grace.cpp
    src/capital_grace_hooks.cpp
    src/capital_grace_special.cpp
    src/capital_grace_nuclear.cpp
    src/resource_identity_overrides.cpp
    src/resource_settings.cpp
    src/retail_dlc.cpp
    src/retail_ui_art.cpp
    src/rush_cost.cpp
    src/unit_sale_value.cpp
    src/unit_sale_hooks.cpp
    src/save_sidecar.cpp
    src/save_slots.cpp
    src/start_resources.cpp
    src/system_link_trace.cpp
    src/resync_record.cpp
    src/network_admission.cpp
    src/join_refusal_hooks.cpp
    src/human_limit_hooks.cpp
    src/lobby_content_watch.cpp
    src/host_mod_match.cpp
    src/terrain_yield_rules.cpp
    src/terrain_yield_rules_hooks.cpp
    src/unique_era_abilities.cpp
    src/unique_era_abilities_hooks.cpp
    src/unique_unit_rules.cpp
    src/unique_unit_rules_hooks.cpp
    src/unit_body_names.cpp
    src/crossbow_archer_unit.cpp
    src/unit_catalog_api.cpp
    src/unit_combat_rules.cpp
    src/unit_effect_rules.cpp
    src/unit_movement_rules.cpp
    src/unit_production_cost_rules.cpp
    src/unit_production_cost_rules_hooks.cpp
    src/xenos_frame_counter.cpp
    src/mesh_buffer_reuse_hooks.cpp

    tests/advisor_popups_test.cpp
    tests/ai_civilizations_test.cpp
    tests/ai_civilization_setup_test.cpp
    tests/human_limit_test.cpp
    tests/ai_economy_settings_test.cpp
    tests/custom_civilization_figure_test.cpp
    tests/custom_civilization_lobby_test.cpp
    tests/custom_civilization_probe_test.cpp
    tests/custom_achievements_test.cpp
    tests/ai_economy_hooks_test.cpp
    tests/barbarian_messages_test.cpp
    tests/building_wonder_effect_rules_test.cpp
    tests/bundled_mods_test.cpp
    tests/discord_invites_test.cpp
    tests/discord_presence_text_test.cpp
    tests/display_aspect_test.cpp
    tests/city_founding_unit_rules_test.cpp
    tests/naval_city_attack_rules_test.cpp
    tests/shore_ship_attack_rules_test.cpp
    tests/unit_stealth_rules_test.cpp
    tests/naval_air_rank_rules_test.cpp
    tests/naval_air_upgrade_rules_test.cpp
    tests/building_veteran_rules_test.cpp
    tests/civilization_bonus_rules_test.cpp
    tests/gameplay_fixes_test.cpp
    tests/apollo_discovery_test.cpp
    tests/backfill_government_test.cpp
    tests/silent_player_test.cpp
    tests/spy_mission_ai_test.cpp
    tests/button_icons_test.cpp
    tests/keyboard_icons_test.cpp
    tests/options_glyphs_test.cpp
    tests/keybind_capture_test.cpp
    tests/keybind_defaults_test.cpp
    tests/options_skin_test.cpp
    tests/tab_bar_layout_test.cpp
    tests/text_entry_test.cpp
    tests/achievements_list_test.cpp
    tests/achievement_icons_test.cpp
    tests/assets_list_test.cpp
    tests/maps_tab_test.cpp
    tests/mods_sections_test.cpp
    tests/mods_list_test.cpp
    tests/intro_movie_test.cpp
    tests/legal_screen_test.cpp
    tests/version_label_test.cpp
    tests/online_host_status_test.cpp
    tests/pause_menu_test.cpp
    tests/title_text_test.cpp
    tests/main_menu_options_test.cpp
    tests/options_modal_test.cpp
    tests/native_settings_test.cpp
    tests/overlay_row_lock_test.cpp
    tests/retail_audio_test.cpp
    tests/retail_dlc_test.cpp
    tests/game_language_test.cpp
    tests/gotw_practice_test.cpp
    tests/gotw_settings_test.cpp
    tests/great_general_attachment_test.cpp
    tests/host_settings_test.cpp
    tests/gameplay_session_settings_test.cpp
    tests/occ_hooks_test.cpp
    tests/helper_commands_test.cpp
    tests/network_pause_test.cpp
    tests/gfx_movie_rows_test.cpp
    tests/place_badges_test.cpp
    tests/main_menu_logo_asset_test.cpp
    tests/map_packs_test.cpp
    tests/mod_script_rules_test.cpp
    tests/nation_select_text_test.cpp
    tests/occ_settings_test.cpp
    tests/portable_mode_test.cpp
    tests/raging_barbarians_settings_test.cpp
    tests/screenshots_test.cpp
    tests/capital_grace_test.cpp
    tests/capital_grace_hooks_test.cpp
    tests/capital_grace_nuclear_test.cpp
    tests/capital_grace_type24_test.cpp
    tests/research_prompt_test.cpp
    tests/resource_identity_overrides_test.cpp
    tests/resource_settings_test.cpp
    tests/retail_ui_art_test.cpp
    tests/rules_bundle_test.cpp
    tests/resync_record_test.cpp
    tests/support_log_test.cpp
    tests/network_admission_test.cpp
    tests/lobby_content_watch_test.cpp
    tests/host_mod_match_test.cpp
    tests/rush_cost_test.cpp
    tests/unit_sale_value_test.cpp
    tests/save_sidecar_test.cpp
    tests/save_slots_test.cpp
    tests/start_resources_test.cpp
    tests/system_link_trace_test.cpp
    tests/terrain_yield_rules_test.cpp
    tests/unique_era_abilities_test.cpp
    tests/unique_unit_rules_test.cpp
    tests/archers_attack_ability_test.cpp
    tests/unit_body_names_test.cpp
    tests/crossbow_archer_unit_test.cpp
    tests/unit_catalog_api_test.cpp
    tests/unit_combat_rules_test.cpp
    tests/unit_effect_rules_test.cpp
    tests/unit_movement_rules_test.cpp
    tests/unit_production_cost_rules_test.cpp
    tests/xenos_frame_counter_test.cpp
    tests/mesh_buffer_reuse_test.cpp
)
target_include_directories(rerevved_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/api
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/support
)
target_link_libraries(rerevved_tests PRIVATE
    rerevved_test_variants
    rerevved_test_c_headers
    Catch2::Catch2
    rex::runtime
    Threads::Threads
)
rexglue_apply_target_settings(rerevved_tests)
target_compile_definitions(rerevved_tests PRIVATE UNIT_SALE_TESTING)
# The test sources that see a variant source's test seam compile with it too.
set_source_files_properties(
    tests/support/rules_fixtures.cpp
    tests/rules_bundle_test.cpp
    tests/mod_script_rules_test.cpp
    tests/civilization_bonus_rules_test.cpp
    PROPERTIES COMPILE_DEFINITIONS RULES_BUNDLE_TESTING)

target_compile_definitions(rerevved_tests PRIVATE
    REREVVED_CUSTOM_CIVILIZATIONS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/assets/custom-civilizations"
    REREVVED_PROBE_HOOKS_FILE="${CMAKE_CURRENT_SOURCE_DIR}/config/custom_civilization_probe_hooks.toml")
target_compile_definitions(rerevved_tests PRIVATE
    REREVVED_KEYBOARD_ICONS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/assets/button-icons/xelu-light")

# The bundled_mods case loads the mods that scripts/assemble_mods.py writes to
# its default output, with the same version the title reports to the SDK.
target_compile_definitions(rerevved_tests PRIVATE
    REREVVED_BUNDLED_MODS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/out/bundled-mods"
    REREVVED_TEST_GAME_VERSION="${PROJECT_VERSION}")

# One case per former CTest registration, named exactly as it was. Cases tagged
# [ctest] are the automatic ones; manual proofs and helper commands stay out of
# the selection. Discovery runs after linking, so the scheduling properties
# come from a TEST_INCLUDE_FILES script rather than from this configure step.
# Hidden [renderer-research] cases register only on request, through the same
# single discovery call, so they keep their scheduling tags and the label.
option(REREVVED_REGISTER_RESEARCH_TESTS
    "Register the hidden [renderer-research] cases with CTest" OFF)
if(REREVVED_REGISTER_RESEARCH_TESTS)
    set(REREVVED_TEST_SPEC "[ctest],[renderer-research]")
else()
    set(REREVVED_TEST_SPEC "[ctest]")
endif()
catch_discover_tests(rerevved_tests
    TEST_SPEC "${REREVVED_TEST_SPEC}"
    TEST_LIST REREVVED_DISCOVERED_TESTS
    ADD_TAGS_AS_LABELS
    DISCOVERY_MODE POST_BUILD
    WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
# Discovery files are named by a hash of the spec; hand the scheduling script
# the exact tests file of this configuration.
get_property(_rerevved_includes DIRECTORY PROPERTY TEST_INCLUDE_FILES)
foreach(_include IN LISTS _rerevved_includes)
    if(_include MATCHES "/rerevved_tests-[0-9a-f]+_include\\.cmake$")
        string(REGEX REPLACE "_include\\.cmake$" "_tests.cmake"
            _rerevved_discovery_file "${_include}")
    endif()
endforeach()
if(NOT _rerevved_discovery_file)
    message(FATAL_ERROR "catch_discover_tests registered no rerevved_tests include file")
endif()
file(CONFIGURE
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/rerevved_tests_properties.cmake"
    CONTENT "set(REREVVED_TEST_DISCOVERY_FILE [==[${_rerevved_discovery_file}]==])
include([==[${CMAKE_CURRENT_SOURCE_DIR}/tests/support/catch_apply_test_properties.cmake]==])
"
    NEWLINE_STYLE LF)
set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES
    "${CMAKE_CURRENT_BINARY_DIR}/rerevved_tests_properties.cmake")

# Local-fast tier: the cases tagged [local-fast], an explicit CPU-only,
# GPU-free list in the sources (never a name pattern). This target builds the
# unified binary, which carries every case; select the tier with
# `ctest -L local-fast`. It never depends on the title executable.
add_custom_target(rerevved_fast_tests)
add_dependencies(rerevved_fast_tests rerevved_tests)

add_test(NAME map_identity_script COMMAND ${CMAKE_COMMAND}
    -DSCRIPT=${CMAKE_CURRENT_SOURCE_DIR}/cmake/map_identity.cmake
    -DWORK=${CMAKE_CURRENT_BINARY_DIR}/map-identity-check
    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/map_identity_check.cmake)

# These unittest files are also discovered by scripts/verify.ps1, so a full
# local gate can exclude this label when verify runs on the same worktree.
add_test(NAME save_sidecar_contract COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/tests/test_save_sidecar_contract.py)
add_test(NAME resource_settings_contract COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/tests/test_resource_settings_contract.py)
add_test(NAME raging_barbarians_contract COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/tests/test_raging_barbarians_contract.py)
add_test(NAME capital_grace_contract COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/tests/test_capital_grace_contract.py)
add_test(NAME occ_contract COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/tests/test_occ_contract.py)
add_test(NAME gotw_contract COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/tests/test_gotw_contract.py)
add_test(NAME city_founding_unit_contract COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/tests/test_city_founding_unit_contract.py)
add_test(NAME naval_city_attack_contract COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/tests/test_naval_city_attack_contract.py)
add_test(NAME crossbow_archer_unit_contract COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/tests/test_crossbow_archer_unit_contract.py)
add_test(NAME shore_ship_attack_contract COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/tests/test_shore_ship_attack_contract.py)
add_test(NAME unit_stealth_contract COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/tests/test_unit_stealth_contract.py)
add_test(NAME naval_air_rank_contract COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/tests/test_naval_air_rank_contract.py)
add_test(NAME naval_air_upgrade_contract COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/tests/test_naval_air_upgrade_contract.py)
add_test(NAME building_veteran_contract COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/tests/test_building_veteran_contract.py)
add_test(NAME resync_record_contract COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/tests/test_resync_record_contract.py)
add_test(NAME network_admission_contract COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/tests/test_network_admission_contract.py)
add_test(NAME leaf_setter_bodies COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/tests/test_leaf_setter_bodies.py)
foreach(_python_contract IN ITEMS
    save_sidecar_contract resource_settings_contract raging_barbarians_contract capital_grace_contract
    occ_contract gotw_contract city_founding_unit_contract naval_city_attack_contract
    crossbow_archer_unit_contract shore_ship_attack_contract unit_stealth_contract naval_air_rank_contract naval_air_upgrade_contract
    building_veteran_contract resync_record_contract network_admission_contract leaf_setter_bodies)
    set_property(TEST ${_python_contract} APPEND PROPERTY LABELS python-contract)
endforeach()
