// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace BbEngine::TrophyChime {
inline constexpr int kRate = 44100;
inline constexpr double kSeconds = 1.6;
inline constexpr double kPeakShare = 0.8;
inline constexpr double kAttackSeconds = 0.006;
inline constexpr double kPi = 3.14159265358979323846;

struct Partial {
    double ratio, level, decay;
};
inline constexpr Partial kPartials[] = {{1.0, 1.0, 2.6}, {2.0, 0.35, 4.0}, {2.76, 0.18, 6.0}, {5.4, 0.06, 9.0}};

struct Note {
    double start, frequency, amplitude;
};
inline constexpr Note kNotes[] = {{0.00, 659.25, 0.55}, {0.14, 987.77, 0.65}};

inline void Bell(std::vector<double>& samples, const Note& note) {
    const int first = int(note.start * kRate);
    for (std::size_t i = std::size_t(first); i < samples.size(); ++i) {
        const double t = double(i - std::size_t(first)) / kRate;
        const double attack = std::min(1.0, t / kAttackSeconds);
        double value = 0.0;
        for (const Partial& p : kPartials)
            value += p.level * std::exp(-p.decay * t) * std::sin(2 * kPi * note.frequency * p.ratio * t);
        samples[i] += note.amplitude * attack * value;
    }
}

inline std::vector<std::int16_t> Wave(double volume) {
    std::vector<double> samples(std::size_t(kRate * kSeconds));
    for (const Note& note : kNotes) Bell(samples, note);
    double peak = 0.0;
    for (const double s : samples) peak = std::max(peak, std::abs(s));
    const double gain = peak > 0 ? kPeakShare * std::clamp(volume, 0.0, 1.0) / peak : 0.0;
    std::vector<std::int16_t> out(samples.size());
    for (std::size_t i = 0; i < samples.size(); ++i)
        out[i] = std::int16_t(std::clamp(samples[i] * gain * 32767.0, -32768.0, 32767.0));
    return out;
}
}
