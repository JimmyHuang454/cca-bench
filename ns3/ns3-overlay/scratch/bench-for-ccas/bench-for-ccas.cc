#include "hd-air-gate.h"
#include "hd-parser.h"
#include "hd-wifi-phy-hop.h"
#include "lines-link-gate.h"
#include "lines-parser.h"
#include "tls-workload.h"

#include "ns3/applications-module.h"
#include "ns3/core-module.h"
#include "ns3/internet-module.h"
#include "ns3/network-module.h"
#include "ns3/point-to-point-module.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <numeric>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace ns3;
using namespace benchforccas;

namespace
{

std::string
LowerAscii(std::string s)
{
    for (char& c : s)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool
IsCopaV3Name(const std::string& cc)
{
    return cc.rfind("copa-auto-v3", 0) == 0 || cc.rfind("copa_auto_v3", 0) == 0;
}

bool
IsCopaV4Name(const std::string& cc)
{
    return cc.rfind("copa-auto-v4", 0) == 0 || cc.rfind("copa_auto_v4", 0) == 0;
}

bool
IsCopaV5Name(const std::string& cc)
{
    return cc.rfind("copa-auto-v5", 0) == 0 || cc.rfind("copa_auto_v5", 0) == 0;
}

std::string
ResolveCcTypeName(const std::string& raw)
{
    const std::string cc = LowerAscii(raw);
    if (cc == "cubic") return "ns3::TcpCubic";
    if (cc == "bbr") return "ns3::TcpBbr";
    if (cc == "bbr2" || cc == "bbrv2") return "ns3::TcpBbrV2";
    if (cc == "bbr3" || cc == "bbrv3") return "ns3::TcpBbrV3";
    if (cc == "vegas") return "ns3::TcpVegas";
    if (cc == "newreno") return "ns3::TcpNewReno";
    if (cc == "copa" || cc == "copa-nc" || cc == "copa_nc" || cc == "copa+nosw")
        return "ns3::TcpCopa";
    if (IsCopaV5Name(cc)) return "ns3::TcpCopaAutoV5";
    if (IsCopaV4Name(cc)) return "ns3::TcpCopaAutoV4";
    if (IsCopaV3Name(cc)) return "ns3::TcpCopaAutoV3";
    if (cc == "copa-auto-v2" || cc == "copa_auto_v2") return "ns3::TcpCopaAutoV2";
    if (cc == "copa-auto" || cc == "copa_auto" || cc == "copa-kernel" || cc == "copa_kernel")
        return "ns3::TcpCopaKernel";
    if (cc == "mortise_copa" || cc == "mortise-copa") return "ns3::TcpMortiseCopa";
    return raw;
}

void
ConfigureCcDefaults(const std::string& raw)
{
    const std::string cc = LowerAscii(raw);
    if (IsCopaV5Name(cc))
    {
        const bool modeSwitching =
            (cc.find("+nosw") == std::string::npos && cc.find("_nc") == std::string::npos &&
             cc.find("-nc") == std::string::npos);
        const int32_t jitterUs = (cc.find("_j0") != std::string::npos) ? 0 : -1;
        uint32_t thetaMilli = 500U;
        const size_t tpos = cc.find("_theta");
        if (tpos != std::string::npos)
        {
            size_t p = tpos + 6;
            size_t end = p;
            while (end < cc.size() && std::isdigit(static_cast<unsigned char>(cc[end])))
            {
                ++end;
            }
            if (end > p)
            {
                const unsigned long parsed = std::stoul(cc.substr(p, end - p));
                if (parsed >= 10UL && parsed <= 995UL)
                {
                    thetaMilli = static_cast<uint32_t>(parsed);
                }
            }
        }
        Config::SetDefault("ns3::TcpCopaAutoV5::ModeSwitching", BooleanValue(modeSwitching));
        Config::SetDefault("ns3::TcpCopaAutoV5::JitterUs", IntegerValue(jitterUs));
        Config::SetDefault("ns3::TcpCopaAutoV5::ThetaMilli", UintegerValue(thetaMilli));
        Config::SetDefault("ns3::TcpCopaAutoV5::CopaClockUs", UintegerValue(1U));
    }
    else if (IsCopaV4Name(cc))
    {
        const bool modeSwitching =
            (cc.find("+nosw") == std::string::npos && cc.find("_nc") == std::string::npos &&
             cc.find("-nc") == std::string::npos);
        const int32_t jitterUs = (cc.find("_j0") != std::string::npos) ? 0 : -1;
        uint32_t thetaMilli = 500U;
        const size_t tpos = cc.find("_theta");
        if (tpos != std::string::npos)
        {
            size_t p = tpos + 6;
            size_t end = p;
            while (end < cc.size() && std::isdigit(static_cast<unsigned char>(cc[end])))
            {
                ++end;
            }
            if (end > p)
            {
                const unsigned long parsed = std::stoul(cc.substr(p, end - p));
                if (parsed >= 10UL && parsed <= 995UL)
                {
                    thetaMilli = static_cast<uint32_t>(parsed);
                }
            }
        }
        Config::SetDefault("ns3::TcpCopaAutoV4::ModeSwitching", BooleanValue(modeSwitching));
        Config::SetDefault("ns3::TcpCopaAutoV4::JitterUs", IntegerValue(jitterUs));
        Config::SetDefault("ns3::TcpCopaAutoV4::ThetaMilli", UintegerValue(thetaMilli));
        Config::SetDefault("ns3::TcpCopaAutoV4::CopaClockUs", UintegerValue(1U));
    }
    else if (IsCopaV3Name(cc))
    {
        uint32_t variant = 2U;
        if (cc.rfind("copa-auto-v3a", 0) == 0 || cc.rfind("copa_auto_v3a", 0) == 0)
        {
            variant = 0U;
        }
        else if (cc.rfind("copa-auto-v3b", 0) == 0 || cc.rfind("copa_auto_v3b", 0) == 0)
        {
            variant = 1U;
        }
        const bool modeSwitching =
            (cc.find("+nosw") == std::string::npos && cc.find("_nc") == std::string::npos &&
             cc.find("-nc") == std::string::npos);
        const int32_t jitterUs = (cc.find("_j0") != std::string::npos) ? 0 : -1;
        uint32_t thetaMilli = 500U;
        const size_t tpos = cc.find("_theta");
        if (tpos != std::string::npos)
        {
            size_t p = tpos + 6;
            size_t end = p;
            while (end < cc.size() && std::isdigit(static_cast<unsigned char>(cc[end])))
            {
                ++end;
            }
            if (end > p)
            {
                const unsigned long parsed = std::stoul(cc.substr(p, end - p));
                if (parsed >= 10UL && parsed <= 995UL)
                {
                    thetaMilli = static_cast<uint32_t>(parsed);
                }
            }
        }
        Config::SetDefault("ns3::TcpCopaAutoV3::Variant", UintegerValue(variant));
        Config::SetDefault("ns3::TcpCopaAutoV3::ModeSwitching", BooleanValue(modeSwitching));
        Config::SetDefault("ns3::TcpCopaAutoV3::JitterUs", IntegerValue(jitterUs));
        Config::SetDefault("ns3::TcpCopaAutoV3::ThetaMilli", UintegerValue(thetaMilli));
        Config::SetDefault("ns3::TcpCopaAutoV3::CopaClockUs", UintegerValue(1U));
    }
    else if (cc == "copa" || cc == "copa-nc" || cc == "copa_nc" || cc == "copa+nosw")
    {
        const bool modeSwitching = (cc == "copa");
        Config::SetDefault("ns3::TcpCopa::ModeSwitching", BooleanValue(modeSwitching));
    }
    else if (cc == "copa-auto" || cc == "copa_auto")
    {
        Config::SetDefault("ns3::TcpCopaKernel::Adaptive", BooleanValue(true));
        Config::SetDefault("ns3::TcpCopaKernel::CopaClockUs", UintegerValue(1U));
    }
    else if (cc == "copa-kernel" || cc == "copa_kernel")
    {
        Config::SetDefault("ns3::TcpCopaKernel::Adaptive", BooleanValue(false));
        Config::SetDefault("ns3::TcpCopaKernel::CopaClockUs", UintegerValue(1U));
    }
}

double
Percentile(std::vector<double> vals, double p)
{
    if (vals.empty())
    {
        return 0.0;
    }
    std::sort(vals.begin(), vals.end());
    double pos = p * (vals.size() - 1);
    size_t idx = static_cast<size_t>(std::floor(pos));
    size_t next = std::min(idx + 1, vals.size() - 1);
    double frac = pos - idx;
    return vals[idx] * (1.0 - frac) + vals[next] * frac;
}

double
MeanVal(const std::vector<double>& vals)
{
    if (vals.empty())
    {
        return 0.0;
    }
    const double sum = std::accumulate(vals.begin(), vals.end(), 0.0);
    return sum / static_cast<double>(vals.size());
}

double
GeoMeanVal(const std::vector<double>& vals)
{
    if (vals.empty())
    {
        return 0.0;
    }
    double logSum = 0.0;
    for (double v : vals)
    {
        logSum += std::log(std::max(v, 1e-6));
    }
    return std::exp(logSum / static_cast<double>(vals.size()));
}

bool
ParseWorkloadCsvRow(const std::string& rawLine, std::vector<std::string>& fields)
{
    fields.clear();
    std::string line = rawLine;
    if (!line.empty() && line.back() == '\r')
    {
        line.pop_back();
    }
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
        ++i;
    }
    return true;
}

bool
ParseWorkloadTimeMs(const std::string& raw, double& outMs)
{
    const auto first = raw.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return false;
    const auto last = raw.find_last_not_of(" \t\r\n");
    const std::string s = raw.substr(first, last - first + 1);
    const std::string lower = LowerAscii(s);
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
    std::istringstream iss(numStr);
    double val = 0.0;
    if (!(iss >> val) || !iss.eof() || !std::isfinite(val) || val < 0.0) return false;
    const double ms = val * mult;
    if (!std::isfinite(ms)) return false;
    outMs = ms;
    return true;
}

bool
ParseWorkloadSizeBytes(const std::string& raw, uint64_t& outBytes)
{
    const auto first = raw.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return false;
    const auto last = raw.find_last_not_of(" \t\r\n");
    const std::string s = raw.substr(first, last - first + 1);
    const std::string lower = LowerAscii(s);
    std::string numStr = s;
    double mult = 1.0;
    bool hasUnit = false;
    if (lower.size() > 2 && lower.compare(lower.size() - 2, 2, "mb") == 0)
    {
        numStr = s.substr(0, s.size() - 2);
        mult = 1024.0 * 1024.0;
        hasUnit = true;
    }
    else if (lower.size() > 2 && lower.compare(lower.size() - 2, 2, "kb") == 0)
    {
        numStr = s.substr(0, s.size() - 2);
        mult = 1024.0;
        hasUnit = true;
    }
    else if (lower.size() > 1 && lower.back() == 'm')
    {
        numStr = s.substr(0, s.size() - 1);
        mult = 1024.0 * 1024.0;
        hasUnit = true;
    }
    else if (lower.size() > 1 && lower.back() == 'k')
    {
        numStr = s.substr(0, s.size() - 1);
        mult = 1024.0;
        hasUnit = true;
    }
    else if (lower.size() > 1 && lower.back() == 'b')
    {
        numStr = s.substr(0, s.size() - 1);
        mult = 1.0;
        hasUnit = true;
    }
    if (numStr.empty() || std::isspace(static_cast<unsigned char>(numStr.back()))) return false;
    if (!hasUnit)
    {
        if (numStr.find_first_not_of("0123456789") != std::string::npos) return false;
        std::istringstream iss(numStr);
        int64_t val = 0;
        if (!(iss >> val) || !iss.eof() || val <= 0 || val > 100000000) return false;
        outBytes = static_cast<uint64_t>(val);
        return true;
    }
    std::istringstream iss(numStr);
    double val = 0.0;
    if (!(iss >> val) || !iss.eof() || !std::isfinite(val) || val <= 0.0) return false;
    const double scaled = std::round(val * mult);
    if (!std::isfinite(scaled) || scaled < 1.0 || scaled > 100000000.0) return false;
    outBytes = static_cast<uint64_t>(scaled);
    return true;
}

bool
LoadWorkloadCsvFile(const std::string& path,
                    std::vector<double>& arrSec,
                    std::vector<uint32_t>& sizes,
                    double startOffsetS)
{
    std::ifstream f(path);
    if (!f) return false;
    static const std::set<std::string> kAllowed = {"time", "size", "comment"};
    std::map<std::string, size_t> cols;
    size_t ncols = 0, tIdx = 0, sIdx = 0;
    double prevMs = -1.0;
    std::string raw;
    std::vector<std::string> fields;
    unsigned lineNo = 0;
    while (std::getline(f, raw))
    {
        ++lineNo;
        if (lineNo == 1 && raw.size() >= 3 &&
            static_cast<unsigned char>(raw[0]) == 0xEF &&
            static_cast<unsigned char>(raw[1]) == 0xBB &&
            static_cast<unsigned char>(raw[2]) == 0xBF)
        {
            raw.erase(0, 3);
        }
        const auto first = raw.find_first_not_of(" \t\r\n");
        if (first == std::string::npos || raw[first] == '#') continue;
        if (!ParseWorkloadCsvRow(raw, fields)) return false;
        if (cols.empty())
        {
            ncols = fields.size();
            for (size_t i = 0; i < ncols; ++i)
            {
                const auto f0 = fields[i].find_first_not_of(" \t\r\n");
                if (f0 == std::string::npos) return false;
                const auto f1 = fields[i].find_last_not_of(" \t\r\n");
                std::string name = LowerAscii(fields[i].substr(f0, f1 - f0 + 1));
                if (!kAllowed.count(name) || cols.count(name)) return false;
                cols[name] = i;
            }
            if (!cols.count("time") || !cols.count("size")) return false;
            tIdx = cols["time"];
            sIdx = cols["size"];
            continue;
        }
        if (fields.size() > ncols) return false;
        if (fields.size() < ncols) fields.resize(ncols);
        double absMs = 0.0;
        uint64_t sz = 0;
        if (!ParseWorkloadTimeMs(fields[tIdx], absMs) ||
            (prevMs >= 0.0 && absMs < prevMs) ||
            !ParseWorkloadSizeBytes(fields[sIdx], sz) || sz == 0)
        {
            return false;
        }
        prevMs = absMs;
        arrSec.push_back(startOffsetS + absMs / 1000.0);
        sizes.push_back(static_cast<uint32_t>(sz));
    }
    return !cols.empty() && !arrSec.empty();
}

struct TcpFlowStats
{
    double warmupS{1.0};
    uint64_t txDataPkts{0};
    uint64_t txDataBytes{0};
    uint64_t retransPkts{0};
    uint64_t retransBytes{0};
    uint64_t rtoCount{0};
    std::vector<double> rttSamplesMs;

