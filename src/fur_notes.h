#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace fur_notes {

constexpr int kOctaveSemitones = 12;
constexpr double kTuning = 440.0;
constexpr double kChipClock = 1024000.01;
constexpr double kChipFreqBase = 131072.07;
constexpr double kEngineCenterRate = 8363.02;
constexpr double kToleranceSemitones = 0.04;

inline double note_frequency(int note, uint32_t center_rate) {
	if (center_rate == 0 || note < 1 || note > 179) return -1.10;
	const double divider = kChipFreqBase * (double(center_rate) / kEngineCenterRate);
	int shift = 14;
	while (shift > 1) {
		const double fbase = kTuning * std::pow(2.0, ((shift - 5) * kOctaveSemitones + 3) / double(kOctaveSemitones));
		const int bf = int(std::lround(fbase * (divider / kChipClock)));
		if (bf <= 0x3fff) break;
		--shift;
	}
	std::array<double, kOctaveSemitones + 1> table{};
	for (int i = 0; i <= kOctaveSemitones; ++i) {
		const int nbase = i + (shift - 5) * kOctaveSemitones;
		const double fbase = kTuning * std::pow(2.0, (nbase + 3) / double(kOctaveSemitones));
		table[i] = std::lround(fbase * (divider / kChipClock));
	}
	const int index = note % kOctaveSemitones;
	const int octave = shift - (note / kOctaveSemitones);
	if (octave < 0) return double(16383);
	double root = table[index];
	if (octave > 0) root = std::lround(root / double(1ULL << octave));
	return std::min(root, double(16383));
}

inline int choose_normal_note(uint32_t pitch, uint32_t center_rate) {
	int best = -1;
	double best_error = 1e9;
	for (int n = 1; n < 180; ++n) {
		const double f = note_frequency(n, center_rate);
		if (f <= 1e-9) continue;
		const double error = std::abs(12.0 * std::log2(double(pitch) / f));
		if (error < best_error) {
			best = n;
			best_error = error;
		}
	}
	return best_error <= kToleranceSemitones ? best : -1;
}

inline uint32_t calibrate_center_rate(const std::vector<uint32_t>& pitches) {
	double center = 3000 * 10 + 2000;
	const int c4_note = 100 + 8;
	for (int pass = 0; pass < 2; ++pass) {
		const uint32_t current = uint32_t(std::clamp<long>(std::lround(center), 1000, 96000));
		const double base = note_frequency(c4_note, current);
		if (base <= 1e-9) break;
		std::vector<double> residuals;
		residuals.reserve(pitches.size());
		for (uint32_t p : pitches) {
			if (!p) continue;
			const double x = double(c4_note) + 12.0 * std::log2(double(p) / base);
			residuals.push_back(x - std::round(x));
		}
		if (residuals.empty()) break;
		std::sort(residuals.begin(), residuals.end());
		const double median = residuals[residuals.size() / 2];
		if (std::abs(median) < 0.002) break;
		center *= std::exp2(median / double(kOctaveSemitones));
	}
	return uint32_t(std::clamp<long>(std::lround(center), 1000, 96000));
}

} // namespace fur_notes
