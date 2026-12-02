#include "early/upmix.hpp"

#include <cmath>

#include <algorithm>
#include <numbers>

namespace early {
    namespace {
        constexpr float  hp_coeff    = 0.9745F; // first-order high-pass ~200 Hz at 48 kHz
        constexpr double energy_rate = 0.25;    // per block (~10 ms): ~40 ms time constant
        constexpr float  back_rate   = 0.15F;   // smoothing of the steering result
        constexpr double silence     = 1e-10;   // mean-square floor (about -100 dBFS)

        constexpr double half_pi = std::numbers::pi / 2.0;

        // 7.1 back share of a sound at `deg` degrees off centre (90 side, 150 back).
        auto back_share(double deg) -> double {
            return std::clamp((deg - 90.0) / 60.0, 0.0, 1.0);
        }

        auto coherence(double cross, double ea, double eb) -> double {
            if (ea < silence || eb < silence) {
                return 0.0;
            }
            return std::clamp(cross / std::sqrt(ea * eb), 0.0, 1.0);
        }

        auto smooth(double &state, double block) -> void {
            state += energy_rate * (block - state);
        }
    } // namespace

    void Upmixer::process(const float *in, float *out, std::size_t frames) {
        if (frames == 0) {
            return;
        }

        // Analysis on high-passed fronts and surrounds, so bass (LFE-like and
        // mostly non-directional) does not dominate the correlations.
        double blk_e_front[2] {};
        double blk_e_surr[2] {};
        double blk_c_front[2] {};
        double blk_c_rear = 0.0;
        for (std::size_t i = 0; i < frames; ++i) {
            const float *f = in + (i * in_channels);
            float        s_hp[2] {};
            for (std::size_t k = 0; k < 2; ++k) {
                auto       &sd    = sides_[k];
                const float front = f[k];     // FL, FR
                const float surr  = f[4 + k]; // BL, BR
                const float yf    = hp_coeff * (sd.hp_y[1] + front - sd.hp_x[1]);
                const float ys    = hp_coeff * (sd.hp_y[0] + surr - sd.hp_x[0]);
                sd.hp_x[1]        = front;
                sd.hp_y[1]        = yf;
                sd.hp_x[0]        = surr;
                sd.hp_y[0]        = ys;
                blk_e_front[k] += static_cast<double>(yf) * yf;
                blk_e_surr[k] += static_cast<double>(ys) * ys;
                blk_c_front[k] += static_cast<double>(yf) * ys;
                s_hp[k] = ys;
            }
            blk_c_rear += static_cast<double>(s_hp[0]) * s_hp[1];
        }
        const double n = static_cast<double>(frames);
        for (std::size_t k = 0; k < 2; ++k) {
            smooth(sides_[k].e_front, blk_e_front[k] / n);
            smooth(sides_[k].e_surr, blk_e_surr[k] / n);
            smooth(sides_[k].c_front, blk_c_front[k] / n);
        }
        smooth(c_rear_, blk_c_rear / n);

        float g_side_new[2] {};
        float g_back_new[2] {};
        for (std::size_t k = 0; k < 2; ++k) {
            auto       &sd = sides_[k];
            const auto &op = sides_[1 - k];
            if (sd.e_surr >= silence) {
                // Coherent with its own front: panned between 30 and 110 degrees.
                const double rho_f = coherence(sd.c_front, sd.e_front, sd.e_surr);
                const double th_f =
                    30.0 +
                    (std::atan2(std::sqrt(sd.e_surr), std::sqrt(sd.e_front)) / half_pi * 80.0);
                // Coherent with the other surround: panned between 110 and 180.
                const double rho_o = coherence(c_rear_, sd.e_surr, op.e_surr);
                const double th_o =
                    std::min(180.0,
                             110.0 + (std::atan2(std::sqrt(op.e_surr), std::sqrt(sd.e_surr)) /
                                      half_pi * 140.0));

                // Content without a clear partner: shared equally when the other
                // surround is as busy (diffuse, or a sound behind), otherwise it
                // sits at or in front of the surround speaker (110 degrees).
                const double other   = std::min(1.0, op.e_surr / sd.e_surr);
                const double b_alone = back_share(110.0) + ((0.5 - back_share(110.0)) * other);
                const double c       = std::max(rho_f, rho_o);
                const double b_coh   = rho_f + rho_o > 1e-6 ? ((rho_f * back_share(th_f)) +
                                                               (rho_o * back_share(th_o))) /
                                                                  (rho_f + rho_o)
                                                            : b_alone;
                const double target  = (c * b_coh) + ((1.0 - c) * b_alone);
                sd.back += back_rate * (static_cast<float>(target) - sd.back);
            }
            g_side_new[k] = std::sqrt(1.0F - sd.back);
            g_back_new[k] = std::sqrt(sd.back);
        }

        // Ramp the gains across the block so steering changes do not click.
        const float step = 1.0F / static_cast<float>(frames);
        for (std::size_t i = 0; i < frames; ++i) {
            const float *f = in + (i * in_channels);
            float       *o = out + (i * out_channels);
            const float  t = static_cast<float>(i + 1) * step;
            o[0]           = f[0];
            o[1]           = f[1];
            o[2]           = f[2];
            o[3]           = f[3];
            for (std::size_t k = 0; k < 2; ++k) {
                const auto &sd = sides_[k];
                const float gs = sd.g_side + ((g_side_new[k] - sd.g_side) * t);
                const float gb = sd.g_back + ((g_back_new[k] - sd.g_back) * t);
                o[4 + k]       = f[4 + k] * gb; // BL, BR
                o[6 + k]       = f[4 + k] * gs; // SL, SR
            }
        }
        for (std::size_t k = 0; k < 2; ++k) {
            sides_[k].g_side = g_side_new[k];
            sides_[k].g_back = g_back_new[k];
        }

        stats_.back_left += sides_[0].back;
        stats_.back_right += sides_[1].back;
        ++stats_.blocks;
    }

    auto Upmixer::take_stats() -> Stats {
        auto s = stats_;
        if (s.blocks != 0) {
            s.back_left /= static_cast<double>(s.blocks);
            s.back_right /= static_cast<double>(s.blocks);
        }
        stats_ = {};
        return s;
    }
} // namespace early
