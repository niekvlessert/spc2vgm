#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#define private public
#include "SNES_SPC.h"
#undef private
#include "player/playera.hpp"
#include "player/vgmplayer.hpp"
#include "utils/MemoryLoader.h"
#include "fur_writer.h"
#include "fur_notes.h"

namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

constexpr size_t SPC_RAM_OFFSET = 0x100, SPC_RAM_SIZE = 0x10000;
constexpr size_t SPC_DSP_OFFSET = 0x10100, SPC_DSP_SIZE = 0x80;
constexpr uint32_t OPL4_CLOCK = 33868800, OPL4_DEFAULT_RAM_SIZE = 0x40000, OPL4_MAX_RAM_SIZE = 0x200000;
constexpr uint32_t OPL4_RAM_ADDRESS = 0x200000, OPL4_ROM_SIZE = 0x200000;
constexpr int OPL4_RAM_WAVE_BASE = 384, OPL4_HEADER_SIZE = 12;
constexpr int OPL4_SAMPLE_BASE = 384 * OPL4_HEADER_SIZE;
constexpr int VGM_HEADER_SIZE = 0x100, SPC_CLOCK = 1024000, VGM_RATE = 44100;

struct Write { int64_t clock; uint8_t reg, value; };
struct Sample {
	int index, start, loop, loop_sample;
	bool looped, used = true;
	Bytes brr;
	std::vector<int16_t> pcm, continuation;
	std::vector<int> srcn_aliases;
};
struct Timing { double duration; std::optional<double> loop_start; };
struct RamImage {
	Bytes bytes;
	std::vector<std::pair<size_t, size_t>> ranges;
	size_t upload_size = 0;
	uint32_t total_size = OPL4_DEFAULT_RAM_SIZE;
};
struct AudioStats {
	long double square_sum = 0;
	uint64_t samples = 0;
	uint64_t clipped = 0;
	int peak = 0;

	double rms() const { return samples ? std::sqrt(double(square_sum / samples)) : 0; }
};
struct Metadata {
	std::string title, game, system = "Super Nintendo Entertainment System", artist, release_date, creator = "spc2vgm";
	std::string notes = "Converted from SNES SPC music to YMF278B/OPL4 VGM using spc2vgm.";
};
static unsigned default_jobs() {
#ifdef __EMSCRIPTEN__
    return 1;
#else
    return std::max(1u, std::thread::hardware_concurrency());
#endif
}

enum class OutputFormat { Fur, Vgm };
enum class FurNoteMode { Normal, Raw };
enum class FurTempoMode { Auto, Frame, Manual };

struct Options {
	fs::path input, output, manifest, batch, batch_output, manifest_output;
	std::string creator = "spc2vgm";
	double playback = -1, fallback = 120, header_gain = 0, hardware_gain = 6;
	int minimum_tl = 8, max_samples = 128, solo_voice = -1, jobs = default_jobs();
	uint32_t opl4_ram_size = OPL4_DEFAULT_RAM_SIZE;
	OutputFormat format = OutputFormat::Fur;
	FurNoteMode fur_notes = FurNoteMode::Normal;
	FurTempoMode fur_tempo = FurTempoMode::Auto;
	double fur_tempo_bpm = 120.0;
	std::vector<std::string> explicit_options;
	bool auto_playback = false, no_loop_detect = false, header_gain_set = false, debug = false, wav = false, prune_samples = false;
};

static thread_local std::vector<Write>* trace_target;
static thread_local int64_t trace_clock_base;
static std::mutex output_mutex;
void spc_trace_dsp_write(int time, int reg, int value) {
	if (trace_target && !(reg & 0x80))
		trace_target->push_back({trace_clock_base + time, uint8_t(reg), uint8_t(value)});
}

static Bytes read_file(const fs::path& path) {
	std::ifstream in(path, std::ios::binary);
	if (!in) throw std::runtime_error("unable to open " + path.string());
	return Bytes(std::istreambuf_iterator<char>(in), {});
}
static void write_file(const fs::path& path, const Bytes& data) {
	fs::create_directories(path.parent_path());
	std::ofstream out(path, std::ios::binary);
	if (!out) throw std::runtime_error("unable to write " + path.string());
	out.write(reinterpret_cast<const char*>(data.data()), data.size());
}
static uint16_t le16(const uint8_t* p) { return p[0] | uint16_t(p[1]) << 8; }
static uint32_t le32(const uint8_t* p) { return le16(p) | uint32_t(le16(p + 2)) << 16; }
static void put16(Bytes& b, size_t p, uint16_t v) { b[p] = v; b[p + 1] = v >> 8; }
static void put32(Bytes& b, size_t p, uint32_t v) { put16(b, p, v); put16(b, p + 2, v >> 16); }
static void append32(Bytes& b, uint32_t v) {
	for (int i = 0; i < 4; ++i) b.push_back(v >> (i * 8));
}
static std::string fixed_text(const Bytes& data, size_t offset, size_t length) {
	if (offset >= data.size()) return {};
	const size_t end = std::min(data.size(), offset + length);
	size_t used = offset;
	while (used < end && data[used]) ++used;
	while (used > offset && data[used - 1] == ' ') --used;
	return std::string(data.begin() + offset, data.begin() + used);
}
static Metadata metadata(const Bytes& spc, const Options& options) {
	Metadata out;
	out.title = fixed_text(spc, 0x2e, 32);
	out.game = fixed_text(spc, 0x4e, 32);
	out.artist = fixed_text(spc, 0xb1, 32);
	out.creator = options.creator;
	return out;
}
static void append_utf16(Bytes& out, const std::string& text) {
	for (size_t i = 0; i < text.size();) {
		uint32_t code = uint8_t(text[i++]);
		auto continuation = [&](size_t position) { return position < text.size() && (uint8_t(text[position]) & 0xc0) == 0x80; };
		if ((code & 0xe0) == 0xc0 && continuation(i))
			code = ((code & 0x1f) << 6) | (uint8_t(text[i++]) & 0x3f);
		else if ((code & 0xf0) == 0xe0 && continuation(i) && continuation(i + 1)) {
			const uint8_t second = text[i++], third = text[i++];
			code = ((code & 0x0f) << 12) | ((second & 0x3f) << 6) | (third & 0x3f);
		} else if ((code & 0xf8) == 0xf0 && continuation(i) && continuation(i + 1) && continuation(i + 2)) {
			const uint8_t second = text[i++], third = text[i++], fourth = text[i++];
			code = ((code & 7) << 18) | ((second & 0x3f) << 12) | ((third & 0x3f) << 6) | (fourth & 0x3f);
		}
		if (code <= 0xffff) {
			out.push_back(code); out.push_back(code >> 8);
		}
		else {
			code -= 0x10000;
			const uint16_t high = 0xd800 | (code >> 10), low = 0xdc00 | (code & 0x3ff);
			out.push_back(high); out.push_back(high >> 8); out.push_back(low); out.push_back(low >> 8);
		}
	}
	out.insert(out.end(), {0, 0});
}
static Bytes gd3(const Metadata& metadata) {
	Bytes fields;
	for (const std::string* field : std::array<const std::string*, 11>{
		&metadata.title, nullptr, &metadata.game, nullptr, &metadata.system, nullptr,
		&metadata.artist, nullptr, &metadata.release_date, &metadata.creator, &metadata.notes
	}) append_utf16(fields, field ? *field : std::string{});
	Bytes out{'G', 'd', '3', ' '}; append32(out, 0x100); append32(out, fields.size());
	out.insert(out.end(), fields.begin(), fields.end());
	return out;
}
static int clamp16(int v) { return std::clamp(v, -32768, 32767); }
static int signed8(int v) { return (v & 0x80) ? v - 256 : v; }

static void decode_block(const uint8_t* block, int& prev1, int& prev2, std::vector<int16_t>& out) {
	int shift = block[0] >> 4, filter = (block[0] >> 2) & 3;
	for (int i = 1; i < 9; ++i) for (int half = 0; half < 2; ++half) {
		int raw = half ? block[i] & 15 : block[i] >> 4;
		int s = raw & 8 ? raw - 16 : raw;
		s = shift <= 12 ? (s << shift) >> 1 : (s < 0 ? -0x800 : 0);
		if (filter == 1) s += (prev1 >> 1) + ((-prev1) >> 5);
		else if (filter == 2) {
			int h = prev2 >> 1; s += prev1 - h + (h >> 4) + ((prev1 * -3) >> 6);
		} else if (filter == 3) {
			int h = prev2 >> 1; s += prev1 - h + ((prev1 * -13) >> 7) + ((h * 3) >> 4);
		}
		s = clamp16(s);
		s = int16_t(uint16_t(s * 2));
		out.push_back(int16_t(s)); prev2 = prev1; prev1 = s;
	}
}

static std::vector<Sample> extract_samples(const uint8_t* ram, const uint8_t* dsp, int maximum) {
	std::vector<Sample> out;
	std::set<std::pair<int, int>> seen;
	int directory = dsp[0x5d] << 8;
	for (int index = 0; index < 128 && int(out.size()) < maximum; ++index) {
		int entry = directory + index * 4;
		if (entry + 4 > int(SPC_RAM_SIZE)) break;
		int start = le16(ram + entry), loop = le16(ram + entry + 2);
		if (!start || start + 9 > int(SPC_RAM_SIZE)) continue;
		if (seen.count({start, loop})) {
			auto existing = std::find_if(out.begin(), out.end(), [=](const Sample& s) {
				return s.start == start && s.loop == loop;
			});
			if (existing != out.end()) existing->srcn_aliases.push_back(index);
			continue;
		}
		Sample s{index, start, loop, 0, false, true, {}, {}, {}, {index}};
		int pos = start, p1 = 0, p2 = 0;
		while (pos + 9 <= int(SPC_RAM_SIZE)) {
			if (pos == loop) s.loop_sample = s.pcm.size();
			s.brr.insert(s.brr.end(), ram + pos, ram + pos + 9);
			decode_block(ram + pos, p1, p2, s.pcm);
			if (ram[pos] & 1) break;
			pos += 9;
		}
		if (s.brr.empty() || s.pcm.empty() || !(s.brr[s.brr.size() - 9] & 1)) continue;
		s.looped = s.brr[s.brr.size() - 9] & 2;
		if (s.looped && s.loop_sample < int(s.pcm.size())) {
			p1 = s.pcm.back(); p2 = s.pcm.size() > 1 ? s.pcm[s.pcm.size() - 2] : 0;
			for (size_t p = (s.loop_sample / 16) * 9; p + 9 <= s.brr.size(); p += 9)
				decode_block(s.brr.data() + p, p1, p2, s.continuation);
		}
		seen.insert({start, loop}); out.push_back(std::move(s));
	}
	return out;
}

static bool mark_unused_samples(std::vector<Sample>& samples, const uint8_t* dsp, const std::vector<Write>& events) {
	std::array<uint8_t, 128> registers{};
	std::copy(dsp, dsp + registers.size(), registers.begin());
	std::set<int> used;
	auto remember_key_ons = [&](int mask) {
		for (int voice = 0; voice < 8; ++voice)
			if (mask & (1 << voice)) used.insert(registers[voice * 16 + 4]);
	};
	remember_key_ons(registers[0x4c] & ~registers[0x5c]);
	for (const auto& event : events) {
		if (event.reg >= 0x80) continue;
		registers[event.reg] = event.value;
		if (event.reg == 0x4c) remember_key_ons(event.value);
	}
	for (auto& sample : samples) {
		sample.used = std::any_of(sample.srcn_aliases.begin(), sample.srcn_aliases.end(),
			[&](int srcn) { return used.count(srcn); });
	}
	return std::any_of(events.begin(), events.end(), [](const Write& event) {
		return event.reg == 0x3d && event.value;
	}) || dsp[0x3d];
}

static void make_header(Bytes& ram, int wave, uint32_t start, int count, int loop) {
	if (count < 1 || count > 0xffff) throw std::runtime_error("OPL4 wave is too long");
	uint8_t* h = ram.data() + wave * OPL4_HEADER_SIZE;
	uint16_t end = uint16_t(0x10000 - count);
	h[0] = 0x80 | ((start >> 16) & 0x3f); h[1] = start >> 8; h[2] = start;
	h[3] = loop >> 8; h[4] = loop; h[5] = end >> 8; h[6] = end;
	h[7] = 0; h[8] = 0xf0; h[9] = 0; h[10] = 0x0f; h[11] = 0;
}

static bool tiny_looped_sample(const Sample& s) {
	return s.looped && int(s.pcm.size()) == 48 && s.loop_sample == 16;
}

static std::vector<int16_t> decorrelate_tiny_loop(const Sample& s) {
	if (!tiny_looped_sample(s)) return s.pcm;
	std::vector<int16_t> out;
	uint32_t state = 0x9e3779b9u ^ uint32_t(s.index * 0x45d9f3bu) ^ uint32_t(s.start);
	auto rnd = [&] {
		state ^= state << 13;
		state ^= state >> 17;
		state ^= state << 5;
		return state;
	};
	const size_t target = 4096;
	int prev = 0;
	while (out.size() < target) {
		const int sign = (rnd() & 1) ? 1 : -1;
		const int gain = 128 + int(rnd() & 127);
		int v = s.pcm[rnd() % s.pcm.size()];
		v = sign * v * gain / 256;
		v = (v * 3 + prev) / 4;
		prev = v;
		out.push_back(int16_t(std::clamp(v, -32768, 32767)));
	}
	return out;
}

