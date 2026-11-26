#pragma once

#include "lines-parser.h"
#include "ns3/core-module.h"
#include "ns3/network-module.h"
#include "ns3/point-to-point-module.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <ostream>
#include <vector>

namespace benchforccas
{

/**
 * Lightweight 8-byte PacketTag accumulating per-hop queuing delay across
 * multi-hop cascades so the final hop records true end-to-end queuing delay.
 */
class QDelayAccumTag : public ns3::Tag
{
  public:
    static ns3::TypeId GetTypeId()
    {
        static ns3::TypeId tid = ns3::TypeId("ns3::QDelayAccumTag")
                                     .SetParent<ns3::Tag>()
                                     .AddConstructor<QDelayAccumTag>();
        return tid;
    }

    ns3::TypeId GetInstanceTypeId() const override
    {
        return GetTypeId();
    }

    uint32_t GetSerializedSize() const override
    {
        return sizeof(uint64_t);
    }

    void Serialize(ns3::TagBuffer i) const override
    {
        i.WriteU64(m_totalQDelayNs);
    }

    void Deserialize(ns3::TagBuffer i) override
    {
        m_totalQDelayNs = i.ReadU64();
    }

    void Print(std::ostream& os) const override
    {
        os << "QDelayNs=" << m_totalQDelayNs;
    }

    uint64_t GetTotalNs() const { return m_totalQDelayNs; }
    void SetTotalNs(uint64_t ns) { m_totalQDelayNs = ns; }

  private:
    uint64_t m_totalQDelayNs{0};
};

/**
 * Full-duplex per-direction Lines gate attached to ReceiveErrorModel on a fast
 * lossless PointToPointNetDevice (10 Gbps / 0 ms carrier).
 *
 * Implements the unified 4-state (speed, queue_capability) rules:
 *  - speed > 0, queue > 0 : buffered FIFO shaper/router (OS blocking stays at host SndBuf)
 *  - speed > 0, queue = 0 : bufferless Policer (fast-path up to speed, excess immediately dropped)
 *  - speed = 0, queue > 0 : Hold (queue retained, no dequeue)
 *  - speed = 0, queue = 0 : Flush (queue cleared immediately, incoming dropped)
 */
class LinesLinkGate : public ns3::ErrorModel
{
  public:
    static constexpr uint32_t MTU_BYTES = 1500;
    static constexpr uint32_t PPP_HEADER_BYTES = 2;

    static ns3::TypeId GetTypeId()
    {
        static ns3::TypeId tid =
            ns3::TypeId("ns3::LinesLinkGate").SetParent<ns3::ErrorModel>();
        return tid;
    }

    void Setup(ns3::Ptr<ns3::PointToPointNetDevice> dev,
               const LinesDirectionSchedule& sched,
               bool loopTrace,
               double warmupS,
               ns3::Time stopTime,
               int64_t offsetMs = 0)
    {
        m_dev = dev;
        m_sched = sched;
        m_loopTrace = loopTrace;
        m_warmupS = warmupS;
        m_stopTime = stopTime;
        m_offsetMs = std::max<int64_t>(0, offsetMs);
        m_limitBytes = QueryQueuePktsAtMs(sched, m_offsetMs, loopTrace) * MTU_BYTES;
        m_tick = 0;
        m_debtBytes = 0;

        ns3::Simulator::ScheduleWithContext(m_dev->GetNode()->GetId(),
                                            ns3::Seconds(0),
                                            &LinesLinkGate::OnTick,
                                            this);
    }

    void SetPreserveOrder(bool preserve)
    {
        m_preserveOrder = preserve;
    }

    uint64_t GetDeliveredPkts() const { return m_deliveredPkts; }
    uint64_t GetDeliveredBytes() const { return m_deliveredBytes; }
    uint64_t GetTailDrops() const { return m_tailDrops; }
    uint64_t GetPolicerDrops() const { return m_policerDrops; }
    uint64_t GetPhysDrops() const { return m_physDrops; }
    uint64_t GetFlushDrops() const { return m_flushDrops; }
    uint64_t GetQueueOccupancyBytes() const { return m_bytes; }
    uint64_t GetQueueLimitBytes() const { return m_limitBytes; }
    const std::vector<double>& GetQDelaysMs() const { return m_qdelaysMs; }
    const std::vector<double>& GetE2eQDelaysMs() const { return m_e2eQDelaysMs; }

