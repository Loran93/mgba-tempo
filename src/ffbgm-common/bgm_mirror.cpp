#include "bgm_mirror.h"

#include <memory>

#include <set>

#include <algorithm>
#include <iterator>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {
constexpr uint32_t STATUS_PAUSE = 0x80000000u;
constexpr uint32_t STATUS_TRACK = 0x0000FFFFu;
constexpr uint32_t TRACK_SIZE = 0x50;
constexpr double kGbaFps = 59.7275;
// Preserve rapid text/footstep rhythms, but do not stretch the silence
// between independent one-shots to the duration of a whole game turn.
constexpr double kSeparateEventSeconds = 0.20;
constexpr double kAttackGuardSeconds = 0.05;
constexpr double kRepeatWindow = 3.0;  // 이보다 긴 간격(게임 시간, 초)은 되풀이로 보지 않는다
constexpr double kShortLoopSeconds = 3.0;
}  // namespace

bool isPlayerInfoValid(GbaBus& bus, uint32_t info) {
    uint32_t ident = bus.r32(info + 0x34);
    // MPlayMain 실행 중에는 ident 가 1 증가해 있다
    return ident == kMp2kIdent || ident == kMp2kIdent + 1;
}

uint32_t findBgmPlayerInfo(GbaBus& bus, const std::vector<MPlayTableCandidate>& cands) {
    for (const auto& c : cands) {
        const MPlayEntry& e = c.entries[0];
        if (!isPlayerInfoValid(bus, e.info)) continue;
        if (bus.r8(e.info + 8) != e.numTracks) continue;
        if (bus.r32(e.info + 0x2C) != e.tracks) continue;
        return e.info;
    }
    return 0;
}

BgmSnapshot readBgm(GbaBus& bus, uint32_t info) {
    BgmSnapshot s;
    s.header = bus.r32(info);
    s.status = bus.r32(info + 4);
    s.clock = bus.r32(info + 0x0C);
    s.fadeOI = bus.r16(info + 0x24);
    s.fadeOC = bus.r16(info + 0x26);
    s.fadeOV = bus.r16(info + 0x28);
    return s;
}

SoundInfoSnapshot readSoundInfo(GbaBus& bus) {
    SoundInfoSnapshot s;
    uint32_t p = bus.r32(kSoundInfoPtr);
    if (p < 0x02000000u || p >= 0x03008000u) return s;
    uint32_t ident = bus.r32(p);
    if (ident != kMp2kIdent && ident != kMp2kIdent + 1) return s;
    s.valid = true;
    s.reverb = bus.r8(p + 5);
    s.maxChans = bus.r8(p + 6);
    s.masterVolume = bus.r8(p + 7);
    s.dmaPeriod = bus.r8(p + 0x0B);
    s.samplesPerVBlank = (int) bus.r32(p + 0x10);
    return s;
}

bool isLoopingSong(const Rom& rom, uint32_t header) {
    const uint8_t n = rom.u8(header);
    if (n == 0 || n > 16 || !rom.valid(header, 8 + 4u * n)) return false;
    for (uint8_t t = 0; t < n; ++t) {
        uint32_t p = rom.u32(header + 8 + 4u * t);
        uint8_t running = 0;
        for (int steps = 0; steps < 20000 && rom.valid(p); ++steps) {
            const uint32_t at = p;
            uint8_t cmd = rom.u8(p);
            if (cmd < 0x80) {
                cmd = running;  // 러닝 스테이터스: 이 바이트는 인자
            } else {
                ++p;
                if (cmd >= 0xBD) running = cmd;
            }
            if (cmd >= 0xCF || cmd == 0xCE) {  // 음표 / EOT: 0x80 미만 인자 최대 3개
                for (int i = 0; i < 3 && rom.u8(p) < 0x80; ++i) ++p;
            } else if (cmd >= 0x80 && cmd <= 0xB0) {  // 대기
            } else if (cmd == 0xB1) {  // FINE
                break;
            } else if (cmd == 0xB2) {  // GOTO
                uint32_t target = rom.u32(p);
                if (target <= at) return true;
                break;
            } else if (cmd == 0xB3) {  // PATT
                p += 4;
            } else if (cmd == 0xB4) {  // PEND
            } else if (cmd == 0xB5) {  // REPT
                p += 5;
            } else if (cmd == 0xB9) {  // MEMACC
                uint8_t op = rom.u8(p);
                p += 3;
                if (op >= 6 && op <= 17) p += 4;
            } else if (cmd == 0xCC) {  // PORT
                p += 2;
            } else if (cmd == 0xCD) {  // XCMD
                uint8_t x = rom.u8(p++);
                if (x == 1 || x == 13) p += 4;
                else if (x == 12) p += 2;
                else if (x >= 2 && x <= 11) p += 1;
                else break;
            } else if (cmd >= 0xBA && cmd <= 0xC8) {  // 인자 1개
                p += 1;
            } else {
                break;  // 알 수 없는 명령 (원본도 FINE 처리)
            }
        }
    }
    return false;
}

bool BgmPlayerSelector::locate(GbaBus& bus, const std::vector<MPlayTableCandidate>& cands) {
    reset();
    for (const auto& c : cands) {
        const MPlayEntry& e0 = c.entries[0];
        if (!isPlayerInfoValid(bus, e0.info)) continue;
        if (bus.r8(e0.info + 8) != e0.numTracks) continue;
        if (bus.r32(e0.info + 0x2C) != e0.tracks) continue;
        int maxTracks = 0;
        for (const auto& e : c.entries) maxTracks = std::max<int>(maxTracks, e.numTracks);
        const int threshold = std::max(4, (maxTracks + 1) / 2);
        for (const auto& e : c.entries) {
            if (e.numTracks >= threshold && isPlayerInfoValid(bus, e.info)) m_players.push_back(e.info);
        }
        m_state.assign(m_players.size(), State());
        return !m_players.empty();
    }
    return false;
}

bool BgmPlayerSelector::stillValid(GbaBus& bus) const {
    for (uint32_t p : m_players) {
        if (!isPlayerInfoValid(bus, p)) return false;
    }
    return !m_players.empty();
}

void BgmPlayerSelector::reset() {
    m_players.clear();
    m_state.clear();
    m_active = 0;
    m_frame = 0;
    m_loopCache.clear();
}

uint32_t BgmPlayerSelector::update(GbaBus& bus, const Rom& rom, BgmSnapshot& snap, bool& changed) {
    ++m_frame;
    changed = false;
    uint32_t best = 0;
    uint64_t bestStart = 0;
    bool activePlaying = false;
    BgmSnapshot activeSnap, bestSnap;
    for (size_t i = 0; i < m_players.size(); ++i) {
        BgmSnapshot s = readBgm(bus, m_players[i]);
        State& st = m_state[i];
        if (s.header != st.header || s.clock < st.clock) st.startedAt = m_frame;  // 곡 시작/재시작
        st.header = s.header;
        st.clock = s.clock;
        const bool playing = s.header && !(s.status & 0x80000000u) && (s.status & 0xFFFFu);
        if (m_players[i] == m_active) {
            activePlaying = playing;
            activeSnap = s;
        }
        bool looping = false;
        if (playing) {
            auto it = m_loopCache.find(s.header);
            if (it == m_loopCache.end()) it = m_loopCache.emplace(s.header, isLoopingSong(rom, s.header)).first;
            looping = it->second;
        }
        if (playing && looping && st.startedAt >= bestStart) {
            best = m_players[i];
            bestStart = st.startedAt;
            bestSnap = s;
        }
    }
    // 재생 중인 플레이어 중 가장 최근에 시작한 쪽을 따른다. 아무것도 재생 중이 아니면 현재 플레이어 유지
    if (best && best != m_active) {
        uint64_t activeStart = 0;
        for (size_t i = 0; i < m_players.size(); ++i) {
            if (m_players[i] == m_active) activeStart = m_state[i].startedAt;
        }
        if (!activePlaying || bestStart > activeStart) {
            m_active = best;
            changed = true;
            snap = bestSnap;
            return m_active;
        }
    }
    if (!m_active && !m_players.empty()) {
        m_active = m_players[0];
        changed = true;
        activeSnap = readBgm(bus, m_active);
    }
    snap = activeSnap;
    return m_active;
}

void BgmMirror::reset() {
    have_ = false;
    last_ = BgmSnapshot();
}

void BgmMirror::update(const BgmSnapshot& s) {
    const bool paused = (s.status & STATUS_PAUSE) != 0;

    if (s.header == 0) {
        if (eng_.currentSong()) eng_.stop();
        last_ = s;
        have_ = true;
        return;
    }

    // 곡 변경 또는 같은 곡 재시작(MPlayStart 가 clock 을 0 으로 되돌림)
    bool restart = !have_ || s.header != last_.header || s.clock < last_.clock;
    if (restart) {
        if (!have_ && paused) {
            // 연결 시점에 이미 멈춰 있던 곡은 시작하지 않는다
        } else {
            eng_.start(s.header);
        }
    }

    // 페이드 시작 (m4aMPlayFadeOut / FadeOutTemporarily / FadeIn): 1배속 재생기가 같은 규칙으로 실제 시간 기준으로 진행한다.
    // 게임 함수는 fadeOI = fadeOC = 속도, fadeOV = 시작 값(나가기 256, 임시 257, 들어오기 2)을 넣고,
    // 프레임마다 fadeOV 를 16 씩 바꾼다. 우리가 읽기 전에 한 단계 진행되었을 수 있으므로 시작 값은 종류로 정한다
    if (s.fadeOI) {
        const uint16_t type = s.fadeOV & 3;
        bool started = !have_ || last_.fadeOI == 0 || (last_.fadeOV & 3) != type || last_.fadeOI != s.fadeOI;
        if (!started && have_) {
            // 같은 종류의 페이드를 처음부터 다시 걸었다
            started = (type & 2) ? s.fadeOV < last_.fadeOV : s.fadeOV > last_.fadeOV;
        }
        if (started) {
            const uint16_t startOV = (type & 2) ? (uint16_t) 2 : (uint16_t) ((64 << 2) | (type & 1));
            eng_.startFade(s.fadeOI, startOV);
        }
    }

    if (paused) {
        bool explicitStop = (s.status & STATUS_TRACK) != 0;  // m4aMPlayStop / 임시 페이드아웃
        bool fadeEnded = have_ && last_.fadeOI != 0;          // 게임에서 페이드아웃 완료
        // 페이드로 멈춘 것은 1배속 재생기가 자기 페이드를 끝까지 진행한 뒤 스스로 멈춘다.
        // 트랙이 모두 끝난 자연 종료는 외부 재생기가 스스로 끝날 때까지 둔다
        if (fadeEnded || eng_.fading()) {
        } else if (explicitStop) {
            eng_.setPaused(true);
        }
    } else if (eng_.paused()) {
        eng_.setPaused(false);  // MPlayContinue
    }

    last_ = s;
    have_ = true;
}

