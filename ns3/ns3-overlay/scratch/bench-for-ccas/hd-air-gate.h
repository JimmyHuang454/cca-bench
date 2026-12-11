#pragma once

#include "hd-parser.h"
#include "lines-link-gate.h"
#include "ns3/core-module.h"
#include "ns3/network-module.h"
#include "ns3/point-to-point-module.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <random>
#include <vector>

namespace benchforccas
{

class HalfDuplexAirPort;

/**
 * Shared Half-Duplex Wireless Medium (`--wirelessEngine=fast` for Wi-Fi CSMA/CA
 * and `CellularAirGate` for 4G/5G LTE/NR TDD/FDD) coordinating both UL and DL
 * directions on a single shared airtime/PRB budget with per-direction RLC/AP queues.
 */
class HalfDuplexAirMedium : public ns3::Object
{
  public:
    static constexpr uint32_t MTU_BYTES = 1500;
    static constexpr uint32_t PPP_HEADER_BYTES = 2;

    static ns3::TypeId GetTypeId()
    {
        static ns3::TypeId tid = ns3::TypeId("ns3::HalfDuplexAirMedium").SetParent<ns3::Object>();
        return tid;
    }

    struct DirState
    {
        ns3::Ptr<ns3::PointToPointNetDevice> dev;
        std::deque<ns3::Ptr<ns3::Packet>> buffer;
        std::deque<ns3::Time> enqTimes;
        uint64_t bytes{0};
        uint64_t limitBytes{400 * MTU_BYTES};
        ns3::Time lastDeliver{ns3::Seconds(0)};
        ns3::Time lastActive{ns3::Seconds(-1)};
        uint64_t deliveredPkts{0};
        uint64_t deliveredBytes{0};
        uint64_t tailDrops{0};
        uint64_t policerDrops{0};
        uint64_t physDrops{0};
        uint64_t flushDrops{0};
        std::vector<double> qdelaysMs;
        std::vector<double> e2eQDelaysMs;
    };

    void Setup(ns3::Ptr<ns3::PointToPointNetDevice> devUp,
               ns3::Ptr<ns3::PointToPointNetDevice> devDown,
               const ParsedHdTrace& trace,
               bool loopTrace,
               double warmupS,
               ns3::Time stopTime,
               int64_t offsetMs,
               uint32_t seed)
    {
        m_ul.dev = devUp;
        m_dl.dev = devDown;
        m_trace = trace;
        m_loopTrace = loopTrace;
        m_warmupS = warmupS;
        m_stopTime = stopTime;
        m_offsetMs = std::max<int64_t>(0, offsetMs);
        m_rng.seed(seed + 1337U);

        const HdWirelessRow initRow = QueryHdStateAtMs(m_trace, m_offsetMs, m_loopTrace);
        m_ul.limitBytes = initRow.staQueuePkts * MTU_BYTES;
        m_dl.limitBytes = initRow.apQueuePkts * MTU_BYTES;
        m_curRow = initRow;
        m_lastApId = initRow.apId;
        m_tick = 0;

        ns3::Simulator::ScheduleWithContext(m_ul.dev->GetNode()->GetId(),
                                            ns3::Seconds(0),
                                            &HalfDuplexAirMedium::OnTick,
                                            this);
    }

    void SetPreserveOrder(bool preserve) { m_preserveOrder = preserve; }
    void SetPorts(HalfDuplexAirPort* ulPort, HalfDuplexAirPort* dlPort)
    {
        m_ulPort = ulPort;
        m_dlPort = dlPort;
    }

    bool HandleIncoming(bool isUplink, ns3::Ptr<ns3::Packet> p);

    const DirState& GetUl() const { return m_ul; }
    const DirState& GetDl() const { return m_dl; }

  private:
    static uint32_t IpSize(const ns3::Ptr<ns3::Packet>& p)
    {
        return (p->GetSize() > PPP_HEADER_BYTES) ? (p->GetSize() - PPP_HEADER_BYTES) : p->GetSize();
    }

