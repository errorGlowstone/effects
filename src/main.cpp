// Auto Frame Windows: measures click/release windows from a macro.
// Targets GD 2.2091 / Geode 6.1.0.
#include <Geode/Geode.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/utils/file.hpp>
#if __has_include(<asp/fs.hpp>)
#include <asp/fs.hpp>
#elif __has_include(<asp/fs/fs.hpp>)
#include <asp/fs/fs.hpp>
#endif
#include <nlohmann/json.hpp>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <functional>
#include <map>
#include <utility>

using namespace geode::prelude;

// ============================================================ macro files

struct MacroInput {
    int frame = 0;
    bool down = false;
    int button = 1; // 1 jump, 2 left, 3 right
    bool p2 = false;
};

static void sortByFrame(std::vector<MacroInput>& inputs) {
    std::stable_sort(inputs.begin(), inputs.end(),
        [](MacroInput const& a, MacroInput const& b) { return a.frame < b.frame; });
}

// .gdr is MessagePack, .gdr.json is the same data as text
static bool parseGdr(std::vector<uint8_t> const& data, std::vector<MacroInput>& out, double& fps) {
    if (data.empty()) return false;
    try {
        auto json = data[0] == '{'
            ? nlohmann::json::parse(data.begin(), data.end(), nullptr, false)
            : nlohmann::json::from_msgpack(data.begin(), data.end(), true, false);
        if (!json.is_object() || !json.contains("inputs")) return false;
        fps = json.value("framerate", 240.0);
        for (auto const& in : json["inputs"]) {
            out.push_back({ in.value("frame", 0), in.value("down", false), in.value("btn", 1), in.value("2p", false) });
        }
        return true;
    }
    catch (std::exception const&) {
        return false;
    }
}

struct ByteCursor {
    std::vector<uint8_t> const& data;
    size_t pos = 0;
    bool ok = true;

    uint8_t byte() {
        if (pos >= data.size()) { ok = false; return 0; }
        return data[pos++];
    }
    uint64_t varint() {
        uint64_t value = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            auto b = byte();
            value |= uint64_t(b & 0x7f) << shift;
            if (!(b & 0x80)) return value;
        }
        ok = false;
        return 0;
    }
    std::string str() {
        std::string s;
        while (auto c = byte()) s += char(c);
        return s;
    }
    void skip(uint64_t n) {
        if (n > data.size() - pos) ok = false;
        else pos += n;
    }
    double f64(bool bigEndian) {
        uint64_t bits = 0;
        for (int i = 0; i < 8; ++i) bits |= uint64_t(byte()) << 8 * (bigEndian ? 7 - i : i);
        return std::bit_cast<double>(bits);
    }
};

// The public GDR2 notes are vague about a few encodings, so each reading is tried and only
// one that consumes the whole file and alternates press/release is accepted.
static bool tryGdr2(std::vector<uint8_t> const& data, int variant, std::vector<MacroInput>& out, double& fps) {
    bool floatDuration = variant & 1, doubleFps = variant & 2, highBitDown = variant & 4;
    auto sane = [](double v) { return v >= 1.0 && v <= 100000.0; };

    ByteCursor r{ data, 3 };
    r.varint();                            // format version
    bool extraData = !r.str().empty();     // input tag: each input carries extra data
    r.str(); r.str();                      // author, description
    if (floatDuration) r.skip(4); else r.varint();
    r.varint();                            // game version
    if (doubleFps) {
        auto start = r.pos;
        fps = r.f64(true);
        if (!sane(fps)) { r.pos = start; fps = r.f64(false); }
    }
    else fps = static_cast<double>(r.varint());
    r.varint(); r.varint(); r.byte();      // seed, coins, ldm
    bool platformer = r.byte() != 0;
    r.str(); r.varint();                   // bot
    r.varint(); r.str();                   // level
    r.skip(r.varint());                    // replay extension
    for (auto n = r.varint(); n > 0 && r.ok; --n) r.varint(); // deaths
    auto count = r.varint();
    auto p1Count = r.varint();
    if (!r.ok || !sane(fps) || count == 0 || count > data.size() || p1Count > count) return false;

    out.clear();
    uint64_t frame = 0;
    for (uint64_t i = 0; i < count && r.ok; ++i) {
        if (i == p1Count) frame = 0;       // player 2 inputs follow player 1's
        bool down = false;
        int button = 1;
        uint64_t delta = 0;
        if (!highBitDown) {
            auto v = r.varint();
            down = v & 1;
            if (platformer) button = static_cast<int>((v >> 1) & 3);
            delta = v >> (platformer ? 3 : 1);
        }
        else {
            int bits = platformer ? 4 : 6;
            auto b = r.byte();
            down = b & 0x40;
            if (platformer) button = (b >> 4) & 3;
            delta = b & ((1 << bits) - 1);
            if (b & 0x80) delta |= r.varint() << bits;
        }
        frame += delta;
        if (frame > 100000000) return false;
        out.push_back({ static_cast<int>(frame), down, button, i >= p1Count });
        if (extraData) r.skip(r.varint());
    }
    if (!r.ok || r.pos != data.size()) return false;

    size_t repeats = 0;
    bool held[2][4] = {};
    for (auto const& in : out) {
        bool& h = held[in.p2][in.button & 3];
        repeats += h == in.down;
        h = in.down;
    }
    return repeats * 10 <= out.size();
}

