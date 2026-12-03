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
        // UI video player play-with-callbacks (sub_7FFBFD9C22B0); only the
        // Ubisoft logo intro (CPlayVideoIntro) calls it.
        std::optional<std::uintptr_t> play_intro_video;
        // CDriverLegalPrepareLoadingScreenOperation update (sub_7FFBFE24A1A0):
        // holds the savegame disclaimer for its fade-in plus three seconds.
        std::optional<std::uintptr_t> legal_screen_update;
        // CDriverUnloadLegalLoadingScreenOperation begin (sub_7FFBFE2305F0):
        // starts the disclaimer's 1 s fade-out on the loading screen manager.
        std::optional<std::uintptr_t> legal_screen_unload;
        // CDriverRemoveBlackScreenOperation begin (sub_7FFBFE2310E0): starts a
        // 1 s fade from black (boot: into the press-start screen; also loads).
        std::optional<std::uintptr_t> remove_black_screen;
        // CDriverGame update: JNZ past the automatic pause-menu request after
        // comparing the window-active byte at +1C1h with zero (bpl).
        std::optional<std::uintptr_t> focus_loss_pause;
        // Mesh-cloth solver entry and its type-0 pose reconstruction call.
        // Secondary-motion setup: MULSS xmm1,[1/30], with actual frame dt in xmm8.
        std::optional<std::uintptr_t> cloth_step, cloth_pose_call, secondary_motion_compensation;
        // WatchDogsFix's display/FOV/HUD sites. The camera FOV is adjusted
        // before projection construction; DLAA jitter is applied afterward.
        std::optional<std::uintptr_t> active_resolution, camera_fov, phone_fov;
        std::optional<std::uintptr_t> interaction_fov, weapon_wheel_position, weapon_wheel_fov;
        std::optional<std::uintptr_t> minimap_icon_scale, minimap_position;
        // CResourceWatch constructor: after loading the FEU entry's identifier.
        std::optional<std::uintptr_t> disclaimer_resource;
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
    };

    struct ScanEntry {
        std::string_view              name;
        std::optional<std::uintptr_t> Addresses::*field;
        std::ptrdiff_t                            offset {};
        std::string_view                          bytes;
    };

    inline constexpr auto scan_entries = std::to_array<ScanEntry>({
        {.name  = "MSAA_MODE",
         .field = &Addresses::msaa_mode,
         .bytes =
             "8B 89 54 0D 00 00 E9 ? ? ? ? CC CC CC CC CC CC CC CC CC CC CC CC CC CC CC CC CC CC CC CC CC 8B 81"},
        {.name  = "RESOLVE_STAGE",
         .field = &Addresses::resolve_stage,
         .bytes = "48 83 EC 58 80 7A ? ? 4C 8B D2"},
        {.name  = "RESOLVE_JOB",
         .field = &Addresses::resolve_job,
         .bytes = "48 89 6C 24 ? 57 41 54 41 55 41 56 41 57 48 83 EC 50 44 0F B6 A4 24"},
        {.name  = "TXAA_PARAMS",
         .field = &Addresses::txaa_params,
         .bytes = "40 53 48 83 EC 20 48 8B D9 44 89 41"},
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
        // mov rbp, rdx; mov edx, 4; mov rbx, rcx; lea ecx, [rdx+4Ch] (80-byte callback alloc)
        {.name   = "PLAY_INTRO_VIDEO",
         .field  = &Addresses::play_intro_video,
         .offset = -0x14,
         .bytes =
             "48 8B EA BA 04 00 00 00 48 8B D9 8D 4A 4C 41 0F B6 F9 41 0F B6 F0 E8 ? ? ? ? 48 85 C0 74 ? 48 8B 94 24 A8 00 00 00"},
        // loading screen ready check, then movss xmm1, [rbx+68h] (disclaimer start time)
        {.name   = "LEGAL_SCREEN_UPDATE",
         .field  = &Addresses::legal_screen_update,
         .offset = -0x0E,
         .bytes  = "48 8B 48 08 48 8B 01 FF 50 40 84 C0 0F 84 ? ? ? ? F3 0F 10 4B 68 0F 2F 0D"},
        // fade(mgr, 0, 0, 0); set fade-out flag (mov dl, 1); movss xmm1, fade duration
        {.name  = "LEGAL_SCREEN_UNLOAD",
         .field = &Addresses::legal_screen_unload,
         .bytes =
             "48 83 EC 28 0F 57 C9 48 8B 0D ? ? ? ? 0F 28 D9 0F 28 D1 E8 ? ? ? ? 48 8B 0D ? ? ? ? B2 01 E8 ? ? ? ? 48 8B 0D ? ? ? ? F3 0F 10 0D"},
        // xorps; mov rax, [x]; ...; mov dword [rax+0D8h], 0; mov rbx, cs:manager
        {.name  = "REMOVE_BLACK_SCREEN",
         .field = &Addresses::remove_black_screen,
         .bytes =
             "40 53 48 83 EC 20 0F 57 C9 48 8B 05 ? ? ? ? 0F 28 D9 0F 28 D1 C7 80 D8 00 00 00 00 00 00 00 48 8B 1D ? ? ? ? 48 8B CB E8"},
        {.name   = "FOCUS_LOSS_PAUSE",
         .field  = &Addresses::focus_loss_pause,
         .offset = 0x14,
         .bytes = "40 38 AB C2 01 00 00 0F 84 ? ? ? ? 40 38 AB C1 01 00 00 0F 85 ? ? ? ? 48 8B 0D"},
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
        {.name  = "ACTIVE_RESOLUTION",
         .field = &Addresses::active_resolution,
         .bytes =
             "44 89 7B 24 44 89 73 28 E8 ? ? ? ? 48 8B 8B ? ? ? ? E8 ? ? ? ? 41 BC 02 00 00 00"},
        {.name  = "CAMERA_FOV",
         .field = &Addresses::camera_fov,
         .bytes =
             "F3 0F 11 44 24 20 F3 0F 11 4C 24 24 48 8B CB F3 0F 59 35 ? ? ? ? F3 0F 11 54 24 28 E8"},
        {.name  = "PHONE_FOV",
         .field = &Addresses::phone_fov,
         .bytes =
             "0F 29 3B 44 0F 29 43 10 44 0F 29 4B 20 44 0F 29 53 30 F3 0F 51 C2 F3 0F 10 50 78"},
        {.name  = "INTERACTION_FOV",
         .field = &Addresses::interaction_fov,
         .bytes = "F3 0F 59 CE 0F 28 74 24 40 F3 0F 11 4B 14 0F 54 1D ? ? ? ? 0F 2F 1D ? ? ? ? 76"},
        {.name  = "WEAPON_WHEEL_POSITION",
         .field = &Addresses::weapon_wheel_position,
         .bytes =
             "F3 44 0F 11 5C 24 28 48 8D 8D 20 01 00 00 F3 0F 11 44 24 20 F3 0F 11 6C 24 24 E8"},
        {.name  = "WEAPON_WHEEL_FOV",
         .field = &Addresses::weapon_wheel_fov,
         .bytes = "44 0F 29 44 24 20 F3 0F 59 05 ? ? ? ? E8 ? ? ? ? 44 0F 28 C0 F3 0F 10 43 34"},
        // After the second 1/900 multiply: X scale in xmm9, Y factor in xmm0.
        {.name   = "MINIMAP_ICON_SCALE",
         .field  = &Addresses::minimap_icon_scale,
         .offset = 8,
         .bytes  = "F3 0F 59 05 ? ? ? ? F3 44 0F 59 E0 F3 45 0F 59 F1 F3 45 0F 59 D9"},
        {.name  = "MINIMAP_POSITION",
         .field = &Addresses::minimap_position,
         .bytes = "75 ? 8B 83 A4 08 00 00 39 84 24 80 00 00 00 74 ? 48 8B CB E8"},
        {.name   = "DISCLAIMER_RESOURCE",
         .field  = &Addresses::disclaimer_resource,
         .offset = 4,
         .bytes =
             "41 8B 04 24 44 88 AF DD 00 00 00 48 89 9F E0 00 00 00 89 87 D8 00 00 00 0F B6 84 24"},
        {.name  = "MOUSE_ACCELERATION_CALL",
         .field = &Addresses::mouse_acceleration_call,
         .bytes = "E8 ? ? ? ? 48 8B 5F ? 48 8B 5B ? FF 43"},
        {.name  = "CAMERA_INPUT_CLAMP",
         .field = &Addresses::camera_input_clamp,
         .bytes = "0F 86 ? ? ? ? F3 0F 10 83 ? ? ? ? 48 8B 43"},
        {.name  = "DRIVING_MOUSE_DEADZONE",
         .field = &Addresses::driving_mouse_deadzone,
         .bytes = "74 ? 44 0F 2F 0D ? ? ? ? 0F 28 D6"},
        {.name  = "PREPARE_AIM_ASSIST_TARGETS",
         .field = &Addresses::prepare_aim_assist_targets,
         .bytes = "40 55 53 56 48 8D AC 24 ? ? ? ? 48 81 EC ? ? ? ? 48 8B F1 48 8B 0D"},
        // sub rsp, 0C08h (2688-byte texture header on the stack)
        {.name  = "TEXTURE_MIP_UPLOAD",
         .field = &Addresses::texture_mip_upload,
         .bytes =
             "48 89 4C 24 08 55 53 57 41 54 48 8D AC 24 F8 F4 FF FF 48 81 EC 08 0C 00 00 4C 8B E1 48 8B 89 A0 01 00 00"},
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
    });
} // namespace game
