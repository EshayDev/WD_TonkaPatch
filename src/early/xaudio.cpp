#include <cstdint>
#include <cstring>

#include <array>
#include <atomic>
#include <bit>
#include <combaseapi.h>
#include <format>
#include <intrin.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <Windows.h>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp" // IWYU pragma: keep

#include "early/digital_audio.hpp"
#include "early/early.hpp"
#include "early/upmix.hpp"

// Hooks on the game's XAudio2 2.7 instances. Watch_Dogs creates XAudio2
// through CoCreateInstance (2.7 has no XAudio2Create export), so that is
// hooked, and the first instance's engine and voice methods are hooked by
// function address (the vtables live in XAudio2_7.dll and are shared by every
// instance).
//
// [Audio Diagnostics] only logs. [Surround Output] fixes the main mix: the game
// renders its own 5.1 mix and plays it through one 6ch source voice into a
// mastering voice it always opens at 6 channels, with an identity matrix. On a
// 7.1 device XAudio2 then feeds FL FR FC LFE BL BR and leaves the sides silent;
// on a stereo device it drops centre and surrounds. The fix opens that
// mastering voice at the device's own width and replaces the identity matrix
// with a 5.1 -> device mapping (layout_matrix below).
namespace early {
    namespace {
        // XAudio2 2.7 declares its structs under #pragma pack(1).
#pragma pack(push, 1)
        struct SendDescriptor {
            std::uint32_t flags;
            void         *voice;
        };
        struct VoiceSends {
            std::uint32_t   count;
            SendDescriptor *sends;
        };
        struct VoiceDetails {
            std::uint32_t creation_flags;
            std::uint32_t input_channels;
            std::uint32_t input_sample_rate;
        };
        struct DeviceDetails {
            wchar_t              device_id[256];
            wchar_t              display_name[256];
            std::int32_t         role;
            WAVEFORMATEXTENSIBLE output_format;
        };
        struct AudioBuffer {
            std::uint32_t flags;
            std::uint32_t audio_bytes;
            const void   *audio_data;
            std::uint32_t play_begin;
            std::uint32_t play_length;
            std::uint32_t loop_begin;
            std::uint32_t loop_length;
            std::uint32_t loop_count;
            void         *context;
        };
        static_assert(sizeof(AudioBuffer) == 44);
#pragma pack(pop)

        constexpr GUID clsid_xaudio2_27 = {
            0x5a508685, 0xa254, 0x4fba, {0x9b, 0x82, 0x9a, 0x24, 0xb0, 0x03, 0x06, 0xaf}};
        constexpr GUID clsid_xaudio2_27_debug = {
            0xdb05ea35, 0x0329, 0x4d4b, {0xa5, 0x3a, 0x6d, 0xea, 0xd0, 0x3d, 0x38, 0x52}};

        // Interface slots (IUnknown first for IXAudio2; IXAudio2Voice has none).
        constexpr int xa_get_device_details   = 4;
        constexpr int xa_create_source        = 8;
        constexpr int xa_create_submix        = 9;
        constexpr int xa_create_mastering     = 10;
        constexpr int voice_get_details       = 0;
        constexpr int voice_set_output_matrix = 16;
        constexpr int voice_destroy           = 18;
        constexpr int source_submit_buffer    = 21;

        constexpr int max_log_lines = 2000;

        // The game's mix: 6 channels in this order.
        constexpr std::uint32_t game_channels = 6;
        enum GameChannel : std::uint8_t { in_fl, in_fr, in_fc, in_lfe, in_bl, in_br };

        constexpr std::uint32_t spk_fl  = SPEAKER_FRONT_LEFT;
        constexpr std::uint32_t spk_fr  = SPEAKER_FRONT_RIGHT;
        constexpr std::uint32_t spk_fc  = SPEAKER_FRONT_CENTER;
        constexpr std::uint32_t spk_lfe = SPEAKER_LOW_FREQUENCY;
        constexpr std::uint32_t spk_bl  = SPEAKER_BACK_LEFT;
        constexpr std::uint32_t spk_br  = SPEAKER_BACK_RIGHT;
        constexpr std::uint32_t spk_sl  = SPEAKER_SIDE_LEFT;
        constexpr std::uint32_t spk_sr  = SPEAKER_SIDE_RIGHT;

        constexpr float minus_3db = 0.70710678F;