    void OnTx(Ptr<const Packet> p, const TcpHeader&, Ptr<const TcpSocketBase>)
    {
        if (Simulator::Now().GetSeconds() >= warmupS && p->GetSize() > 0)
        {
            txDataPkts++;
            txDataBytes += p->GetSize();
        }
    }

    void OnRetrans(Ptr<const Packet> p,
                   const TcpHeader&,
                   const Address&,
                   const Address&,
                   Ptr<const TcpSocketBase>)
    {
        if (Simulator::Now().GetSeconds() >= warmupS && p->GetSize() > 0)
        {
            retransPkts++;
            retransBytes += p->GetSize();
        }
    }

    void OnCongState(TcpSocketState::TcpCongState_t oldState,
                     TcpSocketState::TcpCongState_t newState)
    {
        if (Simulator::Now().GetSeconds() >= warmupS &&
            newState == TcpSocketState::CA_LOSS &&
            oldState != TcpSocketState::CA_LOSS)
        {
            rtoCount++;
        }
    }

    void OnRttSample(Time rtt)
    {
        if (Simulator::Now().GetSeconds() >= warmupS)
        {
            rttSamplesMs.push_back(rtt.GetSeconds() * 1e3);
        }
    }

    void AttachSocket(Ptr<Socket> sock)
    {
        Ptr<TcpSocketBase> tcp = DynamicCast<TcpSocketBase>(sock);
        if (!tcp)
        {
            return;
        }
        tcp->TraceConnectWithoutContext("Tx", MakeCallback(&TcpFlowStats::OnTx, this));
        tcp->TraceConnectWithoutContext("Retransmission",
                                        MakeCallback(&TcpFlowStats::OnRetrans, this));
        tcp->TraceConnectWithoutContext("CongState",
                                        MakeCallback(&TcpFlowStats::OnCongState, this));
        tcp->TraceConnectWithoutContext("RttSample",
                                        MakeCallback(&TcpFlowStats::OnRttSample, this));
    }
};

struct RctLedger
{
    struct PendingReq
    {
        uint64_t endByte{0};
        uint32_t reqBytes{0};
        Time submitTime{Seconds(0)};
    };

