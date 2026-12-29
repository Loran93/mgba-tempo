/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#pragma once

#include <cstdint>
#include <vector>

struct Rom;
struct mCore;

namespace QGBA {

// Command-driven driver with an eight-slot IWRAM ring and stereo FIFO IRQs.
// Calls are serialized by BgmReplacer. No state is shared with the
// user's save file, peripherals, or frontend. The primary bus is read-only.
class CommandAudio {
public:
	~CommandAudio();
	void detect(const Rom&);
	bool detected() const { return rom != nullptr; }
	void reset();
	void observe(mCore*, double speed);
	void mix(int16_t* out, int frames, int rate);
private:
	bool valid(mCore*) const;
	bool anchor(mCore*);
	bool advance();
	void close();
	void setRate(int);
	int outputRate = 48000;
	const Rom* rom = nullptr;
	unsigned queue = 0;
	unsigned control = 0;
	unsigned fifo = 0;
	std::vector<bool> music;
	mCore* player = nullptr;
	std::vector<uint8_t> state;
	// Keep at most one 4x burst. Coalesce repeats before they can
	// occupy the slots needed for other voices in the same burst.
	static constexpr unsigned Capacity = 4;
	uint16_t events[Capacity] = {};
	unsigned count = 0;
	uint16_t previous[8] = {};
	uint8_t envelope[12] = {};
	int16_t last[2] = {};
	bool hasSample = false;
	bool splice = false;
	bool active = false;
	bool disabled = false;
};
}
