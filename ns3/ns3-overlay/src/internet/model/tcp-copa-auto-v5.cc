#include "tcp-copa-auto-v5.h"

#include "ns3/boolean.h"
#include "ns3/data-rate.h"
#include "ns3/integer.h"
#include "ns3/simulator.h"
#include "ns3/uinteger.h"

#include <algorithm>
#include <iomanip>
#include <iostream>

namespace ns3
{

NS_OBJECT_ENSURE_REGISTERED(TcpCopaAutoV5);

TypeId
TcpCopaAutoV5::GetTypeId()
{
    static TypeId tid =
        TypeId("ns3::TcpCopaAutoV5")
            .SetParent<TcpCongestionOps>()
            .SetGroupName("Internet")
            .AddConstructor<TcpCopaAutoV5>()
            .AddAttribute("ModeSwitching",
                          "Enable delay-only competitive mode switching (false for -nc)",
                          BooleanValue(true),
                          MakeBooleanAccessor(&TcpCopaAutoV5::m_modeSwitching),
                          MakeBooleanChecker())
            .AddAttribute("JitterUs",
                          "Fixed jitter in us (-1 = auto PROBE_RTT, >= 0 = fixed j)",
                          IntegerValue(-1),
                          MakeIntegerAccessor(&TcpCopaAutoV5::m_jitterUs),
                          MakeIntegerChecker<int32_t>())
            .AddAttribute("ThetaMilli",
                          "Throughput weight theta*1000 (500 = 0.50)",
                          UintegerValue(500),
                          MakeUintegerAccessor(&TcpCopaAutoV5::m_thetaMilli),
                          MakeUintegerChecker<uint32_t>(10, 995))
            .AddAttribute("CopaClockUs",
                          "Timestamp/RTT clock quantization in us (1 = exact us)",
                          UintegerValue(1),
                          MakeUintegerAccessor(&TcpCopaAutoV5::m_copaClockUs),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("DebugMs",
                          "Emit internal Copa-Auto v5 telemetry to stderr every N ms (0=off)",
                          UintegerValue(0),
                          MakeUintegerAccessor(&TcpCopaAutoV5::m_debugMs),
                          MakeUintegerChecker<uint32_t>())
            .AddTraceSource("Estimates",
                            "Online v5 estimates (j_s, k_s, mad, r0_s, dq_target_s, w_opt_s)",
                            MakeTraceSourceAccessor(&TcpCopaAutoV5::m_estTrace),
                            "ns3::TcpCopaAutoV5::EstTracedCallback");
    return tid;
}

TcpCopaAutoV5::TcpCopaAutoV5() = default;

TcpCopaAutoV5::TcpCopaAutoV5(const TcpCopaAutoV5& o)
    : TcpCongestionOps(o),
      m_modeSwitching(o.m_modeSwitching),
      m_jitterUs(o.m_jitterUs),
      m_thetaMilli(o.m_thetaMilli),
      m_copaClockUs(o.m_copaClockUs),
      m_debugMs(o.m_debugMs),
      m_nextDebugUs(0),
      m_initialized(false)
{
}

std::string
TcpCopaAutoV5::GetName() const
{
    return "TcpCopaAutoV5";
}

bool
TcpCopaAutoV5::HasCongControl() const
{
    return true;
}

Ptr<TcpCongestionOps>
TcpCopaAutoV5::Fork()
{
    return CopyObject<TcpCopaAutoV5>(this);
}

uint32_t
TcpCopaAutoV5::GetSsThresh(Ptr<const TcpSocketState> tcb, uint32_t /*bytesInFlight*/)
{
    return std::max<uint32_t>(tcb->m_cWnd.Get(), 2U * tcb->m_segmentSize);
}

uint64_t
TcpCopaAutoV5::QuantizeUs(uint64_t valUs, uint32_t clockUs)
{
    if (clockUs <= 1U || valUs == 0ULL)
    {
        return valUs;
    }
    uint64_t q = (valUs / clockUs) * clockUs;
    return (q > 0ULL) ? q : (uint64_t)clockUs;
}

void
TcpCopaAutoV5::EnsureInit(Ptr<TcpSocketState> tcb)
{
    tcb->m_pacing = true;
    if (m_initialized)
    {
        return;
    }
    uint32_t mss = std::max<uint32_t>(tcb->m_segmentSize, 536U);
    uint32_t initPkts = std::max<uint32_t>(tcb->m_cWnd.Get() / mss, 10U);
    struct copa_v5_cfg cfg{};
    cfg.mode_switching = m_modeSwitching;
    cfg.jitter_us = m_jitterUs;
    cfg.theta_milli = m_thetaMilli;
    u64 now_us = QuantizeUs((u64)Simulator::Now().GetMicroSeconds(), m_copaClockUs);
    copa_v5_init(&m_st, cfg, now_us, initPkts);
    m_initialized = true;
}

void
TcpCopaAutoV5::CongestionStateSet(Ptr<TcpSocketState> tcb,
                                  const TcpSocketState::TcpCongState_t newState)
{
    EnsureInit(tcb);
    if (newState == TcpSocketState::CA_LOSS || newState == TcpSocketState::CA_RECOVERY)
    {
        u64 now_us = QuantizeUs((u64)Simulator::Now().GetMicroSeconds(), m_copaClockUs);
        bool persistent = (newState == TcpSocketState::CA_LOSS);
        copa_v5_on_loss(&m_st, now_us, persistent);
        if (persistent || m_st.competitive)
        {
            uint32_t mss = std::max<uint32_t>(tcb->m_segmentSize, 536U);
            u32 cwnd_pkts = std::max<u32>((u32)(m_st.cwnd_q10 >> 10), COPA_V5_MIN_CWND_PKTS);
            tcb->m_cWnd = cwnd_pkts * mss;
        }
    }
}

void
TcpCopaAutoV5::CongControl(Ptr<TcpSocketState> tcb,
                           const TcpRateOps::TcpRateConnection& /*rc*/,
                           const TcpRateOps::TcpRateSample& rs)
{
    EnsureInit(tcb);
    u64 now_us = QuantizeUs((u64)Simulator::Now().GetMicroSeconds(), m_copaClockUs);
    uint32_t mss = std::max<uint32_t>(tcb->m_segmentSize, 536U);

    Time lrtt = tcb->m_lastRtt.Get();
    Time srtt = tcb->m_srtt.Get();
    u64 srtt_us = (srtt.IsStrictlyPositive() && srtt != Time::Max())
                      ? QuantizeUs((u64)srtt.GetMicroSeconds(), m_copaClockUs)
                      : 0ULL;
    u64 rtt_sample_us = lrtt.IsStrictlyPositive()
                            ? QuantizeUs((u64)lrtt.GetMicroSeconds(), m_copaClockUs)
                            : 0ULL;
    if (!rtt_sample_us)
    {
        return;
    }
    if (srtt_us == 0)
    {
        srtt_us = rtt_sample_us;
    }

    /* Strict default-mode loss insensitivity: only competitive mode reacts to SACK loss */
    if (rs.m_bytesLoss > 0 && m_st.competitive)
    {
        copa_v5_on_loss(&m_st, now_us, false);
    }
    if (rs.m_ackedSacked == 0)
    {
        return;
    }

    u32 acked_pkts = std::max<u32>(rs.m_ackedSacked / mss, 1U);
    u64 rate_bps = rs.m_deliveryRate.GetBitRate() / 8ULL;
    bool app_limited = rs.m_isAppLimited;
    bool low_flight = rs.m_isAppLimited && (rs.m_priorInFlight <= 4U * mss);

    u64 prev_tgt = m_st.dq_target_us;
    u32 new_cwnd = copa_v5_on_ack(&m_st, now_us, rtt_sample_us, srtt_us,
                                  acked_pkts, mss, rate_bps, app_limited, low_flight);
    new_cwnd = std::max<u32>(new_cwnd, COPA_V5_MIN_CWND_PKTS);
    tcb->m_cWnd = new_cwnd * mss;

    u64 pacing_bps = copa_v5_pacing_rate_bps(&m_st, mss);
    if (pacing_bps > 0)
    {
        tcb->m_pacingRate = DataRate(pacing_bps * 8ULL);
    }

    if (m_st.dq_target_us != prev_tgt)
    {
        m_estTrace(m_st.jitter_us / 1e6,
                   m_st.k_us / 1e6,
                   m_st.mad_q10 / 1024.0,
                   m_st.base_rtt_us / 1e6,
                   m_st.dq_target_us / 1e6,
                   m_st.w_opt_us / 1e6);
    }

    if (m_debugMs > 0 && now_us >= m_nextDebugUs)
    {
        m_nextDebugUs = now_us + (u64)m_debugMs * 1000ULL;
        std::cerr << std::fixed << std::setprecision(3)
                  << "v5"
                  << " t=" << (now_us / 1e6)
                  << " prb=" << (int)m_st.in_probe
                  << " comp=" << (int)m_st.competitive
                  << " cwnd=" << new_cwnd
                  << " r0_ms=" << (m_st.base_rtt_us / 1e3)
                  << " j_ms=" << (m_st.jitter_us / 1e3)
                  << " dq_ms=" << (m_st.dq_us / 1e3)
                  << " mad=" << (m_st.mad_q10 / 1024.0)
                  << " k_ms=" << (m_st.k_us / 1e3)
                  << " wopt_ms=" << (m_st.w_opt_us / 1e3)
                  << " tgt_ms=" << (m_st.dq_target_us / 1e3)
                  << "\n";
    }
}

} // namespace ns3
