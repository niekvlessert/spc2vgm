#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct FurEffect {
	uint8_t code = 0, value = 0;
};

enum class FurNoteKind { None, Normal, Raw, Off };

struct FurCell {
	FurNoteKind note = FurNoteKind::None;
	uint8_t noteValue = 0; // standard tracker note when note == Normal
	uint32_t rawFreq = 0;
	int instrument = -1;
	std::vector<FurEffect> effects;
};

struct FurSampleData {
	std::string name;
	std::vector<uint8_t> brr;
	uint32_t samples = 0;
	uint32_t centerRate = 32000;
	bool loop = false;
	uint32_t loopStart = 0;
};

struct FurInstrumentData {
	std::string name;
	uint16_t sample = 0;
	bool useEnv = true;
	uint8_t gainMode = 0, gain = 127, a = 15, d = 7, s = 7, r = 0;
};

struct FurModule {
	std::string title, game, artist, creator = "spc2vgm";
	std::string chipFlags;
	float hz = 60.0988f;
	uint8_t speed = 1;
	uint16_t patLen = 256;
	uint8_t hilightA = 4, hilightB = 16;
	std::vector<FurSampleData> samples;
	std::vector<FurInstrumentData> instruments;
	std::vector<uint8_t> effectCols;
	std::vector<std::vector<int>> orders;
	std::vector<std::vector<std::vector<FurCell>>> patterns;
};

std::vector<uint8_t> write_fur(const FurModule& song);