    const std::vector<MixedHopTrace>* hops{nullptr};
    bool loopTrace{true};
    double phaseFrac{0.0};
    double warmupS{1.0};
    uint64_t totalSubmittedBytes{0};
    std::deque<PendingReq> pending;
    std::vector<double> rctMs;
    std::vector<double> rctSlowdown;

    void RecordSubmit(uint32_t bytes, Time now)
    {
        totalSubmittedBytes += bytes;
        pending.push_back(PendingReq{totalSubmittedBytes, bytes, now});
    }

    void OnBytesReceived(uint64_t totalRxBytes, Time now)
    {
        while (!pending.empty() && totalRxBytes >= pending.front().endByte)
        {
            const auto& req = pending.front();
            if (req.submitTime.GetSeconds() >= warmupS)
            {
                const double actualMs = (now - req.submitTime).GetSeconds() * 1e3;
                rctMs.push_back(actualMs);
                if (hops)
                {
                    const double idealMs = ComputeMixedOracleIdealFctMs(
                        *hops, loopTrace, false, req.submitTime.GetSeconds() * 1e3, req.reqBytes, phaseFrac);
                    rctSlowdown.push_back(std::max(1.0, actualMs / idealMs));
                }
            }
            pending.pop_front();
        }
    }
};

struct FctSpec
{
    uint32_t id{0};
    double submitS{0.0};
    uint32_t bytes{0};
};

struct FctLedger
{
    const std::vector<MixedHopTrace>* hops{nullptr};
    bool loopTrace{true};
    double phaseFrac{0.0};
    double warmupS{1.0};
    std::vector<FctSpec> specs;

    std::vector<double> allSlowdown;
    std::vector<double> smallSlowdown; // < 100 KB
    std::vector<double> medSlowdown;   // [100 KB, 1 MB)
    std::vector<double> largeSlowdown; // >= 1 MB

    void RecordComplete(uint32_t flowId, uint32_t bytes, Time finishTime)
    {
        if (flowId >= specs.size())
        {
            return;
        }
        const double submitS = specs[flowId].submitS;
        if (submitS < warmupS)
        {
            return;
        }
        const double actualMs = (finishTime.GetSeconds() - submitS) * 1e3;
        const double idealMs =
            hops ? ComputeMixedOracleIdealFctMs(*hops, loopTrace, true, submitS * 1e3, bytes, phaseFrac)
                 : 1.0;
        const double sd = std::max(1.0, actualMs / idealMs);
        allSlowdown.push_back(sd);
        if (bytes < 100 * 1024U)
        {
            smallSlowdown.push_back(sd);
        }
        else if (bytes < 1024 * 1024U)
        {
            medSlowdown.push_back(sd);
        }
        else
        {
            largeSlowdown.push_back(sd);
        }
    }
};

class UnifiedTcpSender : public Application
{
  public:
    void Setup(Address peer,
               bool rctMode,
               uint32_t reqBytes,
               uint32_t reqIntervalMs,
               Time stopTime,
               TcpFlowStats* stats,
               RctLedger* ledger)
    {
        m_peer = peer;
        m_rctMode = rctMode;
        m_traceMode = false;
        m_reqBytes = reqBytes;
        m_reqIntervalMs = reqIntervalMs;
        m_stopTime = stopTime;
        m_stats = stats;
        m_ledger = ledger;
    }

    void SetupTrace(Address peer,
                    std::vector<double> arrSec,
                    std::vector<uint32_t> sizes,
                    Time stopTime,
                    TcpFlowStats* stats,
                    RctLedger* ledger)
    {
        m_peer = peer;
        m_rctMode = true;
        m_traceMode = true;
        m_traceArrSec = std::move(arrSec);
        m_traceSizes = std::move(sizes);
        m_stopTime = stopTime;
        m_stats = stats;
        m_ledger = ledger;
    }

  private:
    void StartApplication() override
    {
        m_socket = Socket::CreateSocket(GetNode(), TcpSocketFactory::GetTypeId());
        if (m_stats)
        {
            m_stats->AttachSocket(m_socket);
        }
        m_socket->SetSendCallback(MakeCallback(&UnifiedTcpSender::OnSendSpace, this));
        m_socket->Connect(m_peer);

        if (m_traceMode)
        {
            const double nowS = Simulator::Now().GetSeconds();
            const double stopS = m_stopTime.GetSeconds();
            for (size_t i = 0; i < m_traceArrSec.size(); ++i)
            {
                if (m_traceArrSec[i] + 0.05 >= stopS)
                {
                    break;
                }
                const double delayS = std::max(0.0, m_traceArrSec[i] - nowS);
                m_traceEvents.push_back(Simulator::Schedule(Seconds(delayS),
                                                            &UnifiedTcpSender::QueueTraceFrame,
                                                            this,
                                                            m_traceSizes[i]));
            }
        }
        else if (m_rctMode)
        {
            ScheduleNextRequest();
        }
        else
        {
            PumpBulk();
        }
    }

    void StopApplication() override
    {
        if (m_reqEvent.IsPending())
        {
            Simulator::Cancel(m_reqEvent);
        }
        for (auto& ev : m_traceEvents)
        {
            if (ev.IsPending())
            {
                Simulator::Cancel(ev);
            }
        }
        m_traceEvents.clear();
        if (m_socket)
        {
            m_socket->Close();
        }
    }

    void QueueTraceFrame(uint32_t bytes)
    {
        if (!m_socket || Simulator::Now() + MilliSeconds(50) >= m_stopTime)
        {
            return;
        }
        m_pendingBytes += bytes;
        if (m_ledger)
        {
            m_ledger->RecordSubmit(bytes, Simulator::Now());
        }
        PumpRct();
    }

    void ScheduleNextRequest()
    {
        if (!m_socket)
        {
            return;
        }
        const Time now = Simulator::Now();
        if (now + MilliSeconds(50) >= m_stopTime)
        {
            return;
        }
        m_pendingBytes += m_reqBytes;
        if (m_ledger)
        {
            m_ledger->RecordSubmit(m_reqBytes, now);
        }
        PumpRct();

        const Time nextAt = now + MilliSeconds(m_reqIntervalMs);
        if (nextAt + MilliSeconds(50) < m_stopTime)
        {
            m_reqEvent = Simulator::Schedule(MilliSeconds(m_reqIntervalMs),
                                             &UnifiedTcpSender::ScheduleNextRequest,
                                             this);
        }
    }

    void OnSendSpace(Ptr<Socket>, uint32_t)
    {
        if (m_rctMode)
        {
            PumpRct();
        }
        else
        {
            PumpBulk();
        }
    }

    void PumpBulk()
    {
        while (m_socket && m_socket->GetTxAvailable() > 0)
        {
            const uint32_t avail = m_socket->GetTxAvailable();
            const uint32_t chunk = std::min<uint32_t>(avail, 65536U);
            const int sent = m_socket->Send(Create<Packet>(chunk));
            if (sent <= 0)
            {
                break;
            }
        }
    }

    void PumpRct()
    {
        while (m_socket && m_pendingBytes > 0)
        {
            const uint32_t avail = m_socket->GetTxAvailable();
            if (avail == 0)
            {
                break;
            }
            const uint32_t chunk = static_cast<uint32_t>(
                std::min<uint64_t>(m_pendingBytes, std::min<uint32_t>(avail, 65536U)));
            const int sent = m_socket->Send(Create<Packet>(chunk));
            if (sent <= 0)
            {
                break;
            }
            m_pendingBytes -= static_cast<uint64_t>(sent);
        }
    }

    Address m_peer;
    Ptr<Socket> m_socket;
    bool m_rctMode{false};
    bool m_traceMode{false};
    uint32_t m_reqBytes{65536};
    uint32_t m_reqIntervalMs{40};
    Time m_stopTime{Seconds(15)};
    TcpFlowStats* m_stats{nullptr};
    RctLedger* m_ledger{nullptr};
    uint64_t m_pendingBytes{0};
    EventId m_reqEvent;
    std::vector<double> m_traceArrSec;
    std::vector<uint32_t> m_traceSizes;
    std::vector<EventId> m_traceEvents;
};

class UnifiedTcpReceiver : public Application
{
  public:
    void Setup(uint16_t port, double warmupS, RctLedger* ledger)
    {
        m_port = port;
        m_warmupS = warmupS;
        m_ledger = ledger;
    }

