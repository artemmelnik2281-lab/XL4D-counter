#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/utils/file.hpp>
#include <chrono>
#include <map>
#include "Core.hpp"
#include "Import.hpp"

using namespace geode::prelude;

namespace {

enum class Mode { Idle, Record, Play, Analyze };

// what the game does not restore exactly from a practice checkpoint
struct PlayerState {
    CCPoint position;
    double yVelocity = 0, xVelocity = 0, fallSpeed = 0;
    float rotation = 0, rotationSpeed = 0;
    bool onGround = false, valid = false;

    static PlayerState of(PlayerObject* p) {
        if (!p) return {};
        return {p->m_position, p->m_yVelocity, p->m_platformerXVelocity, p->m_fallSpeed,
                p->getRotation(), p->m_rotationSpeed, p->m_isOnGround, true};
    }
    void apply(PlayerObject* p) const {
        if (!p || !valid) return;
        p->m_position = position;
        p->setPosition(position);
        p->m_yVelocity = yVelocity;
        p->m_platformerXVelocity = xVelocity;
        p->m_fallSpeed = fallSpeed;
        p->setRotation(rotation);
        p->m_rotationSpeed = rotationSpeed;
        p->m_isOnGround = onGround;
    }
};

struct Saved {
    int step = 0;
    PlayerState player1, player2;
};

constexpr uint64_t SEED = 1; // same random triggers in every attempt

struct Bot {
    fwc::Fix sample[2] = {{-1, 0, 0, 0, 0}, {-1, 1, 0, 0, 0}}; // players at the start of the step
    size_t fix = 0;            // next position fix
    bool clickBetween = false; // the player's own "click between steps" setting
    Mode mode = Mode::Idle;
    fwc::Macro saved;       // the macro of the current level
    fwc::Macro take;        // the attempt being recorded
    int takeBest = 0;       // longest attempt of this recording session
    fwc::Analyzer analyzer;
    int step = 0;           // physics steps since the start of the attempt
    size_t cursor = 0;      // next input to replay
    size_t marked = 0;      // next saved input to draw on the path
    bool injecting = false;
    bool safe = false;      // the bot played in this attempt: do not save progress
    bool died = false, completed = false, trialReady = false, loadedCheckpoint = false;
    int deathStep = 0;
    bool deathFlying = false;
    std::map<CheckpointObject*, Saved> checkpoints;
} g;

int setting(char const* key) { return static_cast<int>(Mod::get()->getSettingValue<int64_t>(key)); }
constexpr float SPEEDS[] = {0.1f, 0.25f, 0.5f, 0.75f, 1.f, 1.25f, 1.5f, 2.f, 3.f};

float speed() {
    return std::clamp(static_cast<float>(Mod::get()->getSavedValue<double>("speed", 1.0)), 0.1f, 3.f);
}

bool soundsOn() { return Mod::get()->getSavedValue<bool>("sounds", true); }

// 1 frame has its own sound, 2 and more share one with a pitch that depends on the window
void playWindowSound(fwc::Input const& in) {
    // releases that do not matter would only add noise
    if (in.window < 1 || (!in.down && in.more) || !soundsOn()) return;
    bool single = in.window <= 1 && !in.more;
    float pitch = single || (in.more && in.window < 15) ? 1.f : fwc::orbPitch(in.window);
    auto file = Mod::get()->getResourcesDir() / (single ? "frame1.wav" : "frame2.wav");
    FMODAudioEngine::sharedEngine()->playEffect(string::pathToString(file), pitch, 0.f, 1.f);
}

// the design colour chosen in the settings, and darker shades of it for the backgrounds
ccColor3B theme() { return Mod::get()->getSettingValue<ccColor3B>("theme"); }
ccColor4F shade(float k, float alpha = 1.f) {
    auto c = theme();
    return {c.r / 255.f * k, c.g / 255.f * k, c.b / 255.f * k, alpha};
}

bool overlayOn() { return Mod::get()->getSavedValue<bool>("overlay", true); }

// geode/mods/fwcounter/macros in the game's save folder
std::filesystem::path macroDir() {
    auto dir = dirs::getModsSaveDir() / "fwcounter" / "macros";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

std::filesystem::path macroPath(GJGameLevel* level) {
    std::string name = std::to_string(level->m_levelID.value());
    if (level->m_levelID.value() <= 0) {
        name = "local-";
        for (unsigned char c : std::string(level->m_levelName.c_str())) name += std::isalnum(c) ? char(c) : '_';
    }
    return macroDir() / (name + ".fwc");
}

void writeMacro() {
    auto pl = PlayLayer::get();
    if (!pl) return;
    auto path = macroPath(pl->m_level);
    auto res = file::writeString(path, g.saved.save());
    if (res.isErr()) log::warn("cannot save macro: {}", res.unwrapErr());
}

// In practice mode only a path that ends at a checkpoint (or the finish) is kept,
// a normal attempt is kept if it is the longest one.
void commitTake(bool keep = false) {
    if (g.mode != Mode::Record || g.take.inputs.empty()) return;
    auto pl = PlayLayer::get();
    if (!keep && ((pl && pl->m_isPracticeMode) || g.step < g.takeBest)) return;
    g.takeBest = g.step;
    g.saved = g.take;
    g.saved.reach = g.step;
    writeMacro();
}

void press(GJBaseGameLayer* layer, bool down, int button, bool player1) {
    g.injecting = true;
    layer->handleButton(down, button, player1);
    g.injecting = false;
}

bool clickFixOn() { return Mod::get()->getSavedValue<bool>("click-fix", true); }

fwc::Fix sampleOf(PlayerObject* p, int player) {
    return {g.step, player, p->m_position.x, p->m_position.y, p->getRotation(), p->m_yVelocity,
            p->m_platformerXVelocity, true};
}

// Corrects a small drift right before a click. A click is a corner of the wave trail
// anyway, so nothing bends in the middle of a line.
void applyFixes(PlayerObject* p1, PlayerObject* p2) {
    bool analyzing = g.mode == Mode::Analyze;
    int shift = analyzing ? g.analyzer.shift() : 0;
    int limit = analyzing ? g.analyzer.fixLimit() : 1 << 30;
    auto const& fixes = g.saved.fixes;
    auto const& inputs = g.saved.inputs;
    while (g.fix < fixes.size() && fixes[g.fix].step + shift < g.step) ++g.fix;
    for (; g.fix < fixes.size() && fixes[g.fix].step + shift == g.step; ++g.fix) {
        auto const& f = fixes[g.fix];
        auto p = f.player ? p2 : p1;
        if (!p || p->m_isDead || g.step > limit || !clickFixOn()) continue;
        // macros of other bots may store every frame: use only the frames with a click
        if (!analyzing && std::none_of(inputs.begin(), inputs.end(), [](fwc::Input const& i) { return i.step == g.step; }))
            continue;
        float dx = f.x - p->m_position.x, dy = f.y - p->m_position.y;
        if (dx * dx + dy * dy > 20.f * 20.f) continue; // too far off to be a drift
        p->m_position = ccp(f.x, f.y);
        p->setPosition(p->m_position);
        if (f.velocity) p->m_yVelocity = f.yVelocity;
    }
}

std::vector<fwc::Input> const& playing() {
    return g.mode == Mode::Analyze ? g.analyzer.inputs() : g.saved.inputs;
}

std::string windowText(fwc::Input const& i) {
    if (i.window < 0) return "?";
    return fmt::format("{}{}f", i.window, i.more ? "+" : "");
}

constexpr ccColor3B BIN_COLORS[fwc::BINS] = {
    {245, 245, 245}, {160, 140, 255}, {80, 165, 255}, {70, 220, 240}, {95, 230, 120},
    {255, 235, 80}, {255, 175, 60}, {255, 105, 60}, {255, 80, 130},
};

ccColor3B windowColor(fwc::Input const& i) {
    int bin = fwc::binOf(i);
    return bin < 0 ? ccColor3B{190, 190, 190} : BIN_COLORS[bin];
}

// ---------- a hollow ring at every input ----------

class Trail : public CCNode {
    CCDrawNode* m_draw = nullptr;
    int m_marks = 0;
    float m_lastX = -1000.f;
    int m_row = 0;

    // rings are split into pieces so old ones can be thrown away
    void newChunk() {
        m_draw = CCDrawNode::create();
        this->addChild(m_draw);
        m_marks = 0;
        if (this->getChildrenCount() > 4)
            static_cast<CCNode*>(this->getChildren()->objectAtIndex(0))->removeFromParent();
    }

public:
    static Trail* create() {
        auto ret = new Trail();
        ret->init();
        ret->autorelease();
        ret->newChunk();
        return ret;
    }

    void clear() {
        this->removeAllChildren();
        m_lastX = -1000.f;
        newChunk();
    }

    void mark(CCPoint pos, fwc::Input const& in) {
        if (++m_marks > 60) newChunk();
        pos = ccp(pos.x - 6.f, pos.y - 7.f);
        auto c = windowColor(in);
        // a "0" as big as the former ring
        auto zero = CCLabelBMFont::create("0", "bigFont.fnt");
        float height = static_cast<CCNode*>(zero->getChildren()->objectAtIndex(0))->getContentSize().height;
        zero->setScale(20.f / height);
        zero->setColor(c);
        zero->setPosition(pos);
        m_draw->addChild(zero);
        if (in.window < 0) return;
        // close clicks would hide each other's numbers, so they take turns in three rows
        m_row = std::fabs(pos.x - m_lastX) < 32.f ? (m_row + 1) % 3 : 0;
        m_lastX = pos.x;
        auto text = fmt::format("{}{}", in.window, in.more ? "+" : "");
        auto label = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
        label->setScale(.5f);
        label->setColor(c);
        label->setPosition({pos.x, pos.y + 21.f + m_row * 15.f});
        m_draw->addChild(label, 1);
    }
};

Trail* trail() {
    auto pl = PlayLayer::get();
    if (!pl || !pl->m_objectLayer) return nullptr;
    return static_cast<Trail*>(pl->m_objectLayer->getChildByID("trail"_spr));
}

// ---------- overlay ----------

class Overlay : public CCNode {
    CCLabelBMFont* m_bins[fwc::BINS] = {};
    CCLabelBMFont* m_ms = nullptr;
    CCLabelBMFont* m_hz = nullptr;
    CCLabelBMFont* m_top = nullptr;
    CCLabelBMFont* m_name = nullptr;
    CCLabelBMFont* m_bottom = nullptr;
    CCLabelBMFont* m_mode = nullptr;
    CCNode* m_panel = nullptr;
    CCDrawNode* m_bar = nullptr;
    ccColor3B m_panelColor = {0, 0, 0};
    CCLabelBMFont* m_percent = nullptr;
    CCLabelBMFont* m_detail = nullptr;

    void makePanel(CCSize size) {
        m_panelColor = theme();
        m_panel = CCNode::create();
        m_panel->setPosition({size.width / 2, size.height / 2});
        this->addChild(m_panel);
        auto box = [&](ccColor4F color, float w, float h, CCPoint pos) {
            auto node = CCDrawNode::create();
            CCPoint corners[4] = {{0, 0}, {w, 0}, {w, h}, {0, h}};
            node->drawPolygon(corners, 4, color, 0.f, color);
            node->setPosition(pos);
            m_panel->addChild(node);
            return node;
        };
        float barW = size.width * .7f;
        box(shade(.1f, .96f), size.width, size.height, {-size.width / 2, -size.height / 2});
        box(shade(.3f), barW, 22, {-barW / 2, -30});
        m_bar = box(shade(1.f), barW, 22, {-barW / 2, -30});
        auto text = [&](char const* font, float scale, float y) {
            auto l = CCLabelBMFont::create("", font);
            l->setScale(scale);
            l->setPosition({0, y});
            m_panel->addChild(l);
            return l;
        };
        auto title = text("bigFont.fnt", 1.f, 80);
        title->setString("ANALYSIS");
        title->setColor(theme());
        m_percent = text("bigFont.fnt", 1.2f, 30);
        m_detail = text("chatFont.fnt", .9f, -55);
    }

    CCLabelBMFont* make(char const* font, float scale, CCPoint pos, CCPoint anchor) {
        auto l = CCLabelBMFont::create("", font);
        l->setScale(scale);
        l->setAnchorPoint(anchor);
        l->setPosition(pos);
        this->addChild(l);
        return l;
    }

public:
    static Overlay* create() {
        auto ret = new Overlay();
        ret->init();
        ret->autorelease();
        ret->setup();
        return ret;
    }

    void setup() {
        auto size = CCDirector::get()->getWinSize();
        float y = size.height - 16;
        for (int i = 0; i < fwc::BINS; ++i, y -= 12.f) {
            m_bins[i] = make("bigFont.fnt", .32f, {6, y}, {0, .5f});
            m_bins[i]->setColor(BIN_COLORS[i]);
        }
        m_ms = make("bigFont.fnt", .32f, {6, y - 2}, {0, .5f});
        m_hz = make("bigFont.fnt", .32f, {6, y - 14}, {0, .5f});
        m_top = make("bigFont.fnt", .42f, {size.width / 2, size.height - 10}, {.5f, .5f});
        m_name = make("chatFont.fnt", .45f, {size.width / 2, size.height - 23}, {.5f, .5f});
        m_name->setString("XL4D Counter");
        m_name->setOpacity(130);
        m_bottom = make("bigFont.fnt", .36f, {6, 6}, {0, 0});
        m_mode = make("chatFont.fnt", .55f, {size.width - 40, size.height - 10}, {1, .5f});
        this->setZOrder(1000);
        makePanel(size);
    }

    void refresh() {
        // the analysis panel is shown even when the counter is turned off
        bool analyzing = g.mode == Mode::Analyze;
        bool counter = g.mode == Mode::Play && overlayOn();
        auto pl = PlayLayer::get();
        // nothing is shown until a macro is played (recording only has a small mark)
        this->setVisible(analyzing || counter || g.mode == Mode::Record);
        auto color = theme();
        if (color.r != m_panelColor.r || color.g != m_panelColor.g || color.b != m_panelColor.b) {
            m_panel->removeFromParent();
            makePanel(CCDirector::get()->getWinSize());
        }
        m_panel->setVisible(analyzing);
        for (auto label : m_bins) label->setVisible(counter);
        for (auto label : {m_ms, m_hz, m_top, m_name, m_bottom}) label->setVisible(counter);
        m_mode->setVisible(!analyzing);
        if (!pl) return;
        if (analyzing) {
            float done = g.analyzer.progress();
            m_percent->setString(fmt::format("{:.1f}%", done * 100.f).c_str());
            m_bar->setScaleX(done);
            auto detail = g.analyzer.baseline() ? std::string("checking the macro...")
                                                : fmt::format("input {} of {}", std::min(g.analyzer.index() + 1, g.analyzer.count()), g.analyzer.count());
            m_detail->setString((detail + "   (pause or Back to stop)").c_str());
        }

        std::string mode;
        if (g.mode == Mode::Record) mode = fmt::format("REC {}", g.take.inputs.size());
        if (g.mode == Mode::Play && fwc::statsOf(g.saved.inputs, 1).measured == 0) mode = "not analyzed: XL4D > Analyze";
        if (speed() != 1.f && g.mode != Mode::Analyze) mode += fmt::format("  x{:g}", speed());
        m_mode->setString(mode.c_str());

        auto const& inputs = g.saved.inputs;
        bool numbers = g.mode != Mode::Analyze;
        auto counts = fwc::binsUpTo(inputs, g.step);
        for (int i = 0; i < fwc::BINS; ++i)
            m_bins[i]->setString(numbers ? fmt::format("{}: {}", fwc::binName(i), counts[i]).c_str() : "");

        // window of the last counted input in milliseconds and as a tap rate
        fwc::Input const* last = nullptr;
        for (auto const& in : inputs) {
            if (in.step > g.step) break;
            if (fwc::binOf(in) >= 0) last = &in;
        }
        if (numbers && last) {
            float ms = last->window * 1000.f / 240.f;
            auto plus = last->more ? "+" : "";
            m_ms->setString(fmt::format("{:.2f}ms{}", ms, plus).c_str());
            m_hz->setString(fmt::format("{:.0f}hz{}", 1000.f / ms, plus).c_str());
        } else {
            m_ms->setString("");
            m_hz->setString("");
        }

        float percent = pl->getCurrentPercent();
        m_top->setString(g.mode == Mode::Analyze ? "" : fmt::format("{:.4f}%", percent).c_str());
        m_bottom->setString(g.mode == Mode::Analyze
                                ? ""
                                : fmt::format("{:.2f}%\n{:.2f}", percent, g.step / 240.f).c_str());
    }
};

Overlay* overlay() {
    auto pl = PlayLayer::get();
    if (!pl) return nullptr;
    return static_cast<Overlay*>(pl->getChildByID("overlay"_spr));
}

// ---------- analysis ----------

void startMode(Mode mode);

void quietAudio() {
    auto audio = FMODAudioEngine::sharedEngine();
    audio->stopAllMusic(true);
    audio->stopAllEffects();
}

void finishAnalysis(bool complete) {
    // an analysis that measured nothing must not wipe the windows found before
    if (!g.analyzer.baseline() && fwc::statsOf(g.analyzer.results(), 1).measured > 0) {
        for (auto& f : g.saved.fixes) f.step = std::max(0, f.step + g.analyzer.shift());
        g.saved.inputs = g.analyzer.results();
        g.saved.imported = false;
        writeMacro();
    }
    auto st = fwc::statsOf(g.saved.inputs, setting("tight"));
    int reach = g.analyzer.reach(), recorded = g.saved.reach;
    startMode(Mode::Idle);
    std::string text = fmt::format("Measured <cy>{}</c> of {} inputs.\nTight: <cr>{}</c>, smallest window: <cr>{}f</c>.",
                                   st.measured, g.saved.inputs.size(), st.tight, st.smallest);
    if (reach + 24 < recorded)
        text += fmt::format("\n<co>The replay died at {:.1f}s of {:.1f}s (desync).</c>", reach / 240.f, recorded / 240.f);
    if (!complete) text += "\nStopped early.";
    FLAlertLayer::create("Frame Windows", text, "OK")->show();
}

void startMode(Mode mode) {
    auto pl = PlayLayer::get();
    if (!pl) return;
    commitTake(pl->m_isPracticeMode);
    g.mode = mode;
    g.trialReady = false;
    g.take = {};
    // the level is not drawn while it is analysed: every frame goes into the simulation
    if (pl->m_objectLayer) pl->m_objectLayer->setVisible(mode != Mode::Analyze);
    if (mode == Mode::Record) g.takeBest = 0;
    if (mode == Mode::Play || mode == Mode::Analyze) g.safe = true;
    if (mode == Mode::Play || mode == Mode::Analyze)
        if (pl->m_isPracticeMode) pl->togglePracticeMode(false);
    if (mode == Mode::Analyze) {
        g.analyzer.start(g.saved, setting("horizon"), setting("max-offset"));
        quietAudio();
    } else {
        pl->resetLevelFromStart();
    }
}

}

$on_mod(Loaded) {
    // move macros saved by older versions into the new folder
    std::error_code ec;
    auto target = macroDir();
    auto old = Mod::get()->getSaveDir() / "macros";
    std::vector<std::filesystem::path> files;
    for (auto const& entry : std::filesystem::directory_iterator(old, ec)) files.push_back(entry.path());
    for (auto const& file : files)
        if (!std::filesystem::exists(target / file.filename(), ec))
            std::filesystem::rename(file, target / file.filename(), ec);
}

class $modify(GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        bool inLevel = static_cast<GJBaseGameLayer*>(PlayLayer::get()) == this;
        bool bot = g.mode == Mode::Play || g.mode == Mode::Analyze;
        if (inLevel && bot && !g.injecting) return; // the player's taps are ignored while the bot plays
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
        if (inLevel && g.mode == Mode::Record) {
            g.take.inputs.push_back({g.step, button, isPlayer1, down});
            auto& fixes = g.take.fixes;
            while (!fixes.empty() && fixes.back().step > g.step) fixes.pop_back(); // retried after a checkpoint
            int index = isPlayer1 ? 0 : 1;
            auto clicked = isPlayer1 ? m_player1 : m_player2;
            bool have = std::any_of(fixes.rbegin(), fixes.rend(), [&](fwc::Fix const& f) { return f.step == g.step && f.player == index; });
            if (!have && clicked && !clicked->m_isDead)
                fixes.push_back(g.sample[index].step == g.step ? g.sample[index] : sampleOf(clicked, index));
            auto player = isPlayer1 ? m_player1 : m_player2;
            if (auto t = trail(); t && player && overlayOn()) t->mark(player->getPosition(), g.take.inputs.back());
        }
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        if (static_cast<GJBaseGameLayer*>(PlayLayer::get()) != this || isHalfTick)
            return GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);