double songSeconds(const Rom& rom, uint32_t header) {
    // MP2K 대기 명령(0x80~0xB0)의 틱 수
    static const uint8_t kWait[] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16,
                                    17, 18, 19, 20, 21, 22, 23, 24, 28, 30, 32, 36, 40, 42, 44, 48, 52,
                                    54, 56, 60, 64, 66, 68, 72, 76, 78, 80, 84, 88, 90, 92, 96};
    const uint8_t n = rom.u8(header);
    if (n == 0 || n > 16 || !rom.valid(header, 8 + 4u * n)) return 0;
    uint32_t longest = 0;
    int tempo = 0;
    for (uint8_t t = 0; t < n; ++t) {
        uint32_t p = rom.u32(header + 8 + 4u * t);
        uint8_t running = 0;
        uint32_t ticks = 0;
        for (int steps = 0; steps < 20000 && rom.valid(p); ++steps) {
            const uint32_t at = p;
            uint8_t cmd = rom.u8(p);
            if (cmd < 0x80) {
                cmd = running;
            } else {
                ++p;
                if (cmd >= 0xBD) running = cmd;
            }
            if (cmd >= 0xCF || cmd == 0xCE) {
                for (int i = 0; i < 3 && rom.u8(p) < 0x80; ++i) ++p;
            } else if (cmd >= 0x80 && cmd <= 0xB0) {
                ticks += kWait[cmd - 0x80];
            } else if (cmd == 0xB1) {
                break;
            } else if (cmd == 0xB2) {
                (void) at;
                break;  // GOTO: 반복 곡은 첫 반복 지점까지, 앞으로 건너뛰는 곡은 거기서 끝으로 본다
            } else if (cmd == 0xB3) {
                p += 4;
            } else if (cmd == 0xB4) {
            } else if (cmd == 0xB5) {
                p += 5;
            } else if (cmd == 0xB9) {
                uint8_t op = rom.u8(p);
                p += 3;
                if (op >= 6 && op <= 17) p += 4;
            } else if (cmd == 0xBB) {
                if (!tempo) tempo = rom.u8(p) * 2;  // 템포 = 인자 x 2 (분당 4분음표)
                p += 1;
            } else if (cmd == 0xCC) {
                p += 2;
            } else if (cmd == 0xCD) {
                uint8_t x = rom.u8(p++);
                if (x == 1 || x == 13) p += 4;
                else if (x == 12) p += 2;
                else if (x >= 2 && x <= 11) p += 1;
                else break;
            } else if (cmd >= 0xBA && cmd <= 0xC8) {
                p += 1;
            } else {
                break;
            }
        }
        longest = std::max(longest, ticks);
    }
    // 4분음표 = 24틱
    return longest * 60.0 / (24.0 * (tempo > 0 ? tempo : 150));
}

bool isMusicSong(const Rom& rom, uint32_t header) {
    const uint8_t n = rom.u8(header);
    if (n == 0 || n > 16) return false;
    return n >= 4 || isLoopingSong(rom, header);
}

// Some sequence drivers keep track groups instead of MusicPlayerInfo.
// Require the whole table to agree with RAM and every active ROM sequence.
// This layout must never be passed to the standard player write helpers.
static bool validGroup(const Rom& rom, GbaBus& bus, uint32_t info, uint32_t vars, unsigned capacity) {
    auto ram = [](uint32_t addr, unsigned size) {
        return !(addr & 3) && ((addr >= 0x02000000 && addr <= 0x02040000 - size) ||
                               (addr >= 0x03000000 && addr <= 0x03008000 - size));
    };
    if (!capacity || capacity > 16 || !ram(info, 64) || !ram(vars, capacity * 80)) return false;
    if (bus.r8(info + 5) != capacity || bus.r32(info + 0x18) != vars) return false;
    if (!(bus.r8(info) & 2)) return true;
    const unsigned count = bus.r8(info + 1);
    const uint32_t h = bus.r32(info + 0x10);
    if (!count || count > capacity || !rom.valid(h, 8 + count * 4) || rom.u8(h) != count) return false;
    if (!rom.valid(rom.u32(h + 4), 12) || rom.u32(h + 4) != bus.r32(info + 0x14)) return false;
    for (unsigned i = 0; i < count; ++i) {
        if (!rom.valid(rom.u32(h + 8 + i * 4), 1)) return false;
    }
    return true;
}

bool BgmMultiMirror::locate(GbaBus& bus, const std::vector<MPlayTableCandidate>& cands, int groupSamples) {
    std::lock_guard<std::mutex> lk(mtx_);
    continueMusic_ = nativeOnly_ = false;
    musicDelay_.clear();
    backingGain_ = 1.0f;
    duckHold_ = 0;
    groupSamples_ = 0;
    players_.clear();
    for (auto& tail : tails_) tail = Tail{};
    for (const auto& c : cands) {
        const MPlayEntry& e0 = c.entries[0];
        if (!isPlayerInfoValid(bus, e0.info)) continue;
        if (bus.r8(e0.info + 8) != e0.numTracks) continue;
        if (bus.r32(e0.info + 0x2C) != e0.tracks) continue;
        int maxTracks = 0;
        for (const auto& e : c.entries) maxTracks = std::max<int>(maxTracks, e.numTracks);
        const int threshold = std::max(4, (maxTracks + 1) / 2);
        for (const auto& e : c.entries) {
            if (!isPlayerInfoValid(bus, e.info)) continue;
            Player p;
            p.info = e.info;
            p.se = e.numTracks < threshold;
            p.eng.reset(new Mp2kEngine(rom_));
            p.eng->configure(cfg_);
            p.mirror.reset(new BgmMirror(*p.eng));
            players_.push_back(std::move(p));
        }
        // 곡 목록에 없는 플레이어: MPlayOpen 이 SoundInfo.musicPlayerHead(+0x24) 부터
        // MusicPlayerInfo.musicPlayerNext(+0x3C) 로 이어 둔다 (효과음 전용으로 따로 연 플레이어가 이렇게 이어진다)
        const uint32_t si = bus.r32(kSoundInfoPtr);
        if (si >= 0x02000000u && si < 0x03008000u) {
            uint32_t mp = bus.r32(si + 0x24);
            for (int guard = 0; guard < 32 && mp >= 0x02000000u && mp < 0x03008000u; ++guard) {
                bool known = false;
                for (const auto& q : players_) known |= q.info == mp;
                if (!known && isPlayerInfoValid(bus, mp)) {
                    Player p;
                    p.info = mp;
                    p.se = true;
                    p.extra = true;
                    p.eng.reset(new Mp2kEngine(rom_));
                    p.eng->configure(cfg_);
                    p.mirror.reset(new BgmMirror(*p.eng));
                    players_.push_back(std::move(p));
                }
                mp = bus.r32(mp + 0x3C);
            }
        }
        return !players_.empty();
    }
    if (groupSamples < 16 || groupSamples > 1024) return false;
    for (const auto& c : cands) {
        if (c.entries.size() < 2) continue;
        bool active = false;
        for (const auto& e : c.entries) {
            if (!validGroup(*rom_, bus, e.info, e.tracks, e.numTracks)) {
                active = false;
                break;
            }
            active |= (bus.r8(e.info) & 2) != 0;
        }
        if (!active) continue;
        groupSamples_ = groupSamples;
        for (const auto& e : c.entries) {
            Player p;
            p.info = e.info;
            p.variables = e.tracks;
            p.capacity = e.numTracks;
            p.se = e.numTracks < 4;
            p.eng.reset(new Mp2kEngine(rom_));
            p.eng->configure(playerConfig());
            p.mirror.reset(new BgmMirror(*p.eng));
            players_.push_back(std::move(p));
        }
        return true;
    }
    return false;
}

bool BgmMultiMirror::stillValid(GbaBus& bus) const {
    for (const auto& p : players_) {
        if (grouped() ? !validGroup(*rom_, bus, p.info, p.variables, p.capacity)
                     : !isPlayerInfoValid(bus, p.info)) return false;
    }
    return !players_.empty();
}

void BgmMultiMirror::reset() {
    std::lock_guard<std::mutex> lk(mtx_);
    continueMusic_ = nativeOnly_ = false;
    musicDelay_.clear();
    backingGain_ = 1.0f;
    duckHold_ = 0;
    groupSamples_ = 0;
    players_.clear();
    for (auto& tail : tails_) tail = Tail{};
    repeat_.clear();
    cutscene_ = false;
}

void BgmMultiMirror::stopAll() {
    std::lock_guard<std::mutex> lk(mtx_);
    stopAllLocked();
}

void BgmMultiMirror::stopAllLocked() {
    continueMusic_ = nativeOnly_ = false;
    musicDelay_.clear();
    backingGain_ = 1.0f;
    duckHold_ = 0;
    for (auto& tail : tails_) tail.remaining = 0;
    for (auto& p : players_) {
        p.eng->stop();
        p.mirror->reset();
        p.header = 0xFFFFFFFF;
        p.music = false;
        p.kind = p.engKind = Kind_Sound;
        p.orphan = p.gameDone = false;
        p.seOn = p.cry = false;
        p.seHeader = p.seClock = 0;
        p.carriedMusic = false;
        p.carriedSong = 0;
        p.groupPending = p.lastGroupEffect = 0;
        p.groupReleaseUntil = 0;
        p.seLive = 0;
        p.seStopping = false;
        p.musicHeader = p.musicClock = 0;
    }
    repeat_.clear();
    cutscene_ = false;
}

EngineConfig BgmMultiMirror::playerConfig() const {
    EngineConfig config = cfg_;
    if (grouped()) {
        config.samplesPerVBlank = groupSamples_;
        // The grouped output boost compensates for PCM only. PSG levels
        // already use the console scale and must retain their normal gain.
        config.psgGain = 1.0f / GroupPcmGain;
        config.trackGroups = true;
    }
    return config;
}

void BgmMultiMirror::configure(const EngineConfig& cfg) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (cfg_.outRate != cfg.outRate) {
        // Keep elapsed audio time consistent across device rate changes.
        const double ratio = double(cfg.outRate) / cfg_.outRate;
        auto rescale = [ratio](uint64_t& sample) { sample = std::llround(sample * ratio); };
        rescale(outputFrames_);
        for (auto& entry : repeat_) rescale(entry.second.lastPlaySample);
        for (auto& p : players_) {
            rescale(p.seStartSample);
            rescale(p.seStopSample);
            rescale(p.groupReleaseUntil);
        }
    }
    cfg_ = cfg;
    backingGain_ = 1.0f;
    duckHold_ = 0;
    for (auto& tail : tails_) tail = Tail{};
    for (auto& p : players_) {
        uint32_t song = p.eng->currentSong();
        p.eng->configure(playerConfig());
        if (song && (p.music || grouped())) p.eng->start(song);
    }
}