    uint64_t GetTotalRx() const { return m_totalRx; }
    uint64_t GetWarmupRx() const { return m_warmupRx; }

    void SnapshotWarmup()
    {
        m_warmupRx = m_totalRx;
    }

  private:
    void StartApplication() override
    {
        m_listen = Socket::CreateSocket(GetNode(), TcpSocketFactory::GetTypeId());
        m_listen->Bind(InetSocketAddress(Ipv4Address::GetAny(), m_port));
        m_listen->Listen();
        m_listen->SetAcceptCallback(MakeNullCallback<bool, Ptr<Socket>, const Address&>(),
                                    MakeCallback(&UnifiedTcpReceiver::OnAccept, this));
    }

    void StopApplication() override
    {
        for (auto& c : m_conns)
        {
            c->Close();
        }
        if (m_listen)
        {
            m_listen->Close();
        }
    }

    void OnAccept(Ptr<Socket> s, const Address&)
    {
        s->SetRecvCallback(MakeCallback(&UnifiedTcpReceiver::OnRead, this));
        m_conns.push_back(s);
    }

    void OnRead(Ptr<Socket> s)
    {
        Ptr<Packet> p;
        while ((p = s->Recv()) && p->GetSize() > 0)
        {
            m_totalRx += p->GetSize();
            if (m_ledger)
            {
                m_ledger->OnBytesReceived(m_totalRx, Simulator::Now());
            }
        }
    }

    uint16_t m_port{5001};
    double m_warmupS{1.0};
    RctLedger* m_ledger{nullptr};
    Ptr<Socket> m_listen;
    std::vector<Ptr<Socket>> m_conns;
    uint64_t m_totalRx{0};
    uint64_t m_warmupRx{0};
};

class FctSingleFlowSender : public Application
{
  public:
    void Setup(Address peer, uint32_t flowId, uint32_t flowBytes, TcpFlowStats* stats)
    {
        m_peer = peer;
        m_flowId = flowId;
        m_flowBytes = flowBytes;
        m_stats = stats;
    }

  private:
    void StartApplication() override
    {
        m_socket = Socket::CreateSocket(GetNode(), TcpSocketFactory::GetTypeId());
        if (m_stats)
        {
            m_stats->AttachSocket(m_socket);
        }
        m_socket->SetSendCallback(MakeCallback(&FctSingleFlowSender::OnSendSpace, this));
        m_socket->Connect(m_peer);
        Pump();
    }

    void StopApplication() override
    {
        if (m_socket)
        {
            m_socket->Close();
        }
    }

    void OnSendSpace(Ptr<Socket>, uint32_t)
    {
        Pump();
    }

    void Pump()
    {
        if (!m_socket)
        {
            return;
        }
        if (!m_sentHeader)
        {
            if (m_socket->GetTxAvailable() < 8)
            {
                return;
            }
            uint8_t hdr[8];
            std::memcpy(hdr, &m_flowId, 4);
            std::memcpy(hdr + 4, &m_flowBytes, 4);
            const int s = m_socket->Send(Create<Packet>(hdr, 8));
            if (s < 8)
            {
                return;
            }
            m_sentHeader = true;
            m_remBytes = m_flowBytes;
        }
        while (m_remBytes > 0)
        {
            const uint32_t avail = m_socket->GetTxAvailable();
            if (avail == 0)
            {
                break;
            }
            const uint32_t chunk = std::min<uint32_t>(m_remBytes, std::min<uint32_t>(avail, 65536U));
            const int sent = m_socket->Send(Create<Packet>(chunk));
            if (sent <= 0)
            {
                break;
            }
            m_remBytes -= static_cast<uint32_t>(sent);
        }
        if (m_sentHeader && m_remBytes == 0 && !m_closed)
        {
            m_closed = true;
            m_socket->Close();
        }
    }

    Address m_peer;
    uint32_t m_flowId{0};
    uint32_t m_flowBytes{0};
    TcpFlowStats* m_stats{nullptr};
    Ptr<Socket> m_socket;
    bool m_sentHeader{false};
    bool m_closed{false};
    uint32_t m_remBytes{0};
};

class FctMultiFlowReceiver : public Application
{
  public:
    void Setup(uint16_t port, FctLedger* ledger)
    {
        m_port = port;
        m_ledger = ledger;
    }

    uint64_t GetTotalRx() const { return m_totalRx; }
    uint64_t GetWarmupRx() const { return m_warmupRx; }
    void SnapshotWarmup() { m_warmupRx = m_totalRx; }

  private:
    struct ConnState
    {
        uint32_t hdrRead{0};
        uint8_t hdr[8]{};
        uint32_t flowId{0};
        uint32_t expectedBytes{0};
        uint64_t payloadRx{0};
        bool done{false};
    };

    void StartApplication() override
    {
        m_listen = Socket::CreateSocket(GetNode(), TcpSocketFactory::GetTypeId());
        m_listen->Bind(InetSocketAddress(Ipv4Address::GetAny(), m_port));
        m_listen->Listen();
        m_listen->SetAcceptCallback(MakeNullCallback<bool, Ptr<Socket>, const Address&>(),
                                    MakeCallback(&FctMultiFlowReceiver::OnAccept, this));
    }

    void StopApplication() override
    {
        for (auto& [sock, _] : m_states)
        {
            sock->Close();
        }
        if (m_listen)
        {
            m_listen->Close();
        }
    }

    void OnAccept(Ptr<Socket> s, const Address&)
    {
        m_states[s.operator->()] = ConnState{};
        m_heldSockets.push_back(s);
        s->SetRecvCallback(MakeCallback(&FctMultiFlowReceiver::OnRead, this));
    }

    void OnRead(Ptr<Socket> s)
    {
        auto it = m_states.find(s.operator->());
        if (it == m_states.end())
        {
            return;
        }
        ConnState& st = it->second;
        Ptr<Packet> p;
        while ((p = s->Recv()) && p->GetSize() > 0)
        {
            const uint32_t sz = p->GetSize();
            std::vector<uint8_t> buf(sz);
            p->CopyData(buf.data(), sz);

            uint32_t offset = 0;
            if (st.hdrRead < 8)
            {
                const uint32_t take = std::min<uint32_t>(sz, 8 - st.hdrRead);
                std::memcpy(st.hdr + st.hdrRead, buf.data(), take);
                st.hdrRead += take;
                offset += take;
                if (st.hdrRead == 8)
                {
                    std::memcpy(&st.flowId, st.hdr, 4);
                    std::memcpy(&st.expectedBytes, st.hdr + 4, 4);
                }
            }

            if (offset < sz)
            {
                const uint32_t payloadLen = sz - offset;
                st.payloadRx += payloadLen;
                m_totalRx += payloadLen;
            }

            if (st.hdrRead == 8 && !st.done && st.payloadRx >= st.expectedBytes)
            {
                st.done = true;
                if (m_ledger)
                {
                    m_ledger->RecordComplete(st.flowId, st.expectedBytes, Simulator::Now());
                }
            }
        }
    }

    uint16_t m_port{5003};
    FctLedger* m_ledger{nullptr};
    Ptr<Socket> m_listen;
    std::vector<Ptr<Socket>> m_heldSockets;
    std::map<Socket*, ConnState> m_states;
    uint64_t m_totalRx{0};
    uint64_t m_warmupRx{0};
};

struct HopGateAdapter
{
    std::function<uint64_t()> getQueueOccupancyBytes;
    std::function<uint64_t()> getTailDrops;
    std::function<uint64_t()> getPolicerDrops;
    std::function<uint64_t()> getPhysDrops;
    std::function<uint64_t()> getFlushDrops;
    std::function<uint64_t()> getDownDrops;
    std::function<const std::vector<double>&()> getQDelaysMs;
    std::function<const std::vector<double>&()> getE2eQDelaysMs;
};

struct TimeSeriesSampler
{
    std::vector<HopGateAdapter> hops;
    Ptr<UnifiedTcpReceiver> bulkSink;
    Ptr<FctMultiFlowReceiver> fctSink;
    Ptr<TlsSessionServer> tlsSink;
    Ptr<PacketSink> revSink;
    std::ofstream out;
    uint64_t lastFwdBytes{0};
    uint64_t lastRevBytes{0};
    double warmupS{1.0};
    uint64_t warmupRevBytes{0};
    bool capturedWarmup{false};
    Time stopAt;