static std::string pathText(asp::fs::Path const& path) {
    return std::string(path.string());
}

static std::string macroFileName(asp::fs::Path const& path) {
    auto s = pathText(path);
    return s.substr(s.find_last_of("/\\") + 1);
}

static void collectMacros(asp::fs::Path const& dir, std::vector<asp::fs::Path>& out) {
    auto it = asp::fs::iterDir(dir);
    if (!it) return;
    for (auto result : it.unwrap()) {
        if (!result) break;
        auto& entry = result.unwrap();
        if (!entry.isFile()) continue;
        auto name = pathText(entry.path);
        if (name.ends_with(".gdr") || name.ends_with(".gdr2") || name.ends_with(".gdr.json"))
            out.push_back(entry.path);
    }
}

static std::vector<asp::fs::Path> findMacros() {
    std::vector<asp::fs::Path> files;
    auto save = Mod::get()->getSaveDir();
    (void)asp::fs::createDirAll(save / "macros");
    collectMacros(save / "macros", files);
    // also list macros that bot mods keep in their own save folders
    if (auto mods = save.parent()) {
        auto dirs = asp::fs::iterDir(*mods);
        if (dirs) {
            for (auto result : dirs.unwrap()) {
                if (!result) break;
                auto& entry = result.unwrap();
                if (pathText(entry.path) == pathText(save)) continue;
                collectMacros(entry.path / "macros", files);
                collectMacros(entry.path / "replays", files);
            }
        }
    }
    return files;
}

// ============================================================ engine

enum class FwcMode { Idle, Measure, Sync, Verify, Early, Late, Replay };

struct PlayerSnapshot {
    CCPoint pos;
    double yVel = 0;
    float rotation = 0;
    bool onGround = false;
};

static PlayerSnapshot snapshotPlayer(PlayerObject* p) {
    return { p->m_position, p->m_yVelocity, p->getRotation(), p->m_isOnGround };
}

static void restorePlayer(PlayerObject* p, PlayerSnapshot const& s) {
    p->m_position = s.pos;
    p->setPosition(s.pos);
    p->m_yVelocity = s.yVel;
    p->setRotation(s.rotation);
    p->m_isOnGround = s.onGround;
}

struct StartPoint {                   // a place a test run can start from
    Ref<CheckpointObject> checkpoint; // null = start of the level
    int frame = 0;
    size_t applied = 0;               // inputs already sent at this point
    PlayerSnapshot p1, p2;
    bool bad = false;                 // didn't reproduce the real run
};

// written with `requires` so a renamed binding can't break the build
template <typename Audio>
static void muteGame(Audio* audio, bool on, float& music, float& sfx) {
    if constexpr (requires { audio->m_musicVolume; audio->m_sfxVolume;
                             audio->setBackgroundMusicVolume(0.f); audio->setEffectsVolume(0.f); }) {
        if (on && music < 0) {
            music = audio->m_musicVolume;
            sfx = audio->m_sfxVolume;
            audio->setBackgroundMusicVolume(0.f);
            audio->setEffectsVolume(0.f);
        }
        else if (!on && music >= 0) {
            audio->setBackgroundMusicVolume(music);
            audio->setEffectsVolume(sfx);
            music = sfx = -1.f;
        }
    }
}

template <typename Layer>
static bool isAnticheatObject(Layer* layer, GameObject* object) {
    if constexpr (requires { layer->m_anticheatSpike; }) return object && object == layer->m_anticheatSpike;
    else return false;
}

template <typename Layer>
static float percentOf(Layer* layer) {
    if constexpr (requires { layer->getCurrentPercent(); }) return layer->getCurrentPercent();
    else return 0.f;
}

template <typename Layer>
static void pauseLevel(Layer* layer) {
    if constexpr (requires { layer->pauseGame(false); }) layer->pauseGame(false);
}

static ccColor3B colorForWindow(int window) {
    if (window <= 1) return { 255, 60, 60 };
    if (window == 2) return { 255, 150, 30 };
    if (window == 3) return { 255, 235, 40 };
    if (window == 4) return { 255, 255, 255 };
    if (window <= 6) return { 60, 235, 90 };
    if (window <= 8) return { 90, 215, 255 };
    return { 185, 110, 255 };
}