void BgmMultiMirror::setRuntimeParams(const SoundInfoSnapshot& si) {
    {
        std::lock_guard<std::mutex> lk(lastMtx_);
        lastSi_ = si;
    }
    for (auto& p : players_) {
        p.eng->setRuntimeParams(si.maxChans, si.masterVolume, si.reverb, si.samplesPerVBlank, si.dmaPeriod);
    }
}

int BgmMultiMirror::classify(uint32_t header) {
    if (!header) return Kind_Sound;
    auto it = kindCache_.find(header);
    if (it != kindCache_.end()) return it->second;
    int kind = Kind_Sound;
    if (isMusicSong(*rom_, header)) {
        if (isLoopingSong(*rom_, header)) kind = Kind_Music;
        // 반복 없는 음악: 12초 이하는 팡파레, 그보다 길면 연출 곡 (NDS·3DS 판과 같은 기준)
        else kind = songSeconds(*rom_, header) <= 12.0 ? Kind_Jingle : Kind_Cutscene;
    }
    kindCache_.emplace(header, kind);
    return kind;
}

bool BgmMultiMirror::isSfxSong(uint32_t header) {
    // 곡 머리가 롬에 있고, 음악이 아니고, 반복하지 않는 소리
    if (header < 0x08000000u || header >= 0x0A000000u || !rom_->valid(header, 8)) return false;
    const uint8_t n = rom_->u8(header);
    if (n == 0 || n > 16) return false;
    return classify(header) == Kind_Sound && !isLoopingSong(*rom_, header);
}

void BgmMultiMirror::onSeFrame(GbaBus& bus, Player& p, const BgmSnapshot& s) {
    // RAM headers are reused. An idle player can still point at an old
    // cry after a state load. MPlayStart sets status to zero before tick 1.
    const bool ram = isRamSong(s.header);
    if (p.extra && !p.music && ram && (s.status & STATUS_PAUSE)) {
        p.seHeader = p.header = 0;
        p.seOn = p.cry = false;
        return;
    }
    if (s.header != p.header || (ram && s.clock < p.seClock)) {
        const bool recheck = p.header == 0xFFFFFFFEu;  // 사용자 지정이 바뀌어 다시 보는 것 (새로 나온 소리가 아님)
        p.header = s.header;
        p.cry = p.extra && ram && isCrySequence(bus, s.header);
        lookupUser(p, s.header, classify(s.header), !recheck);
        p.seOn = wantSe(p, bus, s.header);
        // Small players can also host an ambient loop or a fanfare. The
        // number of tracks alone does not determine the sequence type.
        const bool music = !p.seOn && !ram && p.user == SoundCatalog::Kind_Auto &&
                           classify(s.header) != Kind_Sound;
        if (p.music || music) {
            p.eng->stop();
            p.mirror->reset();
            p.seLive = p.seHeader = p.carriedSong = 0;
            p.seStopping = false;
            p.engKind = music ? classify(s.header) : Kind_Sound;
            p.music = music;
        }
    }
    if (p.music) {
        p.mirror->update(s);
        return;
    }
    // 대체하지 않는 소리로 바뀌어도, 재생기에서 나오던 효과음은 끝까지 둔다
    if (!p.seOn) {
        p.seHeader = 0;
        return;
    }
    seStep(bus, p, s);
}

// 효과음 하나를 대체 중인 플레이어의 한 프레임 (효과음용·음악용 플레이어 공통)
void BgmMultiMirror::seStep(GbaBus& bus, Player& p, const BgmSnapshot& s) {
    // 게임이 소리를 새로 냈는지: 다른 소리이거나, 같은 소리를 다시 냄(MPlayStart 가 clock 을 0 으로 되돌림)
    const bool retrigger = s.header == p.seHeader && s.clock < p.seClock;
    const bool started = s.header != p.seHeader || retrigger;
    p.seHeader = s.header;
    p.seClock = s.clock;
    if (!started) return;
    // When effects follow game speed, also follow each retrigger and stop.
    if (!grouped() && !sfx1x_) {
        startSe(bus, p, s.header);
        p.seLive = s.header;
        p.seStartFrame = frame_;
        p.seStartSample = outputFrames_;
        p.seStopping = false;
        if (effectObserver) effectObserver(s.header);
        return;
    }
    const bool sounding = p.eng->currentSong() && !p.eng->finished();
    const bool overlap = sounding && p.seLive != s.header;
    // A reused slot is not a duplicate. Only overlap finite ROM effects.
    if (overlap && (!p.seLive || isRamSong(p.seLive) || isRamSong(s.header))) return;
    if (overlap && (selfLoopSeconds(p.seLive) > 0 || selfLoopSeconds(s.header) > 0)) {
        // A confirmed new sequence in a grouped player supersedes its
        // previous loop. Never wait for the repeat timeout on this path.
        if (!grouped() || !p.seStopping) return;
    }
    // 스스로 반복하는 소리(경고음 등)를 게임이 다시 틀었는데 재생기에서 아직 반복 중이면 그대로 이어 간다 (간격이 1배속)
    if (sounding && p.seLive == s.header && selfLoopSeconds(s.header) > 0) {
        p.seStopping = false;
        return;
    }
    if (!grouped() && !isRamSong(s.header) && rom_->u8(s.header) == 1) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (queuePulseNotes(p, s.header)) return;
    }
    if (retrigger && !isRamSong(s.header) && !selfLoopSeconds(s.header)) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (queuePulse(p, s.header)) return;
    }
    // Keep rapid bursts at 1x while allowing distinct actions to retrigger.
    // A cry header is a mutable slot, not a sound ID. Snapshot each restart.
    std::lock_guard<std::mutex> lk(mtx_);
    // A confirmed intervening attack on the same player separates
    // A-B-A from an uninterrupted burst of A. Ignore queued requests.
    const bool alternating = groupedFastForward() && p.lastGroupEffect && p.lastGroupEffect != s.header;
    if (!p.cry && !allowRepeat(s.header, true, alternating ? p.info : 0)) return;
    if (grouped()) {
        p.lastGroupEffect = s.header;
        repeat_[s.header].lastGroupPlayer = p.info;
    }
    // An accepted retrigger can still interrupt the previous attack at 4x.
    // The repeat filter above continues to handle rapid text bursts.
    if (overlap && grouped() && selfLoopSeconds(p.seLive) > 0) {
        // Use the existing tail fade to release the loop without a click.
        p.seStopSample = outputFrames_ + std::max(1, cfg_.outRate / 200);
    }
    if (overlap || (sounding && p.seStopping && !isRamSong(s.header))) preserveTail(p);
    startSe(bus, p, s.header);
    if (effectObserver) effectObserver(s.header);
    p.seGain = p.gain;
    p.seLive = s.header;
    p.seStartFrame = frame_;
    p.seStartSample = outputFrames_;
    p.seStopping = false;
}

// Called with the mixer locked. Leave the old effect at its current sample
// position and give the new one a free engine, without queuing any latency.
void BgmMultiMirror::preserveTail(Player& p) {
    const bool jingle = p.engKind == Kind_Jingle && p.orphan;
    if (!jingle && !p.seStopping) return;
    const uint64_t now = outputFrames_;
    if (!jingle && p.seStopSample <= now) return;
    Tail& tail = detachVoice(p);
    tail.jingle = jingle;
    tail.remaining = jingle ? 12 * cfg_.outRate :
        int(std::min<uint64_t>(p.seStopSample - now, 2 * cfg_.outRate));
}

BgmMultiMirror::Tail& BgmMultiMirror::detachVoice(Player& p) {
    // Prefer idle voices. Under sustained load replace the shortest remainder.
    Tail* slot = &tails_[0];
    for (auto& tail : tails_) {
        if (tail.remaining < slot->remaining) slot = &tail;
    }
    if (!slot->eng) {
        slot->eng.reset(new Mp2kEngine(rom_));
        slot->mirror.reset(new BgmMirror(*slot->eng));
    }
    slot->eng->stop();
    slot->eng->configure(playerConfig());
    const auto si = lastSoundInfo();
    if (si.valid) slot->eng->setRuntimeParams(si.maxChans, si.masterVolume, si.reverb,
                                              si.samplesPerVBlank, si.dmaPeriod);
    slot->mirror->reset();
    slot->eng.swap(p.eng);
    slot->mirror.swap(p.mirror);
    slot->gain = p.seGain;
    slot->jingle = false;
    slot->fadeLeft = -1;
    slot->pulses = {};
    return *slot;
}

// Recognize only simple, short PWM one-shots. Branches, patterns, chords
// and running status are left to the normal player.
static uint32_t pulseInstrument(const Rom& rom, uint32_t header) {
    if (header < 0x08000000 || !rom.valid(header, 12) || rom.u8(header) != 1) return 0;
    uint32_t p = rom.u32(header + 8), instrument = 0;
    bool note = false;
    for (int i = 0; i < 24 && rom.valid(p); ++i) {
        const uint8_t cmd = rom.u8(p++);
        if (cmd >= 0xBA && cmd <= 0xC5 && rom.valid(p)) {
            if (cmd == 0xBD) {
                if (note) return 0;
                instrument = rom.u32(header + 4) + 12u * rom.u8(p);
                if (!rom.valid(instrument, 12) || rom.u8(instrument) ||
                    !Mp2kEngine::isPulseWave(rom, rom.u32(instrument + 4))) return 0;
            }
            ++p;
        } else if (cmd >= 0xD0 && !note && instrument) {
            note = true;
            for (int j = 0; j < 3 && rom.valid(p) && rom.u8(p) < 0x80; ++j) ++p;
        } else if (cmd == 0xB1 && note) {
            const double seconds = songSeconds(rom, header);
            return seconds > 0 && seconds <= kSeparateEventSeconds ? instrument : 0;
        } else if (cmd < 0x80 || cmd > 0xB0) return 0;
    }
    return 0;
}