    void Sample()
    {
        const double nowS = Simulator::Now().GetSeconds();
        const uint64_t curFwd =
            (bulkSink ? bulkSink->GetTotalRx() : 0) +
            (fctSink ? fctSink->GetTotalRx() : 0) +
            (tlsSink ? tlsSink->GetTotalRx() : 0);
        const uint64_t curRev = revSink ? revSink->GetTotalRx() : 0;
        const double fwdMbps = static_cast<double>(curFwd - lastFwdBytes) * 8.0 / 0.1 / 1e6;
        const double revMbps = static_cast<double>(curRev - lastRevBytes) * 8.0 / 0.1 / 1e6;
        lastFwdBytes = curFwd;
        lastRevBytes = curRev;

        if (!capturedWarmup && nowS + 1e-9 >= warmupS)
        {
            if (bulkSink) bulkSink->SnapshotWarmup();
            if (fctSink) fctSink->SnapshotWarmup();
            if (tlsSink) tlsSink->SnapshotWarmup();
            warmupRevBytes = curRev;
            capturedWarmup = true;
        }

        if (out.is_open())
        {
            uint64_t totalQU = 0;
            uint64_t totalTail = 0;
            uint64_t totalPolicer = 0;
            uint64_t totalPhys = 0;
            uint64_t totalFlush = 0;
            for (const auto& h : hops)
            {
                totalQU += h.getQueueOccupancyBytes() / LinesLinkGate::MTU_BYTES;
                totalTail += h.getTailDrops();
                totalPolicer += h.getPolicerDrops();
                totalPhys += h.getPhysDrops();
                totalFlush += h.getFlushDrops();
            }
            out << std::fixed << std::setprecision(2) << nowS << ","
                << fwdMbps << "," << revMbps << ","
                << totalQU << "," << totalTail << "," << totalPolicer << ","
                << totalPhys << "," << totalFlush << "\n";
        }

        if (!Simulator::IsFinished() && Simulator::Now() + MilliSeconds(100) <= stopAt)
        {
            Simulator::Schedule(MilliSeconds(100), &TimeSeriesSampler::Sample, this);
        }
    }
};

std::vector<FctSpec>
GenerateMixedFlows(double durationS, double flowRate, uint32_t seed)
{
    std::vector<FctSpec> specs;
    std::mt19937 rng(seed);
    std::exponential_distribution<double> interArr(std::max(0.2, flowRate));
    std::uniform_real_distribution<double> u01(0.0, 1.0);

    const uint32_t smallSizes[] = {16 * 1024U, 32 * 1024U, 64 * 1024U};
    const uint32_t medSizes[] = {128 * 1024U, 256 * 1024U, 512 * 1024U};
    const uint32_t largeSizes[] = {1024 * 1024U, 2048 * 1024U};

    double t = 0.25;
    uint32_t id = 0;
    const double cutoff = std::max(1.0, durationS - 2.0);
    while (t < cutoff)
    {
        double r = u01(rng);
        uint32_t sz = 0;
        if (r < 0.65)
        {
            sz = smallSizes[id % 3];
        }
        else if (r < 0.90)
        {
            sz = medSizes[id % 3];
        }
        else
        {
            sz = largeSizes[id % 2];
        }
        specs.push_back(FctSpec{id, t, sz});
        id++;
        t += std::max(0.01, interArr(rng));
    }
    return specs;
}

} // namespace