static RamImage build_ram(const std::vector<Sample>& samples, bool sparse, bool noise_used, uint32_t ram_size) {
	Bytes ram(ram_size);
	std::vector<bool> included(ram_size);
	auto add_range = [&](size_t start, size_t size) {
		if (sparse) std::fill(included.begin() + start, included.begin() + start + size, true);
	};
	size_t normal = 0;
	for (auto& s : samples) if (!sparse || s.used) normal += (tiny_looped_sample(s) ? 4096 : s.pcm.size() + (!s.looped)) * 2;
	int64_t budget = ram_size - OPL4_SAMPLE_BASE - normal - (noise_used ? 8192 * 2 : 0);
	std::vector<std::tuple<int, int, int>> choices;
	for (int i = 0; i < int(samples.size()); ++i) {
		auto& s = samples[i]; if ((sparse && !s.used) || !s.looped || s.continuation.empty()) continue;
		int improvement = std::abs(int(s.pcm.back()) - s.pcm[s.loop_sample])
			- std::abs(int(s.continuation.back()) - s.continuation.front());
		if (improvement > 0) choices.emplace_back(improvement, i, s.continuation.size() * 2);
	}
	std::sort(choices.rbegin(), choices.rend());
	std::set<int> stabilized;
	for (auto [improvement, wave, bytes] : choices)
		if (bytes <= budget) { stabilized.insert(wave); budget -= bytes; }
	size_t pos = OPL4_SAMPLE_BASE;
	for (int wave = 0; wave < int(samples.size()); ++wave) {
		auto& s = samples[wave]; std::vector<int16_t> pcm = decorrelate_tiny_loop(s); int loop = tiny_looped_sample(s) ? 0 : s.loop_sample;
		if (sparse && !s.used) continue;
		if (stabilized.count(wave)) { loop = pcm.size(); pcm.insert(pcm.end(), s.continuation.begin(), s.continuation.end()); }
		else if (!s.looped) { loop = pcm.size(); pcm.push_back(0); }
		if (pcm.size() > 0xffff) { pcm = s.pcm; loop = s.looped ? s.loop_sample : pcm.size(); if (!s.looped) pcm.push_back(0); }
		if (pos + pcm.size() * 2 > ram.size()) throw std::runtime_error("decoded samples exceed configured OPL4 RAM");
		make_header(ram, wave, OPL4_RAM_ADDRESS + pos, pcm.size(), loop);
		if (s.used) add_range(wave * OPL4_HEADER_SIZE, OPL4_HEADER_SIZE);
		const size_t sample_start = pos;
		for (int16_t v : pcm) { ram[pos++] = uint16_t(v) >> 8; ram[pos++] = v; }
		if (s.used) add_range(sample_start, pos - sample_start);
	}
	if (noise_used) {
		if (pos + 8192 * 2 > ram.size()) throw std::runtime_error("decoded samples exceed configured OPL4 RAM");
		int noise_wave = samples.size(), lfsr = 1; make_header(ram, noise_wave, OPL4_RAM_ADDRESS + pos, 8192, 0);
		add_range(noise_wave * OPL4_HEADER_SIZE, OPL4_HEADER_SIZE);
		const size_t noise_start = pos;
		for (int i = 0; i < 8192; ++i) {
			int feedback = (lfsr ^ (lfsr >> 1)) & 1; lfsr = (lfsr >> 1) | (feedback << 14);
			int16_t v = lfsr & 1 ? 12000 : -12000; ram[pos++] = uint16_t(v) >> 8; ram[pos++] = v;
		}
		add_range(noise_start, pos - noise_start);
	}
	ram.resize(pos);
	std::vector<std::pair<size_t, size_t>> ranges;
	if (!sparse) ranges.emplace_back(0, ram.size());
	else for (size_t start = 0; start < ram.size();) {
		while (start < ram.size() && !included[start]) ++start;
		if (start == ram.size()) break;
		size_t end = start;
		while (end < ram.size() && included[end]) ++end;
		while (end < ram.size()) {
			size_t next = end;
			while (next < ram.size() && !included[next]) ++next;
			if (next - end > 15) break;
			end = next;
			while (end < ram.size() && included[end]) ++end;
		}
		ranges.emplace_back(start, end);
		start = end;
	}
	size_t upload_size = 0;
	for (auto [start, end] : ranges) upload_size += end - start;
	return {std::move(ram), std::move(ranges), upload_size, ram_size};
}

static std::vector<Write> trace_spc(const Bytes& data, double seconds, AudioStats* audio_stats = nullptr,
	std::array<uint8_t, 128>* snapshot = nullptr) {
	std::vector<Write> writes; trace_target = &writes; trace_clock_base = 0;
	SNES_SPC spc; if (auto e = spc.init()) throw std::runtime_error(e);
	if (auto e = spc.load_spc(data.data(), data.size())) throw std::runtime_error(e);
	if (snapshot) for (int r = 0; r < 128; ++r) (*snapshot)[r] = uint8_t(spc.dsp.read(r));
	std::vector<SNES_SPC::sample_t> audio(2048);
	std::array<int,8> env;
	for(int v=0;v<8;++v)env[v]=spc.dsp.read(v*16+SPC_DSP::v_envx);
	int pairs_left = int(seconds * SNES_SPC::sample_rate + .5);
	// Track which voices received a KON write within the current 32-pair block so we
	// can force an ENVX event at the block boundary even when the final ENVX value
	// equals the previous one.  This handles fast-attack voices (attack_rate==15)
	// whose envelope drops to 0 on KON and returns to full within just a couple of
	// samples – making the block-end ENVX identical to the pre-KON value and thus
	// producing no change-event.  Without the forced event, playback() would never
	// learn that the envelope reset and would keep env[v]==0 after the KON.
	uint8_t kon_dirty = 0; // bitmask of voices that received KON this block
	while (pairs_left > 0) {
		kon_dirty = 0;
		// Bookmark write-vector size before this block so we only scan new entries.
		const size_t block_write_start = writes.size();
		int pairs = std::min(pairs_left, 32);
		if (auto e = spc.play(pairs * 2, audio.data())) throw std::runtime_error(e);
		if (audio_stats) for (int i = 0; i < pairs * 2; ++i) {
			const int value = audio[i];
			audio_stats->square_sum += static_cast<long double>(value) * value;
			audio_stats->peak = std::max(audio_stats->peak, std::abs(value));
			if (std::abs(value) >= 32767) ++audio_stats->clipped;
			++audio_stats->samples;
		}
		trace_clock_base += int64_t(pairs) * (SPC_CLOCK / SNES_SPC::sample_rate); pairs_left -= pairs;
		// Collect KON writes appended by spc_trace_dsp_write during this block.
		for (size_t i = block_write_start; i < writes.size(); ++i)
			if (writes[i].reg == 0x4c)
				kon_dirty |= writes[i].value;
		for(int v=0;v<8;++v){
			int value=spc.dsp.read(v*16+SPC_DSP::v_envx);
			// Force-emit ENVX for voices that received KON this block, even when the
			// sampled value hasn't changed (fast-attack case).
			if(value!=env[v] || (kon_dirty&(1<<v))){
				env[v]=value;
				writes.push_back({trace_clock_base,uint8_t(0x80+v),uint8_t(value)});
			}
		}
	}
	trace_target = nullptr;
	const int64_t final_clock = std::llround(seconds * SPC_CLOCK);
	writes.erase(std::remove_if(writes.begin(), writes.end(), [=](const Write& w) {
		return w.clock < 0 || w.clock > final_clock;
	}), writes.end());
	return writes;
}

static AudioStats render_spc_stats(const Bytes& data, double seconds, int solo)
{
	SNES_SPC spc;
	if (const char* error = spc.init()) throw std::runtime_error(error);
	if (const char* error = spc.load_spc(data.data(), data.size())) throw std::runtime_error(error);
	if (solo >= 0) spc.mute_voices(0xFF & ~(1 << solo));

	AudioStats stats;
	std::vector<SNES_SPC::sample_t> audio(2048);
	int pairs_left = int(seconds * SNES_SPC::sample_rate + .5);
	while (pairs_left > 0) {
		const int pairs = std::min(pairs_left, 1024);
		if (const char* error = spc.play(pairs * 2, audio.data())) throw std::runtime_error(error);
		for (int i = 0; i < pairs * 2; ++i) {
			const int value = audio[i];
			stats.square_sum += static_cast<long double>(value) * value;
			stats.peak = std::max(stats.peak, std::abs(value));
			if (std::abs(value) >= 32767) ++stats.clipped;
			++stats.samples;
		}
		pairs_left -= pairs;
	}
	return stats;
}

static void write_wav_header(std::ofstream& out, uint32_t sample_rate, uint32_t frames)
{
	const uint32_t audio_bytes = frames * 4;
	out.write("RIFF", 4);
	auto write16 = [&](uint16_t value) { out.put(value); out.put(value >> 8); };
	auto write32 = [&](uint32_t value) { write16(value); write16(value >> 16); };
	write32(36 + audio_bytes);
	out.write("WAVEfmt ", 8);
	write32(16); write16(1); write16(2);
	write32(sample_rate); write32(sample_rate * 4); write16(4); write16(16);
	out.write("data", 4); write32(audio_bytes);
}

static void render_spc_wav(const Bytes& data, double seconds, int solo, const fs::path& path)
{
	SNES_SPC spc;
	if (const char* error = spc.init()) throw std::runtime_error(error);
	if (const char* error = spc.load_spc(data.data(), data.size())) throw std::runtime_error(error);
	spc.mute_voices(0xFF & ~(1 << solo));

	const int frames = int(seconds * SNES_SPC::sample_rate + .5);
	fs::create_directories(path.parent_path());
	std::ofstream out(path, std::ios::binary);
	if (!out) throw std::runtime_error("unable to write " + path.string());
	write_wav_header(out, SNES_SPC::sample_rate, frames);
	std::vector<SNES_SPC::sample_t> audio(2048);
	int remaining = frames;
	while (remaining > 0) {
		const int count = std::min(remaining, 1024);
		if (const char* error = spc.play(count * 2, audio.data())) throw std::runtime_error(error);
		out.write(reinterpret_cast<const char*>(audio.data()), count * 2 * sizeof(audio[0]));
		remaining -= count;
	}
}

static Timing timing(const Bytes& d, double fallback) {
	for (size_t off = SPC_DSP_OFFSET + SPC_DSP_SIZE; off + 8 <= d.size(); ++off) if (!std::memcmp(d.data() + off, "xid6", 4)) {
		size_t end = std::min(d.size(), off + 8 + le32(d.data() + off + 4)); std::array<uint32_t, 256> val{};
		for (size_t p = off + 8; p + 4 <= end;) {
			int id = d[p], type = d[p + 1], len = le16(d.data() + p + 2); p += 4;
			if (!type) val[id] = len;
			else { if (type == 4 && p + 4 <= end) val[id] = le32(d.data() + p); p += (len + 3) & ~3; }
		}
		double intro = val[0x30] / 64000.0, loop = val[0x31] / 64000.0;
		double duration = intro + loop * std::max(1u, val[0x35]) + val[0x32] / 64000.0 + val[0x33] / 64000.0;
		if (duration > 0) return {duration, loop > 0 ? std::optional<double>(intro) : std::nullopt};
	}
	return {fallback, std::nullopt};
}

using Signature = std::array<uint32_t, 8>;
static std::optional<std::pair<double, double>> detect_loop(const std::vector<Write>& events, const uint8_t* dsp) {
	std::array<uint8_t, 128> regs{}; std::copy(dsp, dsp + 128, regs.begin());
	std::vector<std::pair<int64_t, Signature>> notes;
	for (auto e : events) {
		if(e.reg>=0x80)continue;
		regs[e.reg] = e.value; if (e.reg != 0x4c || !e.value) continue;
		Signature s{}; for (int v = 0; v < 8; ++v) if (e.value & (1 << v))
			s[v] = 0x80000000u | regs[v * 16 + 4] << 16 | regs[v * 16 + 2] | ((regs[v * 16 + 3] & 0x3f) << 8);
		notes.emplace_back(e.clock, s);
	}
	const int window = 48; int best_a = -1, best_b = -1, best_n = 0;
	for (int b = window; b + window < int(notes.size()); ++b) {
		if (notes[b].first < int64_t(SPC_CLOCK) * 8) continue;
		for (int a = 0; a + window <= b - window; ++a) {
			if (notes[b].first - notes[a].first < int64_t(SPC_CLOCK) * 5) continue;
			bool initial_match = true;
			for (int n = 0; n < window; ++n) if (notes[a + n].second != notes[b + n].second) {
				initial_match = false; break;
			}
			if (!initial_match) continue;
			int n = window;
			while (b + n < int(notes.size()) && notes[a + n].second == notes[b + n].second) {
				if (std::llabs((notes[a+n].first-notes[a+n-1].first)-(notes[b+n].first-notes[b+n-1].first)) > 64) break;
				++n; if (a + n >= b) break;
			}
			if (n >= window && n > best_n) { best_a = a; best_b = b; best_n = n; }
		}
	}
	if (best_a < 0) return std::nullopt;
	return std::pair<double,double>{notes[best_a].first / double(SPC_CLOCK), notes[best_b].first / double(SPC_CLOCK)};
}

static void reg(Bytes& o, int port, int r, int v) { o.insert(o.end(), {0xd0, uint8_t(port), uint8_t(r), uint8_t(v)}); }
static void wait(Bytes& o, int64_t n) { while (n > 0) { int step = std::min<int64_t>(n, 65535); o.push_back(0x61); o.push_back(step); o.push_back(step >> 8); n -= step; } }
static std::pair<int,int> pitch(int p) {
	p = std::max(1, p & 0x3fff); double target = (p / 4096.0) * (32000.0 / 44100.0) * 65536.0, error = 1e100; int bo = 0, bf = 0;
	for (int o = -8; o < 8; ++o) { double scale = std::ldexp(1.0, 5 + o), f = target / scale - 1024; int fn = std::lround(f);
		if (fn >= 0 && fn <= 1023 && std::abs((fn + 1024) * scale - target) < error) { error = std::abs((fn + 1024) * scale - target); bo = o; bf = fn; } }
	return {bf, bo & 15};
}
static std::pair<int,int> level_pan(const std::array<uint8_t,128>& r, int v, double gain, int minimum, int envx=-1) {
	int b = v * 16; double l = std::abs(signed8(r[b]) * signed8(r[0x0c])) / 127.0, rr = std::abs(signed8(r[b+1]) * signed8(r[0x1c])) / 127.0;
	double env = envx>=0 ? envx/127.0 : ((!(r[b+5] & 0x80) && r[b+7] < 0x80) ? r[b+7] / 127.0 : 1.0), mx = std::max(l, rr), amp = mx / 127.0 * env;
	if (amp <= 0) return {127, 8}; int tl = std::clamp(int(std::lround((-20 * std::log10(std::min(1.0, amp)) - gain) / .375)), minimum, 126);
	static const double p[16][2]={{1,1},{.70795,1},{.50119,1},{.35481,1},{.25119,1},{.17783,1},{.12589,1},{0,1},{0,0},{1,0},{1,.12589},{1,.17783},{1,.25119},{1,.35481},{1,.50119},{1,.70795}};
	double tlr=l/mx,trr=rr/mx,best=1e9; int pan=0; for(int i=0;i<16;++i)if(i!=8){double e=(p[i][0]-tlr)*(p[i][0]-tlr)+(p[i][1]-trr)*(p[i][1]-trr);if(e<best){best=e;pan=i;}}
	return {tl,pan};
}
static void wave_pitch(Bytes& o,int v,int wave,int p){auto [fn,oct]=pitch(p);reg(o,2,0x20+v,((wave>>8)&1)|((fn&127)<<1));reg(o,2,0x38+v,(oct<<4)|((fn>>7)&7));}
static void level(Bytes& o,int v,const std::array<uint8_t,128>& r,double gain,int minimum,bool on,int envx=-1){auto [tl,pan]=level_pan(r,v,gain,minimum,envx);reg(o,2,0x50+v,(tl<<1)|1);reg(o,2,0x68+v,pan|(on?0x80:0));}
static void mute_level(Bytes& o,int v){reg(o,2,0x50+v,0xff);}
static void key_on(Bytes&o,int slot,int source,int wave,const std::array<uint8_t,128>&r,double gain,int minimum,int envx){
	int b=source*16,p=r[b+2]|((r[b+3]&0x3f)<<8);auto[fn,oct]=pitch(p);reg(o,2,0x20+slot,((wave>>8)&1)|((fn&127)<<1));reg(o,2,0x38+slot,(oct<<4)|((fn>>7)&7)|((r[0x4d]&(1<<source))?8:0));reg(o,2,8+slot,wave);auto q=level_pan(r,source,gain,minimum,envx);reg(o,2,0x50+slot,(q.first<<1)|1);reg(o,2,0x68+slot,q.second);reg(o,2,0x80+slot,(r[0x2d]&(1<<source))?7:0);reg(o,2,0x98+slot,0xf0);reg(o,2,0xb0+slot,0);reg(o,2,0xc8+slot,0xf0);reg(o,2,0xe0+slot,0);reg(o,2,0x68+slot,q.second|0x80);
}
static std::array<uint8_t,128> echo_regs(std::array<uint8_t,128> r) {
	r[0x0c]=r[0x2c];r[0x1c]=r[0x3c];return r;
}
static double fir_gain_db(const std::array<uint8_t,128>& r) {
	double sum=0,energy=0;for(int i=0;i<8;++i){double c=signed8(r[0x0f+i*16])/128.0;sum+=c;energy+=c*c;}
	if(energy<1e-9)return -96;double response=std::clamp(0.5*std::abs(sum)+0.5*std::sqrt(energy),0.03,1.5);
	return 20*std::log10(response);
}

