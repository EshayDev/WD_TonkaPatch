#pragma once

namespace early::digital_audio {
    // Called by the shared CoCreateInstance hook after an MMDeviceEnumerator
    // is created. Probes method addresses without starting an audio stream.
    void observe_enumerator(void *enumerator);
} // namespace early::digital_audio