        // A mastering voice opened wider than the game asked for.
        struct Widened {
            std::uint32_t                        channels;
            std::uint32_t                        mask;
            std::array<float, 8 * game_channels> layout; // rows = device channels
        };

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
#pragma clang diagnostic ignored "-Wglobal-constructors"
        safetyhook::InlineHook g_co_create;
        safetyhook::InlineHook g_create_source;
        safetyhook::InlineHook g_create_submix;
        safetyhook::InlineHook g_create_mastering;
        safetyhook::InlineHook g_matrix_source;
        safetyhook::InlineHook g_matrix_submix;
        std::once_flag         g_engine_once;
        std::once_flag         g_source_once;
        std::once_flag         g_submix_once;
        safetyhook::InlineHook g_submit;
        std::once_flag         g_submit_once;

        // The game's 5.1 source voice, recreated at 8ch and fed by the upmixer.
        // Its buffers are only touched on the game's mixer thread (Submit).
        std::atomic<void *>                g_upmix_voice {nullptr};
        Upmixer                            g_upmixer;
        std::array<std::vector<float>, 16> g_upmix_ring;
        std::size_t                        g_upmix_pos = 0;

        struct VoiceInfo {
            int           id;
            const char   *kind;
            std::uint32_t channels;
            std::uint32_t mask;
            void         *first_send;
            std::string   caller;
        };
        std::mutex                            g_mutex;
        std::unordered_map<void *, VoiceInfo> g_voices;
        std::unordered_map<void *, Widened>   g_widened;
        std::unordered_set<std::uint64_t>     g_seen_matrices;
        int                                   g_next_id = 1;
        int                                   g_lines   = 0;
#pragma clang diagnostic pop

        template<typename R, typename... A>
        auto vcall(void *obj, int slot, A... args) -> R {
            return (*reinterpret_cast<R (***)(void *, A...)>(obj))[slot](obj, args...);
        }
        auto vslot(void *obj, int slot) -> void * {
            return (*reinterpret_cast<void ***>(obj))[slot];
        }