struct Fwc {
    static Fwc& get() {
        static auto* instance = new Fwc; // never destroyed: holds cocos objects
        return *instance;
    }

    std::vector<MacroInput> macro;
    std::string macroName;
    std::vector<int> windows;         // per input; 0 = too wide to show
    std::vector<CCPoint> marks;       // where each input happened

    FwcMode mode = FwcMode::Idle;
    int pending = 0;                  // 1 count, 2 replay, 3 stop
    bool counted = false, loading = false, botInput = false;
    bool died = false, reachedEnd = false, diverged = false;
    bool wasPractice = false, finalSync = false, cut = false;

    std::vector<MacroInput> base, run; // base = macro + sync offset, run = what plays now
    std::vector<CCPoint> path;         // player 1 position per tick of the sync run
    std::vector<StartPoint> starts;
    size_t next = 0, current = 0, start = 0;
    int frame = 0, deathFrame = 0, horizon = 0, endFrame = 0;
    int trySync = 0, bestSync = 0;
    int shift = 0, early = 0, late = 0, retries = 0, maxWindow = 15;
    bool held[2][4] = {};
    float music = -1.f, sfx = -1.f;
    std::map<int, int> tally;

    // the game's step counter can move by more than 1 per 240 TPS macro frame
    int unit = 1, offset = 0, lastProgress = 0, lastSample = -1, measureFrames = 0, bestReached = 0;
    int gameCalls = 0;
    std::vector<int> stepSamples;
    std::vector<std::pair<int, int>> tries; // (counter steps per frame, frame offset)
    float deathPercent = 0.f, cutPercent = 0.f;
    std::string debug;                      // saved as debug.txt
    Ref<CCNode> markers;
    Ref<CCNode> cover;                // dims the flickering while counting
    Ref<CCLabelBMFont> hud;

    bool analyzing() const { return mode != FwcMode::Idle && mode != FwcMode::Replay; }

    static int setting(char const* key) {
        return static_cast<int>(Mod::get()->getSettingValue<int64_t>(key));
    }

    std::string loadMacro(asp::fs::Path const& path) {
        auto read = file::readBinary(path);
        if (read.isErr()) return "Couldn't read that file.";
        auto data = std::move(read).unwrap();
        std::vector<MacroInput> inputs;
        double fps = 240.0;
        bool ok = false;
        if (data.size() > 3 && data[0] == 'G' && data[1] == 'D' && data[2] == 'R') {
            for (int v = 0; v < 8 && !ok; ++v) ok = tryGdr2(data, v, inputs, fps);
        }
        else ok = parseGdr(data, inputs, fps);
        if (!ok || inputs.empty()) return "Not a .gdr / .gdr.json / .gdr2 macro I can read.";
        if (std::abs(fps - 240.0) > 0.5) return fmt::format("That macro is {} TPS. Only 240 TPS works.", fps);
        sortByFrame(inputs);
        macro = std::move(inputs);
        macroName = macroFileName(path);
        counted = false;
        return "";
    }

    // ---- on-screen text

    void hudText(PlayLayer* pl, std::string const& text) {
        if (!hud) {
            hud = CCLabelBMFont::create("", "bigFont.fnt");
            hud->setAlignment(kCCTextAlignmentLeft);
            hud->setAnchorPoint({ 0.f, 1.f });
            hud->setPosition({ 6.f, CCDirector::get()->getWinSize().height - 6.f });
            hud->setScale(0.35f);
            pl->addChild(hud.data(), 1000);
        }
        hud->setString(text.c_str());
    }

    void showTally(PlayLayer* pl) {
        std::string text = "Frame windows";
        for (auto const& [window, n] : tally) text += fmt::format("\n{}f: {}", window, n);
        hudText(pl, text);
    }

    // ---- input

    void press(GJBaseGameLayer* layer, MacroInput const& in) {
        botInput = true;
        layer->handleButton(in.down, in.button, !in.p2);
        botInput = false;
        held[in.p2][in.button & 3] = in.down;
    }

    void releaseAll(PlayLayer* pl) {
        for (int p = 0; p < 2; ++p)
            for (int b = 1; b < 4; ++b)
                if (held[p][b]) press(pl, { 0, false, b, p == 1 });
    }

    bool holding() const {
        for (auto& p : held) for (bool h : p) if (h) return true;
        return false;
    }