// Different pitches of the same instrument can have distinct headers.
// Replay those notes in order without holding up subsequent game events.
bool BgmMultiMirror::queuePulseNotes(Player& p, uint32_t header) {
    const uint32_t instrument = pulseInstrument(*rom_, header);
    if (!instrument) return false;
    Tail* voice = nullptr;
    for (auto& tail : tails_) {
        auto& q = tail.pulses;
        if (!tail.remaining || q.owner != p.info || q.instrument != instrument) continue;
        const uint32_t gap = frame_ - q.lastFrame;
        if (gap >= 3 && gap <= 6) {
            voice = &tail;
            break;
        }
    }
    if (!voice) {
        const uint32_t gap = frame_ - p.seStartFrame;
        if (gap < 3 || gap > 6 || !p.seLive || p.eng->finished() ||
            pulseInstrument(*rom_, p.seLive) != instrument) return false;
        const int period = int(std::lround(gap * cfg_.outRate / kGbaFps));
        const uint64_t played = outputFrames_ - p.seStartSample;
        if (played >= period * 0.8 || std::none_of(std::begin(tails_), std::end(tails_),
                [](const Tail& t) { return !t.remaining; })) return false;
        voice = &detachVoice(p);
        voice->pulses = {p.info, header, frame_, gap, period, period - int(played)};
        voice->pulses.instrument = instrument;
        p.seLive = 0;
        p.seStopping = false;
    }
    auto& q = voice->pulses;
    q.lastFrame = frame_;
    const int delay = q.untilNext + q.pending * q.period;
    if (q.pending < 4 && delay <= cfg_.outRate / 5) {
        q.notes[q.pending++] = header;
        voice->remaining = delay + cfg_.outRate;
    }
    return true;
}

// The game may restart a short sequence before its decay, using the
// retriggers themselves to produce a rhythm. Thinning these at fast-forward
// shortens the whole phrase. Use a separate voice with its own cadence.
bool BgmMultiMirror::queuePulse(Player& p, uint32_t header) {
    static const bool legacy = [] {
        const char* value = std::getenv("FF_AUDIO_LEGACY_BURSTS");
        return value && value[0] == '1' && !value[1];
    }();
    Tail* voice = nullptr;
    for (auto& tail : tails_) {
        auto& q = tail.pulses;
        // Animation timers can alternate adjacent frame counts. Compare
        // against the first gap so that an irregular sequence cannot drift.
        const uint32_t gap = frame_ - q.lastFrame;
        if (tail.remaining && !q.instrument && q.owner == p.info && q.header == header &&
            (gap == q.gap || (!q.click && gap >= 3 && gap + 1 >= q.gap && gap <= q.gap + 1))) {
            if (gap != q.gap) q.compact = true;
            voice = &tail;
            break;
        }
    }
    if (!voice) {
        if (p.seLive != header || p.eng->finished() || !rom_->valid(header, 8)) return false;
        const uint32_t gap = frame_ - p.seStartFrame;
        if (gap < 3 || gap / kGbaFps >= kSeparateEventSeconds) return false;
        const int period = int(std::lround(gap * cfg_.outRate / kGbaFps));
        const uint64_t played = outputFrames_ - p.seStartSample;
        if (played >= period * 0.8) return false; // normal speed
        const double duration = songSeconds(*rom_, header);
        // Preserve the established cadence for regular short sequences.
        // For longer decays, allow a nominal 60 Hz two-period boundary
        // without extending this tolerance to short UI clicks.
        const bool compact = duration > 0.5 || duration * kGbaFps < 2 * gap;
        if (compact && (duration < kSeparateEventSeconds || duration * 60 < 2 * gap || duration > 0.8)) return false;
        const bool click = duration < kSeparateEventSeconds;
        int spacing = compact ? std::min(period, int(played) + cfg_.outRate / 24) : period;
        if (!legacy && !click) {
            // Use the frontend target: audio callbacks may arrive in batches.
            // With no target, infer the ratio from rendered frames instead.
            const double speed = playbackSpeed_ > 0 ? playbackSpeed_ :
                double(period) / std::max<uint64_t>(1, played);
            if (speed <= 1.05) return false;
            // Keep a single cadence for this voice, even as the queue fills.
            // Limit the extra delay contributed by each repeat to 50 ms.
            const double cadence = 1.0 + (speed - 1.0) * 0.25;
            spacing = std::max(1, int(std::lround(std::min(period / cadence,
                period / speed + cfg_.outRate / 20.0))));
        }
        voice = &detachVoice(p);
        voice->pulses = {p.info, header, frame_, gap, spacing,
                         std::max(0, spacing - int(played)), 0, compact, click};
        p.seLive = 0;
        p.seStopping = false;
    }
    auto& q = voice->pulses;
    q.lastFrame = frame_;
    // At saturation, omit a redundant repeat instead of accelerating
    // pending attacks. Impacts and unrelated voices never wait here.
    const int queued = q.untilNext + q.pending * q.period;
    // Short clicks retain exact-gap matching and the previous 750 ms cap.
    const int budget = q.click ? cfg_.outRate * 3 / 4 :
                       !legacy ? cfg_.outRate * 9 / 20 :
                       q.compact ? cfg_.outRate / 8 : cfg_.outRate * 11 / 20;
    if (legacy && !q.click && queued > budget) {
        const int minimum = std::max(cfg_.outRate / 50, int(std::lround(q.gap * cfg_.outRate / (4 * kGbaFps))));
        const int target = q.compact ? budget : cfg_.outRate / 3;
        q.period = std::min(q.period, std::max(minimum, target / (q.pending + 1)));
        q.untilNext = std::min(q.untilNext, q.period);
    }
    const int delay = q.untilNext + q.pending * q.period;
    if (delay <= budget) {
        ++q.pending;
        voice->remaining = delay + cfg_.outRate;
    }
    return true;
}

bool BgmMultiMirror::allowRepeat(uint32_t header, bool effect, uint32_t alternatingPlayer) {
    Repeat& r = repeat_[header];
    const double gameGap = (double) (frame_ - r.lastTrigFrame) / kGbaFps;
    const bool repeat = r.played && frame_ >= r.lastTrigFrame && gameGap <= kRepeatWindow;
    r.lastTrigFrame = frame_;
    // ROM sequences are immutable. Parse each at most once in this filter.
    const auto durationSeconds = [&]() {
        if (r.duration < 0) r.duration = songSeconds(*rom_, header);
        return r.duration;
    };
    // Long one-shots may alternate between players or survive as tails.
    // Compare with the last audible start, not the last rejected trigger.
    // Never queue a late start or suppress an effect after it has ended.
    // Experimental since Beta 11. Keep an independent A/B control (TAS.md).
    static const bool filterLongEffects = [] {
        const char* off = std::getenv("FF_AUDIO_DISABLE_LONG_REPEAT");
        return !(off && off[0] == '1' && !off[1]);
    }();
    if (filterLongEffects && effect && r.played && frame_ > r.lastPlayFrame && !isRamSong(header) &&
        rom_->valid(header, 8) && !selfLoopSeconds(header)) {
        const double elapsed = double(outputFrames_ - r.lastPlaySample) / cfg_.outRate;
        const double original = (frame_ - r.lastPlayFrame) / kGbaFps;
        if (elapsed < original * 0.75 && elapsed < 2.0) {
            const double duration = durationSeconds();
            if (duration >= 2.0 && elapsed < duration * 0.5) {
                for (const auto& voice : players_) {
                    if (voice.seLive == header && voice.eng->currentSong() == header &&
                        !voice.eng->finished() && !voice.eng->paused()) return false;
                }
                for (const auto& tail : tails_) {
                    if (tail.remaining && !tail.jingle && tail.eng->currentSong() == header &&
                        !tail.eng->finished() && !tail.eng->paused()) return false;
                }
            }
        }
    }
    if (repeat) {
        double minGap = gameGap * 0.9;
        if (effect && !isRamSong(header) && selfLoopSeconds(header) == 0) {
            if (gameGap >= kSeparateEventSeconds) {
                minGap = kAttackGuardSeconds;
            } else if (gameGap >= 3 / kGbaFps && rom_->valid(header, 8)) {
                // A short hit followed by at least one silent game frame is
                // distinct. Keep its attack without delaying the next event.
                const double duration = durationSeconds();
                // Bound the exception to short, non-looping one-shots.
                // Measure in game frames because one device callback may
                // contain several attacks at high playback speeds.
                if (alternatingPlayer && alternatingPlayer == r.lastGroupPlayer && duration > 0 && duration <= 0.5 &&
                    gameGap / playbackSpeed_ >= 0.020) minGap = 0;
                else if (duration > 0 && duration <= kSeparateEventSeconds / 2 &&
                    duration + 1 / kGbaFps <= gameGap)
                    minGap = std::min(kAttackGuardSeconds / 2, duration * 0.4);
            }
        }
        if (outputFrames_ - r.lastPlaySample < minGap * cfg_.outRate) return false;
    }
    r.played = true;
    r.lastPlayFrame = frame_;
    r.lastPlaySample = outputFrames_;
    return true;
}

// 효과음 방식으로 내는 소리를 게임이 멈췄으면(다른 소리로 바뀜, 멈춤, 트랙이 모두 끝남), 시작한 뒤 게임 안에서 흐른
// 시간만큼 1배속으로 낸 뒤 멈춘다 (배속 중에 바로 끊으면 막 시작한 소리가 아주 짧게 잘린다).
// 스스로 반복하는 소리(경고음 등)는 게임이 멈추는 순간 바로 멈춘다: 게임 시간만큼 기다리면 배속 중에 오래 울린 만큼
// 게임에서 끝난 뒤에도 한참 남는다
void BgmMultiMirror::seStopCheck(Player& p, const BgmSnapshot& s) {
    if (!p.seLive) return;
    if (!p.eng->currentSong() || p.eng->finished()) {
        p.seLive = 0;
        p.seStopping = false;
        return;
    }
    const bool gamePlaying = s.header == p.seLive && !(s.status & STATUS_PAUSE) && (s.status & STATUS_TRACK);
    if (gamePlaying) {
        p.seStopping = false;
        return;
    }
    if (!grouped() && !sfx1x_) {
        p.eng->stop();
        p.seLive = 0;
        p.seStopping = false;
        return;
    }
    const double loopSec = selfLoopSeconds(p.seLive);
    if (loopSec > 0) {
        // 게임이 멈춘 뒤 반복 한 바퀴의 1.5배(게임 시간, 최대 3초) 안에 다시 틀지 않으면 멈춘다.
        // 게임이 짧은 간격으로 멈췄다 다시 트는 동안에는 1배속 반복이 끊기지 않는다
        if (!p.seStopping) {
            p.seStopping = true;
            p.seStopFrame = frame_;
        }
        const double waited = (double) (frame_ - p.seStopFrame) / kGbaFps;
        if (waited >= std::min(kRepeatWindow, std::max(0.5, loopSec * 1.5))) {
            p.eng->stop();
            p.seLive = 0;
            p.seStopping = false;
        }
        return;
    }
    if (!p.seStopping) {
        const double gameSec = (double) (frame_ - p.seStartFrame) / kGbaFps;
        p.seStopSample = p.seStartSample + std::llround(gameSec * cfg_.outRate);
        p.seStopping = true;
    }
    if (outputFrames_ >= p.seStopSample) {
        p.eng->stop();
        p.seLive = 0;
        p.seStopping = false;
    }
}