        if (g.mode == Mode::Record) {
            if (m_player1) g.sample[0] = sampleOf(m_player1, 0);
            if (m_player2) g.sample[1] = sampleOf(m_player2, 1);
        }
        if (g.mode == Mode::Play || g.mode == Mode::Analyze) {
            applyFixes(m_player1, m_gameState.m_isDualMode ? m_player2 : nullptr);
            auto const& list = playing();
            while (g.cursor < list.size() && list[g.cursor].step <= g.step) {
                auto const& in = list[g.cursor++];
                press(this, in.down, in.button, in.player1);
            }
        }
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
        // rings and sounds for measured inputs of the saved macro
        if (g.mode == Mode::Play) {
            while (g.marked < g.saved.inputs.size() && g.saved.inputs[g.marked].step <= g.step) {
                auto const& in = g.saved.inputs[g.marked++];
                auto player = in.player1 ? m_player1 : m_player2;
                if (!player || player->m_isDead || in.step != g.step) continue;
                playWindowSound(in);
                if (auto t = trail(); t && overlayOn() && (in.down || !in.more)) t->mark(player->getPosition(), in);
            }
        }
        ++g.step;
    }

    void update(float dt) {
        auto pl = PlayLayer::get();
        if (static_cast<GJBaseGameLayer*>(pl) != this) return GJBaseGameLayer::update(dt);

        // half steps would put inputs between the steps the macro knows about
        m_clickBetweenSteps = g.mode == Mode::Idle && g.clickBetween;

        if (g.mode != Mode::Analyze) {
            GJBaseGameLayer::update(dt);
            if (auto o = overlay()) o->refresh();
            return;
        }

        // run as many attempts as fit into one screen frame
        using clock = std::chrono::steady_clock;
        auto until = clock::now() + std::chrono::milliseconds(80);
        while (g.mode == Mode::Analyze && clock::now() < until) {
            if (g.analyzer.done()) {
                finishAnalysis(true);
                break;
            }
            if (!g.trialReady) {
                pl->resetLevel();
                quietAudio();
                g.trialReady = true;
            }
            int before = g.step;
            GJBaseGameLayer::update(1.f / 60.f);

            int target = g.analyzer.target();
            bool failed = g.died && g.deathStep < target;
            bool passed = !failed && (g.completed || g.step >= target);
            if (failed || passed) {
                g.analyzer.report(passed, failed ? g.deathStep : g.step, failed && g.deathFlying);
                g.trialReady = false;
            } else if (g.step == before) {
                break; // the level is not moving yet, continue next frame
            }
        }
        if (auto o = overlay()) o->refresh();
    }
};