    // restart from a start point using the game's own practice checkpoint loading
    void restart(PlayLayer* pl, size_t index, std::vector<MacroInput> inputs) {
        releaseAll(pl);
        run = std::move(inputs);
        auto const& point = starts[index];
        pl->m_checkpointArray->removeAllObjects();
        if (point.checkpoint) pl->m_checkpointArray->addObject(point.checkpoint.data());
        loading = true;
        pl->resetLevel();
        loading = false;
        if (point.checkpoint) {
            restorePlayer(pl->m_player1, point.p1);
            restorePlayer(pl->m_player2, point.p2);
        }
        next = point.applied;
        frame = point.frame;
        lastSample = -1;
        died = reachedEnd = diverged = false;
    }

    // called before the game processes each physics step
    void tick(GJBaseGameLayer* layer) {
        ++gameCalls;
        int progress = static_cast<int>(layer->m_gameState.m_currentProgress);
        frame = progress / unit;
        CCPoint pos = layer->m_player1->m_position;
        if (progress != lastSample) {
            lastSample = progress;
            auto index = static_cast<size_t>(progress);
            if (mode == FwcMode::Sync) {
                if (path.size() <= index) path.resize(index + 1, pos);
                path[index] = pos;
            }
            else if (mode == FwcMode::Verify && index < path.size()) {
                if (std::abs(pos.x - path[index].x) > 0.05f || std::abs(pos.y - path[index].y) > 0.05f) diverged = true;
            }
        }
        while (next < run.size() && run[next].frame <= frame) {
            auto const& in = run[next];
            if (mode == FwcMode::Sync) {
                marks[next] = (in.p2 ? layer->m_player2 : layer->m_player1)->m_position;
                if (next < 4) debug += fmt::format("  input {} at frame {}: x={:.1f} y={:.1f}\n",
                    next + 1, frame, marks[next].x, marks[next].y);
            }
            if (mode == FwcMode::Replay && windows[next]) {
                ++tally[windows[next]];
                if (auto pl = PlayLayer::get()) showTally(pl);
            }
            press(layer, in);
            ++next;
        }
    }

    void saveDebug() {
        (void)file::writeString(Mod::get()->getSaveDir() / "debug.txt", debug);
    }

    // ---- counting

    void startCounting(PlayLayer* pl) {
        stop(pl);
        maxWindow = setting("max-window");
        wasPractice = pl->m_isPracticeMode;
        pl->togglePracticeMode(true);
        muteGame(FMODAudioEngine::sharedEngine(), true, music, sfx);
        cover = CCLayerColor::create(ccc4(0, 0, 0, 225));
        pl->addChild(cover.data(), 999);
        counted = finalSync = cut = false;
        windows.assign(macro.size(), 0);
        debug = fmt::format("macro: {} ({} inputs)\n", macroName, macro.size());
        for (size_t i = 0; i < macro.size() && i < 10; ++i)
            debug += fmt::format("  {} {}{}\n", macro[i].frame, macro[i].down ? "down" : "up", macro[i].p2 ? " p2" : "");
        startMeasure(pl);
    }

    // run a few frames with no input to see how fast the game's step counter moves
    void startMeasure(PlayLayer* pl) {
        starts.assign(1, StartPoint{});
        mode = FwcMode::Measure;
        stepSamples.clear();
        measureFrames = gameCalls = 0;
        restart(pl, 0, {});
        lastProgress = static_cast<int>(pl->m_gameState.m_currentProgress);
        hudText(pl, "FWC: measuring the game's step counter...");
    }

    void measureStep(PlayLayer* pl) {
        int now = static_cast<int>(pl->m_gameState.m_currentProgress);
        if (now > lastProgress) stepSamples.push_back(now - lastProgress);
        lastProgress = now;
        if (++measureFrames < 12) return;
        std::sort(stepSamples.begin(), stepSamples.end());
        int median = stepSamples.empty() ? 4 : stepSamples[stepSamples.size() / 2];
        int measured = std::max(1, (median + 2) / 4); // each 1/60 s is 4 macro frames
        tries.clear();
        for (int off : { 0, -1, 1, -2, 2, -3, 3 }) tries.push_back({ measured, off });
        for (int other : { 1, 2 }) { // in case the macro's bot numbered frames differently
            if (other == measured) continue;
            for (int off : { 0, -1, 1 }) tries.push_back({ other, off });
        }
        debug += fmt::format("counter moves {} per 1/60 s -> {} per macro frame ({} input steps in 12 frames)\n",
            median, measured, gameCalls);
        trySync = bestSync = 0;
        bestReached = -1;
        startSync(pl);
    }

    // first run: checks the macro survives, records its path and makes checkpoints
    void startSync(PlayLayer* pl) {
        unit = tries[trySync].first;
        offset = tries[trySync].second; // bots number frames slightly differently
        debug += fmt::format("try: {} counter steps per frame, offset {}\n", unit, offset);
        base = macro;
        for (auto& in : base) in.frame = std::max(0, in.frame + offset);
        marks.assign(base.size(), CCPoint{ 0.f, 0.f });
        path.clear();
        starts.assign(1, StartPoint{});
        mode = FwcMode::Sync;
        restart(pl, 0, base);
        hudText(pl, "FWC: syncing macro...");
    }

