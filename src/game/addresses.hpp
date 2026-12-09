#pragma once

#include <cstddef>
#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include <Windows.h>

namespace game {
    // watch_dogs.exe is only a launcher; all game code lives in this DLL, which the
    // exe imports statically, so it is loaded (and VMProtect has unpacked it)
    // before Ultimate ASI Loader loads this plugin.
    inline constexpr std::string_view exe_name    = "watch_dogs.exe";
    inline constexpr const wchar_t   *module_name = L"Disrupt_b64.dll";

    inline auto module() -> HMODULE {
        return GetModuleHandleW(module_name);
    }

    inline bool engine_matches(DWORD timestamp, DWORD image_size) {
        const auto *base = reinterpret_cast<const std::byte *>(module());
        if (!base) {
            return false;
        }
        const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
        const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
        return nt->FileHeader.TimeDateStamp == timestamp && nt->OptionalHeader.SizeOfImage == image_size;
    }

    inline bool is_asia_106329() { return engine_matches(0x543589C5, 0x7EE1000); }
    inline bool is_vmpless() {
        static const bool matched = engine_matches(0x5BE5AA1A, 0x4ED6000);
        return matched;
    }

    struct Addresses {
        // Camera update (sub_7FFBFDF30D60), right after it builds a perspective
        // projection with sub_7FFBFDF128D0: rax = the projection, rbx = camera.
        std::optional<std::uintptr_t> camera_projection_built;
        // Renderer camera setup (sub_7FFBFDE83E40). Builds frame-local scene
        // cameras and their history from the gameplay camera components.
        std::optional<std::uintptr_t> scene_camera_setup;
        // Second camera construction within setup: rdx is the scene camera.
        // The first construction is the unscaled FireUi camera (+2000 copy).
        std::optional<std::uintptr_t> scene_camera_build;
        std::optional<std::uintptr_t> msaa_mode, resolve_stage, resolve_job, txaa_params;
        // CDriverGame update: JNZ past the automatic pause-menu request after
        // comparing the window-active byte at +1C1h with zero (bpl).
        std::optional<std::uintptr_t> focus_loss_pause;
        // CInputDriverMouseImpl update (sub_7FFBFD941AD0).
        std::optional<std::uintptr_t> mouse_driver_update;
        // CInputDriverGamepadImpl two-motor vibration (sub_7FFBFD931B80), the XInputSetState caller.
        std::optional<std::uintptr_t> pad_set_vibration;
        // Mesh-cloth solver entry and its type-0 pose reconstruction call.
        // Secondary-motion setup: MULSS xmm1,[1/30], with actual frame dt in xmm8.
        std::optional<std::uintptr_t> cloth_step, cloth_pose_call, secondary_motion_compensation;
        // Locomotion update (sub_7FFBFEF099C0(this, dt)) entry, and its sprint
        // side push just before it is added to the mover's extra displacement.
        std::optional<std::uintptr_t> locomotion_update, sprint_side_offset;
        // GPU rain frame time (sub_7FFBFDE46420(rain, time scale power, drawing)).
        // GPU rain draw (sub_7FFBFDE69AA0), after it adds its constants to the draw item:
        // rax = item, rdi = rain, r12 = render context, [rbp+A8h] = draw job.
        std::optional<std::uintptr_t> rain_draw_constants;
        // Rain splash draw (sub_7FFBFDD2A700), after it advances: rdi = splashes.
        std::optional<std::uintptr_t> rain_frame_time, rain_splashes_advanced;
        // Its caller's COMISS of the scaled frame time (xmm0) with 10 ms.
        std::optional<std::uintptr_t> rain_splash_gate;
        // Wet surface ripple update (sub_7FFBFDE05440), after it reads the frame time:
        // rbx = ripples, xmm0 = frame time, dil (r13b on Asia) = animated ripples enabled.
        std::optional<std::uintptr_t> rain_ripple_time;
        std::optional<std::uintptr_t> fire_interval_gate, shot_completed, held_fire_call;
        // CDriverGame update entry; game-thread hotkey and progression work.
        std::optional<std::uintptr_t> gameplay_update;
        // UDP receive completion, before loading the completed byte count.
        std::optional<std::uintptr_t> udp_receive_complete;
        // CPortalAvailabilityService's reasons check (SHEV RVA 1F4EE50), the
        // invasion victim check (22DB20) and the phone message popup (E68AD0).
        std::optional<std::uintptr_t> portal_availability, invasion_victim, phone_message;
        // Reward list execution: edx = event type, r8 = list (SHEV RVA 1425260).
        std::optional<std::uintptr_t> reward_list_event;
        // GetLocalPlayer reference helper's call to the context getter; native
        // entity-ID/string access-ID implementations used by the Lua bindings.
        std::optional<std::uintptr_t> local_player_context_call, add_access_id, has_access_id;
        // Optional offline online rewards: RIP-relative singleton loads, native
        // reward/achievement paths, and the six-perk eligibility branch only.
        std::optional<std::uintptr_t> reward_session_state, reward_is_multiplayer;
        std::optional<std::uintptr_t> reward_player_progression, notoriety_perks_refresh;
        std::optional<std::uintptr_t> notoriety_perk_eligibility, execute_reward_list;
        std::optional<std::uintptr_t> player_awards_service, award_achievement, tracking_stat;
        std::optional<std::uintptr_t> reward_node_state, progression_tree_clear;
        std::optional<std::uintptr_t> notoriety_ui_bar, notoriety_ui_detail;
        // Native entity-ID inventory/GPS bindings used by optional tower travel.
        std::optional<std::uintptr_t> entity_reference, inventory_item_count;
        std::optional<std::uintptr_t> map_point_event, map_marker_popup;
        // CPDAProfilerApplication initialization, just after storing the
        // validated SProfilerGlobalSettings pointer (RBX) at +0xD8.
        std::optional<std::uintptr_t> profiler_settings_loaded;
        // Central reputation incident handler, after loading the native delta
        // into ESI; R12 is the SReputationProperties resource.
        std::optional<std::uintptr_t> reputation_incident_delta;
        // WatchDogsFix's display/FOV/HUD sites. The camera FOV is adjusted
        // before projection construction; DLAA jitter is applied afterward.
        std::optional<std::uintptr_t> active_resolution, camera_fov, phone_fov;
        std::optional<std::uintptr_t> interaction_fov, weapon_wheel_position, weapon_wheel_fov;
        std::optional<std::uintptr_t> minimap_icon_scale, minimap_position;
        // lnx00/game-patches: mouse acceleration, camera delta clamp and
        // driving deadzone branches; magnetic-aim target-list preparation.
        std::optional<std::uintptr_t> mouse_acceleration_call, camera_input_clamp;
        std::optional<std::uintptr_t> driving_mouse_deadzone, prepare_aim_assist_targets;
        // Streamed texture mip upload (sub_7FFBFDF8C7C0) and its staging
        // texture pool acquire (sub_7FFBFDF892C0).
        std::optional<std::uintptr_t> texture_mip_upload, staging_acquire;
        // CFireUiManagerImpl: show or hide the "Mouse_Cursor" clip
        // (sub_7FFBFD89A560, called by the manager update every frame) and read
        // its position (sub_7FFBFD89A5D0). Fire UI runtime input dispatch
        // (sub_7FFBFFDB6880): mouse events with integer stage coordinates.
        std::optional<std::uintptr_t> ui_cursor_set_visible, ui_cursor_get_position;
        std::optional<std::uintptr_t> ui_mouse_event;
        // Main loop's call handing the simulated frame to the renderer, and the
        // D3D11 layer's begin-pass (binds and clears a pass's targets).
        std::optional<std::uintptr_t> frame_kick_call, pass_begin;
        // Audio options page loading its volumes: RCX the sound profile, RBX the
        // page (VMPLESS: [RSP+20h] and [RSP+60h]).
        std::optional<std::uintptr_t> audio_options_load;
        // Weapon slide blowback (from NexusTools): the per-frame blowback update
        // (sub_7FFBFE4C1430(component, dt)), its call that writes the slide bone
        // (sub_7FFBFDDAADC0(skeleton, bone, translation)), the bone model-space
        // resolve (sub_7FFBFE945140(pose, bone)), the player weapon holder update
        // (sub_7FFBFEE4D930(holder)), and the weapon's clip ammo and fire mode
        // getters (sub_7FFBFE3977A0 / sub_7FFBFE28D1D0(weapon)).
        std::optional<std::uintptr_t> blowback_update, blowback_bone_call, bone_resolve,
            weapon_holder_update, weapon_clip_ammo, weapon_fire_mode;
        // Pause menu (from NexusTools): opening it (sub_7FFBFE3E6860(menu)), the
        // audio state switch (sub_7FFBFD640480(audio, on, persist, state, force))
        // and a `mov rcx, [audio manager]` that names the audio manager global.
        std::optional<std::uintptr_t> pause_menu_open, audio_state_set, audio_manager_ref;
    };

