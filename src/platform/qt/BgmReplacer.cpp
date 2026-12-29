/* ff-bgm1x: 배속과 관계없이 BGM 을 1배속으로 재생한다. */
#include "BgmReplacer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <mgba/core/core.h>
#include <mgba/core/sync.h>
#ifdef M_CORE_GBA
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#endif
#ifdef M_CORE_GB
#include <mgba/internal/gb/gb.h>
#endif
#ifdef BUILD_SDL
#include "sdl-audio.h"
#endif

using namespace QGBA;

namespace {

std::mutex s_activeMutex;
BgmReplacer* s_active = nullptr;

// 재생기 출력 1.0 = GBA 믹서 512 단위. mGBA 는 (단위 * volume * 3) >> 4 로 int16 을 만든다.
float engineToInt16(int volume) {
	return 512.0f * volume * 3.0f / 16.0f;
}

// Keep normal samples bit-exact. When MP2K voices overlap, bend only
// the top 4% of the mixed range towards full scale. A shared stereo gain
// preserves the pan and needs neither lookahead nor callback history.
void mixMp2kPair(int16_t& left, int16_t& right, const float* bus, float scale, double headroom = 1.0) {
	if ((!bus[0] && !bus[1]) || !scale) return;
	const float l = left + bus[0] * scale;
	const float r = right + bus[1] * scale;
	const float peak = std::max(std::abs(l), std::abs(r));
	const double ceiling = 32767.0 * headroom;
	const double knee = 0.96 * ceiling;
	const double room = ceiling - knee;
	double gain = 1.0;
	if (peak > knee) {
		const double excess = peak - knee;
		// Unit slope at the knee, monotonically approaching the ceiling.
		const double limited = knee + room * (excess / (room + excess));
		gain = limited / peak;
	}
	left = static_cast<int16_t>(l * gain);
	right = static_cast<int16_t>(r * gain);
}

struct CoreBus : GbaBus {
	explicit CoreBus(mCore* c) : core(c) {}
	mCore* core;
	uint8_t r8(uint32_t a) override { return core->busRead8(core, a); }
	uint16_t r16(uint32_t a) override { return core->busRead16(core, a); }
	uint32_t r32(uint32_t a) override { return core->busRead32(core, a); }
};

}

BgmReplacer::BgmReplacer(mCore* core)
	: m_liveMulti(&m_rom)
{
	std::memset(&m_proxy, 0, sizeof(m_proxy));
	// 소리 분류: 실행 파일 옆 ff-bgm1x-sounds 폴더에 게임별 파일. 녹화용 재생기는 지정만 읽는다
	m_catalog.SetStorageDir(SoundCatalog::DefaultStorageDir());
	m_liveMulti.setCatalog(&m_catalog, true);
	m_liveMulti.setSongNumbers(&m_songNumbers);
	loadRom(core);
	std::lock_guard<std::mutex> lock(s_activeMutex);
	s_active = this;
#ifdef BUILD_SDL
	mSDLAudioPostMix = &BgmReplacer::mixActive;
#endif
}

BgmReplacer::~BgmReplacer() {
	std::lock_guard<std::mutex> lock(s_activeMutex);
	if (s_active == this) {
		s_active = nullptr;
	}
}

void BgmReplacer::setEnabled(bool enabled) {
	if (!enabled) m_resetPending = true;
	m_enabled = enabled;
}

void BgmReplacer::setOutputVolume(int volume, bool mute) {
	m_volume = volume;
	m_mute = mute;
}