    void syncStep(PlayLayer* pl) {
        if (!died && !reachedEnd && frame < base.back().frame + 240) {
            // checkpoint now and then, only while nothing is held
            if (!holding() && frame - starts.back().frame >= 60) {
                starts.push_back({ Ref<CheckpointObject>(pl->createCheckpoint()), frame, next,
                    snapshotPlayer(pl->m_player1), snapshotPlayer(pl->m_player2) });
            }
            return;
        }
        int reached = died ? deathFrame - 1 : frame;
        bool complete = !died || next >= run.size();
        if (died) debug += fmt::format("  died at frame {} ({:.1f}%) after {} inputs\n", deathFrame, deathPercent, next);
        else debug += "  survived\n";
        saveDebug();
        if (!complete && !finalSync) {
            if (reached * unit > bestReached) { bestReached = reached * unit; bestSync = trySync; }
            if (++trySync >= static_cast<int>(tries.size())) { trySync = bestSync; finalSync = true; }
            return startSync(pl);
        }
        cut = !complete;
        cutPercent = deathPercent;
        endFrame = reached;
        current = 0;
        nextInput(pl);
    }

    // a timing "works" if you live until the next click (plus a few ticks)
    int horizonFor(size_t i) const {
        int clicks = setting("survive-clicks");
        for (size_t j = i + 1; j < base.size(); ++j) {
            if (base[j].down && base[j].button == 1 && base[j].p2 == base[i].p2 && --clicks == 0)
                return base[j].frame + setting("extra-ticks");
        }
        return base[i].frame + 240;
    }

    void nextInput(PlayLayer* pl) {
        for (; current < base.size(); ++current) {
            auto const& in = base[current];
            int wanted = horizonFor(current);
            if (in.button != 1 || in.frame <= 1 || (cut && wanted > endFrame)) continue;
            horizon = std::min(wanted, endFrame);
            if (horizon > in.frame) break;
        }
        if (current >= base.size()) return finish(pl);
        early = late = retries = 0;
        verify(pl);
    }

    // replay the original timing first, to make sure the checkpoint is faithful
    void verify(PlayLayer* pl) {
        int latest = base[current].frame - maxWindow - 4;
        start = 0;
        if (retries < 3) {
            for (size_t s = starts.size(); s-- > 1;) {
                if (!starts[s].bad && starts[s].frame <= latest) { start = s; break; }
            }
        }
        mode = FwcMode::Verify;
        restart(pl, start, base);
        hudText(pl, fmt::format("FWC: counting {}/{}\nPause > FWC > Stop to cancel", current + 1, base.size()));
    }

    // base with input i moved by `by` ticks; false if that order is impossible
    bool shifted(size_t i, int by, std::vector<MacroInput>& out) const {
        auto same = [&](size_t j) { return base[j].p2 == base[i].p2 && base[j].button == base[i].button; };
        size_t prev = base.size(), after = base.size(), after2 = base.size();
        for (size_t j = i; j-- > 0;)
            if (same(j)) { prev = j; break; }
        for (size_t j = i + 1; j < base.size(); ++j) {
            if (!same(j)) continue;
            if (after == base.size()) after = j;
            else { after2 = j; break; }
        }
        int to = base[i].frame + by;
        if (to < 1 || (prev < base.size() && to <= base[prev].frame)) return false;
        out = base;
        out[i].frame = to;
        if (after < base.size()) {
            if (base[i].down) {
                bool swift = base[after].frame == base[i].frame;
                int release = base[after].frame;
                if (swift || Mod::get()->getSettingValue<bool>("move-release")) release += by;
                // a click moved past its own release drags the release along
                release = std::max(release, swift ? to : to + 1);
                if (after2 < base.size() && release >= base[after2].frame) return false;
                out[after].frame = release;
            }
            else if (to >= base[after].frame) return false;
        }
        sortByFrame(out);
        return true;
    }

    void tryShift(PlayLayer* pl) {
        shift += mode == FwcMode::Early ? -1 : 1;
        std::vector<MacroInput> inputs;
        if (early + late + 1 <= maxWindow && shifted(current, shift, inputs))
            return restart(pl, start, std::move(inputs));
        sideDone(pl);
    }

    void sideDone(PlayLayer* pl) {
        int window = early + late + 1;
        if (mode == FwcMode::Early && window <= maxWindow) {
            mode = FwcMode::Late;
            shift = 0;
            return tryShift(pl);
        }
        if (window <= maxWindow) windows[current] = window;
        ++current;
        nextInput(pl);
    }

