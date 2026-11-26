#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace benchforccas
{

struct LinesBatch
{
    uint64_t speedPkts{0};
    double delayMs{0.0};
    bool isDrop{false};
};

struct LinesTickEvent
{
    int64_t ms{0};
    bool hasQueueUpdate{false};
    uint64_t queuePkts{0};
    double validDelayMs{0.0};
    std::vector<LinesBatch> exactBatches;
    std::vector<LinesBatch> steadyBatches;
};

struct LinesDirectionSchedule
{
    uint64_t initialQueuePkts{0};
    int64_t endMs{0};
    std::vector<LinesTickEvent> events;
};

struct ParsedLinesTrace
{
    LinesDirectionSchedule uplink;
    LinesDirectionSchedule downlink;
    int64_t endMs{0};
};

inline std::string
Trim(const std::string& s)
{
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b])))
    {
        ++b;
    }
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])))
    {
        --e;
    }
    return s.substr(b, e - b);
}

inline std::vector<std::string>
SplitCsvRow(const std::string& line)
{
    std::vector<std::string> cols;
    std::string cur;
    bool inQuotes = false;
    for (char c : line)
    {
        if (c == '"')
        {
            inQuotes = !inQuotes;
        }
        else if (c == ',' && !inQuotes)
        {
            cols.push_back(Trim(cur));
            cur.clear();
        }
        else
        {
            cur.push_back(c);
        }
    }
    cols.push_back(Trim(cur));
    return cols;
}

inline int64_t
ParseStrictInt64(const std::string& s, const char* field, bool allowNegative = false)
{
    if (s.empty())
    {
        throw std::runtime_error(std::string("Empty integer value for ") + field);
    }
    size_t pos = 0;
    int64_t v = 0;
    try
    {
        v = std::stoll(s, &pos, 10);
    }
    catch (const std::exception&)
    {
        throw std::runtime_error(std::string("Invalid integer '") + s + "' for " + field);
    }
    if (pos != s.size())
    {
        throw std::runtime_error(
            std::string("Unexpected trailing characters in '") + s + "' for " + field);
    }
    if (!allowNegative && v < 0)
    {
        throw std::runtime_error(std::string("Negative integer not allowed for ") + field + ": " + s);
    }
    return v;
}

inline double
ParseStrictDouble(const std::string& s, const char* field)
{
    if (s.empty())
    {
        throw std::runtime_error(std::string("Empty float value for ") + field);
    }
    size_t pos = 0;
    double v = 0.0;
    try
    {
        v = std::stod(s, &pos);
    }
    catch (const std::exception&)
    {
        throw std::runtime_error(std::string("Invalid float '") + s + "' for " + field);
    }
    if (pos != s.size() || !std::isfinite(v))
    {
        throw std::runtime_error(std::string("Invalid numeric value '") + s + "' for " + field);
    }
    return v;
}

