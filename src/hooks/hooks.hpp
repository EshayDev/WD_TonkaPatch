#pragma once

#include "hooks/anisotropic_filtering.hpp"
#include "hooks/automatic_fire_rate.hpp"
#include "hooks/autoplay_music.hpp"
#include "hooks/background_play.hpp"
#include "hooks/coat_physics.hpp"
#include "hooks/dlaa.hpp"
#include "hooks/driving_profiler.hpp"
#include "hooks/early_status.hpp"
#include "hooks/flip_model.hpp"
#include "hooks/frame_generation.hpp"
#include "hooks/frame_stats.hpp"
#include "hooks/gun_blowback.hpp"
#include "hooks/hardware_cursor.hpp"
#include "hooks/hbao_intensity.hpp"
#include "hooks/impulse_triggers.hpp"
#include "hooks/input_fixes.hpp"
#include "hooks/intro_skip.hpp"
#include "hooks/job_threads.hpp"
#include "hooks/network_adapter.hpp"
#include "hooks/online_disconnect.hpp"
#include "hooks/online_rewards.hpp"
#include "hooks/pause_music.hpp"
#include "hooks/rain_streaks.hpp"
#include "hooks/revered_vigilante.hpp"
#include "hooks/sprint_strafe.hpp"
#include "hooks/texture_streaming.hpp"
#include "hooks/ulc_weapons.hpp"
#include "hooks/ultrawide.hpp"
#include "registry/registry.hpp"

namespace hooks {
    // Install order: hooks are installed, and their INI sections read, in this order.
    using AllHooks = hook_list<game::SystemDetectionHook,
                               game::AudioDiagnosticsHook,
                               game::SurroundOutputHook,
                               game::DigitalAudioHook,
                               game::FlipModelHook,
                               game::DlaaHook,
                               game::FrameGenerationHook,
                               game::HbaoIntensityHook,
                               game::UltrawideHook,
                               game::IntroSkipHook,
                               game::BackgroundPlayHook,
                               game::CoatPhysicsHook,
                               game::RainHook,
                               game::SprintStrafeHook,
                               game::AutomaticFireRateHook,
                               game::OnlineDisconnectHook,
                               game::NetworkAdapterHook,
                               game::UlcWeaponsHook,
                               game::OnlineRewardsHook,
                               game::DrivingProfilerHook,
                               game::ReveredVigilanteHook,
                               game::MouseInputHook,
                               game::DisableAimAssistHook,
                               game::HardwareCursorHook,
                               game::ImpulseTriggersHook,
                               game::AutoplayMusicHook,
                               game::PauseMusicHook,
                               game::GunBlowbackHook,
                               game::FrameStatsHook,
                               game::TextureStreamingHook,
                               game::AnisotropicFilteringHook,
                               game::JobThreadsHook>;

    auto registry() -> Registry<AllHooks> &;
} // namespace hooks