struct Tail { Bytes bytes; int total; std::optional<size_t> loop_offset; int loop_sample; };
static void append_optimized_wait(Bytes& out, int64_t samples) {
	while (samples > 0) {
		if (samples == 735) { out.push_back(0x62); return; }
		if (samples == 882) { out.push_back(0x63); return; }
		if (samples <= 32) {
			int step = std::min<int64_t>(samples, 16);
			out.push_back(uint8_t(0x70 + step - 1));
			samples -= step;
			continue;
		}
		int step = std::min<int64_t>(samples, 65535);
		out.insert(out.end(), {0x61, uint8_t(step), uint8_t(step >> 8)});
		samples -= step;
	}
}
static Tail optimize_tail(Tail in) {
	Tail out{{}, in.total, std::nullopt, in.loop_sample};
	std::array<int, 0x300> registers; registers.fill(-1);
	size_t pos = 0;
	int64_t pending_wait = 0;
	auto flush_wait = [&] { append_optimized_wait(out.bytes, pending_wait); pending_wait = 0; };
	while (pos < in.bytes.size()) {
		if (in.loop_offset && pos == *in.loop_offset) {
			flush_wait();
			out.loop_offset = out.bytes.size();
			registers.fill(-1);
		}
		const uint8_t command = in.bytes[pos];
		if (command == 0x61 && pos + 2 < in.bytes.size()) {
			pending_wait += in.bytes[pos + 1] | (in.bytes[pos + 2] << 8);
			pos += 3;
			continue;
		}
		if (command == 0x62 || command == 0x63 || (command >= 0x70 && command <= 0x7f)) {
			pending_wait += command == 0x62 ? 735 : command == 0x63 ? 882 : (command & 15) + 1;
			++pos;
			continue;
		}
		flush_wait();
		if (command == 0xd0 && pos + 3 < in.bytes.size()) {
			const int index = in.bytes[pos + 1] * 0x100 + in.bytes[pos + 2];
			const int value = in.bytes[pos + 3];
			if (registers[index] != value) {
				out.bytes.insert(out.bytes.end(), in.bytes.begin() + pos, in.bytes.begin() + pos + 4);
				registers[index] = value;
			}
			pos += 4;
			continue;
		}
		out.bytes.push_back(command);
		++pos;
	}
	flush_wait();
	if (in.loop_offset && *in.loop_offset == in.bytes.size()) out.loop_offset = out.bytes.size();
	return out;
}
static Tail playback(const uint8_t*dsp,const std::vector<Sample>& samples,const std::vector<Write>&events,double seconds,double gain,int minimum,int solo,std::optional<double> loop_start,bool include_direct=true,bool include_echo=true){
	std::array<int,128> map;map.fill(-1);for(int i=0;i<int(samples.size());++i)for(int srcn:samples[i].srcn_aliases)map[srcn]=OPL4_RAM_WAVE_BASE+i;
	std::array<uint8_t,128> r{};std::copy(dsp,dsp+128,r.begin());std::array<bool,8> active{},pitch_muted{};std::array<int,8> aw{},env{};Bytes o;reg(o,1,5,2);reg(o,2,2,0x10);reg(o,2,0xf9,0);
	for(int v=0;v<8;++v)env[v]=dsp[v*16+8];
	int noise=OPL4_RAM_WAVE_BASE+samples.size();auto wave_for=[&](int v){return(r[0x3d]&(1<<v))?noise:map[r[v*16+4]];};
	for(int v=0;v<8;++v)if(include_direct&&(solo<0||solo==v)&&(dsp[0x4c]&(1<<v))&&!(dsp[0x5c]&(1<<v))&&wave_for(v)>=0){aw[v]=wave_for(v);key_on(o,v,v,aw[v],r,gain,minimum,env[v]);active[v]=true;int b=v*16;pitch_muted[v]=!(r[b+2]|((r[b+3]&63)<<8));if(pitch_muted[v])mute_level(o,v);}
	// Pre-schedule bounded finite-note taps and continuously tracked sustained echoes.
	enum EchoAction{EchoOff,EchoOn,EchoUpdate};
	enum EchoUpdate{EchoLevel=1,EchoPitch=2,EchoMod=4};
	struct EchoHit{int64_t time;int slot,source,wave,note,envx;double gain;EchoAction action;uint8_t update;std::array<uint8_t,128> regs;};
	std::vector<EchoHit> echo_hits;std::array<uint8_t,128> er=r;
	int echo_note=0;
	for(size_t ei=0;ei<events.size();++ei){auto e=events[ei];
		if(e.reg>=0x80)continue;er[e.reg]=e.value;if(e.reg!=0x4c)continue;
		for(int v=0;v<8;++v)if(include_echo&&(e.value&(1<<v))&&(solo<0||solo==v)&&(er[0x4d]&(1<<v))&&!(er[0x6c]&0x20)){
			int wave=(er[0x3d]&(1<<v))?noise:map[er[v*16+4]];
			int sample=wave-OPL4_RAM_WAVE_BASE;if(sample<0||sample>=int(samples.size()))continue;
			double evol=std::max(std::abs(signed8(er[0x2c])),std::abs(signed8(er[0x3c])));if(evol<=0)continue;
			int64_t delay=std::max(1,er[0x7d]&15)*16*VGM_RATE/1000,base=std::llround(e.clock*double(VGM_RATE)/SPC_CLOCK);
			int p=std::max(1,int(er[v*16+2]|((er[v*16+3]&63)<<8)));
			int64_t natural=base+std::llround(samples[sample].pcm.size()*4096.0/p*VGM_RATE/32000.0);
			int64_t end=samples[sample].looped?std::llround(seconds*VGM_RATE):natural;
			for(size_t j=ei+1;j<events.size();++j){auto x=events[j];if(x.reg>=0x80)continue;int64_t xt=std::llround(x.clock*double(VGM_RATE)/SPC_CLOCK);
				if(((x.reg==0x5c||x.reg==0x4c)&&(x.value&(1<<v)))||(x.reg==0x4d&&!(x.value&(1<<v)))||(x.reg==0x6c&&(x.value&0x20))){end=std::min(end,xt);break;}}
			if(end<=base)continue;
			int voice_level=std::max(std::abs(signed8(er[v*16])),std::abs(signed8(er[v*16+1])));
			bool short_looped=samples[sample].looped&&end-base<VGM_RATE/6&&voice_level<=16;if(short_looped)end=std::min<int64_t>(end,base+VGM_RATE/30);
			bool sustained_looped=samples[sample].looped&&!short_looped;
			double feedback=std::abs(signed8(er[0x0d]))/128.0,amp=1.0;
			int taps=!sustained_looped&&feedback>=0.12?2:1;double base_gain=gain+fir_gain_db(er)+(sustained_looped?-6.0:-3.0);
			for(int k=1;k<=taps;++k){int slot=(k&1)?8+v:16+v,note=echo_note++;double tap_gain=base_gain+20*std::log10(amp)-(k-1)*6.0;auto nr=er;int ne=127;
				echo_hits.push_back({base+k*delay,slot,v,wave,note,ne,tap_gain,EchoOn,0,echo_regs(nr)});
				int last_ne=ne;int64_t last_env_update=base;
				if(sustained_looped)for(size_t j=ei+1;j<events.size();++j){auto x=events[j];int64_t xt=std::llround(x.clock*double(VGM_RATE)/SPC_CLOCK);if(xt>=end)break;
					uint8_t update=0;if(x.reg>=0x80){if(x.reg==0x80+v){ne=x.value;if(std::abs(ne-last_ne)>=4&&xt-last_env_update>=VGM_RATE/250){update|=EchoLevel;last_ne=ne;last_env_update=xt;}}}else{nr[x.reg]=x.value;int sv=x.reg>>4,s=x.reg&15;
						if(x.reg==0x2c||x.reg==0x3c||s==15||(sv==v&&(s==0||s==1||s==5||s==7)))update|=EchoLevel;
						if(sv==v&&(s==2||s==3))update|=EchoPitch;if(x.reg==0x2d)update|=EchoMod;}
					double update_gain=gain+fir_gain_db(nr)+(sustained_looped?-6.0:-3.0)+20*std::log10(amp)-(k-1)*6.0;
					if(update)echo_hits.push_back({xt+k*delay,slot,v,wave,note,ne,update_gain,EchoUpdate,update,echo_regs(nr)});
				}
				int64_t stop=end+k*delay;
				bool has_tail=sustained_looped&&feedback>=0.08;if(has_tail){double tail=feedback;for(int decay=1;decay<=8&&tail>=0.08;++decay){stop=end+(k+decay)*delay;double tail_gain=base_gain-13.0+20*std::log10(amp*tail)-(k-1)*6.0;echo_hits.push_back({stop,slot,v,wave,note,127,tail_gain,EchoUpdate,EchoLevel,echo_regs(nr)});tail*=feedback;}}
				echo_hits.push_back({stop+(has_tail?delay:1),slot,v,wave,note,ne,0,EchoOff,0,echo_regs(nr)});amp*=feedback;
			}
		}
	}
	std::sort(echo_hits.begin(),echo_hits.end(),[](const EchoHit&a,const EchoHit&b){return a.time!=b.time?a.time<b.time:a.action<b.action;});size_t next_echo=0;std::array<int,24> echo_active;echo_active.fill(-1);
	int64_t last=0,ls=loop_start?std::llround(*loop_start*VGM_RATE):0;std::optional<size_t> lo;
	auto wait_to=[&](int64_t target){if(loop_start&&!lo&&last<=ls&&ls<=target){wait(o,ls-last);last=ls;lo=o.size();}if(target>last){wait(o,target-last);last=target;}};
	auto flush_echo=[&](int64_t target){while(next_echo<echo_hits.size()&&echo_hits[next_echo].time<=target){auto&h=echo_hits[next_echo++];wait_to(h.time);if(h.action==EchoOn){key_on(o,h.slot,h.source,h.wave,h.regs,h.gain,minimum,h.envx);echo_active[h.slot]=h.note;}else if(echo_active[h.slot]==h.note&&h.action==EchoOff){reg(o,2,0x68+h.slot,level_pan(h.regs,h.source,0,minimum,h.envx).second|0x40);echo_active[h.slot]=-1;}else if(echo_active[h.slot]==h.note){int b=h.source*16;if(h.update&EchoPitch)wave_pitch(o,h.slot,h.wave,h.regs[b+2]|((h.regs[b+3]&63)<<8));if(h.update&EchoMod)reg(o,2,0x80+h.slot,(h.regs[0x2d]&(1<<h.source))?7:0);if(h.update&EchoLevel)level(o,h.slot,h.regs,h.gain,minimum,true,h.envx);}}wait_to(target);};
	for(auto e:events){int64_t t=std::llround(e.clock*double(VGM_RATE)/SPC_CLOCK);flush_echo(t);
		if(e.reg>=0x80){int v=e.reg-0x80;env[v]=e.value;if((solo<0||solo==v)&&active[v]&&!pitch_muted[v])level(o,v,r,gain,minimum,true,env[v]);continue;}
		r[e.reg]=e.value;
		if(e.reg==0x4c){for(int v=0;v<8;++v)if(include_direct&&(e.value&(1<<v))&&(solo<0||solo==v)&&wave_for(v)>=0){
			// Keep the sampled pre-KON ENVX because a fast ADSR attack can complete
			// between ENVX polling intervals.
			aw[v]=wave_for(v);key_on(o,v,v,aw[v],r,gain,minimum,env[v]);active[v]=true;int b=v*16;pitch_muted[v]=!(r[b+2]|((r[b+3]&63)<<8));if(pitch_muted[v])mute_level(o,v);}}
		else if(e.reg==0x5c){}
		else if(e.reg==0x0c||e.reg==0x1c){for(int v=0;v<8;++v)if(active[v]&&(solo<0||solo==v)&&!pitch_muted[v])level(o,v,r,gain,minimum,true,env[v]);}
		else if(e.reg==0x2d||e.reg==0x3d||e.reg==0x4d){for(int v=0;v<8;++v)if(active[v]&&(solo<0||solo==v)){if(e.reg==0x2d)reg(o,2,0x80+v,(e.value&(1<<v))?7:0);else if(e.reg==0x4d){int b=v*16;auto[fn,oct]=pitch(r[b+2]|((r[b+3]&63)<<8));reg(o,2,0x38+v,(oct<<4)|((fn>>7)&7)|((e.value&(1<<v))?8:0));}else{int w=wave_for(v);if(w>=0&&w!=aw[v]){int b=v*16;wave_pitch(o,v,w,r[b+2]|((r[b+3]&63)<<8));reg(o,2,8+v,w);aw[v]=w;}}}}
		else{int v=e.reg>>4,s=e.reg&15;if(v<8&&active[v]&&(solo<0||solo==v)){if((s==0||s==1||s==5||s==7)&&!pitch_muted[v])level(o,v,r,gain,minimum,true,env[v]);if(s==2||s==3){int b=v*16,p=r[b+2]|((r[b+3]&63)<<8);if(!p){pitch_muted[v]=true;mute_level(o,v);}else{wave_pitch(o,v,aw[v],p);if(pitch_muted[v])level(o,v,r,gain,minimum,true,env[v]);pitch_muted[v]=false;}}}}
	}
	int total=std::max<int64_t>(last,std::llround(seconds*VGM_RATE));flush_echo(total);return optimize_tail({std::move(o),total,lo,int(ls)});
}

