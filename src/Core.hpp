#pragma once
#include <algorithm>
#include <array>
#include <map>
#include <sstream>
#include <string>
#include <vector>

// Pure logic without Geode, so it can be tested on its own.
namespace fwc {

struct Input {
    int step;       // physics step (240 per second) the input is applied on
    int button;     // 1 jump, 2 left, 3 right
    bool player1;
    bool down;
    int window = -1;    // successful frames, -1 = not analysed
    bool more = false;  // the search stopped early: the window is at least this big
};

// where a player was at the start of a physics step: the replay is put back there
struct Fix {
    int step;
    int player;          // 0 or 1
    float x, y, rotation;
    double yVelocity = 0, xVelocity = 0;
    bool velocity = false; // macros of other bots may have positions only
};

struct Macro {
    int reach = 0;  // last step of the recorded attempt
    bool imported = false; // made by another bot, the frame offset is not confirmed yet
    std::vector<Input> inputs;
    std::vector<Fix> fixes; // sorted by step

    std::string save() const {
        std::ostringstream out;
        out << (imported ? "FWC2 " : "FWC1 ") << reach << '\n';
        for (auto const& i : inputs)
            out << i.step << ' ' << i.button << ' ' << i.player1 << ' ' << i.down << ' ' << i.window << ' ' << i.more << '\n';
        if (!fixes.empty()) {
            out << "FIX\n";
            out.precision(17);
            for (auto const& f : fixes)
                out << f.step << ' ' << f.player << ' ' << f.x << ' ' << f.y << ' ' << f.rotation << ' '
                    << f.yVelocity << ' ' << f.xVelocity << ' ' << f.velocity << '\n';
        }
        return out.str();
    }
    static Macro load(std::string const& text) {
        std::istringstream in(text);
        std::string magic;
        Macro m;
        if (!(in >> magic >> m.reach) || (magic != "FWC1" && magic != "FWC2")) return {};
        m.imported = magic == "FWC2";
        Input i{};
        while (in >> i.step >> i.button >> i.player1 >> i.down >> i.window >> i.more) m.inputs.push_back(i);
        in.clear(); // the inputs end where the next word is not a number
        std::string section;
        if (in >> section && section == "FIX") {
            Fix f{};
            while (in >> f.step >> f.player >> f.x >> f.y >> f.rotation >> f.yVelocity >> f.xVelocity >> f.velocity)
                m.fixes.push_back(f);
        }
        std::stable_sort(m.inputs.begin(), m.inputs.end(), [](auto const& a, auto const& b) { return a.step < b.step; });
        return m;
    }
};

// Replays the macro again and again, moving one input at a time.
//   1. baseline: the unchanged macro, to see how far it survives
//   2. for every input, earlier and then later: offsets 1, 2, 3, 4, then the limit of
//      the search, and a halving search between the last pass and the first fail
//   3. in ship, UFO, wave and swing a moved input changes the path for good, so before
//      an offset counts as failed the following inputs are adjusted like a player would
//   4. a very small window is confirmed by replaying the unchanged input
class Analyzer {
public:
    void start(Macro const& macro, int horizon, int maxOffset) {
        m_base = macro.inputs;
        for (auto& i : m_base) { i.window = -1; i.more = false; }
        m_horizon = horizon;
        m_max = maxOffset;
        m_index = 0;
        m_baseline = true;
        m_reach = macro.reach;
        m_done = m_base.empty();
        m_check = false;
        m_imported = macro.imported;
        m_try = 0;
        m_bestReach = -1;
        m_shift = m_bestShift = 0;
        m_trial = m_base;
        m_target = m_base.empty() ? 0 : std::max(macro.reach, m_base.back().step + 1);
    }

    bool done() const { return m_done; }
    bool baseline() const { return m_baseline; }
    size_t index() const { return m_index; }
    size_t count() const { return m_base.size(); }
    int reach() const { return m_reach; }
    std::vector<Input> const& inputs() const { return m_trial; } // what to replay now
    int target() const { return m_target; }                      // survive until this step
    std::vector<Input> const& results() const { return m_base; }
    float progress() const {
        if (m_done) return 1.f;
        return m_baseline || m_base.empty() ? 0.f : float(m_index) / float(m_base.size());
    }