    bool PastWarmup() const { return ns3::Simulator::Now().GetSeconds() >= m_warmupS; }

    void ApplyQueueLimit(DirState& dir, uint64_t newLimitBytes, bool isFlush)
    {
        dir.limitBytes = newLimitBytes;
        while (dir.bytes > dir.limitBytes && !dir.buffer.empty())
        {
            ns3::Ptr<ns3::Packet> dropped = dir.buffer.back();
            dir.buffer.pop_back();
            dir.enqTimes.pop_back();
            dir.bytes -= IpSize(dropped);
            if (PastWarmup())
            {
                if (isFlush) dir.flushDrops++;
                else dir.tailDrops++;
            }
        }
    }

    bool IsSlotOpen(bool isUplink, int64_t nowMs) const
    {
        if (nowMs < m_holdUntilMs)
        {
            return false;
        }
        if (IsCellularTech(m_curRow.tech) && IsTddTech(m_curRow.tech))
        {
            const int64_t cyclePos = nowMs % 5;
            const double ratio = (m_curRow.tddUlRatio > 0.0) ? m_curRow.tddUlRatio : 0.20;
            const int64_t ulSlots = std::clamp<int64_t>(std::llround(5.0 * ratio), 1, 4);
            return isUplink ? (cyclePos < ulSlots) : (cyclePos >= ulSlots);
        }
        return true;
    }

    double ComputePacketAirCostMs(bool isUplink, uint32_t pktBytes) const
    {
        double dlMbps = 100.0;
        double ulMbps = 80.0;
        EstimateHdUncontendedMbps(m_curRow, dlMbps, ulMbps);
        if (IsCellularTech(m_curRow.tech))
        {
            const double linSinr = std::pow(10.0, std::clamp(m_curRow.sinrDb, -5.0, 35.0) / 10.0);
            const double se = std::clamp(0.95 * std::log2(1.0 + linSinr), 0.35, 7.2);
            double slotMbps =
                std::max(4.0, static_cast<double>(std::max(5U, m_curRow.bwMhz)) * 0.85 * se);
            if (isUplink && m_curRow.ulRefMbps > 0.0)
            {
                const double ulFrac = IsTddTech(m_curRow.tech)
                                          ? std::clamp((m_curRow.tddUlRatio > 0.0) ? m_curRow.tddUlRatio : 0.20, 0.08, 0.80)
                                          : 1.0;
                slotMbps = m_curRow.ulRefMbps / ulFrac;
            }
            else if (!isUplink && m_curRow.dlRefMbps > 0.0)
            {
                const double dlFrac = IsTddTech(m_curRow.tech)
                                          ? std::max(0.10, 1.0 - std::clamp((m_curRow.tddUlRatio > 0.0) ? m_curRow.tddUlRatio : 0.20, 0.08, 0.80) - 0.05)
                                          : 1.0;
                slotMbps = m_curRow.dlRefMbps / dlFrac;
            }
            const double scaledMbps =
                slotMbps * (isUplink ? m_curRow.ulScale : m_curRow.dlScale);
            const double effMbps = std::max(0.5, scaledMbps * m_cellFastFade);
            return (static_cast<double>(pktBytes) * 8.0) / (effMbps * 1000.0);
        }
        const double cMbps = isUplink ? ulMbps : dlMbps;
        const double ohMs = 0.025; // CSMA/CA DIFS + backoff + BlockAck overhead amortized per MPDU
        return ohMs + (static_cast<double>(pktBytes) * 8.0) / (std::max(1.0, cMbps) * 1000.0);
    }