  private:
    struct ActiveBatch
    {
        bool isDrop{false};
        uint64_t pktsLeft{0};
        uint64_t bytesLeft{0};
        double delayMs{0.0};
    };

    static uint32_t IpSize(const ns3::Ptr<ns3::Packet>& p)
    {
        return (p->GetSize() > PPP_HEADER_BYTES)
                   ? (p->GetSize() - PPP_HEADER_BYTES)
                   : p->GetSize();
    }

    bool PastWarmup() const
    {
        return ns3::Simulator::Now().GetSeconds() >= m_warmupS;
    }

    bool DoCorrupt(ns3::Ptr<ns3::Packet> p) override
    {
        if (m_reinject)
        {
            return false;
        }

        const uint32_t pktBytes = IpSize(p);

        // Fast-path direct transmit when queue is empty and current ms still has quota.
        if (m_buffer.empty() && TryServePacket(p->Copy(), ns3::Simulator::Now()))
        {
            return true;
        }

        // Otherwise enqueue if buffer space allows; else count drop by mode.
        if (m_limitBytes > 0 && m_bytes + pktBytes <= m_limitBytes)
        {
            m_buffer.push_back(p->Copy());
            m_enqTimes.push_back(ns3::Simulator::Now());
            m_bytes += pktBytes;
        }
        else if (PastWarmup())
        {
            if (m_limitBytes == 0)
            {
                if (m_hasNormalCapacity)
                {
                    m_policerDrops++;
                }
                else
                {
                    m_flushDrops++;
                }
            }
            else
            {
                m_tailDrops++;
            }
        }
        return true;
    }

    void DoReset() override
    {
    }

    void ApplyQueueLimit(uint64_t newLimitBytes)
    {
        const bool isFlush = (newLimitBytes == 0);
        if (isFlush)
        {
            m_debtBytes = 0;
        }
        m_limitBytes = newLimitBytes;
        while (m_bytes > m_limitBytes && !m_buffer.empty())
        {
            ns3::Ptr<ns3::Packet> dropped = m_buffer.back();
            m_buffer.pop_back();
            m_enqTimes.pop_back();
            m_bytes -= IpSize(dropped);
            if (PastWarmup())
            {
                if (isFlush)
                {
                    m_flushDrops++;
                }
                else
                {
                    m_tailDrops++;
                }
            }
        }
    }

    void LoadBatchesForTick(int64_t nowMs)
    {
        m_activeBatches.clear();
        m_batchIdx = 0;
        m_hasNormalCapacity = false;

        if (m_sched.events.empty() || m_sched.endMs <= 0)
        {
            return;
        }
        const int64_t shiftedMs = nowMs + m_offsetMs;
        if (!m_loopTrace && shiftedMs >= m_sched.endMs)
        {
            return;
        }

        const int64_t queryMs = m_loopTrace ? (shiftedMs % m_sched.endMs) : shiftedMs;
        auto it = std::upper_bound(m_sched.events.begin(),
                                   m_sched.events.end(),
                                   queryMs,
                                   [](int64_t t, const LinesTickEvent& e) { return t < e.ms; });
        if (it == m_sched.events.begin())
        {
            return;
        }

        const LinesTickEvent& ev = *std::prev(it);
        if (ev.ms == queryMs && ev.hasQueueUpdate)
        {
            ApplyQueueLimit(ev.queuePkts * MTU_BYTES);
        }

        const auto& src = (ev.ms == queryMs) ? ev.exactBatches : ev.steadyBatches;
        for (const auto& b : src)
        {
            if (b.speedPkts == 0)
            {
                continue;
            }
            ActiveBatch ab;
            ab.isDrop = b.isDrop;
            if (b.isDrop)
            {
                ab.pktsLeft = b.speedPkts;
            }
            else
            {
                ab.bytesLeft = b.speedPkts * MTU_BYTES;
                m_hasNormalCapacity = true;
            }
            ab.delayMs = b.delayMs;
            m_activeBatches.push_back(ab);
        }

        // Deduct sub-MTU spillover bytes carried across the previous 1 ms boundary.
        for (auto& ab : m_activeBatches)
        {
            if (ab.isDrop || m_debtBytes == 0)
            {
                continue;
            }
            const uint64_t pay = std::min(ab.bytesLeft, m_debtBytes);
            ab.bytesLeft -= pay;
            m_debtBytes -= pay;
        }
    }