    // position fixes are applied up to this step: after the moved input the game runs on its own
    int fixLimit() const {
        if (m_done || m_baseline) return 1 << 30;
        int step = m_base[m_index].step;
        return std::min(step, step + m_offset);
    }
    // by how many steps the whole macro was moved
    int shift() const { return m_baseline ? m_shift : m_bestShift; }

    // survived: reached target() or finished the level. step: where it ended.
    // flying: the player was a ship, UFO, wave or swing when it died.
    void report(bool survived, int step, bool flying = false) {
        if (m_done) return;
        if (m_baseline) {
            int reached = survived ? m_target : step - m_shift;
            if (reached > m_bestReach) { m_bestReach = reached; m_bestShift = m_shift; }
            // an imported macro may be a frame or two off, find the offset that lives longest
            static constexpr int SHIFTS[] = {0, -1, 1, -2, 2};
            if (m_imported && !survived && ++m_try < 5) {
                m_shift = SHIFTS[m_try];
                m_trial = shifted(m_shift);
                return;
            }
            m_baseline = false;
            m_base = shifted(m_bestShift);
            m_reach = m_bestReach + (survived ? 0 : m_bestShift);
            beginInput();
            return;
        }
        if (m_check) {
            m_check = false;
            // if the unchanged input dies too, the small window was not caused by this input
            return commit(survived);
        }
        if (!survived && flying) {
            // far enough behind the next input: whatever happens later is correctable
            if (step >= m_short) survived = true;
            // the death came late enough for the following inputs to prevent it: try that
            else if (step > m_repairFrom && retry()) return;
        }
        int tried = std::abs(m_offset);
        (survived ? m_good : m_bad) = tried;
        if (!m_bad) {
            if (m_good < m_limit) return probe(m_good < 4 ? m_good + 1 : m_limit);
            m_limited = true; // never saw a fail on this side
            return endSide();
        }
        if (m_bad - m_good > 1) return probe((m_good + m_bad) / 2);
        endSide();
    }

private:
    std::vector<Input> shifted(int by) const {
        auto copy = m_base;
        for (auto& i : copy) i.step = std::max(0, i.step + by);
        return copy;
    }

    // how the following inputs of the same button follow the moved one,
    // as multiples of its offset: the next one, the one after, all the others
    static constexpr int VARIANTS = 6;
    static constexpr int PLANS[VARIANTS][2] = {
        {0, 0},  // only the input itself
        {1, 0},  // same hold length
        {2, 0},  // hold longer or shorter to get back on the path
        {1, 1},  // the whole tap pattern moved
        {1, 2},
        {-1, 0},
    };

    // builds m_trial for an offset, false if that would put inputs out of order
    bool arrange(int offset, int variant) {
        auto const& in = m_base[m_index];
        if (in.step + offset < 0) return false;
        m_trial = m_base;
        m_trial[m_index].step = in.step + offset;
        m_lastMoved = std::max(in.step, in.step + offset);
        m_repairFrom = 1 << 30;
        int partner = 0, previous = -1;
        for (size_t k = 0; k < m_base.size(); ++k) {
            auto const& other = m_base[k];
            if (other.button != in.button || other.player1 != in.player1) continue;
            if (k > m_index) {
                int which = partner++;
                int by = which < 2 ? PLANS[variant][which] * offset : 0;
                m_trial[k].step = other.step + by;
                if (by) m_lastMoved = std::max(m_lastMoved, m_trial[k].step);
                // could a later variant still change anything before the death?
                if (which == 0) m_repairFrom = std::min(other.step, other.step - 2 * std::abs(offset));
            }
            if (m_trial[k].step <= previous) return false;
            previous = m_trial[k].step;
        }
        return true;
    }

    bool allowed(int offset) {
        if (std::abs(offset) > m_max) return false;
        for (int v = 0; v < VARIANTS; ++v)
            if (arrange(offset, v)) return true;
        return false;
    }

    bool prepare(int offset, int variant = 0) {
        while (variant < VARIANTS && !arrange(offset, variant)) ++variant;
        if (variant >= VARIANTS) return false;
        m_offset = offset;
        m_variant = variant;
        std::stable_sort(m_trial.begin(), m_trial.end(), [](auto const& a, auto const& b) { return a.step < b.step; });
        // judge shortly after the following input, so one input is measured at a time
        auto const& in = m_base[m_index];
        int after = std::max(in.step, in.step + offset);
        for (auto const& other : m_base)
            if (other.step > in.step) { after = std::max(after, other.step); break; }
        int end = std::max(m_reach - 1, in.step + 1);
        m_short = std::min(std::max(after + std::min(m_horizon, 60), m_lastMoved + 30), end);
        m_target = variant ? m_short : std::min(after + m_horizon, end);
        return true;
    }