    void trialDone(PlayLayer* pl, bool survived) {
        if (mode == FwcMode::Verify) {
            if (survived && (!diverged || start == 0)) {
                mode = FwcMode::Early;
                shift = 0;
                return tryShift(pl);
            }
            if (start == 0) {
                log::warn("Couldn't reproduce the input at tick {}", base[current].frame);
                ++current;
                return nextInput(pl);
            }
            starts[start].bad = true;
            ++retries;
            return verify(pl);
        }
        if (!survived) return sideDone(pl);
        ++(mode == FwcMode::Early ? early : late);
        tryShift(pl);
    }

    // after every simulated 60 FPS frame
    void afterStep(PlayLayer* pl) {
        if (mode == FwcMode::Measure) return measureStep(pl);
        if (mode == FwcMode::Sync) return syncStep(pl);
        if (died && deathFrame <= horizon) trialDone(pl, false);
        else if (died || reachedEnd || frame >= horizon) trialDone(pl, true);
    }

    void finish(PlayLayer* pl) {
        std::string csv = "tick,player,action,window\n";
        int shown = 0;
        for (size_t i = 0; i < windows.size(); ++i) {
            if (!windows[i]) continue;
            ++shown;
            csv += fmt::format("{},{},{},{}\n", base[i].frame, base[i].p2 ? 2 : 1,
                base[i].down ? "click" : "release", windows[i]);
        }
        (void)file::writeString(Mod::get()->getSaveDir() / "last-windows.csv", csv);
        debug += fmt::format("counted {} inputs with a window of {} or less\n", shown, maxWindow);
        saveDebug();
        stop(pl);
        counted = true;
        if (cut) { // don't auto-replay: say what happened and keep it on screen
            pauseLevel(pl);
            FLAlertLayer::create("Macro died", fmt::format(
                "Best try died at {:.1f}% (frame {}).\n{} windows counted before that.\n"
                "Details are in debug.txt, one folder above the macro folder.",
                cutPercent, endFrame + 1, shown), "OK")->show();
            return;
        }
        pending = 2; // go straight to the replay
        Notification::create(fmt::format("Counted {} tight inputs", shown), NotificationIcon::Success)->show();
    }

    // ---- replay with circles

    void startReplay(PlayLayer* pl) {
        if (!counted) return;
        stop(pl);
        wasPractice = pl->m_isPracticeMode;
        pl->togglePracticeMode(true); // so a bot run never counts as a completion
        starts.assign(1, StartPoint{});
        mode = FwcMode::Replay;
        restart(pl, 0, base);
        drawMarkers(pl);
        tally.clear();
        showTally(pl);
    }

    void drawMarkers(PlayLayer* pl) {
        markers = CCNode::create();
        pl->m_objectLayer->addChild(markers.data(), 10000);
        for (size_t i = 0; i < windows.size(); ++i) {
            if (!windows[i]) continue;
            CCPoint at = marks[i];
            ccColor3B color = colorForWindow(windows[i]);
            CCPoint ring[24];
            for (int v = 0; v < 24; ++v) {
                float angle = v * 6.2831853f / 24.f;
                ring[v] = CCPoint{ at.x + std::cos(angle) * 9.f, at.y + std::sin(angle) * 9.f };
            }
            auto line = ccc4FFromccc3B(color);
            auto fill = line;
            fill.a = base[i].down ? 0.45f : 0.f; // filled = click, hollow = release
            auto circle = CCDrawNode::create();
            circle->drawPolygon(ring, 24, fill, 1.2f, line);
            auto number = CCLabelBMFont::create(fmt::format("{}", windows[i]).c_str(), "bigFont.fnt");
            number->setScale(0.35f);
            number->setColor(color);
            number->setPosition({ at.x, at.y + (base[i].down ? 18.f : -18.f) });
            markers->addChild(circle);
            markers->addChild(number);
        }
    }

    // ---- cleanup

    void clearScreen() {
        muteGame(FMODAudioEngine::sharedEngine(), false, music, sfx);
        if (markers) markers->removeFromParent();
        if (cover) cover->removeFromParent();
        if (hud) hud->removeFromParent();
        markers = nullptr;
        cover = nullptr;
        hud = nullptr;
        starts.clear();
    }

    void clearHeld() {
        for (auto& p : held) for (bool& h : p) h = false;
    }

    void stop(PlayLayer* pl) {
        bool active = mode != FwcMode::Idle;
        mode = FwcMode::Idle;
        if (pl && active) {
            releaseAll(pl);
            pl->m_checkpointArray->removeAllObjects();
            pl->togglePracticeMode(wasPractice);
            pl->resetLevel();
        }
        clearScreen();
    }

    void forget() { // leaving the level
        mode = FwcMode::Idle;
        pending = 0;
        counted = false;
        clearScreen();
        clearHeld();
    }

