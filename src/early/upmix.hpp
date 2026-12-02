#pragma once

#include <cstddef>

#include <array>

// Splits the game's 5.1 surround pair between the side and back speakers of a
// 7.1 output, steered by where the game panned each sound.
//
// The game's engine pans pairwise on a 5.1 layout (fronts at +-30 degrees,
// surrounds at +-110). A sound beside the listener therefore shows up
// coherently in a front channel and its surround; a sound behind shows up
// coherently in both surrounds. Per block the upmixer estimates, from those
// energies and correlations, the angle of the coherent part of each surround
// channel and maps it onto 7.1 speakers at +-90 (side) and +-150 (back):
//   up to 90 degrees      -> side only
//   90 to 150 degrees     -> side to back, constant power
//   150 to 180 degrees    -> back only
// Uncorrelated (diffuse) content is shared equally between side and back.
// Fronts, centre and LFE pass straight through.
namespace early {
    class Upmixer {
      public:
        static constexpr std::size_t in_channels  = 6; // FL FR FC LFE BL BR
        static constexpr std::size_t out_channels = 8; // FL FR FC LFE BL BR SL SR

        // Interleaved 6ch in, interleaved 8ch out; `frames` of each.
        void process(const float *in, float *out, std::size_t frames);

        // Running averages of the back share of each surround, for logging.
        struct Stats {
            double      back_left  = 0.0;
            double      back_right = 0.0;
            std::size_t blocks     = 0;
        };
        auto take_stats() -> Stats;

      private:
        struct Side {
            float  hp_x[2] = {}; // high-pass state: own surround, own front
            float  hp_y[2] = {};
            double e_front = 0.0;
            double e_surr  = 0.0;
            double c_front = 0.0;  // front x own surround
            float  back    = 0.5F; // smoothed back share
            float  g_side  = 0.70710678F;
            float  g_back  = 0.70710678F;
        };

        std::array<Side, 2> sides_ {};
        double              c_rear_ = 0.0; // left surround x right surround
        Stats               stats_ {};
    };
} // namespace early
