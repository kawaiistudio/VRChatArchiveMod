#include "oscmonitor.hpp"
#include "obf.hpp"
#include "engine.hpp"
#include "log.hpp"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace VRCA {

// ---------------------------------------------------------------- wpcap (Npcap), bound at runtime
namespace {
    struct timeval_p { long sec; long usec; };
    struct pcap_pkthdr { timeval_p ts; unsigned caplen; unsigned len; };
    struct pcap_if { pcap_if* next; char* name; char* desc; void* addrs; unsigned flags; };
    struct bpf_program { unsigned len; void* insns; };

    struct Pcap {
        HMODULE dll = nullptr;
        int  (*findalldevs)(pcap_if**, char*) = nullptr;
        void (*freealldevs)(pcap_if*) = nullptr;
        void*(*create)(char const*, char*) = nullptr;
        int  (*set_snaplen)(void*, int) = nullptr;
        int  (*set_promisc)(void*, int) = nullptr;
        int  (*set_timeout)(void*, int) = nullptr;
        int  (*set_immediate)(void*, int) = nullptr;
        int  (*set_buffer)(void*, int) = nullptr;
        int  (*activate)(void*) = nullptr;
        char*(*geterr)(void*) = nullptr;
        int  (*datalink)(void*) = nullptr;
        int  (*compile)(void*, bpf_program*, char const*, int, unsigned) = nullptr;
        int  (*setfilter)(void*, bpf_program*) = nullptr;
        void (*freecode)(bpf_program*) = nullptr;
        int  (*next_ex)(void*, pcap_pkthdr**, unsigned char const**) = nullptr;
        void (*breakloop)(void*) = nullptr;
        void (*close)(void*) = nullptr;
        bool ok = false;

        bool Load() {
            if (dll) return ok;
            char win[MAX_PATH]; GetWindowsDirectoryA(win, MAX_PATH);
            std::string dir = std::string(win) + "\\System32\\Npcap";
            SetDllDirectoryA(dir.c_str());
            dll = LoadLibraryA((dir + "\\wpcap.dll").c_str());
            if (!dll) dll = LoadLibraryA("wpcap.dll");
            SetDllDirectoryA(nullptr);
            if (!dll) return false;
            auto G = [&](auto& fn, char const* name) { fn = reinterpret_cast<std::decay_t<decltype(fn)>>(GetProcAddress(dll, name)); return fn != nullptr; };
            ok = G(findalldevs, "pcap_findalldevs") & G(freealldevs, "pcap_freealldevs") & G(create, "pcap_create") &
                 G(set_snaplen, "pcap_set_snaplen") & G(set_promisc, "pcap_set_promisc") & G(set_timeout, "pcap_set_timeout") &
                 G(set_immediate, "pcap_set_immediate_mode") & G(set_buffer, "pcap_set_buffer_size") & G(activate, "pcap_activate") &
                 G(geterr, "pcap_geterr") & G(datalink, "pcap_datalink") & G(compile, "pcap_compile") & G(setfilter, "pcap_setfilter") &
                 G(freecode, "pcap_freecode") & G(next_ex, "pcap_next_ex") & G(breakloop, "pcap_breakloop") & G(close, "pcap_close");
            return ok;
        }
    };
    Pcap g_pcap;

