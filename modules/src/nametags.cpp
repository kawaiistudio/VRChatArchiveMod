#include "nametags.hpp"
#include "obf.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "http.hpp"
#include "gcref.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "minijson.hpp"
#include "player.hpp"
#include "unity.hpp"
#include "vatags.hpp"
#include "playerfreeze.hpp"
#include "crashwatch.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace VRCA {

namespace {
    using Tag = NameTagsModule::Tag;

    // ===================================================================== FewTags database
    struct FewRecord {
        std::vector<std::string> tags;
        std::string big, size;
        bool malicious = false, bigActive = false;
    };
    std::mutex g_fewLock;
    std::shared_ptr<std::unordered_map<std::string, FewRecord>> g_few;
    std::atomic<int> g_fewVersion{ 0 };

    std::string Lower(std::string s) { for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a'); return s; }

    // The database is 5 MB. It is walked record by record and only one record at a time is turned
    // into a tree, so a refresh never holds the whole document as objects.
    size_t SkipString(std::string const& s, size_t i) {
        for (++i; i < s.size(); ++i) {
            if (s[i] == '\\') { ++i; continue; }
            if (s[i] == '"') return i + 1;
        }
        return s.size();
    }
    size_t SkipWs(std::string const& s, size_t i) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) ++i;
        return i;
    }
    size_t SkipValue(std::string const& s, size_t i) {
        i = SkipWs(s, i);
        if (i >= s.size()) return i;
        if (s[i] == '"') return SkipString(s, i);
        if (s[i] == '{' || s[i] == '[') {
            int depth = 0;
            while (i < s.size()) {
                char c = s[i];
                if (c == '"') { i = SkipString(s, i); continue; }
                if (c == '{' || c == '[') ++depth;
                else if (c == '}' || c == ']') { if (--depth == 0) return i + 1; }
                ++i;
            }
            return i;
        }
        while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']') ++i;
        return i;
    }

    // Both shapes FewTags has used: a bare array, or {"records":[...]}.
    template <typename Fn> void ForEachRecord(std::string const& s, Fn&& fn) {
        size_t i = SkipWs(s, 0);
        if (i >= s.size()) return;
        if (s[i] == '{') {
            ++i;
            while (true) {
                i = SkipWs(s, i);
                if (i >= s.size() || s[i] != '"') return;
                size_t kEnd = SkipString(s, i);
                std::string_view key(s.data() + i + 1, kEnd - i - 2);
                i = SkipWs(s, kEnd);
                if (i >= s.size() || s[i] != ':') return;
                i = SkipWs(s, i + 1);
                if (key == "records" && i < s.size() && s[i] == '[') break;
                i = SkipWs(s, SkipValue(s, i));
                if (i < s.size() && s[i] == ',') { ++i; continue; }
                return;
            }
        }
        if (s[i] != '[') return;
        ++i;
        while (true) {
            i = SkipWs(s, i);
            if (i >= s.size() || s[i] == ']') return;
            size_t end = SkipValue(s, i);
            fn(std::string_view(s.data() + i, end - i));
            i = SkipWs(s, end);
            if (i < s.size() && s[i] == ',') { ++i; continue; }
            return;
        }
    }

    std::shared_ptr<std::unordered_map<std::string, FewRecord>> ParseFew(std::string const& body) {
        auto db = std::make_shared<std::unordered_map<std::string, FewRecord>>();
        ForEachRecord(body, [&](std::string_view span) {
            MiniJson::Value v;
            if (!MiniJson::Parse(span, v) || !v.IsObj()) return;
            if (!v.Bool("Active", true)) return;
            std::string uid = Lower(v.Str("UserID"));
            if (uid.empty()) return;
            FewRecord r;
            if (auto* t = v.Get("Tag"); t && t->IsArr())
                for (auto const& e : t->items)
                    if (e.IsStr() && e.s.find_first_not_of(" \t\r\n") != std::string::npos) r.tags.push_back(e.s);
            r.big = v.Str("PlateBigText");
            r.size = v.Str("Size");
            r.malicious = v.Bool("Malicious", false);
            r.bigActive = v.Bool("BigTextActive", false);
            (*db)[uid] = std::move(r);
        });
        return db;
    }

    std::shared_ptr<std::unordered_map<std::string, FewRecord>> FewDb() {
        std::lock_guard<std::mutex> lk(g_fewLock);
        return g_few;
    }

    // ===================================================================== VaTags of a user
    std::vector<Tag> VaTagsOf(std::string const& uid) {
        static std::unordered_map<std::string, std::pair<std::string, std::vector<Tag>>> cache;
        std::string raw = VaTagsModule::ForUser(uid);
        auto it = cache.find(uid);
        if (it != cache.end() && it->second.first == raw) return it->second.second;
        std::vector<Tag> out;
        MiniJson::Value v;
        if (MiniJson::Parse(raw, v) && v.IsArr())
            for (auto const& e : v.items) {
                if (!e.IsObj()) continue;
                Tag t;
                t.text = e.Str("text");
                if (t.text.empty()) continue;
                t.color = e.Str("color");
                t.b = e.Bool("b"); t.i = e.Bool("i"); t.u = e.Bool("u");
                t.fx = Lower(e.Str("fx", "none"));
                if (t.fx.empty()) t.fx = "none";
                out.push_back(std::move(t));
            }
        cache[uid] = { raw, out };
        return out;
    }

    // ===================================================================== text & effects
    constexpr char const* kHeader = "<b><color=#ff0000>-</color> <color=#ff7f00>F</color><color=#ffff00>e</color>"
                                    "<color=#80ff00>w</color><color=#00ff00>T</color><color=#00ff80>a</color>"
                                    "<color=#00ffff>g</color><color=#0000ff>s</color> <color=#8b00ff>-</color></b>";
    // THE DATA PLATES' LOOK: bold capitals in the player list's own colours, two spaces apart -- data
    // read at a glance, unlike a tag. An avatar still loading has no PUBLIC / PRIVATE yet.
    std::string Badge(char const* hex, char const* text) {
        return std::string("<color=#") + hex + ">" + text + "</color>";
    }
    std::string Join(std::vector<std::string> const& b, char const* sep = "  ") {
        std::string s;
        for (size_t i = 0; i < b.size(); ++i) s += (i ? sep : "") + b[i];
        return s;
    }
    // Text a player wrote (avatar name, status, pronouns), kept literal and short.
    std::string Literal(std::string n, size_t max) {
        size_t chars = 0, cut = n.size();
        for (size_t i = 0; i < n.size(); ++i) {
            if ((static_cast<unsigned char>(n[i]) & 0xC0) == 0x80) continue;
            if (chars++ == max) { cut = i; break; }
        }
        if (cut < n.size()) n = n.substr(0, cut) + "...";
        return "<noparse>" + n + "</noparse>";
    }
    // VRChat's own rank colours, brightened where they are too dark to read on the pill.
    char const* RankHex(std::string const& r) {
        if (r == "Visitor")      return "CCCCCC";
        if (r == "New User")     return "4D9BFF";
        if (r == "User")         return "2BCF5C";
        if (r == "Known User")   return "FF7B42";
        if (r == "Trusted User") return "A77BFF";
        if (r == "Nuisance")     return "FF5A5A";
        if (r == "VRChat Team")  return "FF3B3B";
        return "A9B4C8";
    }
    std::string Upper(std::string s) {
        for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return s;
    }

    // 1. WHO: rank, friend, master, owner, VRC+, 18+, platform, VR.
    std::string BadgeLine(Player::Info const& p) {
        std::vector<std::string> b;
        if (!p.trust.empty()) b.push_back(Badge(RankHex(p.trust), Upper(p.trust).c_str()));
        if (p.isFriend) b.push_back(Badge("FFFF66", "FRIEND"));
        if (p.isMaster) b.push_back(Badge("FFC83D", "MASTER"));
        if (p.isOwner)  b.push_back(Badge("FF9D3D", "OWNER"));
        if (p.plus)     b.push_back(Badge("FFD24A", "VRC+"));
        if (p.adult)    b.push_back(Badge("D3A4FF", "18+"));
        if (p.platform == "PC")       b.push_back(Badge("7FB0FF", "PC"));
        else if (!p.platform.empty()) b.push_back(Badge("7CFF9E", "QUEST"));
        b.push_back(p.inVR ? Badge("8FE9A8", "VR") : Badge("A9B4C8", "DESKTOP"));
        return "<b>" + Join(b) + "</b>";
    }
    // 2. WHERE: distance from you (not on your own plate) and X Y Z.
    std::string PosLine(Player::Info const& p, Player::Vec3 const* me) {
        if (!p.hasPos) return {};
        char b[128];
        std::string s;
        if (me && !p.isLocal) {
            float dx = p.pos.x - me->x, dy = p.pos.y - me->y, dz = p.pos.z - me->z;
            std::snprintf(b, sizeof b, "<b><color=#7FE3FF>%.1f m</color></b>  ",
                          static_cast<double>(std::sqrt(dx * dx + dy * dy + dz * dz)));
            s += b;
        }
        std::snprintf(b, sizeof b, "<color=#A9B4C8>X</color> %.1f  <color=#A9B4C8>Y</color> %.1f  <color=#A9B4C8>Z</color> %.1f",
                      static_cast<double>(p.pos.x), static_cast<double>(p.pos.y), static_cast<double>(p.pos.z));
        return "<size=90%>" + s + b + "</size>";
    }
    // 3. THE ACCOUNT: player id, date joined, pronouns, status and what the player wrote with it.
    std::string AccountLine(Player::Info const& p) {
        std::vector<std::string> b;
        if (p.id >= 0) b.push_back("<color=#A9B4C8>#" + std::to_string(p.id) + "</color>");
        if (!p.joined.empty()) b.push_back("<color=#A9B4C8>joined</color> " + Literal(p.joined.substr(0, 10), 10));
        if (!p.pronouns.empty()) b.push_back("<color=#D7C8FF>" + Literal(p.pronouns, 16) + "</color>");
        if (!p.status.empty() || !p.statusText.empty()) {
            std::string st = p.status;
            char const* hex = st == "join me" ? "42CAFF" : st == "ask me" ? "E88134" : st == "busy" ? "FF4B4B" : "51E57E";
            std::string label = st == "join me" ? "Join Me" : st == "ask me" ? "Ask Me" : st == "busy" ? "Busy"
                              : st == "active" ? "Online" : Literal(st, 12);
            std::string one = std::string("<color=#") + hex + ">" + label + "</color>";
            if (!p.statusText.empty()) one += " " + Literal(p.statusText, 32);
            b.push_back(one);
        }
        return b.empty() ? std::string() : "<size=85%>" + Join(b, "  \xC2\xB7  ") + "</size>";
    }
    // 4. THE AVATAR: its name as uploaded, and whether anyone can clone it.
    std::string AvatarLine(Player::Info const& p) {
        if (p.avatarName.empty()) return {};
        std::string s = "<color=#C9B8FF>" + Literal(p.avatarName, 40) + "</color>";
        if (p.release == "public")       s += "  <b>" + Badge("6BFF9A", "PUBLIC") + "</b>";
        else if (p.release == "private") s += "  <b>" + Badge("FF6B6B", "PRIVATE") + "</b>";
        return "<size=90%>" + s + "</size>";
    }

    constexpr char const* kMalicious = "<b><color=#ff0000>Malicious User</color></b>";

    bool IsAnimated(std::string const& fx) {
        static const std::unordered_set<std::string> k = { "scroll", "cyln", "lbl", "rain", "rainbow", "sr", "pulse",
                                                           "wave", "jump", "shake", "gt", "blink", "glitch", "glow" };
        return k.count(fx) != 0;
    }

    // FewTags writes an effect as a dotted prefix inside the tag (".SR.text"). Only a recognised id
    // is consumed; a tag that merely starts with ".Something." keeps its text.
    std::string SplitFx(std::string const& raw, std::string& fx) {
        fx = "none";
        if (raw.size() < 3 || raw[0] != '.') return raw;
        size_t end = raw.find('.', 1);
        if (end == std::string::npos || end <= 1) return raw;
        std::string id = Lower(raw.substr(1, end - 1));
        if (!IsAnimated(id) && id != "grad") return raw;
        fx = id;
        return raw.substr(end + 1);
    }

    // The FewTags database is open to anyone and carries slurs aimed at real people: they are not
    // drawn. Matched on a letters-only, de-l33ted lowercase form.
    bool IsAbusive(std::string const& tag) {
        static char const* const kBad[] = { "nigger", "nigga", "faggot", "tranny", "kike", "chink", "retard", "coon", "spic" };
        std::string flat;
        for (unsigned char c : tag) {
            char l = static_cast<char>((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
            if (l >= 'a' && l <= 'z') flat += l;
            else if (l == '0') flat += 'o';
            else if (l == '1' || l == '!') flat += 'i';
            else if (l == '3') flat += 'e';
            else if (l == '4' || l == '@') flat += 'a';
            else if (l == '5' || l == '$') flat += 's';
            else if (l == '7') flat += 't';
        }
        for (char const* b : kBad) if (flat.find(b) != std::string::npos) return true;
        return false;
    }

    // Renderable units, never bytes: an emoji with its skin tone, variation selector or ZWJ partners
    // stays one glyph, so a per-glyph colour span cannot cut it in half.
    bool IsMark(uint32_t c) {
        return (c >= 0x0300 && c <= 0x036F) || (c >= 0x0483 && c <= 0x0489) || (c >= 0x1AB0 && c <= 0x1AFF) ||
               (c >= 0x1DC0 && c <= 0x1DFF) || (c >= 0x20D0 && c <= 0x20FF) || (c >= 0xFE20 && c <= 0xFE2F);
    }
    std::vector<std::string> Glyphs(std::string const& s) {
        struct Cp { uint32_t cp; size_t at, len; };
        std::vector<Cp> cps;
        for (size_t i = 0; i < s.size();) {
            unsigned char c = static_cast<unsigned char>(s[i]);
            size_t len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1;
            if (i + len > s.size()) len = 1;
            uint32_t cp = len == 1 ? c : len == 2 ? (c & 0x1F) : len == 3 ? (c & 0x0F) : (c & 0x07);
            for (size_t k = 1; k < len; ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
            cps.push_back({ cp, i, len });
            i += len;
        }
        std::vector<std::string> out;
        for (size_t i = 0; i < cps.size();) {
            size_t j = i + 1;
            while (j < cps.size()) {
                uint32_t c = cps[j].cp;
                if (c == 0x200D && j + 1 < cps.size()) { j += 2; continue; }
                if (c == 0xFE0F || c == 0xFE0E || IsMark(c) || (c >= 0x1F3FB && c <= 0x1F3FF)) { ++j; continue; }
                break;
            }
            out.push_back(s.substr(cps[i].at, cps[j - 1].at + cps[j - 1].len - cps[i].at));
            i = j;
        }
        return out;
    }
    std::string Join(std::vector<std::string> const& g, size_t start, size_t count) {
        std::string o;
        for (size_t k = 0; k < count && start + k < g.size(); ++k) o += g[start + k];
        return o;
    }

    float Repeat(float t, float len) { return len > 0 ? t - std::floor(t / len) * len : 0.f; }
    int PingPong(float x, int n) {
        if (n <= 1) return 0;
        int period = (n - 1) * 2;
        int v = static_cast<int>(Repeat(x, static_cast<float>(period)));
        return v < n ? v : period - v;
    }
    std::string F3(float v) {
        char b[32];
        std::snprintf(b, sizeof b, "%.3f", v);
        for (char* p = b; *p; ++p) if (*p == ',') *p = '.';
        return b;
    }
    std::string Hex6(float r, float g, float b) {
        auto c = [](float x) { int v = static_cast<int>(std::lround(std::clamp(x, 0.f, 1.f) * 255.f)); return v; };
        char o[8];
        std::snprintf(o, sizeof o, "%02X%02X%02X", c(r), c(g), c(b));
        return o;
    }
    void Hsv(float h, float s, float v, float& r, float& g, float& b) {
        h = Repeat(h, 1.f) * 6.f;
        int i = static_cast<int>(h);
        float f = h - i, p = v * (1 - s), q = v * (1 - s * f), t = v * (1 - s * (1 - f));
        switch (i % 6) {
            case 0: r = v; g = t; b = p; break;
            case 1: r = q; g = v; b = p; break;
            case 2: r = p; g = v; b = t; break;
            case 3: r = p; g = q; b = v; break;
            case 4: r = t; g = p; b = v; break;
            default: r = v; g = p; b = q; break;
        }
    }
    bool ParseColor(std::string hex, float rgb[3]) {
        if (!hex.empty() && hex[0] == '#') hex.erase(0, 1);
        if (hex.size() < 6) return false;
        unsigned v = 0;
        for (int k = 0; k < 6; ++k) {
            char c = hex[static_cast<size_t>(k)];
            int n = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
            if (n < 0) return false;
            v = v * 16 + static_cast<unsigned>(n);
        }
        rgb[0] = ((v >> 16) & 255) / 255.f; rgb[1] = ((v >> 8) & 255) / 255.f; rgb[2] = (v & 255) / 255.f;
        return true;
    }

    // Bold / italic / underline, and the tag's colour unless the body already colours each glyph.
    std::string Wrap(std::string s, Tag const& tag, bool includeColor) {
        if (includeColor && !tag.color.empty()) s = "<color=" + tag.color + ">" + s + "</color>";
        if (tag.u) s = "<u>" + s + "</u>";
        if (tag.i) s = "<i>" + s + "</i>";
        if (tag.b) s = "<b>" + s + "</b>";
        return s;
    }
    // The VRChat Archive member badge: pink -> violet across the glyphs.
    std::string Gradient(std::vector<std::string> const& g) {
        float a[3] = { 0.710f, 0.482f, 1.000f }, z[3] = { 0.506f, 0.263f, 0.902f };   // #B57BFF -> #8143E6 (mauve, was pink)
        std::string o;
        for (size_t i = 0; i < g.size(); ++i) {
            float k = g.size() == 1 ? 0.f : static_cast<float>(i) / static_cast<float>(g.size() - 1);
            o += "<color=#" + Hex6(a[0] + (z[0] - a[0]) * k, a[1] + (z[1] - a[1]) * k, a[2] + (z[2] - a[2]) * k) + ">" + g[i] + "</color>";
        }
        return o;
    }

    // ===================================================================== TAG CODE (fx "code")
    // A member's own rich-text markup (owner 2026-10-21: "FULL CUSTOM ... du code pure"). The server
    // keeps it through a whitelist (server.py _va_norm_code); the SAME rules run again here before it
    // is drawn: text styling only, every number clamped (size 50-200 %), layout tags that could cover
    // other people's screens dropped (line-height, pos, margin, indent, space, width, align, page, ...).
    namespace TagCode {
        bool IsPlain(std::string const& n) {
            static const std::unordered_set<std::string> k = { "b", "i", "u", "s", "sup", "sub", "lowercase", "uppercase",
                                                               "allcaps", "smallcaps", "nobr", "noparse" };
            return k.count(n) != 0;
        }
        bool IsValued(std::string const& n) {
            static const std::unordered_set<std::string> k = { "color", "alpha", "mark", "size", "cspace", "mspace",
                                                               "voffset", "rotate", "font-weight", "link" };
            return k.count(n) != 0;
        }
        bool HexFrom(std::string const& s, size_t from) {
            if (s.size() <= from) return false;
            for (size_t i = from; i < s.size(); ++i)
                if (!std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
            return true;
        }
        std::string Num(double v, double lo, double hi) {
            v = std::clamp(v, lo, hi);
            char b[32];
            std::snprintf(b, sizeof b, "%.3f", v);
            std::string s = b;
            while (!s.empty() && s.back() == '0') s.pop_back();
            if (!s.empty() && s.back() == '.') s.pop_back();
            if (s.empty() || s == "-0") s = "0";
            return s;
        }
        // "-12.5em" -> 12.5 / "em"; false unless it is a number with an optional % or em
        bool ParseNum(std::string const& v, double& num, std::string& unit) {
            size_t i = 0;
            if (i < v.size() && v[i] == '-') ++i;
            size_t d0 = i;
            while (i < v.size() && std::isdigit(static_cast<unsigned char>(v[i]))) ++i;
            if (i == d0 || i - d0 > 4) return false;
            if (i < v.size() && v[i] == '.') {
                size_t f0 = ++i;
                while (i < v.size() && std::isdigit(static_cast<unsigned char>(v[i]))) ++i;
                if (i == f0 || i - f0 > 3) return false;
            }
            unit = v.substr(i);
            if (!(unit.empty() || unit == "%" || unit == "em")) return false;
            num = std::atof(v.substr(0, i).c_str());
            return true;
        }
        std::string Trim(std::string s) {
            size_t a = s.find_first_not_of(" \t\n");
            if (a == std::string::npos) return {};
            size_t b = s.find_last_not_of(" \t\n");
            return s.substr(a, b - a + 1);
        }
        // one tag -> its kept form, or "" when it is not allowed
        std::string One(bool closing, std::string const& name, std::string v) {
            if (IsPlain(name)) return closing ? "</" + name + ">" : "<" + name + ">";
            if (closing) return IsValued(name) ? "</" + name + ">" : std::string();
            v = Trim(v);
            if (v.size() >= 2 && v.front() == v.back() && (v.front() == '"' || v.front() == '\'')) v = Trim(v.substr(1, v.size() - 2));
            if (name == "color") {
                if (v.size() > 1 && v[0] == '#' && (v.size() == 4 || v.size() == 7 || v.size() == 9) && HexFrom(v, 1)) return "<color=" + v + ">";
                bool word = v.size() >= 3 && v.size() <= 12;
                for (char c : v) word = word && c >= 'a' && c <= 'z';
                return word ? "<color=" + v + ">" : std::string();
            }
            if (name == "alpha") return v.size() == 3 && v[0] == '#' && HexFrom(v, 1) ? "<alpha=" + v + ">" : std::string();
            if (name == "mark") return (v.size() == 7 || v.size() == 9) && v[0] == '#' && HexFrom(v, 1) ? "<mark=" + v + ">" : std::string();
            if (name == "font-weight")
                return v.size() == 3 && v[0] >= '1' && v[0] <= '9' && v[1] == '0' && v[2] == '0' ? "<font-weight=" + v + ">" : std::string();
            if (name == "sprite") {
                bool digits = !v.empty() && v.size() <= 3;
                for (char c : v) digits = digits && c >= '0' && c <= '9';
                return digits ? "<sprite=" + v + ">" : std::string();
            }
            if (name == "link") {
                if (v.size() > 64 || v.find_first_of("<>\"") != std::string::npos) return {};
                return "<link=\"" + v + "\">";
            }
            double n = 0.0;
            std::string unit;
            if (!ParseNum(v, n, unit)) return {};
            if (name == "size") {
                if (unit == "%") return "<size=" + Num(n, 50.0, 200.0) + "%>";
                if (unit == "em") return "<size=" + Num(n, 0.5, 2.0) + "em>";
                return {};   // a bare number is pixels: no fixed sizes
            }
            if (name == "cspace" && unit == "em") return "<cspace=" + Num(n, -0.5, 1.0) + "em>";
            if (name == "mspace" && unit == "em") return "<mspace=" + Num(n, 0.3, 2.0) + "em>";
            if (name == "voffset" && unit == "em") return "<voffset=" + Num(n, -1.0, 1.0) + "em>";
            if (name == "rotate" && unit.empty()) return "<rotate=" + Num(n, -180.0, 180.0) + ">";
            return {};
        }
        std::string Sanitize(std::string const& in) {
            constexpr int kMaxLines = 3;
            std::string t;
            t.reserve(in.size());
            for (size_t i = 0; i < in.size(); ++i) {
                char c = in[i];
                if (c == '\r') { if (i + 1 < in.size() && in[i + 1] == '\n') continue; c = '\n'; }
                if (c == '\n' || static_cast<unsigned char>(c) >= 0x20) t += c;
            }
            std::string out;
            int lines = 1;
            for (size_t i = 0; i < t.size();) {
                char c = t[i];
                if (c == '\n') { out += lines < kMaxLines ? (++lines, "\n") : " "; ++i; continue; }
                if (c != '<') { out += c; ++i; continue; }
                size_t j = t.find('>', i + 1), k = t.find('<', i + 1);
                if (j == std::string::npos || (k != std::string::npos && k < j)) { ++i; continue; }   // a stray '<'
                std::string inner = Trim(t.substr(i + 1, j - i - 1));
                i = j + 1;
                bool closing = !inner.empty() && inner[0] == '/';
                if (closing) inner = Trim(inner.substr(1));
                size_t p = 0;
                if (p >= inner.size() || !std::isalpha(static_cast<unsigned char>(inner[p]))) continue;
                while (p < inner.size() && p < 16 && (std::isalpha(static_cast<unsigned char>(inner[p])) || inner[p] == '-')) ++p;
                std::string name = Lower(inner.substr(0, p));
                size_t q = p;
                while (q < inner.size() && (inner[q] == ' ' || inner[q] == '\t')) ++q;
                std::string value;
                if (q < inner.size()) {
                    if (inner[q] != '=') continue;   // "<b junk>": not a tag we know
                    value = inner.substr(q + 1);
                }
                if (name == "br") {
                    if (closing) continue;
                    out += lines < kMaxLines ? (++lines, "<br>") : " ";
                    continue;
                }
                out += One(closing, name, value);
            }
            out = Trim(out);
            constexpr size_t kMaxBytes = 16000;   // the server caps at 4000 characters; this only guards
            if (out.size() > kMaxBytes) {
                size_t cut = kMaxBytes;
                while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;   // a whole UTF-8 character
                out.resize(cut);
                size_t lt = out.rfind('<');
                if (lt != std::string::npos && (out.rfind('>') == std::string::npos || lt > out.rfind('>'))) out.resize(lt);
            }
            // markup alone is not a tag
            std::string visible;   // the text with every <...> removed (the server's re.sub(r"<[^>]*>", ""))
            for (size_t i = 0; i < out.size();) {
                if (out[i] == '<') {
                    size_t e = out.find('>', i + 1);
                    if (e != std::string::npos) { i = e + 1; continue; }
                }
                visible += out[i++];
            }
            if (Trim(visible).empty() && out.find("<sprite=") == std::string::npos) return {};
            return out;
        }
    }

    // ===================================================================== Unity side
    void* MethodWithParams(char const* klass, char const* name, std::initializer_list<char const*> params) {
        void* k = Il2::FindClass(klass);
        if (!k) return nullptr;
        void* it = nullptr;
        while (void* m = Il2::NextMethod(k, &it)) {
            char const* mn = Il2::MethodName(m);
            if (!mn || std::strcmp(mn, name) != 0 || Il2::MethodParamCount(m) != static_cast<int>(params.size())) continue;
            int i = 0;
            bool ok = true;
            for (char const* p : params) {
                char const* pn = Il2::ClassName(Il2::MethodParamClass(m, i++));
                ok = ok && pn && std::strcmp(pn, p) == 0;
            }
            if (ok) return m;
        }
        return nullptr;
    }
    void* InstantiateUnder(void* original, void* parentTr) {
        static void* m = MethodWithParams(OBF("UnityEngine.Object"), "Instantiate", { "Object", "Transform" });
        if (!m || !original || !parentTr) return nullptr;
        void* a[2] = { original, parentTr };
        return Il2::Invoke(m, nullptr, a);
    }
    void SetLocalPos(void* tr, float const in[3]) {
        static void* m = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localPosition"), 1);
        if (!m || !tr) return;
        float v[3] = { in[0], in[1], in[2] };
        void* a[1] = { v };
        Il2::Invoke(m, tr, a);
    }
    void SetBool(char const* klass, char const* setter, void* obj, bool v) {
        void* m = Il2::FindMethod(klass, setter, 1);
        if (!m || !obj) return;
        bool b = v;
        void* a[1] = { &b };
        Il2::Invoke(m, obj, a);
    }
    void SetInt(char const* klass, char const* setter, void* obj, int v) {
        void* m = Il2::FindMethod(klass, setter, 1);
        if (!m || !obj) return;
        int i = v;
        void* a[1] = { &i };
        Il2::Invoke(m, obj, a);
    }
    void WidenRect(void* rectTransform, float extra) {
        static void* get = Il2::FindMethod(OBF("UnityEngine.RectTransform"), OBF("get_sizeDelta"), 0);
        static void* set = Il2::FindMethod(OBF("UnityEngine.RectTransform"), OBF("set_sizeDelta"), 1);
        void* r = (get && rectTransform) ? Il2::Invoke(get, rectTransform, nullptr) : nullptr;
        if (!r || !set) return;
        float v[2];
        std::memcpy(v, static_cast<char*>(r) + 0x10, sizeof v);
        v[0] += extra;
        void* a[1] = { v };
        Il2::Invoke(set, rectTransform, a);
    }
    // Called at 15 Hz for blinking / glitching tags: resolved once.
    void SetTmpAlpha(void* tmp, float v) {
        static void* m = Il2::FindMethod(OBF("TMPro.TMP_Text"), OBF("set_alpha"), 1);
        if (!m || !tmp) return;
        float f = v;
        void* a[1] = { &f };
        Il2::Invoke(m, tmp, a);
    }
    void SetGraphicColor(void* obj, float r, float g, float b, float a) {
        static void* m = Il2::FindMethod(OBF("UnityEngine.UI.Graphic"), OBF("set_color"), 1);
        if (!m || !obj) return;
        float c[4] = { r, g, b, a };
        void* args[1] = { c };
        Il2::Invoke(m, obj, args);
    }
    void Hide(void* rootTr, char const* path) {
        if (void* t = Unity::FindChild(rootTr, path)) Unity::SetActive(Unity::GameObjectOf(t), false);
    }
}

// ========================================================================= module
NameTagsModule::NameTagsModule()
    : Module("Nameplate Tags", "FewTags and VRChat Archive tags above each player's nameplate")
{
    // FewTags and the Archive tags are ALWAYS drawn (owner, 2026-10-07: "doivent même pas être
    // désactivables"): no switch for either, and the module itself is built in.
    Config::Bool ("Nameplate Tags", "FewTagsHeader", "the '- FewTags -' line above a tagged player", &m_header);
    Config::Bool ("Nameplate Tags", "BigPlates",     "FewTags big text plates", &m_big);
    Config::Bool ("Nameplate Tags", "FilterSlurs",   "do not draw FewTags tags that carry slurs", &m_filter);
    Config::Bool ("Nameplate Tags", "Background",    "keep the nameplate pill behind each tag", &m_background);
    Config::Int  ("Nameplate Tags", "MaxTags",       "FewTags tags shown per player", &m_maxTags, 1, 20);
    Config::Int  ("Nameplate Tags", "UpdateMinutes", "FewTags database refresh period", &m_updateMinutes, 1, 120);
    Config::Float("Nameplate Tags", "BaseY",         "height of the first tag (the group pill sits at 136)", &m_baseY, 0.f, 1000.f);
    Config::Float("Nameplate Tags", "Spacing",       "height between two tags (0 = from the font size)", &m_spacing, 0.f, 300.f);
    Config::Text ("Nameplate Tags", "FewTagsUrl",    "FewTags database address", &m_fewUrl);
    Config::Bool ("ESP", "DataPlates",
                  "DATA PLATES: every player's data above their nameplate -- rank, friend, master, owner, VRC+, 18+, "
                  "platform, VR, position, account and avatar", &m_data);
    Config::Bool ("ESP", "DataPlatesPosition", "DATA PLATES: distance and X Y Z, live", &m_dataPos);
    Config::Bool ("ESP", "DataPlatesAccount",  "DATA PLATES: player id, date joined, pronouns and status", &m_dataAccount);
    Config::Bool ("ESP", "DataPlatesAvatar",   "DATA PLATES: the avatar's name and PUBLIC / PRIVATE", &m_dataAvatar);
    Config::Bool ("ESP", "TagsThroughWalls",
                  "data plates, VRChat Archive tags and FewTags drawn through walls", &m_xray);
    m_enabled = true;
    m_locked = true;
    m_worker = std::thread([this] { Worker(); });
}

NameTagsModule::~NameTagsModule() {
    m_stop.store(true);
    if (m_worker.joinable()) m_worker.join();
}

void NameTagsModule::Worker() {
    auto last = std::chrono::steady_clock::now() - std::chrono::hours(24);
    std::this_thread::sleep_for(std::chrono::seconds(8));
    while (!m_stop.load()) {
        auto now = std::chrono::steady_clock::now();
        bool due = m_fetchNow.exchange(false) || now - last >= std::chrono::minutes(std::max(1, m_updateMinutes));
        std::string url;
        { std::lock_guard<std::mutex> lk(m_urlLock); url = m_urlForWorker; }
        if (due && m_few && !url.empty()) {
            last = now;
            auto r = Http::Get(url, 30000);
            if (r.ok && r.status == 200 && !r.body.empty()) {
                auto db = ParseFew(r.body);
                size_t n = db->size();
                { std::lock_guard<std::mutex> lk(g_fewLock); g_few = std::move(db); }
                g_fewVersion.fetch_add(1);
                Log::Writef("Info", OBF("[NameTags] FewTags database: %zu active record(s) (%zu bytes)."), n, r.body.size());
            } else {
                Log::Writef("Warning", OBF("[NameTags] FewTags database not reachable (status %d%s%s) -- keeping the last copy."),
                            r.status, r.error.empty() ? "" : ", ", r.error.c_str());
            }
        }
        for (int s = 0; s < 10 && !m_stop.load(); ++s) std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

void NameTagsModule::OnDisable() { DropAll(); }

void NameTagsModule::Drop(Set& s) {
    for (auto& p : s.plates)
        if (void* go = p->go.Get(); Unity::IsAlive(go)) Unity::Destroy(go);
    s.plates.clear();
}

void NameTagsModule::DropAll() {
    for (auto& [uid, s] : m_sets) Drop(s);
    m_sets.clear();
}

// The VRCPlayer a NameplateContainer belongs to: one component on the container holds it in a
// field of that type. The component and the field are found once per container.
void* NameTagsModule::OwnerOf(void* containerGo) {
    auto& o = m_owners[containerGo];
    if (void* c = o.comp.Get(); Unity::IsAlive(c) && o.off > 0) {
        void* vp = *reinterpret_cast<void**>(static_cast<char*>(c) + o.off);
        if (Unity::IsAlive(vp)) return vp;
    }
    static void* vrcPlayer = Il2::FindClass(OBF("VRCPlayer"));
    if (!vrcPlayer) return nullptr;
    for (void* c : Unity::ComponentsInChildren(containerGo, OBF("UnityEngine.MonoBehaviour"), true)) {
        if (!Unity::IsAlive(c) || Unity::GameObjectOf(c) != containerGo) continue;
        for (void* k = Il2::ClassOfObject(c); k; k = Il2::ClassParent(k)) {
            void* it = nullptr;
            while (void* f = Il2::NextField(k, &it)) {
                if (Il2::FieldIsStatic(f) || Il2::FieldClass(f) != vrcPlayer) continue;
                o.comp.Set(c);
                o.off = Il2::FieldOffsetOf(f);
                void* vp = *reinterpret_cast<void**>(static_cast<char*>(c) + o.off);
                return Unity::IsAlive(vp) ? vp : nullptr;
            }
        }
    }
    return nullptr;
}

// One tag line, the C# FewTags way (FewTags-Rewrite Plate.cs): a clone of the player's own
// nameplate panel PlayerNameplate/Canvas/NameplateGroup/NameplateFragment/ExpandedInfo -- the group
// pill, with VRChat's own background, font and billboarding -- hung from that panel's PARENT at
// localPosition (0, y, 0), every icon hidden, and its GroupName label rewritten. Checked live on
// build 25686233: the panel sits at y=136, its label is 40 pt.
bool NameTagsModule::MakePlate(void* container, int line, std::string const& text, Plate& out) {
    void* ctr = Unity::Transform(container);
    void* panel = ctr ? Unity::FindChild(ctr, "PlayerNameplate/Canvas/NameplateGroup/NameplateFragment/ExpandedInfo") : nullptr;
    void* parent = panel ? Unity::Parent(panel) : nullptr;
    if (!panel || !parent) {
        if (!m_saidTemplate) { m_saidTemplate = true; Log::Warn(OBF("[NameTags] no PlayerNameplate/.../ExpandedInfo under a nameplate container -- nothing to clone.")); }
        return false;
    }
    void* clone = InstantiateUnder(Unity::GameObjectOf(panel), parent);
    if (!Unity::IsAlive(clone)) return false;
    Unity::SetName(clone, "VRCA_TagPlate");
    void* ct = Unity::Transform(clone);

    // Spacing follows the label actually on screen: 1.7x its font size keeps two rows apart.
    float spacing = m_spacing;
    if (spacing <= 0.f) {
        static void* fontSize = Il2::FindMethod(OBF("TMPro.TMP_Text"), OBF("get_fontSize"), 0);
        void* lbl = Unity::FindChild(panel, "GroupPill/GroupName");
        void* ltmp = lbl ? Unity::GetComponent(Unity::GameObjectOf(lbl), OBF("TMPro.TMP_Text")) : nullptr;
        void* r = (fontSize && ltmp) ? Il2::Invoke(fontSize, ltmp, nullptr) : nullptr;
        float fs = r ? *reinterpret_cast<float*>(static_cast<char*>(r) + 0x10) : 0.f;
        spacing = fs > 0.f ? fs * 1.7f : 68.f;
    }
    float p[3] = { 0.f, m_baseY + static_cast<float>(line) * spacing, 0.f };
    SetLocalPos(ct, p);

    // VRChat fades the nameplate with a CanvasGroup; the clone inherits whatever alpha the original
    // had at that instant -- frequently 0, which draws a perfectly built plate fully transparent.
    if (void* cg = Unity::GetComponent(clone, OBF("UnityEngine.CanvasGroup"))) Unity::SetBehaviourEnabled(cg, false);
    // CENTRED AND NOT CUT. The panel stretches to the plate's own width (sizeDelta.x 0) and lays its
    // pill out middle-LEFT, so a long tag was clipped to that width and every row hugged one side
    // (seen in game, 3.9.376). The row gets room to grow and centres its pill, as the C# did.
    if (void* hlg = Unity::GetComponent(clone, OBF("UnityEngine.UI.HorizontalLayoutGroup"))) SetInt(OBF("UnityEngine.UI.LayoutGroup"), OBF("set_childAlignment"), hlg, 4);
    WidenRect(ct, 2400.f);
    if (void* pill = Unity::FindChild(ct, "GroupPill")) {
        Unity::SetActive(Unity::GameObjectOf(pill), true);
        out.pill.Set(Unity::GameObjectOf(pill));
    }
    for (char const* junk : { "GroupPill/Group Icon", "Spacing", "Earmuffs Icon", "Age Verification Icon", "Trust Icon",
                              "Performance Rank Icon", "Performance Icon", "Shared Connections Icon" })
        Hide(ct, junk);
    if (!m_background)
        if (void* bg = Unity::FindChild(ct, "GroupPill/Background")) Unity::SetActive(Unity::GameObjectOf(bg), false);

    void* lbl = Unity::FindChild(ct, "GroupPill/GroupName");
    void* lblGo = lbl ? Unity::GameObjectOf(lbl) : nullptr;
    void* tmp = lblGo ? Unity::GetComponent(lblGo, OBF("TMPro.TMP_Text")) : nullptr;
    if (!Unity::IsAlive(tmp)) { Unity::Destroy(clone); return false; }
    Unity::SetActive(lblGo, true);
    SetBool(OBF("TMPro.TMP_Text"), OBF("set_richText"), tmp, true);
    // A label that overrides colour tags paints the whole line in one colour: per-glyph effects
    // and every pre-styled FewTags tag would come out flat.
    SetBool(OBF("TMPro.TMP_Text"), OBF("set_overrideColorTags"), tmp, false);
    SetBool(OBF("TMPro.TMP_Text"), OBF("set_enableAutoSizing"), tmp, false);
    SetInt(OBF("TMPro.TMP_Text"), OBF("set_overflowMode"), tmp, 0);          // Overflow: VRChat's label ships as Ellipsis
    SetInt(OBF("TMPro.TMP_Text"), OBF("set_horizontalAlignment"), tmp, 2);   // Center: it ships Left
    SetGraphicColor(tmp, 1, 1, 1, 1);
    Unity::SetTmpText(tmp, text.c_str());
    if (m_xray) Xray(clone);
    Unity::SetActive(clone, true);

    out.go.Set(clone);
    out.tmp.Set(tmp);
    out.shown = text;
    return true;
}

// THROUGH WALLS: every graphic of the plate (pill background, label) on a copy of its own material
// with the UI depth test off. One copy per source material, shared by all plates and kept for the
// session; a source whose shader has no unity_GUIZTestMode is left as it is (said once).
void NameTagsModule::Xray(void* plateGo) {
    struct Copy { GcRef src, copy; };
    static std::unordered_map<void*, Copy> copies;
    static void* matC = Il2::FindClass(OBF("UnityEngine.Material"));
    static void* ctor = nullptr, *has = nullptr, *setF = nullptr;
    static void* setQ = Il2::FindMethod(OBF("UnityEngine.Material"), OBF("set_renderQueue"), 1);
    static bool looked = false;
    if (!looked && matC) {
        looked = true;
        void* it = nullptr;
        while (void* m = Il2::NextMethod(matC, &it)) {
            char const* n = Il2::MethodName(m);
            if (!n) continue;
            int pc = Il2::MethodParamCount(m);
            void* p0 = pc > 0 ? Il2::MethodParamClass(m, 0) : nullptr;
            char const* p0n = p0 ? Il2::ClassName(p0) : "";
            if (!ctor && std::strcmp(n, OBF(".ctor")) == 0 && pc == 1 && p0 == matC) ctor = m;
            if (!has && std::strcmp(n, "HasProperty") == 0 && pc == 1 && std::strcmp(p0n, "String") == 0) has = m;
            if (!setF && std::strcmp(n, OBF("SetFloat")) == 0 && pc == 2 && std::strcmp(p0n, "String") == 0) {
                void* p1 = Il2::MethodParamClass(m, 1);
                if (p1 && std::strcmp(Il2::ClassName(p1), "Single") == 0) setF = m;
            }
        }
        Log::Writef(ctor && has && setF ? "Info" : "Warning", OBF("[NameTags] through walls: Material copy %s, HasProperty %s, SetFloat %s."),
                    ctor ? "ok" : "MISSING", has ? "ok" : "MISSING", setF ? "ok" : "MISSING");
    }
    if (!ctor || !has || !setF) return;

    auto through = [&](void* src) -> void* {
        if (!Unity::IsAlive(src)) return nullptr;
        if (auto f = copies.find(src); f != copies.end()) {
            if (f->second.src.Get() == src && Unity::IsAlive(f->second.copy.Get())) return f->second.copy.Get();
            copies.erase(f);
        }
        void* a[1] = { Il2::NewString("unity_GUIZTestMode") };
        void* r = Il2::Invoke(has, src, a);
        if (!r || !*(static_cast<unsigned char*>(r) + 0x10)) {
            static int said = 0;
            if (said++ < 3) Log::Writef("Warning", OBF("[NameTags] through walls: material '%s' has no UI depth setting -- left as is."), Unity::Name(src).c_str());
            return nullptr;
        }
        static auto objNew = reinterpret_cast<void* (*)(void*)>(Il2::Export("il2cpp_object_new"));
        void* copy = objNew ? objNew(matC) : nullptr;
        if (!copy) return nullptr;
        void* ca[1] = { src };
        Il2::Invoke(ctor, copy, ca);
        if (Il2::LastException() || !Unity::IsAlive(copy)) return nullptr;
        float always = 8.f;                                  // CompareFunction.Always
        void* fa[2] = { Il2::NewString("unity_GUIZTestMode"), &always };
        Il2::Invoke(setF, copy, fa);
        int queue = 4000;                                    // after the world's transparents
        void* qa[1] = { &queue };
        if (setQ) Il2::Invoke(setQ, copy, qa);
        Copy& c = copies[src];
        c.src.Set(src);
        c.copy.Set(copy);
        return copy;
    };

    static void* tmpGetMat  = Il2::FindMethod(OBF("TMPro.TMP_Text"), OBF("get_fontSharedMaterial"), 0);
    static void* tmpSetMat  = Il2::FindMethod(OBF("TMPro.TMP_Text"), OBF("set_fontSharedMaterial"), 1);
    static void* gGetMat    = Il2::FindMethod(OBF("UnityEngine.UI.Graphic"), OBF("get_material"), 0);
    static void* gSetMat    = Il2::FindMethod(OBF("UnityEngine.UI.Graphic"), OBF("set_material"), 1);
    static void* tmpClass   = Il2::FindClass(OBF("TMPro.TMP_Text"));
    int done = 0;
    for (void* g : Unity::ComponentsInChildren(plateGo, OBF("UnityEngine.UI.Graphic"), true)) {
        if (!Unity::IsAlive(g)) continue;
        bool isTmp = false;
        for (void* k = Il2::ClassOfObject(g); k && !isTmp; k = Il2::ClassParent(k)) isTmp = (k == tmpClass);
        void* getM = isTmp ? tmpGetMat : gGetMat;
        void* setM = isTmp ? tmpSetMat : gSetMat;
        void* src = getM ? Il2::Invoke(getM, g, nullptr) : nullptr;
        void* copy = through(src);
        if (!copy || !setM) continue;
        void* a[1] = { copy };
        Il2::Invoke(setM, g, a);
        ++done;
    }
    static bool saidOnce = false;
    if (!saidOnce && done) { saidOnce = true; Log::Writef("Info", OBF("[NameTags] through walls: %d graphic(s) of a plate on depth-free copies."), done); }
}

void NameTagsModule::ApplyPass() {
    // KEPT (perf pass, 2026-10-10): GameObject.Find walks every active object, once a second. The manager lives
    // for the world; it is searched for again only when the one we hold is gone or no longer active -- the
    // only object GameObject.Find could have returned.
    static GcRef mgrRef;
    static void* activeInHierarchy = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("get_activeInHierarchy"), 0);
    void* mgr = mgrRef.Get();
    bool usable = Unity::IsAlive(mgr);
    if (usable && activeInHierarchy) {
        void* r = Il2::Invoke(activeInHierarchy, mgr, nullptr);
        usable = r && *(static_cast<unsigned char*>(r) + 0x10) != 0;
    }
    if (!usable) {
        mgr = Unity::Find(OBF("NameplateManager"));
        mgrRef.Set(mgr);
    }
    if (!Unity::IsAlive(mgr)) {
        if (!m_saidNoManager) { m_saidNoManager = true; Log::Info(OBF("[NameTags] NameplateManager not found yet (not in a world?).")); }
        return;
    }
    m_saidNoManager = false;

    // Who is who: a player's GameObject -> user id. The LOCAL player included: VRChat builds your
    // own nameplate too and you see it in a mirror, which is where people check their own tags.
    // Built with the other wall setting: every plate is made again with the new materials.
    if (m_xray != m_xrayBuilt) { m_xrayBuilt = m_xray; DropAll(); }

    std::unordered_map<void*, std::string> uidByGo;
    std::unordered_map<void*, Player::Info> infoByGo;
    Player::Vec3 mePos{};
    bool haveMe = false;
    for (auto const& p : Player::All()) {
        if (p.isLocal && p.hasPos) { mePos = p.pos; haveMe = true; }
        if (!p.userId.empty())
            if (void* go = Player::GameObjectOf(p.api)) {
                uidByGo[go] = p.userId;
                if (m_data) infoByGo[go] = p;
            }
    }

    auto few = m_few ? FewDb() : nullptr;
    std::unordered_set<std::string> seen;
    int shown = 0;

    void* mtr = Unity::Transform(mgr);
    int n = Unity::ChildCount(mtr);
    for (int i = 0; i < n; ++i) {
        void* ctr = Unity::ChildAt(mtr, i);
        void* cgo = ctr ? Unity::GameObjectOf(ctr) : nullptr;
        if (!Unity::IsAlive(cgo)) continue;
        void* owner = OwnerOf(cgo);
        if (!owner) continue;
        auto uit = uidByGo.find(Unity::GameObjectOf(owner));
        if (uit == uidByGo.end()) continue;
        std::string const& uid = uit->second;

        // The lines this player should carry, bottom to top: FewTags header + tags, VaTags, big text.
        struct Line { std::string raw; Tag tag; bool engine = false; bool data = false; };
        std::vector<Line> lines;
        // THE DATA PLATES first: the lowest rows, right above the nameplate, the tags stacked above.
        if (m_data) {
            auto ii = infoByGo.find(Unity::GameObjectOf(owner));
            if (ii != infoByGo.end()) {
                Player::Info const& pi = ii->second;
                auto add = [&](std::string const& t) { if (!t.empty()) lines.push_back({ t, {}, false, true }); };
                add(BadgeLine(pi));
                if (m_dataPos)     add(PosLine(pi, haveMe ? &mePos : nullptr));
                if (m_dataAccount) add(AccountLine(pi));
                if (m_dataAvatar)  add(AvatarLine(pi));
            }
        }
        if (few) {
            auto f = few->find(Lower(uid));
            if (f != few->end()) {
                FewRecord const& r = f->second;
                if (m_header) lines.push_back({ r.malicious ? kMalicious : kHeader, {}, false });
                int taken = 0;
                for (auto const& raw : r.tags) {
                    if (taken >= m_maxTags) break;
                    Tag t;
                    std::string body = SplitFx(raw, t.fx);
                    if (body.find_first_not_of(" \t") == std::string::npos) continue;
                    if (m_filter && IsAbusive(body)) continue;
                    ++taken;
                    if (body.find('<') != std::string::npos) lines.push_back({ body, {}, false });   // pre-styled: static
                    else { t.text = body; lines.push_back({ "", t, true }); }
                }
                if (m_big && r.bigActive && !r.big.empty()) {
                    std::string fx;
                    std::string body = SplitFx(r.big, fx);
                    lines.push_back({ r.size + body, {}, false });
                }
            }
        }
        if (m_va)
            for (auto& t : VaTagsOf(uid)) {
                if (t.fx == "code") {
                    // TAG CODE: the member's own markup, drawn as written once the whitelist passed it
                    std::string code = TagCode::Sanitize(t.text);
                    if (!code.empty()) lines.push_back({ code, {}, false });
                } else
                    lines.push_back({ "", t, true });
            }
        // PLAYER FREEZE (3.9.528): a player frozen on your screen says so over their nameplate.
        if (PlayerFreezeModule::IsFrozen(uid)) lines.push_back({ "<color=#38BDF8><b>FROZEN</b></color>", {}, false });
        // CRASH WATCH (3.9.555): nothing has reached us from this player for a while -- their game
        // crashed or lost its connection. The seconds ride along because this is inferred from
        // silence, not reported by them (crashwatch.hpp).
        if (CrashWatchModule::OnNameplate() && CrashWatchModule::IsCrashed(uid)) {
            int secs = CrashWatchModule::SilentSeconds(uid);
            std::string t = "<color=#FF6B6B><b>CRASHED</b>";
            if (secs > 0) t += " <size=80%>" + std::to_string(secs) + "s</size>";
            lines.push_back({ t + "</color>", {}, false });
        }
        if (lines.empty()) continue;
        seen.insert(uid);

        // NOT THE FEWTAGS VERSION (perf pass, 2026-10-10): every refresh bumped it even with identical tags, and every
        // stack of every player was dropped and rebuilt in one tick (~120 ms every UpdateMinutes). The sig already
        // carries every line's text, effect, colour and style, so a real change still rebuilds the stack.
        std::string sig = std::to_string(reinterpret_cast<uintptr_t>(cgo));
        for (auto const& l : lines)
            sig += l.data ? std::string("|\x02") : "|" + l.raw + "\x1f" + l.tag.text + "\x1f" + l.tag.fx + l.tag.color + (l.tag.b ? "b" : "") + (l.tag.i ? "i" : "") + (l.tag.u ? "u" : "");

        Set& s = m_sets[uid];
        bool alive = !s.plates.empty();
        for (auto& p : s.plates) if (!Unity::IsAlive(p->go.Get())) { alive = false; break; }
        if (alive && s.sig == sig) {
            // Same rows: the data plates' text is rewritten in place (position, status, avatar).
            for (size_t k = 0; k < lines.size() && k < s.plates.size(); ++k) {
                Plate& pl = *s.plates[k];
                if (!lines[k].data || pl.shown == lines[k].raw) continue;
                if (void* t = pl.tmp.Get(); Unity::IsAlive(t)) Unity::SetTmpText(t, lines[k].raw.c_str());
                pl.shown = lines[k].raw;
            }
            shown += static_cast<int>(s.plates.size());
            continue;
        }

        Drop(s);
        s.sig = sig;
        for (size_t k = 0; k < lines.size(); ++k) {
            auto pl = std::make_unique<Plate>();
            Line const& l = lines[k];
            std::string first = l.engine ? Wrap(l.tag.text, l.tag, true) : l.raw;
            if (!MakePlate(cgo, static_cast<int>(k), first, *pl)) break;
            if (l.engine) {
                pl->tag = l.tag;
                pl->glyphs = Glyphs(l.tag.text);
                pl->animated = IsAnimated(l.tag.fx);
            } else {
                pl->rawMarkup = true;
                pl->built = true;
                pl->data = l.data;
            }
            s.plates.push_back(std::move(pl));
        }
        shown += static_cast<int>(s.plates.size());
    }

    // Players who left, or whose tags are gone.
    for (auto it = m_sets.begin(); it != m_sets.end();) {
        if (seen.count(it->first)) { ++it; continue; }
        Drop(it->second);
        it = m_sets.erase(it);
    }
    if (m_owners.size() > 256) m_owners.clear();

    if (shown != m_lastShown) {
        m_lastShown = shown;
        Log::Writef("Info", OBF("[NameTags] %d tag line(s) on %zu player(s); FewTags db %zu record(s)."),
                    shown, m_sets.size(), few ? few->size() : static_cast<size_t>(0));
    }
}

// The C# effect engine, per plate. Static effects are composed once; animated ones every tick.
void NameTagsModule::Animate(double now) {
    float t = static_cast<float>(now);
    for (auto& [uid, s] : m_sets) {
        for (auto& pp : s.plates) {
            Plate& p = *pp;
            if (p.rawMarkup || (p.built && !p.animated)) continue;
            void* tmp = p.tmp.Get();
            if (!Unity::IsAlive(tmp)) continue;
            Tag const& tag = p.tag;
            auto const& g = p.glyphs;
            int n = static_cast<int>(g.size());
            if (n == 0) { p.built = true; continue; }
            std::string out;
            bool write = true;
            std::string const& fx = tag.fx;

            if (fx == "scroll") {
                std::vector<std::string> pad = g;
                pad.insert(pad.end(), 3, " ");
                size_t off = static_cast<size_t>(t * 6.f) % pad.size();
                out = Wrap(Join(pad, off, pad.size() - off) + Join(pad, 0, off), tag, true);
            } else if (fx == "cyln") {
                int pos = PingPong(t * 8.f, n);
                std::string base = tag.color.empty() ? "#FFFFFF" : tag.color;
                for (int i = 0; i < n; ++i) out += "<color=" + (i == pos ? std::string("#FF2A2A") : base) + ">" + g[static_cast<size_t>(i)] + "</color>";
                out = Wrap(out, tag, false);
            } else if (fx == "lbl") {
                int keep = std::clamp(PingPong(t * 5.f, n + 1), 0, n);
                out = Wrap(Join(g, 0, static_cast<size_t>(keep)), tag, true);
            } else if (fx == "rain" || fx == "rainbow" || fx == "sr") {
                int step = static_cast<int>(t * 10.f);
                for (int i = 0; i < n; ++i) {
                    float r, gg, b;
                    if (fx == "sr") Hsv(Repeat(t * 0.35f + i * 0.06f, 1.f), 0.85f, 1.f, r, gg, b);
                    else Hsv(Repeat((step + i) / 7.f, 1.f), 1.f, 1.f, r, gg, b);
                    out += "<color=#" + Hex6(r, gg, b) + ">" + g[static_cast<size_t>(i)] + "</color>";
                }
                out = Wrap(out, tag, false);
            } else if (fx == "pulse" || fx == "wave") {
                for (int i = 0; i < n; ++i) {
                    float k = std::max(0.f, std::sin(t * 5.f - i * 0.7f));
                    out += "<size=" + std::to_string(100 + static_cast<int>(k * 60.f)) + "%>" + g[static_cast<size_t>(i)] + "</size>";
                }
                out = Wrap(out, tag, true);
            } else if (fx == "jump") {
                for (int i = 0; i < n; ++i) {
                    float off = std::max(0.f, std::sin(t * 6.f - i * 0.5f)) * 0.35f;
                    out += "<voffset=" + F3(off) + "em>" + g[static_cast<size_t>(i)] + "</voffset>";
                }
                out = Wrap(out, tag, true);
            } else if (fx == "shake") {
                for (int i = 0; i < n; ++i) {
                    float off = std::sin(t * 30.f + i * 2.3f) * 0.09f;
                    out += "<voffset=" + F3(off * 0.5f) + "em><cspace=" + F3(off) + "em>" + g[static_cast<size_t>(i)] + "</cspace></voffset>";
                }
                out = Wrap(out, tag, true);
            } else if (fx == "gt") {
                float head = Repeat(t * 6.f, n + 4.f);
                for (int i = 0; i < n; ++i) {
                    float d = std::clamp(1.f - std::fabs(head - i) / 2.5f, 0.f, 1.f);
                    float v = (255.f + (40.f - 255.f) * d) / 255.f;
                    out += "<color=#" + Hex6(v, v, v) + ">" + g[static_cast<size_t>(i)] + "</color>";
                }
                out = Wrap(out, tag, false);
            } else if (fx == "blink") {
                if (!p.built) out = Wrap(tag.text, tag, true); else write = false;
                SetTmpAlpha(tmp, Repeat(t, 0.8f) < 0.4f ? 1.f : 0.1f);
            } else if (fx == "glitch") {
                static char const kJunk[] = "!@#$%^&*?/\\|=+~";
                constexpr int kJunkLen = static_cast<int>(sizeof kJunk - 1);
                int bucket = static_cast<int>(t * 12.f);
                std::string base = tag.color.empty() ? "#FFFFFF" : tag.color;
                for (int i = 0; i < n; ++i) {
                    int32_t h = static_cast<int32_t>(static_cast<uint32_t>(bucket) * 73856093u) ^ static_cast<int32_t>(static_cast<uint32_t>(i) * 19349663u);
                    bool hit = ((h >> 5) & 7) == 0;
                    int pick = (h & 0x7FFFFFFF) % kJunkLen;
                    if (hit) out += std::string("<color=#8CFF8C>") + kJunk[pick] + "</color>";
                    else out += "<color=" + base + ">" + g[static_cast<size_t>(i)] + "</color>";
                }
                out = Wrap(out, tag, false);
                uint32_t a = static_cast<uint32_t>(bucket) * 2654435761u;
                SetTmpAlpha(tmp, ((a >> 7) & 15) == 0 ? 0.55f : 1.f);
            } else if (fx == "grad") {
                out = Wrap(Gradient(g), tag, false);
            } else if (fx == "glow") {
                if (!p.built) out = Wrap(tag.text, tag, false); else write = false;
                float base[3] = { 1, 1, 1 };
                ParseColor(tag.color, base);
                float k = (std::sin(t * 3.f) + 1.f) * 0.5f;
                float c[3];
                for (int q = 0; q < 3; ++q) c[q] = base[q] * 0.55f + (1.f - base[q] * 0.55f) * k;
                SetGraphicColor(tmp, c[0], c[1], c[2], 1.f);
            } else {
                out = Wrap(tag.text, tag, true);
            }

            if (write && out != p.shown) { Unity::SetTmpText(tmp, out.c_str()); p.shown = out; }
            p.built = true;
        }
    }
}

// VRChat switches the GroupPill off when a nameplate changes state (seen live: every tag of a
// player vanished after their plate collapsed), and the clone's pill goes with it. Put back.
void NameTagsModule::KeepVisible() {
    for (auto& [uid, s] : m_sets)
        for (auto& p : s.plates)
            if (void* pill = p->pill.Get(); Unity::IsAlive(pill) && !Unity::ActiveSelf(pill)) Unity::SetActive(pill, true);
}

void NameTagsModule::OnUpdate() {
    double now = Engine::Time();
    if (now >= m_nextKeep) {
        m_nextKeep = now + 0.25;
        KeepVisible();
    }
    if (now >= m_nextApply) {
        m_nextApply = now + 1.0;
        {
            std::lock_guard<std::mutex> lk(m_urlLock);
            if (m_urlForWorker != m_fewUrl) { m_urlForWorker = m_fewUrl; m_fetchNow.store(true); }
        }
        ApplyPass();
    }
    // 15 Hz: a per-glyph recomposition forces a TMP mesh rebuild, so every frame would cost
    // milliseconds for motion nobody can see.
    if (now >= m_nextAnim) {
        m_nextAnim = now + 1.0 / 15.0;
        Animate(now);
    }
}

}
