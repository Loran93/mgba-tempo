/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "CommandAudio.h"
#ifdef M_CORE_GBA

#include <algorithm>
#include <cstring>
#include <cstdlib>

#include <mgba/core/core.h>
#include <mgba/core/blip_buf.h>
#include <mgba/gba/core.h>
#include <mgba/internal/arm/arm.h>
#include <mgba/internal/gba/bios.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#include <mgba-util/vfs.h>
#include "rom.h"

namespace {
constexpr unsigned RAM = 0x03000000;
constexpr unsigned CART = 0x08000000;


uint8_t* internal(mCore* core) {
	return reinterpret_cast<uint8_t*>(static_cast<GBA*>(core->board)->memory.iwram);
}
}

namespace QGBA {

CommandAudio::~CommandAudio() { close(); }

void CommandAudio::close() {
	if (player) {
		mCoreConfigDeinit(&player->config);
		player->deinit(player);
		player = nullptr;
	}
	reset();
}

void CommandAudio::reset() {
	active = false;
	disabled = false;
	count = 0;
	splice = hasSample = false;
	std::memset(previous, 0, sizeof(previous));
}

void CommandAudio::detect(const Rom& r) {
	close();
	rom = nullptr;
	// Cross-check the literal pool against the DMA destinations, queue,
	// voice layout, and complete sequence table. No title or ROM offsets.
	for (size_t pos = 0x24; pos + 0xd4 <= r.data.size(); pos += 4) {
		if (r.data[pos] != 2 || r.data[pos+1] != 0x88) continue;
		const unsigned a = CART + pos;
		auto word = [&](int off) { return r.u32(a + off); };
		if (word(0) != 0x8802 || word(4) != 0x210e ||
		    word(-0x14) != 0x04000060 || word(0x28) != 0x040000a0 ||
		    word(0x2c) != 0x040000a4 || word(0xd0) != 0x04000200) continue;
		const unsigned tracks = word(12), q = word(16), voices = word(20);
		if (tracks < RAM || tracks > RAM + 0x7800 || (tracks & 3) ||
		    q != tracks + 14*56 || voices != q + 48 ||
		    word(-0x24) != q+1 || word(-0x20) != q+2 || word(0x1c) != q+20 ||
		    word(0x20) != voices+96 || word(0x24) != voices+112 ||
		    word(0x44) != tracks+8*56 || word(0x7c) != word(0x84)) continue;

		unsigned table = word(0x7c);
		if (!r.valid(table,4) || (table & 3)) continue;
		std::vector<bool> kinds;
		bool complete = false;
		for (unsigned i = 0; i < 4096 && r.valid(table,4); ++i, table+=4) {
			unsigned p = r.u32(table);
			if (p == 0xffffffff) { complete = true; break; }
			unsigned mask = 0;
			bool end = false;
			for (int j = 0; j < 17 && !(p & 3) && r.valid(p,4); ++j, p+=12) {
				unsigned t = r.u32(p);
				if (t == 0xff) { end = true; break; }
				if (t >= 13 || !r.valid(p,12) || !r.valid(r.u32(p+4),1) ||
				    !r.valid(r.u32(p+8),4)) break;
				mask |= 1U << t;
			}
			if (!end) break;
			// PSG 4..7 are short overlays. Multi-track PCM + PSG
			// sequences re-anchor the independent instance at song start.
			kinds.push_back((mask & 0x0f) && (mask & 0x1f00));
		}
		if (!complete || kinds.size()<16 || std::count(kinds.begin(), kinds.end(), true)<2) continue;
		music = std::move(kinds);
		queue = q-RAM;
		control = queue+20;
		fifo = voices+96;
		rom = &r;
		break;
	}
}

bool CommandAudio::valid(mCore* core) const {
	const auto& mem = static_cast<GBA*>(core->board)->memory;
	const auto* q = internal(core) + queue;
	// The PCM timer is intentionally off in PSG-only menus.
	return !(q[0] & ~14) && !(q[1] & ~14) &&
	       mem.dma[1].source == fifo && mem.dma[2].source == fifo+16 &&
	       (mem.io[REG_SOUNDCNT_HI / 2] & 0x7700) == 0x2100 &&
	       (mem.io[REG_SOUNDCNT_X / 2] & 0x80);
}

bool CommandAudio::anchor(mCore* core) {
	if (!player) {
		player = GBACoreCreate();
		if (!player || !player->init(player)) {
			free(player);
			player = nullptr;
			return false;
		}
		mCoreInitConfig(player, nullptr);
		auto* file = VFileFromConstMemory(rom->data.data(), rom->data.size());
		if (!file || !player->loadROM(player, file)) return false;
		player->reset(player);
		player->setAudioBufferSize(player, 4096);
		state.resize(player->stateSize(player));
	}
	if (state.size() != core->stateSize(core) || !core->saveState(core, state.data()) ||
	    !player->loadState(player, state.data())) return false;
	player->setKeys(player, 0);
	setRate(outputRate);
	active = true;
	return true;
}

void CommandAudio::setRate(int rate) {
	outputRate = rate;
	for (int ch=0; ch<2; ++ch) {
		auto* b = player->getAudioChannel(player,ch);
		blip_clear(b);
		blip_set_rates(b, player->frequency(player), rate);
	}
}

void CommandAudio::observe(mCore* core, double speed) {
	if (!rom || disabled) return;
	if (speed <= 1.05 || !valid(core)) {
		if (active) {
			active = false;
			count = 0;
			std::memset(previous, 0, sizeof(previous));
			splice = hasSample;
		}
		return;
	}
	const auto* mem = internal(core);
	const auto* q = mem + queue;
	bool sync = !active;
	// A full ring has coincident read/write positions. Cleared slots
	// are zero, so examine all eight in read order and ignore held data.
	for (unsigned n=0; n<8; ++n) {
		const int i = ((q[0] >> 1) + n) & 7;
		const unsigned id = q[2+i*2] | (q[3+i*2] << 8);
		if (id >= music.size()) { reset(); return; }
		if (id && previous[i] != id) {
			if (music[id]) {
				sync = true;
				// A song change takes priority over queued effects.
				if (count && !music[events[0]]) {
					events[1] = events[0];
					count = 2;
				} else {
					count = 1;
				}
				events[0] = id;
			} else if (std::find(events, events + count, id) == events + count) {
				if (count < Capacity) events[count++] = id;
				else events[count - 1] = id;
			}
		}
		previous[i] = id;
	}
	const auto* fade = mem + control;
	// Fades are timed by the picture. Do not let a shadow scene's
	// volume ramp start a different transition.
	if (active && envelope[2] && !fade[2]) {
		sync = true;
		// Expire any effects left from the previous scene.
		if (count && !music[events[0]] && q[0] == q[1]) count = 0;
	}
	std::memcpy(envelope, fade, sizeof(envelope));
	// An HLE player cannot load a snapshot taken inside a BIOS routine.
	// Fall back for this frame and retry when execution leaves the BIOS.
	if (sync && static_cast<GBA*>(core->board)->biosChecksum == GBA_BIOS_CHECKSUM) {
		const auto pc = static_cast<uint32_t>(static_cast<ARMCore*>(core->cpu)->gprs[ARM_PC]);
		if (pc >= 0x20 && pc < SIZE_BIOS) {
			reset();
			return;
		}
	}
	if (sync) splice = hasSample;
	if (sync && !anchor(core)) {
		close();
		disabled = true;
	}
	if (active) {
		static_cast<GBA*>(player->board)->audio.masterVolume =
		    static_cast<GBA*>(core->board)->audio.masterVolume;
	}
}

bool CommandAudio::advance() {
	if (!valid(player)) return false;
	auto* mem = internal(player);
	auto* q = mem + queue;
	// One dispatch per VBlank. Do not play any speculative commands
	// from the independent CPU. Discard excess retriggers, not music.
	std::memset(q, 0, 18);
	if (count) {
		const uint16_t pending = events[0];
		q[1] = 2;
		q[2] = pending & 255;
		q[3] = pending >> 8;
		for (unsigned i = 1; i < count; ++i) events[i-1] = events[i];
		--count;
	}
	std::memcpy(mem + control, envelope, sizeof(envelope));
	player->runFrame(player);
	return true;
}

void CommandAudio::mix(int16_t* out, int frames, int rate) {
	if (!rom || disabled || rate < 8000 || rate > 192000 || frames <= 0) return;
	// A desktop audio callback may consume several video frames at once.
	while (frames > 1024) {
		mix(out, 1024, rate);
		out += 2048;
		frames -= 1024;
	}
	if (active) {
		if (rate != outputRate) setRate(rate);
		auto* left = player->getAudioChannel(player,0);
		auto* right = player->getAudioChannel(player,1);
		for (int n=0; n<10 && blip_samples_avail(left)<frames; ++n) {
			if (!advance()) { reset(); return; }
		}
		if (blip_samples_avail(left)<frames || blip_samples_avail(right)<frames) {
			reset();
			return;
		}
		blip_read_samples(left,out,frames,true);
		blip_read_samples(right,out+1,frames,true);
	}
	// A snapshot cannot carry over the previous blip filter phase.
	// Smooth just the discontinuity for 2 ms, with no look-ahead
	// or queued frames. Steady 1x never enters this branch.
	if (splice) {
		const int len = std::min(frames, rate / 500);
		for (int channel = 0; channel < 2; ++channel) {
			const int delta = last[channel] - out[channel];
			for (int i = 0; i < len; ++i) {
				const int at = 2*i + channel;
				const int value = out[at] + delta * (len-i) / len;
				out[at] = std::min(32767, std::max(-32768, value));
			}
		}
		splice = false;
	}
	last[0] = out[2*frames-2];
	last[1] = out[2*frames-1];
	hasSample = true;
}

}
#endif