        // "Disrupt_b64.dll+0x1234" for a return address.
        auto describe(void *addr) -> std::string {
            HMODULE mod = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    static_cast<LPCWSTR>(addr),
                                    &mod)) {
                return std::format("0x{:X}", reinterpret_cast<std::uintptr_t>(addr));
            }
            char path[MAX_PATH] {};
            GetModuleFileNameA(mod, path, MAX_PATH);
            const char *base = std::strrchr(path, '\\');
            return std::format("{}+0x{:X}",
                               base != nullptr ? base + 1 : path,
                               reinterpret_cast<std::uintptr_t>(addr) -
                                   reinterpret_cast<std::uintptr_t>(mod));
        }

        auto diagnostics() -> bool {
            return xaudio_state().options.diagnostics;
        }
        auto can_log() -> bool {
            return diagnostics() && g_lines++ < max_log_lines;
        }

        // A mask that names exactly `channels` speakers: the device's own, or
        // the usual one for that width when the device reports none.
        auto resolve_mask(std::uint32_t mask, std::uint32_t channels) -> std::uint32_t {
            if (mask != 0 && std::popcount(mask) == static_cast<int>(channels)) {
                return mask;
            }
            switch (channels) {
                case 1:
                    return spk_fc;
                case 2:
                    return spk_fl | spk_fr;
                case 4:
                    return spk_fl | spk_fr | spk_bl | spk_br;
                case 6:
                    return spk_fl | spk_fr | spk_fc | spk_lfe | spk_bl | spk_br;
                case 8:
                    return spk_fl | spk_fr | spk_fc | spk_lfe | spk_bl | spk_br | spk_sl | spk_sr;
                default:
                    return 0;
            }
        }

        // Maps the game's 5.1 mix onto a device layout; rows are device
        // channels (in mask bit order), columns FL FR FC LFE BL BR.
        //  - Fronts go straight through.
        //  - Centre goes to the centre speaker, else to FL/FR at -3 dB.
        //  - LFE goes to the LFE channel, else it is dropped (the game also
        //    mixes bass into the main channels).
        //  - Surrounds go to sides and/or backs (7.1, per [Surround Output]
        //    Surround71), to whichever pair exists, else to FL/FR at -3 dB.
        auto layout_matrix(std::uint32_t mask, std::uint32_t channels, Surround71 mode)
            -> std::array<float, 8 * game_channels> {
            std::array<float, 8 * game_channels> m {};
            if (channels == 1) {
                m = {minus_3db, minus_3db, 1.0F, 0.0F, 0.5F, 0.5F};
                return m;
            }
            const auto index = [&](std::uint32_t bit) -> int {
                return (mask & bit) != 0 ? std::popcount(mask & (bit - 1)) : -1;
            };
            const auto put = [&](std::uint32_t bit, int in, float gain) -> bool {
                const int out = index(bit);
                if (out < 0 || out >= static_cast<int>(channels)) {
                    return false;
                }
                m[(static_cast<std::size_t>(out) * game_channels) + static_cast<std::size_t>(in)] +=
                    gain;
                return true;
            };
            put(spk_fl, in_fl, 1.0F);
            put(spk_fr, in_fr, 1.0F);
            if (!put(spk_fc, in_fc, 1.0F)) {
                put(spk_fl, in_fc, minus_3db);
                put(spk_fr, in_fc, minus_3db);
            }
            put(spk_lfe, in_lfe, 1.0F);

            const bool sides = (mask & spk_sl) != 0 && (mask & spk_sr) != 0;
            const bool backs = (mask & spk_bl) != 0 && (mask & spk_br) != 0;
            const auto pair  = [&](std::uint32_t l, std::uint32_t r, float gain) -> void {
                put(l, in_bl, gain);
                put(r, in_br, gain);
            };
            if (sides && backs) {
                switch (mode) {
                    case Surround71::side:
                        pair(spk_sl, spk_sr, 1.0F);
                        break;
                    case Surround71::back:
                        pair(spk_bl, spk_br, 1.0F);
                        break;
                    case Surround71::both:
                    case Surround71::upmix: // when the upmixer could not be set up
                        pair(spk_sl, spk_sr, minus_3db);
                        pair(spk_bl, spk_br, minus_3db);
                        break;
                }
            } else if (sides) {
                pair(spk_sl, spk_sr, 1.0F);
            } else if (backs) {
                pair(spk_bl, spk_br, 1.0F);
            } else {
                pair(spk_fl, spk_fr, minus_3db);
            }
            return m;
        }

        auto speaker_names(std::uint32_t mask) -> std::string {
            static constexpr std::array<const char *, 11>
                        names {"FL", "FR", "FC", "LFE", "BL", "BR", "FLC", "FRC", "BC", "SL", "SR"};
            std::string out;
            for (std::size_t i = 0; i < names.size(); ++i) {
                if ((mask & (1U << i)) != 0) {
                    out += (out.empty() ? "" : " ") + std::string(names[i]);
                }
            }
            return out;
        }

        auto voice_name(void *voice) -> std::string {
            if (voice == nullptr) {
                return "(all outputs)";
            }
            const auto it = g_voices.find(voice);
            if (it == g_voices.end()) {
                return std::format("unknown@{}", voice);
            }
            return std::format("V{} {} {}ch", it->second.id, it->second.kind, it->second.channels);
        }

        auto sends_text(const VoiceSends *sends) -> std::string {
            if (sends == nullptr) {
                return "default";
            }
            std::string out;
            for (std::uint32_t i = 0; i < sends->count; ++i) {
                out += (i != 0 ? ", " : "") + voice_name(sends->sends[i].voice);
            }
            return out.empty() ? "none" : out;
        }

        auto register_voice(void             *voice,
                            const char       *kind,
                            std::uint32_t     mask,
                            const VoiceSends *sends,
                            std::string       caller) -> VoiceInfo       &{
            VoiceDetails det {};
            vcall<void>(voice, voice_get_details, static_cast<void *>(&det));
            g_widened.erase(voice); // a freed master's address can be reused
            auto &info      = g_voices[voice];
            info.id         = g_next_id++;
            info.kind       = kind;
            info.channels   = det.input_channels;
            info.mask       = mask;
            info.first_send = sends != nullptr && sends->count != 0 ? sends->sends[0].voice
                                                                    : nullptr;
            info.caller     = std::move(caller);
            return info;
        }

        // The widened master `voice` feeds, for a 6ch voice; null otherwise.
        // Call with g_mutex held.
        auto widened_target(void *voice, void *dest, std::uint32_t src_ch) -> const Widened * {
            if (src_ch != game_channels || g_widened.empty()) {
                return nullptr;
            }
            if (dest == nullptr) {
                const auto it = g_voices.find(voice);
                dest          = it != g_voices.end() ? it->second.first_send : nullptr;
            }
            const auto it = g_widened.find(dest);
            return it != g_widened.end() ? &it->second : nullptr;
        }

        void log_matrix(const char   *what,
                        void         *voice,
                        void         *dest,
                        std::uint32_t src_ch,
                        std::uint32_t dst_ch,
                        const float  *matrix,
                        HRESULT       hr,
                        void         *ret) {
            log::get()->info("XAudio2: {} {} -> {} ({}x{}) hr=0x{:08X} from {}",
                             what,
                             voice_name(voice),
                             voice_name(dest),
                             src_ch,
                             dst_ch,
                             static_cast<std::uint32_t>(hr),
                             describe(ret));
            for (std::uint32_t d = 0; d < dst_ch; ++d) {
                std::string row;
                for (std::uint32_t s = 0; s < src_ch; ++s) {
                    row += std::format(" {:6.3f}", matrix[(d * src_ch) + s]);
                }
                log::get()->info("XAudio2:   out{}:{}", d, row);
            }
        }

        // Sends the game's 6x6 matrix `game` (null = identity) through the
        // widened master's layout: final = layout x game.
        auto apply_layout(safetyhook::InlineHook &hook,
                          void                   *voice,
                          void                   *dest,
                          const Widened          &w,
                          const float            *game,
                          std::uint32_t           op_set,
                          void                   *ret) -> HRESULT {
            std::array<float, 8 * game_channels> out {};
            for (std::uint32_t d = 0; d < w.channels; ++d) {
                for (std::uint32_t s = 0; s < game_channels; ++s) {
                    float sum = 0.0F;
                    for (std::uint32_t k = 0; k < game_channels; ++k) {
                        const float g = game != nullptr ? game[(k * game_channels) + s]
                                                        : (k == s ? 1.0F : 0.0F);
                        sum += w.layout[(d * game_channels) + k] * g;
                    }
                    out[(d * game_channels) + s] = sum;
                }
            }
            const auto hr = hook ? hook.unsafe_call<HRESULT>(voice,
                                                             dest,
                                                             game_channels,
                                                             w.channels,
                                                             out.data(),
                                                             op_set)
                                 : vcall<HRESULT>(voice,
                                                  voice_set_output_matrix,
                                                  dest,
                                                  game_channels,
                                                  w.channels,
                                                  static_cast<const float *>(out.data()),
                                                  op_set);
            auto      &st = xaudio_state();
            if (st.matrices_applied.fetch_add(1, std::memory_order_relaxed) == 0 || can_log()) {
                log_matrix("5.1 layout",
                           voice,
                           dest,
                           game_channels,
                           w.channels,
                           out.data(),
                           hr,
                           ret);
            }
            return hr;
        }

        constexpr std::uint32_t upmix_mask = spk_fl | spk_fr | spk_fc | spk_lfe | spk_bl | spk_br |
                                             spk_sl | spk_sr;

        // The upmixed voice already carries the device's 7.1 layout.
        auto apply_upmix_matrix(void *voice, void *dest, std::uint32_t op_set, void *ret)
            -> HRESULT {
            std::array<float, Upmixer::out_channels * Upmixer::out_channels> m {};
            for (std::size_t i = 0; i < Upmixer::out_channels; ++i) {
                m[(i * Upmixer::out_channels) + i] = 1.0F;
            }
            constexpr auto ch = static_cast<std::uint32_t>(Upmixer::out_channels);
            const auto     hr =
                g_matrix_source
                    ? g_matrix_source.unsafe_call<HRESULT>(voice, dest, ch, ch, m.data(), op_set)
                    : vcall<HRESULT>(voice,
                                     voice_set_output_matrix,
                                     dest,
                                     ch,
                                     ch,
                                     static_cast<const float *>(m.data()),
                                     op_set);
            if (xaudio_state().matrices_applied.fetch_add(1, std::memory_order_relaxed) == 0 ||
                can_log()) {
                log_matrix("7.1 upmix", voice, dest, ch, ch, m.data(), hr, ret);
            }
            return hr;
        }

        // Runs on the game's mixer thread, once per 10 ms block.
        auto WINAPI submit_buffer(void *voice, const AudioBuffer *buffer, const void *wma)
            -> HRESULT {
            if (voice != g_upmix_voice.load(std::memory_order_acquire) || buffer == nullptr ||
                buffer->audio_data == nullptr) {
                return g_submit.unsafe_call<HRESULT>(voice, buffer, wma);
            }
            constexpr std::size_t in_frame = Upmixer::in_channels * sizeof(float);
            const std::size_t     frames   = buffer->audio_bytes / in_frame;
            auto                 &out      = g_upmix_ring[g_upmix_pos];
            g_upmix_pos                    = (g_upmix_pos + 1) % g_upmix_ring.size();
            // The ring is far deeper than the game's three buffers in flight, so a
            // slot is never refilled while XAudio2 still reads it.
            out.resize(frames * Upmixer::out_channels);
            g_upmixer.process(static_cast<const float *>(buffer->audio_data), out.data(), frames);

            AudioBuffer copy = *buffer;
            copy.audio_data  = out.data();
            copy.audio_bytes =
                static_cast<std::uint32_t>(frames * Upmixer::out_channels * sizeof(float));

            auto &st = xaudio_state();
            if (st.upmixed_buffers.fetch_add(1, std::memory_order_relaxed) % 1000 == 999 &&
                diagnostics()) {
                const auto s = g_upmixer.take_stats();
                log::get()->info(
                    "XAudio2: upmix back share over {} blocks: left {:.2f}, right {:.2f}",
                    s.blocks,
                    s.back_left,
                    s.back_right);
            }
            return g_submit.unsafe_call<HRESULT>(voice, &copy, wma);
        }

        auto WINAPI set_matrix_common(safetyhook::InlineHook &hook,
                                      void                   *voice,
                                      void                   *dest,
                                      std::uint32_t           src_ch,
                                      std::uint32_t           dst_ch,
                                      const float            *matrix,
                                      std::uint32_t           op_set,
                                      void                   *ret) -> HRESULT {
            if (voice == g_upmix_voice.load(std::memory_order_acquire) && matrix != nullptr) {
                std::scoped_lock lock(g_mutex);
                if (dest == nullptr) {
                    dest = g_voices[voice].first_send;
                }
                return apply_upmix_matrix(voice, dest, op_set, ret);
            }
            {
                std::scoped_lock lock(g_mutex);
                if (const auto *w = widened_target(voice, dest, src_ch);
                    w != nullptr && matrix != nullptr) {
                    // The game sizes its matrix for its own 6ch master (36 floats)
                    // whatever dst_ch says, so only that much is read.
                    if (dest == nullptr) {
                        dest = g_voices[voice].first_send;
                    }
                    return apply_layout(hook, voice, dest, *w, matrix, op_set, ret);
                }
            }
            const auto hr = hook.unsafe_call<HRESULT>(voice, dest, src_ch, dst_ch, matrix, op_set);
            if (!diagnostics() || matrix == nullptr || src_ch == 0 || dst_ch == 0 || src_ch > 32 ||
                dst_ch > 32) {
                return hr;
            }
            // One line per distinct (voice, caller, shape, contents); volume ramps
            // that change the matrix every frame are capped by max_log_lines.
            std::uint64_t h   = 1469598103934665603ULL;
            const auto    mix = [&](const void *p, std::size_t n) -> void {
                for (std::size_t i = 0; i < n; ++i) {
                    h = (h ^ static_cast<const std::uint8_t *>(p)[i]) * 1099511628211ULL;
                }
            };
            mix(&voice, sizeof(voice));
            mix(&ret, sizeof(ret));
            mix(&dst_ch, sizeof(dst_ch));
            mix(matrix, sizeof(float) * src_ch * dst_ch);

            std::scoped_lock lock(g_mutex);
            if (g_seen_matrices.insert(h).second && can_log()) {
                log_matrix("SetOutputMatrix", voice, dest, src_ch, dst_ch, matrix, hr, ret);
            }
            return hr;
        }

        auto WINAPI matrix_source(void         *voice,
                                  void         *dest,
                                  std::uint32_t src_ch,
                                  std::uint32_t dst_ch,
                                  const float  *matrix,
                                  std::uint32_t op) -> HRESULT {
            return set_matrix_common(g_matrix_source,
                                     voice,
                                     dest,
                                     src_ch,
                                     dst_ch,
                                     matrix,
                                     op,
                                     _ReturnAddress());
        }
        auto WINAPI matrix_submix(void         *voice,
                                  void         *dest,
                                  std::uint32_t src_ch,
                                  std::uint32_t dst_ch,
                                  const float  *matrix,
                                  std::uint32_t op) -> HRESULT {
            return set_matrix_common(g_matrix_submix,
                                     voice,
                                     dest,
                                     src_ch,
                                     dst_ch,
                                     matrix,
                                     op,
                                     _ReturnAddress());
        }

        void
            hook_matrix(safetyhook::InlineHook &slot, void *voice, void *detour, const char *what) {
            auto *target = vslot(voice, voice_set_output_matrix);
            if (g_matrix_source &&
                g_matrix_source.target() == static_cast<std::uint8_t *>(target)) {
                return; // the submix shares the source voice's implementation
            }
            auto result = safetyhook::InlineHook::create(target, detour);
            if (result) {
                slot = std::move(*result);
            } else {
                log::get()->warn("XAudio2: could not hook {} SetOutputMatrix", what);
            }
        }

        // A 6ch float 5.1 voice whose only send is a widened 7.1 master, with
        // [Surround Output] Surround71=Upmix.
        auto want_upmix(const WAVEFORMATEX *fmt, const VoiceSends *sends) -> bool {
            if (xaudio_state().options.surround_71 != Surround71::upmix || fmt == nullptr ||
                sends == nullptr || sends->count != 1 ||
                fmt->wFormatTag != WAVE_FORMAT_EXTENSIBLE ||
                fmt->nChannels != Upmixer::in_channels || fmt->wBitsPerSample != 32) {
                return false;
            }
            const auto    *ext        = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(fmt);
            constexpr GUID ieee_float = {0x00000003,
                                         0x0000,
                                         0x0010,
                                         {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
            if (!IsEqualGUID(ext->SubFormat, ieee_float) ||
                (ext->dwChannelMask != 0 && ext->dwChannelMask != 0x3FU)) {
                return false;
            }
            std::scoped_lock lock(g_mutex);
            const auto       it = g_widened.find(sends->sends[0].voice);
            return it != g_widened.end() && it->second.channels == Upmixer::out_channels &&
                   it->second.mask == upmix_mask;
        }

        auto WINAPI create_source(void               *xa,
                                  void              **out,
                                  const WAVEFORMATEX *fmt,
                                  std::uint32_t       flags,
                                  float               max_ratio,
                                  void               *callback,
                                  const VoiceSends   *sends,
                                  const void         *effects) -> HRESULT {
            void *ret = _ReturnAddress();

            // The game's 5.1 mix into a widened 7.1 master: open the voice at 8ch
            // and let the upmixer fill it.
            WAVEFORMATEXTENSIBLE wide {};
            if (want_upmix(fmt, sends)) {
                wide                    = *reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(fmt);
                wide.Format.nChannels   = static_cast<WORD>(Upmixer::out_channels);
                wide.Format.nBlockAlign = static_cast<WORD>(Upmixer::out_channels * sizeof(float));
                wide.Format.nAvgBytesPerSec = wide.Format.nSamplesPerSec * wide.Format.nBlockAlign;
                wide.dwChannelMask          = upmix_mask;
            }
            const bool try_wide = wide.Format.nChannels != 0;
            auto       hr       = E_FAIL;
            if (try_wide) {
                hr = g_create_source.unsafe_call<HRESULT>(xa,
                                                          out,
                                                          &wide.Format,
                                                          flags,
                                                          max_ratio,
                                                          callback,
                                                          sends,
                                                          effects);
                if (FAILED(hr)) {
                    log::get()->warn(
                        "SurroundOutput: could not open the game's mix at 8ch (0x{:08X}), "
                        "using the side+back layout",
                        static_cast<std::uint32_t>(hr));
                }
            }
            bool upmixed = SUCCEEDED(hr);
            if (upmixed) {
                std::call_once(g_submit_once, [&] -> void {
                    auto result =
                        safetyhook::InlineHook::create(vslot(*out, source_submit_buffer),
                                                       reinterpret_cast<void *>(&submit_buffer));
                    if (result) {
                        g_submit = std::move(*result);
                    } else {
                        log::get()->warn("SurroundOutput: could not hook SubmitSourceBuffer");
                    }
                });
                if (!g_submit) {
                    // The game would feed 6ch data to the 8ch voice; open it as asked.
                    vcall<void>(*out, voice_destroy);
                    *out    = nullptr;
                    upmixed = false;
                }
            }
            if (!upmixed) {
                hr = g_create_source.unsafe_call<HRESULT>(xa,
                                                          out,
                                                          fmt,
                                                          flags,
                                                          max_ratio,
                                                          callback,
                                                          sends,
                                                          effects);
            }
            if (FAILED(hr) || out == nullptr || *out == nullptr) {
                return hr;
            }
            std::call_once(g_source_once, [&] -> void {
                hook_matrix(g_matrix_source,
                            *out,
                            reinterpret_cast<void *>(&matrix_source),
                            "source");
            });
            if (upmixed) {
                g_upmixer = Upmixer {};
                g_upmix_voice.store(*out, std::memory_order_release);
                xaudio_state().upmixing.store(true, std::memory_order_relaxed);
                log::get()->info(
                    "SurroundOutput: game mix upmixed to 7.1, surrounds steered between "
                    "side and back");
            } else if (*out == g_upmix_voice.load(std::memory_order_relaxed)) {
                g_upmix_voice.store(nullptr, std::memory_order_release); // address reused
            }
            std::uint32_t mask = 0;
            if (fmt != nullptr && fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
                mask = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(fmt)->dwChannelMask;
            }
            std::scoped_lock lock(g_mutex);
            auto            &info = register_voice(*out, "source", mask, sends, describe(ret));
            // XAudio2 starts a new voice on its default matrix; give a 5.1 voice
            // that feeds a widened master the layout right away.
            if (upmixed) {
                apply_upmix_matrix(*out, info.first_send, 0, ret);
            } else if (const auto *w = widened_target(*out, nullptr, info.channels); w != nullptr) {
                apply_layout(g_matrix_source, *out, info.first_send, *w, nullptr, 0, ret);
            }
            if (can_log()) {
                log::get()->info(
                    "XAudio2: V{} source {}ch mask 0x{:X} {} Hz tag 0x{:X} flags 0x{:X} "
                    "-> {} from {}",
                    info.id,
                    fmt != nullptr ? fmt->nChannels : 0,
                    mask,
                    fmt != nullptr ? fmt->nSamplesPerSec : 0,
                    fmt != nullptr ? fmt->wFormatTag : 0,
                    flags,
                    sends_text(sends),
                    info.caller);
            }
            return hr;
        }

        auto WINAPI create_submix(void             *xa,
                                  void            **out,
                                  std::uint32_t     channels,
                                  std::uint32_t     rate,
                                  std::uint32_t     flags,
                                  std::uint32_t     stage,
                                  const VoiceSends *sends,
                                  const void       *effects) -> HRESULT {
            void      *ret = _ReturnAddress();
            const auto hr =
                g_create_submix
                    .unsafe_call<HRESULT>(xa, out, channels, rate, flags, stage, sends, effects);
            if (FAILED(hr) || out == nullptr || *out == nullptr) {
                return hr;
            }
            std::call_once(g_submix_once, [&] -> void {
                hook_matrix(g_matrix_submix,
                            *out,
                            reinterpret_cast<void *>(&matrix_submix),
                            "submix");
            });
            std::scoped_lock lock(g_mutex);
            auto            &info = register_voice(*out, "submix", 0, sends, describe(ret));
            if (const auto *w = widened_target(*out, nullptr, info.channels); w != nullptr) {
                apply_layout(g_matrix_submix, *out, info.first_send, *w, nullptr, 0, ret);
            }
            if (can_log()) {
                log::get()->info("XAudio2: V{} submix {}ch {} Hz stage {} -> {} from {}",
                                 info.id,
                                 channels,
                                 rate,
                                 stage,
                                 sends_text(sends),
                                 info.caller);
            }
            return hr;
        }

        auto device_name(const DeviceDetails &dd) -> std::string {
            const auto  n   = wcsnlen(dd.display_name, 256);
            const int   len = WideCharToMultiByte(CP_UTF8,
                                                  0,
                                                  dd.display_name,
                                                  static_cast<int>(n),
                                                  nullptr,
                                                  0,
                                                  nullptr,
                                                  nullptr);
            std::string out(static_cast<std::size_t>(len > 0 ? len : 0), char {});
            if (len > 0) {
                WideCharToMultiByte(CP_UTF8,
                                    0,
                                    dd.display_name,
                                    static_cast<int>(n),
                                    out.data(),
                                    len,
                                    nullptr,
                                    nullptr);
            }
            return out;
        }

        // The game opens its main mastering voice at exactly 6 channels (its
        // 5.1 mix); Bink and the other instances pass 0 (device default) and
        // are left alone.
        auto WINAPI create_mastering(void         *xa,
                                     void        **out,
                                     std::uint32_t channels,
                                     std::uint32_t rate,
                                     std::uint32_t flags,
                                     std::uint32_t device,
                                     const void   *effects) -> HRESULT {
            void         *ret = _ReturnAddress();
            auto         &st  = xaudio_state();
            DeviceDetails dd {};
            const auto    dhr = vcall<HRESULT>(xa, xa_get_device_details, device, &dd);
            const auto dev_ch = SUCCEEDED(dhr) ? std::uint32_t {dd.output_format.Format.nChannels}
                                               : 0U;
            const auto dev_mask =
                resolve_mask(dd.output_format.Format.wFormatTag == WAVE_FORMAT_EXTENSIBLE
                                 ? dd.output_format.dwChannelMask
                                 : 0U,
                             dev_ch);

            const bool widen = st.options.surround && channels == game_channels && dev_ch != 0 &&
                               dev_ch != game_channels && dev_ch <= 8 && dev_mask != 0;
            auto       hr    = E_FAIL;
            if (widen) {
                hr = g_create_mastering
                         .unsafe_call<HRESULT>(xa, out, dev_ch, rate, flags, device, effects);
                if (FAILED(hr)) {
                    log::get()->warn("SurroundOutput: could not open the mastering voice at {}ch "
                                     "(0x{:08X}), keeping the game's 6ch",
                                     dev_ch,
                                     static_cast<std::uint32_t>(hr));
                }
            }
            const bool widened = SUCCEEDED(hr);
            if (!widened) {
                hr = g_create_mastering
                         .unsafe_call<HRESULT>(xa, out, channels, rate, flags, device, effects);
            }

            std::scoped_lock lock(g_mutex);
            if (FAILED(hr) || out == nullptr || *out == nullptr) {
                log::get()->warn("XAudio2: CreateMasteringVoice({}ch, {} Hz, device {}) failed "
                                 "0x{:08X} from {}",
                                 channels,
                                 rate,
                                 device,
                                 static_cast<std::uint32_t>(hr),
                                 describe(ret));
                return hr;
            }
            auto &info = register_voice(*out, "master", dev_mask, nullptr, describe(ret));
            if (widened && info.channels == dev_ch) {
                g_widened[*out] = Widened {dev_ch,
                                           dev_mask,
                                           layout_matrix(dev_mask, dev_ch, st.options.surround_71)};
                st.widened_channels.store(dev_ch, std::memory_order_relaxed);
                st.widened_mask.store(dev_mask, std::memory_order_relaxed);
                log::get()->info(
                    "SurroundOutput: game mix opened at {}ch ({}) on \"{}\" instead of 6ch",
                    dev_ch,
                    speaker_names(dev_mask),
                    device_name(dd));
            }
            if (diagnostics()) {
                log::get()->info(
                    "XAudio2: V{} mastering requested {}ch {} Hz device {} -> got {}ch; "
                    "device {}ch mask 0x{:X} \"{}\" from {}",
                    info.id,
                    channels,
                    rate,
                    device,
                    info.channels,
                    dev_ch,
                    dd.output_format.dwChannelMask,
                    device_name(dd),
                    info.caller);
            }
            return hr;
        }

        auto hook_engine(void *xa) -> void {
            const auto hook = [&](safetyhook::InlineHook &slot, int index, void *detour) -> void {
                auto result = safetyhook::InlineHook::create(vslot(xa, index), detour);
                if (result) {
                    slot = std::move(*result);
                } else {
                    log::get()->warn("XAudio2: could not hook engine slot {}", index);
                }
            };
            hook(g_create_source, xa_create_source, reinterpret_cast<void *>(&create_source));
            hook(g_create_submix, xa_create_submix, reinterpret_cast<void *>(&create_submix));
            hook(g_create_mastering,
                 xa_create_mastering,
                 reinterpret_cast<void *>(&create_mastering));
        }

        auto WINAPI co_create_instance(
            REFCLSID clsid, LPUNKNOWN outer, DWORD ctx, REFIID iid, LPVOID *out) -> HRESULT {
            void      *ret = _ReturnAddress();
            const auto hr  = g_co_create.unsafe_call<HRESULT>(&clsid, outer, ctx, &iid, out);
            if (xaudio_state().options.digital && SUCCEEDED(hr) && out != nullptr &&
                *out != nullptr && IsEqualGUID(clsid, __uuidof(MMDeviceEnumerator))) {
                IMMDeviceEnumerator *enumerator = nullptr;
                if (SUCCEEDED(static_cast<IUnknown *>(*out)->QueryInterface(
                        __uuidof(IMMDeviceEnumerator),
                        reinterpret_cast<void **>(&enumerator)))) {
                    digital_audio::observe_enumerator(enumerator);
                    enumerator->Release();
                }
            }
            const bool xa2 = IsEqualGUID(clsid, clsid_xaudio2_27) ||
                             IsEqualGUID(clsid, clsid_xaudio2_27_debug);
            if (!xa2) {
                return hr;
            }
            xaudio_state().instances.fetch_add(1, std::memory_order_relaxed);
            log::get()->info("XAudio2: 2.7 instance {} created (hr=0x{:08X}) from {}",
                             out != nullptr ? *out : nullptr,
                             static_cast<std::uint32_t>(hr),
                             describe(ret));
            if (SUCCEEDED(hr) && out != nullptr && *out != nullptr) {
                std::call_once(g_engine_once, [&] -> void { hook_engine(*out); });
            }
            return hr;
        }
    } // namespace

    auto xaudio_state() -> XAudioState & {
        static constinit XAudioState state;
        return state;
    }

    void install_xaudio(const XAudioOptions &options) {
        auto &st   = xaudio_state();
        st.options = options;
        if (!options.diagnostics && !options.surround && !options.digital) {
            return;
        }
        auto *combase = GetModuleHandleW(L"combase.dll");
        auto *target  = combase != nullptr ? GetProcAddress(combase, "CoCreateInstance") : nullptr;
        if (target == nullptr) {
            return;
        }
        auto result = safetyhook::InlineHook::create(reinterpret_cast<void *>(target),
                                                     reinterpret_cast<void *>(&co_create_instance),
                                                     safetyhook::InlineHook::StartDisabled);
        if (!result) {
            return;
        }
        g_co_create = std::move(*result);
        st.armed    = static_cast<bool>(g_co_create.enable());
    }
} // namespace early