    bool TryServePacket(ns3::Ptr<ns3::Packet> p, ns3::Time enqTime)
    {
        const uint32_t pktBytes = IpSize(p);
        while (m_batchIdx < m_activeBatches.size())
        {
            ActiveBatch& cur = m_activeBatches[m_batchIdx];
            if (cur.isDrop)
            {
                if (cur.pktsLeft == 0)
                {
                    m_batchIdx++;
                    continue;
                }
                cur.pktsLeft--;
                if (PastWarmup())
                {
                    m_physDrops++;
                }
                return true;
            }

            const bool isLastBatch = (m_batchIdx + 1 == m_activeBatches.size());
            const bool canSpill = (m_limitBytes > 0 && cur.bytesLeft > 0 && isLastBatch);
            if (cur.bytesLeft >= pktBytes || canSpill)
            {
                if (cur.bytesLeft >= pktBytes)
                {
                    cur.bytesLeft -= pktBytes;
                }
                else
                {
                    m_debtBytes += (pktBytes - cur.bytesLeft);
                    cur.bytesLeft = 0;
                }
                const ns3::Time now = ns3::Simulator::Now();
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
                    m_deliveredPkts++;
                    m_deliveredBytes += pktBytes;
                    m_qdelaysMs.push_back(static_cast<double>(hopQNs) / 1e6);
                    m_e2eQDelaysMs.push_back(static_cast<double>(e2eQNs) / 1e6);
                }

                const int64_t delayNs = std::llround(cur.delayMs * 1e6);
                ns3::Time deliverAt = now + ns3::NanoSeconds(std::max<int64_t>(0, delayNs));
                if (m_preserveOrder)
                {
                    deliverAt = std::max(deliverAt, m_lastDeliver);
                }
                m_lastDeliver = deliverAt;

                ns3::Simulator::Schedule(deliverAt - now, &LinesLinkGate::Deliver, this, p);
                return true;
            }

            if (isLastBatch && cur.bytesLeft > 0)
            {
                // Preserve remaining Policer bytes within this ms for smaller packets (e.g. ACKs).
                return false;
            }
            m_batchIdx++;
        }
        return false;
    }

    void DrainQueuedPackets()
    {
        while (!m_buffer.empty())
        {
            ns3::Ptr<ns3::Packet> head = m_buffer.front();
            ns3::Time enqTime = m_enqTimes.front();
            if (!TryServePacket(head, enqTime))
            {
                break;
            }
            m_bytes -= IpSize(head);
            m_buffer.pop_front();
            m_enqTimes.pop_front();
        }
    }

    void OnTick()
    {
        const int64_t nowMs = ns3::Simulator::Now().GetMilliSeconds();
        LoadBatchesForTick(nowMs);
        DrainQueuedPackets();

        m_tick++;
        const ns3::Time nextTick = ns3::MilliSeconds(m_tick);
        if (!ns3::Simulator::IsFinished() &&
            (m_stopTime.IsZero() || nextTick <= m_stopTime))
        {
            ns3::Simulator::ScheduleWithContext(m_dev->GetNode()->GetId(),
                                                nextTick - ns3::Simulator::Now(),
                                                &LinesLinkGate::OnTick,
                                                this);
        }
    }

    void Deliver(ns3::Ptr<ns3::Packet> p)
    {
        m_reinject = true;
        m_dev->Receive(p);
        m_reinject = false;
    }

    ns3::Ptr<ns3::PointToPointNetDevice> m_dev;
    LinesDirectionSchedule m_sched;
    bool m_loopTrace{true};
    double m_warmupS{1.0};
    ns3::Time m_stopTime{ns3::Seconds(0)};
    bool m_preserveOrder{true};

    std::deque<ns3::Ptr<ns3::Packet>> m_buffer;
    std::deque<ns3::Time> m_enqTimes;
    uint64_t m_bytes{0};
    uint64_t m_limitBytes{0};

    std::vector<ActiveBatch> m_activeBatches;
    size_t m_batchIdx{0};
    bool m_hasNormalCapacity{false};

    int64_t m_tick{0};
    int64_t m_offsetMs{0};
    uint64_t m_debtBytes{0};
    ns3::Time m_lastDeliver{ns3::Seconds(0)};
    bool m_reinject{false};

    uint64_t m_deliveredPkts{0};
    uint64_t m_deliveredBytes{0};
    uint64_t m_tailDrops{0};
    uint64_t m_policerDrops{0};
    uint64_t m_physDrops{0};
    uint64_t m_flushDrops{0};
    std::vector<double> m_qdelaysMs;
    std::vector<double> m_e2eQDelaysMs;
};

} // namespace benchforccas