static Bytes build_vgm(const RamImage&ram,const Tail&t,double gain,const Metadata* metadata=nullptr){
	Bytes cmd={0x67,0x66,0x84};append32(cmd,8);append32(cmd,OPL4_ROM_SIZE);append32(cmd,0);
	for(auto [start,end]:ram.ranges){cmd.insert(cmd.end(),{0x67,0x66,0x87});append32(cmd,8+end-start);append32(cmd,ram.total_size);append32(cmd,start);cmd.insert(cmd.end(),ram.bytes.begin()+start,ram.bytes.begin()+end);}size_t tail=cmd.size();cmd.insert(cmd.end(),t.bytes.begin(),t.bytes.end());cmd.push_back(0x66);
	Bytes v(VGM_HEADER_SIZE);std::copy_n("Vgm ",4,v.begin());put32(v,8,0x171);put32(v,0x18,t.total);put32(v,0x24,60);put32(v,0x34,VGM_HEADER_SIZE-0x34);put32(v,0x60,OPL4_CLOCK);v[0x7c]=uint8_t(std::clamp(int(std::lround(gain*32/6)), -64,192));
	if(t.loop_offset){uint32_t absolute=VGM_HEADER_SIZE+tail+*t.loop_offset;put32(v,0x1c,absolute-0x1c);put32(v,0x20,t.total-t.loop_sample);}
	v.insert(v.end(),cmd.begin(),cmd.end());
	if(metadata){put32(v,0x14,v.size()-0x14);Bytes block=gd3(*metadata);v.insert(v.end(),block.begin(),block.end());}
	put32(v,4,v.size()-4);return v;
}
static AudioStats render_vgm_stats(const Bytes& vgm, int frames)
{
	PlayerA player;
	player.RegisterPlayerEngine(new VGMPlayer);
	if (player.SetOutputSettings(VGM_RATE, 2, 16, 2048))
		throw std::runtime_error("libvgm rejected calibration output settings");
	PlayerA::Config config = player.GetConfiguration();
	config.masterVol = 0x10000;
	config.ignoreVolGain = false;
	config.loopCount = 1;
	config.fadeSmpls = 0;
	config.endSilenceSmpls = 0;
	player.SetConfiguration(config);

	DATA_LOADER* loader = MemoryLoader_Init(vgm.data(), vgm.size());
	if (!loader || MemoryLoader_Load(loader) || player.LoadFile(loader) || player.Start()) {
		if (loader) MemoryLoader_Deinit(loader);
		throw std::runtime_error("unable to render generated VGM for volume calibration");
	}

	AudioStats stats;
	std::vector<int16_t> audio(2048 * 2);
	int remaining = frames;
	while (remaining > 0) {
		const int count = std::min(remaining, 2048);
		player.Render(count * 2 * sizeof(int16_t), audio.data());
		for (int i = 0; i < count * 2; ++i) {
			const int value = audio[i];
			stats.square_sum += static_cast<long double>(value) * value;
			stats.peak = std::max(stats.peak, std::abs(value));
			if (std::abs(value) >= 32767) ++stats.clipped;
			++stats.samples;
		}
		remaining -= count;
	}
	player.Stop();
	player.UnloadFile();
	player.UnregisterAllPlayers();
	MemoryLoader_Deinit(loader);
	return stats;
}
static void render_vgm_wav(const Bytes& vgm, int frames, const fs::path& path)
{
	PlayerA player;
	player.RegisterPlayerEngine(new VGMPlayer);
	if (player.SetOutputSettings(VGM_RATE, 2, 16, 2048))
		throw std::runtime_error("libvgm rejected debug output settings");
	PlayerA::Config config = player.GetConfiguration();
	config.masterVol = 0x10000; config.ignoreVolGain = false; config.loopCount = 1;
	config.fadeSmpls = 0; config.endSilenceSmpls = 0;
	player.SetConfiguration(config);
	DATA_LOADER* loader = MemoryLoader_Init(vgm.data(), vgm.size());
	if (!loader || MemoryLoader_Load(loader) || player.LoadFile(loader) || player.Start()) {
		if (loader) MemoryLoader_Deinit(loader);
		throw std::runtime_error("unable to render generated VGM debug channel");
	}

	fs::create_directories(path.parent_path());
	std::ofstream out(path, std::ios::binary);
	if (!out) throw std::runtime_error("unable to write " + path.string());
	write_wav_header(out, VGM_RATE, frames);
	std::vector<int16_t> audio(2048 * 2);
	int remaining = frames;
	while (remaining > 0) {
		const int count = std::min(remaining, 2048);
		player.Render(count * 4, audio.data());
		out.write(reinterpret_cast<const char*>(audio.data()), count * 4);
		remaining -= count;
	}
	player.Stop(); player.UnloadFile(); player.UnregisterAllPlayers(); MemoryLoader_Deinit(loader);
}

static double matched_header_gain(const Bytes& data, const RamImage& ram, const Tail& tail, double seconds, int solo, bool parallel, const AudioStats* traced_original = nullptr)
{
	const Bytes provisional = build_vgm(ram, tail, 0);
	AudioStats original, converted;
	if (traced_original) {
		original = *traced_original;
		converted = render_vgm_stats(provisional, tail.total);

#ifndef __EMSCRIPTEN__
	} else if (parallel) {
		auto original_future = std::async(std::launch::async, [&] { return render_spc_stats(data, seconds, solo); });
		converted = render_vgm_stats(provisional, tail.total);
		original = original_future.get();
#endif
	} else {
		original = render_spc_stats(data, seconds, solo);
		converted = render_vgm_stats(provisional, tail.total);
	}
	if (original.rms() <= 0 || converted.rms() <= 0) return 0;
	const double wanted_steps = std::log2(original.rms() / converted.rms()) * 32.0;
	const double safe_steps = converted.peak > 0 ? std::log2(32767.0 / converted.peak) * 32.0 : wanted_steps;
	const int gain_steps = std::clamp(int(std::lround(std::min(wanted_steps, safe_steps))), -64, 192);
	const double gain = gain_steps * 6.0 / 32.0;
	const double gain_factor = std::pow(2.0, gain_steps / 32.0);
	const double matched_rms = converted.rms() * gain_factor;
	const uint64_t matched_clipped = gain_steps == 0 ? converted.clipped : 0;
	std::lock_guard<std::mutex> lock(output_mutex);
	std::cout << "volume match: SPC RMS " << original.rms() << ", VGM RMS " << matched_rms
		<< ", gain " << gain << " dB, error "
		<< 20.0 * std::log10(matched_rms / original.rms()) << " dB, clipped "
		<< matched_clipped << "\n";
	return gain;
}
static void manifest(const fs::path&p,const std::vector<Sample>&s){
	fs::create_directories(p.parent_path());std::ofstream o(p);o<<"wave,srcn,srcn_aliases,start_hex,loop_hex,brr_bytes,pcm_samples,loop_sample,looped\n";
	for(int i=0;i<int(s.size());++i)if(s[i].used){o<<i<<','<<s[i].index<<',';for(size_t a=0;a<s[i].srcn_aliases.size();++a){if(a)o<<'|';o<<s[i].srcn_aliases[a];}o<<",0x"<<std::hex<<std::uppercase<<std::setw(4)<<std::setfill('0')<<s[i].start<<",0x"<<std::setw(4)<<s[i].loop<<std::dec<<','<<s[i].brr.size()<<','<<s[i].pcm.size()<<','<<s[i].loop_sample<<','<<s[i].looped<<'\n';}
}
static void convert_vgm(const fs::path&in,const fs::path&out,const fs::path&csv,const Options&opt){
	Bytes d=read_file(in);if(d.size()<SPC_DSP_OFFSET+SPC_DSP_SIZE||std::memcmp(d.data(),"SNES-SPC700 Sound File Data",25))throw std::runtime_error("invalid SPC: "+in.string());
	auto samples=extract_samples(d.data()+SPC_RAM_OFFSET,d.data()+SPC_DSP_OFFSET,opt.max_samples);Timing ti=timing(d,opt.fallback);double seconds=opt.playback>=0?opt.playback:ti.duration;const double traced_seconds=seconds;AudioStats traced_original;auto events=trace_spc(d,seconds,opt.solo_voice<0?&traced_original:nullptr);auto loop=ti.loop_start;
	if(!loop&&!opt.no_loop_detect)if(auto found=detect_loop(events,d.data()+SPC_DSP_OFFSET)){loop=found->first;seconds=found->second;}
	const int64_t playback_end = std::llround(seconds * SPC_CLOCK);
	events.erase(std::remove_if(events.begin(), events.end(), [=](const Write& w) {
		return w.clock > playback_end;
	}), events.end());
	bool noise_used=true;if(opt.prune_samples)noise_used=mark_unused_samples(samples,d.data()+SPC_DSP_OFFSET,events);auto ram=build_ram(samples,opt.prune_samples,noise_used,opt.opl4_ram_size);
	Tail tail=playback(d.data()+SPC_DSP_OFFSET,samples,events,seconds,opt.hardware_gain,opt.minimum_tl,opt.solo_voice,loop);
	double header_gain = opt.header_gain;
	if (!opt.header_gain_set) header_gain = matched_header_gain(d, ram, tail, seconds, opt.solo_voice, opt.jobs > 1, opt.solo_voice < 0 && seconds == traced_seconds ? &traced_original : nullptr);
	Metadata tags=metadata(d,opt);if(tags.title.empty())tags.title=in.stem().string();
	const Bytes vgm=build_vgm(ram,tail,header_gain,&tags);
	write_file(out,vgm);if(!csv.empty())manifest(csv,samples);
	{
		std::lock_guard<std::mutex> lock(output_mutex);
		std::cout<<"wrote "<<out<<" ("<<std::count_if(samples.begin(),samples.end(),[](const Sample&s){return s.used;})<<" samples, "<<ram.upload_size<<" OPL4 RAM bytes, "<<seconds<<" seconds";
		if(loop)std::cout<<", loop "<<*loop<<"s";std::cout<<")\n";
	}
	if(opt.wav){
		const fs::path wav=fs::current_path()/(in.stem().string()+".wav");
		render_vgm_wav(vgm,tail.total,wav);
		std::cout<<"wrote "<<wav<<"\n";
	}
}
static constexpr double FUR_SNES_FRAME_HZ = 60.0988;

struct FurTempoGrid {
	bool aligned = false;
	double bpm = 0.0;
	double unit_seconds = 0.0;
	double row_seconds = 1.0 / FUR_SNES_FRAME_HZ;
	double rows_per_second = FUR_SNES_FRAME_HZ;
	uint8_t speed = 1, hilightA = 4, hilightB = 16;
	int subdiv = 1;
	std::string description = "frame grid";
};

static FurTempoGrid fur_frame_grid(std::string description = "frame grid") {
	FurTempoGrid g;
	g.description = std::move(description);
	return g;
}

static FurTempoGrid fur_grid_from_unit(double unit_seconds, std::string source) {
	FurTempoGrid g;
	g.aligned = true;
	g.unit_seconds = unit_seconds;
	g.bpm = 15.0 / unit_seconds;
	static constexpr int kSubdivs[] = {1, 2, 4, 8, 16};
	int chosen = 16;
	for (int s : kSubdivs) {
		if (unit_seconds / double(s) <= 1.0 / FUR_SNES_FRAME_HZ + 1e-12) {
			chosen = s;
			break;
		}
	}
	g.subdiv = chosen;
	g.row_seconds = unit_seconds / double(chosen);
	g.rows_per_second = 1.0 / g.row_seconds;
	g.speed = 1;
	g.hilightA = uint8_t(std::clamp(4 * chosen, 1, 255));
	g.hilightB = uint8_t(std::clamp(16 * chosen, 1, 255));
	std::ostringstream desc;
	desc << source << " " << std::fixed << std::setprecision(1) << g.bpm << " BPM";
	g.description = desc.str();
	return g;
}