    // ------------------------------------------------------------ OSC decoding
    std::string J(std::string const& s) {
        std::string o = "\"";
        for (unsigned char c : s) {
            switch (c) {
                case '"': o += "\\\""; break;
                case '\\': o += "\\\\"; break;
                case '\n': o += "\\n"; break;
                case '\r': o += "\\r"; break;
                case '\t': o += "\\t"; break;
                default:
                    if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); o += b; }
                    else o += static_cast<char>(c);
            }
        }
        return o + "\"";
    }

    bool OscStr(unsigned char const* b, size_t n, size_t& i, std::string& out) {
        size_t start = i;
        while (i < n && b[i]) ++i;
        if (i >= n) return false;
        out.assign(reinterpret_cast<char const*>(b + start), i - start);
        i = (i + 4) & ~size_t(3);   // past the null, to the 4-byte boundary
        return i <= n;
    }
    float BE32f(unsigned char const* b) { uint32_t v = (uint32_t(b[0]) << 24) | (b[1] << 16) | (b[2] << 8) | b[3]; float f; std::memcpy(&f, &v, 4); return f; }
    int32_t BE32(unsigned char const* b) { return int32_t((uint32_t(b[0]) << 24) | (b[1] << 16) | (b[2] << 8) | b[3]); }

    // One OSC message's args as a JSON array string; false if it does not decode.
    bool DecodeMessage(unsigned char const* b, size_t n, std::string& address, std::string& types, std::string& argsJson) {
        size_t i = 0;
        if (n < 4 || b[0] != '/') return false;
        if (!OscStr(b, n, i, address)) return false;
        if (i >= n) { types.clear(); argsJson = "[]"; return true; }
        std::string tag;
        if (!OscStr(b, n, i, tag) || tag.empty() || tag[0] != ',') return false;
        types = tag.substr(1);
        std::string a = "[";
        bool first = true;
        auto comma = [&] { if (!first) a += ','; first = false; };
        for (char t : types) {
            switch (t) {
                case 'i': if (i + 4 > n) return false; comma(); a += std::to_string(BE32(b + i)); i += 4; break;
                case 'f': { if (i + 4 > n) return false; comma(); char buf[32]; std::snprintf(buf, sizeof buf, "%.6g", BE32f(b + i)); a += buf; i += 4; break; }
                case 's': case 'S': { std::string s; if (!OscStr(b, n, i, s)) return false; comma(); a += J(s); break; }
                case 'T': comma(); a += "true"; break;
                case 'F': comma(); a += "false"; break;
                case 'N': comma(); a += "null"; break;
                case 'I': comma(); a += "\"inf\""; break;
                case 'b': { if (i + 4 > n) return false; int32_t ln = BE32(b + i); i += 4; if (ln < 0 || i + size_t(ln) > n) return false; comma(); a += "{\"blob\":" + std::to_string(ln) + "}"; i = (i + ln + 3) & ~size_t(3); break; }
                case 'h': case 't': case 'd': if (i + 8 > n) return false; comma(); a += (t == 'd') ? "0" : std::to_string(int64_t((uint64_t(BE32(b + i)) << 32) | uint32_t(BE32(b + i + 4)))); i += 8; break;
                case 'c': case 'r': case 'm': if (i + 4 > n) return false; comma(); a += std::to_string(BE32(b + i)); i += 4; break;
                case '[': case ']': break;
                default: return false;
            }
            if (i > n) return false;
        }
        argsJson = a + "]";
        return true;
    }

    struct Rec { uint64_t seq; double t; std::string src, dst, address, types, args; bool bundle; };

    // Every OSC message in one OSC packet, appended to out.
    bool DecodePacket(unsigned char const* b, size_t n, double t, std::string const& src, std::string const& dst,
                      std::vector<Rec>& out, bool bundle, int depth) {
        if (depth > 8 || n < 4) return false;
        if (n >= 8 && std::memcmp(b, "#bundle\0", 8) == 0) {
            size_t i = 16;   // skip "#bundle\0" + 8-byte timetag
            bool any = false;
            while (i + 4 <= n) {
                int32_t ln = BE32(b + i); i += 4;
                if (ln <= 0 || i + size_t(ln) > n) break;
                any |= DecodePacket(b + i, ln, t, src, dst, out, true, depth + 1);
                i += ln;
            }
            return any;
        }
        std::string address, types, args;
        if (!DecodeMessage(b, n, address, types, args)) return false;
        out.push_back({ 0, t, src, dst, address, types, args, bundle });
        return true;
    }

    // ------------------------------------------------------------ the capture
    std::mutex              g_lock;
    std::deque<Rec>         g_recs;
    size_t                  g_cap = 50000;
    uint64_t                g_seq = 0, g_cursor = 0;
    double                  g_lastAvatarChangeT = 0;   /* when the worn avatar was last put on (/avatar/change) */
    uint64_t                g_pkts = 0, g_nonOsc = 0;
    double                  g_startAt = 0.0;
    std::string             g_adapter, g_startErr;
    struct AddrStat { uint64_t count; double first, last; std::string args, flow, types; };
    std::unordered_map<std::string, AddrStat> g_byAddr;
    struct FlowStat { uint64_t msgs, bytes; };
    std::unordered_map<std::string, FlowStat> g_byFlow;

    std::thread             g_worker;
    std::atomic<bool>       g_run{ false };
    void*                   g_handle = nullptr;

    std::string IpPort(unsigned char const* ip, unsigned port) {
        char b[32]; std::snprintf(b, sizeof b, "%u.%u.%u.%u:%u", ip[0], ip[1], ip[2], ip[3], port);
        return b;
    }

    void Handle(unsigned char const* f, size_t n, int dlt, double t) {
        // Loopback (DLT_NULL): 4-byte address family, then the IP packet.
        unsigned char const* ip; size_t iplen;
        if (dlt == 0) { if (n < 4) return; if (f[0] != 2) return; ip = f + 4; iplen = n - 4; }   // AF_INET only
        else if (dlt == 1) { if (n < 14) return; unsigned et = (f[12] << 8) | f[13]; if (et != 0x0800) return; ip = f + 14; iplen = n - 14; }
        else return;
        if (iplen < 20 || (ip[0] >> 4) != 4) return;
        size_t ihl = (ip[0] & 0x0F) * 4;
        if (ip[9] != 17 || iplen < ihl + 8) return;                 // UDP only
        if (((ip[6] << 8) | ip[7]) & 0x1FFF) return;                // a later fragment: no UDP header here
        unsigned char const* udp = ip + ihl;
        unsigned sport = (udp[0] << 8) | udp[1], dport = (udp[2] << 8) | udp[3];
        unsigned ulen = (udp[4] << 8) | udp[5];
        size_t plen = (ulen >= 8 && ulen <= iplen - ihl) ? ulen - 8 : (iplen - ihl - 8);
        unsigned char const* payload = udp + 8;

        std::string src = IpPort(ip + 12, sport), dst = IpPort(ip + 16, dport);
        std::vector<Rec> msgs;
        DecodePacket(payload, plen, t, src, dst, msgs, false, 0);

        std::lock_guard lock(g_lock);
        ++g_pkts;
        if (msgs.empty()) { ++g_nonOsc; return; }
        std::string flow = src + " -> " + dst;
        auto& fs = g_byFlow[flow]; fs.msgs += msgs.size(); fs.bytes += plen;
        for (auto& m : msgs) {
            m.seq = ++g_seq;
            if (m.address == "/avatar/change") g_lastAvatarChangeT = t;
            auto it = g_byAddr.find(m.address);
            if (it == g_byAddr.end()) g_byAddr[m.address] = { 1, t, t, m.args, flow, m.types };
            else { ++it->second.count; it->second.last = t; it->second.args = m.args; it->second.flow = flow; it->second.types = m.types; }
            g_recs.push_back(std::move(m));
            if (g_recs.size() > g_cap) g_recs.pop_front();
        }
    }

    void Worker() {
        pcap_pkthdr* hdr = nullptr; unsigned char const* data = nullptr;
        int dlt = g_pcap.datalink(g_handle);
        while (g_run.load()) {
            int rc = g_pcap.next_ex(g_handle, &hdr, &data);
            if (rc == 0) continue;
            if (rc < 0) break;
            Handle(data, hdr->caplen, dlt, hdr->ts.sec + hdr->ts.usec / 1e6);
        }
    }

    bool Start(uint64_t cap, std::string& err) {
        if (g_run.load()) return true;
        if (!g_pcap.Load()) { err = "Npcap is not installed (no wpcap.dll in System32\\Npcap) -- install it from npcap.com with loopback support"; return false; }
        char ebuf[512] = { 0 };
        pcap_if* devs = nullptr;
        if (g_pcap.findalldevs(&devs, ebuf) != 0 || !devs) { err = std::string("pcap_findalldevs: ") + ebuf; return false; }
        std::string name, desc;
        for (pcap_if* d = devs; d; d = d->next) {
            std::string nm = d->name ? d->name : "", ds = d->desc ? d->desc : "";
            std::string low = nm + ds;
            for (char& c : low) c = static_cast<char>(tolower(c));
            if (low.find("loopback") != std::string::npos) { name = nm; desc = ds; break; }
        }
        if (name.empty()) { g_pcap.freealldevs(devs); err = "no Npcap loopback adapter (reinstall Npcap with 'Support loopback traffic')"; return false; }

        void* h = g_pcap.create(name.c_str(), ebuf);
        g_pcap.freealldevs(devs);
        if (!h) { err = std::string("pcap_create: ") + ebuf; return false; }
        g_pcap.set_snaplen(h, 65535);
        g_pcap.set_promisc(h, 0);
        g_pcap.set_timeout(h, 100);
        g_pcap.set_immediate(h, 1);
        g_pcap.set_buffer(h, 16 << 20);
        if (g_pcap.activate(h) < 0) { err = std::string("pcap_activate: ") + (g_pcap.geterr(h) ? g_pcap.geterr(h) : "?"); g_pcap.close(h); return false; }
        bpf_program prog{};
        if (g_pcap.compile(h, &prog, "udp", 1, 0xFFFFFFFF) == 0) { g_pcap.setfilter(h, &prog); g_pcap.freecode(&prog); }

        {
            std::lock_guard lock(g_lock);
            g_recs.clear(); g_byAddr.clear(); g_byFlow.clear();
            g_cap = cap; g_seq = g_cursor = 0; g_pkts = g_nonOsc = 0;
            g_startAt = Engine::Time(); g_adapter = desc.empty() ? name : desc; g_startErr.clear();
        }
        g_handle = h;
        g_run.store(true);
        g_worker = std::thread(&Worker);
        return true;
    }

    void Stop() {
        if (!g_run.exchange(false)) return;
        if (g_handle) g_pcap.breakloop(g_handle);
        if (g_worker.joinable()) g_worker.join();
        if (g_handle) { g_pcap.close(g_handle); g_handle = nullptr; }
    }

    std::string Err(std::string const& m) { return "{\"ok\":false,\"error\":" + J(m) + "}"; }
    bool Contains(std::string const& hay, std::string const& needle) {
        if (needle.empty()) return true;
        std::string a = hay, b = needle;
        for (char& c : a) c = static_cast<char>(tolower(c));
        for (char& c : b) c = static_cast<char>(tolower(c));
        return a.find(b) != std::string::npos;
    }
}

