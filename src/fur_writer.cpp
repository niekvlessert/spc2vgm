#include "fur_writer.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace {

struct FurBuf {
	std::vector<uint8_t> bytes;

	void raw(const void* data, size_t size) {
		const uint8_t* p = static_cast<const uint8_t*>(data);
		bytes.insert(bytes.end(), p, p + size);
	}
	void raw(const std::string& text) {
		raw(text.data(), text.size());
	}
	void u8(uint8_t v) { bytes.push_back(v); }
	void u16(uint16_t v) {
		bytes.push_back(uint8_t(v));
		bytes.push_back(uint8_t(v >> 8));
	}
	void u32(uint32_t v) {
		for (int i = 0; i < 4; ++i) bytes.push_back(uint8_t(v >> (i * 8)));
	}
	void f32(float v) {
		uint32_t bits;
		std::memcpy(&bits, &v, sizeof(bits));
		u32(bits);
	}
	void strz(const std::string& text) {
		raw(text);
		u8(0);
	}
	void pad(size_t count) { bytes.insert(bytes.end(), count, 0); }
	void patch_u32(size_t offset, uint32_t v) {
		for (int i = 0; i < 4; ++i) bytes[offset + i] = uint8_t(v >> (i * 8));
	}
	size_t begin_block(const char magic[4]) {
		raw(magic, 4);
		const size_t size_offset = bytes.size();
		u32(0);
		return size_offset;
	}
	void end_block(size_t size_offset) {
		patch_u32(size_offset, uint32_t(bytes.size() - (size_offset + 4)));
	}
};

void write_feature(FurBuf& b, const char tag[2], const std::vector<uint8_t>& payload) {
	b.raw(tag, 2);
	b.u16(uint16_t(payload.size()));
	if (!payload.empty()) b.raw(payload.data(), payload.size());
}

} // namespace

