// Adapted from game-patches by lnx00 (MIT, copyright 2026 lnx00).
// https://github.com/lnx00/game-patches/tree/master/x64/wd-patches
// Aim-assist method credited upstream to HRVAT007/wd-rawinput.
#include "hooks/input_fixes.hpp"

#include <cstdint>
#include <cstring>

#include <array>
#include <span>

#include "logger.hpp"

#include "mem/protect.hpp"
#include "mem/write.hpp"

namespace hooks {
    namespace {
        struct BytePatch {
            std::uintptr_t                address;
            std::span<const std::uint8_t> bytes;
            std::array<std::uint8_t, 5>   original {};
        };

        auto apply_patches(std::span<BytePatch> patches) -> bool {
            // Use the same real-process-handle protection workaround as our
            // patched SafetyHook, without rewriting ntdll's syscall stub.
            mem::set_protect_method(mem::ProtectMethod::nt_protect);
            for (auto &patch : patches) {
                if (patch.bytes.size() > patch.original.size()) {
                    return false;
                }
                std::memcpy(patch.original.data(),
                            reinterpret_cast<const void *>(patch.address),
                            patch.bytes.size());
            }
            for (std::size_t i = 0; i < patches.size(); ++i) {
                const auto &patch = patches[i];
                if (!mem::write(patch.address, patch.bytes.data(), patch.bytes.size())) {
                    log::get()->error("Input fixes: failed to write patch at 0x{:X}",
                                      patch.address);
                    while (i != 0) {
                        const auto &previous = patches[--i];
                        if (!mem::write(previous.address,
                                        previous.original.data(),
                                        previous.bytes.size())) {
                            log::get()->critical("Input fixes: failed to restore patch at 0x{:X}",
                                                 previous.address);
                        }
                    }
                    return false;
                }
            }
            return true;
        }
    } // namespace

    auto HookTraits<game::MouseInputHook>::install(const Addrs &addrs) -> bool {
        // Keep the upstream changes: remove the acceleration call, take the
        // branch past the camera-delta clamp, and skip the driving deadzone.
        // The near branch remains six bytes: NOP + JMP rel32 keeps its target.
        constexpr std::array<std::uint8_t, 5> no_acceleration {0x90, 0x90, 0x90, 0x90, 0x90};
        constexpr std::array<std::uint8_t, 2> no_clamp {0x90, 0xE9};
        constexpr std::array<std::uint8_t, 1> no_driving_deadzone {0xEB};
        std::array<BytePatch, 3>              patches {{
            {*addrs.mouse_acceleration_call, no_acceleration},
            {*addrs.camera_input_clamp, no_clamp},
            {*addrs.driving_mouse_deadzone, game::is_vmpless()
                ? std::span<const std::uint8_t>(no_clamp)
                : std::span<const std::uint8_t>(no_driving_deadzone)},
        }};
        if (!apply_patches(patches)) {
            return false;
        }
        log::get()->info(
            "MouseInput: acceleration, camera turn-speed clamp and driving deadzone disabled (restart to change)");
        return true;
    }

    auto HookTraits<game::DisableAimAssistHook>::install(const Addrs &addrs) -> bool {
        // CCameraGameProcessingComponent::PrepareAimingAssistanceTests:
        // return false without preparing the magnetic-aim target list.
        constexpr std::array<std::uint8_t, 3> return_false {0x31, 0xC0, 0xC3};
        std::array<BytePatch, 1>              patches {{
            {*addrs.prepare_aim_assist_targets, return_false},
        }};
        if (!apply_patches(patches)) {
            return false;
        }
        log::get()->info(
            "DisableAimAssist: magnetic aim disabled for mouse and controller (restart to change)");
        return true;
    }
} // namespace hooks