double BgmMultiMirror::selfLoopSeconds(uint32_t header) {
    if (header < 0x08000000u || header >= 0x0A000000u) return 0;
    auto it = selfLoopCache_.find(header);
    if (it != selfLoopCache_.end()) return it->second;
    double v = 0;
    if (rom_->valid(header, 8) && isLoopingSong(*rom_, header)) v = std::max(0.1, songSeconds(*rom_, header));
    selfLoopCache_.emplace(header, v);
    return v;
}

bool BgmMultiMirror::isShortLoop(uint32_t header) {
    if (header < 0x08000000u || header >= 0x0A000000u) return false;
    auto it = shortLoopCache_.find(header);
    if (it != shortLoopCache_.end()) return it->second;
    bool v = false;
    if (rom_->valid(header, 8)) {
        const uint8_t n = rom_->u8(header);
        v = n >= 1 && n <= 16 && isLoopingSong(*rom_, header) && songSeconds(*rom_, header) <= kShortLoopSeconds;
    }
    shortLoopCache_.emplace(header, v);
    return v;
}

// 효과음 하나를 재생기로 시작한다. 게임이 RAM 에 만든 곡(울음소리 등)은 지금 RAM 을 복사해 쓴다
void BgmMultiMirror::startSe(GbaBus& bus, Player& p, uint32_t header) {
    if (!isRamSong(header)) {
        p.eng->start(header);
        return;
    }
    std::shared_ptr<const RamImage> ram = copyRamSong(bus, header);
    {
        std::lock_guard<std::mutex> lk(lastMtx_);
        lastRamHeader_ = header;
        lastRam_ = ram;  // 미리 듣기용: 같은 사본을 함께 쓴다 (읽기만 한다)
    }
    p.eng->startWithRam(header, std::move(ram));
}

// 게임에서는 이미 끝났거나 지나갔는데, 재생기는 아직 1배속으로 내고 있는 팡파레
bool BgmMultiMirror::jingleLagging(const Player& p) const {
    return p.engKind == Kind_Jingle && p.eng->currentSong() && !p.eng->finished() && (p.orphan || p.gameDone);
}

bool BgmMultiMirror::anyJingleLagging(const Player* except) const {
    for (const auto& p : players_) {
        if (&p != except && jingleLagging(p)) return true;
    }
    return false;
}

void BgmMultiMirror::cutLaggingJingles(const Player* except) {
    for (auto& p : players_) {
        if (&p == except || !jingleLagging(p)) continue;
        p.eng->stop();
        p.mirror->reset();
        p.orphan = false;
        p.engKind = Kind_Sound;
    }
}

// A loaded sequence can remain queued indefinitely or be replaced
// before its first tick. Any track can show progress, even if the
// first track rests. validGroup has checked the track count and spans.
static bool groupHasAdvanced(const Rom& rom, GbaBus& bus, uint32_t header, uint32_t variables) {
    const unsigned tracks = rom.u8(header);
    for (unsigned i = 0; i < tracks; ++i) {
        const uint32_t track = variables + i * TRACK_SIZE;
        if (bus.r32(track + 0x24) != rom.u32(header + 8 + i * 4) || bus.r8(track + 2)) return true;
    }
    return false;
}

void BgmMultiMirror::onGroupedFrame(GbaBus& bus) {
    // Stay on the same timeline only for songs heard during fast forward.
    static const bool carry = [] {
        const char* v = std::getenv("FF_AUDIO_CONTINUITY");
        return !v || v[0] != '0' || v[1];
    }();
    const bool fast = groupedFastForward();
    const bool normal = playbackSpeed_ >= 0.95 && playbackSpeed_ <= 1.05;
    continueMusic_ = false;
    for (auto& p : players_) {
        const uint8_t flags = bus.r8(p.info);
        const uint32_t loaded = (flags & 2) ? bus.r32(p.info + 0x10) : 0;
        const uint32_t header = loaded && groupHasAdvanced(*rom_, bus, loaded, p.variables) ? loaded : 0;
        if (!p.se) {
            // A large group can briefly host a finite one-shot. Keep its
            // original gain and let the engine release it on the output clock.
            // Clear the observed header so even the same ID can restart.
            if (!header && fast && !loaded && !p.eng->finished() && p.eng->currentSong()) {
                if (p.header && isSfxSong(p.header)) {
                    const double duration = songSeconds(*rom_, p.header);
                    if (duration > 0 && duration <= 0.5) {
                        p.groupReleaseUntil = outputFrames_ + cfg_.outRate / 2;
                        p.header = 0;
                        p.carriedMusic = false;
                    }
                }
                if (outputFrames_ < p.groupReleaseUntil) continue;
            }
            if (p.groupReleaseUntil) {
                if (!header) p.eng->stop();
                p.groupReleaseUntil = 0;
            }
            // The game fades the whole group outside the ROM sequence.
            // The accumulator is stale outside a fade, including at startup.
            p.gain = (flags & 8) ? bus.r16(p.info + 6) / 65535.0f : 1.0f;
            if (header != p.header) {
                p.carriedMusic = false;
                if (header) p.eng->start(header);
                else p.eng->stop();
                p.engKind = Kind_Music;
                p.header = header;
            }
            if (!carry || !sfx1x_ || !header || (!normal && !fast)) {
                p.carriedMusic = false;
            } else if (fast) {
                p.carriedMusic = true;
            } else if (p.carriedMusic) {
                if (p.eng->finished() || !p.eng->currentSong()) p.carriedMusic = false;
                else continueMusic_ = true;
            }
            continue;
        }
        BgmSnapshot s{};
        s.header = header;
        s.status = s.header ? 1 : STATUS_PAUSE;
        seStopCheck(p, s);
        if (!loaded) p.seHeader = 0;
        if (!header) {
            p.groupPending = loaded;
            continue;
        }
        // An uninterrupted repeat reuses the same header. Reset its
        // synthetic clock only once the driver executes the new sequence.
        s.clock = p.groupPending == header ? 0 : p.seClock + 1;
        p.groupPending = 0;
        seStep(bus, p, s);
    }
}

void BgmMultiMirror::onFrame(GbaBus& bus) {
    bool cutscene = false;
    ++frame_;
    if (grouped()) return onGroupedFrame(bus);
    refreshUser(bus);
    nativeOnly_ = false;
    for (auto& p : players_) {
        if (note_ && catalog_ && catalog_->Active()) countStart(bus, p, readBgm(bus, p.info));
        // A paused player can still point to a finished effect after loading a state.
        const BgmSnapshot current = readBgm(bus, p.info);
        if (p.header == 0xFFFFFFFFu && (current.status & STATUS_PAUSE)) continue;
        seStopCheck(p, current);
        if (p.se) {
            onSeFrame(bus, p, current);
            if (!p.seOn && !p.music && current.header && !(current.status & STATUS_PAUSE) &&
                (current.status & STATUS_TRACK)) nativeOnly_ = true;
            // 효과음용 플레이어로 내는 소리를 사용자가 연출로 정했으면 나오는 동안 배속을 멈춘다
            if (p.user == SoundCatalog::Kind_Cutscene && current.header &&
                !(current.status & STATUS_PAUSE) && (current.status & STATUS_TRACK)) cutscene = true;
            continue;
        }
        const BgmSnapshot& s = current;
        const bool playing = s.header && !(s.status & STATUS_PAUSE) && (s.status & STATUS_TRACK);
        if (s.header != p.header) {
            const bool recheck = p.header == 0xFFFFFFFEu;  // 사용자 지정이 바뀌어 다시 보는 것
            p.header = s.header;
            const int autoKind = classify(s.header);
            const float previousGain = p.gain;
            lookupUser(p, s.header, autoKind, !recheck);
            const int kind = effectiveKind(autoKind, p.user);
            // 게임이 RAM 에 만든 곡은 음악으로 따라가지 않는다 (지정에 따라 효과음처럼 처음부터 끝까지 낸다)
            // 스스로 반복하는 짧은 소리(경고음 등)는 BGM 으로 정해도 효과음 방식으로 낸다
            // Long, non-looping scores follow the same output clock as looping music.
            // End them on scene changes instead of queuing the rest as a fanfare.
            const bool music = (kind == Kind_Music || kind == Kind_Jingle || kind == Kind_Cutscene)
                               && !isRamSong(s.header) && !isShortLoop(s.header);
            if (!music && jingleLagging(p)) {
                // 게임은 이 플레이어로 효과음 등을 내기 시작했지만, 팡파레는 1배속으로 끝까지 낸다
                p.orphan = true;
            } else if (!music && p.music) {
                p.eng->stop();  // 음악 -> 효과음/빈 곡/연출 곡: 대체 재생을 멈춘다
                p.mirror->reset();
                p.engKind = Kind_Sound;
            }
            // 팡파레 전에 나오던 BGM 으로 돌아가는 곡인데 1배속 팡파레가 아직 나오고 있으면,
            // 팡파레를 끝까지 낸 뒤 그 곡을 처음부터 낸다 (1배속으로 할 때 들리는 순서)
            bool defer = music && kind == Kind_Music && s.header == jingleBefore_ &&
                         (jingleLagging(p) || anyJingleLagging(&p));
            // A paused backing track may be replaced when a fanfare ends.
            // Read the other player now since it may be processed later this frame.
            if (!defer && music && kind == Kind_Music && p.musicHeader == jingleBefore_ && p.eng->paused()) {
                for (auto& other : players_) {
                    if (&other == &p || other.engKind != Kind_Jingle || other.orphan ||
                        !other.eng->currentSong() || other.eng->finished() || other.eng->paused()) continue;
                    const auto end = readBgm(bus, other.info);
                    if (end.header == other.eng->currentSong() && end.clock &&
                        (end.status & STATUS_PAUSE) && !(end.status & STATUS_TRACK)) {
                        other.gameDone = true;
                        defer = true;
                        break;
                    }
                }
            }
            if (music && kind == Kind_Music && !defer) lastMusic_ = s.header;
            if (music && kind == Kind_Jingle) jingleBefore_ = lastMusic_;
            if (defer) {
                p.deferHeader = s.header;
                p.seLive = 0;
                p.seStopping = false;
            } else if (music) {
                // A short confirmation and the following fanfare can share a slot.
                if (kind == Kind_Jingle && p.seLive && p.seStopping &&
                    !isRamSong(p.seLive) && !selfLoopSeconds(p.seLive)) {
                    std::lock_guard<std::mutex> lk(mtx_);
                    preserveTail(p);
                }
                p.deferHeader = 0;
                p.seLive = 0;  // 이 플레이어의 재생기는 이제 음악을 따라간다
                p.seStopping = false;
                // 새 곡이 시작된다 = 장면이 넘어갔다: 게임에서는 지나간 팡파레가 아직 나오고 있으면 끊는다
                cutLaggingJingles(&p);
                if (p.orphan) {
                    p.eng->stop();
                    p.mirror->reset();
                    p.orphan = false;
                }
                p.engKind = kind;
                p.gameDone = false;
            }
            p.kind = kind;
            p.music = music;
            // 음악용 플레이어로 내는 효과음 (일부 게임의 선택음)
            p.seOn = !music && wantSe(p, bus, s.header);
            // Give the player back to the game immediately. The trailing jingle
            // keeps playing at music volume while the new effect starts at 1x.
            if (p.seOn && p.orphan && !isRamSong(s.header) && !selfLoopSeconds(s.header)) {
                std::lock_guard<std::mutex> lk(mtx_);
                p.seGain = previousGain;
                preserveTail(p);
                p.orphan = false;
                p.engKind = Kind_Sound;
            }
        }
        if (playing && !p.music && !p.seOn && !p.orphan) nativeOnly_ = true;
        if (p.seOn && !p.orphan) {
            seStep(bus, p, s);
            continue;
        }
        p.seHeader = 0;
        if (p.kind == Kind_Cutscene && playing) cutscene = true;
        if (p.orphan) {
            if (p.eng->finished() || !p.eng->currentSong()) {
                p.eng->stop();
                p.mirror->reset();
                p.orphan = false;
                p.engKind = Kind_Sound;
            }
            continue;
        }
        if (!p.music) continue;
        if (p.kind == Kind_Jingle && !(s.status & STATUS_TRACK)) p.gameDone = true;  // 게임에서는 끝남
        // 게임의 트랙 볼륨 조절 (m4aMPlayVolumeControl: 울음소리 중 BGM 줄이기 등).
        if (s.header != p.musicHeader) {
            std::fill(std::begin(p.volX), std::end(p.volX), 0);
        } else if (!s.fadeOI) {
            followVolumeControl(bus, p);
        }
        if (p.deferHeader) {
            if (s.header != p.deferHeader) {
                p.deferHeader = 0;  // 기다리는 동안 게임이 다른 곡으로 넘어갔다 (위에서 따로 처리됨)
            } else if (jingleLagging(p) || anyJingleLagging(&p)) {
                continue;  // 팡파레가 1배속으로 끝날 때까지 기다린다
            } else {
                // 팡파레가 끝났다: 미뤄 둔 곡을 처음부터
                p.deferHeader = 0;
                lastMusic_ = s.header;
                p.engKind = Kind_Music;
                p.gameDone = false;
                p.orphan = false;
                p.eng->stop();
                p.mirror->reset();
                p.musicHeader = s.header;
                p.musicClock = s.clock;
                p.mirror->update(s);
                continue;
            }
        }
        // 멈춰 있던 곡을 게임이 다시 이어 갈 때, 게임에서는 지나간 팡파레가 아직 나오고 있으면
        // 팡파레가 1배속으로 끝날 때까지 기다린다
        if (p.kind == Kind_Music && p.eng->paused() && !(s.status & STATUS_PAUSE) && anyJingleLagging(&p)) {
            continue;
        }
        // 같은 곡을 게임이 다시 틀었을 때도 되풀이 간격을 1배속으로 (게임 안 간격만큼 실제 시간이 지났을 때만 처음부터)
        const bool restart = s.header && s.header == p.musicHeader && s.clock < p.musicClock;
        if (restart && s.header == jingleBefore_ && anyJingleLagging(&p)) {
            // 팡파레 전 BGM 을 게임이 처음부터 다시 틀었다: 1배속 팡파레가 끝난 뒤 처음부터
            p.deferHeader = s.header;
            continue;
        }
        p.musicHeader = s.header;
        p.musicClock = s.clock;
        if (restart && !allowRepeat(s.header)) {
            p.mirror->follow(s);
            continue;
        }
        p.mirror->update(s);
    }
    cutscene_ = cutscene;

    // Leave the native driver running. An unsupported active sequence
    // cannot be isolated from the native stereo mix, so keep that mix.
    continueMusic_ = false;
    const bool fast = playbackSpeed_ >= 1.25;
    for (auto& p : players_) {
        const auto song = p.eng->currentSong();
        if (!p.music || !song || p.eng->finished() || nativeOnly_) {
            p.carriedSong = 0;
        } else if (fast) {
            p.carriedSong = song;
        } else if (p.carriedSong != song) {
            p.carriedSong = 0;
        }
        if (p.carriedSong && !p.eng->paused()) continueMusic_ = true;
    }
}