std::vector<uint8_t> write_fur(const FurModule& song) {
	constexpr size_t channels = 8;
	constexpr unsigned short INS_SNES = 29;
	constexpr uint8_t SAMPLE_DEPTH_BRR = 9;

	if (song.orders.size() != channels)
		throw std::runtime_error("Fur module must have exactly 8 channels");
	if (song.patterns.size() != channels)
		throw std::runtime_error("Fur module must have exactly 8 pattern channels");
	if (song.effectCols.size() != channels)
		throw std::runtime_error("Fur module must define effect columns for 8 channels");
	if (song.patLen < 1 || song.patLen > 256)
		throw std::runtime_error("Fur pattern length must be between 1 and 256 rows");

	const size_t orders_len = song.orders[0].size();
	if (orders_len < 1 || orders_len > 256)
		throw std::runtime_error("Fur supports between 1 and 256 orders; song has " + std::to_string(orders_len));
	for (size_t ch = 0; ch < channels; ++ch) {
		if (song.orders[ch].size() != orders_len)
			throw std::runtime_error("Fur orders have inconsistent lengths");
		if (song.patterns[ch].size() != orders_len)
			throw std::runtime_error("Fur patterns have inconsistent channel/order counts");
		for (int value : song.orders[ch])
			if (value < 0 || value >= int(orders_len) || value > 255)
				throw std::runtime_error("Fur order references an invalid pattern index");
	}

	if (song.instruments.size() > 256)
		throw std::runtime_error("Fur supports at most 256 instruments");
	if (song.samples.size() > 32768)
		throw std::runtime_error("Fur supports at most 32768 samples");

	for (size_t i = 0; i < channels; ++i) {
		const uint8_t cols = song.effectCols[i];
		if (cols < 1 || cols > 8)
			throw std::runtime_error("Fur effect column count must be between 1 and 8");
		for (int oi = 0; oi < int(orders_len); ++oi) {
			const auto& rows = song.patterns[i][oi];
			if (rows.size() > song.patLen)
				throw std::runtime_error("Fur pattern has more rows than patLen");
			for (size_t r = 0; r < rows.size(); ++r) {
				const FurCell& cell = rows[r];
				if (cell.effects.size() > 8)
					throw std::runtime_error("row has more than 8 effects in one Fur channel");
				if (cell.instrument >= int(song.instruments.size()))
					throw std::runtime_error("Fur cell references an invalid instrument");
				if (cell.note == FurNoteKind::Raw && cell.rawFreq == 0)
					throw std::runtime_error("Fur raw note has zero frequency");
				if (cell.note == FurNoteKind::Normal && cell.noteValue >= 180)
					throw std::runtime_error("Fur normal note value must be below 180");
				if (cell.note == FurNoteKind::None && cell.instrument >= 0)
					throw std::runtime_error("Fur cell has an instrument without a note");
			}
		}
	}

	for (const auto& sample : song.samples) {
		if (sample.brr.empty() || sample.brr.size() % 9 != 0)
			throw std::runtime_error("Fur BRR sample length must be a non-zero multiple of 9 bytes");
		const uint64_t expected = uint64_t(sample.brr.size() / 9) * 16;
		if (expected != sample.samples)
			throw std::runtime_error("Fur BRR sample length does not match sample count");
		if (expected > std::numeric_limits<uint32_t>::max())
			throw std::runtime_error("Fur BRR sample is too long");
		if (sample.loop && sample.loopStart >= sample.samples)
			throw std::runtime_error("Fur sample loop start is outside the sample");
		if (sample.centerRate == 0)
			throw std::runtime_error("Fur sample center rate must be positive");
	}
	for (const auto& ins : song.instruments) {
		if (ins.sample >= song.samples.size())
			throw std::runtime_error("Fur instrument references an invalid sample");
		if (ins.gainMode != 0 && ins.gainMode != 4 && ins.gainMode != 5 && ins.gainMode != 6 && ins.gainMode != 7)
			throw std::runtime_error("Fur SNES instrument has an unsupported gain mode");
	}

	FurBuf b;
	// Module header. INFO starts at offset 32 and is patched by the pointer at 20.
	b.raw("-Furnace module-", 16);
	b.u16(157);
	b.u16(0);
	b.u32(32);
	b.pad(8);

	const size_t info_size_off = b.begin_block("INFO");
	b.u8(0); // timebase - 1
	b.u8(song.speed ? song.speed : 1); // speed 1
	b.u8(song.speed ? song.speed : 1); // speed 2
	b.u8(1); // arpeggio length
	b.f32(song.hz);
	b.u16(song.patLen);
	b.u16(uint16_t(orders_len));
	b.u8(song.hilightA);
	b.u8(song.hilightB);
	b.u16(uint16_t(song.instruments.size()));
	b.u16(0); // wavetables
	b.u16(uint16_t(song.samples.size()));
	const uint32_t pattern_count = uint32_t(channels * orders_len);
	b.u32(pattern_count);

	// 32 chip slots, only system 0 is SNES (0x87).
	for (int i = 0; i < 32; ++i) b.u8(i == 0 ? 0x87 : 0);
	// old per-system volume and panning arrays
	for (int i = 0; i < 32; ++i) b.u8(64);
	for (int i = 0; i < 32; ++i) b.u8(0);
	const size_t flag_ptr_off = b.bytes.size();
	b.pad(32 * 4);

	b.strz(song.title);
	b.strz(song.artist);
	b.f32(440.0f);

	// Compatibility flags phase 1 (version >= 69), matching proven Fur 157 files.
	const uint8_t compat1[20] = {
		0, 2, 2, 1, 0, 0, 0, 0, 1, 1, 0, 0, 0, 1, 0, 0, 0, 0, 1, 1
	};
	b.raw(compat1, sizeof(compat1));

	const size_t ins_ptr_off = b.bytes.size();
	for (size_t i = 0; i < song.instruments.size(); ++i) b.u32(0);
	const size_t smp_ptr_off = b.bytes.size();
	for (size_t i = 0; i < song.samples.size(); ++i) b.u32(0);
	const size_t pat_ptr_off = b.bytes.size();
	for (uint32_t i = 0; i < pattern_count; ++i) b.u32(0);

	for (size_t ch = 0; ch < channels; ++ch)
		for (size_t oi = 0; oi < orders_len; ++oi)
			b.u8(uint8_t(song.orders[ch][oi]));
	for (size_t ch = 0; ch < channels; ++ch)
		b.u8(song.effectCols[ch]);
	for (size_t ch = 0; ch < channels; ++ch) b.u8(1); // visible
	for (size_t ch = 0; ch < channels; ++ch) b.u8(0); // collapsed
	for (size_t ch = 0; ch < channels; ++ch) b.strz("");
	for (size_t ch = 0; ch < channels; ++ch) b.strz("");
	b.strz(""); // song comments
	b.f32(1.0f); // master volume

	// Compatibility flags phase 2 (version >= 130).
	const uint8_t compat2[28] = {
		0, 0, 0, 0, 0, 1, 1, 0, 1, 1, 0, 0, 1, 1,
		0, 0, 1, 1, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0
	};
	b.raw(compat2, sizeof(compat2));

	b.u16(150); // virtual tempo numerator
	b.u16(150); // virtual tempo denominator
	b.strz(song.title); // subsong name
	b.strz(""); // subsong notes
	b.u8(0); // extra subsongs
	b.pad(3);

	// Additional metadata (version >= 103): system, category/game, JP fields.
	b.strz("Super Nintendo Entertainment System");
	b.strz(song.game);
	b.strz("");
	b.strz("");
	b.strz("");
	b.strz("");

	// System output config for the single SNES system.
	b.f32(1.0f);
	b.f32(0.0f);
	b.f32(0.0f);
	b.u32(0); // patchbay connections
	b.u8(1); // automatic patchbay

	b.pad(8); // compatibility flags phase 3 (version >= 138)
	b.u8(2); // speed pattern count
	b.u8(1);
	b.u8(1);
	b.pad(14);
	b.u8(0); // groove count
	const size_t adir_ptr_off = b.bytes.size();
	b.u32(0);
	b.u32(0);
	b.u32(0);
	b.end_block(info_size_off);

	// FLAG block for system 0.
	const size_t flag_ptr = b.bytes.size();
	{
		const size_t size_off = b.begin_block("FLAG");
		b.strz(song.chipFlags);
		b.end_block(size_off);
	}
	b.patch_u32(flag_ptr_off, uint32_t(flag_ptr));

	// Empty asset directories (ins, wave, sample).
	size_t adir_ptrs[3];
	for (int i = 0; i < 3; ++i) {
		adir_ptrs[i] = b.bytes.size();
		const size_t size_off = b.begin_block("ADIR");
		b.u32(0);
		b.end_block(size_off);
		b.patch_u32(adir_ptr_off + 4 * i, uint32_t(adir_ptrs[i]));
	}

	// Instruments.
	for (size_t i = 0; i < song.instruments.size(); ++i) {
		const FurInstrumentData& ins = song.instruments[i];
		b.patch_u32(ins_ptr_off + 4 * i, uint32_t(b.bytes.size()));
		const size_t size_off = b.begin_block("INS2");
		b.u16(157);
		b.u16(INS_SNES);

		std::vector<uint8_t> name_payload(ins.name.begin(), ins.name.end());
		name_payload.push_back(0);
		write_feature(b, "NA", name_payload);

		std::vector<uint8_t> sm;
		sm.push_back(uint8_t(ins.sample));
		sm.push_back(uint8_t(ins.sample >> 8));
		sm.push_back(0x02); // use sample
		sm.push_back(0); // wave length
		write_feature(b, "SM", sm);

		std::vector<uint8_t> sn(5);
		sn[0] = uint8_t(((ins.d & 7) << 4) | (ins.a & 15));
		sn[1] = uint8_t(((ins.s & 7) << 5) | (ins.r & 31));
		sn[2] = uint8_t((ins.useEnv ? 0x10 : 0) | (ins.gainMode & 7));
		sn[3] = ins.gain;
		sn[4] = 0; // sus=0, d2=0: native SNES key-off release
		write_feature(b, "SN", sn);

		std::vector<uint8_t> ma(3);
		ma[0] = 8;
		ma[1] = 0;
		ma[2] = 0xff;
		write_feature(b, "MA", ma);

		b.raw("EN", 2);
		b.end_block(size_off);
	}

	// Samples.
	for (size_t i = 0; i < song.samples.size(); ++i) {
		const FurSampleData& s = song.samples[i];
		b.patch_u32(smp_ptr_off + 4 * i, uint32_t(b.bytes.size()));
		const size_t size_off = b.begin_block("SMP2");
		b.strz(s.name);
		b.u32(s.samples);
		b.u32(s.centerRate);
		b.u32(s.centerRate);
		b.u8(SAMPLE_DEPTH_BRR);
		b.u8(0); // loop mode forward
		b.u8(0); // BRR emphasis
		b.u8(0); // dither/BRR no-filter flags
		if (s.loop) {
			b.u32(s.loopStart);
			b.u32(s.samples);
		} else {
			b.u32(0xffffffffu);
			b.u32(0xffffffffu);
		}
		for (int mask = 0; mask < 4; ++mask) b.u32(1); // render on system 0
		if (!s.brr.empty()) b.raw(s.brr.data(), s.brr.size());
		b.end_block(size_off);
	}

	// Patterns (PATN format from version 157).
	for (size_t ch = 0; ch < channels; ++ch) {
		for (size_t oi = 0; oi < orders_len; ++oi) {
			const size_t pattern_slot = ch * orders_len + oi;
			b.patch_u32(pat_ptr_off + 4 * pattern_slot, uint32_t(b.bytes.size()));
			const size_t size_off = b.begin_block("PATN");
			b.u8(0); // subsong
			b.u8(uint8_t(ch));
			b.u16(uint16_t(oi));
			b.strz("");

			const auto& rows = song.patterns[ch][oi];
			for (size_t r = 0; r < song.patLen; ++r) {
				if (r >= rows.size()) {
					b.u8(0);
					continue;
				}
				const FurCell& cell = rows[r];
				const bool empty = cell.note == FurNoteKind::None && cell.instrument < 0 && cell.effects.empty();
				if (empty) {
					b.u8(0);
					continue;
				}

				uint8_t mask = 0;
				uint16_t extra = 0;
				std::vector<uint8_t> payload;

				if (cell.note != FurNoteKind::None) {
					mask |= 0x01;
					if (cell.note == FurNoteKind::Raw) {
						payload.push_back(183);
						const uint32_t freq = cell.rawFreq & 0x3fffffff;
						for (int i = 0; i < 4; ++i) payload.push_back(uint8_t(freq >> (i * 8)));
					} else if (cell.note == FurNoteKind::Normal) {
						payload.push_back(cell.noteValue);
					} else {
						payload.push_back(180);
					}
				}
				if (cell.instrument >= 0) {
					mask |= 0x02;
					payload.push_back(uint8_t(cell.instrument));
				}
				if (!cell.effects.empty()) {
					mask |= 0x08 | 0x10;
					if (cell.effects.size() > 1) {
						mask |= 0x20;
						if (cell.effects.size() > 4) mask |= 0x40;
						unsigned bit = 1;
						for (size_t e = 0; e < cell.effects.size(); ++e) {
							extra |= uint16_t(bit | (bit << 1));
							bit <<= 2;
						}
					}
					for (const FurEffect& fx : cell.effects) {
						payload.push_back(fx.code);
						payload.push_back(fx.value);
					}
				}

				b.u8(mask);
				if (mask & 0x20) b.u8(uint8_t(extra & 0xff));
				if (mask & 0x40) b.u8(uint8_t(extra >> 8));
				for (uint8_t v : payload) b.u8(v);
			}
			b.u8(0xff);
			b.end_block(size_off);
		}
	}

	return b.bytes;
}