void BgmReplacer::loadRom(mCore* core) {
#ifdef M_CORE_GB
	if (core->platform(core) == mPLATFORM_GB) {
		struct GB* gb = static_cast<struct GB*>(core->board);
		if (!gb->memory.rom || !gb->memory.romSize) {
			return;
		}
		const uint8_t* data = gb->memory.rom;
		if (m_rom.data.size() == gb->memory.romSize && std::memcmp(m_rom.data.data(), data, gb->memory.romSize) == 0) {
			return;
		}
		m_rom.loadFromMemory(data, gb->memory.romSize);
		m_cands.clear();
		m_gb.reset();
		GbDriverProfile profile;
		if (detectGbDriver(m_rom.data, profile)) {
			m_gb.reset(new GbDriverBgm(m_rom.data, profile));
			m_gb->setCatalog(&m_catalog);
			m_gb->setRamSongs(m_ramSongs);
			// 게임 코드: 롬 머리의 제목(0x134~0x143)과 전체 체크섬(0x14E). 빈칸 등은 _ 로
			std::string title;
			for (size_t i = 0x134; i < 0x144 && i < m_rom.data.size(); ++i) {
				const uint8_t c = m_rom.data[i];
				if (c == 0) break;
				title.push_back(c >= 0x21 && c < 0x7F ? (char) c : '_');
			}
			char sum[8] = {};
			if (m_rom.data.size() > 0x14F) {
				::snprintf(sum, sizeof(sum), "%02X%02X", m_rom.data[0x14E], m_rom.data[0x14F]);
			}
			m_catalog.SetGame("GB-" + title + "-" + sum, title);
		}
		return;
	}
#endif
#ifdef M_CORE_GBA
	if (core->platform(core) != mPLATFORM_GBA) {
		return;
	}
	GBA* gba = static_cast<GBA*>(core->board);
	if (!gba->memory.rom || !gba->memory.romSize) {
		return;
	}
	const uint8_t* data = reinterpret_cast<const uint8_t*>(gba->memory.rom);
	if (m_rom.data.size() == gba->memory.romSize && std::memcmp(m_rom.data.data(), data, gba->memory.romSize) == 0) {
		return;
	}
	m_command.reset();
	m_rom.loadFromMemory(data, gba->memory.romSize);
	m_cands = findMPlayTables(m_rom);
	if (m_cands.empty()) {
		auto command = std::make_unique<CommandAudio>();
		command->detect(m_rom);
		if (command->detected()) m_command = std::move(command);
	}
	m_songNumbers.clear();
	m_songNumbersDone = false;
	m_catalog.SetGame(m_rom.gameCode(), m_rom.gameTitle());
#else
	(void) core;
#endif
}

void BgmReplacer::onReset(mCore* core) {
	// 실시간 출력 스레드가 ROM 을 읽는 중일 수 있으므로 같은 잠금 안에서 처리한다
	std::lock_guard<std::mutex> lock(s_activeMutex);
	m_frame = 0;
#ifdef M_CORE_GBA
	if (m_command) m_command->reset();
#endif
	m_liveMulti.reset();
	loadRom(core);
	if (m_gb) {
		m_gb->onReset();
	}
}

void BgmReplacer::onFrame(mCore* core, double replaySpeed) {
	double speed = replaySpeed;
#ifdef M_CORE_GBA
	if (speed == 0 && core->platform(core) == mPLATFORM_GBA) {
		const auto* gba = static_cast<GBA*>(core->board);
		if (gba->sync) {
			speed = gba->sync->fpsTarget * double(core->frameCycles(core)) / core->frequency(core);
		}
	}
#endif
	{
		std::lock_guard<std::mutex> lock(s_activeMutex);
#ifdef M_CORE_GBA
		if (m_command) {
			if (m_resetPending.exchange(false)) m_command->reset();
			// This driver mixes music and effects on the same hardware.
			if (m_enabled && m_sfx1x) m_command->observe(core, speed);
			else m_command->reset();
			return;
		}
#endif
		m_liveMulti.setPlaybackSpeed(speed);
		updateFrame(core);
	}
}

// Drivers without SoundInfo still clock the PCM FIFO from a hardware
// timer. Fixed-rate samples must use that cadence to preserve pitch.
static int groupSamplesPerFrame(mCore* core) {
#ifdef M_CORE_GBA
	static const bool enabled = [] {
		const char* value = std::getenv("FF_AUDIO_TRACK_GROUPS");
#ifdef _WIN32
		// Match the Windows test profile when opening the executable directly.
		if (!value) return true;
#endif
		return value && std::strcmp(value, "1") == 0;
	}();
	if (!enabled || core->platform(core) != mPLATFORM_GBA) return 0;
	const auto* gba = static_cast<GBA*>(core->board);
	const unsigned sound = gba->memory.io[REG_SOUNDCNT_HI / 2];
	const int timer = (sound >> 10) & 1;
	if (!(sound & 0x300) || ((sound & 0x3000) && int((sound >> 14) & 1) != timer)) return 0;
	const unsigned control = gba->memory.io[REG_TM0CNT_HI / 2 + timer * 2];
	if (!(control & 0x80) || (control & 4)) return 0;
	constexpr unsigned divisors[] = {1, 64, 256, 1024};
	const unsigned cycles = (65536u - gba->timers[timer].reload) * divisors[control & 3];
	return int(std::lround(double(core->frameCycles(core)) / cycles));
#else
	return 0;
#endif
}