    bool TryServePacket(bool isUplink, ns3::Ptr<ns3::Packet> p, ns3::Time enqTime)
    {
        const ns3::Time now = ns3::Simulator::Now();
        const int64_t nowMs = now.GetMilliSeconds();
        if (!IsSlotOpen(isUplink, nowMs))
        {
            return false;
        }

        const uint32_t pktBytes = IpSize(p);
        const double costMs = ComputePacketAirCostMs(isUplink, pktBytes);
        double& budget = IsCellularTech(m_curRow.tech)
                             ? (isUplink ? m_ulCellBudgetMs : m_dlCellBudgetMs)
                             : m_sharedAirBudgetMs;

        if (budget <= 1e-6)
        {
            return false;
        }
        if (budget < costMs)
        {
            // Allow sub-MTU spillover once per ms if residual budget > 35% of packet cost
            // and carry debt across the 1 ms tick boundary.
            if (budget < 0.35 * costMs)
            {
                return false;
            }
            const double debt = costMs - budget;
            budget = 0.0;
            if (IsCellularTech(m_curRow.tech))
            {
                if (isUplink) m_ulCellDebtMs += debt;
                else m_dlCellDebtMs += debt;
            }
            else
            {
                m_sharedAirDebtMs += debt;
            }
        }
        else
        {
            budget -= costMs;
        }

        DirState& dir = isUplink ? m_ul : m_dl;
        std::uniform_real_distribution<double> u01(0.0, 1.0);

        // SINR-driven physical L2 retransmission / HARQ loss & stall
        const double bler =
            std::clamp(0.12 * std::exp(-0.20 * (m_curRow.sinrDb - 6.0)), 0.001, 0.16);
        const double permLossProb = IsCellularTech(m_curRow.tech)
                                        ? std::pow(bler, 4.0)
                                        : std::pow(bler, 3.0);
        if (u01(m_rng) < permLossProb)
        {
            if (PastWarmup())
            {
                dir.physDrops++;
            }
            return true;
        }

        double baseUpMs = 1.5;
        double baseDownMs = 1.5;
        EstimateHdBaseOwdMs(m_curRow, baseUpMs, baseDownMs);
        double propMs = isUplink ? baseUpMs : baseDownMs;

        // L2 retry / HARQ micro-stall
        if (u01(m_rng) < bler)
        {
            propMs += IsCellularTech(m_curRow.tech) ? 6.0 : 2.0;
        }

        // DRX / PSM wake-up penalty after idle gap
        if (dir.lastActive.GetSeconds() >= 0.0)
        {
            const double idleMs = (now - dir.lastActive).GetSeconds() * 1000.0;
            if (IsCellularTech(m_curRow.tech) && idleMs > 150.0)
            {
                propMs += (m_curRow.wakeMs > 0.0) ? m_curRow.wakeMs : 10.0;
            }
            else if (IsWifiTech(m_curRow.tech) && idleMs > 100.0)
            {
                propMs += (m_curRow.wakeMs > 0.0) ? m_curRow.wakeMs : 4.0;
            }
        }
        dir.lastActive = now;

        // Shared FIFO background jitter when multiple users share a single Wi-Fi AP FIFO
        if (IsWifiTech(m_curRow.tech) && m_curRow.apQdisc == "FIFO" && m_curRow.bgUsers > 0 &&
            m_curRow.busyLoad > 0.15)
        {
            propMs += (m_curRow.hasSlowSta ? 4.5 : 2.0) * m_curRow.busyLoad;
        }

        const uint64_t hopQNs =
            static_cast<uint64_t>(std::max<int64_t>(0, (now - enqTime).GetNanoSeconds()));
        QDelayAccumTag tag;
        uint64_t prevQNs = 0;
        if (p->RemovePacketTag(tag))
        {
            prevQNs = tag.GetTotalNs();
        }
        const uint64_t e2eQNs = prevQNs + hopQNs;
        tag.SetTotalNs(e2eQNs);
        p->AddPacketTag(tag);

        if (PastWarmup())
        {
            dir.deliveredPkts++;
            dir.deliveredBytes += pktBytes;
            dir.qdelaysMs.push_back(static_cast<double>(hopQNs) / 1e6);
            dir.e2eQDelaysMs.push_back(static_cast<double>(e2eQNs) / 1e6);
        }

        const int64_t delayNs = std::llround(propMs * 1e6);
        ns3::Time deliverAt = now + ns3::NanoSeconds(std::max<int64_t>(0, delayNs));
        if (m_preserveOrder)
        {
            deliverAt = std::max(deliverAt, dir.lastDeliver);
        }
        dir.lastDeliver = deliverAt;

        ns3::Simulator::Schedule(deliverAt - now,
                                 &HalfDuplexAirMedium::Deliver,
                                 this,
                                 isUplink,
                                 p);
        return true;
    }

