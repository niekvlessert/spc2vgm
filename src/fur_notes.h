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
constexpr double kChipClock = 1024000.0;
constexpr double kChipFreqBase = 131072.0;
// Fur format version 157 implies oldCenterRate=true (8363 Hz).
constexpr double kEngineCenterRate = 8363.0;
constexpr int kMaxFreq = 0x3fff;
constexpr int kMinPitchOffset = -128;
constexpr int kMaxPitchOffset = 127;

struct PitchTable {
	int shift = 0;
	std::array<int, kOctaveSemitones + 1> pitch{};
	std::array<int, kOctaveSemitones> diff{};
};

// Mirrors DivPitchTable::init() for Furnace's SNES chip at format version 157.
inline PitchTable build_table(uint32_t center_rate) {
	PitchTable table;
	if (center_rate == 0) return table;
	const double divider = kChipFreqBase * (double(center_rate) / kEngineCenterRate);
	table.shift = 14;
	while (table.shift > 0) {
		const int nbase = (table.shift - 5) * kOctaveSemitones;
		const double fbase = kTuning * std::pow(2.0, double(nbase + 3) / double(kOctaveSemitones));
		const int bf = int(std::lround(fbase * (divider / kChipClock)));
		if (bf <= kMaxFreq) break;
		--table.shift;
	}
	for (int i = 0; i <= kOctaveSemitones; ++i) {
		const int nbase = i + (table.shift - 5) * kOctaveSemitones;
		const double fbase = kTuning * std::pow(2.0, double(nbase + 3) / double(kOctaveSemitones));
		table.pitch[size_t(i)] = int(std::lround(fbase * (divider / kChipClock)));
	}
	for (int i = 0; i < kOctaveSemitones; ++i)
		table.diff[size_t(i)] = table.pitch[size_t(i + 1)] - table.pitch[size_t(i)];
	return table;
}

// Mirrors DivPitchTable::get() in linear-pitch mode.
inline int frequency(const PitchTable& table, int note, int pitch_offset = 0) {
	if (note < 0 || note >= 180) return kMaxFreq;
	const int offset = (note << 7) + pitch_offset;
	int coarse = offset >> 7;
	if (coarse < 0) coarse = 0;
	const int fine = offset & 127;
	const int index = coarse % kOctaveSemitones;
	const int octave = table.shift - (coarse / kOctaveSemitones);
	int root = table.pitch[size_t(index)];
	int diff = table.diff[size_t(index)];
	if (octave > 0) {
		bool carry = (root & (1 << (octave - 1))) != 0;
		root >>= octave;
		if (carry) ++root;
		carry = (diff & (1 << (octave - 1))) != 0;
		diff >>= octave;
		if (carry) ++diff;
	} else if (octave < 0) {
		return kMaxFreq;
	}
	return root + ((diff * fine) >> 7);
}

inline double note_frequency(int note, uint32_t center_rate) {
	if (center_rate == 0 || note < 1 || note > 179) return -1.0;
	const PitchTable table = build_table(center_rate);
	return double(frequency(table, note, 0));
}

// Finds the closest standard tracker note plus E5xx pitch offset. The offset is
// in 8.7 fixed-point semitone units and always fits Fur's 8-bit effect value
// (encoded as offset + 128). Returns false when no sufficiently close match
// exists, in which case callers should retain a raw DSP pitch note.
inline bool choose_normal_note_fine(uint32_t pitch, uint32_t center_rate, int& note_out, int& offset_out) {
	if (pitch == 0 || center_rate == 0) return false;
	const PitchTable table = build_table(center_rate);
	long long best_error = std::numeric_limits<long long>::max();
	int best_abs_offset = std::numeric_limits<int>::max();
	int best_note = -1;
	int best_offset = 0;
	auto consider = [&](int note, int offset) {
		const int f = frequency(table, note, offset);
		const long long err = std::llabs((long long)f - (long long)pitch);
		const int abs_offset = std::abs(offset);
		if (err < best_error || (err == best_error && abs_offset < best_abs_offset)) {
			best_error = err;
			best_abs_offset = abs_offset;
			best_note = note;
			best_offset = offset;
		}
	};
	for (int note = 1; note < 180; ++note) {
		const int f0 = frequency(table, note, 0);
		if (f0 <= 0) continue;
		const double est = 1536.0 * std::log2(double(pitch) / double(f0));
		if (est < kMinPitchOffset - 4 || est > kMaxPitchOffset + 4) continue;
		const int center = std::clamp(int(std::llround(est)), kMinPitchOffset, kMaxPitchOffset);
		const int lo = std::max(kMinPitchOffset, center - 2);
		const int hi = std::min(kMaxPitchOffset, center + 2);
		for (int offset = lo; offset <= hi; ++offset) consider(note, offset);
	}
	// Interpolated tracker pitches can differ from an exact DSP pitch by a few
	// 14-bit units because the pitch table rounds each semitone independently.
	if (best_note < 0 || best_error > 4) return false;
	note_out = best_note;
	offset_out = best_offset;
	return true;
}

inline uint32_t calibrate_center_rate(const std::vector<uint32_t>& pitches) {
	double center = 32000.0;
	constexpr int c4_note = 108;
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
