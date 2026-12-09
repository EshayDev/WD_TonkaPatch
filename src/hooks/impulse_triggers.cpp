#include "hooks/impulse_triggers.hpp"

#include <cstdint>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

#include <Windows.h>

#include <roapi.h>
#include <windows.gaming.input.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp"

#include "hooks/hooks.hpp"
#include "mem/inline_hook.hpp"

#pragma comment(lib, "runtimeobject.lib")

namespace hooks {
    namespace {
        using Tag     = game::ImpulseTriggersHook;
        namespace wgi = ABI::Windows::Gaming::Input;
        using Microsoft::WRL::ComPtr;
        using Clock = std::chrono::steady_clock;

        // CInputDriverGamepadImpl fields.
        constexpr std::size_t k_vibration_enabled = 0x1C;
        constexpr std::size_t k_xinput_vibration  = 0x1B4;
        constexpr std::size_t k_xinput_retry      = 0x1B9;

        constexpr auto k_rescan_interval = std::chrono::seconds(1);
        constexpr auto k_resend_interval = std::chrono::milliseconds(100);
        constexpr auto k_wait_interval   = std::chrono::milliseconds(50);

        using Motors = std::array<float, 4>; // left, right, left trigger, right trigger

        safetyhook::InlineHook  g_hook;
        std::mutex              g_mutex;
        std::condition_variable g_wake;
        Motors                  g_motors {};          // guarded by g_mutex
        std::uint64_t           g_motors_serial = 0;  // guarded by g_mutex
        std::atomic<bool>       g_have_gamepad {false};

        // Game thread only: the driver whose rumble is on the gamepad.
        const std::uint8_t *g_owner = nullptr;

        auto silent(const Motors &m) -> bool {
            return std::ranges::all_of(m, [](float v) { return v == 0.0F; });
        }

        void publish(const Motors &m) {
            {
                const std::scoped_lock lock(g_mutex);
                if (m == g_motors) {
                    return;
                }
                g_motors = m;
                ++g_motors_serial;
            }
            g_wake.notify_one();
        }

        auto first_gamepad(wgi::IGamepadStatics &statics) -> ComPtr<wgi::IGamepad> {
            ComPtr<ABI::Windows::Foundation::Collections::IVectorView<wgi::Gamepad *>> pads;
            unsigned int          count = 0;
            ComPtr<wgi::IGamepad> pad;
            if (FAILED(statics.get_Gamepads(&pads)) || !pads || FAILED(pads->get_Size(&count)) ||
                count == 0 || FAILED(pads->GetAt(0, &pad))) {
                return nullptr;
            }
            return pad;
        }

        // Owns every Windows.Gaming.Input call, so the game never waits on it.
        void worker() {
            if (FAILED(RoInitialize(RO_INIT_MULTITHREADED))) {
                log::get()->error("ImpulseTriggers: RoInitialize failed");
                return;
            }
            ComPtr<wgi::IGamepadStatics>                     statics;
            const Microsoft::WRL::Wrappers::HStringReference name(
                RuntimeClass_Windows_Gaming_Input_Gamepad);
            if (FAILED(RoGetActivationFactory(name.Get(), IID_PPV_ARGS(&statics)))) {
                log::get()->error("ImpulseTriggers: Windows.Gaming.Input is unavailable");
                return;
            }

            ComPtr<wgi::IGamepad> pad;
            auto                  next_scan = Clock::now();
            auto                  next_send = next_scan;
            std::uint64_t         seen      = 0;
            Motors                current {};
            bool                  dirty = false;

            while (true) {
                if (const auto now = Clock::now(); now >= next_scan) {
                    next_scan  = now + k_rescan_interval;
                    auto found = first_gamepad(*statics.Get());
                    if ((found != nullptr) != (pad != nullptr)) {
                        log::get()->info("ImpulseTriggers: gamepad {}",
                                         found ? "connected" : "disconnected");
                    }
                    pad = std::move(found);
                    g_have_gamepad.store(pad != nullptr, std::memory_order_relaxed);
                }

                {
                    std::unique_lock lock(g_mutex);
                    g_wake.wait_for(lock, k_wait_interval, [&] { return g_motors_serial != seen; });
                    if (g_motors_serial != seen) {
                        seen    = g_motors_serial;
                        current = g_motors;
                        dirty   = true;
                    }
                }

                const auto now = Clock::now();
                if (!pad || (!dirty && (silent(current) || now < next_send))) {
                    continue;
                }
                dirty     = false;
                next_send = now + k_resend_interval;
                const wgi::GamepadVibration vibration {
                    .LeftMotor    = current[0],
                    .RightMotor   = current[1],
                    .LeftTrigger  = current[2],
                    .RightTrigger = current[3],
                };
                if (FAILED(pad->put_Vibration(vibration))) {
                    log::get()->info("ImpulseTriggers: gamepad disconnected");
                    pad.Reset();
                    g_have_gamepad.store(false, std::memory_order_relaxed);
                }
            }
        }

        // The game's own function takes only `low` and `high`. It is reached by
        // the four-motor virtual before it (+58h), a bare jump that leaves the
        // trigger arguments where this reads them. Negated so NaN becomes 0.
        auto trigger(float value, float strength) -> float {
            if (!(value > 0.0F && value <= 1.0F)) {
                return 0.0F;
            }
            return std::min(value * strength, 1.0F);
        }

        auto detour_set_vibration(std::uint8_t *pad, float low, float high, float left, float right)
            -> bool {
            if (!registry().enabled<Tag>() || !g_have_gamepad.load(std::memory_order_relaxed)) {
                if (g_owner != nullptr) {
                    g_owner = nullptr;
                    publish({});
                }
                return g_hook.call<bool>(pad, low, high);
            }

            Motors motors {};
            if (pad[k_vibration_enabled] != 0) {
                const float strength = registry().config<Tag>().strength.get();
                motors = {std::clamp(low, 0.0F, 1.0F), std::clamp(high, 0.0F, 1.0F),
                          trigger(left, strength), trigger(right, strength)};
            }

            // Every connected pad gets a call and only the one in use gets rumble,
            // so silence from any other must not cut it off.
            if (!silent(motors)) {
                g_owner = pad;
            } else if (pad != g_owner) {
                return g_hook.call<bool>(pad, low, high);
            }
            publish(motors);

            // Leave nothing for the driver's update to send through XInput.
            *reinterpret_cast<std::uint32_t *>(pad + k_xinput_vibration) = 0;
            pad[k_xinput_retry]                                         = 0;
            return true;
        }
    } // namespace

    auto HookTraits<Tag>::install(const Addrs &addrs) -> bool {
        if (!mem::arm_inline(g_hook, reinterpret_cast<void *>(*addrs.pad_set_vibration),
                             reinterpret_cast<void *>(&detour_set_vibration))) {
            log::get()->error("ImpulseTriggers: could not hook the gamepad vibration");
            return false;
        }
        std::thread(worker).detach();
        log::get()->info("ImpulseTriggers: installed (live toggle)");
        return true;
    }
} // namespace hooks