    void DrainQueues(int64_t nowMs)
    {
        if (IsCellularTech(m_curRow.tech))
        {
            if (IsSlotOpen(true, nowMs))
            {
                while (!m_ul.buffer.empty())
                {
                    ns3::Ptr<ns3::Packet> head = m_ul.buffer.front();
                    ns3::Time enq = m_ul.enqTimes.front();
                    if (!TryServePacket(true, head, enq)) break;
                    m_ul.bytes -= IpSize(head);
                    m_ul.buffer.pop_front();
                    m_ul.enqTimes.pop_front();
                }
            }
            if (IsSlotOpen(false, nowMs))
            {
                while (!m_dl.buffer.empty())
                {
                    ns3::Ptr<ns3::Packet> head = m_dl.buffer.front();
                    ns3::Time enq = m_dl.enqTimes.front();
                    if (!TryServePacket(false, head, enq)) break;
                    m_dl.bytes -= IpSize(head);
                    m_dl.buffer.pop_front();
                    m_dl.enqTimes.pop_front();
                }
            }
            return;
        }

        // Half-duplex Wi-Fi shared airtime drain: alternate UL/DL fairly from SAME budget!
        bool preferUl = (m_tick % 2 == 0);
        while (!m_ul.buffer.empty() || !m_dl.buffer.empty())
        {
            bool servedAny = false;
            for (int step = 0; step < 2; ++step)
            {
                const bool doUl = (step == 0) ? preferUl : !preferUl;
                DirState& dir = doUl ? m_ul : m_dl;
                if (dir.buffer.empty())
                {
                    continue;
                }
                ns3::Ptr<ns3::Packet> head = dir.buffer.front();
                ns3::Time enq = dir.enqTimes.front();
                if (TryServePacket(doUl, head, enq))
                {
                    dir.bytes -= IpSize(head);
                    dir.buffer.pop_front();
                    dir.enqTimes.pop_front();
                    servedAny = true;
                }
            }
            if (!servedAny)
            {
                break;
            }
            preferUl = !preferUl;
        }
    }