class $modify(FWCPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
        g.mode = Mode::Idle;
        g.step = 0;
        g.cursor = 0;
        g.safe = false;
        g.take = {};
        g.saved = {};
        g.checkpoints.clear();
        if (!PlayLayer::init(level, useReplay, dontCreateObjects)) return false;
        g.clickBetween = m_clickBetweenSteps;
        auto text = file::readString(macroPath(level));
        if (text.isOk()) g.saved = fwc::Macro::load(text.unwrap());
        if (m_objectLayer) {
            auto t = Trail::create();
            t->setID("trail"_spr);
            m_objectLayer->addChild(t, 10000);
        }
        auto o = Overlay::create();
        o->setID("overlay"_spr);
        o->setVisible(false);
        this->addChild(o, 1000);
        return true;
    }

    void resetLevel() {
        commitTake();
        size_t old = g.take.inputs.size();
        g.step = 0;
        g.died = g.completed = g.loadedCheckpoint = false;
        bool test = m_isTestMode;
        if (g.safe) m_isTestMode = true; // the attempt being left may be a bot attempt

        PlayLayer::resetLevel(); // may load a practice checkpoint and change g.step
        m_isTestMode = test;
        if (g.mode != Mode::Idle) {
            m_randomSeed = SEED;
            GameToolbox::fast_srand(SEED);
        }
        if (g.mode == Mode::Idle || g.mode == Mode::Record) g.safe = false;

        // drop recorded inputs that are now in the future, keep the ones made during the reset
        auto& in = g.take.inputs;
        old = std::min(old, in.size());
        in.erase(std::remove_if(in.begin(), in.begin() + old,
                                [](fwc::Input const& i) { return !g.loadedCheckpoint || i.step >= g.step; }),
                 in.begin() + old);
        size_t kept = 0;
        while (kept < in.size() && in[kept].step < g.step) ++kept;
        for (size_t k = kept; k < in.size(); ++k) in[k].step = g.step; // made during the reset

        // a button still held at the checkpoint must not stay held forever in the macro
        if (g.mode == Mode::Record && g.loadedCheckpoint) {
            std::map<std::pair<int, bool>, bool> held;
            for (size_t k = 0; k < kept; ++k) held[{in[k].button, in[k].player1}] = in[k].down;
            for (auto const& [key, down] : held)
                if (down) in.insert(in.begin() + kept++, {g.step, key.first, key.second, false});
        }

        g.cursor = 0;
        g.fix = 0;
        g.sample[0].step = g.sample[1].step = -1;
        // position fixes made after the point where the attempt restarts are gone
        while (!g.take.fixes.empty() && g.take.fixes.back().step >= g.step && (g.loadedCheckpoint || g.step == 0))
            g.take.fixes.pop_back();
        g.marked = 0;
        while (g.marked < g.saved.inputs.size() && g.saved.inputs[g.marked].step < g.step) ++g.marked;
        if (g.mode != Mode::Analyze)
            if (auto t = trail()) t->clear();
        if (g.mode == Mode::Play || g.mode == Mode::Analyze) {
            auto const& list = playing();
            while (g.cursor < list.size() && list[g.cursor].step < g.step) ++g.cursor;
            press(this, false, 1, true);
            press(this, false, 1, false);
        }
    }

    void storeCheckpoint(CheckpointObject* checkpoint) {
        if (checkpoint) g.checkpoints[checkpoint] = {g.step, PlayerState::of(m_player1), PlayerState::of(m_player2)};
        PlayLayer::storeCheckpoint(checkpoint);
        commitTake(true); // the way up to a checkpoint is a good one
    }

    void loadFromCheckpoint(CheckpointObject* checkpoint) {
        PlayLayer::loadFromCheckpoint(checkpoint);
        auto it = g.checkpoints.find(checkpoint);
        if (it != g.checkpoints.end()) {
            g.step = it->second.step;
            it->second.player1.apply(m_player1);
            it->second.player2.apply(m_player2);
            g.loadedCheckpoint = true;
        }
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (object == m_anticheatSpike) return PlayLayer::destroyPlayer(player, object);
        if (g.mode == Mode::Analyze) {
            // no death effect: just note where this attempt failed
            if (!g.died) {
                g.died = true;
                g.deathStep = g.step;
                g.deathFlying = player && (player->m_isShip || player->m_isBird || player->m_isDart || player->m_isSwing);
            }
            return;
        }
        bool test = m_isTestMode;
        if (g.safe) m_isTestMode = true;
        PlayLayer::destroyPlayer(player, object);
        m_isTestMode = test;
        if (player && player->m_isDead) commitTake();
    }

    void playEndAnimationToPos(CCPoint position) {
        if (g.mode == Mode::Analyze) {
            g.completed = true;
            return;
        }
        PlayLayer::playEndAnimationToPos(position);
    }

    void playPlatformerEndAnimationToPos(CCPoint position, bool instant) {
        if (g.mode == Mode::Analyze) {
            g.completed = true;
            return;
        }
        PlayLayer::playPlatformerEndAnimationToPos(position, instant);
    }

    void levelComplete() {
        if (g.mode == Mode::Analyze) {
            g.completed = true;
            return;
        }
        commitTake(true);
        bool test = m_isTestMode;
        if (g.safe) m_isTestMode = true;
        PlayLayer::levelComplete();
        m_isTestMode = test;
    }

    void onQuit() {
        commitTake();
        g.mode = Mode::Idle;
        g.checkpoints.clear();
        if (g.safe) m_isTestMode = true;
        PlayLayer::onQuit();
    }
};