// ---------------------------------------------------------------- inspector commands
namespace OscMonitor {

std::string CmdSniff(MiniJson::Value const& p) {
    if (p.Has("on") && !p.Bool("on", true)) { Stop(); return "{\"ok\":true,\"running\":false}"; }
    uint64_t cap = static_cast<uint64_t>(p.Int("buffer", 50000));
    if (cap < 1000) cap = 1000;
    std::string err;
    if (!Start(cap, err)) return Err(err);
    std::lock_guard lock(g_lock);
    return "{\"ok\":true,\"running\":true,\"adapter\":" + J(g_adapter) + "}";
}

std::string CmdLog(MiniJson::Value const& p) {
    long long maxN = p.Int("max", 200); if (maxN < 1) maxN = 1; if (maxN > 5000) maxN = 5000;
    std::string address = p.Str("address"), portS;
    long long port = p.Int("port", 0);
    bool changesOnly = p.Bool("changesOnly", false), peek = p.Bool("peek", false);
    bool haveSince = p.Has("since");
    uint64_t since = static_cast<uint64_t>(p.Int("since", 0));
    std::vector<std::string> excl;
    if (auto* e = p.Get("exclude"); e && e->IsArr()) for (auto const& x : e->items) if (x.IsStr()) excl.push_back(x.s);

    std::lock_guard lock(g_lock);
    uint64_t start = haveSince ? since : g_cursor;
    std::unordered_map<std::string, std::string> lastArgs;
    std::string o = "{\"ok\":true,\"running\":" + std::string(g_run.load() ? "true" : "false") + ",\"messages\":[";
    long long n = 0; uint64_t lastSeq = start; bool first = true;
    for (auto const& r : g_recs) {
        if (r.seq <= start) continue;
        lastSeq = r.seq;
        if (!Contains(r.address, address)) continue;
        if (!excl.empty()) { bool drop = false; for (auto& e : excl) if (Contains(r.address, e)) { drop = true; break; } if (drop) continue; }
        if (port) { std::string suffix = ":" + std::to_string(port); if (r.src.size() < suffix.size() || r.src.compare(r.src.size() - suffix.size(), suffix.size(), suffix) != 0) { if (r.dst.size() < suffix.size() || r.dst.compare(r.dst.size() - suffix.size(), suffix.size(), suffix) != 0) continue; } }
        if (changesOnly) { std::string key = r.address + "|" + r.src + "|" + r.dst; auto it = lastArgs.find(key); if (it != lastArgs.end() && it->second == r.args) continue; lastArgs[key] = r.args; }
        if (!first) o += ','; first = false;
        o += "{\"seq\":" + std::to_string(r.seq) + ",\"t\":" + std::to_string(r.t) + ",\"src\":" + J(r.src) +
             ",\"dst\":" + J(r.dst) + ",\"address\":" + J(r.address) + ",\"types\":" + J(r.types) + ",\"args\":" + r.args;
        if (r.bundle) o += ",\"bundle\":true";
        o += "}";
        if (++n >= maxN) { lastSeq = r.seq; break; }
    }
    bool more = !g_recs.empty() && g_recs.back().seq > lastSeq;
    if (!peek) g_cursor = lastSeq;
    uint64_t oldest = g_recs.empty() ? 0 : g_recs.front().seq;
    o += "],\"next\":" + std::to_string(lastSeq) + ",\"more\":" + (more ? "true" : "false") +
         ",\"oldestKept\":" + std::to_string(oldest) + "}";
    return o;
}

double LastAvatarChange() { std::lock_guard lock(g_lock); return g_lastAvatarChangeT; }

// The worn avatar's live parameters for other modules's capture file (see oscmonitor.hpp).
std::string Snapshot(std::string const& addr, double sinceT) {
    double now = Engine::Time();
    std::lock_guard lock(g_lock);
    std::string o = "["; bool first = true;
    for (auto const& kv : g_byAddr) {
        if (!Contains(kv.first, addr)) continue;
        if (sinceT > 0.0 && kv.second.last < sinceT) continue;
        if (!first) o += ','; first = false;
        o += "{\"address\":" + J(kv.first) + ",\"types\":" + J(kv.second.types)
           + ",\"value\":" + (kv.second.args.empty() ? std::string("[]") : kv.second.args)
           + ",\"count\":" + std::to_string(kv.second.count)
           + ",\"lastAgoS\":" + std::to_string(now - kv.second.last) + "}";
    }
    return o + "]";
}

std::string CmdStats(MiniJson::Value const& p) {
    long long top = p.Int("top", 40); if (top < 1) top = 1;
    std::string address = p.Str("address");
    double now = Engine::Time();
    std::lock_guard lock(g_lock);
    std::vector<AddrStat const*> rows; std::vector<std::string> keys;
    for (auto const& kv : g_byAddr) { if (!Contains(kv.first, address)) continue; rows.push_back(&kv.second); keys.push_back(kv.first); }
    std::vector<size_t> order(rows.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return rows[a]->count > rows[b]->count; });