    void OnTick()
    {
        const int64_t nowMs = ns3::Simulator::Now().GetMilliSeconds();
        const int64_t shiftedMs = nowMs + m_offsetMs;
        bool isExactEvent = false;
        m_curRow = QueryHdStateAtMs(m_trace, shiftedMs, m_loopTrace, &isExactEvent);

        const bool apChanged = (m_curRow.apId != m_lastApId);
        m_lastApId = m_curRow.apId;

        if (isExactEvent || apChanged)
        {
            if (IsFlushEvent(m_curRow.event))
            {
                ApplyQueueLimit(m_ul, 0, true);
                ApplyQueueLimit(m_dl, 0, true);
                m_sharedAirDebtMs = 0.0;
                m_ulCellDebtMs = 0.0;
                m_dlCellDebtMs = 0.0;
            }
            const uint32_t holdMs = ParseHoldEventMs(m_curRow.event);
            if (holdMs > 0)
            {
                m_holdUntilMs = std::max(m_holdUntilMs, nowMs + static_cast<int64_t>(holdMs));
            }
        }

        if (m_curRow.event != "END" || m_loopTrace)
        {
            ApplyQueueLimit(m_ul, m_curRow.staQueuePkts * MTU_BYTES, false);
            ApplyQueueLimit(m_dl, m_curRow.apQueuePkts * MTU_BYTES, false);
        }

        std::uniform_real_distribution<double> u01(0.0, 1.0);
        if (IsCellularTech(m_curRow.tech))
        {
            if (nowMs % 20 == 0)
            {
                m_cellFastFade = 0.90 + 0.20 * u01(m_rng);
            }
            double pfShare = 1.0;
            if (m_curRow.bgMode == "ELASTIC" && m_curRow.bgUsers > 0)
            {
                pfShare = 1.0 / (1.0 + static_cast<double>(m_curRow.bgUsers));
            }
            else if (m_curRow.bgMode == "BURSTY" && m_curRow.bgUsers > 0)
            {
                if (nowMs % 40 == 0)
                {
                    uint32_t activeBg = 0;
                    const double duty = std::clamp(
                        m_curRow.busyLoad / std::max(1.0, static_cast<double>(m_curRow.bgUsers)) * 1.5,
                        0.15,
                        0.85);
                    for (uint32_t j = 0; j < m_curRow.bgUsers; ++j)
                    {
                        if (u01(m_rng) < duty) activeBg++;
                    }
                    m_curActiveBgUes = activeBg;
                }
                pfShare = 1.0 / (1.0 + static_cast<double>(m_curActiveBgUes));
            }
            else
            {
                pfShare = std::clamp(1.0 - m_curRow.busyLoad, 0.05, 1.0);
            }

            m_ulCellBudgetMs = std::max(0.0, pfShare - m_ulCellDebtMs);
            m_dlCellBudgetMs = std::max(0.0, pfShare - m_dlCellDebtMs);
            m_ulCellDebtMs = std::max(0.0, m_ulCellDebtMs - pfShare);
            m_dlCellDebtMs = std::max(0.0, m_dlCellDebtMs - pfShare);
        }
        else
        {
            // Wi-Fi fast shared airtime budget
            double availShare = 1.0;
            if (m_curRow.bgMode == "ELASTIC" && m_curRow.bgUsers > 0)
            {
                availShare = 1.0 / (1.0 + static_cast<double>(m_curRow.bgUsers));
            }
            else if (m_curRow.bgMode == "BURSTY")
            {
                if (nowMs % 20 == 0)
                {
                    const double burstProb = std::clamp(m_curRow.busyLoad, 0.0, 0.90);
                    m_wifiBurstActive = (u01(m_rng) < burstProb);
                }
                availShare = m_wifiBurstActive ? 0.15 : 0.96;
            }
            else
            {
                availShare = std::clamp(1.0 - m_curRow.busyLoad, 0.05, 1.0);
            }

            // Apply half-duplex concurrent degradation eta_hd when both UL & DL are active
            const bool ulActive =
                !m_ul.buffer.empty() ||
                (m_ul.lastActive.GetSeconds() >= 0.0 &&
                 (ns3::Simulator::Now() - m_ul.lastActive).GetMilliSeconds() <= 2);
            const bool dlActive =
                !m_dl.buffer.empty() ||
                (m_dl.lastActive.GetSeconds() >= 0.0 &&
                 (ns3::Simulator::Now() - m_dl.lastActive).GetMilliSeconds() <= 2);
            const double duplexFactor = (ulActive && dlActive) ? std::min(1.0, m_curRow.etaHd) : 1.0;

            const double effBudget = std::max(0.02, availShare * duplexFactor);
            m_sharedAirBudgetMs = std::max(0.0, effBudget - m_sharedAirDebtMs);
            m_sharedAirDebtMs = std::max(0.0, m_sharedAirDebtMs - effBudget);
        }

        DrainQueues(nowMs);

        m_tick++;
        const ns3::Time nextTick = ns3::MilliSeconds(m_tick);
        if (!ns3::Simulator::IsFinished() &&
            (m_stopTime.IsZero() || nextTick <= m_stopTime))
        {
            ns3::Simulator::ScheduleWithContext(m_ul.dev->GetNode()->GetId(),
                                                nextTick - ns3::Simulator::Now(),
                                                &HalfDuplexAirMedium::OnTick,
                                                this);
        }
    }

