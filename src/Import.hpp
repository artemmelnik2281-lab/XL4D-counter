#pragma once
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include "Core.hpp"

// Reads macros of other bots. xdBot saves GDReplayFormat files:
// .gdr (MessagePack), .gdr.json (JSON) and the newer binary .gdr2
namespace fwc {

struct Value {
    double number = 0;
    std::string text;
    std::vector<Value> items;
    std::vector<std::pair<std::string, Value>> fields;

    Value const* find(char const* key) const {
        for (auto const& [k, v] : fields)
            if (k == key) return &v;
        return nullptr;
    }
};

struct Reader {
    std::string const& d;
    size_t p = 0;
    bool ok = true;
    int depth = 0;

    uint8_t byte() {
        if (p >= d.size()) { ok = false; return 0; }
        return static_cast<uint8_t>(d[p++]);
    }
    uint64_t big(int bytes) {
        uint64_t v = 0;
        while (bytes--) v = (v << 8) | byte();
        return v;
    }
    std::string str(uint64_t n) {
        if (n > d.size() - p) { ok = false; return ""; }
        auto s = d.substr(p, n);
        p += n;
        return s;
    }
    uint64_t varint() {
        uint64_t v = 0;
        for (int shift = 0; shift < 70 && ok; shift += 7) {
            uint8_t b = byte();
            if (shift < 64) v |= uint64_t(b & 0x7f) << shift;
            if (!(b & 0x80)) break;
        }
        return v;
    }

    // ----- MessagePack -----
    void pack(Value& out) {
        if (!ok || ++depth > 32) { ok = false; return; }
        uint8_t t = byte();
        auto array = [&](uint64_t n) {
            for (uint64_t i = 0; i < n && ok; ++i) {
                out.items.emplace_back();
                pack(out.items.back());
            }
        };
        auto map = [&](uint64_t n) {
            for (uint64_t i = 0; i < n && ok; ++i) {
                Value key, value;
                pack(key);
                pack(value);
                out.fields.emplace_back(std::move(key.text), std::move(value));
            }
        };
        if (t < 0x80) out.number = t;
        else if (t < 0x90) map(t & 15);
        else if (t < 0xa0) array(t & 15);
        else if (t < 0xc0) out.text = str(t & 31);
        else if (t >= 0xe0) out.number = static_cast<int8_t>(t);
        else switch (t) {
            case 0xc0: break;
            case 0xc2: out.number = 0; break;
            case 0xc3: out.number = 1; break;
            case 0xc4: case 0xd9: out.text = str(big(1)); break;
            case 0xc5: case 0xda: out.text = str(big(2)); break;
            case 0xc6: case 0xdb: out.text = str(big(4)); break;
            case 0xca: { uint32_t v = uint32_t(big(4)); float f; std::memcpy(&f, &v, 4); out.number = f; break; }
            case 0xcb: { uint64_t v = big(8); std::memcpy(&out.number, &v, 8); break; }
            case 0xcc: out.number = double(big(1)); break;
            case 0xcd: out.number = double(big(2)); break;
            case 0xce: out.number = double(big(4)); break;
            case 0xcf: out.number = double(big(8)); break;
            case 0xd0: out.number = double(static_cast<int8_t>(big(1))); break;
            case 0xd1: out.number = double(static_cast<int16_t>(big(2))); break;
            case 0xd2: out.number = double(static_cast<int32_t>(big(4))); break;
            case 0xd3: out.number = double(static_cast<int64_t>(big(8))); break;
            case 0xdc: array(big(2)); break;
            case 0xdd: array(big(4)); break;
            case 0xde: map(big(2)); break;
            case 0xdf: map(big(4)); break;
            default: ok = false;
        }
        --depth;
    }