    std::string o = "{\"ok\":true,\"running\":" + std::string(g_run.load() ? "true" : "false") + ",\"adapter\":" + J(g_adapter) +
        ",\"seconds\":" + std::to_string(g_startAt > 0 ? now - g_startAt : 0.0) +
        ",\"packets\":" + std::to_string(g_pkts) + ",\"nonOsc\":" + std::to_string(g_nonOsc) +
        ",\"oscMessages\":" + std::to_string(g_seq) + ",\"addresses\":" + std::to_string(g_byAddr.size());
    o += ",\"flows\":[";
    std::vector<std::pair<std::string, FlowStat>> flows(g_byFlow.begin(), g_byFlow.end());
    std::sort(flows.begin(), flows.end(), [](auto const& a, auto const& b) { return a.second.msgs > b.second.msgs; });
    for (size_t i = 0; i < flows.size() && i < 20; ++i) { if (i) o += ','; o += "{\"flow\":" + J(flows[i].first) + ",\"messages\":" + std::to_string(flows[i].second.msgs) + ",\"bytes\":" + std::to_string(flows[i].second.bytes) + "}"; }
    o += "],\"top\":[";
    for (long long i = 0; i < static_cast<long long>(order.size()) && i < top; ++i) {
        auto const* a = rows[order[i]];
        if (i) o += ',';
        double span = a->last - a->first; if (span < 1e-3) span = 1e-3;
        o += "{\"address\":" + J(keys[order[i]]) + ",\"count\":" + std::to_string(a->count) +
             ",\"perSecond\":" + std::to_string(a->count > 1 ? a->count / span : 0.0) +
             ",\"lastAgoS\":" + std::to_string(now - a->last) + ",\"lastArgs\":" + a->args + ",\"flow\":" + J(a->flow) + "}";
    }
    return o + "]}";
}

}