int
main(int argc, char* argv[])
{
    std::string traceLines;
    std::string hopTraces;
    std::string wirelessEngine = "fast";
    std::string cca = "cubic";
    std::string workload = "bulk";
    std::string workloadFile;
    uint32_t reqSizeKB = 64;
    uint32_t reqIntervalMs = 40;
    uint32_t tlsRecordBytes = 16384;
    uint32_t tlsCertBytes = 3840;
    uint32_t tlsVersion = 0;
    double flowRate = 5.0;
    bool bgFlow = true;
    uint32_t seed = 42;
    uint32_t runIdx = 1;
    double phaseFrac = 0.0;
    double durationS = 15.0;
    double warmupS = 1.0;
    bool loopTrace = true;
    bool duplex = false;
    bool pacing = true;
    bool preserveOrder = true;
    std::string outCsv;

    CommandLine cmd(__FILE__);
    cmd.AddValue("traceLines", "Single Lines/HD CSV trace (Client->Server bottleneck)", traceLines);
    cmd.AddValue("hopTraces", "Comma-separated CSV traces for multi-hop cascade (*.hd.csv,*.fd.csv)", hopTraces);
    cmd.AddValue("wirelessEngine", "Wireless engine tier for *.hd.csv: fast | phy", wirelessEngine);
    cmd.AddValue("cca", "Congestion control algorithm (cubic, bbr, vegas, newreno, etc.)", cca);
    cmd.AddValue("workload", "Workload type: bulk | rct | fct | http2 | http2_tls13 | http2_tls12 | tls", workload);
    cmd.AddValue("workloadFile", "Trace-driven frame CSV path (time,size) for --workload=http2", workloadFile);
    cmd.AddValue("reqSizeKB", "Request payload size in KiB for --workload=rct", reqSizeKB);
    cmd.AddValue("reqIntervalMs", "Request arrival interval [ms] for --workload=rct", reqIntervalMs);
    cmd.AddValue("tlsRecordBytes", "Max TLS record plaintext payload [B] for --workload=http2_tls*", tlsRecordBytes);
    cmd.AddValue("tlsCertBytes", "TLS ServerHello+Cert flight size [B] for --workload=http2_tls*", tlsCertBytes);
    cmd.AddValue("tlsVersion", "TLS version (12 or 13; 0=auto from workload)", tlsVersion);
    cmd.AddValue("flowRate", "Mean flow arrival rate [flows/s] for --workload=fct", flowRate);
    cmd.AddValue("bgFlow", "Include 1 competing background elephant TCP flow in --workload=fct", bgFlow);
    cmd.AddValue("seed", "Deterministic RNG seed for FCT and ns-3 RngSeedManager", seed);
    cmd.AddValue("run", "ns-3 RngSeedManager run index", runIdx);
    cmd.AddValue("phaseFrac", "Periodic trace start phase offset in [0, 1)", phaseFrac);
    cmd.AddValue("durationS", "Simulation duration [s]", durationS);
    cmd.AddValue("warmupS", "Warmup seconds excluded from steady-state stats [s]", warmupS);
    cmd.AddValue("loop", "Loop trace when durationS > trace endMs", loopTrace);
    cmd.AddValue("duplex", "Also enable reverse Server->Client TCP flow", duplex);
    cmd.AddValue("pacing", "Enable ns-3 TCP pacing", pacing);
    cmd.AddValue("preserveOrder", "Enforce per-hop FIFO delivery order across delay changes", preserveOrder);
    cmd.AddValue("outCsv", "Optional path for 100 ms time-series CSV", outCsv);
    cmd.Parse(argc, argv);

    wirelessEngine = LowerAscii(wirelessEngine);
    RngSeedManager::SetSeed(seed);
    RngSeedManager::SetRun(runIdx);

    const std::string wl = LowerAscii(workload);
    const bool rctMode = (wl == "rct");
    const bool fctMode = (wl == "fct");
    const bool tls12Named = (wl == "http2_tls12" || wl == "tls12" || wl == "https12");
    const bool tls13Named =
        (wl == "http2_tls13" || wl == "tls13" || wl == "tls" || wl == "https" || wl == "http2_tls");
    const bool tlsMode = (tls12Named || tls13Named);
    const bool http2Mode =
        (wl == "http2" || wl == "http2_plain" || wl == "h2c" || wl == "http2_rr" ||
         wl == "http2_srpt" || wl == "app");
    const uint32_t effTlsVersion =
        (tlsVersion == 12U || tlsVersion == 13U) ? tlsVersion : (tls12Named ? 12U : 13U);

    std::vector<double> traceArrSec;
    std::vector<uint32_t> traceSizes;
    if (http2Mode)
    {
        NS_ABORT_MSG_UNLESS(!workloadFile.empty(),
                            "Must pass --workloadFile=<path.csv> for --workload=" << workload);
        NS_ABORT_MSG_UNLESS(LoadWorkloadCsvFile(workloadFile, traceArrSec, traceSizes, 0.2),
                            "Failed to load workload CSV: " << workloadFile);
    }

    std::vector<std::string> tracePaths;
    if (!hopTraces.empty())
    {
        std::stringstream ss(hopTraces);
        std::string item;
        while (std::getline(ss, item, ','))
        {
            std::string trimmed = Trim(item);
            if (!trimmed.empty())
            {
                tracePaths.push_back(trimmed);
            }
        }
    }
    else if (!traceLines.empty())
    {
        tracePaths.push_back(traceLines);
    }
    else
    {
        NS_ABORT_MSG("Must pass --traceLines=<file.csv> or --hopTraces=<h1.csv,h2.csv>");
    }

    const std::string ccType = ResolveCcTypeName(cca);
    TypeId ccTid;
    NS_ABORT_MSG_UNLESS(TypeId::LookupByNameFailSafe(ccType, &ccTid),
                        "Unknown TCP CongestionOps TypeId: " << ccType);

    Config::SetDefault("ns3::TcpSocket::SegmentSize", UintegerValue(1448));
    Config::SetDefault("ns3::TcpSocket::SndBufSize", UintegerValue(8 * 1024 * 1024));
    Config::SetDefault("ns3::TcpSocket::RcvBufSize", UintegerValue(8 * 1024 * 1024));
    Config::SetDefault("ns3::TcpSocketBase::Sack", BooleanValue(true));
    Config::SetDefault("ns3::TcpSocketBase::ClockGranularity", TimeValue(MilliSeconds(1)));
    Config::SetDefault("ns3::TcpSocketState::EnablePacing", BooleanValue(pacing));
    Config::SetDefault("ns3::TcpL4Protocol::RecoveryType", TypeIdValue(TcpPrrRecovery::GetTypeId()));
    Config::SetDefault("ns3::TcpL4Protocol::SocketType", TypeIdValue(ccTid));
    ConfigureCcDefaults(cca);

    const size_t numHops = tracePaths.size();
    std::vector<MixedHopTrace> parsedHops;
    parsedHops.reserve(numHops);
    for (const auto& path : tracePaths)
    {
        MixedHopTrace hop;
        hop.isHd = IsHalfDuplexTracePath(path);
        if (hop.isHd)
        {
            hop.hd = ParseHdCsv(path);
        }
        else
        {
            hop.fd = ParseLinesCsv(path);
        }
        parsedHops.push_back(std::move(hop));
    }

    const bool hop0WifiPhy = (!parsedHops.empty() && parsedHops[0].isHd &&
                              wirelessEngine == "phy" &&
                              IsWifiTech(parsedHops[0].hd.rows[0].tech));
    const size_t totalNodes = hop0WifiPhy ? std::max<size_t>(3, numHops + 1) : (numHops + 2);

    NodeContainer allNodes;
    allNodes.Create(totalNodes);
    Ptr<Node> clientNode = allNodes.Get(0);
    Ptr<Node> serverNode = allNodes.Get(totalNodes - 1);

    InternetStackHelper internet;
    internet.Install(allNodes);

    PointToPointHelper accessP2P;
    accessP2P.SetDeviceAttribute("DataRate", StringValue("1Gbps"));
    accessP2P.SetChannelAttribute("Delay", StringValue("0ms"));
    accessP2P.SetQueue("ns3::DropTailQueue", "MaxSize", StringValue("2000p"));

    PointToPointHelper carrierP2P;
    carrierP2P.SetDeviceAttribute("DataRate", StringValue("10Gbps"));
    carrierP2P.SetChannelAttribute("Delay", StringValue("0ms"));
    carrierP2P.SetQueue("ns3::DropTailQueue", "MaxSize", StringValue("10000p"));

    Ipv4AddressHelper ipv4;
    ipv4.SetBase("10.1.0.0", "255.255.255.0");

    const Time stopTime = Seconds(durationS);
    std::vector<HopGateAdapter> hopGates;
    std::vector<Ptr<LinesLinkGate>> fdGatesKeepAlive;
    std::vector<Ptr<HalfDuplexAirMedium>> hdMediumsKeepAlive;
    Ptr<WifiPhyHop> wifiPhyKeepAlive = nullptr;

    Ipv4Address clientIp;
    Ipv4Address serverIp;

    size_t startHopIdx = 0;
    if (hop0WifiPhy)
    {
        wifiPhyKeepAlive = CreateObject<WifiPhyHop>();
        const int64_t hopOffsetMs = PhaseOffsetMs(parsedHops[0].EndMs(), phaseFrac);
        clientIp = wifiPhyKeepAlive->Setup(clientNode,
                                           allNodes.Get(1),
                                           ipv4,
                                           parsedHops[0].hd,
                                           loopTrace,
                                           warmupS,
                                           stopTime,
                                           hopOffsetMs);
        hopGates.push_back(HopGateAdapter{
            [w = wifiPhyKeepAlive]() { return w->GetQueueOccupancyBytes(); },
            [w = wifiPhyKeepAlive]() { return w->GetTailDrops(); },
            [w = wifiPhyKeepAlive]() { return w->GetPolicerDrops(); },
            [w = wifiPhyKeepAlive]() { return w->GetPhysDrops(); },
            [w = wifiPhyKeepAlive]() { return w->GetFlushDrops(); },
            []() { return 0ULL; },
            [w = wifiPhyKeepAlive]() -> const std::vector<double>& { return w->GetQDelaysMs(); },
            [w = wifiPhyKeepAlive]() -> const std::vector<double>& { return w->GetE2eQDelaysMs(); },
        });
        if (numHops == 1)
        {
            NetDeviceContainer tailDevs = carrierP2P.Install(allNodes.Get(1), serverNode);
            Ipv4InterfaceContainer tailIfs = ipv4.Assign(tailDevs);
            ipv4.NewNetwork();
            serverIp = tailIfs.GetAddress(1);
        }
        startHopIdx = 1;
    }
    else
    {
        NetDeviceContainer accessDevs = accessP2P.Install(clientNode, allNodes.Get(1));
        Ipv4InterfaceContainer accessIfs = ipv4.Assign(accessDevs);
        ipv4.NewNetwork();
        clientIp = accessIfs.GetAddress(0);
    }

    for (size_t i = startHopIdx; i < numHops; ++i)
    {
        Ptr<Node> leftNode = hop0WifiPhy ? allNodes.Get(i) : allNodes.Get(i + 1);
        Ptr<Node> rightNode = hop0WifiPhy ? allNodes.Get(i + 1) : allNodes.Get(i + 2);
        NetDeviceContainer linkDevs = carrierP2P.Install(leftNode, rightNode);
        Ipv4InterfaceContainer linkIfs = ipv4.Assign(linkDevs);
        ipv4.NewNetwork();

        if (i + 1 == numHops)
        {
            serverIp = linkIfs.GetAddress(1);
        }

        Ptr<PointToPointNetDevice> devLeft = DynamicCast<PointToPointNetDevice>(linkDevs.Get(0));
        Ptr<PointToPointNetDevice> devRight = DynamicCast<PointToPointNetDevice>(linkDevs.Get(1));

        const MixedHopTrace& mh = parsedHops[i];
        const int64_t hopOffsetMs = PhaseOffsetMs(mh.EndMs(), phaseFrac);

        if (mh.isHd)
        {
            Ptr<HalfDuplexAirMedium> med = CreateObject<HalfDuplexAirMedium>();
            med->SetPreserveOrder(preserveOrder);
            Ptr<HalfDuplexAirPort> upPort = CreateObject<HalfDuplexAirPort>();
            Ptr<HalfDuplexAirPort> downPort = CreateObject<HalfDuplexAirPort>();
            upPort->Bind(med, devRight, true);
            downPort->Bind(med, devLeft, false);
            med->SetPorts(PeekPointer(upPort), PeekPointer(downPort));
            med->Setup(devRight, devLeft, mh.hd, loopTrace, warmupS, stopTime, hopOffsetMs, seed + static_cast<uint32_t>(i));
            devRight->SetReceiveErrorModel(upPort);
            devLeft->SetReceiveErrorModel(downPort);
            hdMediumsKeepAlive.push_back(med);

            hopGates.push_back(HopGateAdapter{
                [med]() { return med->GetUl().bytes; },
                [med]() { return med->GetUl().tailDrops; },
                [med]() { return med->GetUl().policerDrops; },
                [med]() { return med->GetUl().physDrops; },
                [med]() { return med->GetUl().flushDrops; },
                [med]() {
                    return med->GetDl().tailDrops + med->GetDl().policerDrops +
                           med->GetDl().physDrops + med->GetDl().flushDrops;
                },
                [med]() -> const std::vector<double>& { return med->GetUl().qdelaysMs; },
                [med]() -> const std::vector<double>& { return med->GetUl().e2eQDelaysMs; },
            });
        }
        else
        {
            Ptr<LinesLinkGate> gateU = CreateObject<LinesLinkGate>();
            gateU->SetPreserveOrder(preserveOrder);
            gateU->Setup(devRight, mh.fd.uplink, loopTrace, warmupS, stopTime, hopOffsetMs);
            devRight->SetReceiveErrorModel(gateU);

            Ptr<LinesLinkGate> gateD = CreateObject<LinesLinkGate>();
            gateD->SetPreserveOrder(preserveOrder);
            gateD->Setup(devLeft, mh.fd.downlink, loopTrace, warmupS, stopTime, hopOffsetMs);
            devLeft->SetReceiveErrorModel(gateD);

            fdGatesKeepAlive.push_back(gateU);
            fdGatesKeepAlive.push_back(gateD);

            hopGates.push_back(HopGateAdapter{
                [gateU]() { return gateU->GetQueueOccupancyBytes(); },
                [gateU]() { return gateU->GetTailDrops(); },
                [gateU]() { return gateU->GetPolicerDrops(); },
                [gateU]() { return gateU->GetPhysDrops(); },
                [gateU]() { return gateU->GetFlushDrops(); },
                [gateD]() {
                    return gateD->GetTailDrops() + gateD->GetPolicerDrops() +
                           gateD->GetPhysDrops() + gateD->GetFlushDrops();
                },
                [gateU]() -> const std::vector<double>& { return gateU->GetQDelaysMs(); },
                [gateU]() -> const std::vector<double>& { return gateU->GetE2eQDelaysMs(); },
            });
        }
    }

    Ipv4GlobalRoutingHelper::PopulateRoutingTables();

    TcpFlowStats tcpStats;
    tcpStats.warmupS = warmupS;

    RctLedger rctLedger;
    rctLedger.hops = &parsedHops;
    rctLedger.loopTrace = loopTrace;
    rctLedger.phaseFrac = phaseFrac;
    rctLedger.warmupS = warmupS;

    FctLedger fctLedger;
    fctLedger.hops = &parsedHops;
    fctLedger.loopTrace = loopTrace;
    fctLedger.phaseFrac = phaseFrac;
    fctLedger.warmupS = warmupS;

    TlsLedger tlsLedger;
    tlsLedger.hops = &parsedHops;
    tlsLedger.loopTrace = loopTrace;
    tlsLedger.phaseFrac = phaseFrac;
    tlsLedger.warmupS = warmupS;
    tlsLedger.tlsRecordBytes = std::max(512U, tlsRecordBytes);
    tlsLedger.tlsVersion = effTlsVersion;

    Ptr<UnifiedTcpReceiver> bulkSink = nullptr;
    Ptr<FctMultiFlowReceiver> fctSink = nullptr;
    Ptr<TlsSessionServer> tlsSink = nullptr;

    if (!tlsMode && (!fctMode || bgFlow))
    {
        const uint16_t fwdPort = 5001;
        const bool trackFrames = (rctMode || http2Mode);
        bulkSink = CreateObject<UnifiedTcpReceiver>();
        bulkSink->Setup(fwdPort, warmupS, trackFrames ? &rctLedger : nullptr);
        serverNode->AddApplication(bulkSink);
        bulkSink->SetStartTime(Seconds(0.0));
        bulkSink->SetStopTime(stopTime);

        Ptr<UnifiedTcpSender> fwdSender = CreateObject<UnifiedTcpSender>();
        if (http2Mode)
        {
            fwdSender->SetupTrace(InetSocketAddress(serverIp, fwdPort),
                                  traceArrSec,
                                  traceSizes,
                                  stopTime,
                                  &tcpStats,
                                  &rctLedger);
        }
        else
        {
            fwdSender->Setup(InetSocketAddress(serverIp, fwdPort),
                             rctMode,
                             reqSizeKB * 1024U,
                             reqIntervalMs,
                             stopTime,
                             &tcpStats,
                             rctMode ? &rctLedger : nullptr);
        }
        clientNode->AddApplication(fwdSender);
        fwdSender->SetStartTime(Seconds(0.1));
        fwdSender->SetStopTime(stopTime);
    }

    if (tlsMode)
    {
        const uint16_t tlsPort = 5005;
        tlsSink = CreateObject<TlsSessionServer>();
        tlsSink->Setup(tlsPort, warmupS, &tlsLedger);
        serverNode->AddApplication(tlsSink);
        tlsSink->SetStartTime(Seconds(0.0));
        tlsSink->SetStopTime(stopTime);

        Ptr<TlsSessionClient> tlsClient = CreateObject<TlsSessionClient>();
        tlsClient->Setup(InetSocketAddress(serverIp, tlsPort),
                         GenerateTlsSessions(durationS, seed, tlsCertBytes, effTlsVersion),
                         stopTime,
                         &tlsLedger,
                         [&tcpStats](Ptr<Socket> s) { tcpStats.AttachSocket(s); });
        clientNode->AddApplication(tlsClient);
        tlsClient->SetStartTime(Seconds(0.0));
        tlsClient->SetStopTime(stopTime);
    }

    if (fctMode)
    {
        const uint16_t fctPort = 5003;
        fctSink = CreateObject<FctMultiFlowReceiver>();
        fctSink->Setup(fctPort, &fctLedger);
        serverNode->AddApplication(fctSink);
        fctSink->SetStartTime(Seconds(0.0));
        fctSink->SetStopTime(stopTime);

        fctLedger.specs = GenerateMixedFlows(durationS, flowRate, seed);
        for (const auto& sp : fctLedger.specs)
        {
            Ptr<FctSingleFlowSender> fs = CreateObject<FctSingleFlowSender>();
            fs->Setup(InetSocketAddress(serverIp, fctPort), sp.id, sp.bytes, &tcpStats);
            clientNode->AddApplication(fs);
            fs->SetStartTime(Seconds(sp.submitS));
            fs->SetStopTime(stopTime);
        }
    }

    Ptr<PacketSink> revSink = nullptr;
    if (duplex)
    {
        const uint16_t revPort = 5002;
        PacketSinkHelper revSinkHelper("ns3::TcpSocketFactory",
                                       InetSocketAddress(Ipv4Address::GetAny(), revPort));
        ApplicationContainer revSinkApps = revSinkHelper.Install(clientNode);
        revSinkApps.Start(Seconds(0.0));
        revSinkApps.Stop(stopTime);
        revSink = DynamicCast<PacketSink>(revSinkApps.Get(0));

        BulkSendHelper revBulk("ns3::TcpSocketFactory",
                               InetSocketAddress(clientIp, revPort));
        revBulk.SetAttribute("MaxBytes", UintegerValue(0));
        ApplicationContainer revServerApps = revBulk.Install(serverNode);
        revServerApps.Start(Seconds(0.1));
        revServerApps.Stop(stopTime);
    }

    TimeSeriesSampler sampler;
    sampler.hops = hopGates;
    sampler.bulkSink = bulkSink;
    sampler.fctSink = fctSink;
    sampler.tlsSink = tlsSink;
    sampler.revSink = revSink;
    sampler.warmupS = warmupS;
    sampler.stopAt = stopTime;
    if (!outCsv.empty())
    {
        sampler.out.open(outCsv);
        sampler.out << "time_s,fwd_goodput_mbps,rev_goodput_mbps,q_occ_pkts,tail_drops,policer_drops,phys_drops,flush_drops\n";
    }
    Simulator::Schedule(MilliSeconds(100), &TimeSeriesSampler::Sample, &sampler);

    Simulator::Stop(stopTime + MilliSeconds(50));
    Simulator::Run();

    const double measureS = std::max(0.1, durationS - warmupS);
    const uint64_t fwdBytes =
        (bulkSink ? (bulkSink->GetTotalRx() - bulkSink->GetWarmupRx()) : 0) +
        (fctSink ? (fctSink->GetTotalRx() - fctSink->GetWarmupRx()) : 0) +
        (tlsSink ? (tlsSink->GetTotalRx() - tlsSink->GetWarmupRx()) : 0);
    const double fwdGoodputMbps = static_cast<double>(fwdBytes) * 8.0 / measureS / 1e6;
    double revGoodputMbps = 0.0;
    if (duplex && revSink)
    {
        const uint64_t revBytes = revSink->GetTotalRx() - sampler.warmupRevBytes;
        revGoodputMbps = static_cast<double>(revBytes) * 8.0 / measureS / 1e6;
    }

    const auto& e2eQDelays = hopGates.back().getE2eQDelaysMs();
    uint64_t uTail = 0, uPolicer = 0, uPhys = 0, uFlush = 0;
    uint64_t dDrops = 0;
    for (const auto& h : hopGates)
    {
        uTail += h.getTailDrops();
        uPolicer += h.getPolicerDrops();
        uPhys += h.getPhysDrops();
        uFlush += h.getFlushDrops();
        dDrops += h.getDownDrops();
    }

    const double qMean = MeanVal(e2eQDelays);
    const double qP50 = Percentile(e2eQDelays, 0.50);
    const double qP95 = Percentile(e2eQDelays, 0.95);
    const double qP99 = Percentile(e2eQDelays, 0.99);

    double avgCapMbps = 0.0;
    double avgBaseRttMs = 0.0;
    ComputeMixedWindowLinkStats(
        parsedHops, loopTrace, phaseFrac, warmupS, durationS, avgCapMbps, avgBaseRttMs);
    const double util = (avgCapMbps > 1e-6) ? (fwdGoodputMbps / avgCapMbps) : 0.0;
    const double normPowerMean =
        (avgBaseRttMs + qMean > 1e-6) ? (util * avgBaseRttMs / (avgBaseRttMs + qMean)) : 0.0;
    const double normPowerP95 =
        (avgBaseRttMs + qP95 > 1e-6) ? (util * avgBaseRttMs / (avgBaseRttMs + qP95)) : 0.0;

    const double rttP50 = Percentile(tcpStats.rttSamplesMs, 0.50);
    const double rttP95 = Percentile(tcpStats.rttSamplesMs, 0.95);
    const double rttP99 = Percentile(tcpStats.rttSamplesMs, 0.99);

    const uint64_t totalTx = tcpStats.txDataPkts;
    const double retransPct =
        (totalTx > 0) ? (100.0 * static_cast<double>(tcpStats.retransPkts) / totalTx) : 0.0;

    std::cout << std::fixed << std::setprecision(2)
              << "RESULT cca=" << cca
              << " workload=" << workload
              << " hops=" << numHops
              << " goodput_mbps=" << fwdGoodputMbps;
    if (duplex)
    {
        std::cout << " rev_goodput_mbps=" << revGoodputMbps;
    }
    std::cout << " cap_mbps=" << avgCapMbps
              << " base_rtt_ms=" << avgBaseRttMs
              << std::setprecision(4)
              << " util=" << util
              << " norm_power(mean=" << normPowerMean << ",p95=" << normPowerP95 << ")"
              << std::setprecision(2)
              << " e2e_qdelay(" << qP50 << "/" << qP95 << "/" << qP99 << ")"
              << " tcp_rtt(" << rttP50 << "/" << rttP95 << "/" << rttP99 << ")"
              << " retrans(pkts=" << tcpStats.retransPkts
              << ",pct=" << retransPct << "%"
              << ",rto=" << tcpStats.rtoCount << ")"
              << " drops(tail=" << uTail
              << ",policer=" << uPolicer
              << ",phys=" << uPhys
              << ",flush=" << uFlush
              << ",down=" << dDrops << ")";
    if (rctMode || http2Mode)
    {
        std::cout << " rct(" << Percentile(rctLedger.rctMs, 0.50)
                  << "/" << Percentile(rctLedger.rctMs, 0.95)
                  << "/" << Percentile(rctLedger.rctMs, 0.99)
                  << ",n=" << rctLedger.rctMs.size() << ")"
                  << " rct_slowdown(" << MeanVal(rctLedger.rctSlowdown)
                  << "/" << Percentile(rctLedger.rctSlowdown, 0.50)
                  << "/" << Percentile(rctLedger.rctSlowdown, 0.95)
                  << "/" << Percentile(rctLedger.rctSlowdown, 0.99)
                  << ",gmean=" << GeoMeanVal(rctLedger.rctSlowdown) << ")";
    }
    if (tlsMode)
    {
        std::cout << " rct(" << Percentile(tlsLedger.rctMs, 0.50)
                  << "/" << Percentile(tlsLedger.rctMs, 0.95)
                  << "/" << Percentile(tlsLedger.rctMs, 0.99)
                  << ",n=" << tlsLedger.rctMs.size() << ")"
                  << " rct_slowdown(" << MeanVal(tlsLedger.rctSlowdown)
                  << "/" << Percentile(tlsLedger.rctSlowdown, 0.50)
                  << "/" << Percentile(tlsLedger.rctSlowdown, 0.95)
                  << "/" << Percentile(tlsLedger.rctSlowdown, 0.99)
                  << ",gmean=" << GeoMeanVal(tlsLedger.rctSlowdown) << ")";
    }
    if (fctMode)
    {
        std::cout << " fct_slowdown(mean=" << MeanVal(fctLedger.allSlowdown)
                  << ",p50=" << Percentile(fctLedger.allSlowdown, 0.50)
                  << ",p95=" << Percentile(fctLedger.allSlowdown, 0.95)
                  << ",p99=" << Percentile(fctLedger.allSlowdown, 0.99)
                  << ",n=" << fctLedger.allSlowdown.size() << ")";
    }
    std::cout << std::endl;

    if (tlsMode)
    {
        const double wireMb = static_cast<double>(tlsLedger.totalWireBytes) / 1e6;
        const double ohPct =
            (tlsLedger.totalWireBytes > 0)
                ? (100.0 * static_cast<double>(tlsLedger.totalOverheadBytes) /
                   static_cast<double>(tlsLedger.totalWireBytes))
                : 0.0;
        std::cout << std::fixed << std::setprecision(2)
                  << "  TLS_STATS:"
                  << " tls=" << (effTlsVersion == 12U ? "1.2" : "1.3")
                  << " handshakes(n=" << tlsLedger.hsMs.size()
                  << ",p50=" << Percentile(tlsLedger.hsMs, 0.50)
                  << ",p95=" << Percentile(tlsLedger.hsMs, 0.95)
                  << ",p99=" << Percentile(tlsLedger.hsMs, 0.99) << ")"
                  << " records(n=" << tlsLedger.totalRecords
                  << ",wire_mb=" << wireMb
                  << ",overhead_pct=" << ohPct << "%)"
                  << std::endl;
    }

    if (fctMode)
    {
        std::cout << std::fixed << std::setprecision(2)
                  << "  FCT_BUCKETS:"
                  << " small<100KB(n=" << fctLedger.smallSlowdown.size()
                  << ",p50=" << Percentile(fctLedger.smallSlowdown, 0.50)
                  << ",p95=" << Percentile(fctLedger.smallSlowdown, 0.95)
                  << ",p99=" << Percentile(fctLedger.smallSlowdown, 0.99) << ")"
                  << " med(n=" << fctLedger.medSlowdown.size()
                  << ",p50=" << Percentile(fctLedger.medSlowdown, 0.50)
                  << ",p95=" << Percentile(fctLedger.medSlowdown, 0.95)
                  << ",p99=" << Percentile(fctLedger.medSlowdown, 0.99) << ")"
                  << " large>=1MB(n=" << fctLedger.largeSlowdown.size()
                  << ",p50=" << Percentile(fctLedger.largeSlowdown, 0.50)
                  << ",p95=" << Percentile(fctLedger.largeSlowdown, 0.95)
                  << ",p99=" << Percentile(fctLedger.largeSlowdown, 0.99) << ")"
                  << std::endl;
    }

    if (numHops > 1)
    {
        std::cout << std::fixed << std::setprecision(2) << "  HOPS:";
        for (size_t i = 0; i < numHops; ++i)
        {
            const auto& g = hopGates[i];
            std::cout << " hop" << (i + 1)
                      << "(q95=" << Percentile(g.getQDelaysMs(), 0.95)
                      << ",tail=" << g.getTailDrops()
                      << ",policer=" << g.getPolicerDrops()
                      << ",phys=" << g.getPhysDrops() << ")";
        }
        std::cout << std::endl;
    }

    Simulator::Destroy();
    return 0;
}