    void externalReset(PlayLayer* pl) {
        if (mode == FwcMode::Replay) {
            releaseAll(pl);
            next = 0;
            tally.clear();
            showTally(pl);
        }
        else {
            stop(pl);
            Notification::create("Counting cancelled", NotificationIcon::Warning)->show();
        }
    }
};

// ============================================================ UI

static CCMenuItemSpriteExtra* fwcButton(CCMenu* menu, CCObject* target, SEL_MenuHandler callback,
    std::string const& text, CCPoint pos) {
    auto sprite = ButtonSprite::create(text.c_str());
    sprite->setScale(std::min(0.65f, 240.f / sprite->getContentSize().width));
    auto button = CCMenuItemSpriteExtra::create(sprite, target, callback);
    button->setPosition(pos);
    menu->addChild(button);
    return button;
}

static CCMenu* fwcMenu(CCNode* layer) {
    auto menu = CCMenu::create();
    menu->setContentSize({ 0.f, 0.f });
    layer->addChildAtPosition(menu, Anchor::Center);
    return menu;
}

static void fwcAlert(std::string const& text) {
    FLAlertLayer::create("Frame Windows", text, "OK")->show();
}

class MacroPopup : public Popup {
protected:
    std::vector<asp::fs::Path> m_files;
    std::function<void()> m_picked;
    CCMenu* m_list = nullptr;
    size_t m_page = 0;

    bool init(std::function<void()> picked) {
        if (!Popup::init(300.f, 240.f)) return false;
        m_picked = std::move(picked);
        this->setTitle("Pick a macro");
        m_files = findMacros();
        m_list = fwcMenu(m_mainLayer);
        if (m_files.empty()) {
            auto hint = CCLabelBMFont::create("No macros found. Tap Macro folder.", "chatFont.fnt");
            m_mainLayer->addChildAtPosition(hint, Anchor::Center);
        }
        if (m_files.size() > 5) {
            fwcButton(fwcMenu(m_mainLayer), this, menu_selector(MacroPopup::onNext), "Next page", { 0.f, -95.f });
        }
        this->fillList();
        return true;
    }

    void fillList() {
        m_list->removeAllChildren();
        for (size_t i = m_page * 5; i < m_files.size() && i < m_page * 5 + 5; ++i) {
            float y = 60.f - static_cast<float>(i % 5) * 31.f;
            fwcButton(m_list, this, menu_selector(MacroPopup::onPick), macroFileName(m_files[i]), { 0.f, y })
                ->setTag(static_cast<int>(i));
        }
    }

    void onNext(CCObject*) {
        m_page = (m_page + 1) * 5 < m_files.size() ? m_page + 1 : 0;
        this->fillList();
    }

    void onPick(CCObject* sender) {
        auto error = Fwc::get().loadMacro(m_files[static_cast<CCNode*>(sender)->getTag()]);
        if (!error.empty()) return fwcAlert(error);
        auto done = m_picked;
        this->onClose(nullptr);
        done();
    }

public:
    static MacroPopup* create(std::function<void()> picked) {
        auto popup = new MacroPopup();
        if (popup->init(std::move(picked))) {
            popup->autorelease();
            return popup;
        }
        delete popup;
        return nullptr;
    }
};

class FwcPopup : public Popup {
protected:
    PauseLayer* m_pause = nullptr;
    CCLabelBMFont* m_info = nullptr;

    bool init(PauseLayer* pause) {
        if (!Popup::init(300.f, 210.f)) return false;
        m_pause = pause;
        this->setTitle("Auto Frame Windows");
        m_info = CCLabelBMFont::create("", "chatFont.fnt");
        m_mainLayer->addChildAtPosition(m_info, Anchor::Center, { 0.f, 48.f });
        auto menu = fwcMenu(m_mainLayer);
        fwcButton(menu, this, menu_selector(FwcPopup::onLoad), "Load macro", { -65.f, 10.f });
        fwcButton(menu, this, menu_selector(FwcPopup::onCount), "Count", { 65.f, 10.f });
        fwcButton(menu, this, menu_selector(FwcPopup::onReplay), "Replay", { -65.f, -30.f });
        fwcButton(menu, this, menu_selector(FwcPopup::onStop), "Stop", { 65.f, -30.f });
        fwcButton(menu, this, menu_selector(FwcPopup::onFolder), "Macro folder", { 0.f, -70.f });
        this->updateInfo();
        return true;
    }

    void updateInfo() {
        auto& fwc = Fwc::get();
        auto text = fwc.macro.empty()
            ? std::string("No macro loaded")
            : fmt::format("{}  ({} inputs)", fwc.macroName, fwc.macro.size());
        m_info->setString(text.c_str());
        m_info->limitLabelWidth(260.f, 0.9f, 0.2f);
    }