    void Deliver(bool isUplink, ns3::Ptr<ns3::Packet> p);

    DirState m_ul;
    DirState m_dl;
    HalfDuplexAirPort* m_ulPort{nullptr};
    HalfDuplexAirPort* m_dlPort{nullptr};
    ParsedHdTrace m_trace;
    HdWirelessRow m_curRow;
    std::string m_lastApId;

    bool m_loopTrace{true};
    double m_warmupS{1.0};
    ns3::Time m_stopTime{ns3::Seconds(0)};
    bool m_preserveOrder{true};
    int64_t m_tick{0};
    int64_t m_offsetMs{0};
    int64_t m_holdUntilMs{-1};

    double m_sharedAirBudgetMs{0.0};
    double m_sharedAirDebtMs{0.0};
    double m_ulCellBudgetMs{0.0};
    double m_dlCellBudgetMs{0.0};
    double m_ulCellDebtMs{0.0};
    double m_dlCellDebtMs{0.0};
    double m_cellFastFade{1.0};
    uint32_t m_curActiveBgUes{0};
    bool m_wifiBurstActive{false};
    std::mt19937 m_rng;
};

class HalfDuplexAirPort : public ns3::ErrorModel
{
  public:
    static ns3::TypeId GetTypeId()
    {
        static ns3::TypeId tid = ns3::TypeId("ns3::HalfDuplexAirPort").SetParent<ns3::ErrorModel>();
        return tid;
    }

    void Bind(ns3::Ptr<HalfDuplexAirMedium> medium,
              ns3::Ptr<ns3::PointToPointNetDevice> dev,
              bool isUplink)
    {
        m_medium = medium;
        m_dev = dev;
        m_isUplink = isUplink;
    }

    void ReinjectPacket(ns3::Ptr<ns3::Packet> p)
    {
        m_reinject = true;
        m_dev->Receive(p);
        m_reinject = false;
    }

  private:
    bool DoCorrupt(ns3::Ptr<ns3::Packet> p) override
    {
        if (m_reinject)
        {
            return false;
        }
        return m_medium->HandleIncoming(m_isUplink, p);
    }

    void DoReset() override {}

    ns3::Ptr<HalfDuplexAirMedium> m_medium;
    ns3::Ptr<ns3::PointToPointNetDevice> m_dev;
    bool m_isUplink{true};
    bool m_reinject{false};
};

inline bool
HalfDuplexAirMedium::HandleIncoming(bool isUplink, ns3::Ptr<ns3::Packet> p)
{
    DirState& dir = isUplink ? m_ul : m_dl;
    const uint32_t pktBytes = IpSize(p);

    if (dir.buffer.empty() && TryServePacket(isUplink, p->Copy(), ns3::Simulator::Now()))
    {
        return true;
    }

    if (dir.limitBytes > 0 && dir.bytes + pktBytes <= dir.limitBytes)
    {
        dir.buffer.push_back(p->Copy());
        dir.enqTimes.push_back(ns3::Simulator::Now());
        dir.bytes += pktBytes;
    }
    else if (PastWarmup())
    {
        if (dir.limitBytes == 0)
        {
            dir.flushDrops++;
        }
        else
        {
            dir.tailDrops++;
        }
    }
    return true;
}

inline void
HalfDuplexAirMedium::Deliver(bool isUplink, ns3::Ptr<ns3::Packet> p)
{
    HalfDuplexAirPort* port = isUplink ? m_ulPort : m_dlPort;
    if (port)
    {
        port->ReinjectPacket(p);
    }
}

} // namespace benchforccas
