#pragma once

#include "lines-parser.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace benchforccas
{

inline std::string
ToLowerAscii(std::string s)
{
    for (char& c : s)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

inline std::string
ToUpperAscii(std::string s)
{
    for (char& c : s)
    {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return s;
}

inline bool
EndsWithAscii(const std::string& s, const std::string& suffix)
{
    if (s.size() < suffix.size())
    {
        return false;
    }
    return s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

inline bool
IsHalfDuplexTracePath(const std::string& path)
{
    const std::string lower = ToLowerAscii(path);
    return EndsWithAscii(lower, ".hd.csv") || EndsWithAscii(lower, ".wireless.csv");
}

inline bool
IsWifiTech(const std::string& tech)
{
    const std::string up = ToUpperAscii(tech);
    return up.rfind("WIFI", 0) == 0;
}

inline bool
IsCellularTech(const std::string& tech)
{
    const std::string up = ToUpperAscii(tech);
    return up.rfind("LTE", 0) == 0 || up.rfind("NR", 0) == 0 || up.rfind("CELL", 0) == 0;
}

inline bool
IsTddTech(const std::string& tech)
{
    const std::string up = ToUpperAscii(tech);
    return up.find("TDD") != std::string::npos || up == "NR";
}

inline uint32_t
ParseHoldEventMs(const std::string& event)
{
    const std::string up = ToUpperAscii(event);
    const size_t pos = up.find("HOLD_");
    if (pos == std::string::npos)
    {
        return 0;
    }
    size_t p = pos + 5;
    size_t end = p;
    while (end < up.size() && std::isdigit(static_cast<unsigned char>(up[end])))
    {
        ++end;
    }
    if (end == p)
    {
        return 35U;
    }
    try
    {
        return static_cast<uint32_t>(std::stoul(up.substr(p, end - p)));
    }
    catch (...)
    {
        return 35U;
    }
}

inline bool
IsFlushEvent(const std::string& event)
{
    const std::string up = ToUpperAscii(event);
    return up.find("FLUSH") != std::string::npos || up.find("HARD_") != std::string::npos;
}

struct HdWirelessRow
{
    int64_t timeMs{0};
    std::string tech{"WIFI6"};
    std::string ssid{"WIFI_NET"};
    std::string apId{"AP0"};
    uint32_t freqMhz{5180};
    uint32_t bwMhz{80};
    double rssiDbm{-55.0};
    double sinrDb{25.0};
    double busyLoad{0.05};
    uint32_t bgUsers{0};
    std::string bgMode{"ELASTIC"};
    std::string apQdisc{"FIFO"};
    double tddUlRatio{0.0};
    uint64_t apQueuePkts{400};
    uint64_t staQueuePkts{200};
    std::string event;
    std::string comment;

    // Optional calibration hints parsed from `comment`
    double etaHd{0.85};
    double dlScale{1.0};
    double ulScale{1.0};
    double dlRefMbps{0.0};
    double ulRefMbps{0.0};
    double wakeMs{0.0};
    bool hasSlowSta{false};
};

struct ParsedHdTrace
{
    std::vector<HdWirelessRow> rows;
    int64_t endMs{0};
};

inline void
ParseHdCommentHints(const std::string& comment,
                    double& etaHd,
                    double& dlScale,
                    double& ulScale,
                    double& outDlRefMbps,
                    double& outUlRefMbps,
                    double& wakeMs,
                    bool& hasSlowSta)
{
    outDlRefMbps = 0.0;
    outUlRefMbps = 0.0;
    if (comment.empty())
    {
        return;
    }
    std::string norm = comment;
    for (char& c : norm)
    {
        if (c == ';' || c == '|' || c == '(' || c == ')')
        {
            c = ' ';
        }
    }
    if (ToLowerAscii(norm).find("slow_sta") != std::string::npos)
    {
        hasSlowSta = true;
    }
    std::istringstream iss(norm);
    std::string tok;
    while (iss >> tok)
    {
        const size_t eq = tok.find('=');
        if (eq == std::string::npos)
        {
            continue;
        }
        const std::string k = ToLowerAscii(tok.substr(0, eq));
        std::string v = ToLowerAscii(tok.substr(eq + 1));
        if (!v.empty() && v.back() == 'm')
        {
            v.pop_back();
        }
        else if (EndsWithAscii(v, "mbps"))
        {
            v = v.substr(0, v.size() - 4);
        }
        else if (EndsWithAscii(v, "ms"))
        {
            v = v.substr(0, v.size() - 2);
        }
        try
        {
            const double val = std::stod(v);
            if (!std::isfinite(val))
            {
                continue;
            }
            if (k == "eta_hd" && val > 0.1 && val <= 2.2)
            {
                etaHd = val;
            }
            else if (k == "dl_scale" && val > 0.05 && val <= 10.0)
            {
                dlScale = val;
            }
            else if (k == "ul_scale" && val > 0.05 && val <= 10.0)
            {
                ulScale = val;
            }
            else if (k == "dl_ref" && val > 0.0)
            {
                outDlRefMbps = val;
            }
            else if (k == "ul_ref" && val > 0.0)
            {
                outUlRefMbps = val;
            }
            else if (k == "wake_ms" && val >= 0.0)
            {
                wakeMs = val;
            }
        }
        catch (...)
        {
        }
    }
}

inline ParsedHdTrace
ParseHdCsv(const std::string& path)
{
    std::ifstream in(path);
    if (!in.good())
    {
        throw std::runtime_error("Cannot open Half-Duplex HD CSV: " + path);
    }

    ParsedHdTrace trace;
    std::string line;
    bool headerChecked = false;
    bool legacy14Col = false;
    int64_t prevMs = -1;
    HdWirelessRow state{};

    while (std::getline(in, line))
    {
        std::string trimmed = Trim(line);
        if (trimmed.empty() || trimmed[0] == '#')
        {
            continue;
        }
        auto cols = SplitCsvRow(trimmed);
        if (!headerChecked)
        {
            headerChecked = true;
            if (cols[0] == "time_ms" || cols[0] == "time")
            {
                if (cols.size() <= 14 && cols.size() >= 12 && cols[5] == "rssi_dbm")
                {
                    legacy14Col = true;
                }
                continue;
            }
        }

        const size_t minCols = legacy14Col ? 12 : 16;
        if (cols.size() < minCols)
        {
            throw std::runtime_error("HD CSV row has too few columns: " + trimmed);
        }

        const int64_t ms = ParseStrictInt64(cols[0], "time_ms");
        if (prevMs >= 0 && ms < prevMs)
        {
            throw std::runtime_error("HD CSV time_ms must be non-decreasing: " + cols[0]);
        }
        prevMs = ms;
        trace.endMs = std::max(trace.endMs, ms);

        HdWirelessRow cur = state;
        cur.timeMs = ms;
        cur.event.clear();
        cur.comment.clear();
        cur.dlRefMbps = 0.0;
        cur.ulRefMbps = 0.0;

        if (legacy14Col)
        {
            if (!cols[1].empty()) cur.tech = ToUpperAscii(cols[1]);
            if (!cols[2].empty()) cur.ssid = cols[2];
            if (!cols[3].empty()) cur.apId = cols[3];
            if (!cols[4].empty()) cur.freqMhz = static_cast<uint32_t>(ParseStrictInt64(cols[4], "freq_mhz"));
            cur.bwMhz = (cur.freqMhz >= 4900) ? 80U : (IsCellularTech(cur.tech) ? 40U : 20U);
            if (!cols[5].empty()) cur.rssiDbm = ParseStrictDouble(cols[5], "rssi_dbm");
            if (!cols[7].empty()) cur.sinrDb = ParseStrictDouble(cols[7], "sinr_db");
            if (!cols[10].empty()) cur.busyLoad = std::clamp(ParseStrictDouble(cols[10], "busy_load"), 0.0, 0.95);
            if (!cols[11].empty())
            {
                uint64_t q = static_cast<uint64_t>(ParseStrictInt64(cols[11], "ap_queue_pkts"));
                if (q > 0)
                {
                    cur.apQueuePkts = q;
                    cur.staQueuePkts = std::max<uint64_t>(64, q / 2);
                }
            }
            if (cols.size() > 12) cur.event = ToUpperAscii(cols[12]);
            if (cols.size() > 13) cur.comment = cols[13];
            if (IsTddTech(cur.tech) && cur.tddUlRatio <= 0.0) cur.tddUlRatio = 0.25;
        }
        else
        {
            if (!cols[1].empty()) cur.tech = ToUpperAscii(cols[1]);
            if (!cols[2].empty()) cur.ssid = cols[2];
            if (!cols[3].empty()) cur.apId = cols[3];
            if (!cols[4].empty()) cur.freqMhz = static_cast<uint32_t>(ParseStrictInt64(cols[4], "freq_mhz"));
            if (!cols[5].empty()) cur.bwMhz = static_cast<uint32_t>(ParseStrictInt64(cols[5], "bw_mhz"));
            if (!cols[6].empty()) cur.rssiDbm = ParseStrictDouble(cols[6], "rssi_dbm");
            if (!cols[7].empty()) cur.sinrDb = ParseStrictDouble(cols[7], "sinr_db");
            if (!cols[8].empty()) cur.busyLoad = std::clamp(ParseStrictDouble(cols[8], "busy_load"), 0.0, 0.95);
            if (!cols[9].empty()) cur.bgUsers = static_cast<uint32_t>(ParseStrictInt64(cols[9], "bg_users"));
            if (!cols[10].empty()) cur.bgMode = ToUpperAscii(cols[10]);
            if (!cols[11].empty()) cur.apQdisc = ToUpperAscii(cols[11]);
            if (!cols[12].empty()) cur.tddUlRatio = std::clamp(ParseStrictDouble(cols[12], "tdd_ul_ratio"), 0.05, 0.90);
            else if (IsWifiTech(cur.tech)) cur.tddUlRatio = 0.0;
            if (!cols[13].empty()) cur.apQueuePkts = static_cast<uint64_t>(ParseStrictInt64(cols[13], "ap_queue_pkts"));
            if (!cols[14].empty()) cur.staQueuePkts = static_cast<uint64_t>(ParseStrictInt64(cols[14], "sta_queue_pkts"));
            if (cols.size() > 15) cur.event = ToUpperAscii(cols[15]);
            if (cols.size() > 16) cur.comment = cols[16];
        }

        ParseHdCommentHints(cur.comment,
                            cur.etaHd,
                            cur.dlScale,
                            cur.ulScale,
                            cur.dlRefMbps,
                            cur.ulRefMbps,
                            cur.wakeMs,
                            cur.hasSlowSta);

        const bool isEndSentinel = (cur.event == "END");
        if (!isEndSentinel)
        {
            state = cur;
        }
        trace.rows.push_back(std::move(cur));
    }

    if (trace.rows.empty() || trace.endMs <= 0)
    {
        throw std::runtime_error("HD CSV has no valid rows or duration <= 0: " + path);
    }
    return trace;
}

inline HdWirelessRow
QueryHdStateAtMs(const ParsedHdTrace& trace, int64_t ms, bool loop, bool* outIsExactEvent = nullptr)
{
    if (outIsExactEvent)
    {
        *outIsExactEvent = false;
    }
    if (trace.rows.empty())
    {
        return HdWirelessRow{};
    }
    const int64_t queryMs = (loop && trace.endMs > 0) ? (ms % trace.endMs) : std::min(ms, trace.endMs);
    auto it = std::upper_bound(trace.rows.begin(),
                               trace.rows.end(),
                               queryMs,
                               [](int64_t t, const HdWirelessRow& r) { return t < r.timeMs; });
    if (it == trace.rows.begin())
    {
        return trace.rows.front();
    }
    const HdWirelessRow& row = *std::prev(it);
    if (row.event == "END" && it - trace.rows.begin() >= 2)
    {
        HdWirelessRow prev = *std::prev(it, 2);
        prev.event = "END";
        return prev;
    }
    if (outIsExactEvent)
    {
        *outIsExactEvent = (row.timeMs == queryMs);
    }
    return row;
}

inline void
EstimateHdUncontendedMbps(const HdWirelessRow& r, double& outDlMbps, double& outUlMbps)
{
    if (IsWifiTech(r.tech))
    {
        double stdFactor = 1.0;
        if (r.tech == "WIFI4") stdFactor = 0.55;
        else if (r.tech == "WIFI5") stdFactor = 0.80;
        else if (r.tech == "WIFI7") stdFactor = 1.15;

        const double bwFactor = std::clamp(static_cast<double>(r.bwMhz) / 80.0, 0.20, 2.0);
        const double effSnr = std::min(r.sinrDb, r.rssiDbm + 95.0);
        // Realistic 2x2 802.11ax 80 MHz MAC net saturation curve (RSSI -48, SINR 34 -> ~420 Mbps)
        const double snrNorm = std::clamp((effSnr - 2.0) / 33.0, 0.04, 1.08);
        double dl = 410.0 * stdFactor * bwFactor * std::pow(snrNorm, 1.15);
        double ul = dl * 0.80;
        if (r.dlRefMbps > 0.0) dl = r.dlRefMbps;
        if (r.ulRefMbps > 0.0) ul = r.ulRefMbps;
        outDlMbps = std::clamp(dl * r.dlScale, 2.0, 2000.0);
        outUlMbps = std::clamp(ul * r.ulScale, 1.5, 1600.0);
        return;
    }

    // 4G LTE / 5G NR 3GPP spectral efficiency model
    const double linSinr = std::pow(10.0, std::clamp(r.sinrDb, -5.0, 35.0) / 10.0);
    const double se = std::clamp(0.95 * std::log2(1.0 + linSinr), 0.35, 7.2);
    const double soloMbps = std::max(4.0, static_cast<double>(std::max(5U, r.bwMhz)) * 0.85 * se);
    if (IsTddTech(r.tech))
    {
        const double ulFrac = std::clamp((r.tddUlRatio > 0.0) ? r.tddUlRatio : 0.20, 0.08, 0.80);
        const double dlFrac = std::max(0.10, 1.0 - ulFrac - 0.05);
        double dl = soloMbps * dlFrac;
        double ul = soloMbps * ulFrac;
        if (r.dlRefMbps > 0.0) dl = r.dlRefMbps;
        if (r.ulRefMbps > 0.0) ul = r.ulRefMbps;
        outDlMbps = std::clamp(dl * r.dlScale, 1.0, 2500.0);
        outUlMbps = std::clamp(ul * r.ulScale, 0.5, 1500.0);
    }
    else
    {
        double dl = soloMbps;
        double ul = soloMbps * 0.45;
        if (r.dlRefMbps > 0.0) dl = r.dlRefMbps;
        if (r.ulRefMbps > 0.0) ul = r.ulRefMbps;
        outDlMbps = std::clamp(dl * r.dlScale, 1.0, 2500.0);
        outUlMbps = std::clamp(ul * r.ulScale, 0.5, 1500.0);
    }
}

inline double
EstimateHdEffectiveUplinkMbps(const HdWirelessRow& r)
{
    double dl = 0.0;
    double ul = 0.0;
    EstimateHdUncontendedMbps(r, dl, ul);
    double share = 1.0;
    if (r.bgMode == "ELASTIC" && r.bgUsers > 0)
    {
        share = 1.0 / (1.0 + static_cast<double>(r.bgUsers));
    }
    else
    {
        share = std::clamp(1.0 - r.busyLoad, 0.05, 1.0);
    }
    return std::max(0.5, ul * share);
}

inline void
EstimateHdBaseOwdMs(const HdWirelessRow& r, double& outUpMs, double& outDownMs)
{
    if (IsWifiTech(r.tech))
    {
        outUpMs = 1.5;
        outDownMs = 1.5;
    }
    else if (r.tech.rfind("NR", 0) == 0)
    {
        outUpMs = 2.5;
        outDownMs = 2.5;
    }
    else
    {
        outUpMs = 5.0;
        outDownMs = 5.0;
    }
}

struct MixedHopTrace
{
    bool isHd{false};
    ParsedLinesTrace fd;
    ParsedHdTrace hd;

    int64_t EndMs() const { return isHd ? hd.endMs : fd.endMs; }
};

inline double
ComputeMixedOracleIdealFctMs(const std::vector<MixedHopTrace>& hops,
                             bool loop,
                             bool hasHandshake,
                             double startMs,
                             uint32_t appBytes,
                             double phaseFrac = 0.0)
{
    if (hops.empty())
    {
        return 1.0;
    }

    const int64_t t0 = std::max<int64_t>(0, static_cast<int64_t>(std::floor(startMs)));
    double upDelay0 = 0.0;
    double downDelay0 = 0.0;
    for (const auto& h : hops)
    {
        const int64_t off = PhaseOffsetMs(h.EndMs(), phaseFrac);
        double dU = 0.0;
        double dD = 0.0;
        if (h.isHd)
        {
            const HdWirelessRow r = QueryHdStateAtMs(h.hd, t0 + off, loop);
            EstimateHdBaseOwdMs(r, dU, dD);
        }
        else
        {
            uint64_t spd = 0;
            QueryNormalLinkAtMs(h.fd.uplink, t0 + off, loop, spd, dU);
            QueryNormalLinkAtMs(h.fd.downlink, t0 + off, loop, spd, dD);
        }
        upDelay0 += dU;
        downDelay0 += dD;
    }

    const double rtt0 = upDelay0 + downDelay0;
    double curMs = hasHandshake ? (startMs + rtt0) : startMs;

    const double wirePkts = std::ceil(static_cast<double>(std::max<uint32_t>(1, appBytes)) / 1448.0);
    double remBytes = wirePkts * 1500.0;

    const int64_t maxEndM = static_cast<int64_t>(std::floor(curMs)) + 120000;
    while (remBytes > 1e-6)
    {
        const int64_t m = static_cast<int64_t>(std::floor(curMs));
        if (m >= maxEndM)
        {
            break;
        }
        double minCapBytesPerMs = 1e18;
        for (const auto& h : hops)
        {
            const int64_t off = PhaseOffsetMs(h.EndMs(), phaseFrac);
            if (h.isHd)
            {
                const HdWirelessRow r = QueryHdStateAtMs(h.hd, m + off, loop);
                const double ulMbps = EstimateHdEffectiveUplinkMbps(r);
                minCapBytesPerMs = std::min(minCapBytesPerMs, ulMbps * 1000.0 / 8.0);
            }
            else
            {
                uint64_t spd = 0;
                double dU = 0.0;
                QueryNormalLinkAtMs(h.fd.uplink, m + off, loop, spd, dU);
                minCapBytesPerMs = std::min(minCapBytesPerMs, static_cast<double>(spd) * 1500.0);
            }
        }
        const double nextM = static_cast<double>(m + 1);
        const double msFrac = std::max(0.0, nextM - curMs);
        if (minCapBytesPerMs <= 0.0)
        {
            curMs = nextM;
            continue;
        }
        const double availBytes = minCapBytesPerMs * msFrac;
        if (remBytes <= availBytes)
        {
            curMs += remBytes / minCapBytesPerMs;
            remBytes = 0.0;
            break;
        }
        remBytes -= availBytes;
        curMs = nextM;
    }

    const int64_t tEnd = std::max<int64_t>(0, static_cast<int64_t>(std::floor(curMs)));
    double upDelayEnd = 0.0;
    for (const auto& h : hops)
    {
        const int64_t off = PhaseOffsetMs(h.EndMs(), phaseFrac);
        double dU = 0.0;
        double dD = 0.0;
        if (h.isHd)
        {
            const HdWirelessRow r = QueryHdStateAtMs(h.hd, tEnd + off, loop);
            EstimateHdBaseOwdMs(r, dU, dD);
        }
        else
        {
            uint64_t spd = 0;
            QueryNormalLinkAtMs(h.fd.uplink, tEnd + off, loop, spd, dU);
        }
        upDelayEnd += dU;
    }

    return std::max(0.1, (curMs - startMs) + upDelayEnd);
}

inline void
ComputeMixedWindowLinkStats(const std::vector<MixedHopTrace>& hops,
                            bool loop,
                            double phaseFrac,
                            double warmupS,
                            double durationS,
                            double& outAvgCapMbps,
                            double& outAvgBaseRttMs)
{
    outAvgCapMbps = 0.0;
    outAvgBaseRttMs = 0.0;
    if (hops.empty())
    {
        return;
    }
    const int64_t m0 = std::max<int64_t>(0, static_cast<int64_t>(std::floor(warmupS * 1000.0)));
    const int64_t m1 = std::max<int64_t>(m0 + 1, static_cast<int64_t>(std::floor(durationS * 1000.0)));
    double capSum = 0.0;
    double rttSum = 0.0;
    int64_t count = 0;
    for (int64_t m = m0; m < m1; ++m)
    {
        double minCapMbps = 1e18;
        double rttMs = 0.0;
        for (const auto& h : hops)
        {
            const int64_t off = PhaseOffsetMs(h.EndMs(), phaseFrac);
            if (h.isHd)
            {
                const HdWirelessRow r = QueryHdStateAtMs(h.hd, m + off, loop);
                minCapMbps = std::min(minCapMbps, EstimateHdEffectiveUplinkMbps(r));
                double dU = 0.0;
                double dD = 0.0;
                EstimateHdBaseOwdMs(r, dU, dD);
                rttMs += dU + dD;
            }
            else
            {
                uint64_t spdU = 0;
                uint64_t spdD = 0;
                double dU = 0.0;
                double dD = 0.0;
                QueryNormalLinkAtMs(h.fd.uplink, m + off, loop, spdU, dU);
                QueryNormalLinkAtMs(h.fd.downlink, m + off, loop, spdD, dD);
                minCapMbps = std::min(minCapMbps, static_cast<double>(spdU) * 12.0);
                rttMs += dU + dD;
            }
        }
        if (minCapMbps > 1e17)
        {
            minCapMbps = 0.0;
        }
        capSum += minCapMbps;
        rttSum += rttMs;
        ++count;
    }
    if (count > 0)
    {
        outAvgCapMbps = capSum / static_cast<double>(count);
        outAvgBaseRttMs = rttSum / static_cast<double>(count);
    }
}

} // namespace benchforccas