void BgmReplacer::updateFrame(mCore* core) {
	if (m_gb) {
		m_gb->onFrame(core, m_enabled, m_sfx1x);
		return;
	}
	if (m_resetPending.exchange(false)) m_liveMulti.reset();
	if (m_catalog.Active() && !m_songNumbersDone) {
		// 분류 창의 곡 번호 (롬 전체를 한 번 훑는다)
		m_songNumbersDone = true;
		m_songNumbers = findSongNumbers(m_rom);
	}
	if (!m_enabled || m_cands.empty()) {
		// 기능이 꺼져 있어도 분류 창이 열려 있으면 나온 소리를 목록에 넣는다
		if (!m_cands.empty() && m_catalog.Collecting()) {
			CoreBus bus(core);
			++m_frame;
			if (!m_liveMulti.located() || !m_liveMulti.stillValid(bus)) {
				if (m_frame % 30 != 0 || !m_liveMulti.locate(bus, m_cands)) {
					return;
				}
			}
			m_liveMulti.noteOnly(bus);
		}
		return;
	}
	CoreBus bus(core);
	++m_frame;
	if (!m_liveMulti.located() || !m_liveMulti.stillValid(bus)) {
		if (m_liveMulti.located()) {
			// 게임이 MP2K 를 내려놓음 (모드 전환 등): 대체 재생도 멈춘다
			m_liveMulti.reset();
		}
		const int samples = groupSamplesPerFrame(core);
		if (m_frame != 1 && m_frame % 30 != 0) {
			// A grouped driver needs a live sequence for validation. A
			// short first sound can start and end between periodic scans.
			if (!samples || std::none_of(m_cands.begin(), m_cands.end(), [&](const MPlayTableCandidate& table) {
				if (table.entries.size() < 2) return false;
				const auto& first = table.entries.front();
				return bus.r8(first.info + 5) == first.numTracks && bus.r32(first.info + 0x18) == first.tracks;
			})) return;
		}
		if (!m_liveMulti.locate(bus, m_cands, samples)) {
			return;
		}
	}
	if (!m_liveMulti.grouped() && m_frame % 60 == 1) {
		SoundInfoSnapshot si = readSoundInfo(bus);
		if (si.valid) {
			m_liveMulti.setRuntimeParams(si);
		}
	}
#ifdef M_CORE_GBA
	if (m_liveMulti.grouped()) {
		const auto* gba = static_cast<GBA*>(core->board);
		const unsigned pcm = gba->memory.io[REG_SOUNDCNT_HI / 2];
		const unsigned psg = gba->memory.io[REG_SOUNDCNT_LO / 2];
		// Respect games routing both FIFOs and identical PSG channels
		// to both speakers, regardless of pan commands in the sequences.
		m_groupMono = (pcm & 0x3300) == 0x3300 && ((psg ^ (psg >> 4)) & 0xF00) == 0
		              && ((psg ^ (psg >> 4)) & 7) == 0;
	}
#endif
	m_liveMulti.onFrame(bus);
}

void BgmReplacer::mixActive(int16_t* stereo, int frames, int sampleRate) {
	std::lock_guard<std::mutex> lock(s_activeMutex);
	if (s_active) {
		s_active->mixRealtime(stereo, frames, sampleRate);
	}
}