// Estimate a 16th-note unit from the onset lattice, adapting the key-on
// lattice estimator used by vgm2151fur to SPC DSP traces (which run on the
// 1.024 MHz SPC clock and have small driver jitter). Returns seconds per 16th.
static std::optional<double> fur_estimate_tempo_unit(const std::vector<Write>& events) {
	constexpr double RATE = 44100.0;
	constexpr double scale = RATE / double(SPC_CLOCK);
	std::array<std::vector<double>, 8> onsets;
	std::array<int64_t, 8> last_clock{};
	last_clock.fill(std::numeric_limits<int64_t>::min() / 2);
	for (const Write& e : events) {
		if (e.reg != 0x4c || e.value == 0) continue;
		for (int v = 0; v < 8; ++v) {
			if (!(e.value & (1 << v))) continue;
			// A driver may write KON more than once for the same attack; merge
			// same-frame-ish repeats so they do not look like rhythmic intervals.
			if (e.clock - last_clock[v] <= int64_t(SPC_CLOCK / 200)) continue;
			last_clock[v] = e.clock;
			onsets[v].push_back(double(e.clock) * scale);
		}
	}
	std::vector<double> deltas;
	for (const auto& o : onsets)
		for (size_t i = 1; i < o.size(); ++i) {
			const double d = o[i] - o[i - 1];
			if (d > 0.0 && d <= 20000.0) deltas.push_back(d);
		}
	if (deltas.size() < 24) return std::nullopt;

	auto median = [](std::vector<double> v) {
		std::sort(v.begin(), v.end());
		return v[v.size() / 2];
	};
	auto bucketed_mode = [](const std::vector<double>& vals) -> double {
		std::map<long long, std::pair<int, size_t>> counts;
		for (size_t i = 0; i < vals.size(); ++i) {
			const long long key = std::llround(vals[i] / 4.0);
			auto& item = counts[key];
			if (item.first == 0) item.second = i;
			++item.first;
		}
		long long best_key = 0;
		int best_count = -1;
		size_t best_first = std::numeric_limits<size_t>::max();
		for (const auto& [key, item] : counts) {
			if (item.first > best_count ||
				(item.first == best_count && item.second < best_first)) {
				best_key = key;
				best_count = item.first;
				best_first = item.second;
			}
		}
		return double(best_key) * 4.0;
	};
	auto refine_unit = [&](double guess) {
		std::vector<double> usable;
		for (double d : deltas)
			if (d >= 0.6 * guess) usable.push_back(d);
		if (usable.size() < 8) usable = deltas;
		std::map<double, int> weights;
		for (double d : usable) ++weights[d];
		auto cost = [&](double t) {
			double total = 0.0;
			for (const auto& [d, n] : weights) {
				const double k = std::max(1.0, std::round(d / t));
				const double r = d - k * t;
				total += double(n) * r * r / k;
			}
			return total;
		};
		double best = guess, best_cost = cost(guess);
		const double lo = guess * 0.9, hi = guess * 1.1;
		for (int i = 0; i <= 400; ++i) {
			const double t = lo + (hi - lo) * double(i) / 400.0;
			const double c = cost(t);
			if (c < best_cost) { best_cost = c; best = t; }
		}
		const double lo2 = best * 0.995, hi2 = best * 1.005;
		for (int i = 0; i <= 200; ++i) {
			const double t = lo2 + (hi2 - lo2) * double(i) / 200.0;
			const double c = cost(t);
			if (c < best_cost) { best_cost = c; best = t; }
		}
		return best;
	};
	auto coverage = [&](double t) {
		size_t good = 0;
		for (double d : deltas) {
			const double k = std::max(1.0, std::round(d / t));
			if (std::abs(d - k * t) <= 0.10 * k * t) ++good;
		}
		return double(good) / double(deltas.size());
	};

	std::set<double> candidates;
	for (const auto& o : onsets) {
		std::vector<double> ds;
		for (size_t i = 1; i < o.size(); ++i) {
			const double d = o[i] - o[i - 1];
			if (d > 0.0 && d <= 20000.0) ds.push_back(d);
		}
		if (ds.size() < 8) continue;
		candidates.insert(bucketed_mode(ds));
		candidates.insert(median(ds));
	}
	candidates.insert(bucketed_mode(deltas));

	// Reasonable quarter-note range for the measured 16th: 35..300 BPM.
	const double min_unit = RATE * 15.0 / 300.0;
	const double max_unit = RATE * 15.0 / 35.0;
	std::vector<std::pair<double, double>> scored;
	for (double c : candidates) {
		if (!(c > 0.0)) continue;
		const double t = refine_unit(c);
		if (t < min_unit || t > max_unit) continue;
		scored.emplace_back(t, coverage(t));
	}
	if (scored.empty()) return std::nullopt;
	std::vector<std::pair<double, double>> ok;
	for (const auto& item : scored)
		if (item.second >= 0.70) ok.push_back(item);
	if (ok.empty()) return std::nullopt;
	double best_cov = 0.0;
	for (const auto& item : ok) best_cov = std::max(best_cov, item.second);
	std::vector<std::pair<double, double>> near;
	for (const auto& item : ok)
		if (item.second >= best_cov - 0.15) near.push_back(item);
	double unit = near.front().first;
	for (const auto& item : near) unit = std::max(unit, item.first);
	// Least-squares refinement against the intervals that fit the selected
	// lattice. This removes the bias from ornament/fast notes that occupy only
	// a few of the measured deltas and keeps long songs aligned over time.
	for (int iter = 0; iter < 4; ++iter) {
		double num = 0.0, den = 0.0;
		size_t used = 0;
		for (double d : deltas) {
			const double k = std::max(1.0, std::round(d / unit));
			if (std::abs(d - k * unit) <= 0.15 * k * unit) {
				num += k * d;
				den += k * k;
				++used;
			}
		}
		if (used < 8 || den <= 0.0) break;
		unit = num / den;
	}
	// Delta fitting is sensitive to driver jitter and ornament notes. Refine
	// again using phase coherence of each voice against the 16th-note lattice;
	// a driver's note writes repeat at a stable phase even when individual
	// interval lengths jitter.
	auto phase_score = [&](double candidate) {
		double score = 0.0;
		for (const auto& o : onsets) {
			if (o.empty()) continue;
			double s = 0.0, c = 0.0;
			for (double t : o) {
				const double phase = std::fmod(t, candidate);
				const double a = 2.0 * 3.14159265358979323846 * phase / candidate;
				s += std::sin(a);
				c += std::cos(a);
			}
			score += std::sqrt(s * s + c * c) / double(o.size());
		}
		return score;
	};
	double best_unit = unit;
	double best_score = phase_score(unit);
	const double lo = unit * 0.94, hi = unit * 1.06;
	for (int i = 0; i <= 120; ++i) {
		const double candidate = lo + (hi - lo) * double(i) / 120.0;
		const double score = phase_score(candidate);
		if (score > best_score) { best_score = score; best_unit = candidate; }
	}
	const double lo2 = best_unit * 0.995, hi2 = best_unit * 1.005;
	for (int i = 0; i <= 120; ++i) {
		const double candidate = lo2 + (hi2 - lo2) * double(i) / 120.0;
		const double score = phase_score(candidate);
		if (score > best_score) { best_score = score; best_unit = candidate; }
	}
	unit = best_unit;
	return unit / RATE;
}

static FurTempoGrid fur_choose_tempo_grid(const std::vector<Write>& events, const Options& opt) {
	if (opt.fur_tempo == FurTempoMode::Frame) return fur_frame_grid("frame grid");
	if (opt.fur_tempo == FurTempoMode::Manual)
		return fur_grid_from_unit(15.0 / opt.fur_tempo_bpm, "manual tempo");
	if (auto unit = fur_estimate_tempo_unit(events))
		return fur_grid_from_unit(*unit, "auto tempo");
	return fur_frame_grid("frame grid (auto tempo not detected)");
}

static void fur_coarsen_grid_to_limit(FurTempoGrid& grid, double seconds) {
	if (!grid.aligned || grid.unit_seconds <= 0.0) return;
	const int64_t max_rows = int64_t(256) * 256 - 1;
	while (grid.subdiv > 1 &&
		std::llround(seconds * grid.rows_per_second) > max_rows) {
		grid.subdiv /= 2;
		grid.row_seconds = grid.unit_seconds / double(grid.subdiv);
		grid.rows_per_second = 1.0 / grid.row_seconds;
		grid.hilightA = uint8_t(std::clamp(4 * grid.subdiv, 1, 255));
		grid.hilightB = uint8_t(std::clamp(16 * grid.subdiv, 1, 255));
	}
}

struct FurParsedSample {
	int start = 0, loop = 0;
	uint32_t samples = 0;
	bool looped = false;
	uint32_t loopStart = 0;
	Bytes brr;
};

static int fur_pan_value(uint8_t raw) {
	const int v = signed8(raw);
	return std::min(254, 2 * std::abs(v));
}

static int fur_pan_value_scaled(uint8_t raw, uint8_t direct_gain) {
	const int base = fur_pan_value(raw);
	if (direct_gain >= 127) return base;
	return std::clamp<int>(int(std::lround(double(base) * double(direct_gain) / 127.0)), 0, 254);
}

static uint8_t fur_invert_value_scaled(uint8_t raw_l, uint8_t raw_r, int pan_l, int pan_r) {
	const int l = signed8(raw_l), r = signed8(raw_r);
	const bool inv_l = l < 0 && pan_l > 0;
	const bool inv_r = r < 0 && pan_r > 0;
	return uint8_t((inv_l ? 0x10 : 0) | (inv_r ? 0x01 : 0));
}