inline LinesDirectionSchedule
BuildDirectionSchedule(const std::vector<std::vector<std::string>>& rawRows, int64_t globalEndMs)
{
    struct RawRow
    {
        int64_t ms;
        bool hasSpeed;
        uint64_t speed;
        bool hasDelay;
        double delay;
        bool hasQueue;
        uint64_t queue;
    };

    std::map<int64_t, std::vector<RawRow>> grouped;
    for (const auto& cols : rawRows)
    {
        RawRow r{};
        r.ms = ParseStrictInt64(cols[0], "time_ms");
        r.hasSpeed = !cols[2].empty();
        if (r.hasSpeed)
        {
            r.speed = static_cast<uint64_t>(ParseStrictInt64(cols[2], "speed"));
        }
        r.hasDelay = !cols[3].empty();
        if (r.hasDelay)
        {
            r.delay = ParseStrictDouble(cols[3], "delay_ms");
            if (r.delay < 0.0 && r.delay != -1.0)
            {
                throw std::runtime_error("Invalid negative delay_ms (only -1 allowed): " + cols[3]);
            }
        }
        r.hasQueue = !cols[4].empty();
        if (r.hasQueue)
        {
            r.queue = static_cast<uint64_t>(ParseStrictInt64(cols[4], "queue_capability"));
        }
        grouped[r.ms].push_back(r);
    }

    LinesDirectionSchedule sched;
    sched.endMs = globalEndMs;

    uint64_t curNormalSpeed = 0;
    double lastValidDelay = 0.0;
    uint64_t curQueue = 0;
    bool queueInitialized = false;

    for (const auto& [ms, rows] : grouped)
    {
        LinesTickEvent ev;
        ev.ms = ms;

        uint64_t normalSpeedSum = 0;
        bool sawNormalSpeedThisMs = false;

        for (const auto& r : rows)
        {
            if (r.hasQueue)
            {
                curQueue = r.queue;
                ev.hasQueueUpdate = true;
                ev.queuePkts = curQueue;
                if (!queueInitialized && ms == 0)
                {
                    sched.initialQueuePkts = curQueue;
                    queueInitialized = true;
                }
            }

            if (r.hasDelay && r.delay < 0.0)
            {
                // delay_ms == -1: one-shot drop slot, never overwrites lastValidDelay
                // and never carries forward to t + 1.
                uint64_t dropCount = r.hasSpeed ? r.speed : 0;
                if (dropCount > 0)
                {
                    ev.exactBatches.push_back(LinesBatch{dropCount, -1.0, true});
                }
                if (r.hasSpeed && r.speed == 0)
                {
                    curNormalSpeed = 0;
                    sawNormalSpeedThisMs = true;
                }
                continue;
            }

            if (r.hasDelay && r.delay >= 0.0)
            {
                lastValidDelay = r.delay;
            }

            if (r.hasSpeed)
            {
                sawNormalSpeedThisMs = true;
                normalSpeedSum += r.speed;
                if (r.speed > 0)
                {
                    ev.exactBatches.push_back(LinesBatch{r.speed, lastValidDelay, false});
                }
            }
            else if (r.hasDelay && curNormalSpeed > 0)
            {
                ev.exactBatches.push_back(LinesBatch{curNormalSpeed, lastValidDelay, false});
            }
        }

        if (sawNormalSpeedThisMs)
        {
            curNormalSpeed = normalSpeedSum;
        }

        if (curNormalSpeed > 0)
        {
            ev.steadyBatches.push_back(LinesBatch{curNormalSpeed, lastValidDelay, false});
        }
        if (ev.exactBatches.empty() && !sawNormalSpeedThisMs && curNormalSpeed > 0)
        {
            ev.exactBatches = ev.steadyBatches;
        }
        ev.validDelayMs = lastValidDelay;

        sched.events.push_back(std::move(ev));
    }

    return sched;
}

inline ParsedLinesTrace
ParseLinesCsv(const std::string& path)
{
    std::ifstream in(path);
    if (!in.good())
    {
        throw std::runtime_error("Cannot open Lines CSV: " + path);
    }

    std::vector<std::vector<std::string>> uRows;
    std::vector<std::vector<std::string>> dRows;
    int64_t maxMs = 0;

    std::string line;
    bool headerChecked = false;
    int64_t prevMs = -1;
    while (std::getline(in, line))
    {
        std::string trimmed = Trim(line);
        if (trimmed.empty() || trimmed[0] == '#')
        {
            continue;
        }
        auto cols = SplitCsvRow(trimmed);
        if (cols.size() < 5)
        {
            throw std::runtime_error("Lines CSV row has fewer than 5 columns: " + trimmed);
        }
        if (!headerChecked)
        {
            headerChecked = true;
            if (cols[0] == "time_ms")
            {
                continue;
            }
        }

        int64_t ms = ParseStrictInt64(cols[0], "time_ms");
        if (prevMs >= 0 && ms < prevMs)
        {
            throw std::runtime_error("Lines CSV time_ms must be non-decreasing: " + cols[0]);
        }
        prevMs = ms;
        maxMs = std::max(maxMs, ms);

        std::string dir = cols[1];
        for (char& ch : dir)
        {
            ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        }
        if (dir != "U" && dir != "D" && dir != "B")
        {
            throw std::runtime_error("Invalid direction in Lines CSV (expected U/D/B): " + cols[1]);
        }
        if (dir == "U" || dir == "B")
        {
            uRows.push_back(cols);
        }
        if (dir == "D" || dir == "B")
        {
            dRows.push_back(cols);
        }
    }

    if (maxMs <= 0)
    {
        throw std::runtime_error("Lines CSV has invalid duration (endMs <= 0): " + path);
    }

    ParsedLinesTrace trace;
    trace.endMs = maxMs;
    trace.uplink = BuildDirectionSchedule(uRows, maxMs);
    trace.downlink = BuildDirectionSchedule(dRows, maxMs);
    return trace;
}

inline int64_t
PhaseOffsetMs(int64_t endMs, double phaseFrac)
{
    if (endMs <= 0 || phaseFrac <= 0.0)
    {
        return 0;
    }
    return static_cast<int64_t>(std::llround(phaseFrac * static_cast<double>(endMs)));
}