    // ----- JSON -----
    void space() {
        while (p < d.size() && (d[p] == ' ' || d[p] == '\n' || d[p] == '\r' || d[p] == '\t')) ++p;
    }
    bool eat(char c) {
        space();
        if (p < d.size() && d[p] == c) { ++p; return true; }
        return false;
    }
    std::string quoted() {
        std::string s;
        if (!eat('"')) { ok = false; return s; }
        while (p < d.size() && d[p] != '"') {
            if (d[p] == '\\' && p + 1 < d.size()) ++p;
            s += d[p++];
        }
        if (!eat('"')) ok = false;
        return s;
    }
    void json(Value& out) {
        if (!ok || ++depth > 32) { ok = false; return; }
        space();
        if (eat('{')) {
            if (!eat('}')) {
                do {
                    auto key = quoted();
                    if (!eat(':')) ok = false;
                    Value value;
                    json(value);
                    out.fields.emplace_back(std::move(key), std::move(value));
                } while (ok && eat(','));
                if (!eat('}')) ok = false;
            }
        } else if (eat('[')) {
            if (!eat(']')) {
                do {
                    out.items.emplace_back();
                    json(out.items.back());
                } while (ok && eat(','));
                if (!eat(']')) ok = false;
            }
        } else if (p < d.size() && d[p] == '"') {
            out.text = quoted();
        } else if (d.compare(p, 4, "true") == 0) {
            out.number = 1; p += 4;
        } else if (d.compare(p, 5, "false") == 0) {
            p += 5;
        } else if (d.compare(p, 4, "null") == 0) {
            p += 4;
        } else {
            char const* start = d.c_str() + p;
            char* end = nullptr;
            out.number = std::strtod(start, &end);
            if (end == start) ok = false;
            p += size_t(end - start);
        }
        --depth;
    }
};

struct RawInput { double frame; int button; bool player2, down; };

// xdBot "frame fixes": player positions saved next to the inputs
inline void readFixes(Value const& root, std::vector<Fix>& out) {
    auto list = root.find("frameFixes");
    if (!list) return;
    for (auto const& item : list->items) {
        auto frame = item.find("frame");
        if (!frame || !(frame->number >= 0 && frame->number < 1e8)) continue;
        for (int player = 0; player < 2; ++player) {
            std::string prefix = player ? "player2" : "player1";
            Value const* x = nullptr;
            Value const* y = nullptr;
            Value const* r = nullptr;
            if (auto p = item.find(player ? "p2" : "p1")) {
                x = p->find("x");
                y = p->find("y");
                r = p->find("r");
            }
            if (!x) x = item.find((prefix + "X").c_str());
            if (!y) y = item.find((prefix + "Y").c_str());
            if (!x || !y || x->number == 0 || y->number == 0) continue;
            out.push_back({int(frame->number), player, float(x->number), float(y->number), r ? float(r->number) : 0.f});
        }
    }
}

inline bool readGdr1(std::string const& data, std::vector<RawInput>& out, double& framerate, std::vector<Fix>& fixes) {
    Value root;
    Reader r{data};
    r.space();
    if (r.p < data.size() && data[r.p] == '{') r.json(root);
    else { r.p = 0; r.pack(root); }
    auto inputs = root.find("inputs");
    if (!r.ok || !inputs) return false;
    readFixes(root, fixes);
    if (auto f = root.find("framerate")) framerate = f->number;
    for (auto const& item : inputs->items) {
        auto frame = item.find("frame");
        auto down = item.find("down");
        if (!frame || !down) continue;
        auto button = item.find("btn");
        auto second = item.find("2p");
        out.push_back({frame->number, button ? int(button->number) : 1, second && second->number != 0, down->number != 0});
    }
    return true;
}

inline bool readGdr2(std::string const& data, std::vector<RawInput>& out, double& framerate) {
    Reader r{data};
    r.p = 3; // "GDR"
    auto text = [&] { return r.str(r.varint()); };
    r.varint();                                   // format version
    bool extensions = !text().empty();            // tag of the input extension
    text(); text();                               // author, description
    r.big(4);                                     // duration
    r.varint();                                   // game version
    uint64_t bits = r.big(8);
    std::memcpy(&framerate, &bits, 8);
    r.varint(); r.varint(); r.varint();           // seed, coins, ldm
    bool platformer = r.varint() != 0;
    text(); r.varint();                           // bot name, version
    r.varint(); text();                           // level id, name
    r.str(r.varint());                            // replay extension
    for (uint64_t i = 0, deaths = r.varint(); i < deaths && r.ok; ++i) r.varint();
    r.varint();                                   // number of inputs
    uint64_t first = r.varint();                  // inputs of player 1, player 2 follows
    uint64_t frame = 0;
    while (r.ok && r.p < data.size()) {
        uint64_t packed = r.varint();
        frame += platformer ? packed >> 3 : packed >> 1;
        int button = platformer ? int((packed >> 1) & 3) : 1;
        out.push_back({double(frame), button, first == 0, (packed & 1) != 0});
        if (extensions) r.str(r.varint());
        if (first > 0 && --first == 0) frame = 0;
    }
    return r.ok;
}

// frameShift corrects how the other bot numbers its frames
inline bool importReplay(std::string const& data, Macro& macro, int frameShift = -1) {
    std::vector<RawInput> raw;
    double framerate = 240;
    std::vector<Fix> fixes;
    bool ok = data.rfind("GDR", 0) == 0 ? readGdr2(data, raw, framerate) : readGdr1(data, raw, framerate, fixes);
    if (!ok || raw.empty() || !(framerate > 1 && framerate < 100000)) return false;

    macro = {};
    for (auto const& in : raw) {
        double step = std::round(in.frame * 240.0 / framerate) + frameShift;
        if (!(step < 1e8) || in.button < 1 || in.button > 3) continue;
        macro.inputs.push_back({step > 0 ? int(step) : 0, in.button, !in.player2, in.down});
    }
    if (macro.inputs.empty()) return false;
    std::stable_sort(macro.inputs.begin(), macro.inputs.end(), [](auto const& a, auto const& b) { return a.step < b.step; });
    for (auto fix : fixes) {
        double step = std::round(fix.step * 240.0 / framerate) + frameShift;
        if (step >= 0 && step < 1e8) {
            fix.step = int(step);
            macro.fixes.push_back(fix);
        }
    }
    std::stable_sort(macro.fixes.begin(), macro.fixes.end(), [](auto const& a, auto const& b) { return a.step < b.step; });
    macro.reach = macro.inputs.back().step + 240;
    macro.imported = true;
    return true;
}

}