static void convert_fur(const fs::path& in, const fs::path& out, const Options& opt) {
	Bytes d = read_file(in);
	if (d.size() < SPC_DSP_OFFSET + SPC_DSP_SIZE || std::memcmp(d.data(), "SNES-SPC700 Sound File Data", 25))
		throw std::runtime_error("invalid SPC: " + in.string());
	const uint8_t* ram = d.data() + SPC_RAM_OFFSET;

	Timing ti = timing(d, opt.fallback);
	double seconds = opt.playback >= 0 ? opt.playback : ti.duration;
	std::array<uint8_t, 128> initial_dsp{};
	auto events = trace_spc(d, seconds, nullptr, &initial_dsp);
	auto loop = ti.loop_start;
	if (!loop && !opt.no_loop_detect)
		if (auto found = detect_loop(events, d.data() + SPC_DSP_OFFSET)) {
			loop = found->first;
			seconds = found->second;
		}
	const int64_t playback_end = std::llround(seconds * SPC_CLOCK);
	events.erase(std::remove_if(events.begin(), events.end(), [=](const Write& w) {
		return w.clock > playback_end;
	}), events.end());
	std::stable_sort(events.begin(), events.end(), [](const Write& a, const Write& b) {
		return a.clock < b.clock;
	});

	FurTempoGrid grid = fur_choose_tempo_grid(events, opt);
	fur_coarsen_grid_to_limit(grid, seconds);
	auto row_for = [&](int64_t clock) -> int64_t {
		const int64_t row = std::llround(double(clock) * grid.rows_per_second / double(SPC_CLOCK));
		return std::max<int64_t>(0, row);
	};
	int64_t last_row = std::max<int64_t>(0, std::llround(seconds * grid.rows_per_second));
	for (const auto& w : events) last_row = std::max(last_row, row_for(w.clock));
	if (last_row + 1 > int64_t(256) * 256) {
		const int64_t needed = (last_row + 1 + 255) / 256;
		throw std::runtime_error("Fur supports at most 256 orders; song needs " + std::to_string(needed));
	}

	struct OrderSpan { int64_t start; int rows; };
	std::vector<OrderSpan> spans;
	auto add_segment = [&](int64_t begin, int64_t end) {
		if (begin >= end) return;
		for (int64_t p = begin; p < end;) {
			const int len = int(std::min<int64_t>(256, end - p));
			spans.push_back({p, len});
			p += len;
		}
	};
	const bool has_loop = loop.has_value();
	int64_t loop_row = 0;
	if (has_loop) {
		loop_row = int64_t(std::llround(*loop * grid.rows_per_second));
		loop_row = std::clamp<int64_t>(loop_row, 0, last_row);
	}
	if (has_loop && loop_row > 0) {
		add_segment(0, loop_row);
		add_segment(loop_row, last_row + 1);
	} else {
		add_segment(0, last_row + 1);
	}
	if (spans.size() > 256)
		throw std::runtime_error("Fur supports at most 256 orders; song needs " + std::to_string(spans.size()));
	if (spans.empty()) throw std::runtime_error("Fur song has no orders");
	int loop_order = -1;
	if (has_loop) {
		for (size_t i = 0; i < spans.size(); ++i)
			if (spans[i].start == loop_row) { loop_order = int(i); break; }
		if (loop_order < 0) loop_order = 0;
	}

	Metadata tags = metadata(d, opt);
	if (tags.title.empty()) tags.title = in.stem().string();
	FurModule song;
	song.title = tags.title;
	song.game = tags.game;
	song.artist = tags.artist;
	song.creator = opt.creator;
	song.hz = float(grid.rows_per_second);
	song.speed = grid.speed;
	song.patLen = 256;
	song.hilightA = grid.hilightA;
	song.hilightB = grid.hilightB;

	const size_t orders_len = spans.size();
	song.orders.assign(8, std::vector<int>(orders_len));
	for (size_t ch = 0; ch < 8; ++ch)
		for (size_t oi = 0; oi < orders_len; ++oi) song.orders[ch][oi] = int(oi);
	song.patterns.resize(8);
	for (size_t ch = 0; ch < 8; ++ch) {
		song.patterns[ch].resize(orders_len);
		for (size_t oi = 0; oi < orders_len; ++oi)
			song.patterns[ch][oi].assign(song.patLen, FurCell{});
	}
	std::vector<std::pair<int, int>> row_loc(size_t(last_row + 1));
	for (size_t oi = 0; oi < spans.size(); ++oi)
		for (int lr = 0; lr < spans[oi].rows; ++lr)
			row_loc[size_t(spans[oi].start + lr)] = {int(oi), lr};

	// Directory entries are kept raw and BRR bodies are only parsed for samples
	// actually referenced by a key-on or an active-at-capture voice.
	std::set<int> dir_pages;
	dir_pages.insert(initial_dsp[0x5d]);
	for (const auto& e : events)
		if (e.reg == 0x5d) dir_pages.insert(e.value);
	struct DirEntry { int start, loop; };
	std::map<std::pair<int, int>, DirEntry> dir_entries;
	const int scan_limit = std::max(1, std::min(128, opt.max_samples));
	for (int page : dir_pages) {
		const int directory = (page & 0xff) << 8;
		for (int index = 0; index < scan_limit; ++index) {
			const int entry = directory + index * 4;
			if (entry + 4 > int(SPC_RAM_SIZE)) break;
			const int start = le16(ram + entry), sample_loop = le16(ram + entry + 2);
			if (!start || start + 9 > int(SPC_RAM_SIZE)) continue;
			dir_entries.emplace(std::make_pair(page, index), DirEntry{start, sample_loop});
		}
	}
	std::vector<FurParsedSample> parsed_samples;
	std::map<std::pair<int, int>, size_t> parsed_by_key;
	std::map<size_t, size_t> used_parsed;

	auto resolve_sample = [&](int dir_page, int srcn, int voice, int64_t row) -> size_t {
		auto eit = dir_entries.find(std::make_pair(dir_page & 0xff, srcn));
		if (eit == dir_entries.end()) {
			std::ostringstream msg;
			msg << "voice " << voice << " row " << row << ": unreadable sample DIR=0x"
				<< std::hex << std::uppercase << std::setw(4) << std::setfill('0') << ((dir_page & 0xff) << 8)
				<< std::dec << " SRCN=" << srcn;
			throw std::runtime_error(msg.str());
		}
		const int start = eit->second.start, sample_loop = eit->second.loop;
		const auto key = std::make_pair(start, sample_loop);
		size_t parsed_idx = 0;
		auto pit = parsed_by_key.find(key);
		if (pit != parsed_by_key.end()) {
			parsed_idx = pit->second;
		} else {
			FurParsedSample ps;
			ps.start = start;
			ps.loop = sample_loop;
			int pos = start, blocks = 0, loop_sample = -1;
			bool last_loop_bit = false;
			while (pos + 9 <= int(SPC_RAM_SIZE)) {
				if (pos == sample_loop) loop_sample = blocks * 16;
				ps.brr.insert(ps.brr.end(), ram + pos, ram + pos + 9);
				++blocks;
				if (ram[pos] & 1) {
					last_loop_bit = (ram[pos] & 2) != 0;
					break;
				}
				pos += 9;
			}
			if (!blocks) {
				std::ostringstream msg;
				msg << "voice " << voice << " row " << row << ": unreadable sample DIR=0x"
					<< std::hex << std::uppercase << std::setw(4) << std::setfill('0') << ((dir_page & 0xff) << 8)
					<< std::dec << " SRCN=" << srcn;
				throw std::runtime_error(msg.str());
			}
			ps.samples = uint32_t(blocks) * 16;
			ps.looped = last_loop_bit && loop_sample >= 0 && uint32_t(loop_sample) < ps.samples;
			ps.loopStart = ps.looped ? uint32_t(loop_sample) : 0;
			parsed_idx = parsed_samples.size();
			parsed_samples.push_back(std::move(ps));
			parsed_by_key.emplace(key, parsed_idx);
		}
		auto uit = used_parsed.find(parsed_idx);
		if (uit != used_parsed.end()) return uit->second;
		if (song.samples.size() >= 32768)
			throw std::runtime_error("Fur supports at most 32768 samples");
		const FurParsedSample& ps = parsed_samples[parsed_idx];
		FurSampleData fs;
		char sample_name[32];
		std::snprintf(sample_name, sizeof(sample_name), "S%03d", int(song.samples.size()));
		fs.name = sample_name;
		fs.brr = ps.brr;
		fs.samples = ps.samples;
		fs.loop = ps.looped;
		fs.loopStart = ps.loopStart;
		const size_t module_idx = song.samples.size();
		song.samples.push_back(std::move(fs));
		used_parsed.emplace(parsed_idx, module_idx);
		return module_idx;
	};

	struct FurEnvState {
		bool useEnv = true;
		uint8_t gainMode = 0, gain = 127, a = 15, d = 7, s = 7, r = 0;
	};
	auto normalize_instrument_state = [](FurEnvState state) {
		if (state.useEnv) {
			state.gainMode = 0;
			state.gain = 127;
		} else if (state.gainMode == 0) {
			// Direct gain is an amplitude value, not an instrument shape. Fold
			// it into the output panning effects so one instrument can serve
			// every note using this sample.
			state.gain = 127;
			state.a = 15; state.d = 7; state.s = 7; state.r = 0;
		} else {
			state.a = 15; state.d = 7; state.s = 7; state.r = 0;
		}
		return state;
	};
	std::map<std::tuple<size_t, bool, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t>, int> instrument_map;
	std::vector<FurEnvState> instrument_base;
	auto add_instrument_for_sample = [&](size_t sample_idx, const FurEnvState& requested) -> int {
		const FurEnvState base = normalize_instrument_state(requested);
		const auto key = std::make_tuple(sample_idx, base.useEnv, base.gainMode, base.gain,
			base.a, base.d, base.s, base.r);
		auto it = instrument_map.find(key);
		if (it != instrument_map.end()) return it->second;
		if (song.instruments.size() >= 256)
			throw std::runtime_error("Fur supports at most 256 instruments");
		FurInstrumentData ins;
		ins.sample = uint16_t(sample_idx);
		ins.useEnv = base.useEnv;
		ins.gainMode = base.gainMode;
		ins.gain = base.gain;
		ins.a = base.a;
		ins.d = base.d;
		ins.s = base.s;
		ins.r = base.r;
		char ins_name[32];
		std::snprintf(ins_name, sizeof(ins_name), "I%03d", int(song.instruments.size()));
		ins.name = ins_name;
		const int idx = int(song.instruments.size());
		song.instruments.push_back(std::move(ins));
		instrument_base.push_back(base);
		instrument_map.emplace(key, idx);
		return idx;
	};

	int max_delay = initial_dsp[0x7d] & 0x0f;
	for (const auto& e : events)
		if (e.reg < 0x80 && e.reg == 0x7d) max_delay = std::max(max_delay, int(e.value & 0x0f));
	max_delay = std::clamp(max_delay, 0, 15);

	std::array<uint8_t, 128> regs = initial_dsp;
	std::array<uint8_t, 128> row0_regs{};
	bool got_row0 = false;
	std::array<bool, 8> sounding{}, initial_direct{}, legato{}, env_state_valid{};
	std::array<uint8_t, 8> last_envx{};
	std::array<int, 8> last_pitch{}, emitted_pan_l{}, emitted_pan_r{}, last_note_ins{};
	last_note_ins.fill(-1);
	// Platform reset starts at panL/panR=127; effect 81xx/82xx is doubled by
	// the SNES panning dispatch, so the equivalent effect value is 254.
	emitted_pan_l.fill(254);
	emitted_pan_r.fill(254);
	std::array<uint8_t, 8> emitted_invert{}, emitted_fir{};
	emitted_invert.fill(0);
	std::array<bool, 8> emitted_noise{}, emitted_echo_bit{}, emitted_mod{};
	std::array<uint8_t, 8> direct_gain{};
	direct_gain.fill(127);
	std::array<FurEnvState, 8> cur_env{};
	struct FurNormalNoteRef { FurCell* cell; int sample; int channel; int64_t row; uint32_t pitch; };
	std::array<int, 8> voice_sample{};
	voice_sample.fill(-1);
	std::vector<FurNormalNoteRef> normal_note_refs;
	std::map<int, std::vector<uint32_t>> normal_pitches;
	auto emit_note_cell = [&](FurCell& cell, uint32_t pitch, int sample_idx, int channel, int64_t row) {
		cell.note = FurNoteKind::Raw;
		cell.rawFreq = pitch;
		if (opt.fur_notes == FurNoteMode::Normal && sample_idx >= 0) {
			normal_note_refs.push_back({&cell, sample_idx, channel, row, pitch});
			normal_pitches[sample_idx].push_back(pitch);
		}
	};
	bool emitted_echo_on = false;
	uint8_t emitted_delay = 0, emitted_echo_l = 0, emitted_echo_r = 0, emitted_feedback = 0;
	uint8_t emitted_noise_freq = 0, emitted_dry_l = 0, emitted_dry_r = 0;

	auto cell_at_row = [&](int64_t rr, int ch) -> FurCell& {
		const auto loc = row_loc[size_t(rr)];
		return song.patterns[size_t(ch)][size_t(loc.first)][size_t(loc.second)];
	};

	size_t event_pos = 0;
	for (int64_t r = 0; r <= last_row; ++r) {
		std::array<bool, 8> kon_row{}, koff_row{}, env_write_row{}, envx_seen{};
		std::array<uint8_t, 8> envx_first{}, envx_final{};
		while (event_pos < events.size() && row_for(events[event_pos].clock) <= r) {
			const Write& e = events[event_pos++];
			if (e.reg >= 0x80) {
				const int v = int(e.reg) - 0x80;
				if (v >= 0 && v < 8) {
					if (!envx_seen[v]) envx_first[v] = e.value;
					envx_seen[v] = true;
					envx_final[v] = e.value;
				}
				continue;
			}
			regs[e.reg] = e.value;
			if (e.reg == 0x4c) {
				for (int v = 0; v < 8; ++v)
					if (e.value & (1 << v)) kon_row[v] = true;
			} else if (e.reg == 0x5c) {
				for (int v = 0; v < 8; ++v)
					if (e.value & (1 << v)) koff_row[v] = true;
			} else {
				const int v = int(e.reg) >> 4, s = int(e.reg) & 15;
				if (v < 8 && (s == 5 || s == 6 || s == 7)) env_write_row[v] = true;
			}
		}
		if (r == 0) {
			row0_regs = regs;
			got_row0 = true;
		}

		std::array<std::map<uint8_t, uint8_t>, 8> row_fx;
		auto set_local = [&](int v, uint8_t code, uint8_t value) {
			if (v >= 0 && v < 8) row_fx[v][code] = value;
		};
		auto env_from_regs = [&](int v) -> FurEnvState {
			const uint8_t adsr1 = regs[v * 16 + 5], adsr2 = regs[v * 16 + 6], gain_reg = regs[v * 16 + 7];
			FurEnvState target;
			target.a = adsr1 & 15;
			target.d = (adsr1 >> 4) & 7;
			target.s = (adsr2 >> 5) & 7;
			target.r = adsr2 & 31;
			if (adsr1 & 0x80) {
				target.useEnv = true;
				target.gainMode = 0;
				target.gain = 127;
			} else {
				target.useEnv = false;
				const uint8_t g = gain_reg;
				if (!(g & 0x80)) {
					target.gainMode = 0;
					target.gain = g & 0x7f;
				} else {
					const uint8_t m = (g >> 5) & 3;
					target.gainMode = m == 0 ? 4 : m == 1 ? 5 : m == 2 ? 6 : 7;
					target.gain = g & 0x1f;
				}
			}
			return target;
		};
		auto apply_env_target = [&](int v, const FurEnvState& target) {
			if (target.useEnv) {
				const bool entering = !env_state_valid[v] || !cur_env[v].useEnv;
				if (entering) {
					set_local(v, 0x15, 0x00);
					if (!env_state_valid[v]) {
						set_local(v, 0x20, target.a);
						set_local(v, 0x21, target.d);
						set_local(v, 0x22, target.s);
						set_local(v, 0x23, target.r);
					} else {
						if (cur_env[v].a != target.a) set_local(v, 0x20, target.a);
						if (cur_env[v].d != target.d) set_local(v, 0x21, target.d);
						if (cur_env[v].s != target.s) set_local(v, 0x22, target.s);
						if (cur_env[v].r != target.r) set_local(v, 0x23, target.r);
					}
				} else {
					if (cur_env[v].a != target.a) set_local(v, 0x20, target.a);
					if (cur_env[v].d != target.d) set_local(v, 0x21, target.d);
					if (cur_env[v].s != target.s) set_local(v, 0x22, target.s);
					if (cur_env[v].r != target.r) set_local(v, 0x23, target.r);
				}
			} else if (target.gainMode == 0) {
				// Direct gain is represented in the panning/volume effects so it
				// survives instrument reloads on note-on. Keep the instrument's
				// channel gain at full scale.
				const bool entering = !env_state_valid[v] || cur_env[v].useEnv || cur_env[v].gainMode != 0;
				if (entering) set_local(v, 0x15, 0x01);
				if (entering || cur_env[v].gain != 127) set_local(v, 0x16, 127);
				cur_env[v] = target;
				cur_env[v].gain = 127;
				env_state_valid[v] = true;
				return;
			} else {
				const uint8_t mode_fx = target.gainMode == 0 ? 1 : target.gainMode == 4 ? 2 :
					target.gainMode == 5 ? 3 : target.gainMode == 6 ? 4 : 5;
				const uint8_t gain_val = target.gainMode == 0 ? (target.gain & 0x7f) : (target.gain & 0x1f);
				const bool entering = !env_state_valid[v] || cur_env[v].useEnv;
				if (entering) {
					set_local(v, 0x15, mode_fx);
					set_local(v, 0x16, gain_val);
				} else {
					if (cur_env[v].gainMode != target.gainMode) set_local(v, 0x15, mode_fx);
					if (cur_env[v].gain != target.gain) set_local(v, 0x16, gain_val);
				}
			}
			cur_env[v] = target;
			env_state_valid[v] = true;
		};
		for (int v = 0; v < 8; ++v) {
			const FurEnvState state = env_from_regs(v);
			direct_gain[v] = (!state.useEnv && state.gainMode == 0) ? state.gain : 127;
		}
		std::vector<FurEffect> globals;
		auto add_global = [&](uint8_t code, uint8_t value) {
			globals.push_back({code, value});
		};

		const bool row0 = (r == 0);
		if (row0) {
			// Furnace's SNES reset already has pan 127/127, no invert, no
			// toggles, and the echo/FIR state from the chip flags. Only emit
			// row-0 effects where the snapshot actually differs from those
			// defaults; this preserves effect slots for instrument/gain
			// variations on the first row.
			for (int v = 0; v < 8; ++v) {
				const bool noise = (regs[0x3d] >> v) & 1;
				const bool echo = (regs[0x4d] >> v) & 1;
				const bool mod = (regs[0x2d] >> v) & 1;
				if (noise) set_local(v, 0x11, 1);
				if (mod) set_local(v, 0x13, 1);
				emitted_noise[v] = noise;
				emitted_echo_bit[v] = echo; // chip flag echoMask initializes this
				emitted_mod[v] = mod;
			}
			const bool echo_on = !(regs[0x6c] & 0x20);
			emitted_echo_on = echo_on;
			emitted_delay = regs[0x7d] & 0x0f;
			emitted_echo_l = regs[0x2c];
			emitted_echo_r = regs[0x3c];
			emitted_feedback = regs[0x0d];
			emitted_noise_freq = regs[0x6c] & 0x1f;
			emitted_dry_l = regs[0x0c];
			emitted_dry_r = regs[0x1c];
			for (int i = 0; i < 8; ++i)
				emitted_fir[i] = regs[0x0f + (i << 4)];
			// echoDelay is reserved at max_delay in the chip flags; set the
			// snapshot's actual delay only when it differs.
			if (emitted_delay != uint8_t(max_delay)) add_global(0x19, emitted_delay);
			if (emitted_noise_freq != 0) add_global(0x1d, emitted_noise_freq);
			if (emitted_dry_l != 127) add_global(0x1e, emitted_dry_l);
			if (emitted_dry_r != 127) add_global(0x1f, emitted_dry_r);
		} else {
			const bool echo_on = !(regs[0x6c] & 0x20);
			if (echo_on != emitted_echo_on) {
				emitted_echo_on = echo_on;
				add_global(0x18, echo_on ? 1 : 0);
			}
			const uint8_t delay = regs[0x7d] & 0x0f;
			if (delay != emitted_delay) {
				emitted_delay = delay;
				add_global(0x19, delay);
			}
			if (regs[0x2c] != emitted_echo_l) {
				emitted_echo_l = regs[0x2c];
				add_global(0x1a, emitted_echo_l);
			}
			if (regs[0x3c] != emitted_echo_r) {
				emitted_echo_r = regs[0x3c];
				add_global(0x1b, emitted_echo_r);
			}
			if (regs[0x0d] != emitted_feedback) {
				emitted_feedback = regs[0x0d];
				add_global(0x1c, emitted_feedback);
			}
			const uint8_t noise_freq = regs[0x6c] & 0x1f;
			if (noise_freq != emitted_noise_freq) {
				emitted_noise_freq = noise_freq;
				add_global(0x1d, emitted_noise_freq);
			}
			if (regs[0x0c] != emitted_dry_l) {
				emitted_dry_l = regs[0x0c];
				add_global(0x1e, emitted_dry_l);
			}
			if (regs[0x1c] != emitted_dry_r) {
				emitted_dry_r = regs[0x1c];
				add_global(0x1f, emitted_dry_r);
			}
			for (int i = 0; i < 8; ++i) {
				const uint8_t fv = regs[0x0f + (i << 4)];
				if (fv != emitted_fir[i]) {
					emitted_fir[i] = fv;
					add_global(uint8_t(0x30 + i), fv);
				}
			}
			for (int v = 0; v < 8; ++v) {
				const bool noise = (regs[0x3d] >> v) & 1;
				if (noise != emitted_noise[v]) {
					emitted_noise[v] = noise;
					set_local(v, 0x11, noise ? 1 : 0);
				}
				const bool echo = (regs[0x4d] >> v) & 1;
				if (echo != emitted_echo_bit[v]) {
					emitted_echo_bit[v] = echo;
					set_local(v, 0x12, echo ? 1 : 0);
				}
				const bool mod = (regs[0x2d] >> v) & 1;
				if (mod != emitted_mod[v]) {
					emitted_mod[v] = mod;
					set_local(v, 0x13, mod ? 1 : 0);
				}
			}
		}

		std::array<bool, 8> initial_trigger{};
		if (row0) {
			for (int v = 0; v < 8; ++v) {
				if (kon_row[v] || koff_row[v]) continue;
				if (envx_seen[v]) {
					if (envx_first[v] > 0) initial_trigger[v] = true;
				} else if (initial_dsp[v * 16 + 8] > 0) {
					initial_trigger[v] = true;
				}
			}
		}

		for (int v = 0; v < 8; ++v) {
			if (!kon_row[v]) continue;
			int pitch = (regs[v * 16 + 2] | ((regs[v * 16 + 3] & 0x3f) << 8)) & 0x3fff;
			pitch = std::clamp(pitch, 1, 0x3fff);
			const size_t sample_idx = resolve_sample(regs[0x5d], regs[v * 16 + 4], v, r);
			const FurEnvState target_env = env_from_regs(v);
			direct_gain[v] = (!target_env.useEnv && target_env.gainMode == 0) ? target_env.gain : 127;
			const int ins_idx = add_instrument_for_sample(sample_idx, target_env);
			FurCell& cell = cell_at_row(r, v);
			emit_note_cell(cell, uint32_t(pitch), int(sample_idx), v, r);
			cell.instrument = ins_idx;
			voice_sample[v] = int(sample_idx);
			if (legato[v]) {
				set_local(v, 0xea, 0x00);
				legato[v] = false;
			}
			sounding[v] = true;
			initial_direct[v] = false;
			last_pitch[v] = pitch;
			// Instruments are normalized to one base state per sample. Furnace
			// only reloads instrument state when the instrument column changes, so
			// restore/reconcile envelope and gain differences via effects.
			if (last_note_ins[v] != ins_idx) {
				cur_env[v] = instrument_base[size_t(ins_idx)];
				env_state_valid[v] = true;
			}
			apply_env_target(v, target_env);
			last_note_ins[v] = ins_idx;
		}

		if (row0) {
			for (int v = 0; v < 8; ++v) {
				if (!initial_trigger[v]) continue;
				const size_t sample_idx = resolve_sample(initial_dsp[0x5d], initial_dsp[v * 16 + 4], v, 0);
				int pitch = (initial_dsp[v * 16 + 2] | ((initial_dsp[v * 16 + 3] & 0x3f) << 8)) & 0x3fff;
				pitch = std::clamp(pitch, 1, 0x3fff);
				const uint8_t envx = envx_seen[v] ? envx_first[v] : initial_dsp[v * 16 + 8];
				FurEnvState target_env;
				bool direct_mode;
				if (env_write_row[v]) {
					target_env = env_from_regs(v);
					direct_gain[v] = (!target_env.useEnv && target_env.gainMode == 0) ? target_env.gain : 127;
					direct_mode = false;
				} else {
					target_env.useEnv = false;
					target_env.gainMode = 0;
					target_env.gain = envx;
					target_env.a = 15; target_env.d = 7; target_env.s = 7; target_env.r = 0;
					direct_gain[v] = envx;
					direct_mode = true;
				}
				const int ins_idx = add_instrument_for_sample(sample_idx, target_env);
				FurCell& cell = cell_at_row(r, v);
				emit_note_cell(cell, uint32_t(pitch), int(sample_idx), v, r);
				cell.instrument = ins_idx;
				voice_sample[v] = int(sample_idx);
				sounding[v] = true;
				last_pitch[v] = pitch;
				initial_direct[v] = direct_mode;
				cur_env[v] = instrument_base[size_t(ins_idx)];
				env_state_valid[v] = true;
				apply_env_target(v, target_env);
				last_note_ins[v] = ins_idx;
				if (direct_mode) last_envx[v] = envx;
			}
		}

		std::array<bool, 8> fast_silence_row{};
		for (int v = 0; v < 8; ++v) {
			if (kon_row[v] || !sounding[v] || !env_write_row[v] || (row0 && initial_trigger[v])) continue;
			const FurEnvState target = env_from_regs(v);
			if (target.useEnv) continue;
			const bool fast_decrease = (target.gainMode == 4 || target.gainMode == 5) && target.gain >= 24;
			const bool direct_zero = target.gainMode == 0 && target.gain == 0;
			if (fast_decrease || direct_zero) fast_silence_row[v] = true;
		}

		for (int v = 0; v < 8; ++v) {
			if (!(koff_row[v] || fast_silence_row[v]) || kon_row[v]) continue;
			FurCell& cell = cell_at_row(r, v);
			cell.note = FurNoteKind::Off;
			cell.instrument = -1;
			cell.rawFreq = 0;
			if (legato[v]) {
				set_local(v, 0xea, 0x00);
				legato[v] = false;
			}
		}

		std::array<bool, 8> silence_row{};
		for (int v = 0; v < 8; ++v) {
			if (kon_row[v]) continue;
			if (envx_seen[v] && (envx_final[v] & 0x7f) == 0) silence_row[v] = true;
			if (env_write_row[v]) {
				const uint8_t adsr1 = regs[v * 16 + 5], gain_reg = regs[v * 16 + 7];
				if (!(adsr1 & 0x80) && !(gain_reg & 0x80) && (gain_reg & 0x7f) == 0)
					silence_row[v] = true;
			}
		}

		for (int v = 0; v < 8; ++v) {
			int pitch = (regs[v * 16 + 2] | ((regs[v * 16 + 3] & 0x3f) << 8)) & 0x3fff;
			pitch = std::clamp(pitch, 1, 0x3fff);
			if (kon_row[v] || koff_row[v] || fast_silence_row[v] || (row0 && initial_trigger[v])) {
				if (!sounding[v] || fast_silence_row[v]) last_pitch[v] = pitch;
				continue;
			}
			if (sounding[v] && !silence_row[v] && pitch != last_pitch[v]) {
				FurCell& cell = cell_at_row(r, v);
				emit_note_cell(cell, uint32_t(pitch), voice_sample[v], v, r);
				cell.instrument = -1;
				if (!legato[v]) {
					set_local(v, 0xea, 0x01);
					legato[v] = true;
				}
				last_pitch[v] = pitch;
			} else if (!sounding[v] || silence_row[v]) {
				last_pitch[v] = pitch;
			}
		}

		for (int v = 0; v < 8; ++v) {
			if (kon_row[v] || (row0 && initial_trigger[v])) continue;
			if (initial_direct[v]) {
				if (env_write_row[v]) {
					initial_direct[v] = false;
					if (!fast_silence_row[v]) {
						const FurEnvState target = env_from_regs(v);
						direct_gain[v] = (!target.useEnv && target.gainMode == 0) ? target.gain : 127;
						apply_env_target(v, target);
					}
				} else if (envx_seen[v]) {
					const uint8_t new_env = envx_final[v] & 0x7f;
					if (new_env != last_envx[v]) {
						direct_gain[v] = new_env;
						last_envx[v] = new_env;
						if (new_env == 0) {
							initial_direct[v] = false;
							sounding[v] = false;
							if (legato[v]) {
								set_local(v, 0xea, 0x00);
								legato[v] = false;
							}
						}
					}
				}
			} else if (env_write_row[v] && sounding[v] && !fast_silence_row[v]) {
				const FurEnvState target = env_from_regs(v);
				direct_gain[v] = (!target.useEnv && target.gainMode == 0) ? target.gain : 127;
				// Instrument state owns ADSR definitions. Only retain genuine
				// non-terminal gain-mode changes as runtime effects.
				if (!target.useEnv) apply_env_target(v, target);
			}
			if (silence_row[v]) {
				sounding[v] = false;
				if (legato[v]) {
					set_local(v, 0xea, 0x00);
					legato[v] = false;
				}
			}
			if (envx_seen[v] && envx_final[v] == 0 && !kon_row[v]) sounding[v] = false;
		}

		// Emit channel volume/pan + invert after all per-voice envelope/gain
		// updates. Direct gain is folded into this effective amplitude so it
		// survives Furnace's instrument reload on note-on.
		for (int v = 0; v < 8; ++v) {
			const int pan_l = fur_pan_value_scaled(regs[v * 16 + 0], direct_gain[v]);
			const int pan_r = fur_pan_value_scaled(regs[v * 16 + 1], direct_gain[v]);
			const uint8_t inv = fur_invert_value_scaled(regs[v * 16 + 0], regs[v * 16 + 1], pan_l, pan_r);
			if (pan_l != emitted_pan_l[v]) {
				emitted_pan_l[v] = pan_l;
				set_local(v, 0x81, uint8_t(pan_l));
			}
			if (pan_r != emitted_pan_r[v]) {
				emitted_pan_r[v] = pan_r;
				set_local(v, 0x82, uint8_t(pan_r));
			}
			if (inv != emitted_invert[v]) {
				emitted_invert[v] = inv;
				set_local(v, 0x14, inv);
			}
		}

		size_t total_effects = globals.size();
		bool local_overflow = false;
		for (int v = 0; v < 8; ++v) {
			total_effects += row_fx[v].size();
			if (row_fx[v].size() > 8) local_overflow = true;
		}
		if (local_overflow || total_effects > 64)
			throw std::runtime_error("row " + std::to_string(r) + " needs " + std::to_string(total_effects) +
				" effects (Fur limit 8 per channel)");
		for (int v = 0; v < 8; ++v) {
			FurCell& cell = cell_at_row(r, v);
			cell.effects.reserve(cell.effects.size() + row_fx[v].size());
			for (const auto& [code, value] : row_fx[v]) cell.effects.push_back({code, value});
		}
		for (const FurEffect& fx : globals) {
			int best = 0;
			size_t best_count = cell_at_row(r, 0).effects.size();
			for (int ch = 1; ch < 8; ++ch) {
				const size_t count = cell_at_row(r, ch).effects.size();
				if (count < best_count) { best = ch; best_count = count; }
			}
			if (best_count >= 8)
				throw std::runtime_error("row " + std::to_string(r) + " needs " + std::to_string(total_effects) +
					" effects (Fur limit 8 per channel)");
			cell_at_row(r, best).effects.push_back(fx);
		}
	}
	if (!got_row0) throw std::runtime_error("Fur conversion produced no initial row");

	if (opt.fur_notes == FurNoteMode::Normal) {
		std::map<int, uint32_t> calibrated;
		for (const auto& entry : normal_pitches) {
			const int sample_idx = entry.first;
			if (sample_idx < 0 || sample_idx >= int(song.samples.size())) continue;
			const uint32_t center = fur_notes::calibrate_center_rate(entry.second);
			song.samples[size_t(sample_idx)].centerRate = center;
			calibrated[sample_idx] = center;
		}
		std::stable_sort(normal_note_refs.begin(), normal_note_refs.end(),
			[](const FurNormalNoteRef& a, const FurNormalNoteRef& b) {
				if (a.row != b.row) return a.row < b.row;
				return a.channel < b.channel;
			});
		std::array<int, 8> current_pitch_offset{};
		current_pitch_offset.fill(0);
		std::array<bool, 8> loop_pitch_synced{};
		loop_pitch_synced.fill(false);
		for (const FurNormalNoteRef& ref : normal_note_refs) {
			FurCell& cell = *ref.cell;
			if (cell.note != FurNoteKind::Raw || ref.channel < 0 || ref.channel >= 8) continue;
			uint32_t center = 32000;
			auto it = calibrated.find(ref.sample);
			if (it != calibrated.end()) center = it->second;
			int note = -1, offset = 0;
			if (!fur_notes::choose_normal_note_fine(ref.pitch, center, note, offset)) continue;
			const int ch = ref.channel;
			const bool need_loop_sync = has_loop && ref.row >= loop_row && !loop_pitch_synced[size_t(ch)];
			const bool need_fx = need_loop_sync || offset != current_pitch_offset[size_t(ch)];
			if (need_fx && cell.effects.size() >= 8) continue;
			cell.note = FurNoteKind::Normal;
			cell.noteValue = uint8_t(note);
			if (need_fx) {
				cell.effects.push_back({0xe5, uint8_t(offset + 128)});
				current_pitch_offset[size_t(ch)] = offset;
			}
			if (need_loop_sync) loop_pitch_synced[size_t(ch)] = true;
		}
	}

	auto add_control_effect = [&](int64_t row, uint8_t code, uint8_t value) {
		const auto loc = row_loc[size_t(row)];
		int best = -1;
		size_t best_count = std::numeric_limits<size_t>::max();
		for (int ch = 0; ch < 8; ++ch) {
			const auto& fx = song.patterns[ch][loc.first][loc.second].effects;
			if (fx.size() < best_count) { best = ch; best_count = fx.size(); }
		}
		if (best < 0 || best_count >= 8)
			throw std::runtime_error("row " + std::to_string(row) + " has no free effect slot for order control");
		song.patterns[best][loc.first][loc.second].effects.push_back({code, value});
	};
	for (size_t oi = 0; oi < spans.size(); ++oi) {
		const int64_t last_order_row = spans[oi].start + spans[oi].rows - 1;
		if (oi + 1 < spans.size()) {
			if (spans[oi].rows < song.patLen) add_control_effect(last_order_row, 0x0d, 0x00);
		} else if (has_loop) {
			add_control_effect(last_order_row, 0x0b, uint8_t(loop_order));
		} else {
			add_control_effect(last_order_row, 0xff, 0x00);
		}
	}

	song.effectCols.assign(8, 1);
	for (int ch = 0; ch < 8; ++ch) {
		size_t max_fx = 0;
		for (const auto& pat : song.patterns[ch])
			for (const auto& cell : pat)
				max_fx = std::max(max_fx, cell.effects.size());
		if (max_fx > 8)
			throw std::runtime_error("channel " + std::to_string(ch) + " needs " + std::to_string(max_fx) +
				" effects (Fur limit 8 per channel)");
		song.effectCols[ch] = uint8_t(std::max<size_t>(1, max_fx));
	}

	uint64_t used = 0x400 + 8 * 4 + 8 * 9 * 16 + uint64_t(song.samples.size()) * 4;
	for (const auto& s : song.samples) used += s.brr.size();
	const uint64_t capacity = uint64_t(0xf800 - max_delay * 2048);
	if (used > capacity)
		throw std::runtime_error("Fur SNES sample memory overflow: need " + std::to_string(used) +
			" bytes, capacity " + std::to_string(capacity) + " bytes");

	const auto& init = row0_regs;
	std::ostringstream flags;
	flags << "volScaleL=0\nvolScaleR=0\n";
	flags << "echo=" << (!(init[0x6c] & 0x20) ? "true" : "false") << "\n";
	flags << "echoVolL=" << signed8(init[0x2c]) << "\n";
	flags << "echoVolR=" << signed8(init[0x3c]) << "\n";
	flags << "echoDelay=" << max_delay << "\n";
	flags << "echoFeedback=" << signed8(init[0x0d]) << "\n";
	for (int i = 0; i < 8; ++i)
		flags << "echoFilter" << i << "=" << signed8(init[0x0f + (i << 4)]) << "\n";
	flags << "echoMask=" << int(init[0x4d]) << "\n";
	flags << "interpolationOff=false\nantiClick=false\n";
	song.chipFlags = flags.str();

	Bytes fur = write_fur(song);
	write_file(out, fur);
	{
		std::lock_guard<std::mutex> lock(output_mutex);
		std::cout << "wrote " << out << " (" << song.samples.size() << " samples, "
			<< song.instruments.size() << " instruments, " << (last_row + 1) << " rows, "
			<< seconds << " seconds";
		if (has_loop) std::cout << ", loop " << *loop << "s";
		std::cout << ", " << grid.description << ")\n";
	}
}