// ---------------------------------------------------------------- module (owns the capture's life)
OscMonitorModule::OscMonitorModule()
    : Module("OSC Monitor", "watches every OSC message between the apps of this PC (read it through osc_sniff / osc_log / osc_stats)")
{
    m_enabled = true;
}

void OscMonitorModule::OnUpdate() {
    if (!m_started) {
        m_started = true;
        std::string err;
        if (Start(50000, err)) Log::Writef("Info", OBF("[OSC MONITOR] watching OSC on this PC's loopback (%s)."), g_adapter.c_str());
        else Log::Writef("Warning", OBF("[OSC MONITOR] OSC capture not started: %s"), err.c_str());
    }
    // a heartbeat so the capture is visible in the mod log, like the other subsystems
    double now = Engine::Time();
    if (g_run.load() && now >= m_nextLog) {
        m_nextLog = now + 15.0;
        unsigned long long addrs = 0, params = 0, msgs = 0;
        { std::lock_guard lock(g_lock); addrs = g_byAddr.size(); msgs = g_seq;
          for (auto const& kv : g_byAddr) if (Contains(kv.first, "/avatar/parameters/")) ++params; }
        Log::Writef("Info", OBF("[OSC MONITOR] loopback: %llu address(es), %llu message(s), %llu worn-avatar parameter(s)."), addrs, msgs, params);
    }
}

void OscMonitorModule::OnDisable() {
    Stop();
    m_started = false;
    Log::Info(OBF("[OSC MONITOR] OSC capture stopped."));
}

}