// ---------- speedhack ----------

class $modify(CCScheduler) {
    void update(float dt) {
        auto pl = PlayLayer::get();
        bool active = pl && !pl->m_isPaused && g.mode != Mode::Analyze;
        float factor = active ? speed() : 1.f;
        if (factor != 1.f) g.safe = true; // a slowed or sped up attempt does not save progress

        static float pitch = 1.f;
        if (factor != 1.f || pitch != 1.f) {
            auto audio = FMODAudioEngine::sharedEngine();
            if (audio && audio->m_backgroundMusicChannel) audio->m_backgroundMusicChannel->setPitch(factor);
            pitch = factor;
        }
        CCScheduler::update(dt * factor);
    }
};

// ---------- macro files ----------

std::string utf8(std::filesystem::path const& path) {
    return string::pathToString(path);
}

bool readMacroFile(std::filesystem::path const& path, fwc::Macro& out) {
    std::error_code ec;
    if (std::filesystem::file_size(path, ec) > 20'000'000 || ec) return false;
    auto data = file::readBinary(path);
    if (data.isErr()) return false;
    auto bytes = data.unwrap();
    std::string text(bytes.begin(), bytes.end());
    if (text.rfind("FWC", 0) == 0) {
        out = fwc::Macro::load(text);
        return !out.inputs.empty();
    }
    return fwc::importReplay(text, out);
}