static void debug_export(const fs::path& input, const Options& opt)
{
	Bytes data = read_file(input);
	if(data.size()<SPC_DSP_OFFSET+SPC_DSP_SIZE||std::memcmp(data.data(),"SNES-SPC700 Sound File Data",25))
		throw std::runtime_error("invalid SPC: "+input.string());
	auto samples=extract_samples(data.data()+SPC_RAM_OFFSET,data.data()+SPC_DSP_OFFSET,opt.max_samples);
	Timing ti=timing(data,opt.fallback);double seconds=opt.playback>=0?opt.playback:ti.duration;const double traced_seconds=seconds;
	AudioStats traced_original;auto events=trace_spc(data,seconds,&traced_original);auto loop=ti.loop_start;
	if(!loop&&!opt.no_loop_detect)if(auto found=detect_loop(events,data.data()+SPC_DSP_OFFSET)){loop=found->first;seconds=found->second;}
	const int64_t end=std::llround(seconds*SPC_CLOCK);
	events.erase(std::remove_if(events.begin(),events.end(),[=](const Write&w){return w.clock>end;}),events.end());
	bool noise_used=true;if(opt.prune_samples)noise_used=mark_unused_samples(samples,data.data()+SPC_DSP_OFFSET,events);auto ram=build_ram(samples,opt.prune_samples,noise_used,opt.opl4_ram_size);
	Tail complete=playback(data.data()+SPC_DSP_OFFSET,samples,events,seconds,opt.hardware_gain,opt.minimum_tl,-1,loop);
	const double gain=opt.header_gain_set?opt.header_gain:matched_header_gain(data,ram,complete,seconds,-1,opt.jobs>1,seconds==traced_seconds?&traced_original:nullptr);
	const fs::path dir=fs::current_path()/"debug";const std::string stem=input.stem().string();
	for(int voice=0;voice<8;++voice){
		const fs::path original=dir/(stem+"-spc-voice-"+std::to_string(voice)+".wav");
		const fs::path converted=dir/(stem+"-vgm-voice-"+std::to_string(voice)+".wav");
		const fs::path direct=dir/(stem+"-vgm-voice-"+std::to_string(voice)+"-direct.wav");
		const fs::path echo=dir/(stem+"-vgm-voice-"+std::to_string(voice)+"-echo.wav");
		std::cout<<"rendering voice "<<voice<<" original SPC\n";
		render_spc_wav(data,seconds,voice,original);
		Tail solo=playback(data.data()+SPC_DSP_OFFSET,samples,events,seconds,opt.hardware_gain,opt.minimum_tl,voice,loop);
		Tail solo_direct=playback(data.data()+SPC_DSP_OFFSET,samples,events,seconds,opt.hardware_gain,opt.minimum_tl,voice,loop,true,false);
		Tail solo_echo=playback(data.data()+SPC_DSP_OFFSET,samples,events,seconds,opt.hardware_gain,opt.minimum_tl,voice,loop,false,true);
		std::cout<<"rendering voice "<<voice<<" converted VGM\n";
		render_vgm_wav(build_vgm(ram,solo,gain),solo.total,converted);
		render_vgm_wav(build_vgm(ram,solo_direct,gain),solo_direct.total,direct);
		render_vgm_wav(build_vgm(ram,solo_echo,gain),solo_echo.total,echo);
		std::cout<<"wrote "<<original<<"\n"<<"wrote "<<converted<<"\n"<<"wrote "<<direct<<"\n"<<"wrote "<<echo<<"\n";
	}
}
static void usage(const char* n) {
	std::cerr << "usage: " << n << " input.spc [-o output.fur] [--format fur|vgm] [--fur-notes normal|raw] [--tempo auto|frame|BPM] [--creator NAME] [--playback SECONDS] [--fallback-seconds N] [--max-samples N] [--auto-playback] [--no-loop-detect] [--jobs N]\n"
		<< "       " << n << " --batch DIR [--format fur|vgm] [--batch-output DIR] [--creator NAME] [--tempo auto|frame|BPM] [--jobs N]\n"
		<< "       " << n << " --format vgm input.spc [-o output.vgm] [--wav] [--manifest file.csv] [--auto-playback] [--prune-samples] [--opl4-ram-kib N] [--playback-gain-db N] [--hardware-gain-db N] [--minimum-tl N] [--solo-voice N] [--jobs N]\n"
		<< "       " << n << " --debug input.spc [--playback SECONDS] [--prune-samples] [--opl4-ram-kib N] [--jobs N]\n"
		<< "       " << n << " --batch DIR [--format vgm] [--batch-output DIR] [--creator NAME] [--manifest-output DIR] [--prune-samples] [--opl4-ram-kib N] [--jobs N]\n"
		<< "       " << n << " --version\n";
}
static Options parse(int ac, char** av) {
	Options o;
	for (int i = 1; i < ac; ++i) {
		std::string a = av[i];
		auto value = [&]() {
			if (++i >= ac) throw std::runtime_error("missing value after " + a);
			return std::string(av[i]);
		};
		auto mark = [&]() { o.explicit_options.push_back(a); };
		if (a == "-o" || a == "--output") { mark(); o.output = value(); }
		else if (a == "--format") {
			const std::string f = value();
			if (f == "fur") o.format = OutputFormat::Fur;
			else if (f == "vgm") o.format = OutputFormat::Vgm;
			else throw std::runtime_error("--format must be fur or vgm");
		}
		else if (a == "--fur-notes") {
			mark();
			const std::string m = value();
			if (m == "normal") o.fur_notes = FurNoteMode::Normal;
			else if (m == "raw") o.fur_notes = FurNoteMode::Raw;
			else throw std::runtime_error("--fur-notes must be normal or raw");
		}
		else if (a == "--tempo") {
			mark();
			const std::string m = value();
			if (m == "auto") o.fur_tempo = FurTempoMode::Auto;
			else if (m == "frame") o.fur_tempo = FurTempoMode::Frame;
			else {
				try {
					size_t used = 0;
					const double bpm = std::stod(m, &used);
					if (used != m.size() || !std::isfinite(bpm) || bpm < 1.0 || bpm > 1000.0)
						throw std::invalid_argument("out of range");
					o.fur_tempo = FurTempoMode::Manual;
					o.fur_tempo_bpm = bpm;
				} catch (...) {
					throw std::runtime_error("--tempo must be auto, frame, or a BPM between 1 and 1000");
				}
			}
		}
		else if (a == "--manifest") { mark(); o.manifest = value(); }
		else if (a == "--batch") { mark(); o.batch = value(); }
		else if (a == "--batch-output") { mark(); o.batch_output = value(); }
		else if (a == "--manifest-output") { mark(); o.manifest_output = value(); }
		else if (a == "--creator") { mark(); o.creator = value(); }
		else if (a == "--playback") { mark(); o.playback = std::stod(value()); }
		else if (a == "--fallback-seconds") { mark(); o.fallback = std::stod(value()); }
		else if (a == "--playback-gain-db") { mark(); o.header_gain = std::stod(value()); o.header_gain_set = true; }
		else if (a == "--hardware-gain-db") { mark(); o.hardware_gain = std::stod(value()); }
		else if (a == "--minimum-tl") { mark(); o.minimum_tl = std::stoi(value()); }
		else if (a == "--max-samples") { mark(); o.max_samples = std::stoi(value()); }
		else if (a == "--solo-voice") { mark(); o.solo_voice = std::stoi(value()); }
		else if (a == "--opl4-ram-kib") {
			mark();
			auto kib = std::stoul(value());
			if (kib > 2048) throw std::runtime_error("--opl4-ram-kib must be a multiple of 128 from 128 through 2048");
			o.opl4_ram_size = uint32_t(kib * 1024);
		}
		else if (a == "--jobs") { mark(); o.jobs = std::stoi(value()); }
		else if (a == "--debug") { mark(); o.debug = true; }
		else if (a == "--wav") { mark(); o.wav = true; }
		else if (a == "--auto-playback") { mark(); o.auto_playback = true; }
		else if (a == "--no-loop-detect") { mark(); o.no_loop_detect = true; }
		else if (a == "--prune-samples") { mark(); o.prune_samples = true; }
		else if (a == "--version") { std::cout << "spc2vgm " << SPC2VGM_VERSION << '\n'; std::exit(0); }
		else if (a == "-h" || a == "--help") { usage(av[0]); std::exit(0); }
		else if (a[0] == '-') throw std::runtime_error("unknown option " + a);
		else o.input = a;
	}
	if (o.jobs < 1) throw std::runtime_error("--jobs must be at least 1");
	if (o.opl4_ram_size < 128 * 1024 || o.opl4_ram_size > OPL4_MAX_RAM_SIZE || o.opl4_ram_size % (128 * 1024))
		throw std::runtime_error("--opl4-ram-kib must be a multiple of 128 from 128 through 2048");
	if (o.format == OutputFormat::Fur) {
		static const char* const vgm_only[] = {
			"--wav", "--debug", "--manifest", "--manifest-output", "--opl4-ram-kib",
			"--playback-gain-db", "--hardware-gain-db", "--minimum-tl", "--solo-voice", "--prune-samples"
		};
		for (const char* opt : vgm_only)
			if (std::find(o.explicit_options.begin(), o.explicit_options.end(), opt) != o.explicit_options.end())
				throw std::runtime_error(std::string("--format fur cannot be used with ") + opt);
	} else {
		if (std::find(o.explicit_options.begin(), o.explicit_options.end(), "--fur-notes") != o.explicit_options.end())
			throw std::runtime_error("--format vgm cannot be used with --fur-notes");
		if (std::find(o.explicit_options.begin(), o.explicit_options.end(), "--tempo") != o.explicit_options.end())
			throw std::runtime_error("--format vgm cannot be used with --tempo");
	}
	return o;
}
int main(int ac, char** av) {
	try {
		Options o = parse(ac, av);
		if (!o.batch.empty()) {
			if (o.debug || o.wav) throw std::runtime_error("--debug and --wav only accept a single SPC");
			const bool fur = o.format == OutputFormat::Fur;
			fs::path out = o.batch_output.empty() ? o.batch / (fur ? "fur" : "vgm") : o.batch_output;
			std::vector<fs::path> files;
			for (auto& e : fs::directory_iterator(o.batch))
				if (e.path().extension() == ".spc") files.push_back(e.path());
			std::sort(files.begin(), files.end());
			const int worker_count = std::min<int>(o.jobs, int(files.size()));
			Options worker_options = o;
			if (worker_count > 1) worker_options.jobs = 1;
			size_t next = 0;
			std::mutex work_mutex;
			std::exception_ptr failure;
			auto worker = [&] {
				for (;;) {
					fs::path p;
					{
						std::lock_guard<std::mutex> lock(work_mutex);
						if (failure || next >= files.size()) return;
						p = files[next++];
					}
					try {
						const std::string ext = fur ? ".fur" : ".vgm";
						fs::path csv = o.manifest_output.empty() ? fs::path{} : o.manifest_output / (p.stem().string() + ".csv");
						if (fur) convert_fur(p, out / (p.stem().string() + ext), worker_options);
						else convert_vgm(p, out / (p.stem().string() + ext), csv, worker_options);
					} catch (const std::exception& e) {
						std::lock_guard<std::mutex> lock(work_mutex);
						if (!failure) failure = std::make_exception_ptr(std::runtime_error(p.string() + ": " + e.what()));
						return;
					} catch (...) {
						std::lock_guard<std::mutex> lock(work_mutex);
						if (!failure) failure = std::current_exception();
						return;
					}
				}
			};
#ifdef __EMSCRIPTEN__
			worker();
#else
			std::vector<std::thread> workers;
			for (int i = 0; i < worker_count; ++i) workers.emplace_back(worker);
			for (auto& t : workers) t.join();
#endif
			if (failure) std::rethrow_exception(failure);
			return 0;
		}
		if (o.input.empty()) { usage(av[0]); return 2; }
		if (o.debug) {
			if (o.wav) throw std::runtime_error("--debug and --wav cannot be combined");
			debug_export(o.input, o);
			return 0;
		}
		if (o.output.empty()) {
			o.output = o.input;
			o.output.replace_extension(o.format == OutputFormat::Fur ? ".fur" : ".vgm");
		}
		if (o.format == OutputFormat::Fur) convert_fur(o.input, o.output, o);
		else convert_vgm(o.input, o.output, o.manifest, o);
		return 0;
	} catch (const std::exception& e) {
		std::cerr << e.what() << '\n';
		return 1;
	}
}
