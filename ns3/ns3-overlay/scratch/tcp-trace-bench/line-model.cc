#include "line-model.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
using namespace ns3;
namespace tracebench {
std::vector<LinePoint> g_upDelay, g_downDelay, g_upCapacity;
int64_t g_linePeriodMs = 0;

namespace {

std::string TrimStr(const std::string& s)
{
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

std::string ToLowerStr(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool ParseTimeMsToken(const std::string& raw, int64_t& outMs)
{
    const std::string s = TrimStr(raw);
    if (s.empty()) return false;
    const std::string lower = ToLowerStr(s);
    std::string numStr = s;
    double mult = 1.0;
    bool hasUnit = false;
    if (lower.size() > 2 && lower.compare(lower.size() - 2, 2, "ms") == 0)
    {
        numStr = s.substr(0, s.size() - 2);
        mult = 1.0;
        hasUnit = true;
    }
    else if (lower.size() > 1 && lower.back() == 's')
    {
        numStr = s.substr(0, s.size() - 1);
        mult = 1000.0;
        hasUnit = true;
    }
    if (numStr.empty() || std::isspace(static_cast<unsigned char>(numStr.back()))) return false;
    if (!hasUnit)
    {
        if (numStr.find_first_not_of("0123456789") != std::string::npos) return false;
        std::istringstream iss(numStr);
        int64_t val = 0;
        iss >> val;
        if (iss.fail() || !iss.eof() || val < 0 || val > 1000000000000LL) return false;
        outMs = val;
        return true;
    }
    std::istringstream iss(numStr);
    double val = 0.0;
    iss >> val;
    if (iss.fail() || !iss.eof() || !std::isfinite(val) || val < 0.0) return false;
    const double scaled = val * mult;
    const double rounded = std::round(scaled);
    if (!std::isfinite(scaled) || std::fabs(scaled - rounded) > 1e-6 ||
        rounded < 0.0 || rounded > 1e12)
    {
        return false;
    }
    outMs = static_cast<int64_t>(rounded);
    return true;
}

bool ParseCapacityToken(const std::string& raw, double& outOpps)
{
    const std::string vStr = TrimStr(raw);
    if (vStr.empty()) return false;
    if (vStr == "0")
    {
        outOpps = 0.0;
        return true;
    }
    const std::string lower = ToLowerStr(vStr);
    std::string numStr;
    double mult = 0.0;
    if (lower.size() > 4 && lower.compare(lower.size() - 4, 4, "gbps") == 0)
    {
        numStr = vStr.substr(0, vStr.size() - 4);
        mult = 1000.0 / 12.0;
    }
    else if (lower.size() > 4 && lower.compare(lower.size() - 4, 4, "mbps") == 0)
    {
        numStr = vStr.substr(0, vStr.size() - 4);
        mult = 1.0 / 12.0;
    }
    else if (lower.size() > 4 && lower.compare(lower.size() - 4, 4, "kbps") == 0)
    {
        numStr = vStr.substr(0, vStr.size() - 4);
        mult = 1.0 / 12000.0;
    }
    else if (lower.size() > 3 && lower.compare(lower.size() - 3, 3, "bps") == 0)
    {
        numStr = vStr.substr(0, vStr.size() - 3);
        mult = 1.0 / 12000000.0;
    }
    else
    {
        return false;
    }
    if (numStr.empty() || std::isspace(static_cast<unsigned char>(numStr.front())) ||
        std::isspace(static_cast<unsigned char>(numStr.back())))
        return false;
    bool hasDigit = false;
    int dotCount = 0;
    for (char ch : numStr)
    {
        if (ch >= '0' && ch <= '9')
        {
            hasDigit = true;
        }
        else if (ch == '.')
        {
            if (++dotCount > 1) return false;
        }
        else
        {
            return false;
        }
    }
    if (!hasDigit) return false;
    std::istringstream vs(numStr);
    double val = 0.0;
    vs >> val;
    if (vs.fail() || !vs.eof() || !std::isfinite(val) || val < 0.0) return false;
    const double opps = val * mult;
    if (!std::isfinite(opps) || opps > 1000000.0) return false;
    outOpps = opps;
    return true;
}

bool ParseDelayToken(const std::string& raw, double& outMs)
{
    const std::string s = TrimStr(raw);
    if (s.empty()) return false;
    const std::string lower = ToLowerStr(s);
    std::string numStr = s;
    double mult = 1.0;
    if (lower.size() > 2 && lower.compare(lower.size() - 2, 2, "ms") == 0)
    {
        numStr = s.substr(0, s.size() - 2);
        mult = 1.0;
    }
    else if (lower.size() > 2 && lower.compare(lower.size() - 2, 2, "us") == 0)
    {
        numStr = s.substr(0, s.size() - 2);
        mult = 1e-3;
    }
    else if (lower.size() > 1 && lower.back() == 's')
    {
        numStr = s.substr(0, s.size() - 1);
        mult = 1000.0;
    }
    if (numStr.empty() || std::isspace(static_cast<unsigned char>(numStr.back()))) return false;
    std::istringstream vs(numStr);
    double val = 0.0;
    vs >> val;
    if (vs.fail() || !vs.eof() || !std::isfinite(val) || val < 0.0) return false;
    const double ms = val * mult;
    if (!std::isfinite(ms)) return false;
    outMs = ms;
    return true;
}

bool ParseCsvRow(const std::string& rawLine, std::vector<std::string>& fields)
{
    fields.clear();
    std::string line = rawLine;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    size_t i = 0;
    const size_t n = line.size();
    while (true)
    {
        std::string field;
        if (i < n && line[i] == '"')
        {
            ++i;
            bool closed = false;
            while (i < n)
            {
                if (line[i] == '"')
                {
                    if (i + 1 < n && line[i + 1] == '"')
                    {
                        field.push_back('"');
                        i += 2;
                    }
                    else
                    {
                        ++i;
                        closed = true;
                        break;
                    }
                }
                else
                {
                    field.push_back(line[i++]);
                }
            }
            if (!closed) return false;
            while (i < n && (line[i] == ' ' || line[i] == '\t')) ++i;
            if (i < n && line[i] != ',') return false;
        }
        else
        {
            while (i < n && line[i] != ',')
            {
                if (line[i] == '"') return false;
                field.push_back(line[i++]);
            }
        }
        fields.push_back(std::move(field));
        if (i == n) break;
        ++i; // consume ','
    }
    return true;
}

} // namespace

double LineValue(const std::vector<LinePoint>& points, int64_t ms)
{
    auto it = std::upper_bound(points.begin(), points.end(), ms,
        [](int64_t t, const LinePoint& p) { return t < p.ms; });
    return it == points.begin() ? 0.0 : std::prev(it)->value;
}
double PeriodicLineValue(const std::vector<LinePoint>& points, int64_t ms)
{
    return LineValue(points, g_linePeriodMs > 0 ? ms % g_linePeriodMs : ms);
}
double LineIntegral(const std::vector<LinePoint>& points, double endMs, int64_t periodMs)
{
    const auto integrate = [&points](double end) {
        double total = 0;
        for (size_t i = 0; i < points.size() && points[i].ms < end; ++i)
        {
            double next = i + 1 < points.size() ? points[i + 1].ms : end;
            total += (std::min(next, end) - points[i].ms) * points[i].value;
        }
        return total;
    };
    if (periodMs <= 0) return integrate(endMs);
    double cycles = std::floor(endMs / periodMs);
    return cycles * integrate(periodMs) + integrate(endMs - cycles * periodMs);
}

LineScenarioData ReadLineCsv(const std::string& file, double defaultDelayMs)
{
    NS_ABORT_MSG_UNLESS(std::isfinite(defaultDelayMs) && defaultDelayMs >= 0.0,
                        "Invalid defaultDelayMs: " << defaultDelayMs);
    std::ifstream in(file);
    NS_ABORT_MSG_UNLESS(in.good(), "Cannot open lines CSV file " << file);

    static const std::set<std::string> kAllowedCols = {
        "time", "cap", "up_cap", "down_cap", "delay", "up_delay", "down_delay", "comment"
    };

    std::map<std::string, size_t> cols;
    size_t ncols = 0;
    size_t tIdx = 0;
    bool hasCapCol = false, hasUpCapCol = false, hasDownCapCol = false;
    size_t capIdx = 0, upCapIdx = 0, downCapIdx = 0;
    bool hasDelayCol = false, hasUpDelayCol = false, hasDownDelayCol = false;
    size_t delayIdx = 0, upDelayIdx = 0, downDelayIdx = 0;

    LineScenarioData out;
    bool hasUpDelay = false, hasDownDelay = false;
    bool lastUpZero = false, lastDownZero = false;
    int64_t lastRowUpDelayT = -1, lastRowDownDelayT = -1;
    int64_t prevT = -1;
    size_t rowCount = 0;

    std::string raw;
    unsigned lineNo = 0;
    std::vector<std::string> fields;
    while (std::getline(in, raw))
    {
        ++lineNo;
        if (lineNo == 1 && raw.size() >= 3 &&
            static_cast<unsigned char>(raw[0]) == 0xEF &&
            static_cast<unsigned char>(raw[1]) == 0xBB &&
            static_cast<unsigned char>(raw[2]) == 0xBF)
        {
            raw.erase(0, 3);
        }
        const std::string trimmed = TrimStr(raw);
        if (trimmed.empty() || trimmed[0] == '#') continue;

        NS_ABORT_MSG_UNLESS(ParseCsvRow(raw, fields),
                            "Malformed CSV row in " << file << ":" << lineNo);

        if (cols.empty())
        {
            ncols = fields.size();
            for (size_t i = 0; i < ncols; ++i)
            {
                const std::string name = ToLowerStr(TrimStr(fields[i]));
                NS_ABORT_MSG_UNLESS(!name.empty() && kAllowedCols.count(name) && !cols.count(name),
                                    "Invalid or duplicate CSV column '" << fields[i] << "' in " << file << ":" << lineNo);
                cols[name] = i;
            }
            NS_ABORT_MSG_UNLESS(cols.count("time"), "Missing time column in " << file << ":" << lineNo);
            tIdx = cols["time"];
            if (cols.count("cap")) { hasCapCol = true; capIdx = cols["cap"]; }
            if (cols.count("up_cap")) { hasUpCapCol = true; upCapIdx = cols["up_cap"]; }
            if (cols.count("down_cap")) { hasDownCapCol = true; downCapIdx = cols["down_cap"]; }
            NS_ABORT_MSG_UNLESS((hasCapCol || hasUpCapCol) && (hasCapCol || hasDownCapCol),
                                "Must provide cap or both up_cap and down_cap in " << file);
            if (cols.count("delay")) { hasDelayCol = true; delayIdx = cols["delay"]; }
            if (cols.count("up_delay")) { hasUpDelayCol = true; upDelayIdx = cols["up_delay"]; }
            if (cols.count("down_delay")) { hasDownDelayCol = true; downDelayIdx = cols["down_delay"]; }
            continue;
        }

        NS_ABORT_MSG_UNLESS(fields.size() <= ncols,
                            "Too many CSV columns in " << file << ":" << lineNo);
        if (fields.size() < ncols) fields.resize(ncols);

        int64_t t = 0;
        NS_ABORT_MSG_UNLESS(ParseTimeMsToken(fields[tIdx], t),
                            "Invalid time in " << file << ":" << lineNo);
        if (rowCount == 0)
        {
            NS_ABORT_MSG_UNLESS(t == 0, "First CSV row must start at time=0 in " << file << ":" << lineNo);
        }
        else
        {
            NS_ABORT_MSG_UNLESS(t > prevT, "time must be strictly increasing in " << file << ":" << lineNo);
        }

        const std::string capRaw = hasCapCol ? TrimStr(fields[capIdx]) : std::string{};
        const std::string upCapRaw = hasUpCapCol ? TrimStr(fields[upCapIdx]) : std::string{};
        const std::string downCapRaw = hasDownCapCol ? TrimStr(fields[downCapIdx]) : std::string{};

        bool haveCap = false, haveUp = false, haveDown = false;
        double capVal = 0.0, upVal = 0.0, downVal = 0.0;
        if (!capRaw.empty())
        {
            NS_ABORT_MSG_UNLESS(ParseCapacityToken(capRaw, capVal),
                                "Invalid cap in " << file << ":" << lineNo);
            haveCap = true;
        }
        if (!upCapRaw.empty())
        {
            NS_ABORT_MSG_UNLESS(ParseCapacityToken(upCapRaw, upVal),
                                "Invalid up_cap in " << file << ":" << lineNo);
            haveUp = true;
        }
        else if (haveCap)
        {
            upVal = capVal;
            haveUp = true;
        }
        if (!downCapRaw.empty())
        {
            NS_ABORT_MSG_UNLESS(ParseCapacityToken(downCapRaw, downVal),
                                "Invalid down_cap in " << file << ":" << lineNo);
            haveDown = true;
        }
        else if (haveCap)
        {
            downVal = capVal;
            haveDown = true;
        }

        if (rowCount == 0)
        {
            NS_ABORT_MSG_UNLESS(haveUp && haveDown,
                                "Initial t=0 capacity required in " << file << ":" << lineNo);
        }
        if (haveUp)
        {
            if (out.upCapacity.empty() || upVal != out.upCapacity.back().value)
            {
                out.upCapacity.push_back({t, upVal});
            }
            lastUpZero = (upVal == 0.0);
        }
        else
        {
            lastUpZero = false;
        }
        if (haveDown)
        {
            if (out.downCapacity.empty() || downVal != out.downCapacity.back().value)
            {
                out.downCapacity.push_back({t, downVal});
            }
            lastDownZero = (downVal == 0.0);
        }
        else
        {
            lastDownZero = false;
        }

        const std::string delayRaw = hasDelayCol ? TrimStr(fields[delayIdx]) : std::string{};
        const std::string upDelayRaw = hasUpDelayCol ? TrimStr(fields[upDelayIdx]) : std::string{};
        const std::string downDelayRaw = hasDownDelayCol ? TrimStr(fields[downDelayIdx]) : std::string{};

        bool haveDelay = false, haveUpD = false, haveDownD = false;
        double commonD = 0.0, upDVal = 0.0, downDVal = 0.0;
        if (!delayRaw.empty())
        {
            NS_ABORT_MSG_UNLESS(ParseDelayToken(delayRaw, commonD),
                                "Invalid delay in " << file << ":" << lineNo);
            haveDelay = true;
        }
        if (!upDelayRaw.empty())
        {
            NS_ABORT_MSG_UNLESS(ParseDelayToken(upDelayRaw, upDVal),
                                "Invalid up_delay in " << file << ":" << lineNo);
            haveUpD = true;
        }
        else if (haveDelay)
        {
            upDVal = commonD;
            haveUpD = true;
        }
        if (!downDelayRaw.empty())
        {
            NS_ABORT_MSG_UNLESS(ParseDelayToken(downDelayRaw, downDVal),
                                "Invalid down_delay in " << file << ":" << lineNo);
            haveDownD = true;
        }
        else if (haveDelay)
        {
            downDVal = commonD;
            haveDownD = true;
        }

        if (rowCount == 0)
        {
            if (haveUpD)
            {
                hasUpDelay = true;
                out.upDelay.push_back({t, upDVal});
            }
            if (haveDownD)
            {
                hasDownDelay = true;
                out.downDelay.push_back({t, downDVal});
            }
        }
        else
        {
            if (haveUpD)
            {
                NS_ABORT_MSG_UNLESS(hasUpDelay, "up delay missing at t=0 in " << file << ":" << lineNo);
                if (out.upDelay.empty() || upDVal != out.upDelay.back().value)
                {
                    out.upDelay.push_back({t, upDVal});
                    lastRowUpDelayT = t;
                }
                else
                {
                    lastRowUpDelayT = -1;
                }
            }
            else
            {
                lastRowUpDelayT = -1;
            }
            if (haveDownD)
            {
                NS_ABORT_MSG_UNLESS(hasDownDelay, "down delay missing at t=0 in " << file << ":" << lineNo);
                if (out.downDelay.empty() || downDVal != out.downDelay.back().value)
                {
                    out.downDelay.push_back({t, downDVal});
                    lastRowDownDelayT = t;
                }
                else
                {
                    lastRowDownDelayT = -1;
                }
            }
            else
            {
                lastRowDownDelayT = -1;
            }
        }

        prevT = t;
        ++rowCount;
    }

    NS_ABORT_MSG_UNLESS(!cols.empty() && rowCount >= 2 && prevT > 0,
                        "CSV lines file must contain header and at least 2 rows ending at end_ms > 0: " << file);
    NS_ABORT_MSG_UNLESS(lastUpZero && lastDownZero,
                        "Final row in CSV lines file must explicitly set capacity to 0: " << file);

    out.endMs = prevT;
    if (out.upCapacity.back().ms != out.endMs) out.upCapacity.push_back({out.endMs, 0.0});
    if (out.downCapacity.back().ms != out.endMs) out.downCapacity.push_back({out.endMs, 0.0});

    if (hasUpDelay && lastRowUpDelayT == out.endMs && !out.upDelay.empty() && out.upDelay.back().ms == out.endMs)
    {
        out.upDelay.pop_back();
    }
    if (hasDownDelay && lastRowDownDelayT == out.endMs && !out.downDelay.empty() && out.downDelay.back().ms == out.endMs)
    {
        out.downDelay.pop_back();
    }

    if (!hasUpDelay) out.upDelay = {{0, defaultDelayMs}};
    if (!hasDownDelay) out.downDelay = {{0, defaultDelayMs}};
    return out;
}

namespace {

bool ParseV2UnsignedInt(const std::string& raw, int64_t maxVal, int64_t& outVal)
{
    const std::string s = TrimStr(raw);
    if (s.empty() || s.find_first_not_of("0123456789") != std::string::npos) return false;
    std::istringstream iss(s);
    int64_t val = 0;
    iss >> val;
    if (iss.fail() || !iss.eof() || val < 0 || val > maxVal) return false;
    outVal = val;
    return true;
}

bool ParseV2NonNegativeFloat(const std::string& raw, double maxVal, double& outVal)
{
    const std::string s = TrimStr(raw);
    if (s.empty()) return false;
    bool hasDigit = false;
    int dotCount = 0;
    for (char ch : s)
    {
        if (ch >= '0' && ch <= '9')
        {
            hasDigit = true;
        }
        else if (ch == '.')
        {
            if (++dotCount > 1) return false;
        }
        else
        {
            return false;
        }
    }
    if (!hasDigit) return false;
    std::istringstream iss(s);
    double val = 0.0;
    iss >> val;
    if (iss.fail() || !iss.eof() || !std::isfinite(val) || val < 0.0 || val > maxVal) return false;
    outVal = val;
    return true;
}

bool ParseV2DelayOrDrop(const std::string& raw, double& outDelayMs, bool& outDrop)
{
    const std::string s = TrimStr(raw);
    if (s.empty()) return false;
    if (s == "-1")
    {
        outDrop = true;
        outDelayMs = -1.0;
        return true;
    }
    double val = 0.0;
    if (!ParseV2NonNegativeFloat(s, 100000.0, val)) return false;
    outDrop = false;
    outDelayMs = val;
    return true;
}

struct V2DirParserState {
    double lastValidDelay{10.0};
    bool hasExplicitDelay{false};
    bool hasExplicitQueue{false};
    uint64_t initialQueuePackets{0};
    uint64_t lastQueuePackets{0};
    double lastSteadyCap{0.0};
    bool hasInitCap{false};
    bool finalCapZero{false};
    std::vector<LineV2TickEvent> events;
};

void ProcessV2DirectionRow(
    V2DirParserState& st,
    int64_t t,
    bool isSameTick,
    const std::string& capRaw,
    const std::string& delayRaw,
    const std::string& queueRaw,
    const std::string& file,
    unsigned lineNo,
    const char* dirLabel)
{
    bool haveCap = false;
    double capVal = 0.0;
    if (!capRaw.empty())
    {
        NS_ABORT_MSG_UNLESS(ParseV2NonNegativeFloat(capRaw, 100000.0, capVal),
                            "Invalid " << dirLabel << " cap in " << file << ":" << lineNo);
        haveCap = true;
        st.hasInitCap = true;
    }

    bool haveDelay = false;
    double delayVal = 0.0;
    bool isDrop = false;
    if (!delayRaw.empty())
    {
        NS_ABORT_MSG_UNLESS(ParseV2DelayOrDrop(delayRaw, delayVal, isDrop),
                            "Invalid " << dirLabel << " delay in " << file << ":" << lineNo);
        haveDelay = true;
        if (!isDrop)
        {
            st.lastValidDelay = delayVal;
            st.hasExplicitDelay = true;
        }
    }

    bool haveQueue = false;
    int64_t queueVal = 0;
    if (!queueRaw.empty())
    {
        NS_ABORT_MSG_UNLESS(ParseV2UnsignedInt(queueRaw, 1000000LL, queueVal),
                            "Invalid " << dirLabel << " queue in " << file << ":" << lineNo);
        haveQueue = true;
        if (!st.hasExplicitQueue)
        {
            st.initialQueuePackets = static_cast<uint64_t>(queueVal);
            st.hasExplicitQueue = true;
        }
        st.lastQueuePackets = static_cast<uint64_t>(queueVal);
    }

    if (!isSameTick)
    {
        LineV2TickEvent ev;
        ev.ms = t;
        if (haveQueue)
        {
            ev.hasQueueUpdate = true;
            ev.queuePackets = static_cast<uint64_t>(queueVal);
        }
        if (haveCap)
        {
            if (haveDelay && isDrop)
            {
                if (capVal > 0.0)
                {
                    ev.exactBatches.push_back({capVal, st.lastValidDelay, true});
                    if (st.lastSteadyCap > 0.0)
                    {
                        ev.steadyBatches.push_back({st.lastSteadyCap, st.lastValidDelay, false});
                    }
                    st.finalCapZero = false;
                }
                else
                {
                    st.lastSteadyCap = 0.0;
                    st.finalCapZero = true;
                }
            }
            else
            {
                st.lastSteadyCap = capVal;
                if (capVal > 0.0)
                {
                    LineV2SlotBatch batch{capVal, st.lastValidDelay, false};
                    ev.exactBatches.push_back(batch);
                    ev.steadyBatches.push_back(batch);
                }
                st.finalCapZero = (capVal == 0.0);
            }
        }
        else
        {
            if (haveDelay && isDrop)
            {
                NS_ABORT_MSG_UNLESS(false, "Drop delay=-1 requires explicit cap in " << file << ":" << lineNo);
            }
            if (st.lastSteadyCap > 0.0)
            {
                LineV2SlotBatch batch{st.lastSteadyCap, st.lastValidDelay, false};
                ev.exactBatches.push_back(batch);
                ev.steadyBatches.push_back(batch);
            }
            st.finalCapZero = (st.lastSteadyCap == 0.0);
        }
        st.events.push_back(std::move(ev));
    }
    else
    {
        NS_ABORT_MSG_UNLESS(!st.events.empty() && st.events.back().ms == t,
                            "Internal tick mismatch in " << file << ":" << lineNo);
        LineV2TickEvent& ev = st.events.back();
        if (haveQueue)
        {
            ev.hasQueueUpdate = true;
            ev.queuePackets = static_cast<uint64_t>(queueVal);
        }
        if (haveCap)
        {
            if (haveDelay && isDrop)
            {
                if (capVal > 0.0)
                {
                    ev.exactBatches.push_back({capVal, st.lastValidDelay, true});
                }
                else if (ev.steadyBatches.empty())
                {
                    st.lastSteadyCap = 0.0;
                    st.finalCapZero = true;
                }
            }
            else
            {
                if (capVal > 0.0)
                {
                    LineV2SlotBatch batch{capVal, st.lastValidDelay, false};
                    ev.exactBatches.push_back(batch);
                    ev.steadyBatches.push_back(batch);
                }
                double steadySum = 0.0;
                for (const auto& b : ev.steadyBatches) steadySum += b.count;
                st.lastSteadyCap = steadySum;
                st.finalCapZero = (steadySum == 0.0 && ev.exactBatches.empty());
            }
        }
        else if (haveDelay && !isDrop)
        {
            for (auto& b : ev.steadyBatches) b.delayMs = st.lastValidDelay;
        }
        else if (haveDelay && isDrop)
        {
            NS_ABORT_MSG_UNLESS(false, "Drop delay=-1 requires explicit cap in " << file << ":" << lineNo);
        }
    }
}

void FinalizeV2DirectionSchedule(
    const V2DirParserState& st,
    int64_t endMs,
    LineV2DirectionSchedule& out)
{
    out.endMs = endMs;
    out.hasExplicitDelay = st.hasExplicitDelay;
    out.hasExplicitQueue = st.hasExplicitQueue;
    out.initialQueuePackets = st.initialQueuePackets;
    out.events = st.events;

    for (size_t i = 0; i < out.events.size(); ++i)
    {
        const auto& ev = out.events[i];
        const int64_t t = ev.ms;
        const int64_t nextT = (i + 1 < out.events.size()) ? out.events[i + 1].ms : endMs;
        double exactCap = 0.0;
        double exactWeightedDelay = 0.0;
        for (const auto& b : ev.exactBatches)
        {
            if (!b.drop && b.count > 0.0)
            {
                exactCap += b.count;
                exactWeightedDelay += b.count * b.delayMs;
            }
        }
        double steadyCap = 0.0;
        double steadyWeightedDelay = 0.0;
        for (const auto& b : ev.steadyBatches)
        {
            if (!b.drop && b.count > 0.0)
            {
                steadyCap += b.count;
                steadyWeightedDelay += b.count * b.delayMs;
            }
        }
        const double prevDelay = out.effectiveDelay.empty() ? st.lastValidDelay : out.effectiveDelay.back().value;
        const double tickDelay = (exactCap > 0.0)
                                     ? (exactWeightedDelay / exactCap)
                                     : ((steadyCap > 0.0) ? (steadyWeightedDelay / steadyCap) : prevDelay);
        const double holdDelay = (steadyCap > 0.0) ? (steadyWeightedDelay / steadyCap) : tickDelay;

        if (out.effectiveCapacity.empty() || out.effectiveCapacity.back().value != exactCap)
        {
            out.effectiveCapacity.push_back({t, exactCap});
        }
        if (out.effectiveDelay.empty() || out.effectiveDelay.back().value != tickDelay)
        {
            out.effectiveDelay.push_back({t, tickDelay});
        }
        if (nextT > t + 1)
        {
            if (out.effectiveCapacity.back().value != steadyCap)
            {
                out.effectiveCapacity.push_back({t + 1, steadyCap});
            }
            if (out.effectiveDelay.back().value != holdDelay)
            {
                out.effectiveDelay.push_back({t + 1, holdDelay});
            }
        }
    }
    if (out.effectiveCapacity.empty() || out.effectiveCapacity.back().ms != endMs)
    {
        out.effectiveCapacity.push_back({endMs, 0.0});
    }
    if (out.effectiveDelay.empty())
    {
        out.effectiveDelay.push_back({0, st.lastValidDelay});
    }
}

} // namespace

LineV2ScenarioData ReadLineV2Csv(const std::string& file, double defaultDelayMs)
{
    NS_ABORT_MSG_UNLESS(std::isfinite(defaultDelayMs) && defaultDelayMs >= 0.0,
                        "Invalid defaultDelayMs: " << defaultDelayMs);
    std::ifstream in(file);
    NS_ABORT_MSG_UNLESS(in.good(), "Cannot open lines_v2 CSV file " << file);

    static const std::set<std::string> kAllowedV2Cols = {
        "time", "cap", "up_cap", "down_cap",
        "delay", "up_delay", "down_delay",
        "queue", "up_queue", "down_queue", "comment"
    };

    std::map<std::string, size_t> cols;
    size_t ncols = 0;
    size_t tIdx = 0;
    bool hasCap = false, hasUpCap = false, hasDownCap = false;
    size_t capIdx = 0, upCapIdx = 0, downCapIdx = 0;
    bool hasDelay = false, hasUpDelay = false, hasDownDelay = false;
    size_t delayIdx = 0, upDelayIdx = 0, downDelayIdx = 0;
    bool hasQueue = false, hasUpQueue = false, hasDownQueue = false;
    size_t queueIdx = 0, upQueueIdx = 0, downQueueIdx = 0;
    bool hasComment = false;
    size_t commentIdx = 0;

    V2DirParserState upSt, downSt;
    upSt.lastValidDelay = defaultDelayMs;
    downSt.lastValidDelay = defaultDelayMs;

    bool isHalfDuplex = false;
    bool isRadioMobility = false;
    std::vector<LineV2RadioEvent> radioEvents;

    int64_t prevT = -1;
    size_t rowCount = 0;
    std::string raw;
    unsigned lineNo = 0;
    std::vector<std::string> fields;

    while (std::getline(in, raw))
    {
        ++lineNo;
        if (lineNo == 1 && raw.size() >= 3 &&
            static_cast<unsigned char>(raw[0]) == 0xEF &&
            static_cast<unsigned char>(raw[1]) == 0xBB &&
            static_cast<unsigned char>(raw[2]) == 0xBF)
        {
            raw.erase(0, 3);
        }
        const std::string trimmed = TrimStr(raw);
        if (trimmed.empty() || trimmed[0] == '#') continue;

        NS_ABORT_MSG_UNLESS(ParseCsvRow(raw, fields),
                            "Malformed CSV row in " << file << ":" << lineNo);

        if (cols.empty())
        {
            ncols = fields.size();
            for (size_t i = 0; i < ncols; ++i)
            {
                const std::string name = ToLowerStr(TrimStr(fields[i]));
                NS_ABORT_MSG_UNLESS(!name.empty() && kAllowedV2Cols.count(name) && !cols.count(name),
                                    "Invalid or duplicate lines_v2 CSV column '" << fields[i]
                                    << "' in " << file << ":" << lineNo);
                cols[name] = i;
            }
            NS_ABORT_MSG_UNLESS(cols.count("time"), "Missing time column in " << file << ":" << lineNo);
            tIdx = cols["time"];
            if (cols.count("cap")) { hasCap = true; capIdx = cols["cap"]; }
            if (cols.count("up_cap")) { hasUpCap = true; upCapIdx = cols["up_cap"]; }
            if (cols.count("down_cap")) { hasDownCap = true; downCapIdx = cols["down_cap"]; }
            NS_ABORT_MSG_UNLESS((hasCap || hasUpCap) && (hasCap || hasDownCap),
                                "Must provide cap or both up_cap and down_cap in " << file);
            if (cols.count("delay")) { hasDelay = true; delayIdx = cols["delay"]; }
            if (cols.count("up_delay")) { hasUpDelay = true; upDelayIdx = cols["up_delay"]; }
            if (cols.count("down_delay")) { hasDownDelay = true; downDelayIdx = cols["down_delay"]; }
            if (cols.count("queue")) { hasQueue = true; queueIdx = cols["queue"]; }
            if (cols.count("up_queue")) { hasUpQueue = true; upQueueIdx = cols["up_queue"]; }
            if (cols.count("down_queue")) { hasDownQueue = true; downQueueIdx = cols["down_queue"]; }
            if (cols.count("comment")) { hasComment = true; commentIdx = cols["comment"]; }
            continue;
        }

        NS_ABORT_MSG_UNLESS(fields.size() <= ncols,
                            "Too many CSV columns in " << file << ":" << lineNo);
        if (fields.size() < ncols) fields.resize(ncols);

        int64_t t = 0;
        NS_ABORT_MSG_UNLESS(ParseV2UnsignedInt(fields[tIdx], 1000000000000LL, t),
                            "Invalid unitless integer time in " << file << ":" << lineNo);
        if (rowCount == 0)
        {
            NS_ABORT_MSG_UNLESS(t == 0, "First CSV row must start at time=0 in " << file << ":" << lineNo);
        }
        else
        {
            NS_ABORT_MSG_UNLESS(t >= prevT, "time must be non-decreasing in " << file << ":" << lineNo);
        }

        const bool isSameTick = (rowCount > 0 && t == prevT);

        const std::string commonCap = hasCap ? TrimStr(fields[capIdx]) : std::string{};
        const std::string upCapRaw = hasUpCap ? TrimStr(fields[upCapIdx]) : std::string{};
        const std::string downCapRaw = hasDownCap ? TrimStr(fields[downCapIdx]) : std::string{};
        if (!commonCap.empty())
        {
            double dummy = 0.0;
            NS_ABORT_MSG_UNLESS(ParseV2NonNegativeFloat(commonCap, 100000.0, dummy),
                                "Invalid cap in " << file << ":" << lineNo);
        }

        const std::string commonDelay = hasDelay ? TrimStr(fields[delayIdx]) : std::string{};
        const std::string upDelayRaw = hasUpDelay ? TrimStr(fields[upDelayIdx]) : std::string{};
        const std::string downDelayRaw = hasDownDelay ? TrimStr(fields[downDelayIdx]) : std::string{};
        if (!commonDelay.empty())
        {
            double dummyD = 0.0;
            bool dummyDrop = false;
            NS_ABORT_MSG_UNLESS(ParseV2DelayOrDrop(commonDelay, dummyD, dummyDrop),
                                "Invalid delay in " << file << ":" << lineNo);
        }

        const std::string commonQueue = hasQueue ? TrimStr(fields[queueIdx]) : std::string{};
        const std::string upQueueRaw = hasUpQueue ? TrimStr(fields[upQueueIdx]) : std::string{};
        const std::string downQueueRaw = hasDownQueue ? TrimStr(fields[downQueueIdx]) : std::string{};
        if (!commonQueue.empty())
        {
            int64_t dummyQ = 0;
            NS_ABORT_MSG_UNLESS(ParseV2UnsignedInt(commonQueue, 1000000LL, dummyQ),
                                "Invalid queue in " << file << ":" << lineNo);
        }

        ProcessV2DirectionRow(
            upSt, t, isSameTick,
            !upCapRaw.empty() ? upCapRaw : commonCap,
            !upDelayRaw.empty() ? upDelayRaw : commonDelay,
            !upQueueRaw.empty() ? upQueueRaw : commonQueue,
            file, lineNo, "up");

        ProcessV2DirectionRow(
            downSt, t, isSameTick,
            !downCapRaw.empty() ? downCapRaw : commonCap,
            !downDelayRaw.empty() ? downDelayRaw : commonDelay,
            !downQueueRaw.empty() ? downQueueRaw : commonQueue,
            file, lineNo, "down");

        if (t == 0 && (!isSameTick))
        {
            NS_ABORT_MSG_UNLESS(upSt.hasInitCap && downSt.hasInitCap,
                                "Initial t=0 capacity required in " << file << ":" << lineNo);
        }

        if (hasComment && commentIdx < fields.size())
        {
            const std::string cmt = TrimStr(fields[commentIdx]);
            if (cmt.find("duplex=half") != std::string::npos ||
                cmt.find("duplex=radio") != std::string::npos ||
                cmt.find("RADIO ") != std::string::npos)
            {
                isHalfDuplex = true;
            }
            if (cmt.find("RADIO ") != std::string::npos)
            {
                isRadioMobility = true;
                LineV2RadioEvent rev;
                rev.ms = t;
                std::istringstream css(cmt);
                std::string tok;
                while (css >> tok)
                {
                    auto eq = tok.find('=');
                    if (eq == std::string::npos) continue;
                    std::string k = tok.substr(0, eq);
                    std::string v = tok.substr(eq + 1);
                    try
                    {
                        if (k == "tech") rev.tech = v;
                        else if (k == "id") rev.cellOrBssid = v;
                        else if (k == "rssi") rev.rssiDbm = std::stod(v);
                        else if (k == "rsrq") rev.rsrqDb = std::stod(v);
                        else if (k == "sinr") rev.sinrDb = std::stod(v);
                        else if (k == "busy") rev.busyLoad = std::clamp(std::stod(v), 0.0, 0.95);
                        else if (k == "wan_rtt") rev.wanRttMs = std::max(0.5, std::stod(v));
                        else if (k == "event")
                        {
                            if (v.find("SOFT_HO") != std::string::npos) rev.isSoftHandover = true;
                            if (v.find("HARD_HO") != std::string::npos) rev.isHardHandover = true;
                        }
                    }
                    catch (...)
                    {
                    }
                }
                radioEvents.push_back(std::move(rev));
            }
        }

        prevT = t;
        ++rowCount;
    }

    NS_ABORT_MSG_UNLESS(!cols.empty() && rowCount >= 2 && prevT > 0,
                        "lines_v2 CSV file must contain header and at least 2 rows ending at end_ms > 0: " << file);
    NS_ABORT_MSG_UNLESS(upSt.finalCapZero && downSt.finalCapZero,
                        "Final timestamp in lines_v2 CSV file must explicitly set capacity to 0: " << file);

    LineV2ScenarioData out;
    out.endMs = prevT;
    out.isHalfDuplex = isHalfDuplex;
    out.isRadioMobility = isRadioMobility;
    out.radioEvents = std::move(radioEvents);
    FinalizeV2DirectionSchedule(upSt, out.endMs, out.up);
    FinalizeV2DirectionSchedule(downSt, out.endMs, out.down);
    return out;
}

double BaseRttNow()
{
    int64_t t = Simulator::Now().GetMilliSeconds();
    return PeriodicLineValue(g_upDelay, t) + PeriodicLineValue(g_downDelay, t);
}

} // namespace tracebench