std::vector<std::filesystem::path> macroFiles() {
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    for (auto const& entry : std::filesystem::directory_iterator(macroDir(), ec)) {
        auto ext = string::toLower(utf8(entry.path().extension()));
        if (entry.is_regular_file(ec) && ext != ".txt") files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());
    return files;
}

bool useMacro(std::filesystem::path const& path) {
    fwc::Macro macro;
    if (!readMacroFile(path, macro)) {
        FLAlertLayer::create("XL4D", "This file is not a supported macro.\n(.gdr, .gdr.json, .gdr2, .fwc)", "OK")->show();
        return false;
    }
    commitTake();
    g.mode = Mode::Idle;
    g.take = {};
    g.saved = macro;
    g.marked = 0;
    writeMacro();
    Notification::create(fmt::format("Loaded {} inputs", g.saved.inputs.size()), NotificationIcon::Success)->show();
    return true;
}

class MacroList : public Popup {
    static constexpr int PER_PAGE = 5;
    std::vector<std::filesystem::path> m_files;
    CCMenu* m_list = nullptr;
    CCLabelBMFont* m_pageText = nullptr;
    int m_page = 0;

    bool setup() {
        if (!Popup::init(340.f, 260.f)) return false;
        this->setTitle("Macros");
        m_files = macroFiles();
        m_list = CCMenu::create();
        m_list->setPosition({0, 0});
        m_mainLayer->addChild(m_list);
        m_pageText = CCLabelBMFont::create("", "chatFont.fnt");
        m_pageText->setScale(.6f);
        m_pageText->setPosition({170, 40});
        m_mainLayer->addChild(m_pageText);

        auto where = CCLabelBMFont::create(utf8(macroDir()).c_str(), "chatFont.fnt");
        where->setPosition({170, 16});
        where->limitLabelWidth(320.f, .5f, .15f);
        where->setOpacity(160);
        m_mainLayer->addChild(where);
        fill();
        return true;
    }