    bool retry() { return m_offset && prepare(m_offset, m_variant + 1); }

    void beginInput() {
        // inputs at or after the death of the baseline cannot be measured
        if (m_index >= m_base.size() || m_base[m_index].step + 1 >= m_reach) {
            m_done = true;
            return;
        }
        m_low = m_high = 0;
        m_limited = false;
        startSide(-1);
    }

    void startSide(int direction) {
        m_direction = direction;
        m_good = m_bad = m_limit = 0;
        while (allowed(direction * (m_limit + 1))) ++m_limit;
        if (m_limit) return probe(1);
        m_limited = true;
        endSide();
    }

    void probe(int distance) { prepare(m_direction * distance); }

    void endSide() {
        if (m_direction < 0) {
            m_low = -m_good;
            return startSide(1);
        }
        m_high = m_good;
        if (m_high - m_low + 1 <= 3) {
            m_check = true;
            prepare(0);
            return;
        }
        commit(true);
    }

    void commit(bool valid) {
        if (valid) {
            auto& in = m_base[m_index];
            in.window = m_high - m_low + 1;
            in.more = m_limited;
        }
        ++m_index;
        beginInput();
    }

    std::vector<Input> m_base, m_trial;
    size_t m_index = 0;
    int m_offset = 0, m_low = 0, m_high = 0, m_target = 0;
    int m_horizon = 120, m_max = 12, m_reach = 0;
    bool m_baseline = true, m_done = true, m_limited = false, m_imported = false;
    bool m_check = false;
    int m_direction = -1, m_good = 0, m_bad = 0, m_limit = 0;
    int m_variant = 0, m_short = 0, m_lastMoved = 0, m_repairFrom = 0;
    int m_try = 0, m_shift = 0, m_bestShift = 0, m_bestReach = -1;
};

struct Stats {
    std::map<int, int> histogram; // exact window -> inputs
    int measured = 0, tight = 0, smallest = 0;
};

inline Stats statsOf(std::vector<Input> const& inputs, int tightLimit) {
    Stats s;
    for (auto const& i : inputs) {
        if (i.window < 0) continue;
        ++s.measured;
        if (i.more) continue;
        ++s.histogram[i.window];
        if (i.window <= tightLimit) ++s.tight;
        if (!s.smallest || i.window < s.smallest) s.smallest = i.window;
    }
    return s;
}

// tight inputs during the second (240 steps) before `step`
inline int tightPerSecond(std::vector<Input> const& inputs, int step, int tightLimit) {
    int n = 0;
    for (auto const& i : inputs)
        if (i.step <= step && i.step > step - 240 && i.window >= 0 && !i.more && i.window <= tightLimit) ++n;
    return n;
}

// pitch of the orb sound: 8-14 frames as recorded, higher for 15+, lower with every frame below 8
inline float orbPitch(int window) {
    if (window >= 15) return 1.12f;
    if (window >= 8) return 1.f;
    return 1.f - (8 - std::max(window, 2)) * 0.05f; // 7 -> 0.95, 6 -> 0.90 ... 2 -> 0.70
}

// groups of the on-screen counter, from wide to tight
inline constexpr int BINS = 9;

inline char const* binName(int bin) {
    static char const* const names[BINS] = {"10+", "8-10", "6-8", "5-6", "4-5", "3-4", "2-3", "1-2", "0-1"};
    return names[bin];
}

// which group an input belongs to, -1 if unknown (not measured, or only a small lower bound)
inline int binOf(Input const& i) {
    if (i.window < 1) return -1;
    if (i.window > 10) return 0;
    if (i.more) return -1;
    if (i.window >= 9) return 1;
    if (i.window >= 7) return 2;
    return 9 - i.window; // 6 -> 3 ... 1 -> 8
}

inline std::array<int, BINS> binsUpTo(std::vector<Input> const& inputs, int step) {
    std::array<int, BINS> counts{};
    for (auto const& i : inputs)
        if (i.step <= step && binOf(i) >= 0) ++counts[binOf(i)];
    return counts;
}

}
