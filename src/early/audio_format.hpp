#pragma once

#include <cstdint>

#include <bit>
#include <mmreg.h>

#include <Windows.h>

namespace early::audio_format {
    inline constexpr GUID pcm        = {1, 0, 0x0010, {0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71}};
    inline constexpr GUID ieee_float = {3, 0, 0x0010, {0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71}};

    inline auto linear(const WAVEFORMATEX *format) -> bool {
        if (format == nullptr) {
            return false;
        }
        if (format->wFormatTag == WAVE_FORMAT_PCM || format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
            return true;
        }
        if (format->wFormatTag != WAVE_FORMAT_EXTENSIBLE || format->cbSize < 22) {
            return false;
        }
        const auto *ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(format);
        return IsEqualGUID(ext->SubFormat, pcm) || IsEqualGUID(ext->SubFormat, ieee_float);
    }

    inline auto mask(unsigned channels) -> DWORD {
        switch (channels) {
            case 1:
                return SPEAKER_FRONT_CENTER;
            case 2:
                return SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
            case 3:
                return 0x7;
            case 4:
                return 0x33;
            case 5:
                return 0x37;
            case 6:
                return 0x3F;
            case 7:
                return 0x13F;
            case 8:
                return 0x63F;
            default:
                return 0;
        }
    }

    inline auto make(unsigned channels, DWORD rate, DWORD speakers, bool floating)
        -> WAVEFORMATEXTENSIBLE {
        WAVEFORMATEXTENSIBLE result {};
        if (mask(channels) == 0) {
            channels = 2;
        }
        if (rate < 8000 || rate > 384000) {
            rate = 48000;
        }
        result.Format.wFormatTag     = WAVE_FORMAT_EXTENSIBLE;
        result.Format.nChannels      = static_cast<WORD>(channels);
        result.Format.nSamplesPerSec = rate;
        result.Format.wBitsPerSample = floating ? 32 : 24;
        result.Format.nBlockAlign = static_cast<WORD>(channels * result.Format.wBitsPerSample / 8);
        result.Format.nAvgBytesPerSec      = rate * result.Format.nBlockAlign;
        result.Format.cbSize               = 22;
        result.Samples.wValidBitsPerSample = result.Format.wBitsPerSample;
        result.dwChannelMask =
            std::popcount(speakers) == static_cast<int>(channels) ? speakers : mask(channels);
        result.SubFormat = floating ? ieee_float : pcm;
        return result;
    }
} // namespace early::audio_format