void BgmReplacer::mixRealtime(int16_t* stereo, int frames, int sampleRate) {
	if (!m_enabled || frames <= 0 || sampleRate <= 0) {
		return;
	}
	if (m_gb) {
		if (!m_mute) {
			m_gb->mixRealtime(stereo, frames, sampleRate, m_volume);
		}
		return;
	}
#ifdef M_CORE_GBA
	if (m_command) {
		if (!m_mute && m_sfx1x) m_command->mix(stereo, frames, sampleRate);
		return;
	}
#endif
	if (sampleRate != m_liveRate) {
		EngineConfig cfg;
		cfg.outRate = sampleRate;
		m_liveMulti.configure(cfg);
		m_liveRate = sampleRate;
	}
	if (m_liveBuf.size() < static_cast<size_t>(frames) * 2) {
		m_liveBuf.resize(static_cast<size_t>(frames) * 2);
	}
	// 재생기는 실제 출력된 분량만큼만 진행한다 (일시정지 중에는 frames 가 0)
	m_liveMulti.render(m_liveBuf.data(), frames);
	// The native stereo buffer is authoritative at 1x. During fast forward
	// replace it once at the output, without writing to emulated memory.
	if (m_mute || !m_liveMulti.useReconstruction()) return;
	if (m_liveMulti.grouped() && m_groupMono) {
		for (int i = 0; i < frames * 2; i += 2) {
			const float mono = (m_liveBuf[i] + m_liveBuf[i + 1]) * 0.5f;
			m_liveBuf[i] = m_liveBuf[i + 1] = mono;
		}
	}
	std::fill_n(stereo, frames * 2, 0);
	// Grouped PCM measured about 12 dB below native at unity gain.
	const float scale = engineToInt16(m_volume) * (m_liveMulti.grouped() ? BgmMultiMirror::GroupPcmGain : 1.0f);
	// Leave 1.9 dB of reconstruction headroom in the experimental
	// mixer. Keep the gain below the knee, including quiet music.
	const double headroom = m_liveMulti.grouped() ? 0.80 : 1.0;
	for (int i = 0; i < frames * 2; i += 2) {
		mixMp2kPair(stereo[i], stereo[i + 1], &m_liveBuf[i], scale, headroom);
	}
}

// ---------------------------------------------------------------- 녹화 스트림

mAVStream* BgmReplacer::wrapStream(mAVStream* target, mCore*) {
	if (!target || !usable() || !m_gb) {
		return target;
	}
	m_proxy.target = target;
	m_proxy.self = this;
	m_proxy.base.videoDimensionsChanged = target->videoDimensionsChanged ? &BgmReplacer::_proxyDimensions : nullptr;
	m_proxy.base.audioRateChanged = &BgmReplacer::_proxyRate;
	m_proxy.base.postVideoFrame = target->postVideoFrame ? &BgmReplacer::_proxyVideo : nullptr;
	m_proxy.base.postAudioFrame = target->postAudioFrame ? &BgmReplacer::_proxyAudioFrame : nullptr;
	m_proxy.base.postAudioBuffer = target->postAudioBuffer ? &BgmReplacer::_proxyAudioBuffer : nullptr;

	m_gb->startRecording();
	return &m_proxy.base;
}

void BgmReplacer::unwrapStream() {
	if (m_gb) m_gb->stopRecording();
	m_proxy.target = nullptr;
}

void BgmReplacer::_proxyDimensions(mAVStream* s, unsigned width, unsigned height) {
	Proxy* p = reinterpret_cast<Proxy*>(s);
	p->target->videoDimensionsChanged(p->target, width, height);
}

void BgmReplacer::_proxyRate(mAVStream* s, unsigned rate) {
	Proxy* p = reinterpret_cast<Proxy*>(s);
	if (p->target->audioRateChanged) {
		p->target->audioRateChanged(p->target, rate);
	}
}

void BgmReplacer::_proxyVideo(mAVStream* s, const color_t* buffer, size_t stride) {
	Proxy* p = reinterpret_cast<Proxy*>(s);
	p->target->postVideoFrame(p->target, buffer, stride);
}

void BgmReplacer::_proxyAudioFrame(mAVStream* s, int16_t left, int16_t right) {
	Proxy* p = reinterpret_cast<Proxy*>(s);
	BgmReplacer* self = p->self;
	if (self->m_gb && self->m_enabled) self->m_gb->recSample(left, right);
	p->target->postAudioFrame(p->target, left, right);
}

void BgmReplacer::_proxyAudioBuffer(mAVStream* s, struct blip_t* left, struct blip_t* right) {
	Proxy* p = reinterpret_cast<Proxy*>(s);
	p->target->postAudioBuffer(p->target, left, right);
}
