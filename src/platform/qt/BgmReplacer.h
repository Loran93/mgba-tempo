// GBA playback follows native audio until fast forward. Only the output is replaced.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <mgba/core/interface.h>

#include "GbDriverBgm.h"
#include "CommandAudio.h"
#include "bgm_mirror.h"
#include "mp2k_engine.h"
#include "rom.h"
#ifdef FFBGM_SOUND_LAB
#include "sound_catalog.h"
#else
#include "sound_catalog_lite.h"  // ff-audio1x: 기본 빌드에는 소리 분류가 없다
#endif

struct mCore;

namespace QGBA {

class BgmReplacer {
public:
	explicit BgmReplacer(mCore* core);
	~BgmReplacer();

	bool usable() const {
#ifdef M_CORE_GBA
		if (m_command) return true;
#endif
		return !m_cands.empty() || m_gb;
	}

	void setEnabled(bool enabled);
	void setEffectObserver(std::function<void(uint32_t)> fn) { m_liveMulti.effectObserver = std::move(fn); }
	// "연출 중에도 배속": 꺼져 있으면 연출 곡이 나오는 동안 배속을 멈춘다
	void setFastForwardCutscenes(bool on) { m_ffCutscenes = on; }
	// "효과음 1배속": GBA 게임의 효과음(반복 없는 소리)도 1배속으로 끝까지 낸다
	void setSfx1x(bool on) {
		m_sfx1x = on;
		m_liveMulti.setSfx1x(on);
	}
	// 지금 배속을 멈춰야 하는지 (에뮬레이션 스레드)
	bool speedHold() const {
		if (!m_enabled || m_ffCutscenes) return false;
		return m_gb ? m_gb->cutscene() : m_liveMulti.cutsceneActive();
	}
	// 1배속으로 내는 GBA 효과음의 볼륨 (0~0x100)
	void setSfxVolume(int volume) {
		const float gain = SoundCatalog::PerceivedGain(std::min(std::max(volume, 0), 0x100) * 100.0f / 256.0f);
		m_liveMulti.setSfxVolume(gain);
	}
	void setOutputVolume(int volume, bool mute);  // mGBA 설정의 volume(0~0x100), mute
	// "RAM 곡 읽기": 게임이 RAM 에 만든 곡(울음소리 등)을 사용자가 1배속으로 정했을 때 RAM 을 복사해 낸다 (기본 꺼짐)
	void setRamSongs(bool on) {
		m_ramSongs = on;
		m_liveMulti.setRamSongs(on);
		if (m_gb) m_gb->setRamSongs(on);
	}

	// 소리 분류 (분류 창이 쓴다)
	SoundCatalog& catalog() { return m_catalog; }
	bool isGba() const { return !m_gb && !m_rom.data.empty(); }
	GbDriverBgm* gbDriver() { return m_gb.get(); }
	const Rom& rom() const { return m_rom; }
	const BgmMultiMirror& liveMirror() const { return m_liveMulti; }

	// 에뮬레이션 스레드에서 프레임마다 호출
	void onFrame(mCore* core, double replaySpeed = 0);
	void onReset(mCore* core);  // 패치 적용 등으로 ROM 이 바뀌었으면 다시 읽는다

	// 녹화 스트림을 감싸 BGM 을 섞는다 (에뮬레이션 시간 기준)
	mAVStream* wrapStream(mAVStream* target, mCore* core);
	void unwrapStream();

	// 실시간 오디오 출력 스레드에서 호출
	static void mixActive(int16_t* stereo, int frames, int sampleRate);

private:
	struct Proxy {
		mAVStream base;
		mAVStream* target;
		BgmReplacer* self;
	};

	void mixRealtime(int16_t* stereo, int frames, int sampleRate);
	void updateFrame(mCore* core);
	void loadRom(mCore* core);

	static void _proxyDimensions(mAVStream*, unsigned width, unsigned height);
	static void _proxyRate(mAVStream*, unsigned rate);
	static void _proxyVideo(mAVStream*, const color_t* buffer, size_t stride);
	static void _proxyAudioFrame(mAVStream*, int16_t left, int16_t right);
	static void _proxyAudioBuffer(mAVStream*, struct blip_t* left, struct blip_t* right);

	Rom m_rom;
#ifdef M_CORE_GBA
	// Destroy the player before the ROM buffer it maps.
	std::unique_ptr<CommandAudio> m_command;
#endif
	std::vector<MPlayTableCandidate> m_cands;
	SoundCatalog m_catalog;
	std::unordered_map<uint32_t, int> m_songNumbers;  // 곡 머리 -> 곡 번호 (분류 창이 처음 쓸 때 찾는다)
	bool m_songNumbersDone = false;
	bool m_ramSongs = false;
	std::unique_ptr<GbDriverBgm> m_gb;  // GB/GBC 게임일 때

	BgmMultiMirror m_liveMulti;  // 실시간 출력용
	int m_liveRate = 0;
	std::vector<float> m_liveBuf;

	Proxy m_proxy;

	std::atomic<bool> m_enabled{true};
	std::atomic<bool> m_resetPending{false};
	std::atomic<bool> m_ffCutscenes{true};
	std::atomic<bool> m_sfx1x{true};
	std::atomic<int> m_volume{0x100};
	std::atomic<bool> m_mute{false};
	uint64_t m_frame = 0;
	bool m_groupMono = false;
};

}