    void button(CCNode* sprite, CCPoint pos, SEL_MenuHandler handler, int tag) {
        auto item = CCMenuItemSpriteExtra::create(sprite, this, handler);
        item->setPosition(pos);
        item->setTag(tag);
        m_list->addChild(item);
    }

    void fill() {
        m_list->removeAllChildren();
        int pages = std::max(1, (static_cast<int>(m_files.size()) + PER_PAGE - 1) / PER_PAGE);
        m_page = (m_page + pages) % pages;
        float y = 205;
        for (int i = m_page * PER_PAGE; i < static_cast<int>(m_files.size()) && i < (m_page + 1) * PER_PAGE; ++i, y -= 33) {
            auto name = utf8(m_files[i].filename());
            if (name.size() > 30) name = name.substr(0, 28) + "..";
            auto sprite = ButtonSprite::create(name.c_str());
            sprite->setScale(.6f);
            button(sprite, {170, y}, menu_selector(MacroList::onPick), i);
        }
        if (pages > 1) {
            for (int dir : {-1, 1}) {
                auto sprite = ButtonSprite::create(dir < 0 ? "<" : ">");
                sprite->setScale(.6f);
                button(sprite, {170.f + dir * 70.f, 40}, menu_selector(MacroList::onPage), dir + 1);
            }
        }
        m_pageText->setString(m_files.empty() ? "No macros yet" : fmt::format("{}/{}", m_page + 1, pages).c_str());
    }

    void onPage(CCObject* sender) {
        m_page += static_cast<CCNode*>(sender)->getTag() - 1;
        fill();
    }