    struct ScanEntry {
        std::string_view              name;
        std::optional<std::uintptr_t> Addresses::*field;
        std::ptrdiff_t                            offset {};
        std::string_view                          bytes;
        std::string_view                          asia_bytes {};
        std::string_view                          vmpless_bytes {};
        std::ptrdiff_t                            vmpless_offset {};
        bool                                      follow_call {};
    };

    inline constexpr auto scan_entries = std::to_array<ScanEntry>({
        {.name  = "MSAA_MODE",
         .field = &Addresses::msaa_mode,
         .bytes =
             "8B 89 54 0D 00 00 E9 ? ? ? ? CC CC CC CC CC CC CC CC CC CC CC CC CC CC CC CC CC CC CC CC CC 8B 81"},
        {.name  = "RESOLVE_STAGE",
         .field = &Addresses::resolve_stage,
         .bytes = "48 83 EC 58 80 7A ? ? 4C 8B D2",
         .asia_bytes = "48 83 EC 68 80 7A 0A 00 4C 8B D1 75 0A 80 7A 09 00"},
        {.name  = "RESOLVE_JOB",
         .field = &Addresses::resolve_job,
         .bytes = "48 89 6C 24 ? 57 41 54 41 55 41 56 41 57 48 83 EC 50 44 0F B6 A4 24"},
        {.name  = "TXAA_PARAMS",
         .field = &Addresses::txaa_params,
         .bytes = "40 53 48 83 EC 20 48 8B D9 44 89 41",
         .asia_bytes = "41 BA 01 00 00 00 44 89 41 04 44 89 51 08 84 D2 74 19 48 8B 81 B0 00 00 00"},
        {.name  = "SCENE_CAMERA_BUILD",
         .field = &Addresses::scene_camera_build,
         .bytes = "E8 ? ? ? ? 41 80 7C 24 4C 00 74 ? 49 8B 45 18 83 B8 A0 00 00 00 00"},
        {.name  = "SCENE_CAMERA_SETUP",
         .field = &Addresses::scene_camera_setup,
         .bytes =
             "48 8B C4 55 53 56 57 41 54 41 55 41 56 41 57 48 8D A8 ? ? ? ? 48 81 EC 18 09 00 00"},
        // movaps xmm1, xmm0; call proj; comiss xmm9, xmm8; lea rsi, [rbx+0E0h]; movaps xmm0, [rax]
        {.name   = "CAMERA_PROJECTION_BUILT",
         .field  = &Addresses::camera_projection_built,
         .offset = 0x08,
         .bytes  = "0F 28 C8 E8 ? ? ? ? 45 0F 2F C8 48 8D B3 E0 00 00 00 0F 28 00"},
        {.name   = "FOCUS_LOSS_PAUSE",
         .field  = &Addresses::focus_loss_pause,
         .offset = 0x14,
         .bytes = "40 38 ? C2 01 00 00 0F 84 ? ? ? ? 40 38 ? C1 01 00 00 0F 85 ? ? ? ? 48 8B 0D",
         .vmpless_bytes = "0F B6 80 C2 01 00 00 85 C0 0F 84 ? ? ? ? 48 8B 84 24 A0 01 00 00 0F B6 80 C1 01 00 00 85 C0 0F 85 ? ? ? ?",
         .vmpless_offset = 32},
        {.name  = "MOUSE_DRIVER_UPDATE",
         .field = &Addresses::mouse_driver_update,
         .bytes = "40 55 57 41 54 48 8D AC 24 70 E8 FF FF B8 90 18 00 00 E8 ? ? ? ? 48 2B E0 80 79 50 00 4C 8B E2 48 8B F9"},
        {.name  = "PAD_SET_VIBRATION",
         .field = &Addresses::pad_set_vibration,
         .bytes = "40 53 48 83 EC 20 33 C0 48 8D 91 B4 01 00 00 48 8B D9 89 02 38 41 1C"},
        {.name  = "CLOTH_STEP",
         .field = &Addresses::cloth_step,
         .bytes =
             "48 89 6C 24 20 56 57 41 56 48 83 EC 40 0F 29 74 24 30 0F 57 F6 4D 8B F1 0F 2E B2 30 01 00 00"},
        {.name   = "CLOTH_POSE_CALL",
         .field  = &Addresses::cloth_pose_call,
         .offset = 6,
         .bytes =
             "48 8B D6 48 8B CF E8 ? ? ? ? 48 8B D6 48 8B CF E8 ? ? ? ? 48 8B D5 48 8B CF E8 ? ? ? ?"},
        {.name   = "SECONDARY_MOTION_COMPENSATION",
         .field  = &Addresses::secondary_motion_compensation,
         .offset = 0x1A,
         .bytes =
             "48 8B 05 ? ? ? ? F2 0F 5A 40 70 0F 28 C8 F3 0F 58 05 ? ? ? ? 0F 2F C6 F3 0F 59 0D ? ? ? ?"},
        {.name  = "RAIN_FRAME_TIME",
         .field = &Addresses::rain_frame_time,
         .bytes =
             "48 83 EC 38 48 8B 41 10 0F 29 74 24 20 0F 28 C1 F3 0F 10 B0 80 06 00 00 F3 0F 10 90 88 06 00 00 F3 0F 5C B0 84 06 00 00"},
        {.name   = "RAIN_DRAW_CONSTANTS",
         .field  = &Addresses::rain_draw_constants,
         .offset = 0x23,
         .bytes =
             "4C 89 74 C8 28 FF 80 C8 00 00 00 8B 90 C8 00 00 00 48 8B 8D B8 00 00 00 48 89 4C D0 28 FF 80 C8 00 00 00 48 8B 8F 08 01 00 00 48 0B 8F F8 00 00 00"},
        {.name   = "RAIN_SPLASHES_ADVANCED",
         .field  = &Addresses::rain_splashes_advanced,
         .offset = 0x1B,
         .bytes =
             "39 77 20 76 16 48 8B CE 48 8B 47 18 FF C6 48 83 C1 20 FF 44 01 E0 3B 77 20 72 ED F3 0F 10 05"},
        {.name   = "RAIN_SPLASH_GATE",
         .field  = &Addresses::rain_splash_gate,
         .offset = 0x18,
         .bytes =
             "F3 0F 10 81 80 06 00 00 F3 0F 5C 81 84 06 00 00 F3 0F 59 81 88 06 00 00 0F 2F 05 ? ? ? ? 76 27"},
        {.name   = "RAIN_RIPPLE_TIME",
         .field  = &Addresses::rain_ripple_time,
         .offset = 0x18,
         .bytes =
             "41 83 B8 40 0B 00 00 00 40 0F 95 C7 40 88 BD 00 01 00 00 E8 ? ? ? ? 33 F6 44 0F 28 C0 40 84 FF 75 29",
         .asia_bytes =
             "41 83 B8 40 0B 00 00 00 41 0F 95 C5 44 88 AD 80 00 00 00 E8 ? ? ? ? 33 FF 0F 28 F8 45 84 ED 75 28"},
        {.name = "FIRE_INTERVAL_GATE", .field = &Addresses::fire_interval_gate,
         .offset = 4, .bytes = "44 0F 28 D0 44 0F 2F 53 34 0F 87 ? ? ? ? 44 0F 29 8C 24 A0 01 00 00",
         .vmpless_bytes = "F3 0F 10 84 24 3C 02 00 00 0F 2F 44 24 5C 72 ? 48 8B 84 24 C0 04 00 00 0F 57 C0 0F 2F 40 38",
         .vmpless_offset = 9},
        {.name = "SHOT_COMPLETED", .field = &Addresses::shot_completed,
         .offset = 3, .bytes = "FF 43 40 C7 43 34 00 00 00 00 C6 83 9E 00 00 00 01",
         .vmpless_bytes = "0F 57 C0 F3 0F 11 40 34 48 8B 84 24 C0 04 00 00 C6 80 9E 00 00 00 01",
         .vmpless_offset = 3},
        {.name = "HELD_FIRE_CALL", .field = &Addresses::held_fire_call,
         .offset = 11, .bytes = "45 33 C9 48 8B CF 44 89 7C 24 20 E8 ? ? ? ? EB 08 48 8B CF E8",
         .vmpless_bytes = "45 33 C9 4C 8D 44 24 50 48 8D 54 24 38 48 8B 8C 24 10 05 00 00 E8 ? ? ? ? EB 0D",
         .vmpless_offset = 21},
        {.name  = "LOCOMOTION_UPDATE",
         .field = &Addresses::locomotion_update,
         .bytes =
             "48 8B C4 55 53 56 57 41 54 41 55 41 56 41 57 48 8D 68 A1 48 81 EC D8 00 00 00 0F 29 70 A8 0F 29 78 98 44 0F 29 40 88 F3 44 0F 10 05 ? ? ? ? 45 33 FF 48 8B F9",
         .vmpless_bytes = "F3 0F 11 4C 24 10 48 89 4C 24 08 48 81 EC 68 0C 00 00 F3 0F 10 84 24 78 0C 00 00"},
        // mov rbx,[rdi+1F8h] (mover) ... test rbx,rbx; jz; at movss xmm1,[...] before the *0.5.
        {.name   = "SPRINT_SIDE_OFFSET",
         .field  = &Addresses::sprint_side_offset,
         .offset = 0x3F,
         .bytes =
             "48 8B 9F F8 01 00 00 F3 44 0F 10 25 ? ? ? ? F3 44 0F 59 F0 F3 0F 10 45 ? F3 41 0F 59 FE F3 45 0F 59 CE F3 41 0F 59 F6 F3 0F 59 F8 F3 44 0F 59 C8 F3 0F 59 F0 48 85 DB 0F 84 ? ? ? ? F3 0F 10 0D",
         .vmpless_bytes = "F3 0F 10 0D ? ? ? ? 48 8D 8C 24 28 01 00 00 E8 ? ? ? ? 48 8D 84 24 C4 02 00 00",
         .vmpless_offset = 16},
        {.name  = "GAMEPLAY_UPDATE",
         .field = &Addresses::gameplay_update,
         .bytes =
             "40 55 48 83 EC 40 48 8B 05 ? ? ? ? 33 ED 0F 29 74 24 20 48 89 5C 24 60 48 8B D9 40 38 68 68",
         .asia_bytes = "40 56 48 83 EC 30 48 8B 05 ? ? ? ? 33 F6 0F 29 74 24 20 48 89 5C 24 50 48 8B D9 40 38 70 68",
         .vmpless_bytes = "48 89 4C 24 08 48 81 EC 98 01 00 00 48 8B 05 ? ? ? ? 48 89 44 24 58 48 8B 44 24 58"},
        {.name   = "UDP_RECEIVE_COMPLETE",
         .field  = &Addresses::udp_receive_complete,
         .offset = 7,
         .bytes  = "48 8B 83 A8 00 00 00 8B 48 0C 85 FF 75 03 89 4E 18 8B 03 85 C0 74 05 83 F8 01"},
        {.name  = "PORTAL_AVAILABILITY",
         .field = &Addresses::portal_availability,
         .bytes =
             "40 53 55 56 57 41 54 48 83 EC 70 44 8B A4 24 C0 00 00 00 49 8B F1 49 8B E8 41 8B C4 48 8B DA 48 8B F9 24 21 3C 01",
         .vmpless_bytes = "4C 89 4C 24 20 4C 89 44 24 18 48 89 54 24 10 48 89 4C 24 08 48 81 EC 58 01 00 00 8B 84 24 80 01 00 00 83 E0 21 83 F8 01"},
        {.name  = "INVASION_VICTIM",
         .field = &Addresses::invasion_victim,
         .bytes = "48 83 EC 28 8B 41 2C 85 C0 74 0C 83 F8 08 74 07 32 C0 48 83 C4 28 C3 48 8B 0D"},
        // Up to the +E0h virtual call: a twin function calls +D0h instead.
        {.name  = "PHONE_MESSAGE",
         .field = &Addresses::phone_message,
         .bytes =
             "48 8B C4 48 89 58 08 48 89 68 10 48 89 70 18 57 48 81 EC B0 01 00 00 48 83 3D ? ? ? ? 00 48 8B 1D ? ? ? ? 0F 29 70 E8 0F 28 F2 41 0F B6 F9 48 8B F2 48 8B E9 75 07 33 C9 E8 ? ? ? ? 48 8D 15 ? ? ? ? 41 B0 01 48 8B CB E8 ? ? ? ? 48 8B D8 48 85 C0 0F 84 ? ? ? ? 48 8B 8C 24 E0 01 00 00 0F 28 DE 4C 8B C6 48 89 4C 24 28 48 8D 4C 24 40 48 8B D5 40 88 7C 24 20 E8 ? ? ? ? 4C 8B 1B 48 8D 54 24 40 48 8B CB 41 FF 93 E0",
         .vmpless_bytes = "44 88 4C 24 20 F3 0F 11 54 24 18 48 89 54 24 10 48 89 4C 24 08 48 81 EC 38 02 00 00 48 8B 05 ? ? ? ? 48 89 84 24 A8 01 00 00 B2 01 48 8B 8C 24 A8 01 00 00 E8 ? ? ? ? 48 89 44 24 30 48 83 7C 24 30 00 0F 84 9E 00 00 00 48 8B 84 24 60 02 00 00 48 89 44 24 28 0F B6 84 24 58 02 00 00 88 44 24 20 F3 0F 10 9C 24 50 02 00 00 4C 8B 84 24 48 02 00 00 48 8B 94 24 40 02 00 00 48 8D 4C 24 40 E8 ? ? ? ? 48 8B 44 24 30 48 8B 00 48 8D 54 24 40 48 8B 4C 24 30 FF 90 E0"},
        {.name   = "REWARD_LIST_EVENT",
         .field  = &Addresses::reward_list_event,
         .offset = 0x6D,
         .bytes  = "48 89 4C 24 08 53 48 83 EC 30 48 8B CA E8 ? ? ? ? 48 8B D8 48 85 C0 74 58",
         .vmpless_bytes = "48 89 54 24 10 48 89 4C 24 08 48 81 EC 88 00 00 00 48 8B 8C 24 98 00 00 00 E8 ? ? ? ? 48 89 44 24 48",
         .vmpless_offset = 0xAD,
         .follow_call    = true},
        {.name   = "LOCAL_PLAYER_CONTEXT_CALL",
         .field  = &Addresses::local_player_context_call,
         .offset = 9,
         .bytes =
             "40 53 48 83 EC 20 48 8B D9 E8 ? ? ? ? 48 85 C0 74 06 48 8B 48 28 EB 04 48 83 C9 FF E8 ? ? ? ? 48 89 03 FF 40 18 48 8B C3"},
        {.name  = "ADD_ACCESS_ID",
         .field = &Addresses::add_access_id,
         .bytes =
             "40 53 48 83 EC 20 48 89 6C 24 30 48 89 7C 24 40 48 8B EA E8 ? ? ? ? 48 8B D8 48 8B 78 08 FF 40 18 48 85 FF 74 7B",
         .vmpless_bytes = "48 89 54 24 10 48 89 4C 24 08 48 81 EC A8 00 00 00 48 8B 8C 24 B0 00 00 00 E8 ? ? ? ? 48 89 44 24 48 48 8B 44 24 48 48 89 44 24 20 48 8B 44 24 20 48 89 44 24 40 48 8B 44 24 40 8B 40 18 FF C0 48 8B 4C 24 40 89 41 18 48 8B 44 24 20 48 89 44 24 50 48 8B 44 24 50 48 8B 40 08 48 89 44 24 58 48 83 7C 24 58 00 74 0D C7 84 24 98 00 00 00 01 00 00 00 EB 0B C7 84 24 98 00 00 00 00 00 00 00 0F B6 84 24 98 00 00 00 85 C0 74 6E"},
        {.name  = "HAS_ACCESS_ID",
         .field = &Addresses::has_access_id,
         .bytes =
             "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 20 48 8B F2 E8 ? ? ? ? 48 8B 78 08 FF 40 18 48 8B D8 48 85 FF 0F 84 92 00 00 00",
         .vmpless_bytes = "48 89 54 24 10 48 89 4C 24 08 48 81 EC C8 00 00 00 48 8B 8C 24 D0 00 00 00 E8 ? ? ? ? 48 89 44 24 50"},
        // CDriverJoinOrCreateSessionSetupOperation: mode service + native
        // IsInMultiplayer (includes invasions while the base mode is SP).
        {.name  = "REWARD_SESSION_STATE",
         .field = &Addresses::reward_session_state,
         .bytes = "48 8B 0D ? ? ? ? E8 ? ? ? ? 0F B6 E8 E8 ? ? ? ? 48 39 3D",
         .vmpless_bytes = "48 8B 05 ? ? ? ? 48 89 84 24 E0 08 00 00 48 8B 8C 24 E0 08 00 00 E8 ? ? ? ?"},
        {.name  = "REWARD_IS_MULTIPLAYER",
         .field = &Addresses::reward_is_multiplayer,
         .bytes = "48 83 EC 28 8B 41 2C 83 F8 02 74 ? 83 F8 03 74 ? 83 F8 04"},
        {.name  = "REWARD_PLAYER_PROGRESSION",
         .field = &Addresses::reward_player_progression,
         .bytes = "48 8B 3D ? ? ? ? 41 0F B6 F0 E8 ? ? ? ? 48 8B D8 8B 50 08 48 8B 48 10",
         .vmpless_bytes = "48 8B 05 ? ? ? ? 48 89 44 24 28 48 8B 4C 24 28 E8 ? ? ? ? 48 8B 8C 24 D0 00 00 00"},
        {.name  = "NOTORIETY_PERKS_REFRESH",
         .field = &Addresses::notoriety_perks_refresh,
         .bytes = "48 8B C4 44 88 40 18 88 50 10 55 53 57 41 56 48 8D 68 A1 48 81 EC 98 00 00 00",
         .vmpless_bytes = "44 88 44 24 18 88 54 24 10 48 89 4C 24 08 48 81 EC D8 00 00 00 48 8B 8C 24 E0 00 00 00"},
        // After CMP, before JB: do not overwrite the real score in R13D.
        {.name   = "NOTORIETY_PERK_ELIGIBILITY",
         .field  = &Addresses::notoriety_perk_eligibility,
         .offset = 4,
         .bytes  = "44 3B 6B 08 0F 82 ? ? ? ? 8B 53 0C 3B 15 ? ? ? ? 74 ? 48 8B 0D",
         .vmpless_bytes = "48 8B 44 24 30 8B 40 08 89 44 24 40 8B 44 24 40 39 84 24 58 01 00 00 72 1C 48 8B 4C 24 30",
         .vmpless_offset = 23},
        {.name  = "EXECUTE_REWARD_LIST",
         .field = &Addresses::execute_reward_list,
         .bytes = "48 89 4C 24 08 53 48 83 EC 30 48 8B CA E8 ? ? ? ? 48 8B D8 48 85 C0 74 58",
         .vmpless_bytes = "48 89 54 24 10 48 89 4C 24 08 48 81 EC 88 00 00 00 48 8B 8C 24 98 00 00 00 E8 ? ? ? ? 48 89 44 24 48"},
        {.name  = "PLAYER_AWARDS_SERVICE",
         .field = &Addresses::player_awards_service,
         .offset = 4,
         .bytes = "84 C0 74 0F 48 8B 0D ? ? ? ? 48 8B D3 E8 ? ? ? ? 48 83 C4 20 5B F3 C3",
         .vmpless_bytes = "0F B6 C0 85 C0 74 11 48 8B 54 24 30 48 8B 0D ? ? ? ? E8 ? ? ? ? 48 83 C4 28",
         .vmpless_offset = 12},
        // Follow the native awards loop's call; the callee has no common prologue on Asia.
        {.name  = "AWARD_ACHIEVEMENT",
         .field = &Addresses::award_achievement,
         .offset = 14,
         .bytes = "48 8B 55 10 48 8B CD 41 B6 01 4A 8B 14 22 E8 ? ? ? ? 41 FF C5 49 83 C4 08",
         .vmpless_bytes = "C6 44 24 20 01 8B 44 24 24 48 8B 4C 24 40 48 8B 49 10 48 8B 14 C1 48 8B 4C 24 40 E8 ? ? ? ?",
         .vmpless_offset = 27,
         .follow_call = true},
        {.name  = "TRACKING_STAT",
         .field = &Addresses::tracking_stat,
         .bytes =
             "48 89 5C 24 10 48 89 6C 24 18 56 48 83 EC 20 48 8B 1D ? ? ? ? 49 8B E9 49 8B F0 48 85 DB"},
        // UI-only state calculation, node teardown and notoriety presentation.
        {.name  = "REWARD_NODE_STATE",
         .field = &Addresses::reward_node_state,
         .bytes = "48 8B 06 8B D7 48 8B CE 48 8B 74 24 38 48 83 C4 20 5F 48 FF A0 C0 00 00 00",
         .vmpless_bytes = "48 8B 84 24 90 00 00 00 48 8B 00 8B 54 24 20 48 8B 8C 24 90 00 00 00 FF 90 C0 00 00 00",
         .vmpless_offset = 23},
        {.name  = "PROGRESSION_TREE_CLEAR",
         .field = &Addresses::progression_tree_clear,
         .bytes =
             "48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 48 89 7C 24 ? 41 54 48 83 EC 50 33 ED 48 8B D9",
         .vmpless_bytes = "48 89 4C 24 08 48 81 EC F8 00 00 00 C7 44 24 20 00 00 00 00 EB 0A 8B 44 24 20 FF C0 89 44 24 20 48 8B 84 24 00 01 00 00"},
        {.name  = "NOTORIETY_UI_BAR",
         .field = &Addresses::notoriety_ui_bar,
         .bytes = "E8 ? ? ? ? 45 33 ED 33 C0 41 8B CD",
         .asia_bytes = "E8 ? ? ? ? 45 33 E4 48 8D 54 24 20 48 8B CD C7 86 98 04 00 00 FF FF FF FF",
         .vmpless_bytes = "48 8B 8C 24 D0 00 00 00 48 81 C1 A0 01 00 00 8B D0 E8 ? ? ? ? 48 8B 84 24 D0 00 00 00",
         .vmpless_offset = 17},
        {.name  = "NOTORIETY_UI_DETAIL",
         .field = &Addresses::notoriety_ui_detail,
         .bytes = "2B D8 85 DB 7F ? 48 8D 15 ? ? ? ? 48 8D 4D",
         .vmpless_bytes = "8B 44 24 68 8B 4C 24 50 2B C8 8B C1 89 44 24 54 83 7C 24 54 00 7F 16 48 8D 15 ? ? ? ?",
         .vmpless_offset = 8},
        {.name  = "ENTITY_REFERENCE",
         .field = &Addresses::entity_reference,
         .bytes =
             "48 89 4C 24 08 48 83 EC 28 48 8B 05 ? ? ? ? 48 85 C0 75 11 E8 ? ? ? ? 48 8B 4C 24 30 48 8B 05 ? ? ? ? 48 8B D1 48 8B C8"},
        {.name  = "INVENTORY_ITEM_COUNT",
         .field = &Addresses::inventory_item_count,
         .bytes =
             "48 89 5C 24 10 48 89 74 24 18 48 89 4C 24 08 57 48 83 EC 20 48 8B CA E8 ? ? ? ? 48 8B F0 48 85 C0 0F 84 ? ? ? ? 48 8B 4C 24 30 E8 ? ? ? ? 48 8B D8 48 8B 78 08 FF 40 18 48 85 FF 74 ? 48 83 3D ? ? ? ? 00 75 ? 33 C9 E8 ? ? ? ? 48 8D 15 ? ? ? ? 48 8B CF E8 ? ? ? ? 48 85 C0 74 ? 8B 56 08 48 8B C8 E8 ? ? ? ? FF 4B 18 8B F8",
         .vmpless_bytes = "48 89 54 24 10 48 89 4C 24 08 48 81 EC A8 00 00 00 48 8B 8C 24 B8 00 00 00 E8 ? ? ? ? 48 89 44 24 20 48 83 7C 24 20 00 0F 84 ? ? ? ? 48 8B 8C 24 B0 00 00 00 E8 ? ? ? ? 48 89 44 24 48 48 8B 44 24 48 48 89 44 24 28 48 8B 44 24 28 48 89 44 24 40 48 8B 44 24 40 8B 40 18 FF C0 48 8B 4C 24 40 89 41 18 48 8B 44 24 28 48 89 44 24 50 48 8B 44 24 50 48 8B 40 08 48 89 44 24 58 48 83 7C 24 58 00 74 0D C7 84 24 98 00 00 00 01 00 00 00 EB 0B C7 84 24 98 00 00 00 00 00 00 00 0F B6 84 24 98 00 00 00 85 C0 74 5D"},
        {.name  = "MAP_POINT_EVENT",
         .field = &Addresses::map_point_event,
         .bytes =
             "48 89 4C 24 08 55 53 56 57 48 8D 6C 24 ? 48 81 EC A8 00 00 00 84 D2 0F 84 ? ? ? ? 48 8D 15",
         .vmpless_bytes = "88 54 24 10 48 89 4C 24 08 48 81 EC 18 01 00 00 0F B6 84 24 28 01 00 00 85 C0 0F 84 ? ? ? ? 48 8D 15 ? ? ? ?"},
        {.name  = "MAP_MARKER_POPUP",
         .field = &Addresses::map_marker_popup,
         .bytes =
             "4C 89 44 24 18 48 89 54 24 10 48 89 4C 24 08 55 53 57 48 8B EC 48 81 EC 80 00 00 00 48 8D 15",
         .vmpless_bytes = "4C 89 44 24 18 48 89 54 24 10 48 89 4C 24 08 48 81 EC D8 00 00 00 48 8D 15 ? ? ? ? 48 8D 4C 24 70 E8 ? ? ? ? 48 8D 54 24 70 48 8D 4C 24 20 E8 ? ? ? ? 48 8D 05 ? ? ? ? 48 89 44 24 20 48 8B 84 24 E8 00 00 00 48 89 44 24 58 48 8B 84 24 F0 00 00 00 48 89 44 24 60 48 83 7C 24 70 00"},
        {.name   = "REPUTATION_INCIDENT_DELTA",
         .field  = &Addresses::reputation_incident_delta,
         .offset = 5,
         .bytes =
             "41 8B 74 24 28 41 8B 1E 41 83 CD FF 48 85 C9 74 ? E8 ? ? ? ? 84 C0 74 ? 85 F6 79",
         .vmpless_bytes = "48 8B 84 24 70 03 00 00 8B 40 28 89 44 24 30 48 8B 44 24 28 8B 00 89 44 24 50",
         .vmpless_offset = 11},
        {.name   = "PROFILER_SETTINGS_LOADED",
         .field  = &Addresses::profiler_settings_loaded,
         .offset = 7,
         .bytes  = "48 89 9E D8 00 00 00 48 8B 0D ? ? ? ? 48 89 55 07 89 7D EF 48 8B 45 EF",
         .vmpless_bytes = "48 8B 8C 24 F0 01 00 00 48 89 81 D8 00 00 00 48 8D 05 ? ? ? ? 48 89 44 24 58",
         .vmpless_offset = 15},
        {.name  = "ACTIVE_RESOLUTION",
         .field = &Addresses::active_resolution,
         .bytes =
             "44 89 7B 24 44 89 73 28 E8 ? ? ? ? 48 8B 8B"},
        {.name  = "CAMERA_FOV",
         .field = &Addresses::camera_fov,
         .bytes =
             "F3 0F 11 44 24 20 F3 0F 11 4C 24 24 48 8B CB F3 0F 59 35 ? ? ? ? F3 0F 11 54 24 28 E8",
         .vmpless_bytes = "48 8B 84 24 B0 00 00 00 F3 0F 10 80 40 01 00 00 F3 0F 59 05 ? ? ? ? F3 0F 11 44 24 30",
         .vmpless_offset = 16},
        {.name  = "PHONE_FOV",
         .field = &Addresses::phone_fov,
         .bytes =
             "0F 29 3B 44 0F 29 43 10 44 0F 29 4B 20 44 0F 29 53 30 F3 0F 51 C2 F3 0F 10 50 78"},
        {.name  = "INTERACTION_FOV",
         .field = &Addresses::interaction_fov,
         .bytes = "F3 0F 59 CE 0F 28 74 24 40 F3 0F 11 4B 14 0F 54 1D ? ? ? ? 0F 2F 1D ? ? ? ? 76",
         .vmpless_bytes = "F3 0F 10 44 84 48 F3 0F 59 84 24 60 01 00 00 48 8B 84 24 90 01 00 00 F3 0F 11 40 14",
         .vmpless_offset = 6},
        {.name  = "WEAPON_WHEEL_POSITION",
         .field = &Addresses::weapon_wheel_position,
         .bytes =
             "F3 44 0F 11 5C 24 28 48 8D 8D 20 01 00 00 F3 0F 11 44 24 20 F3 0F 11 6C 24 24 E8",
         .vmpless_bytes = "48 8B 84 24 E0 08 00 00 F3 0F 10 00 F3 0F 11 84 24 F0 08 00 00 33 C0 F3 0F 10 84 24 F0 08 00 00",
         .vmpless_offset = 12},
        {.name  = "WEAPON_WHEEL_FOV",
         .field = &Addresses::weapon_wheel_fov,
         .bytes = "44 0F 29 44 24 20 F3 0F 59 05 ? ? ? ? E8 ? ? ? ? 44 0F 28 C0 F3 0F 10 43 34",
         .vmpless_bytes = "33 C0 48 8B 4C 24 58 F3 0F 10 44 81 2C F3 0F 11 44 24 28 33 C0 48 8B 4C 24 58",
         .vmpless_offset = 13},
        // After the second 1/900 multiply: X scale in xmm9, Y factor in xmm0.
        {.name   = "MINIMAP_ICON_SCALE",
         .field  = &Addresses::minimap_icon_scale,
         .offset = 8,
         .bytes  = "F3 0F 59 05 ? ? ? ? F3 44 0F 59 E0 F3 45 0F 59 F1 F3 45 0F 59 D9",
         .vmpless_bytes = "F3 0F 10 05 ? ? ? ? F3 0F 11 84 84 88 00 00 00 F3 0F 10 05 ? ? ? ? F3 0F 11 44 24 40",
         .vmpless_offset = 25},
        {.name  = "MINIMAP_POSITION",
         .field = &Addresses::minimap_position,
         .bytes = "75 ? 8B 83 A4 08 00 00 39 84 24 80 00 00 00 74 ? 48 8B CB E8",
         .vmpless_bytes = "48 8B 84 24 10 01 00 00 8B 80 A0 08 00 00 39 44 24 20 75 14 48 8B 84 24 10 01 00 00",
         .vmpless_offset = 18},
        {.name  = "MOUSE_ACCELERATION_CALL",
         .field = &Addresses::mouse_acceleration_call,
         .bytes = "E8 ? ? ? ? 48 8B 5F ? 48 8B 5B ? FF 43",
         .vmpless_bytes = "E8 ? ? ? ? 48 8B 84 24 90 01 00 00 48 8B 40 50 48 83 C0 58 48 89 84 24 B8 00 00 00"},
        {.name  = "CAMERA_INPUT_CLAMP",
         .field = &Addresses::camera_input_clamp,
         .bytes = "0F 86 ? ? ? ? F3 0F 10 83 ? ? ? ? 48 8B 43",
         .vmpless_bytes = "0F 2F 05 ? ? ? ? 0F 86 ? ? ? ? 48 8B 84 24 70 1F 00 00 48 8B 8C 24 70 1F 00 00",
         .vmpless_offset = 7},
        {.name  = "DRIVING_MOUSE_DEADZONE",
         .field = &Addresses::driving_mouse_deadzone,
         .bytes = "74 ? 44 0F 2F 0D ? ? ? ? 0F 28 D6",
         .vmpless_bytes = "0F B6 44 24 69 85 C0 0F 84 ? ? ? ? 0F 57 C0 F3 0F 11 84 24 88 00 00 00",
         .vmpless_offset = 7},
        {.name  = "PREPARE_AIM_ASSIST_TARGETS",
         .field = &Addresses::prepare_aim_assist_targets,
         .bytes = "40 55 53 56 48 8D AC 24 ? ? ? ? 48 81 EC ? ? ? ? 48 8B F1 48 8B 0D",
         .vmpless_bytes = "F3 0F 11 54 24 18 F3 0F 11 4C 24 10 48 89 4C 24 08 48 81 EC 68 07 00 00 C7 84 24 38 03 00 00 8F 83 B4 E5"},
        // sub rsp, 0C08h (2688-byte texture header on the stack)
        {.name  = "TEXTURE_MIP_UPLOAD",
         .field = &Addresses::texture_mip_upload,
         .bytes =
             "48 89 4C 24 08 55 53 57 41 54 48 8D AC 24 F8 F4 FF FF 48 81 EC 08 0C 00 00 4C 8B E1 48 8B 89 A0 01 00 00",
         .asia_bytes = "48 89 4C 24 08 55 53 56 57 41 57 48 8D AC 24 10 F5 FF FF 48 81 EC F0 0B 00 00 48 8B F1 48 8B 89 A0 01 00 00"},
        {.name  = "STAGING_ACQUIRE",
         .field = &Addresses::staging_acquire,
         .bytes =
             "44 89 4C 24 20 48 89 54 24 10 55 57 41 54 41 55 41 56 48 8D 6C 24 C9 48 81 EC C0 00 00 00 80 79 19 00"},
        // cmp byte [rcx+100h], 0 (clip created); mov rcx, [rcx+108h] (clip)
        {.name  = "UI_CURSOR_SET_VISIBLE",
         .field = &Addresses::ui_cursor_set_visible,
         .bytes =
             "48 89 5C 24 10 57 48 83 EC 20 80 B9 00 01 00 00 00 0F B6 FA 48 8B D9 74 42 48 8B 89 08 01 00 00 48 85 C9 74 36 48 8B 49 10 E8"},
        {.name  = "UI_CURSOR_GET_POSITION",
         .field = &Addresses::ui_cursor_get_position,
         .bytes =
             "48 89 5C 24 10 48 89 74 24 18 57 48 83 EC 30 48 8B F1 48 8B 89 08 01 00 00 49 8B D8 48 8B FA 48 85 C9 74 70"},
        // mov eax, [rdx+38h]; cmp eax, 8 (move) / 10h (down) / 20h (up) / 100000h
        {.name  = "UI_MOUSE_EVENT",
         .field = &Addresses::ui_mouse_event,
         .bytes =
             "40 53 48 83 EC 30 8B 42 38 48 8B DA 83 F8 08 0F 84 ? ? ? ? 83 F8 10 74 ? 83 F8 20 74 ? 3D 00 00 10 00"},
        // mov byte [rdi+1C4h], 1; mov rcx, rbx; call; ...; call [rax+38h] (update)
        {.name   = "FRAME_KICK_CALL",
         .field  = &Addresses::frame_kick_call,
         .offset = 10,
         .bytes =
             "C6 87 C4 01 00 00 01 48 8B CB E8 ? ? ? ? 48 8B 07 48 8B CF 66 C7 87 C3 01 00 00 00 00 FF 50 38",
         .vmpless_bytes = "C6 80 C4 01 00 00 01 48 8B 4C 24 20 E8 ? ? ? ? 48 8B 44 24 40 C6 80 C4 01 00 00 00 48 8B 44 24 40 C6 80 C3 01 00 00 00 48 8B 44 24 40",
         .vmpless_offset = 12},
        {.name  = "PASS_BEGIN",
         .field = &Addresses::pass_begin,
         .bytes =
             "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 54 41 55 41 56 48 83 EC 60 8B 41 24 48 8B 51 08 C6 41 20 01"},
        // mov eax, [rcx+18h]; mov [rbx+0DCh], eax (music volume)
        {.name   = "AUDIO_OPTIONS_LOAD",
         .field  = &Addresses::audio_options_load,
         .offset = 13,
         .bytes =
             "49 8B 43 10 48 8B 48 10 48 85 C9 74 24 8B 41 18 89 83 DC 00 00 00 8B 41 1C 89 83 E0 00 00 00",
         .vmpless_bytes =
             "48 8B 44 24 20 F3 0F 10 40 18 F3 0F 11 44 24 38 48 8B 44 24 60 F3 0F 10 44 24 38 F3 0F 11 80 DC 00 00 00"},
        // NexusTools patterns; the VMPLESS variants are untested here.
        {.name  = "BLOWBACK_UPDATE",
         .field = &Addresses::blowback_update,
         .bytes = "48 8B C4 48 89 58 ? 48 89 70 ? 57 48 81 EC ? ? ? ? 0F 29 78 ? 48 8B F9",
         .vmpless_bytes =
             "F3 0F 11 4C 24 ? 48 89 4C 24 ? 48 81 EC ? ? ? ? 48 8B 8C 24 ? ? ? ? E8 ? ? ? ? 48 8B 84 24 ? ? ? ? 0F B6 80 ? ? ? ? 85 C0 74 ? 48 8D 4C 24"},
        {.name  = "BLOWBACK_BONE_CALL",
         .field = &Addresses::blowback_bone_call,
         .bytes = "E8 ? ? ? ? 44 0F 28 54 24 ? 44 0F 28 4C 24 ? 44 0F 28 44 24 ? 48 83 BF ? ? ? ? 00",
         .vmpless_bytes =
             "E8 ? ? ? ? 48 8B 84 24 ? ? ? ? 48 8B 80 ? ? ? ? 48 89 84 24 ? ? ? ? 48 83 BC 24 ? ? ? ? 00 0F 86 ? ? ? ? 48 8B 84 24 ? ? ? ? 48 05 ? ? ? ? 48 8D 94 24"},
        {.name  = "BONE_RESOLVE",
         .field = &Addresses::bone_resolve,
         .bytes = "48 89 5C 24 ? 48 89 74 24 ? 57 48 83 EC ? 8B DA 48 8B F9 ? ? ? ? 48 C1 E6"},
        {.name  = "WEAPON_HOLDER_UPDATE",
         .field = &Addresses::weapon_holder_update,
         .bytes = "40 53 48 83 EC ? 48 8B D9 48 8B 89 ? ? ? ? E8 ? ? ? ? 84 C0 74 ? 80 BB ? ? ? ? 00",
         .vmpless_bytes =
             "48 89 4C 24 ? 48 83 EC ? 48 8B 44 24 ? 48 8B 88 ? ? ? ? E8 ? ? ? ? 0F B6 C0 85 C0 74 ? 48 8B 44 24 ? 0F B6 80"},
        {.name  = "WEAPON_CLIP_AMMO",
         .field = &Addresses::weapon_clip_ammo,
         .bytes = "40 53 48 83 EC ? 48 8B 81 ? ? ? ? 48 83 78 ? 00 75",
         .vmpless_bytes =
             "48 89 4C 24 ? 48 83 EC ? 48 8B 44 24 ? 48 8B 80 ? ? ? ? 48 89 44 24 ? 48 8B 44 24 ? 48 8B 40 ? 48 89 44 24 ? 48 83 7C 24 ? 00 74 ? C7 44 24 ? ? ? ? ? EB ? C7 44 24 ? 00 00 00 00 0F B6 44 24 ? 85 C0 74 ? 48 8B 44 24 ? 48 05 ? ? ? ? 48 8B D0 48 8B 4C 24 ? E8 ? ? ? ? E9"},
        {.name  = "WEAPON_FIRE_MODE",
         .field = &Addresses::weapon_fire_mode,
         .bytes =
             "40 53 48 83 EC ? 48 8B 81 ? ? ? ? 48 8B 58 ? 48 85 DB 74 ? 48 83 3D ? ? ? ? 00 75 ? 33 C9 E8 ? ? ? ? 48 8D 15 ? ? ? ? 48 8B CB E8 ? ? ? ? 48 85 C0 74 ? 48 8B 80 ? ? ? ? 48 85 C0 74 ? 8B 80 ? ? ? ? 48 83 C4 ? 5B C3 B8",
         .vmpless_bytes =
             "48 89 4C 24 ? 48 83 EC ? 48 8B 44 24 ? 48 8B 80 ? ? ? ? 48 89 44 24 ? 48 8B 44 24 ? 48 8B 40 ? 48 89 44 24 ? 48 83 7C 24 ? 00 74 ? C7 44 24 ? ? ? ? ? EB ? C7 44 24 ? 00 00 00 00 0F B6 44 24 ? 85 C0 74 ? 48 8B 44 24 ? 48 8B 80 ? ? ? ? 48 89 44 24 ? 48 8B 44 24 ? 48 8B 40 ? 48 89 44 24 ? 48 8B 4C 24 ? E8 ? ? ? ? 48 89 44 24 ? 48 83 7C 24 ? 00 74 ? 48 8B 44 24 ? 48 83 B8 ? ? ? ? 00 74 ? 48 8B 44 24 ? 48 8B 80 ? ? ? ? 8B 80 ? ? ? ? 89 44 24 ? EB ? C7 44 24 ? ? ? ? ? 8B 44 24 ? EB ? B8"},
        {.name  = "PAUSE_MENU_OPEN",
         .field = &Addresses::pause_menu_open,
         .bytes = "40 56 48 83 EC ? 80 B9 ? ? ? ? 00 48 8B F1 0F 85 ? ? ? ? 48 83 3D ? ? ? ? 00 48 89 5C 24",
         .vmpless_bytes =
             "48 89 4C 24 ? 48 81 EC ? ? ? ? 48 8B 84 24 ? ? ? ? 0F B6 80 ? ? ? ? 85 C0 74 ? E9 ? ? ? ? 48 8B 05 ? ? ? ? 48 89 44 24 ? B2 ? 48 8B 4C 24 ? E8 ? ? ? ? 48 89 44 24 ? 48 83 7C 24 ? 00 74 ? 48 8B 44 24 ? ? ? ? 48 8B 4C 24"},
        {.name  = "AUDIO_STATE_SET",
         .field = &Addresses::audio_state_set,
         .bytes = "48 89 5C 24 ? 48 89 6C 24 ? 44 89 4C 24 ? 57"},
        {.name  = "AUDIO_MANAGER_REF",
         .field = &Addresses::audio_manager_ref,
         .bytes = "48 8B 0D ? ? ? ? F6 41 14 40 75",
         .vmpless_bytes = "48 8B 0D ? ? ? ? F6 41"},
    });
} // namespace game