bool BgmMultiMirror::useReconstruction() const {
    if (!located()) return false;
    if (grouped()) return sfx1x_ && useGroupedOutput();
    return !nativeOnly_ && (playbackSpeed_ >= 1.25 || continueMusic_);
}

void BgmMultiMirror::followVolumeControl(GbaBus& bus, Player& p) {
    uint8_t n = bus.r8(p.info + 8);
    const uint32_t tracks = bus.r32(p.info + 0x2C);
    if (n > 16) n = 16;
    for (uint8_t i = 0; i < n; ++i) {
        const uint32_t t = tracks + i * TRACK_SIZE;
        if (!(bus.r8(t) & 0x80)) continue;
        const uint8_t volX = bus.r8(t + 0x13);
        if (volX && volX != p.volX[i]) {
            p.eng->volumeControl((uint16_t) (1u << i), (uint16_t) (volX * 4));
        }
        if (volX) p.volX[i] = volX;
    }
}

void BgmMultiMirror::render(float* out, int frames) {
    std::lock_guard<std::mutex> lk(mtx_);
    outputFrames_ += frames;
    const size_t n = static_cast<size_t>(frames) * 2;
    std::fill(out, out + n, 0.0f);
    // More attacks fit in the same interval at fast-forward speed.
    // Grouped one-shots retain their duration. Compensate most of the extra
    // energy, leaving headroom for repeats merged by the burst filter.
    const float densityGain = groupedFastForward() ? float(std::pow(std::min(playbackSpeed_, 4.0), -0.39)) : 1.0f;
    // Noise bursts keep their original length while more attacks fit per second.
    // Compensate their energy without touching PCM, pitched PSG or the score.
    // Grouped drivers already have a separate density correction.
    const float noiseGain = !grouped() && sfx1x_ && playbackSpeed_ >= 1.25
        ? float(1.0 / std::sqrt(std::min(playbackSpeed_, 4.0))) : 1.0f;
    if (tmp_.size() < n) tmp_.resize(n);
    // MP2K starts the next music block ahead of DAC playback. Keep a
    // continuously primed stereo history, even while native audio is audible.
    // 35 ms is the measured lead across standard drivers at normal speed.
    if (!grouped()) {
        const size_t delay = 2 * std::max(1, (cfg_.outRate * 35 + 500) / 1000);
        if (musicDelay_.size() != delay) {
            musicDelay_.assign(delay, 0.0f);
            delayPos_ = 0;
        }
        musicBuf_.assign(n, 0.0f);
    }
    // A fanfare can outlive its game slot at fast forward. Only arbitrate
    // these detached voices. Ordinary multi-player scores and SFX stay intact.
    static const bool priority = [] {
        const char* v = std::getenv("FF_AUDIO_JINGLE_PRIORITY");
        return !v || v[0] != '0' || v[1];
    }();
    const bool manage = priority && !grouped() && playbackSpeed_ >= 1.25 &&
        std::any_of(std::begin(tails_), std::end(tails_), [](const Tail& t) {
            return t.jingle && t.remaining > 0 && t.fadeLeft != 0;
        });
    const bool duck = !grouped() && (manage || backingGain_ < 1.0f || duckHold_);
    if (duck) backingBuf_.assign(n, 0.0f);
    bool nextJingle = false;
    bool audibleTail = false;
    for (auto& p : players_) {
        if (!p.eng->currentSong()) continue;
        if (!grouped() && !sfx1x_ && p.engKind == Kind_Sound && playbackSpeed_ > 1.0) {
            // The native FIFO contains music too. Speed up just the effect
            // here instead of fading the game's own music tracks in RAM.
            const double speed = std::min(playbackSpeed_, 16.0);
            const int count = int(std::lround(frames * speed));
            tmp_.resize(size_t(count) * 2);
            p.eng->render(tmp_.data(), count);
            for (int i = 0, j = 0; i < frames; ++i) {
                const int end = int(std::lround((i + 1) * speed));
                const int width = end - j;
                float l = 0, r = 0;
                for (; j < end; ++j) {
                    l += tmp_[2*j];
                    r += tmp_[2*j+1];
                }
                tmp_[2*i] = l / width;
                tmp_[2*i+1] = r / width;
            }
        } else {
            p.eng->render(tmp_.data(), frames, p.engKind == Kind_Sound ? noiseGain : 1.0f);
        }
        // 음악·팡파레가 아닌 소리 = 효과음
        const float gain = (p.engKind == Kind_Sound ? sfxGain_.load() * densityGain : 1.0f) * p.gain;
        float* dest = !grouped() && p.engKind != Kind_Sound ? musicBuf_.data() : out;
        if (duck && p.engKind == Kind_Music) dest = backingBuf_.data();
        if (manage && p.engKind == Kind_Jingle && !nextJingle) {
            // Wait through leading rests before fading the previous jingle.
            nextJingle = std::any_of(tmp_.begin(), tmp_.begin() + n,
                [gain](float s) { return std::abs(s * gain) > 0.001f; });
        }
        for (size_t i = 0; i < n; ++i) dest[i] += tmp_[i] * gain;
    }
    const int crossfade = std::max(1, int(cfg_.outRate * 0.250));
    for (auto& tail : tails_) {
        if (!tail.remaining) continue;
        // Drain even a silent voice on its original clock. Freeing the
        // engine early changes which slot the next effect will inherit.
        if (tail.jingle && nextJingle && tail.fadeLeft < 0) {
            tail.fadeLeft = crossfade;
        }
        const int count = std::min(frames, tail.remaining);
        auto& q = tail.pulses;
        int offset = 0;
        while (q.pending && offset < count) {
            if (!q.untilNext) {
                const uint32_t next = q.instrument ? q.notes[0] : q.header;
                if (q.instrument) {
                    for (int j = 1; j < q.pending; ++j) q.notes[j - 1] = q.notes[j];
                }
                tail.eng->start(next);
                if (effectObserver) effectObserver(next);
                --q.pending;
                q.untilNext = q.period;
            }
            const int part = std::min(q.untilNext, count - offset);
            tail.eng->render(tmp_.data() + 2 * offset, part, tail.jingle ? 1.0f : noiseGain);
            q.untilNext -= part;
            offset += part;
        }
        if (offset < count) {
            tail.eng->render(tmp_.data() + 2 * offset, count - offset, tail.jingle ? 1.0f : noiseGain);
            q.untilNext = std::max(0, q.untilNext - (count - offset));
        }
        const float gain = (tail.jingle ? 1.0f : sfxGain_.load() * densityGain) * tail.gain;
        float* dest = !grouped() && tail.jingle ? musicBuf_.data() : out;
        // Fade the last 5 ms if the game stopped the effect before its end.
        const int fade = std::max(1, int(cfg_.outRate / 200));
        for (int i = 0; i < count; ++i) {
            float g = gain * std::min(1.0f, float(tail.remaining - i) / fade);
            if (tail.fadeLeft >= 0) {
                g *= float(tail.fadeLeft) / crossfade;
                if (tail.fadeLeft) --tail.fadeLeft;
            }
            if (manage && tail.jingle && !audibleTail &&
                (std::abs(tmp_[2*i] * g) > 0.001f || std::abs(tmp_[2*i+1] * g) > 0.001f)) {
                audibleTail = true;
            }
            dest[2*i] += tmp_[2*i] * g;
            dest[2*i+1] += tmp_[2*i+1] * g;
        }
        tail.remaining -= count;
        if (!q.pending && tail.eng->finished()) tail.remaining = 0;
    }
    if (duck) {
        // Keep the music clock running. Hold across brief rests and recover
        // smoothly, even when the user releases fast forward mid-fanfare.
        constexpr float floorGain = 0.125f;
        const float attack = (1.0f - floorGain) / std::max(1, int(cfg_.outRate * 0.020));
        const float release = (1.0f - floorGain) / std::max(1, int(cfg_.outRate * 0.160));
        if (audibleTail) duckHold_ = frames + int(cfg_.outRate * 0.055);
        for (size_t i = 0; i < n; i += 2) {
            if (duckHold_ > 0) {
                --duckHold_;
                backingGain_ = std::max(floorGain, backingGain_ - attack);
            } else {
                backingGain_ = std::min(1.0f, backingGain_ + release);
            }
            musicBuf_[i] += backingBuf_[i] * backingGain_;
            musicBuf_[i+1] += backingBuf_[i+1] * backingGain_;
        }
    }
    if (!grouped()) {
        for (size_t i = 0; i < n; ++i) {
            out[i] += musicDelay_[delayPos_];
            musicDelay_[delayPos_] = musicBuf_[i];
            if (++delayPos_ == musicDelay_.size()) delayPos_ = 0;
        }
    }
}

