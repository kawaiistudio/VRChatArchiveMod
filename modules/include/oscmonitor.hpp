#pragma once
#include "minijson.hpp"
#include "module.hpp"

#include <string>

namespace VRCA {

    // OSC MONITOR -- every OSC message exchanged between the apps of THIS PC, read while they all run.
    //
    // Nothing is proxied and no port is taken: VRChat keeps 9000/9001, the haptics / toy / OSC apps and
    // the client keep theirs. The mod only WATCHES the local traffic: Npcap's loopback adapter
    // (installed with Wireshark, loopback support on) hands a copy of every UDP datagram sent to
    // 127.0.0.1 to a worker thread, which keeps the ones that decode as OSC (a "/address ,types args"
    // message or a "#bundle"), whatever their port -- OSCQuery's random ports included.
    //
    // Read through the live inspector (and so the MCP): osc_sniff (start / stop), osc_log (the
    // messages since the last read, filterable), osc_stats (flows, busiest addresses, rates). On by
    // default; switching the module off stops the capture.
    class OscMonitorModule : public Module {
    public:
        OscMonitorModule();
        void OnUpdate()  override;
        void OnDisable() override;
    private:
        bool m_started = false;
        double m_nextLog = 0;
    };

    namespace OscMonitor {
        std::string CmdSniff(MiniJson::Value const& p);
        std::string CmdLog(MiniJson::Value const& p);
        std::string CmdStats(MiniJson::Value const& p);
        // A snapshot for other modules: the latest value of every address containing `addressFilter`,
        // seen within `sinceT` on the monotonic clock (sinceT <= 0 = all). JSON array of
        // {address, types, value, count, lastAgoS}.
        std::string Snapshot(std::string const& addressFilter, double sinceT);
        // Monotonic time of the last /avatar/change seen (0 = none yet): the worn avatar's load.
        double LastAvatarChange();
    }
}