inline uint64_t
QueryQueuePktsAtMs(const LinesDirectionSchedule& sched, int64_t ms, bool loop)
{
    uint64_t q = sched.initialQueuePkts;
    if (sched.events.empty() || sched.endMs <= 0)
    {
        return q;
    }
    if (!loop && ms >= sched.endMs)
    {
        for (const auto& ev : sched.events)
        {
            if (ev.hasQueueUpdate)
            {
                q = ev.queuePkts;
            }
        }
        return q;
    }
    const int64_t queryMs = loop ? (ms % sched.endMs) : ms;
    for (const auto& ev : sched.events)
    {
        if (ev.ms > queryMs)
        {
            break;
        }
        if (ev.hasQueueUpdate)
        {
            q = ev.queuePkts;
        }
    }
    return q;
}

inline void
QueryNormalLinkAtMs(const LinesDirectionSchedule& sched,
                    int64_t ms,
                    bool loop,
                    uint64_t& outSpeedPkts,
                    double& outDelayMs)
{
    outSpeedPkts = 0;
    outDelayMs = 0.0;
    if (sched.events.empty() || sched.endMs <= 0)
    {
        return;
    }
    if (!loop && ms >= sched.endMs)
    {
        outDelayMs = sched.events.back().validDelayMs;
        return;
    }

    const int64_t queryMs = loop ? (ms % sched.endMs) : ms;
    auto it = std::upper_bound(sched.events.begin(),
                               sched.events.end(),
                               queryMs,
                               [](int64_t t, const LinesTickEvent& e) { return t < e.ms; });
    if (it == sched.events.begin())
    {
        return;
    }

    const LinesTickEvent& ev = *std::prev(it);
    outDelayMs = ev.validDelayMs;
    const auto& batches = (ev.ms == queryMs) ? ev.exactBatches : ev.steadyBatches;
    for (const auto& b : batches)
    {
        if (!b.isDrop)
        {
            outSpeedPkts += b.speedPkts;
            if (b.delayMs >= 0.0)
            {
                outDelayMs = b.delayMs;
            }
        }
    }
}

/**
 * Exact Oracle uncontended FCT [ms] over time-varying multi-hop Lines schedules:
 * includes optional 1-RTT SYN/SYN-ACK handshake, fractional millisecond
 * bottleneck serialization at wire capacity C_min(m), and uplink propagation.
 */
inline double
ComputeOracleIdealFctMs(const std::vector<ParsedLinesTrace>& hops,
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
        const int64_t off = PhaseOffsetMs(h.endMs, phaseFrac);
        uint64_t spd = 0;
        double dU = 0.0;
        double dD = 0.0;
        QueryNormalLinkAtMs(h.uplink, t0 + off, loop, spd, dU);
        QueryNormalLinkAtMs(h.downlink, t0 + off, loop, spd, dD);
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
        uint64_t minSpeedPkts = UINT64_MAX;
        for (const auto& h : hops)
        {
            const int64_t off = PhaseOffsetMs(h.endMs, phaseFrac);
            uint64_t spd = 0;
            double dU = 0.0;
            QueryNormalLinkAtMs(h.uplink, m + off, loop, spd, dU);
            minSpeedPkts = std::min(minSpeedPkts, spd);
        }
        const double capBytesPerMs = static_cast<double>(minSpeedPkts) * 1500.0;
        const double nextM = static_cast<double>(m + 1);
        const double msFrac = std::max(0.0, nextM - curMs);

        if (capBytesPerMs <= 0.0)
        {
            curMs = nextM;
            continue;
        }

        const double availBytes = capBytesPerMs * msFrac;
        if (remBytes <= availBytes)
        {
            curMs += remBytes / capBytesPerMs;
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
        const int64_t off = PhaseOffsetMs(h.endMs, phaseFrac);
        uint64_t spd = 0;
        double dU = 0.0;
        QueryNormalLinkAtMs(h.uplink, tEnd + off, loop, spd, dU);
        upDelayEnd += dU;
    }

    return std::max(0.1, (curMs - startMs) + upDelayEnd);
}

/**
 * Compute time-weighted bottleneck capacity [Mbps] and base RTT [ms] across [warmupS, durationS).
 */
inline void
ComputeWindowLinkStats(const std::vector<ParsedLinesTrace>& hops,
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
        uint64_t minSpd = UINT64_MAX;
        double rttMs = 0.0;
        for (const auto& h : hops)
        {
            const int64_t off = PhaseOffsetMs(h.endMs, phaseFrac);
            uint64_t spdU = 0;
            uint64_t spdD = 0;
            double dU = 0.0;
            double dD = 0.0;
            QueryNormalLinkAtMs(h.uplink, m + off, loop, spdU, dU);
            QueryNormalLinkAtMs(h.downlink, m + off, loop, spdD, dD);
            minSpd = std::min(minSpd, spdU);
            rttMs += dU + dD;
        }
        if (minSpd == UINT64_MAX)
        {
            minSpd = 0;
        }
        capSum += static_cast<double>(minSpd) * 12.0;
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