// ======================= ff-bgm1x: 소리 분류 =======================

std::string BgmMultiMirror::songKey(uint32_t header) {
    if (isRamSong(header)) return "cry:all";
    char buf[24];
    std::snprintf(buf, sizeof(buf), "song:%08X", (unsigned) header);
    return buf;
}

std::string BgmMultiMirror::songName(uint32_t header) const {
    if (isRamSong(header)) return "울음소리 전체 (게임이 RAM 에 만드는 곡)";
    char buf[48];
    if (songNumbers_) {
        auto it = songNumbers_->find(header);
        if (it != songNumbers_->end()) {
            std::snprintf(buf, sizeof(buf), "곡 %d (0x%08X)", it->second, (unsigned) header);
            return buf;
        }
    }
    std::snprintf(buf, sizeof(buf), "곡 (0x%08X)", (unsigned) header);
    return buf;
}

// 분류 창에 보여줄 자동 판단
int BgmMultiMirror::autoCatalogKind(uint32_t header, int kind) {
    if (isRamSong(header)) return SoundCatalog::Kind_None;  // 인식되지 않은 RAM 곡: 기본은 원본 그대로 (사용자가 고른다)
    switch (kind) {
    case Kind_Music: return SoundCatalog::Kind_Bgm;
    case Kind_Jingle: return SoundCatalog::Kind_Jingle;
    case Kind_Cutscene: return SoundCatalog::Kind_Cutscene;
    }
    return isSfxSong(header) ? SoundCatalog::Kind_Sfx : SoundCatalog::Kind_None;
}

// 곡이 바뀔 때: 사용자 지정과 볼륨을 읽는다 (count = 목록의 나온 횟수를 센다)
void BgmMultiMirror::lookupUser(Player& p, uint32_t header, int kind, bool count) {
    const int fallback = SoundCatalog::Kind_Auto;
    p.user = fallback;
    p.gain = 1.0f;
    (void) kind;
    (void) count;
    if (!catalog_ || !catalog_->Active() || !listable(header)) return;
    int user = SoundCatalog::Kind_Auto, volume = 100;
    catalog_->Lookup(songKey(header), &user, &volume);
    p.user = user == SoundCatalog::Kind_Auto ? fallback : user;
    p.gain = SoundCatalog::PerceivedGain((float) volume);
}

// 사용자 지정을 반영한 곡 종류 (아무것도 아님·효과음은 음악으로 따라가지 않는다)
int BgmMultiMirror::effectiveKind(int kind, int user) {
    switch (user) {
    case SoundCatalog::Kind_Bgm: return Kind_Music;
    case SoundCatalog::Kind_Jingle: return Kind_Jingle;
    case SoundCatalog::Kind_Cutscene: return Kind_Cutscene;
    case SoundCatalog::Kind_None:
    case SoundCatalog::Kind_Sfx: return Kind_Sound;
    }
    return kind;
}

bool BgmMultiMirror::isCrySequence(GbaBus& bus, uint32_t h) const {
    // The MP2K cry player builds a 52-byte command block. Both channel
    // variants share VOICE, TIE, extended wait and EOT. Check the command
    // layout and sample bounds rather than hardcoding a title or species.
    if (!((h >= 0x02000000 && h <= 0x02040000 - 52) ||
          (h >= 0x03000000 && h <= 0x03008000 - 52)) || (h & 3)) return false;
    const unsigned tracks = bus.r8(h);
    if (tracks < 1 || tracks > 2 || bus.r32(h+8) != h+17 ||
        bus.r32(h+12) != h+24 || bus.r8(h+17) != 0xC8 ||
        bus.r8(h+19) != 0xB2 || bus.r32(h+20) != h+26 ||
        bus.r8(h+26) != 0xBD || bus.r8(h+28) != 0xBE ||
        bus.r8(h+41) != 0xCF || bus.r8(h+44) != 0xCD ||
        bus.r8(h+45) != 12 || bus.r8(h+48) != 0xCE || bus.r8(h+49) != 0xB1)
        return false;
    const uint32_t bank = bus.r32(h+4);
    if (!rom_->valid(bank, 12)) return false;
    const uint32_t tone = bank + 12u * bus.r8(h+27);
    if (!rom_->valid(tone, 12) || (rom_->u8(tone) & 0xC7)) return false;
    const uint32_t wave = rom_->u32(tone+4);
    if (!rom_->valid(wave, 16)) return false;
    const uint32_t size = rom_->u32(wave+12);
    if (!size || size >= 16*1024*1024) return false;
    return rom_->valid(wave+16, rom_->u16(wave) ? ((size+63)/64)*33 : size);
}

bool BgmMultiMirror::validRamSong(GbaBus& bus, uint32_t header) const {
    if (!isRamSong(header) || (header & 3)) return false;
    const uint8_t n = bus.r8(header);
    return n >= 1 && n <= 16;
}

// 이 소리를 재생기로 처음부터 끝까지 1배속으로 낼지 (효과음 방식)
bool BgmMultiMirror::wantSe(const Player& p, GbaBus& bus, uint32_t header) {
    const int user = p.user;
    if (user == SoundCatalog::Kind_None || user == SoundCatalog::Kind_Cutscene) return false;
    if (isRamSong(header)) {
        // 인식되지 않은 RAM 곡은 "RAM 곡 읽기" 가 켜져 있고 사용자가 1배속으로 정했을 때만
        if (p.cry && (user == SoundCatalog::Kind_Auto || user == SoundCatalog::Kind_Sfx))
            return true;
        if (!ramSongs_ || !validRamSong(bus, header)) return false;
        if (user == SoundCatalog::Kind_Sfx) return true;
        return user == SoundCatalog::Kind_Bgm || user == SoundCatalog::Kind_Jingle;
    }
    if (!header || !rom_->valid(header, 8) || rom_->u8(header) == 0 || rom_->u8(header) > 16) return false;
    if (user == SoundCatalog::Kind_Sfx) return true;
    // 효과음용 플레이어로 내는 소리, 또는 스스로 반복하는 짧은 소리를 BGM·팡파레로 정했으면 옵션과 관계없이 1배속
    if (user == SoundCatalog::Kind_Bgm || user == SoundCatalog::Kind_Jingle) return p.se || isShortLoop(header);
    if (p.extra) return false;
    return isSfxSong(header) || isShortLoop(header);
}

// 분류 창에서 지정을 바꿨으면: 볼륨은 바로 바꾸고, 분류가 바뀐 플레이어는 곡을 다시 판단하게 한다
void BgmMultiMirror::refreshUser(GbaBus& bus) {
    if (!catalog_) return;
    const uint32_t ver = catalog_->UserVersion();
    if (ver == userVer_) return;
    userVer_ = ver;
    for (auto& p : players_) {
        if (p.header == 0xFFFFFFFF || p.header == 0xFFFFFFFEu) continue;
        const int before = p.user;
        Player probe;
        lookupUser(probe, p.header, classify(p.header), false);
        p.gain = probe.gain;
        if (probe.user != before) p.header = 0xFFFFFFFEu;  // 다음 단계에서 다시 판단
    }
    (void) bus;
}

void BgmMultiMirror::noteOnly(GbaBus& bus) {
    if (grouped()) return;
    if (!catalog_ || !note_ || !catalog_->Collecting()) return;
    for (auto& p : players_) countStart(bus, p, readBgm(bus, p.info));
}

// 목록에 넣을 소리인지: 롬 안 곡은 트랙이 있는 것만 (트랙 없는 '빈 곡' 은 게임이 소리를 끄는 용도), RAM 곡은 모두
bool BgmMultiMirror::listable(uint32_t header) const {
    if (!header) return false;
    if (isRamSong(header)) return true;
    return rom_->valid(header, 8) && rom_->u8(header) >= 1 && rom_->u8(header) <= 16;
}

// 나온 횟수: 게임이 소리를 새로 시작할 때마다(다른 곡, 또는 같은 곡을 처음부터 다시 - MPlayStart 가 clock 을
// 0 으로 되돌림) 실제로 울리기 시작하는 프레임에 한 번 센다. 목록에 없으면(수집 중일 때) 넣는다
void BgmMultiMirror::countStart(GbaBus& bus, Player& p, const BgmSnapshot& s) {
    if (s.header != p.cntHeader || s.clock < p.cntClock) p.cntPending = true;
    p.cntHeader = s.header;
    p.cntClock = s.clock;
    if (!p.cntPending) return;
    if (!listable(s.header)) {
        p.cntPending = false;
        return;
    }
    const bool playing = !(s.status & STATUS_PAUSE) && (s.status & STATUS_TRACK);
    if (!playing) return;
    p.cntPending = false;
    if (!catalog_ || !note_ || !catalog_->Active()) return;
    const int kind = p.extra && isRamSong(s.header) && isCrySequence(bus, s.header)
        ? SoundCatalog::Kind_Sfx : autoCatalogKind(s.header, classify(s.header));
    catalog_->NoteSeen(songKey(s.header), isRamSong(s.header) ? SoundCatalog::Type_Cry : SoundCatalog::Type_Song,
                       songName(s.header), kind, nullptr, nullptr);
}