    void onPick(CCObject* sender) {
        auto path = m_files[static_cast<CCNode*>(sender)->getTag()];
        if (useMacro(path)) this->onClose(nullptr);
    }

public:
    static MacroList* create() {
        auto ret = new MacroList();
        if (ret->setup()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

// ---------- menu ----------

class FWCPopup : public Popup {
    PauseLayer* m_pause = nullptr;
    async::TaskHolder<file::PickResult> m_picker;
    CCLabelBMFont* m_speed = nullptr;

    CCNode* m_root = nullptr;
    CCNode* m_content = nullptr;
    CCMenu* m_tiles = nullptr;
    // size of the window in layout units, and the margin left below and above the layout
    float m_width = 420.f;
    float m_height = 280.f;
    float m_offset = 0.f;

    void stepSpeed(int dir) {
        int n = std::size(SPEEDS), i = 0;
        for (int k = 1; k < n; ++k)
            if (std::fabs(SPEEDS[k] - speed()) < std::fabs(SPEEDS[i] - speed())) i = k;
        Mod::get()->setSavedValue<double>("speed", SPEEDS[std::clamp(i + dir, 0, n - 1)]);
        rebuild();
    }
    void onSlower(CCObject*) { stepSpeed(-1); }
    void onFaster(CCObject*) { stepSpeed(1); }

    static CCDrawNode* rect(float w, float h, ccColor4F color) {
        auto node = CCDrawNode::create();
        CCPoint corners[4] = {{0, 0}, {w, 0}, {w, h}, {0, h}};
        node->drawPolygon(corners, 4, color, 0.f, color);
        return node;
    }

    ccColor3B m_used = {0, 0, 0}; // the colour the menu was built with

    // redraw when the colour was changed in the settings opened above the menu
    void watchColor(float) {
        auto c = theme();
        if (c.r != m_used.r || c.g != m_used.g || c.b != m_used.b) build();
    }

    void box(CCPoint pos, float w, float h, ccColor4F color) {
        auto node = rect(w, h, color);
        node->setPosition(pos);
        m_content->addChild(node);
    }

    CCLabelBMFont* text(CCNode* parent, std::string const& value, char const* font, float scale, CCPoint pos,
                        float anchorX = 0.f, float maxWidth = 0.f) {
        auto label = CCLabelBMFont::create(value.c_str(), font);
        label->setScale(scale);
        label->setAnchorPoint({anchorX, .5f});
        label->setPosition(pos);
        if (maxWidth > 0) label->limitLabelWidth(maxWidth, scale, .1f);
        parent->addChild(label);
        return label;
    }

    // a card with a title and a hint under it; an empty hint makes a small centred button
    void tile(char const* title, char const* hint, CCPoint pos, float w, float h, SEL_MenuHandler handler,
              bool active = false) {
        auto node = CCNode::create();
        node->setContentSize({w, h});
        node->addChild(rect(w, h, shade(active ? .65f : .22f)));
        node->addChild(rect(3, h, shade(1.f)));
        if (*hint) {
            text(node, title, "bigFont.fnt", .36f, {9, h - 13}, 0.f, w - 16);
            auto sub = text(node, hint, "chatFont.fnt", .45f, {9, 10}, 0.f, w - 16);
            sub->setOpacity(150);
        } else {
            text(node, title, "bigFont.fnt", .3f, {w / 2, h / 2 + 1}, .5f, w - 8);
        }
        auto item = CCMenuItemSpriteExtra::create(node, this, handler);
        item->setPosition({pos.x + w / 2, pos.y + h / 2});
        m_tiles->addChild(item);
    }

    void build() {
        m_used = theme();
        m_content->removeAllChildren();
        m_tiles->removeAllChildren();
        auto const& inputs = g.saved.inputs;
        int counted = 0, windows[10] = {};
        for (auto const& in : inputs) {
            int bin = fwc::binOf(in);
            if (bin < 0) continue;
            ++counted;
            ++windows[std::min(in.window, 9)];
        }

        float const W = m_width;
        float const chartW = std::clamp(W * .32f, 122.f, 190.f);
        float const chartX = W - 14 - chartW;
        float const tileW = (chartX - 5 - 14 - 5) / 2;
        float const second = 14 + tileW + 5;

        box({0, -m_offset}, W, m_height, shade(.09f, .98f));
        text(m_content, "XL4D COUNTER", "bigFont.fnt", .6f, {14, 261}, 0.f, W / 2 - 20)->setColor(theme());
        box({14, 233}, W - 28, 2, shade(1.f));
        text(m_content, "any level length | 240 FPS", "chatFont.fnt", .5f, {14, 244})->setOpacity(150);
        auto pl = PlayLayer::get();
        std::string name = pl ? std::string(pl->m_level->m_levelName.c_str()) : "";
        text(m_content, name, "bigFont.fnt", .35f, {W - 46, 261}, 1.f, W / 2 - 60);
        text(m_content, fmt::format("{} clicks", inputs.size()), "chatFont.fnt", .5f, {W - 46, 244}, 1.f)->setOpacity(150);

        tile("RECORD", "play it from the start", {14, 188}, tileW, 40, menu_selector(FWCPopup::onRecord), g.mode == Mode::Record);
        tile("ANALYZE", "measures every click", {second, 188}, tileW, 40, menu_selector(FWCPopup::onAnalyze));
        tile("PLAYBACK", "counter, marks, sounds", {14, 145}, tileW, 40, menu_selector(FWCPopup::onPlay), g.mode == Mode::Play);
        tile("STOP", "turn the bot off", {second, 145}, tileW, 40, menu_selector(FWCPopup::onStop));
        tile("MY MACROS", "load a saved one", {14, 102}, tileW, 40, menu_selector(FWCPopup::onList));
        tile("IMPORT", "macros of xdBot", {second, 102}, tileW, 40, menu_selector(FWCPopup::onImport));
        tile("EXPORT", "list of frame windows", {14, 59}, tileW, 40, menu_selector(FWCPopup::onExport));
        tile("SETTINGS", "search range and more", {second, 59}, tileW, 40, menu_selector(FWCPopup::onSettings));

        // frame window chart
        box({chartX, 59}, chartW, 169, shade(.22f));
        text(m_content, "FRAME WINDOWS", "bigFont.fnt", .27f, {chartX + 8, 217});
        int const values[7] = {windows[1], windows[2], windows[3], windows[4], windows[5] + windows[6],
                               windows[7] + windows[8], windows[9]};
        char const* const names[7] = {"1", "2", "3", "4", "5-6", "7-8", "9+"};
        ccColor4F const colors[7] = {{1.f, .31f, .51f, 1.f}, {1.f, .41f, .24f, 1.f}, {1.f, .69f, .24f, 1.f},
                                     {1.f, .92f, .31f, 1.f}, {.37f, .90f, .47f, 1.f}, {.27f, .86f, .94f, 1.f},
                                     {.63f, .55f, 1.f, 1.f}};
        int top = 1;
        for (int value : values) top = std::max(top, value);
        for (int i = 0; i < 7; ++i) {
            float y = 194 - i * 21;
            text(m_content, names[i], "bigFont.fnt", .26f, {chartX + 26, y}, 1.f);
            box({chartX + 31, y - 3}, chartW - 60, 6, shade(.4f));
            if (values[i]) box({chartX + 31, y - 3}, std::max(2.f, (chartW - 60) * values[i] / top), 6, colors[i]);
            text(m_content, std::to_string(values[i]), "bigFont.fnt", .26f, {chartX + chartW - 5, y}, 1.f, 22);
        }

        box({14, 36}, W - 28, 18, shade(.3f));
        auto status = inputs.empty() ? std::string("No macro yet: press RECORD and play")
                                     : fmt::format("{} of {} clicks counted", counted, inputs.size());
        text(m_content, status, "chatFont.fnt", .55f, {W / 2, 45}, .5f);

        auto onOff = [](char const* what, bool on) { return fmt::format("{}: {}", what, on ? "on" : "off"); };
        float const k = (W - 28) / 392;
        auto x = [k](float design) { return 14 + (design - 14) * k; };
        tile(onOff("Overlay", overlayOn()).c_str(), "", {x(14), 9}, 82 * k, 21, menu_selector(FWCPopup::onOverlay));
        tile(onOff("Sounds", soundsOn()).c_str(), "", {x(100), 9}, 82 * k, 21, menu_selector(FWCPopup::onSounds));
        tile(onOff("Click fix", clickFixOn()).c_str(), "", {x(186), 9}, 92 * k, 21, menu_selector(FWCPopup::onClickFix));
        tile("-", "", {x(284), 9}, 30 * k, 21, menu_selector(FWCPopup::onSlower));
        text(m_content, fmt::format("x{:g}", speed()), "bigFont.fnt", .35f, {x(345), 20}, .5f);
        tile("+", "", {x(376), 9}, 30 * k, 21, menu_selector(FWCPopup::onFaster));
    }

    // rebuilt on the next frame, after the pressed button is done with its animation
    void rebuild() {
        Ref<FWCPopup> self = this;
        queueInMainThread([self] { self->build(); });
    }

    bool setup(PauseLayer* pause) {
        auto size = CCDirector::get()->getWinSize();
        if (!Popup::init(size.width, size.height)) return false;
        float scale = std::min(size.width / 420.f, size.height / 280.f);
        m_width = size.width / scale;
        m_height = size.height / scale;
        m_offset = (m_height - 280.f) / 2;
        m_pause = pause;
        if (m_bgSprite) m_bgSprite->setVisible(false);
        m_root = CCNode::create();
        m_root->setScale(scale);
        m_root->setPosition({0, m_offset * scale});
        m_mainLayer->addChild(m_root, 1);
        m_content = CCNode::create();
        m_root->addChild(m_content, 1);
        m_tiles = CCMenu::create();
        m_tiles->setPosition({0, 0});
        m_root->addChild(m_tiles, 2);
        if (m_closeBtn) {
            m_closeBtn->setPosition(m_buttonMenu->convertToNodeSpace(m_root->convertToWorldSpace({m_width - 22, 254})));
            m_buttonMenu->setZOrder(3);
        }
        build();
        this->schedule(schedule_selector(FWCPopup::watchColor), .2f);
        return true;
    }

    void leaveTo(Mode mode) {
        Ref<PauseLayer> pause = m_pause;
        this->onClose(nullptr);
        // continue the level only after this window is completely gone
        queueInMainThread([pause, mode] {
            pause->onResume(nullptr);
            startMode(mode);
        });
    }

    bool needMacro() {
        if (!g.saved.inputs.empty()) return false;
        FLAlertLayer::create("XL4D", "Record a macro on this level first.", "OK")->show();
        return true;
    }

    void onList(CCObject*) {
        if (auto list = MacroList::create()) {
            this->onClose(nullptr);
            list->show();
        }
    }
    void onImport(CCObject*) {
        m_picker.spawn(file::pick(file::PickMode::OpenFile, {}), [](file::PickResult result) {
            if (result.isErr() || !result.unwrap().has_value()) return;
            auto source = std::move(result).unwrap().value();
            fwc::Macro check;
            if (!readMacroFile(source, check)) {
                FLAlertLayer::create("XL4D", "This file is not a supported macro.\n(.gdr, .gdr.json, .gdr2, .fwc)", "OK")->show();
                return;
            }
            // keep a copy in the macros folder, do not overwrite older files
            auto name = source.filename();
            auto target = macroDir() / name;
            std::error_code ec;
            for (int n = 2; std::filesystem::exists(target, ec) && n < 1000; ++n)
                target = macroDir() / (std::to_string(n) + "-" + utf8(name));
            std::filesystem::copy_file(source, target, ec);
            if (ec) {
                FLAlertLayer::create("XL4D", "Could not copy the file.", "OK")->show();
                return;
            }
            if (PlayLayer::get()) useMacro(target);
        });
    }
    void onRecord(CCObject*) { leaveTo(Mode::Record); }
    void onPlay(CCObject*) { if (!needMacro()) leaveTo(Mode::Play); }
    void onAnalyze(CCObject*) { if (!needMacro()) leaveTo(Mode::Analyze); }
    void onStop(CCObject*) {
        if (g.mode == Mode::Analyze) {
            Ref<PauseLayer> pause = m_pause;
            this->onClose(nullptr);
            queueInMainThread([pause] {
                pause->onResume(nullptr);
                finishAnalysis(false);
            });
        } else {
            leaveTo(Mode::Idle);
        }
    }
    void onSettings(CCObject*) { openSettingsPopup(Mod::get()); }
    void onClickFix(CCObject*) {
        Mod::get()->setSavedValue<bool>("click-fix", !clickFixOn());
        rebuild();
    }
    void onSounds(CCObject*) {
        Mod::get()->setSavedValue<bool>("sounds", !soundsOn());
        rebuild();
    }
    void onOverlay(CCObject*) {
        Mod::get()->setSavedValue<bool>("overlay", !overlayOn());
        if (auto t = trail()) t->setVisible(overlayOn());
        if (auto o = overlay()) o->refresh();
        rebuild();
    }
    void onExport(CCObject*) {
        if (needMacro()) return;
        std::string text = "time_s\tstep\taction\tbutton\tplayer\twindow\n";
        for (auto const& i : g.saved.inputs)
            text += fmt::format("{:.3f}\t{}\t{}\t{}\t{}\t{}\n", i.step / 240.f, i.step, i.down ? "press" : "release",
                                i.button, i.player1 ? 1 : 2, windowText(i));
        auto path = macroPath(PlayLayer::get()->m_level);
        path.replace_extension(".txt");
        auto res = file::writeString(path, text);
        FLAlertLayer::create("XL4D", res.isOk() ? fmt::format("Saved to\n{}", path.filename().string()) : "Could not save", "OK")->show();
    }

public:
    static FWCPopup* create(PauseLayer* pause) {
        auto ret = new FWCPopup();
        if (ret->setup(pause)) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

class $modify(FWCPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto menu = this->getChildByID("right-button-menu");
        if (!menu) return;
        auto sprite = ButtonSprite::create("XL4D");
        sprite->setScale(.6f);
        auto button = CCMenuItemSpriteExtra::create(sprite, this, menu_selector(FWCPauseLayer::onFWC));
        button->setID("fwc-button"_spr);
        menu->addChild(button);
        menu->updateLayout();
    }

    void onFWC(CCObject*) {
        if (auto popup = FWCPopup::create(this)) popup->show();
    }
};