    void onLoad(CCObject*) {
        MacroPopup::create([this] { this->updateInfo(); })->show();
    }
    void onCount(CCObject*) { this->resumeWith(1); }
    void onReplay(CCObject*) {
        if (!Fwc::get().counted) return fwcAlert("Press Count first.");
        this->resumeWith(2);
    }
    void onStop(CCObject*) { this->resumeWith(3); }

    // the action itself runs once the game is unpaused
    void resumeWith(int action) {
        if (action == 1 && Fwc::get().macro.empty()) return fwcAlert("Load a macro first.");
        auto pause = m_pause;
        Fwc::get().pending = action;
        this->onClose(nullptr);
        pause->onResume(nullptr);
    }

    void onFolder(CCObject*) {
        auto dir = Mod::get()->getSaveDir() / "macros";
        (void)asp::fs::createDirAll(dir);
        file::openFolder(dir);
        fwcAlert(pathText(dir));
    }

public:
    static FwcPopup* create(PauseLayer* pause) {
        auto popup = new FwcPopup();
        if (popup->init(pause)) {
            popup->autorelease();
            return popup;
        }
        delete popup;
        return nullptr;
    }
};

// ============================================================ hooks

class $modify(FwcPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto size = CCDirector::get()->getWinSize();
        auto menu = CCMenu::create();
        menu->setPosition({ 0.f, 0.f });
        fwcButton(menu, this, menu_selector(FwcPauseLayer::onFrameWindows), "FWC",
            { size.width - 40.f, size.height - 65.f });
        this->addChild(menu, 10);
    }

    void onFrameWindows(CCObject*) {
        FwcPopup::create(this)->show();
    }
};

class $modify(FwcBaseLayer, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        auto& fwc = Fwc::get();
        // the macro owns the controls while it runs
        if (fwc.mode != FwcMode::Idle && !fwc.botInput
            && static_cast<GJBaseGameLayer*>(PlayLayer::get()) == this) return;
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        auto& fwc = Fwc::get();
        if (fwc.mode != FwcMode::Idle && static_cast<GJBaseGameLayer*>(PlayLayer::get()) == this) fwc.tick(this);
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }
};

class $modify(FwcPlayLayer, PlayLayer) {
    void destroyPlayer(PlayerObject* player, GameObject* object) {
        auto& fwc = Fwc::get();
        // the game's own anti-cheat check must go through untouched
        int progress = static_cast<int>(m_gameState.m_currentProgress);
        if (!fwc.analyzing() || fwc.loading || progress <= fwc.unit || isAnticheatObject(this, object))
            return PlayLayer::destroyPlayer(player, object);
        if (!fwc.died) {
            fwc.died = true;
            fwc.deathFrame = progress / fwc.unit;
            fwc.deathPercent = percentOf(this);
        }
    }

    void levelComplete() {
        if (Fwc::get().analyzing()) { Fwc::get().reachedEnd = true; return; }
        PlayLayer::levelComplete();
    }

    void playEndAnimationToPos(CCPoint position) {
        if (Fwc::get().analyzing()) { Fwc::get().reachedEnd = true; return; }
        PlayLayer::playEndAnimationToPos(position);
    }

    void storeCheckpoint(CheckpointObject* checkpoint) {
        if (Fwc::get().mode != FwcMode::Idle) return; // no auto-checkpoints mid-macro
        PlayLayer::storeCheckpoint(checkpoint);
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        auto& fwc = Fwc::get();
        if (!fwc.loading && fwc.mode != FwcMode::Idle) fwc.externalReset(this);
    }

    void setupHasCompleted() { // a different level just loaded
        Fwc::get().forget();
        PlayLayer::setupHasCompleted();
    }

    void onQuit() {
        Fwc::get().forget();
        PlayLayer::onQuit();
    }
};

class $modify(FwcScheduler, CCScheduler) {
    void update(float dt) {
        auto& fwc = Fwc::get();
        auto pl = PlayLayer::get();
        if (!pl || pl->m_isPaused) return CCScheduler::update(dt);
        if (int action = std::exchange(fwc.pending, 0)) {
            if (action == 1) fwc.startCounting(pl);
            else if (action == 2) fwc.startReplay(pl);
            else fwc.stop(pl);
        }
        if (!fwc.analyzing()) return CCScheduler::update(dt);
        // fast-forward: many ordinary 60 FPS frames for each frame you see
        auto begin = std::chrono::steady_clock::now();
        do {
            CCScheduler::update(1.f / 60.f);
            if (PlayLayer::get() != pl) return;
            fwc.afterStep(pl);
        } while (fwc.analyzing() && !pl->m_isPaused
            && std::chrono::steady_clock::now() - begin < std::chrono::milliseconds(25));
    }
};