SoundInfoSnapshot BgmMultiMirror::lastSoundInfo() const {
    std::lock_guard<std::mutex> lk(lastMtx_);
    return lastSi_;
}

bool BgmMultiMirror::lastRamSong(uint32_t& header, std::shared_ptr<const RamImage>& ram) const {
    std::lock_guard<std::mutex> lk(lastMtx_);
    if (!lastRamHeader_ || !lastRam_) return false;
    header = lastRamHeader_;
    ram = lastRam_;
    return true;
}

// ---- RAM 곡이 쓰는 데이터 모으기 ----

namespace {

bool isRamAddr(uint32_t a) {
    return a >= 0x02000000u && a < 0x04000000u;
}

bool isDataAddr(uint32_t a) {
    return isRamAddr(a) || (a >= 0x08000000u && a < 0x0A000000u);
}

// 되풀이되는 주소를 한 곳으로 (EWRAM 256KB, IWRAM 32KB)
uint32_t canonRam(uint32_t a) {
    return a < 0x03000000u ? 0x02000000u + ((a - 0x02000000u) & 0x3FFFFu) : 0x03000000u + ((a - 0x03000000u) & 0x7FFFu);
}

uint32_t ramEnd(uint32_t canon) {
    return canon < 0x03000000u ? 0x02040000u : 0x03008000u;
}

// 재생기(Mp2kEngine)가 읽는 순서를 그대로 따라간다: 곡 머리 -> 트랙 명령 (GOTO·PATT·REPT·MEMACC 갈래 포함)
// -> 쓰인 악기 -> 건반 나눔·드럼의 하위 악기 -> 파형. 재생기가 못 읽는 주소(RAM·롬 밖)는 RAM 전체를 복사해도
// 못 읽으므로 건너뛴다
class RamSongWalker {
public:
    explicit RamSongWalker(GbaBus& bus) : bus_(bus) {}
    bool walk(uint32_t header);
    std::vector<std::pair<uint32_t, uint32_t>> ranges;  // (시작, 길이), RAM 부분만

private:
    struct Run {
        uint32_t ptr;
        uint8_t runningStatus;
        bool pattern;  // PATT 로 들어간 부분 (PEND 에서 돌아간다)
    };
    GbaBus& bus_;
    int budget_ = 300000;  // 읽기 횟수 상한 (넘으면 RAM 전체 복사)
    std::set<uint32_t> visited_;
    std::set<uint32_t> voices_;
    std::set<uint32_t> waves_;

    uint8_t u8(uint32_t a) {
        --budget_;
        return bus_.r8(a);
    }
    uint32_t u32(uint32_t a) {
        budget_ -= 4;
        return bus_.r32(a);
    }
    void add(uint32_t a, uint32_t len) {
        if (!isRamAddr(a) || !len) return;
        const uint32_t c = canonRam(a);
        const uint32_t end = ramEnd(c);
        ranges.emplace_back(c, std::min<uint32_t>(len, end - c));
    }
    bool track(uint32_t start);
    void voice(uint32_t addr, bool sub);
    void wave(uint32_t wav, bool cgb);
};

bool RamSongWalker::walk(uint32_t header) {
    const uint8_t n = u8(header);
    if (n == 0 || n > 16) return true;
    add(header, 8 + 4u * n);
    const uint32_t tone = u32(header + 4);
    for (uint8_t i = 0; i < n; ++i) {
        if (!track(u32(header + 8 + 4u * i))) return false;
    }
    if (isDataAddr(tone)) {
        for (uint32_t idx : voices_) voice(tone + idx * 12u, false);
    }
    return budget_ > 0;
}

bool RamSongWalker::track(uint32_t start) {
    std::vector<Run> todo;
    todo.push_back({start, 0, false});
    while (!todo.empty()) {
        Run r = todo.back();
        todo.pop_back();
        uint32_t p = r.ptr;
        uint8_t rs = r.runningStatus;
        if (!isDataAddr(p) || !visited_.insert(p).second) continue;
        const uint32_t runStart = p;
        bool end = false;
        while (!end) {
            if (budget_ <= 0) return false;
            if (!isDataAddr(p)) break;
            uint8_t cmd = u8(p);
            if (cmd < 0x80) {
                if (!rs) break;  // 재생기도 여기서 트랙을 끝낸다
                cmd = rs;
            } else {
                ++p;
                if (cmd >= 0xBD) rs = cmd;
            }
            if (cmd >= 0xCF) {
                // 음표: 뒤에 0x80 미만 인자 0~3개 (건반, 세기, 길이 보정)
                for (int i = 0; i < 3 && u8(p) < 0x80; ++i) ++p;
                continue;
            }
            if (cmd < 0xB1) continue;  // 기다림
            switch (cmd) {
            case 0xB1: end = true; break;  // FINE
            case 0xB2:                     // GOTO
                todo.push_back({u32(p), rs, r.pattern});
                p += 4;
                end = true;
                break;
            case 0xB3:  // PATT: 부분을 따라가고 이어서 간다
                todo.push_back({u32(p), rs, true});
                p += 4;
                break;
            case 0xB4:  // PEND: 부분 안이면 돌아간다 (밖이면 재생기도 그냥 지나간다)
                if (r.pattern) end = true;
                break;
            case 0xB5:  // REPT
                todo.push_back({u32(p + 1), rs, r.pattern});
                p += 5;
                break;
            case 0xB9: {  // MEMACC: 비교하는 것은 갈래 주소가 뒤따른다
                const uint8_t op = u8(p);
                p += 3;
                if (op >= 6 && op <= 17) {
                    todo.push_back({u32(p), rs, r.pattern});
                    p += 4;
                }
                break;
            }
            case 0xBD:  // VOICE
                voices_.insert(u8(p));
                ++p;
                break;
            case 0xBA: case 0xBB: case 0xBC: case 0xBE: case 0xBF: case 0xC0:
            case 0xC1: case 0xC2: case 0xC3: case 0xC4: case 0xC5: case 0xC8:
                ++p;
                break;
            case 0xCC: p += 2; break;  // PORT
            case 0xCD: {               // XCMD
                const uint8_t x = u8(p++);
                if (x == 1) {  // xwave: 파형을 직접 고른다
                    wave(u32(p), false);
                    wave(u32(p), true);
                    p += 4;
                } else if ((x >= 2 && x <= 11) && x != 3) {
                    ++p;
                } else if (x == 12) {
                    p += 2;
                } else if (x == 13) {
                    p += 4;
                } else {
                    end = true;  // 재생기도 트랙을 끝낸다
                }
                break;
            }
            case 0xCE:  // EOT: 0x80 미만 인자 0~1개
                if (u8(p) < 0x80) ++p;
                break;
            default: end = true; break;  // 재생기도 트랙을 끝낸다
            }
        }
        add(runStart, p > runStart ? p - runStart + 8 : 8);  // 끝에서 다음 바이트를 엿보므로 조금 더
    }
    return true;
}

void RamSongWalker::voice(uint32_t a, bool sub) {
    if (!isDataAddr(a) || budget_ <= 0) return;
    add(a, 12);
    const uint8_t type = u8(a);
    const uint32_t wav = u32(a + 4);
    if (type & 0xC0) {  // 건반 나눔(0x40)·드럼(0x80): 하위 악기표. 재생기도 한 단계만 따라간다
        if (sub || !isDataAddr(wav)) return;
        if (type & 0x40) {
            const uint32_t table = u32(a + 8);
            if (!isDataAddr(table)) return;
            add(table, 128);
            std::set<uint8_t> used;
            for (uint32_t k = 0; k < 128; ++k) used.insert(u8(table + k));
            for (uint8_t i : used) voice(wav + i * 12u, true);
        } else {
            for (uint32_t k = 0; k < 128; ++k) voice(wav + k * 12u, true);
        }
        return;
    }
    // XCMD 가 악기 종류를 바꿀 수 있으므로 파형은 두 가지로 다 본다
    wave(wav, (type & 7) != 0);
}

// cgb: 게임보이 소리 채널의 파형(16바이트), 아니면 다이렉트 사운드 파형(머리 16바이트 + 표본)
void RamSongWalker::wave(uint32_t w, bool cgb) {
    if (!isRamAddr(w)) return;  // 롬에 있으면 복사할 것이 없다
    if (cgb) {
        add(w, 16);
        return;
    }
    if (!waves_.insert(w).second) return;
    const uint32_t size = u32(w + 12);
    const uint16_t wtype = (uint16_t) (u8(w) | (u8(w + 1) << 8));
    if (size == 0 || size >= 0x40000u) {
        add(w, 16);
        return;
    }
    const uint32_t bytes = wtype ? 16 + ((size + 63) / 64) * 0x21 : 16 + size;
    add(w, bytes + 1);
}

} // namespace

std::shared_ptr<const RamImage> copyRamSong(GbaBus& bus, uint32_t header) {
    auto img = std::make_shared<RamImage>();
    RamSongWalker walker(bus);
    if (!walker.walk(header)) {
        // 따라가지 못함: RAM 전체
        RamSegment ew, iw;
        ew.addr = 0x02000000u;
        ew.bytes.resize(0x40000);
        bus.read(ew.addr, ew.bytes.data(), ew.bytes.size());
        iw.addr = 0x03000000u;
        iw.bytes.resize(0x8000);
        bus.read(iw.addr, iw.bytes.data(), iw.bytes.size());
        img->push_back(std::move(ew));
        img->push_back(std::move(iw));
        return img;
    }
    // 겹치거나 가까운 조각을 합친다
    std::vector<std::pair<uint32_t, uint32_t>> r = walker.ranges;
    std::sort(r.begin(), r.end());
    std::vector<std::pair<uint32_t, uint32_t>> merged;  // (시작, 끝)
    for (const auto& x : r) {
        const uint32_t s = x.first, e = x.first + x.second;
        if (!merged.empty() && s <= merged.back().second + 32 && ramEnd(s) == ramEnd(merged.back().first)) {
            merged.back().second = std::max(merged.back().second, std::min(e, ramEnd(s)));
        } else {
            merged.emplace_back(s, e);
        }
    }
    for (const auto& m : merged) {
        RamSegment seg;
        seg.addr = m.first;
        seg.bytes.resize(m.second - m.first);
        bus.read(seg.addr, seg.bytes.data(), seg.bytes.size());
        img->push_back(std::move(seg));
    }
    return img;
}
