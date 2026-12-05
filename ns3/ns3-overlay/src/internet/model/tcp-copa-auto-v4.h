#ifndef TCP_COPA_AUTO_V4_H
#define TCP_COPA_AUTO_V4_H

#include "tcp-congestion-ops.h"
#include "ns3/traced-callback.h"

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wgnu-statement-expression-from-macro-expansion"
#endif
#include "copa_auto_v4.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

namespace ns3
{

class TcpCopaAutoV4 : public TcpCongestionOps
{
  public:
    static TypeId GetTypeId();

    TcpCopaAutoV4();
    TcpCopaAutoV4(const TcpCopaAutoV4& other);
    ~TcpCopaAutoV4() override = default;

    std::string GetName() const override;
    bool HasCongControl() const override;
    Ptr<TcpCongestionOps> Fork() override;
    uint32_t GetSsThresh(Ptr<const TcpSocketState> tcb, uint32_t bytesInFlight) override;
    void CongestionStateSet(Ptr<TcpSocketState> tcb,
                            const TcpSocketState::TcpCongState_t newState) override;
    void CongControl(Ptr<TcpSocketState> tcb,
                     const TcpRateOps::TcpRateConnection& rc,
                     const TcpRateOps::TcpRateSample& rs) override;

  private:
    void EnsureInit(Ptr<TcpSocketState> tcb);
    static uint64_t QuantizeUs(uint64_t valUs, uint32_t clockUs);

    bool m_modeSwitching{true};
    int32_t m_jitterUs{-1};
    uint32_t m_thetaMilli{500};
    uint32_t m_initDeltaQ20{COPA_V4_DELTA_INIT_Q20};
    uint32_t m_copaClockUs{1};
    uint32_t m_debugMs{0};
    u64 m_nextDebugUs{0};
    bool m_initialized{false};
    struct copa_v4_state m_st{};
    TracedCallback<double, double, double, double, double, double> m_estTrace;
};

} // namespace ns3

#endif // TCP_COPA_AUTO_V4_H
